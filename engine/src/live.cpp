#include "fx/live.h"

#include <algorithm>
#include <memory>
#include <stdexcept>
#include <thread>

namespace fx {

LiveProcessor::LiveProcessor() : current_(new Chain()) {  // empty chain: straight through
  controlChain_ = current_;
}

LiveProcessor::~LiveProcessor() {
  delete current_;
  delete pending_.load();
  delete retired_.load();
}

void LiveProcessor::prepare(double sampleRate, int maxBlockSize) {
  sampleRate_ = sampleRate;
  maxBlock_ = std::max(1, maxBlockSize);
  current_->prepare(sampleRate_, maxBlock_, kChannels);
  guard_.prepare(sampleRate_);
}

void LiveProcessor::openTap(const std::string& path) {
  tap_.open(path, 2, static_cast<int>(sampleRate_ + 0.5), {"in", "out"});
}

bool LiveProcessor::setChain(Chain chain, std::chrono::milliseconds timeout) {
  auto next = std::make_unique<Chain>(std::move(chain));
  next->prepare(sampleRate_, maxBlock_, kChannels);

  swapped_.store(false, std::memory_order_relaxed);
  pending_.store(next.get(), std::memory_order_release);

  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (!swapped_.load(std::memory_order_acquire)) {
    if (std::chrono::steady_clock::now() >= deadline) {
      // Take it back, unless the audio thread took it this very moment.
      Chain* expected = next.get();
      if (pending_.compare_exchange_strong(expected, nullptr)) return false;
      while (!swapped_.load(std::memory_order_acquire)) std::this_thread::yield();
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  controlChain_ = next.release();  // the audio thread owns it now
  delete retired_.exchange(nullptr, std::memory_order_acq_rel);
  return true;
}

bool LiveProcessor::setParams(const ParamChange* changes, int count) {
  if (count <= 0) return true;
  for (int i = 0; i < count; ++i) {
    const ParamChange& c = changes[i];
    if (c.slot < 0 || c.slot >= controlChain_->size()) throw std::out_of_range("chain slot");
    if (c.param < 0 || c.param >= controlChain_->at(c.slot).numParams()) {
      throw std::out_of_range("param index");
    }
  }
  // Entries still queued always belong to the chain they were checked against:
  // a chain is only replaced by the audio thread, which empties the queue at
  // the start of every block, before it can switch.
  const std::uint32_t tail = paramTail_.load(std::memory_order_relaxed);
  const std::uint32_t used = tail - paramHead_.load(std::memory_order_acquire);
  if (static_cast<std::uint32_t>(count) > kParamQueueSize - used) return false;
  for (int i = 0; i < count; ++i) paramQueue_[(tail + i) % kParamQueueSize] = changes[i];
  paramTail_.store(tail + static_cast<std::uint32_t>(count), std::memory_order_release);
  return true;
}

void LiveProcessor::applyParamChanges() noexcept {
  const std::uint32_t tail = paramTail_.load(std::memory_order_acquire);
  std::uint32_t head = paramHead_.load(std::memory_order_relaxed);
  if (head == tail) return;
  for (; head != tail; ++head) {
    const ParamChange& c = paramQueue_[head % kParamQueueSize];
    current_->at(c.slot).setParam(c.param, c.value);  // a clamp and an atomic store
  }
  paramHead_.store(head, std::memory_order_release);
}

GuardStats LiveProcessor::guardStats() const noexcept {
  GuardStats g;
  g.ceilingDb = guard_.ceilingDb();
  g.muted = guard_.tripped();
  g.trips = guard_.trips();
  g.limitedBlocks = guard_.limitedBlocks();
  return g;
}

LiveStats LiveProcessor::stats() noexcept {
  LiveStats s;
  s.blocks = pubBlocks_.load(std::memory_order_relaxed);
  const std::uint64_t sum = pubSumNs_.load(std::memory_order_relaxed);
  s.blockUsAvg = s.blocks ? static_cast<double>(sum) / static_cast<double>(s.blocks) * 1e-3 : 0.0;
  s.blockUsMax = pubMaxNs_.load(std::memory_order_relaxed) * 1e-3;
  s.blockUsRecentMax = pubRecentMaxNs_.load(std::memory_order_relaxed) * 1e-3;
  resetRecent_.store(true, std::memory_order_relaxed);
  return s;
}

void LiveProcessor::process(const float* in, float* outL, float* outR, int numFrames) noexcept {
  if (numFrames <= 0) return;
  const auto t0 = std::chrono::steady_clock::now();  // vDSO clock read: no syscall

  std::copy_n(in, numFrames, outL);
  std::copy_n(in, numFrames, outR);
  for (int off = 0; off < numFrames; off += maxBlock_) {
    processChunk(in + off, outL + off, outR + off, std::min(maxBlock_, numFrames - off));
  }

  const auto ns = static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0)
          .count());
  const auto ns32 = static_cast<std::uint32_t>(std::min<std::uint64_t>(ns, UINT32_MAX));
  if (resetRecent_.exchange(false, std::memory_order_relaxed)) recentMaxNs_ = 0;
  sumNs_ += ns;
  ++blockCount_;
  maxNs_ = std::max(maxNs_, ns32);
  recentMaxNs_ = std::max(recentMaxNs_, ns32);
  pubSumNs_.store(sumNs_, std::memory_order_relaxed);
  pubBlocks_.store(blockCount_, std::memory_order_relaxed);
  pubMaxNs_.store(maxNs_, std::memory_order_relaxed);
  pubRecentMaxNs_.store(recentMaxNs_, std::memory_order_relaxed);
}

void LiveProcessor::processChunk(const float* in, float* outL, float* outR, int n) noexcept {
  applyParamChanges();  // before the chain reads its parameters for this block
  if (fade_ == Fade::kNone && pending_.load(std::memory_order_acquire) != nullptr) {
    fade_ = Fade::kOut;
    fadeLeft_ = kFadeFrames;
  }

  float* ch[kChannels] = {outL, outR};
  current_->process(ch, kChannels, n);
  bool switched = false;

  if (fade_ == Fade::kOut) {
    // Ramp the old chain down; anything after the ramp in this block is silent.
    for (int i = 0; i < n; ++i) {
      const float g = fadeLeft_ > 0 ? static_cast<float>(--fadeLeft_) / kFadeFrames : 0.0f;
      outL[i] *= g;
      outR[i] *= g;
    }
    if (fadeLeft_ == 0) {
      // Switch between blocks. The new chain starts from clean state on the
      // next block and fades in. (If the control thread gave up and took the
      // chain back, fade the old one back in.)
      if (Chain* next = pending_.exchange(nullptr, std::memory_order_acq_rel)) {
        retired_.store(current_, std::memory_order_release);
        current_ = next;
        switched = true;
        swapped_.store(true, std::memory_order_release);
        sumNs_ = 0;
        blockCount_ = 0;
        maxNs_ = 0;
      }
      fade_ = Fade::kIn;
      fadeLeft_ = kFadeFrames;
    }
  } else if (fade_ == Fade::kIn) {
    for (int i = 0; i < n && fadeLeft_ > 0; ++i) {
      const float g = 1.0f - static_cast<float>(--fadeLeft_) / kFadeFrames;
      outL[i] *= g;
      outR[i] *= g;
    }
    if (fadeLeft_ == 0) fade_ = Fade::kNone;
  }

  // Last stage, so the tap's "out" is what the converter gets.
  guard_.process(ch, kChannels, n);
  // A trip was the old chain's doing; the new one starts on the next block
  // with clean state. (After the guard, not before: this block still holds
  // the old chain's output, and NaN times a fade gain of zero is still NaN.)
  if (switched) guard_.rearm();

  const float* tapCh[2] = {in, outL};
  tap_.write(tapCh, 2, n);  // does nothing if the tap isn't open
}

}  // namespace fx

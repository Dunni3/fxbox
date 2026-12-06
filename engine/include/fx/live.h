// The real-time core of the live engine, with no audio-server code in it: one
// mono input (the guitar) through the loaded chain to a stereo output, the
// signal tap, and block timing. The JACK client (engine/tools/fxengine.cpp)
// calls process() from its callback; tests call it directly.
//
// Changing presets never blocks the audio thread. The control thread builds
// and prepares the new chain, then hands over a pointer. The audio thread
// fades the old chain out, switches, fades the new one in, and hands the old
// chain back to be freed on the control thread.
//
// Changing parameters of the running chain (a slider) needs no new chain:
// setParams() queues a batch of values and the audio thread stores all of
// them between two blocks. An effect reads its parameters once per block, so
// it always sees a batch whole: five filter coefficients sent together are
// never mixed with the previous five.
//
// The last stage is the output guard (fx/guard.h): a limiter, and a trip that
// mutes the output when the chain produces NaN, Inf or a runaway level. A trip
// stays until a new chain is switched in, because the broken state lives
// inside the old chain's effects; the control thread watches guardStats() and
// calls setChain() with a freshly built chain.
//
// Threading
//   Control thread: prepare(), setChain(), setParams(), openTap(), stats(),
//                   guardStats(), setGuardCeilingDb(), the chain accessors.
//                   One control thread only: these calls are not locked
//                   against each other.
//   Audio thread:   process() only.
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>

#include "fx/effect.h"
#include "fx/guard.h"
#include "fx/tap.h"

namespace fx {

struct LiveStats {
  std::uint64_t blocks = 0;  // since the current chain was switched in
  double blockUsAvg = 0.0;   // mean process() time per block, same period
  double blockUsMax = 0.0;   // worst block, same period
  double blockUsRecentMax = 0.0;  // worst block since the previous stats() call
};

// One value for one parameter of one effect in the running chain.
struct ParamChange {
  int slot = 0;   // position in the chain
  int param = 0;  // index into that effect's info().params
  float value = 0.0f;
};

struct GuardStats {
  float ceilingDb = OutputGuard::kDefaultCeilingDb;
  bool muted = false;               // tripped: silent until a new chain is switched in
  std::uint64_t trips = 0;          // since the engine started
  std::uint64_t limitedBlocks = 0;  // blocks that reached the guard above the ceiling
};

class LiveProcessor {
 public:
  static constexpr int kChannels = 2;
  static constexpr int kFadeFrames = 240;  // 5 ms at 48 kHz, each way
  static constexpr int kParamQueueSize = 256;  // values waiting for the audio thread

  LiveProcessor();
  ~LiveProcessor();  // the audio thread must have stopped
  LiveProcessor(const LiveProcessor&) = delete;
  LiveProcessor& operator=(const LiveProcessor&) = delete;

  // Control thread, before the audio thread starts. Blocks longer than
  // maxBlockSize are still handled (split up), so a later change of the
  // server's buffer size needs no new prepare().
  void prepare(double sampleRate, int maxBlockSize);

  // Control thread. Prepares the chain, hands it to the audio thread and waits
  // until the old one has come back. Returns false if the audio thread did not
  // pick it up within the timeout (it isn't running); the old chain then stays.
  bool setChain(Chain chain, std::chrono::milliseconds timeout = std::chrono::seconds(2));

  // Control thread. Queue new values for the running chain. The audio thread
  // stores the whole batch before its next block, so the values take effect
  // together. Values are clamped to each parameter's range. Returns false,
  // with nothing queued, if the batch does not fit: the queue is full because
  // the audio thread isn't running, or count is larger than the queue. Throws
  // std::out_of_range for a slot or parameter the chain doesn't have.
  bool setParams(const ParamChange* changes, int count);

  // Control thread. The chain the audio thread runs (after a successful
  // setChain(), the new one): for looking up parameter ids and ranges.
  int chainSize() const { return controlChain_->size(); }
  const Effect& effect(int slot) const { return controlChain_->at(slot); }

  // Control thread, before the audio thread starts. Channels: "in" (dry
  // guitar) and "out" (processed, left: what the converter gets, after the
  // guard). Throws std::runtime_error.
  void openTap(const std::string& path);

  // Audio thread. numFrames frames each; outL/outR must not alias in.
  void process(const float* in, float* outL, float* outR, int numFrames) noexcept;

  // Control thread. Also restarts the "recent" worst-block measurement.
  LiveStats stats() noexcept;

  // Any thread.
  GuardStats guardStats() const noexcept;
  void setGuardCeilingDb(float db) { guard_.setCeilingDb(db); }

  double sampleRate() const { return sampleRate_; }

 private:
  enum class Fade { kNone, kOut, kIn };

  void processChunk(const float* in, float* outL, float* outR, int n) noexcept;
  void applyParamChanges() noexcept;

  double sampleRate_ = 48000.0;
  int maxBlock_ = 0;

  // Chain hand-over. pending_: control -> audio. retired_: audio -> control.
  std::atomic<Chain*> pending_{nullptr};
  std::atomic<Chain*> retired_{nullptr};
  std::atomic<bool> swapped_{false};
  // Control-thread view of the chain the audio thread runs. Only setChain()
  // frees a chain, on this same thread, so the pointer is always valid here.
  Chain* controlChain_ = nullptr;

  // Parameter changes, control -> audio: a single-producer single-consumer
  // ring. The producer publishes paramTail_ once per batch, which is what
  // makes a batch appear to the audio thread all at once.
  ParamChange paramQueue_[kParamQueueSize];
  std::atomic<std::uint32_t> paramHead_{0};  // next to read; written by the audio thread
  std::atomic<std::uint32_t> paramTail_{0};  // next to write; written by the control thread

  // Audio-thread state.
  Chain* current_;
  Fade fade_ = Fade::kNone;
  int fadeLeft_ = 0;
  std::uint64_t sumNs_ = 0;
  std::uint64_t blockCount_ = 0;
  std::uint32_t maxNs_ = 0;
  std::uint32_t recentMaxNs_ = 0;

  // Published by the audio thread once per block, read by stats().
  std::atomic<std::uint64_t> pubSumNs_{0};
  std::atomic<std::uint64_t> pubBlocks_{0};
  std::atomic<std::uint32_t> pubMaxNs_{0};
  std::atomic<std::uint32_t> pubRecentMaxNs_{0};
  std::atomic<bool> resetRecent_{false};

  OutputGuard guard_;
  TapWriter tap_;
};

}  // namespace fx

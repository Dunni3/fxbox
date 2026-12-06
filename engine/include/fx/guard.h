// Output guard: the last thing between the effects and the converter. It caps
// the level and cuts the output when the chain produces garbage, so a bad
// effect (or an unstable filter someone is experimenting with) can't send a
// full-scale bang or a stream of NaN to the amp.
//
// Two stages, in this order:
//
//   Trip     A sample that is not finite (NaN, Inf), or one beyond kTripLevel
//            (+60 dBFS: no sane chain gets there, a runaway filter does within
//            milliseconds), mutes the output from that block on and raises a
//            flag. The cause is state inside an effect, which the guard cannot
//            repair: the owner must replace or reset the chain and then call
//            rearm(). Until then the output stays silent.
//   Limiter  Instant attack, no look-ahead, so it adds no latency: the moment
//            a sample would exceed the ceiling the gain drops to exactly what
//            keeps it there, and then recovers over about 100 ms. All channels
//            share one gain, so the stereo image doesn't move. A hard clamp to
//            the ceiling is the last line.
//
// Below the ceiling the guard changes nothing: the samples pass through
// bit for bit.
//
// What it does not do: make things quiet. A tone held at the ceiling is still
// as loud as the converter can play. Effects must not rely on the guard for
// their level.
//
// Threading
//   Audio thread:   process(), rearm().
//   Control thread: prepare() (before the audio thread starts).
//   Any thread:     setCeilingDb() and the read-only accessors (atomics).
//
// Header-only and free of any audio-server code, so any host can use it:
// call prepare() once, then process() on each block after the chain.
#pragma once

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace fx {

class OutputGuard {
 public:
  static constexpr float kDefaultCeilingDb = -1.0f;
  static constexpr float kMinCeilingDb = -60.0f;
  static constexpr float kMaxCeilingDb = 0.0f;
  static constexpr float kTripLevel = 1000.0f;  // +60 dBFS
  static constexpr double kReleaseSeconds = 0.1;

  OutputGuard() { setCeilingDb(kDefaultCeilingDb); }
  OutputGuard(const OutputGuard&) = delete;
  OutputGuard& operator=(const OutputGuard&) = delete;

  // Control thread, before processing starts.
  void prepare(double sampleRate) {
    release_ = static_cast<float>(1.0 - std::exp(-1.0 / (kReleaseSeconds * sampleRate)));
    gain_ = 1.0f;
  }

  // Any thread. Clamped to [kMinCeilingDb, kMaxCeilingDb]; takes effect on the next block.
  void setCeilingDb(float db) {
    db = std::clamp(db, kMinCeilingDb, kMaxCeilingDb);
    ceilingDb_.store(db, std::memory_order_relaxed);
    ceiling_.store(std::pow(10.0f, db / 20.0f), std::memory_order_relaxed);
  }
  float ceilingDb() const noexcept { return ceilingDb_.load(std::memory_order_relaxed); }
  float ceiling() const noexcept { return ceiling_.load(std::memory_order_relaxed); }

  // Audio thread. In place, channels[c][i] for c < numChannels, i < numFrames.
  // Returns true while the output is muted by a trip.
  bool process(float* const* channels, int numChannels, int numFrames) noexcept {
    if (numFrames <= 0 || numChannels <= 0) return tripped_.load(std::memory_order_relaxed);

    // One pass finds both the peak and any non-finite sample. With the sign
    // bit cleared, IEEE-754 floats order like unsigned integers, and every
    // Inf and NaN sorts above every finite value. Integer compares also keep
    // working if someone builds with -ffast-math, where isfinite() does not.
    std::uint32_t top = 0;
    for (int c = 0; c < numChannels; ++c) {
      const float* x = channels[c];
      for (int i = 0; i < numFrames; ++i) {
        std::uint32_t bits;
        std::memcpy(&bits, &x[i], sizeof bits);
        bits &= 0x7fffffffu;
        top = bits > top ? bits : top;
      }
    }

    const bool wasTripped = tripped_.load(std::memory_order_relaxed);
    if (wasTripped || top > kTripBits) {
      for (int c = 0; c < numChannels; ++c) std::fill_n(channels[c], numFrames, 0.0f);
      if (!wasTripped) {
        gain_ = 1.0f;
        trips_.store(trips_.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
        tripped_.store(true, std::memory_order_release);
      }
      return true;
    }

    float peak;
    std::memcpy(&peak, &top, sizeof peak);
    const float ceiling = ceiling_.load(std::memory_order_relaxed);
    if (peak <= ceiling && gain_ >= 1.0f) return false;  // the usual case: untouched

    if (peak > ceiling) {
      limitedBlocks_.store(limitedBlocks_.load(std::memory_order_relaxed) + 1,
                           std::memory_order_relaxed);
    }
    float g = gain_;
    for (int i = 0; i < numFrames; ++i) {
      float a = 0.0f;
      for (int c = 0; c < numChannels; ++c) a = std::max(a, std::fabs(channels[c][i]));
      const float want = a > ceiling ? ceiling / a : 1.0f;  // the most gain this sample allows
      g = want < g ? want : std::min(want, g + (1.0f - g) * release_);
      for (int c = 0; c < numChannels; ++c) {
        channels[c][i] = std::clamp(channels[c][i] * g, -ceiling, ceiling);
      }
    }
    // Within 0.01 dB of unity: done recovering, back to the untouched path.
    // (Not closer: near 1.0 the release step is smaller than float resolution.)
    gain_ = g > 0.999f ? 1.0f : g;
    return false;
  }

  // Audio thread. Un-mute after a trip, once what caused it has been replaced.
  void rearm() noexcept {
    gain_ = 1.0f;
    tripped_.store(false, std::memory_order_release);
  }

  // Any thread.
  bool tripped() const noexcept { return tripped_.load(std::memory_order_acquire); }
  std::uint64_t trips() const noexcept { return trips_.load(std::memory_order_relaxed); }
  // Blocks in which at least one sample reached the guard above the ceiling.
  std::uint64_t limitedBlocks() const noexcept {
    return limitedBlocks_.load(std::memory_order_relaxed);
  }

 private:
  // Bit pattern of kTripLevel (1000.0f); anything above it, Inf and NaN included, trips.
  static constexpr std::uint32_t kTripBits = 0x447a0000u;

  std::atomic<float> ceilingDb_{kDefaultCeilingDb};
  std::atomic<float> ceiling_{1.0f};
  float release_ = 1.0f - 0.99979f;  // 100 ms at 48 kHz, until prepare() says otherwise
  float gain_ = 1.0f;                // audio thread only

  std::atomic<bool> tripped_{false};
  std::atomic<std::uint64_t> trips_{0};
  std::atomic<std::uint64_t> limitedBlocks_{0};
};

}  // namespace fx

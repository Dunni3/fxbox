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
// Threading
//   Control thread: prepare(), setChain(), openTap(), stats().
//   Audio thread:   process() only.
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>

#include "fx/effect.h"
#include "fx/tap.h"

namespace fx {

struct LiveStats {
  std::uint64_t blocks = 0;  // since the current chain was switched in
  double blockUsAvg = 0.0;   // mean process() time per block, same period
  double blockUsMax = 0.0;   // worst block, same period
  double blockUsRecentMax = 0.0;  // worst block since the previous stats() call
};

class LiveProcessor {
 public:
  static constexpr int kChannels = 2;
  static constexpr int kFadeFrames = 240;  // 5 ms at 48 kHz, each way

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

  // Control thread, before the audio thread starts. Channels: "in" (dry
  // guitar) and "out" (processed, left). Throws std::runtime_error.
  void openTap(const std::string& path);

  // Audio thread. numFrames frames each; outL/outR must not alias in.
  void process(const float* in, float* outL, float* outR, int numFrames) noexcept;

  // Control thread. Also restarts the "recent" worst-block measurement.
  LiveStats stats() noexcept;

  double sampleRate() const { return sampleRate_; }

 private:
  enum class Fade { kNone, kOut, kIn };

  void processChunk(const float* in, float* outL, float* outR, int n) noexcept;

  double sampleRate_ = 48000.0;
  int maxBlock_ = 0;

  // Chain hand-over. pending_: control -> audio. retired_: audio -> control.
  std::atomic<Chain*> pending_{nullptr};
  std::atomic<Chain*> retired_{nullptr};
  std::atomic<bool> swapped_{false};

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

  TapWriter tap_;
};

}  // namespace fx

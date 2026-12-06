// Smoothing for settings that change while audio runs. Three tools:
//
//   RampSet<N>           N numbers gliding together in a straight line over a
//                        fixed number of samples (an SVF's cutoff, FIR taps).
//   forEachGlideChunk()  walks a block in pieces of at most kGlideChunk
//                        samples while a RampSet is gliding, so an effect can
//                        re-run its filter recipe at each step.
//   DampedGlide          one number that follows its target with no sudden
//                        change of speed (a delay time).
//
// RampSet usage on the audio thread, once per block:
//   if (settings changed) ramp.setTarget(newValues);
//   for each channel: { auto v = ramp.current(); per sample: ramp.advance(v, i); ... }
//   ramp.finish(numFrames);
// Every channel replays the same glide, so all channels get the same filter.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>

namespace fx {

template <int N>
class RampSet {
 public:
  using Values = std::array<double, N>;

  void setLength(int samples) noexcept { length_ = std::max(1, samples); }

  // Jump to `v` with no glide.
  void reset(const Values& v) noexcept {
    cur_ = target_ = v;
    step_.fill(0.0);
    remaining_ = 0;
  }

  void setTarget(const Values& v) noexcept {
    target_ = v;
    if (v == cur_) {
      remaining_ = 0;
      return;
    }
    const double inv = 1.0 / static_cast<double>(length_);
    for (int i = 0; i < N; ++i) step_[i] = (v[i] - cur_[i]) * inv;
    remaining_ = length_;
  }

  bool ramping() const noexcept { return remaining_ > 0; }
  // How many of the next `numFrames` samples are still inside the glide.
  int rampFrames(int numFrames) const noexcept { return std::min(numFrames, remaining_); }
  const Values& current() const noexcept { return cur_; }
  const Values& target() const noexcept { return target_; }

  // Values for sample i of the block, given the values `v` of sample i − 1
  // (or current() for i = 0). Call only for i < rampFrames(numFrames).
  void advance(Values& v, int i) const noexcept {
    if (i + 1 == remaining_) {
      v = target_;  // land exactly
    } else {
      for (int k = 0; k < N; ++k) v[k] += step_[k];
    }
  }

  // After all channels: move the glide forward by one block.
  void finish(int numFrames) noexcept {
    const int n = std::min(numFrames, remaining_);
    if (n <= 0) return;
    remaining_ -= n;
    if (remaining_ == 0) {
      cur_ = target_;
    } else {
      for (int k = 0; k < N; ++k) cur_[k] += step_[k] * static_cast<double>(n);
    }
  }

 private:
  Values cur_{}, target_{}, step_{};
  int remaining_ = 0;
  int length_ = 960;
};

// While a filter's settings glide, its recipe is re-run this often. 32
// samples is 0.67 ms: a 20 ms glide across the whole spectrum is 30 small
// steps, and the biquad moves in a straight line inside each one.
constexpr int kGlideChunk = 32;

// Splits a block into pieces and calls onChunk(offset, n, gliding) for each.
// While `glide` is moving, pieces are at most kGlideChunk long, the glide is
// advanced by n BEFORE the call, so glide.current() is the setting to reach
// at the end of that piece. Once the glide has arrived, the rest of the block
// is one piece.
template <int N, class OnChunk>
void forEachGlideChunk(RampSet<N>& glide, int numFrames, OnChunk&& onChunk) {
  int done = 0;
  while (done < numFrames) {
    int n = numFrames - done;
    const bool gliding = glide.ramping();
    if (gliding) {
      n = std::min(std::min(n, kGlideChunk), glide.rampFrames(n));
      glide.finish(n);
    }
    onChunk(done, n, gliding);
    done += n;
  }
}

// DampedGlide: a number that follows its target like a critically damped
// spring. Unlike a straight-line ramp, its speed never jumps, not at the
// start, not at the end, and not when the target moves again mid-flight.
// That matters for a delay time: the speed at which a delay changes is the
// pitch shift of the delayed sound, so a jump in speed is an audible kink.
class DampedGlide {
 public:
  struct State {
    double value = 0.0, speed = 0.0;
  };

  // About 99 % of the way after settleSeconds.
  void prepare(double sampleRate, double settleSeconds) noexcept {
    w_ = 6.6 / (settleSeconds * sampleRate);
  }
  void reset(double v) noexcept {
    state_ = {v, 0.0};
    target_ = v;
    moving_ = false;
  }
  void setTarget(double v) noexcept {
    target_ = v;
    moving_ = moving_ || v != state_.value;
  }
  bool moving() const noexcept { return moving_; }
  double target() const noexcept { return target_; }
  const State& state() const noexcept { return state_; }

  // One sample forward, for a channel's private copy of the state.
  double step(State& s) const noexcept {
    s.speed += w_ * (w_ * (target_ - s.value) - 2.0 * s.speed);
    s.value += s.speed;
    return s.value;
  }

  // After all channels: keep the state one channel ended with. Once it is
  // within `tolerance` of the target and nearly at rest, land on the target.
  void commit(const State& s, double tolerance) noexcept {
    state_ = s;
    if (std::fabs(target_ - s.value) < tolerance && std::fabs(s.speed) < tolerance * w_) {
      state_ = {target_, 0.0};
      moving_ = false;
    }
  }

 private:
  State state_;
  double target_ = 0.0;
  double w_ = 0.003;
  bool moving_ = false;
};

}  // namespace fx

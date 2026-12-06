// The biquad: the shared core of almost every filter in the box.
//
//   y[n] = b0·x[n] + b1·x[n−1] + b2·x[n−2] − a1·y[n−1] − a2·y[n−2]
//
// Five numbers, the current input, the previous two inputs and the previous
// two outputs. This header has the numbers (BiquadCoeffs), what they mean
// (stability, frequency response) and the code that runs them on audio
// (BiquadSection). Recipes that turn "cutoff, Q, gain" into the five numbers
// are in fx/filter_design.h.
//
// BiquadSection is Direct Form I with double-precision state:
//   - its state is literally the last two inputs and the last two outputs, so
//     it matches the equation above and tolerates coefficient changes well;
//   - when the target coefficients change it moves to them in a straight line
//     over kFilterRampSeconds (or a length the caller gives), a fixed time
//     that does not depend on the block size, so a change never clicks. The
//     stable region of (a1, a2) is a triangle, which is convex: a straight
//     line between two stable settings stays stable.
//     Stable is not the same as well behaved, though. The top edge of the
//     triangle is the unit circle, and low-frequency filters live in its
//     corner, so the straight line from a 100 Hz filter to a 10 kHz filter
//     runs along that edge, through filters that ring loudly at every
//     frequency in between. Effects with a frequency setting therefore glide
//     the setting and re-run the recipe every few samples (see fx/smooth.h),
//     and use the straight line only between those closely spaced designs;
//   - the recursion state is limited to ±kBiquadStateLimit and never holds
//     NaN/Inf, so an unstable setting gives a bounded (very loud) signal that
//     recovers by itself once the coefficients are stable again.
//
// Header-only so the per-sample loop inlines into each effect.
#pragma once

#include <algorithm>
#include <cmath>
#include <complex>
#include <vector>

namespace fx {

// a0 is always 1 (coefficients are stored already divided by it).
struct BiquadCoeffs {
  double b0 = 1.0, b1 = 0.0, b2 = 0.0, a1 = 0.0, a2 = 0.0;
  bool operator==(const BiquadCoeffs&) const = default;
};

// Stable exactly when both poles are inside the unit circle, which in terms
// of the two feedback numbers is the triangle |a2| < 1, |a1| < 1 + a2.
inline bool biquadIsStable(const BiquadCoeffs& c) noexcept {
  return std::fabs(c.a2) < 1.0 && std::fabs(c.a1) < 1.0 + c.a2;
}

// Complex gain for a sine at angular frequency w = 2π·f / sampleRate
// (radians per sample). Magnitude = how much louder, angle = phase shift.
inline std::complex<double> biquadResponse(const BiquadCoeffs& c, double w) noexcept {
  const std::complex<double> z1 = std::polar(1.0, -w);
  const std::complex<double> z2 = std::polar(1.0, -2.0 * w);
  return (c.b0 + c.b1 * z1 + c.b2 * z2) / (1.0 + c.a1 * z1 + c.a2 * z2);
}

inline double biquadGainDb(const BiquadCoeffs& c, double sampleRate, double freqHz) noexcept {
  const double w = 2.0 * 3.14159265358979323846 * freqHz / sampleRate;
  return 20.0 * std::log10(std::abs(biquadResponse(c, w)));
}

// The feedback state never exceeds this (+36 dBFS). Far above anything a
// sensible filter produces from a full-scale input (a +24 dB boost reaches
// 16), low enough that an unstable filter can't run away to Inf.
constexpr double kBiquadStateLimit = 64.0;

// How long a coefficient change takes. Long enough to hide the step, short
// enough to feel immediate under a slider.
constexpr double kFilterRampSeconds = 0.02;

inline int filterRampSamples(double sampleRate) noexcept {
  return std::max(1, static_cast<int>(std::lround(kFilterRampSeconds * sampleRate)));
}

class BiquadSection {
 public:
  // Control thread: allocates per-channel state.
  void prepare(double sampleRate, int numChannels) {
    rampLen_ = filterRampSamples(sampleRate);
    state_.assign(static_cast<size_t>(std::max(0, numChannels)), State{});
    reset(target_);
  }

  // Control thread: forget the signal history and jump straight to `c`.
  void reset(const BiquadCoeffs& c) noexcept {
    cur_ = target_ = c;
    step_ = BiquadCoeffs{0.0, 0.0, 0.0, 0.0, 0.0};
    remaining_ = 0;
    std::fill(state_.begin(), state_.end(), State{});
  }

  // Audio thread: glide from wherever the coefficients are now to `c`, over
  // the standard ramp time or over exactly `rampSamples` samples.
  void setTarget(const BiquadCoeffs& c) noexcept { setTarget(c, rampLen_); }
  void setTarget(const BiquadCoeffs& c, int rampSamples) noexcept {
    target_ = c;
    if (c == cur_ || rampSamples <= 0) {
      cur_ = c;
      remaining_ = 0;
      return;
    }
    const double inv = 1.0 / static_cast<double>(rampSamples);
    step_.b0 = (c.b0 - cur_.b0) * inv;
    step_.b1 = (c.b1 - cur_.b1) * inv;
    step_.b2 = (c.b2 - cur_.b2) * inv;
    step_.a1 = (c.a1 - cur_.a1) * inv;
    step_.a2 = (c.a2 - cur_.a2) * inv;
    remaining_ = rampSamples;
  }

  const BiquadCoeffs& target() const noexcept { return target_; }
  const BiquadCoeffs& current() const noexcept { return cur_; }
  bool ramping() const noexcept { return remaining_ > 0; }

  // True when the section currently does nothing at all (y = x) and is not
  // on its way to doing something. A cascade can skip such a section, as long
  // as it calls follow() so the history stays correct.
  bool isIdle() const noexcept {
    static const BiquadCoeffs kIdentity{};
    return remaining_ == 0 && cur_ == kIdentity;
  }

  // Audio thread: for a skipped (idle) section, keep the history equal to
  // what processing would have left: the last two samples of each channel
  // in frames [offset, offset + numFrames).
  void follow(const float* const* ch, int numChannels, int offset, int numFrames) noexcept {
    const int nch = std::min(numChannels, static_cast<int>(state_.size()));
    for (int c = 0; c < nch; ++c) {
      State& s = state_[static_cast<size_t>(c)];
      const float* x = ch[c] + offset;
      if (numFrames >= 2) {
        s.x1 = s.y1 = x[numFrames - 1];
        s.x2 = s.y2 = x[numFrames - 2];
      } else if (numFrames == 1) {
        s.x2 = s.y2 = s.x1;
        s.x1 = s.y1 = x[0];
      }
    }
  }

  // Audio thread: filter in place, the whole block or frames
  // [offset, offset + numFrames) of it.
  void process(float* const* ch, int numChannels, int numFrames) noexcept {
    process(ch, numChannels, 0, numFrames);
  }
  void process(float* const* ch, int numChannels, int offset, int numFrames) noexcept {
    if (numFrames <= 0) return;
    const int nch = std::min(numChannels, static_cast<int>(state_.size()));
    const int rampN = std::min(numFrames, remaining_);
    const bool rampEnds = rampN == remaining_;
    BiquadCoeffs end = cur_;
    for (int c = 0; c < nch; ++c) {
      State s = state_[static_cast<size_t>(c)];
      BiquadCoeffs k = cur_;
      float* x = ch[c] + offset;
      int i = 0;
      for (; i < rampN; ++i) {
        k.b0 += step_.b0;
        k.b1 += step_.b1;
        k.b2 += step_.b2;
        k.a1 += step_.a1;
        k.a2 += step_.a2;
        x[i] = tick(k, s, x[i]);
      }
      if (rampN > 0 && rampEnds) k = target_;  // land exactly, no rounding drift
      for (; i < numFrames; ++i) x[i] = tick(k, s, x[i]);
      state_[static_cast<size_t>(c)] = s;
      end = k;
    }
    if (rampN > 0) {
      if (nch == 0) {  // no audio, but time still passes
        const double n = static_cast<double>(rampN);
        end = {cur_.b0 + n * step_.b0, cur_.b1 + n * step_.b1, cur_.b2 + n * step_.b2,
               cur_.a1 + n * step_.a1, cur_.a2 + n * step_.a2};
      }
      remaining_ -= rampN;
      cur_ = remaining_ == 0 ? target_ : end;
    }
  }

 private:
  struct State {
    double x1 = 0.0, x2 = 0.0, y1 = 0.0, y2 = 0.0;
  };

  static float tick(const BiquadCoeffs& k, State& s, float in) noexcept {
    const double x = in;
    double y = k.b0 * x + k.b1 * s.x1 + k.b2 * s.x2 - k.a1 * s.y1 - k.a2 * s.y2;
    // Written so that NaN takes the branch too (every comparison with NaN is
    // false). Almost never taken, so it costs one predictable compare.
    if (!(std::fabs(y) <= kBiquadStateLimit)) {
      y = y > 0.0 ? kBiquadStateLimit : (y < 0.0 ? -kBiquadStateLimit : 0.0);
    }
    s.x2 = s.x1;
    s.x1 = x;
    s.y2 = s.y1;
    s.y1 = y;
    return static_cast<float>(y);
  }

  BiquadCoeffs cur_, target_, step_{0.0, 0.0, 0.0, 0.0, 0.0};
  int remaining_ = 0;
  int rampLen_ = 960;
  std::vector<State> state_;
};

}  // namespace fx

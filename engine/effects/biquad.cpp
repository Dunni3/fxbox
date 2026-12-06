// Biquad (raw): the five numbers of a biquad as five parameters.
//
//   y[n] = b0·x[n] + b1·x[n−1] + b2·x[n−2] − a1·y[n−1] − a2·y[n−2]
//
// This is the filter with nothing decided for you: the lab puts each number
// on a slider. Every other biquad effect (lowpass, peak, ...) is a recipe
// that computes these five numbers from musical settings.
//
// Two things make it safe to drive from sliders while audio runs:
//
//   1. The five parameters are five separate atomics, so the audio thread can
//      catch a set of related values half-written (some new, some old). For a
//      low-frequency filter a half-written set is often unstable, because
//      such filters sit right at the corner of the stable triangle. So a new
//      set is adopted only after it has read the same in two blocks in a row;
//      a writer that is in the middle of its five stores never looks the
//      same twice. (If values keep changing for kMaxDeferBlocks blocks, the
//      latest set is adopted anyway, so a slider held in motion still moves
//      the sound when blocks are long.)
//   2. BiquadSection glides to the new numbers, and limits its state, so even
//      a deliberately unstable setting stays bounded and recovers.
//
// Precision: parameters are 32-bit floats. Near a1 = −2, a2 = 1 (low
// frequencies, high Q) the float grid is coarse compared with what the
// filter needs; tests/filter_tests.cpp measures the error. The recipe
// effects compute their coefficients in double and do not have this limit.
#include "effects.h"
#include "fx/biquad.h"
#include "fx/filter_effect.h"

namespace fx {
namespace {

constexpr int kMaxDeferBlocks = 2;

class Biquad final : public FilterEffect {
 public:
  enum Param { kB0, kB1, kB2, kA1, kA2, kNumParams };

  static EffectInfo makeInfo() {
    // b range: a +24 dB shelf near the top of the spectrum needs b1 close to
    // ±32 (2·A² with A² = 15.8), so ±2 would not cover the recipes' output.
    // a range: the bounding box of the stable triangle.
    return {"biquad",
            "Biquad (raw)",
            "The five numbers of a biquad filter, set directly: "
            "y[n] = b0·x[n] + b1·x[n−1] + b2·x[n−2] − a1·y[n−1] − a2·y[n−2]. "
            "b0 = 1 with the rest at 0 passes the sound through unchanged. "
            "Stable only while |a2| < 1 and |a1| < 1 + a2.",
            {{"b0", "b0 (input now)", -32.0f, 32.0f, 1.0f, ""},
             {"b1", "b1 (input 1 sample ago)", -32.0f, 32.0f, 0.0f, ""},
             {"b2", "b2 (input 2 samples ago)", -32.0f, 32.0f, 0.0f, ""},
             {"a1", "a1 (output 1 sample ago)", -2.0f, 2.0f, 0.0f, ""},
             {"a2", "a2 (output 2 samples ago)", -1.0f, 1.0f, 0.0f, ""}}};
  }

  Biquad() : FilterEffect(makeInfo()) {}

  void prepare(double sampleRate, int, int numChannels) override {
    section_.prepare(sampleRate, numChannels);
    reset();
  }

  void reset() override {
    adopted_ = pending_ = readParams();
    deferred_ = 0;
    section_.reset(toCoeffs(adopted_));
  }

  void process(float* const* ch, int numChannels, int numFrames) noexcept override {
    if (numFrames <= 0) return;
    const Snapshot now = readParams();
    if (now != adopted_) {
      if (now == pending_ || deferred_ >= kMaxDeferBlocks) {
        adopted_ = pending_ = now;
        deferred_ = 0;
        section_.setTarget(toCoeffs(now));
      } else {
        pending_ = now;
        ++deferred_;
      }
    } else {
      pending_ = now;
      deferred_ = 0;
    }
    section_.process(ch, numChannels, numFrames);
  }

  FilterDescription describe(double) const override {
    return {{sectionOf(toCoeffs(readParams()))}};
  }

 private:
  struct Snapshot {
    float v[kNumParams];
    bool operator==(const Snapshot&) const = default;
  };

  Snapshot readParams() const noexcept {
    Snapshot s;
    for (int i = 0; i < kNumParams; ++i) s.v[i] = param(i);
    return s;
  }

  static BiquadCoeffs toCoeffs(const Snapshot& s) noexcept {
    return {s.v[kB0], s.v[kB1], s.v[kB2], s.v[kA1], s.v[kA2]};
  }

  BiquadSection section_;
  Snapshot adopted_{}, pending_{};
  int deferred_ = 0;
};

}  // namespace

Registration biquadRegistration() {
  return {Biquad::makeInfo(), [] { return std::make_unique<Biquad>(); }};
}

}  // namespace fx

// State-variable filter (SVF).
//
// A different way to build a second-order filter. Instead of remembering old
// inputs and outputs, it keeps two running sums (integrators) and produces
// three outputs at the same time from the same two numbers of state:
//
//   low   what a low-pass would give
//   band  what a band-pass would give (scaled so its peak is 0 dB)
//   high  what a high-pass would give
//
// and low + band + high is exactly the input. The three level parameters mix
// them: low alone is a low-pass, low + high is a notch.
//
// Why have it when the biquad can make the same curves: its settings are the
// cutoff and the damping directly (g and k below), not five entangled
// numbers, and its state is the energy stored in the filter rather than old
// samples. So the cutoff can be swept fast, every sample if wanted, and it
// stays well behaved. This is the structure to use for a filter that moves
// while playing (wah, envelope filter, a swept resonance).
//
// The arithmetic is the trapezoidal ("zero-delay feedback") SVF published by
// Andrew Simper (Cytomic, "Linear Trapezoidal Integrated SVF", 2013). The
// tests do not take that on trust: they check the audio against
// design::svfAsBiquad(), and that against the RBJ cookbook filters.
#include <cmath>

#include "effects.h"
#include "filter_params.h"
#include "fx/biquad.h"
#include "fx/filter_design.h"
#include "fx/filter_effect.h"
#include "fx/smooth.h"

namespace fx {
namespace {

class Svf final : public FilterEffect {
 public:
  enum Param { kFreq, kQ, kLow, kBand, kHigh, kNumParams };

  static EffectInfo makeInfo() {
    auto level = [](const char* id, const char* name, float def) {
      return ParamSpec{id, name, -100.0f, 100.0f, def, "%", "linear", 0.0f};
    };
    return {"svf",
            "State-variable filter",
            "One filter with three outputs, mixed by the three levels: low only is a low-pass, "
            "high only a high-pass, band only a band-pass, low + high a notch. Built to have "
            "its frequency moved while playing.",
            {freqParam(1000.0f), qParam(0.707f), level("low", "Low output", 100.0f),
             level("band", "Band output", 0.0f), level("high", "High output", 0.0f)}};
  }

  Svf() : FilterEffect(makeInfo()) {}

  void prepare(double sampleRate, int, int numChannels) override {
    sampleRate_ = sampleRate;
    ramp_.setLength(filterRampSamples(sampleRate));
    state_.assign(static_cast<size_t>(std::max(0, numChannels)), State{});
    reset();
  }

  void reset() override {
    readSettings();
    ramp_.reset(targetNow());
    std::fill(state_.begin(), state_.end(), State{});
  }

  void process(float* const* ch, int numChannels, int numFrames) noexcept override {
    if (numFrames <= 0) return;
    if (readSettings()) ramp_.setTarget(targetNow());
    const int nch = std::min(numChannels, static_cast<int>(state_.size()));
    const int rampN = ramp_.rampFrames(numFrames);
    for (int c = 0; c < nch; ++c) {
      State s = state_[static_cast<size_t>(c)];
      float* x = ch[c];
      Ramp::Values v = ramp_.current();
      int i = 0;
      for (; i < rampN; ++i) {  // gliding: the gains change every sample
        ramp_.advance(v, i);
        x[i] = tick(Gains(v), s, x[i]);
      }
      const Gains steady(v);
      for (; i < numFrames; ++i) x[i] = tick(steady, s, x[i]);
      state_[static_cast<size_t>(c)] = s;
    }
    ramp_.finish(numFrames);
  }

  FilterDescription describe(double sampleRate) const override {
    return {{sectionOf(design::svfAsBiquad(design::svf(sampleRate, param(kFreq), param(kQ)),
                                           param(kLow) * 0.01, param(kBand) * 0.01,
                                           param(kHigh) * 0.01))}};
  }

 private:
  // What glides: g, k and the three mix levels.
  enum { kG, kK, kMixLow, kMixBand, kMixHigh, kNumRamped };
  using Ramp = RampSet<kNumRamped>;

  struct State {
    double ic1 = 0.0, ic2 = 0.0;  // the two integrators
  };

  struct Gains {
    double a1, a2, a3, k, low, band, high;
    explicit Gains(const Ramp::Values& v) noexcept
        : a1(1.0 / (1.0 + v[kG] * (v[kG] + v[kK]))),
          a2(v[kG] * a1),
          a3(v[kG] * a2),
          k(v[kK]),
          low(v[kMixLow]),
          band(v[kMixBand]),
          high(v[kMixHigh]) {}
  };

  static float tick(const Gains& c, State& s, float in) noexcept {
    const double v0 = in;
    const double v3 = v0 - s.ic2;
    const double v1 = c.a1 * s.ic1 + c.a2 * v3;          // band-pass (peak gain Q)
    const double v2 = s.ic2 + c.a2 * s.ic1 + c.a3 * v3;  // low-pass
    s.ic1 = 2.0 * v1 - s.ic1;
    s.ic2 = 2.0 * v2 - s.ic2;
    // Same guard as the biquad: bounded, and NaN/Inf never stays in the state.
    if (!(std::fabs(s.ic1) <= kBiquadStateLimit && std::fabs(s.ic2) <= kBiquadStateLimit)) {
      s.ic1 = clampState(s.ic1);
      s.ic2 = clampState(s.ic2);
    }
    const double bandUnity = c.k * v1;  // band-pass scaled to a 0 dB peak
    const double y = c.low * v2 + c.band * bandUnity + c.high * (v0 - bandUnity - v2);
    return std::isfinite(y) ? static_cast<float>(y) : 0.0f;
  }

  static double clampState(double v) noexcept {
    if (v > kBiquadStateLimit) return kBiquadStateLimit;
    if (v < -kBiquadStateLimit) return -kBiquadStateLimit;
    return v == v ? v : 0.0;
  }

  bool readSettings() noexcept {
    bool changed = false;
    for (int i = 0; i < kNumParams; ++i) {
      const float v = param(i);
      changed = changed || v != last_[i];
      last_[i] = v;
    }
    return changed;
  }

  Ramp::Values targetNow() const noexcept {
    const design::SvfCoeffs c = design::svf(sampleRate_, last_[kFreq], last_[kQ]);
    return {c.g, c.k, last_[kLow] * 0.01, last_[kBand] * 0.01, last_[kHigh] * 0.01};
  }

  double sampleRate_ = 48000.0;
  float last_[kNumParams] = {};
  Ramp ramp_;
  std::vector<State> state_;
};

}  // namespace

Registration svfRegistration() {
  return {Svf::makeInfo(), [] { return std::make_unique<Svf>(); }};
}

}  // namespace fx

// FIR (raw taps): 32 weights applied to the last 32 input samples.
//
//   y[n] = h0·x[n] + h1·x[n−1] + ... + h31·x[n−31]
//
// The counterpart of the raw biquad for the other big class of filters:
// only old INPUTS are used, never old outputs. With no feedback it cannot
// be unstable, and what it does to a single click is simply the taps, one
// after another. h0 = 1 and the rest 0 passes the sound through.
//
// Things to try: h0 = h1 = 0.5 (average of two samples: a gentle low-pass
// with a null at 24 kHz); h0 = 0.5, h1 = −0.5 (difference: a high-pass); a
// run of equal taps (moving average); one late tap (a feedforward comb).
//
// 32 taps at 48 kHz span 0.67 ms, so this filter can only shape the sound in
// broad strokes above about 1.5 kHz. A body impulse response is the same
// sum with a few thousand taps (M4).
#include <cmath>
#include <string>
#include <vector>

#include "effects.h"
#include "fx/biquad.h"
#include "fx/filter_effect.h"
#include "fx/fir.h"
#include "fx/smooth.h"

namespace fx {
namespace {

constexpr int kTaps = 32;

class Fir final : public FilterEffect {
 public:
  static EffectInfo makeInfo() {
    EffectInfo info{"fir", "FIR (raw taps)",
                    "32 weights applied to the last 32 input samples: "
                    "y[n] = h0·x[n] + h1·x[n−1] + ... + h31·x[n−31]. No feedback, so it is always "
                    "stable. h0 = 1 with the rest at 0 passes the sound through unchanged.",
                    {}};
    for (int k = 0; k < kTaps; ++k) {
      const std::string id = "h" + std::to_string(k);
      const std::string name = k == 0 ? "h0 (input now)"
                                      : id + " (input " + std::to_string(k) +
                                            (k == 1 ? " sample ago)" : " samples ago)");
      info.params.push_back({id, name, -2.0f, 2.0f, k == 0 ? 1.0f : 0.0f, "", "linear", 0.0f});
    }
    return info;
  }

  Fir() : FilterEffect(makeInfo()) {}

  void prepare(double sampleRate, int, int numChannels) override {
    ramp_.setLength(filterRampSamples(sampleRate));
    lines_.assign(static_cast<size_t>(std::max(0, numChannels)), FirLine{});
    for (auto& line : lines_) line.prepare(kTaps);
    reset();
  }

  void reset() override {
    readSettings();
    ramp_.reset(targetNow());
    toFloats(ramp_.current(), taps_);
    for (auto& line : lines_) line.clear();
  }

  void process(float* const* ch, int numChannels, int numFrames) noexcept override {
    if (numFrames <= 0) return;
    if (readSettings()) ramp_.setTarget(targetNow());
    const int nch = std::min(numChannels, static_cast<int>(lines_.size()));
    const int rampN = ramp_.rampFrames(numFrames);
    for (int c = 0; c < nch; ++c) {
      FirLine& line = lines_[static_cast<size_t>(c)];
      float* x = ch[c];
      int i = 0;
      if (rampN > 0) {  // gliding: the taps change every sample
        Ramp::Values v = ramp_.current();
        float h[kTaps];
        for (; i < rampN; ++i) {
          ramp_.advance(v, i);
          toFloats(v, h);
          x[i] = tick(line, h, x[i]);
        }
      }
      // Frames left after a glide means the glide ended inside this block.
      const float* h = rampN > 0 ? targetTaps_ : taps_;
      for (; i < numFrames; ++i) x[i] = tick(line, h, x[i]);
    }
    ramp_.finish(numFrames);
    if (rampN > 0) toFloats(ramp_.current(), taps_);
  }

  FilterDescription describe(double) const override {
    FilterSection s;
    s.b.resize(kTaps);
    for (int k = 0; k < kTaps; ++k) s.b[static_cast<size_t>(k)] = param(k);
    while (s.b.size() > 1 && s.b.back() == 0.0) s.b.pop_back();
    return {{std::move(s)}};
  }

 private:
  using Ramp = RampSet<kTaps>;

  static float tick(FirLine& line, const float* h, float in) noexcept {
    line.push(std::isfinite(in) ? in : 0.0f);
    return line.dot(h, kTaps);
  }

  static void toFloats(const Ramp::Values& v, float* h) noexcept {
    for (int k = 0; k < kTaps; ++k) h[k] = static_cast<float>(v[static_cast<size_t>(k)]);
  }

  bool readSettings() noexcept {
    bool changed = false;
    for (int k = 0; k < kTaps; ++k) {
      const float v = param(k);
      changed = changed || v != last_[k];
      last_[k] = v;
    }
    if (changed) {
      for (int k = 0; k < kTaps; ++k) targetTaps_[k] = std::isfinite(last_[k]) ? last_[k] : 0.0f;
    }
    return changed;
  }

  Ramp::Values targetNow() const noexcept {
    Ramp::Values v;
    for (int k = 0; k < kTaps; ++k) v[static_cast<size_t>(k)] = targetTaps_[k];
    return v;
  }

  float last_[kTaps] = {};
  float targetTaps_[kTaps] = {};
  float taps_[kTaps] = {};  // the taps in use when not gliding
  Ramp ramp_;
  std::vector<FirLine> lines_;
};

}  // namespace

Registration firRegistration() {
  return {Fir::makeInfo(), [] { return std::make_unique<Fir>(); }};
}

}  // namespace fx

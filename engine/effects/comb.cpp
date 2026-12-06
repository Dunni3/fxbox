// Comb filters: the signal plus a delayed copy of itself.
//
//   comb_ff (feedforward)   y[n] = x[n] + g·x[n − D]   copy of the INPUT, once
//   comb_fb (feedback)      y[n] = x[n] + g·y[n − D]   copy of the OUTPUT, so it repeats
//
// A delay of D samples is a different fraction of a cycle at every
// frequency. Where the copy arrives exactly in step it adds; where it
// arrives half a cycle late it cancels. That happens at evenly spaced
// frequencies, 1/delay apart (1 ms → every 1000 Hz), so the response looks
// like the teeth of a comb. The feedforward comb has rounded peaks and deep
// notches; the feedback comb has sharp peaks, and rings like a plucked
// string or a pipe at 1/delay.
//
// This is the same thing that happens by accident when the amp's sound
// arrives late next to the guitar's own acoustic sound (explainers/latency.html).
//
// The delay need not be a whole number of samples: the copy is read between
// two stored samples (linear interpolation). When the delay time changes it
// glides to the new value, which bends the pitch of the copy for a moment,
// the way a tape machine changing speed would (and the way a flanger works).
// The glide is a damped one (fx/smooth.h): the speed of a delay change is
// the pitch shift, so the speed itself must not jump.
#include <cmath>
#include <vector>

#include "effects.h"
#include "fx/biquad.h"
#include "fx/filter_effect.h"
#include "fx/smooth.h"

namespace fx {
namespace {

constexpr float kMinDelayMs = 0.05f;  // 2.4 samples at 48 kHz
constexpr float kMaxDelayMs = 50.0f;
constexpr float kMaxFeedbackPct = 98.0f;  // peaks reach 1/(1 − 0.98) = 50× (+34 dB)
constexpr double kDelayGlideSeconds = 0.05;

class Comb final : public FilterEffect {
 public:
  enum Param { kDelayMs, kAmount };

  static EffectInfo makeInfo(bool feedback) {
    const ParamSpec delay{"delay_ms", "Delay", kMinDelayMs, kMaxDelayMs, 1.0f, "ms", "log", 0.0f};
    if (feedback) {
      return {"comb_fb", "Comb (feedback)",
              "Adds a delayed copy of the output back in, so each copy is copied again. "
              "Sharp peaks every 1/delay Hz: it rings at that pitch, like a pipe or a string. "
              "Peaks are 1/(1 − feedback) loud, so turn the level down at high feedback.",
              {delay,
               {"feedback", "Feedback", -kMaxFeedbackPct, kMaxFeedbackPct, 50.0f, "%", "linear",
                0.0f}}};
    }
    return {"comb_ff", "Comb (feedforward)",
            "Adds one delayed copy of the input. Frequencies that line up with the copy get "
            "louder (up to +6 dB), those half a cycle off cancel: notches every 1/delay Hz. "
            "The hollow sound of a flanger standing still.",
            {delay, {"feedforward", "Copy level", -100.0f, 100.0f, 100.0f, "%", "linear", 0.0f}}};
  }

  explicit Comb(bool feedback) : FilterEffect(makeInfo(feedback)), feedback_(feedback) {}

  void prepare(double sampleRate, int, int numChannels) override {
    sampleRate_ = sampleRate;
    gain_.setLength(filterRampSamples(sampleRate));
    delay_.prepare(sampleRate, kDelayGlideSeconds);
    // Power-of-two length so wrapping is a mask, with room for the longest
    // delay plus the extra sample that interpolation reads.
    const auto need = static_cast<size_t>(std::ceil(kMaxDelayMs * 1e-3 * sampleRate)) + 4;
    size_t len = 16;
    while (len < need) len *= 2;
    mask_ = len - 1;
    lines_.assign(static_cast<size_t>(std::max(0, numChannels)), std::vector<float>(len, 0.0f));
    reset();
  }

  void reset() override {
    readSettings();
    delay_.reset(delaySamples(sampleRate_, delayMs_));
    gain_.reset({amount_ * 0.01});
    for (auto& line : lines_) std::fill(line.begin(), line.end(), 0.0f);
    writePos_ = 0;
  }

  void process(float* const* ch, int numChannels, int numFrames) noexcept override {
    if (numFrames <= 0 || lines_.empty()) return;
    if (readSettings()) {
      delay_.setTarget(delaySamples(sampleRate_, delayMs_));
      gain_.setTarget({amount_ * 0.01});
    }
    const int nch = std::min(numChannels, static_cast<int>(lines_.size()));
    const double maxDelay = kMaxDelayMs * 1e-3 * sampleRate_;
    const bool delayMoving = delay_.moving();
    // While the delay is on the move every sample of the block has its own
    // read position; otherwise only the samples of a level ramp do.
    const int movingN = delayMoving ? numFrames : gain_.rampFrames(numFrames);
    const int gainRampN = gain_.rampFrames(numFrames);
    DampedGlide::State delayEnd = delay_.state();
    for (int c = 0; c < nch; ++c) {
      float* line = lines_[static_cast<size_t>(c)].data();
      float* x = ch[c];
      size_t w = writePos_;
      DampedGlide::State d = delay_.state();
      GainRamp::Values g = gain_.current();
      int i = 0;
      for (; i < movingN; ++i) {
        if (i < gainRampN) gain_.advance(g, i);
        const double delay = delayMoving ? std::clamp(delay_.step(d), 1.0, maxDelay) : d.value;
        x[i] = tick(line, w, Tap(delay, g[0]), x[i]);
      }
      const Tap steady(delay_.target(), gain_.target()[0]);
      for (; i < numFrames; ++i) x[i] = tick(line, w, steady, x[i]);
      delayEnd = d;
    }
    writePos_ = (writePos_ + static_cast<size_t>(numFrames)) & mask_;
    gain_.finish(numFrames);
    if (delayMoving) delay_.commit(delayEnd, 1e-4);  // lands within 1/10000 of a sample
  }

  // As a section: the copy sits at lag D with weight g·(1 − frac) and at lag
  // D + 1 with weight g·frac, in the b list (feedforward) or, negated, in
  // the a list (feedback).
  FilterDescription describe(double sampleRate) const override {
    const double d = delaySamples(sampleRate, param(kDelayMs));
    const double g = param(kAmount) * 0.01;
    const auto whole = static_cast<size_t>(d);
    const double frac = d - static_cast<double>(whole);
    std::vector<double> poly(whole + 2, 0.0);
    poly[0] = 1.0;
    const double sign = feedback_ ? -1.0 : 1.0;
    poly[whole] += sign * g * (1.0 - frac);
    poly[whole + 1] += sign * g * frac;
    if (frac == 0.0) poly.pop_back();
    FilterSection s;
    (feedback_ ? s.a : s.b) = std::move(poly);
    return {{std::move(s)}};
  }

 private:
  using GainRamp = RampSet<1>;

  // One sample's read position, split into whole samples and the fraction.
  struct Tap {
    size_t whole;
    float frac, gain;
    Tap(double delay, double g) noexcept
        : whole(static_cast<size_t>(delay)),
          frac(static_cast<float>(delay - static_cast<double>(whole))),
          gain(static_cast<float>(g)) {}
  };

  float tick(float* line, size_t& w, const Tap& t, float in) const noexcept {
    const float newer = line[(w - t.whole) & mask_];
    const float older = line[(w - t.whole - 1) & mask_];
    const float delayed = newer + t.frac * (older - newer);
    float y = in + t.gain * delayed;
    // Same guard as the biquad: bounded, and NaN/Inf never stays in the line.
    const float limit = static_cast<float>(kBiquadStateLimit);
    if (!(std::fabs(y) <= limit)) y = y > 0.0f ? limit : (y < 0.0f ? -limit : 0.0f);
    line[w] = feedback_ ? y : (std::isfinite(in) ? in : 0.0f);
    w = (w + 1) & mask_;
    return y;
  }

  static double delaySamples(double sampleRate, double ms) noexcept {
    const double d = ms * 1e-3 * sampleRate;
    const double maxD = kMaxDelayMs * 1e-3 * sampleRate;
    if (!(d >= 1.0)) return 1.0;  // feedback needs at least one sample; also catches NaN
    return d > maxD ? maxD : d;
  }

  bool readSettings() noexcept {
    const float d = param(kDelayMs), a = param(kAmount);
    const bool changed = d != delayMs_ || a != amount_;
    delayMs_ = d, amount_ = a;
    return changed;
  }

  const bool feedback_;
  double sampleRate_ = 48000.0;
  float delayMs_ = 1.0f, amount_ = 0.0f;
  DampedGlide delay_;
  GainRamp gain_;
  std::vector<std::vector<float>> lines_;
  size_t mask_ = 0;
  size_t writePos_ = 0;
};

}  // namespace

Registration combFeedforwardRegistration() {
  return {Comb::makeInfo(false), [] { return std::make_unique<Comb>(false); }};
}
Registration combFeedbackRegistration() {
  return {Comb::makeInfo(true), [] { return std::make_unique<Comb>(true); }};
}

}  // namespace fx

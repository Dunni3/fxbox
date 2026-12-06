// One-pole and Butterworth low-pass and high-pass filters: the same shape of
// filter at different steepness.
//
//   onepole_lowpass, onepole_highpass   6 dB per octave, the gentlest slope
//   butter_lowpass, butter_highpass     6·order dB per octave, order 1 to 8
//
// A Butterworth filter of order N is N/2 biquads in series (plus a
// first-order section when N is odd), all at the same cutoff, with Qs chosen
// so that the bumps of the sharper sections exactly fill in the droop of the
// gentler ones. The result is flat up to the cutoff, −3 dB at it, then falls.
//
// The Butterworth effects always own four sections. Sections the current
// order does not need are set to pass-through and skipped.
//
// Changes while playing: the cutoff glides in octaves over 20 ms with the
// recipe re-run every 32 samples (see rbj_filters.cpp for why).
//
// A change of order fades each section to its new job over the same 20 ms.
// A section that is no longer needed is not faded towards "no filter" in a
// straight line (that line passes through filters that ring). Instead its
// feedback numbers stay put and its feedforward numbers fade until they
// equal them: b = (1, a1, a2). Top and bottom of the transfer function are
// then the same polynomial, so the section passes the sound unchanged while
// its poles never moved. A section coming into use does the same in reverse.
#include <cmath>

#include "effects.h"
#include "filter_params.h"
#include "fx/biquad.h"
#include "fx/filter_design.h"
#include "fx/filter_effect.h"
#include "fx/smooth.h"

namespace fx {
namespace {

// --- First order ---------------------------------------------------------------

class OnePole final : public FilterEffect {
 public:
  enum Param { kFreq };

  static EffectInfo makeInfo(bool high) {
    if (high) {
      return {"onepole_highpass", "One-pole high-pass",
              "The gentlest high-pass: fades out what is below the frequency at 6 dB per octave. "
              "Uses one previous input and one previous output.",
              {freqParam(80.0f)}};
    }
    return {"onepole_lowpass", "One-pole low-pass",
            "The gentlest low-pass: fades out what is above the frequency at 6 dB per octave, "
            "like a guitar's tone knob. Uses one previous input and one previous output.",
            {freqParam(5000.0f)}};
  }

  explicit OnePole(bool high) : FilterEffect(makeInfo(high)), high_(high) {}

  void prepare(double sampleRate, int, int numChannels) override {
    sampleRate_ = sampleRate;
    glide_.setLength(filterRampSamples(sampleRate));
    section_.prepare(sampleRate, numChannels);
    reset();
  }
  void reset() override {
    freq_ = param(kFreq);
    glide_.reset({std::log(static_cast<double>(freq_))});
    section_.reset(designFor(sampleRate_, freq_));
  }
  void process(float* const* ch, int numChannels, int numFrames) noexcept override {
    if (numFrames <= 0) return;
    const float f = param(kFreq);
    if (f != freq_) {
      freq_ = f;
      glide_.setTarget({std::log(static_cast<double>(f))});
    }
    forEachGlideChunk(glide_, numFrames, [&](int offset, int n, bool gliding) {
      if (gliding) {
        const double fNow = glide_.ramping() ? std::exp(glide_.current()[0]) : freq_;
        section_.setTarget(designFor(sampleRate_, fNow), n);
      }
      section_.process(ch, numChannels, offset, n);
    });
  }
  FilterDescription describe(double sampleRate) const override {
    const BiquadCoeffs c = designFor(sampleRate, param(kFreq));
    return {{FilterSection{{c.b0, c.b1}, {1.0, c.a1}}}};
  }

 private:
  BiquadCoeffs designFor(double sr, double f) const noexcept {
    return high_ ? design::onePoleHighpass(sr, f) : design::onePoleLowpass(sr, f);
  }

  const bool high_;
  double sampleRate_ = 48000.0;
  float freq_ = 1000.0f;
  RampSet<1> glide_;
  BiquadSection section_;
};

// --- Butterworth ----------------------------------------------------------------

class Butterworth final : public FilterEffect {
 public:
  enum Param { kFreq, kOrder };

  static EffectInfo makeInfo(bool high) {
    const ParamSpec order{"order", "Order (6 dB per octave each)", 1.0f,
                          static_cast<float>(design::kMaxButterworthOrder), 4.0f, "", "linear",
                          1.0f};
    if (high) {
      return {"butter_highpass", "Butterworth high-pass",
              "A steep high-pass: flat above the frequency, −3 dB at it, then 6 dB per octave "
              "for each step of order (order 4 = 24 dB per octave). Cuts rumble without "
              "thinning the low strings.",
              {freqParam(70.0f), order}};
    }
    return {"butter_lowpass", "Butterworth low-pass",
            "A steep low-pass: flat below the frequency, −3 dB at it, then 6 dB per octave "
            "for each step of order (order 4 = 24 dB per octave).",
            {freqParam(8000.0f), order}};
  }

  explicit Butterworth(bool high) : FilterEffect(makeInfo(high)), high_(high) {}

  void prepare(double sampleRate, int, int numChannels) override {
    sampleRate_ = sampleRate;
    glide_.setLength(filterRampSamples(sampleRate));
    for (auto& s : sections_) s.prepare(sampleRate, numChannels);
    reset();
  }

  void reset() override {
    freq_ = param(kFreq);
    order_ = fromOrder_ = orderOf(param(kOrder));
    glide_.reset({std::log(static_cast<double>(freq_)), 1.0});
    BiquadCoeffs c[design::kMaxButterworthSections];
    design::butterworth(sampleRate_, freq_, order_, high_, c);
    for (int i = 0; i < design::kMaxButterworthSections; ++i) sections_[i].reset(c[i]);
  }

  void process(float* const* ch, int numChannels, int numFrames) noexcept override {
    if (numFrames <= 0) return;
    const float f = param(kFreq);
    const int order = orderOf(param(kOrder));
    // A new order starts a fade from the old design; if one is still in
    // progress the new order waits for it (it is read again next block).
    const bool fading = fromOrder_ != order_;
    const bool newOrder = order != order_ && !fading;
    if (f != freq_ || newOrder) {
      freq_ = f;
      if (newOrder) {
        fromOrder_ = order_;
        order_ = order;
        Glide::Values now = glide_.current();
        now[kFade] = 0.0;
        glide_.reset(now);  // keeps the frequency where it is, restarts the fade
        // Sections coming into use start out transparent, with their new poles.
        BiquadCoeffs to[design::kMaxButterworthSections];
        const int nTo = design::butterworth(sampleRate_, std::exp(now[kLogFreq]), order_, high_, to);
        const int nFrom = sectionsFor(fromOrder_);
        for (int i = nFrom; i < nTo; ++i) sections_[i].setTarget(transparent(to[i]), 0);
      }
      glide_.setTarget({std::log(static_cast<double>(f)), 1.0});
    }
    forEachGlideChunk(glide_, numFrames, [&](int offset, int n, bool gliding) {
      if (gliding) retarget(n);
      for (auto& s : sections_) {
        if (s.isIdle()) {
          s.follow(ch, numChannels, offset, n);
        } else {
          s.process(ch, numChannels, offset, n);
        }
      }
    });
  }

  FilterDescription describe(double sampleRate) const override {
    BiquadCoeffs c[design::kMaxButterworthSections];
    const int n = design::butterworth(sampleRate, param(kFreq), orderOf(param(kOrder)), high_, c);
    FilterDescription d;
    for (int i = 0; i < n; ++i) d.sections.push_back(sectionOf(c[i]));
    return d;
  }

 private:
  // The parameter is a float (a slider may send 3.4); the order is a whole number.
  static int orderOf(float v) noexcept {
    if (!(v >= 1.0f)) return 1;  // also catches NaN
    return std::min(static_cast<int>(std::lround(v)), design::kMaxButterworthOrder);
  }

  // What glides: log(frequency), and the fade from the old order's design
  // (0) to the new one's (1).
  enum { kLogFreq, kFade };
  using Glide = RampSet<2>;

  static int sectionsFor(int order) noexcept { return (order + 1) / 2; }

  // The same poles with zeros placed exactly on top of them: no filter.
  static BiquadCoeffs transparent(const BiquadCoeffs& c) noexcept {
    return {1.0, c.a1, c.a2, c.a1, c.a2};
  }

  static BiquadCoeffs mix(const BiquadCoeffs& a, const BiquadCoeffs& b, double t) noexcept {
    return {a.b0 + t * (b.b0 - a.b0), a.b1 + t * (b.b1 - a.b1), a.b2 + t * (b.b2 - a.b2),
            a.a1 + t * (b.a1 - a.a1), a.a2 + t * (b.a2 - a.a2)};
  }

  // Point every section at the design for where the glide is now, to be
  // reached in n samples.
  void retarget(int n) noexcept {
    const bool arrived = !glide_.ramping();
    const double f = arrived ? freq_ : std::exp(glide_.current()[kLogFreq]);
    const double fade = arrived ? 1.0 : glide_.current()[kFade];
    BiquadCoeffs to[design::kMaxButterworthSections];
    const int nTo = design::butterworth(sampleRate_, f, order_, high_, to);
    if (fromOrder_ == order_) {  // only the cutoff is moving
      for (int i = 0; i < nTo; ++i) sections_[i].setTarget(to[i], n);
      return;
    }
    BiquadCoeffs from[design::kMaxButterworthSections];
    const int nFrom = design::butterworth(sampleRate_, f, fromOrder_, high_, from);
    for (int i = 0; i < std::max(nFrom, nTo); ++i) {
      BiquadCoeffs c;
      if (i < nFrom && i < nTo) {
        c = mix(from[i], to[i], fade);  // same cutoff, a different Q: close together
      } else if (i < nFrom) {
        c = mix(from[i], transparent(from[i]), fade);  // going out of use
      } else {
        c = mix(transparent(to[i]), to[i], fade);  // coming into use
      }
      sections_[i].setTarget(c, n);
    }
    if (arrived) fromOrder_ = order_;
  }

  const bool high_;
  double sampleRate_ = 48000.0;
  float freq_ = 1000.0f;
  int order_ = 4, fromOrder_ = 4;
  Glide glide_;
  BiquadSection sections_[design::kMaxButterworthSections];
};

}  // namespace

Registration onepoleLowpassRegistration() {
  return {OnePole::makeInfo(false), [] { return std::make_unique<OnePole>(false); }};
}
Registration onepoleHighpassRegistration() {
  return {OnePole::makeInfo(true), [] { return std::make_unique<OnePole>(true); }};
}
Registration butterLowpassRegistration() {
  return {Butterworth::makeInfo(false), [] { return std::make_unique<Butterworth>(false); }};
}
Registration butterHighpassRegistration() {
  return {Butterworth::makeInfo(true), [] { return std::make_unique<Butterworth>(true); }};
}

}  // namespace fx

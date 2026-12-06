// The eight second-order filter families of the RBJ Audio EQ Cookbook, one
// effect each: lowpass, highpass, bandpass, notch, peak, lowshelf, highshelf,
// allpass.
//
// Each is the same biquad (fx/biquad.h) with a different recipe
// (fx/filter_design.h) for turning frequency, Q and gain into its five
// numbers. The recipe runs on the audio thread, and only when a setting has
// changed: then the settings glide to their new values over 20 ms
// (frequency and Q in octaves, gain in dB) and the recipe is re-run every 32
// samples along the way, so a jump from 100 Hz to 10 kHz is heard as a fast
// sweep through real filters of the family. When nothing is changing no
// recipe runs at all. Any mix of old and new settings is a valid, stable
// filter of the family, so nothing needs to arrive together.
#include <cmath>

#include "effects.h"
#include "filter_params.h"
#include "fx/biquad.h"
#include "fx/filter_design.h"
#include "fx/filter_effect.h"
#include "fx/smooth.h"

namespace fx {
namespace {

enum class Family { Lowpass, Highpass, Bandpass, Notch, Peak, LowShelf, HighShelf, Allpass };

struct FamilySpec {
  Family family;
  const char* id;
  const char* name;
  const char* description;
  float defaultFreq;
  bool hasGain;
  float qMin, qMax;
};

BiquadCoeffs designFamily(Family f, double sr, double freq, double q, double gainDb) noexcept {
  switch (f) {
    case Family::Lowpass: return design::lowpass(sr, freq, q);
    case Family::Highpass: return design::highpass(sr, freq, q);
    case Family::Bandpass: return design::bandpass(sr, freq, q);
    case Family::Notch: return design::notch(sr, freq, q);
    case Family::Peak: return design::peak(sr, freq, q, gainDb);
    case Family::LowShelf: return design::lowShelf(sr, freq, q, gainDb);
    case Family::HighShelf: return design::highShelf(sr, freq, q, gainDb);
    case Family::Allpass: return design::allpass(sr, freq, q);
  }
  return {};
}

class RbjFilter final : public FilterEffect {
 public:
  enum Param { kFreq, kQ, kGain };

  static EffectInfo makeInfo(const FamilySpec& s) {
    EffectInfo info{s.id, s.name, s.description, {freqParam(s.defaultFreq), qParam(0.707f, s.qMin, s.qMax)}};
    if (s.hasGain) info.params.push_back(gainDbParam());
    return info;
  }

  explicit RbjFilter(const FamilySpec& s) : FilterEffect(makeInfo(s)), spec_(s) {}

  void prepare(double sampleRate, int, int numChannels) override {
    sampleRate_ = sampleRate;
    glide_.setLength(filterRampSamples(sampleRate));
    section_.prepare(sampleRate, numChannels);
    reset();
  }

  void reset() override {
    readSettings();
    glide_.reset(glideTarget());
    section_.reset(designFamily(spec_.family, sampleRate_, freq_, q_, gain_));
  }

  void process(float* const* ch, int numChannels, int numFrames) noexcept override {
    if (numFrames <= 0) return;
    if (readSettings()) glide_.setTarget(glideTarget());
    forEachGlideChunk(glide_, numFrames, [&](int offset, int n, bool gliding) {
      if (gliding) section_.setTarget(designAlongGlide(), n);
      section_.process(ch, numChannels, offset, n);
    });
  }

  FilterDescription describe(double sampleRate) const override {
    return {{sectionOf(designFamily(spec_.family, sampleRate, param(kFreq), param(kQ),
                                    spec_.hasGain ? param(kGain) : 0.0f))}};
  }

 private:
  // Returns true if any setting differs from the last block's.
  bool readSettings() noexcept {
    const float f = param(kFreq), q = param(kQ), g = spec_.hasGain ? param(kGain) : 0.0f;
    const bool changed = f != freq_ || q != q_ || g != gain_;
    freq_ = f, q_ = q, gain_ = g;
    return changed;
  }
  // What glides: log(frequency), log(Q), gain in dB.
  using Glide = RampSet<3>;
  Glide::Values glideTarget() const noexcept {
    return {std::log(static_cast<double>(freq_)), std::log(static_cast<double>(q_)), gain_};
  }
  // The filter for the point the glide has reached; exactly the set values
  // once it has arrived.
  BiquadCoeffs designAlongGlide() const noexcept {
    if (!glide_.ramping()) return designFamily(spec_.family, sampleRate_, freq_, q_, gain_);
    const Glide::Values& v = glide_.current();
    return designFamily(spec_.family, sampleRate_, std::exp(v[0]), std::exp(v[1]), v[2]);
  }

  const FamilySpec spec_;
  double sampleRate_ = 48000.0;
  float freq_ = 1000.0f, q_ = 0.707f, gain_ = 0.0f;
  Glide glide_;
  BiquadSection section_;
};

Registration registrationFor(const FamilySpec& s) {
  return {RbjFilter::makeInfo(s), [s] { return std::make_unique<RbjFilter>(s); }};
}

}  // namespace

Registration lowpassRegistration() {
  return registrationFor(
      {Family::Lowpass, "lowpass", "Low-pass",
       "Keeps everything below the frequency and fades out what is above it, 12 dB per octave. "
       "Takes the edge off a bright or scratchy sound. Q above 0.7 adds a bump at the cutoff.",
       5000.0f, false, 0.1f, 30.0f});
}

Registration highpassRegistration() {
  return registrationFor(
      {Family::Highpass, "highpass", "High-pass",
       "Keeps everything above the frequency and fades out what is below it, 12 dB per octave. "
       "Removes rumble, handling noise and boom below the guitar's lowest note (82 Hz).",
       80.0f, false, 0.1f, 30.0f});
}

Registration bandpassRegistration() {
  return registrationFor(
      {Family::Bandpass, "bandpass", "Band-pass",
       "Keeps a band around the frequency at full level and fades out both sides. "
       "Low Q is a wide band (telephone, small radio); high Q rings on one note.",
       1000.0f, false, 0.1f, 30.0f});
}

Registration notchRegistration() {
  return registrationFor(
      {Family::Notch, "notch", "Notch",
       "Removes one frequency completely and leaves the rest. High Q makes the cut narrow: "
       "the tool for a howling feedback note or mains hum (50/60 Hz).",
       1000.0f, false, 0.1f, 30.0f});
}

Registration peakRegistration() {
  return registrationFor(
      {Family::Peak, "peak", "Peak (bell)",
       "Boosts or cuts a band around the frequency by the gain and leaves everything else alone. "
       "One band of a parametric EQ. Low Q is broad and gentle, high Q is surgical.",
       1000.0f, true, 0.1f, 30.0f});
}

Registration lowshelfRegistration() {
  return registrationFor(
      {Family::LowShelf, "lowshelf", "Low shelf",
       "Raises or lowers everything below the frequency by the gain, like a bass knob. "
       "Q 0.7 is the steepest step without a bump.",
       200.0f, true, 0.1f, 4.0f});
}

Registration highshelfRegistration() {
  return registrationFor(
      {Family::HighShelf, "highshelf", "High shelf",
       "Raises or lowers everything above the frequency by the gain, like a treble knob. "
       "Q 0.7 is the steepest step without a bump.",
       4000.0f, true, 0.1f, 4.0f});
}

Registration allpassRegistration() {
  return registrationFor(
      {Family::Allpass, "allpass", "All-pass",
       "Leaves every frequency at its level and only shifts timing (phase) around the frequency. "
       "No audible change alone; it is the building block of phasers.",
       1000.0f, false, 0.1f, 30.0f});
}

}  // namespace fx

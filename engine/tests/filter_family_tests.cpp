// Frequency-response facts for each filter effect, measured on the audio it
// produces: an impulse goes through process(), and the gain at a frequency
// is read off the result. What is checked is what a textbook says the
// filter must do (−3 dB at a Butterworth cutoff, the set gain at the centre
// of a peak, notches of a comb 1/delay apart), not our own formulas.
#include <cmath>
#include <vector>

#include "filter_test_util.h"
#include "fx/biquad.h"
#include "fx/filter_design.h"

using namespace ft;
namespace design = fx::design;

namespace {

constexpr double kMinus3 = -3.0103;  // 10·log10(1/2): half the power
constexpr double kOctave = 6.0206;   // 20·log10(2): a doubling of amplitude

// The two frequencies where an analog band of quality Q around f0 is 3 dB down.
std::pair<double, double> bandEdges(double f0, double q) {
  const double half = 1.0 / (2.0 * q);
  const double root = std::sqrt(1.0 + half * half);
  return {f0 * (root - half), f0 * (root + half)};
}

double maxAbsDiff(const std::vector<float>& a, const std::vector<float>& b) {
  double worst = 0.0;
  for (size_t i = 0; i < a.size(); ++i) {
    worst = std::max(worst, static_cast<double>(std::fabs(a[i] - b[i])));
  }
  return worst;
}

}  // namespace

// --- Cookbook families ---------------------------------------------------------

TEST(lowpass_is_flat_then_minus_3_db_then_12_db_per_octave) {
  const Measured m = measure("lowpass", {{"freq_hz", 200.0f}, {"q", 0.70710678f}});
  CHECK_NEAR(m.dbAt(0.0), 0.0, 0.001);
  CHECK_NEAR(m.dbAt(20.0), 0.0, 0.01);
  CHECK_NEAR(m.dbAt(200.0), kMinus3, 0.01);
  CHECK_NEAR(m.dbAt(3200.0) - m.dbAt(1600.0), -2.0 * kOctave, 0.3);
  CHECK(m.dbAt(20000.0) < -80.0);
}

TEST(lowpass_q_is_the_gain_at_the_cutoff) {
  for (float q : {0.5f, 1.0f, 4.0f, 10.0f}) {
    const Measured m = measure("lowpass", {{"freq_hz", 1000.0f}, {"q", q}});
    CHECK_NEAR(m.dbAt(1000.0), db(q), 0.01);
    CHECK_NEAR(m.dbAt(0.0), 0.0, 0.001);
  }
}

TEST(highpass_mirrors_the_lowpass) {
  const Measured m = measure("highpass", {{"freq_hz", 2000.0f}, {"q", 0.70710678f}});
  CHECK(m.dbAt(0.0) < -120.0);  // nothing at all gets through at 0 Hz
  CHECK_NEAR(m.dbAt(2000.0), kMinus3, 0.01);
  CHECK_NEAR(m.dbAt(250.0) - m.dbAt(125.0), 2.0 * kOctave, 0.05);
  CHECK_NEAR(m.dbAt(20000.0), 0.0, 0.01);
  CHECK_NEAR(m.dbAt(24000.0), 0.0, 0.001);
}

TEST(bandpass_is_unity_at_the_centre_and_q_sets_the_width) {
  const Measured m = measure("bandpass", {{"freq_hz", 1000.0f}, {"q", 4.0f}});
  CHECK_NEAR(m.dbAt(1000.0), 0.0, 0.001);
  const auto [lo, hi] = bandEdges(1000.0, 4.0);  // 882.8 Hz and 1132.8 Hz
  CHECK_NEAR(m.dbAt(lo), kMinus3, 0.1);
  CHECK_NEAR(m.dbAt(hi), kMinus3, 0.1);
  CHECK_NEAR(hi - lo, 1000.0 / 4.0, 1e-6);  // bandwidth = centre / Q
  CHECK(m.dbAt(20.0) < -40.0);
  CHECK(m.dbAt(20000.0) < -30.0);
}

TEST(notch_removes_the_centre_and_nothing_else) {
  const Measured m = measure("notch", {{"freq_hz", 1000.0f}, {"q", 4.0f}});
  CHECK(m.dbAt(1000.0) < -80.0);
  const auto [lo, hi] = bandEdges(1000.0, 4.0);
  CHECK_NEAR(m.dbAt(lo), kMinus3, 0.1);
  CHECK_NEAR(m.dbAt(hi), kMinus3, 0.1);
  CHECK_NEAR(m.dbAt(0.0), 0.0, 0.001);
  CHECK_NEAR(m.dbAt(100.0), 0.0, 0.05);
  CHECK_NEAR(m.dbAt(10000.0), 0.0, 0.05);
}

TEST(allpass_changes_only_the_phase) {
  const Measured m = measure("allpass", {{"freq_hz", 1000.0f}, {"q", 2.0f}});
  for (double f : {0.0, 20.0, 300.0, 900.0, 1000.0, 1100.0, 5000.0, 20000.0}) {
    CHECK_NEAR(m.dbAt(f), 0.0, 0.001);
  }
  // Half a cycle late at the centre, in step far below, a full cycle far above.
  CHECK_NEAR(std::fabs(std::arg(m.at(1000.0))), kPi, 0.001);
  CHECK_NEAR(std::arg(m.at(5.0)), 0.0, 0.01);
  CHECK_NEAR(std::arg(m.at(23990.0)), 0.0, 0.01);  // −360°, which reads as 0
  CHECK(std::arg(m.at(900.0)) < 0.0 && std::arg(m.at(900.0)) > -kPi);  // lagging, on the way
}

TEST(peak_has_the_set_gain_at_the_centre_and_unity_far_away) {
  for (float gain : {9.0f, -12.0f, 24.0f, -24.0f}) {
    const Measured m = measure("peak", {{"freq_hz", 1000.0f}, {"q", 2.0f}, {"gain_db", gain}});
    CHECK_NEAR(m.dbAt(1000.0), gain, 0.01);
    CHECK_NEAR(m.dbAt(0.0), 0.0, 0.001);
    CHECK_NEAR(m.dbAt(20.0), 0.0, 0.05);
    CHECK_NEAR(m.dbAt(24000.0), 0.0, 0.001);
  }
  // Gain 0 is no filter at all.
  const Measured flat = measure("peak", {{"freq_hz", 1000.0f}, {"q", 2.0f}, {"gain_db", 0.0f}});
  for (double f : {50.0, 1000.0, 9000.0}) CHECK_NEAR(flat.dbAt(f), 0.0, 1e-6);
}

// The cookbook's reason for its definition of Q: a boost followed by an equal
// cut, same frequency and Q, leaves the sound exactly as it was.
TEST(peak_boost_then_equal_cut_cancels) {
  auto boost = makeEffect("peak", {{"freq_hz", 800.0f}, {"q", 3.0f}, {"gain_db", 12.0f}});
  auto cut = makeEffect("peak", {{"freq_hz", 800.0f}, {"q", 3.0f}, {"gain_db", -12.0f}});
  boost->prepare(kSr, 128, 1);
  cut->prepare(kSr, 128, 1);
  const std::vector<float> in = whiteNoise(20000, 21);
  std::vector<float> out = in;
  run(*boost, out);
  run(*cut, out);
  CHECK(maxAbsDiff(in, out) < 1e-5);
}

TEST(lowshelf_moves_the_lows_by_the_gain_and_leaves_the_highs) {
  for (float gain : {6.0f, -9.0f, 24.0f}) {
    const Measured m =
        measure("lowshelf", {{"freq_hz", 300.0f}, {"q", 0.70710678f}, {"gain_db", gain}});
    CHECK_NEAR(m.dbAt(0.0), gain, 0.001);
    CHECK_NEAR(m.dbAt(300.0), gain / 2.0, 0.01);  // halfway at the shelf frequency
    CHECK_NEAR(m.dbAt(24000.0), 0.0, 0.001);
    CHECK_NEAR(m.dbAt(15000.0), 0.0, 0.05);
    // S = 1: one smooth step, no bump on either side.
    double prev = m.dbAt(10.0);
    for (double f = 12.0; f < 20000.0; f *= 1.2) {
      const double g = m.dbAt(f);
      CHECK(gain > 0 ? g <= prev + 1e-4 : g >= prev - 1e-4);
      prev = g;
    }
  }
}

TEST(highshelf_moves_the_highs_by_the_gain_and_leaves_the_lows) {
  for (float gain : {6.0f, -9.0f, 24.0f}) {
    const Measured m =
        measure("highshelf", {{"freq_hz", 4000.0f}, {"q", 0.70710678f}, {"gain_db", gain}});
    CHECK_NEAR(m.dbAt(24000.0), gain, 0.001);
    CHECK_NEAR(m.dbAt(4000.0), gain / 2.0, 0.01);
    CHECK_NEAR(m.dbAt(0.0), 0.0, 0.001);
    CHECK_NEAR(m.dbAt(100.0), 0.0, 0.05);
  }
}

// --- First order and Butterworth -------------------------------------------------

TEST(onepole_lowpass_falls_6_db_per_octave) {
  const Measured m = measure("onepole_lowpass", {{"freq_hz", 100.0f}});
  CHECK_NEAR(m.dbAt(0.0), 0.0, 0.001);
  CHECK_NEAR(m.dbAt(100.0), kMinus3, 0.01);
  CHECK_NEAR(m.dbAt(3200.0) - m.dbAt(1600.0), -kOctave, 0.15);
}

TEST(onepole_highpass_rises_6_db_per_octave) {
  const Measured m = measure("onepole_highpass", {{"freq_hz", 2000.0f}});
  CHECK(m.dbAt(0.0) < -120.0);
  CHECK_NEAR(m.dbAt(2000.0), kMinus3, 0.01);
  CHECK_NEAR(m.dbAt(62.5) - m.dbAt(31.25), kOctave, 0.02);
  CHECK_NEAR(m.dbAt(24000.0), 0.0, 0.001);
}

// At the same frequency the one-pole low-pass and high-pass are two halves
// of the signal: add them and the input comes back.
TEST(onepole_lowpass_plus_highpass_is_the_input) {
  for (float f : {50.0f, 700.0f, 9000.0f}) {
    const Measured lo = measure("onepole_lowpass", {{"freq_hz", f}}, 8192);
    const Measured hi = measure("onepole_highpass", {{"freq_hz", f}}, 8192);
    for (size_t i = 0; i < lo.h.size(); ++i) {
      CHECK_NEAR(lo.h[i] + hi.h[i], i == 0 ? 1.0 : 0.0, 1e-6);
    }
  }
}

TEST(butterworth_q_values_match_the_textbook_table) {
  CHECK_NEAR(design::butterworthQ(2, 0), 0.70710678, 1e-8);
  CHECK_NEAR(design::butterworthQ(3, 0), 1.0, 1e-12);
  CHECK_NEAR(design::butterworthQ(4, 1), 0.54119610, 1e-8);
  CHECK_NEAR(design::butterworthQ(4, 0), 1.30656296, 1e-8);
  CHECK_NEAR(design::butterworthQ(6, 2), 0.51763809, 1e-8);
  CHECK_NEAR(design::butterworthQ(6, 1), 0.70710678, 1e-8);
  CHECK_NEAR(design::butterworthQ(6, 0), 1.93185165, 1e-8);
  CHECK_NEAR(design::butterworthQ(8, 0), 2.56291545, 1e-8);
}

// The Butterworth response in closed form: gain² = 1 / (1 + (f/fc)^(2·order)).
// Our filters are that analog response with the frequency axis squeezed by
// the bilinear transform, f → tan(pi·f/fs), which leaves the cutoff in place.
TEST(butterworth_is_minus_3_db_at_the_cutoff_and_follows_the_textbook_curve) {
  for (const char* id : {"butter_lowpass", "butter_highpass"}) {
    const bool high = std::string(id) == "butter_highpass";
    for (int order = 1; order <= 8; ++order) {
      const double fc = 1000.0;
      const Measured m =
          measure(id, {{"freq_hz", static_cast<float>(fc)}, {"order", static_cast<float>(order)}});
      CHECK_NEAR(m.dbAt(fc), kMinus3, 0.01);
      CHECK_NEAR(m.dbAt(high ? 24000.0 : 0.0), 0.0, 0.001);
      for (double f : {250.0, 500.0, 800.0, 1000.0, 1250.0, 2000.0, 4000.0}) {
        double ratio = std::tan(kPi * f / kSr) / std::tan(kPi * fc / kSr);
        if (high) ratio = 1.0 / ratio;
        const double expected = -10.0 * std::log10(1.0 + std::pow(ratio, 2.0 * order));
        if (expected > -100.0) CHECK_NEAR(m.dbAt(f), expected, 0.02);
      }
    }
  }
}

TEST(butterworth_slope_is_6_db_per_octave_per_order) {
  for (int order = 1; order <= 8; ++order) {
    // Far from the cutoff, where the slope has settled, from the filter the
    // effect describes (at −200 dB an impulse response is all rounding noise).
    auto lp = makeEffect("butter_lowpass", {{"freq_hz", 20.0f}, {"order", static_cast<float>(order)}});
    const auto dl = described(*lp);
    CHECK(dl.sections.size() == static_cast<size_t>((order + 1) / 2));
    CHECK_NEAR(describedDb(dl, 640.0) - describedDb(dl, 320.0), -kOctave * order, 0.03 * order);
    auto hp = makeEffect("butter_highpass", {{"freq_hz", 8000.0f}, {"order", static_cast<float>(order)}});
    const auto dh = described(*hp);
    CHECK_NEAR(describedDb(dh, 250.0) - describedDb(dh, 125.0), kOctave * order, 0.03 * order);
    // And never a bump: the low-pass only goes down as frequency goes up.
    double prev = describedDb(dl, 1.0);
    for (double f = 1.2; f < 24000.0; f *= 1.1) {
      const double g = describedDb(dl, f);
      CHECK(g <= prev + 1e-9);
      prev = g;
    }
  }
}

TEST(butterworth_order_is_rounded_to_a_whole_number) {
  const Measured a = measure("butter_lowpass", {{"freq_hz", 500.0f}, {"order", 3.4f}}, 8192);
  const Measured b = measure("butter_lowpass", {{"freq_hz", 500.0f}, {"order", 3.0f}}, 8192);
  CHECK(maxAbsDiff(a.h, b.h) == 0.0);
  CHECK_NEAR(a.dbAt(2000.0) - a.dbAt(1000.0), -3.0 * kOctave, 1.0);
}

TEST(butterworth_order_1_is_the_onepole) {
  const Measured a = measure("butter_highpass", {{"freq_hz", 120.0f}, {"order", 1.0f}}, 8192);
  const Measured b = measure("onepole_highpass", {{"freq_hz", 120.0f}}, 8192);
  CHECK(maxAbsDiff(a.h, b.h) == 0.0);
}

// --- State-variable filter -------------------------------------------------------

TEST(svf_recipe_equals_the_cookbook_filters) {
  auto same = [](const fx::BiquadCoeffs& a, const fx::BiquadCoeffs& b) {
    return std::fabs(a.b0 - b.b0) < 1e-12 && std::fabs(a.b1 - b.b1) < 1e-12 &&
           std::fabs(a.b2 - b.b2) < 1e-12 && std::fabs(a.a1 - b.a1) < 1e-12 &&
           std::fabs(a.a2 - b.a2) < 1e-12;
  };
  for (double f : {30.0, 440.0, 3000.0, 15000.0})
    for (double q : {0.3, 0.707, 5.0, 25.0}) {
      const design::SvfCoeffs c = design::svf(kSr, f, q);
      CHECK(same(design::svfAsBiquad(c, 1, 0, 0), design::lowpass(kSr, f, q)));
      CHECK(same(design::svfAsBiquad(c, 0, 1, 0), design::bandpass(kSr, f, q)));
      CHECK(same(design::svfAsBiquad(c, 0, 0, 1), design::highpass(kSr, f, q)));
      CHECK(same(design::svfAsBiquad(c, 1, 0, 1), design::notch(kSr, f, q)));
    }
}

TEST(svf_outputs_sound_like_the_biquad_families) {
  const struct {
    const char* family;
    float low, band, high;
  } cases[] = {{"lowpass", 100, 0, 0}, {"bandpass", 0, 100, 0}, {"highpass", 0, 0, 100},
               {"notch", 100, 0, 100}};
  for (const auto& c : cases)
    for (float f : {150.0f, 1000.0f, 7000.0f})
      for (float q : {0.707f, 6.0f}) {
        const Measured svf = measure(
            "svf", {{"freq_hz", f}, {"q", q}, {"low", c.low}, {"band", c.band}, {"high", c.high}});
        const Measured ref = measure(c.family, {{"freq_hz", f}, {"q", q}});
        CHECK(maxAbsDiff(svf.h, ref.h) < 2e-6);
      }
}

TEST(svf_three_outputs_add_up_to_the_input) {
  auto e = makeEffect("svf", {{"freq_hz", 900.0f}, {"q", 3.0f}, {"low", 100.0f}, {"band", 100.0f},
                              {"high", 100.0f}});
  e->prepare(kSr, 128, 1);
  const std::vector<float> in = whiteNoise(10000, 31);
  std::vector<float> out = in;
  run(*e, out);
  CHECK(maxAbsDiff(in, out) < 1e-6);
}

// The reason to have it: the cutoff can jump around as fast as it likes, at
// high resonance, and the filter neither blows up nor needs a reset.
TEST(svf_survives_the_cutoff_changing_every_block) {
  auto e = makeEffect("svf", {{"q", 30.0f}, {"low", 0.0f}, {"band", 100.0f}});
  e->prepare(kSr, 32, 1);
  std::vector<float> y = whiteNoise(96000, 32, 0.5f);
  std::mt19937 rng(33);
  std::uniform_real_distribution<double> pos(0.0, 1.0);
  const int freq = e->paramIndex("freq_hz");
  for (size_t start = 0; start < y.size(); start += 32) {
    e->setParam(freq, paramAt(e->info().params[static_cast<size_t>(freq)], pos(rng)));
    float* p = y.data() + start;
    e->process(&p, 1, 32);
  }
  CHECK(allFinite(y));
  CHECK(peakAbs(y) < 4.0);  // band output is unity at its peak; some overshoot while moving
}

// --- Comb filters ----------------------------------------------------------------

TEST(comb_ff_peaks_and_notches_are_one_over_delay_apart) {
  // 1 ms = 48 samples: peaks every 1000 Hz, notches halfway between.
  const Measured m = measure("comb_ff", {{"delay_ms", 1.0f}, {"feedforward", 100.0f}}, 4096);
  for (int k = 0; k < 10; ++k) {
    CHECK_NEAR(m.dbAt(1000.0 * k), kOctave, 0.001);  // copy in step: twice as loud
    CHECK(m.dbAt(1000.0 * k + 500.0) < -120.0);       // copy half a cycle late: gone
  }
  // The impulse response is just the click and its one copy.
  for (size_t i = 0; i < m.h.size(); ++i) CHECK(m.h[i] == ((i == 0 || i == 48) ? 1.0f : 0.0f));

  // Half the delay, twice the spacing.
  const Measured half = measure("comb_ff", {{"delay_ms", 0.5f}, {"feedforward", 100.0f}}, 4096);
  CHECK_NEAR(half.dbAt(2000.0), kOctave, 0.001);
  CHECK(half.dbAt(1000.0) < -120.0);

  // A quieter copy: shallower teeth, 1 ± 0.5.
  const Measured soft = measure("comb_ff", {{"delay_ms", 1.0f}, {"feedforward", 50.0f}}, 4096);
  CHECK_NEAR(soft.dbAt(1000.0), db(1.5), 0.001);
  CHECK_NEAR(soft.dbAt(500.0), db(0.5), 0.001);

  // A flipped copy swaps peaks and notches.
  const Measured neg = measure("comb_ff", {{"delay_ms", 1.0f}, {"feedforward", -100.0f}}, 4096);
  CHECK(neg.dbAt(1000.0) < -120.0);
  CHECK_NEAR(neg.dbAt(500.0), kOctave, 0.001);
}

TEST(comb_fb_rings_at_one_over_delay) {
  const Measured m = measure("comb_fb", {{"delay_ms", 1.0f}, {"feedback", 50.0f}}, 8192);
  // Copies of copies: the click comes back every 48 samples, half as loud each time.
  for (size_t i = 0; i < 2000; ++i) {
    const double expected = i % 48 == 0 ? std::pow(0.5, static_cast<double>(i / 48)) : 0.0;
    CHECK_NEAR(m.h[i], expected, 1e-7);
  }
  for (int k = 0; k < 10; ++k) {
    CHECK_NEAR(m.dbAt(1000.0 * k), db(1.0 / (1.0 - 0.5)), 0.001);          // peak: 1/(1 − g)
    CHECK_NEAR(m.dbAt(1000.0 * k + 500.0), db(1.0 / (1.0 + 0.5)), 0.001);  // dip: 1/(1 + g)
  }
  // More feedback: taller, narrower peaks.
  const Measured sharp = measure("comb_fb", {{"delay_ms", 1.0f}, {"feedback", 90.0f}}, 1 << 15);
  CHECK_NEAR(sharp.dbAt(3000.0), db(1.0 / (1.0 - 0.9)), 0.01);
  CHECK(sharp.dbAt(3050.0) < sharp.dbAt(3000.0) - 9.0);
}

// A delay that is not a whole number of samples is read between two stored
// samples. The peaks still sit at multiples of 1/delay.
TEST(comb_delay_between_samples_still_tunes_the_teeth) {
  // 1/220 Hz = 4.5454 ms = 218.18 samples: a comb tuned to the A string's octave.
  const float delayMs = 1000.0f / 220.0f;
  const Measured m = measure("comb_fb", {{"delay_ms", delayMs}, {"feedback", 80.0f}}, 1 << 16);
  for (int k = 1; k <= 4; ++k) {
    const double f = 220.0 * k;
    CHECK(m.dbAt(f) > m.dbAt(f - 6.0));
    CHECK(m.dbAt(f) > m.dbAt(f + 6.0));
    CHECK(m.dbAt(f) > 12.0);
  }
}

// --- FIR ---------------------------------------------------------------------------

TEST(fir_default_passes_audio_through_unchanged) {
  auto e = makeEffect("fir");
  e->prepare(kSr, 128, 1);
  const std::vector<float> in = whiteNoise(5000, 41);
  std::vector<float> out = in;
  run(*e, out);
  for (size_t i = 0; i < in.size(); ++i) CHECK(out[i] == in[i]);
}

TEST(fir_impulse_response_is_the_taps) {
  Params p;
  std::vector<float> taps(32);
  for (int k = 0; k < 32; ++k) {
    taps[static_cast<size_t>(k)] = static_cast<float>(std::sin(0.7 * k + 0.3) / (1.0 + 0.2 * k));
    p.push_back({"h" + std::to_string(k), taps[static_cast<size_t>(k)]});
  }
  const Measured m = measure("fir", p, 256);
  for (size_t i = 0; i < m.h.size(); ++i) CHECK(m.h[i] == (i < 32 ? taps[i] : 0.0f));
}

TEST(fir_two_tap_average_and_difference) {
  // (x[n] + x[n−1]) / 2: gain cos(pi·f/fs). Nothing left at 24 kHz.
  const Measured avg = measure("fir", {{"h0", 0.5f}, {"h1", 0.5f}}, 256);
  CHECK_NEAR(avg.dbAt(0.0), 0.0, 1e-6);
  CHECK_NEAR(avg.dbAt(12000.0), kMinus3, 0.001);
  CHECK(avg.dbAt(24000.0) < -120.0);
  // (x[n] − x[n−1]) / 2: the mirror image, a high-pass.
  const Measured diff = measure("fir", {{"h0", 0.5f}, {"h1", -0.5f}}, 256);
  CHECK(diff.dbAt(0.0) < -120.0);
  CHECK_NEAR(diff.dbAt(12000.0), kMinus3, 0.001);
  CHECK_NEAR(diff.dbAt(24000.0), 0.0, 1e-6);
}

TEST(fir_moving_average_has_evenly_spaced_nulls) {
  Params p;
  for (int k = 0; k < 8; ++k) p.push_back({"h" + std::to_string(k), 0.125f});
  const Measured m = measure("fir", p, 256);
  CHECK_NEAR(m.dbAt(0.0), 0.0, 1e-6);
  for (int k = 1; k <= 4; ++k) CHECK(m.dbAt(6000.0 * k) < -120.0);  // fs / 8 apart
  CHECK(m.dbAt(3000.0) < -3.0 && m.dbAt(3000.0) > -5.0);
}

// --- The float-precision limit of the raw biquad ----------------------------------
//
// The raw biquad's five numbers travel as 32-bit floats. For low, sharp
// filters a1 is within a hair of −2 and a2 of 1, and what matters is how far
// they are from those values. These tests measure how much the rounding
// moves the response, so the limit is a known number rather than a worry.
// The recipe effects (peak, notch, ...) compute in double and are exact.

namespace {

fx::BiquadCoeffs roundedToFloat(const fx::BiquadCoeffs& c) {
  return {static_cast<float>(c.b0), static_cast<float>(c.b1), static_cast<float>(c.b2),
          static_cast<float>(c.a1), static_cast<float>(c.a2)};
}

// Largest difference in dB between the exact and float-rounded filters,
// over ±1.5 octaves around f0, wherever the exact response is above −60 dB.
double worstFloatErrorDb(const fx::BiquadCoeffs& exact, double f0) {
  const fx::BiquadCoeffs rounded = roundedToFloat(exact);
  double worst = 0.0;
  for (double f = f0 / 2.83; f < f0 * 2.83; f *= 1.002) {
    const double e = fx::biquadGainDb(exact, kSr, f);
    if (e > -60.0) worst = std::max(worst, std::fabs(fx::biquadGainDb(rounded, kSr, f) - e));
  }
  return worst;
}

}  // namespace

TEST(biquad_float_parameters_are_accurate_enough_in_the_guitar_range) {
  // Bells and low-passes from the low E (82 Hz) up: well under 0.1 dB.
  for (double f0 : {82.0, 110.0, 250.0, 1000.0, 5000.0})
    for (double q : {0.707, 2.0, 10.0}) {
      CHECK(worstFloatErrorDb(design::peak(kSr, f0, q, 12.0), f0) < 0.05);
      CHECK(worstFloatErrorDb(design::peak(kSr, f0, q, -12.0), f0) < 0.05);
      CHECK(worstFloatErrorDb(design::lowpass(kSr, f0, q), f0) < 0.05);
      CHECK(biquadIsStable(roundedToFloat(design::peak(kSr, f0, q, 12.0))));
    }
  // Lower and sharper it gets worse, but every rounded filter is still stable.
  CHECK(worstFloatErrorDb(design::peak(kSr, 50.0, 10.0, 12.0), 50.0) < 0.2);
  CHECK(worstFloatErrorDb(design::highpass(kSr, 20.0, 0.707), 20.0) < 0.5);
  for (double f0 : {20.0, 30.0, 50.0})
    for (double q : {0.707, 10.0, 30.0}) {
      CHECK(biquadIsStable(roundedToFloat(design::highpass(kSr, f0, q))));
      CHECK(biquadIsStable(roundedToFloat(design::notch(kSr, f0, q))));
    }
}

// Where float parameters do fall short: a narrow notch on mains hum. The
// exact filter removes 50 Hz completely; with rounded numbers the zero
// misses, and the hum is only turned down. Use the `notch` effect for this,
// not the raw biquad.
TEST(biquad_float_parameters_limit_a_narrow_low_notch) {
  const fx::BiquadCoeffs exact = design::notch(kSr, 50.0, 30.0);
  CHECK(fx::biquadGainDb(exact, kSr, 50.0) < -150.0);
  const double roundedDepth = fx::biquadGainDb(roundedToFloat(exact), kSr, 50.0);
  CHECK(roundedDepth > -60.0);  // no longer a true null...
  CHECK(roundedDepth < -6.0);   // ...but still a cut
  const Measured viaRecipe = measure("notch", {{"freq_hz", 50.0f}, {"q", 30.0f}}, 1 << 18);
  CHECK(viaRecipe.dbAt(50.0) < -80.0);
}

// Tests for the filter effects. Run with the other tests:
//   ctest --test-dir build --output-on-failure     (or ./build/fxfiltertests)
//
// Every claim is checked on audio the effect produced (an impulse response or
// a rendered sine), not on the formulas that designed it.
#include <cmath>
#include <vector>

#include "filter_test_util.h"
#include "fx/biquad.h"
#include "fx/denormals.h"

using namespace ft;

namespace {

Params rawParams(const fx::BiquadCoeffs& c) {
  return {{"b0", static_cast<float>(c.b0)},
          {"b1", static_cast<float>(c.b1)},
          {"b2", static_cast<float>(c.b2)},
          {"a1", static_cast<float>(c.a1)},
          {"a2", static_cast<float>(c.a2)}};
}

// The coefficients exactly as a float parameter stores them.
fx::BiquadCoeffs asFloats(const fx::BiquadCoeffs& c) {
  return {static_cast<float>(c.b0), static_cast<float>(c.b1), static_cast<float>(c.b2),
          static_cast<float>(c.a1), static_cast<float>(c.a2)};
}

// A second-order low-pass, written out here from the RBJ cookbook so the raw
// biquad's tests do not depend on fx/filter_design.h.
fx::BiquadCoeffs cookbookLowpass(double f0, double q) {
  const double w0 = 2.0 * kPi * f0 / kSr;
  const double alpha = std::sin(w0) / (2.0 * q);
  const double a0 = 1.0 + alpha;
  return {(1.0 - std::cos(w0)) / 2.0 / a0, (1.0 - std::cos(w0)) / a0,
          (1.0 - std::cos(w0)) / 2.0 / a0, -2.0 * std::cos(w0) / a0, (1.0 - alpha) / a0};
}

}  // namespace

// --- The raw biquad ----------------------------------------------------------

TEST(biquad_default_passes_audio_through_unchanged) {
  auto e = makeEffect("biquad");
  e->prepare(kSr, 128, 1);
  const std::vector<float> in = whiteNoise(5000, 1);
  std::vector<float> out = in;
  run(*e, out, 128);
  for (size_t i = 0; i < in.size(); ++i) CHECK(out[i] == in[i]);  // bit for bit
}

TEST(biquad_computes_the_difference_equation) {
  const fx::BiquadCoeffs c = asFloats({0.3, -0.4, 0.25, -1.2, 0.72});
  CHECK(fx::biquadIsStable(c));
  auto e = makeEffect("biquad", rawParams(c));
  e->prepare(kSr, 64, 1);
  const std::vector<float> in = whiteNoise(4000, 2);
  std::vector<float> out = in;
  run(*e, out, 64);
  double x1 = 0, x2 = 0, y1 = 0, y2 = 0;
  for (size_t n = 0; n < in.size(); ++n) {
    const double x = in[n];
    const double y = c.b0 * x + c.b1 * x1 + c.b2 * x2 - c.a1 * y1 - c.a2 * y2;
    CHECK_NEAR(out[n], y, 1e-6);
    x2 = x1, x1 = x, y2 = y1, y1 = y;
  }
}

TEST(biquad_measured_response_matches_the_five_numbers) {
  for (const fx::BiquadCoeffs& design :
       {cookbookLowpass(1000.0, 0.707), cookbookLowpass(200.0, 4.0),
        fx::BiquadCoeffs{0.5, 0.5, 0.0, 0.0, 0.0}, fx::BiquadCoeffs{1.0, -1.8, 0.9, -1.5, 0.8}}) {
    const fx::BiquadCoeffs c = asFloats(design);
    auto e = makeEffect("biquad", rawParams(c));
    const std::vector<float> h = impulseResponse(*e, 1 << 15);
    for (double f : {30.0, 100.0, 200.0, 440.0, 1000.0, 3000.0, 8000.0, 16000.0, 23000.0}) {
      // Compared as complex gains, so the phase is checked too. The absolute
      // term is the float rounding noise of a 32768-sample impulse response.
      const std::complex<double> expected = fx::biquadResponse(c, 2.0 * kPi * f / kSr);
      CHECK(std::abs(dftAt(h, f) - expected) <= 1e-5 + 1e-4 * std::abs(expected));
    }
  }
}

TEST(biquad_stability_triangle) {
  CHECK(fx::biquadIsStable({1, 0, 0, 0, 0}));
  CHECK(fx::biquadIsStable({1, 0, 0, -1.9, 0.95}));
  CHECK(fx::biquadIsStable({1, 0, 0, 1.9, 0.95}));
  CHECK(!fx::biquadIsStable({1, 0, 0, -2.0, 1.0}));   // the corner itself
  CHECK(!fx::biquadIsStable({1, 0, 0, 0.0, 1.0}));    // top edge: rings forever
  CHECK(!fx::biquadIsStable({1, 0, 0, 0.0, -1.0}));   // bottom tip
  CHECK(!fx::biquadIsStable({1, 0, 0, -1.9, 0.89}));  // just left of the left edge
  // The triangle agrees with the poles: roots of z² + a1·z + a2 inside the circle.
  std::mt19937 rng(5);
  std::uniform_real_distribution<double> da1(-2.2, 2.2), da2(-1.2, 1.2);
  for (int i = 0; i < 20000; ++i) {
    const double a1 = da1(rng), a2 = da2(rng);
    const std::complex<double> disc = std::sqrt(std::complex<double>(a1 * a1 - 4.0 * a2));
    const double r = std::max(std::abs((-a1 + disc) / 2.0), std::abs((-a1 - disc) / 2.0));
    if (std::fabs(r - 1.0) < 1e-9) continue;
    CHECK(fx::biquadIsStable({1, 0, 0, a1, a2}) == (r < 1.0));
  }
}

// Every corner of the parameter box, and a grid inside it, on loud noise:
// the output is always finite and never above the state limit.
TEST(biquad_whole_parameter_range_stays_bounded) {
  const float bs[] = {-32.0f, 0.0f, 1.0f, 32.0f};
  const float a1s[] = {-2.0f, -1.0f, 0.0f, 1.99f, 2.0f};
  const float a2s[] = {-1.0f, -0.5f, 0.0f, 0.999f, 1.0f};
  const std::vector<float> in = whiteNoise(4096, 3, 1.0f);
  for (float b0 : bs)
    for (float b1 : bs)
      for (float a1 : a1s)
        for (float a2 : a2s) {
          auto e = makeEffect("biquad", {{"b0", b0}, {"b1", b1}, {"b2", b0}, {"a1", a1}, {"a2", a2}});
          e->prepare(kSr, 256, 1);
          std::vector<float> out = in;
          run(*e, out, 256);
          CHECK(allFinite(out));
          CHECK(peakAbs(out) <= fx::kBiquadStateLimit);
        }
}

TEST(biquad_unstable_setting_recovers_by_itself) {
  auto e = makeEffect("biquad", {{"a1", -2.0f}, {"a2", 1.0f}});  // double pole on the circle
  e->prepare(kSr, 128, 1);
  const std::vector<float> in = whiteNoise(48000, 4, 0.25f);
  std::vector<float> out = in;
  run(*e, out, 128, 0, 24000);
  CHECK(peakAbs(out) > 10.0);  // it did run away, up to the limit
  CHECK(peakAbs(out) <= fx::kBiquadStateLimit);
  setParams(*e, {{"a1", 0.0f}, {"a2", 0.0f}});  // back to pass-through, no reset()
  run(*e, out, 128, 24000);
  CHECK(allFinite(out));
  // Two blocks to adopt the set, 20 ms to glide there, then exactly the input.
  for (size_t i = 24000 + 2 * 128 + 960 + 2; i < out.size(); ++i) CHECK(out[i] == in[i]);
}

TEST(biquad_recovers_from_nan_and_inf_input) {
  const fx::BiquadCoeffs c = asFloats(cookbookLowpass(2000.0, 0.707));
  auto e = makeEffect("biquad", rawParams(c));
  e->prepare(kSr, 128, 1);
  std::vector<float> x = sine(220.0, 9600);
  x[1000] = std::nanf("");
  x[2000] = INFINITY;
  x[2001] = -INFINITY;
  run(*e, x, 128);
  CHECK(allFinite(x));
  CHECK(peakAbs(x, 4800) < 0.26);  // settled back to the plain filtered sine
  CHECK(peakAbs(x, 4800) > 0.24);
}

// Sliders: a ringing sine, and a new set of five numbers. The waveform must
// bend, not jump.
TEST(biquad_coefficient_change_does_not_click) {
  const double steadyKink = 0.25 * std::pow(2.0 * kPi * 220.0 / kSr, 2.0);  // of the sine itself
  const fx::BiquadCoeffs sets[] = {
      {0.25, 0, 0, 0, 0},                          // quieter
      asFloats(cookbookLowpass(300.0, 0.707)),     // darker
      {1, 0, 0, 0, 0},                             // back to pass-through
      asFloats(cookbookLowpass(5000.0, 8.0)),      // resonant
      {-1, 0, 0, 0, 0},                            // polarity flipped
  };
  auto e = makeEffect("biquad");
  e->prepare(kSr, 128, 1);
  std::vector<float> y = sine(220.0, 48000);
  size_t pos = 0;
  for (const auto& c : sets) {
    setParams(*e, rawParams(c));
    run(*e, y, 128, pos, pos + 9600);
    pos += 9600;
  }
  CHECK(allFinite(y));
  // A hard switch between these settings kinks the wave by 0.1 or more.
  CHECK(maxKink(y) < 20.0 * steadyKink);
  CHECK(maxKink(y) < 0.005);
}

// The five numbers of one move arriving in two different blocks. Going from a
// 200 Hz low-pass to a 100 Hz one, the half-written set (new a1, old a2) is
// outside the stable triangle: its pole is at about 1.04, which would grow
// the signal a hundredfold within one block.
TEST(biquad_half_written_set_is_never_used) {
  const fx::BiquadCoeffs from = asFloats(cookbookLowpass(200.0, 0.707));
  const fx::BiquadCoeffs to = asFloats(cookbookLowpass(100.0, 0.707));
  CHECK(fx::biquadIsStable(from) && fx::biquadIsStable(to));
  CHECK(!fx::biquadIsStable({to.b0, to.b1, to.b2, to.a1, from.a2}));

  auto e = makeEffect("biquad", rawParams(from));
  e->prepare(kSr, 128, 1);
  std::vector<float> y = sine(110.0, 48000);
  run(*e, y, 128, 0, 9600);
  setParams(*e, {{"b0", static_cast<float>(to.b0)},
                 {"b1", static_cast<float>(to.b1)},
                 {"b2", static_cast<float>(to.b2)},
                 {"a1", static_cast<float>(to.a1)}});
  run(*e, y, 128, 9600, 9600 + 128);  // one block sees the half-written set
  setParams(*e, {{"a2", static_cast<float>(to.a2)}});
  run(*e, y, 128, 9600 + 128);
  CHECK(allFinite(y));
  CHECK(peakAbs(y) < 0.26);  // never louder than the sine that went in
  CHECK(maxKink(y) < 0.001);
  // And it ends up as the 100 Hz filter: a 110 Hz sine is about 4 dB down.
  const double expected = 0.25 * std::abs(fx::biquadResponse(to, 2.0 * kPi * 110.0 / kSr));
  CHECK_NEAR(peakAbs(y, 40000), expected, 0.002);
}

// A slider held in motion changes the value every block. The effect must not
// wait forever for the value to settle.
TEST(biquad_follows_a_value_that_changes_every_block) {
  auto e = makeEffect("biquad");
  e->prepare(kSr, 128, 1);
  std::vector<float> y(48000, 1.0f);
  const int b0 = e->paramIndex("b0");
  for (size_t start = 0; start < y.size(); start += 128) {
    e->setParam(b0, 1.0f - 0.9f * static_cast<float>(start) / static_cast<float>(y.size()));
    float* p = y.data() + start;
    e->process(&p, 1, 128);
  }
  CHECK(y[24000] < 0.62 && y[24000] > 0.5);  // tracking, a few blocks behind
  CHECK(y.back() < 0.15);
  CHECK(maxKink(y) < 1e-4);
}

TEST(biquad_tail_never_goes_denormal) {
  const fx::ScopedFlushDenormals ftz;
  // A very slow decay: poles at radius 0.9995.
  auto e = makeEffect("biquad", {{"a1", -1.998f}, {"a2", 0.999f}, {"b0", 0.001f}});
  e->prepare(kSr, 128, 1);
  std::vector<float> x(48000 * 8, 0.0f);
  x[0] = 1.0f;
  run(*e, x, 128);
  int subnormals = 0;
  for (float v : x) subnormals += std::fpclassify(v) == FP_SUBNORMAL;
  CHECK(subnormals == 0);
  CHECK(x.back() == 0.0f);
}

TEST(biquad_is_block_size_invariant) {
  const fx::BiquadCoeffs c = asFloats(cookbookLowpass(700.0, 3.0));
  const std::vector<float> in = whiteNoise(20000, 9);
  std::vector<float> ref = in;
  {
    auto e = makeEffect("biquad", rawParams(c));
    e->prepare(kSr, 64, 1);
    run(*e, ref, 64);
  }
  for (int block : {1, 7, 32, 128, 256, 1000}) {
    auto e = makeEffect("biquad", rawParams(c));
    e->prepare(kSr, block, 1);
    std::vector<float> out = in;
    run(*e, out, block);
    for (size_t i = 0; i < in.size(); ++i) CHECK(out[i] == ref[i]);
  }
}

int main() { return runAll(); }

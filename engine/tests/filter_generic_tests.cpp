// Checks that every filter effect must pass, run over the whole registry so
// a new filter is covered the day it is registered:
//
//   - it is the filter it says it is (measured response = described response)
//   - it is stable and bounded over its whole parameter range
//   - moving its parameters while audio runs does not click
//   - process() never allocates or frees memory
//   - its tail decays to exact zero, never through denormal numbers
//   - its output does not depend on the block size
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <new>
#include <random>
#include <string>
#include <vector>

#include "filter_test_util.h"
#include "fx/biquad.h"
#include <nlohmann/json.hpp>

#include "fx/denormals.h"
#include "fx/filter_design.h"
#include "fx/filter_effect.h"
#include "fx/preset.h"
#include "fx/response.h"

using namespace ft;

// --- Allocation counter ----------------------------------------------------------
// Replaces the global allocator for this test program. While g_watchAllocs is
// set, every new and delete is counted; the tests set it around process().
// They are kept out of line: when GCC inlines a replaced operator new it sees
// malloc() feeding operator delete and warns about a mismatch that is not one.

namespace {
std::atomic<bool> g_watchAllocs{false};
std::atomic<long> g_allocEvents{0};
}  // namespace

[[gnu::noinline]] void* operator new(std::size_t size) {
  if (g_watchAllocs.load(std::memory_order_relaxed)) g_allocEvents.fetch_add(1);
  if (void* p = std::malloc(size ? size : 1)) return p;
  throw std::bad_alloc();
}
[[gnu::noinline]] void operator delete(void* p) noexcept {
  if (p && g_watchAllocs.load(std::memory_order_relaxed)) g_allocEvents.fetch_add(1);
  std::free(p);
}
[[gnu::noinline]] void operator delete(void* p, std::size_t) noexcept {
  if (p && g_watchAllocs.load(std::memory_order_relaxed)) g_allocEvents.fetch_add(1);
  std::free(p);
}

namespace {

bool isFilter(const fx::Registration& reg) {
  const auto e = reg.make();
  return dynamic_cast<const fx::FilterEffect*>(e.get()) != nullptr;
}

// A random setting anywhere in the effect's parameter box (log-scaled
// parameters are drawn evenly in octaves), with the corners well represented.
void randomize(fx::Effect& e, std::mt19937& rng) {
  std::uniform_real_distribution<double> pos(-0.15, 1.15);  // overshoot: clamps to the ends
  for (int i = 0; i < e.numParams(); ++i) {
    e.setParam(i, paramAt(e.info().params[static_cast<size_t>(i)], pos(rng)));
  }
}

// A random setting whose impulse response has died away within about a
// second, so a 65536-sample measurement captures all of it.
void randomizeFastDecay(fx::Effect& e, std::mt19937& rng) {
  std::uniform_real_distribution<double> pos(0.0, 1.0);
  if (e.info().id == "biquad") {
    // Poles drawn inside the circle (radius up to 0.98), zeros anywhere near it.
    auto pair = [&](double maxRadius, double& c1, double& c2) {
      const double r = maxRadius * std::sqrt(pos(rng)), theta = kPi * pos(rng);
      c1 = -2.0 * r * std::cos(theta);
      c2 = r * r;
    };
    double b1, b2, a1, a2;
    pair(1.3, b1, b2);
    pair(0.98, a1, a2);
    const double g = 0.2 + pos(rng);
    setParams(e, {{"b0", static_cast<float>(g)}, {"b1", static_cast<float>(g * b1)},
                  {"b2", static_cast<float>(g * b2)}, {"a1", static_cast<float>(a1)},
                  {"a2", static_cast<float>(a2)}});
    return;
  }
  for (int i = 0; i < e.numParams(); ++i) {
    const fx::ParamSpec& spec = e.info().params[static_cast<size_t>(i)];
    float v = paramAt(spec, pos(rng));
    if (spec.id == "freq_hz") v = static_cast<float>(60.0 * std::pow(300.0, pos(rng)));
    if (spec.id == "q") v = static_cast<float>(0.3 * std::pow(8.0 / 0.3, pos(rng)));
    if (spec.id == "delay_ms") v = static_cast<float>(0.05 * std::pow(200.0, pos(rng)));
    if (spec.id == "feedback") v = static_cast<float>(-90.0 + 180.0 * pos(rng));
    e.setParam(i, std::clamp(v, spec.min, spec.max));
  }
}

std::string settingsOf(const fx::Effect& e) {
  std::string s = e.info().id + " {";
  for (int i = 0; i < e.numParams(); ++i) {
    s += (i ? ", " : "") + e.info().params[static_cast<size_t>(i)].id + "=" +
         std::to_string(e.getParam(i));
  }
  return s + "}";
}

}  // namespace

TEST(all_filter_effects_are_registered) {
  for (const char* id :
       {"biquad", "lowpass", "highpass", "bandpass", "notch", "peak", "lowshelf", "highshelf",
        "allpass", "onepole_lowpass", "onepole_highpass", "butter_lowpass", "butter_highpass",
        "svf", "comb_ff", "comb_fb", "fir"}) {
    const fx::Registration* reg = fx::findEffect(id);
    CHECK(reg != nullptr);
    if (reg) CHECK(isFilter(*reg));
  }
}

// Each effect's defaults are a valid, stable setting, and frequencies get a
// logarithmic slider.
TEST(filter_catalog_hints) {
  const auto catalog = fx::effectCatalogJson();
  for (const auto& e : catalog["effects"]) {
    for (const auto& p : e["params"]) {
      CHECK(p.contains("scale") && p.contains("step"));
      const std::string scale = p["scale"];
      CHECK(scale == "linear" || scale == "log");
      if (scale == "log") CHECK(p["min"].get<float>() > 0.0f);
      if (p["unit"] == "Hz") CHECK(scale == "log");
      if (p["id"] == "order") CHECK(p["step"].get<float>() == 1.0f);
    }
  }
  for (const auto& reg : fx::registry()) {
    if (!isFilter(reg)) continue;
    const auto e = reg.make();
    CHECK(fx::isStable(described(*e)));
  }
}

// What comes out of process() is the filter describe() reports: gain and
// phase, at 24 frequencies, for 25 random settings of every filter.
TEST(every_filter_is_the_filter_it_describes) {
  std::mt19937 rng(101);
  for (const auto& reg : fx::registry()) {
    if (!isFilter(reg)) continue;
    for (int trial = 0; trial < 25; ++trial) {
      auto e = reg.make();
      if (trial > 0) randomizeFastDecay(*e, rng);  // trial 0: the defaults
      const fx::FilterDescription d = described(*e);
      const std::vector<float> h = impulseResponse(*e, 1 << 16);
      double worst = 0.0;
      for (int i = 0; i < 24; ++i) {
        const double f = 25.0 * std::pow(900.0, i / 23.0);  // 25 Hz to 22.5 kHz
        const std::complex<double> expected = fx::responseAt(d, 2.0 * kPi * f / kSr);
        worst = std::max(worst, std::abs(dftAt(h, f) - expected) /
                                    std::max(1.0, std::abs(expected)));
      }
      if (worst > 2e-4) std::fprintf(stderr, "  %s: off by %g\n", settingsOf(*e).c_str(), worst);
      CHECK(worst <= 2e-4);
    }
  }
}

// 300 random settings per filter, corners included: the described filter is
// stable, loud noise through it stays finite and bounded, and after the
// noise stops the output dies away instead of sustaining itself.
TEST(every_filter_is_stable_over_its_whole_parameter_range) {
  std::mt19937 rng(202);
  const std::vector<float> burst = whiteNoise(4800, 7, 1.0f);
  for (const auto& reg : fx::registry()) {
    if (!isFilter(reg) || reg.info.id == "biquad") continue;  // the raw biquad may be unstable by design
    for (int trial = 0; trial < 300; ++trial) {
      auto e = reg.make();
      randomize(*e, rng);
      const bool stable = fx::isStable(described(*e));
      e->prepare(kSr, 256, 1);
      std::vector<float> y(4800 + 96000, 0.0f);
      std::copy(burst.begin(), burst.end(), y.begin());
      run(*e, y, 256);
      const double excited = peakAbs(y);
      const double tail = peakAbs(y, y.size() - 4800);
      const bool ok = stable && allFinite(y) && excited <= fx::kBiquadStateLimit + 1e-3 &&
                      tail < 0.9 * excited;
      if (!ok) {
        std::fprintf(stderr, "  %s: stable=%d peak=%g tail=%g\n", settingsOf(*e).c_str(), stable,
                     excited, tail);
      }
      CHECK(ok);
    }
  }
}

// Every recipe, fed nonsense and other sample rates, still returns a finite,
// stable filter.
TEST(recipes_never_return_an_unstable_or_non_finite_filter) {
  namespace design = fx::design;
  const double nan = std::nan("");
  auto ok = [](const fx::BiquadCoeffs& c) {
    return std::isfinite(c.b0) && std::isfinite(c.b1) && std::isfinite(c.b2) &&
           fx::biquadIsStable(c);
  };
  for (double sr : {8000.0, 44100.0, 48000.0, 96000.0, 192000.0})
    for (double f : {nan, -5.0, 0.0, 1e-3, 20.0, 82.4, 1000.0, 20000.0, 24000.0, 1e9})
      for (double q : {nan, -1.0, 0.0, 0.1, 0.707, 30.0, 1e9})
        for (double g : {nan, -1e9, -24.0, 0.0, 24.0, 1e9}) {
          CHECK(ok(design::lowpass(sr, f, q)));
          CHECK(ok(design::highpass(sr, f, q)));
          CHECK(ok(design::bandpass(sr, f, q)));
          CHECK(ok(design::notch(sr, f, q)));
          CHECK(ok(design::allpass(sr, f, q)));
          CHECK(ok(design::peak(sr, f, q, g)));
          CHECK(ok(design::lowShelf(sr, f, q, g)));
          CHECK(ok(design::highShelf(sr, f, q, g)));
          CHECK(ok(design::onePoleLowpass(sr, f)));
          CHECK(ok(design::onePoleHighpass(sr, f)));
          CHECK(ok(design::svfAsBiquad(design::svf(sr, f, q), 1.0, 0.0, 0.0)));
          for (int order : {-3, 1, 2, 5, 8, 99}) {
            fx::BiquadCoeffs c[design::kMaxButterworthSections];
            const int n = design::butterworth(sr, f, order, g > 0, c);
            CHECK(n >= 1 && n <= design::kMaxButterworthSections);
            for (const auto& section : c) CHECK(ok(section));
          }
        }
}

namespace {

// Where a slider at position t puts a parameter. With `gentle` set, the
// resonant settings are kept moderate (Q up to 2, feedback up to ±30 %).
// A strongly resonant filter rings at its own frequency whenever anything
// about it changes, and a feedback comb whose delay moves shifts the pitch
// of whatever is still going round its loop. Both are the filter working,
// not a click, and at high frequencies they would swamp the click
// measurement below.
float sliderValue(const fx::ParamSpec& spec, double t, bool gentle) {
  float v = paramAt(spec, t);
  if (gentle && spec.id == "q") v = std::min(v, 2.0f);
  if (gentle && spec.id == "feedback") v = std::clamp(v, -30.0f, 30.0f);
  return v;
}

// Plays a steady 220 Hz sine through the effect while its parameters are
// moved the way sliders move them.
//   phase 1 (2 s): every parameter glides back and forth, updated every block
//   phase 2 (2 s): the same, updated 30 times a second (a throttled slider)
//   phase 3 (2 s): every 100 ms each parameter jumps to a random place,
//                  often one of its ends
//   then, if `settle`: back to the defaults for 2 s
std::vector<float> playWhileMoving(fx::Effect& e, unsigned seed, bool gentle, bool settle) {
  const int block = 128;
  e.prepare(kSr, block, 1);
  std::vector<float> y = sine(220.0, (settle ? 8 : 6) * 48000);
  std::mt19937 rng(seed);
  std::uniform_real_distribution<double> pos(-0.3, 1.3);
  const auto& specs = e.info().params;
  auto glide = [&](double seconds) {
    for (int i = 0; i < e.numParams(); ++i) {
      const double period = 0.7 + 0.31 * i;  // each parameter at its own speed
      const double phase = std::fmod(seconds / period, 1.0);
      const double t = phase < 0.5 ? 2.0 * phase : 2.0 - 2.0 * phase;
      e.setParam(i, sliderValue(specs[static_cast<size_t>(i)], t, gentle));
    }
  };
  for (size_t start = 0; start < y.size(); start += block) {
    const double seconds = static_cast<double>(start) / kSr;
    const size_t blockIndex = start / block;
    if (seconds < 2.0) {
      glide(seconds);
    } else if (seconds < 4.0) {
      if (blockIndex % 12 == 0) glide(seconds);
    } else if (seconds < 6.0) {
      if (blockIndex % 37 == 0) {
        for (int i = 0; i < e.numParams(); ++i) {
          e.setParam(i, sliderValue(specs[static_cast<size_t>(i)], pos(rng), gentle));
        }
      }
    } else {
      for (int i = 0; i < e.numParams(); ++i) e.setParam(i, specs[static_cast<size_t>(i)].def);
    }
    float* p = y.data() + start;
    e.process(&p, 1, block);
  }
  return y;
}

}  // namespace

// The worst kink in the output, relative to the output's peak. A pure 220 Hz
// sine scores 0.0008; a click the size of the signal scores about 1. With
// the smoothing switched off, 43 of these 48 sweeps score between 0.25 and
// 3.9; with it on, the worst is 0.009.
//
// The raw biquad is left out: its random settings include unstable ones,
// which are loud by design. Its own smoothing tests are in filter_tests.cpp.
TEST(moving_any_parameter_while_playing_does_not_click) {
  for (const auto& reg : fx::registry()) {
    if (!isFilter(reg) || reg.info.id == "biquad") continue;
    for (unsigned seed : {1u, 2u, 3u}) {
      auto e = reg.make();
      const std::vector<float> y = playWhileMoving(*e, seed, true, false);
      // From 10 ms in: the sine switching on at sample 0 is itself a kink.
      const double kink = allFinite(y) ? maxKink(y, 480) / std::max(peakAbs(y), 0.25) : 1e9;
      if (std::getenv("FX_TEST_VERBOSE")) {
        std::printf("    sweep kink %-18s seed %u: %.5f\n", reg.info.id.c_str(), seed, kink);
      }
      if (kink > 0.02) std::fprintf(stderr, "  %s seed %u: kink %g\n", reg.info.id.c_str(), seed, kink);
      CHECK(kink <= 0.02);
    }
  }
}

// The same sliders over the whole range, sharpest resonances included: the
// output stays finite and bounded however the settings are thrown around,
// and afterwards the effect is exactly the filter a fresh copy would be,
// with nothing left over from the abuse.
TEST(wild_parameter_changes_leave_no_damage) {
  for (const auto& reg : fx::registry()) {
    if (!isFilter(reg) || reg.info.id == "biquad") continue;
    for (unsigned seed : {11u, 12u}) {
      auto e = reg.make();
      const std::vector<float> y = playWhileMoving(*e, seed, false, true);
      CHECK(allFinite(y));
      CHECK(peakAbs(y) <= fx::kBiquadStateLimit + 1e-3);
      auto fresh = reg.make();
      fresh->prepare(kSr, 128, 1);
      std::vector<float> ref = sine(220.0, 8 * 48000);
      run(*fresh, ref, 128);
      double worst = 0.0;
      for (size_t i = y.size() - 9600; i < y.size(); ++i) {
        worst = std::max(worst, static_cast<double>(std::fabs(y[i] - ref[i])));
      }
      if (worst > 1e-4) std::fprintf(stderr, "  %s seed %u: %g from a fresh copy\n", reg.info.id.c_str(), seed, worst);
      CHECK(worst <= 1e-4);
    }
  }
}

// The audio-path rule that can be checked by machine: no memory allocation
// or release inside process(), in steady state, while gliding, and in the
// block where a setting changes.
TEST(process_never_allocates) {
  std::mt19937 rng(303);
  for (const auto& reg : fx::registry()) {
    auto e = reg.make();
    e->prepare(kSr, 256, 2);
    std::vector<float> left = whiteNoise(256, 5), right = whiteNoise(256, 6);
    float* ptrs[2] = {left.data(), right.data()};
    std::uniform_real_distribution<double> pos(0.0, 1.0);
    std::vector<float> next(static_cast<size_t>(e->numParams()));
    long events = 0;
    for (int b = 0; b < 400; ++b) {
      if (b % 5 == 0) {
        for (int i = 0; i < e->numParams(); ++i) {
          e->setParam(i, paramAt(e->info().params[static_cast<size_t>(i)], pos(rng)));
        }
      }
      const int n = b % 7 == 0 ? 1 + b % 200 : 256;
      g_allocEvents = 0;
      g_watchAllocs = true;
      e->process(ptrs, 2, n);
      g_watchAllocs = false;
      events += g_allocEvents;
      for (int i = 0; i < 256; ++i) left[static_cast<size_t>(i)] = right[static_cast<size_t>(i)] = 0.1f;
    }
    if (events) std::fprintf(stderr, "  %s: %ld allocations or frees in process()\n", reg.info.id.c_str(), events);
    CHECK(events == 0);
  }
}

// With flush-to-zero on (as in every audio thread), a filter's tail reaches
// exact zero and never passes a denormal number downstream.
TEST(filter_tails_never_go_denormal) {
  const fx::ScopedFlushDenormals ftz;
  std::mt19937 rng(404);
  for (const auto& reg : fx::registry()) {
    if (!isFilter(reg) || reg.info.id == "biquad") continue;
    for (int trial = 0; trial < 4; ++trial) {
      auto e = reg.make();
      if (trial > 0) randomizeFastDecay(*e, rng);
      e->prepare(kSr, 128, 1);
      std::vector<float> y(48000 * 6, 0.0f);
      for (int i = 0; i < 480; ++i) y[static_cast<size_t>(i)] = i % 2 ? 0.9f : -0.7f;
      y[481] = 1.0f;
      run(*e, y, 128);
      long subnormals = 0;
      for (float v : y) subnormals += std::fpclassify(v) == FP_SUBNORMAL;
      if (subnormals || y.back() != 0.0f) {
        std::fprintf(stderr, "  %s: %ld subnormals, last sample %g\n", settingsOf(*e).c_str(),
                     subnormals, static_cast<double>(y.back()));
      }
      CHECK(subnormals == 0);
      CHECK(y.back() == 0.0f);
    }
  }
}

// Bit-for-bit the same output at any block size, so profiling can choose the
// buffer without changing the sound.
TEST(every_filter_is_block_size_invariant) {
  std::mt19937 rng(505);
  const std::vector<float> in = whiteNoise(12000, 12);
  for (const auto& reg : fx::registry()) {
    if (!isFilter(reg)) continue;
    for (int trial = 0; trial < 3; ++trial) {
      auto proto = reg.make();
      if (trial > 0) randomizeFastDecay(*proto, rng);
      auto render = [&](int block) {
        auto e = reg.make();
        for (int i = 0; i < e->numParams(); ++i) e->setParam(i, proto->getParam(i));
        e->prepare(kSr, block, 1);
        std::vector<float> out = in;
        run(*e, out, block);
        return out;
      };
      const std::vector<float> ref = render(64);
      for (int block : {1, 7, 32, 128, 256, 1000}) {
        const std::vector<float> got = render(block);
        bool same = true;
        for (size_t i = 0; i < in.size(); ++i) same = same && got[i] == ref[i];
        if (!same) std::fprintf(stderr, "  %s differs at block %d\n", settingsOf(*proto).c_str(), block);
        CHECK(same);
      }
    }
  }
}

// Two channels are filtered independently and identically.
TEST(filters_treat_every_channel_the_same) {
  for (const auto& reg : fx::registry()) {
    if (!isFilter(reg)) continue;
    auto e = reg.make();
    e->prepare(kSr, 128, 2);
    std::vector<float> a = whiteNoise(4096, 13), b = a, silent(4096, 0.0f);
    for (size_t start = 0; start < a.size(); start += 128) {
      float* ptrs[2] = {a.data() + start, silent.data() + start};
      e->process(ptrs, 2, 128);
    }
    auto mono = reg.make();
    mono->prepare(kSr, 128, 1);
    run(*mono, b, 128);
    bool same = true;
    for (size_t i = 0; i < a.size(); ++i) same = same && a[i] == b[i] && silent[i] == 0.0f;
    CHECK(same);
  }
}

// --- fxrender --response -----------------------------------------------------------

// For every preset that is made only of filters, the curve computed from the
// coefficients and the curve measured through process() agree.
TEST(response_described_and_measured_agree_for_filter_presets) {
  const char* presets[] = {
      R"({"format": 1, "name": "eq", "chain": [
            {"effect": "butter_highpass", "params": {"freq_hz": 60, "order": 2}},
            {"effect": "lowshelf", "params": {"freq_hz": 120, "gain_db": 2}},
            {"effect": "peak", "params": {"freq_hz": 250, "q": 1.4, "gain_db": -3}},
            {"effect": "peak", "params": {"freq_hz": 2200, "q": 1.5, "gain_db": -3}},
            {"effect": "highshelf", "params": {"freq_hz": 8000, "gain_db": 3}}]})",
      R"({"format": 1, "name": "comb", "chain": [
            {"effect": "comb_fb", "params": {"delay_ms": 9.0909, "feedback": 85}}]})",
      R"({"format": 1, "name": "mixed", "chain": [
            {"effect": "svf", "params": {"freq_hz": 700, "q": 3, "low": 50, "band": 100, "high": -20}},
            {"effect": "fir", "params": {"h0": 0.5, "h1": 0.3, "h5": -0.2}},
            {"effect": "biquad", "params": {"b0": 0.5, "b1": 0.5}}]})",
  };
  for (const char* text : presets) {
    fx::ResponseOptions o;
    o.points = 64;
    const auto r = fx::responseJson(fx::parsePresetString(text), o);
    CHECK(r["described"].get<bool>());
    CHECK(r["measured"]["complete"].get<bool>());
    CHECK(r["freq_hz"].size() == 64);
    CHECK_NEAR(r["freq_hz"][0].get<double>(), 20.0, 1e-9);
    CHECK_NEAR(r["freq_hz"][63].get<double>(), 20000.0, 1e-6);
    for (size_t i = 0; i < 64; ++i) {
      const double described = r["gain_db"][i], measured = r["measured"]["gain_db"][i];
      if (described > -80.0) CHECK_NEAR(measured, described, 0.01);
    }
    for (const auto& e : r["chain"]) CHECK(e["stable"].get<bool>());
  }
}

TEST(response_lists_coefficients_and_writes_long_sections_sparsely) {
  fx::ResponseOptions o;
  o.points = 4;
  o.measure = false;
  const auto peak = fx::responseJson(
      fx::parsePresetString(R"({"format": 1, "name": "p", "chain": [
          {"effect": "peak", "params": {"freq_hz": 1000, "q": 2, "gain_db": 6}}]})"), o);
  const fx::BiquadCoeffs c = fx::design::peak(48000.0, 1000.0, 2.0, 6.0);
  const auto& section = peak["chain"][0]["sections"][0];
  CHECK_NEAR(section["b"][0].get<double>(), c.b0, 1e-9);
  CHECK_NEAR(section["b"][2].get<double>(), c.b2, 1e-9);
  CHECK_NEAR(section["a"][1].get<double>(), c.a1, 1e-9);
  CHECK(section["a"][0].get<double>() == 1.0);
  CHECK(peak["chain"][0]["params"]["gain_db"].get<double>() == 6.0);
  CHECK(!peak.contains("measured"));

  const auto comb = fx::responseJson(
      fx::parsePresetString(R"({"format": 1, "name": "c", "chain": [
          {"effect": "comb_ff", "params": {"delay_ms": 10, "feedforward": 50}}]})"), o);
  const auto& cs = comb["chain"][0]["sections"][0];
  CHECK(cs["b_length"].get<int>() == 481);
  CHECK(cs["b_sparse"].size() == 2);
  CHECK(cs["b_sparse"][1][0].get<int>() == 480);
  CHECK_NEAR(cs["b_sparse"][1][1].get<double>(), 0.5, 1e-9);
}

// A chain with an effect that is not a filter has no described curve, but is
// still measured. An unstable raw biquad is reported as such.
TEST(response_handles_non_filters_and_unstable_settings) {
  fx::ResponseOptions o;
  o.points = 8;
  o.maxSeconds = 2.0;
  const auto r = fx::responseJson(
      fx::parsePresetString(R"({"format": 1, "name": "g", "chain": [
          {"effect": "gain", "params": {"gain_db": -6}}, {"effect": "lowpass"}]})"), o);
  CHECK(!r["described"].get<bool>());
  CHECK(r["gain_db"].is_null());
  CHECK(!r["chain"][0]["described"].get<bool>());
  CHECK(r["chain"][1]["described"].get<bool>());
  CHECK_NEAR(r["measured"]["gain_db"][0].get<double>(), -6.0, 0.01);

  const auto u = fx::responseJson(
      fx::parsePresetString(R"({"format": 1, "name": "u", "chain": [
          {"effect": "biquad", "params": {"a1": -2, "a2": 1}}]})"), o);
  CHECK(!u["chain"][0]["stable"].get<bool>());
  CHECK(!u["measured"]["complete"].get<bool>());
}

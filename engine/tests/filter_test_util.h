// Shared helpers for the filter tests: the tiny test runner (same shape as
// tests.cpp), signal generators, and measurements taken from the audio an
// effect actually produces (not from its formulas).
#pragma once

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstdio>
#include <memory>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include "fx/effect.h"
#include "fx/filter_effect.h"
#include "fx/registry.h"

namespace ft {

// --- Minimal test runner ---------------------------------------------------

inline int g_failures = 0;

struct TestCase {
  const char* name;
  void (*fn)();
};
inline std::vector<TestCase>& allTests() {
  static std::vector<TestCase> t;
  return t;
}
struct Registrar {
  Registrar(const char* name, void (*fn)()) { allTests().push_back({name, fn}); }
};

inline int runAll() {
  int failedTests = 0;
  for (const auto& t : allTests()) {
    const int before = g_failures;
    t.fn();
    const bool ok = g_failures == before;
    failedTests += !ok;
    std::printf("%s  %s\n", ok ? "pass" : "FAIL", t.name);
  }
  std::printf("\n%zu tests, %d failed\n", allTests().size(), failedTests);
  return failedTests == 0 ? 0 : 1;
}

}  // namespace ft

#define TEST(name)                                    \
  static void name();                                 \
  static const ft::Registrar reg_##name(#name, name); \
  static void name()

#define CHECK(cond)                                                                   \
  do {                                                                                \
    if (!(cond)) {                                                                    \
      std::fprintf(stderr, "  %s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #cond); \
      ++ft::g_failures;                                                               \
    }                                                                                 \
  } while (0)

#define CHECK_NEAR(a, b, tol)                                                        \
  do {                                                                               \
    const double a_ = (a), b_ = (b);                                                 \
    if (!(std::fabs(a_ - b_) <= (tol))) {                                            \
      std::fprintf(stderr, "  %s:%d: %s = %.9g, expected %.9g (tol %g)\n", __FILE__, \
                   __LINE__, #a, a_, b_, static_cast<double>(tol));                  \
      ++ft::g_failures;                                                              \
    }                                                                                \
  } while (0)

namespace ft {

constexpr double kSr = 48000.0;
constexpr double kPi = 3.14159265358979323846;

using Params = std::vector<std::pair<std::string, float>>;

inline std::unique_ptr<fx::Effect> makeEffect(const std::string& id, const Params& params = {}) {
  const fx::Registration* reg = fx::findEffect(id);
  if (!reg) {
    std::fprintf(stderr, "  no effect '%s'\n", id.c_str());
    ++g_failures;
    return nullptr;
  }
  auto e = reg->make();
  for (const auto& [k, v] : params) {
    const int idx = e->paramIndex(k);
    if (idx < 0) {
      std::fprintf(stderr, "  effect '%s' has no param '%s'\n", id.c_str(), k.c_str());
      ++g_failures;
      continue;
    }
    e->setParam(idx, v);
  }
  return e;
}

inline void setParams(fx::Effect& e, const Params& params) {
  for (const auto& [k, v] : params) e.setParam(e.paramIndex(k), v);
}

// Process a mono signal in place, block by block.
inline void run(fx::Effect& e, std::vector<float>& x, int block = 128, size_t from = 0,
                size_t to = static_cast<size_t>(-1)) {
  to = std::min(to, x.size());
  for (size_t start = from; start < to; start += static_cast<size_t>(block)) {
    float* p = x.data() + start;
    e.process(&p, 1, static_cast<int>(std::min<size_t>(static_cast<size_t>(block), to - start)));
  }
}

inline std::vector<float> sine(double freqHz, int frames, float amp = 0.25f) {
  std::vector<float> x(static_cast<size_t>(frames));
  for (int i = 0; i < frames; ++i) {
    x[static_cast<size_t>(i)] = amp * static_cast<float>(std::sin(2.0 * kPi * freqHz * i / kSr));
  }
  return x;
}

inline std::vector<float> whiteNoise(int frames, unsigned seed, float amp = 0.5f) {
  std::mt19937 rng(seed);
  std::uniform_real_distribution<float> d(-amp, amp);
  std::vector<float> x(static_cast<size_t>(frames));
  for (auto& v : x) v = d(rng);
  return x;
}

// The effect's impulse response: what comes out when a single 1.0 goes in.
inline std::vector<float> impulseResponse(fx::Effect& e, int frames, int block = 128) {
  e.prepare(kSr, block, 1);
  std::vector<float> h(static_cast<size_t>(frames), 0.0f);
  h[0] = 1.0f;
  run(e, h, block);
  return h;
}

// Complex gain at one frequency, measured from an impulse response: the sum
// of h[n]·e^(−jwn), written out as a plain loop so it is easy to trust.
inline std::complex<double> dftAt(const std::vector<float>& h, double freqHz) {
  const double w = 2.0 * kPi * freqHz / kSr;
  const std::complex<double> rot = std::polar(1.0, -w);
  std::complex<double> acc = 0.0, phasor = 1.0;
  for (size_t n = 0; n < h.size(); ++n) {
    acc += static_cast<double>(h[n]) * phasor;
    phasor *= rot;
    if ((n & 1023) == 1023) phasor /= std::abs(phasor);  // keep it on the unit circle
  }
  return acc;
}

inline double db(double linear) { return 20.0 * std::log10(std::max(linear, 1e-300)); }

inline double gainDbAt(const std::vector<float>& h, double freqHz) {
  return db(std::abs(dftAt(h, freqHz)));
}

inline double peakAbs(const std::vector<float>& x, size_t from = 0) {
  double p = 0.0;
  for (size_t i = from; i < x.size(); ++i) p = std::max(p, static_cast<double>(std::fabs(x[i])));
  return p;
}

inline bool allFinite(const std::vector<float>& x) {
  for (float v : x) {
    if (!std::isfinite(v)) return false;
  }
  return true;
}

// Click detector. A click is a sudden kink in the waveform. For a smooth
// signal the "second difference" y[n] − 2·y[n−1] + y[n−2] is tiny (for a sine
// at f it is the amplitude times (2π·f/fs)², about 0.0008 at 220 Hz); a jump
// of size J shows up as roughly J. Returns the largest second difference
// from sample `from` on.
inline double maxKink(const std::vector<float>& y, size_t from = 2) {
  double worst = 0.0;
  for (size_t i = std::max<size_t>(from, 2); i < y.size(); ++i) {
    const double d2 = static_cast<double>(y[i]) - 2.0 * static_cast<double>(y[i - 1]) +
                      static_cast<double>(y[i - 2]);
    worst = std::max(worst, std::fabs(d2));
  }
  return worst;
}

// An effect's measured impulse response, with the questions tests ask of it.
struct Measured {
  std::vector<float> h;
  std::complex<double> at(double freqHz) const { return dftAt(h, freqHz); }
  double dbAt(double freqHz) const { return gainDbAt(h, freqHz); }
};

inline Measured measure(const std::string& id, const Params& params = {}, int frames = 1 << 16) {
  auto e = makeEffect(id, params);
  return {e ? impulseResponse(*e, frames) : std::vector<float>(static_cast<size_t>(frames))};
}

// The filter the effect says it is (see fx/filter_effect.h).
inline fx::FilterDescription described(const fx::Effect& e) {
  const auto* f = dynamic_cast<const fx::FilterEffect*>(&e);
  if (!f) {
    std::fprintf(stderr, "  effect '%s' is not a FilterEffect\n", e.info().id.c_str());
    ++g_failures;
    return {};
  }
  return f->describe(kSr);
}

inline double describedDb(const fx::FilterDescription& d, double freqHz) {
  return db(std::abs(fx::responseAt(d, 2.0 * kPi * freqHz / kSr)));
}

// A parameter's value at position t in [0, 1] along its slider, following
// the spec's scale hint.
inline float paramAt(const fx::ParamSpec& spec, double t) {
  t = std::clamp(t, 0.0, 1.0);
  if (spec.scale == "log" && spec.min > 0.0f) {
    return static_cast<float>(spec.min * std::pow(static_cast<double>(spec.max) / spec.min, t));
  }
  return static_cast<float>(spec.min + (static_cast<double>(spec.max) - spec.min) * t);
}

}  // namespace ft

// Tests for the live engine's parameter queue and output guard, and a timing
// run for the guard. Same tiny runner as tests.cpp, in its own executable.
//
//   ./build/fxtests_live                 run the tests
//   ./build/fxtests_live --bench-guard   time the guard: worst block, not the average
//                        [--blocks N] [--frames N]
//
// The effects defined here misbehave on purpose (NaN, Inf, huge values). They
// exist only in this file: they are not in the registry, so no preset and no
// engine command can load them.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "fx/denormals.h"
#include "fx/guard.h"
#include "fx/live.h"
#include "fx/preset.h"
#include "fx/tap.h"

namespace fs = std::filesystem;

// --- Minimal test runner (as in tests.cpp) -----------------------------------

namespace {
int g_failures = 0;

struct TestCase {
  const char* name;
  void (*fn)();
};
std::vector<TestCase>& allTests() {
  static std::vector<TestCase> t;
  return t;
}
struct Registrar {
  Registrar(const char* name, void (*fn)()) { allTests().push_back({name, fn}); }
};
}  // namespace

#define TEST(name)                                \
  static void name();                             \
  static const Registrar reg_##name(#name, name); \
  static void name()

#define CHECK(cond)                                                                   \
  do {                                                                                \
    if (!(cond)) {                                                                    \
      std::fprintf(stderr, "  %s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #cond); \
      ++g_failures;                                                                   \
    }                                                                                 \
  } while (0)

#define CHECK_NEAR(a, b, tol)                                                        \
  do {                                                                               \
    const double a_ = (a), b_ = (b);                                                 \
    if (!(std::fabs(a_ - b_) <= (tol))) {                                            \
      std::fprintf(stderr, "  %s:%d: %s = %.9g, expected %.9g (tol %g)\n", __FILE__, \
                   __LINE__, #a, a_, b_, static_cast<double>(tol));                  \
      ++g_failures;                                                                  \
    }                                                                                \
  } while (0)

// --- Helpers -----------------------------------------------------------------

namespace {

constexpr double kSr = 48000.0;
const float kCeiling = std::pow(10.0f, fx::OutputGuard::kDefaultCeilingDb / 20.0f);  // -1 dBFS
const float kNotANumber = std::numeric_limits<float>::quiet_NaN();
const float kInfinity = std::numeric_limits<float>::infinity();

float dbToLinear(float db) { return std::pow(10.0f, db / 20.0f); }

std::vector<float> noise(int frames, unsigned seed, float amp) {
  std::mt19937 rng(seed);
  std::uniform_real_distribution<float> d(-amp, amp);
  std::vector<float> x(static_cast<size_t>(frames));
  for (auto& v : x) v = d(rng);
  return x;
}

fx::Chain gainChain(float db) {
  fx::Preset p;
  p.name = "test";
  p.chain.push_back({"gain", {{"gain_db", db}}});
  return fx::buildChain(p);
}

// Test-only. Misbehaves the way a broken or unstable effect would.
class Rogue final : public fx::Effect {
 public:
  enum Mode { kPass, kLoud, kHuge, kNaN, kInf };
  explicit Rogue(Mode mode = kPass)
      : Effect({"rogue", "Rogue", "Test only: emits loud, huge or non-finite samples.",
                {{"mode", "Mode", 0.0f, 4.0f, 0.0f, ""}}}) {
    setParam(0, static_cast<float>(mode));
  }
  void prepare(double, int, int) override {}
  void reset() override {}
  void process(float* const* ch, int numChannels, int numFrames) noexcept override {
    const int mode = static_cast<int>(param(0));
    for (int c = 0; c < numChannels; ++c) {
      for (int i = 0; i < numFrames; ++i) {
        float& x = ch[c][i];
        switch (mode) {
          case kLoud: x *= 8.0f; break;                    // +18 dB: the limiter's job
          case kHuge: x *= 1e6f; break;                    // a runaway filter
          case kNaN: x = kNotANumber; break;                    // broken arithmetic
          case kInf: x = (i % 2) ? kInfinity : -kInfinity; break;
          default: break;
        }
      }
    }
  }
};

fx::Chain rogueChain(Rogue::Mode mode) {
  fx::Chain c;
  c.add(std::make_unique<Rogue>(mode));
  return c;
}

// Test-only. Two parameters that the test always sends as a pair; notes any
// block in which it read two values that don't belong together.
class PairWatcher final : public fx::Effect {
 public:
  PairWatcher(std::atomic<bool>& torn, std::atomic<int>& lastSeen)
      : Effect({"pair", "Pair", "Test only.",
                {{"a", "A", 0.0f, 1e9f, 0.0f, ""}, {"b", "B", 0.0f, 1e9f, 0.0f, ""}}}),
        torn_(torn),
        lastSeen_(lastSeen) {}
  void prepare(double, int, int) override {}
  void reset() override {}
  void process(float* const*, int, int) noexcept override {
    const float a = param(0), b = param(1);
    if (a != b) torn_.store(true, std::memory_order_relaxed);
    lastSeen_.store(static_cast<int>(a), std::memory_order_relaxed);
  }

 private:
  std::atomic<bool>& torn_;
  std::atomic<int>& lastSeen_;
};

// Stands in for the audio server: calls process() block after block on its own
// thread with a constant input, and checks every sample that would reach the
// converter.
struct Rig {
  explicit Rig(int block = 64, float input = 0.5f)
      : block_(static_cast<size_t>(block)), input_(input), last_(input) {
    proc.prepare(kSr, 256);
  }
  ~Rig() { stop(); }
  void start() {
    running_ = true;
    thread_ = std::thread([this] {
      const fx::ScopedFlushDenormals ftz;
      std::vector<float> in(block_, input_), l(block_), r(block_);
      while (running_) {
        // Read before the block: a test that lowers the ceiling meanwhile is
        // then checked against the older, higher one for this block.
        const float ceiling = dbToLinear(proc.guardStats().ceilingDb);
        proc.process(in.data(), l.data(), r.data(), static_cast<int>(block_));
        for (size_t i = 0; i < block_; ++i) {
          if (!std::isfinite(l[i]) || !std::isfinite(r[i])) notFinite = true;
          if (std::fabs(l[i]) > ceiling * 1.000001f || std::fabs(r[i]) > ceiling * 1.000001f) {
            overCeiling = true;
          }
          maxStep = std::max(maxStep, std::fabs(l[i] - last_));
          last_ = l[i];
        }
        level.store(l[block_ - 1]);
        blocks.fetch_add(1);
        std::this_thread::sleep_for(std::chrono::microseconds(200));
      }
    });
  }
  void stop() {
    running_ = false;
    if (thread_.joinable()) thread_.join();
  }
  bool settlesAt(float want, float tol = 1e-4f) {
    for (int i = 0; i < 2000; ++i) {
      if (std::fabs(level.load() - want) < tol) return true;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
  }
  template <class Pred>
  bool eventually(Pred&& pred) {
    for (int i = 0; i < 2000; ++i) {
      if (pred()) return true;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
  }
  void waitBlocks(std::uint64_t n) {
    const std::uint64_t until = blocks.load() + n;
    while (blocks.load() < until) std::this_thread::sleep_for(std::chrono::microseconds(200));
  }
  bool set(int slot, int param, float value) {
    const fx::ParamChange c{slot, param, value};
    return proc.setParams(&c, 1);
  }

  fx::LiveProcessor proc;
  std::atomic<float> level{0.0f};
  std::atomic<std::uint64_t> blocks{0};
  std::atomic<bool> notFinite{false};
  std::atomic<bool> overCeiling{false};
  float maxStep = 0.0f;  // read after stop()

 private:
  size_t block_;
  float input_;
  float last_;
  std::atomic<bool> running_{false};
  std::thread thread_;
};

}  // namespace

// --- Output guard, on its own --------------------------------------------------

TEST(guard_leaves_audio_below_the_ceiling_untouched) {
  fx::OutputGuard g;
  g.prepare(kSr);
  const std::vector<float> a = noise(4096, 1, 0.85f), b = noise(4096, 2, 0.85f);
  std::vector<float> l = a, r = b;
  for (int off = 0; off < 4096; off += 128) {
    float* ch[2] = {l.data() + off, r.data() + off};
    CHECK(!g.process(ch, 2, 128));
  }
  CHECK(l == a && r == b);  // bit for bit
  CHECK(g.limitedBlocks() == 0 && g.trips() == 0 && !g.tripped());
}

TEST(guard_limits_to_the_ceiling_with_one_gain_for_both_channels) {
  fx::OutputGuard g;
  g.prepare(kSr);
  // A 440 Hz tone growing from silence to four times full scale; right is half of left.
  const int n = 9600;
  std::vector<float> l(n), r(n);
  for (int i = 0; i < n; ++i) {
    l[i] = 4.0f * static_cast<float>(i) / n * std::sin(2.0f * 3.14159265f * 440.0f * static_cast<float>(i) / 48000.0f);
    r[i] = 0.5f * l[i];
  }
  const std::vector<float> l0 = l, r0 = r;
  for (int off = 0; off < n; off += 64) {
    float* ch[2] = {l.data() + off, r.data() + off};
    CHECK(!g.process(ch, 2, 64));
  }
  float peak = 0.0f;
  bool sameGain = true;
  for (int i = 0; i < n; ++i) {
    peak = std::max({peak, std::fabs(l[i]), std::fabs(r[i])});
    if (std::fabs(r[i] - 0.5f * l[i]) > 1e-6f) sameGain = false;
    if (std::fabs(l[i]) > std::fabs(l0[i]) + 1e-7f) sameGain = false;  // never amplifies
  }
  CHECK(peak <= kCeiling);
  CHECK(peak > kCeiling * 0.999f);  // holds it at the ceiling, not far below
  CHECK(sameGain);
  CHECK(g.limitedBlocks() > 0 && g.trips() == 0);
  // The quiet start was not touched.
  CHECK(std::equal(l.begin(), l.begin() + 1024, l0.begin()));
}

TEST(guard_lets_go_again_after_about_100_ms) {
  fx::OutputGuard g;
  g.prepare(kSr);
  std::vector<float> loud(64, 3.0f), quiet(64, 0.5f);
  float* lp[1] = {loud.data()};
  g.process(lp, 1, 64);
  CHECK_NEAR(loud[63], kCeiling, 1e-6);
  // 10 ms later the gain is still well down; after 1.5 s the signal is untouched again.
  float at10ms = 0.0f, at1500ms = 0.0f;
  for (int block = 1; block <= 1125; ++block) {
    std::fill(quiet.begin(), quiet.end(), 0.5f);
    float* qp[1] = {quiet.data()};
    g.process(qp, 1, 64);
    if (block == 8) at10ms = quiet[63];
    if (block == 1125) at1500ms = quiet[63];
  }
  CHECK(at10ms < 0.25f);     // gain was 0.297; one tenth of the way back after 10 ms
  CHECK(at1500ms == 0.5f);   // exactly: back on the untouched path
  CHECK(g.limitedBlocks() == 1);  // only the block that went over is counted
}

TEST(guard_ceiling_can_be_lowered) {
  fx::OutputGuard g;
  g.prepare(kSr);
  g.setCeilingDb(-12.0f);
  CHECK_NEAR(g.ceilingDb(), -12.0, 1e-6);
  std::vector<float> x = noise(1024, 3, 0.9f);
  float* ch[1] = {x.data()};
  g.process(ch, 1, 1024);
  float peak = 0.0f;
  for (float v : x) peak = std::max(peak, std::fabs(v));
  CHECK(peak <= dbToLinear(-12.0f) && peak > 0.2f);
  g.setCeilingDb(6.0f);  // clamped: never above full scale
  CHECK_NEAR(g.ceilingDb(), 0.0, 1e-6);
  g.setCeilingDb(-200.0f);
  CHECK_NEAR(g.ceilingDb(), -60.0, 1e-6);
}

TEST(guard_trips_on_nan_inf_and_runaway_levels_and_stays_muted) {
  const float bad[] = {kNotANumber, -kNotANumber, kInfinity, -kInfinity, 1000.5f, -5e8f, 3e38f};
  for (const float value : bad) {
    fx::OutputGuard g;
    g.prepare(kSr);
    std::vector<float> l = noise(128, 4, 0.3f), r = noise(128, 5, 0.3f);
    r[77] = value;  // one bad sample, in one channel
    float* ch[2] = {l.data(), r.data()};
    CHECK(g.process(ch, 2, 128));
    bool silent = true;
    for (int i = 0; i < 128; ++i) silent = silent && l[i] == 0.0f && r[i] == 0.0f;
    CHECK(silent);  // the whole block, both channels
    CHECK(g.tripped() && g.trips() == 1);

    // Clean audio afterwards stays muted until rearm().
    const std::vector<float> clean = noise(128, 6, 0.3f);
    std::copy(clean.begin(), clean.end(), l.begin());  // (copy: ch points into l and r)
    std::copy(clean.begin(), clean.end(), r.begin());
    CHECK(g.process(ch, 2, 128));
    CHECK(l[5] == 0.0f && r[100] == 0.0f && g.trips() == 1);

    g.rearm();
    std::copy(clean.begin(), clean.end(), l.begin());
    CHECK(!g.process(ch, 2, 128));
    CHECK(l == clean && !g.tripped());
  }
  // Exactly at the trip level is still the limiter's business.
  fx::OutputGuard g;
  g.prepare(kSr);
  std::vector<float> x(16, fx::OutputGuard::kTripLevel);
  float* ch[1] = {x.data()};
  CHECK(!g.process(ch, 1, 16));
  CHECK_NEAR(x[0], kCeiling, 1e-6);
}

// --- Parameters of the running chain --------------------------------------------

TEST(live_set_params_changes_the_running_chain_without_a_swap) {
  Rig rig;
  rig.start();
  CHECK(rig.proc.setChain(gainChain(0.0f)));
  CHECK(rig.settlesAt(0.5f));
  CHECK(rig.proc.chainSize() == 1 && rig.proc.effect(0).info().id == "gain");
  const int idx = rig.proc.effect(0).paramIndex("gain_db");
  rig.waitBlocks(50);
  const std::uint64_t before = rig.proc.stats().blocks;

  CHECK(rig.set(0, idx, -6.0f));
  CHECK(rig.settlesAt(0.5f * dbToLinear(-6.0f)));
  CHECK(rig.set(0, idx, -60.0f));
  CHECK(rig.settlesAt(0.5f * dbToLinear(-60.0f), 1e-5f));
  CHECK(rig.set(0, idx, 0.0f));
  CHECK(rig.settlesAt(0.5f));
  rig.stop();

  // The block count restarts when a chain is switched in; it didn't.
  CHECK(rig.proc.stats().blocks > before);
  // The gain effect ramps across a block: no jump (a hard step to -6 dB would be 0.25).
  CHECK(rig.maxStep < 0.02f);
  CHECK(!rig.notFinite && !rig.overCeiling);
}

TEST(live_set_params_clamps_to_the_parameters_range) {
  Rig rig(64, 0.01f);
  rig.start();
  CHECK(rig.proc.setChain(gainChain(0.0f)));
  CHECK(rig.settlesAt(0.01f));
  CHECK(rig.set(0, 0, 500.0f));  // the gain's range ends at +24 dB
  CHECK(rig.settlesAt(0.01f * dbToLinear(24.0f)));
  CHECK(rig.set(0, 0, -500.0f));
  CHECK(rig.settlesAt(0.01f * dbToLinear(-60.0f), 1e-6f));
  rig.stop();
}

TEST(live_set_params_delivers_a_batch_whole) {
  std::atomic<bool> torn{false};
  std::atomic<int> lastSeen{0};
  Rig rig(16);
  rig.start();
  fx::Chain chain;
  chain.add(std::make_unique<PairWatcher>(torn, lastSeen));
  CHECK(rig.proc.setChain(std::move(chain)));

  // Thousands of pairs while the audio thread runs: it must never read the
  // first value of one pair with the second value of another.
  int sent = 0;
  for (int i = 1; i <= 20000; ++i) {
    const float v = static_cast<float>(i);
    const fx::ParamChange pair[2] = {{0, 0, v}, {0, 1, v}};
    while (!rig.proc.setParams(pair, 2)) std::this_thread::yield();  // queue full: wait
    sent = i;
  }
  CHECK(rig.eventually([&] { return lastSeen.load() == sent; }));
  rig.stop();
  CHECK(!torn.load());
}

TEST(live_set_params_checks_indices_and_queues_while_audio_is_stopped) {
  fx::LiveProcessor proc;
  proc.prepare(kSr, 64);
  const fx::ParamChange none{0, 0, 1.0f};
  bool threw = false;
  try {
    proc.setParams(&none, 1);  // the empty chain has no slot 0
  } catch (const std::out_of_range&) {
    threw = true;
  }
  CHECK(threw);
  CHECK(proc.setParams(nullptr, 0));

  // Put a gain in. (No audio thread here: run the swap by hand.)
  std::vector<float> in(64, 0.5f), l(64), r(64);
  std::thread audio([&] {
    for (int i = 0; i < 400; ++i) {
      proc.process(in.data(), l.data(), r.data(), 64);
      std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
  });
  CHECK(proc.setChain(gainChain(0.0f)));
  audio.join();

  threw = false;
  try {
    const fx::ParamChange badParam{0, 7, 1.0f};
    proc.setParams(&badParam, 1);
  } catch (const std::out_of_range&) {
    threw = true;
  }
  CHECK(threw);

  // With nobody draining it the queue fills up, and a batch is all or nothing.
  const fx::ParamChange quiet{0, 0, -6.0f};
  for (int i = 0; i < fx::LiveProcessor::kParamQueueSize - 1; ++i) CHECK(proc.setParams(&quiet, 1));
  const fx::ParamChange two[2] = {{0, 0, -12.0f}, {0, 0, -12.0f}};
  CHECK(!proc.setParams(two, 2));  // one free place: the pair does not fit
  CHECK(proc.setParams(&quiet, 1));
  CHECK(!proc.setParams(&quiet, 1));  // full
  std::vector<fx::ParamChange> tooMany(fx::LiveProcessor::kParamQueueSize + 1, quiet);
  CHECK(!proc.setParams(tooMany.data(), static_cast<int>(tooMany.size())));

  // The next block applies what was queued (the gain ramps to it over that block).
  proc.process(in.data(), l.data(), r.data(), 64);
  CHECK_NEAR(l[63], 0.5f * dbToLinear(-6.0f), 1e-5);
  CHECK(proc.setParams(two, 2));  // room again
}

// --- The guard inside the live engine ---------------------------------------------

TEST(live_guard_trips_mutes_and_recovers_with_a_new_chain) {
  const fs::path tapPath = fs::temp_directory_path() / "fxtests-live-guard-tap";
  {
    Rig rig;
    rig.proc.openTap(tapPath.string());
    rig.start();
    CHECK(rig.proc.setChain(rogueChain(Rogue::kPass)));
    CHECK(rig.settlesAt(0.5f));
    fx::GuardStats g = rig.proc.guardStats();
    CHECK(!g.muted && g.trips == 0 && g.limitedBlocks == 0);
    CHECK_NEAR(g.ceilingDb, -1.0, 1e-6);

    // Loud: 0.5 x 8 = 4.0. The limiter holds it at the ceiling; no trip.
    CHECK(rig.set(0, 0, Rogue::kLoud));
    CHECK(rig.settlesAt(kCeiling, 1e-5f));
    g = rig.proc.guardStats();
    CHECK(!g.muted && g.trips == 0 && g.limitedBlocks > 0);

    // Huge: 0.5 x 1e6. Trip: silence, and it stays silent.
    CHECK(rig.set(0, 0, Rogue::kHuge));
    CHECK(rig.eventually([&] { return rig.proc.guardStats().muted; }));
    CHECK(rig.settlesAt(0.0f, 1e-9f));
    CHECK(rig.proc.guardStats().trips == 1);

    // Making the effect behave again is not enough: the trip holds until a
    // new chain goes in, because the guard can't know the old one's state is sound.
    CHECK(rig.set(0, 0, Rogue::kPass));
    rig.waitBlocks(100);
    CHECK(rig.proc.guardStats().muted && rig.level.load() == 0.0f);

    // Recovery, as the engine's control thread does it: a freshly built chain.
    CHECK(rig.proc.setChain(rogueChain(Rogue::kPass)));
    CHECK(rig.settlesAt(0.5f));
    g = rig.proc.guardStats();
    CHECK(!g.muted && g.trips == 1);

    // NaN, then recovery straight from a chain that is still emitting NaN.
    CHECK(rig.set(0, 0, Rogue::kNaN));
    CHECK(rig.eventually([&] { return rig.proc.guardStats().trips == 2; }));
    CHECK(rig.settlesAt(0.0f, 1e-9f));
    rig.waitBlocks(100);
    CHECK(rig.proc.setChain(gainChain(-6.0f)));
    CHECK(rig.settlesAt(0.5f * dbToLinear(-6.0f)));
    rig.waitBlocks(100);
    g = rig.proc.guardStats();
    CHECK(!g.muted && g.trips == 2);  // the old chain's last NaN block did not trip the new one

    // Inf, with a lowered ceiling.
    rig.proc.setGuardCeilingDb(-12.0f);
    CHECK(rig.proc.setChain(rogueChain(Rogue::kLoud)));
    CHECK(rig.settlesAt(dbToLinear(-12.0f), 1e-5f));
    CHECK(rig.set(0, 0, Rogue::kInf));
    CHECK(rig.eventually([&] { return rig.proc.guardStats().trips == 3; }));
    CHECK(rig.settlesAt(0.0f, 1e-9f));
    CHECK(rig.proc.setChain(fx::Chain()));
    CHECK(rig.settlesAt(dbToLinear(-12.0f), 1e-5f));  // 0.5 straight through, held at -12 dBFS
    rig.stop();

    // Nothing that would have reached the converter was ever non-finite or over the ceiling.
    CHECK(!rig.notFinite);
    CHECK(!rig.overCeiling);

    // The tap's "out" is the guarded signal; "in" is the dry 0.5 throughout.
    std::ifstream f(tapPath, std::ios::binary);
    std::vector<char> bytes((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    std::uint64_t pos;
    std::uint32_t cap;
    std::memcpy(&pos, bytes.data() + 32, 8);
    std::memcpy(&cap, bytes.data() + 20, 4);
    const float* data = reinterpret_cast<const float*>(bytes.data() + fx::kTapHeaderBytes);
    const std::uint64_t frames = std::min<std::uint64_t>(pos, cap);
    bool tapOk = frames > 0;
    float tapPeak = 0.0f;
    for (std::uint64_t i = 0; i < frames; ++i) {
      const float in = data[i * 2], out = data[i * 2 + 1];
      tapOk = tapOk && in == 0.5f && std::isfinite(out) && std::fabs(out) <= kCeiling * 1.000001f;
      tapPeak = std::max(tapPeak, std::fabs(out));
    }
    CHECK(tapOk);
    CHECK(tapPeak > 0.0f);
  }
  fs::remove(tapPath);
}

TEST(live_guard_does_not_touch_a_normal_signal) {
  fx::LiveProcessor proc;
  proc.prepare(kSr, 128);
  const std::vector<float> x = noise(4800, 9, 0.8f);
  std::vector<float> l(4800), r(4800);
  for (int off = 0; off < 4800; off += 96) proc.process(x.data() + off, l.data() + off, r.data() + off, 96);
  CHECK(l == x && r == x);
  CHECK(proc.guardStats().limitedBlocks == 0);
}

// --- Guard timing -------------------------------------------------------------------

namespace {

struct Timing {
  double avgUs = 0.0, p999Us = 0.0, maxUs = 0.0;
};

template <class Fn>
Timing timeBlocks(int blocks, Fn&& fn) {
  std::vector<std::uint32_t> ns(static_cast<size_t>(blocks));
  for (int i = 0; i < blocks / 10; ++i) fn(i);  // warm up
  for (int i = 0; i < blocks; ++i) {
    const auto t0 = std::chrono::steady_clock::now();
    fn(i);
    ns[static_cast<size_t>(i)] = static_cast<std::uint32_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
  }
  Timing t;
  double sum = 0.0;
  for (auto v : ns) sum += v;
  std::sort(ns.begin(), ns.end());
  t.avgUs = sum / blocks * 1e-3;
  t.p999Us = ns[static_cast<size_t>(blocks * 0.999)] * 1e-3;
  t.maxUs = ns.back() * 1e-3;
  return t;
}

int benchGuard(int blocks, int frames) {
  const fx::ScopedFlushDenormals ftz;
  const size_t n = static_cast<size_t>(frames);
  // Different audio every block, so branch history from one block doesn't flatter the next.
  const int kVariants = 64;
  std::vector<std::vector<float>> quietL, quietR, loudL, loudR;
  for (int v = 0; v < kVariants; ++v) {
    quietL.push_back(noise(frames, 100u + static_cast<unsigned>(v), 0.5f));
    quietR.push_back(noise(frames, 200u + static_cast<unsigned>(v), 0.5f));
    loudL.push_back(noise(frames, 300u + static_cast<unsigned>(v), 3.0f));
    loudR.push_back(noise(frames, 400u + static_cast<unsigned>(v), 3.0f));
  }
  std::vector<float> l(n), r(n), in(n);
  float* ch[2] = {l.data(), r.data()};
  volatile float sink = 0.0f;

  std::printf("output guard, %d frames x 2 channels, %d blocks per case, deadline %.0f us at 48 kHz\n",
              frames, blocks, frames / 48000.0 * 1e6);
  std::printf("%-44s %9s %9s %9s\n", "case", "avg us", "p99.9 us", "max us");
  auto report = [](const char* name, const Timing& t) {
    std::printf("%-44s %9.3f %9.3f %9.3f\n", name, t.avgUs, t.p999Us, t.maxUs);
  };

  report("copy only (the measurement's own cost)", timeBlocks(blocks, [&](int i) {
    std::copy_n(quietL[i % kVariants].data(), n, l.data());
    std::copy_n(quietR[i % kVariants].data(), n, r.data());
    sink = sink + l[n - 1];
  }));
  {
    fx::OutputGuard g;
    g.prepare(kSr);
    report("guard, signal below the ceiling (usual)", timeBlocks(blocks, [&](int i) {
      std::copy_n(quietL[i % kVariants].data(), n, l.data());
      std::copy_n(quietR[i % kVariants].data(), n, r.data());
      g.process(ch, 2, frames);
      sink = sink + l[n - 1];
    }));
    if (g.limitedBlocks() != 0 || g.tripped()) return 1;
  }
  {
    fx::OutputGuard g;
    g.prepare(kSr);
    report("guard, limiting every block (worst case)", timeBlocks(blocks, [&](int i) {
      std::copy_n(loudL[i % kVariants].data(), n, l.data());
      std::copy_n(loudR[i % kVariants].data(), n, r.data());
      g.process(ch, 2, frames);
      sink = sink + l[n - 1];
    }));
    if (g.limitedBlocks() == 0 || g.tripped()) return 1;
  }
  {
    fx::OutputGuard g;
    g.prepare(kSr);
    report("guard, loud and quiet blocks alternating", timeBlocks(blocks, [&](int i) {
      const bool loud = (i / 3) % 2 == 0;
      std::copy_n((loud ? loudL : quietL)[i % kVariants].data(), n, l.data());
      std::copy_n((loud ? loudR : quietR)[i % kVariants].data(), n, r.data());
      g.process(ch, 2, frames);
      sink = sink + l[n - 1];
    }));
  }
  {
    fx::OutputGuard g;
    g.prepare(kSr);
    l[0] = std::numeric_limits<float>::quiet_NaN();
    g.process(ch, 2, frames);
    report("guard, tripped (muted)", timeBlocks(blocks, [&](int i) {
      std::copy_n(quietL[i % kVariants].data(), n, l.data());
      std::copy_n(quietR[i % kVariants].data(), n, r.data());
      g.process(ch, 2, frames);
      sink = sink + l[n - 1];
    }));
    if (!g.tripped()) return 1;
  }
  {
    // Decaying towards silence: the case that is slow without flush-to-zero.
    fx::OutputGuard g;
    g.prepare(kSr);
    // One loud sample per block keeps the limiter's per-sample path running
    // over the tiny values behind it.
    float level = 1e-30f;
    report("guard, limiting a signal fading into denormals", timeBlocks(blocks, [&](int) {
      level *= 0.97f;
      if (level == 0.0f) level = 1e-30f;
      std::fill(l.begin(), l.end(), level);
      std::fill(r.begin(), r.end(), -level);
      l[0] = 3.0f;
      g.process(ch, 2, frames);
      sink = sink + l[n - 1];
    }));
  }
  {
    fx::LiveProcessor proc;
    proc.prepare(kSr, frames);
    report("LiveProcessor, empty chain, usual signal", timeBlocks(blocks, [&](int i) {
      proc.process(quietL[i % kVariants].data(), l.data(), r.data(), frames);
      sink = sink + l[n - 1];
    }));
    report("LiveProcessor, empty chain, limiting", timeBlocks(blocks, [&](int i) {
      proc.process(loudL[i % kVariants].data(), l.data(), r.data(), frames);
      sink = sink + l[n - 1];
    }));
  }
  {
    // The whole live path with a filter that rings (poles at radius 0.9): first with
    // steady sound, then with one click every 64 blocks and silence between, so the
    // filter's memory decays through the denormal range again and again. Without
    // flush-to-zero the second case would be the slow one.
    fx::LiveProcessor proc;
    proc.prepare(kSr, frames);
    fx::Preset p;
    p.name = "ringing";
    p.chain.push_back({"biquad", {{"b0", 0.1f}, {"b1", 0.0f}, {"b2", 0.0f}, {"a1", -1.7f}, {"a2", 0.81f}}});
    std::atomic<bool> pump{true};
    std::thread audio([&] {  // setChain() waits for an audio block to make the swap
      std::vector<float> a(n), b(n);
      while (pump.load()) {
        proc.process(quietL[0].data(), a.data(), b.data(), frames);
        std::this_thread::sleep_for(std::chrono::microseconds(200));
      }
    });
    const bool swapped = proc.setChain(fx::buildChain(p));
    pump.store(false);
    audio.join();
    if (!swapped) return 1;
    report("LiveProcessor, ringing biquad, steady sound", timeBlocks(blocks, [&](int i) {
      proc.process(quietL[i % kVariants].data(), l.data(), r.data(), frames);
      sink = sink + l[n - 1];
    }));
    std::vector<float> click(n, 0.0f), silence(n, 0.0f);
    click[0] = 0.5f;
    report("LiveProcessor, ringing biquad, into silence", timeBlocks(blocks, [&](int i) {
      proc.process((i % 64 == 0 ? click : silence).data(), l.data(), r.data(), frames);
      sink = sink + l[n - 1];
    }));
  }
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  int blocks = 200000, frames = 128;
  bool bench = false;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "--bench-guard") bench = true;
    else if (a == "--blocks" && i + 1 < argc) blocks = std::atoi(argv[++i]);
    else if (a == "--frames" && i + 1 < argc) frames = std::atoi(argv[++i]);
    else {
      std::fprintf(stderr, "usage: fxtests_live [--bench-guard [--blocks N] [--frames N]]\n");
      return 2;
    }
  }
  if (bench) {
    if (blocks < 100 || frames < 1 || frames > 4096) return 2;
    return benchGuard(blocks, frames);
  }

  int failedTests = 0;
  for (const auto& t : allTests()) {
    const int before = g_failures;
    t.fn();
    const bool ok = g_failures == before;
    failedTests += !ok;
    std::printf("%s  %s\n", ok ? "pass" : "FAIL", t.name);
    std::fflush(stdout);
  }
  std::printf("\n%zu tests, %d failed\n", allTests().size(), failedTests);
  return failedTests == 0 ? 0 : 1;
}

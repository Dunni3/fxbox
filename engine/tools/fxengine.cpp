// fxengine: the live audio engine. A JACK client that runs the loaded preset
// between the guitar input and the amp output, publishes the dry and processed
// signal to the tap (fx/tap.h) for the web app's Live page, and takes commands
// from the web app on a Unix socket.
//
//   jackd -R -P 70 -d alsa -d hw:pisound -r 48000 -p 128 -n 2 &
//   fxengine --preset presets/clean.json
//   fx-web --engine jack --live-source tap
//
// Signal path: system:capture_1 -> fxengine:in -> chain -> fxengine:out_1/out_2
// -> system:playback_1/2. On start it removes a direct capture -> playback
// connection between those ports, so the dry signal isn't doubled.
//
// Control protocol (fxweb/engine.py is the client): one JSON object per
// connection, one line each way.
//   {"cmd": "status"}                    -> {"ok": true, "buffer_size": 128, "xruns": 0, ...}
//   {"cmd": "load", "preset": {...}}     -> {"ok": true, "name": "...", ...}
//   {"cmd": "set", "slot": 0, "params": {"gain_db": -6}}
//                                        -> {"ok": true, "slot": 0, "params": {"gain_db": -6.0}}
//   {"cmd": "guard", "ceiling_db": -12}  -> {"ok": true, "guard": {...}}
//   {"cmd": "null_poison"}               -> {"ok": true}   (--null only, for tests)
//   anything wrong                       -> {"ok": false, "error": "...", "kind": "..."}
//
// "set" changes parameters of the running chain with no reload and no fade:
// what a slider sends. All values in one message take effect in the same
// audio block. Validation is as strict as for a preset (unknown slot or
// parameter, or a value outside the range, is an error and nothing is
// changed). With "session" (the number "load" and "status" reply with) the
// engine refuses the message if it has restarted since, with kind "session",
// so a client never changes a chain it did not load.
//
// "guard" moves the output limiter's ceiling (dBFS, -60..0; -1 at start). A
// "load" puts it back to -1.
//
// Output guard (fx/guard.h). When the chain produces NaN, Inf or a runaway
// level the audio thread mutes the output. This thread notices within about
// 50 ms, builds the chain again from the current settings (clean state) and
// switches it in after a short hold. If that trips again within two seconds
// the settings themselves are the cause: the output then stays muted until a
// "set" or "load" changes them. "null_poison" exists to test this: it makes the
// --null backend's next input block start with a NaN. The JACK backend refuses
// it, so nothing can inject bad samples into the real signal path.
//
// Threads: JACK's real-time thread runs LiveProcessor::process() and nothing
// else. Everything in this file other than the process callback (sockets,
// JSON, building chains, logging) runs on the main thread.
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <poll.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/mman.h>
#endif

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <limits>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#if FX_HAVE_JACK
#include <jack/jack.h>
#endif

#include "fx/denormals.h"
#include "fx/live.h"
#include "fx/preset.h"
#include "fx/tap.h"

using nlohmann::json;
using Clock = std::chrono::steady_clock;

namespace {

std::atomic<bool> g_stop{false};
void onSignal(int) { g_stop = true; }

// Beside the tap: RAM-backed on Linux, and not cleaned up while we run.
std::string defaultSocketPath() {
#if defined(__linux__)
  return "/dev/shm/fxbox-engine.sock";
#else
  const char* tmp = std::getenv("TMPDIR");
  std::string dir = tmp && *tmp ? tmp : "/tmp";
  if (dir.back() != '/') dir += '/';
  return dir + "fxbox-engine.sock";
#endif
}

struct Options {
  std::string presetPath;
  std::string socketPath = defaultSocketPath();
  std::string tapPath = fx::defaultTapPath();
  std::string clientName = "fxengine";
  std::string capture = "system:capture_1";
  std::string playbackL = "system:playback_1";
  std::string playbackR = "system:playback_2";
  bool connect = true;
  bool followBuffer = true;
  bool null = false;
  int nullRate = 48000;
  int nullBlock = 128;
};

void usage() {
  std::cerr << R"(usage: fxengine [options]
    --preset FILE     preset to load at start (default: empty chain, straight through)
    --socket PATH     control socket (default: )" << defaultSocketPath() << R"()
    --tap PATH        signal tap file, or "none" (default: )" << fx::defaultTapPath() << R"()
    --name NAME       JACK client name (default: fxengine)
    --capture PORT    input to connect (default: system:capture_1)
    --playback L R    outputs to connect (default: system:playback_1 system:playback_2)
    --no-connect      register ports but connect nothing
    --fixed-buffer    never change JACK's buffer size to a preset's buffer_size
    --null            no JACK: process a quiet 220 Hz tone on a timer (development, tests)
    --null-rate N     sample rate for --null (default 48000)
    --null-block N    block size for --null (default 128)
)";
}

// ---------------------------------------------------------------- backends

// Whatever calls LiveProcessor::process(): JACK, or a timer for development.
class Backend {
 public:
  virtual ~Backend() = default;
  virtual const char* name() const = 0;
  virtual int sampleRate() const = 0;
  virtual int bufferSize() const = 0;
  virtual void start() = 0;    // process() calls begin; outputs not yet connected
  virtual void connect() = 0;  // route the guitar in and the amp out
  virtual void stop() = 0;
  virtual bool alive() const = 0;
  virtual std::string setBufferSize(int frames) = 0;  // "" on success, else why not
  virtual std::uint64_t xruns() const = 0;
  virtual void addStatus(json& j) const = 0;
  // Tests only: make the next input block non-finite. False if this backend can't.
  virtual bool poisonInput() { return false; }
};

#if FX_HAVE_JACK
class JackBackend final : public Backend {
 public:
  JackBackend(const Options& o, fx::LiveProcessor& proc) : opts_(o), proc_(proc) {
    jack_status_t status{};
    // Exact name: a second engine must fail to start, not run beside the first.
    client_ = jack_client_open(
        o.clientName.c_str(),
        static_cast<jack_options_t>(JackNoStartServer | JackUseExactName), &status);
    if (!client_) {
      throw std::runtime_error(status & JackNameNotUnique
                                   ? "a JACK client named '" + o.clientName + "' is already running"
                                   : std::string("cannot connect to JACK (is jackd running?)"));
    }
    in_ = jack_port_register(client_, "in", JACK_DEFAULT_AUDIO_TYPE, JackPortIsInput, 0);
    outL_ = jack_port_register(client_, "out_1", JACK_DEFAULT_AUDIO_TYPE, JackPortIsOutput, 0);
    outR_ = jack_port_register(client_, "out_2", JACK_DEFAULT_AUDIO_TYPE, JackPortIsOutput, 0);
    if (!in_ || !outL_ || !outR_) {
      jack_client_close(client_);
      throw std::runtime_error("cannot register JACK ports");
    }
    bufferSize_ = static_cast<int>(jack_get_buffer_size(client_));
    jack_set_process_callback(client_, &JackBackend::onProcess, this);
    jack_set_xrun_callback(client_, &JackBackend::onXrun, this);
    jack_set_buffer_size_callback(client_, &JackBackend::onBufferSize, this);
    jack_on_shutdown(client_, &JackBackend::onShutdown, this);
  }

  ~JackBackend() override { stop(); }

  const char* name() const override { return "jack"; }
  int sampleRate() const override { return static_cast<int>(jack_get_sample_rate(client_)); }
  int bufferSize() const override { return bufferSize_.load(); }

  void start() override {
    if (jack_activate(client_) != 0) throw std::runtime_error("cannot activate the JACK client");
    active_ = true;
  }

  void connect() override {
    // Take over from a direct pass-through first, so the dry signal is never
    // heard twice (it would comb-filter against the processed one).
    for (const std::string& pb : {opts_.playbackL, opts_.playbackR}) {
      (void)jack_disconnect(client_, opts_.capture.c_str(), pb.c_str());  // fine if absent
    }
    link(jack_port_name(outL_), opts_.playbackL);
    link(jack_port_name(outR_), opts_.playbackR);
    link(opts_.capture, jack_port_name(in_));
  }

  void stop() override {
    if (!client_) return;
    if (active_) jack_deactivate(client_);
    jack_client_close(client_);
    client_ = nullptr;
    active_ = false;
  }

  bool alive() const override { return !dead_.load(); }

  std::string setBufferSize(int frames) override {
    if (jack_set_buffer_size(client_, static_cast<jack_nframes_t>(frames)) != 0) {
      return "JACK refused buffer size " + std::to_string(frames);
    }
    const auto deadline = Clock::now() + std::chrono::seconds(3);
    while (bufferSize_.load() != frames) {
      if (Clock::now() > deadline) return "JACK did not switch to buffer size " + std::to_string(frames);
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return "";
  }

  std::uint64_t xruns() const override { return xruns_.load(); }

  void addStatus(json& j) const override {
    j["realtime"] = jack_is_realtime(client_) != 0;
    j["jack_cpu_load_pct"] = jack_cpu_load(client_);
    // What JACK itself reports for the path through us: the capture latency
    // arriving at our input plus the playback latency after our output.
    jack_latency_range_t cap{}, play{};
    jack_port_get_latency_range(in_, JackCaptureLatency, &cap);
    jack_port_get_latency_range(outL_, JackPlaybackLatency, &play);
    j["capture_latency_frames"] = cap.max;
    j["playback_latency_frames"] = play.max;
    j["connected"] = jack_port_connected(in_) > 0 && jack_port_connected(outL_) > 0;
  }

 private:
  void link(const std::string& from, const std::string& to) {
    const int r = jack_connect(client_, from.c_str(), to.c_str());
    if (r != 0 && r != EEXIST) throw std::runtime_error("cannot connect " + from + " -> " + to);
  }

  // --- JACK callbacks. onProcess runs on the real-time thread. ---
  static int onProcess(jack_nframes_t n, void* arg) {
    auto* self = static_cast<JackBackend*>(arg);
    const fx::ScopedFlushDenormals ftz;
    const auto* in = static_cast<const float*>(jack_port_get_buffer(self->in_, n));
    auto* l = static_cast<float*>(jack_port_get_buffer(self->outL_, n));
    auto* r = static_cast<float*>(jack_port_get_buffer(self->outR_, n));
    self->proc_.process(in, l, r, static_cast<int>(n));
    return 0;
  }
  static int onXrun(void* arg) {
    static_cast<JackBackend*>(arg)->xruns_.fetch_add(1, std::memory_order_relaxed);
    return 0;
  }
  static int onBufferSize(jack_nframes_t n, void* arg) {
    static_cast<JackBackend*>(arg)->bufferSize_.store(static_cast<int>(n));
    return 0;
  }
  static void onShutdown(void* arg) { static_cast<JackBackend*>(arg)->dead_.store(true); }

  const Options opts_;
  fx::LiveProcessor& proc_;
  jack_client_t* client_ = nullptr;
  jack_port_t* in_ = nullptr;
  jack_port_t* outL_ = nullptr;
  jack_port_t* outR_ = nullptr;
  bool active_ = false;
  std::atomic<int> bufferSize_{0};
  std::atomic<std::uint64_t> xruns_{0};
  std::atomic<bool> dead_{false};
};
#endif  // FX_HAVE_JACK

// No sound card: feeds a quiet 220 Hz tone through the processor in real time,
// so the control socket, preset switching and the tap can be exercised on a
// laptop and in tests.
class NullBackend final : public Backend {
 public:
  NullBackend(const Options& o, fx::LiveProcessor& proc)
      : proc_(proc), rate_(o.nullRate), block_(o.nullBlock) {
    if (rate_ < 8000 || block_ < 1 || block_ > fx::kMaxBufferSize) {
      throw std::runtime_error("--null-rate / --null-block out of range");
    }
  }
  ~NullBackend() override { stop(); }

  const char* name() const override { return "null"; }
  int sampleRate() const override { return rate_; }
  int bufferSize() const override { return block_.load(); }
  void start() override {
    running_ = true;
    thread_ = std::thread([this] { run(); });
  }
  void connect() override {}
  void stop() override {
    running_ = false;
    if (thread_.joinable()) thread_.join();
  }
  bool alive() const override { return true; }
  std::string setBufferSize(int frames) override {
    block_.store(frames);
    return "";
  }
  std::uint64_t xruns() const override { return 0; }
  void addStatus(json& j) const override { j["realtime"] = false; }
  bool poisonInput() override {
    poison_.store(true);
    return true;
  }

 private:
  void run() {
    const fx::ScopedFlushDenormals ftz;
    std::vector<float> in(fx::kMaxBufferSize), l(fx::kMaxBufferSize), r(fx::kMaxBufferSize);
    const double step = 2.0 * M_PI * 220.0 / rate_;
    double phase = 0.0;
    auto deadline = Clock::now();
    while (running_) {
      const int n = block_.load();
      for (int i = 0; i < n; ++i) {
        in[static_cast<size_t>(i)] = 0.1f * static_cast<float>(std::sin(phase));
        phase += step;
        if (phase > 2.0 * M_PI) phase -= 2.0 * M_PI;
      }
      if (poison_.exchange(false)) in[0] = std::numeric_limits<float>::quiet_NaN();
      proc_.process(in.data(), l.data(), r.data(), n);
      deadline += std::chrono::duration_cast<Clock::duration>(
          std::chrono::duration<double>(static_cast<double>(n) / rate_));
      if (Clock::now() > deadline + std::chrono::milliseconds(50)) deadline = Clock::now();
      std::this_thread::sleep_until(deadline);
    }
  }

  fx::LiveProcessor& proc_;
  const int rate_;
  std::atomic<int> block_;
  std::atomic<bool> running_{false};
  std::atomic<bool> poison_{false};
  std::thread thread_;
};

// ---------------------------------------------------------- control socket

class ControlSocket {
 public:
  explicit ControlSocket(const std::string& path) : path_(path) {
    sockaddr_un addr{};
    if (path.size() >= sizeof(addr.sun_path)) throw std::runtime_error("socket path too long: " + path);
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
    fd_ = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd_ < 0) throw std::runtime_error("cannot create a socket");
    ::unlink(path.c_str());  // a stale socket from a previous run
    if (::bind(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || ::listen(fd_, 8) != 0) {
      ::close(fd_);
      throw std::runtime_error("cannot listen on " + path + ": " + std::strerror(errno));
    }
    ::chmod(path.c_str(), 0660);
  }
  ~ControlSocket() {
    ::close(fd_);
    ::unlink(path_.c_str());
  }
  ControlSocket(const ControlSocket&) = delete;
  ControlSocket& operator=(const ControlSocket&) = delete;

  // Wait up to timeoutMs for one connection and answer it with handle(line).
  template <class Handler>
  void serveOne(int timeoutMs, Handler&& handle) {
    pollfd p{fd_, POLLIN, 0};
    if (::poll(&p, 1, timeoutMs) <= 0) return;
    const int c = ::accept(fd_, nullptr, nullptr);
    if (c < 0) return;
    timeval tv{2, 0};  // a stuck client must not hang the engine's control loop
    ::setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ::setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    std::string line;
    char buf[4096];
    while (line.find('\n') == std::string::npos && line.size() < (1u << 20)) {
      const ssize_t n = ::recv(c, buf, sizeof(buf), 0);
      if (n <= 0) break;
      line.append(buf, static_cast<size_t>(n));
    }
    if (const auto nl = line.find('\n'); nl != std::string::npos) {
      line.resize(nl);
      const std::string reply = handle(line) + "\n";
      size_t sent = 0;
      while (sent < reply.size()) {
        const ssize_t n = ::send(c, reply.data() + sent, reply.size() - sent, 0);
        if (n <= 0) break;
        sent += static_cast<size_t>(n);
      }
    }
    ::close(c);
  }

 private:
  std::string path_;
  int fd_ = -1;
};

// ------------------------------------------------------------------ engine

struct StaleSession {};  // a "set" meant for an earlier run of the engine

class Engine {
 public:
  Engine(const Options& o, fx::LiveProcessor& proc, Backend& backend)
      : opts_(o), proc_(proc), backend_(backend), started_(Clock::now()) {
    session_ = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                              std::chrono::system_clock::now().time_since_epoch())
                                              .count());
  }

  // Returns a warning ("" if none). Throws on a preset the engine can't run.
  // mayResize: whether this load may change the server's buffer size.
  // resetCeiling: an explicit load also puts the guard's ceiling back to normal.
  std::string load(const fx::Preset& preset, bool mayResize = true, bool resetCeiling = true) {
    fx::Chain chain = fx::buildChain(preset);
    std::string warning;
    // Grow the buffer before a (possibly heavier) chain goes in; shrink it
    // only after a (possibly lighter) one has.
    const bool resize =
        mayResize && opts_.followBuffer && preset.bufferSize != backend_.bufferSize();
    const bool grow = resize && preset.bufferSize > backend_.bufferSize();
    if (grow) warning = backend_.setBufferSize(preset.bufferSize);
    if (!proc_.setChain(std::move(chain))) {
      throw std::runtime_error("the audio thread is not running; preset not loaded");
    }
    if (resize && !grow) warning = backend_.setBufferSize(preset.bufferSize);
    preset_ = preset;
    if (resetCeiling) proc_.setGuardCeilingDb(fx::OutputGuard::kDefaultCeilingDb);
    latched_ = false;
    changedSinceTrip_ = true;
    ++loads_;
    std::printf("fxengine: loaded \"%s\" (buffer %d)%s%s\n", preset.name.c_str(),
                backend_.bufferSize(), warning.empty() ? "" : " - ", warning.c_str());
    std::fflush(stdout);
    return warning;
  }

  json status() {
    const fx::LiveStats s = proc_.stats();
    json j = {{"ok", true},
              {"backend", backend_.name()},
              {"session", session_},
              {"pid", static_cast<int>(::getpid())},
              {"uptime_s", std::chrono::duration<double>(Clock::now() - started_).count()},
              {"sample_rate", backend_.sampleRate()},
              {"buffer_size", backend_.bufferSize()},
              {"xruns", backend_.xruns()},
              {"blocks", s.blocks},
              {"block_us_avg", s.blockUsAvg},
              {"block_us_max", s.blockUsMax},
              {"block_us_recent_max", s.blockUsRecentMax},
              {"loads", loads_},
              {"sets", sets_},
              {"preset", loads_ ? json{{"name", preset_.name}, {"buffer_size", preset_.bufferSize}}
                                : json(nullptr)},
              {"guard", guardJson()}};
    backend_.addStatus(j);
    return j;
  }

  json guardJson() const {
    const fx::GuardStats g = proc_.guardStats();
    return {{"ceiling_db", g.ceilingDb},
            {"muted", g.muted},
            {"latched", g.muted && latched_},  // muted until a "set" or "load"
            {"trips", g.trips},
            {"recoveries", recoveries_},
            {"limited_blocks", g.limitedBlocks}};
  }

  // "set": new values for parameters of one effect in the running chain.
  json setParams(const json& req) {
    if (req.contains("session") && req["session"] != json(session_)) throw StaleSession();
    if (!req.contains("slot") || !req["slot"].is_number_integer()) {
      throw fx::PresetError("'set' needs an integer 'slot'");
    }
    const auto slot = req["slot"].get<std::int64_t>();
    if (slot < 0 || slot >= proc_.chainSize()) {
      throw fx::PresetError("no slot " + std::to_string(slot) + ": the chain has " +
                            std::to_string(proc_.chainSize()) + " effect(s)");
    }
    if (!req.contains("params") || !req["params"].is_object() || req["params"].empty()) {
      throw fx::PresetError("'set' needs a non-empty 'params' object");
    }
    const int s = static_cast<int>(slot);
    const fx::Effect& effect = proc_.effect(s);
    const std::string where = "slot " + std::to_string(s);
    std::vector<fx::ParamChange> changes;
    json applied = json::object();
    for (const auto& [id, value] : req["params"].items()) {
      const int idx = effect.paramIndex(id);
      if (idx < 0) {
        throw fx::PresetError(where + ": effect '" + effect.info().id + "' has no param '" + id + "'");
      }
      if (!value.is_number()) throw fx::PresetError(where + "." + id + " must be a number");
      const fx::ParamSpec& spec = effect.info().params[static_cast<size_t>(idx)];
      const float v = value.get<float>();
      if (!(v >= spec.min && v <= spec.max)) {
        std::ostringstream msg;
        msg << where << "." << id << " = " << v << " is outside [" << spec.min << ", " << spec.max
            << "]";
        throw fx::PresetError(msg.str());
      }
      changes.push_back({s, idx, v});
      applied[id] = v;
    }
    if (!proc_.setParams(changes.data(), static_cast<int>(changes.size()))) {
      throw std::runtime_error("the audio thread is not running; parameters not set");
    }
    // Keep the preset we would rebuild the chain from in step with the chain.
    for (const fx::ParamChange& c : changes) {
      preset_.chain[static_cast<size_t>(s)].params[effect.info().params[static_cast<size_t>(c.param)].id] =
          c.value;
    }
    changedSinceTrip_ = true;
    ++sets_;
    return {{"ok", true}, {"session", session_}, {"slot", s}, {"params", applied}};
  }

  json setGuard(const json& req) {
    if (!req.contains("ceiling_db") || !req["ceiling_db"].is_number()) {
      throw fx::PresetError("'guard' needs a number 'ceiling_db'");
    }
    const float db = req["ceiling_db"].get<float>();
    if (!(db >= fx::OutputGuard::kMinCeilingDb && db <= fx::OutputGuard::kMaxCeilingDb)) {
      throw fx::PresetError("'ceiling_db' must be between -60 and 0");
    }
    proc_.setGuardCeilingDb(db);
    return {{"ok", true}, {"session", session_}, {"guard", guardJson()}};
  }

  // Called every turn of the control loop: reacts to a tripped output guard.
  void service() {
    if (!proc_.guardStats().muted) {
      tripSeen_ = false;
      return;
    }
    const auto now = Clock::now();
    if (!tripSeen_) {
      tripSeen_ = true;
      tripAt_ = now;
      changedSinceTrip_ = false;
      // Tripping again right after a rebuild means the settings are the cause.
      latched_ = recoveries_ > 0 && now - recoveredAt_ < kLatchWindow;
      std::printf("fxengine: output guard tripped (%llu so far): output muted%s\n",
                  static_cast<unsigned long long>(proc_.guardStats().trips),
                  latched_ ? " until the settings change" : "");
      std::fflush(stdout);
    }
    if (latched_ && !changedSinceTrip_) return;
    if (now - tripAt_ < kTripHold) return;
    try {
      fx::Chain chain = fx::buildChain(preset_);  // same settings, clean state
      if (!proc_.setChain(std::move(chain))) return;  // audio thread not running: try again later
      recoveredAt_ = Clock::now();
      latched_ = false;
      ++recoveries_;
      std::printf("fxengine: chain rebuilt after a guard trip; output back on\n");
      std::fflush(stdout);
    } catch (const std::exception& e) {
      std::fprintf(stderr, "fxengine: cannot rebuild the chain after a guard trip: %s\n", e.what());
      latched_ = true;
      changedSinceTrip_ = false;
    }
  }

  std::string handle(const std::string& line) {
    try {
      const json req = json::parse(line);
      const std::string cmd = req.is_object() ? req.value("cmd", "") : "";
      if (cmd == "status") return status().dump();
      if (cmd == "load") {
        if (!req.contains("preset")) throw std::runtime_error("'load' needs a 'preset'");
        const fx::Preset preset = fx::parsePreset(req["preset"]);
        const std::string warning = load(preset);
        json reply = {{"ok", true},
                      {"session", session_},
                      {"name", preset.name},
                      {"buffer_size", backend_.bufferSize()}};
        if (!warning.empty()) reply["warning"] = warning;
        return reply.dump();
      }
      if (cmd == "set") return setParams(req).dump();
      if (cmd == "guard") return setGuard(req).dump();
      if (cmd == "null_poison") {
        if (!backend_.poisonInput()) throw std::runtime_error("'null_poison' needs the --null backend");
        return json{{"ok", true}}.dump();
      }
      throw std::runtime_error("unknown cmd '" + cmd + "'");
    } catch (const StaleSession&) {
      return json{{"ok", false},
                  {"error", "the engine has restarted since this preset was loaded"},
                  {"kind", "session"},
                  {"session", session_}}
          .dump();
    } catch (const fx::PresetError& e) {
      return json{{"ok", false}, {"error", e.what()}, {"kind", "preset"}}.dump();
    } catch (const std::exception& e) {
      return json{{"ok", false}, {"error", e.what()}, {"kind", "engine"}}.dump();
    }
  }

 private:
  const Options opts_;
  fx::LiveProcessor& proc_;
  Backend& backend_;
  Clock::time_point started_;
  std::uint64_t session_ = 0;
  std::uint64_t loads_ = 0;
  std::uint64_t sets_ = 0;
  fx::Preset preset_;  // what the running chain was built from, with every "set" since

  // Output-guard recovery (see the top of the file).
  static constexpr auto kTripHold = std::chrono::milliseconds(300);  // silence before a rebuild
  static constexpr auto kLatchWindow = std::chrono::seconds(2);
  bool tripSeen_ = false;
  bool latched_ = false;
  bool changedSinceTrip_ = false;
  Clock::time_point tripAt_{};
  Clock::time_point recoveredAt_{};
  std::uint64_t recoveries_ = 0;
};

Options parseArgs(int argc, char** argv) {
  Options o;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    auto next = [&]() -> std::string {
      if (i + 1 >= argc) throw std::runtime_error("missing value for " + a);
      return argv[++i];
    };
    if (a == "--preset") o.presetPath = next();
    else if (a == "--socket") o.socketPath = next();
    else if (a == "--tap") o.tapPath = next();
    else if (a == "--name") o.clientName = next();
    else if (a == "--capture") o.capture = next();
    else if (a == "--playback") { o.playbackL = next(); o.playbackR = next(); }
    else if (a == "--no-connect") o.connect = false;
    else if (a == "--fixed-buffer") o.followBuffer = false;
    else if (a == "--null") o.null = true;
    else if (a == "--null-rate") o.nullRate = std::stoi(next());
    else if (a == "--null-block") o.nullBlock = std::stoi(next());
    else if (a == "-h" || a == "--help") { usage(); std::exit(0); }
    else throw std::runtime_error("unknown argument " + a);
  }
  return o;
}

}  // namespace

int main(int argc, char** argv) {
  try {
    const Options opts = parseArgs(argc, argv);
    // Parse the start preset first: a typo should fail before we touch audio.
    fx::Preset initial;
    if (!opts.presetPath.empty()) initial = fx::loadPresetFile(opts.presetPath);

    fx::LiveProcessor proc;
    std::unique_ptr<Backend> backend;
    if (opts.null) {
      backend = std::make_unique<NullBackend>(opts, proc);
    } else {
#if FX_HAVE_JACK
      backend = std::make_unique<JackBackend>(opts, proc);
#else
      throw std::runtime_error("built without JACK (install libjack-jackd2-dev and rebuild), "
                               "or run with --null");
#endif
    }

    // Effects are prepared for the largest buffer a preset may ask for, so a
    // buffer-size switch never needs a new prepare().
    proc.prepare(backend->sampleRate(), std::max(fx::kMaxBufferSize, backend->bufferSize()));
    if (opts.tapPath != "none") proc.openTap(opts.tapPath);
#if defined(__linux__)
    // Keep our memory in RAM: a page fault on the audio thread is a click.
    if (::mlockall(MCL_CURRENT | MCL_FUTURE) != 0) {
      std::fprintf(stderr, "fxengine: warning: mlockall failed (%s)\n", std::strerror(errno));
    }
#endif
    std::signal(SIGINT, onSignal);
    std::signal(SIGTERM, onSignal);
    std::signal(SIGPIPE, SIG_IGN);

    ControlSocket control(opts.socketPath);
    Engine engine(opts, proc, *backend);

    backend->start();
    // The start preset keeps the server's current buffer size: only an
    // explicit load from the web app may change it.
    if (!opts.presetPath.empty()) engine.load(initial, /*mayResize=*/false);
    if (opts.connect) backend->connect();
    std::printf("fxengine: %s backend, %d Hz, buffer %d, socket %s, tap %s\n", backend->name(),
                backend->sampleRate(), backend->bufferSize(), opts.socketPath.c_str(),
                opts.tapPath.c_str());
    std::fflush(stdout);

    while (!g_stop && backend->alive()) {
      control.serveOne(50, [&](const std::string& line) { return engine.handle(line); });
      engine.service();
    }
    const bool lostServer = !backend->alive();
    backend->stop();
    if (lostServer) {
      std::fprintf(stderr, "fxengine: the audio server went away\n");
      return 1;
    }
    return 0;
  } catch (const std::exception& e) {
    std::cerr << "fxengine: " << e.what() << "\n";
    return 1;
  }
}

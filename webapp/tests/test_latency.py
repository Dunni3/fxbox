"""Latency measurement: the sweep's parsing and flow (harness/fxharness/latency.py), and the
web app's routes and health override (fxweb/latency.py). No JACK here: the text samples were
captured from jackd 1.9.22 on the Pi, and the flow runs on the simulated rig."""

import json
import sys
import time

import pytest
from fastapi.testclient import TestClient

from fxharness import latency as sweep
from fxharness.latency import Config, NullStack, SimRig, Sweep
from fxweb.latency import LatencyRunner, LatencyStore
from fxweb.server import create_app

# ----------------------------------------------------------------- parsing

IODELAY = """\
new capture latency: [0, 0]
new playback latency: [0, 0]
Signal below threshold...
Signal below threshold...
   422.597 frames      8.804 ms total roundtrip latency
\textra loopback latency: 38 frames
\tuse 19 for the backend arguments -I and -O
   422.601 frames      8.804 ms total roundtrip latency
\textra loopback latency: 38 frames
\tuse 19 for the backend arguments -I and -O ?? Inv
   100.000 frames      2.083 ms total roundtrip latency
\textra loopback latency: 4294967268 frames
\tuse 2147483634 for the backend arguments -I and -O
"""

JACK_LSP_L = """\
system:capture_1
   fxengine:in
\tport playback latency = [ 256 256 ] frames
\tport capture latency = [ 128 128 ] frames
system:capture_2
\tport playback latency = [ 0 0 ] frames
\tport capture latency = [ 128 128 ] frames
system:playback_1
   fxengine:out_1
\tport playback latency = [ 256 256 ] frames
\tport capture latency = [ 128 128 ] frames
"""

JACK_LSP_C = """\
system:capture_1
   fxengine:in
system:capture_2
system:playback_1
   fxengine:out_1
fxengine:in
   system:capture_1
"""


def test_parse_iodelay_readings_and_flags():
    r = sweep.parse_iodelay(IODELAY)
    assert [x.frames for x in r] == [None, None, 422.597, 422.601, 100.0]
    assert r[2].extra_frames == 38 and not r[2].uncertain and not r[2].inverted
    assert r[3].uncertain and r[3].inverted
    assert r[4].extra_frames == -28  # printed as an unsigned number by jack_iodelay


def test_summarize_takes_the_median_and_counts_dropouts():
    s = sweep.summarize(sweep.parse_iodelay(IODELAY)[:4])
    assert s["frames"] == pytest.approx(422.599) and s["readings"] == 2 and s["no_signal"] == 2
    assert s["uncertain"] == 1 and s["inverted"]
    assert sweep.summarize(sweep.parse_iodelay("Signal below threshold...\n")) is None
    assert sweep.summarize([]) is None


def test_parse_port_latencies_and_connections():
    lat = sweep.parse_port_latencies(JACK_LSP_L)
    assert lat["system:capture_1"] == {"playback": 256, "capture": 128}
    assert lat["system:capture_2"]["playback"] == 0
    assert lat["system:playback_1"]["playback"] == 256
    conns = sweep.parse_connections(JACK_LSP_C)
    assert conns["system:capture_1"] == ["fxengine:in"] and conns["system:capture_2"] == []
    assert conns["fxengine:in"] == ["system:capture_1"]


def test_count_xruns():
    log = ("JACK server starting in realtime mode with priority 70\n"
           "JackEngine::XRun: client = jack_delay was not finished, state = Triggered\n"
           "JackAudioDriver::ProcessGraphAsyncMaster: Process error\n"
           "**** alsa_pcm: xrun of at least 0.012 msecs\n")
    n, lines = sweep.count_xruns(log)
    assert n == 2 and "jack_delay" in lines[0]


@pytest.mark.parametrize("argv, want", [
    ("jackd -R -P 70 -d alsa -d hw:pisound -r 48000 -p 128 -n 2",
     {"sync": False, "buffer": 128, "periods": 2, "rate": 48000, "device": "hw:pisound", "priority": 70}),
    ("/usr/bin/jackd -R -P 70 -S -d alsa -d hw:pisound -r 48000 -p 64 -n 3",
     {"sync": True, "buffer": 64, "periods": 3}),
    # after -d alsa, -S means 16-bit samples, not sync mode
    ("jackd -R -dalsa -dhw:pisound -S -p256 -n2", {"sync": False, "buffer": 256, "driver": "alsa"}),
    ("jackd --sync -P70 -d alsa --device hw:0 --rate=44100 --period 512 --nperiods=3",
     {"sync": True, "rate": 44100, "buffer": 512, "periods": 3, "priority": 70, "device": "hw:0"}),
    ("jackd -r -n fxsbx -d dummy -r 48000 -p 128",
     {"realtime": False, "server_name": "fxsbx", "driver": "dummy", "buffer": 128, "periods": 2}),
])
def test_parse_jackd_argv(argv, want):
    got = sweep.parse_jackd_argv(argv.split())
    assert got is not None and {k: got[k] for k in want} == want


def test_parse_jackd_argv_rejects_other_things():
    assert sweep.parse_jackd_argv([]) is None
    assert sweep.parse_jackd_argv("fxengine --preset x".split()) is None
    assert sweep.parse_jackd_argv(["jackd", "-R"]) is None  # no driver: not a running server line


def test_config_ids_labels_and_server_command():
    c = Config(128, periods=3, sync=True)
    assert c.id == "sync-n3-p128-direct" and c.label == "128 · 3 periods · sync"
    sw = Config(128, path="engine", switch_to=64)
    assert sw.id == "async-n2-p128to64-engine" and sw.measured_buffer == 64
    assert sw.to_dict()["buffer"] == 64 and sw.to_dict()["started_buffer"] == 128 and sw.to_dict()["switched"]
    rig = sweep.JackRig(logs=None)  # type: ignore[arg-type]
    assert rig.server_argv(c) == ["jackd", "-R", "-P", "70", "-S", "-d", "alsa", "-d", "hw:pisound",
                                  "-r", "48000", "-p", "128", "-n", "3"]
    # what it starts parses back to the same configuration
    back = sweep.parse_jackd_argv(rig.server_argv(c))
    assert (back["buffer"], back["periods"], back["sync"]) == (128, 3, True)
    sandbox = sweep.JackRig(logs=None, sandbox=True)  # type: ignore[arg-type]
    assert sandbox.server_argv(Config(64))[:6] == ["jackd", "-r", "-n", sweep.SANDBOX_SERVER, "-d", "dummy"]
    assert sandbox.env["JACK_DEFAULT_SERVER"] == sweep.SANDBOX_SERVER and sandbox.loop == "software"
    assert rig.env["JACK_NO_START_SERVER"] == "1" and "JACK_DEFAULT_SERVER" not in rig.env


def test_plans_have_unique_ids_and_cover_what_was_asked():
    for name in sweep.PLANS:
        ids = [c.id for c in sweep.plan_configs(name)]
        assert len(ids) == len(set(ids))
    full = sweep.plan_configs("full")
    assert full[0] == Config(128)  # the first one is how jackd runs today
    assert {c.buffer for c in full} >= {32, 64, 128, 256}
    assert any(c.sync for c in full) and any(c.periods == 3 for c in full)
    assert any(c.path == "engine" and not c.switch_to for c in full) and any(c.switch_to for c in full)
    with pytest.raises(ValueError):
        sweep.plan_configs("nope")


def test_make_record_compares_measured_model_and_jack():
    summary = sweep.summarize(sweep.parse_iodelay(IODELAY)[:4])
    rec = sweep.make_record(Config(128), summary, {"jack_capture_frames": 128, "jack_playback_frames": 256},
                            (1, ["xrun!"]), 8.0, simulated=False)
    assert rec["status"] == "ok" and rec["measured_ms"] == pytest.approx(8.804, abs=0.001)
    assert rec["model_ms"] == pytest.approx(2 * 128 / 48000 * 1000 + 1, abs=0.001)
    assert rec["jack_frames"] == 384 and rec["jack_ms"] == 8.0
    assert rec["extra_frames"] == pytest.approx(38.599) and rec["extra_ms"] == pytest.approx(0.804, abs=0.001)
    assert rec["xruns"] == 1 and rec["xrun_lines"] == ["xrun!"]
    silent = sweep.make_record(Config(64), None, {}, (0, []), 8.0, simulated=False)
    assert silent["status"] == "no_signal" and silent["measured_ms"] is None and silent["jack_frames"] is None


# ----------------------------------------------------------------- the sweep flow (simulated)


class RecordingStack(NullStack):
    def __init__(self):
        super().__init__()
        self.calls = []

    def stop(self):
        self.calls.append("stop")

    def restore_server(self):
        self.calls.append("server")

    def restore_engine(self):
        self.calls.append("engine")


def fast_sweep(out, configs, rig=None, stack=None, **kw):
    rig = rig or SimRig(speed=50, seed=1)
    return Sweep(out, rig, stack or RecordingStack(), configs, mode="sim", seconds=8, **kw)


def test_sweep_writes_a_record_per_config_and_restores(tmp_path):
    stack = RecordingStack()
    configs = [Config(128), Config(64, sync=True), Config(128, path="engine", switch_to=64)]
    s = fast_sweep(tmp_path, configs, stack=stack, run_id="r1", plan="quick")
    assert s.run() == 0
    assert stack.calls == ["stop", "server", "engine"]
    records = sweep.read_records(tmp_path / "runs" / "r1" / "results.jsonl")
    assert [r["id"] for r in records] == [c.id for c in configs]
    assert all(r["status"] == "ok" and r["simulated"] for r in records)
    assert records[0]["jack_frames"] == 384 and records[1]["jack_frames"] == 128
    assert records[2]["buffer"] == 64 and records[2]["engine"]["buffer_size"] == 64
    header = sweep.read_json(tmp_path / "runs" / "r1" / "run.json")
    assert header["status"] == "done" and header["mode"] == "sim" and len(header["configs"]) == 3
    state = sweep.read_json(tmp_path / "state.json")
    assert state["phase"] == "done" and state["index"] == 3 and not state["engine_held"]
    assert not state["audio_stopped"]


def test_earlier_runs_are_kept(tmp_path):
    for rid in ("a", "b"):
        assert fast_sweep(tmp_path, [Config(128)], run_id=rid).run() == 0
    assert sorted(p.name for p in (tmp_path / "runs").iterdir()) == ["a", "b"]
    assert sweep.latest_run(tmp_path).name == "b"


class BrokenRig(SimRig):
    def start(self, cfg):
        if cfg.buffer == 64:
            raise sweep.RigError("jackd did not start")
        super().start(cfg)


def test_a_config_that_fails_is_recorded_and_the_sweep_goes_on(tmp_path):
    stack = RecordingStack()
    s = fast_sweep(tmp_path, [Config(128), Config(64), Config(256)], rig=BrokenRig(speed=50), stack=stack, run_id="r")
    s.run()
    records = sweep.read_records(s.results_path)
    assert [r["status"] for r in records] == ["ok", "failed", "ok"]
    assert "did not start" in records[1]["error"]
    assert stack.calls[-2:] == ["server", "engine"]


def test_no_cable_fails_the_run_but_still_restores(tmp_path):
    stack = RecordingStack()
    rig = SimRig(speed=50, plug_after=1e9)  # the tone never comes back
    s = fast_sweep(tmp_path, [Config(128), Config(64)], rig=rig, stack=stack, run_id="r", cable_timeout=15)
    assert s.run() == 1
    assert sweep.read_records(s.results_path) == []
    state = sweep.read_json(tmp_path / "state.json")
    assert state["phase"] == "failed" and "No test tone" in state["error"]
    assert stack.calls == ["stop", "server", "engine"]  # no tone at the end either, so the cable is out


def test_cancel_stops_early_and_restores(tmp_path):
    stack = RecordingStack()
    s = fast_sweep(tmp_path, [Config(128), Config(64), Config(256)], stack=stack, run_id="r")
    s.run_dir.mkdir(parents=True)
    (s.run_dir / "cancel").touch()
    assert s.run() == 1
    assert sweep.read_json(tmp_path / "state.json")["phase"] == "cancelled"
    assert stack.calls == ["stop", "server", "engine"]


def test_engine_is_held_when_the_cable_stays_in_and_finish_releases_it(tmp_path):
    stack = RecordingStack()
    rig = SimRig(speed=50, unplug_after=1e9)  # the cable is never unplugged
    s = fast_sweep(tmp_path, [Config(128)], rig=rig, stack=stack, run_id="r", unplug_timeout=15)
    assert s.run() == 0  # the measurement itself is fine
    assert stack.calls == ["stop"]  # nothing was started: it would close the feedback loop
    state = sweep.read_json(tmp_path / "state.json")
    assert state["engine_held"] and state["audio_stopped"] and "still stopped" in state["message"]
    assert "started again" in sweep.finish(tmp_path)
    assert not sweep.read_json(tmp_path / "state.json")["engine_held"]
    assert sweep.finish(tmp_path).startswith("Nothing to do")


def test_skip_file_means_the_cable_is_out(tmp_path):
    stack = RecordingStack()
    rig = SimRig(speed=50, unplug_after=1e9)
    s = fast_sweep(tmp_path, [Config(128)], rig=rig, stack=stack, run_id="r", unplug_timeout=30)
    s.run_dir.mkdir(parents=True)
    (s.run_dir / "skip").touch()
    assert s.run() == 0
    assert stack.calls == ["stop", "server", "engine"]


def test_restore_after_a_run_that_died(tmp_path):
    assert sweep.restore(tmp_path).startswith("Nothing to do")
    sweep.write_json(tmp_path / "state.json", {"run_id": "r", "pid": 2 ** 22 + 12345, "mode": "sim",
                                               "phase": "measuring", "engine_held": False, "real_stack": False})
    assert "died" in sweep.restore(tmp_path)
    assert sweep.read_json(tmp_path / "state.json")["phase"] == "failed"


def test_cli_checklist_without_yes_changes_nothing(tmp_path, capsys):
    assert sweep.main(["run", "--out", str(tmp_path)]) == 0
    assert "Nothing was changed" in capsys.readouterr().out
    assert not (tmp_path / "state.json").exists()


def test_cli_simulated_run_and_show(tmp_path, capsys):
    code = sweep.main(["run", "--simulate", "--sim-speed", "50", "--seconds", "8", "--plan", "quick",
                       "--out", str(tmp_path), "--run-id", "cli", "--controls", '{"pisound_volume": "noon"}'])
    assert code == 0
    assert sweep.read_json(tmp_path / "runs" / "cli" / "run.json")["controls"] == {"pisound_volume": "noon"}
    assert (tmp_path / "runs" / "cli" / "sweep.log").exists()
    capsys.readouterr()
    assert sweep.main(["show", "--out", str(tmp_path)]) == 0
    out = capsys.readouterr().out
    assert "128 · 2 periods · async" in out and "measured ms" in out
    sweep.main(["run", "--simulate", "--sim-speed", "50", "--only", "async-n2-p64-direct",
                "--out", str(tmp_path), "--run-id", "later"])
    capsys.readouterr()
    assert sweep.main(["show", "--out", str(tmp_path), "--run-id", "cli"]) == 0
    assert "run cli " in capsys.readouterr().out
    assert sweep.main(["show", "--out", str(tmp_path)]) == 0
    assert "run later " in capsys.readouterr().out
    assert sweep.main(["show", "--out", str(tmp_path), "--run-id", "nope"]) == 1


# ----------------------------------------------------------------- the web app


def write_run(root, run_id, mode, records, status="done"):
    d = root / "runs" / run_id
    d.mkdir(parents=True)
    configs = [{k: r[k] for k in ("id", "label", "buffer", "periods", "sync", "path", "switched", "rate")}
               for r in records]
    sweep.write_json(d / "run.json", {"id": run_id, "started_at": "2026-12-05T22:00:00-05:00", "status": status,
                                      "mode": mode, "plan": "quick", "seconds": 8, "configs": configs,
                                      "original": {"jackd": {"argv": ["secret"]}}})
    (d / "results.jsonl").write_text("".join(json.dumps(r) + "\n" for r in records))


def record(cfg: Config, measured_ms: float, **extra) -> dict:
    return cfg.to_dict() | {"status": "ok", "measured_ms": measured_ms, "measured_frames": measured_ms * 48,
                            "model_ms": sweep.model_ms(cfg.measured_buffer), "jack_ms": 8.0, "jack_frames": 384,
                            "at": "2026-12-05T22:01:00-05:00", "xruns": 0} | extra


@pytest.fixture
def lat_dir(tmp_path):
    return tmp_path / "latency"


@pytest.fixture
def runner(lat_dir):
    return LatencyRunner(LatencyStore(lat_dir), "sim", python=sys.executable, sim_speed=40,
                         controls=lambda: {"pisound_volume": "a little short of 6 o'clock"})


@pytest.fixture
def lat_client(store, engine, runner):
    return TestClient(create_app(store, engine, latency=runner))


def wait_for(fn, timeout=20.0):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        v = fn()
        if v:
            return v
        time.sleep(0.05)
    raise AssertionError("timed out")


def test_health_is_an_estimate_until_something_is_measured(lat_client):
    h = lat_client.get("/api/health").json()
    assert h["latency_measured"] is False and h["latency_source"] == "estimate"
    assert h["latency_ms"] == pytest.approx(6.33, abs=0.01)


def test_health_uses_the_measurement_for_the_running_configuration(lat_client, lat_dir):
    write_run(lat_dir, "r1", "sim", [record(Config(128), 8.61), record(Config(64), 4.6),
                                     record(Config(128, sync=True), 5.9)])
    h = lat_client.get("/api/health").json()  # Clean runs at buffer 128, 2 periods, async
    assert h["latency_measured"] is True and h["latency_source"] == "measured"
    assert h["latency_ms"] == 8.61 and h["latency_estimate_ms"] == pytest.approx(6.33, abs=0.01)
    # a preset at a buffer size that was measured too
    lat_client.post("/api/engine/load", json={"preset": {"format": 1, "name": "S", "buffer_size": 64, "chain": []}})
    assert lat_client.get("/api/health").json()["latency_ms"] == 4.6
    # and one that was not: back to the estimate
    lat_client.post("/api/engine/load", json={"preset": {"format": 1, "name": "S", "buffer_size": 256, "chain": []}})
    h = lat_client.get("/api/health").json()
    assert h["latency_measured"] is False and h["latency_ms"] == pytest.approx(11.67, abs=0.01)


def test_only_runs_of_the_apps_own_mode_count(lat_client, lat_dir):
    write_run(lat_dir, "real", "real", [record(Config(128), 8.61)])
    write_run(lat_dir, "sbx", "sandbox", [record(Config(128), 2.67)])
    assert lat_client.get("/api/health").json()["latency_measured"] is False  # this app is in sim mode


def test_lookup_prefers_the_newest_run_and_the_engine_path(lat_dir):
    store = LatencyStore(lat_dir)
    write_run(lat_dir, "2026-12-01", "real", [record(Config(128), 9.9)])
    write_run(lat_dir, "2026-12-05", "real", [record(Config(128), 8.6), record(Config(128, path="engine"), 8.7),
                                              record(Config(128, path="engine", switch_to=64), 4.9),
                                              record(Config(256), 99, status="failed")])
    cfg = {"rate": 48000, "buffer": 128, "periods": 2, "sync": False, "started_buffer": 128}
    assert store.lookup("real", cfg)["measured_ms"] == 8.7
    # jackd started at 128, the engine switched it to 64: the switched record
    assert store.lookup("real", cfg | {"buffer": 64})["measured_ms"] == 4.9
    # jackd started at 64: only the switched record exists, better than nothing
    assert store.lookup("real", cfg | {"buffer": 64, "started_buffer": 64})["measured_ms"] == 4.9
    assert store.lookup("real", cfg | {"buffer": 256, "started_buffer": 256}) is None  # failed records don't count
    assert store.lookup("real", cfg | {"sync": True}) is None
    assert store.lookup("sim", cfg) is None


def test_overview_lists_plans_runs_and_what_is_running(lat_client, lat_dir):
    write_run(lat_dir, "r1", "sim", [record(Config(128), 8.61), record(Config(64), 4.6)])
    o = lat_client.get("/api/latency").json()
    assert o["mode"] == "sim" and o["state"] is None and o["run"] is None
    assert set(o["plans"]) == {"full", "quick"} and o["plans"]["quick"]["configs"][0]["id"] == "async-n2-p128-direct"
    assert o["runs"][0]["id"] == "r1" and o["runs"][0]["measured"] == 2
    assert o["now"]["config"] == {"rate": 48000, "buffer": 128, "periods": 2, "sync": False, "started_buffer": 128}
    assert o["now"]["measured"]["measured_ms"] == 8.61 and o["now"]["model_ms"] == pytest.approx(6.333)
    assert o["by_buffer"] == {"128": 8.61, "64": 4.6}


def test_run_detail_delete_and_bad_ids(lat_client, lat_dir):
    write_run(lat_dir, "r1", "sim", [record(Config(128), 8.61)])
    run = lat_client.get("/api/latency/runs/r1").json()
    assert run["records"][0]["measured_ms"] == 8.61 and "original" not in run
    assert lat_client.get("/api/latency/runs/nope").status_code == 404
    assert lat_client.get("/api/latency/runs/..%2F..").status_code == 404
    assert lat_client.delete("/api/latency/runs/r1").status_code == 200
    assert not (lat_dir / "runs" / "r1").exists()
    assert lat_client.delete("/api/latency/runs/r1").status_code == 404


def test_start_follow_and_finish_a_simulated_run(lat_client, lat_dir):
    r = lat_client.post("/api/latency/run", json={"plan": "quick", "seconds": 2})
    assert r.status_code == 200
    run_id = r.json()["run_id"]
    assert r.json()["state"]["run_id"] == run_id and r.json()["state"]["running"]
    assert lat_client.post("/api/latency/run", json={"plan": "quick"}).status_code == 409  # one at a time
    assert lat_client.delete(f"/api/latency/runs/{run_id}").status_code == 409

    done = wait_for(lambda: (s := lat_client.get("/api/latency").json())["state"]["phase"] == "done" and s)
    assert not done["state"]["running"] and not done["state"]["engine_held"]
    assert [rec["id"] for rec in done["run"]["records"]] == [c["id"] for c in done["plans"]["quick"]["configs"]]
    assert done["run"]["controls"] == {"pisound_volume": "a little short of 6 o'clock"}
    assert "original" not in done["state"] and "original" not in done["run"]
    # the measurement now drives the health tile
    h = lat_client.get("/api/health").json()
    assert h["latency_measured"] and h["latency_ms"] == pytest.approx(done["run"]["records"][0]["measured_ms"], abs=0.01)


def test_cancel_a_simulated_run(lat_client):
    assert lat_client.post("/api/latency/cancel").status_code == 409  # nothing to cancel
    lat_client.post("/api/latency/run", json={"plan": "full", "seconds": 30})
    assert lat_client.post("/api/latency/cancel").status_code == 200
    state = wait_for(lambda: (s := lat_client.get("/api/latency").json()["state"])["phase"] == "cancelled" and s)
    assert not state["running"]
    assert lat_client.post("/api/latency/skip").status_code == 409


def test_start_rejects_bad_input(lat_client):
    assert lat_client.post("/api/latency/run", json={"plan": "nope"}).status_code == 422
    assert lat_client.post("/api/latency/run", json={"seconds": 0.1}).status_code == 422
    assert lat_client.post("/api/latency/run", json={"seconds": True}).status_code == 422
    assert lat_client.post("/api/latency/run", content="[1]").status_code == 422
    assert lat_client.get("/api/latency").json()["state"] is None  # nothing was started


def test_a_held_or_dead_run_blocks_a_new_one_until_it_is_dealt_with(lat_client, lat_dir):
    lat_dir.mkdir()
    sweep.write_json(lat_dir / "state.json", {"run_id": "r", "pid": 2 ** 22 + 12345, "mode": "sim", "phase": "done",
                                              "engine_held": True, "message": "held"})
    r = lat_client.post("/api/latency/run", json={"plan": "quick"})
    assert r.status_code == 409 and "start the audio" in r.json()["detail"]
    assert lat_client.post("/api/latency/finish").status_code == 200
    assert lat_client.get("/api/latency").json()["state"]["engine_held"] is False

    sweep.write_json(lat_dir / "state.json", {"run_id": "r", "pid": 2 ** 22 + 12345, "mode": "sim",
                                              "phase": "measuring", "engine_held": False})
    st = lat_client.get("/api/latency").json()["state"]
    assert st["died"] and not st["running"]
    assert lat_client.post("/api/latency/run", json={"plan": "quick"}).status_code == 409
    assert lat_client.post("/api/latency/restore").status_code == 200
    st = lat_client.get("/api/latency").json()["state"]
    assert st["phase"] == "failed" and not st["died"]


def test_stream_pushes_progress(lat_client, lat_dir):
    write_run(lat_dir, "r1", "sim", [record(Config(128), 8.61)])
    sweep.write_json(lat_dir / "state.json", {"run_id": "r1", "pid": 0, "mode": "sim", "phase": "done"})
    with lat_client.stream("GET", "/api/latency/stream?limit=1") as r:
        assert r.headers["content-type"].startswith("text/event-stream")
        data = [ln for ln in r.iter_lines() if ln.startswith("data: ")]
    frame = json.loads(data[0][6:])
    assert frame["state"]["phase"] == "done" and frame["run"]["records"][0]["measured_ms"] == 8.61


def test_no_latency_routes_without_a_runner(client):
    assert client.get("/api/latency").status_code == 404
    assert "latency_source" not in client.get("/api/health").json()


def test_page_is_served(lat_client):
    assert "view-latency" in lat_client.get("/").text
    assert lat_client.get("/latency.js").status_code == 200


def test_dry_runs_use_the_real_stack_but_never_count_as_measurements(lat_dir, monkeypatch):
    seen = {}
    runner = LatencyRunner(LatencyStore(lat_dir), "real", python=sys.executable)
    monkeypatch.setattr("fxweb.latency.subprocess.Popen", lambda argv, **kw: seen.update(argv=argv) or None)
    monkeypatch.delenv("INVOCATION_ID", raising=False)
    with pytest.raises(Exception, match="did not start"):  # nothing really starts here
        runner.start("quick", 4, dry=True)
    assert seen["argv"][-2:] == ["--out", str(lat_dir)] and "--loop" in seen["argv"] and "--simulate" not in seen["argv"]
    write_run(lat_dir, "dry", "dry", [record(Config(128), 2.67)])
    cfg = {"rate": 48000, "buffer": 128, "periods": 2, "sync": False, "started_buffer": 128}
    assert LatencyStore(lat_dir).lookup("real", cfg) is None

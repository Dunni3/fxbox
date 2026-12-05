"""JackEngine against the real `fxengine` binary, run with its --null backend
(no JACK, no sound card: it processes a 220 Hz tone on a timer)."""

import shutil
import subprocess
import tempfile
import time
from pathlib import Path

import numpy as np
import pytest
from fastapi.testclient import TestClient

from fxweb.engine import EngineError, JackEngine, estimated_latency_ms, make_engine
from fxweb.live.sources import TapSource
from fxweb.presets import PresetError
from fxweb.server import create_app

QUIET = {"format": 1, "name": "Quiet", "buffer_size": 64,
         "chain": [{"effect": "gain", "params": {"gain_db": -6}}]}
CLEAN = {"format": 1, "name": "Clean", "buffer_size": 128, "chain": []}


class Fxengine:
    """Starts and stops `fxengine --null` on a socket and tap of its own."""

    def __init__(self, exe: Path, directory: Path):
        self.exe = exe
        self.socket = directory / "e.sock"
        self.tap = directory / "tap"
        self.proc: subprocess.Popen | None = None

    def start(self) -> None:
        self.proc = subprocess.Popen(
            [str(self.exe), "--null", "--socket", str(self.socket), "--tap", str(self.tap)],
            stdout=subprocess.DEVNULL)
        for _ in range(200):
            if self.socket.exists():
                return
            time.sleep(0.01)
        raise RuntimeError("fxengine did not start")

    def stop(self) -> None:
        if self.proc is not None:
            self.proc.terminate()
            self.proc.wait(5)
            self.proc = None


@pytest.fixture
def fxengine(fxrender):
    exe = fxrender.parent / "fxengine"
    if not exe.exists():
        pytest.skip("fxengine not built")
    # Not tmp_path: a Unix socket path must fit in ~100 characters.
    directory = Path(tempfile.mkdtemp(prefix="fxe"))
    runner = Fxengine(exe, directory)
    runner.start()
    yield runner
    runner.stop()
    shutil.rmtree(directory, ignore_errors=True)


@pytest.fixture
def jack(fxengine) -> JackEngine:
    return JackEngine(fxengine.socket)


def test_make_engine_passes_the_socket(tmp_path):
    e = make_engine("jack", socket_path=tmp_path / "s")
    assert isinstance(e, JackEngine) and e.socket_path == tmp_path / "s"


def test_load_and_health(jack):
    h = jack.health()
    assert h.engine == "jack" and h.running and h.buffer_size == 128 and h.xruns == 0
    assert jack.loaded() is None

    lp = jack.load(QUIET, "quiet")
    assert jack.loaded() == lp and lp.id == "quiet" and lp.buffer_size == 64
    time.sleep(0.05)  # a few blocks, so there is a block time to report
    h = jack.health()
    assert h.buffer_size == 64  # the engine switched to the preset's buffer size
    assert h.latency_ms == round(estimated_latency_ms(64), 2) and not h.latency_measured
    assert h.dsp_load_pct is not None and 0 <= h.dsp_load_pct < 100
    assert h.sample_rate == 48000 and h.uptime_s >= 0


def test_the_preset_reaches_the_audio(jack, fxengine):
    """Dry and processed signal on the tap: 'out' is 'in' through -6 dB."""
    jack.load(QUIET, "quiet")
    time.sleep(0.1)  # let the switch's fade finish before we listen
    src = TapSource(fxengine.tap)
    src.open()
    try:
        assert src.channel_names == ["in", "out"] and src.sample_rate == 48000
        blocks, t0 = [], time.monotonic()
        while sum(b.shape[1] for b in blocks) < 4800 and time.monotonic() - t0 < 3:
            b = src.read(0.1)
            if b is not None:
                blocks.append(b)
    finally:
        src.close()
    x = np.concatenate(blocks, axis=1)
    assert x.shape[1] >= 4800
    rms_in, rms_out = np.sqrt(np.mean(x[0] ** 2)), np.sqrt(np.mean(x[1] ** 2))
    assert abs(rms_in - 0.1 / np.sqrt(2)) < 0.002  # the null backend's test tone
    assert abs(20 * np.log10(rms_out / rms_in) + 6) < 0.1


def test_engine_side_validation_is_reported_as_a_preset_error(jack):
    bad = {"format": 1, "name": "Bad", "chain": [{"effect": "no_such_effect"}]}
    with pytest.raises(PresetError, match="unknown effect"):
        jack.load(bad, None)
    assert jack.loaded() is None


def test_engine_not_running(tmp_path):
    e = JackEngine(tmp_path / "nobody-home.sock")
    h = e.health()
    assert h.engine == "jack" and not h.running
    assert h.buffer_size is None and h.latency_ms is None and h.dsp_load_pct is None
    with pytest.raises(EngineError, match="not answering"):
        e.load(CLEAN, "clean")
    assert e.loaded() is None


def test_preset_is_put_back_after_the_engine_restarts(jack, fxengine):
    jack.load(QUIET, "quiet")
    fxengine.stop()
    assert not jack.health().running
    fxengine.start()  # a fresh engine: empty chain, buffer 128
    h = jack.health()  # notices the new session and loads "Quiet" again
    assert h.running and h.buffer_size == 64
    assert jack._request({"cmd": "status"})["preset"]["name"] == "Quiet"


def test_api_with_the_real_engine(store, jack, fxengine):
    client = TestClient(create_app(store, jack))
    assert client.get("/api/engine").json()["loaded"]["id"] == "clean"  # loaded at startup
    r = client.post("/api/engine/load", json={"preset_id": "slapback"})
    assert r.status_code == 200 and r.json()["loaded"]["name"] == "Slapback"
    assert client.get("/api/health").json()["running"]

    fxengine.stop()
    r = client.post("/api/engine/load", json={"preset_id": "clean"})
    assert r.status_code == 503 and "not answering" in r.json()["detail"]
    assert client.get("/api/health").json()["running"] is False
    assert client.get("/api/engine").json()["loaded"]["id"] == "slapback"  # unchanged


def test_web_app_starts_without_the_engine(store, tmp_path):
    client = TestClient(create_app(store, JackEngine(tmp_path / "nobody-home.sock")))
    assert client.get("/api/engine").json() == {"engine": "jack", "loaded": None}
    assert client.get("/api/presets").status_code == 200

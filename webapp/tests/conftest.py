import functools
import shutil
import subprocess
import tempfile
import time
from pathlib import Path

import numpy as np
import pytest
from fastapi.testclient import TestClient

from fxweb.catalog import REPO_ROOT, CatalogError, cpp_check_text, find_fxrender, load_catalog
from fxweb.engine import FakeEngine, JackEngine
from fxweb.live.tap import TapReader
from fxweb.presets import PresetStore
from fxweb.server import create_app

PRESETS_DIR = REPO_ROOT / "presets"


@pytest.fixture(scope="session")
def fxrender() -> Path:
    try:
        return find_fxrender()
    except CatalogError as e:
        pytest.skip(str(e))


@pytest.fixture(scope="session")
def catalog(fxrender) -> dict:
    return load_catalog(fxrender)


@pytest.fixture
def presets_dir(tmp_path) -> Path:
    d = tmp_path / "presets"
    shutil.copytree(PRESETS_DIR, d)
    return d


@pytest.fixture
def store(presets_dir, catalog, fxrender) -> PresetStore:
    return PresetStore(presets_dir, catalog, cpp_check=functools.partial(cpp_check_text, fxrender))


@pytest.fixture
def engine() -> FakeEngine:
    return FakeEngine(seed=0, xrun_chance=0.0)


@pytest.fixture
def client(store, engine) -> TestClient:
    return TestClient(create_app(store, engine))


# --- the real engine binary, with its --null backend -------------------------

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

    def listen(self, seconds: float = 0.1, settle: float = 0.1) -> np.ndarray:
        """What the engine heard and played over the next `seconds`: planar (in, out).

        `settle` first lets a preset switch's fade, or a gain ramp, finish.
        """
        time.sleep(settle)
        r = TapReader(self.tap)
        r.open()
        try:
            want, blocks, t0 = int(seconds * r.sample_rate), [], time.monotonic()
            while sum(b.shape[1] for b in blocks) < want and time.monotonic() - t0 < seconds + 3:
                time.sleep(0.01)
                blocks.append(r.read())
        finally:
            r.close()
        x = np.concatenate(blocks, axis=1)
        assert x.shape[1] >= want, "the engine's tap is not advancing"
        return x


def rms_db(x: np.ndarray) -> float:
    return float(20 * np.log10(np.sqrt(np.mean(np.square(x, dtype=np.float64))) + 1e-12))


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

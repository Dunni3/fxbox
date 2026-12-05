"""The web app's view of the audio engine.

The UI and HTTP API only talk to `Engine`. `FakeEngine` remembers the loaded
preset and makes up plausible health numbers (laptop, tests). `JackEngine`
talks to the real one: `fxengine`, the JACK client in engine/tools/fxengine.cpp,
a separate real-time process (the web server never runs audio itself). A new
backend implements the same three methods and registers in `ENGINES`.

Control latency doesn't matter (presets change between songs), so `load` may
block for a second while the engine swaps chains or restarts at a new buffer
size.
"""

from __future__ import annotations

import abc
import json
import math
import os
import random
import socket
import sys
import threading
import time
from dataclasses import asdict, dataclass, field
from pathlib import Path
from typing import Any

from .presets import PresetError
from .system import cpu_temp_c

SAMPLE_RATE = 48000
CONVERTER_MS = 1.0  # rough ADC + DAC delay, see CLAUDE.md latency model


def estimated_latency_ms(buffer_size: int, sample_rate: int = SAMPLE_RATE) -> float:
    """Round trip ≈ 2 × buffer ÷ rate + converters. M2 replaces this with a measurement."""
    return 2 * buffer_size / sample_rate * 1000 + CONVERTER_MS


@dataclass
class LoadedPreset:
    id: str | None  # None for an unsaved preset being auditioned
    name: str
    buffer_size: int
    modified: bool  # True when the engine runs edits that aren't saved to the file
    preset: dict = field(repr=False)


@dataclass
class Health:
    engine: str  # backend name, e.g. "fake" or "jack"
    running: bool
    sample_rate: int
    buffer_size: int | None
    latency_ms: float | None  # round trip, guitar in -> amp out
    latency_measured: bool  # False = estimated from the buffer size
    dsp_load_pct: float | None
    xruns: int
    cpu_temp_c: float | None
    cpu_temp_simulated: bool
    uptime_s: float

    def to_dict(self) -> dict[str, Any]:
        return asdict(self)


class EngineError(RuntimeError):
    """The engine could not do what was asked (e.g. it isn't running)."""


class Engine(abc.ABC):
    name = "abstract"

    @abc.abstractmethod
    def load(self, preset: dict, preset_id: str | None, modified: bool = False) -> LoadedPreset:
        """Switch the engine to a validated preset. May glitch once if the buffer size changes."""

    @abc.abstractmethod
    def loaded(self) -> LoadedPreset | None:
        """The preset currently running, if any."""

    @abc.abstractmethod
    def health(self) -> Health:
        """Cheap snapshot for the health panel; polled every couple of seconds."""


class FakeEngine(Engine):
    """Stands in for the audio engine until the Pisound is installed."""

    name = "fake"

    def __init__(self, seed: int | None = None, xrun_chance: float = 0.003):
        self._lock = threading.Lock()
        self._loaded: LoadedPreset | None = None
        self._started = time.monotonic()
        self._rng = random.Random(seed)
        self._xruns = 0
        self._xrun_chance = xrun_chance
        self._load_jitter = 0.0

    def load(self, preset: dict, preset_id: str | None, modified: bool = False) -> LoadedPreset:
        with self._lock:
            old = self._loaded
            buf = preset.get("buffer_size", 128)
            self._loaded = LoadedPreset(
                id=preset_id, name=preset["name"], buffer_size=buf, modified=modified, preset=preset
            )
            if old is not None and old.buffer_size != buf:
                self._xruns += 1  # a buffer-size switch restarts the server: one glitch
            return self._loaded

    def loaded(self) -> LoadedPreset | None:
        with self._lock:
            return self._loaded

    def _dsp_load(self) -> float | None:
        if self._loaded is None:
            return None
        # Cost grows with chain length; smaller buffers have more per-block overhead.
        base = 1.5 + 2.5 * len(self._loaded.preset["chain"])
        base *= 1 + 32 / self._loaded.buffer_size
        self._load_jitter = 0.8 * self._load_jitter + self._rng.gauss(0, 0.4)
        return round(max(0.3, base + self._load_jitter), 1)

    def health(self) -> Health:
        with self._lock:
            loaded = self._loaded
            if loaded is not None and self._rng.random() < self._xrun_chance:
                self._xruns += 1
            temp = cpu_temp_c()
            simulated = temp is None
            if simulated:
                t = time.monotonic() - self._started
                temp = 52 + 3 * math.sin(t / 60) + self._rng.uniform(-0.5, 0.5)
            buf = loaded.buffer_size if loaded else None
            return Health(
                engine=self.name,
                running=loaded is not None,
                sample_rate=SAMPLE_RATE,
                buffer_size=buf,
                latency_ms=round(estimated_latency_ms(buf), 2) if buf else None,
                latency_measured=False,
                dsp_load_pct=self._dsp_load(),
                xruns=self._xruns,
                cpu_temp_c=round(temp, 1),
                cpu_temp_simulated=simulated,
                uptime_s=round(time.monotonic() - self._started, 1),
            )


def default_engine_socket() -> Path:
    """Where fxengine listens; mirrors defaultSocketPath() in engine/tools/fxengine.cpp."""
    if sys.platform.startswith("linux"):
        return Path("/dev/shm/fxbox-engine.sock")
    return Path(os.environ.get("TMPDIR") or "/tmp") / "fxbox-engine.sock"


class JackEngine(Engine):
    """Client for `fxengine`: one JSON line each way per connection on a Unix socket.

    The web app remembers what it loaded. If fxengine restarts (it then runs
    its own start preset), the next health poll notices the new session and
    loads the remembered preset again.
    """

    name = "jack"

    def __init__(self, socket_path: str | os.PathLike | None = None, timeout: float = 6.0):
        self.socket_path = Path(socket_path or default_engine_socket())
        self._timeout = timeout  # a buffer-size switch restarts JACK's driver: allow seconds
        self._lock = threading.Lock()
        self._loaded: LoadedPreset | None = None
        self._session: int | None = None  # the fxengine run our preset was loaded into
        self._xruns = 0  # last count seen, shown while the engine is unreachable
        self._started = time.monotonic()

    def _request(self, message: dict) -> dict:
        try:
            with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
                s.settimeout(self._timeout)
                s.connect(str(self.socket_path))
                s.sendall(json.dumps(message).encode() + b"\n")
                with s.makefile("rb") as f:
                    line = f.readline()
            reply = json.loads(line)
        except (OSError, ValueError) as e:
            raise EngineError(
                f"the audio engine is not answering on {self.socket_path} ({e or type(e).__name__})"
            ) from None
        if not isinstance(reply, dict):
            raise EngineError("the audio engine sent a malformed reply")
        return reply

    def _send_load(self, preset: dict) -> None:
        reply = self._request({"cmd": "load", "preset": preset})
        if not reply.get("ok"):
            error = str(reply.get("error", "the audio engine refused the preset"))
            raise (PresetError if reply.get("kind") == "preset" else EngineError)(error)
        self._session = reply.get("session")

    def load(self, preset: dict, preset_id: str | None, modified: bool = False) -> LoadedPreset:
        with self._lock:
            self._send_load(preset)
            self._loaded = LoadedPreset(
                id=preset_id, name=preset["name"], buffer_size=preset.get("buffer_size", 128),
                modified=modified, preset=preset,
            )
            return self._loaded

    def loaded(self) -> LoadedPreset | None:
        with self._lock:
            return self._loaded

    def health(self) -> Health:
        temp = cpu_temp_c()
        with self._lock:
            try:
                st = self._request({"cmd": "status"})
                if not st.get("ok"):
                    raise EngineError(str(st.get("error")))
                if self._loaded is not None and st.get("session") != self._session:
                    self._send_load(self._loaded.preset)  # fxengine restarted: put our preset back
                    st = self._request({"cmd": "status"})
            except (EngineError, PresetError):
                return Health(
                    engine=self.name, running=False, sample_rate=SAMPLE_RATE, buffer_size=None,
                    latency_ms=None, latency_measured=False, dsp_load_pct=None, xruns=self._xruns,
                    cpu_temp_c=None if temp is None else round(temp, 1), cpu_temp_simulated=False,
                    uptime_s=round(time.monotonic() - self._started, 1),
                )
            rate = int(st["sample_rate"])
            buf = int(st["buffer_size"])
            self._xruns = int(st["xruns"])
            # Latency: what JACK reports for the path through the engine, plus
            # the converters. Without that (the --null backend), the model.
            frames = st.get("capture_latency_frames", 0) + st.get("playback_latency_frames", 0)
            latency = frames / rate * 1000 + CONVERTER_MS if frames else estimated_latency_ms(buf, rate)
            # DSP load: the slowest block since the last poll, as a share of
            # the block's deadline. Worst case, not average: that is what clicks.
            load = st["block_us_recent_max"] / (buf / rate * 1e6) * 100
            return Health(
                engine=self.name, running=True, sample_rate=rate, buffer_size=buf,
                latency_ms=round(latency, 2), latency_measured=False,
                dsp_load_pct=round(load, 1), xruns=self._xruns,
                cpu_temp_c=None if temp is None else round(temp, 1), cpu_temp_simulated=False,
                uptime_s=round(float(st["uptime_s"]), 1),
            )


ENGINES: dict[str, type[Engine]] = {"fake": FakeEngine, "jack": JackEngine}


def make_engine(name: str, **options: Any) -> Engine:
    """`options` go to the backend's constructor (e.g. socket_path for "jack")."""
    try:
        cls = ENGINES[name]
    except KeyError:
        raise ValueError(f"unknown engine '{name}'; choose from {sorted(ENGINES)}") from None
    return cls(**options)

"""Round-trip audio latency, measured (M2).

    python -m fxharness.latency run --yes [--plan full|quick] [--seconds 8]
    python -m fxharness.latency show            the latest run as a table
    python -m fxharness.latency finish          start the audio again after a held run
    python -m fxharness.latency restore         put audio back after a run that died

`run` measures the real round trip (signal into the box -> signal out of the box)
with `jack_iodelay` and a loopback cable from the Pisound OUT socket to its IN
socket, for a list of jackd configurations, and writes one JSON record per
configuration as it finishes. Next to each measurement it records what JACK
itself reports for the ports and the xruns jackd logged during the measurement.

What a run does to the box:

  1. Takes the audio lock (/tmp/fxbox-audio.lock), notes how jackd and fxengine
     are running (systemd units or plain processes), and stops both. THE GUITAR
     IS SILENT FROM HERE.
  2. Starts jackd in the first configuration and waits for the test tone to come
     back, i.e. for the cable to be plugged in. Plug it in only now: with the
     engine running, OUT -> cable -> IN -> engine -> OUT is a feedback loop.
  3. For each configuration: restart jackd with those settings, measure for
     --seconds, append a record to runs/<id>/results.jsonl.
  4. Waits until the tone stops coming back (the cable is out), then starts jackd
     and the engine exactly as they were. If it cannot tell that the cable is out
     it leaves the audio stopped ("held") rather than risk the loop; `finish`
     starts it. This also happens on an error, Ctrl-C or SIGTERM.

Four modes share one code path: the real one; `--loop software` ("dry": the real
jackd and sound card in every configuration, but the tone loops inside JACK, so no
cable is needed and nothing plays; the measured figure means nothing, the xruns
and JACK's reported latencies are real); `--sandbox` (a second, dummy JACK server
named "fxsbx"; the real audio is not touched); and `--simulate` (no JACK at all,
made-up numbers; for the laptop, tests and the UI).

Files, under --out (default profiles/latency/):
    state.json                 progress of the current or last run, rewritten often
    runs/<id>/run.json         what was run, on what, and how it ended
    runs/<id>/results.jsonl    one record per configuration
    runs/<id>/logs/            jackd logs and jack_iodelay output
The web app's Latency page starts runs and relays these files (fxweb/latency.py).
"""

from __future__ import annotations

import argparse
import contextlib
import json
import os
import platform
import random
import re
import shutil
import signal
import socket
import statistics
import subprocess
import sys
import threading
import time
import traceback
from dataclasses import dataclass
from datetime import datetime
from pathlib import Path
from typing import Any, Iterator

RATE = 48000
CONVERTER_MS = 1.0  # the project model's allowance for the ADC + DAC, see CLAUDE.md
REPO = Path(__file__).resolve().parents[2]
DEFAULT_OUT = REPO / "profiles" / "latency"
LOCK_DIR = Path("/tmp/fxbox-audio.lock")  # shared with anything else that restarts the audio stack
UNITS = {"jackd": "fxbox-jackd.service", "engine": "fxbox-engine.service", "web": "fxbox-web.service"}
PROCESS_NAMES = {"jackd": "jackd", "engine": "fxengine"}
TEST_CLIENT = "fxlat"  # JACK client name of the engine the sweep starts for itself
TEST_SOCKET = "/dev/shm/fxbox-latency.sock"
SANDBOX_SERVER = "fxsbx"  # not the test engine's client name: jack_lsp then fails to connect
PROBE = "jack_delay"  # the client name jack_iodelay registers
FINAL_PHASES = ("done", "failed", "cancelled")


def now_iso() -> str:
    return datetime.now().astimezone().isoformat(timespec="seconds")


def frames_to_ms(frames: float, rate: int = RATE) -> float:
    return frames / rate * 1000.0


def model_ms(buffer: int, rate: int = RATE) -> float:
    """The project's model: 2 x buffer / rate + ~1 ms of converters."""
    return 2 * buffer / rate * 1000.0 + CONVERTER_MS


# ---------------------------------------------------------------- configurations


@dataclass(frozen=True)
class Config:
    """One jackd setup to measure."""

    buffer: int  # jackd -p: frames per period, as jackd is started
    periods: int = 2  # jackd -n
    sync: bool = False  # jackd -S (synchronous mode)
    path: str = "direct"  # "direct": tone -> out -> cable -> in; "engine": through fxengine
    switch_to: int | None = None  # engine path: the engine then calls jack_set_buffer_size(this)
    rate: int = RATE

    @property
    def measured_buffer(self) -> int:
        return self.switch_to or self.buffer

    @property
    def id(self) -> str:
        buf = f"p{self.buffer}" + (f"to{self.switch_to}" if self.switch_to else "")
        return f"{'sync' if self.sync else 'async'}-n{self.periods}-{buf}-{self.path}"

    @property
    def label(self) -> str:
        parts = [str(self.measured_buffer), f"{self.periods} periods", "sync" if self.sync else "async"]
        if self.switch_to:
            parts.append(f"switched from {self.buffer}")
        elif self.path == "engine":
            parts.append("through fxengine")
        return " · ".join(parts)

    def to_dict(self) -> dict:
        return {"id": self.id, "label": self.label, "buffer": self.measured_buffer,
                "started_buffer": self.buffer, "periods": self.periods, "sync": self.sync,
                "path": self.path, "switched": self.switch_to is not None, "rate": self.rate}


C = Config
PLANS: dict[str, dict[str, Any]] = {
    "full": {
        "title": "Full sweep",
        "about": "Buffers 32 to 256, 2 and 3 periods, async and sync, through the engine, "
                 "and a buffer change made by the engine.",
        "configs": [
            C(128), C(128, path="engine"), C(64), C(256), C(32),
            C(128, sync=True), C(128, sync=True, path="engine"), C(64, sync=True),
            C(256, sync=True), C(32, sync=True),
            C(128, periods=3), C(64, periods=3), C(128, periods=3, sync=True),
            C(128, path="engine", switch_to=64), C(128, path="engine", switch_to=256),
        ],
    },
    "quick": {
        "title": "Quick check",
        "about": "Buffers 64, 128 and 256 as jackd runs today, and 128 in sync mode.",
        "configs": [C(128), C(64), C(256), C(128, sync=True)],
    },
}


def plan_configs(name: str) -> list[Config]:
    try:
        return list(PLANS[name]["configs"])
    except KeyError:
        raise ValueError(f"unknown plan '{name}'; choose from {sorted(PLANS)}") from None


# ----------------------------------------------------------------------- parsing

_ROUNDTRIP = re.compile(r"^\s*([0-9.]+)\s+frames\s+([0-9.]+)\s+ms total roundtrip latency")
_EXTRA = re.compile(r"extra loopback latency:\s*(\d+)\s*frames")
_PORT_LATENCY = re.compile(r"port (playback|capture) latency = \[\s*(\d+)\s+(\d+)\s*\] frames")
_XRUN = re.compile(r"xrun", re.I)


@dataclass
class Reading:
    """One line of jack_iodelay's answer (it prints about four a second)."""

    t: float
    frames: float | None  # None: "Signal below threshold", nothing came back
    extra_frames: int | None = None  # measured minus what JACK reports for the ports
    uncertain: bool = False  # jack_iodelay printed "??"
    inverted: bool = False  # the loop inverts polarity


class IodelayParser:
    """Feed it jack_iodelay's output line by line; it collects `readings`."""

    def __init__(self) -> None:
        self.readings: list[Reading] = []

    def feed(self, line: str, t: float | None = None) -> None:
        t = time.monotonic() if t is None else t
        if "Signal below threshold" in line:
            self.readings.append(Reading(t, None))
            return
        m = _ROUNDTRIP.match(line)
        if m:
            self.readings.append(Reading(t, float(m.group(1))))
            return
        if not self.readings or self.readings[-1].frames is None:
            return
        last = self.readings[-1]  # the two lines after a reading describe it
        m = _EXTRA.search(line)
        if m:
            extra = int(m.group(1))  # printed with %u: a small negative shows as 4 billion
            last.extra_frames = extra - (1 << 32) if extra >= 1 << 31 else extra
        if "??" in line:
            last.uncertain = True
        if re.search(r"\bInv\b", line):
            last.inverted = True


def parse_iodelay(text: str) -> list[Reading]:
    p = IodelayParser()
    for i, line in enumerate(text.splitlines()):
        p.feed(line, float(i))
    return p.readings


def summarize(readings: list[Reading]) -> dict | None:
    """Median round trip over a measurement window, or None if nothing came back."""
    good = [r for r in readings if r.frames is not None]
    if not good:
        return None
    frames = [r.frames for r in good]
    return {
        "frames": round(statistics.median(frames), 3),
        "min_frames": round(min(frames), 3),
        "max_frames": round(max(frames), 3),
        "readings": len(good),
        "no_signal": len(readings) - len(good),
        "uncertain": sum(r.uncertain for r in good),
        "inverted": any(r.inverted for r in good),
    }


def parse_port_latencies(text: str) -> dict[str, dict[str, int]]:
    """`jack_lsp -l` -> {port: {"capture": frames, "playback": frames}} (the range's max)."""
    out: dict[str, dict[str, int]] = {}
    port = None
    for line in text.splitlines():
        if line and not line[0].isspace():
            port = line.strip()
            out[port] = {}
        elif port is not None:
            m = _PORT_LATENCY.search(line)
            if m:
                out[port][m.group(1)] = int(m.group(3))
    return out


def parse_connections(text: str) -> dict[str, list[str]]:
    """`jack_lsp -c` -> {port: [ports it is connected to]}."""
    out: dict[str, list[str]] = {}
    port = None
    for line in text.splitlines():
        if not line.strip():
            continue
        if not line[0].isspace():
            port = line.strip()
            out[port] = []
        elif port is not None:
            out[port].append(line.strip())
    return out


def count_xruns(log_text: str) -> tuple[int, list[str]]:
    lines = [ln.strip() for ln in log_text.splitlines() if _XRUN.search(ln)]
    return len(lines), lines


# jackd's own options that take a value (so the value isn't mistaken for a flag)
_SERVER_VALUE_OPTS = {"-P": "priority", "--realtime-priority": "priority", "-n": "server_name",
                      "--name": "server_name", "-p": None, "--port-max": None, "-t": None,
                      "--timeout": None, "-C": None, "-X": None, "-I": None, "-L": None, "-l": None}
_DRIVER_VALUE_OPTS = {"-d": "device", "--device": "device", "-r": "rate", "--rate": "rate",
                      "-p": "buffer", "--period": "buffer", "-n": "periods", "--nperiods": "periods"}


def parse_jackd_argv(argv: list[str]) -> dict | None:
    """How a jackd was started: buffer, periods, sync mode. None if it isn't a jackd line.

    `-S` before `-d <driver>` is synchronous mode; after it, the ALSA driver's
    `-S` means 16-bit samples, which is something else.
    """
    if not argv or Path(argv[0]).name not in ("jackd", "jackdmp"):
        return None
    out: dict[str, Any] = {"sync": False, "realtime": True, "priority": None, "server_name": None,
                           "driver": None, "device": None, "rate": RATE, "buffer": 1024, "periods": 2}

    def split(tok: str, table: dict) -> tuple[str, str | None]:
        if tok.startswith("--") and "=" in tok:
            k, v = tok.split("=", 1)
            return k, v
        if len(tok) > 2 and not tok.startswith("--") and tok[:2] in table:
            return tok[:2], tok[2:]  # -p128
        return tok, None

    i, in_driver = 1, False
    while i < len(argv):
        tok = argv[i]
        i += 1
        if not in_driver:
            key, val = split(tok, _SERVER_VALUE_OPTS | {"-d": None})
            if key in ("-d", "--driver"):
                if val is None and i < len(argv):
                    val = argv[i]
                    i += 1
                out["driver"] = val
                in_driver = True
            elif key in ("-S", "--sync"):
                out["sync"] = True
            elif key in ("-r", "--no-realtime"):
                out["realtime"] = False
            elif key in _SERVER_VALUE_OPTS:
                if val is None and i < len(argv):
                    val = argv[i]
                    i += 1
                name = _SERVER_VALUE_OPTS[key]
                if name == "priority" and val is not None and val.isdigit():
                    out["priority"] = int(val)
                elif name:
                    out[name] = val
        else:
            key, val = split(tok, _DRIVER_VALUE_OPTS)
            if key in _DRIVER_VALUE_OPTS:
                if val is None and i < len(argv):
                    val = argv[i]
                    i += 1
                name = _DRIVER_VALUE_OPTS[key]
                if name == "device":
                    out["device"] = val
                elif val is not None and val.isdigit():
                    out[name] = int(val)
    return out if out["driver"] else None


def pids_named(name: str) -> list[int]:
    """PIDs whose executable name is exactly `name` (Linux /proc; empty elsewhere)."""
    out = []
    for p in Path("/proc").glob("[0-9]*/comm"):
        try:
            if p.read_text().strip() == name:
                out.append(int(p.parent.name))
        except (OSError, ValueError):
            pass
    return sorted(out)


def proc_argv(pid: int) -> list[str]:
    try:
        raw = Path(f"/proc/{pid}/cmdline").read_bytes()
    except OSError:
        return []
    return [a.decode(errors="replace") for a in raw.split(b"\0") if a]


def running_jackd() -> dict | None:
    """The configuration of the jackd running now (the default server), if any."""
    for pid in pids_named("jackd"):
        cfg = parse_jackd_argv(proc_argv(pid))
        if cfg and cfg["server_name"] in (None, "default"):
            return cfg | {"pid": pid}
    return None


def pid_alive(pid: int | None) -> bool:
    if not pid:
        return False
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return False
    except PermissionError:
        return True
    return True


# ------------------------------------------------------------------------- files


def write_json(path: Path, data: Any) -> None:
    tmp = path.with_name(f".{path.name}.{os.getpid()}.tmp")
    tmp.write_text(json.dumps(data, indent=1) + "\n")
    os.replace(tmp, path)


def read_json(path: Path) -> Any:
    try:
        return json.loads(path.read_text())
    except (OSError, ValueError):
        return None


def read_records(path: Path) -> list[dict]:
    out = []
    try:
        for line in path.read_text().splitlines():
            if line.strip():
                with contextlib.suppress(ValueError):
                    out.append(json.loads(line))
    except OSError:
        pass
    return out


LOG_FILE: Path | None = None  # set by a run: the same lines also go to runs/<id>/sweep.log


def log(msg: str) -> None:
    line = f"[{datetime.now().strftime('%H:%M:%S')}] {msg}"
    print(line, flush=True)
    if LOG_FILE is not None:
        with contextlib.suppress(OSError), open(LOG_FILE, "a") as f:
            f.write(line + "\n")


# ------------------------------------------------------------- the original stack


class LockHeld(RuntimeError):
    pass


class RigError(RuntimeError):
    """A configuration could not be set up or measured."""


def _stop_pid(pid: int, name: str, timeout: float = 5.0) -> None:
    """SIGTERM, wait, then SIGKILL. By PID only (pkill -f would match our own shell)."""
    if not pid_alive(pid):
        return
    with contextlib.suppress(OSError):
        os.kill(pid, signal.SIGTERM)
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if not Path(f"/proc/{pid}").exists():
            return
        time.sleep(0.1)
    log(f"{name} (pid {pid}) ignored SIGTERM; killing it")
    with contextlib.suppress(OSError):
        os.kill(pid, signal.SIGKILL)
    time.sleep(0.5)


def _systemctl(action: str, *units: str) -> None:
    r = subprocess.run(["sudo", "-n", "systemctl", action, *units],
                       capture_output=True, text=True, timeout=60)
    if r.returncode != 0:
        raise RuntimeError(f"systemctl {action} {' '.join(units)}: {r.stderr.strip() or r.returncode}")


def _unit_active(unit: str) -> bool:
    if not shutil.which("systemctl"):
        return False
    return subprocess.run(["systemctl", "is-active", "--quiet", unit]).returncode == 0


def _jack_env(server: str | None = None) -> dict[str, str]:
    # A tool must never start a jackd by itself. And no card reservation over D-Bus: started
    # from a system service there is no session bus, and jackd then refuses to open the card.
    env = dict(os.environ, JACK_NO_START_SERVER="1", JACK_NO_AUDIO_RESERVATION="1")
    if server:
        env["JACK_DEFAULT_SERVER"] = server
    return env


def _wait_for_jack(env: dict[str, str], seconds: int = 10) -> bool:
    r = subprocess.run(["jack_wait", "-w", "-t", str(seconds)], env=env,
                       capture_output=True, text=True, timeout=seconds + 5)
    return r.returncode == 0 and "available" in r.stdout


class Stack:
    """jackd and fxengine as they were running before the sweep: stop them, put them back.

    Each is either a systemd unit (fxbox-jackd.service, fxbox-engine.service) or
    a plain process started by hand; both are remembered in `original`, which is
    plain JSON so that `finish` and `restore` can use it from a later process.
    """

    real = True

    def __init__(self, original: dict | None = None):
        self.original: dict = original or {}

    @contextlib.contextmanager
    def locked(self, owner: str, wait_s: float = 0) -> Iterator[None]:
        deadline = time.monotonic() + wait_s
        while True:
            try:
                LOCK_DIR.mkdir()
                break
            except FileExistsError:
                holder = (read_text(LOCK_DIR / "owner") or "someone").strip()
                m = re.search(r"\bpid (\d+)\b", holder)
                if holder.startswith("latency-measurement") and m and not pid_alive(int(m.group(1))):
                    log(f"removing a stale audio lock left by a dead sweep ({holder})")
                    shutil.rmtree(LOCK_DIR, ignore_errors=True)
                    continue
                if time.monotonic() >= deadline:
                    raise LockHeld(f"the audio stack is locked by: {holder}") from None
                log(f"audio lock held by: {holder}; trying again in 60 s")
                time.sleep(min(60, max(1, deadline - time.monotonic())))
        try:
            (LOCK_DIR / "owner").write_text(owner + "\n")
            yield
        finally:
            shutil.rmtree(LOCK_DIR, ignore_errors=True)

    def snapshot(self) -> dict:
        snap: dict[str, Any] = {"at": now_iso()}
        for key, unit in UNITS.items():
            if _unit_active(unit):
                snap[key] = {"how": "systemd", "unit": unit}
                continue
            pids = [] if key == "web" else pids_named(PROCESS_NAMES[key])
            if key == "engine":  # not a leftover test engine of ours
                pids = [p for p in pids if TEST_CLIENT not in proc_argv(p)]
            if not pids:
                snap[key] = {"how": "absent"}
                continue
            pid = pids[0]
            entry: dict[str, Any] = {"how": "process", "pid": pid, "argv": proc_argv(pid)}
            with contextlib.suppress(OSError):
                entry["cwd"] = os.readlink(f"/proc/{pid}/cwd")
            with contextlib.suppress(OSError):
                out = os.readlink(f"/proc/{pid}/fd/1")
                if out.startswith("/") and not out.startswith("/dev/"):
                    entry["log"] = out
            snap[key] = entry
        snap["jackd_config"] = running_jackd()
        self.original = snap
        return snap

    def describe(self) -> str:
        def one(key: str) -> str:
            e = self.original.get(key, {})
            if e.get("how") == "systemd":
                return f"{key}: systemd unit {e['unit']}"
            if e.get("how") == "process":
                return f"{key}: {' '.join(e['argv'])}"
            return f"{key}: not running"
        return "; ".join(one(k) for k in ("jackd", "engine"))

    def stop(self) -> None:
        for name in ("jack_iodelay",):  # strays from a run that died
            for pid in pids_named(name):
                _stop_pid(pid, name)
        for pid in pids_named("fxengine"):
            if TEST_CLIENT in proc_argv(pid):
                _stop_pid(pid, "test fxengine")
        for key in ("engine", "jackd"):
            e = self.original.get(key, {})
            if e.get("how") == "systemd":
                log(f"stopping {e['unit']}")
                _systemctl("stop", e["unit"])
            elif e.get("how") == "process":
                log(f"stopping {key} (pid {e['pid']})")
                _stop_pid(e["pid"], key)
        time.sleep(0.5)

    def _start(self, key: str) -> None:
        e = self.original.get(key, {})
        if e.get("how") == "systemd":
            log(f"starting {e['unit']}")
            _systemctl("start", e["unit"])
        elif e.get("how") == "process":
            log(f"starting {key}: {' '.join(e['argv'])}")
            out = open(e["log"], "ab") if e.get("log") else subprocess.DEVNULL
            subprocess.Popen(e["argv"], cwd=e.get("cwd"), stdout=out, stderr=subprocess.STDOUT,
                             stdin=subprocess.DEVNULL, start_new_session=True)

    def restore_server(self) -> None:
        if self.original.get("jackd", {}).get("how", "absent") == "absent":
            log("jackd was not running before; leaving it stopped")
            return
        self._start("jackd")
        if not _wait_for_jack(_jack_env()):
            raise RuntimeError("jackd did not come back; start it by hand")

    def restore_engine(self) -> None:
        self._start("engine")
        web = self.original.get("web", {})
        if web.get("how") == "systemd" and not _unit_active(web["unit"]):
            self._start("web")  # stopping jackd may have taken the web app's unit with it


class NullStack(Stack):
    """Sandbox and simulation: there is no real audio to stop or restore."""

    real = False

    def __init__(self, delay: float = 0.0):
        super().__init__({"at": now_iso(), "jackd": {"how": "absent"}, "engine": {"how": "absent"}})
        self._delay = delay

    @contextlib.contextmanager
    def locked(self, owner: str, wait_s: float = 0) -> Iterator[None]:
        yield

    def snapshot(self) -> dict:
        return self.original

    def stop(self) -> None:
        time.sleep(self._delay)

    def restore_server(self) -> None:
        time.sleep(self._delay)

    def restore_engine(self) -> None:
        time.sleep(self._delay)


def read_text(path: Path) -> str | None:
    try:
        return path.read_text()
    except OSError:
        return None


# --------------------------------------------------------------------------- rigs


class JackRig:
    """Runs jackd, jack_iodelay and (for the engine path) a test fxengine for one config."""

    simulated = False

    def __init__(self, logs: Path, *, sandbox: bool = False, loop: str = "cable",
                 device: str = "hw:pisound", playback: int = 1, capture: int = 1,
                 repo: Path = REPO):
        self.logs = logs
        self.sandbox = sandbox
        self.loop = "software" if sandbox else loop
        self.device = device
        self.playback = f"system:playback_{playback}"
        self.capture = f"system:capture_{capture}"
        self.repo = repo
        self.env = _jack_env(SANDBOX_SERVER if sandbox else None)
        self.jackd: subprocess.Popen | None = None
        self.engine: subprocess.Popen | None = None
        self.probe: subprocess.Popen | None = None
        self.jackd_log: Path | None = None
        self.switch_report: dict | None = None
        self._parser = IodelayParser()
        self._lock = threading.Lock()

    # -- helpers

    def _tool(self, *argv: str, check: bool = True, timeout: float = 10) -> str:
        r = subprocess.run(argv, env=self.env, capture_output=True, text=True, timeout=timeout)
        if check and r.returncode != 0:
            raise RigError(f"{' '.join(argv)}: {(r.stderr or r.stdout).strip() or r.returncode}")
        return r.stdout

    def server_argv(self, cfg: Config) -> list[str]:
        sync = ["-S"] if cfg.sync else []
        if self.sandbox:  # the dummy driver has no period count
            return ["jackd", "-r", "-n", SANDBOX_SERVER, *sync, "-d", "dummy",
                    "-r", str(cfg.rate), "-p", str(cfg.buffer)]
        return ["jackd", "-R", "-P", "70", *sync, "-d", "alsa", "-d", self.device,
                "-r", str(cfg.rate), "-p", str(cfg.buffer), "-n", str(cfg.periods)]

    def pids(self) -> list[int]:
        return [p.pid for p in (self.jackd, self.engine, self.probe) if p and p.poll() is None]

    # -- one configuration

    def start(self, cfg: Config) -> None:
        self.logs.mkdir(parents=True, exist_ok=True)
        self.jackd_log = self.logs / f"jackd_{cfg.id}.log"
        argv = self.server_argv(cfg)
        for attempt in (1, 2):  # the sound card can take a moment to be released
            with open(self.jackd_log, "ab") as out:
                self.jackd = subprocess.Popen(argv, env=self.env, stdout=out, stderr=subprocess.STDOUT,
                                              stdin=subprocess.DEVNULL, start_new_session=True)
            if _wait_for_jack(self.env) and self.jackd.poll() is None:
                break
            self._end(self.jackd)
            self.jackd = None
            if attempt == 2:
                tail = " | ".join((read_text(self.jackd_log) or "").strip().splitlines()[-3:])
                raise RigError(f"jackd did not start ({' '.join(argv)}): {tail}")
            time.sleep(1.5)
        time.sleep(0.5)
        if cfg.path == "engine":
            self._start_engine(cfg)

    def _start_engine(self, cfg: Config) -> None:
        exe = self.repo / "build" / "fxengine"
        if not exe.exists():
            raise RigError(f"{exe} is not built")
        with contextlib.suppress(OSError):
            os.unlink(TEST_SOCKET)
        # --no-connect: the sweep wires it by hand, so the cable never closes a loop.
        with open(self.logs / f"fxengine_{cfg.id}.log", "ab") as out:
            self.engine = subprocess.Popen(
                [str(exe), "--preset", "presets/clean.json", "--no-connect", "--name", TEST_CLIENT,
                 "--socket", TEST_SOCKET, "--tap", "none"],
                cwd=self.repo, env=self.env, stdout=out, stderr=subprocess.STDOUT,
                stdin=subprocess.DEVNULL, start_new_session=True)
        deadline = time.monotonic() + 5
        while not (os.path.exists(TEST_SOCKET) and f"{TEST_CLIENT}:in" in self._tool("jack_lsp")):
            if self.engine.poll() is not None or time.monotonic() > deadline:
                raise RigError("the test fxengine did not start")
            time.sleep(0.1)
        self.switch_report = None
        if cfg.switch_to:
            # Does the engine's own latency figure (the health tile) follow a buffer change made
            # while its ports stay connected, as they do in normal use? Its output goes on the
            # card for this; nothing feeds its input yet, so it plays silence.
            eng_out = f"{TEST_CLIENT}:out_1"
            self._tool("jack_connect", eng_out, self.playback)
            time.sleep(0.3)
            before = self._engine({"cmd": "status"})
            preset = {"format": 1, "name": "Latency test", "buffer_size": cfg.switch_to, "chain": []}
            reply = self._engine({"cmd": "load", "preset": preset})
            if not reply.get("ok") or reply.get("buffer_size") != cfg.switch_to:
                raise RigError(f"the engine could not switch the buffer to {cfg.switch_to}: "
                               f"{reply.get('error') or reply.get('warning') or reply}")
            time.sleep(1.0)
            after = self._engine({"cmd": "status"})
            self.switch_report = {
                "playback_frames_before_switch": before.get("playback_latency_frames"),
                "playback_frames_after_switch": after.get("playback_latency_frames"),
                "system_playback_frames_after_switch":
                    parse_port_latencies(self._tool("jack_lsp", "-l")).get(self.playback, {}).get("playback"),
            }
            self._tool("jack_disconnect", eng_out, self.playback)

    def _engine(self, message: dict) -> dict:
        try:
            with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
                s.settimeout(6)
                s.connect(TEST_SOCKET)
                s.sendall(json.dumps(message).encode() + b"\n")
                with s.makefile("rb") as f:
                    return json.loads(f.readline())
        except (OSError, ValueError) as e:
            raise RigError(f"the test fxengine is not answering ({e})") from None

    def open_probe(self, path: str) -> None:
        """Start jack_iodelay and wire it. Refuses if anything else is already connected."""
        with self._lock:
            self._parser = IodelayParser()
        # stdbuf: without it the output sits in a 4 kB buffer and nothing arrives for ~10 s
        self.probe = subprocess.Popen(["stdbuf", "-oL", "jack_iodelay"], env=self.env, text=True,
                                      stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                      stdin=subprocess.DEVNULL, start_new_session=True)
        threading.Thread(target=self._read_probe, args=(self.probe, self._parser), daemon=True).start()
        deadline = time.monotonic() + 5
        while f"{PROBE}:in" not in self._tool("jack_lsp"):
            if self.probe.poll() is not None or time.monotonic() > deadline:
                raise RigError("jack_iodelay did not register with JACK")
            time.sleep(0.1)
        for port, peers in parse_connections(self._tool("jack_lsp", "-c")).items():
            if peers:
                raise RigError(f"{port} is already connected to {', '.join(peers)}: not wiring "
                               "the test tone into a graph the sweep did not build")
        out, inp = f"{PROBE}:out", f"{PROBE}:in"
        eng_in, eng_out = f"{TEST_CLIENT}:in", f"{TEST_CLIENT}:out_1"
        if self.loop == "software":
            wires = [(out, eng_in), (eng_out, inp)] if path == "engine" else [(out, inp)]
        elif path == "engine":
            wires = [(out, eng_in), (eng_out, self.playback), (self.capture, inp)]
        else:
            wires = [(out, self.playback), (self.capture, inp)]
        for a, b in wires:
            self._tool("jack_connect", a, b)

    def _read_probe(self, proc: subprocess.Popen, parser: IodelayParser) -> None:
        raw = self.logs / "iodelay.txt"
        with open(raw, "a") as keep:
            for line in proc.stdout:  # type: ignore[union-attr]
                keep.write(line)
                with self._lock:
                    parser.feed(line)

    def readings(self) -> list[Reading]:
        with self._lock:
            return list(self._parser.readings)

    def begin_unplug_watch(self) -> None:
        pass

    def xrun_mark(self) -> int:
        return self.jackd_log.stat().st_size if self.jackd_log else 0

    def xruns_since(self, mark: int) -> tuple[int, list[str]]:
        if not self.jackd_log:
            return 0, []
        with open(self.jackd_log, "rb") as f:
            f.seek(mark)
            return count_xruns(f.read().decode(errors="replace"))

    def reported(self, cfg: Config) -> dict:
        """What JACK says about the ports, and what the engine would show on its health tile."""
        lat = parse_port_latencies(self._tool("jack_lsp", "-l"))
        out: dict[str, Any] = {
            "jack_capture_frames": lat.get(self.capture, {}).get("capture"),
            "jack_playback_frames": lat.get(self.playback, {}).get("playback"),
        }
        with contextlib.suppress(RigError, ValueError):
            out["actual_buffer"] = int(self._tool("jack_bufsize").split()[-1])
        if cfg.path == "engine" and self.engine is not None:
            # The engine's own view, which is what the web app's health tile reads.
            eng_in, eng_out = f"{TEST_CLIENT}:in", f"{TEST_CLIENT}:out_1"
            status = {"cmd": "status"}
            # One side at a time, so there is never a path from the card's input to its
            # output (a feedback loop with the cable in), and never the tone on the output
            # when the loop is in software. First take the tone off the engine: it plays silence.
            self._tool("jack_disconnect", f"{PROBE}:out", eng_in, check=False)
            self._tool("jack_connect", eng_out, self.playback, check=False)
            time.sleep(0.3)
            play = self._engine(status)
            self._tool("jack_disconnect", eng_out, self.playback, check=False)
            self._tool("jack_connect", self.capture, eng_in, check=False)
            time.sleep(0.3)
            cap = self._engine(status)
            self._tool("jack_disconnect", self.capture, eng_in, check=False)
            out["engine"] = {"capture_frames": cap.get("capture_latency_frames"),
                             "playback_frames": play.get("playback_latency_frames"),
                             "buffer_size": cap.get("buffer_size"), "xruns": cap.get("xruns")}
            if self.switch_report:
                out["engine"] |= self.switch_report
        return out

    def close_probe(self) -> None:
        self._end(self.probe)
        self.probe = None

    @staticmethod
    def _end(proc: subprocess.Popen | None, timeout: float = 5.0) -> None:
        if proc is None or proc.poll() is not None:
            return
        proc.terminate()
        try:
            proc.wait(timeout)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait(2)

    def stop(self) -> None:
        # jackd first: in sync mode it waits seconds for a client that was killed under it.
        self._end(self.jackd)
        self.jackd = None
        self.close_probe()
        self._end(self.engine)
        self.engine = None
        with contextlib.suppress(OSError):
            os.unlink(TEST_SOCKET)
        time.sleep(0.3)


class SimRig:
    """No JACK: plausible made-up numbers, so the flow and the UI can run on a laptop."""

    simulated = True

    def __init__(self, loop: str = "cable", speed: float = 1.0, seed: int | None = None,
                 plug_after: float = 3.0, unplug_after: float = 3.0):
        self.loop = loop
        self.speed = speed
        self._rng = random.Random(seed)
        self._cfg: Config | None = None
        self._opened: float | None = None
        self._first_probe: float | None = None
        self._plug_after = plug_after
        self._unplug_after = unplug_after
        self._unplug_at: float | None = None
        self._readings: list[Reading] = []
        self._xruns = 0

    def pids(self) -> list[int]:
        return []

    def _reported_frames(self, cfg: Config) -> tuple[int, int]:
        p = cfg.measured_buffer  # what JACK2's ALSA driver reports (JackAlsaDriver::UpdateLatencies)
        return p, p * (cfg.periods - 1) + (0 if cfg.sync else p)

    def start(self, cfg: Config) -> None:
        time.sleep(1.2 / self.speed)
        self._cfg = cfg
        self._xruns = self._rng.randint(1, 4) if cfg.measured_buffer <= 32 else 0

    def open_probe(self, path: str) -> None:
        self._opened = time.monotonic()
        self._first_probe = self._first_probe or self._opened
        self._readings = []
        time.sleep(0.3 / self.speed)

    def begin_unplug_watch(self) -> None:
        self._unplug_at = time.monotonic() + self._unplug_after / self.speed

    def readings(self) -> list[Reading]:
        assert self._cfg is not None and self._opened is not None
        now = time.monotonic()
        want = int((now - self._opened) * 4 * self.speed)
        cap, play = self._reported_frames(self._cfg)
        while len(self._readings) < want:
            t = self._opened + len(self._readings) / (4 * self.speed)
            plugged = self.loop != "cable" or t >= (self._first_probe or 0) + self._plug_after / self.speed
            if self._unplug_at is not None and t >= self._unplug_at:
                plugged = False
            frames = cap + play + 38.6 + self._rng.gauss(0, 0.02) if plugged else None
            self._readings.append(Reading(t, frames, 38 if plugged else None))
        return list(self._readings)

    def xrun_mark(self) -> int:
        return 0

    def xruns_since(self, mark: int) -> tuple[int, list[str]]:
        return self._xruns, [f"simulated xrun {i + 1}" for i in range(self._xruns)]

    def reported(self, cfg: Config) -> dict:
        cap, play = self._reported_frames(cfg)
        out: dict[str, Any] = {"jack_capture_frames": cap, "jack_playback_frames": play,
                               "actual_buffer": cfg.measured_buffer}
        if cfg.path == "engine":
            out["engine"] = {"capture_frames": cap, "playback_frames": play,
                             "buffer_size": cfg.measured_buffer, "xruns": self._xruns}
        return out

    def close_probe(self) -> None:
        self._opened = None

    def stop(self) -> None:
        time.sleep(0.4 / self.speed)


# -------------------------------------------------------------------------- sweep


class Cancelled(Exception):
    pass


class NoCable(Exception):
    pass


def make_record(cfg: Config, summary: dict | None, reported: dict, xruns: tuple[int, list[str]],
                seconds: float, simulated: bool) -> dict:
    """One result row: measured vs the model vs what JACK reports."""
    rec: dict[str, Any] = cfg.to_dict() | {
        "status": "ok" if summary else "no_signal", "error": None, "at": now_iso(),
        "seconds": seconds, "simulated": simulated,
        "model_ms": round(model_ms(cfg.measured_buffer, cfg.rate), 3),
        "measured_frames": None, "measured_ms": None,
        "xruns": xruns[0], "xrun_lines": xruns[1][:20],
    }
    rec.update(reported)
    cap, play = reported.get("jack_capture_frames"), reported.get("jack_playback_frames")
    rec["jack_frames"] = cap + play if cap is not None and play is not None else None
    rec["jack_ms"] = None if rec["jack_frames"] is None else round(frames_to_ms(rec["jack_frames"], cfg.rate), 3)
    if summary:
        rec["measured_frames"] = summary["frames"]
        rec["measured_ms"] = round(frames_to_ms(summary["frames"], cfg.rate), 3)
        rec["spread_frames"] = round(summary["max_frames"] - summary["min_frames"], 3)
        rec["readings"] = summary["readings"]
        rec["dropouts"] = summary["no_signal"]
        rec["uncertain"] = summary["uncertain"]
        rec["inverted"] = summary["inverted"]
        if rec["jack_frames"] is not None:  # what JACK does not know about: mostly the converters
            rec["extra_frames"] = round(summary["frames"] - rec["jack_frames"], 3)
            rec["extra_ms"] = round(frames_to_ms(rec["extra_frames"], cfg.rate), 3)
    temp = read_text(Path("/sys/class/thermal/thermal_zone0/temp"))
    if temp and temp.strip().isdigit():
        rec["temp_c"] = round(int(temp) / 1000, 1)
    return rec


class Sweep:
    def __init__(self, out: Path, rig: Any, stack: Stack, configs: list[Config], *, mode: str,
                 seconds: float = 8.0, run_id: str | None = None, plan: str = "custom",
                 note: str = "", controls: dict | None = None, cable_timeout: float = 300.0,
                 unplug_timeout: float = 900.0, settle: float = 1.0, lock_wait: float = 0.0,
                 tick: float = 0.3):
        self.out = out
        self.rig = rig
        self.stack = stack
        self.configs = configs
        self.mode = mode  # "real" | "dry" | "sandbox" | "sim"
        self.cable = rig.loop == "cable"
        self.seconds = seconds
        self.scale = max(1.0, getattr(rig, "speed", 1.0))  # the simulation can run faster than life
        self.settle = settle / self.scale
        self.tick = tick / self.scale if self.scale > 1 else tick
        self.cable_timeout = cable_timeout
        self.unplug_timeout = unplug_timeout
        self.lock_wait = lock_wait
        self.run_id = run_id or datetime.now().strftime("%Y-%m-%d_%H%M%S")
        self.run_dir = out / "runs" / self.run_id
        self.state_path = out / "state.json"
        self.results_path = self.run_dir / "results.jsonl"
        self.cancel_signals = 0
        self.error: str | None = None
        self.records: list[dict] = []
        self.header: dict[str, Any] = {
            "id": self.run_id, "started_at": now_iso(), "finished_at": None, "status": "running",
            "mode": mode, "simulated": rig.simulated, "loop": rig.loop, "plan": plan,
            "seconds": seconds, "note": note, "controls": controls or {},
            "configs": [c.to_dict() for c in configs],
            "host": {"name": platform.node(), "kernel": platform.release()},
            "ports": {"playback": getattr(rig, "playback", None), "capture": getattr(rig, "capture", None)},
            "original": None, "error": None,
        }
        self.state: dict[str, Any] = {
            "run_id": self.run_id, "pid": os.getpid(), "mode": mode, "phase": "starting",
            "message": "", "index": 0, "total": len(configs), "current": None, "live": None,
            "started_at": self.header["started_at"], "finished_at": None, "audio_stopped": False,
            "engine_held": False, "error": None, "original": None, "rig_pids": [],
            "real_stack": stack.real,
        }

    # -- progress

    def set_state(self, **changes: Any) -> None:
        self.state.update(changes)
        self.state["updated_at"] = time.time()
        self.state["rig_pids"] = self.rig.pids()
        write_json(self.state_path, self.state)

    def on_signal(self, *_: Any) -> None:
        self.cancel_signals += 1

    @property
    def cancelled(self) -> bool:
        return self.cancel_signals > 0 or (self.run_dir / "cancel").exists()

    def _live(self, since: int, t0: float, total: float | None) -> list[Reading]:
        readings = self.rig.readings()[since:]
        good = [r for r in readings if r.frames is not None]
        recent = readings[-3:]
        self.set_state(live={
            "signal": bool(recent) and all(r.frames is not None for r in recent),
            "frames": good[-1].frames if good else None,
            "ms": round(frames_to_ms(good[-1].frames), 3) if good else None,
            "readings": len(good), "elapsed": round((time.monotonic() - t0) * self.scale, 1), "seconds": total,
        })
        return readings

    # -- one configuration

    def wait_for_cable(self) -> None:
        self.set_state(phase="waiting_for_cable", message=(
            "Audio is stopped and the test tone is playing. Plug the cable in now: "
            "Pisound OUT to Pisound IN."))
        t0 = time.monotonic()
        while True:
            if self.cancelled:
                raise Cancelled
            readings = self._live(0, t0, self.cable_timeout)
            if len(readings) >= 3 and all(r.frames is not None for r in readings[-3:]):
                return
            if time.monotonic() - t0 > self.cable_timeout / self.scale:
                raise NoCable
            time.sleep(self.tick)

    def measure_one(self, index: int, cfg: Config) -> dict:
        self.set_state(phase="starting", index=index, current=cfg.to_dict(), live=None,
                       message=f"Restarting jackd: {cfg.label}")
        log(f"[{index + 1}/{len(self.configs)}] {cfg.id}")
        try:
            self.rig.start(cfg)
            self.rig.open_probe(cfg.path)
            if index == 0 and self.cable:
                self.wait_for_cable()
            self.set_state(phase="measuring", message=f"Measuring: {cfg.label}")
            t0 = time.monotonic()
            while time.monotonic() - t0 < 4.0 / self.scale:  # first answer, then let it settle
                if any(r.frames is not None for r in self.rig.readings()):
                    break
                time.sleep(0.1)
            time.sleep(self.settle)
            since, mark, t0 = len(self.rig.readings()), self.rig.xrun_mark(), time.monotonic()
            while time.monotonic() - t0 < self.seconds / self.scale:
                if self.cancelled:
                    raise Cancelled
                self._live(since, t0, self.seconds)
                time.sleep(self.tick)
            window = self._live(since, t0, self.seconds)
            xruns = self.rig.xruns_since(mark)
            rec = make_record(cfg, summarize(window), self.rig.reported(cfg), xruns,
                              self.seconds, self.rig.simulated)
        except RigError as e:
            log(f"  failed: {e}")
            rec = cfg.to_dict() | {"status": "failed", "error": str(e), "at": now_iso(),
                                   "simulated": self.rig.simulated, "measured_ms": None,
                                   "measured_frames": None, "xruns": None,
                                   "model_ms": round(model_ms(cfg.measured_buffer, cfg.rate), 3)}
        finally:
            self.rig.stop()
        if rec["status"] == "ok":
            log(f"  measured {rec['measured_frames']} frames = {rec['measured_ms']} ms; JACK reports "
                f"{rec.get('jack_frames')} frames; model {rec['model_ms']} ms; xruns {rec['xruns']}")
        elif rec["status"] == "no_signal":
            log("  no signal came back")
        return rec

    def measure_all(self) -> None:
        silent = 0
        for i, cfg in enumerate(self.configs):
            if self.cancelled:
                raise Cancelled
            rec = self.measure_one(i, cfg) | {"run_id": self.run_id, "index": i}
            self.records.append(rec)
            with open(self.results_path, "a") as f:
                f.write(json.dumps(rec) + "\n")
                f.flush()
                os.fsync(f.fileno())
            self.set_state(index=i + 1, live=None)
            silent = silent + 1 if rec["status"] == "no_signal" else 0
            if silent >= 3:
                self.error = "The test tone stopped coming back three times in a row; stopped early."
                return

    # -- putting things back

    def cable_is_out(self) -> bool:
        """True once the test tone no longer comes back (or the user says the cable is out)."""
        skip = self.run_dir / "skip"
        try:
            self.rig.start(Config(128))
            self.rig.open_probe("direct")
            self.rig.begin_unplug_watch()
            self.set_state(phase="waiting_for_unplug", current=None, message=(
                "Unplug the loopback cable now. The guitar's sound comes back by itself "
                "once the test tone stops coming back."))
            t0 = time.monotonic()
            signals_at_entry = self.cancel_signals
            quiet = 2.0 / self.scale  # this long without the tone means the cable is out
            while time.monotonic() - t0 < self.unplug_timeout / self.scale:
                if skip.exists():
                    log("told that the cable is out")
                    return True
                if self.cancel_signals > signals_at_entry:
                    return False  # asked to stop while waiting: don't guess, hold the engine
                readings = self._live(0, t0, None)
                last = [r for r in readings if r.t >= time.monotonic() - quiet]
                if time.monotonic() - t0 >= quiet and len(last) >= 4 and all(r.frames is None for r in last):
                    return True
                time.sleep(self.tick)
            return False
        except RigError as e:
            log(f"could not check for the cable: {e}")
            return False
        finally:
            self.rig.stop()

    def bring_back(self) -> None:
        held = False
        if self.cable:
            held = not self.cable_is_out()
        if held:
            # Starting jackd's unit starts the engine with it, and the engine connects
            # itself to the card, so with the cable in nothing is started at all.
            log("the cable may still be in: leaving the audio stopped (run `finish` once it is out)")
            self.set_state(engine_held=True, audio_stopped=True, live=None, current=None)
            return
        self.set_state(phase="restoring", live=None, current=None,
                       message="Starting jackd and the engine as they were.")
        log("restoring: " + self.stack.describe())
        problems = []
        for step in (self.stack.restore_server, self.stack.restore_engine):
            try:
                step()
            except Exception as e:  # keep going: the next step may still work
                problems.append(str(e))
        self.set_state(engine_held=False, audio_stopped=False)
        if problems:
            self.error = "; ".join(filter(None, [self.error, *problems]))

    def run(self) -> int:
        self.run_dir.mkdir(parents=True, exist_ok=True)
        write_json(self.run_dir / "run.json", self.header)
        self.set_state(phase="starting", message="Getting ready.")
        status = "done"
        try:
            owner = f"latency-measurement sweep {self.run_id} (pid {os.getpid()}): measuring round-trip latency"
            with self.stack.locked(owner, self.lock_wait):
                self.header["original"] = self.stack.snapshot()
                write_json(self.run_dir / "run.json", self.header)
                self.set_state(phase="stopping_audio", original=self.header["original"],
                               message="Stopping the engine and jackd. The guitar is silent from here.")
                log("before: " + self.stack.describe())
                try:
                    self.stack.stop()
                    self.set_state(audio_stopped=self.stack.real or self.mode == "sim")  # sim: for the UI
                    self.measure_all()
                except Cancelled:
                    status = "cancelled"
                    log("cancelled")
                except NoCable:
                    status = "failed"
                    self.error = ("No test tone came back, so nothing was measured. Check the cable "
                                  "(Pisound OUT to Pisound IN) and the Pisound volume knob.")
                finally:
                    self.bring_back()
        except LockHeld as e:
            status, self.error = "failed", str(e)
        except Exception as e:
            status = "failed"
            self.error = "; ".join(filter(None, [self.error, f"{type(e).__name__}: {e}"]))
            (self.run_dir / "error.txt").write_text(traceback.format_exc())
        if self.error and status == "done":
            status = "failed"
        self.header.update(status=status, finished_at=now_iso(), error=self.error,
                           engine_held=self.state["engine_held"])
        write_json(self.run_dir / "run.json", self.header)
        message = {"done": "Finished.", "cancelled": "Cancelled."}.get(status, self.error or "Failed.")
        if self.state["engine_held"]:
            message += (" The audio is still stopped because the cable may still be in: "
                        "unplug it, then start the audio again.")
        self.set_state(phase=status, message=message, error=self.error, live=None, current=None,
                       finished_at=self.header["finished_at"])
        log(message)
        return 0 if status == "done" else 1


# ---------------------------------------------------------------- finish / restore


def finish(out: Path) -> str:
    """Start the audio that a run left stopped ("held") because the cable might still be in."""
    state = read_json(out / "state.json") or {}
    if not state.get("engine_held"):
        return "Nothing to do: no run left the audio stopped."
    if state.get("real_stack"):
        stack = Stack(state.get("original"))
        with stack.locked(f"latency-measurement finish (pid {os.getpid()}): starting the audio again"):
            stack.restore_server()
            stack.restore_engine()
    state.update(engine_held=False, audio_stopped=False, updated_at=time.time(),
                 message="jackd and the engine were started again.")
    write_json(out / "state.json", state)
    return state["message"]


def restore(out: Path) -> str:
    """After a run that died: stop what it left behind and mark the audio as held."""
    state = read_json(out / "state.json") or {}
    if state.get("phase") in FINAL_PHASES or not state:
        return "Nothing to do: the last run ended by itself."
    if pid_alive(state.get("pid")):
        return f"The run is still going (pid {state['pid']}); cancel it instead."
    if state.get("real_stack"):
        stack = Stack(state.get("original"))
        with stack.locked(f"latency-measurement restore (pid {os.getpid()}): cleaning up a dead run"):
            for pid in state.get("rig_pids", []):
                if proc_argv(pid)[:1] and Path(proc_argv(pid)[0]).name in ("jackd", "fxengine", "stdbuf", "jack_iodelay"):
                    _stop_pid(pid, "left-over process")
            stack.stop()  # also clears stray jack_iodelay / test engines
    held = bool(state.get("real_stack"))
    state.update(phase="failed", engine_held=held, audio_stopped=held, live=None, current=None,
                 error="The run died before it finished.", finished_at=now_iso(), updated_at=time.time(),
                 message="The run died before it finished. The audio is still stopped in case the "
                         "cable is in: unplug it, then start the audio again.")
    write_json(out / "state.json", state)
    run_json = out / "runs" / str(state.get("run_id")) / "run.json"
    header = read_json(run_json)
    if header:
        header.update(status="failed", error=state["error"], finished_at=state["finished_at"])
        write_json(run_json, header)
    return state["message"]


# ---------------------------------------------------------------------------- CLI

CHECKLIST = """\
Before a real run:
  1. Turn the amp off, or unplug it from the Pisound OUT socket.
  2. Unplug the guitar from the Pisound IN socket.
  3. Do NOT plug the loopback cable in yet. The run stops the engine first and then
     asks for the cable: one 1/4" cable from the Pisound OUT socket to its IN socket.
The guitar is silent for the whole run (a few minutes); jackd restarts for every
configuration. At the end it asks you to unplug the cable and puts everything back.

Nothing was changed. Re-run with --yes to start."""


def format_table(records: list[dict]) -> str:
    def ms(v: Any) -> str:
        return "-" if v is None else f"{v:.2f}"
    rows = [("configuration", "measured ms", "frames", "model ms", "JACK ms", "JACK frames", "extra ms", "xruns")]
    for r in records:
        rows.append((r.get("label", r.get("id", "?")) + ("" if r.get("status") == "ok" else f" [{r.get('status')}]"),
                     ms(r.get("measured_ms")), "-" if r.get("measured_frames") is None else f"{r['measured_frames']:.1f}",
                     ms(r.get("model_ms")), ms(r.get("jack_ms")), str(r.get("jack_frames") or "-"),
                     ms(r.get("extra_ms")), "-" if r.get("xruns") is None else str(r["xruns"])))
    widths = [max(len(row[i]) for row in rows) for i in range(len(rows[0]))]
    return "\n".join("  ".join(c.ljust(w) if i == 0 else c.rjust(w) for i, (c, w) in enumerate(zip(row, widths)))
                     for row in rows)


def latest_run(out: Path) -> Path | None:
    runs = sorted((out / "runs").glob("*/run.json"))
    return runs[-1].parent if runs else None


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(prog="fxharness.latency", description=__doc__.split("\n\n")[0],
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("command", choices=["run", "show", "finish", "restore", "plans"])
    ap.add_argument("--out", type=Path, default=DEFAULT_OUT, help=f"results directory (default {DEFAULT_OUT})")
    ap.add_argument("--plan", default="full", help="full (default) or quick; see `plans`")
    ap.add_argument("--only", help="comma-separated configuration ids to keep from the plan")
    ap.add_argument("--seconds", type=float, default=8.0, help="measurement time per configuration (default 8)")
    ap.add_argument("--yes", action="store_true", help="really stop the audio and run")
    ap.add_argument("--sandbox", action="store_true",
                    help="use a second, dummy JACK server with a software loop; real audio is not touched")
    ap.add_argument("--simulate", action="store_true", help="no JACK at all: made-up numbers")
    ap.add_argument("--loop", choices=["cable", "software"], default="cable",
                    help="software: a dry run on the real jackd with the tone looped inside JACK "
                         "(no cable, nothing plays; only xruns and JACK's own figures are real)")
    ap.add_argument("--sim-speed", type=float, default=1.0, help="simulation speed-up")
    ap.add_argument("--playback", type=int, default=1, help="output channel the cable is on (default 1)")
    ap.add_argument("--capture", type=int, default=1, help="input channel the cable is on (default 1)")
    ap.add_argument("--device", default="hw:pisound")
    ap.add_argument("--run-id", help="run: name of the run directory (default: the time now); show: which run (default: the newest)")
    ap.add_argument("--note", default="", help="free text saved with the run, e.g. the knob positions")
    ap.add_argument("--controls", default="", help="JSON object of control positions saved with the run")
    ap.add_argument("--cable-timeout", type=float, default=300.0)
    ap.add_argument("--unplug-timeout", type=float, default=900.0)
    ap.add_argument("--wait-lock", type=float, default=0.0,
                    help="seconds to wait for the audio lock if something else holds it")
    args = ap.parse_args(argv)

    if args.command == "plans":
        for name, plan in PLANS.items():
            print(f"{name}: {plan['about']}")
            for c in plan["configs"]:
                print(f"    {c.id:32s} {c.label}")
        return 0
    if args.command == "show":
        run = args.out / "runs" / args.run_id if args.run_id else latest_run(args.out)
        if run is None or not (run / "run.json").exists():
            print(f"no run {args.run_id} in {args.out}" if args.run_id else f"no runs in {args.out}")
            return 1
        header = read_json(run / "run.json") or {}
        print(f"run {header.get('id')} ({header.get('mode')}, {header.get('status')}), "
              f"{header.get('seconds')} s per configuration\n")
        print(format_table(read_records(run / "results.jsonl")))
        return 0
    if args.command == "finish":
        print(finish(args.out))
        return 0
    if args.command == "restore":
        print(restore(args.out))
        return 0

    configs = plan_configs(args.plan)
    if args.only:
        keep = set(args.only.split(","))
        configs = [c for c in configs if c.id in keep]
        if not configs:
            ap.error("--only matched no configuration; see `plans`")
    mode = "sim" if args.simulate else "sandbox" if args.sandbox else "real" if args.loop == "cable" else "dry"
    if mode in ("real", "dry"):
        if not args.yes:
            print(CHECKLIST)
            return 0
        if os.geteuid() == 0:
            ap.error("run as the audio user, not root")
    if mode != "sim":
        missing = [t for t in ("jackd", "jack_iodelay", "jack_wait", "jack_lsp", "jack_connect",
                               "jack_disconnect", "jack_bufsize", "stdbuf") if not shutil.which(t)]
        if missing:
            ap.error(f"missing {', '.join(missing)} (apt install jackd2 jack-example-tools)")
    try:
        controls = json.loads(args.controls) if args.controls else {}
    except ValueError:
        ap.error("--controls must be a JSON object")

    args.out.mkdir(parents=True, exist_ok=True)
    state = read_json(args.out / "state.json") or {}
    if state.get("phase") not in (None, *FINAL_PHASES) and pid_alive(state.get("pid")):
        print(f"a run is already going (pid {state['pid']})")
        return 1
    if state.get("engine_held"):
        print("the last run left the audio stopped; run `finish` first")
        return 1

    global LOG_FILE
    run_id = args.run_id or datetime.now().strftime("%Y-%m-%d_%H%M%S")
    logs = args.out / "runs" / run_id / "logs"
    logs.mkdir(parents=True, exist_ok=True)
    LOG_FILE = args.out / "runs" / run_id / "sweep.log"
    if mode == "sim":
        rig: Any = SimRig(speed=args.sim_speed)
        stack: Stack = NullStack(delay=1.0 / args.sim_speed)
    else:
        rig = JackRig(logs, sandbox=mode == "sandbox", loop=args.loop, device=args.device,
                      playback=args.playback, capture=args.capture)
        stack = NullStack() if mode == "sandbox" else Stack()
    sweep = Sweep(args.out, rig, stack, configs, mode=mode, seconds=args.seconds, run_id=run_id,
                  plan=args.plan, note=args.note, controls=controls, cable_timeout=args.cable_timeout,
                  unplug_timeout=args.unplug_timeout, lock_wait=args.wait_lock)
    for sig in (signal.SIGINT, signal.SIGTERM, signal.SIGHUP):
        signal.signal(sig, sweep.on_signal)
    code = sweep.run()
    print()
    print(format_table(sweep.records))
    print(f"\nresults: {sweep.results_path}")
    return code


if __name__ == "__main__":
    sys.exit(main())

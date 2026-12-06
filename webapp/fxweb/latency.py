"""The Latency page's server side.

    GET    /api/latency               the run in progress (or the last one), past runs, the plans,
                                      and what was measured for the configuration running now
    GET    /api/latency/stream        Server-Sent Events: the same progress, pushed as it changes
    GET    /api/latency/runs/{id}     one run with its records
    DELETE /api/latency/runs/{id}
    POST   /api/latency/run           {"plan": "full"|"quick", "seconds"?: 8}: start a sweep
                                      ("dry": true = on the real jackd but with the tone looped
                                      inside JACK: no cable, nothing plays, only xruns are real)
    POST   /api/latency/cancel        stop after the configuration being measured
    POST   /api/latency/skip          "the cable is already out": stop waiting for the unplug
    POST   /api/latency/finish        start the audio again after a run that left it stopped
    POST   /api/latency/restore       clean up after a run that died

The measuring is done by harness/fxharness/latency.py, a separate process: it
stops jackd and the engine, so the web app loses the engine while it runs, and
it has to outlive a web app restart. This module only starts that process and
relays the files it writes (state.json, runs/<id>/run.json, results.jsonl).
Control latency doesn't matter here, so "live" is the server looking at those
files a few times a second and pushing what changed.

Where a real measurement exists for the configuration jackd is running now, the
health tile's latency uses it (`apply_measured`).
"""

from __future__ import annotations

import asyncio
import json
import os
import re
import shutil
import signal
import subprocess
import sys
import time
from datetime import datetime
from pathlib import Path
from typing import Any, Callable

from fastapi import FastAPI, HTTPException, Request
from fastapi.responses import StreamingResponse

from fxharness import latency as sweep

from .catalog import REPO_ROOT

DEFAULT_DIR = REPO_ROOT / "profiles" / "latency"
MODES = ("real", "sandbox", "sim")
SECONDS_DEFAULT, SECONDS_MIN, SECONDS_MAX = 8.0, 2.0, 120.0
OVERHEAD_S = 6.0  # rough time to restart jackd and settle, per configuration
_RUN_ID = re.compile(r"^[A-Za-z0-9_.-]{1,64}$")


class LatencyError(RuntimeError):
    """The request can't be done right now (a run is going, nothing to cancel, ...)."""


class LatencyStore:
    """Reads what the sweep writes. Never writes, except to delete a finished run."""

    def __init__(self, root: Path):
        self.root = Path(root)
        self.runs_dir = self.root / "runs"
        self._best_cache: tuple[Any, dict] | None = None

    def state(self) -> dict | None:
        st = sweep.read_json(self.root / "state.json")
        if not isinstance(st, dict):
            return None
        final = st.get("phase") in sweep.FINAL_PHASES
        st["running"] = not final and sweep.pid_alive(st.get("pid"))
        st["died"] = not final and not st["running"]
        st.pop("original", None)  # process command lines: not for the page
        st.pop("rig_pids", None)
        return st

    def run(self, run_id: str) -> dict | None:
        if not _RUN_ID.match(run_id or ""):
            return None
        header = sweep.read_json(self.runs_dir / run_id / "run.json")
        if not isinstance(header, dict):
            return None
        header.pop("original", None)
        header["records"] = sweep.read_records(self.runs_dir / run_id / "results.jsonl")
        return header

    def runs(self) -> list[dict]:
        """Newest first, without the records."""
        out = []
        for path in sorted(self.runs_dir.glob("*/run.json"), reverse=True):
            run = self.run(path.parent.name)
            if run is None:
                continue
            ok = [r for r in run["records"] if r.get("status") == "ok"]
            out.append({k: run.get(k) for k in ("id", "started_at", "finished_at", "status", "mode",
                                                "plan", "seconds", "note", "error")}
                       | {"configs": len(run.get("configs") or []), "measured": len(ok)})
        return out

    def delete(self, run_id: str) -> None:
        if self.run(run_id) is None:
            raise KeyError(run_id)
        st = self.state()
        if st and st["running"] and st.get("run_id") == run_id:
            raise LatencyError("that run is still going")
        shutil.rmtree(self.runs_dir / run_id)

    def stamp(self) -> tuple:
        """Changes whenever the sweep has written something."""
        def mtime(p: Path) -> int:
            try:
                return p.stat().st_mtime_ns
            except OSError:
                return 0
        st = sweep.read_json(self.root / "state.json") or {}
        run_dir = self.runs_dir / str(st.get("run_id"))
        return (mtime(self.root / "state.json"), mtime(run_dir / "results.jsonl"),
                mtime(run_dir / "run.json"), mtime(self.runs_dir),
                st.get("phase") not in sweep.FINAL_PHASES and sweep.pid_alive(st.get("pid")))

    def measured(self, mode: str) -> dict[tuple, dict]:
        """(rate, buffer, periods, sync, switched) -> the newest good record, for runs of `mode`.

        Through the engine beats the direct path for the same key: it is the path the guitar takes.
        """
        key = (mode, tuple(sorted((p.parent.name, p.stat().st_mtime_ns)
                                  for p in self.runs_dir.glob("*/results.jsonl"))))
        if self._best_cache and self._best_cache[0] == key:
            return self._best_cache[1]
        best: dict[tuple, dict] = {}
        for path in sorted(self.runs_dir.glob("*/run.json"), reverse=True):  # newest first
            run = self.run(path.parent.name)
            if run is None or run.get("mode") != mode:
                continue
            found: dict[tuple, dict] = {}
            for r in run["records"]:
                if r.get("status") != "ok" or r.get("measured_ms") is None:
                    continue
                k = (r.get("rate"), r.get("buffer"), r.get("periods"), bool(r.get("sync")), bool(r.get("switched")))
                if k not in found or (r.get("path") == "engine" and found[k].get("path") != "engine"):
                    found[k] = r | {"run_started_at": run.get("started_at")}
            for k, r in found.items():
                best.setdefault(k, r)
        self._best_cache = (key, best)
        return best

    def lookup(self, mode: str, cfg: dict) -> dict | None:
        """The measurement for a running configuration {rate, buffer, periods, sync, started_buffer}."""
        best = self.measured(mode)
        switched = cfg.get("started_buffer") not in (None, cfg["buffer"])
        base = (cfg["rate"], cfg["buffer"], cfg["periods"], bool(cfg["sync"]))
        return best.get(base + (switched,)) or best.get(base + (not switched,))


class LatencyRunner:
    """Starts the sweep process and passes on cancel / skip / finish."""

    def __init__(self, store: LatencyStore, mode: str = "sim", *,
                 controls: Callable[[], dict] | None = None, python: str = sys.executable,
                 sim_speed: float = 1.0):
        if mode not in MODES:
            raise ValueError(f"unknown latency mode '{mode}'; choose from {MODES}")
        self.store = store
        self.mode = mode
        self.controls = controls
        self.python = python
        self.sim_speed = sim_speed
        self._proc: subprocess.Popen | None = None
        self._jackd: tuple[float, dict | None] = (0.0, None)

    # -- what is running now

    def running_config(self, health: dict) -> dict | None:
        """rate / buffer / periods / sync of the audio path as it runs now, if it can be known."""
        buffer, rate = health.get("buffer_size"), health.get("sample_rate")
        if not buffer or not rate:
            return None
        if self.mode == "sim":  # the fake engine: pretend jackd runs with its defaults
            return {"rate": rate, "buffer": buffer, "periods": 2, "sync": False, "started_buffer": buffer}
        now = time.monotonic()
        if now - self._jackd[0] > 3.0:
            self._jackd = (now, sweep.running_jackd())
        jd = self._jackd[1]
        if jd is None:
            return None
        return {"rate": rate, "buffer": buffer, "periods": jd["periods"], "sync": jd["sync"],
                "started_buffer": jd["buffer"]}

    def apply_measured(self, health: dict) -> dict:
        """Put the measured round trip on the health tile where one exists for what's running."""
        health["latency_source"] = "estimate" if health.get("latency_ms") is not None else None
        cfg = self.running_config(health) if health.get("running") else None
        rec = self.store.lookup(self.mode, cfg) if cfg and self.mode != "sandbox" else None
        if rec:
            health.update(latency_estimate_ms=health.get("latency_ms"), latency_ms=round(rec["measured_ms"], 2),
                          latency_measured=True, latency_source="measured", latency_measured_at=rec.get("at"))
        return health

    def overview(self, health: dict) -> dict:
        st = self.store.state()
        cfg = self.running_config(health) if health.get("running") else None
        rec = self.store.lookup(self.mode, cfg) if cfg and self.mode != "sandbox" else None
        by_buffer = {}
        if cfg:
            for (rate, buf, periods, sync, switched), r in self.store.measured(self.mode).items():
                if (rate, periods, sync) == (cfg["rate"], cfg["periods"], cfg["sync"]) and not switched:
                    by_buffer[str(buf)] = r["measured_ms"]
        plans = {}
        for name, plan in sweep.PLANS.items():
            plans[name] = {"title": plan["title"], "about": plan["about"],
                           "configs": [c.to_dict() for c in plan["configs"]]}
        return {
            "mode": self.mode, "state": st,
            "run": self.store.run(st["run_id"]) if st and st.get("run_id") else None,
            "runs": self.store.runs(), "plans": plans,
            "seconds": {"default": SECONDS_DEFAULT, "min": SECONDS_MIN, "max": SECONDS_MAX,
                        "overhead": OVERHEAD_S},
            "now": {"config": cfg, "measured": rec,
                    "model_ms": round(sweep.model_ms(cfg["buffer"], cfg["rate"]), 3) if cfg else None},
            "by_buffer": by_buffer,
        }

    def progress(self) -> dict:
        st = self.store.state()
        return {"state": st, "run": self.store.run(st["run_id"]) if st and st.get("run_id") else None}

    # -- actions

    def _busy(self) -> dict | None:
        if self._proc is not None and self._proc.poll() is not None:
            self._proc = None  # reap
        st = self.store.state()
        return st if st and st["running"] else None

    def _command(self, *args: str) -> list[str]:
        return [self.python, "-m", "fxharness.latency", *args, "--out", str(self.store.root)]

    def _env(self) -> dict[str, str]:
        harness = str(Path(sweep.__file__).resolve().parents[1])
        path = os.environ.get("PYTHONPATH")
        return dict(os.environ, PYTHONPATH=harness + (os.pathsep + path if path else ""), PYTHONUNBUFFERED="1")

    def start(self, plan: str = "full", seconds: float = SECONDS_DEFAULT, dry: bool = False) -> str:
        if plan not in sweep.PLANS:
            raise ValueError(f"unknown plan '{plan}'; choose from {sorted(sweep.PLANS)}")
        if self._busy():
            raise LatencyError("a measurement is already running")
        st = self.store.state()
        if st and st.get("engine_held"):
            raise LatencyError("the last run left the audio stopped; start the audio again first")
        if st and st["died"]:
            raise LatencyError("the last run died before it finished; clean up first")
        run_id = datetime.now().strftime("%Y-%m-%d_%H%M%S")
        args = ["run", "--yes", "--plan", plan, "--seconds", f"{seconds:g}", "--run-id", run_id]
        if self.controls is not None:
            args += ["--controls", json.dumps(self.controls())]
        if self.mode == "sim":
            args += ["--simulate", "--sim-speed", f"{self.sim_speed:g}"]
        elif self.mode == "sandbox":
            args += ["--sandbox"]
        elif dry:
            args += ["--loop", "software"]
        argv = self._command(*args)
        self.store.root.mkdir(parents=True, exist_ok=True)
        if self.mode == "real" and os.environ.get("INVOCATION_ID") and shutil.which("systemd-run"):
            # We are a systemd service: niced, without real-time limits, and anything we start
            # dies with us. The sweep restarts jackd, so it gets a unit of its own.
            env = self._env()
            unit = ["sudo", "-n", "systemd-run", "--collect", "--quiet", f"--unit=fxbox-latency-{run_id}",
                    f"--uid={os.getuid()}", f"--gid={os.getgid()}", "-p", "LimitRTPRIO=95",
                    "-p", "LimitMEMLOCK=infinity", "-p", "KillMode=process",
                    f"--working-directory={REPO_ROOT}", f"--setenv=HOME={Path.home()}",
                    f"--setenv=PYTHONPATH={env['PYTHONPATH']}", "--setenv=PYTHONUNBUFFERED=1"]
            r = subprocess.run(unit + argv, capture_output=True, text=True, timeout=20)
            if r.returncode != 0:
                raise LatencyError(f"could not start the sweep: {r.stderr.strip() or r.returncode}")
        else:
            self._proc = subprocess.Popen(argv, env=self._env(), cwd=REPO_ROOT, stdin=subprocess.DEVNULL,
                                          stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                                          start_new_session=True)
        deadline = time.monotonic() + 5.0
        while time.monotonic() < deadline:  # answer once the run shows up in state.json
            st = sweep.read_json(self.store.root / "state.json") or {}
            if st.get("run_id") == run_id:
                return run_id
            if self._proc is not None and self._proc.poll() is not None:
                break
            time.sleep(0.05)
        raise LatencyError("the sweep did not start; see the web app's log")

    def cancel(self) -> None:
        st = self._busy()
        if not st:
            raise LatencyError("no measurement is running")
        (self.store.runs_dir / st["run_id"] / "cancel").touch()
        try:
            os.kill(st["pid"], signal.SIGTERM)
        except OSError:
            pass

    def skip(self) -> None:
        st = self._busy()
        if not st or st.get("phase") != "waiting_for_unplug":
            raise LatencyError("nothing is waiting for the cable")
        (self.store.runs_dir / st["run_id"] / "skip").touch()

    def _run_command(self, name: str) -> str:
        if self._busy():
            raise LatencyError("a measurement is running")
        r = subprocess.run(self._command(name), env=self._env(), cwd=REPO_ROOT,
                           capture_output=True, text=True, timeout=90)
        if r.returncode != 0:
            raise LatencyError((r.stderr or r.stdout).strip().splitlines()[-1] if (r.stderr or r.stdout).strip()
                               else f"{name} failed")
        return r.stdout.strip()

    def finish(self) -> str:
        return self._run_command("finish")

    def restore(self) -> str:
        return self._run_command("restore")


def add_latency_routes(app: FastAPI, runner: LatencyRunner, health: Callable[[], dict], body_json) -> None:
    store = runner.store

    def guard(fn, *a):
        try:
            return fn(*a)
        except LatencyError as e:
            raise HTTPException(409, str(e)) from None
        except ValueError as e:
            raise HTTPException(422, str(e)) from None

    @app.get("/api/latency")
    async def latency_overview():
        return await asyncio.to_thread(lambda: runner.overview(health()))

    @app.get("/api/latency/runs/{run_id}")
    async def latency_run(run_id: str):
        run = store.run(run_id)
        if run is None:
            raise HTTPException(404, f"no run '{run_id}'")
        return run

    @app.delete("/api/latency/runs/{run_id}")
    async def latency_delete(run_id: str):
        try:
            guard(store.delete, run_id)
        except KeyError:
            raise HTTPException(404, f"no run '{run_id}'") from None
        return {"deleted": run_id}

    @app.post("/api/latency/run")
    async def latency_start(request: Request):
        raw = await request.body()
        body = await body_json(request) if raw.strip() else {}
        if not isinstance(body, dict):
            raise HTTPException(422, "body must be a JSON object")
        plan = body.get("plan", "full")
        seconds = body.get("seconds", SECONDS_DEFAULT)
        if not isinstance(plan, str):
            raise HTTPException(422, "'plan' must be a string")
        if isinstance(seconds, bool) or not isinstance(seconds, (int, float)) or not SECONDS_MIN <= seconds <= SECONDS_MAX:
            raise HTTPException(422, f"'seconds' must be a number from {SECONDS_MIN:g} to {SECONDS_MAX:g}")
        run_id = await asyncio.to_thread(guard, runner.start, plan, float(seconds), body.get("dry") is True)
        return {"run_id": run_id} | runner.progress()

    @app.post("/api/latency/cancel")
    async def latency_cancel():
        guard(runner.cancel)
        return runner.progress()

    @app.post("/api/latency/skip")
    async def latency_skip():
        guard(runner.skip)
        return runner.progress()

    @app.post("/api/latency/finish")
    async def latency_finish():
        message = await asyncio.to_thread(guard, runner.finish)
        return {"message": message} | runner.progress()

    @app.post("/api/latency/restore")
    async def latency_restore():
        message = await asyncio.to_thread(guard, runner.restore)
        return {"message": message} | runner.progress()

    @app.get("/api/latency/stream")
    async def latency_stream(request: Request, limit: int = 0):
        async def events():
            yield "retry: 1000\n\n"
            last, sent, quiet = None, 0, 0.0
            while True:
                stamp = store.stamp()
                if stamp != last:
                    last, quiet = stamp, 0.0
                    yield f"data: {json.dumps(runner.progress())}\n\n"
                    sent += 1
                    if limit and sent >= limit:
                        break
                await asyncio.sleep(0.25)
                quiet += 0.25
                if quiet >= 2.0:
                    quiet = 0.0
                    if await request.is_disconnected():
                        break
                    yield ": keepalive\n\n"

        return StreamingResponse(events(), media_type="text/event-stream",
                                 headers={"Cache-Control": "no-cache", "X-Accel-Buffering": "no"})

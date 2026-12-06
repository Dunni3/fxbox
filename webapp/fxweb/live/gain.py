"""Gain staging: is the input level right, and when did it last clip?

The Pisound's gain and volume knobs are analog; software can't read them. What
the box *can* do is listen. So this module keeps three things:

    LevelWatch   always-on peak and clip tracking, fed every block by the hub's
                 reader thread (so it counts whether or not a Live page is open)
    gain check   "play your hardest for 15 s" -> a verdict in plain words and
                 how many dB to turn the input gain up or down
    GainNotes    a small JSON file where the knob and slider positions are
                 written down by hand, next to the result of the last check

All of it runs in the web server's threads, never in the audio engine.
"""

from __future__ import annotations

import json
import math
import threading
import time
from pathlib import Path
from typing import Any, Callable

import numpy as np

CLIP_LEVEL = 0.999      # a sample this close to full scale counts as clipped (same as the meters)
SILENT_DB = -40.0       # a check that never gets louder than this heard no playing
TARGET_HI_DB = -6.0     # hard playing should peak between these two
TARGET_LO_DB = -12.0
AIM_DB = -8.0           # what "turn up/down N dB" steers towards
CHECK_MIN_S, CHECK_MAX_S, CHECK_DEFAULT_S = 3.0, 120.0, 15.0

# The controls in this box's chain, in signal order. Positions are typed in by hand.
DEFAULT_CONTROLS = [
    {"id": "guitar_volume", "label": "Guitar volume slider", "role": "gain", "position": ""},
    {"id": "guitar_eq", "label": "Guitar EQ sliders", "role": "gain", "position": ""},
    {"id": "pisound_gain", "label": "Pisound gain knob", "role": "gain", "position": ""},
    {"id": "pisound_volume", "label": "Pisound volume knob", "role": "volume", "position": ""},
    {"id": "amp", "label": "Amp", "role": "volume", "position": ""},
]
POSITION_MAX = 200
NOTES_MAX = 2000


def _db(x: float) -> float:
    return round(20.0 * math.log10(x), 1) if x > 1e-6 else -120.0


def _show(db: float) -> str:
    """A level for a sentence, with a real minus sign like the rest of the page."""
    return f"{db:.1f}".replace("-", "\u2212")


HOW_DOWN = ("Turn down the Pisound gain knob. If it is already at its anticlockwise stop, pull the "
            "guitar's volume slider down instead. The Pisound volume knob and the amp come after the "
            "converter, so they don't change this number.")
HOW_UP = ("Push the guitar's volume slider up first; once it is at the top, turn up the Pisound gain "
          "knob. Then check again.")


def verdict(peak_db: float, clips: int) -> dict[str, Any]:
    """What a check's loudest input peak means, and what to do about it.

    kind: silent | clipped | hot | good | low.  change_db: how far to move the
    input gain (negative = turn down), or None when nothing should move.
    how: which control to move, or None.
    """
    v = _verdict(peak_db, clips)
    c = v["change_db"]
    v["how"] = None if c is None else HOW_DOWN if c < 0 else HOW_UP
    return v


def _verdict(peak_db: float, clips: int) -> dict[str, Any]:
    if clips > 0 or peak_db >= _db(CLIP_LEVEL):
        return {"kind": "clipped", "change_db": -6,
                "title": "Clipping: turn the input down",
                "text": (f"The input hit the ceiling {clips} time{'s' if clips != 1 else ''}. "
                         if clips else "The input reached the ceiling. ") +
                        "Once it clips there is no telling how far over it went, so take off "
                        "about 6 dB and check again."}
    if peak_db < SILENT_DB:
        return {"kind": "silent", "change_db": None,
                "title": "Didn't hear any hard playing",
                "text": f"The loudest moment was {_show(peak_db)} dBFS. Start the check, then play "
                        "as hard as you ever would until it finishes."}
    headroom = -peak_db
    if peak_db > TARGET_HI_DB:
        down = max(1, math.ceil(peak_db - AIM_DB))
        return {"kind": "hot", "change_db": -down,
                "title": "No clipping, but too close",
                "text": f"Loudest peak {_show(peak_db)} dBFS: only {headroom:.1f} dB of headroom. "
                        f"Turn the input down about {down} dB so a harder strum can't clip."}
    if peak_db >= TARGET_LO_DB:
        return {"kind": "good", "change_db": None,
                "title": "Good: leave it",
                "text": f"Loudest peak {_show(peak_db)} dBFS, {headroom:.1f} dB of headroom, no clipping. "
                        "That is where hard playing should sit."}
    up = max(1, round(AIM_DB - peak_db))
    return {"kind": "low", "change_db": up,
            "title": "Safe, but lower than it needs to be",
            "text": f"Loudest peak {_show(peak_db)} dBFS. Nothing is wrong, the signal just sits "
                    f"closer to the noise than it has to. You can turn the input up about {up} dB."}


class LevelWatch:
    """Peak, clip events and last-clip time per channel, since the last reset.

    A clip event is a run of blocks that reach full scale: it is counted once
    when the level gets there and again only after it has dropped back.
    """

    def __init__(self, on_check_done: Callable[[dict], None] | None = None,
                 clock: Callable[[], float] = time.time):
        self._lock = threading.Lock()
        self._clock = clock
        self._on_check_done = on_check_done
        self._names: list[str] = []
        self._sr = 48000
        self._since = clock()
        self._heard_s = 0.0
        self._peak: list[float] = []
        self._clips: list[int] = []
        self._clipped_samples: list[int] = []
        self._last_clip: list[float | None] = []
        self._clipping: list[bool] = []
        self._check: dict[str, Any] | None = None   # the running check
        self._last_check: dict[str, Any] | None = None

    # ---------------------------------------------------------------- feeding

    def _reset_locked(self, names: list[str]) -> None:
        n = len(names)
        self._names = list(names)
        self._since = self._clock()
        self._heard_s = 0.0
        self._peak = [0.0] * n
        self._clips = [0] * n
        self._clipped_samples = [0] * n
        self._last_clip = [None] * n
        self._clipping = [False] * n

    def reset(self) -> None:
        """Start counting again from now (the Reset button)."""
        with self._lock:
            self._reset_locked(self._names)

    def feed(self, block: np.ndarray, names: list[str], sample_rate: int) -> None:
        """One block of planar audio (channels, n) from the reader thread."""
        if block.shape[1] == 0:
            return
        a = np.abs(block)
        peaks = a.max(axis=1)
        over = (a >= CLIP_LEVEL).sum(axis=1)
        done = None
        with self._lock:
            if list(names) != self._names or len(self._peak) != block.shape[0]:
                self._reset_locked(list(names)[: block.shape[0]] or
                                   [f"ch{i + 1}" for i in range(block.shape[0])])
                self._check = None  # a different source: the check no longer means anything
            self._sr = sample_rate
            self._heard_s += block.shape[1] / sample_rate
            now = self._clock()
            chk = self._check
            for c in range(block.shape[0]):
                p, clipping = float(peaks[c]), bool(peaks[c] >= CLIP_LEVEL)
                new_event = clipping and not self._clipping[c]
                self._clipping[c] = clipping
                self._peak[c] = max(self._peak[c], p)
                self._clipped_samples[c] += int(over[c])
                if new_event:
                    self._clips[c] += 1
                if clipping:
                    self._last_clip[c] = now
                if chk is not None:
                    chk["peak"][c] = max(chk["peak"][c], p)
                    chk["clipped_samples"][c] += int(over[c])
                    # A clip already in progress when the check starts still counts in it.
                    if new_event or (clipping and not chk["seen"][c]):
                        chk["clips"][c] += 1
                    chk["seen"][c] = True
            if chk is not None:
                chk["frames"] += block.shape[1]
                if chk["frames"] >= chk["want_frames"]:
                    done = self._finish_check_locked()
        if done is not None and self._on_check_done is not None:
            self._on_check_done(done)

    # ---------------------------------------------------------------- the check

    def start_check(self, seconds: float = CHECK_DEFAULT_S) -> dict[str, Any]:
        with self._lock:
            n = len(self._names)
            if n == 0:
                raise RuntimeError("no live signal to check")
            self._check = {"seconds": float(seconds), "want_frames": int(seconds * self._sr), "frames": 0,
                           "started": self._clock(), "peak": [0.0] * n, "clips": [0] * n,
                           "clipped_samples": [0] * n, "seen": [False] * n}
            return self._check_status_locked()

    def cancel_check(self) -> None:
        with self._lock:
            self._check = None

    def _input_index(self) -> int:
        return self._names.index("in") if "in" in self._names else 0

    def _finish_check_locked(self) -> dict[str, Any]:
        chk, self._check = self._check, None
        assert chk is not None
        i = self._input_index()
        peak_db = _db(chk["peak"][i])
        res: dict[str, Any] = {
            "at": chk["started"], "seconds": chk["seconds"], "channel": self._names[i],
            "peak_db": peak_db, "clips": chk["clips"][i], "clipped_samples": chk["clipped_samples"][i],
            "channels": [{"name": n, "peak_db": _db(chk["peak"][c]), "clips": chk["clips"][c],
                          "clipped_samples": chk["clipped_samples"][c]} for c, n in enumerate(self._names)],
        }
        res |= verdict(peak_db, chk["clips"][i])
        # The output is a separate question: effects can add level after a clean input.
        outs = [ch for c, ch in enumerate(res["channels"]) if c != i and ch["clips"] > 0]
        res["output_note"] = (
            f"The output (“{outs[0]['name']}”) went over the ceiling {outs[0]['clips']} "
            f"time{'s' if outs[0]['clips'] != 1 else ''} during the check. That is the preset adding "
            "level after the input (echoes, a gain boost), so lower the preset's gain; the knobs can't fix it."
        ) if outs and res["kind"] != "clipped" else None
        self._last_check = res
        return res

    def _check_status_locked(self) -> dict[str, Any] | None:
        chk = self._check
        if chk is None:
            return None
        i = self._input_index()
        return {"seconds": chk["seconds"],
                "remaining_s": round(max(0.0, (chk["want_frames"] - chk["frames"]) / self._sr), 1),
                "peak_db": _db(chk["peak"][i]), "clips": chk["clips"][i]}

    # ---------------------------------------------------------------- reading

    def snapshot(self) -> dict[str, Any]:
        """Small enough to ride along in every stream frame."""
        with self._lock:
            return {
                "now": round(self._clock(), 1),  # the box's clock, so "N min ago" doesn't need the phone's
                "since": round(self._since, 1), "heard_s": round(self._heard_s, 1),
                "channels": [{"name": n, "peak_db": _db(self._peak[c]), "clips": self._clips[c],
                              "clipped_samples": self._clipped_samples[c],
                              "last_clip": None if self._last_clip[c] is None else round(self._last_clip[c], 1)}
                             for c, n in enumerate(self._names)],
                "check": self._check_status_locked(),
                "last_check": self._last_check,
            }


class GainNotes:
    """The hand-written record: where each control sits, and the last check's result."""

    def __init__(self, path: Path):
        self.path = Path(path)
        self._lock = threading.Lock()
        self._data = self._load()

    def _load(self) -> dict[str, Any]:
        data: dict[str, Any] = {"controls": [dict(c) for c in DEFAULT_CONTROLS], "notes": "",
                                "updated": None, "last_check": None}
        try:
            saved = json.loads(self.path.read_text())
        except (OSError, ValueError):
            return data
        if not isinstance(saved, dict):
            return data
        positions = {c.get("id"): c.get("position") for c in saved.get("controls", []) if isinstance(c, dict)}
        for c in data["controls"]:
            if isinstance(positions.get(c["id"]), str):
                c["position"] = positions[c["id"]][:POSITION_MAX]
        if isinstance(saved.get("notes"), str):
            data["notes"] = saved["notes"][:NOTES_MAX]
        if isinstance(saved.get("updated"), (int, float)):
            data["updated"] = saved["updated"]
        if isinstance(saved.get("last_check"), dict):
            data["last_check"] = saved["last_check"]
        return data

    def _save_locked(self) -> None:
        tmp = self.path.with_name(self.path.name + ".tmp")
        try:
            self.path.parent.mkdir(parents=True, exist_ok=True)
            tmp.write_text(json.dumps(self._data, indent=2))
            tmp.replace(self.path)
        except OSError:
            pass  # not fatal: the card just won't survive a restart

    def get(self) -> dict[str, Any]:
        with self._lock:
            return json.loads(json.dumps(self._data))

    def update(self, positions: dict[str, str] | None = None, notes: str | None = None) -> dict[str, Any]:
        """Set some positions and/or the notes. Unknown control ids are an error."""
        with self._lock:
            known = {c["id"]: c for c in self._data["controls"]}
            for cid, pos in (positions or {}).items():  # check everything before changing anything
                if cid not in known:
                    raise ValueError(f"no control '{cid}'")
                if not isinstance(pos, str) or len(pos) > POSITION_MAX:
                    raise ValueError(f"position of '{cid}' must be text of at most {POSITION_MAX} characters")
            if notes is not None and (not isinstance(notes, str) or len(notes) > NOTES_MAX):
                raise ValueError(f"'notes' must be text of at most {NOTES_MAX} characters")
            for cid, pos in (positions or {}).items():
                known[cid]["position"] = pos.strip()
            if notes is not None:
                self._data["notes"] = notes.strip()
            self._data["updated"] = round(time.time(), 1)
            self._save_locked()
        return self.get()

    def record_check(self, result: dict[str, Any], preset_name: str | None = None) -> None:
        """Keep the last check that actually heard playing, with the positions as written then."""
        if result.get("kind") == "silent":
            return
        with self._lock:
            self._data["last_check"] = {
                k: result.get(k) for k in ("at", "seconds", "channel", "peak_db", "clips", "kind", "title",
                                           "change_db")
            } | {"preset": preset_name,
                 "positions": {c["id"]: c["position"] for c in self._data["controls"]}}
            self._save_locked()

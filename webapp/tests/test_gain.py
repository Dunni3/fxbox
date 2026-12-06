"""Gain staging: always-on clip counting, the "play your hardest" check, and the positions card."""

import json
import time

import numpy as np
import pytest
from fastapi.testclient import TestClient

from fxweb.live.gain import DEFAULT_CONTROLS, GainNotes, LevelWatch, verdict
from fxweb.live.hub import LiveHub
from fxweb.live.recordings import RecordingStore
from fxweb.live.sources import Source
from fxweb.server import create_app

SR = 48000
NAMES = ["in", "out"]


def block(in_amp, out_amp=None, n=2400):
    """One 50 ms block: a 220 Hz sine on each channel at the given peak amplitudes."""
    t = np.arange(n) / SR
    s = np.sin(2 * np.pi * 220 * t + np.pi / 2).astype(np.float32)  # starts at its peak
    return np.stack([in_amp * s, (in_amp if out_amp is None else out_amp) * s]).astype(np.float32)


def amp(db):
    return 10 ** (db / 20)


class Clock:
    def __init__(self, t=1000.0):
        self.t = t

    def __call__(self):
        return self.t


# ------------------------------------------------------------------ verdict

@pytest.mark.parametrize("peak_db, clips, kind, change", [
    (0.0, 12, "clipped", -6),
    (0.0, 0, "clipped", -6),      # reached the ceiling in one block: still a clip
    (-1.4, 0, "hot", -7),         # tonight's "gain at 10 o'clock" reading: 6.6 dB above the aim
    (-3.8, 0, "hot", -5),
    (-5.9, 0, "hot", -3),
    (-6.0, 0, "good", None),
    (-7.9, 0, "good", None),      # tonight's final setting
    (-12.0, 0, "good", None),
    (-12.5, 0, "low", 4),
    (-30.0, 0, "low", 22),
    (-55.0, 0, "silent", None),
])
def test_verdict(peak_db, clips, kind, change):
    v = verdict(peak_db, clips)
    assert (v["kind"], v["change_db"]) == (kind, change)
    assert v["title"] and v["text"]
    if change is None:
        assert v["how"] is None
    elif change < 0:
        assert "Pisound gain knob" in v["how"] and "volume knob and the amp" in v["how"]
    else:
        assert "slider up" in v["how"]


def test_verdict_names_the_numbers():
    assert "\u22127.9 dBFS" in verdict(-7.9, 0)["text"] and "7.9 dB of headroom" in verdict(-7.9, 0)["text"]
    assert "about 7 dB" in verdict(-1.4, 0)["text"]
    assert "12 times" in verdict(0.0, 12)["text"] and "1 time." in verdict(0.0, 1)["text"]


# ------------------------------------------------------------------ LevelWatch

def test_clip_events_are_counted_once_per_run_with_the_time_of_the_last():
    clock = Clock()
    w = LevelWatch(clock=clock)
    w.feed(block(0.3), NAMES, SR)
    clock.t = 1010.0
    for _ in range(3):                      # one clip lasting three blocks
        w.feed(block(1.0, 0.3), NAMES, SR)
    clock.t = 1020.0
    w.feed(block(0.3), NAMES, SR)
    clock.t = 1030.0
    w.feed(block(1.0, 0.3), NAMES, SR)      # a second one
    clock.t = 1040.0
    w.feed(block(0.3), NAMES, SR)
    s = w.snapshot()
    cin, cout = s["channels"]
    assert (cin["name"], cin["clips"], cin["last_clip"], cin["peak_db"]) == ("in", 2, 1030.0, 0.0)
    assert cin["clipped_samples"] > 0
    assert (cout["clips"], cout["last_clip"], cout["clipped_samples"]) == (0, None, 0)
    assert abs(cout["peak_db"] - (-10.5)) < 0.1
    assert s["since"] == 1000.0 and s["now"] == 1040.0
    assert abs(s["heard_s"] - 6 * 0.05) < 1e-6


def test_reset_starts_the_count_again():
    clock = Clock()
    w = LevelWatch(clock=clock)
    w.feed(block(1.0), NAMES, SR)
    clock.t = 2000.0
    w.reset()
    w.feed(block(0.1), NAMES, SR)
    s = w.snapshot()
    assert s["since"] == 2000.0 and [c["clips"] for c in s["channels"]] == [0, 0]
    assert abs(s["channels"][0]["peak_db"] - (-20.0)) < 0.1


def test_a_different_source_resets_the_count():
    w = LevelWatch()
    w.feed(block(1.0), NAMES, SR)
    w.feed(block(0.2)[:1], ["mic"], SR)
    s = w.snapshot()
    assert [c["name"] for c in s["channels"]] == ["mic"] and s["channels"][0]["clips"] == 0


def run_check(w, blocks, seconds=1.0):
    w.feed(block(0.01), NAMES, SR)  # the source is up
    w.start_check(seconds)
    for b in blocks:
        w.feed(b, NAMES, SR)
    return w.snapshot()


def test_check_gives_a_verdict_after_the_asked_time_and_no_earlier():
    done = []
    w = LevelWatch(on_check_done=done.append)
    s = run_check(w, [block(amp(-20))] * 10 + [block(amp(-7.9))] * 9)  # 19 of the 20 blocks
    assert 0 < s["check"]["remaining_s"] <= 0.1  # one 50 ms block to go (shown to 0.1 s)
    assert s["check"]["peak_db"] == -7.9 and not done and s["last_check"] is None
    w.feed(block(amp(-30)), NAMES, SR)
    s = w.snapshot()
    assert s["check"] is None and len(done) == 1
    r = s["last_check"]
    assert r == done[0]
    assert (r["kind"], r["channel"], r["peak_db"], r["clips"], r["seconds"]) == ("good", "in", -7.9, 0, 1.0)
    assert r["output_note"] is None
    assert [c["name"] for c in r["channels"]] == NAMES


def test_check_only_judges_what_it_heard_itself():
    """A clip before the check started doesn't spoil it; the lifetime count keeps it."""
    w = LevelWatch()
    w.feed(block(1.0), NAMES, SR)
    w.feed(block(0.1), NAMES, SR)
    w.start_check(1.0)
    for _ in range(20):
        w.feed(block(amp(-9)), NAMES, SR)
    s = w.snapshot()
    assert s["last_check"]["kind"] == "good" and s["last_check"]["clips"] == 0
    assert s["channels"][0]["clips"] == 1


def test_check_counts_a_clip_already_in_progress_and_ones_during_it():
    w = LevelWatch()
    w.feed(block(1.0), NAMES, SR)           # clipping when the button is pressed
    w.start_check(1.0)
    for b in [block(1.0)] * 2 + [block(0.2)] * 8 + [block(1.0)] + [block(0.2)] * 9:
        w.feed(b, NAMES, SR)
    r = w.snapshot()["last_check"]
    assert (r["kind"], r["clips"], r["change_db"]) == ("clipped", 2, -6)
    assert "Pisound gain knob" in r["how"]


def test_check_says_when_only_the_output_clipped():
    """A clean input with a preset that adds level: the knobs aren't the fix."""
    w = LevelWatch()
    r = run_check(w, [block(amp(-8), 1.0)] * 20)["last_check"]
    assert r["kind"] == "good" and r["clips"] == 0
    assert "preset" in r["output_note"] and "“out”" in r["output_note"]


def test_check_with_no_playing_is_silent_and_can_be_cancelled():
    w = LevelWatch()
    assert run_check(w, [block(amp(-60))] * 20)["last_check"]["kind"] == "silent"
    w.start_check(1.0)
    w.cancel_check()
    w.feed(block(0.5), NAMES, SR)
    assert w.snapshot()["check"] is None
    with pytest.raises(RuntimeError, match="no live signal"):
        LevelWatch().start_check(1.0)


# ------------------------------------------------------------------ GainNotes

def test_notes_start_with_this_boxs_controls_and_survive_a_restart(tmp_path):
    p = tmp_path / ".gain.json"
    n = GainNotes(p)
    d = n.get()
    assert [c["id"] for c in d["controls"]] == [c["id"] for c in DEFAULT_CONTROLS]
    assert all(c["position"] == "" for c in d["controls"]) and d["last_check"] is None
    n.update({"pisound_gain": "  fully anticlockwise, at the stop ", "guitar_volume": "halfway"}, "EQ flat")
    d = GainNotes(p).get()
    pos = {c["id"]: c["position"] for c in d["controls"]}
    assert pos["pisound_gain"] == "fully anticlockwise, at the stop" and pos["guitar_volume"] == "halfway"
    assert pos["amp"] == "" and d["notes"] == "EQ flat" and d["updated"] > 0


def test_notes_reject_unknown_controls_and_long_text(tmp_path):
    n = GainNotes(tmp_path / ".gain.json")
    with pytest.raises(ValueError, match="no control 'tone'"):
        n.update({"tone": "up"})
    with pytest.raises(ValueError, match="at most 200"):
        n.update({"amp": "x" * 201})
    with pytest.raises(ValueError, match="notes"):
        n.update(notes="x" * 2001)
    assert not (tmp_path / ".gain.json").exists()  # nothing half-saved


def test_notes_ignore_a_damaged_file(tmp_path):
    p = tmp_path / ".gain.json"
    p.write_text("{not json")
    assert GainNotes(p).get()["controls"][0]["position"] == ""
    p.write_text(json.dumps({"controls": "nope", "notes": 3, "last_check": []}))
    assert GainNotes(p).get()["notes"] == ""


def test_last_check_is_kept_with_the_positions_as_written_then(tmp_path):
    p = tmp_path / ".gain.json"
    n = GainNotes(p)
    n.update({"guitar_volume": "halfway"})
    good = {"at": 1.0, "seconds": 15.0, "channel": "in", "peak_db": -7.9, "clips": 0} | verdict(-7.9, 0)
    n.record_check(good, "Clean")
    n.update({"guitar_volume": "full"})
    n.record_check({"at": 2.0, "seconds": 15.0, "channel": "in", "peak_db": -70.0, "clips": 0} | verdict(-70.0, 0))
    lc = GainNotes(p).get()["last_check"]  # the silent one didn't replace it
    assert (lc["at"], lc["peak_db"], lc["kind"], lc["preset"]) == (1.0, -7.9, "good", "Clean")
    assert lc["positions"]["guitar_volume"] == "halfway"


# ------------------------------------------------------------------ hub + API

class BurstSource(Source):
    """Real-time two-channel tone at `level`; set `level` to 1.0 to clip the input."""

    kind = "test"

    def __init__(self, level=0.25):
        super().__init__()
        self.channel_names = list(NAMES)
        self.label = "burst"
        self.level = level

    def open(self):
        self._t0, self._sent = time.monotonic(), 0

    def read(self, timeout=0.05):
        due = int((time.monotonic() - self._t0) * SR)
        if due - self._sent < 480:
            time.sleep(0.005)
            return None
        n = due - self._sent
        t = (self._sent + np.arange(n)) / SR
        self._sent = due
        x = np.sin(2 * np.pi * 220 * t).astype(np.float32)
        return np.stack([self.level * x, 0.1 * x])


def wait_for(cond, timeout=6.0):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        if cond():
            return True
        time.sleep(0.02)
    return False


@pytest.fixture
def gain_client(store, engine, tmp_path):
    src = BurstSource()
    hub = LiveHub(RecordingStore(tmp_path / "rec"), retro_seconds=5)
    hub.start(src)
    assert wait_for(lambda: hub.source_status()["state"] == "live" and hub._history and hub._history.pos > SR // 4)
    yield TestClient(create_app(store, engine, live=hub)), hub, src
    hub.close()


def test_clips_are_counted_with_no_page_open(gain_client):
    """Nobody is subscribed to the stream, so the analyzer isn't running; the count still is."""
    c, hub, src = gain_client
    assert not hub._subs
    g = c.get("/api/live/gain").json()
    assert g["listening"] and g["watch"]["channels"][0]["clips"] == 0
    before = time.time()
    src.level = 1.0
    assert wait_for(lambda: hub.watch.snapshot()["channels"][0]["clips"] == 1)
    src.level = 0.25
    time.sleep(0.2)
    cin, cout = c.get("/api/live/gain").json()["watch"]["channels"]
    assert cin["clips"] == 1 and before - 1 <= cin["last_clip"] <= time.time() + 1
    assert cout["clips"] == 0

    r = c.post("/api/live/gain/reset").json()
    assert r["watch"]["channels"][0]["clips"] == 0 and r["watch"]["channels"][0]["last_clip"] is None


def test_gain_check_over_the_api_saves_its_result_with_the_positions(gain_client, tmp_path):
    c, hub, src = gain_client
    c.post("/api/engine/load", json={"preset_id": "clean"})
    r = c.put("/api/live/gain/notes", json={"positions": {"pisound_gain": "at the stop",
                                                           "guitar_volume": "halfway"}, "notes": "EQ flat"})
    assert r.status_code == 200
    src.level = amp(-8.0)
    time.sleep(0.15)
    r = c.post("/api/live/gain/check", json={"seconds": 3})
    assert r.status_code == 200
    chk = r.json()["watch"]["check"]
    assert chk["seconds"] == 3 and 2.0 < chk["remaining_s"] <= 3.0
    assert wait_for(lambda: hub.watch.snapshot()["check"] is None)
    assert wait_for(lambda: hub.gain_notes.get()["last_check"] is not None, 1.0)
    g = c.get("/api/live/gain").json()
    lc = g["watch"]["last_check"]
    assert lc["kind"] == "good" and abs(lc["peak_db"] - (-8.0)) < 0.2 and lc["clips"] == 0
    saved = json.loads((tmp_path / "rec" / ".gain.json").read_text())["last_check"]
    assert saved["kind"] == "good" and saved["preset"] == "Clean"
    assert saved["positions"]["pisound_gain"] == "at the stop"
    assert g["notes"]["last_check"]["peak_db"] == lc["peak_db"]
    assert c.get("/api/recordings").json()["recordings"] == []  # the notes file isn't mistaken for a take


def test_gain_check_can_be_cancelled_and_validates(gain_client):
    c, hub, _ = gain_client
    assert c.post("/api/live/gain/check", json={"seconds": 30}).json()["watch"]["check"]["seconds"] == 30
    assert c.post("/api/live/gain/check/cancel").json()["watch"]["check"] is None
    for bad in (1, 500, "15", True):
        assert c.post("/api/live/gain/check", json={"seconds": bad}).status_code == 422
    assert c.put("/api/live/gain/notes", json={"positions": {"tone": "up"}}).status_code == 422
    assert c.put("/api/live/gain/notes", json={"positions": ["x"]}).status_code == 422
    c.post("/api/live/gain/check", json={"seconds": 30})
    c.post("/api/live/pause")
    assert hub.watch.snapshot()["check"] is None  # pausing ends a running check
    r = c.post("/api/live/gain/check")
    assert r.status_code == 409 and "paused" in r.json()["detail"]
    assert c.get("/api/live/gain").json()["listening"] is False


def test_stream_frames_carry_the_watch(gain_client):
    c, hub, src = gain_client
    src.level = 1.0
    assert wait_for(lambda: hub.watch.snapshot()["channels"][0]["clips"] >= 1)
    with c.stream("GET", "/api/live/stream?fps=30&limit=3") as r:
        frames = [json.loads(line[6:]) for line in r.iter_lines() if line.startswith("data: ")]
    w = frames[-1]["watch"]
    assert w["channels"][0]["name"] == "in" and w["channels"][0]["clips"] >= 1
    assert w["check"] is None and w["since"] <= w["now"]

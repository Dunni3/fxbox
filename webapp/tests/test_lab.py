"""The biquad Lab: five numbers sent through "set", checked against the formula.

    y[n] = b0·x[n] + b1·x[n-1] + b2·x[n-2] - a1·y[n-1] - a2·y[n-2]

The engine tests run the real `fxengine --null`, which plays a 220 Hz tone at -20 dBFS
through the chain. A filter changes a steady tone's level by |H| at that frequency, so
"out" minus "in" in dB must equal what the formula gives for the numbers that were sent.
The page draws its theory curve from the same formula (lab.js: gainDb).
"""

import math
import struct

import numpy as np
import pytest

from conftest import rms_db
from fxweb.live.analysis import Analyzer
from fxweb.live.history import History
from fxweb.presets import validate_preset

SR = 48000
TONE_HZ = 220.0
KEYS = ("b0", "b1", "b2", "a1", "a2")
PASS = {"b0": 1.0, "b1": 0.0, "b2": 0.0, "a1": 0.0, "a2": 0.0}
LAB = {"format": 1, "name": "Biquad lab", "buffer_size": 128,
       "chain": [{"effect": "biquad", "params": dict(PASS)}]}  # what the page's Start button loads


def f32(v: float) -> float:
    """A parameter is a 32-bit float in the engine: the value it really gets."""
    return struct.unpack("f", struct.pack("f", v))[0]


def gain_db(c: dict, hz: float, rounded: bool = True) -> float:
    b0, b1, b2, a1, a2 = ((f32(c[k]) if rounded else c[k]) for k in KEYS)
    z = np.exp(-2j * np.pi * hz / SR)
    return float(20 * np.log10(abs((b0 + b1 * z + b2 * z * z) / (1 + a1 * z + a2 * z * z)) + 1e-300))


def recipe(kind: str, f0: float, q: float) -> dict:
    """The usual "cookbook" designs, as in lab.js."""
    w = 2 * math.pi * f0 / SR
    alpha, cos = math.sin(w) / (2 * q), math.cos(w)
    b = {"lowpass": ((1 - cos) / 2, 1 - cos, (1 - cos) / 2),
         "highpass": ((1 + cos) / 2, -(1 + cos), (1 + cos) / 2),
         "notch": (1.0, -2 * cos, 1.0)}[kind]
    a0 = 1 + alpha
    return dict(zip(KEYS, (b[0] / a0, b[1] / a0, b[2] / a0, -2 * cos / a0, (1 - alpha) / a0)))


def level_change_db(fxengine, settle: float = 0.3, seconds: float = 0.2) -> float:
    x = fxengine.listen(seconds=seconds, settle=settle)
    return rms_db(x[1]) - rms_db(x[0])


def status(jack) -> dict:
    return jack._request({"cmd": "status"})


def test_the_lab_preset_is_valid(catalog):
    info = next(e for e in catalog["effects"] if e["id"] == "biquad")
    assert [p["id"] for p in info["params"]] == list(KEYS)
    assert {p["id"]: p["default"] for p in info["params"]} == PASS  # default: output = input
    assert validate_preset(LAB, catalog)["chain"][0]["params"] == PASS


@pytest.mark.parametrize("name, coeffs", [
    ("half volume", {**PASS, "b0": 0.5}),
    ("difference of two samples", {**PASS, "b1": -1.0}),
    ("average of two samples", {**PASS, "b0": 0.5, "b1": 0.5}),
    ("low-pass at 110 Hz", recipe("lowpass", 110.0, 0.7071)),
    ("high-pass at 880 Hz", recipe("highpass", 880.0, 0.7071)),
    ("resonant low-pass at 220 Hz", recipe("lowpass", 220.0, 4.0)),
])
def test_five_numbers_in_one_set_change_the_level_as_the_formula_says(jack, fxengine, name, coeffs):
    jack.load(LAB, None)
    assert abs(level_change_db(fxengine)) < 0.01  # pass-through: out is in
    before = status(jack)

    lp = jack.set_params(0, coeffs)
    want = gain_db(coeffs, TONE_HZ)
    got = level_change_db(fxengine)
    assert abs(got - want) < 0.05, f"{name}: measured {got:.3f} dB, formula {want:.3f} dB"

    after = status(jack)
    assert after["sets"] == before["sets"] + 1 and after["loads"] == before["loads"]  # one message, no reload
    assert lp.preset["chain"][0]["params"] == coeffs  # the web app remembers what is running
    g = after["guard"]
    assert g["trips"] == 0 and not g["muted"]


def test_float32_decides_how_deep_a_narrow_notch_is(jack, fxengine):
    """A notch aimed exactly at the tone: with ideal numbers the tone vanishes. A parameter
    is a 32-bit float, and that rounding moves the notch by a fraction of a hertz, which is
    enough to leave some of the tone. The engine must do what the rounded numbers say (so
    the page, which rounds the same way, draws the truth), and that is still a deep notch."""
    c = recipe("notch", TONE_HZ, 30.0)
    ideal, rounded = gain_db(c, TONE_HZ, rounded=False), gain_db(c, TONE_HZ)
    assert ideal < -150 and -100 < rounded < -55

    jack.load(LAB, None)
    jack.set_params(0, c)
    # A sharp filter rings for a while (Q 30 at 220 Hz: about 0.4 s to fall 80 dB).
    got = level_change_db(fxengine, settle=1.5, seconds=0.5)
    assert abs(got - rounded) < 1.5, f"measured {got:.2f} dB, float32 formula {rounded:.2f} dB"


def test_float32_rounding_is_small_for_low_sharp_filters():
    """The plan's worry: low frequency and high Q put a1 near -2 and a2 near 1, where a
    32-bit float has the fewest digits to spare. Measured here for a 50 Hz filter with Q 30:
    the centre moves by about 0.02 Hz, which shifts the steep sides of so narrow a curve by
    up to 0.3 dB and everything more than 2 Hz away by under 0.1 dB. (At the exact
    centre of a notch the depth does change a lot: see the test above.)"""
    for kind in ("notch", "lowpass"):
        c = recipe(kind, 50.0, 30.0)
        hz = np.linspace(40.0, 60.0, 20001)
        ideal = np.array([gain_db(c, f, rounded=False) for f in hz])
        real = np.array([gain_db(c, f) for f in hz])
        pick = np.argmin if kind == "notch" else np.argmax
        assert abs(hz[pick(real)] - hz[pick(ideal)]) < 0.05  # Hz
        diff = np.abs(real - ideal)
        assert np.max(diff[np.abs(hz - 50.0) > 0.5]) < 0.5  # dB, on the steep sides
        assert np.max(diff[np.abs(hz - 50.0) > 2.0]) < 0.1  # dB, everywhere else
        a1, a2 = f32(c["a1"]), f32(c["a2"])
        assert abs(a2) < 1 and abs(a1) < 1 + a2  # rounding does not push it out of the triangle


def test_an_unstable_biquad_is_held_at_the_ceiling_and_comes_back(jack, fxengine):
    jack.load(LAB, None)
    assert jack.set_guard_ceiling(-12.0) == -12.0  # the Lab's cap
    cap = 10 ** (-12 / 20)

    # Outside the triangle (|a1| > 1 + a2): the output feeds on itself and grows.
    jack.set_params(0, {**PASS, "a1": -1.9, "a2": 0.5})
    x = fxengine.listen(seconds=0.3, settle=0.3)
    assert np.all(np.isfinite(x[1]))
    assert np.max(np.abs(x[1])) <= cap * 1.0001  # the limiter holds it
    assert np.max(np.abs(x[1])) > cap * 0.5  # and it really did run away
    h = jack.health()
    assert h.limited_blocks > 0
    assert h.guard_trips == 0 and not h.output_muted  # loud, but not a fault: no mute

    # Back to pass-through: the sound returns by itself, no reload.
    loads = status(jack)["loads"]
    jack.set_params(0, PASS)
    assert abs(level_change_db(fxengine, settle=0.8)) < 0.05
    assert status(jack)["loads"] == loads
    assert jack.health().guard_ceiling_db == -12.0  # a set keeps the cap

    jack.load(LAB, None)
    assert jack.health().guard_ceiling_db == -1.0  # loading a preset lifts it


# ---------------------------------------------------------------- the measured line

def test_the_measured_response_starts_again_when_a_setting_changes():
    """The page draws out ÷ in over the theory curve. After a slider moves, the line must
    describe the new sound within about half a second, not a blend of old and new."""
    rng = np.random.default_rng(3)
    fps, step = 30, SR // 30
    x = rng.normal(0, 0.1, SR * 4).astype(np.float32)

    def run(reset: bool) -> float:
        h, a = History(2, SR * 30), Analyzer(SR, ["in", "out"], fps=fps)
        change = 2 * SR // step * step
        frame = None
        for i in range(0, change + int(0.6 * SR), step):
            if i == change and reset:
                a.reset_response()
            g = 0.5 if i < change else 0.125  # -6 dB, then -18 dB
            h.write(np.stack([x[i:i + step], x[i:i + step] * g]))
            frame = a.step(h)
            if i == change:  # the old line stays up, marked as out of date, until then
                assert bool(frame["response"].get("settling")) == reset
        r = frame["response"]
        assert "settling" not in r
        mags = [m for m, f in zip(r["mag_db"], r["freqs"]) if 200 < f < 10000 and m is not None]
        return float(np.mean(mags))

    assert abs(run(reset=True) + 18.06) < 0.2
    assert run(reset=False) > -17.0  # without the reset the old sound still weighs in


def test_the_lab_page_and_its_explainer_are_served(client):
    page = client.get("/").text
    assert 'id="view-lab"' in page and 'src="lab.js"' in page
    assert client.get("/lab.js").status_code == 200
    assert client.get("/explainers/filters-and-frequencies.html").status_code == 200


def test_the_lab_drives_the_fake_engine_through_the_same_route(client):
    assert client.post("/api/engine/load", json={"preset": LAB}).status_code == 200
    c = recipe("lowpass", 1000.0, 0.7071)
    r = client.post("/api/engine/params", json={"slot": 0, "effect": "biquad", "params": c})
    assert r.status_code == 200, r.text
    assert client.get("/api/engine/preset").json()["preset"]["chain"][0]["params"] == c
    # One number out of range refuses the whole message: none of the five is applied.
    r = client.post("/api/engine/params", json={"slot": 0, "params": {**PASS, "a1": 2.5}})
    assert r.status_code == 422, r.text
    assert client.get("/api/engine/preset").json()["preset"]["chain"][0]["params"] == c

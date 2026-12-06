"""Changing parameters of the running chain ("set") and the output guard.

The engine tests run the real `fxengine` binary with its --null backend, which
feeds a 220 Hz tone at -20 dBFS (amplitude 0.1) through the chain, and read the
result from the tap: "in" is the dry tone, "out" what would reach the converter.
"""

import time

import numpy as np
import pytest
from fastapi.testclient import TestClient

from conftest import rms_db
from fxweb.engine import GUARD_CEILING_DB, EngineError, FakeEngine
from fxweb.live.tap import TapReader
from fxweb.presets import PresetError, validate_param_update, with_params
from fxweb.server import create_app

TONE_DB = rms_db(0.1 * np.sin(np.linspace(0, 2 * np.pi * 220, 48000, endpoint=False)))  # -23.0
CEILING = 10 ** (GUARD_CEILING_DB / 20)

QUIET = {"format": 1, "name": "Quiet", "buffer_size": 128,
         "chain": [{"effect": "gain", "params": {"gain_db": -6}}]}
TWO = {"format": 1, "name": "Two", "buffer_size": 128,
       "chain": [{"effect": "gain", "params": {"gain_db": 0}},
                 {"effect": "delay", "params": {"time_ms": 100, "feedback": 0, "mix": 0}}]}


def status(jack) -> dict:
    return jack._request({"cmd": "status"})


# ---------------------------------------------------------------- the engine's "set"

def test_set_without_a_load_makes_out_quiet_and_leaves_in_alone(jack, fxengine):
    jack.load(QUIET, "quiet")
    x = fxengine.listen()
    assert abs(rms_db(x[0]) - TONE_DB) < 0.1 and abs(rms_db(x[1]) - (TONE_DB - 6)) < 0.1
    before = status(jack)

    lp = jack.set_params(0, {"gain_db": -60})
    x = fxengine.listen()
    assert abs(rms_db(x[0]) - TONE_DB) < 0.1  # the dry input is untouched
    assert abs(rms_db(x[1]) - (TONE_DB - 60)) < 0.2  # the output went quiet
    after = status(jack)
    assert after["loads"] == before["loads"] and after["sets"] == before["sets"] + 1  # no reload
    assert after["session"] == before["session"]

    # The web app's own record of what is running follows, marked as not saved.
    assert lp.modified and lp.id == "quiet"
    assert lp.preset["chain"][0]["params"] == {"gain_db": -60}
    assert QUIET["chain"][0]["params"] == {"gain_db": -6}  # the caller's dict is not touched
    assert jack.loaded() == lp


def test_a_set_is_heard_within_100_ms(jack, fxengine):
    jack.load(QUIET, "quiet")
    time.sleep(0.1)
    r = TapReader(fxengine.tap)
    r.open()
    try:
        start = r.write_pos()
        jack.set_params(0, {"gain_db": -60})
        time.sleep(0.25)
        x = r.read()
    finally:
        r.close()
    # The first frame, counted from when the request was sent, at which "out" has dropped
    # by more than half. The gain ramps over one block, so this is a block or two.
    quiet = np.flatnonzero(np.abs(x[1]) < 0.4 * np.abs(x[0]) - 1e-4)
    loud = np.flatnonzero(np.abs(x[1]) > 0.45 * np.abs(x[0]) + 1e-3)
    assert quiet.size and loud.size
    changed_at = loud[-1] + 1
    assert quiet[-1] == x.shape[1] - 1
    assert changed_at / r.sample_rate < 0.1, f"{changed_at / r.sample_rate * 1000:.1f} ms"
    assert start > 0


def test_values_of_one_message_land_together_and_other_params_keep_theirs(jack, fxengine):
    jack.load(TWO, None)
    lp = jack.set_params(1, {"time_ms": 250, "feedback": 30})
    assert lp.preset["chain"][1]["params"] == {"time_ms": 250, "feedback": 30, "mix": 0}
    assert lp.preset["chain"][0]["params"] == {"gain_db": 0}
    lp = jack.set_params(0, {"gain_db": -12}, effect="gain")
    assert lp.preset["chain"][1]["params"] == {"time_ms": 250, "feedback": 30, "mix": 0}
    assert abs(rms_db(fxengine.listen()[1]) - (TONE_DB - 12)) < 0.1  # mix 0: the delay adds nothing


def test_the_engine_checks_a_set_as_strictly_as_a_preset(jack):
    jack.load(QUIET, "quiet")
    for message, error in [
        ({"slot": 1, "params": {"gain_db": 0}}, "no slot 1: the chain has 1 effect(s)"),
        ({"slot": -1, "params": {"gain_db": 0}}, "no slot -1"),
        ({"slot": 0.5, "params": {"gain_db": 0}}, "integer 'slot'"),
        ({"params": {"gain_db": 0}}, "integer 'slot'"),
        ({"slot": 0}, "non-empty 'params'"),
        ({"slot": 0, "params": {}}, "non-empty 'params'"),
        ({"slot": 0, "params": {"volume": 1}}, "effect 'gain' has no param 'volume'"),
        ({"slot": 0, "params": {"gain_db": "loud"}}, "slot 0.gain_db must be a number"),
        ({"slot": 0, "params": {"gain_db": 25}}, "slot 0.gain_db = 25 is outside [-60, 24]"),
        ({"slot": 0, "params": {"gain_db": 1e60}}, "is outside [-60, 24]"),
    ]:
        reply = jack._request({"cmd": "set"} | message)
        assert reply["ok"] is False and reply["kind"] == "preset", message
        assert error in reply["error"], (message, reply["error"])
    # A message with one bad value changes nothing, the good values included.
    jack.load(TWO, None)
    reply = jack._request({"cmd": "set", "slot": 1, "params": {"mix": 50, "time_ms": -5}})
    assert reply["ok"] is False
    assert status(jack)["sets"] == 0

    with pytest.raises(PresetError, match="outside"):
        jack.set_params(0, {"gain_db": 99})
    with pytest.raises(PresetError, match="the loaded preset has changed"):
        jack.set_params(0, {"gain_db": 0}, effect="delay")
    assert jack.loaded().preset == TWO and not jack.loaded().modified


def test_set_with_nothing_loaded(jack):
    with pytest.raises(EngineError, match="no preset is loaded"):
        jack.set_params(0, {"gain_db": 0})


def test_changed_values_are_put_back_after_the_engine_restarts(jack, fxengine):
    jack.load(QUIET, "quiet")
    jack.set_params(0, {"gain_db": -30})
    fxengine.stop()
    fxengine.start()  # a fresh engine: empty chain
    assert jack.health().running  # notices the new session and loads "Quiet" again, as changed
    assert abs(rms_db(fxengine.listen()[1]) - (TONE_DB - 30)) < 0.2


def test_a_set_that_meets_a_restarted_engine_loads_the_preset_instead(jack, fxengine):
    """Without the session check the values would go into whatever the new engine runs."""
    jack.load(QUIET, "quiet")
    old = status(jack)["session"]
    fxengine.stop()
    time.sleep(0.01)  # the session number is the start time in milliseconds
    fxengine.start()
    reply = jack._request({"cmd": "set", "slot": 0, "params": {"gain_db": -30}, "session": old})
    assert reply["ok"] is False and reply["kind"] == "session"

    lp = jack.set_params(0, {"gain_db": -30})
    assert lp.preset["chain"][0]["params"] == {"gain_db": -30}
    st = status(jack)
    assert st["preset"]["name"] == "Quiet" and st["loads"] == 1 and st["session"] != old
    assert abs(rms_db(fxengine.listen()[1]) - (TONE_DB - 30)) < 0.2


# ---------------------------------------------------------------- the output guard

def test_health_reports_the_guard(jack, fxengine):
    jack.load(QUIET, "quiet")
    h = jack.health()
    assert (h.limited_blocks, h.guard_trips, h.output_muted, h.guard_latched) == (0, 0, False, False)
    assert h.guard_ceiling_db == GUARD_CEILING_DB

    # +24 dB turns the 0.1 tone into 1.58: over full scale. The limiter holds it at the ceiling.
    jack.set_params(0, {"gain_db": 24})
    x = fxengine.listen(0.2)
    assert np.max(np.abs(x[1])) <= CEILING * 1.000001
    assert np.max(np.abs(x[1])) > CEILING * 0.999
    h = jack.health()
    assert h.limited_blocks > 0 and h.guard_trips == 0 and not h.output_muted

    jack.set_params(0, {"gain_db": 0})
    time.sleep(0.5)  # the limiter lets go
    x = fxengine.listen()
    assert abs(rms_db(x[1]) - TONE_DB) < 0.1
    count = jack.health().limited_blocks
    time.sleep(0.1)
    assert jack.health().limited_blocks == count


def test_the_ceiling_can_be_lowered_and_a_load_puts_it_back(jack, fxengine):
    jack.load(QUIET, "quiet")
    assert jack.set_guard_ceiling(-30) == -30
    assert jack.health().guard_ceiling_db == -30
    x = fxengine.listen(0.2)
    assert np.max(np.abs(x[1])) <= 10 ** (-30 / 20) * 1.000001  # the -26 dBFS tone is held at -30
    assert jack.set_guard_ceiling(-500) == -60  # clamped
    reply = jack._request({"cmd": "guard", "ceiling_db": 3})
    assert reply["ok"] is False and "between -60 and 0" in reply["error"]

    jack.load(QUIET, "quiet")
    assert jack.health().guard_ceiling_db == GUARD_CEILING_DB
    assert abs(rms_db(fxengine.listen()[1]) - (TONE_DB - 6)) < 0.1


# ---------------------------------------------------------------- trip and recovery
#
# No loadable effect misbehaves on purpose, so the bad sample comes from the --null
# backend's input ("null_poison": one NaN). In a delay with feedback that NaN circulates
# for ever: exactly the state a rebuild of the chain has to clear.

ECHO = {"format": 1, "name": "Echo", "buffer_size": 128,
        "chain": [{"effect": "delay", "params": {"time_ms": 20, "feedback": 50, "mix": 50}}]}


def guard(jack) -> dict:
    return status(jack)["guard"]


def wait_for(predicate, seconds: float = 3.0) -> bool:
    t0 = time.monotonic()
    while time.monotonic() - t0 < seconds:
        if predicate():
            return True
        time.sleep(0.01)
    return False


def poison(jack) -> None:
    assert jack._request({"cmd": "null_poison"})["ok"]


def test_a_trip_mutes_then_the_engine_rebuilds_the_chain(jack, fxengine):
    jack.load(ECHO, None)
    level = rms_db(fxengine.listen(settle=0.3)[1])
    assert level > TONE_DB - 12 and guard(jack)["trips"] == 0

    poison(jack)
    assert wait_for(lambda: guard(jack)["trips"] == 1)
    # Muted within a block; the rebuild comes after a hold of 300 ms.
    x = fxengine.listen(0.1, settle=0.05)
    assert np.all(x[1] == 0.0)
    assert wait_for(lambda: guard(jack)["recoveries"] == 1)
    g = guard(jack)
    assert not g["muted"] and not g["latched"] and g["trips"] == 1

    x = fxengine.listen(settle=0.3)
    assert np.all(np.isfinite(x[1])) and abs(rms_db(x[1]) - level) < 0.5  # the echo is back, clean
    h = jack.health()
    assert h.guard_trips == 1 and not h.output_muted
    assert status(jack)["loads"] == 1  # a rebuild is not a preset load


def test_a_second_trip_right_after_a_rebuild_stays_muted_until_a_setting_changes(jack, fxengine):
    jack.load(ECHO, None)
    time.sleep(0.2)
    poison(jack)
    assert wait_for(lambda: guard(jack)["recoveries"] == 1)
    poison(jack)  # within two seconds of the rebuild
    assert wait_for(lambda: guard(jack)["trips"] == 2)
    time.sleep(1.0)
    g = guard(jack)
    assert g["muted"] and g["latched"] and g["recoveries"] == 1
    h = jack.health()
    assert h.output_muted and h.guard_latched and h.guard_trips == 2
    assert np.all(fxengine.listen(0.1, settle=0)[1] == 0.0)

    # A changed setting is the cue to try again.
    jack.set_params(0, {"mix": 0})
    assert wait_for(lambda: not guard(jack)["muted"])
    assert guard(jack)["recoveries"] == 2
    x = fxengine.listen(settle=0.3)
    assert abs(rms_db(x[1]) - TONE_DB) < 0.1  # mix 0: the dry tone, with the new value in the rebuilt chain


def test_a_load_clears_a_trip_at_once(jack, fxengine):
    jack.load(ECHO, None)
    time.sleep(0.2)
    poison(jack)
    assert wait_for(lambda: guard(jack)["trips"] == 1)
    jack.load(QUIET, "quiet")
    g = guard(jack)
    assert not g["muted"] and g["recoveries"] == 0
    assert abs(rms_db(fxengine.listen()[1]) - (TONE_DB - 6)) < 0.1


# ---------------------------------------------------------------- validation and the fake engine

def test_validate_param_update(catalog):
    assert validate_param_update(TWO, 1, {"mix": 10}, catalog) == "delay"
    for slot, params, error in [
        (2, {"mix": 1}, "no slot 2: the chain has 2 effect(s)"),
        (True, {"mix": 1}, "'slot' must be an integer"),
        ("0", {"mix": 1}, "'slot' must be an integer"),
        (1, {}, "non-empty object"),
        (1, None, "non-empty object"),
        (1, {"gain_db": 1}, "slot 1: effect 'delay' has no param 'gain_db'"),
        (0, {"gain_db": None}, "slot 0.gain_db must be a number"),
        (0, {"gain_db": True}, "slot 0.gain_db must be a number"),
        (0, {"gain_db": 24.5}, "slot 0.gain_db = 24.5 is outside [-60, 24]"),
    ]:
        with pytest.raises(PresetError) as e:
            validate_param_update(TWO, slot, params, catalog)
        assert error in str(e.value)


def test_with_params_copies():
    out = with_params(TWO, 1, {"mix": 40})
    assert out["chain"][1]["params"] == {"time_ms": 100, "feedback": 0, "mix": 40}
    assert TWO["chain"][1]["params"]["mix"] == 0 and out["chain"][0] == TWO["chain"][0]
    bare = {"format": 1, "name": "Bare", "chain": [{"effect": "gain"}]}
    assert with_params(bare, 0, {"gain_db": 3})["chain"][0]["params"] == {"gain_db": 3}


def test_fake_engine_set_params():
    e = FakeEngine(seed=0, xrun_chance=0.0)
    with pytest.raises(EngineError):
        e.set_params(0, {"gain_db": 1})
    e.load(QUIET, "quiet")
    lp = e.set_params(0, {"gain_db": -20})
    assert lp.modified and lp.preset["chain"][0]["params"]["gain_db"] == -20 and e.loaded() == lp
    with pytest.raises(PresetError):
        e.set_params(3, {"gain_db": 1})
    assert e.set_guard_ceiling(-12) == -12 and e.health().guard_ceiling_db == -12
    e.load(QUIET, "quiet")
    assert e.health().guard_ceiling_db == GUARD_CEILING_DB


# ---------------------------------------------------------------- HTTP

def test_api_params(client):
    client.post("/api/engine/load", json={"preset_id": "slapback"})
    running = client.get("/api/engine/preset").json()
    assert running["loaded"]["id"] == "slapback" and not running["loaded"]["modified"]
    slot = next(i for i, s in enumerate(running["preset"]["chain"]) if s["effect"] == "delay")

    r = client.post("/api/engine/params", json={"slot": slot, "params": {"mix": 55, "feedback": 20}})
    assert r.status_code == 200, r.text
    body = r.json()
    assert body["loaded"]["modified"] and body["loaded"]["id"] == "slapback"
    assert body["slot"] == slot and body["params"]["mix"] == 55 and body["params"]["feedback"] == 20

    running = client.get("/api/engine/preset").json()
    assert running["preset"]["chain"][slot]["params"]["mix"] == 55
    assert running["loaded"]["modified"]
    assert client.get("/api/engine").json()["loaded"]["modified"]
    # The file is not changed: this is an audition, like "Try".
    assert client.get("/api/presets/slapback").json()["preset"]["chain"][slot]["params"]["mix"] != 55


@pytest.mark.parametrize("body, status_code, error", [
    ({"slot": 9, "params": {"mix": 1}}, 422, "no slot 9"),
    ({"slot": 0, "params": {"nope": 1}}, 422, "has no param 'nope'"),
    ({"slot": 0, "params": {"gain_db": 1e9}}, 422, "is outside"),
    ({"slot": 0, "params": {"gain_db": "3"}}, 422, "must be a number"),
    ({"slot": 0, "params": {"gain_db": 3}, "effect": "delay"}, 422, "slot 0 is 'gain', not 'delay'"),
    ({"slot": 0}, 422, "non-empty object"),
    ([1, 2], 422, "JSON object"),
])
def test_api_params_errors(client, store, body, status_code, error):
    preset = {"format": 1, "name": "G", "chain": [{"effect": "gain", "params": {"gain_db": -3}}]}
    assert client.post("/api/engine/load", json={"preset": preset}).status_code == 200
    r = client.post("/api/engine/params", json=body)
    assert r.status_code == status_code and error in r.json()["detail"], r.text
    assert client.get("/api/engine/preset").json()["preset"] == preset  # nothing changed


def test_api_params_with_nothing_loaded(store):
    client = TestClient(create_app(store, FakeEngine(), initial_preset=None))
    assert client.get("/api/engine/preset").json()["preset"] is None
    r = client.post("/api/engine/params", json={"slot": 0, "params": {"gain_db": 1}})
    assert r.status_code == 503 and "no preset is loaded" in r.json()["detail"]


def test_api_guard_and_health(client):
    h = client.get("/api/health").json()
    assert h["guard_ceiling_db"] == GUARD_CEILING_DB
    assert (h["limited_blocks"], h["guard_trips"], h["output_muted"], h["guard_latched"]) == (0, 0, False, False)
    r = client.post("/api/engine/guard", json={"ceiling_db": -12})
    assert r.status_code == 200 and r.json()["ceiling_db"] == -12
    assert client.get("/api/health").json()["guard_ceiling_db"] == -12
    for bad in ({"ceiling_db": 1}, {"ceiling_db": -61}, {"ceiling_db": "low"}, {"ceiling_db": True}, {}, []):
        assert client.post("/api/engine/guard", json=bad).status_code == 422, bad
    client.post("/api/engine/load", json={"preset_id": "clean"})
    assert client.get("/api/health").json()["guard_ceiling_db"] == GUARD_CEILING_DB


def test_api_params_reach_the_real_engine(store, jack, fxengine):
    client = TestClient(create_app(store, jack))
    preset = {"format": 1, "name": "G", "buffer_size": 128,
              "chain": [{"effect": "gain", "params": {"gain_db": 0}}]}
    assert client.post("/api/engine/load", json={"preset": preset}).status_code == 200
    r = client.post("/api/engine/params", json={"slot": 0, "params": {"gain_db": -40}, "effect": "gain"})
    assert r.status_code == 200, r.text
    assert abs(rms_db(fxengine.listen()[1]) - (TONE_DB - 40)) < 0.2
    fxengine.stop()
    r = client.post("/api/engine/params", json={"slot": 0, "params": {"gain_db": -10}})
    assert r.status_code == 503 and "not answering" in r.json()["detail"]
    assert client.get("/api/engine/preset").json()["preset"]["chain"][0]["params"]["gain_db"] == -40

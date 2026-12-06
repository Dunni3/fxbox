// Tuner page: pick a tuning, pluck a string, see how far it is from that string's note.
// The box already estimates the pitch of the "in" channel for the Live page (YIN, in
// fxweb/live/analysis.py). This page listens to the same stream and compares that pitch
// with the six strings of the chosen tuning. Uses $, el, api, toast and busy from app.js.
"use strict";

(() => {
  // Strings from the 6th (thickest, lowest) to the 1st (thinnest, highest).
  // To add a tuning, add a line: the page builds everything else from it.
  const TUNINGS = [
    { id: "standard", name: "Standard", notes: ["E2", "A2", "D3", "G3", "B3", "E4"],
      about: "The usual tuning." },
    { id: "open-e", name: "Open E", notes: ["E2", "B2", "E3", "G#3", "B3", "E4"],
      about: "Strummed with no fingers down, the strings play an E major chord." },
    { id: "open-d", name: "Open D", notes: ["D2", "A2", "D3", "F#3", "A3", "D4"],
      about: "Strummed with no fingers down, the strings play a D major chord." },
  ];

  const FPS = 15;
  const IN_TUNE_CENTS = 3;   // same window as the Live page's tuner
  const HOLD_MS = 400;       // a string counts as in (or out of) tune once it has stayed there this long
  const STALE_MS = 600;      // no pitch for this long: dim the reading
  const FORGET_MS = 4000;    // no pitch for this long: go back to "pluck a string"
  const STORE_KEY = "fx.tuner.tuning";

  const SEMIS = { C: 0, D: 2, E: 4, F: 5, G: 7, A: 9, B: 11 };
  function parseNote(text) {
    const m = /^([A-G])([#b]?)(-?\d+)$/.exec(text);
    if (!m) throw new Error(`bad note name ${text}`);
    const midi = 12 * (Number(m[3]) + 1) + SEMIS[m[1]] + (m[2] === "#" ? 1 : m[2] === "b" ? -1 : 0);
    return { midi, hz: 440 * 2 ** ((midi - 69) / 12), octave: Number(m[3]),
      name: m[1] + (m[2] === "#" ? "♯" : m[2] === "b" ? "♭" : "") };
  }
  for (const t of TUNINGS) t.strings = t.notes.map((n, i) => ({ ...parseNote(n), number: t.notes.length - i }));
  const STANDARD = TUNINGS[0];

  const T = {
    view: null,
    es: null,
    tuning: STANDARD,
    lock: null,        // index of the string tapped to stay on; null = follow what's plucked
    paused: false,
    off: false,        // the box runs without live analysis
    heard: null,       // {i, cents, hz}: the last pitch, against string i
    heardAt: 0,
    needle: 0,
    ok: [],            // per string: true = held in tune, false = heard out of tune, undefined = not heard
    holdKey: null,
    holdSince: 0,
    drawPending: false,
  };

  // ---------- tuning ----------

  // "From standard, raise string 5 A → B, string 4 D → E.": what to change coming from standard tuning.
  function changesFromStandard(t) {
    const parts = [["raise", 1], ["lower", -1]].map(([verb, sign]) => {
      const list = t.strings.filter((s, i) => Math.sign(s.midi - STANDARD.strings[i].midi) === sign)
        .map((s) => `string ${s.number} ${STANDARD.strings[t.strings.indexOf(s)].name} → ${s.name}`);
      return list.length ? `${verb} ${list.join(", ")}` : null;
    }).filter(Boolean);
    return parts.length ? ` From standard, ${parts.join("; ")}.` : "";
  }

  function setTuning(t, remember = true) {
    T.tuning = t;
    T.lock = null;
    T.heard = null;
    T.ok = [];
    T.holdKey = null;
    if (remember) { try { localStorage.setItem(STORE_KEY, t.id); } catch { /* private mode */ } }
    for (const b of $("#tn-tunings").children) b.setAttribute("aria-checked", String(b.dataset.id === t.id));
    const names = t.strings.map((s) => s.name).join(" ");
    $("#tn-about").textContent = `${names}, thickest string to thinnest. ${t.about}${changesFromStandard(t)}`;
    renderStrings();
    render();
  }

  function renderStrings() {
    const wrap = $("#tn-strings");
    wrap.replaceChildren(...T.tuning.strings.map((s, i) => {
      const b = el("button", { type: "button", className: "tn-str" },
        el("small", { textContent: `string ${s.number}` }),
        el("b", {}, s.name, el("sub", { textContent: s.octave })),
        el("i", { textContent: "" }));
      b.dataset.i = i;
      b.addEventListener("click", () => {
        T.lock = T.lock === i ? null : i;
        T.heard = null;
        T.holdKey = null;
        render();
      });
      return b;
    }));
  }

  // ---------- listening ----------

  const centsOff = (hz, target) => 1200 * Math.log2(hz / target);

  function hear(pitch, dt) {
    const now = performance.now();
    if (!pitch) { T.holdKey = null; return; }
    const strings = T.tuning.strings;
    let i = T.lock;
    if (i == null) {  // the string whose note is closest to what was heard
      i = 0;
      strings.forEach((s, k) => {
        if (Math.abs(centsOff(pitch.hz, s.hz)) < Math.abs(centsOff(pitch.hz, strings[i].hz))) i = k;
      });
    }
    const cents = centsOff(pitch.hz, strings[i].hz);
    const jumped = !T.heard || T.heard.i !== i || now - T.heardAt > STALE_MS;
    T.needle = jumped ? cents : T.needle + (cents - T.needle) * Math.min(1, dt / 0.1);
    T.heard = { i, cents, hz: pitch.hz };
    T.heardAt = now;

    const good = Math.abs(cents) < IN_TUNE_CENTS;
    const key = `${i}:${good}`;
    if (key !== T.holdKey) { T.holdKey = key; T.holdSince = now; }
    else if (now - T.holdSince >= HOLD_MS) T.ok[i] = good;
  }

  function onFrame(f) {
    setPaused(!!f.paused);
    if (f.paused) return;
    if (f.source) renderSource(f.source);
    if (f.error || f.idle || !f.levels) return;
    hear(f.pitch, 1 / FPS);
    if (!T.drawPending) {
      T.drawPending = true;
      requestAnimationFrame(() => { T.drawPending = false; render(); });
    }
  }

  // ---------- drawing ----------

  function offText(cents) {
    const a = Math.abs(cents), dir = cents < 0 ? "low" : "high";
    if (a < 0.5) return "0 cents";
    return a >= 100 ? `${(a / 100).toFixed(1)} semitones ${dir}` : `${a.toFixed(0)} cents ${dir}`;
  }

  function render() {
    const strings = T.tuning.strings;
    const age = performance.now() - T.heardAt;
    if (T.heard && age > FORGET_MS) T.heard = null;
    const h = T.heard;
    const shown = h ? h.i : T.lock;          // the string on the big display
    const fresh = !!h && age <= STALE_MS;
    const inTune = fresh && Math.abs(h.cents) < IN_TUNE_CENTS;

    const card = $("#tn-card");
    card.classList.toggle("stale", !fresh);
    card.classList.toggle("in", inTune);
    const s = shown != null ? strings[shown] : null;
    $("#tn-string").textContent = s ? `String ${s.number}${T.lock != null ? " · staying on it" : ""}` : "Pluck one string";
    $("#tn-name").textContent = s ? s.name : "–";
    $("#tn-oct").textContent = s ? s.octave : "";
    $("#tn-advice").textContent = !h ? (s ? "Pluck it and let it ring" : "and let it ring")
      : Math.abs(h.cents) < IN_TUNE_CENTS ? "In tune"
      : h.cents < 0 ? "Too low: tighten the string" : "Too high: loosen the string";
    $("#tn-cents").textContent = h ? offText(h.cents) : "—";
    $("#tn-hz").textContent = h ? `${h.hz.toFixed(1)}\u00a0Hz` : "—\u00a0Hz";
    $("#tn-target").textContent = s ? `· aiming for ${s.hz.toFixed(1)}\u00a0Hz` : "";

    const needle = $("#tn-needle");
    needle.hidden = !h;
    needle.style.left = `${50 + Math.max(-50, Math.min(50, T.needle))}%`;
    needle.classList.toggle("in", inTune);

    [...$("#tn-strings").children].forEach((b, i) => {
      b.classList.toggle("on", shown === i);
      b.classList.toggle("locked", T.lock === i);
      b.classList.toggle("ok", T.ok[i] === true);
      b.setAttribute("aria-pressed", String(T.lock === i));
      $("i", b).textContent = T.ok[i] === true ? "✓ in tune" : "";
    });
    const done = strings.filter((_, i) => T.ok[i] === true).length;
    $("#tn-mode").textContent = `${done} of ${strings.length} strings in tune. ` + (T.lock != null
      ? `Staying on string ${strings[T.lock].number}: tap it again to follow whichever string you pluck.`
      : "Following whichever string you pluck. Tap a string to stay on it, which helps when it is far off.");
  }

  // ---------- stream + state ----------

  function setState(state, text) {
    const s = $("#tn-state");
    s.dataset.state = state;
    $("span", s).textContent = text;
  }

  function renderSource(src) {
    if (src.state === "live") setState("live", `listening · ${src.label || src.kind}`);
    else if (src.state === "starting") setState("waiting", "starting…");
    else setState(src.state === "error" ? "error" : "waiting", src.error || src.state);
  }

  function setPaused(paused) {
    if (paused === T.paused) return;
    T.paused = paused;
    showBlocked();
    if (paused) { setState("paused", "paused"); T.heard = null; render(); }
  }

  // The card under the tuning picker that says why nothing is being heard.
  function showBlocked() {
    $("#tn-blocked").hidden = !(T.paused || T.off);
    $("#tn-blocked-text").textContent = T.off
      ? "Live analysis is switched off on this box, so the tuner has nothing to listen to."
      : "Listening is paused (the switch on the Live page), so the box can't hear the guitar.";
    $("#tn-resume").hidden = T.off;
    for (const id of ["card", "strings", "mode", "note"]) $(`#tn-${id}`).hidden = T.paused || T.off;
  }

  const wantStream = () => T.view === "tuner" && document.visibilityState === "visible" && !T.off;

  function syncStream() {
    if (wantStream() && !T.es) {
      T.es = new EventSource(`/api/live/stream?fps=${FPS}`);
      T.es.onmessage = (e) => onFrame(JSON.parse(e.data));
      T.es.onerror = () => setState("waiting", "Reconnecting to the box…");
    } else if (!wantStream() && T.es) {
      T.es.close();
      T.es = null;
    }
  }

  async function onView(view) {
    T.view = view;
    if (view === "tuner") {
      try {
        const st = await api("GET", "/api/live");
        T.off = false;
        setPaused(!!st.paused);
        if (!st.paused) renderSource(st.source);
      } catch {
        T.off = true;
        setState("error", "off");
      }
      showBlocked();
      render();
    }
    syncStream();
  }

  function init() {
    $("#tn-tunings").replaceChildren(...TUNINGS.map((t) => {
      const b = el("button", { type: "button", textContent: t.name });
      b.dataset.id = t.id;
      b.setAttribute("role", "radio");
      b.addEventListener("click", () => setTuning(t));
      return b;
    }));
    let saved = null;
    try { saved = localStorage.getItem(STORE_KEY); } catch { /* private mode */ }
    setTuning(TUNINGS.find((t) => t.id === saved) ?? STANDARD, false);

    $("#tn-resume").addEventListener("click", (e) => busy(e.currentTarget, async () => {
      const st = await api("POST", "/api/live/resume");
      setPaused(!!st.paused);
      toast("Listening again");
    }));
    document.addEventListener("fx:view", (e) => onView(e.detail));
    document.addEventListener("visibilitychange", syncStream);
    // The reading fades and resets on its own after the last frame with a pitch.
    setInterval(() => { if (T.view === "tuner" && !T.paused) render(); }, 500);
  }

  init();
})();

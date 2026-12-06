// Lab page: the five numbers of a biquad filter on sliders, with the guitar playing
// through the result. Plain JS, no dependencies.
//
//   y[n] = b0·x[n] + b1·x[n−1] + b2·x[n−2] − a1·y[n−1] − a2·y[n−2]
//
// The page drives the engine's `biquad` effect through /api/engine/params, always
// sending all five numbers in one message so the engine takes them together. It draws
// the frequency response those numbers should give (computed here), and over it the
// response the box measures between its input and output (the Live page's analysis).
//
// Uses api(), toast(), busy(), sendParams(), sliderScale(), fmtNum(), state from app.js.
"use strict";

(() => {
  const $ = (sel, root = document) => root.querySelector(sel);
  const el = (tag, props = {}, ...kids) => {
    const n = Object.assign(document.createElement(tag), props);
    for (const k of kids) n.append(k);
    return n;
  };

  const EFFECT = "biquad";
  const KEYS = ["b0", "b1", "b2", "a1", "a2"];
  const PASS = { b0: 1, b1: 0, b2: 0, a1: 0, a2: 0 };
  // How each number enters the equation: its sign, the sample it multiplies, in words.
  const TERMS = {
    b0: { sign: "", sample: "x[n]", gloss: "the input now" },
    b1: { sign: "+", sample: "x[n−1]", gloss: "the input 1 sample ago" },
    b2: { sign: "+", sample: "x[n−2]", gloss: "the input 2 samples ago" },
    a1: { sign: "−", sample: "y[n−1]", gloss: "the output 1 sample ago" },
    a2: { sign: "−", sample: "y[n−2]", gloss: "the output 2 samples ago" },
  };
  const SLIDER_SPAN = 2;      // sliders cover −2..2; typed values may use the effect's full range
  const SLIDER_STEP = 0.001;
  const EDGE = 0.001;         // how close to the triangle's edge a slider may push the point
  const LAB_CEILING_DB = -12; // the output cap the lab starts with, and the most "allow unstable" permits
  const NORMAL_CEILING_DB = -1;
  const FMIN = 20, FMAX = 20000;
  const MEASURE_FPS = 10;

  const lab = {
    view: false,
    info: null,           // the biquad effect's catalog entry
    active: false,        // the engine is running a chain with a biquad in it
    slot: 0,
    chainLength: 1,
    coeffs: { ...PASS },
    allowUnstable: false,
    wantCeiling: null,    // the cap this page asked for; re-sent if the engine loses it
    health: null,
    loadedKey: null,
    rows: {},             // key -> {range, num, scale}
    es: null,
    measured: null,       // the latest `response` from the analysis stream
    paused: false,
    dragging: false,
    drawQueued: false,
    C: null,
  };

  // ---------------------------------------------------------------- the maths

  // The engine stores parameters as 32-bit floats; compute with what it will really use.
  const f32 = (c) => Object.fromEntries(KEYS.map((k) => [k, Math.fround(c[k])]));

  // Stable exactly when both poles are inside the unit circle. In terms of the two
  // feedback numbers that is a triangle: |a2| < 1 and |a1| < 1 + a2.
  function isStable(c) {
    const { a1, a2 } = f32(c);
    return Math.abs(a2) < 1 && Math.abs(a1) < 1 + a2;
  }

  // Gain in dB for a sine at `hz`: |H(e^jw)| with w = 2π·hz/sr, where
  // H(z) = (b0 + b1·z⁻¹ + b2·z⁻²) / (1 + a1·z⁻¹ + a2·z⁻²).
  function gainDb(c, hz, sr) {
    const w = 2 * Math.PI * hz / sr;
    const c1 = Math.cos(w), s1 = Math.sin(w), c2 = Math.cos(2 * w), s2 = Math.sin(2 * w);
    const nr = c.b0 + c.b1 * c1 + c.b2 * c2, ni = -(c.b1 * s1 + c.b2 * s2);
    const dr = 1 + c.a1 * c1 + c.a2 * c2, di = -(c.a1 * s1 + c.a2 * s2);
    const num = nr * nr + ni * ni, den = dr * dr + di * di;
    if (den === 0) return Infinity;
    if (num === 0) return -Infinity;
    return 10 * Math.log10(num / den);
  }

  // The poles: where the feedback part "wants" to ring. For a pair of complex poles,
  // the angle is the ringing frequency and the radius is how slowly it dies away.
  function poles(c, sr) {
    const { a1, a2 } = f32(c);
    const disc = a1 * a1 - 4 * a2;
    if (a1 === 0 && a2 === 0) return { kind: "none" };
    if (disc >= 0) {
      const r = Math.sqrt(disc);
      return { kind: "real", p: [(-a1 + r) / 2, (-a1 - r) / 2] };
    }
    const radius = Math.sqrt(a2);
    const hz = Math.acos(Math.max(-1, Math.min(1, -a1 / (2 * radius)))) * sr / (2 * Math.PI);
    // Time to fall by 60 dB (to a thousandth): radius^n = 0.001.
    const t60 = radius < 1 ? Math.log(1000) / -Math.log(radius) / sr : Infinity;
    return { kind: "complex", radius, hz, t60 };
  }

  // Keep (a1, a2) inside the triangle. `moved` is what the hand moved: the other
  // number stays where it is, and the moved one stops short of the edge.
  function constrain(next, prev, moved) {
    if (isStable(next)) return next;
    const c = { ...next };
    const a2only = moved.includes("a2") && !moved.includes("a1");
    if (a2only) {
      c.a2 = Math.min(1 - EDGE, Math.max(c.a2, Math.abs(c.a1) - 1 + EDGE));
    } else {
      if (moved.includes("a2")) c.a2 = Math.min(1 - EDGE, Math.max(-1 + EDGE, c.a2));
      const lim = 1 + c.a2 - EDGE;
      c.a1 = Math.min(lim, Math.max(-lim, c.a1));
    }
    c.a1 = Number(c.a1.toFixed(6));
    c.a2 = Number(c.a2.toFixed(6));
    return isStable(c) ? c : { ...next, a1: prev.a1, a2: prev.a2 };  // no room: stay put
  }

  // RBJ "Audio EQ Cookbook" recipes, used only for the examples menu. The page's own
  // response curve shows what they give, so a slip here would be visible.
  function recipe(kind, hz, q, sr) {
    const w = 2 * Math.PI * hz / sr, cw = Math.cos(w), alpha = Math.sin(w) / (2 * q);
    const a0 = 1 + alpha;
    const b = kind === "lowpass" ? [(1 - cw) / 2, 1 - cw, (1 - cw) / 2]
      : kind === "highpass" ? [(1 + cw) / 2, -(1 + cw), (1 + cw) / 2]
      : [1, -2 * cw, 1];  // notch
    const r = (v) => Number((v / a0).toPrecision(8));
    return { b0: r(b[0]), b1: r(b[1]), b2: r(b[2]), a1: r(-2 * cw), a2: r(1 - alpha) };
  }

  const EXAMPLES = [
    ["Pass-through: output = input", () => ({ ...PASS })],
    ["Half volume", () => ({ ...PASS, b0: 0.5 })],
    ["Average of two samples (the simplest low-pass)", () => ({ ...PASS, b0: 0.5, b1: 0.5 })],
    ["Difference of two samples (the simplest high-pass)", () => ({ ...PASS, b0: 0.5, b1: -0.5 })],
    ["Low-pass at 1 kHz", (sr) => recipe("lowpass", 1000, Math.SQRT1_2, sr)],
    ["High-pass at 300 Hz", (sr) => recipe("highpass", 300, Math.SQRT1_2, sr)],
    ["Notch at 1 kHz", (sr) => recipe("notch", 1000, 4, sr)],
  ];

  // ---------------------------------------------------------------- state

  const sampleRate = () => lab.health?.sample_rate ?? 48000;
  // The number box: six decimals at most, so the longest value still fits a phone.
  const fmtField = (v) => String(Number(v.toFixed(6)));
  const fmtCoef = (v) => (Object.is(v, -0) ? 0 : v).toFixed(4).replace("-", "−");
  const fmtDb = (d) => !Number.isFinite(d) ? (d > 0 ? "+∞" : "−∞") : `${d >= 0 ? "+" : "−"}${Math.abs(d).toFixed(1)}`;
  const fmtHz = (f) => f >= 1000 ? `${Number((f / 1000).toPrecision(3))} kHz` : `${Math.round(f)} Hz`;

  // Change some of the five numbers. Everything on the page, and the engine, follows.
  function setCoeffs(partial, { send = true, from = null } = {}) {
    const moved = Object.keys(partial);
    let next = { ...lab.coeffs, ...partial };
    if (!lab.allowUnstable) next = constrain(next, lab.coeffs, moved);
    lab.coeffs = next;
    syncControls(from);
    queueDraw();
    if (send && lab.active) {
      // All five, every time: one message, one audio block.
      sendParams(lab.slot, EFFECT, { ...next }, () => attach());
    }
  }

  function syncControls(from = null) {
    for (const k of KEYS) {
      const row = lab.rows[k];
      if (!row) continue;
      const v = lab.coeffs[k];
      if (from !== row.range) row.range.value = row.scale.toPos(Math.max(-SLIDER_SPAN, Math.min(SLIDER_SPAN, v)));
      if (from !== row.num) { row.num.value = fmtField(v); row.num.classList.remove("invalid"); }
    }
    const c = lab.coeffs;
    const term = (k) => {
      const v = c[k], t = TERMS[k];
      // Written as it is computed: "− a1·y[n−1]" with a negative a1 shows "− (−1.5)".
      const num = t.sign === "−" && v < 0 ? `(${fmtCoef(v)})` : fmtCoef(v);
      return `${t.sign ? ` ${t.sign} ` : ""}${num}·${t.sample}`;
    };
    $("#lab-equation").textContent = `y[n] = ${KEYS.map(term).join("")}`;

    const stable = isStable(c);
    const st = $("#lab-stability");
    st.textContent = stable ? "stable" : "UNSTABLE";
    st.className = `chip ${stable ? "live" : "bad"}`;
    $("#lab-reset").disabled = KEYS.every((k) => c[k] === PASS[k]);
    renderReadouts();
  }

  function renderReadouts() {
    const sr = sampleRate(), c = f32(lab.coeffs), stable = isStable(lab.coeffs);
    // Loudest and quietest point of the curve, 20 Hz to 20 kHz.
    let hi = { db: -Infinity, hz: 0 }, lo = { db: Infinity, hz: 0 };
    for (let i = 0; i <= 600; i++) {
      const hz = FMIN * Math.pow(FMAX / FMIN, i / 600), d = gainDb(c, hz, sr);
      if (d > hi.db) hi = { db: d, hz };
      if (d < lo.db) lo = { db: d, hz };
    }
    const flat = Math.abs(hi.db - lo.db) < 0.05;
    const peak = $("#lab-peak");
    peak.classList.toggle("warn-text", stable && hi.db > 12);
    peak.textContent = !stable ? "Unstable: the curve below no longer describes the sound. The output feeds on itself and grows until the limiter pins it at the cap."
      : flat ? `The same at every frequency: ${fmtDb(hi.db)} dB.`
      : `Loudest ${fmtDb(hi.db)} dB at ${fmtHz(hi.hz)}, quietest ${fmtDb(lo.db)} dB at ${fmtHz(lo.hz)}.` +
        (hi.db > 12 ? " A boost this large pushes ordinary playing into the limiter." : "");

    const p = poles(lab.coeffs, sr);
    const ring = (t) => t >= 1 ? `${t.toFixed(1)} s` : `${(t * 1000).toFixed(t < 0.01 ? 2 : 0)} ms`;
    $("#lab-poles").textContent =
      p.kind === "none" ? "No feedback (a1 = a2 = 0): the output depends only on the last three input samples, so it cannot ring or run away."
      : p.kind === "real" ? `Below the dashed curve: feedback without ringing. It ${Math.max(...p.p.map(Math.abs)) < 1 ? "smooths or sharpens, and dies away" : "grows without limit"}.`
      : p.radius < 1 ? `Above the dashed curve: the feedback rings at ${fmtHz(p.hz)}, fading to a thousandth in ${ring(p.t60)}.`
      : `The feedback rings at ${fmtHz(p.hz)} and never fades: it grows.`;
  }

  // ---------------------------------------------------------------- controls

  function buildControls() {
    const box = $("#lab-terms");
    box.replaceChildren();
    lab.rows = {};
    for (const spec of lab.info.params) {
      const k = spec.id, t = TERMS[k];
      if (!t) continue;
      const lo = Math.max(spec.min, -SLIDER_SPAN), hi = Math.min(spec.max, SLIDER_SPAN);
      const scale = sliderScale(spec, lo, hi, SLIDER_STEP);
      const id = `lab-${k}`;
      const range = el("input", { type: "range", min: scale.min, max: scale.max, step: scale.step });
      range.setAttribute("aria-label", `${k} slider`);
      // No inputMode "decimal": a phone's decimal keypad has no minus key.
      const num = el("input", { type: "number", id, min: spec.min, max: spec.max, step: "any" });
      const err = el("div", { className: "err", hidden: true });
      const nudge = (d) => {
        const b = el("button", { type: "button", className: "btn ghost nudge", textContent: d < 0 ? "−" : "+" });
        b.setAttribute("aria-label", `${k} ${d < 0 ? "down" : "up"} by ${SLIDER_STEP}`);
        b.addEventListener("click", () => {
          const v = Math.min(spec.max, Math.max(spec.min, Number((lab.coeffs[k] + d).toFixed(6))));
          setCoeffs({ [k]: v });
        });
        return b;
      };
      range.addEventListener("input", () => setCoeffs({ [k]: scale.toValue(Number(range.value)) }, { from: range }));
      num.addEventListener("input", () => {
        const v = Number(num.value);
        const bad = num.value.trim() === "" || !Number.isFinite(v) || v < spec.min || v > spec.max;
        num.classList.toggle("invalid", bad);
        err.hidden = !bad;
        if (bad) { err.textContent = `Must be between ${fmtNum(spec.min)} and ${fmtNum(spec.max)}`; return; }
        setCoeffs({ [k]: v }, { from: num });
        // If the triangle held the value back, say so by showing what was used.
        if (lab.coeffs[k] !== v) {
          num.classList.add("held");
          err.hidden = false;
          err.textContent = `Held at ${fmtField(lab.coeffs[k])} to stay stable. "Allow unstable" below lets it go further.`;
        }
      });
      num.addEventListener("blur", () => {
        num.value = fmtField(lab.coeffs[k]);
        num.classList.remove("invalid", "held");
        err.hidden = true;
      });
      const row = el("div", { className: "term" },
        el("span", { className: "term-sign", textContent: t.sign || "=" }),
        el("label", { htmlFor: id, className: "term-name" },
          el("b", { textContent: k }), el("span", { textContent: ` · ${t.sample}` }),
          el("small", { textContent: t.gloss })),
        el("div", { className: "term-num" }, nudge(-SLIDER_STEP), num, nudge(SLIDER_STEP)),
        range, err);
      box.append(row);
      lab.rows[k] = { range, num, scale };
    }
    const ex = $("#lab-example");
    ex.replaceChildren(el("option", { value: "", textContent: "Examples…" }),
      ...EXAMPLES.map(([name], i) => el("option", { value: i, textContent: name })));
  }

  // ---------------------------------------------------------------- engine link

  function findBiquad(preset) {
    const i = preset?.chain?.findIndex((s) => s.effect === EFFECT) ?? -1;
    return i < 0 ? null : { slot: i, params: preset.chain[i].params ?? {}, length: preset.chain.length };
  }

  // Look at what the engine is running. If there is a biquad in it, the page takes its
  // numbers and drives it; if not, it offers to load one.
  async function attach() {
    if (!lab.info) return;
    let running;
    try { running = await api("GET", "/api/engine/preset"); }
    catch (e) { toast(e.message, true); return; }
    lab.loadedKey = JSON.stringify(running.loaded);
    const found = findBiquad(running.preset);
    lab.active = !!found;
    if (found) {
      lab.slot = found.slot;
      lab.chainLength = found.length;
      const c = {};
      for (const spec of lab.info.params) c[spec.id] = found.params[spec.id] ?? spec.default;
      lab.coeffs = c;
      if (!isStable(c)) setAllowUnstable(true, { quiet: true });  // it already is; don't yank it back
    }
    renderActive(running.loaded);
    syncControls();
    syncStream();
    queueDraw();
  }

  function renderActive(loaded) {
    $("#lab-start-card").hidden = lab.active;
    $("#lab-body").hidden = !lab.active;
    $("#lab-live").hidden = !lab.active;
    if (!lab.active) {
      $("#lab-start-what").textContent = loaded
        ? `It replaces what is playing now (${loaded.name}) with a single filter, set to pass the sound through unchanged.`
        : "It loads a single filter, set to pass the sound through unchanged.";
    }
    $("#lab-chain-note").hidden = lab.chainLength < 2;
    $("#lab-chain-note").textContent = lab.chainLength < 2 ? ""
      : `The chain that is playing has ${lab.chainLength} effects; the sliders drive the biquad at position ${lab.slot + 1}. The measured line is the whole chain, the theory line this filter alone.`;
  }

  async function startLab() {
    const preset = {
      format: 1, name: "Biquad lab",
      description: "One biquad filter, driven from the Lab page.",
      buffer_size: lab.health?.buffer_size ?? 128,  // keep the buffer that is running: no restart
      chain: [{ effect: EFFECT, params: { ...PASS } }],
    };
    const r = await api("POST", "/api/engine/load", { preset });
    state.loaded = r.loaded;
    lab.allowUnstable = false;
    $("#lab-unstable").checked = false;
    await setCeiling(LAB_CEILING_DB);
    await attach();
    toast("Lab started: the guitar now runs through the biquad");
    pollHealth();
  }

  async function setCeiling(db) {
    lab.wantCeiling = db;
    renderCeiling(db);
    try { await api("POST", "/api/engine/guard", { ceiling_db: db }); }
    catch (e) { toast(e.message, true); }
  }

  function renderCeiling(db) {
    const sel = $("#lab-ceiling");
    const options = [-24, -18, -12, -6, NORMAL_CEILING_DB];
    if (!options.includes(db)) options.push(db);
    sel.replaceChildren(...options.sort((a, b) => a - b).map((d) => {
      const o = el("option", { value: d, textContent: `${String(d).replace("-", "−")} dBFS${d === NORMAL_CEILING_DB ? " (normal)" : ""}` });
      o.disabled = lab.allowUnstable && d > LAB_CEILING_DB;
      return o;
    }));
    sel.value = String(db);
  }

  function setAllowUnstable(on, { quiet = false } = {}) {
    lab.allowUnstable = on;
    $("#lab-unstable").checked = on;
    $("#lab-unstable-note").hidden = !on;
    const current = lab.wantCeiling ?? lab.health?.guard_ceiling_db ?? NORMAL_CEILING_DB;
    if (on && current > LAB_CEILING_DB && !quiet) setCeiling(LAB_CEILING_DB);
    else renderCeiling(current);
    // Switched off with the point outside: bring it back in.
    if (!on && !isStable(lab.coeffs)) setCoeffs({ a1: lab.coeffs.a1, a2: lab.coeffs.a2 });
    queueDraw();
  }

  function onHealth({ health, loaded }) {
    lab.health = health;
    if (!lab.view) return;
    if (JSON.stringify(loaded) !== lab.loadedKey && !lab.dragging) attach();
    if (lab.wantCeiling == null) {
      lab.wantCeiling = health.guard_ceiling_db;
      renderCeiling(health.guard_ceiling_db);
    } else if (lab.active && health.running && Math.abs(health.guard_ceiling_db - lab.wantCeiling) > 0.05) {
      // The engine restarted or reloaded the chain, which puts the cap back to normal.
      if (lab.wantCeiling < health.guard_ceiling_db) setCeiling(lab.wantCeiling);
      else { lab.wantCeiling = health.guard_ceiling_db; renderCeiling(health.guard_ceiling_db); }
    }
    $("#lab-fake-note").hidden = health.engine !== "fake";
  }

  // ---------------------------------------------------------------- measured response

  function wantStream() {
    return lab.view && lab.active && document.visibilityState === "visible";
  }

  function syncStream() {
    if (wantStream() && !lab.es) {
      lab.es = new EventSource(`/api/live/stream?fps=${MEASURE_FPS}`);
      lab.es.onmessage = (e) => {
        const f = JSON.parse(e.data);
        lab.paused = !!f.paused;
        if (f.paused || f.idle || f.error) lab.measured = null;
        else if ("response" in f) lab.measured = f.response;
        queueDraw();
      };
    } else if (!wantStream() && lab.es) {
      lab.es.close();
      lab.es = null;
      lab.measured = null;
    }
  }

  // ---------------------------------------------------------------- drawing

  function readColors() {
    const cs = getComputedStyle(document.documentElement);
    const v = (n) => cs.getPropertyValue(n).trim();
    lab.C = { text: v("--text"), muted: v("--muted"), line: v("--line"), surface2: v("--surface-2"),
      ok: v("--ok"), bad: v("--bad"), accent: v("--accent"), measured: v("--ch1") };
  }

  function fit(cv) {
    const r = cv.getBoundingClientRect();
    const dpr = window.devicePixelRatio || 1;
    const w = Math.max(1, Math.round(r.width * dpr)), h = Math.max(1, Math.round(r.height * dpr));
    if (cv.width !== w || cv.height !== h) { cv.width = w; cv.height = h; }
    const ctx = cv.getContext("2d");
    ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
    ctx.clearRect(0, 0, r.width, r.height);
    ctx.font = "11px system-ui, -apple-system, sans-serif";
    return { ctx, w: r.width, h: r.height };
  }

  function queueDraw() {
    if (lab.drawQueued || !lab.view) return;
    lab.drawQueued = true;
    requestAnimationFrame(() => { lab.drawQueued = false; if (lab.view && lab.active) { drawResponse(); drawTriangle(); } });
  }

  const mix = (color, alpha) => `color-mix(in srgb, ${color} ${Math.round(alpha * 100)}%, transparent)`;

  function drawResponse() {
    const C = lab.C, sr = sampleRate(), c = f32(lab.coeffs), stable = isStable(lab.coeffs);
    const { ctx, w, h } = fit($("#cv-lab-response"));
    const pad = 14, ph = h - pad;
    const fx = (hz) => Math.log(hz / FMIN) / Math.log(FMAX / FMIN) * w;

    const N = 240, theory = [];
    for (let i = 0; i <= N; i++) {
      const hz = FMIN * Math.pow(FMAX / FMIN, i / N);
      theory.push([hz, gainDb(c, hz, sr)]);
    }
    const m = lab.measured;
    const extremes = theory.map(([, d]) => d).filter(Number.isFinite).map(Math.abs);
    const top = Math.max(6, ...extremes.map((d) => Math.min(d, 66)));
    const span = [12, 24, 48].find((s) => top <= s * 0.92) ?? 72;
    const y = (d) => ph / 2 - Math.max(-span, Math.min(span, d)) / span * ph / 2;

    ctx.strokeStyle = C.line; ctx.fillStyle = C.muted; ctx.lineWidth = 1;
    for (const hz of [50, 100, 200, 500, 1000, 2000, 5000, 10000]) {
      const x = fx(hz);
      ctx.globalAlpha = 0.6;
      ctx.beginPath(); ctx.moveTo(x, 0); ctx.lineTo(x, ph); ctx.stroke();
      ctx.globalAlpha = 1;
      ctx.fillText(hz >= 1000 ? `${hz / 1000}k` : String(hz), x + 2, h - 3);
    }
    for (const d of [-span / 2, 0, span / 2]) {
      ctx.globalAlpha = d === 0 ? 1 : 0.35;
      ctx.beginPath(); ctx.moveTo(0, y(d)); ctx.lineTo(w, y(d)); ctx.stroke();
      ctx.globalAlpha = 1;
      ctx.fillText(`${d > 0 ? "+" : ""}${d} dB`, w - 42, y(d) - 2);
    }

    // Measured: out ÷ in. Faint where the two don't track each other (low coherence),
    // which is also where the guitar has no energy to measure with.
    let agree = null;
    if (m && m.freqs) {
      // A wide band under the thin theory line, so both show where they agree.
      ctx.lineWidth = 6; ctx.lineCap = "round";
      let sum = 0, n = 0;
      for (let i = 0; i < m.freqs.length; i++) {
        const b = m.mag_db[i];
        if (b != null && m.coherence[i] >= 0.9 && !m.settling) { sum += Math.abs(b - gainDb(c, m.freqs[i], sr)); n++; }
        if (i === 0) continue;
        const a = m.mag_db[i - 1];
        if (a == null || b == null) continue;
        const coh = Math.min(m.coherence[i - 1], m.coherence[i]);
        // Out of date (a slider just moved, the analysis is starting again): very faint.
        ctx.strokeStyle = mix(C.measured, (0.12 + 0.88 * coh * coh) * (m.settling ? 0.3 : 1));
        ctx.beginPath(); ctx.moveTo(fx(m.freqs[i - 1]), y(a)); ctx.lineTo(fx(m.freqs[i]), y(b)); ctx.stroke();
      }
      if (n >= 8) agree = { db: sum / n, bands: n, of: m.freqs.length };
    }

    // Theory, on top: the curve the five numbers should give.
    ctx.lineWidth = 2; ctx.lineCap = "butt";
    ctx.strokeStyle = stable ? C.accent : mix(C.bad, 0.7);
    ctx.setLineDash(stable ? [] : [5, 4]);
    ctx.beginPath();
    theory.forEach(([hz, d], i) => {
      const yy = y(Number.isFinite(d) ? d : (d > 0 ? span : -span));
      i ? ctx.lineTo(fx(hz), yy) : ctx.moveTo(fx(hz), yy);
    });
    ctx.stroke();
    ctx.setLineDash([]);

    const note = $("#lab-measured");
    note.dataset.agreeDb = agree ? agree.db.toFixed(2) : "";
    note.dataset.agreeBands = agree ? String(agree.bands) : "";
    note.textContent = lab.paused ? "Live analysis is paused (Live page), so there is no measured line."
      : !m ? "No measured line yet: it appears when there is sound. Strum, let it ring, then move a slider."
      : !stable ? "Measured line: what the limiter lets out, not the filter's own response."
      : m.settling ? "The faint measured line is from before the last change. It starts again a moment after the numbers stop moving, if there is sound."
      : agree ? `Measured follows theory within ${agree.db.toFixed(1)} dB on average, over the ${agree.bands} of ${agree.of} bands where the guitar gives a clear reading.`
      : "Measured line is faint where the guitar has little energy. Play something with more in it (a strum) for a clearer reading.";
  }

  // The (a1, a2) plane. Inside the triangle the filter is stable.
  const TRI = { a1: 2.35, a2: 1.3, pad: 6 };
  function triXY(w, h) {
    const pw = w - 2 * TRI.pad, ph = h - 2 * TRI.pad;
    return {
      x: (a1) => TRI.pad + (a1 + TRI.a1) / (2 * TRI.a1) * pw,
      y: (a2) => TRI.pad + (TRI.a2 - a2) / (2 * TRI.a2) * ph,
      a1: (x) => (x - TRI.pad) / pw * 2 * TRI.a1 - TRI.a1,
      a2: (y) => TRI.a2 - (y - TRI.pad) / ph * 2 * TRI.a2,
    };
  }

  function drawTriangle() {
    const C = lab.C;
    const { ctx, w, h } = fit($("#cv-lab-triangle"));
    const t = triXY(w, h), stable = isStable(lab.coeffs);

    ctx.fillStyle = mix(C.bad, lab.allowUnstable ? 0.1 : 0.04);
    ctx.fillRect(0, 0, w, h);
    ctx.beginPath();
    ctx.moveTo(t.x(-2), t.y(1)); ctx.lineTo(t.x(2), t.y(1)); ctx.lineTo(t.x(0), t.y(-1)); ctx.closePath();
    ctx.fillStyle = C.surface2; ctx.fill();
    ctx.fillStyle = mix(C.ok, 0.16); ctx.fill();
    ctx.strokeStyle = C.ok; ctx.lineWidth = 1.5; ctx.stroke();

    // Axes through the centre (a1 = 0, a2 = 0: no feedback).
    ctx.strokeStyle = C.line; ctx.lineWidth = 1;
    ctx.beginPath(); ctx.moveTo(t.x(-TRI.a1), t.y(0)); ctx.lineTo(t.x(TRI.a1), t.y(0));
    ctx.moveTo(t.x(0), t.y(-TRI.a2)); ctx.lineTo(t.x(0), t.y(TRI.a2)); ctx.stroke();

    // a2 = a1²/4: above it the feedback rings (complex poles), below it does not.
    ctx.strokeStyle = C.muted; ctx.setLineDash([4, 4]);
    ctx.beginPath();
    for (let i = 0; i <= 80; i++) {
      const a1 = -2 + 4 * i / 80, xx = t.x(a1), yy = t.y(a1 * a1 / 4);
      i ? ctx.lineTo(xx, yy) : ctx.moveTo(xx, yy);
    }
    ctx.stroke(); ctx.setLineDash([]);

    ctx.fillStyle = C.muted;
    ctx.textAlign = "center";
    ctx.fillText("rings", t.x(0), t.y(0.62));
    ctx.fillText("no ringing", t.x(0), t.y(-0.28));
    ctx.fillText("rings for ever ↑", t.x(0), t.y(1) - 5);
    ctx.textAlign = "left"; ctx.fillText("a2", t.x(0) + 4, t.y(-TRI.a2) - 4);
    ctx.fillText("−2", t.x(-2), t.y(1) - 5);
    ctx.textAlign = "right"; ctx.fillText("a1", t.x(TRI.a1) - 2, t.y(0) - 4);
    ctx.fillText("+2", t.x(2), t.y(1) - 5);
    ctx.textAlign = "left";
    ctx.fillText("grows at 0 Hz", 4, t.y(-0.7));
    ctx.textAlign = "right";
    ctx.fillText(`grows at ${Math.round(sampleRate() / 2000)} kHz`, w - 4, t.y(-0.7));
    ctx.textAlign = "left";

    // The point.
    const px = t.x(Math.max(-TRI.a1, Math.min(TRI.a1, lab.coeffs.a1)));
    const py = t.y(Math.max(-TRI.a2, Math.min(TRI.a2, lab.coeffs.a2)));
    ctx.fillStyle = mix(stable ? C.accent : C.bad, 0.25);
    ctx.beginPath(); ctx.arc(px, py, 14, 0, 2 * Math.PI); ctx.fill();
    ctx.fillStyle = stable ? C.accent : C.bad;
    ctx.strokeStyle = C.text; ctx.lineWidth = 1.5;
    ctx.beginPath(); ctx.arc(px, py, 6, 0, 2 * Math.PI); ctx.fill(); ctx.stroke();
  }

  function wireTriangle() {
    const cv = $("#cv-lab-triangle");
    const move = (e) => {
      const r = cv.getBoundingClientRect(), t = triXY(r.width, r.height);
      const a1 = Math.max(-2, Math.min(2, t.a1(e.clientX - r.left)));
      const a2 = Math.max(-1, Math.min(1, t.a2(e.clientY - r.top)));
      setCoeffs({ a1: Number(a1.toFixed(3)), a2: Number(a2.toFixed(3)) });
    };
    cv.addEventListener("pointerdown", (e) => {
      lab.dragging = true;
      cv.setPointerCapture(e.pointerId);
      move(e);
    });
    cv.addEventListener("pointermove", (e) => { if (lab.dragging) move(e); });
    const end = () => { lab.dragging = false; };
    cv.addEventListener("pointerup", end);
    cv.addEventListener("pointercancel", end);
  }

  // ---------------------------------------------------------------- wiring

  function onView(view) {
    lab.view = view === "lab";
    if (lab.view) {
      if (!lab.info) {
        $("#lab-missing").hidden = !state.catalog;  // not known yet while the catalog loads
        $("#lab-start-card").hidden = true;
        $("#lab-body").hidden = true;
      } else {
        $("#lab-missing").hidden = true;
        // Coming to the page changes nothing by itself: take the cap as it is now.
        lab.wantCeiling = null;
        if (lab.health) onHealth({ health: lab.health, loaded: state.loaded });
        attach();
      }
    }
    syncStream();
  }

  function init() {
    readColors();
    matchMedia("(prefers-color-scheme: dark)").addEventListener("change", () => { readColors(); queueDraw(); });
    window.addEventListener("resize", queueDraw);
    document.addEventListener("fx:view", (e) => onView(e.detail));
    document.addEventListener("fx:health", (e) => onHealth(e.detail));
    const onCatalog = () => {
      lab.info = state.effects[EFFECT] ?? null;
      if (lab.info) buildControls();
      if (lab.view) onView("lab");
    };
    document.addEventListener("fx:catalog", onCatalog);
    document.addEventListener("visibilitychange", syncStream);

    $("#lab-start").addEventListener("click", (e) => busy(e.currentTarget, startLab));
    $("#lab-reset").addEventListener("click", () => setCoeffs({ ...PASS }));
    $("#lab-example").addEventListener("change", (e) => {
      const i = e.target.value;
      e.target.value = "";
      if (i !== "") setCoeffs(EXAMPLES[Number(i)][1](sampleRate()));
    });
    $("#lab-unstable").addEventListener("change", (e) => setAllowUnstable(e.target.checked));
    $("#lab-ceiling").addEventListener("change", (e) => setCeiling(Number(e.target.value)));
    wireTriangle();
    // app.js may have fetched the catalog and shown this page while this file was still loading.
    if (state.catalog) onCatalog();
    if (!$("#view-lab").hidden && !lab.view) onView("lab");
  }

  init();
})();

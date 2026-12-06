// Latency page: start a round-trip measurement, follow it live, compare measured vs the
// model vs what JACK reports. Uses $, el, api, toast, busy, setTile and pollHealth from app.js.
// The measuring itself is a separate process on the box (harness/fxharness/latency.py); this
// page only starts it and shows the progress the server relays (/api/latency/stream).
"use strict";

(() => {
  const FINAL = ["done", "failed", "cancelled"];
  const PHASE = {
    starting: "Restarting the audio server",
    stopping_audio: "Stopping the audio",
    waiting_for_cable: "Plug the cable in: OUT → IN",
    measuring: "Measuring",
    waiting_for_unplug: "Done measuring: unplug the cable",
    restoring: "Bringing the audio back",
  };
  const L = {
    overview: null,   // GET /api/latency
    state: null,      // the sweep's progress (state.json)
    liveRun: null,    // the run that state points at, with its records
    shown: null,      // the run on screen (liveRun, or a past one picked from the list)
    pick: null,       // run id picked by hand; null = follow the latest
    es: null,
    active: false,
    confirming: false,
    seen: new Set(),  // "run/config" rows already drawn, so new ones can flash
    selected: null,
    lastPhase: null,
  };

  const ms = (v, d = 2) => (v == null ? "—" : `${Number(v).toFixed(d)} ms`);
  const when = (iso) => (iso ? new Date(iso).toLocaleString([], { month: "short", day: "numeric", hour: "numeric", minute: "2-digit" }) : "");
  const running = () => !!(L.state && L.state.running);

  // ---------- running now ----------

  function renderNow() {
    const now = L.overview?.now;
    const cfg = now?.config;
    const rec = now?.measured;
    $("#lat-now-cfg").textContent = cfg
      ? `Buffer ${cfg.buffer} · ${cfg.periods} periods · ${cfg.sync ? "sync" : "async"}`
      : running() || L.state?.engine_held ? "Audio is stopped for the measurement" : "The audio engine isn't running";
    setTile("lat-measured", rec ? ms(rec.measured_ms) : "—");
    $('.tile[data-k="lat-measured"]').classList.toggle("good", !!rec && rec.measured_ms <= 10);
    $('.tile[data-k="lat-measured"]').classList.toggle("warn", !!rec && rec.measured_ms > 10);
    setTile("lat-model", cfg ? ms(now.model_ms) : "—");
    setTile("lat-jack", rec?.jack_ms != null ? ms(rec.jack_ms) : "—");
    let cap = "";
    if (cfg && rec) {
      const diff = rec.measured_ms - now.model_ms;
      cap = `Measured ${when(rec.at)}${rec.path === "engine" ? ", through the engine" : ""}: ` +
        `${rec.measured_frames.toFixed(1)} samples, ${Math.abs(diff).toFixed(2)} ms ${diff >= 0 ? "more" : "less"} than the model says.` +
        (rec.simulated ? " (Simulated numbers.)" : "");
    } else if (cfg) {
      cap = "Not measured yet for this configuration: the health tile is showing an estimate.";
    }
    $("#lat-now-cap").textContent = cap;
  }

  // ---------- start / progress / held ----------

  function planSeconds() {
    const plan = L.overview?.plans?.[$("#lat-plan").value];
    if (!plan) return 0;
    return plan.configs.length * (Number($("#lat-seconds").value) + (L.overview.seconds?.overhead ?? 6)) + 15;
  }
  const roughly = (s) => (s < 90 ? `about ${Math.round(s / 10) * 10} seconds` : `about ${Math.round(s / 60)} minutes`);

  function renderPlan() {
    const plan = L.overview?.plans?.[$("#lat-plan").value];
    if (!plan) return;
    $("#lat-plan-about").textContent = `${plan.about} ${plan.configs.length} configurations, ${roughly(planSeconds())}.`;
    $("#lat-warn").textContent = L.overview.mode === "real"
      ? `The guitar will be silent for ${roughly(planSeconds())}. The audio server restarts for every configuration, and this page loses the engine until it is over; that is expected. A test tone plays from the output.`
      : L.overview.mode === "sandbox"
        ? "Rehearsal on a second, dummy audio server: the real audio is not touched and no cable is needed. The numbers mean nothing."
        : "Simulation: nothing is stopped and the numbers are made up. It shows how a real run goes.";
  }

  function renderControl() {
    const st = L.state;
    const run = running();
    const held = !run && !!st && (st.engine_held || st.died);
    $("#lat-idle").hidden = run || held || L.confirming;
    $("#lat-confirm").hidden = run || held || !L.confirming;
    $("#lat-progress").hidden = !run;
    $("#lat-held").hidden = !held;
    const card = $("#lat-control");
    card.classList.toggle("ask", run && (st.phase === "waiting_for_cable" || st.phase === "waiting_for_unplug"));

    const failed = !run && st && st.phase === "failed" && !held;
    $("#lat-last-error").textContent = failed ? `Last run: ${st.message}` : "";

    if (held) {
      $("#lat-held-text").textContent = st.died
        ? "The last measurement stopped unexpectedly, and the audio may still be off. Unplug the loopback cable, then clean up."
        : "The audio is still stopped, because the box could not tell whether the loopback cable is out. " +
          "With the cable in, starting the engine would make a feedback loop. Unplug the cable (and plug the guitar back in), then start the audio.";
      $("#lat-finish").hidden = !!st.died;
      $("#lat-restore").hidden = !st.died;
    }
    if (!run) return;

    const live = st.live;
    $("#lat-phase").textContent = PHASE[st.phase] ?? st.phase;
    $("#lat-count").textContent = st.phase === "measuring" || st.phase === "starting"
      ? `${Math.min(st.index + 1, st.total)} of ${st.total}` : "";
    $("#lat-message").textContent = st.message || "";
    const big = $("#lat-live-ms");
    const sub = $("#lat-live-sub");
    if (st.phase === "waiting_for_cable") {
      big.textContent = live?.signal ? ms(live.ms) : "no tone yet";
      sub.textContent = live?.signal ? "the tone is coming back" : "listening for the test tone…";
    } else if (st.phase === "waiting_for_unplug") {
      big.textContent = live?.signal ? "cable still in" : "cable out";
      sub.textContent = live?.signal ? "the tone is still coming back" : "";
    } else if (st.phase === "measuring") {
      big.textContent = live?.ms != null ? ms(live.ms) : "…";
      sub.textContent = live ? `${live.readings} readings · ${Math.min(live.elapsed, live.seconds).toFixed(0)} of ${live.seconds} s` : "";
    } else {
      big.textContent = "…";
      sub.textContent = "";
    }
    const within = st.phase === "measuring" && live?.seconds ? Math.min(1, live.elapsed / live.seconds) : 0;
    const done = st.phase === "waiting_for_unplug" || st.phase === "restoring" ? st.total : st.index + within;
    $("#lat-fill").style.width = `${(100 * done / Math.max(1, st.total)).toFixed(1)}%`;
    $("#lat-skip").hidden = st.phase !== "waiting_for_unplug";
    $("#lat-cancel").hidden = st.phase === "waiting_for_unplug" || st.phase === "restoring";
  }

  // ---------- results: chart + table ----------

  function rowsFor(run) {
    if (!run) return [];
    const byId = new Map((run.records ?? []).map((r) => [r.id, r]));
    const isLive = running() && L.state.run_id === run.id;
    const current = isLive && ["starting", "waiting_for_cable", "measuring"].includes(L.state.phase) ? L.state.current?.id : null;
    return (run.configs ?? []).map((cfg) => ({
      cfg, rec: byId.get(cfg.id) ?? null,
      status: byId.has(cfg.id) ? byId.get(cfg.id).status : cfg.id === current ? "now" : isLive ? "queued" : "skipped",
    }));
  }

  // The row for how the box runs now: through the engine if this run measured that, else direct.
  function isRunningConfig(cfg, run = L.shown) {
    const now = L.overview?.now?.config;
    const same = (c) => !c.switched && c.buffer === now.buffer && c.periods === now.periods && c.sync === now.sync && c.rate === now.rate;
    if (!now || !same(cfg)) return false;
    return cfg.path === "engine" || !(run?.configs ?? []).some((c) => same(c) && c.path === "engine");
  }

  function niceMax(v) {
    const want = Math.max(12, v * 1.22);  // room for the value label after the last mark
    for (const m of [12, 16, 20, 25, 30, 40, 50, 60, 80, 100, 150, 200]) if (m >= want) return m;
    return Math.ceil(want / 100) * 100;
  }

  function detailText(row) {
    const { cfg, rec, status } = row;
    if (status === "queued") return `${cfg.label}: waiting its turn.`;
    if (status === "now") return `${cfg.label}: being measured now.`;
    if (status === "skipped") return `${cfg.label}: not measured in this run.`;
    if (rec.status === "failed") return `${cfg.label}: could not be measured. ${rec.error ?? ""}`;
    if (rec.status === "no_signal") return `${cfg.label}: no tone came back, so nothing was measured.`;
    const parts = [
      `${cfg.label}: measured ${ms(rec.measured_ms)} (${rec.measured_frames.toFixed(1)} samples, ${rec.readings} readings within ${rec.spread_frames.toFixed(2)} of each other).`,
      `Model ${ms(rec.model_ms)}.`,
    ];
    if (rec.jack_frames != null) {
      parts.push(`JACK reports ${rec.jack_capture_frames} in + ${rec.jack_playback_frames} out = ${rec.jack_frames} samples (${ms(rec.jack_ms)}); ` +
        `the other ${ms(rec.extra_ms)} is mostly the converters.`);
    }
    if (rec.engine) parts.push(`The engine itself reports ${rec.engine.capture_frames} + ${rec.engine.playback_frames} samples at buffer ${rec.engine.buffer_size}.`);
    const after = rec.engine?.playback_frames_after_switch;
    if (after != null && after !== rec.engine.playback_frames) {
      parts.push(`Right after the buffer change, with its connections left in place, the engine still reported ${after} samples on the output side: its figure was stale until the ports were reconnected.`);
    }
    parts.push(rec.xruns ? `${rec.xruns} xrun${rec.xruns > 1 ? "s" : ""} in ${rec.seconds} s.` : `No xruns in ${rec.seconds} s.`);
    if (rec.uncertain) parts.push("jack_iodelay flagged some readings as uncertain.");
    return parts.join(" ");
  }

  function renderResults(fromStream = false) {
    const run = L.shown;
    const rows = rowsFor(run);
    const chart = $("#lat-chart");
    const tbody = $("#lat-rows");
    $("#lat-results").hidden = !run;
    if (!run) return;

    const liveMs = running() && L.state.run_id === run.id && L.state.phase === "measuring" ? L.state.live?.ms : null;
    let top = liveMs ?? 0;
    for (const { rec, cfg } of rows) {
      top = Math.max(top, rec?.measured_ms ?? 0, rec?.jack_ms ?? 0, rec?.model_ms ?? 2 * cfg.buffer / cfg.rate * 1000 + 1);
    }
    const max = niceMax(top);
    const step = max <= 12 ? 2 : max <= 30 ? 5 : max <= 60 ? 10 : max <= 100 ? 20 : 50;
    chart.style.setProperty("--max", max);
    chart.style.setProperty("--step", step);
    const pct = (v) => `${Math.min(100, (100 * v) / max).toFixed(2)}%`;

    const axis = $("#lat-axis");
    axis.replaceChildren();
    for (let t = 0; t < max; t += step) axis.append(el("span", { textContent: t === 0 ? "0 ms" : String(t), style: `left:${pct(t)}` }));

    const chartRows = [];
    const tableRows = [];
    for (const row of rows) {
      const { cfg, rec, status } = row;
      const key = `${run.id}/${cfg.id}`;
      const fresh = fromStream && rec && !L.seen.has(key);
      if (rec) L.seen.add(key);

      // chart row: a button, so it can be tapped or focused for the details
      const label = el("div", { className: "lat-row-label" }, el("b", { textContent: cfg.label }));
      if (isRunningConfig(cfg)) label.append(el("span", { className: "chip on", textContent: "running now" }));
      if (status === "now") label.append(el("span", { className: "chip warn", textContent: "measuring" }));
      if (rec && rec.xruns != null) {
        label.append(el("span", { className: `x${rec.xruns ? " some" : ""}`, textContent: rec.xruns ? `${rec.xruns} xrun${rec.xruns > 1 ? "s" : ""}` : "0 xruns" }));
      }
      const track = el("div", { className: "lat-track" });
      const model = rec?.model_ms ?? 2 * cfg.buffer / cfg.rate * 1000 + 1;
      const measured = rec?.measured_ms ?? (status === "now" ? liveMs : null);
      if (measured != null) track.append(el("div", { className: "lat-bar", style: `width:${pct(measured)}` }));
      track.append(el("i", { className: "lat-mark model", style: `left:${pct(model)}` }));
      if (rec?.jack_ms != null) track.append(el("i", { className: "lat-mark jack", style: `left:${pct(rec.jack_ms)}` }));
      const right = Math.max(measured ?? 0, model, rec?.jack_ms ?? 0);
      const text = measured != null ? ms(measured)
        : status === "queued" ? "queued" : status === "now" ? "…"
        : rec?.status === "no_signal" ? "no tone" : rec?.status === "failed" ? "failed" : "not measured";
      track.append(el("span", { className: `lat-val${measured == null ? " dim" : ""}`, textContent: text, style: `left:${pct(right)}` }));
      const btn = el("button", { type: "button", className: `lat-row st-${status}${fresh ? " new" : ""}${L.selected === cfg.id ? " sel" : ""}` }, label, track);
      btn.setAttribute("role", "listitem");
      btn.setAttribute("aria-label", detailText(row));
      const pick = () => {
        L.selected = cfg.id;
        $("#lat-detail").textContent = detailText(row);
        chart.querySelectorAll(".lat-row").forEach((b) => b.classList.toggle("sel", b === btn));
      };
      btn.addEventListener("click", pick);
      btn.addEventListener("mouseenter", pick);
      btn.addEventListener("focus", pick);
      if (L.selected === cfg.id) $("#lat-detail").textContent = detailText(row);
      chartRows.push(btn);

      // table row
      const td = (text, cls = "", small = "") => {
        const c = el("td", { className: cls, textContent: text });
        if (small) c.append(el("small", { textContent: small }));
        return c;
      };
      const tr = el("tr", { className: fresh ? "new" : "" });
      tr.append(td(cfg.label, "", isRunningConfig(cfg) ? "running now" : ""));
      if (rec?.status === "ok") {
        tr.append(
          td(ms(rec.measured_ms), "", `${rec.measured_frames.toFixed(1)} smp`),
          td(ms(rec.model_ms)),
          td(ms(rec.jack_ms), "", rec.jack_frames != null ? `${rec.jack_frames} smp` : ""),
          td(ms(rec.extra_ms)),
          td(String(rec.xruns), rec.xruns ? "warn" : ""));
      } else {
        const why = status === "queued" ? "queued" : status === "now" ? "measuring…"
          : rec?.status === "no_signal" ? "no tone came back" : rec?.status === "failed" ? "failed" : "not measured";
        tr.append(td(why, "muted"), td(ms(model)), td("—", "muted"), td("—", "muted"), td(rec?.xruns != null ? String(rec.xruns) : "—", "muted"));
      }
      tableRows.push(tr);
    }
    chart.replaceChildren(...chartRows);
    tbody.replaceChildren(...tableRows);

    const kind = run.mode === "sim" ? "Simulated run, made-up numbers. "
      : run.mode === "sandbox" ? "Rehearsal on a dummy audio server; the numbers mean nothing. "
      : run.mode === "dry" ? "Dry run without a cable: the measured figure means nothing here; the xruns and JACK's own figures are real. " : "";
    const n = (run.records ?? []).filter((r) => r.status === "ok").length;
    const knob = run.controls?.pisound_volume ? ` Pisound volume knob: ${run.controls.pisound_volume}.` : "";
    $("#lat-run-cap").textContent = `${kind}${when(run.started_at)} · ${n} of ${run.configs.length} measured · ${run.seconds} s each` +
      (run.status === "running" ? " · in progress" : run.status === "done" ? "" : ` · ${run.status}`) + `.${knob}` +
      (run.error && run.status !== "running" ? ` ${run.error}` : "");
    $("#lat-delete").hidden = run.status === "running";
  }

  function renderRunList() {
    const sel = $("#lat-run");
    const runs = L.overview?.runs ?? [];
    sel.replaceChildren(...runs.map((r) => el("option", {
      value: r.id,
      textContent: `${when(r.started_at)} · ${r.plan} · ${r.status === "done" ? `${r.measured} measured` : r.status}${r.mode === "real" ? "" : ` (${r.mode})`}`,
    })));
    sel.hidden = runs.length < 2;
    if (L.shown) sel.value = L.shown.id;
  }

  async function chooseShown() {
    const runs = L.overview?.runs ?? [];
    const want = L.pick ?? L.liveRun?.id ?? runs[0]?.id ?? null;
    if (!want) { L.shown = null; return; }
    if (L.liveRun && want === L.liveRun.id) { L.shown = L.liveRun; return; }
    if (L.shown?.id !== want) L.shown = await api("GET", `/api/latency/runs/${encodeURIComponent(want)}`).catch(() => null);
  }

  // ---------- data ----------

  function renderAll(fromStream = false) {
    const mode = L.overview?.mode;
    const chip = $("#lat-mode");
    chip.hidden = !mode || mode === "real";
    chip.textContent = mode === "sim" ? "simulation" : mode === "sandbox" ? "rehearsal" : "";
    renderNow();
    renderControl();
    renderResults(fromStream);
  }

  async function refresh() {
    L.overview = await api("GET", "/api/latency");
    L.state = L.overview.state;
    L.liveRun = L.overview.run;
    const sel = $("#lat-plan");
    if (!sel.options.length) {
      sel.replaceChildren(...Object.entries(L.overview.plans).map(([id, p]) =>
        el("option", { value: id, textContent: `${p.title} (${p.configs.length})` })));
      $("#lat-seconds").value = String(L.overview.seconds.default);
    }
    renderPlan();
    await chooseShown();
    for (const r of L.shown?.records ?? []) L.seen.add(`${L.shown.id}/${r.id}`);
    renderRunList();
    renderAll();
  }

  function onProgress(p) {
    const wasRunning = running();
    L.state = p.state;
    L.liveRun = p.run;
    if (!L.pick || L.pick === p.run?.id) L.shown = p.run ?? L.shown;
    if (running()) L.confirming = false;
    renderAll(true);
    const phase = L.state?.phase;
    // The run ended, or the audio came back: the overview (past runs, what's running now,
    // the measured number for it) has changed too.
    if ((wasRunning && !running()) || (phase !== L.lastPhase && FINAL.includes(phase))) {
      refresh().catch(() => {});
      setTimeout(() => { refresh().catch(() => {}); pollHealth(); }, 2500);  // the engine needs a moment
    }
    L.lastPhase = phase;
  }

  function openStream() {
    closeStream();
    const es = new EventSource("/api/latency/stream");
    es.onmessage = (e) => { try { onProgress(JSON.parse(e.data)); } catch { /* a torn frame: the next one fixes it */ } };
    // If the web app restarts mid-run, EventSource reconnects by itself and the next
    // message carries the whole picture again.
    L.es = es;
  }
  function closeStream() { L.es?.close(); L.es = null; }

  async function act(path, okText) {
    const r = await api("POST", path, {});
    if (okText || r.message) toast(r.message || okText);
    onProgress(r);
    await refresh();
  }

  function onView(view) {
    L.active = view === "latency";
    if (!L.active) { closeStream(); return; }
    refresh().then(openStream).catch((e) => toast(e.message, true));
  }

  function init() {
    $("#lat-plan").addEventListener("change", renderPlan);
    $("#lat-seconds").addEventListener("change", renderPlan);
    $("#lat-open").addEventListener("click", () => { L.confirming = true; renderPlan(); renderControl(); });
    $("#lat-back").addEventListener("click", () => { L.confirming = false; renderControl(); });
    $("#lat-start").addEventListener("click", (e) => busy(e.currentTarget, async () => {
      L.pick = null;
      const r = await api("POST", "/api/latency/run", { plan: $("#lat-plan").value, seconds: Number($("#lat-seconds").value) });
      L.confirming = false;
      onProgress(r);
      await refresh();
    }));
    $("#lat-cancel").addEventListener("click", (e) => busy(e.currentTarget, () => act("/api/latency/cancel", "Stopping after this step…")));
    $("#lat-skip").addEventListener("click", (e) => busy(e.currentTarget, async () => {
      if (!confirm("Is the loopback cable really unplugged? With it in, starting the engine makes a feedback loop.")) return;
      await act("/api/latency/skip", "Bringing the audio back…");
    }));
    $("#lat-finish").addEventListener("click", (e) => busy(e.currentTarget, () => act("/api/latency/finish")));
    $("#lat-restore").addEventListener("click", (e) => busy(e.currentTarget, () => act("/api/latency/restore")));
    $("#lat-run").addEventListener("change", async (e) => {
      L.pick = e.target.value === L.liveRun?.id ? null : e.target.value;
      L.selected = null;
      $("#lat-detail").textContent = "Tap a row for its numbers.";
      await chooseShown();
      for (const r of L.shown?.records ?? []) L.seen.add(`${L.shown.id}/${r.id}`);
      renderResults();
    });
    $("#lat-delete").addEventListener("click", (e) => busy(e.currentTarget, async () => {
      if (!L.shown || !confirm(`Delete the run from ${when(L.shown.started_at)}? Its records are removed from the box.`)) return;
      await api("DELETE", `/api/latency/runs/${encodeURIComponent(L.shown.id)}`);
      L.pick = null; L.shown = null;
      await refresh();
    }));
    document.addEventListener("fx:view", (e) => onView(e.detail));
    document.addEventListener("visibilitychange", () => {
      if (!L.active) return;
      if (document.visibilityState === "visible") refresh().then(openStream).catch(() => {});
      else closeStream();
    });
    if (!$("#view-latency").hidden) onView("latency");
  }

  init();
})();

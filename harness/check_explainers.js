// Checks the JavaScript inside the filter explainers against the engine.
//
//   node harness/check_explainers.js [path/to/fxrender]     (default build/fxrender)
//
// explainers/biquad.html and explainers/filter-types.html carry a JavaScript
// port of engine/include/fx/filter_design.h (between the fxlib:start and
// fxlib:end comments) and an audio loop for their Listen buttons. This script
// 1. designs the same filters with the page's code and with `fxrender
//    --response` and compares coefficients and response, and
// 2. drives the page's audio callback with a click and compares its spectrum
//    with the formulas.
// Run it after editing either page's script or the recipes.
const fs = require('fs');
const path = require('path');
const { execFileSync } = require('child_process');
const root = path.join(__dirname, '..');
const fxrender = path.resolve(process.argv[2] || path.join(root, 'build', 'fxrender'));
let failures = 0;

function checkRecipes(file) {
  const src = fs.readFileSync(file, 'utf8');
  const m = src.match(/\/\* fxlib:start[\s\S]*?\/\* fxlib:end \*\//);
  if (!m) { console.error('no fxlib block in ' + file); process.exit(2); }
  const lib = new Function(m[0] + '; return {design, biquadMag, chainMag, combMag, firMag, FS, TAU};')();
  
  function engine(effect, params) {
    const args = ['--response', '--effect', effect, '--points', '48', '--no-measure'];
    for (const [k, v] of Object.entries(params)) args.push('--param', `${k}=${v}`);
    return JSON.parse(execFileSync(fxrender, args, { encoding: 'utf8' }));
  }
  const db = (x) => 20 * Math.log10(Math.max(x, 1e-15));
  let worst = 0, fails = 0, n = 0;
  function compare(label, r, magFn, coeffs) {
    let e = 0;
    r.freq_hz.forEach((f, i) => {
      const want = r.gain_db[i], got = db(magFn(lib.TAU * f / lib.FS));
      if (want < -150 && got < -150) return;
      e = Math.max(e, Math.abs(want - got));
    });
    if (coeffs) {
      const s = r.chain[0].sections;
      coeffs.forEach((c, i) => {
        const want = [s[i].b[0], s[i].b[1] || 0, s[i].b[2] || 0, s[i].a[1] || 0, s[i].a[2] || 0];
        const got = [c.b0, c.b1, c.b2, c.a1, c.a2];
        want.forEach((w, j) => { if (Math.abs(w - got[j]) > 1e-9) { console.log('  coefficient mismatch', label, i, j, w, got[j]); fails++; } });
      });
    }
    n++; worst = Math.max(worst, e);
    if (e > 0.01) { fails++; console.log('FAIL', label, 'max error', e.toFixed(4), 'dB'); }
  }
  const D = lib.design;
  // parameters are 32-bit floats in the engine, so round the settings the same way before designing
  const fq = [[40, 0.5], [82.4, 0.707], [250, 4], [1000, 1], [3300, 12], [9000, 0.3], [16000, 2]].map((p) => p.map(Math.fround));
  for (const [f, q] of fq) {
    for (const fam of ['lowpass', 'highpass', 'bandpass', 'notch', 'allpass']) {
      const c = D[fam](f, q);
      compare(`${fam} ${f} ${q}`, engine(fam, { freq_hz: f, q }), (w) => lib.biquadMag(c, w), [c]);
    }
    for (const g of [-18, -3, 6, 24]) {
      let c = D.peak(f, q, g);
      compare(`peak ${f} ${q} ${g}`, engine('peak', { freq_hz: f, q, gain_db: g }), (w) => lib.biquadMag(c, w), [c]);
      const qs = Math.min(q, 4);
      c = D.lowshelf(f, qs, g);
      compare(`lowshelf ${f} ${qs} ${g}`, engine('lowshelf', { freq_hz: f, q: qs, gain_db: g }), (w) => lib.biquadMag(c, w), [c]);
      c = D.highshelf(f, qs, g);
      compare(`highshelf ${f} ${qs} ${g}`, engine('highshelf', { freq_hz: f, q: qs, gain_db: g }), (w) => lib.biquadMag(c, w), [c]);
    }
    for (const id of ['onepole_lowpass', 'onepole_highpass']) {
      const c = D[id](f);
      compare(`${id} ${f}`, engine(id, { freq_hz: f }), (w) => lib.biquadMag(c, w), [c]);
    }
    for (let order = 1; order <= 8; order++) {
      for (const high of [false, true]) {
        const secs = D.butter(f, order, high);
        compare(`butter ${high ? 'hp' : 'lp'} ${f} ${order}`, engine(high ? 'butter_highpass' : 'butter_lowpass', { freq_hz: f, order }), (w) => lib.chainMag(secs, w), secs);
      }
    }
    for (const mix of [[100, 0, 0], [0, 100, 0], [0, 0, 100], [100, 0, 100], [50, -30, 80]]) {
      const c = D.svf(f, q, mix[0] / 100, mix[1] / 100, mix[2] / 100);
      compare(`svf ${f} ${q} ${mix}`, engine('svf', { freq_hz: f, q, low: mix[0], band: mix[1], high: mix[2] }), (w) => lib.biquadMag(c, w), [c]);
    }
  }
  for (const ms of [0.05, 0.3, 1, 2, 9.0909, 23.37].map(Math.fround)) {
    for (const g of [100, 80, -60]) {
      compare(`comb_ff ${ms} ${g}`, engine('comb_ff', { delay_ms: ms, feedforward: g }), (w) => lib.combMag(false, ms * 48, g / 100, w));
    }
    for (const g of [98, 50, -85]) {
      compare(`comb_fb ${ms} ${g}`, engine('comb_fb', { delay_ms: ms, feedback: g }), (w) => lib.combMag(true, ms * 48, g / 100, w));
    }
  }
  {
    const h = Array.from({ length: 32 }, (_, k) => (k < 8 ? 0.125 : 0));
    const p = {}; h.forEach((v, k) => { if (v) p['h' + k] = v; });
    p.h0 = 0.125;
    compare('fir moving average 8', engine('fir', p), (w) => lib.firMag(h, w));
    const h2 = Array.from({ length: 32 }, (_, k) => Math.sin(k * 1.7) * 0.2);
    const p2 = {}; h2.forEach((v, k) => { p2['h' + k] = v; });
    // parameters are 32-bit floats in the engine
    compare('fir arbitrary', engine('fir', p2), (w) => lib.firMag(h2.map(Math.fround), w));
  }
  console.log(`${path.basename(file)}: ${n} recipe comparisons against the engine, worst difference ${worst.toExponential(2)} dB, ${fails} failures`);
  failures += fails;
}

function checkAudio(file) {
  const src = fs.readFileSync(file, 'utf8');
  const m = src.match(/\/\* fxlib:start[\s\S]*?\/\* common:end \*\//);
  if (!m) { console.error('no fxlib..common block in ' + file); process.exit(2); }
  const code = m[0];
  const T = new Function('document', 'window', code + `
    var imp = 0;
    var realSource = sourceSample;
    function block(F){ var buf = new Float32Array(1024); au.get = function(){ return F; }; audioProcess({outputBuffer: {getChannelData: function(){ return buf; }}}); return buf; }
    return {
      setup: function(){ au.ctx = {sampleRate: 48000}; auReset(); au.on = true; },
      respond: function(F, nBlocks){
        sourceSample = function(){ var v = imp; imp = 0; return v; };
        this.setup();
        for (var i = 0; i < 40; i++) block(F);
        imp = 0.01; var out = [];
        for (i = 0; i < nBlocks; i++){ var b = block(F); for (var k = 0; k < b.length; k++) out.push(Math.atanh(b[k]/0.5)/0.6/0.01); }
        return out;
      },
      play: function(F, src, nBlocks){
        sourceSample = realSource; this.setup(); au.src = src;
        var mx = 0, sum = 0, n = 0, bad = 0;
        for (var i = 0; i < nBlocks; i++){ var b = block(F); for (var k = 0; k < b.length; k++){ if (!isFinite(b[k])) bad++; mx = Math.max(mx, Math.abs(b[k])); sum += b[k]*b[k]; n++; } }
        return {max: mx, rms: Math.sqrt(sum/n), bad: bad};
      },
      design: design, chainMag: chainMag, combMag: combMag, firMag: firMag, TAU: TAU, FS: FS
    };
  `)({}, {});
  function magAt(h, f){ let re = 0, im = 0; const w = T.TAU*f/T.FS; for (let n = 0; n < h.length; n++){ re += h[n]*Math.cos(w*n); im -= h[n]*Math.sin(w*n); } return Math.hypot(re, im); }
  const db = (x) => 20*Math.log10(Math.max(x, 1e-12));
  let fails = 0, oks = 0;
  function check(label, F, want, blocks){
    const h = T.respond(F, blocks || 8); let worst = 0;
    for (const f of [50, 110, 250, 500, 1000, 2200, 4700, 9000, 15000]){
      const a = db(magAt(h, f)), b = db(want(T.TAU*f/T.FS));
      if (b < -60) continue;
      worst = Math.max(worst, Math.abs(a - b));
    }
    if (worst > 0.2){ fails++; console.log('FAIL', label, worst.toFixed(3)); } else oks++;
  }
  const D = T.design;
  let s = [D.peak(1000, 2, 9)]; check('peak', {sections: s}, (w) => T.chainMag(s, w));
  s = D.butter(300, 8, true); check('butter hp 8', {sections: s}, (w) => T.chainMag(s, w));
  s = [D.lowpass(2000, 4), D.notch(500, 3)]; check('lp + notch', {sections: s}, (w) => T.chainMag(s, w));
  check('comb ff 1 ms 80%', {comb: {fb: false, d: 48, g: 0.8}}, (w) => T.combMag(false, 48, 0.8, w));
  check('comb ff 0.73 ms -60%', {comb: {fb: false, d: 35.04, g: -0.6}}, (w) => T.combMag(false, 35.04, -0.6, w));
  check('comb fb 2.3 ms 70%', {comb: {fb: true, d: 110.4, g: 0.7}}, (w) => T.combMag(true, 110.4, 0.7, w), 30);
  const h8 = Array.from({length: 32}, (_, k) => k < 8 ? 0.125 : 0); check('fir avg 8', {fir: h8}, (w) => T.firMag(h8, w));
  const h2 = Array.from({length: 32}, (_, k) => Math.sin(k*1.7)*0.2); check('fir arbitrary', {fir: h2}, (w) => T.firMag(h2, w));
  check('pass-through', {}, () => 1);
  for (const srcName of ['pluck', 'buzz', 'noise', 'click']){
    const r = T.play({sections: [D.peak(1000, 2, 9)]}, srcName, 200);
    const ok = r.bad === 0 && r.max <= 0.5 && r.rms > 1e-4;
    if (!ok) fails++;
    if (ok) oks++; else console.log('FAIL', 'source', srcName, 'max', r.max.toFixed(3), 'rms', r.rms.toFixed(4));
  }
  const mute = T.play({mute: true}, 'noise', 3); if (mute.max === 0) oks++; else { console.log('FAIL mute'); fails++; }
  console.log(`${path.basename(file)}: audio loop, ${oks} checks passed, ${fails} failed`);
  failures += fails;
}

for (const name of ['biquad.html', 'filter-types.html']) {
  const file = path.join(root, 'explainers', name);
  checkRecipes(file);
  checkAudio(file);
}
process.exit(failures ? 1 : 0);

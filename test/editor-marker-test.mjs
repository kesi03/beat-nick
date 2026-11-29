// Regression test for the custom Editor's waveform markers.
// Run from sdk/:  node ../test/editor-marker-test.mjs
//
// The Editor page keeps its UI in a strict IIFE.  This harness loads that same
// inline script with a tiny DOM/canvas stub, exposes its internals, and checks
// that a 700 ms status poll cannot undo a local drag or TRIM SILENCE.
import fs from 'fs';
import vm from 'vm';
import path from 'path';
import { fileURLToPath } from 'url';

const here = path.dirname(fileURLToPath(import.meta.url));
const html = fs.readFileSync(path.join(here, '..', 'firmware', 'beat-nick', 'editor', 'index.html'), 'utf8');
const match = html.match(/<script>([\s\S]*?)<\/script>/);
if (!match) throw new Error('Editor page has no inline script');

let src = match[1];
src = src.replace('(() => {', 'globalThis.__bn = (() => {');
src = src.replace(
  '  boot();\n})();',
  '  buildUI();\n  return { wave, applyStatus, autoTrim, moveMarker, applyWave };\n})();'
);
if (!src.includes('globalThis.__bn')) throw new Error('could not expose the Editor internals');

const ctx2d = new Proxy({}, {
  get(t, p) { return p in t ? t[p] : () => {}; },
  set(t, p, v) { t[p] = v; return true; },
});
const nodes = new Map();
function makeNode(tag = 'div') {
  const classes = new Set();
  return {
    tagName: String(tag).toUpperCase(),
    children: [], style: {}, value: '', textContent: '', title: '',
    type: '', min: '', max: '', accept: '',
    classList: {
      add: (...xs) => xs.forEach((x) => classes.add(x)),
      remove: (...xs) => xs.forEach((x) => classes.delete(x)),
      contains: (x) => classes.has(x),
      toggle: (x, force) => {
        const on = force === undefined ? !classes.has(x) : !!force;
        if (on) classes.add(x); else classes.delete(x);
        return on;
      },
    },
    append(...xs) { this.children.push(...xs); },
    appendChild(x) { this.children.push(x); return x; },
    setAttribute() {}, addEventListener() {}, click() {},
    getContext: () => ctx2d,
    getBoundingClientRect: () => ({ left: 0, top: 0, width: 1024, height: 168 }),
  };
}
const document = {
  activeElement: null,
  querySelector(s) {
    if (!nodes.has(s)) nodes.set(s, makeNode());
    return nodes.get(s);
  },
  createElement(tag) { return makeNode(tag); },
};
const sent = [];
const context = {
  console, TextEncoder, TextDecoder,
  document,
  setInterval: () => 0,
  clearInterval: () => {},
  vibe: {
    ready: Promise.resolve(),
    send: (b) => sent.push(Array.from(b)),
    onValues: () => {}, onData: () => {},
  },
};
vm.runInNewContext(src, context);
const bn = context.__bn;
if (!bn) throw new Error('Editor script did not initialise');

const N = 16, BUCKETS = 128, FRAMES = 8192, RATE = 48000;
const loop = (valid) => ({
  name: valid ? 'fixture' : '', valid, frames: valid ? FRAMES : 0,
  rate: RATE, playing: 0,
});
const status = (crop) => ({
  page: 'SOUND', pad: 1, learn: 0, loader: '',
  loops: Array.from({ length: N }, (_, i) => loop(i === 0)),
  levels: Array(N).fill(0.82), pans: Array(N).fill(0),
  crop, notes: Array.from({ length: N }, (_, i) => i), meter: [0, 0],
});

function waveMessage() {
  const b = new Uint8Array(10 + BUCKETS * 4);
  b[0] = 0x57;
  const le32 = (v, o) => {
    b[o] = v & 255; b[o + 1] = (v >>> 8) & 255;
    b[o + 2] = (v >>> 16) & 255; b[o + 3] = (v >>> 24) & 255;
  };
  le32(FRAMES, 2); le32(RATE, 6);
  for (let i = 0; i < BUCKETS; i++) {
    // Quiet edges, steady signal in the middle: an unambiguous TRIM SILENCE.
    const v = i >= 10 && i <= 117 ? 80 : 0;
    b[10 + i * 4 + 0] = v ? -v & 255 : 0;
    b[10 + i * 4 + 1] = v ? v : 0;
    b[10 + i * 4 + 2] = 0;
    b[10 + i * 4 + 3] = v ? v : 0;
  }
  return b;
}
const near = (a, b) => Math.abs(a - b) < 1e-6;

// Initial status and waveform: full range.
bn.applyStatus(status([0, FRAMES]));
bn.applyWave(waveMessage());
if (!near(bn.wave.inPct, 0) || !near(bn.wave.outPct, 1))
  throw new Error(`initial markers wrong: ${bn.wave.inPct}/${bn.wave.outPct}`);

// Drag OUT to 70%, then let the normal status poll run again.  It must not
// snap the marker back to the firmware's still-unchanged full range.
bn.wave.drag = 'out';
bn.moveMarker({ clientX: 1024 * 0.70 });
if (!near(bn.wave.outPct, 0.70)) throw new Error(`drag did not move OUT: ${bn.wave.outPct}`);
bn.applyStatus(status([0, FRAMES]));
if (!near(bn.wave.outPct, 0.70)) throw new Error(`status poll reset OUT: ${bn.wave.outPct}`);

// TRIM SILENCE must mark the quiet edges and survive another status poll.
bn.autoTrim();
if (!near(bn.wave.inPct, 9 / BUCKETS) || !near(bn.wave.outPct, 120 / BUCKETS))
  throw new Error(`TRIM SILENCE wrong: ${bn.wave.inPct}/${bn.wave.outPct}`);
bn.applyStatus(status([0, FRAMES]));
if (!near(bn.wave.inPct, 9 / BUCKETS) || !near(bn.wave.outPct, 120 / BUCKETS))
  throw new Error('status poll reset TRIM SILENCE');

// A real hardware crop change still wins and updates the Editor immediately.
bn.applyStatus(status([0, FRAMES / 2]));
if (!near(bn.wave.inPct, 0) || !near(bn.wave.outPct, 0.5) || bn.wave.localEdit)
  throw new Error(`hardware crop did not sync: ${bn.wave.inPct}/${bn.wave.outPct}`);

console.log(JSON.stringify({
  dragged_out: 0.70,
  trim: [9 / BUCKETS, 120 / BUCKETS],
  hardware_crop: [0, 0.5],
  outbox_messages: sent.length,
}));
console.log('editor-marker-test: OK');

// Smoke test for the sixteen-deck Editor upload protocol. Run from sdk/:
//   node ../test/editor-test.mjs build/beat-nick.wasm ../media/fixture-legacy.rex
// With no arguments it uses those defaults, so `node ../test/editor-test.mjs` works too.
import fs from 'fs';

const [wasmFile = 'build/beat-nick.wasm', mediaFile = '../media/fixture-legacy.rex'] = process.argv.slice(2);
const CHUNK = 1024; // the bridge limit is 4096 bytes per message

const inst = new WebAssembly.Instance(new WebAssembly.Module(fs.readFileSync(wasmFile)), {
  env: {
    vibe_host_log: (p, n) => console.error('fw:', Buffer.from(new Uint8Array(inst.exports.memory.buffer, p, n)).toString()),
    vibe_host_request: () => {},
    vibe_host_store: () => -1,
  },
});
const e = inst.exports;
e.vibe_wasm_init(48000);

const file = fs.readFileSync(mediaFile);
const nameBuf = Buffer.from(mediaFile.split(/[\\/]/).pop() || 'loop', 'utf8').subarray(0, 60);
const le32 = (n) => [n & 255, (n >>> 8) & 255, (n >>> 16) & 255, (n >>> 24) & 255];
const send = (bytes) => {
  const inbox = new Uint8Array(e.memory.buffer, e.vibe_wasm_editor_inbox(), bytes.length);
  inbox.set(bytes);
  e.vibe_wasm_editor_data_in(bytes.length);
};

// The firmware posts JSON from vibe_on_draw. Consume the post and take the last
// complete object; never invent fields the firmware did not send.
const readStatus = () => {
  const out = e.vibe_wasm_editor_outbox();
  const dv = new DataView(e.memory.buffer);
  dv.setUint32(out, 0, true);
  e.vibe_wasm_draw();
  const len = dv.getUint32(out, true);
  const raw = Buffer.from(new Uint8Array(e.memory.buffer, out + 4, len)).toString();
  let found = {}, from = 0;
  for (;;) {
    const start = raw.indexOf('{"page":"', from);
    if (start < 0) break;
    let depth = 0, end = -1;
    for (let i = start; i < raw.length; i++) {
      if (raw[i] === '{') depth++;
      else if (raw[i] === '}' && --depth === 0) { end = i; break; }
    }
    if (end < 0) break;
    try { found = JSON.parse(raw.slice(start, end + 1)); } catch (_) { /* keep looking */ }
    from = end + 1;
  }
  return found;
};

const pump = (blocks = 1, draw = true) => {
  for (let i = 0; i < blocks; i++) {
    e.vibe_wasm_audio(128, 0);
    if (draw && i % 8 === 0) e.vibe_wasm_draw();
  }
};

// [0x10, pad, nameLen, size:u32le, name...] -> chunks -> finish
send([0x10, 0, nameBuf.length, ...le32(file.length), ...nameBuf]);
for (let off = 0; off < file.length; off += CHUNK) {
  const part = file.subarray(off, Math.min(off + CHUNK, file.length));
  send([0x11, ...le32(off), ...part]);
}
send([0x12]);
send([0x20]); // ask for status

// Upload decoding is incremental across draws; pump sound and draws together,
// like the host does with the Editor open.
let status = {};
for (let i = 0; i < 400; i++) {
  pump(2, true);
  send([0x20]);
  status = readStatus();
  // The factory loop is valid from boot; wait for the uploaded name to land.
  if (status.loops?.[0]?.name === nameBuf.toString() && status.loops[0].frames > 0) break;
}
console.log(JSON.stringify({
  loader: status.loader,
  loop0: status.loops?.[0],
  level0: status.levels?.[0],
}));

if (!['SOUND', 'ENV', 'LOOP', 'SYNC', 'FX', 'MIX'].includes(status.page))
  throw new Error(`bad status page: ${JSON.stringify(status.page)}`);
if (status.loops?.[0]?.name !== nameBuf.toString())
  throw new Error(`bad loop name: ${JSON.stringify(status.loops?.[0]?.name)}`);
if (!status.loops?.[0]?.valid || !(status.loops[0].frames > 0))
  throw new Error(`loop did not finish decoding: ${JSON.stringify(status.loops?.[0])}`);
if (!Number.isFinite(status.levels?.[0])) throw new Error('bad mixer level in status');
if (status.loops.length !== 16) throw new Error(`expected sixteen loops, got ${status.loops.length}`);

// One Editor press toggles the loop on; a release message must not stop it.
send([0x50, 0, 1, 112]);
// vibe_wasm_io() is in | out_l | out_r | in2, VIBE_MAX_BLOCK floats each.
let peak = 0, bad = false;
for (let i = 0; i < 24; i++) {
  e.vibe_wasm_audio(128, 0);
  const io = new Float32Array(e.memory.buffer, e.vibe_wasm_io(), 256 * 4);
  for (let j = 0; j < 128; j++) {
    const l = io[256 + j], r = io[512 + j];
    if (!Number.isFinite(l) || !Number.isFinite(r)) bad = true;
    peak = Math.max(peak, Math.abs(l), Math.abs(r));
  }
}
send([0x50, 0, 0, 0]); // release is ignored by the toggle protocol
pump(24, true);
console.log(JSON.stringify({ audition_peak: +peak.toFixed(4) }));
if (bad) throw new Error('Editor toggle produced a non-finite sample');
if (!(peak >= 0.01)) throw new Error(`Editor toggle was silent (peak ${peak})`);
if (!(peak <= 1.0)) throw new Error(`Editor toggle clipped (peak ${peak})`);

send([0x20]);
status = readStatus();
if (!status.loops?.[0]?.playing) throw new Error('pad did not keep playing after release');

// Pressing the same pad again toggles it off (with a short fade).
send([0x50, 0, 1, 112]);
pump(40, true);
send([0x20]);
status = readStatus();
if (status.loops?.[0]?.playing) throw new Error('pad did not stop after second press');
console.log('editor-test: OK');

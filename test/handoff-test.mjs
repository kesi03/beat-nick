// Finish-first pad handoff: the playing loop ends, then the queued pad starts.
// Run from sdk/:  node ../test/handoff-test.mjs build/beat-nick.wasm
import fs from 'fs';

const [wasmFile = 'build/beat-nick.wasm'] = process.argv.slice(2);
const inst = new WebAssembly.Instance(new WebAssembly.Module(fs.readFileSync(wasmFile)), {
  env: {
    vibe_host_log: (p, n) => console.error('fw:', Buffer.from(new Uint8Array(inst.exports.memory.buffer, p, n)).toString()),
    vibe_host_request: () => {},
    vibe_host_store: () => -1,
  },
});
const e = inst.exports;
e.vibe_wasm_init(48000);

const dv = () => new DataView(e.memory.buffer);
const send = (bytes) => {
  const inbox = new Uint8Array(e.memory.buffer, e.vibe_wasm_editor_inbox(), bytes.length);
  inbox.set(bytes);
  e.vibe_wasm_editor_data_in(bytes.length);
};
function step() {
  const out = e.vibe_wasm_editor_outbox();
  dv().setUint32(out, 0, true);
  e.vibe_wasm_audio(128, 0);
  e.vibe_wasm_draw();
  const len = dv().getUint32(out, true);
  const bytes = Buffer.from(new Uint8Array(e.memory.buffer, out + 4, len));
  dv().setUint32(out, 0, true);
  return bytes;
}
function pump(blocks) { for (let i = 0; i < blocks; i++) step(); }
function readStatus() {
  send([0x20]);
  for (let i = 0; i < 80; i++) {
    const b = step();
    if (b[0] === 0x7b) {
      try { return JSON.parse(b.toString()); } catch (_) { /* keep looking */ }
    }
  }
  throw new Error('firmware posted no status');
}
function pad(id) {
  e.vibe_wasm_event(1, id, 1, 0.9, 0);
  e.vibe_wasm_event(1, id, 0, 0.9, 0);
}
function check(ok, msg, status) {
  if (!ok) throw new Error(`${msg}: ${status ? JSON.stringify({
    playing: status.loops.map((l, i) => l.playing ? i + 1 : 0).filter(Boolean),
    queued: status.queued,
  }) : ''}`);
}
const isPlaying = (s, slot) => !!s.loops[slot].playing;
// Factory loops are 8192 frames = 64 blocks at 48 kHz / 128-frame blocks.
const PAST_BOUNDARY = 70;

pad(0);
let s = readStatus();
check(isPlaying(s, 0) && s.queued === 0, 'pad 1 did not start', s);

pad(1);
s = readStatus();
check(isPlaying(s, 0) && !isPlaying(s, 1) && s.queued === 2,
      'pad 2 must queue, not cut in', s);
pump(10);
s = readStatus();
check(isPlaying(s, 0) && !isPlaying(s, 1) && s.queued === 2,
      'pad 1 must keep playing until the boundary', s);
pump(PAST_BOUNDARY);
s = readStatus();
check(!isPlaying(s, 0) && isPlaying(s, 1) && s.queued === 0,
      'pad 2 must take over at the boundary', s);

// Another pad replaces the queue without cutting in.
pad(2);
s = readStatus();
check(isPlaying(s, 1) && s.queued === 3, 'pad 3 did not queue', s);
pad(3);
s = readStatus();
check(isPlaying(s, 1) && !isPlaying(s, 2) && !isPlaying(s, 3) && s.queued === 4,
      'pad 4 did not replace the queued pad', s);
pump(PAST_BOUNDARY);
s = readStatus();
check(!isPlaying(s, 1) && !isPlaying(s, 2) && isPlaying(s, 3) && s.queued === 0,
      'replacement pad 4 did not start at the boundary', s);

// Pressing the queued pad again cancels the handoff; pad 4 keeps looping.
pad(5);
s = readStatus();
check(isPlaying(s, 3) && s.queued === 6, 'pad 6 did not queue', s);
pad(5);
s = readStatus();
check(isPlaying(s, 3) && !isPlaying(s, 5) && s.queued === 0,
      'queued pad did not cancel', s);
pump(PAST_BOUNDARY);
s = readStatus();
check(isPlaying(s, 3) && !isPlaying(s, 5), 'cancel lost the current loop', s);

// Pressing the playing pad stops now and drops the queue.
pad(3);
pump(20);
s = readStatus();
check(!isPlaying(s, 3), 'pad 4 did not stop', s);
pad(6);
s = readStatus();
check(isPlaying(s, 6), 'pad 7 did not start', s);
pad(7);
s = readStatus();
check(s.queued === 8, 'pad 8 did not queue', s);
pad(6);
s = readStatus();
check(!isPlaying(s, 7) && s.queued === 0,
      'playing pad did not cancel the queue', s);
pump(20);
s = readStatus();
check(!isPlaying(s, 6) && !isPlaying(s, 7), 'cancelled pad started late', s);

// A deck already fading out must not be revived; the next pad starts now.
pad(8);
s = readStatus();
check(isPlaying(s, 8), 'pad 9 did not start', s);
pad(8);
pad(9);
s = readStatus();
check(isPlaying(s, 9) && !isPlaying(s, 8) && s.queued === 0,
      'new pad revived a fading deck', s);

console.log('handoff-test: OK');

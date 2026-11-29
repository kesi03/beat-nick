// Loop-editor protocol test: waveform, crop, note mapping and learn.
// Run from sdk/:  node ../test/loop-editor-test.mjs build/beat-nick.wasm
import fs from 'fs';

const [wasmFile = 'build/beat-nick.wasm'] = process.argv.slice(2);
const WAVE_LEN = 10 + 128 * 4;
const VB_F3 = 2, VB_K3 = 12;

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
const u32at = (b, o) =>
  ((b[o] | (b[o + 1] << 8) | (b[o + 2] << 16) | (b[o + 3] << 24)) >>> 0);
const le32 = (n) => [n & 255, (n >>> 8) & 255, (n >>> 16) & 255, (n >>> 24) & 255];

// The outbox holds one message: { u32 len, u8 bytes[4096] }.  Clear it before
// every draw so the firmware can always post, then take exactly that message.
// A step is one audio block and one draw, as the host's control flow does.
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
function pump(blocks = 1) {
  for (let i = 0; i < blocks; i++) step();
}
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
function waitWave(slot, max = 600) {
  for (let i = 0; i < max; i++) {
    const b = step();
    if (b.length === WAVE_LEN && b[0] === 0x57 && b[1] === slot) return b;
  }
  throw new Error(`no waveform reply for pad ${slot + 1}`);
}
const button = (id) => {
  e.vibe_wasm_event(3, id, 1, 0, 0);
  e.vibe_wasm_event(3, id, 0, 0, 0);
};
const note = (n, down, vel = 0.9) => e.vibe_wasm_event(9, n, down ? 1 : 0, vel, 0);
const pad = (id, down = true) => e.vibe_wasm_event(1, id, down ? 1 : 0, 0.9, 0);
const rawMidi = (st, n, vel = 100) =>
  e.vibe_wasm_event(5, 0, 1, 0, (st & 255) | ((n & 127) << 8) | ((vel & 127) << 16));

// The hardware LOOP page exists and is reachable from K3.
button(VB_K3);
let status = readStatus();
if (status.page !== 'LOOP') throw new Error(`K3 did not open LOOP: ${status.page}`);
if (!Array.isArray(status.crop) || status.crop.length !== 2)
  throw new Error(`status has no crop markers: ${JSON.stringify(status.crop)}`);

// F3 on the LOOP page learns the next note for the selected pad (pad 1).
// A controller profile turns MPK pad 9 into VIBE_EV_PAD id 8, i.e. MIDI 44.
button(VB_F3);
status = readStatus();
if (status.learn !== 1) throw new Error(`F3 did not arm learn: ${JSON.stringify(status.learn)}`);
pad(8); pad(8, false);
status = readStatus();
if (status.notes[0] !== 44 || status.learn !== 0)
  throw new Error(`pad learn failed: ${JSON.stringify(status.notes.slice(0, 2))} learn=${status.learn}`);

// Editor learn also takes a raw MIDI note-on.  The assigned note must win
// over the legacy note % 16 wrapping; the same note then toggles only pad 6.
send([0x27, 5]);
rawMidi(0x90, 72, 100);
rawMidi(0x80, 72, 0);
status = readStatus();
if (status.notes[5] !== 72) throw new Error(`Editor MIDI learn failed: note=${status.notes[5]}`);
note(72, true);
pump(24);
status = readStatus();
if (!status.loops[5].playing) throw new Error('learned note did not trigger pad 6');
note(72, false);
note(72, true);
pump(48);
status = readStatus();
if (status.loops[5].playing) throw new Error('learned note did not toggle pad 6 off');
note(72, false);

// Clicking an Editor pad while LEARN is armed learns that pad's note too.
send([0x27, 9]);
send([0x50, 10, 1, 112]);
status = readStatus();
if (status.notes[9] !== 46) throw new Error(`Editor pad learn failed: note=${status.notes[9]}`);

// A compact waveform is available on the bridge, from the same scan the
// hardware LOOP page draws.  It describes the current published loop.
send([0x25, 0]);
const wave = waitWave(0);
const frames = u32at(wave, 2), rate = u32at(wave, 6);
status = readStatus();
if (frames !== status.loops[0].frames || rate !== status.loops[0].rate)
  throw new Error(`waveform header disagrees with status: ${frames}/${rate}`);
if (!wave.subarray(10).some((v) => v !== 0)) throw new Error('waveform is silent');

// Crop through the Editor, then read it back in the hardware markers and in a
// fresh waveform.  Crop is destructive and uses the publication handshake.
const from = Math.min(1024, Math.floor(frames / 8)), to = frames - from;
send([0x26, 0, ...le32(from), ...le32(to)]);
let cropped = -1;
for (let i = 0; i < 600; i++) {
  pump(2);
  status = readStatus();
  cropped = status.loops[0].frames;
  if (cropped === to - from) break;
}
if (cropped !== to - from)
  throw new Error(`crop did not publish: ${cropped} (wanted ${to - from})`);
if (status.crop[0] !== 0 || status.crop[1] !== cropped)
  throw new Error(`hardware crop markers out of sync: ${JSON.stringify(status.crop)}`);

send([0x25, 0]);
const wave2 = waitWave(0);
if (u32at(wave2, 2) !== cropped)
  throw new Error(`second waveform still has ${u32at(wave2, 2)} frames`);

console.log(JSON.stringify({
  page: status.page,
  notes: [status.notes[0], status.notes[5], status.notes[9]],
  frames_before: frames,
  frames_after: cropped,
  crop: status.crop,
  waveform_bytes: WAVE_LEN,
}));
console.log('loop-editor-test: OK');

// DAW transport sync: PLAY starts a deck, BEAT/BAR handoffs beat finish-first,
// and each pad's BPM makes its rate follow the host tempo.
// Run from sdk/:  node ../test/sync-test.mjs build/beat-nick.wasm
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

const SR = 48000, BLOCK = 128;
const P_PAD = 1, P_LOOP_RATE = 3, P_SYNC = 61, P_PAD_BPM0 = 62;
const dv = () => new DataView(e.memory.buffer);
const le32 = (n) => [n & 255, (n >>> 8) & 255, (n >>> 16) & 255, (n >>> 24) & 255];

const send = (bytes) => {
  const inbox = new Uint8Array(e.memory.buffer, e.vibe_wasm_editor_inbox(), bytes.length);
  inbox.set(bytes);
  e.vibe_wasm_editor_data_in(bytes.length);
};
const setP = (id, value) =>
  e.vibe_wasm_event(10, id, 0, value, 0); // VIBE_EV_PARAM
const pad = (id, down = true) =>
  e.vibe_wasm_event(1, id, down ? 1 : 0, 0.9, 0); // VIBE_EV_PAD

// vibe_transport_info: has i32 @0, playing i32 @4, bpm f32 @8, sig @12/16,
// beat f64 @24, bar_start f64 @32, loop i32 @40, loop range f64 @48/56.
const clock = {
  has: 1, playing: 0, bpm: 120, sigNum: 4, sigDen: 4, beat: 0, loop: 0,
};
function writeTransport() {
  const p = e.vibe_wasm_transport(), d = dv();
  const bar = clock.sigNum * 4 / clock.sigDen;
  d.setInt32(p, clock.has, true);
  d.setInt32(p + 4, clock.playing, true);
  d.setFloat32(p + 8, clock.bpm, true);
  d.setInt32(p + 12, clock.sigNum, true);
  d.setInt32(p + 16, clock.sigDen, true);
  d.setFloat64(p + 24, clock.beat, true);
  d.setFloat64(p + 32, Math.floor(clock.beat / bar + 1e-9) * bar, true);
  d.setInt32(p + 40, clock.loop, true);
  d.setFloat64(p + 48, 0, true);
  d.setFloat64(p + 56, 0, true);
}
function audioStep() {
  writeTransport();
  e.vibe_wasm_audio(BLOCK, 0);
  if (clock.playing) clock.beat += BLOCK * clock.bpm / (60 * SR);
}
const pump = (n) => { for (let i = 0; i < n; i++) audioStep(); };

// Status is posted from the draw flow; drawing without audio keeps the beat
// still, so assertions never step the transport by accident.
function readStatus() {
  send([0x20]);
  for (let i = 0; i < 40; i++) {
    const out = e.vibe_wasm_editor_outbox();
    dv().setUint32(out, 0, true);
    writeTransport();
    e.vibe_wasm_draw();
    const len = dv().getUint32(out, true);
    const raw = Buffer.from(new Uint8Array(e.memory.buffer, out + 4, len));
    dv().setUint32(out, 0, true);
    if (raw[0] === 0x7b) {
      try { return JSON.parse(raw.toString()); } catch (_) { /* keep looking */ }
    }
  }
  throw new Error('firmware posted no status');
}
const isPlaying = (s, slot) => !!s.loops[slot].playing;
function check(ok, msg, s) {
  if (!ok) throw new Error(`${msg}: ${JSON.stringify(s && {
    sync: s.sync, queued: s.queued, rates: s.rates,
    playing: s.loops.map((l, i) => l.playing ? i + 1 : 0).filter(Boolean),
  })}`);
}
function reset() {
  // Lower the edge first, then stop all decks.  DAW stop deliberately leaves
  // loops alone; PANIC is the firmware's own all-stop.
  clock.playing = 0;
  audioStep();
  send([0x24]);
  pump(4);
  clock.beat = 0;
}

// 1. DAW PLAY starts the selected deck from frame zero.
reset();
setP(P_SYNC, 1);          // BEAT
setP(P_PAD, 2);           // pad 3 is the fallback
clock.playing = 1; clock.bpm = 120; clock.beat = 0;
audioStep();
let s = readStatus();
check(isPlaying(s, 2) && s.queued === 0, 'DAW PLAY did not start the selected pad', s);

// A held PLAY is not a retrigger.
setP(P_PAD, 5);
pump(4);
s = readStatus();
check(isPlaying(s, 2) && !isPlaying(s, 5), 'held PLAY retriggered another pad', s);

// 2. BAR handoff: the queued pad ignores an earlier loop end and starts on the
// next bar.  The loop has 5 blocks left; the bar is ~38 blocks away.
reset();
setP(P_SYNC, 2);          // BAR
setP(P_PAD_BPM0 + 0, 120);
setP(P_PAD, 0);
clock.playing = 1; clock.bpm = 120; clock.beat = 0;
audioStep();
pump(57);                 // 58 blocks played: 6 frames into the loop's last pass
pad(1);                   // queue pad 2
audioStep();
s = readStatus();
check(isPlaying(s, 0) && !isPlaying(s, 1) && s.queued === 2,
      'pad 2 did not queue for the bar', s);
clock.beat = 3.8;         // seek near the end of the bar, at the same loop phase
pump(5);
s = readStatus();
check(isPlaying(s, 0) && !isPlaying(s, 1) && s.queued === 2,
      'BAR handoff must ignore the early loop end', s);
pump(34);
s = readStatus();
check(!isPlaying(s, 0) && isPlaying(s, 1) && s.queued === 0,
      'pad 2 did not start on the bar', s);

// 3. BEAT handoff switches sooner than the loop end.
reset();
setP(P_SYNC, 1);          // BEAT
setP(P_PAD, 4);
clock.playing = 1; clock.bpm = 120; clock.beat = 0;
audioStep();
pump(40);
pad(5);                   // queue pad 6
audioStep();
clock.beat = 0.95;        // next quarter is ~10 blocks away
pump(8);
s = readStatus();
check(isPlaying(s, 4) && !isPlaying(s, 5) && s.queued === 6,
      'BEAT handoff switched too early', s);
pump(3);
s = readStatus();
check(!isPlaying(s, 4) && isPlaying(s, 5) && s.queued === 0,
      'pad 6 did not start on the beat', s);

// 4. Tempo following: effective rate = loop_rate * host BPM / pad BPM.
reset();
setP(P_SYNC, 1);
setP(P_PAD, 0);
setP(P_LOOP_RATE, 1);
setP(P_PAD_BPM0 + 0, 120);
clock.playing = 1; clock.bpm = 90; clock.beat = 0;
audioStep();
s = readStatus();
check(Math.abs(s.rates[0] - 0.75) < 0.011, `90/120 should be 0.75x, got ${s.rates[0]}`, s);
check(Math.abs(numStatus(s.transport.bpm) - 90) < 0.1, 'status lost the host BPM', s);

clock.bpm = 160;
s = readStatus();
check(Math.abs(s.rates[0] - 1.33) < 0.011, `160/120 should be 1.33x, got ${s.rates[0]}`, s);

setP(P_SYNC, 0);          // OFF: free-running rate, no grid
s = readStatus();
check(Math.abs(s.rates[0] - 1.0) < 0.011, `sync OFF should be 1.00x, got ${s.rates[0]}`, s);
check(s.sync === 'OFF', `sync status should say OFF, got ${s.sync}`, s);

// OFF also disables DAW START: PLAY alone must not launch a selected deck.
reset();
setP(P_SYNC, 0);
setP(P_PAD, 7);
clock.playing = 1; clock.bpm = 120; clock.beat = 0;
audioStep();
s = readStatus();
check(s.loops.every((l) => !l.playing), 'sync OFF let DAW PLAY start a deck', s);

function numStatus(v) { return Number(v); }

console.log(JSON.stringify({
  daw_start_pad: 3,
  bar_handoff: 'queued pad 2 after 5 blocks, on the bar',
  beat_handoff: 'queued pad 6 on the next quarter',
  rates: [0.75, 1.33, 1.0],
}));
console.log('sync-test: OK');

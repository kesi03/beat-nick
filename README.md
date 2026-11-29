# Beat Nick

A **loop-only** firmware for **VIBE FM**. Sixteen pads toggle sixteen loop decks;
there are no tuned voices, drum synths, Latin voices or fallback groove engines.
It opens playing with sixteen generated PCM loops, so it answers before any host
media or Editor page is available.

- **Pads 1–16** toggle loops 1–16. Pressing a new pad queues it: the playing
  loop finishes its current pass, then the new one starts from frame zero.
  Pressing the playing pad fades it out immediately and cancels the queue.
  Release is ignored; only one loop sounds at a time.
- **DAW sync** (`sync_mode`: `OFF`, `BEAT` or `BAR`) uses the host transport:
  PLAY starts the queued deck, else the playing deck, else the selected/last
  pad from frame zero. With `BEAT`/`BAR`, a queued pad switches on the next
  quarter/bar instead of at the loop end. While the DAW plays, each deck's
  `pad_<n>_bpm` makes its rate follow `host BPM / pad BPM`. Without a host
  clock, the old finish-first handoff and `loop_rate` apply.
- **Keys and MIDI notes** use each pad's assigned note (`pad_<n>_note`, default
  `0…15`). An assigned note always wins; unassigned notes keep the old
  `note % 16` wrapping. `VIBE_NOTES` is enabled, so keys, MIDI and the DAW all
  arrive as notes. A controller profile's pads arrive as `VIBE_EV_PAD`; during
  LEARN they are treated as notes 36–51, matching the MPK Mini Play.
- **Media loops** are read from the host: `.wav`, `.mp3`, `.flac`, `.aif`,
  `.aiff`, `.rex`, `.rex2`, `.rx2` and `.zip`. ZIPs may contain a manifest;
  filenames are also matched against manifest entries, with archive order as a
  fallback.
- **Mixer** is sixteen `mix_<n>_level` / `mix_<n>_pan` strips plus `mix_select`.
  Mute, solo and arm were deliberately removed: one loop plays at a time.
- **Display** keeps the six-page layout: **SOUND · ENV · LOOP · SYNC · FX · MIX**.
  The LOOP page draws the selected pad's waveform with draggable-style crop
  markers: knobs 1/2 set crop IN/OUT in frames, knob 3 sets that pad's MIDI
  note, knob 4 selects the pad. F3 arms note learn, F4 applies the crop. The
  SYNC page has sync mode, the selected pad's native BPM, loop rate and pad
  select; the header shows DAW tempo when a host is playing. On the other pages
  F3 plays and F4 panics. HOME shows what every control does; F1/F2 turn pages,
  F5 helps, F6 saves. Everything is reachable with DATA + ENTER.

## Play it

No setup is needed. Press a pad, a key or send a MIDI note to toggle it. Press
the same pad again to fade it out; press another pad to queue it. The current
loop plays to its end first, then the queued pad starts from frame zero. Press
the queued pad again to cancel, or the playing pad to stop and cancel. Only one
loop sounds at a time. `SHIFT` + pad is not required for anything; every function is on the
display and reachable with DATA + ENTER (FOCUS). On hardware, K3 opens the LOOP
page: after F3, press a pad, key or MIDI note to learn it, move the IN/OUT
markers with knobs 1/2 and press F4 to crop. F6 (or the host's SAVE) keeps the
result.

K4 opens the SYNC page. Set mode to `BEAT` or `BAR`, enter the pad's recorded
BPM with knob 2, and start the DAW: PLAY starts a deck immediately and queued
pads wait for the next beat or bar. Set the pad BPM to the tempo the audio was
recorded at; `120` is the default, so a 90 BPM host plays that deck at 0.75x.
`OFF` restores finish-first handoff and free-running playback. DAW STOP does
not stop the loops; use STOP/PANIC on Beat Nick for that.

The firmware scans host media in the background and fills empty decks. It can
read the user's loop folder, for example `C:\Users\keste\Documents\sounds`, when
the host offers that folder as a media source. A scripted run with that folder
is in `script-sounds.json`.

## Loop formats

| Format | Reader |
| --- | --- |
| WAV | hand-written PCM reader (8/16/24/32-bit, LE/BE, float) |
| AIFF | hand-written PCM reader |
| MP3 | vendored `minimp3.h` |
| FLAC | vendored `dr_flac.h` shim |
| REX / RX2 / REX2 | hand-written `DWOP` reader; `SLCE` is parsed and ignored |
| ZIP | vendored miniz `tinfl`, extracted incrementally |

REX2 stereo is decoded as `L = S[0] >> 1`, `R = L + delta` (matching the
original REX2 recipe); 24-bit samples are scaled by `1/8388608`. Decoded audio
is stored as `int16_t` in sixteen decks of 400000 frames. Loops up to 16 MB and
ZIPs up to 4 MB are accepted. Publication uses an audio/control ACK handshake,
so the audio flow never sees a half-written buffer.

`VIBE_PARALLEL_AUDIO` is mandatory. The audio flow only reads atomic metadata
and PCM; decoding, media I/O, drawing and storage all stay in the control flow.
There is no heap and no libc in the firmware; the WASM stays under the 64 MB
cap.

## Editor page

`firmware/beat-nick/editor/index.html` is an optional extra. The firmware is
fully playable without it. The page adds:

- sixteen pad buttons that send one toggle per press; playing state comes from status;
- per-pad file loading and drag-and-drop, plus a ZIP loader and host-path loader;
- a waveform loop editor with draggable IN / OUT markers, TRIM SILENCE and
  APPLY CROP, backed by a compact 128-bucket waveform from the firmware; its
  markers stay in sync with the hardware LOOP page in both directions;
- per-pad MIDI note fields, an MPK Mini Play preset (bank A 36–43, bank B 44–51)
  and a LEARN NOTE button: press it, play a pad, key or MIDI note, then SAVE; an
  Editor pad click learns its note 36 + pad too. The same learn is on the
  hardware's LOOP page (F3);
- per-pad recorded BPM fields, a DAW sync selector (`OFF`/`BEAT`/`BAR`), loop
  rate, and a live transport readout with the host BPM/beat and effective rate;
- clear / panic / save / rescan controls;
- valid JSON status: `page`, `pad`, `learn`, `queued` (1-based pad waiting for
  the loop end or the host grid, `0` = none), `loader`, `loops[16]` (`name`,
  `valid`, `frames`, `rate`, `playing`), `levels`, `pans`, `crop[2]`, `notes`,
  `bpms[16]`, `rates[16]`, `sync`, `transport` (`has`, `playing`, `bpm`, `beat`),
  `meter[2]`;
- sixteen mixer strips bound to `mix_<n>_level` and `mix_<n>_pan`.

Uploads use `[0x10, pad, nameLen, size:u32le, name…]`, then `[0x11,
offset:u32le, chunk…]` messages of 1024 bytes, then `[0x12]`. The bridge limit
is 4096 bytes per message. Toggle messages are `[0x50, pad, down, velocity]`;
only `down` acts, and the old three-byte form is still accepted. The loop editor
uses `[0x25, pad]` for a waveform, `[0x26, pad, start:u32le, end:u32le]` to crop,
and `[0x27, pad]` (or `255` to cancel) for note learn. A waveform reply is
`[0x57, pad, frames:u32le, rate:u32le, 128 × (Lmin,Lmax,Rmin,Rmax):int8]`.
Sync, pad BPM and loop rate are ordinary parameters (`sync_mode`,
`pad_<n>_bpm`, `loop_rate`) and can be automated or set with `[0x30,
id, value:q1000]`; SAVE keeps them.

## Build and test

From the project root on Windows:

```powershell
powershell -ExecutionPolicy Bypass -File scripts/build.ps1
powershell -ExecutionPolicy Bypass -File scripts/build.ps1 -Check
powershell -ExecutionPolicy Bypass -File scripts/build.ps1 -Check -WasmTest
```

From `sdk/` on any platform:

```sh
sh tools/build.sh ../firmware/beat-nick
node tools/vibe-check.mjs build/beat-nick.wasm
node tools/wasmtest.mjs build/beat-nick.wasm ../script.json out/ 48000
node tools/wasmtest.mjs build/beat-nick.wasm ../script.json out/ 44100
node ../test/editor-test.mjs build/beat-nick.wasm ../media/fixture-legacy.rex
node ../test/loop-editor-test.mjs build/beat-nick.wasm
node ../test/editor-marker-test.mjs
node ../test/handoff-test.mjs build/beat-nick.wasm
node ../test/sync-test.mjs build/beat-nick.wasm
```

`vibe-check` must pass. `script.json` exercises pads, notes wrapping, pages,
mixer and factory sound. `handoff-test.mjs` checks finish-first takeover with
no host clock; `sync-test.mjs` writes `vibe_wasm_transport()` directly and
checks DAW START, BEAT/BAR handoff and tempo following. `script-sounds.json`
points `../../sounds` at the user's `.wav` / `.rx2` loop folder. Regenerate the
small demo media and the static factory PCM with `python tools/make_media.py`.

## Layout

```
firmware/beat-nick/   C sources, firmware.json, icon.png, editor/
  main.c              pads, notes, pages, DAW sync, mixer, media scan, editor bridge
  loops.c             sixteen decks, decoders, ZIP, grid handoff, publication
  factory.c           generated static PCM for the sixteen factory loops
  fx.c                master space / echo / drive after the mixer
  vendor/             minimp3, dr_flac, miniz/tinfl
  freestanding/       assert.h shim
tools/                icon and demo-media generators
media/                generated WAV/FLAC/AIFF/REX/ZIP fixtures
test/                 Editor protocol, loop-editor and marker tests
scripts/build.ps1     Windows build / check / wasmtest helper
```

## Licence

Firmware: Apache-2.0. Vendored decoders keep their own licences (`minimp3.h` is
CC0). “Vibe FM” is a trademark; this firmware is built with the VIBE FM SDK.

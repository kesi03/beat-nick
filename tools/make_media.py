#!/usr/bin/env python3
"""Generate Beat Nick's demo media and its baked-in factory loop PCM.

The firmware plays the factory loops at once; host media and ZIP archives only
replace them.  This script writes:

  media/01..16-*.wav       sixteen stereo loops
  media/01-*.flac, .aif    extra decoder fixtures (ffmpeg, when available)
  media/fixture-legacy.rex legacy REX container with 16-bit big-endian PCM
  media/loops.zip          a ZIP with a manifest mapping files to pads 1..16
  firmware/beat-nick/factory.c  static PCM for the sixteen factory loops

SPDX-License-Identifier: Apache-2.0
"""
from array import array
from pathlib import Path
import json
import math
import struct
import subprocess
import wave
import zipfile

ROOT = Path(__file__).resolve().parents[1]
MEDIA = ROOT / "media"
FIRMWARE = ROOT / "firmware" / "beat-nick"
SR = 44100
BPM = 112.0
BEAT = 60.0 / BPM
BARS = 2
WAV_FRAMES = int(BARS * 4 * BEAT * SR)
FACTORY_FRAMES = 8192

NAMES = [
    "house", "break", "latin", "hats", "clave", "bass", "stab", "rim",
    "shaker", "conga", "bongo", "timbale", "blip", "chop", "sweep", "perc",
]


def clamp(v):
    v = int(v * 32767 + 0.5 if v >= 0 else v * 32767 - 0.5)
    return -32768 if v < -32768 else (32767 if v > 32767 else v)


def kick(t):
    if t < 0 or t > 0.38:
        return 0.0
    f = 58.0 + 120.0 * math.exp(-t * 34.0)
    env = math.exp(-t * 10.0)
    return math.sin(2.0 * math.pi * f * t) * env * 0.92


def snare(t, bright=1.0):
    if t < 0 or t > 0.24:
        return 0.0
    env = math.exp(-t * (21.0 / bright))
    return (math.sin(2.0 * math.pi * 178.0 * t) * 0.55 +
            math.sin(2.0 * math.pi * 334.0 * t) * 0.25) * env


def hat(t, decay=62.0):
    if t < 0 or t > 0.16:
        return 0.0
    # deterministic noise: a small integer LCG, no global random state
    n = ((int(t * SR) * 1103515245 + 12345) & 0x7fffffff) / 0x7fffffff
    return (n * 2.0 - 1.0) * math.exp(-t * decay) * 0.42


def tom(t, hz):
    if t < 0 or t > 0.30:
        return 0.0
    return math.sin(2.0 * math.pi * hz * t) * math.exp(-t * 13.0) * 0.65


def tone(t, hz, decay):
    if t < 0 or t > 0.60:
        return 0.0
    env = min(1.0, t * 180.0) * math.exp(-t * decay)
    return (math.sin(2.0 * math.pi * hz * t) +
            0.24 * math.sin(2.0 * math.pi * hz * 2.0 * t)) * env * 0.42


def add(buf, start, value, pan=0.0):
    if start < 0 or start >= len(buf[0]):
        return
    l = value * math.sqrt(0.5 * (1.0 - pan))
    r = value * math.sqrt(0.5 * (1.0 + pan))
    buf[0][start] += l
    buf[1][start] += r


def render(slot, frames):
    buf = [[0.0] * frames, [0.0] * frames]
    step = BEAT / 4.0
    variant = slot % 16

    def at(beats, fn, pan=0.0):
        start = int(beats * BEAT * SR)
        end = min(frames, start + int(0.8 * SR))
        for i in range(start, end):
            add(buf, i, fn((i - start) / float(SR)), pan)

    # A small, deliberately different groove for every pad.
    for bar in range(BARS):
        b = bar * 4.0
        if variant in (0, 6, 9, 13):
            for k in (0.0, 1.0, 2.0, 3.0):
                at(b + k, lambda t: kick(t))
            at(b + 1.0, lambda t: snare(t))
            at(b + 3.0, lambda t: snare(t))
        elif variant in (1, 7, 11, 15):
            at(b + 0.0, lambda t: kick(t))
            at(b + 1.5, lambda t: kick(t))
            at(b + 2.0, lambda t: snare(t, 1.25))
            at(b + 3.5, lambda t: snare(t, 0.9))
        elif variant in (2, 8, 10):
            at(b + 0.0, lambda t: tom(t, 168.0))
            at(b + 0.75, lambda t: tom(t, 224.0))
            at(b + 1.5, lambda t: tom(t, 196.0))
            at(b + 2.5, lambda t: tom(t, 252.0))
            at(b + 3.25, lambda t: tom(t, 210.0))
        else:
            at(b + 0.0, lambda t: kick(t))
            at(b + 2.0, lambda t: snare(t))

        for sixteenth in range(16):
            pos = b + sixteenth * 0.25
            if sixteenth % 2 == 0 or variant in (3, 8, 12, 14):
                at(pos, lambda t: hat(t, 72.0 if sixteenth % 4 else 44.0),
                   0.18 if sixteenth % 4 else -0.12)

        bass = [55.0, 65.41, 73.42, 61.74][(variant + bar) % 4]
        for eighth in range(8):
            pos = b + eighth * 0.5
            if eighth in (0, 3, 4, 6):
                at(pos, lambda t, hz=bass: tone(t, hz, 5.5), -0.08)

        if variant in (5, 6, 12, 13):
            for pos in (b + 0.5, b + 2.5):
                at(pos, lambda t: tone(t, 220.0 * (1.0 + variant * 0.017), 7.0), 0.22)

    # Seamless-ish edges: short fades keep the loop restart click free.
    fade = min(256, frames // 8)
    out = [[0] * frames, [0] * frames]
    for i in range(frames):
        env = 1.0
        if i < fade:
            env = i / float(fade)
        elif i >= frames - fade:
            env = (frames - 1 - i) / float(fade)
        out[0][i] = clamp(buf[0][i] * env)
        out[1][i] = clamp(buf[1][i] * env)
    return out


def write_wav(path, pcm, frames):
    with wave.open(str(path), "wb") as w:
        w.setnchannels(2)
        w.setsampwidth(2)
        w.setframerate(SR)
        data = array("h", [0] * (frames * 2))
        for i in range(frames):
            data[2 * i] = pcm[0][i]
            data[2 * i + 1] = pcm[1][i]
        w.writeframes(data.tobytes())


def be32(n):
    return struct.pack(">I", n & 0xffffffff)


def write_legacy_rex(path, pcm, frames):
    sinf = bytes([2, 3]) + be32(SR) + be32(frames) + be32(0)
    pcm_be = array("h", [0] * (frames * 2))
    for i in range(frames):
        pcm_be[2 * i] = struct.unpack(">h", struct.pack("<h", pcm[0][i]))[0]
        pcm_be[2 * i + 1] = struct.unpack(">h", struct.pack("<h", pcm[1][i]))[0]
    chunks = (b"SINF" + be32(len(sinf)) + sinf +
              b"SDAT" + be32(pcm_be.itemsize * len(pcm_be)) + pcm_be.tobytes())
    body = b"REX " + chunks
    path.write_bytes(b"CAT " + be32(len(body)) + body)


def run_ffmpeg(args):
    try:
        subprocess.run(args, check=True, stdout=subprocess.DEVNULL,
                       stderr=subprocess.DEVNULL)
        return True
    except (OSError, subprocess.CalledProcessError):
        return False


def write_factory(path, loops):
    lines = [
        "/* Generated by tools/make_media.py -- static PCM for Beat Nick's factory loops.",
        " * No synthesis engine is involved: these are the loops copied into the deck buffers",
        " * during vibe_on_init(), so every pad answers before any host media is loaded.",
        " * SPDX-License-Identifier: Apache-2.0 */",
        "#ifndef BN_FACTORY_C",
        "#define BN_FACTORY_C",
        "#include \"factory.h\"",
        "",
    ]
    for slot, pcm in enumerate(loops):
        for ch, name in (("l", "L"), ("r", "R")):
            vals = pcm[0] if ch == "l" else pcm[1]
            lines.append("static const int16_t bn_factory_%s%d[%d] = {" % (ch, slot, FACTORY_FRAMES))
            for start in range(0, FACTORY_FRAMES, 16):
                lines.append("  " + ",".join(str(v) for v in vals[start:start + 16]) + ",")
            lines.append("};")
        lines.append("")
    lines.append("const int16_t *bn_factory_l(int slot) {")
    lines.append("  static const int16_t *const t[] = {" +
                 ", ".join("bn_factory_l%d" % i for i in range(16)) + "};")
    lines.append("  return slot >= 0 && slot < 16 ? t[slot] : t[0];")
    lines.append("}")
    lines.append("const int16_t *bn_factory_r(int slot) {")
    lines.append("  static const int16_t *const t[] = {" +
                 ", ".join("bn_factory_r%d" % i for i in range(16)) + "};")
    lines.append("  return slot >= 0 && slot < 16 ? t[slot] : t[0];")
    lines.append("}")
    lines.append("int bn_factory_frames(void) { return %d; }" % FACTORY_FRAMES)
    lines.append("#endif")
    path.write_text("\n".join(lines) + "\n", encoding="ascii")


def main():
    MEDIA.mkdir(parents=True, exist_ok=True)
    FIRMWARE.mkdir(parents=True, exist_ok=True)
    factory = []
    wav_paths = []
    for slot, name in enumerate(NAMES):
        pcm = render(slot, WAV_FRAMES)
        factory.append(render(slot, FACTORY_FRAMES))
        path = MEDIA / ("%02d-%s-112.wav" % (slot + 1, name))
        write_wav(path, pcm, WAV_FRAMES)
        wav_paths.append(path)
        if slot == 0:
            write_legacy_rex(MEDIA / "fixture-legacy.rex", pcm, FACTORY_FRAMES * 2)

    # Extra formats prove the firmware's decoders, not just its WAV path.
    if run_ffmpeg(["ffmpeg", "-y", "-loglevel", "error", "-i", str(wav_paths[0]),
                   "-c:a", "flac", str(MEDIA / "fixture-house.flac")]):
        pass
    if run_ffmpeg(["ffmpeg", "-y", "-loglevel", "error", "-i", str(wav_paths[1]),
                   "-c:a", "pcm_s16be", str(MEDIA / "fixture-break.aif")]):
        pass

    manifest = {"loops": [
        {"pad": i + 1, "file": p.name} for i, p in enumerate(wav_paths)
    ]}
    with zipfile.ZipFile(MEDIA / "loops.zip", "w", zipfile.ZIP_DEFLATED) as z:
        z.writestr("manifest.json", json.dumps(manifest, indent=2))
        for p in wav_paths:
            z.write(p, p.name)

    write_factory(FIRMWARE / "factory.c", factory)
    print("wrote %d WAV loops, fixtures, loops.zip and factory.c" % len(wav_paths))


if __name__ == "__main__":
    main()

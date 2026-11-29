/* BEAT-NICK -- 16 loop decks: load, decode and play loops.  No synthesised
 * fallback: an empty deck is silence.
 *
 * Sources: WAV (PCM / float, LE and BE), AIFF/AIF, MP3, FLAC, legacy REX and
 * modern REX2/DWOP, either directly or inside a ZIP archive with a manifest.
 * All decoding happens in small steps in the control flow.  The audio flow only
 * reads published, immutable int16 sample buffers behind one published flag.
 *
 * SPDX-License-Identifier: Apache-2.0 (this file); vendored decoders keep
 * their own licences (minimp3 CC0, dr_flac public domain, miniz Unlicense).
 */
#include <string.h>
#include "vibe.h"
#include "vibe_dsp.h"
#include "vibe_gfx.h"
#include "loops.h"
#include "zipdec.h"
#include "flacdec.h"
#include "factory.h"

#define MINIMP3_IMPLEMENTATION
#define MINIMP3_NO_SIMD
#define MINIMP3_ONLY_MP3
#define MINIMP3_FLOAT_OUTPUT
#include "vendor/minimp3.h"

#define BN_DECODE_CHUNK 2048
#define BN_ZIP_ENTRIES  64
#define BN_NAME_MAX     128

enum { LM_VALID = 0, LM_FRAMES, LM_RATE, LM_RELOAD, LM_ACK, LM_N };
enum { DK_NONE = 0, DK_RAW, DK_MP3, DK_FLAC, DK_REX2 };
/* raw sample formats */
enum {
  RF_U8 = 0, RF_S16LE, RF_S24LE, RF_S32LE, RF_F32LE,
  RF_S16BE, RF_S24BE, RF_S32BE
};

/* ---- static memory ------------------------------------------------------------ */
static int16_t loop_mem[BN_MAX_LOOPS][2][BN_LOOP_FRAMES];
static volatile int32_t meta[BN_MAX_LOOPS][LM_N];
static char loop_names[BN_MAX_LOOPS][40];

static uint8_t upload[BN_UPLOAD_MAX];
static uint8_t zip_item[BN_ZIP_MAX];
static float scratch[2][BN_LOOP_FRAMES];

static float mp3pcm[MINIMP3_MAX_SAMPLES_PER_FRAME];
static int32_t flacpcm[4096 * 2];

static float g_sr = 48000.0f;
static int cstr_len(const char *s);

/* audio-flow playback state; only the audio flow writes these */
static volatile int32_t playing[BN_MAX_LOOPS];
static volatile int32_t releasing[BN_MAX_LOOPS];
static volatile int32_t queued_slot;    /* audio writes, control flow reads */
static int finishing = -1;              /* audio flow only: deck playing to its end */
static float phase[BN_MAX_LOOPS];
static float gate[BN_MAX_LOOPS];

static int aget(const volatile int32_t *p) { return __atomic_load_n(p, __ATOMIC_ACQUIRE); }
static void aset(volatile int32_t *p, int v) { __atomic_store_n(p, v, __ATOMIC_RELEASE); }


/* ---- publication handshake ---------------------------------------------------- */
typedef struct {
  int active, slot, frames, rate;
  char name[40];
} bn_pending;
static bn_pending pending;

/* Editor waveform scan.  Control flow only; at most one bucket per draw. */
typedef struct {
  int active, ready, slot, bucket, frames, rate;
  int8_t data[BN_WAVE_BUCKETS * 4];
} bn_wave_state;
static bn_wave_state wave;

static void copy_name(char *dst, const char *src, int max)
{
  int i = 0;
  if (!dst || max < 1) return;
  if (!src) { dst[0] = 0; return; }
  while (src[i] && i < max - 1) { dst[i] = src[i]; i++; }
  dst[i] = 0;
}

static void stage_publish(int slot, int frames, int rate, const char *name)
{
  if (slot < 0 || slot >= BN_MAX_LOOPS || frames < 1) return;
  wave.active = 0;
  wave.ready = 0;
  pending.active = 1;
  pending.slot = slot;
  pending.frames = frames > BN_LOOP_FRAMES ? BN_LOOP_FRAMES : frames;
  pending.rate = rate > 1000 ? rate : (int)g_sr;
  copy_name(pending.name, name ? name : "LOOP", (int)sizeof pending.name);
  aset(&meta[slot][LM_RELOAD], 1);
  aset(&meta[slot][LM_ACK], 0);
}

void bn_wave_cancel(void)
{
  wave.active = 0;
  wave.ready = 0;
}

int bn_wave_begin(int slot)
{
  if (slot < 0 || slot >= BN_MAX_LOOPS) return -1;
  if (!aget(&meta[slot][LM_VALID]) || aget(&meta[slot][LM_RELOAD])) return -1;
  if (pending.active) return -1;
  wave.active = 1;
  wave.ready = 0;
  wave.slot = slot;
  wave.bucket = 0;
  wave.frames = aget(&meta[slot][LM_FRAMES]);
  wave.rate = aget(&meta[slot][LM_RATE]);
  memset(wave.data, 0, (size_t)sizeof wave.data);
  return wave.frames > 0 ? 0 : -1;
}

int bn_wave_step(void)
{
  int lo[2], hi[2], b, start, end, f, ch, q;
  const int16_t *p;
  if (!wave.active) return 0;
  if (pending.active || aget(&meta[wave.slot][LM_RELOAD]) ||
      !aget(&meta[wave.slot][LM_VALID])) {
    wave.active = 0;
    wave.ready = 0;
    return -1;
  }
  if (wave.bucket >= BN_WAVE_BUCKETS) {
    wave.active = 0;
    wave.ready = 1;
    return 1;
  }
  b = wave.bucket;
  start = b * wave.frames / BN_WAVE_BUCKETS;
  end = (b + 1) * wave.frames / BN_WAVE_BUCKETS;
  if (end <= start) end = start + 1;
  if (end > wave.frames) end = wave.frames;
  lo[0] = lo[1] = 127;
  hi[0] = hi[1] = -128;
  for (f = start; f < end; f++) {
    for (ch = 0; ch < 2; ch++) {
      p = &loop_mem[wave.slot][ch][f];
      q = (int)(*p >> 8);
      if (q < -128) q = -128;
      if (q > 127) q = 127;
      if (q < lo[ch]) lo[ch] = q;
      if (q > hi[ch]) hi[ch] = q;
    }
  }
  wave.data[b * 4 + 0] = (int8_t)lo[0];
  wave.data[b * 4 + 1] = (int8_t)hi[0];
  wave.data[b * 4 + 2] = (int8_t)lo[1];
  wave.data[b * 4 + 3] = (int8_t)hi[1];
  wave.bucket++;
  if (wave.bucket >= BN_WAVE_BUCKETS) {
    wave.active = 0;
    wave.ready = 1;
    return 1;
  }
  return 0;
}

const int8_t *bn_wave_data(void) { return wave.data; }
int bn_wave_slot(void) { return wave.slot; }
int bn_wave_frames(void) { return wave.frames; }
int bn_wave_rate(void) { return wave.rate; }

int bn_loop_crop(int slot, int start, int end)
{
  int frames, rate, i, n;
  if (slot < 0 || slot >= BN_MAX_LOOPS) return -1;
  if (!aget(&meta[slot][LM_VALID]) || aget(&meta[slot][LM_RELOAD])) return -1;
  if (pending.active) return -1;
  frames = aget(&meta[slot][LM_FRAMES]);
  rate = aget(&meta[slot][LM_RATE]);
  if (start < 0 || end <= start || start >= frames || end > frames) return -1;
  n = end - start;
  if (n < 256) return -1;
  for (i = 0; i < n; i++) {
    scratch[0][i] = (float)loop_mem[slot][0][start + i] / 32767.0f;
    scratch[1][i] = (float)loop_mem[slot][1][start + i] / 32767.0f;
  }
  stage_publish(slot, n, rate, loop_names[slot]);
  return n;
}

int bn_loops_publish_step(void)
{
  int slot, i;
  if (!pending.active) return 1;
  slot = pending.slot;
  if (!aget(&meta[slot][LM_ACK])) return 0; /* audio has not let go yet */

  /* The audio flow skips this slot while LM_RELOAD is set. */
  aset(&meta[slot][LM_VALID], 0);
  for (i = 0; i < pending.frames; i++) {
    int v = (int)(scratch[0][i] * 32767.0f);
    loop_mem[slot][0][i] = (int16_t)(v < -32768 ? -32768 : (v > 32767 ? 32767 : v));
    v = (int)(scratch[1][i] * 32767.0f);
    loop_mem[slot][1][i] = (int16_t)(v < -32768 ? -32768 : (v > 32767 ? 32767 : v));
  }
  aset(&meta[slot][LM_FRAMES], pending.frames);
  aset(&meta[slot][LM_RATE], pending.rate);
  copy_name(loop_names[slot], pending.name, (int)sizeof loop_names[0]);
  VIBE_RELEASE();
  aset(&meta[slot][LM_VALID], 1);
  aset(&meta[slot][LM_RELOAD], 0);
  aset(&meta[slot][LM_ACK], 0);
  pending.active = 0;
  return 1;
}

/* ---- init / control queries --------------------------------------------------- */
void bn_loops_init(float sr)
{
  int i, j;
  g_sr = sr > 1000.0f ? sr : 48000.0f;
  for (i = 0; i < BN_MAX_LOOPS; i++) {
    for (j = 0; j < LM_N; j++) aset(&meta[i][j], 0);
    aset(&meta[i][LM_RATE], (int32_t)g_sr);
    loop_names[i][0] = 0;
    aset(&playing[i], 0);
    aset(&releasing[i], 0);
    phase[i] = 0.0f;
    gate[i] = 1.0f;
  }
  finishing = -1;
  aset(&queued_slot, -1);
  pending.active = 0;
  bn_wave_cancel();
}

void bn_loops_reset(void)
{
  int i;
  for (i = 0; i < BN_MAX_LOOPS; i++) {
    aset(&playing[i], 0);
    aset(&releasing[i], 0);
    phase[i] = 0.0f;
    gate[i] = 1.0f;
  }
  finishing = -1;
  aset(&queued_slot, -1);
}

uint8_t *bn_upload_buffer(void) { return upload; }
int bn_upload_capacity(void) { return BN_UPLOAD_MAX; }

void bn_loop_clear(int slot)
{
  if (slot < 0 || slot >= BN_MAX_LOOPS) return;
  bn_wave_cancel();
  aset(&meta[slot][LM_VALID], 0);
  loop_names[slot][0] = 0;
}

void bn_loop_clear_all(void)
{
  int i;
  for (i = 0; i < BN_MAX_LOOPS; i++) bn_loop_clear(i);
}

void bn_loop_set_factory(int slot)
{
  const int16_t *l, *r;
  int n, i;
  char name[24];
  if (slot < 0 || slot >= BN_MAX_LOOPS) return;
  l = bn_factory_l(slot);
  r = bn_factory_r(slot);
  n = bn_factory_frames();
  if (!l || !r || n < 16) return;
  if (n > BN_LOOP_FRAMES) n = BN_LOOP_FRAMES;
  for (i = 0; i < n; i++) {
    loop_mem[slot][0][i] = l[i];
    loop_mem[slot][1][i] = r[i];
  }
  {
    char num[16];
    int k, j;
    copy_name(name, "FACTORY ", (int)sizeof name);
    vg_itoa(slot + 1, num);
    k = cstr_len(name);
    for (j = 0; num[j] && k < (int)sizeof name - 1; j++) name[k++] = num[j];
    name[k] = 0;
  }
  aset(&meta[slot][LM_FRAMES], n);
  aset(&meta[slot][LM_RATE], (int32_t)g_sr);
  copy_name(loop_names[slot], name, (int)sizeof loop_names[0]);
  VIBE_RELEASE();
  aset(&meta[slot][LM_VALID], 1);
  aset(&meta[slot][LM_RELOAD], 0);
  aset(&meta[slot][LM_ACK], 0);
}

int bn_loop_valid(int slot)
{
  if (slot < 0 || slot >= BN_MAX_LOOPS) return 0;
  return aget(&meta[slot][LM_VALID]) != 0;
}

int bn_loop_frames(int slot)
{
  if (slot < 0 || slot >= BN_MAX_LOOPS) return 0;
  return aget(&meta[slot][LM_FRAMES]);
}

int bn_loop_rate(int slot)
{
  if (slot < 0 || slot >= BN_MAX_LOOPS) return 0;
  return aget(&meta[slot][LM_RATE]);
}

const char *bn_loop_name(int slot)
{
  if (slot < 0 || slot >= BN_MAX_LOOPS) return "---";
  return loop_names[slot][0] ? loop_names[slot] : "EMPTY";
}

/* ---- toggle playback (audio flow) ---------------------------------------------- */
static void clear_handoff(void)
{
  finishing = -1;
  aset(&queued_slot, -1);
}

void bn_loop_fire(int slot)
{
  int i;
  if (slot < 0 || slot >= BN_MAX_LOOPS) return;
  clear_handoff();
  for (i = 0; i < BN_MAX_LOOPS; i++) {
    if (i != slot) {
      aset(&playing[i], 0);
      aset(&releasing[i], 0);
    }
  }
  phase[slot] = 0.0f;
  gate[slot] = 1.0f;
  aset(&releasing[slot], 0);
  aset(&playing[slot], 1);
}

void bn_loop_release(int slot)
{
  if (slot < 0 || slot >= BN_MAX_LOOPS) return;
  if (slot == finishing || slot == aget(&queued_slot)) clear_handoff();
  if (aget(&playing[slot])) aset(&releasing[slot], 1);
}

/* One deck at a time.  Pressing the playing deck fades it out now and drops a
 * queued deck.  Pressing any other deck queues it: the current loop runs to
 * its end (the existing edge fade makes the boundary clean), then the queued
 * deck starts from frame zero.  Another pad call replaces the queued deck;
 * pressing the queued pad again cancels the queue. */
void bn_loop_toggle(int slot)
{
  int i, cur = -1;
  if (slot < 0 || slot >= BN_MAX_LOOPS) return;
  if (aget(&playing[slot]) && !aget(&releasing[slot])) {
    clear_handoff();
    aset(&releasing[slot], 1);
    return;
  }
  if (!aget(&playing[slot])) {
    if (slot == aget(&queued_slot)) { clear_handoff(); return; }
    for (i = 0; i < BN_MAX_LOOPS; i++) {
      if (aget(&playing[i]) && !aget(&releasing[i])) { cur = i; break; }
    }
    if (cur >= 0 && cur != slot) {
      finishing = cur;
      aset(&queued_slot, slot);
      aset(&releasing[cur], 0);
      gate[cur] = 1.0f;
      return;
    }
  }
  bn_loop_fire(slot);
}

void bn_loop_stop_all(void)
{
  int i;
  clear_handoff();
  for (i = 0; i < BN_MAX_LOOPS; i++) {
    aset(&playing[i], 0);
    aset(&releasing[i], 0);
    gate[i] = 1.0f;
  }
}

/* The host's PLAY: line up with the transport.  A queued pad wins, otherwise
 * the deck that was already playing restarts, otherwise the selected/last pad. */
void bn_loop_transport_start(int fallback_slot)
{
  int slot = aget(&queued_slot), i;
  if (slot < 0 || slot >= BN_MAX_LOOPS) {
    slot = -1;
    for (i = 0; i < BN_MAX_LOOPS; i++) {
      if (aget(&playing[i])) { slot = i; break; }
    }
  }
  if (slot < 0 || slot >= BN_MAX_LOOPS) slot = fallback_slot;
  bn_loop_fire(slot);
}

int bn_loop_playing(int slot)
{
  if (slot < 0 || slot >= BN_MAX_LOOPS) return 0;
  return aget(&playing[slot]) != 0;
}

int bn_loop_queued(void)
{
  return aget(&queued_slot);
}

static float loop_step(int r, float rate)
{
  float step;
  if (r < 8000) r = (int)g_sr;
  step = ((float)r / g_sr) * rate;
  if (step < 0.05f) step = 0.05f;
  if (step > 8.0f) step = 8.0f;
  return step;
}

/* Render [first, last) of one deck into the buses.  The handoff uses this
 * twice in one block: the finishing deck up to the boundary, then the queued
 * deck from the boundary with its phase restarted at zero. */
static void render_deck(float buses[BN_MAX_LOOPS][VIBE_MAX_BLOCK][2],
                        int s, int first, int last,
                        float gain, float rate, float fade_n, float release_inc)
{
  int frames, r, i;
  float step;

  frames = aget(&meta[s][LM_FRAMES]);
  r = aget(&meta[s][LM_RATE]);
  VIBE_ACQUIRE();
  if (frames < 16) { aset(&playing[s], 0); return; }
  step = loop_step(r, rate);

  for (i = first; i < last; i++) {
    int a, b;
    float fa, fb, l, rr, edge, g;
    a = (int)phase[s];
    if (a < 0) a = 0;
    if (a >= frames) a -= frames * (a / frames);
    b = a + 1;
    if (b >= frames) b = 0;
    fa = phase[s] - (float)a;
    fb = 1.0f - fa;

    l = (float)loop_mem[s][0][a] * fb + (float)loop_mem[s][0][b] * fa;
    rr = (float)loop_mem[s][1][a] * fb + (float)loop_mem[s][1][b] * fa;
    l *= 1.0f / 32768.0f;
    rr *= 1.0f / 32768.0f;

    edge = (float)(frames - a);
    if (phase[s] < fade_n) edge = phase[s];
    if (edge > fade_n) edge = fade_n;
    edge /= fade_n;

    if (aget(&releasing[s])) {
      gate[s] -= release_inc;
      if (gate[s] <= 0.0f) {
        gate[s] = 0.0f;
        aset(&playing[s], 0);
        aset(&releasing[s], 0);
      }
    }
    g = gain * edge * gate[s];
    buses[s][i][0] = l * g;
    buses[s][i][1] = rr * g;

    phase[s] += step;
    while (phase[s] >= (float)frames) phase[s] -= (float)frames;
    if (!aget(&playing[s])) break;
  }
}

/* -2 = no host grid, -1 = grid active but not in this block, >=0 = frame. */
static int grid_boundary_frame(int n, const bn_loop_ctrl *c)
{
  const vibe_transport_info *t;
  double quarters, frames;
  int at;

  if (!c || !c->sync) return -2;
  t = vibe_transport();
  if (!t || !t->has || !t->playing || t->bpm <= 0.0f) return -2;
  if (c->sync == 1) {                   /* next quarter note */
    double whole = (double)(int)t->beat;
    if (whole > t->beat) whole -= 1.0;
    quarters = 1.0 - (t->beat - whole);
    if (quarters <= 0.0 || quarters > 1.0) quarters = 1.0;
  } else {                              /* next bar */
    double bar = (double)t->sig_num * 4.0 /
                 (double)(t->sig_den > 0 ? t->sig_den : 4);
    double elapsed = t->beat - t->bar_start;
    if (elapsed < 0.0) elapsed = 0.0;
    quarters = bar - elapsed;
    while (quarters <= 0.0) quarters += bar;
  }
  frames = quarters * 60.0 * (double)g_sr / (double)t->bpm;
  if (frames > (double)n) return -1;    /* wait: the boundary is later */
  at = (int)frames;
  if ((double)at < frames) at++;        /* manual ceil(): no libc in firmware */
  if (at < 0) at = 0;
  if (at > n) at = n;
  return at;
}

/* First frame of this block on which the queued deck starts.  A host grid
 * wins while it runs; without one we keep the finish-at-loop-end handoff. */
static int handoff_frame(int n, const bn_loop_ctrl *c)
{
  int fin = finishing, next = aget(&queued_slot);
  int frames, r, samples, grid;
  float step, f;

  /* The grid may be active with nothing queued; never switch without both
   * decks in a usable state. */
  if (next < 0 || next >= BN_MAX_LOOPS) return -1;
  if (fin < 0 || fin >= BN_MAX_LOOPS) { clear_handoff(); return -1; }
  if (aget(&meta[fin][LM_RELOAD]) || aget(&meta[next][LM_RELOAD]) ||
      !aget(&playing[fin]) || !aget(&meta[fin][LM_VALID])) {
    clear_handoff();
    return -1;
  }

  grid = grid_boundary_frame(n, c);
  if (grid != -2) return grid;

  frames = aget(&meta[fin][LM_FRAMES]);
  if (frames < 16) { clear_handoff(); return -1; }
  r = aget(&meta[fin][LM_RATE]);
  step = loop_step(r, c ? c->rate[fin] : 1.0f);
  f = ((float)frames - phase[fin]) / step;
  if (f < 0.0f) f = 0.0f;
  if (f > (float)n) return -1;          /* not yet: the old loop keeps going */
  samples = (int)f;                     /* manual ceil(): no libc in firmware */
  if ((float)samples < f) samples++;
  if (samples < 1) samples = 1;
  if (samples > n) samples = n;
  return samples;
}

void bn_loops_render(float buses[BN_MAX_LOOPS][VIBE_MAX_BLOCK][2], int n, const bn_loop_ctrl *c)
{
  float gain = c ? vd_clamp(c->gain, 0.0f, 1.5f) : 1.0f;
  float fade_s = c ? c->fade : 0.03f;
  float fade_n, release_inc;
  int s, i, at, next;

  for (s = 0; s < BN_MAX_LOOPS; s++) {
    for (i = 0; i < n; i++) {
      buses[s][i][0] = 0.0f;
      buses[s][i][1] = 0.0f;
    }
  }

  if (fade_s < 0.002f) fade_s = 0.002f;
  if (fade_s > 0.5f) fade_s = 0.5f;
  fade_n = g_sr * fade_s * 0.5f;
  if (fade_n < 8.0f) fade_n = 8.0f;
  release_inc = 1.0f / (g_sr * fade_s);

  at = handoff_frame(n, c);
  next = at >= 0 ? aget(&queued_slot) : -1;
  if (at >= 0 && next >= 0) {
    render_deck(buses, finishing, 0, at,
                gain, c ? c->rate[finishing] : 1.0f, fade_n, release_inc);
    bn_loop_fire(next);                 /* stops the old deck, starts the new */
    if (at < n)
      render_deck(buses, next, at, n,
                  gain, c ? c->rate[next] : 1.0f, fade_n, release_inc);
    return;
  }

  for (s = 0; s < BN_MAX_LOOPS; s++) {
    if (aget(&meta[s][LM_RELOAD])) {
      aset(&playing[s], 0);
      aset(&meta[s][LM_ACK], 1);
      continue;
    }
    if (!aget(&playing[s]) || !aget(&meta[s][LM_VALID])) continue;
    render_deck(buses, s, 0, n, gain, c ? c->rate[s] : 1.0f,
                fade_n, release_inc);
  }
}

/* ---- small helpers ------------------------------------------------------------ */
static uint16_t rd16le(const uint8_t *p) { return (uint16_t)(p[0] | ((uint16_t)p[1] << 8)); }
static uint32_t rd32le(const uint8_t *p)
{
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint16_t rd16be(const uint8_t *p) { return (uint16_t)((uint16_t)(p[0] << 8) | p[1]); }
static uint32_t rd32be(const uint8_t *p)
{
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}
static int tag_is(const uint8_t *p, const char *t)
{
  return p[0] == (uint8_t)t[0] && p[1] == (uint8_t)t[1] &&
         p[2] == (uint8_t)t[2] && p[3] == (uint8_t)t[3];
}
static int lower(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
static int cstr_len(const char *s) { int n = 0; while (s && s[n]) n++; return n; }
static int ieq(const char *a, const char *b, int n)
{
  int i;
  for (i = 0; i < n; i++) if (lower((unsigned char)a[i]) != lower((unsigned char)b[i])) return 0;
  return 1;
}
static int ends_with_ci(const char *s, const char *ext)
{
  int n = cstr_len(s), e = cstr_len(ext), i;
  if (e > n) return 0;
  for (i = 0; i < e; i++) if (lower((unsigned char)s[n - e + i]) != lower((unsigned char)ext[i])) return 0;
  return 1;
}
static int is_loop_name(const char *s)
{
  return ends_with_ci(s, ".wav") || ends_with_ci(s, ".mp3") ||
         ends_with_ci(s, ".flac") || ends_with_ci(s, ".aif") ||
         ends_with_ci(s, ".aiff") || ends_with_ci(s, ".rex") ||
         ends_with_ci(s, ".rex2") || ends_with_ci(s, ".rx2");
}
static const char *base_name(const char *p)
{
  const char *b = p;
  while (*p) {
    if (*p == '/' || *p == '\\') b = p + 1;
    p++;
  }
  return b;
}
static int parse_int(const char *s, int *out)
{
  int sign = 1, v = 0, any = 0;
  if (!s) return 0;
  while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
  if (*s == '-') { sign = -1; s++; }
  else if (*s == '+') s++;
  while (*s >= '0' && *s <= '9') { v = v * 10 + (*s - '0'); any = 1; s++; }
  if (!any) return 0;
  *out = sign * v;
  return 1;
}
typedef union { uint32_t u; float f; } bn_float_bits;

/* ---- decoder state ------------------------------------------------------------ */
typedef struct {
  int32_t s[5];
  uint32_t e[5];
  uint32_t rv;
  int nb;
} dwop_state;

typedef struct {
  int kind, slot, bytes, written, done, error, expected;
  const uint8_t *src;
  char name[40];

  const uint8_t *raw;
  int raw_frames, raw_ch, raw_fmt, raw_hz, raw_stride;
  uint64_t pos;

  int mp3_off, mp3_ready, mp3_frames, mp3_ch, mp3_hz, mp3_stall;
  mp3dec_t mp3dec;
  mp3dec_frame_info_t mp3info;

  void *flac;
  int flac_ch, flac_hz, flac_frames, flac_pos;

  const uint8_t *sdat;
  int sdat_len, rex_ch, rex_fmt, rex_hz, rex_frames;
  uint32_t bitpos;
  dwop_state rex_st[2];
} bn_decoder;
static bn_decoder dec;

/* ---- WAV / AIFF / legacy REX raw PCM ------------------------------------------ */
static float raw_one(const uint8_t *p, int fmt)
{
  uint32_t u;
  int32_t v;
  bn_float_bits fb;
  switch (fmt) {
    case RF_U8:
      return ((float)(int)p[0] - 128.0f) * (1.0f / 128.0f);
    case RF_S16LE:
      v = (int16_t)rd16le(p);
      return (float)v * (1.0f / 32768.0f);
    case RF_S16BE:
      v = (int16_t)rd16be(p);
      return (float)v * (1.0f / 32768.0f);
    case RF_S24LE:
      u = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16);
      v = (int32_t)(u << 8) >> 8;
      return (float)v * (1.0f / 8388608.0f);
    case RF_S24BE:
      u = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8);
      v = (int32_t)u >> 8;
      return (float)v * (1.0f / 8388608.0f);
    case RF_S32LE:
      v = (int32_t)rd32le(p);
      return (float)v * (1.0f / 2147483648.0f);
    case RF_S32BE:
      v = (int32_t)rd32be(p);
      return (float)v * (1.0f / 2147483648.0f);
    case RF_F32LE:
      fb.u = rd32le(p);
      return fb.f;
    default:
      return 0.0f;
  }
}

static int raw_bytes(int fmt)
{
  if (fmt == RF_U8) return 1;
  if (fmt == RF_S16LE || fmt == RF_S16BE) return 2;
  if (fmt == RF_S24LE || fmt == RF_S24BE) return 3;
  return 4; /* S32 / F32 */
}

static int raw_step(void)
{
  int i, n, ch, stride, fmt, frames;
  if (!dec.raw) return -1;
  frames = dec.raw_frames;
  if (frames > BN_LOOP_FRAMES) frames = BN_LOOP_FRAMES;
  if ((int)dec.pos >= frames) return 1;
  n = BN_DECODE_CHUNK;
  if ((uint64_t)n > (uint64_t)(frames - (int)dec.pos)) n = frames - (int)dec.pos;
  ch = dec.raw_ch < 1 ? 1 : dec.raw_ch;
  stride = dec.raw_stride;
  fmt = dec.raw_fmt;
  for (i = 0; i < n; i++) {
    const uint8_t *p = dec.raw + ((uint64_t)(dec.pos + i) * (uint64_t)stride);
    float l = raw_one(p, fmt);
    float r = ch > 1 ? raw_one(p + raw_bytes(fmt), fmt) : l;
    scratch[0][dec.written + i] = vd_clamp(l, -1.0f, 1.0f);
    scratch[1][dec.written + i] = vd_clamp(r, -1.0f, 1.0f);
  }
  dec.pos += (uint64_t)n;
  dec.written += n;
  return dec.written >= frames;
}

static int parse_wav(void)
{
  const uint8_t *b = dec.src;
  int bytes = dec.bytes, p, fmt = -1, ch = 0, hz = 0, bits = 0, stride = 0;
  const uint8_t *data = NULL;
  int data_bytes = 0;
  if (bytes < 44 || !tag_is(b, "RIFF") || !tag_is(b + 8, "WAVE")) return -1;
  p = 12;
  while (p + 8 <= bytes) {
    const uint8_t *h = b + p;
    uint32_t len = rd32le(h + 4);
    int body = p + 8;
    if ((uint64_t)body + len > (uint64_t)bytes) break;
    if (tag_is(h, "fmt ") && len >= 16) {
      int form = rd16le(h + 8);
      ch = rd16le(h + 10);
      hz = (int)rd32le(h + 12);
      bits = rd16le(h + 22);
      if (form == 1) {
        if (bits == 8) fmt = RF_U8;
        else if (bits == 16) fmt = RF_S16LE;
        else if (bits == 24) fmt = RF_S24LE;
        else if (bits == 32) fmt = RF_S32LE;
      } else if (form == 3 && bits == 32) {
        fmt = RF_F32LE;
      } else if (form == 0xFFFE && len >= 40) {
        int sub = rd16le(h + 8 + 24);
        if (sub == 1) {
          if (bits == 16) fmt = RF_S16LE;
          else if (bits == 24) fmt = RF_S24LE;
          else if (bits == 32) fmt = RF_S32LE;
        } else if (sub == 3 && bits == 32) fmt = RF_F32LE;
      }
      stride = rd16le(h + 20);
    } else if (tag_is(h, "data") && !data) {
      data = h + 8;
      data_bytes = (int)len;
    }
    p = body + (int)len + ((int)len & 1);
  }
  if (fmt < 0 || ch < 1 || ch > 2 || hz < 8000 || !data || data_bytes < 4) return -1;
  if (stride < 1) stride = ch * ((bits + 7) / 8);
  if (stride < 1) return -1;
  dec.kind = DK_RAW;
  dec.raw = data;
  dec.raw_ch = ch;
  dec.raw_fmt = fmt;
  dec.raw_hz = hz;
  dec.raw_stride = stride;
  dec.raw_frames = data_bytes / stride;
  if (dec.raw_frames > BN_LOOP_FRAMES) dec.raw_frames = BN_LOOP_FRAMES;
  dec.expected = dec.raw_frames;
  return 0;
}

static int aiff_rate(const uint8_t *p)
{
  int exp = rd16be(p);
  uint64_t m = 0;
  int i, e;
  if (!exp) return 44100;
  for (i = 0; i < 8; i++) m = (m << 8) | p[2 + i];
  e = (exp & 0x7FFF) - 16383 - 63;
  if (e >= 0) {
    if (e > 20) return 0;
    return (int)(m << e);
  }
  e = -e;
  if (e >= 64) return 0;
  return (int)(m >> e);
}

static int parse_aiff(void)
{
  const uint8_t *b = dec.src;
  int bytes = dec.bytes, p, ch = 0, frames = 0, bits = 0, hz = 0, fmt = -1;
  const uint8_t *comm = NULL, *sound = NULL;
  int comm_len = 0, sound_len = 0;
  int is_c = tag_is(b + 8, "AIFC");
  if (bytes < 40 || !tag_is(b, "FORM") ||
      (!tag_is(b + 8, "AIFF") && !is_c)) return -1;
  p = 12;
  while (p + 8 <= bytes) {
    const uint8_t *h = b + p;
    uint32_t len = rd32be(h + 4);
    int body = p + 8;
    if ((uint64_t)body + len > (uint64_t)bytes) break;
    if (tag_is(h, "COMM") && len >= 18 && !comm) { comm = h + 8; comm_len = (int)len; }
    else if (tag_is(h, "SSND") && len >= 8 && !sound) {
      int skip = (int)rd32be(h + 8);
      if (skip < 0 || skip > (int)len - 8) skip = 0;
      sound = h + 8 + 8 + skip;
      sound_len = (int)len - 8 - skip;
    }
    p = body + (int)len + ((int)len & 1);
  }
  if (!comm || !sound || sound_len < 4) return -1;
  ch = rd16be(comm);
  frames = (int)rd32be(comm + 2);
  bits = rd16be(comm + 6);
  hz = aiff_rate(comm + 8);
  if (ch < 1 || ch > 2 || frames < 1 || hz < 8000) return -1;
  if (bits == 8) fmt = RF_U8;
  else if (bits == 16) fmt = RF_S16BE;
  else if (bits == 24) fmt = RF_S24BE;
  else if (bits == 32) fmt = RF_S32BE;
  if (is_c && comm_len >= 22) {
    const uint8_t *code = comm + 18;
    if (tag_is(code, "sowt")) {
      if (bits == 16) fmt = RF_S16LE;
      else if (bits == 24) fmt = RF_S24LE;
      else if (bits == 32) fmt = RF_S32LE;
    } else if (tag_is(code, "FL32") || tag_is(code, "fl32")) {
      if (bits == 32) fmt = RF_F32LE;
    } else if (!tag_is(code, "NONE")) {
      return -1;
    }
  }
  if (fmt < 0) return -1;
  dec.kind = DK_RAW;
  dec.raw = sound;
  dec.raw_ch = ch;
  dec.raw_fmt = fmt;
  dec.raw_hz = hz;
  dec.raw_stride = ch * ((bits + 7) / 8);
  dec.raw_frames = frames;
  if (sound_len / dec.raw_stride < dec.raw_frames) dec.raw_frames = sound_len / dec.raw_stride;
  if (dec.raw_frames > BN_LOOP_FRAMES) dec.raw_frames = BN_LOOP_FRAMES;
  dec.expected = dec.raw_frames;
  return 0;
}

/* ---- REX / REX2 containers ---------------------------------------------------- */
static void rex_scan(const uint8_t *b, int start, int end,
                     const uint8_t **sinf, const uint8_t **sdat,
                     int *sinf_len, int *sdat_len, int depth)
{
  int p = start;
  if (depth > 8) return;
  while (p + 8 <= end) {
    const uint8_t *h = b + p;
    uint32_t len = rd32be(h + 4);
    int body = p + 8;
    int next = body + (int)len + ((int)len & 1);
    if ((uint64_t)body + len > (uint64_t)end) break;
    if (next <= p) break;
    if (tag_is(h, "CAT ") || tag_is(h, "FORM")) {
      if (len >= 4) rex_scan(b, body + 4, body + (int)len, sinf, sdat, sinf_len, sdat_len, depth + 1);
    } else if (tag_is(h, "SINF") && !*sinf) {
      *sinf = h + 8;
      *sinf_len = (int)len;
    } else if (tag_is(h, "SDAT") && !*sdat) {
      *sdat = h + 8;
      *sdat_len = (int)len;
    }
    p = next > end ? end : next;
  }
}

static int parse_rex2(void)
{
  const uint8_t *sinf = NULL, *sdat = NULL;
  int sl = 0, dl = 0, ch, fmt, hz, frames;
  rex_scan(dec.src, 0, dec.bytes, &sinf, &sdat, &sl, &dl, 0);
  if (!sinf || sl < 10 || !sdat || dl < 32) return -1;
  ch = sinf[0];
  fmt = sinf[1];
  hz = (int)rd32be(sinf + 2);
  if (!hz) hz = (int)rd16be(sinf + 4);
  if (!hz) hz = 44100;
  frames = (int)rd32be(sinf + 6);
  if (ch < 1 || ch > 2 || frames < 1 || hz < 8000) return -1;
  if (fmt != 1 && fmt != 3 && fmt != 5 && fmt != 7) return -1;
  dec.kind = DK_REX2;
  dec.sdat = sdat;
  dec.sdat_len = dl;
  dec.rex_ch = ch;
  dec.rex_fmt = fmt;
  dec.rex_hz = hz;
  dec.rex_frames = frames;
  if (dec.rex_frames > BN_LOOP_FRAMES) dec.rex_frames = BN_LOOP_FRAMES;
  dec.expected = dec.rex_frames;
  dec.bitpos = 0;
  {
    int c, i;
    for (c = 0; c < 2; c++) {
      for (i = 0; i < 5; i++) { dec.rex_st[c].s[i] = 0; dec.rex_st[c].e[i] = 2560; }
      dec.rex_st[c].rv = 2;
      dec.rex_st[c].nb = 0;
    }
  }
  return 0;
}

static int parse_legacy_rex(void)
{
  const uint8_t *sinf = NULL, *sdat = NULL;
  int sl = 0, dl = 0, ch, fmt, hz, frames, rf;
  rex_scan(dec.src, 0, dec.bytes, &sinf, &sdat, &sl, &dl, 0);
  if (!sinf || sl < 10 || !sdat || dl < 4) return -1;
  ch = sinf[0];
  fmt = sinf[1];
  hz = (int)rd32be(sinf + 2);
  if (!hz) hz = (int)rd16be(sinf + 4);
  if (!hz) hz = 44100;
  frames = (int)rd32be(sinf + 6);
  if (ch < 1 || ch > 2 || frames < 1 || hz < 8000) return -1;
  if (fmt == 3) rf = RF_S16BE;
  else if (fmt == 5) rf = RF_S24BE;
  else if (fmt == 1) rf = RF_U8;
  else if (fmt == 7) rf = RF_S32BE;
  else return -1;
  dec.kind = DK_RAW;
  dec.raw = sdat;
  dec.raw_ch = ch;
  dec.raw_fmt = rf;
  dec.raw_hz = hz;
  dec.raw_stride = ch * (fmt == 1 ? 1 : (fmt == 3 ? 2 : 4));
  dec.raw_frames = frames;
  if (dl / dec.raw_stride < dec.raw_frames) dec.raw_frames = dl / dec.raw_stride;
  if (dec.raw_frames > BN_LOOP_FRAMES) dec.raw_frames = BN_LOOP_FRAMES;
  dec.expected = dec.raw_frames;
  return 0;
}

static uint32_t dwop_bits(int n)
{
  uint32_t v = 0;
  int i;
  if (n < 1) return 0;
  if (n > 30) n = 30;
  for (i = 0; i < n; i++) {
    uint32_t byte = dec.bitpos >> 3;
    int bit = 0;
    if (byte < (uint32_t)dec.sdat_len)
      bit = (dec.sdat[byte] >> (7 - (dec.bitpos & 7))) & 1;
    v = (v << 1) | (uint32_t)bit;
    dec.bitpos++;
  }
  return v;
}

static int32_t dwop_sample(dwop_state *st)
{
  static const int pmap[5] = { 0, 1, 4, 2, 3 };
  uint32_t best = st->e[0], cs, acc, rv, co, ext, rem, val, ab;
  int p = 0, i, nb, qc, k;
  int32_t d, old[5], s[5];

  for (i = 1; i < 5; i++) if (st->e[i] < best) { best = st->e[i]; p = i; }
  cs = (best * 3u + 36u) >> 7;
  if (!cs) cs = 1;
  acc = 0;
  qc = 7;
  for (i = 0; i < 80; i++) {
    if (dwop_bits(1)) break;
    acc += cs;
    qc--;
    if (!qc) { cs <<= 2; qc = 7; }
  }
  nb = st->nb;
  rv = st->rv;
  if (cs >= rv) {
    while (cs >= rv && nb < 40) { rv <<= 1; nb++; }
  } else {
    nb++;
    {
      uint32_t t = rv;
      for (;;) {
        rv = t;
        t >>= 1;
        nb--;
        if (cs >= t) break;
        if (nb < -40) break;
      }
    }
  }
  if (nb < 0) nb = 0;
  if (nb > 30) nb = 30;
  ext = dwop_bits(nb);
  co = rv - cs;
  rem = ext < co ? ext : co + (ext - co) * 2u + dwop_bits(1);
  val = acc + rem;
  st->nb = nb;
  st->rv = rv;

  d = (int32_t)(val ^ (0u - (val & 1u)));
  for (i = 0; i < 5; i++) old[i] = st->s[i];
  k = pmap[p];
  if (k == 0) {
    s[0] = d;
    s[1] = d - old[0];
    s[2] = s[1] - old[1];
    s[3] = s[2] - old[2];
    s[4] = s[3] - old[3];
  } else if (k == 1) {
    s[0] = old[0] + d;
    s[1] = d;
    s[2] = d - old[1];
    s[3] = s[2] - old[2];
    s[4] = s[3] - old[3];
  } else if (k == 4) {
    s[1] = old[1] + d;
    s[0] = old[0] + s[1];
    s[2] = d;
    s[3] = d - old[2];
    s[4] = s[3] - old[3];
  } else if (k == 2) {
    s[2] = old[2] + d;
    s[1] = old[1] + s[2];
    s[0] = old[0] + s[1];
    s[3] = d;
    s[4] = d - old[3];
  } else {
    s[3] = old[3] + d;
    s[2] = old[2] + s[3];
    s[1] = old[1] + s[2];
    s[0] = old[0] + s[1];
    s[4] = d;
  }
  for (i = 0; i < 5; i++) st->s[i] = s[i];
  for (i = 0; i < 5; i++) {
    ab = (uint32_t)(st->s[i] ^ (st->s[i] >> 31));
    st->e[i] = st->e[i] + ab - (st->e[i] >> 5);
  }
  return st->s[0] >> 1;
}

static float rex_scale(void)
{
  if (dec.rex_fmt == 5) return 1.0f / 8388608.0f;
  if (dec.rex_fmt == 1) return 1.0f / 128.0f;
  if (dec.rex_fmt == 7) return 1.0f / 2147483648.0f;
  return 1.0f / 32768.0f;
}

static int rex_step(void)
{
  int n, i, ch = dec.rex_ch;
  float scale = rex_scale();
  if (dec.written >= dec.expected) return 1;
  n = BN_DECODE_CHUNK;
  if (n > dec.expected - dec.written) n = dec.expected - dec.written;
  for (i = 0; i < n; i++) {
    int32_t l = dwop_sample(&dec.rex_st[0]);
    int32_t r = ch > 1 ? l + dwop_sample(&dec.rex_st[1]) : l;
    scratch[0][dec.written + i] = vd_clamp((float)l * scale, -1.0f, 1.0f);
    scratch[1][dec.written + i] = vd_clamp((float)r * scale, -1.0f, 1.0f);
  }
  dec.written += n;
  return dec.written >= dec.expected;
}

/* ---- MP3 / FLAC --------------------------------------------------------------- */
static int mp3_step(void)
{
  int samples, avail, i, n;
  if (dec.written >= dec.expected) return 1;
  avail = dec.bytes - dec.mp3_off;
  if (avail < 4) return 1;
  samples = mp3dec_decode_frame(&dec.mp3dec, dec.src + dec.mp3_off, avail,
                                mp3pcm, &dec.mp3info);
  if (dec.mp3info.frame_bytes > 0) dec.mp3_off += dec.mp3info.frame_bytes;
  else dec.mp3_stall++;
  if (samples <= 0) {
    if (dec.mp3_stall > 8 || dec.mp3_off >= dec.bytes) return 1;
    return 0;
  }
  dec.mp3_stall = 0;
  if (!dec.mp3_ready) {
    dec.mp3_ready = 1;
    dec.mp3_ch = dec.mp3info.channels > 1 ? 2 : 1;
    dec.mp3_hz = dec.mp3info.hz;
    if (dec.mp3_hz < 8000) dec.mp3_hz = (int)g_sr;
  }
  n = samples;
  if (n > dec.expected - dec.written) n = dec.expected - dec.written;
  for (i = 0; i < n; i++) {
    float l = mp3pcm[(size_t)i * (size_t)dec.mp3_ch];
    float r = dec.mp3_ch > 1 ? mp3pcm[(size_t)i * (size_t)dec.mp3_ch + 1] : l;
    scratch[0][dec.written + i] = vd_clamp(l, -1.0f, 1.0f);
    scratch[1][dec.written + i] = vd_clamp(r, -1.0f, 1.0f);
  }
  dec.written += n;
  return dec.written >= dec.expected;
}

static int flac_step(void)
{
  int n, got, i, ch;
  if (!dec.flac || dec.written >= dec.expected) return 1;
  n = 4096;
  if (n > dec.expected - dec.written) n = dec.expected - dec.written;
  got = bn_flac_read(dec.flac, n, flacpcm);
  if (got < 1) return 1;
  ch = dec.flac_ch > 1 ? 2 : 1;
  for (i = 0; i < got; i++) {
    float l = (float)flacpcm[(size_t)i * (size_t)dec.flac_ch] * (1.0f / 2147483648.0f);
    float r = ch > 1
      ? (float)flacpcm[(size_t)i * (size_t)dec.flac_ch + 1] * (1.0f / 2147483648.0f) : l;
    scratch[0][dec.written + i] = vd_clamp(l, -1.0f, 1.0f);
    scratch[1][dec.written + i] = vd_clamp(r, -1.0f, 1.0f);
  }
  dec.written += got;
  return dec.written >= dec.expected;
}

/* ---- decode API --------------------------------------------------------------- */
static void decoder_close(void)
{
  if (dec.flac) { bn_flac_close(dec.flac); dec.flac = NULL; }
}

int bn_decode_begin(int slot, const char *name, const uint8_t *src, int bytes)
{
  int id3 = 0;
  memset(&dec, 0, sizeof dec);
  if (slot < 0 || slot >= BN_MAX_LOOPS || !src || bytes < 32) return -1;
  if (pending.active) return -1;
  dec.slot = slot;
  dec.src = src;
  dec.bytes = bytes;
  dec.expected = BN_LOOP_FRAMES;
  copy_name(dec.name, name ? base_name(name) : "LOOP", (int)sizeof dec.name);

  if (bytes >= 12 && tag_is(src, "RIFF") && tag_is(src + 8, "WAVE")) {
    if (parse_wav() < 0) return -1;
  } else if (bytes >= 12 && tag_is(src, "FORM") &&
             (tag_is(src + 8, "AIFF") || tag_is(src + 8, "AIFC"))) {
    if (parse_aiff() < 0) return -1;
  } else if (bytes >= 4 && tag_is(src, "fLaC")) {
    int ch = 0, hz = 0, frames = 0;
    dec.flac = bn_flac_open(src, bytes, &ch, &hz, &frames);
    if (!dec.flac || ch < 1 || ch > 2 || hz < 8000 || frames < 1) {
      decoder_close();
      return -1;
    }
    dec.kind = DK_FLAC;
    dec.flac_ch = ch;
    dec.flac_hz = hz;
    dec.flac_frames = frames;
    dec.expected = frames > BN_LOOP_FRAMES ? BN_LOOP_FRAMES : frames;
  } else if ((bytes >= 3 && tag_is(src, "ID3")) ||
             (bytes >= 2 && src[0] == 0xFF && (src[1] & 0xE0) == 0xE0)) {
    dec.kind = DK_MP3;
    mp3dec_init(&dec.mp3dec);
    if (bytes >= 10 && tag_is(src, "ID3")) {
      id3 = ((src[6] & 0x7F) << 21) | ((src[7] & 0x7F) << 14) |
            ((src[8] & 0x7F) << 7) | (src[9] & 0x7F);
      dec.mp3_off = 10 + id3;
      if (dec.mp3_off >= bytes) return -1;
    }
  } else if (bytes >= 16 && tag_is(src, "CAT ") && tag_is(src + 8, "REX2")) {
    if (parse_rex2() < 0) return -1;
  } else if (bytes >= 16 && (tag_is(src, "REX ") || tag_is(src + 8, "REX ") ||
             tag_is(src + 8, "REX2"))) {
    if (parse_legacy_rex() < 0) return -1;
  } else {
    return -1;
  }
  dec.written = 0;
  dec.done = 0;
  dec.error = 0;
  return 0;
}

int bn_decode_step(void)
{
  int r;
  if (!dec.kind) return -1;
  if (dec.done) return 1;
  if (dec.error) return -1;
  if (pending.active) return 0; /* scratch still belongs to the pending publish */

  switch (dec.kind) {
    case DK_RAW:  r = raw_step(); break;
    case DK_REX2: r = rex_step(); break;
    case DK_MP3:  r = mp3_step(); break;
    case DK_FLAC: r = flac_step(); break;
    default: return -1;
  }
  if (r < 0) {
    dec.error = 1;
    decoder_close();
    return -1;
  }
  if (!r) return 0;

  dec.done = 1;
  {
    int rate = dec.kind == DK_RAW ? dec.raw_hz
             : dec.kind == DK_REX2 ? dec.rex_hz
             : dec.kind == DK_MP3 ? dec.mp3_hz : dec.flac_hz;
    stage_publish(dec.slot, dec.written, rate, dec.name);
  }
  decoder_close();
  return 1;
}

int bn_decode_finish(int slot, const char *name)
{
  if (name && name[0]) copy_name(dec.name, base_name(name), (int)sizeof dec.name);
  if (pending.active && pending.slot == slot) return pending.frames;
  return bn_loop_frames(slot);
}

int bn_decode_upload(int slot, const char *name, const uint8_t *src, int bytes)
{
  int r, guard = 0;
  if (bn_decode_begin(slot, name, src, bytes) < 0) return -1;
  while ((r = bn_decode_step()) == 0 && guard++ < 100000) { }
  if (r < 0) return -1;
  while (!bn_loops_publish_step()) { }
  return bn_decode_finish(slot, name);
}

/* ---- ZIP archive loader ------------------------------------------------------- */
enum { ZS_IDLE = 0, ZS_MANIFEST, ZS_PARSE, ZS_EXTRACT, ZS_DECODE, ZS_DONE };
typedef struct {
  uint32_t off, csize, usize;
  uint16_t method;
  char name[BN_NAME_MAX];
} zip_entry;
static zip_entry zentries[BN_ZIP_ENTRIES];
static int zn, zstate, z_cur, z_loaded, z_manifest;
static int z_map[BN_MAX_LOOPS];
static char z_map_name[BN_MAX_LOOPS][40];
static const uint8_t *zsrc;
static int zbytes;
static int z_ex_active, z_ex_method;
static uint32_t z_ex_off, z_ex_len, z_ex_pos, z_ex_written;

static int zip_name_eq(const char *a, const char *b, int base_only)
{
  if (base_only) { a = base_name(a); b = base_name(b); }
  while (*a && *b) {
    char ca = *a == '\\' ? '/' : *a;
    char cb = *b == '\\' ? '/' : *b;
    if (lower((unsigned char)ca) != lower((unsigned char)cb)) return 0;
    a++; b++;
  }
  return !*a && !*b;
}

static int zip_find_entry(const char *name)
{
  int i;
  for (i = 0; i < zn; i++)
    if (zip_name_eq(zentries[i].name, name, 0)) return i;
  for (i = 0; i < zn; i++)
    if (zip_name_eq(zentries[i].name, name, 1)) return i;
  return -1;
}

static int zip_manifest_name(const char *n)
{
  return ends_with_ci(n, "manifest.json") || ends_with_ci(n, "manifest.txt") ||
         ends_with_ci(n, "loops.json") || ends_with_ci(n, "manifest") ||
         ends_with_ci(n, "manifest.csv");
}

static void zip_assign(int pad, const char *file, int *mapped, int *next)
{
  int idx;
  if (pad < 0) pad = (*next)++;
  if (pad < 0 || pad >= BN_MAX_LOOPS || !file || !file[0]) return;
  idx = zip_find_entry(file);
  if (idx < 0) return;
  if (z_map[pad] >= 0) return;
  z_map[pad] = idx;
  copy_name(z_map_name[pad], base_name(file), (int)sizeof z_map_name[0]);
  (*mapped)++;
}

static const char *json_after_key(const char *s, const char *key)
{
  int n = cstr_len(key);
  const char *p;
  for (p = s; *p; p++) {
    if (*p != '"') continue;
    if (!ieq(p + 1, key, n) || p[1 + n] != '"') continue;
    p += n + 2;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p == ':') {
      p++;
      while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
      return p;
    }
  }
  return NULL;
}

static int json_string(const char *p, char *out, int max)
{
  int i = 0;
  if (!p) return 0;
  while (*p && *p != '"') p++;
  if (!*p) return 0;
  p++;
  while (*p && *p != '"' && i < max - 1) {
    if (*p == '\\' && p[1]) {
      p++;
      if (*p == 'n') out[i++] = '\n';
      else if (*p == 'r') out[i++] = '\r';
      else if (*p == 't') out[i++] = '\t';
      else out[i++] = *p;
      p++;
    } else {
      out[i++] = *p++;
    }
  }
  out[i] = 0;
  return i > 0;
}

static const char *json_key_string(const char *s, const char *key, char *out, int max)
{
  return json_string(json_after_key(s, key), out, max) ? out : NULL;
}

static int json_pad(const char *obj)
{
  static const char *const keys[] = { "pad", "slot", "index", "pad_number", "deck" };
  int i, v;
  for (i = 0; i < (int)(sizeof keys / sizeof keys[0]); i++) {
    if (parse_int(json_after_key(obj, keys[i]), &v)) {
      if (v == 0) return 0;
      if (v > 0 && v <= BN_MAX_LOOPS) return v - 1;
    }
  }
  return -1;
}

static void parse_manifest(void)
{
  const char *s = (const char *)zip_item;
  const char *loops, *arr, *p;
  char file[BN_NAME_MAX];
  int mapped = 0, next = 0, depth, obj_start, i;

  for (i = 0; i < BN_MAX_LOOPS; i++) { z_map[i] = -1; z_map_name[i][0] = 0; }

  loops = json_after_key(s, "loops");
  if (!loops) loops = json_after_key(s, "files");
  if (loops) {
    arr = loops;
    while (*arr && *arr != '[') arr++;
    if (*arr == '[') {
      depth = 0;
      p = arr;
      obj_start = -1;
      while (*p) {
        if (*p == '{') {
          if (depth == 0) obj_start = (int)(p - s);
          depth++;
        } else if (*p == '}') {
          depth--;
          if (depth == 0 && obj_start >= 0) {
            const char *obj = s + obj_start;
            int pad = json_pad(obj);
            const char *f = json_key_string(obj, "file", file, (int)sizeof file);
            if (!f) f = json_key_string(obj, "path", file, (int)sizeof file);
            if (!f) f = json_key_string(obj, "name", file, (int)sizeof file);
            if (!f) f = json_key_string(obj, "filename", file, (int)sizeof file);
            if (f) zip_assign(pad, f, &mapped, &next);
            obj_start = -1;
          }
        } else if (*p == ']' && depth == 0) {
          break;
        }
        p++;
      }
      /* An array of plain strings is also a valid manifest. */
      if (!mapped) {
        p = arr + 1;
        while (*p && *p != ']') {
          if (*p == '"') {
            if (json_string(p, file, (int)sizeof file)) {
              zip_assign(-1, file, &mapped, &next);
              p += cstr_len(file) + 2;
              continue;
            }
          }
          p++;
        }
      }
    }
  }

  if (!mapped) {
    p = s;
    while (*p && mapped < BN_MAX_LOOPS) {
      const char *line = p, *eq = NULL, *name;
      int pad = -1, len = 0;
      while (*p && *p != '\n') { if (*p == '=' || *p == ':') eq = p; p++; }
      len = (int)(p - line);
      if (*p) p++;
      while (len > 0 && (line[len - 1] == '\r' || line[len - 1] == ' ')) len--;
      if (len < 1 || (line[0] == '#' || (line[0] == '/' && line[1] == '/'))) continue;
      name = eq ? eq + 1 : line;
      if (eq) {
        int keylen = (int)(eq - line);
        char key[32];
        int klen = keylen < 31 ? keylen : 31;
        for (i = 0; i < klen; i++) key[i] = line[i];
        key[klen] = 0;
        {
          const char *d = key;
          while (*d && (*d < '0' || *d > '9') && *d != 'p' && *d != 'P' &&
                 *d != 'l' && *d != 'L' && *d != 's' && *d != 'S') d++;
          if (parse_int(d, &pad)) {
            if (pad == 0) pad = 0;
            else if (pad > 0 && pad <= BN_MAX_LOOPS) pad--;
            else pad = -1;
          }
        }
      }
      if (len > 0) {
        int nlen = 0;
        while (name[nlen] && nlen < (int)sizeof file - 1) {
          if (name[nlen] != ' ' && name[nlen] != '\r' && name[nlen] != '\t') {
            file[nlen] = name[nlen];
            nlen++;
          } else break;
        }
        file[nlen] = 0;
      } else file[0] = 0;
      while (file[0] && file[cstr_len(file) - 1] == '"') file[cstr_len(file) - 1] = 0;
      if (file[0] == '"') {
        for (i = 0; file[i]; i++) file[i] = file[i + 1];
      }
      if (file[0] && (is_loop_name(file) || zip_find_entry(file) >= 0))
        zip_assign(pad, file, &mapped, &next);
    }
  }

  if (!mapped) {
    next = 0;
    for (i = 0; i < zn && next < BN_MAX_LOOPS; i++) {
      if (i == z_manifest) continue;
      if (!is_loop_name(zentries[i].name)) continue;
      zip_assign(next, zentries[i].name, &mapped, &next);
    }
  }
}

static int zip_parse_central(void)
{
  const uint8_t *b = zsrc;
  int bytes = zbytes, i, eocd = -1, min, count, p;
  uint32_t cd_off;
  min = bytes > 65557 ? bytes - 65557 : 0;
  for (i = bytes - 22; i >= min; i--) {
    if (tag_is(b + i, "PK\005\006") && i + 22 + rd16le(b + i + 20) <= bytes) {
      eocd = i;
      break;
    }
  }
  if (eocd < 0) return -1;
  count = rd16le(b + eocd + 10);
  cd_off = rd32le(b + eocd + 16);
  if (count < 1 || (uint64_t)cd_off + 4 > (uint64_t)bytes) return -1;
  if (count > BN_ZIP_ENTRIES) count = BN_ZIP_ENTRIES;
  zn = 0;
  z_manifest = -1;
  p = (int)cd_off;
  for (i = 0; i < count; i++) {
    const uint8_t *h = b + p;
    int nl, el, cl, body;
    zip_entry *e;
    if ((uint64_t)p + 46 > (uint64_t)bytes || !tag_is(h, "PK\001\002")) return -1;
    nl = rd16le(h + 28); el = rd16le(h + 30); cl = rd16le(h + 32);
    body = p + 46;
    if ((uint64_t)body + nl + el + cl > (uint64_t)bytes) return -1;
    e = &zentries[zn];
    e->method = rd16le(h + 10);
    e->csize = rd32le(h + 20);
    e->usize = rd32le(h + 24);
    e->off = rd32le(h + 42);
    copy_name(e->name, (const char *)(h + 46), nl < BN_NAME_MAX ? nl + 1 : BN_NAME_MAX);
    if (nl >= BN_NAME_MAX) e->name[BN_NAME_MAX - 1] = 0;
    if (zip_manifest_name(e->name)) z_manifest = zn;
    zn++;
    p = body + nl + el + cl;
  }
  return zn > 0 ? 0 : -1;
}

static int zip_extract_begin(int idx)
{
  const uint8_t *h;
  const zip_entry *e = &zentries[idx];
  int nl, el, data_off;
  z_ex_active = 1;
  z_ex_method = e->method;
  z_ex_pos = 0;
  z_ex_written = 0;
  z_ex_len = e->usize > BN_ZIP_MAX ? BN_ZIP_MAX : e->usize;
  if ((uint64_t)e->off + 30 > (uint64_t)zbytes) return -1;
  h = zsrc + e->off;
  if (!tag_is(h, "PK\003\004")) return -1;
  nl = rd16le(h + 26);
  el = rd16le(h + 28);
  data_off = e->off + 30 + nl + el;
  z_ex_off = (uint32_t)data_off;
  if ((uint64_t)data_off + e->csize > (uint64_t)zbytes) return -1;
  if (z_ex_method == 0) {
    if (e->csize > BN_ZIP_MAX) return -1;
    z_ex_len = e->csize;
    return 0;
  }
  if (z_ex_method == 8) {
    bn_inflate_begin(zsrc + data_off, e->csize, zip_item, BN_ZIP_MAX);
    return 0;
  }
  return -1;
}

static int zip_extract_step(void)
{
  if (z_ex_method == 0) {
    int n = 16384;
    if ((uint32_t)n > z_ex_len - z_ex_pos) n = (int)(z_ex_len - z_ex_pos);
    if (n > 0) {
      memcpy(zip_item + z_ex_pos, zsrc + z_ex_off + z_ex_pos, (size_t)n);
      z_ex_pos += (uint32_t)n;
    }
    z_ex_written = z_ex_pos;
    return z_ex_pos >= z_ex_len;
  }
  {
    int r = bn_inflate_step(&z_ex_written);
    if (r < 0) return -1;
    if (!r) return 0;
    if (z_ex_written > z_ex_len) z_ex_written = z_ex_len;
    return 1;
  }
}

int bn_zip_begin(const uint8_t *src, int bytes)
{
  zn = 0;
  zstate = ZS_IDLE;
  z_cur = 0;
  z_loaded = 0;
  z_manifest = -1;
  z_ex_active = 0;
  zsrc = src;
  zbytes = bytes;
  if (!src || bytes < 64 || pending.active) return -1;
  if (zip_parse_central() < 0) return -1;
  zstate = z_manifest >= 0 ? ZS_MANIFEST : ZS_PARSE;
  return 0;
}

int bn_zip_step(void)
{
  bn_loops_publish_step();
  if (pending.active) return 0; /* finish publishing before reusing scratch */

  if (zstate == ZS_MANIFEST) {
    int r;
    if (!z_ex_active) {
      if (z_manifest < 0 || zentries[z_manifest].usize > BN_ZIP_MAX) return -1;
      if (zip_extract_begin(z_manifest) < 0) return -1;
    }
    r = zip_extract_step();
    if (r < 0) return -1;
    if (!r) return 0;
    z_ex_active = 0;
    if (z_ex_written < (uint32_t)BN_ZIP_MAX) zip_item[z_ex_written] = 0;
    zstate = ZS_PARSE;
    return 0;
  }
  if (zstate == ZS_PARSE) {
    parse_manifest();
    z_cur = 0;
    zstate = ZS_EXTRACT;
    return 0;
  }
  if (zstate == ZS_EXTRACT) {
    while (z_cur < BN_MAX_LOOPS && z_map[z_cur] < 0) z_cur++;
    if (z_cur >= BN_MAX_LOOPS) { zstate = ZS_DONE; return 1; }
    if (!z_ex_active) {
      if (zip_extract_begin(z_map[z_cur]) < 0) {
        z_cur++;
        return 0;
      }
    }
    {
      int r = zip_extract_step();
      if (r < 0) { z_ex_active = 0; z_cur++; return 0; }
      if (!r) return 0;
    }
    z_ex_active = 0;
    if (z_ex_written < (uint32_t)BN_ZIP_MAX) zip_item[z_ex_written] = 0;
    if (bn_decode_begin(z_cur, z_map_name[z_cur], zip_item, (int)z_ex_written) < 0) {
      z_cur++;
      return 0;
    }
    zstate = ZS_DECODE;
    return 0;
  }
  if (zstate == ZS_DECODE) {
    int r = bn_decode_step();
    if (r == 0) return 0;
    if (r > 0) z_loaded++;
    z_cur++;
    zstate = ZS_EXTRACT;
    return 0;
  }
  return zstate == ZS_DONE ? 1 : 0;
}

int bn_zip_loaded_count(void) { return z_loaded; }

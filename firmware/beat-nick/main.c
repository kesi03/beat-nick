/* BEAT-NICK -- sixteen loop pads, and nothing but loops.
 *
 * Pads, keys and MIDI notes toggle one of sixteen loop decks.  Each pad has an
 * assigned MIDI note (default note % 16); an assigned note always wins.  A press
 * starts that loop from frame zero and stops the others; pressing it again fades
 * it out.  Loops come from static factory PCM, host media (WAV / MP3 / FLAC /
 * AIFF / REX / REX2 / ZIP), or the Editor page.  Every deck has a level and
 * pan in the mixer; the LOOP page and the custom Editor both crop silence and
 * assign MIDI notes.  A DAW/MIDI-clock transport can start loops, quantise pad
 * handoffs to a beat or bar, and follow its tempo through a per-pad native BPM.
 * There is no tuned, drum, Latin or fallback voice.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdlib.h>
#include "vibe.h"
#include "vibe_gfx.h"
#include "vibe_dsp.h"
#include "loops.h"
#include "fx.h"

VIBE_PARALLEL_AUDIO

/* ---- parameters -------------------------------------------------------------- */
enum {
  P_VOLUME, P_PAD, P_LOOP_GAIN, P_LOOP_RATE, P_LOOP_FADE,
  P_FX_SPACE, P_FX_DELAY, P_FX_TIME, P_FX_FEEDBACK, P_DRIVE,
  P_PAD_NOTE0, P_MIX_SELECT = P_PAD_NOTE0 + BN_MAX_LOOPS,
  P_MIX_LEVEL0 = P_MIX_SELECT + 1,
  P_MIX_PAN0 = P_MIX_LEVEL0 + BN_MAX_LOOPS,
  P_CROP_START = P_MIX_PAN0 + BN_MAX_LOOPS,
  P_CROP_END,
  /* Appended only: never renumber the parameters above, or saved state and
   * DAW automation from an earlier build would point at the wrong controls. */
  P_SYNC,
  P_PAD_BPM0,
  P_COUNT = P_PAD_BPM0 + BN_MAX_LOOPS
};

/* Older states: before crop markers, and before DAW sync / pad BPM. */
#define BN_STATE_V1_PARAMS P_CROP_START
#define BN_STATE_V2_PARAMS P_SYNC

enum { MK_LEVEL, MK_PAN, MK_N };

static const char *PAD_CHOICES[BN_MAX_LOOPS];
static const char *MIX_CHOICES[BN_MAX_LOOPS];
static char pad_names[BN_MAX_LOOPS][16];
static char pad_note_ids[BN_MAX_LOOPS][24];
static char pad_note_labels[BN_MAX_LOOPS][32];
static char pad_bpm_ids[BN_MAX_LOOPS][24];
static char pad_bpm_labels[BN_MAX_LOOPS][32];
static char mix_names[BN_MAX_LOOPS][12];
static char mix_ids[BN_MAX_LOOPS][MK_N][32];
static char mix_labels[BN_MAX_LOOPS][MK_N][32];

static vibe_param PARAMS[P_COUNT];
static const char *GROUPS[P_COUNT];

/* One card per group name in GROUPS: PLAY, NOTES, LEVELS, PAN, SPACE, ROUTING and
 * EDIT.  LOADER is not a parameter card; loading happens on the custom Editor
 * page or through the hardware's background media scan. */
static const vibe_card CARDS[] = {
  { "PLAY",    6, "Pad, loop level, rate and fade." },
  { "NOTES",   6, "MIDI note assigned to each pad." },
  { "LEVELS",  6, "Sixteen loop strip levels." },
  { "PAN",     6, "Sixteen loop strip pans." },
  { "SPACE",   6, "Master space and echo." },
  { "ROUTING", 6, "Selected mixer strip." },
  { "EDIT",    6, "Crop markers for the selected pad." },
  { "SYNC",    6, "DAW start, beat/bar handoff and tempo following." }
};

/* ---- pages ------------------------------------------------------------------- */
enum { UI_SOUND, UI_ENV, UI_LOOP, UI_SYNC, UI_FX, UI_MIX, UI_N };
static const char *const PAGE_NAME[UI_N] = {
  "SOUND", "ENV", "LOOP", "SYNC", "FX", "MIX"
};
static const char *const F_LABELS[6] = { "PAGE", "BACK", "PLAY", "PANIC", "HELP", "SAVE" };
static const char *const K_LABELS[6] = { "SOUND", "ENV", "LOOP", "SYNC", "FX", "MIX" };
static const char *const SYNC_CHOICES[3] = { "OFF", "BEAT", "BAR" };

static const char *const HELP[] = {
  "PADS 1-16", "tap to toggle; next pad waits for loop end",
  "KEYS / MIDI", "assigned note wins, otherwise note % 16",
  "F3 / LEARN", "LOOP page: next note becomes the pad's note; elsewhere play",
  "F4 / CROP", "LOOP page: apply the marked crop; elsewhere panic",
  "F1 / ENC B", "next page",
  "F2 / ENC A", "previous page",
  "ENC A", "next / previous pad",
  "OCT - / +", "previous / next pad",
  "LOOP PAGE", "waveform, crop IN / OUT frames, pad note, pad select",
  "SYNC PAGE", "OFF / BEAT / BAR; DAW PLAY starts queued or last pad",
  "SYNC KNOBS", "sync mode, pad BPM, loop rate, pad select",
  "DATA + ENTER", "FOCUS: hold ENTER, turn DATA, press to edit",
  "HOME / F5", "this overview",
  "EDITOR", "upload, crop, assign notes, set pad BPM and DAW sync",
  "ZIP", "manifest assigns loops to pads 1-16",
  "MEDIA", "host loops and ZIPs fill empty factory pads",
  "RETURN", "close the overview, back to SOUND"
};

/* ---- control-flow state ------------------------------------------------------- */
#define C_BG      0x120C0Au
#define C_PANEL   0x241811u
#define C_PANEL2  0x36241Au
#define C_LINE    0x5A3A26u
#define C_ACC     0xFF8C1Au
#define C_GOLD    0xF2C14Eu
#define C_CREAM   0xFFF0D8u
#define C_MUTED   0xB39478u
#define C_AVO     0x9FBF63u
#define C_VIOLET  0xBE9BFFu
#define C_BLUE    0x6BB6FFu
#define C_RED     0xFF6B6Bu

static float sr = 48000.0f;
static volatile int32_t g_p[P_COUNT];
static float ui_vals[P_COUNT];
static int ui_page, help, draw_tick, shift_down;
static volatile int meter_l, meter_r;
static int pad_flash[BN_MAX_LOOPS];
static char loader_status[160];
static char status[4096];
static int status_len, status_pending;
static uint8_t wave_msg[10 + BN_WAVE_BUCKETS * 4];
static int wave_msg_len, wave_msg_pending, wave_scanning;
static int8_t hw_wave[BN_WAVE_BUCKETS * 4];  /* cropped waveform for the display */
static int hw_wave_slot = -1, hw_wave_frames, hw_wave_rate, hw_wave_ready;
static int crop_slot = -1;              /* pad the two crop markers belong to */
static int learn_slot = -1;             /* next note is assigned, not played */
/* Written by the control flow, read by the audio flow on DAW PLAY. */
static volatile int32_t last_pad_shared;

/* The LOOP page borrows F3 and F4 for note learn and crop.  Everywhere else
 * the house captions stay, and pads always play. */
static const char *f_label(int i)
{
  if (ui_page == UI_LOOP && i == 2) return "LEARN";
  if (ui_page == UI_LOOP && i == 3) return "CROP";
  return F_LABELS[i];
}

static int aget(const volatile int32_t *p) { return __atomic_load_n(p, __ATOMIC_ACQUIRE); }
static void aset(volatile int32_t *p, int v) { __atomic_store_n(p, v, __ATOMIC_RELEASE); }
static int scaled(float v) { return (int)(v * 1000.0f + (v >= 0 ? 0.5f : -0.5f)); }
static float q1000(int v) { return (float)v * 0.001f; }
static int param_i(int id) { return (int)(q1000(aget(&g_p[id])) + 0.5f); }
static float param_f(int id) { return q1000(aget(&g_p[id])); }

static void set_param(int id, float v);
static int do_crop(int slot, int start, int end);
static float edit_step(int id);
static float clamp_edit_value(int id, float v);
static void shorten(char *out, int max, const char *s);

static void def_param(int idx, const char *id, const char *name,
                      float mn, float mx, float de, const char *unit,
                      int steps, const char *const *choices, const char *group)
{
  PARAMS[idx].id = id;
  PARAMS[idx].name = name;
  PARAMS[idx].min = mn;
  PARAMS[idx].max = mx;
  PARAMS[idx].def = de;
  PARAMS[idx].unit = unit;
  PARAMS[idx].steps = steps;
  PARAMS[idx].choices = choices;
  GROUPS[idx] = group;
}

static void apply_param(int id, float v)
{
  if (id < 0 || id >= P_COUNT) return;
  if (v != v) v = PARAMS[id].def;
  if (v < PARAMS[id].min) v = PARAMS[id].min;
  if (v > PARAMS[id].max) v = PARAMS[id].max;
  if (PARAMS[id].steps > 1) {
    float span = PARAMS[id].max - PARAMS[id].min;
    int last = PARAMS[id].steps - 1;
    if (span > 0.0f && last > 0) {
      int k = (int)(0.5f + (v - PARAMS[id].min) * (float)last / span);
      if (k < 0) k = 0;
      if (k > last) k = last;
      v = PARAMS[id].min + span * (float)k / (float)last;
    }
  }
  ui_vals[id] = v;
  aset(&g_p[id], scaled(v));
  status_pending = 1;
}

static void set_param(int id, float v)
{
  apply_param(id, v);
  if (id >= 0 && id < P_COUNT) vibe_param_set(id, ui_vals[id]);
}

static void scpy(char *d, const char *s, int max)
{
  int i = 0;
  if (!d || max < 1) return;
  if (!s) { d[0] = 0; return; }
  while (s[i] && i < max - 1) { d[i] = s[i]; i++; }
  d[i] = 0;
}

static void scat(char *d, const char *s, int max)
{
  int n = 0;
  while (d[n] && n < max) n++;
  scpy(d + n, s, max - n);
}

static void loader_say(const char *s)
{
  scpy(loader_status, s, (int)sizeof loader_status);
  status_pending = 1;
}

/* ---- control -> audio toggle queue -------------------------------------------- */
#define QN 96
typedef struct { unsigned char type, a, b; } bn_q;
static volatile bn_q Q[QN];
static volatile unsigned int qw, qr;

static void post(int type, int a, int b)
{
  unsigned int w, r;
  VIBE_ACQUIRE();
  r = qr;
  w = qw;
  if (w - r < QN) {
    Q[w % QN].type = (unsigned char)type;
    Q[w % QN].a = (unsigned char)(a & 255);
    Q[w % QN].b = (unsigned char)(b & 255);
    qw = w + 1;
  }
  VIBE_RELEASE();
}

static void panic(void)
{
  int i;
  for (i = 0; i < BN_MAX_LOOPS; i++) pad_flash[i] = 0;
  post(4, 0, 0);
  loader_say("all loops stopped");
}

static void trigger_pad(int pad, int down, float vel)
{
  (void)vel;
  if (pad < 0 || pad >= BN_MAX_LOOPS) return;
  __atomic_store_n(&last_pad_shared, pad, __ATOMIC_RELEASE);
  if (down) {
    pad_flash[pad] = 6;
    post(3, pad, 0); /* audio flow toggles using its own playing state */
  }
  status_pending = 1;
}

static void toggle_pad(int pad)
{
  if (pad < 0 || pad >= BN_MAX_LOOPS) pad = param_i(P_PAD);
  __atomic_store_n(&last_pad_shared, pad, __ATOMIC_RELEASE);
  pad_flash[pad] = 6;
  post(3, pad, 0);
  status_pending = 1;
}

/* An assigned note always wins.  Notes with no assignment keep the old
 * note % 16 wrapping, so a plain keyboard still plays all sixteen pads. */
static int note_to_pad(int note)
{
  int i;
  if (note < 0 || note > 127) return -1;
  for (i = 0; i < BN_MAX_LOOPS; i++) if (param_i(P_PAD_NOTE0 + i) == note) return i;
  return note & 15;
}

/* ---- storage ------------------------------------------------------------------ */
static void store_state(void)
{
  int32_t buf[P_COUNT], i;
  for (i = 0; i < P_COUNT; i++) buf[i] = aget(&g_p[i]);
  vibe_store_write("beat-nick-state", buf, (int)sizeof buf);
}

static void load_state(void)
{
  int32_t buf[P_COUNT];
  int i, count;
  float v;
  int n = vibe_store_read("beat-nick-state", buf, (int)sizeof buf);
  if (n == (int)sizeof buf) count = P_COUNT;
  else if (n == (int)BN_STATE_V2_PARAMS * (int)sizeof(int32_t)) count = BN_STATE_V2_PARAMS;
  else if (n == (int)BN_STATE_V1_PARAMS * (int)sizeof(int32_t)) count = BN_STATE_V1_PARAMS;
  else return;
  for (i = 0; i < count; i++) {
    v = (float)buf[i] * 0.001f;
    if (v < PARAMS[i].min || v > PARAMS[i].max) return;
  }
  for (i = 0; i < count; i++) apply_param(i, (float)buf[i] * 0.001f);
}

/* ---- buttons / pages ---------------------------------------------------------- */
static void set_page(int p)
{
  if (p < 0) p = 0;
  if (p >= UI_N) p = 0;
  ui_page = p;
  status_pending = 1;
}

static void invalidate_wave(void)
{
  wave_scanning = 0;
  hw_wave_ready = 0;
  hw_wave_slot = -1;
  bn_wave_cancel();
}

/* Crop markers follow the selected pad.  A fresh pad starts at its full loop. */
static void reset_crop(int pad)
{
  int frames;
  if (pad < 0) pad = 0;
  if (pad >= BN_MAX_LOOPS) pad = BN_MAX_LOOPS - 1;
  frames = bn_loop_frames(pad);
  if (frames < 1) frames = BN_LOOP_FRAMES;
  crop_slot = pad;
  set_param(P_CROP_START, 0.0f);
  set_param(P_CROP_END, (float)frames);
  invalidate_wave();
}

static void select_pad(int pad)
{
  if (pad < 0) pad = 0;
  if (pad >= BN_MAX_LOOPS) pad = BN_MAX_LOOPS - 1;
  __atomic_store_n(&last_pad_shared, pad, __ATOMIC_RELEASE);
  set_param(P_PAD, (float)pad);
  set_param(P_MIX_SELECT, (float)(pad + 1));
  if (crop_slot != pad) reset_crop(pad);
}

/* The next note press is an assignment, not a pad trigger. */
static void learn_capture(int note)
{
  char m[96], num[24], nnum[24];
  int slot;
  if (learn_slot < 0 || note < 0 || note > 127) return;
  slot = learn_slot;
  learn_slot = -1;
  set_param(P_PAD_NOTE0 + slot, (float)note);
  scpy(m, "pad ", sizeof m);
  scat(m, vg_itoa(slot + 1, num), sizeof m);
  scat(m, " learned note ", sizeof m);
  scat(m, vg_itoa(note, nnum), sizeof m);
  loader_say(m);
  status_pending = 1;
}

static void handle_button(int id)
{
  switch (id) {
    case VB_F1: set_page((ui_page + 1) % UI_N); break;
    case VB_F2: set_page((ui_page + UI_N - 1) % UI_N); break;
    case VB_F3:
      if (ui_page == UI_LOOP) {
        int slot = param_i(P_PAD);
        char m[80], num[24];
        if (learn_slot == slot) {
          learn_slot = -1;
          loader_say("note learn cancelled");
        } else {
          learn_slot = slot;
          scpy(m, "learn: play note for pad ", sizeof m);
          scat(m, vg_itoa(slot + 1, num), sizeof m);
          loader_say(m);
        }
        status_pending = 1;
      } else toggle_pad(param_i(P_PAD));
      break;
    case VB_F4:
      if (ui_page == UI_LOOP) do_crop(param_i(P_PAD), param_i(P_CROP_START), param_i(P_CROP_END));
      else panic();
      break;
    case VB_PLAY: toggle_pad(param_i(P_PAD)); break;
    case VB_STOP: panic(); break;
    case VB_F5: case VB_HOME: help = help ? 0 : 1; break;
    case VB_F6: store_state(); loader_say("parameters saved"); break;
    case VB_RETURN: if (help) help = 0; else set_page(UI_SOUND); break;
    case VB_K1: set_page(UI_SOUND); break;
    case VB_K2: set_page(UI_ENV); break;
    case VB_K3: set_page(UI_LOOP); break;
    case VB_K4: set_page(UI_SYNC); break;
    case VB_K5: set_page(UI_FX); break;
    case VB_K6: set_page(UI_MIX); break;
    case VB_OCT_DOWN: select_pad(param_i(P_PAD) - 1); break;
    case VB_OCT_UP: select_pad(param_i(P_PAD) + 1); break;
    default: break;
  }
}

/* ---- media / ZIP / editor loading --------------------------------------------- */
enum { SC_IDLE, SC_SOURCES, SC_LIST, SC_ENTRIES, SC_READ, SC_DONE };
enum { OWN_NONE, OWN_DIRECT, OWN_ZIP, OWN_EDITOR, OWN_EDITOR_ZIP };

static char sources_buf[1024];
static char src_lines[16][64];
static int src_n, src_idx;
static char folder[VIBE_MEDIA_PATH];
static char list_buf[8192];
static char file_lines[64][160];
static int file_n, file_idx, dir_depth, parent_idx, list_resume;
static char media_path[VIBE_MEDIA_PATH];
static uint64_t media_off;
static int media_len, media_slot, scan_state, loader_busy;
static int loop_filled[BN_MAX_LOOPS];
static uint8_t *upload;
static int loader_owner, loader_slot;
static char loader_name[64];
static int editor_busy, upload_total, upload_len, upload_slot;
static char upload_name[64];

/* One crop path for the hardware LOOP page and the custom Editor.  The frame
 * range is destructive, but it still goes through the publication handshake. */
static int do_crop(int slot, int start, int end)
{
  int frames;
  char m[96], num[24], nnum[24];
  if (slot < 0 || slot >= BN_MAX_LOOPS) return -1;
  if (loader_owner || editor_busy) { loader_say("loader busy -- retry crop"); return -1; }
  frames = bn_loop_crop(slot, start, end);
  if (frames < 0) { loader_say("bad crop range"); return -1; }
  set_param(P_PAD, (float)slot);
  set_param(P_MIX_SELECT, (float)(slot + 1));
  /* The publish is still pending, so bn_loop_frames() is the OLD length.
   * Use the staged length here; the hardware and Editor both read these. */
  crop_slot = slot;
  set_param(P_CROP_START, 0.0f);
  set_param(P_CROP_END, (float)frames);
  invalidate_wave();
  scpy(m, "pad ", sizeof m);
  scat(m, vg_itoa(slot + 1, num), sizeof m);
  scat(m, " cropped to ", sizeof m);
  scat(m, vg_itoa(frames, nnum), sizeof m);
  scat(m, " frames", sizeof m);
  loader_say(m);
  return frames;
}

static const char *field(const char *l, int k)
{
  while (k-- > 0) { while (*l && *l != '\t') l++; if (*l) l++; }
  return l;
}

static int ends_with_ci(const char *s, const char *ext)
{
  int a = 0, b = 0, i;
  while (s[a]) a++;
  while (ext[b]) b++;
  if (b > a) return 0;
  for (i = 0; i < b; i++) {
    char x = s[a - b + i], y = ext[i];
    if (x >= 'A' && x <= 'Z') x = (char)(x + 32);
    if (y >= 'A' && y <= 'Z') y = (char)(y + 32);
    if (x != y) return 0;
  }
  return 1;
}

static int is_loop_file(const char *s)
{
  return ends_with_ci(s, ".wav") || ends_with_ci(s, ".mp3") ||
         ends_with_ci(s, ".flac") || ends_with_ci(s, ".aif") ||
         ends_with_ci(s, ".aiff") || ends_with_ci(s, ".rex") ||
         ends_with_ci(s, ".rx2");
}

static int is_zip_file(const char *s) { return ends_with_ci(s, ".zip"); }

static int is_loadable(const char *s) { return is_loop_file(s) || is_zip_file(s); }

static void base_name(const char *path, char *out, int max)
{
  int i = 0, last = 0;
  while (path[i]) { if (path[i] == '/' || path[i] == '\\') last = i + 1; i++; }
  scpy(out, path + last, max);
}

static int next_empty_slot(void)
{
  int i;
  for (i = 0; i < BN_MAX_LOOPS; i++) if (!loop_filled[i]) return i;
  for (i = 0; i < BN_MAX_LOOPS; i++) if (!bn_loop_valid(i)) return i;
  return -1;
}

static void loader_busy_off(void)
{
  loader_busy = 0;
  scan_state = SC_ENTRIES;
}

static void load_finished(int ok, const char *what)
{
  char m[192], num[24];
  if (ok) {
    scpy(m, "loaded ", sizeof m);
    scat(m, what, sizeof m);
    if (loader_slot >= 0 && loader_slot < BN_MAX_LOOPS && !is_zip_file(what)) {
      scat(m, " -> pad ", sizeof m);
      scat(m, vg_itoa(loader_slot + 1, num), sizeof m);
    }
  } else {
    scpy(m, "cannot load ", sizeof m);
    scat(m, what, sizeof m);
  }
  loader_say(m);
}

static void read_finish(int ok, const char *what)
{
  int owner = loader_owner, slot = media_slot;
  char name[64];
  if (what && *what) scpy(name, what, (int)sizeof name);
  else base_name(media_path, name, (int)sizeof name);
  loader_owner = OWN_NONE;
  loader_slot = -1;
  if (ok) {
    if (owner == OWN_ZIP) {
      loop_filled[0] = loop_filled[0]; /* ZIP assigns its own pads */
      scpy(name, "ZIP loops", sizeof name);
    } else if (slot >= 0 && slot < BN_MAX_LOOPS) {
      loop_filled[slot] = 1;
    }
  }
  load_finished(ok, name);
  if (loader_busy) loader_busy_off();
  else editor_busy = 0;
  media_len = 0;
}

static void start_read(const char *path, int slot)
{
  if (loader_busy || editor_busy || loader_owner || !path || !*path) return;
  if (slot < 0 || slot >= BN_MAX_LOOPS) slot = 0;
  scpy(media_path, path, (int)sizeof media_path);
  media_off = 0;
  media_len = 0;
  media_slot = slot;
  loader_busy = 1;
  scan_state = SC_READ;
  {
    char name[64], m[192];
    base_name(path, name, (int)sizeof name);
    scpy(m, "reading ", sizeof m);
    scat(m, name, sizeof m);
    loader_say(m);
  }
}

static int begin_uploaded(const char *name, int slot, int owner)
{
  char m[192];
  int r;
  if (!upload || upload_len < 32 || upload_len > bn_upload_capacity()) return -1;
  if (is_zip_file(name)) {
    r = bn_zip_begin(upload, upload_len);
    owner = OWN_EDITOR_ZIP;
    slot = -1;
  } else {
    if (slot < 0 || slot >= BN_MAX_LOOPS) return -1;
    r = bn_decode_begin(slot, name, upload, upload_len);
    owner = OWN_EDITOR;
  }
  if (r < 0) return -1;
  loader_owner = owner;
  loader_slot = slot;
  scpy(loader_name, name, (int)sizeof loader_name);
  scpy(m, "decoding ", sizeof m);
  scat(m, name, sizeof m);
  loader_say(m);
  return 0;
}

static void pump_loader(void)
{
  int r, owner;
  if (!loader_owner) return;
  owner = loader_owner;
  if (owner == OWN_ZIP || owner == OWN_EDITOR_ZIP) {
    r = bn_zip_step();
    if (!r) return;
    if (r > 0 && owner == OWN_EDITOR_ZIP && upload_len > 0)
      loop_filled[0] = loop_filled[0];
    if (owner == OWN_ZIP) read_finish(r > 0, "ZIP loops");
    else {
      char name[64];
      scpy(name, loader_name, sizeof name);
      editor_busy = 0;
      loader_owner = OWN_NONE;
      loader_slot = -1;
      load_finished(r > 0, name);
    }
    return;
  }
  r = bn_decode_step();
  if (!r) return;
  if (owner == OWN_DIRECT) {
    read_finish(r > 0, loader_name[0] ? loader_name : "loop");
    return;
  }
  {
    char name[64];
    int frames = r > 0 ? bn_decode_finish(loader_slot, loader_name) : 0;
    scpy(name, loader_name, sizeof name);
    if (frames > 0 && loader_slot >= 0 && loader_slot < BN_MAX_LOOPS)
      loop_filled[loader_slot] = 1;
    editor_busy = 0;
    loader_owner = OWN_NONE;
    loader_slot = -1;
    load_finished(frames > 0, name);
  }
}

static void source_folder(int n, char *out, int max)
{
  int k = 0;
  if (n < 0 || n >= src_n) { out[0] = 0; return; }
  while (src_lines[n][k] && src_lines[n][k] != '\t' && k < max - 1) {
    out[k] = src_lines[n][k]; k++;
  }
  out[k] = 0;
}

static void media_step(void)
{
  int r, i, slot;
  if (editor_busy || loader_owner || scan_state == SC_DONE) return;

  if (scan_state == SC_SOURCES) {
    src_n = 0;
    r = vibe_media_sources(sources_buf, (int)sizeof sources_buf - 1);
    if (r == VIBE_MEDIA_PENDING) return;
    if (r < 0) { loader_say("no media sources on this host"); scan_state = SC_DONE; return; }
    sources_buf[r] = 0;
    for (i = 0; i < (int)sizeof sources_buf && src_n < 16; ) {
      int j = i, len;
      while (sources_buf[j] && sources_buf[j] != '\n' && j < (int)sizeof sources_buf) j++;
      len = j - i;
      if (len > 63) len = 63;
      for (r = 0; r < len; r++) src_lines[src_n][r] = sources_buf[i + r];
      src_lines[src_n][len] = 0;
      src_n++;
      if (sources_buf[j]) i = j + 1; else break;
    }
    src_idx = 0;
    folder[0] = 0;
    dir_depth = 0;
    file_idx = 0;
    list_resume = 0;
    scan_state = SC_LIST;
    if (src_n) source_folder(0, folder, (int)sizeof folder);
    else { loader_say("no media sources yet"); scan_state = SC_DONE; }
    return;
  }

  if (scan_state == SC_LIST) {
    r = vibe_media_list(folder, 0, list_buf, (int)sizeof list_buf - 1);
    if (r == VIBE_MEDIA_PENDING) return;
    if (r < 0) {
      if (dir_depth > 0) {
        int n = 0;
        while (folder[n]) n++;
        while (n > 0 && folder[n - 1] != '/') n--;
        if (n > 0) folder[n - 1] = 0;
        dir_depth--;
        /* The parent is listed again, but we must carry on after the folder. */
        list_resume = 1;
      } else {
        src_idx++;
        folder[0] = 0;
        file_idx = 0;
        list_resume = 0;
      }
      if (src_idx >= src_n) { scan_state = SC_DONE; loader_say("media scan finished"); return; }
      source_folder(src_idx, folder, (int)sizeof folder);
      return;
    }
    list_buf[r] = 0;
    file_n = 0;
    for (i = 0; i < (int)sizeof list_buf && file_n < 64; ) {
      int j = i, len;
      while (list_buf[j] && list_buf[j] != '\n' && j < (int)sizeof list_buf) j++;
      len = j - i;
      if (len > 159) len = 159;
      for (r = 0; r < len; r++) file_lines[file_n][r] = list_buf[i + r];
      file_lines[file_n][len] = 0;
      file_n++;
      if (list_buf[j]) i = j + 1; else break;
    }
    if (!list_resume) file_idx = 0;
    list_resume = 0;
    scan_state = SC_ENTRIES;
    return;
  }

  if (scan_state == SC_ENTRIES) {
    while (file_idx < file_n) {
      char *line = file_lines[file_idx];
      const char *nm;
      if (line[0] == 'd') {
        int depth = 0;
        const char *p = folder;
        while (*p) { if (*p == '/') depth++; p++; }
        parent_idx = file_idx;
        file_idx++;
        if (depth >= 2) continue;
        scat(folder, "/", sizeof folder);
        nm = field(line, 2);
        scat(folder, nm, sizeof folder);
        dir_depth++;
        /* A fresh folder starts at its first entry; the parent keeps its place. */
        file_idx = 0;
        list_resume = 0;
        scan_state = SC_LIST;
        return;
      }
      if (line[0] != 'f') { file_idx++; continue; }
      {
        const char *sz = field(line, 1);
        int bytes = atoi(sz);
        if (bytes < 64 || bytes > bn_upload_capacity()) { file_idx++; continue; }
      }
      nm = field(line, 2);
      file_idx++;
      if (!is_loadable(nm)) continue;
      slot = is_zip_file(nm) ? 0 : next_empty_slot();
      if (slot < 0) {
        scan_state = SC_DONE;
        loader_say("all sixteen pads have media loops");
        return;
      }
      {
        char path[VIBE_MEDIA_PATH];
        scpy(path, folder, sizeof path);
        scat(path, "/", sizeof path);
        scat(path, nm, sizeof path);
        start_read(path, slot);
      }
      return;
    }
    if (dir_depth > 0) {
      int n = 0;
      while (folder[n]) n++;
      while (n > 0 && folder[n - 1] != '/') n--;
      if (n > 0) folder[n - 1] = 0;
      dir_depth--;
      file_idx = parent_idx + 1;
      list_resume = 1;
      scan_state = SC_LIST;
    } else {
      src_idx++;
      folder[0] = 0;
      file_idx = 0;
      list_resume = 0;
      if (src_idx >= src_n) {
        scan_state = SC_DONE;
        loader_say("media scan finished");
      } else {
        source_folder(src_idx, folder, (int)sizeof folder);
        scan_state = SC_LIST;
      }
    }
    return;
  }

  if (scan_state == SC_READ) {
    int want = bn_upload_capacity() - media_len;
    if (want > 16384) want = 16384;
    if (want < 1) { read_finish(0, "media"); return; }
    r = vibe_media_read(media_path, media_off, upload + media_len, want);
    if (r == VIBE_MEDIA_PENDING) return;
    if (r < 0) { read_finish(0, "media"); return; }
    if (r == 0) {
      char name[64];
      int owner = is_zip_file(media_path) ? OWN_ZIP : OWN_DIRECT;
      base_name(media_path, name, (int)sizeof name);
      if (begin_uploaded(name, media_slot, owner) < 0) read_finish(0, name);
      return;
    }
    media_len += r;
    media_off += (uint64_t)r;
    if (media_len >= bn_upload_capacity()) read_finish(0, "media");
  }
}

static void media_work(void)
{
  int i;
  bn_loops_publish_step();
  pump_loader();
  if (loader_owner || editor_busy) return;
  /* Two small steps per draw keep host media I/O out of the draw budget. */
  for (i = 0; i < 2; i++) {
    int s = scan_state, len = media_len, d = dir_depth, f = file_idx;
    media_step();
    if (s == scan_state && len == media_len && d == dir_depth && f == file_idx) break;
  }
}

/* ---- editor bridge ------------------------------------------------------------ */
static uint32_t le32(const uint8_t *b)
{
  return (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}

static void handle_editor(const uint8_t *b, int n)
{
  int i;
  if (!b || n < 1) return;

  if (b[0] == 0x10 && n >= 11) { /* slot, name length, size:u32le, name */
    int nl = b[2];
    if (loader_owner) { loader_say("loader busy -- retry"); return; }
    if (nl < 1) nl = 1;
    if (nl > 63) nl = 63;
    if (n < 7 + nl) return;
    upload_slot = b[1] & 15;
    upload_total = (int)le32(b + 3);
    upload_len = 0;
    editor_busy = 1;
    for (i = 0; i < nl; i++) upload_name[i] = (char)b[7 + i];
    upload_name[nl] = 0;
    if (!is_loadable(upload_name)) {
      editor_busy = 0;
      loader_say("use a loop or ZIP file");
    } else if (upload_total < 64 || upload_total > bn_upload_capacity()) {
      editor_busy = 0;
      loader_say("file too large (16 MB max)");
    } else {
      char m[128];
      scpy(m, "uploading ", sizeof m);
      scat(m, upload_name, sizeof m);
      loader_say(m);
    }
    return;
  }
  if (b[0] == 0x11 && n >= 7 && editor_busy) { /* offset:u32le + chunk */
    int off, len;
    if (loader_owner) return;
    off = (int)le32(b + 1);
    len = n - 5;
    if (off < 0 || len < 0 || off + len > bn_upload_capacity() || off + len > upload_total) {
      editor_busy = 0;
      loader_say("bad upload chunk");
      return;
    }
    for (i = 0; i < len; i++) upload[off + i] = b[5 + i];
    if (off + len > upload_len) upload_len = off + len;
    return;
  }
  if (b[0] == 0x12) {
    if (loader_owner) return;
    if (editor_busy && upload_len == upload_total && upload_len >= 64) {
      if (begin_uploaded(upload_name, upload_slot, OWN_NONE) < 0) {
        editor_busy = 0;
        loader_say("decode failed");
      }
    } else if (editor_busy) {
      editor_busy = 0;
      loader_say("incomplete upload");
    }
    status_pending = 1;
    return;
  }
  if (b[0] == 0x20) { status_pending = 1; return; }
  if (b[0] == 0x21 && n > 2) { /* slot + media path */
    char path[VIBE_MEDIA_PATH];
    int slot = b[1] & 15;
    int k = 0;
    while (k < n - 2 && k < (int)sizeof path - 1) { path[k] = (char)b[2 + k]; k++; }
    path[k] = 0;
    select_pad(slot);
    start_read(path, slot);
    return;
  }
  if (b[0] == 0x22 && n >= 2) { /* clear a deck */
    int slot = b[1] & 15;
    char m[64], num[24];
    bn_loop_clear(slot);
    loop_filled[slot] = 0;
    post(2, slot, 0);
    scpy(m, "pad ", sizeof m);
    scat(m, vg_itoa(slot + 1, num), sizeof m);
    scat(m, " cleared", sizeof m);
    loader_say(m);
    return;
  }
  if (b[0] == 0x23 && n >= 3) { /* legacy one-shot trigger */
    trigger_pad(b[1] & 15, 1, b[2] ? (float)(b[2] & 127) / 127.0f : 108.0f / 127.0f);
    post(2, b[1] & 15, 0);
    return;
  }
  if (b[0] == 0x24) { panic(); return; }
  if (b[0] == 0x25 && n >= 2) { /* request a compact waveform for one deck */
    int slot = b[1] & 15;
    invalidate_wave();
    if (loader_owner || editor_busy || bn_wave_begin(slot) < 0)
      loader_say("no published loop to edit");
    else {
      char m[64], num[24];
      wave_scanning = 1;
      scpy(m, "wave ", sizeof m);
      scat(m, vg_itoa(slot + 1, num), sizeof m);
      loader_say(m);
    }
    return;
  }
  if (b[0] == 0x26 && n >= 10) { /* crop: slot + start:u32le + end:u32le */
    int slot = b[1] & 15;
    int start = (int)le32(b + 2);
    int end = (int)le32(b + 6);
    do_crop(slot, start, end); /* also updates the hardware crop markers */
    status_pending = 1;
    return;
  }
  if (b[0] == 0x27 && n >= 2) { /* note learn: slot, or 255 to cancel */
    int slot = b[1];
    if (slot >= BN_MAX_LOOPS) {
      learn_slot = -1;
      loader_say("note learn cancelled");
    } else {
      learn_slot = slot;
      {
        char m[80], num[24];
        scpy(m, "learn: play note for pad ", sizeof m);
        scat(m, vg_itoa(slot + 1, num), sizeof m);
        loader_say(m);
      }
    }
    status_pending = 1;
    return;
  }
  if (b[0] == 0x30 && n >= 6) { /* parameter: id + q1000 int32 */
    int id = b[1];
    uint32_t bits = le32(b + 2);
    if (id >= 0 && id < P_COUNT) set_param(id, (float)((int)bits) * 0.001f);
    return;
  }
  if (b[0] == 0x40) { store_state(); loader_say("parameters saved"); return; }
  if (b[0] == 0x41) { /* rescan host media */
    scan_state = SC_SOURCES;
    src_idx = 0;
    loader_say("rescanning media");
    return;
  }
  if (b[0] == 0x50 && n >= 3) { /* toggle: pad, down, velocity (up is ignored) */
    int pad = b[1] & 15;
    int down = n >= 4 ? (b[2] ? 1 : 0) : 1;
    int vel = n >= 4 ? b[3] : b[2];
    /* A pad clicked in the Editor while LEARN is armed is a note too: the
     * host's 4 x 4 pad profile is notes 36..51, as on the MPK Mini Play. */
    if (down && learn_slot >= 0) { learn_capture(36 + pad); return; }
    select_pad(pad);
    trigger_pad(pad, down, vel ? (float)(vel & 127) / 127.0f : 108.0f / 127.0f);
    return;
  }
}

/* ---- events ------------------------------------------------------------------- */
void vibe_on_event(const vibe_event *e)
{
  int id = -1, r, pad, vel;
  r = vf_event(e, &id);
  if (r == VF_PRESS && id >= 200 && id < 200 + VB_COUNT) { handle_button(id - 200); return; }
  if (r == VF_PRESS && id >= 900 && id < 900 + BN_MAX_LOOPS) {
    select_pad(id - 900);
    toggle_pad(id - 900);
    return;
  }
  if (r == VF_CHANGED && id >= 100 && id < 100 + P_COUNT) {
    int pid = id - 100;
    if (pid == P_PAD) select_pad((int)(ui_vals[pid] + 0.5f));
    else set_param(pid, clamp_edit_value(pid, ui_vals[pid]));
    return;
  }
  if (r != VF_NO) return;

  switch (e->type) {
    case VIBE_EV_BUTTON:
      if (e->id == VB_SHIFT) shift_down = e->down ? 1 : 0;
      if (e->down) handle_button((int)e->id);
      break;
    case VIBE_EV_PAD:
      /* A controller profile turns a pad's MIDI notes into VIBE_EV_PAD.  In
       * LEARN that pad is note 36 + id, the standard 4 x 4 drum-note block. */
      if (e->down && learn_slot >= 0) { learn_capture(36 + (int)e->id); return; }
      trigger_pad((int)e->id, e->down ? 1 : 0, e->value);
      break;
    case VIBE_EV_KEY:
      /* Normally vibe_notes() turns keys into notes; accept a raw key too. */
      if (e->down && learn_slot >= 0) { learn_capture((int)e->id); return; }
      pad = note_to_pad((int)e->id);
      trigger_pad(pad, e->down ? 1 : 0, e->value);
      break;
    case VIBE_EV_NOTE:
      /* Keys, MIDI and the DAW: assigned note first, then legacy wrapping. */
      if (e->down && learn_slot >= 0) { learn_capture((int)e->id); return; }
      pad = note_to_pad((int)e->id);
      vel = (int)(e->value * 127.0f + 0.5f);
      trigger_pad(pad, e->down ? 1 : 0, (float)vel / 127.0f);
      break;
    case VIBE_EV_MIDI:
      /* vibe_notes() normally turns note-on into VIBE_EV_NOTE first.  Keep a
       * direct fallback for raw MIDI note-on if a host ever sends one here. */
      if (learn_slot >= 0 && (e->midi[0] & 0xF0) == 0x90 && e->midi[2])
        learn_capture(e->midi[1] & 127);
      break;
    case VIBE_EV_ENCODER:
      if (e->id >= VE_1 && e->id <= VE_4) {
        static const int PLAIN[UI_N][4] = {
          { P_PAD, P_LOOP_GAIN, P_LOOP_RATE, P_LOOP_FADE },
          { P_MIX_LEVEL0, P_MIX_PAN0, P_MIX_SELECT, P_VOLUME },
          { P_CROP_START, P_CROP_END, P_PAD_NOTE0, P_PAD },
          { P_SYNC, P_PAD_BPM0, P_LOOP_RATE, P_PAD },
          { P_FX_SPACE, P_FX_DELAY, P_FX_TIME, P_FX_FEEDBACK },
          { P_MIX_LEVEL0, P_MIX_PAN0, P_PAD_NOTE0, P_MIX_SELECT }
        };
        int p = PLAIN[ui_page][e->id - VE_1];
        float v;
        if ((p >= P_PAD_NOTE0 && p < P_MIX_SELECT) ||
            (p >= P_MIX_LEVEL0 && p < P_CROP_START) ||
            (p >= P_PAD_BPM0 && p < P_COUNT))
          p += param_i(P_MIX_SELECT) - 1;
        v = ui_vals[p] + e->value * edit_step(p);
        set_param(p, clamp_edit_value(p, v));
      } else if (e->id == VE_A) {
        select_pad(param_i(P_PAD) + (e->value >= 0 ? 1 : BN_MAX_LOOPS - 1));
      } else if (e->id == VE_B) {
        set_page((ui_page + (e->value >= 0 ? 1 : UI_N - 1)) % UI_N);
      }
      break;
    case VIBE_EV_PARAM:
      apply_param((int)e->id, e->value);
      if ((int)e->id == P_PAD) select_pad((int)(ui_vals[P_PAD] + 0.5f));
      break;
    case VIBE_EV_EDITOR_DATA:
      handle_editor(vibe_editor_data(), (int)e->value);
      break;
    case VIBE_EV_SAVE:
      store_state();
      break;
    case VIBE_EV_MEDIA:
      if (e->id == VIBE_MEDIA_EV_SOURCES) {
        scan_state = SC_SOURCES;
        src_idx = 0;
        media_work();
      } else if (e->id == VIBE_MEDIA_EV_READY) {
        media_work();
      } else if (e->id == VIBE_MEDIA_EV_DROPPED) {
        char path[VIBE_MEDIA_PATH];
        int drop_slot = param_i(P_PAD), x = 0, y = 0;
        while (vibe_media_dropped(path, (int)sizeof path, &drop_slot, &x, &y) > 0) {
          if (drop_slot < 0 || drop_slot >= BN_MAX_LOOPS) drop_slot = param_i(P_PAD);
          select_pad(drop_slot);
          start_read(path, drop_slot);
        }
      }
      break;
    default:
      break;
  }
}

/* ---- transport / tempo --------------------------------------------------------- */
/* A host clock is only usable when the DAW actually leads: present, playing,
 * and giving a tempo.  A stopped DAW leaves Beat Nick free-running. */
static int host_clock_active(const vibe_transport_info *t)
{
  return t && t->has && t->playing && t->bpm > 0.0f;
}

/* The recorded speed times the global rate, then followed by host BPM / the
 * pad's own BPM.  Sync OFF keeps the old free-running rate. */
static float loop_rate_for(int slot)
{
  const vibe_transport_info *t;
  float rate, bpm;
  if (slot < 0 || slot >= BN_MAX_LOOPS) slot = 0;
  rate = param_f(P_LOOP_RATE);
  if (param_i(P_SYNC) == 0) return rate;
  t = vibe_transport();
  if (!host_clock_active(t)) return rate;
  bpm = param_f(P_PAD_BPM0 + slot);
  if (bpm < 20.0f) bpm = 120.0f;
  rate *= t->bpm / bpm;
  if (rate < 0.25f) rate = 0.25f;
  if (rate > 4.0f) rate = 4.0f;
  return rate;
}

/* ---- audio -------------------------------------------------------------------- */
void vibe_on_audio(const float *in, float *out_l, float *out_r, int frames)
{
  bn_q qn;
  volatile unsigned int r;
  static float buses[BN_MAX_LOOPS][VIBE_MAX_BLOCK][2];
  bn_loop_ctrl lc;
  bn_fx_ctrl xc;
  float levels[BN_MAX_LOOPS], gl[BN_MAX_LOOPS], gr[BN_MAX_LOOPS];
  float master, peak_l = 0.0f, peak_r = 0.0f;
  static int last_transport_playing;
  int i, s, playing;
  (void)in;

  lc.gain = param_f(P_LOOP_GAIN);
  for (s = 0; s < BN_MAX_LOOPS; s++) lc.rate[s] = loop_rate_for(s);
  lc.sync = param_i(P_SYNC);
  lc.fade = param_f(P_LOOP_FADE);
  xc.space = param_f(P_FX_SPACE);
  xc.delay = param_f(P_FX_DELAY);
  xc.time = param_f(P_FX_TIME);
  xc.feedback = param_f(P_FX_FEEDBACK);
  xc.drive = param_f(P_DRIVE);

  while (1) {
    VIBE_ACQUIRE();
    r = qr;
    if (r == qw) { VIBE_RELEASE(); break; }
    qn = Q[r % QN];
    qr = r + 1;
    VIBE_RELEASE();
    if (qn.type == 1) bn_loop_fire(qn.a);
    else if (qn.type == 2) bn_loop_release(qn.a);
    else if (qn.type == 3) bn_loop_toggle(qn.a);
    else if (qn.type == 4) bn_loops_reset();
  }

  /* DAW PLAY: the host table is filled before the block.  Only the rising
   * edge starts a deck, so a held PLAY never retriggers every block. */
  playing = host_clock_active(vibe_transport()) ? 1 : 0;
  if (playing && !last_transport_playing && param_i(P_SYNC) != 0)
    bn_loop_transport_start(aget(&last_pad_shared));
  last_transport_playing = playing;

  bn_loops_render(buses, frames, &lc);

  master = param_f(P_VOLUME);
  for (s = 0; s < BN_MAX_LOOPS; s++) {
    float pan;
    levels[s] = param_f(P_MIX_LEVEL0 + s);
    pan = vd_clamp(param_f(P_MIX_PAN0 + s), -1.0f, 1.0f);
    gl[s] = vd_sqrt(0.5f * (1.0f - pan));
    gr[s] = vd_sqrt(0.5f * (1.0f + pan));
    levels[s] *= master;
  }

  for (i = 0; i < frames; i++) {
    float l = 0.0f, r = 0.0f;
    for (s = 0; s < BN_MAX_LOOPS; s++) {
      if (levels[s] == 0.0f) continue;
      l += buses[s][i][0] * levels[s] * gl[s];
      r += buses[s][i][1] * levels[s] * gr[s];
    }
    out_l[i] = l;
    out_r[i] = r;
  }
  bn_fx_render(out_l, out_r, frames, &xc);
  for (i = 0; i < frames; i++) {
    out_l[i] = vd_clamp(out_l[i], -1.0f, 1.0f);
    out_r[i] = vd_clamp(out_r[i], -1.0f, 1.0f);
    {
      float a = out_l[i] < 0.0f ? -out_l[i] : out_l[i];
      float b = out_r[i] < 0.0f ? -out_r[i] : out_r[i];
      if (a > peak_l) peak_l = a;
      if (b > peak_r) peak_r = b;
    }
  }
  if (frames > 0) {
    __atomic_store_n(&meter_l, (int)(peak_l * 1000.0f), __ATOMIC_RELEASE);
    __atomic_store_n(&meter_r, (int)(peak_r * 1000.0f), __ATOMIC_RELEASE);
  }
}

/* ---- editor status ------------------------------------------------------------ */
/* Literal JSON syntax: copied byte for byte. */
static void append_raw(const char *s)
{
  int i, len = status_len;
  if (!s) return;
  for (i = 0; s[i] && len < (int)sizeof status - 2; i++) status[len++] = s[i];
  status_len = len;
  status[len] = 0;
}

/* A string value: no quotes, backslashes or controls inside it. */
static void append_json(const char *s)
{
  int i, len = status_len;
  if (!s) return;
  for (i = 0; s[i] && len < (int)sizeof status - 2; i++) {
    char c = s[i];
    if (c == '"' || c == '\\' || (unsigned char)c < 32) c = '_';
    status[len++] = c;
  }
  status_len = len;
  status[len] = 0;
}

static void append_num(int v)
{
  char tmp[24];
  int n = status_len;
  const char *s = vg_itoa(v, tmp);
  while (*s && n < (int)sizeof status - 2) status[n++] = *s++;
  status_len = n;
  status[n] = 0;
}

static void append_float(float v)
{
  char tmp[24];
  int n = status_len;
  const char *s = vg_ftoa(v, 2, tmp);
  while (*s && n < (int)sizeof status - 2) status[n++] = *s++;
  status_len = n;
  status[n] = 0;
}

static void build_status(void)
{
  int i, q;
  status_len = 0;
  status[0] = 0;
  #define APP(s) append_raw(s)
  APP("{\"page\":\"");
  append_json(PAGE_NAME[ui_page]);
  APP("\",\"pad\":");
  append_num(param_i(P_PAD) + 1);
  APP(",\"learn\":");
  append_num(learn_slot >= 0 ? learn_slot + 1 : 0);
  APP(",\"queued\":");
  q = bn_loop_queued();
  append_num(q >= 0 ? q + 1 : 0);
  APP(",\"loader\":\"");
  append_json(loader_status);
  APP("\",\"loops\":[");
  for (i = 0; i < BN_MAX_LOOPS; i++) {
    if (i) APP(",");
    APP("{\"name\":\"");
    append_json(bn_loop_name(i));
    APP("\",\"valid\":");
    append_num(bn_loop_valid(i));
    APP(",\"frames\":");
    append_num(bn_loop_frames(i));
    APP(",\"rate\":");
    append_num(bn_loop_rate(i));
    APP(",\"playing\":");
    append_num(bn_loop_playing(i));
    APP("}");
  }
  APP("],\"levels\":[");
  for (i = 0; i < BN_MAX_LOOPS; i++) { if (i) APP(","); append_float(param_f(P_MIX_LEVEL0 + i)); }
  APP("],\"pans\":[");
  for (i = 0; i < BN_MAX_LOOPS; i++) { if (i) APP(","); append_float(param_f(P_MIX_PAN0 + i)); }
  APP("],\"crop\":[");
  append_num(param_i(P_CROP_START));
  APP(",");
  append_num(param_i(P_CROP_END));
  APP("],\"notes\":[");
  for (i = 0; i < BN_MAX_LOOPS; i++) { if (i) APP(","); append_num(param_i(P_PAD_NOTE0 + i)); }
  APP("],\"bpms\":[");
  for (i = 0; i < BN_MAX_LOOPS; i++) { if (i) APP(","); append_num(param_i(P_PAD_BPM0 + i)); }
  APP("],\"rates\":[");
  for (i = 0; i < BN_MAX_LOOPS; i++) { if (i) APP(","); append_float(loop_rate_for(i)); }
  APP("],\"sync\":\"");
  { int k = param_i(P_SYNC); if (k < 0) k = 0; if (k > 2) k = 2; append_json(SYNC_CHOICES[k]); }
  APP("\",\"transport\":{\"has\":");
  {
    const vibe_transport_info *t = vibe_transport();
    append_num(t && t->has ? 1 : 0);
    APP(",\"playing\":");
    append_num(host_clock_active(t) ? 1 : 0);
    APP(",\"bpm\":");
    append_float(t ? t->bpm : 0.0f);
    APP(",\"beat\":");
    append_float(t ? (float)t->beat : 0.0f);
    APP("}");
  }
  APP(",\"meter\":[");
  append_float((float)aget(&meter_l) * 0.001f);
  APP(",");
  append_float((float)aget(&meter_r) * 0.001f);
  APP("]}");
  #undef APP
}

/* One compact waveform message is posted from the control flow, never audio.
 * The scan itself is spread across draws inside bn_wave_step(). */
static void service_wave(void)
{
  const int8_t *data;
  uint32_t frames, rate;
  int i, slot, len, r;
  r = bn_wave_step();
  if (r < 0) { wave_scanning = 0; hw_wave_ready = 0; }
  if (r == 1) {
    slot = bn_wave_slot();
    frames = (uint32_t)bn_wave_frames();
    rate = (uint32_t)bn_wave_rate();
    data = bn_wave_data();
    for (i = 0; i < BN_WAVE_BUCKETS * 4; i++) hw_wave[i] = data[i];
    hw_wave_slot = slot;
    hw_wave_frames = (int)frames;
    hw_wave_rate = (int)rate;
    hw_wave_ready = 1;
    wave_scanning = 0;

    wave_msg[0] = 0x57;
    wave_msg[1] = (uint8_t)(slot & 15);
    for (i = 0; i < 4; i++) {
      wave_msg[2 + i] = (uint8_t)(frames >> (i * 8));
      wave_msg[6 + i] = (uint8_t)(rate >> (i * 8));
    }
    for (i = 0; i < BN_WAVE_BUCKETS * 4; i++)
      wave_msg[10 + i] = (uint8_t)data[i];
    len = 10 + BN_WAVE_BUCKETS * 4;
    wave_msg_len = len;
    wave_msg_pending = 1;
  }
  if (wave_msg_pending && vibe_editor_post(wave_msg, wave_msg_len) >= 0)
    wave_msg_pending = 0;
}

/* ---- display ------------------------------------------------------------------ */
static int page_param(int slot)
{
  int p;
  static const int PLAIN[UI_N][4] = {
    { P_PAD, P_LOOP_GAIN, P_LOOP_RATE, P_LOOP_FADE },
    { P_MIX_LEVEL0, P_MIX_PAN0, P_MIX_SELECT, P_VOLUME },
    { P_CROP_START, P_CROP_END, P_PAD_NOTE0, P_PAD },
    { P_SYNC, P_PAD_BPM0, P_LOOP_RATE, P_PAD },
    { P_FX_SPACE, P_FX_DELAY, P_FX_TIME, P_FX_FEEDBACK },
    { P_MIX_LEVEL0, P_MIX_PAN0, P_PAD_NOTE0, P_MIX_SELECT }
  };
  p = PLAIN[ui_page][slot];
  if ((p >= P_PAD_NOTE0 && p < P_MIX_SELECT) ||
      (p >= P_MIX_LEVEL0 && p < P_CROP_START) ||
      (p >= P_PAD_BPM0 && p < P_COUNT))
    p += param_i(P_MIX_SELECT) - 1;
  return p;
}

/* Crop detents follow the current loop length; a note is always one semitone. */
static float edit_step(int id)
{
  int frames;
  if (id == P_CROP_START || id == P_CROP_END) {
    frames = bn_loop_frames(param_i(P_PAD));
    if (frames > 0) {
      float step = (float)frames / 128.0f;
      return step < 1.0f ? 1.0f : step;
    }
  }
  if ((id >= P_PAD_NOTE0 && id < P_MIX_SELECT) ||
      (id >= P_PAD_BPM0 && id < P_COUNT) || PARAMS[id].steps > 1) return 1.0f;
  return (PARAMS[id].max - PARAMS[id].min) / 100.0f;
}

static float clamp_edit_value(int id, float v)
{
  int frames;
  if (v != v) return PARAMS[id].def;
  if (id == P_CROP_START || id == P_CROP_END) {
    frames = bn_loop_frames(param_i(P_PAD));
    if (frames > 0) {
      if (v < 0.0f) v = 0.0f;
      if (v > (float)frames) v = (float)frames;
    }
  }
  return v;
}

/* Start a scan for the LOOP page.  One shared scanner serves the Editor and
 * the display; a draw only asks when the current pad is not already cached. */
static void ensure_wave(int slot)
{
  int frames;
  if (slot < 0 || slot >= BN_MAX_LOOPS || !bn_loop_valid(slot)) return;
  frames = bn_loop_frames(slot);
  if (hw_wave_ready && hw_wave_slot == slot && hw_wave_frames == frames) return;
  if (wave_scanning || loader_owner || editor_busy) return;
  if (bn_wave_begin(slot) == 0) {
    wave_scanning = 1;
    hw_wave_ready = 0;
    hw_wave_slot = -1;
  }
}

static void draw_wave_editor(void)
{
  const int x = 10, y = 128, w = 460, h = 80, mid = y + h / 2;
  int pad = param_i(P_PAD), frames = bn_loop_frames(pad);
  int start = param_i(P_CROP_START), end = param_i(P_CROP_END);
  int b, x1, x2;
  char tmp[24];
  ensure_wave(pad);

  vg_round(x, y, w, h, 5, C_PANEL2);
  vg_frame(x, y, w, h, 1, C_LINE);
  vg_text("LOOP WAVEFORM", x + 8, y + 3, VG_SMALL, C_MUTED, VG_LEFT);
  shorten(tmp, (int)sizeof tmp, bn_loop_name(pad));
  vg_text(tmp, x + w - 8, y + 3, VG_SMALL, C_GOLD, VG_RIGHT);

  if (hw_wave_ready && hw_wave_slot == pad && hw_wave_frames > 0) {
    if (frames > 0) {
      x1 = x + start * w / hw_wave_frames;
      x2 = x + end * w / hw_wave_frames;
      if (x1 < x) x1 = x;
      if (x2 > x + w) x2 = x + w;
      if (x2 >= x1) vg_rect_a(x1, y + 14, x2 - x1, h - 28, C_AVO, 0.16f);
    }
    for (b = 0; b < BN_WAVE_BUCKETS; b++) {
      int px = x + b * w / BN_WAVE_BUCKETS;
      int y1 = mid - hw_wave[b * 4 + 1] * (h / 2 - 6) / 128;
      int y2 = mid - hw_wave[b * 4] * (h / 2 - 6) / 128;
      if (y1 > y2) { int q = y1; y1 = y2; y2 = q; }
      if (y2 - y1 < 1) { y1--; y2++; }
      vg_line((float)px, (float)y1, (float)px + 1.0f, (float)y2, 1.5f,
              b & 1 ? C_ACC : C_GOLD);
    }
    if (frames > 0) {
      x1 = x + start * w / hw_wave_frames;
      x2 = x + end * w / hw_wave_frames;
      if (x1 < x) x1 = x;
      if (x2 > x + w) x2 = x + w;
      vg_rect(x1, y + 12, 2, h - 24, C_ACC);
      vg_rect(x2 - 2, y + 12, 2, h - 24, C_VIOLET);
      vg_text("IN", x1 + 2, y + h - 15, VG_SMALL, C_ACC, VG_LEFT);
      vg_text("OUT", x2 - 3, y + h - 15, VG_SMALL, C_VIOLET, VG_RIGHT);
    }
  } else {
    vg_text(wave_scanning ? "SCANNING WAVEFORM" : "NO WAVEFORM",
            x + w / 2, y + h / 2 - 7, VG_MED, C_MUTED, VG_CENTER);
  }
}

/* Four compact value rows under the waveform.  Each one is a FOCUS target. */
static void draw_loop_row(int row, int id, float hi)
{
  const int y = 214 + row * 18;
  char tmp[24];
  float t;
  vg_round(10, y, 460, 16, 3, row & 1 ? C_PANEL : C_PANEL2);
  vg_text(PARAMS[id].name, 18, y + 1, VG_SMALL, C_MUTED, VG_LEFT);
  if (PARAMS[id].steps > 1) {
    int k = (int)(ui_vals[id] + 0.5f);
    if (k < 0) k = 0;
    if (k >= PARAMS[id].steps) k = PARAMS[id].steps - 1;
    vg_text(PARAMS[id].choices[k], 458, y + 1, VG_MED, C_CREAM, VG_RIGHT);
  } else {
    vg_text(vg_itoa((int)(ui_vals[id] + 0.5f), tmp), 458, y + 1, VG_BIG, C_CREAM, VG_RIGHT);
  }
  t = (hi > PARAMS[id].min) ?
      (ui_vals[id] - PARAMS[id].min) / (hi - PARAMS[id].min) : 0.0f;
  t = vd_clamp(t, 0.0f, 1.0f);
  vg_rect(18, y + 13, 440, 2, C_BG);
  vg_rect(18, y + 13, (int)(440.0f * t), 2, C_ACC);
  vf_value(100 + id, 10, y, 460, 16, &ui_vals[id], PARAMS[id].min, hi, edit_step(id));
}

static int decimals(int id)
{
  float span = PARAMS[id].max - PARAMS[id].min;
  if (span <= 3.0f) return 2;
  if (span <= 100.0f) return 1;
  return 0;
}

static void shorten(char *out, int max, const char *s)
{
  int i = 0;
  while (s[i] && i < max - 1) { out[i] = s[i]; i++; }
  out[i] = 0;
}

static void draw_pads(void)
{
  int i, queued = bn_loop_queued(), sel = param_i(P_PAD);
  char name[16];
  for (i = 0; i < BN_MAX_LOOPS; i++) {
    int col = i & 3, row = i >> 2;
    int x = 10 + col * 116, y = 52 + row * 18;
    int playing = bn_loop_playing(i);
    int valid = bn_loop_valid(i);
    uint32_t colr = playing ? C_ACC :
                    (queued == i ? C_VIOLET : (valid ? (i & 1 ? C_BLUE : C_GOLD) : C_LINE));
    vg_round(x, y, 112, 16, 3, i == sel ? C_PANEL2 : C_PANEL);
    vg_frame(x, y, 112, 16, i == sel || queued == i ? 2 : 1,
             queued == i ? C_VIOLET : (i == sel ? C_GOLD : C_LINE));
    vg_rect(x + 3, y + 3, 3, 10, pad_flash[i] > 0 || playing ? colr : 0x1C1310u);
    shorten(name, (int)sizeof name, bn_loop_name(i));
    vg_text(name, x + 10, y + 1, VG_SMALL, valid ? C_CREAM : C_MUTED, VG_LEFT);
    vg_text(vg_itoa(i + 1, name), x + 107, y + 1, VG_SMALL, colr, VG_RIGHT);
    vf_button(900 + i, x, y, 112, 16);
  }
}

void vibe_on_draw(uint16_t *fb)
{
  int i, id, ml, mr, q;
  char tmp[24];
  float t;
  vg_begin(fb);

  if (help) {
    vf_begin();
    vf_enable(0);
    vf_end(C_ACC);
    vg_controls("BEAT-NICK LOOP CONTROLS", HELP, (int)(sizeof HELP / sizeof HELP[0]) / 2);
    draw_tick++;
    bn_loops_publish_step();
    service_wave();
    if (!wave_msg_pending && status_pending &&
        vibe_editor_post((const uint8_t *)status, status_len) >= 0) status_pending = 0;
    return;
  }
  vf_enable(1);
  media_work();
  service_wave();

  vg_clear(C_BG);
  vg_rect(0, 0, 480, 46, C_PANEL);
  vg_rect(0, 45, 480, 2, C_ACC);
  vg_text("BEAT-NICK", 14, 3, VG_BIG, C_GOLD, VG_LEFT);
  vg_text("16 LOOP PADS · NO SYNTH VOICES", 16, 28, VG_SMALL, C_MUTED, VG_LEFT);
  shorten(tmp, (int)sizeof tmp, bn_loop_name(param_i(P_PAD)));
  vg_text(tmp, 270, 7, VG_BOLD, C_ACC, VG_LEFT);
  vg_text(PAGE_NAME[ui_page], 466, 7, VG_BOLD, C_CREAM, VG_RIGHT);
  q = bn_loop_queued();
  if (q >= 0) {
    char qn[16];
    scpy(tmp, "QUEUE ", sizeof tmp);
    scat(tmp, vg_itoa(q + 1, qn), sizeof tmp);
    vg_text(tmp, 466, 28, VG_SMALL, C_VIOLET, VG_RIGHT);
  } else {
    vg_text(bn_loop_playing(param_i(P_PAD)) ? "PLAYING" : "IDLE", 466, 28, VG_SMALL,
            bn_loop_playing(param_i(P_PAD)) ? C_AVO : C_MUTED, VG_RIGHT);
  }
  {
    const vibe_transport_info *t = vibe_transport();
    char ft[24];
    if (host_clock_active(t)) {
      int k = param_i(P_SYNC);
      if (k < 0) k = 0; if (k > 2) k = 2;
      scpy(tmp, "DAW ", sizeof tmp);
      scat(tmp, vg_ftoa(t->bpm, 1, ft), sizeof tmp);
      scat(tmp, " ", sizeof tmp);
      scat(tmp, SYNC_CHOICES[k], sizeof tmp);
      vg_text(tmp, 220, 28, VG_SMALL, C_AVO, VG_LEFT);
    } else {
      scpy(tmp, "FREE ", sizeof tmp);
      scat(tmp, vg_ftoa(loop_rate_for(param_i(P_PAD)), 2, ft), sizeof tmp);
      scat(tmp, "x", sizeof tmp);
      vg_text(tmp, 220, 28, VG_SMALL, C_MUTED, VG_LEFT);
    }
  }

  vf_begin();
  draw_pads();

  if (ui_page == UI_LOOP) {
    int frames = bn_loop_frames(param_i(P_PAD));
    if (frames < 1) frames = BN_LOOP_FRAMES;
    draw_wave_editor();
    for (i = 0; i < 4; i++) {
      id = page_param(i);
      draw_loop_row(i, id,
        (id == P_CROP_START || id == P_CROP_END) ? (float)frames : PARAMS[id].max);
    }
  } else {
    for (i = 0; i < 4; i++) {
      int y = 130 + i * 38;
      id = page_param(i);
      vg_round(10, y, 460, 34, 5, i & 1 ? C_PANEL : C_PANEL2);
      vg_text(PARAMS[id].name, 22, y + 2, VG_SMALL, C_MUTED, VG_LEFT);
      if (PARAMS[id].steps > 1) {
        int k = (int)(ui_vals[id] + 0.5f);
        if (k < 0) k = 0;
        if (k >= PARAMS[id].steps) k = PARAMS[id].steps - 1;
        vg_text(PARAMS[id].choices[k], 458, y + 2, VG_MED, C_CREAM, VG_RIGHT);
      } else {
        vg_text(vg_ftoa(ui_vals[id], decimals(id), tmp), 458, y + 2, VG_BIG, C_CREAM, VG_RIGHT);
      }
      t = (ui_vals[id] - PARAMS[id].min) / (PARAMS[id].max - PARAMS[id].min);
      t = vd_clamp(t, 0.0f, 1.0f);
      vg_rect(22, y + 26, 420, 5, C_BG);
      vg_rect(22, y + 26, (int)(420.0f * t), 5, C_ACC);
      vf_value(100 + id, 10, y, 460, 34, &ui_vals[id], PARAMS[id].min, PARAMS[id].max,
               edit_step(id));
    }
  }

  ml = (int)((float)aget(&meter_l) * 0.001f * 130.0f);
  mr = (int)((float)aget(&meter_r) * 0.001f * 130.0f);
  if (ml < 0) ml = 0; if (ml > 130) ml = 130;
  if (mr < 0) mr = 0; if (mr > 130) mr = 130;
  vg_text("L", 14, 274, VG_SMALL, C_MUTED, VG_LEFT);
  vg_rect(28, 276, 130, 5, C_PANEL2);
  vg_rect(28, 276, ml, 5, ml > 110 ? C_RED : C_AVO);
  vg_text("R", 170, 274, VG_SMALL, C_MUTED, VG_LEFT);
  vg_rect(184, 276, 130, 5, C_PANEL2);
  vg_rect(184, 276, mr, 5, mr > 110 ? C_RED : C_AVO);
  shorten(tmp, (int)sizeof tmp, loader_status);
  vg_text(tmp, 330, 274, VG_SMALL, C_MUTED, VG_LEFT);

  vg_rect(0, 289, 480, 2, C_ACC);
  vg_rect(0, 291, 480, 29, C_PANEL);
  for (i = 0; i < 6; i++) {
    vg_text(f_label(i), 8 + i * 79, 292, VG_SMALL, C_MUTED, VG_LEFT);
    vf_key(200 + VB_F1 + i, 4 + i * 79, 290, 76, 16);
  }
  for (i = 0; i < 6; i++) {
    vg_text(K_LABELS[i], 8 + i * 79, 306, VG_SMALL, i == ui_page ? C_GOLD : C_MUTED, VG_LEFT);
    vf_key(200 + VB_K1 + i, 4 + i * 79, 304, 76, 16);
  }
  vf_end(C_ACC);

  for (i = 0; i < BN_MAX_LOOPS; i++) {
    uint32_t col = i & 1 ? C_BLUE : C_GOLD;
    float lvl = pad_flash[i] > 0 ? (float)pad_flash[i] / 6.0f : 0.14f;
    if (pad_flash[i] <= 0 && bn_loop_playing(i)) lvl = 0.55f;
    vibe_led_pad(i, col, lvl);
    if (pad_flash[i] > 0) pad_flash[i]--;
  }
  for (i = 0; i < 6; i++) vibe_label(VB_F1 + i, f_label(i));
  for (i = 0; i < 6; i++) vibe_label(VB_K1 + i, K_LABELS[i]);
  vibe_link_page(PAGE_NAME[ui_page]);
  for (i = 0; i < 4; i++) {
    int pid = page_param(i);
    float v = (ui_vals[pid] - PARAMS[pid].min) / (PARAMS[pid].max - PARAMS[pid].min);
    vg_ftoa(vd_clamp(v, 0.0f, 1.0f), 2, tmp);
    vibe_link_encoder(VE_1 + i, PARAMS[pid].name, tmp);
  }

  draw_tick++;
  if ((draw_tick % 8) == 0 || status_pending) build_status();
  if (!wave_msg_pending && status_pending &&
      vibe_editor_post((const uint8_t *)status, status_len) >= 0) {
    status_pending = 0;
    build_status();
  }
}

/* ---- init --------------------------------------------------------------------- */
void vibe_on_init(float sample_rate)
{
  int i;
  char num[16];
  sr = sample_rate > 1000.0f ? sample_rate : 48000.0f;
  bn_loops_init(sr);
  bn_fx_init(sr);
  for (i = 0; i < BN_MAX_LOOPS; i++) bn_loop_set_factory(i);

  for (i = 0; i < BN_MAX_LOOPS; i++) {
    int k;
    scpy(pad_names[i], "PAD ", sizeof pad_names[i]);
    scat(pad_names[i], vg_itoa(i + 1, num), sizeof pad_names[i]);
    PAD_CHOICES[i] = pad_names[i];
    scpy(pad_note_ids[i], "pad_", sizeof pad_note_ids[i]);
    scat(pad_note_ids[i], num, sizeof pad_note_ids[i]);
    scat(pad_note_ids[i], "_note", sizeof pad_note_ids[i]);
    scpy(pad_note_labels[i], "Pad ", sizeof pad_note_labels[i]);
    scat(pad_note_labels[i], num, sizeof pad_note_labels[i]);
    scat(pad_note_labels[i], " note", sizeof pad_note_labels[i]);
    scpy(pad_bpm_ids[i], "pad_", sizeof pad_bpm_ids[i]);
    scat(pad_bpm_ids[i], num, sizeof pad_bpm_ids[i]);
    scat(pad_bpm_ids[i], "_bpm", sizeof pad_bpm_ids[i]);
    scpy(pad_bpm_labels[i], "Pad ", sizeof pad_bpm_labels[i]);
    scat(pad_bpm_labels[i], num, sizeof pad_bpm_labels[i]);
    scat(pad_bpm_labels[i], " BPM", sizeof pad_bpm_labels[i]);
    vg_itoa(i + 1, mix_names[i]);
    MIX_CHOICES[i] = mix_names[i];
    for (k = 0; k < MK_N; k++) {
      scpy(mix_ids[i][k], "mix_", sizeof mix_ids[i][k]);
      scat(mix_ids[i][k], mix_names[i], sizeof mix_ids[i][k]);
      if (k == MK_LEVEL) scat(mix_ids[i][k], "_level", sizeof mix_ids[i][k]);
      else               scat(mix_ids[i][k], "_pan", sizeof mix_ids[i][k]);
      scpy(mix_labels[i][k], "Loop ", sizeof mix_labels[i][k]);
      scat(mix_labels[i][k], mix_names[i], sizeof mix_labels[i][k]);
      if (k == MK_LEVEL) scat(mix_labels[i][k], " level", sizeof mix_labels[i][k]);
      else               scat(mix_labels[i][k], " pan", sizeof mix_labels[i][k]);
    }
  }

  def_param(P_VOLUME, "volume", "Master", 0.0f, 1.2f, 0.86f, "", 0, 0, "SOUND · PLAY");
  def_param(P_PAD, "pad", "Selected pad", 0, BN_MAX_LOOPS - 1, 0, "", BN_MAX_LOOPS, PAD_CHOICES, "SOUND · PLAY");
  def_param(P_LOOP_GAIN, "loop_gain", "Loop level", 0.0f, 1.5f, 0.90f, "", 0, 0, "SOUND · PLAY");
  def_param(P_LOOP_RATE, "loop_rate", "Loop rate", 0.25f, 4.0f, 1.0f, "x", 0, 0, "SOUND · PLAY");
  def_param(P_LOOP_FADE, "loop_fade", "Gate fade", 0.01f, 0.30f, 0.03f, "s", 0, 0, "SOUND · PLAY");
  def_param(P_FX_SPACE, "fx_space", "Space", 0.0f, 1.0f, 0.22f, "", 0, 0, "FX · SPACE");
  def_param(P_FX_DELAY, "fx_delay", "Echo", 0.0f, 1.0f, 0.10f, "", 0, 0, "FX · SPACE");
  def_param(P_FX_TIME, "fx_time", "Echo time", 0.02f, 0.50f, 0.22f, "s", 0, 0, "FX · SPACE");
  def_param(P_FX_FEEDBACK, "fx_feedback", "Feedback", 0.0f, 0.85f, 0.24f, "", 0, 0, "FX · SPACE");
  def_param(P_DRIVE, "drive", "Master drive", 0.0f, 1.0f, 0.08f, "", 0, 0, "FX · SPACE");
  for (i = 0; i < BN_MAX_LOOPS; i++)
    def_param(P_PAD_NOTE0 + i, pad_note_ids[i], pad_note_labels[i],
              0, 127, i, "", 0, 0, "SOUND · NOTES");
  def_param(P_MIX_SELECT, "mix_select", "Mix select", 1, BN_MAX_LOOPS, 1, "", BN_MAX_LOOPS, MIX_CHOICES, "MIX · ROUTING");

  for (i = 0; i < BN_MAX_LOOPS; i++) {
    def_param(P_MIX_LEVEL0 + i, mix_ids[i][MK_LEVEL], mix_labels[i][MK_LEVEL],
              0.0f, 1.0f, 0.82f, "", 0, 0, "MIX · LEVELS");
    def_param(P_MIX_PAN0 + i, mix_ids[i][MK_PAN], mix_labels[i][MK_PAN],
              -1.0f, 1.0f, 0.0f, "", 0, 0, "MIX · PAN");
  }
  def_param(P_CROP_START, "crop_start", "Crop in", 0, BN_LOOP_FRAMES, 0, "fr", 0, 0, "LOOP · EDIT");
  def_param(P_CROP_END, "crop_end", "Crop out", 0, BN_LOOP_FRAMES, BN_LOOP_FRAMES, "fr", 0, 0, "LOOP · EDIT");
  def_param(P_SYNC, "sync_mode", "DAW sync", 0, 2, 0, "", 3, SYNC_CHOICES, "SOUND · SYNC");
  for (i = 0; i < BN_MAX_LOOPS; i++)
    def_param(P_PAD_BPM0 + i, pad_bpm_ids[i], pad_bpm_labels[i],
              20, 400, 120, "BPM", 0, 0, "SOUND · SYNC");

  for (i = 0; i < P_COUNT; i++) {
    ui_vals[i] = PARAMS[i].def;
    aset(&g_p[i], scaled(PARAMS[i].def));
  }
  vibe_params(PARAMS, P_COUNT);
  vibe_param_groups(GROUPS);
  vibe_editor_cards(CARDS, (int)(sizeof CARDS / sizeof CARDS[0]));
  vibe_editor_accent(C_ACC);
  vibe_editor_tab_color("SOUND", C_GOLD);
  vibe_editor_tab_color("LOOP", C_AVO);
  vibe_editor_tab_color("MIX", C_BLUE);
  vibe_editor_tab_color("FX", C_VIOLET);

  vibe_editor_control(P_PAD, VIBE_CTL_MENU);
  vibe_editor_control(P_SYNC, VIBE_CTL_MENU);
  vibe_editor_control(P_MIX_SELECT, VIBE_CTL_MENU);
  vibe_editor_control(P_CROP_START, VIBE_CTL_SLIDER);
  vibe_editor_control(P_CROP_END, VIBE_CTL_SLIDER);
  for (i = 0; i < BN_MAX_LOOPS; i++)
    vibe_editor_control(P_MIX_PAN0 + i, VIBE_CTL_BIPOLAR);
  vibe_param_help(P_PAD, "Pad 1..16. Each pad has an assigned MIDI note; unassigned notes use note % 16.");
  vibe_param_help(P_LOOP_GAIN, "Level of every decoded loop before its own mixer strip.");
  vibe_param_help(P_LOOP_RATE, "Playback rate for all decks; 1.0 is the loop's recorded speed.");
  vibe_param_help(P_SYNC, "OFF: finish-first handoff. BEAT/BAR: DAW PLAY starts a deck and queues switch on the grid.");
  vibe_param_help(P_PAD_BPM0, "Pad 1's recorded BPM. With DAW sync on, its rate follows host BPM / this BPM.");
  vibe_param_help(P_PAD_NOTE0, "MIDI note for pad 1; notes without an assignment still wrap with note % 16.");
  vibe_param_help(P_CROP_START, "Crop in, in frames, for the selected pad. The LOOP page and custom Editor share it.");
  vibe_param_help(P_CROP_END, "Crop out, in frames, for the selected pad. F4 applies the marked range.");
  vibe_param_help(P_MIX_SELECT, "The selected loop strip shown on ENV and MIX pages.");
  vibe_param_help(P_FX_SPACE, "Space and echo are applied after the sixteen-strip mixer.");

  load_state();
  reset_crop(param_i(P_PAD));
  vibe_notes(VIBE_NOTES);

  upload = bn_upload_buffer();
  qw = qr = 0;
  ui_page = UI_SOUND;
  learn_slot = -1;
  __atomic_store_n(&last_pad_shared, param_i(P_PAD), __ATOMIC_RELEASE);
  help = 0;
  draw_tick = 0;
  shift_down = 0;
  loader_busy = 0;
  editor_busy = 0;
  loader_owner = OWN_NONE;
  loader_slot = -1;
  upload_len = 0;
  upload_total = 0;
  upload_slot = 0;
  upload_name[0] = 0;
  media_len = 0;
  media_off = 0;
  scan_state = SC_SOURCES;
  src_idx = 0;
  file_idx = 0;
  parent_idx = 0;
  list_resume = 0;
  folder[0] = 0;
  for (i = 0; i < BN_MAX_LOOPS; i++) { loop_filled[i] = 0; pad_flash[i] = 0; }
  __atomic_store_n(&meter_l, 0, __ATOMIC_RELEASE);
  __atomic_store_n(&meter_r, 0, __ATOMIC_RELEASE);
  scpy(loader_status, "factory loops ready · scanning media", (int)sizeof loader_status);
  vibe_media_sources(sources_buf, (int)sizeof sources_buf - 1);
  vf_mode(VF_ON_HOLD);
  vf_clicks(1);
  vf_set_focus(100 + P_PAD);
  build_status();
}

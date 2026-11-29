/* BEAT-NICK -- master space and echo. See fx.h.
 * Four damped combs, two allpasses, and a stereo echo with cross-feedback.
 * All buffers are static; the audio flow never calls the SDK.
 * SPDX-License-Identifier: Apache-2.0
 */
#include "vibe_dsp.h"
#include "fx.h"

#define COMB_N 4
#define COMB_L 4096
#define AP_L   1024
#define DEL_L  22050

static float comb[COMB_N][COMB_L];
static int comb_pos[COMB_N];
static float ap[2][AP_L];
static int ap_pos[2];
static float delay[2][DEL_L];
static int delay_pos[2];
static int comb_len[COMB_N];
static float comb_fb[COMB_N], comb_damp[COMB_N];
static float g_sr = 48000.0f;

static const int COMB_SIZE[COMB_N] = { 1557, 1617, 1737, 1831 };

void bn_fx_init(float sr)
{
  g_sr = sr > 1000.0f ? sr : 48000.0f;
  bn_fx_reset();
}

void bn_fx_reset(void)
{
  int i, j;
  for (i = 0; i < COMB_N; i++) {
    comb_pos[i] = 0;
    comb_len[i] = (int)(COMB_SIZE[i] * g_sr / 44100.0f);
    if (comb_len[i] < 64 || comb_len[i] >= COMB_L) comb_len[i] = COMB_SIZE[i];
    for (j = 0; j < COMB_L; j++) comb[i][j] = 0.0f;
  }
  for (i = 0; i < 2; i++) {
    ap_pos[i] = 0;
    for (j = 0; j < AP_L; j++) ap[i][j] = 0.0f;
    delay_pos[i] = 0;
    for (j = 0; j < DEL_L; j++) delay[i][j] = 0.0f;
  }
}

void bn_fx_render(float *l, float *r, int n, const bn_fx_ctrl *c)
{
  float space = c ? vd_clamp(c->space, 0.0f, 1.0f) : 0.0f;
  float mix = c ? vd_clamp(c->delay, 0.0f, 1.0f) : 0.0f;
  float time = c ? vd_clamp(c->time, 0.02f, 0.50f) : 0.25f;
  float fb = c ? vd_clamp(c->feedback, 0.0f, 0.85f) : 0.0f;
  float drive = c ? vd_clamp(c->drive, 0.0f, 1.0f) : 0.0f;
  int dtap = (int)(time * g_sr);
  int i, k, idx;
  float damp, g;
  if (dtap < 1) dtap = 1;
  if (dtap >= DEL_L) dtap = DEL_L - 1;
  for (k = 0; k < COMB_N; k++) {
    comb_fb[k] = 0.72f + 0.22f * space;
    comb_damp[k] = 0.30f + 0.55f * (1.0f - space);
  }
  g = 0.45f + 0.20f * space;
  damp = 0.35f + 0.45f * (1.0f - space);

  for (i = 0; i < n; i++) {
    float dl = l[i], dr = r[i], wetl = 0.0f, wetr = 0.0f;
    float rl, rr, x;
    /* stereo echo: each delay taps the opposite channel on the way back */
    idx = (delay_pos[0] - dtap + DEL_L) % DEL_L;
    wetl = delay[0][idx];
    idx = (delay_pos[1] - dtap + DEL_L) % DEL_L;
    wetr = delay[1][idx];
    delay[0][delay_pos[0]] = dl + wetr * fb;
    delay[1][delay_pos[1]] = dr + wetl * fb;
    delay_pos[0] = (delay_pos[0] + 1) % DEL_L;
    delay_pos[1] = (delay_pos[1] + 1) % DEL_L;

    /* reverb send = dry plus a little echo */
    x = 0.5f * ((dl + wetr * mix * 0.5f) + (dr + wetl * mix * 0.5f));
    rl = 0.0f;
    rr = 0.0f;
    for (k = 0; k < COMB_N; k++) {
      float y = comb[k][comb_pos[k]];
      float lp = comb[k][(comb_pos[k] - 1 + comb_len[k]) % comb_len[k]];
      lp += (y - lp) * comb_damp[k];
      comb[k][(comb_pos[k] - 1 + comb_len[k]) % comb_len[k]] = lp;
      comb[k][comb_pos[k]] = x + lp * comb_fb[k];
      comb_pos[k] = (comb_pos[k] + 1) % comb_len[k];
      if (k & 1) rr += y; else rl += y;
    }
    rl *= 0.25f; rr *= 0.25f;
    idx = ap_pos[0] % AP_L;
    x = rl - ap[0][idx] * g;
    ap[0][idx] += x * damp;
    rl = x * 0.5f + ap[0][idx] * 0.5f;
    ap_pos[0] = (ap_pos[0] + 1) % AP_L;
    idx = ap_pos[1] % AP_L;
    x = rr - ap[1][idx] * g;
    ap[1][idx] += x * damp;
    rr = x * 0.5f + ap[1][idx] * 0.5f;
    ap_pos[1] = (ap_pos[1] + 1) % AP_L;

    dl += wetl * mix + rl * space;
    dr += wetr * mix + rr * space;
    if (drive > 0.0f) {
      dl = vd_tanh(dl * (1.0f + drive * 2.0f)) / (1.0f + drive);
      dr = vd_tanh(dr * (1.0f + drive * 2.0f)) / (1.0f + drive);
    } else {
      dl = vd_clamp(dl, -1.0f, 1.0f);
      dr = vd_clamp(dr, -1.0f, 1.0f);
    }
    l[i] = dl;
    r[i] = dr;
  }
}

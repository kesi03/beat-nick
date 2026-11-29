/* BEAT-NICK -- master space and echo. Audio-flow only.
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef BN_FX_H
#define BN_FX_H

#include "vibe.h"

typedef struct {
  float space, delay, time, feedback, drive;
} bn_fx_ctrl;

void bn_fx_init(float sr);
void bn_fx_reset(void);
void bn_fx_render(float *l, float *r, int n, const bn_fx_ctrl *c);

#endif

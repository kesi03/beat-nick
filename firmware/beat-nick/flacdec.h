/* Small memory-only wrapper around dr_flac for Beat Nick.
 * SPDX-License-Identifier: Apache-2.0 (wrapper); dr_flac is public domain.
 */
#ifndef BN_FLACDEC_H
#define BN_FLACDEC_H

#include <stdint.h>

/* Opens one FLAC in memory.  Only one decoder is active at a time. */
void *bn_flac_open(const uint8_t *data, int bytes, int *channels, int *rate, int *frames);
/* Reads interleaved s32 frames (already scaled to +/-1.0 by dr_flac's 32-bit output). */
int bn_flac_read(void *handle, int frames, int32_t *pcm);
void bn_flac_close(void *handle);

#endif

/* Incremental raw-DEFLATE helper used by the ZIP loop loader.
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef BN_ZIPDEC_H
#define BN_ZIPDEC_H

#include <stdint.h>

void bn_inflate_begin(const uint8_t *src, uint32_t src_len,
                      uint8_t *dst, uint32_t dst_cap);
/* 0 = call again, 1 = stream finished, -1 = corrupt or too large.
 * *written is updated with bytes currently in dst. */
int bn_inflate_step(uint32_t *written);
uint32_t bn_inflate_written(void);

#endif

/* Incremental raw-DEFLATE reader for Beat Nick ZIP loops.
 *
 * miniz's tinfl is public domain (see vendor/miniz_common.h).  The whole
 * decompressor state is static: one archive entry is inflated at a time, in
 * small slices so vibe_on_draw never stalls.
 *
 * SPDX-License-Identifier: Apache-2.0 (this file); miniz is Unlicense.
 */
#include "zipdec.h"
#include "vendor/miniz.h"

#define BN_INFLATE_CHUNK 8192

static tinfl_decompressor inflater;
static const uint8_t *z_src;
static uint8_t *z_dst;
static uint32_t z_src_len, z_src_pos, z_cap, z_written;
static int z_done, z_error;

void bn_inflate_begin(const uint8_t *src, uint32_t src_len,
                      uint8_t *dst, uint32_t dst_cap)
{
  tinfl_init(&inflater);
  z_src = src;
  z_src_len = src_len;
  z_src_pos = 0;
  z_dst = dst;
  z_cap = dst_cap;
  z_written = 0;
  z_done = 0;
  z_error = 0;
}

uint32_t bn_inflate_written(void) { return z_written; }

int bn_inflate_step(uint32_t *written)
{
  size_t in_left, out_chunk;
  tinfl_status st;
  if (written) *written = z_written;
  if (z_error) return -1;
  if (z_done) return 1;
  if (!z_src || !z_dst || z_written >= z_cap) { z_error = 1; return -1; }

  in_left = z_src_len > z_src_pos ? (size_t)(z_src_len - z_src_pos) : 0;
  out_chunk = z_cap - z_written;
  if (out_chunk > BN_INFLATE_CHUNK) out_chunk = BN_INFLATE_CHUNK;

  st = tinfl_decompress(&inflater, z_src + z_src_pos, &in_left,
                        z_dst, z_dst + z_written, &out_chunk,
                        TINFL_FLAG_HAS_MORE_INPUT |
                        TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF);
  z_src_pos += (uint32_t)((z_src_len - z_src_pos) - in_left);
  z_written += (uint32_t)out_chunk;
  if (written) *written = z_written;

  if (st == TINFL_STATUS_DONE) { z_done = 1; return 1; }
  if (st == TINFL_STATUS_HAS_MORE_OUTPUT) {
    if (z_written >= z_cap) { z_error = 1; return -1; }
    return 0;
  }
  if (st == TINFL_STATUS_NEEDS_MORE_INPUT) {
    if (z_src_pos >= z_src_len) { z_error = 1; return -1; }
    return 0;
  }
  z_error = 1;
  return -1;
}

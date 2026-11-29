/* Memory-only dr_flac glue.  dr_flac normally wants malloc/free and stdio;
 * this file gives it a tiny bump allocator and three stream callbacks instead.
 *
 * SPDX-License-Identifier: Apache-2.0 (this file); dr_flac.h is public domain.
 */
#include <stddef.h>
#include "flacdec.h"

#define DR_FLAC_IMPLEMENTATION
#define DR_FLAC_NO_STDIO
#define DR_FLAC_NO_OGG
#define DR_FLAC_NO_SIMD
#define DR_FLAC_NO_WCHAR
#define DR_FLAC_BUFFER_SIZE 4096
#define DRFLAC_ASSERT(x) ((void)0)

/* Freestanding allocation: one static arena, no imports. */
#define BN_FLAC_ARENA_BYTES (2 * 1024 * 1024)
static uint8_t flac_arena[BN_FLAC_ARENA_BYTES];
static size_t flac_used;

typedef struct { uint32_t size, magic; } bn_flac_hdr;
#define BN_FLAC_MAGIC 0x424E464Cu /* "BNFL" */

static void *bn_flac_alloc_default(size_t sz)
{
  size_t pad, head;
  uint8_t *p;
  bn_flac_hdr *h;
  if (sz == 0) sz = 1;
  pad = (sz + 15u) & ~(size_t)15u;
  head = (size_t)((uint8_t *)flac_arena + flac_used - (uint8_t *)flac_arena);
  head = (head + 15u) & ~(size_t)15u;
  if (head + sizeof(bn_flac_hdr) + pad > BN_FLAC_ARENA_BYTES) return NULL;
  h = (bn_flac_hdr *)(flac_arena + head);
  h->size = (uint32_t)pad;
  h->magic = BN_FLAC_MAGIC;
  p = (uint8_t *)(h + 1);
  flac_used = head + sizeof(bn_flac_hdr) + pad;
  return p;
}

static void *bn_flac_realloc_default(void *p, size_t sz)
{
  bn_flac_hdr *h;
  size_t old, pad, base;
  void *q;
  if (!p) return bn_flac_alloc_default(sz);
  h = (bn_flac_hdr *)((uint8_t *)p - sizeof(bn_flac_hdr));
  if (h->magic != BN_FLAC_MAGIC) return NULL;
  old = h->size;
  pad = (sz + 15u) & ~(size_t)15u;
  base = (size_t)((uint8_t *)h - flac_arena);
  /* The last allocation can simply grow or shrink. */
  if (base + sizeof(bn_flac_hdr) + old == flac_used &&
      base + sizeof(bn_flac_hdr) + pad <= BN_FLAC_ARENA_BYTES) {
    h->size = (uint32_t)pad;
    flac_used = base + sizeof(bn_flac_hdr) + pad;
    return p;
  }
  q = bn_flac_alloc_default(sz);
  if (!q) return NULL;
  {
    size_t n = old < sz ? old : sz;
    uint8_t *d = (uint8_t *)q, *s = (uint8_t *)p;
    while (n--) *d++ = *s++;
  }
  return q;
}

#define DRFLAC_MALLOC(sz) bn_flac_alloc_default(sz)
#define DRFLAC_REALLOC(p, sz) bn_flac_realloc_default((p), (sz))
#define DRFLAC_FREE(p) ((void)0)

#include "vendor/dr_flac.h"

typedef struct {
  const uint8_t *data;
  size_t len, pos;
} bn_flac_stream;

static size_t bn_flac_on_read(void *user, void *out, size_t bytes)
{
  bn_flac_stream *s = (bn_flac_stream *)user;
  size_t n;
  if (!s || !out) return 0;
  n = s->len - s->pos;
  if (n > bytes) n = bytes;
  memcpy(out, s->data + s->pos, n);
  s->pos += n;
  return n;
}

static drflac_bool32 bn_flac_on_seek(void *user, int offset, drflac_seek_origin origin)
{
  bn_flac_stream *s = (bn_flac_stream *)user;
  int64_t at;
  if (!s) return DRFLAC_FALSE;
  if (origin == DRFLAC_SEEK_SET) at = offset;
  else if (origin == DRFLAC_SEEK_CUR) at = (int64_t)s->pos + offset;
  else at = (int64_t)s->len + offset;
  if (at < 0 || (uint64_t)at > s->len) return DRFLAC_FALSE;
  s->pos = (size_t)at;
  return DRFLAC_TRUE;
}

static drflac_bool32 bn_flac_on_tell(void *user, drflac_int64 *cursor)
{
  bn_flac_stream *s = (bn_flac_stream *)user;
  if (!s || !cursor) return DRFLAC_FALSE;
  *cursor = (drflac_int64)s->pos;
  return DRFLAC_TRUE;
}

void *bn_flac_open(const uint8_t *data, int bytes, int *channels, int *rate, int *frames)
{
  bn_flac_stream stream;
  drflac *f;
  if (!data || bytes < 64) return NULL;
  stream.data = data;
  stream.len = (size_t)bytes;
  stream.pos = 0;
  flac_used = 0;
  f = drflac_open(bn_flac_on_read, bn_flac_on_seek, bn_flac_on_tell, &stream, NULL);
  if (!f) return NULL;
  if (channels) *channels = (int)f->channels;
  if (rate) *rate = (int)f->sampleRate;
  if (frames) *frames = (int)f->totalPCMFrameCount;
  return f;
}

int bn_flac_read(void *handle, int frames, int32_t *pcm)
{
  drflac *f = (drflac *)handle;
  if (!f || frames < 1 || !pcm) return 0;
  return (int)drflac_read_pcm_frames_s32(f, (drflac_uint64)frames, pcm);
}

void bn_flac_close(void *handle)
{
  if (!handle) return;
  drflac_close((drflac *)handle);
}

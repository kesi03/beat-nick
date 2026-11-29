/* Freestanding assert shim for vendored decoders.  VIBE FM firmwares do not
 * abort; the decoders check their own return values instead. */
#ifndef BN_FREESTANDING_ASSERT_H
#define BN_FREESTANDING_ASSERT_H
#define assert(x) ((void)0)
#endif

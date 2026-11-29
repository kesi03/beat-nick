/* Minimal freestanding shim for the vendored minimp3 decoder.
 * Beat Nick does not allocate memory; minimp3 only needs the header to exist.
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef BN_FREESTANDING_STDLIB_H
#define BN_FREESTANDING_STDLIB_H
/* Provided by the VIBE FM SDK (vibe_sdk.c). */
long strtol(const char *s, char **end, int base);
long atol(const char *s);
int atoi(const char *s);
#endif

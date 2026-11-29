/* Minimal freestanding shim: VIBE FM already provides these in vibe_sdk.c.
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef BN_FREESTANDING_STRING_H
#define BN_FREESTANDING_STRING_H
#include <stddef.h>
void *memcpy(void *d, const void *s, size_t n);
void *memmove(void *d, const void *s, size_t n);
void *memset(void *d, int c, size_t n);
int memcmp(const void *x, const void *y, size_t n);
size_t strlen(const char *s);
#endif

/* Minimal miniz entry point for Beat Nick: raw DEFLATE inflate only.
 * Everything else (malloc, stdio, deflate, ZIP helpers) is compiled out.
 * SPDX-License-Identifier: Unlicense (miniz), Apache-2.0 (this shim).
 */
#ifndef BN_MINIZ_H
#define BN_MINIZ_H

#define MINIZ_NO_STDIO
#define MINIZ_NO_MALLOC
#define MINIZ_NO_DEFLATE_APIS
#define MINIZ_NO_ARCHIVE_APIS
#define MINIZ_NO_TIME
#define MINIZ_EXPORT

#include "miniz_common.h"
#include "miniz_tinfl.h"

#endif

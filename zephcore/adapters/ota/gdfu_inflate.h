/*
 * SPDX-License-Identifier: MIT
 * GDFU target: inflate a zlib stream piece by piece, with the inflater in the
 * chip's ROM (miniz).
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <miniz.h>

#ifdef __cplusplus
extern "C" {
#endif

struct gdfu_inflate {
	tinfl_decompressor state;
	uint32_t produced;
	uint32_t delivered;
	bool done;                           /* the stream ended and its checksum matched */
	uint8_t window[TINFL_LZ_DICT_SIZE];
};

/* Takes the output in order, in multiples of 4 bytes; 0 or -errno. */
typedef int (*gdfu_inflate_sink)(void *ctx, const uint8_t *data, uint32_t len);

/* Whether data starts a zlib stream. */
bool gdfu_inflate_match(const uint8_t *data, size_t len);

void gdfu_inflate_init(struct gdfu_inflate *z);

/* Inflate the next len bytes into sink. The last word is padded with 0xFF.
 * -EBADMSG for a corrupt stream, or what sink returned. */
int gdfu_inflate_feed(struct gdfu_inflate *z, const uint8_t *in, size_t len,
		      gdfu_inflate_sink sink, void *ctx);

#ifdef __cplusplus
}
#endif

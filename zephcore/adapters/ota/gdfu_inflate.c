/*
 * SPDX-License-Identifier: MIT
 * GDFU target: streaming inflate. See gdfu_inflate.h.
 */

#include "gdfu_inflate.h"

#include <errno.h>

#include <zephyr/sys/byteorder.h>

bool gdfu_inflate_match(const uint8_t *data, size_t len)
{
	return len >= 2 && (data[0] & 0x0F) == 8 && (sys_get_be16(data) % 31) == 0;
}

void gdfu_inflate_init(struct gdfu_inflate *z)
{
	tinfl_init(&z->state);
	z->produced = 0;
	z->delivered = 0;
	z->done = false;
}

int gdfu_inflate_feed(struct gdfu_inflate *z, const uint8_t *in, size_t len,
		      gdfu_inflate_sink sink, void *ctx)
{
	tinfl_status status = TINFL_STATUS_NEEDS_MORE_INPUT;

	while (!z->done && (len > 0 || status == TINFL_STATUS_HAS_MORE_OUTPUT)) {
		uint32_t pos = z->produced % sizeof(z->window);
		size_t used = len;
		size_t made = sizeof(z->window) - pos;
		uint32_t ready;

		status = tinfl_decompress(&z->state, in, &used, z->window, &z->window[pos], &made,
					  TINFL_FLAG_PARSE_ZLIB_HEADER | TINFL_FLAG_HAS_MORE_INPUT);
		if (status < TINFL_STATUS_DONE) {
			return -EBADMSG;
		}
		in += used;
		len -= used;
		z->produced += made;
		if (status == TINFL_STATUS_DONE) {
			z->done = true;
			while ((z->produced % 4) != 0) {
				z->window[z->produced++ % sizeof(z->window)] = 0xFF;
			}
		}

		/* The window's size is a multiple of 4 and output stops at its
		 * end, so what is ready never wraps. */
		ready = (z->produced - z->delivered) & ~3U;
		if (ready > 0) {
			int ret = sink(ctx, &z->window[z->delivered % sizeof(z->window)], ready);

			if (ret != 0) {
				return ret;
			}
			z->delivered += ready;
		}
	}

	return 0;
}

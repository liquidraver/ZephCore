#pragma once
#include <stddef.h>
#include <stdint.h>
/* Stands in for the ESP32 ROM's miniz: the same streaming interface, for zlib
 * streams made of stored blocks only. */
#define TINFL_LZ_DICT_SIZE 32768
enum { TINFL_FLAG_PARSE_ZLIB_HEADER = 1, TINFL_FLAG_HAS_MORE_INPUT = 2 };
typedef enum {
	TINFL_STATUS_ADLER32_MISMATCH = -2,
	TINFL_STATUS_FAILED = -1,
	TINFL_STATUS_DONE = 0,
	TINFL_STATUS_NEEDS_MORE_INPUT = 1,
	TINFL_STATUS_HAS_MORE_OUTPUT = 2
} tinfl_status;
typedef struct {
	uint32_t m_state, have, last, left, a, b;   /* m_state 0 header, 1 block, 2 copy, 3 checksum */
	uint8_t head[5];
} tinfl_decompressor;
#define tinfl_init(r) do { (r)->m_state = 0; } while (0)

static inline tinfl_status tinfl_decompress(tinfl_decompressor *r, const uint8_t *in, size_t *in_len,
					    uint8_t *start, uint8_t *out, size_t *out_len, uint32_t flags)
{
	size_t in_max = *in_len, out_max = *out_len;

	(void)start;
	(void)flags;
	*in_len = *out_len = 0;
	if (r->m_state == 0) {
		r->m_state = 10;
		r->have = r->b = 0;
		r->a = 1;
	}
	for (;;) {
		if (r->m_state == 2 && r->left == 0) {
			r->m_state = r->last ? 3 : 1;
			r->have = 0;
		}
		if (r->m_state == 2 && *out_len == out_max) return TINFL_STATUS_HAS_MORE_OUTPUT;
		if (*in_len == in_max) return TINFL_STATUS_NEEDS_MORE_INPUT;
		uint8_t c = in[(*in_len)++];
		if (r->m_state == 2) {
			out[(*out_len)++] = c;
			r->a = (r->a + c) % 65521;
			r->b = (r->b + r->a) % 65521;
			r->left--;
			continue;
		}
		r->head[r->have++] = c;
		if (r->m_state == 10 && r->have == 2) {
			r->m_state = 1;
			r->have = 0;
		} else if (r->m_state == 1 && r->have == 5) {
			r->last = r->head[0];
			r->left = r->head[1] | r->head[2] << 8;
			if (r->head[0] > 1 || (r->left ^ 0xFFFF) != (uint32_t)(r->head[3] | r->head[4] << 8)) return TINFL_STATUS_FAILED;
			r->m_state = 2;
		} else if (r->m_state == 3 && r->have == 4) {
			uint32_t sum = (uint32_t)r->head[0] << 24 | r->head[1] << 16 | r->head[2] << 8 | r->head[3];
			return sum == (r->b << 16 | r->a) ? TINFL_STATUS_DONE : TINFL_STATUS_ADLER32_MISMATCH;
		}
	}
}

#pragma once
/* Host stand-in for <zephyr/sys/crc.h>: only what production code calls,
 * the CRC-32 implemented in support/crc32_ieee.c. */
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

uint32_t crc32_ieee(const uint8_t *data, size_t len);
uint32_t crc32_ieee_update(uint32_t crc, const uint8_t *data, size_t len);

/* Bit by bit */
static inline uint16_t crc16_itu_t(uint16_t crc, const uint8_t *data, size_t len)
{
	while (len--) {
		crc = (uint16_t)(crc ^ (*data++ << 8));
		for (int i = 0; i < 8; i++) {
			crc = (uint16_t)((crc << 1) ^ ((crc & 0x8000) ? 0x1021 : 0));
		}
	}
	return crc;
}

#ifdef __cplusplus
}
#endif

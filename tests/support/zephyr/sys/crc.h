#pragma once
/* Host stand-in for <zephyr/sys/crc.h>: only what production code calls,
 * implemented in support/crc32_ieee.c. */
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

uint32_t crc32_ieee(const uint8_t *data, size_t len);
uint32_t crc32_ieee_update(uint32_t crc, const uint8_t *data, size_t len);

#ifdef __cplusplus
}
#endif

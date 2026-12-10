/*
 * SPDX-License-Identifier: MIT
 * GDFU GFSK radio for the proxy: the SX126x on DT_ALIAS(lora0), driven directly
 * over its SPI bus while the LoRa driver is idle (proxy mode runs before the
 * mesh starts and leaves by reboot). Settings follow the GDFU bootloader HAL
 * (MIT, Copyright (c) 2026 Joao Brazio; see LICENSE-GDFU-MIT.txt).
 */
#ifndef GDFU_RADIO_H
#define GDFU_RADIO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

uint32_t gdfu_radio_profile_freq(uint8_t profile);
bool gdfu_radio_begin(uint8_t profile, uint8_t tx_dbm);
bool gdfu_radio_set_tx_power(uint8_t dbm);
bool gdfu_radio_send(const uint8_t *buf, size_t len, uint32_t timeout_ms);
bool gdfu_radio_recv(uint8_t *buf, size_t cap, size_t *out_len, int8_t *rssi,
		     uint32_t timeout_ms);
void gdfu_radio_standby(void);

#ifdef __cplusplus
}
#endif

#endif /* GDFU_RADIO_H */

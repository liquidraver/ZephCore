/*
 * SPDX-License-Identifier: MIT
 *
 * Radiacode dose-rate meter over BLE (CONFIG_ZEPHCORE_RADIACODE, servers).
 * A read is scan (first Radiacode seen, address kept), connect, three
 * requests, disconnect. Off by default; reads on its duty period and on
 * request. BLE callbacks and timers only post the event; everything else runs
 * in radiacode_process() on the main thread. LLD 10 (Radiacode).
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "radiacode_proto.h"

#ifdef __cplusplus
extern "C" {
#endif

#define RADIACODE_RSSI_NONE  127

struct radiacode_reading {
	int64_t at_ms;              /* k_uptime_get() of the read */
	int8_t rssi;                /* dBm on the connection, RADIACODE_RSSI_NONE if unread */
	struct rc_realtime rt;
	bool has_temp;
	float temp_c;
	bool has_rare;              /* battery and accumulated dose, sent rarely */
	struct rc_rare rare;
	int64_t rare_at_ms;
};

typedef void (*radiacode_event_cb_t)(void);

/* Boot: enable Bluetooth; cb posts the main loop's event. 0 on success. */
int radiacode_init(radiacode_event_cb_t cb);

/* Main thread, on the event. */
void radiacode_process(void);

/* Main thread. On: a read now, then every duty seconds (0 = on request only;
 * clamped by rc_clamp_duty()). */
void radiacode_set_enabled(bool on);
bool radiacode_is_enabled(void);
void radiacode_set_duty(uint32_t seconds);

/* Main thread: a fresh read, unless one started less than RC_DUTY_MIN_S ago,
 * one is under way or the reader is off. True if one was queued. */
bool radiacode_request_read(void);

/* The last good read; false before the first one. Main thread. */
bool radiacode_get(struct radiacode_reading *out);

/* True while a read is under way; the last failure, "" if the last read was
 * good. Main thread. */
bool radiacode_busy(void);
const char *radiacode_last_error(void);

#ifdef __cplusplus
}
#endif

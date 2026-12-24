/*
 * ZephCore - apply persisted prefs to hardware at boot
 * Copyright (c) 2025 ZephCore
 * SPDX-License-Identifier: MIT
 *
 * Shared by the mains of every role.  Header-only so it
 * logs under the including file's log module.
 */

#ifndef ZEPHCORE_BOOT_PREFS_H
#define ZEPHCORE_BOOT_PREFS_H

#include <zephyr/logging/log.h>
#include <helpers/NodePrefs.h>
#include "led_gate.h"
#include "ZephyrGPSManager.h"

/* What the role uses the GPS for. */
enum boot_gps {
	BOOT_GPS_UNUSED,    /* the main parks it */
	BOOT_GPS_POSITION,  /* companion: the position follows the GPS */
	BOOT_GPS_TIME_SYNC, /* servers: the clock; the position is configured */
};

/* Push the prefs that drive hardware directly (LED gate, GPS duty) into their
 * managers. Call after loadPrefs(), after ui_init() and after the GPS
 * callbacks are registered. */
static inline void apply_boot_prefs(const NodePrefs *p, enum boot_gps gps)
{
	bool leds_off = p->leds_disabled != 0;

	zephcore_leds_set_disabled(leds_off);
	zephcore_leds_set_radio_mode(p->leds_radio_mode);
	zephcore_leds_set_hb_mode(p->leds_hb_mode);
	zephcore_led_set_brightness_pct(p->led_brightness);
	LOG_INF("LEDs: %s (from prefs)", leds_off ? "disabled" : "enabled");

	if (gps != BOOT_GPS_UNUSED && gps_is_available()) {
#ifdef CONFIG_ZEPHCORE_GPS_GUARD
		gps_guard_set_enabled(p->gps_guard != 0);
		if (p->gps_fence >= 0) {
			gps_guard_set_fence((uint32_t)p->gps_fence);
		}
		/* The fence is around the configured position; a companion's follows the GPS. */
		if (gps == BOOT_GPS_TIME_SYNC) {
			gps_guard_set_reference(p->node_lat, p->node_lon);
		}
#endif
		if (p->gps_first_fix >= 0) {
			gps_set_first_fix_timeout_sec((uint32_t)p->gps_first_fix);
		}
		gps_set_poll_interval_sec(p->gps_interval);
		gps_set_standby_max_sec(p->gps_standby_max);
		if (gps == BOOT_GPS_TIME_SYNC) {
			gps_set_repeater_mode(true);
		}
		if (p->gps_enabled) {
			gps_enable(true);
		} else {
			gps_ensure_power_state(false);
		}
	}
}

#endif /* ZEPHCORE_BOOT_PREFS_H */

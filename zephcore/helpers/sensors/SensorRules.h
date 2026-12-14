/*
 * SPDX-License-Identifier: MIT
 * ZephCore - the sensor role's configuration: alert rules, recorded series and
 * the read interval, set over the CLI and saved as one small file. Pure logic
 * (no Zephyr, no mesh), so it is host-tested (tests/unit/sensor_rules_tests.cpp).
 * devdocs/SENSOR_ROLE_PLAN.md (I3, I4, I6).
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

#if defined(CONFIG_ZEPHCORE_SENSOR_MAX_RULES)
#define SENSOR_MAX_RULES CONFIG_ZEPHCORE_SENSOR_MAX_RULES
#else
#define SENSOR_MAX_RULES 4
#endif
#if defined(CONFIG_ZEPHCORE_SENSOR_MAX_SERIES)
#define SENSOR_MAX_SERIES CONFIG_ZEPHCORE_SENSOR_MAX_SERIES
#else
#define SENSOR_MAX_SERIES 4
#endif
#if defined(CONFIG_ZEPHCORE_SENSOR_SERIES_SLOTS)
#define SENSOR_SERIES_SLOTS CONFIG_ZEPHCORE_SENSOR_SERIES_SLOTS
#else
#define SENSOR_SERIES_SLOTS 576
#endif

#define SENSOR_RULE_TEXT_MAX      40
#define SENSOR_READ_INTERVAL_MIN  10
#define SENSOR_READ_INTERVAL_MAX  86400
#define SENSOR_RULES_BLOB_MAX     (7 + SENSOR_MAX_RULES * (13 + SENSOR_RULE_TEXT_MAX) + SENSOR_MAX_SERIES * 8)

/* An alert on one telemetry value (LPP channel + type). It goes active when the
 * value passes `threshold` (below it, or above it with `above`) and inactive
 * only once it is back past `clear`, so a value hovering at the threshold does
 * not re-alert on every read. */
struct SensorRule {
	uint8_t channel;
	uint8_t lpp_type;
	uint8_t above;
	uint8_t high_pri;
	float threshold;
	float clear;
	char text[SENSOR_RULE_TEXT_MAX + 1];
};

/* A recorded series: one telemetry value every interval_secs, `slots` deep. */
struct SensorSeriesCfg {
	uint8_t channel;
	uint8_t lpp_type;
	uint16_t slots;
	uint32_t interval_secs;
};

class SensorRules {
public:
	SensorRule rules[SENSOR_MAX_RULES];
	uint8_t num_rules;
	SensorSeriesCfg series[SENSOR_MAX_SERIES];
	uint8_t num_series;
	uint32_t read_interval_secs;

	SensorRules() { setDefaults(); }

	/* Upstream simple_sensor's demo: battery low (3.6 V) and critical (3.4 V),
	 * each clearing 0.1 V higher, and the battery every 5 min for 24 h. */
	void setDefaults();

	/* Hysteresis state of rule i after a read: value present or not (absent
	 * leaves the state as it is). Returns the new state. */
	bool update(int i, bool have, float value);
	bool isActive(int i) const { return i >= 0 && i < num_rules && active[i]; }
	void resetStates();

	/* The CLI: `alert ...`, `series ...`, `get/set sensor.interval`. True if
	 * the command was one of these; *changed when the configuration changed
	 * (the caller saves it and rebuilds its series and alert state). */
	bool handleCommand(const char *command, char *reply, size_t cap, bool *changed);

	size_t save(uint8_t *buf, size_t cap) const;
	bool load(const uint8_t *buf, size_t len);

	int slotsUsed() const;
	static int typeFromName(const char *name);
	static const char *typeName(uint8_t lpp_type);

private:
	bool active[SENSOR_MAX_RULES];
};

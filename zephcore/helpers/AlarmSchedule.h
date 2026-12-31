/*
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <stdint.h>

namespace alarm_clock {
constexpr uint8_t ONCE = 0x00, DAILY = 0x7F, WEEKDAYS = 0x3E, WEEKENDS = 0x41;
constexpr uint32_t VALID_TIME = 1735689600; // 1 Jan 2025, like the UI clock
constexpr uint32_t CATCHUP_SEC = 6 * 3600;

inline uint32_t nextFire(uint32_t now, int16_t tz_min, uint8_t hour,
		uint8_t minute, uint8_t repeat)
{
	if (now <= VALID_TIME || hour >= 24 || minute >= 60) return 0;
	const int64_t offset = (int64_t)tz_min * 60;
	const int64_t day = ((int64_t)now + offset) / 86400;
	const int64_t tod = hour * 3600 + minute * 60;
	const uint8_t mask = repeat ? repeat : DAILY;
	for (int i = 0; i <= 7; ++i) {
		const int wday = (day + i + 4) % 7; // Unix epoch was Thursday
		const int64_t utc = (day + i) * 86400 + tod - offset;
		if ((mask & (1 << wday)) && utc > now && utc <= UINT32_MAX) {
			return (uint32_t)utc;
		}
	}
	return 0;
}

inline bool due(uint32_t now, uint32_t target)
{
	return target && now >= target && now - target < CATCHUP_SEC;
}

inline void stepDigit(uint8_t &hour, uint8_t &minute, uint8_t digit, int dir)
{
	uint8_t &value = digit < 2 ? hour : minute;
	int tens = value / 10, units = value % 10;
	if (digit % 2 == 0) {
		const int count = digit == 0 ? 3 : 6;
		tens = (tens + dir + count) % count;
		if (digit == 0 && tens == 2 && units > 3) units = 3;
	} else {
		const int count = digit == 1 && tens == 2 ? 4 : 10;
		units = (units + dir + count) % count;
	}
	value = tens * 10 + units;
}
} // namespace alarm_clock

#include "test.h"
#include <helpers/AlarmSchedule.h>

using namespace alarm_clock;

TEST(alarmDaily, "alarm-daily", "Daily and once schedule strictly in the future") {
	const uint32_t midnight = 1766966400; // Monday 29 Dec 2025 UTC
	CHECK(nextFire(midnight + 6 * 3600, 0, 7, 0, ONCE) == midnight + 7 * 3600);
	CHECK(nextFire(midnight + 7 * 3600, 0, 7, 0, DAILY) == midnight + 31 * 3600);
	CHECK(nextFire(1000, 0, 7, 0, DAILY) == 0);
	CHECK(nextFire(midnight, 0, 24, 0, DAILY) == 0);
}

TEST(alarmWeek, "alarm-week", "Weekday and weekend masks cross the week boundary") {
	const uint32_t monday = 1766966400;
	const uint32_t friday = monday + 4 * 86400;
	CHECK(nextFire(friday + 8 * 3600, 0, 7, 0, WEEKDAYS) == monday + 7 * 86400 + 7 * 3600);
	CHECK(nextFire(friday, 0, 7, 0, WEEKENDS) == friday + 86400 + 7 * 3600);
}

TEST(alarmTimezone, "alarm-timezone", "UTC conversion uses local date and fractional offsets") {
	const uint32_t monday = 1766966400;
	CHECK(nextFire(monday - 3600, 60, 0, 30, WEEKDAYS) == monday - 1800);
	CHECK(nextFire(monday, -330, 20, 0, WEEKENDS) == monday + 90 * 60);
	CHECK(nextFire(monday, 345, 7, 0, DAILY) == monday + 75 * 60);
}

TEST(alarmCatchup, "alarm-catchup", "Only an armed target within the catch-up window is due") {
	const uint32_t target = 1766966400;
	CHECK(!due(target - 1, target));
	CHECK(due(target, target));
	CHECK(due(target + CATCHUP_SEC - 1, target));
	CHECK(!due(target + CATCHUP_SEC, target));
	CHECK(!due(target, 0));
}

TEST(alarmDigits, "alarm-digits", "Digit editing wraps and keeps time valid") {
	uint8_t hour = 19, minute = 59;
	stepDigit(hour, minute, 0, 1);
	CHECK(hour == 23);
	stepDigit(hour, minute, 1, 1);
	CHECK(hour == 20);
	stepDigit(hour, minute, 2, 1);
	CHECK(minute == 9);
	stepDigit(hour, minute, 3, 1);
	CHECK(minute == 0);
	stepDigit(hour, minute, 3, -1);
	CHECK(minute == 9);
}

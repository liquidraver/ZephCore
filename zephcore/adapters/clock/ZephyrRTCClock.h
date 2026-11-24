/*
 * SPDX-License-Identifier: MIT
 * Zephyr software RTC - boot-relative time with settable offset
 */

#pragma once

#include <mesh/MeshCore.h>
#include <helpers/ClockSlew.h>
#include <zephyr/spinlock.h>

namespace mesh {

class ZephyrRTCClock : public RTCClock {
public:
	/* Starts from the time kept across the last reset, if any (see the .cpp). */
	ZephyrRTCClock();
	uint32_t getCurrentTime() override;
	/* A time at or after the current second steps the clock; an earlier one
	 * is slewed (helpers/ClockSlew.h), so the clock never goes back. Also
	 * written to the board's hardware RTC, if it has one, as upstream's
	 * AutoDiscoverRTCClock does: coalesced on the system work queue, so
	 * callers on any thread pay no I2C. A slewed time is written once the
	 * slew is done. */
	void setCurrentTime(uint32_t time) override;
	/* Steps to any time, backward too (clkreboot). */
	void resetCurrentTime(uint32_t time) override;
	/* Boot only: the time just read from the hardware RTC, not written back. */
	void seedCurrentTime(uint32_t time);

private:
	ClockSlew slew;
	struct k_spinlock lock;
};

} /* namespace mesh */

/*
 * SPDX-License-Identifier: MIT
 * Wall clock as an offset from uptime, in milliseconds. A set at or after the
 * current second steps the clock; an earlier one is slewed: the clock runs at
 * 11/12 speed until the lead is gone, so it never goes back (ADR 0013).
 * Pure arithmetic, no locking: ZephyrRTCClock holds the lock.
 */

#pragma once

#include <stdint.h>

struct ClockSlew {
	/* A slew removes 1 ms per 12 ms of uptime: chrony's default maxslewrate. */
	static constexpr int64_t RATE_DIV = 12;

	int64_t offset_ms = 0;  /* wall = offset_ms + uptime - removed() */
	int64_t lead_ms = 0;    /* backward correction of the current slew */
	int64_t start_ms = 0;   /* uptime at which it began */

	int64_t removed(int64_t up_ms) const
	{
		int64_t r = (up_ms - start_ms) / RATE_DIV;

		return r < lead_ms ? r : lead_ms;
	}

	int64_t nowMs(int64_t up_ms) const { return offset_ms + up_ms - removed(up_ms); }

	/* Lead still to remove. */
	int64_t remainingMs(int64_t up_ms) const { return lead_ms - removed(up_ms); }

	void step(int64_t target_ms, int64_t up_ms)
	{
		offset_ms = target_ms - up_ms;
		lead_ms = 0;
	}

	/* Steps to target_s when it is not before the current second, else
	 * (re)starts a slew to it from the time shown now. Returns true when
	 * slewing. */
	bool set(uint32_t target_s, int64_t up_ms)
	{
		int64_t now = nowMs(up_ms);
		int64_t target = (int64_t)target_s * 1000;

		if ((int64_t)target_s >= now / 1000) {
			step(target, up_ms);
			return false;
		}
		offset_ms = now - up_ms;
		lead_ms = now - target;
		start_ms = up_ms;
		return true;
	}

	/* Folds a finished slew into the offset. Returns true once, when it does. */
	bool settle(int64_t up_ms)
	{
		if (lead_ms == 0 || removed(up_ms) < lead_ms) {
			return false;
		}
		offset_ms -= lead_ms;
		lead_ms = 0;
		return true;
	}
};

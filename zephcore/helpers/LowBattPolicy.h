/*
 * SPDX-License-Identifier: MIT
 * LowBattPolicy - when a server role enters and leaves eco, and when it
 * hibernates. Pure decisions; app/LowBattery.cpp takes the readings and acts.
 */

#pragma once

#include <stdint.h>

class LowBattPolicy {
public:
	/* Below this no cell is running the node: no battery (a board without a
	 * cell reads 0, or a floating divider), not a low one. */
	static constexpr uint16_t NO_CELL_MV = 2000;
	/* Readings in a row that make a change, so a TX sag cannot. */
	static constexpr uint8_t CONFIRM = 3;

	struct Limits {
		uint16_t eco_mv;
		uint16_t sleep_mv;
		uint16_t resume_mv;
	};

	struct Result {
		bool hibernate;     /* the battery is below sleep_mv */
		bool clear_manual;  /* manual eco has ended: the battery recovered */
	};

	/* One reading. `auto_on`: `set lowbatt on`, and no external power.
	 * `manual_on`: `set eco on`. Manual eco ends when the battery reaches
	 * resume_mv after having been below it. */
	Result update(uint16_t mv, const Limits &lim, bool auto_on, bool manual_on)
	{
		Result r = { false, false };

		if (!auto_on) {
			autoOff();
		}
		if (!manual_on) {
			_manual_armed = false;
		}
		if (mv < NO_CELL_MV) {
			_below_eco = _below_sleep = _below_resume = _recovered = 0;
			return r;
		}

		count(_below_resume, mv < lim.resume_mv);
		count(_recovered, mv >= lim.resume_mv);

		if (manual_on) {
			if (_below_resume >= CONFIRM) {
				_manual_armed = true;
			}
			if (_manual_armed && _recovered >= CONFIRM) {
				_manual_armed = false;
				r.clear_manual = true;
			}
		}
		if (auto_on) {
			count(_below_eco, mv < lim.eco_mv);
			count(_below_sleep, mv < lim.sleep_mv);
			if (_below_eco >= CONFIRM) {
				_auto_eco = true;
			} else if (_recovered >= CONFIRM) {
				_auto_eco = false;
			}
			r.hibernate = _below_sleep >= CONFIRM;
		}
		return r;
	}

	void autoOff()
	{
		_auto_eco = false;
		_below_eco = _below_sleep = 0;
	}

	bool autoEco() const { return _auto_eco; }

	/* The boot check, one reading before the radio starts. A node that went
	 * down to hibernate waits for resume_mv; any other only stays down when it
	 * is below sleep_mv. */
	static bool hibernateAtBoot(uint16_t mv, const Limits &lim, bool was_hibernating)
	{
		return mv >= NO_CELL_MV && mv < (was_hibernating ? lim.resume_mv : lim.sleep_mv);
	}

private:
	static void count(uint8_t &n, bool hit)
	{
		n = !hit ? 0 : (n < CONFIRM ? n + 1 : n);
	}

	bool _auto_eco = false;
	bool _manual_armed = false;
	uint8_t _below_eco = 0;
	uint8_t _below_sleep = 0;
	uint8_t _below_resume = 0;
	uint8_t _recovered = 0;
};

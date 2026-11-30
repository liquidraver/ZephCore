/*
 * SPDX-License-Identifier: MIT
 * Budget of failed peer datagrams per source hash (LLD 02 section 31)
 *
 * A datagram addressed to us that no peer with its source hash accepts counts
 * against that hash. A hash that has spent its budget in the current window is
 * not decrypted until the window ends, so a 16-bit MAC cannot be searched fast.
 */

#pragma once

#include <stdint.h>
#include <string.h>

namespace mesh {

class MacFailThrottle {
public:
	static constexpr uint8_t BUDGET = 4;
	static constexpr uint32_t WINDOW_MS = 5UL * 60UL * 1000UL;

	bool blocked(uint8_t src_hash, uint32_t now_ms) {
		roll(now_ms);
		return _fails[src_hash] >= BUDGET;
	}

	void fail(uint8_t src_hash, uint32_t now_ms) {
		roll(now_ms);
		if (_fails[src_hash] < BUDGET) {
			_fails[src_hash]++;
		}
	}

private:
	void roll(uint32_t now_ms) {
		if (now_ms - _window_start >= WINDOW_MS) {
			memset(_fails, 0, sizeof(_fails));
			_window_start = now_ms;
		}
	}

	uint8_t _fails[256] = {};
	uint32_t _window_start = 0;
};

} /* namespace mesh */

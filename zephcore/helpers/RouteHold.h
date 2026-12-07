/*
 * SPDX-License-Identifier: MIT
 * Companion route memory (LLD 06). RouteHold: the contacts whose stored route
 * carried a direct text that was acknowledged; a path return does not replace
 * such a route until it misses MAX_MISSES direct texts in a row or is released.
 * TextRepeats: received texts, to tell a repeat of one already acknowledged.
 * RAM only, main thread only.
 */

#pragma once

#include <stdint.h>
#include <string.h>

/* A route's identity: FNV-1a over the encoded path length and the path bytes it names. */
static inline uint32_t routeFingerprint(const uint8_t *path, uint8_t path_len, uint8_t max_bytes)
{
	uint32_t h = 2166136261u;
	uint32_t n = (uint32_t)(path_len & 63) * (uint32_t)((path_len >> 6) + 1);

	if (n > max_bytes) {
		n = max_bytes;
	}
	h = (h ^ path_len) * 16777619u;
	for (uint32_t i = 0; i < n; i++) {
		h = (h ^ path[i]) * 16777619u;
	}
	return h;
}

class RouteHold {
public:
	static const int SLOTS = 8;
	static const int KEY_LEN = 6;
	static const uint8_t MAX_MISSES = 2;

	/* A direct text sent over route fp was acknowledged. */
	void delivered(const uint8_t *key, uint32_t fp, uint32_t now_ms)
	{
		int i = find(key);

		if (i < 0) {
			i = 0;  /* a free slot, else the least recently proven */
			for (int k = 0; k < SLOTS; k++) {
				if (!_slots[k].used) {
					i = k;
					break;
				}
				if ((int32_t)(_slots[k].proven_ms - _slots[i].proven_ms) < 0) {
					i = k;
				}
			}
		}
		memcpy(_slots[i].key, key, KEY_LEN);
		_slots[i].fp = fp;
		_slots[i].proven_ms = now_ms;
		_slots[i].misses = 0;
		_slots[i].used = true;
		_slots[i].held = true;
	}

	/* A direct text sent over route fp got no ACK in time. */
	void missed(const uint8_t *key, uint32_t fp)
	{
		int i = find(key);

		if (i >= 0 && _slots[i].held && _slots[i].fp == fp && ++_slots[i].misses >= MAX_MISSES) {
			_slots[i].held = false;
		}
	}

	/* The route was reset, or our ACK over it was lost: no longer held. */
	void release(const uint8_t *key)
	{
		int i = find(key);

		if (i >= 0) {
			_slots[i].held = false;
		}
	}

	/* Whether a path return must leave route fp in place. */
	bool holds(const uint8_t *key, uint32_t fp) const
	{
		int i = find(key);

		return i >= 0 && _slots[i].held && _slots[i].fp == fp;
	}

private:
	struct Slot {
		uint8_t key[KEY_LEN];
		uint32_t fp;
		uint32_t proven_ms;
		uint8_t misses;
		bool used;
		bool held;
	};
	Slot _slots[SLOTS] = {};

	int find(const uint8_t *key) const
	{
		for (int i = 0; i < SLOTS; i++) {
			if (_slots[i].used && memcmp(_slots[i].key, key, KEY_LEN) == 0) {
				return i;
			}
		}
		return -1;
	}
};

class TextRepeats {
public:
	static const int SLOTS = 8;
	static const int KEY_LEN = 6;

	/* Records a received text; true for the first repeat of a text (same
	 * sender, same timestamp) already received, false otherwise. */
	bool repeat(const uint8_t *key, uint32_t timestamp)
	{
		for (int i = 0; i < SLOTS; i++) {
			Slot &s = _slots[i];

			if (s.state != FREE && s.timestamp == timestamp && memcmp(s.key, key, KEY_LEN) == 0) {
				if (s.state == SEEN) {
					s.state = REPEATED;
					return true;
				}
				return false;
			}
		}
		Slot &s = _slots[_next];

		_next = (uint8_t)((_next + 1) % SLOTS);
		memcpy(s.key, key, KEY_LEN);
		s.timestamp = timestamp;
		s.state = SEEN;
		return false;
	}

private:
	enum : uint8_t { FREE = 0, SEEN, REPEATED };
	struct Slot {
		uint8_t key[KEY_LEN];
		uint32_t timestamp;
		uint8_t state;
	};
	Slot _slots[SLOTS] = {};
	uint8_t _next = 0;
};

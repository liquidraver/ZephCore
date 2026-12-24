/*
 * SPDX-License-Identifier: MIT
 * Frames waiting for the app: a byte ring of length-prefixed frames. It holds at
 * least FULL_FRAMES of any length, and more when they are shorter (LLD 06).
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

template <int FULL_FRAMES, int MAX_FRAME>
class OfflineQueue {
	static_assert(MAX_FRAME <= UINT8_MAX, "the length prefix is one byte");
	static constexpr uint32_t CAPACITY = (uint32_t)FULL_FRAMES * (1 + MAX_FRAME);

	uint8_t _buf[CAPACITY];
	uint32_t _head;  /* of the oldest frame */
	uint32_t _used;  /* bytes */
	int _count;

	uint32_t index(uint32_t ofs) const {
		uint32_t i = _head + ofs;
		return i >= CAPACITY ? i - CAPACITY : i;
	}
	uint8_t at(uint32_t ofs) const { return _buf[index(ofs)]; }

	/* Close the gap from the head side: the frames dropped are near it. */
	void remove(uint32_t ofs) {
		uint32_t n = 1U + at(ofs);
		while (ofs > 0) {
			ofs--;
			_buf[index(ofs + n)] = at(ofs);
		}
		_head = index(n);
		_used -= n;
		_count--;
	}

	/* Drop the oldest frame of a droppable type, else the oldest of all.
	 * True when that was the head. */
	bool dropOne(bool (*droppable)(uint8_t type)) {
		uint32_t ofs = 0;
		for (int i = 0; i < _count; i++) {
			if (at(ofs) > 0 && droppable(at(ofs + 1))) {
				remove(ofs);
				return i == 0;
			}
			ofs += 1U + at(ofs);
		}
		remove(0);
		return true;
	}

public:
	OfflineQueue() : _head(0), _used(0), _count(0) {}

	int count() const { return _count; }

	/* Append a frame (cut to MAX_FRAME); its first byte is its type. A full
	 * queue makes room first. True when the head was dropped for it. */
	bool add(const uint8_t *data, size_t len, bool (*droppable)(uint8_t type)) {
		if (len > MAX_FRAME) len = MAX_FRAME;
		bool head_dropped = false;
		while (CAPACITY - _used < 1U + len) {
			head_dropped |= dropOne(droppable);
		}
		_buf[index(_used++)] = (uint8_t)len;
		for (size_t i = 0; i < len; i++) {
			_buf[index(_used++)] = data[i];
		}
		_count++;
		return head_dropped;
	}

	/* Copy the head, which stays. dest: MAX_FRAME bytes. */
	bool peek(uint8_t *dest, size_t &len) const {
		if (_count == 0) return false;
		len = at(0);
		for (size_t i = 0; i < len; i++) {
			dest[i] = at(1U + i);
		}
		return true;
	}

	void pop() {
		if (_count > 0) remove(0);
	}
};

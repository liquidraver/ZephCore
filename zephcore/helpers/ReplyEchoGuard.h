#pragma once

#include <stddef.h>
#include <stdint.h>

/* Remembers the last CLI replies a server sent, as a hash of each reply's
 * plaintext (timestamp, flags, text), so the same bytes coming back as a
 * command are refused (LLD 07 section 28, reflection). */
class ReplyEchoGuard {
public:
	static constexpr int SLOTS = 16;

	void note(const uint8_t *plain, size_t len) {
		_hash[_next] = hash(plain, len);
		_next = (_next + 1) % SLOTS;
	}

	bool matches(const uint8_t *plain, size_t len) const {
		uint32_t h = hash(plain, len);
		for (int i = 0; i < SLOTS; i++) {
			if (_hash[i] == h) return true;
		}
		return false;
	}

private:
	/* FNV-1a, never zero: zero marks an empty slot. */
	static uint32_t hash(const uint8_t *p, size_t len) {
		uint32_t h = 2166136261u;
		for (size_t i = 0; i < len; i++) {
			h = (h ^ p[i]) * 16777619u;
		}
		return h ? h : 1;
	}

	uint32_t _hash[SLOTS] = {};
	int _next = 0;
};

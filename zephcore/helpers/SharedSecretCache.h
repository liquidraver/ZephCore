/*
 * SPDX-License-Identifier: MIT
 * The ECDH secrets of the peers used last. Upstream keeps one in every contact;
 * one costs 30 ms to calculate on an nRF52840 (LLD 02). Main thread only.
 */

#pragma once

#include <mesh/Identity.h>
#include <string.h>

class SharedSecretCache {
public:
	static constexpr int SIZE = 8;

	/* self's secret with peer. The pointer holds until SIZE other peers
	 * have been asked for. */
	const uint8_t *get(const mesh::LocalIdentity &self, const mesh::Identity &peer) {
		/* A new identity makes every secret wrong. */
		if (memcmp(_self, self.pub_key, PUB_KEY_SIZE) != 0) {
			memset(_entries, 0, sizeof(_entries));
			memcpy(_self, self.pub_key, PUB_KEY_SIZE);
		}
		Entry *e = &_entries[0];
		for (Entry &c : _entries) {
			if (c.used != 0 && memcmp(c.peer, peer.pub_key, PUB_KEY_SIZE) == 0) {
				c.used = ++_clock;
				return c.secret;
			}
			if (c.used < e->used) e = &c;  /* the one unused longest, or a free one */
		}
		self.calcSharedSecret(e->secret, peer);
		memcpy(e->peer, peer.pub_key, PUB_KEY_SIZE);
		e->used = ++_clock;
		return e->secret;
	}

private:
	struct Entry {
		uint8_t peer[PUB_KEY_SIZE];
		uint8_t secret[PUB_KEY_SIZE];
		uint32_t used;  /* _clock at the last use; 0 = free */
	};
	Entry _entries[SIZE] = {};
	uint8_t _self[PUB_KEY_SIZE] = {};
	uint32_t _clock = 0;
};

inline SharedSecretCache shared_secret_cache;

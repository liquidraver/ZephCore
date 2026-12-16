/*
 * SPDX-License-Identifier: MIT
 * TwinGuard - recognises a damaged copy ("twin") of a flood this repeater
 * already forwarded, so the damaged copy is not flooded again as a new packet.
 *
 * A twin has the payload type and length of a payload forwarded in the last
 * WINDOW_MS, the same CRC-32 over all but its last TAIL bytes, and differs
 * from it in 1..MAX_BITS bits within those TAIL bytes; the forwarded version
 * was received at least MIN_SUPPORT times on paths without this node.
 * Encrypted payload types only. Pure logic, no I/O
 * (devdocs/lld/02-core-mesh.md section 30).
 */

#pragma once

#include <mesh/Packet.h>
#include <stdint.h>

class TwinGuard {
public:
	static constexpr int SLOTS = 16;
	static constexpr uint32_t WINDOW_MS = 60000;
	static constexpr int MAX_BITS = 24;
	static constexpr uint8_t MIN_SUPPORT = 2;
	static constexpr int TAIL = 20;

	/* Flood packets of the payload types the rule covers (2-byte MAC and
	 * AES blocks: two genuine packets are never that close). */
	static bool appliesTo(const mesh::Packet* pkt);

	/* Every flood reception, duplicates included: an exact copy of a
	 * remembered payload adds support unless it came back through us. */
	void noteReception(const mesh::Packet* pkt, bool via_self, uint32_t now_ms);

	/* Bits by which pkt differs from a remembered forward it is a twin of,
	 * 0 when it is not a twin. */
	int twinBits(const mesh::Packet* pkt, uint32_t now_ms) const;

	/* pkt is being forwarded: remember its payload. */
	void noteForward(const mesh::Packet* pkt, bool via_self, uint32_t now_ms);

private:
	struct Slot {
		uint32_t t_ms;
		uint32_t head_crc; /* CRC-32 of the payload before the tail */
		uint8_t type;
		uint8_t len;       /* 0 = empty */
		uint8_t support;
		uint8_t tail[TAIL]; /* the payload's last tailLen(len) bytes */
	};

	static int tailLen(int len) { return len < TAIL ? len : TAIL; }
	static uint32_t headCrc(const mesh::Packet* pkt);

	bool live(const Slot& s, uint32_t now_ms) const
	{
		return s.len != 0 && (uint32_t)(now_ms - s.t_ms) < WINDOW_MS;
	}

	Slot _slot[SLOTS] = {};
	uint8_t _next = 0;
};

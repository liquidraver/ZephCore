/*
 * SPDX-License-Identifier: MIT
 * TwinGuard - see TwinGuard.h.
 */

#include "TwinGuard.h"

#include <string.h>
#include <zephyr/sys/crc.h>

bool TwinGuard::appliesTo(const mesh::Packet* pkt)
{
	if (!pkt->isRouteFlood()) {
		return false;
	}
	switch (pkt->getPayloadType()) {
	case PAYLOAD_TYPE_REQ:
	case PAYLOAD_TYPE_RESPONSE:
	case PAYLOAD_TYPE_TXT_MSG:
	case PAYLOAD_TYPE_GRP_TXT:
	case PAYLOAD_TYPE_GRP_DATA:
	case PAYLOAD_TYPE_ANON_REQ:
	case PAYLOAD_TYPE_PATH:
		return pkt->payload_len > 0 && pkt->payload_len <= MAX_PACKET_PAYLOAD;
	default:
		return false;
	}
}

uint32_t TwinGuard::headCrc(const mesh::Packet* pkt)
{
	return crc32_ieee(pkt->payload, pkt->payload_len - tailLen(pkt->payload_len));
}

void TwinGuard::noteReception(const mesh::Packet* pkt, bool via_self, uint32_t now_ms)
{
	if (via_self || !appliesTo(pkt)) {
		return;
	}
	int n = tailLen(pkt->payload_len);
	const uint8_t* tail = &pkt->payload[pkt->payload_len - n];
	bool have_crc = false;
	uint32_t crc = 0;
	for (Slot& s : _slot) {
		if (!live(s, now_ms) || s.type != pkt->getPayloadType() || s.len != pkt->payload_len ||
		    memcmp(s.tail, tail, n) != 0) {
			continue;
		}
		if (!have_crc) {
			crc = headCrc(pkt);
			have_crc = true;
		}
		if (s.head_crc == crc) {
			if (s.support < 255) {
				s.support++;
			}
			return;
		}
	}
}

int TwinGuard::twinBits(const mesh::Packet* pkt, uint32_t now_ms) const
{
	if (!appliesTo(pkt)) {
		return 0;
	}
	int n = tailLen(pkt->payload_len);
	const uint8_t* tail = &pkt->payload[pkt->payload_len - n];
	bool have_crc = false;
	uint32_t crc = 0;
	for (const Slot& s : _slot) {
		if (!live(s, now_ms) || s.support < MIN_SUPPORT || s.type != pkt->getPayloadType() ||
		    s.len != pkt->payload_len) {
			continue;
		}
		if (!have_crc) {
			crc = headCrc(pkt);
			have_crc = true;
		}
		if (s.head_crc != crc) {
			continue;
		}
		int bits = 0;
		for (int i = 0; i < n && bits <= MAX_BITS; i++) {
			bits += __builtin_popcount((unsigned)(s.tail[i] ^ tail[i]));
		}
		if (bits > 0 && bits <= MAX_BITS) {
			return bits;
		}
	}
	return 0;
}

void TwinGuard::noteForward(const mesh::Packet* pkt, bool via_self, uint32_t now_ms)
{
	if (!appliesTo(pkt)) {
		return;
	}
	int n = tailLen(pkt->payload_len);
	Slot& s = _slot[_next];
	s.t_ms = now_ms;
	s.head_crc = headCrc(pkt);
	s.type = pkt->getPayloadType();
	s.len = (uint8_t)pkt->payload_len;
	s.support = via_self ? 0 : 1;
	memcpy(s.tail, &pkt->payload[pkt->payload_len - n], n);
	_next = (uint8_t)((_next + 1) % SLOTS);
}

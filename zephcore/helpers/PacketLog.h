/*
 * SPDX-License-Identifier: MIT
 * Arduino-compatible packet log lines (CONFIG_ZEPHCORE_PACKET_LOGGING).
 *
 * Same format as Arduino MeshCore's MESH_PACKET_LOGGING, and like upstream it is
 * emitted from the roles' logRx()/logTx() hooks rather than from the core
 * Dispatcher. printk() bypasses log-level filtering so packet_logging.conf can
 * silence everything else. Compiles to nothing without the Kconfig option.
 */

#pragma once

#include <zephyr/kernel.h>
#include <mesh/Packet.h>
#include <mesh/Dispatcher.h>
#include <mesh/Utils.h>

#if IS_ENABLED(CONFIG_ZEPHCORE_PACKET_LOGGING)

/* Called before every packet line; defined by the role's main
 * (server_main_common.cpp, main_observer.cpp, main_companion.cpp). If the
 * user is part-way through typing a CLI command, its echo is ended with a
 * newline first, so a packet line always starts at column 0 for consumers
 * that parse the console line by line. */
extern "C" void zc_console_line_start(void);

static inline bool packet_log_has_addrs(uint8_t ptype)
{
	return ptype == PAYLOAD_TYPE_PATH || ptype == PAYLOAD_TYPE_REQ ||
	       ptype == PAYLOAD_TYPE_RESPONSE || ptype == PAYLOAD_TYPE_TXT_MSG;
}

static inline void packet_log_rx(const char *datetime, const mesh::Packet *pkt,
				 float rssi, float score, uint32_t air_time)
{
	static uint8_t packet_hash[MAX_HASH_SIZE];
	static char hash_hex[MAX_HASH_SIZE * 2 + 1];
	uint8_t ptype = pkt->getPayloadType();

	zc_console_line_start();
	pkt->calculatePacketHash(packet_hash);
	mesh::Utils::toHex(hash_hex, packet_hash, MAX_HASH_SIZE);
	if (packet_log_has_addrs(ptype)) {
		printk("%s: RX, len=%d (type=%d, route=%s, payload_len=%d) SNR=%d RSSI=%d score=%d time=%u hash=%s [%02X -> %02X]\n",
			datetime, pkt->getRawLength(), ptype,
			pkt->isRouteDirect() ? "D" : "F", pkt->payload_len,
			(int)pkt->getSNR(), (int)rssi, (int)(score * 1000), air_time,
			hash_hex, (uint32_t)pkt->payload[1], (uint32_t)pkt->payload[0]);
	} else {
		printk("%s: RX, len=%d (type=%d, route=%s, payload_len=%d) SNR=%d RSSI=%d score=%d time=%u hash=%s\n",
			datetime, pkt->getRawLength(), ptype,
			pkt->isRouteDirect() ? "D" : "F", pkt->payload_len,
			(int)pkt->getSNR(), (int)rssi, (int)(score * 1000), air_time,
			hash_hex);
	}
}

/* Called on TX completion, as upstream does (before 2026-09-23 the core printed
 * this line just before startSendRaw()). */
static inline void packet_log_tx(const char *datetime, const mesh::Packet *pkt)
{
	uint8_t ptype = pkt->getPayloadType();

	zc_console_line_start();
	if (packet_log_has_addrs(ptype)) {
		printk("%s: TX, len=%d (type=%d, route=%s, payload_len=%d) [%02X -> %02X]\n",
			datetime, pkt->getRawLength(), ptype,
			pkt->isRouteDirect() ? "D" : "F", pkt->payload_len,
			(uint32_t)pkt->payload[1], (uint32_t)pkt->payload[0]);
	} else {
		printk("%s: TX, len=%d (type=%d, route=%s, payload_len=%d)\n",
			datetime, pkt->getRawLength(), ptype,
			pkt->isRouteDirect() ? "D" : "F", pkt->payload_len);
	}
}

/* A flood the twin guard did not forward (helpers/TwinGuard.h): its hash and
 * how many bits it differs from the copy already forwarded. Starts with
 * "TWIN " and holds neither "U: " nor "-> ", like the LBT lines. */
static inline void packet_log_twin(const mesh::Packet *pkt, int bits)
{
	static uint8_t packet_hash[MAX_HASH_SIZE];
	static char hash_hex[MAX_HASH_SIZE * 2 + 1];

	zc_console_line_start();
	pkt->calculatePacketHash(packet_hash);
	mesh::Utils::toHex(hash_hex, packet_hash, MAX_HASH_SIZE);
	printk("TWIN t=%u hash=%s type=%d len=%d bits=%d\n", k_uptime_get_32(), hash_hex,
	       pkt->getPayloadType(), pkt->payload_len, bits);
}

/* A flood request the dead-pair filter refused (helpers/FwdFilter.h), with
 * its pair. Starts with "DEAD ", like the TWIN line. */
static inline void packet_log_dead(const mesh::Packet *pkt, const char *pair)
{
	static uint8_t packet_hash[MAX_HASH_SIZE];
	static char hash_hex[MAX_HASH_SIZE * 2 + 1];

	zc_console_line_start();
	pkt->calculatePacketHash(packet_hash);
	mesh::Utils::toHex(hash_hex, packet_hash, MAX_HASH_SIZE);
	printk("DEAD t=%u hash=%s type=%d len=%d pair=%s\n", k_uptime_get_32(), hash_hex,
	       pkt->getPayloadType(), pkt->payload_len, pair);
}

#else

static inline void packet_log_rx(const char *, const mesh::Packet *, float, float, uint32_t) {}
static inline void packet_log_tx(const char *, const mesh::Packet *) {}
static inline void packet_log_twin(const mesh::Packet *, int) {}
static inline void packet_log_dead(const mesh::Packet *, const char *) {}

#endif

#if IS_ENABLED(CONFIG_ZEPHCORE_LBT_LOGGING)

/* One listen-before-talk outcome (Dispatcher::logTxAttempt()). Starts with
 * "LBT " and never contains "U: " or "-> ", so mctomqtt neither parses it as a
 * packet nor mistakes it for a CLI reply. t is uptime in ms; ref the LBT
 * refusals before this attempt; retry the backoff picked (0 = none); q the ms
 * since the packet was first queued and d the delay it was queued with
 * (q - d = time held by LBT, the duty budget and the queue); nf the
 * noise-floor estimate. Then the send queue, without the packet on the line:
 * qn packets queued, qa ms since the oldest of them was first queued (0 when
 * empty), free the unused pool slots, pfail the allocations since boot that
 * found the pool empty (each one a packet lost). Fields: docs/ARCHITECTURE.md,
 * LLD 03 §17, LLD 02 §28. */
static inline void packet_log_lbt(const char *outcome, const mesh::Packet *pkt,
				  unsigned ref, uint32_t retry_ms, int noise_floor,
				  mesh::PacketManager *mgr)
{
	uint32_t now = k_uptime_get_32();
	int qn = mgr->getOutboundTotal();
	uint32_t qa = 0;

	for (int i = 0; i < qn; i++) {
		const mesh::Packet *q = mgr->getOutboundByIdx(i);

		if (q && now - q->_zc_queued_ms > qa) {
			qa = now - q->_zc_queued_ms;
		}
	}
	zc_console_line_start();
	if (pkt) {
		printk("LBT t=%u %s ref=%u retry=%u len=%d type=%d route=%s q=%u d=%u nf=%d"
		       " qn=%d qa=%u free=%d pfail=%u\n",
			now, outcome, ref, retry_ms, pkt->getRawLength(),
			pkt->getPayloadType(), pkt->isRouteDirect() ? "D" : "F",
			now - pkt->_zc_queued_ms, pkt->_zc_queue_delay_ms, noise_floor,
			qn, qa, mgr->getFreeCount(), mgr->getAllocFails());
	} else {
		printk("LBT t=%u %s ref=%u retry=%u nf=%d qn=%d qa=%u free=%d pfail=%u\n",
			now, outcome, ref, retry_ms, noise_floor,
			qn, qa, mgr->getFreeCount(), mgr->getAllocFails());
	}
}

#else

static inline void packet_log_lbt(const char *, const mesh::Packet *, unsigned, uint32_t, int,
				  mesh::PacketManager *) {}

#endif

/*
 * SPDX-License-Identifier: MIT
 * ForwarderPolicy - the forwarder role's pure decisions
 *
 * Which prefs belong to one radio and which to the node, where a direct
 * packet goes after this node, and which side a CLI line addresses. No I/O;
 * app/ForwarderMesh.cpp applies them (docs/adr/0015-forwarder-role.md).
 */

#pragma once

#include <mesh/Packet.h>
#include <helpers/NodePrefs.h>
#include <stddef.h>
#include <stdint.h>

namespace forwarder {

constexpr uint8_t SIDE_A = 0;
constexpr uint8_t SIDE_B = 1;

/* dst takes every field of src except the ones that belong to one radio:
 * name, radio preset, TX power, timing, CAD/LBT, RX gain and duty cycle,
 * advert intervals and path hash mode. */
void copySharedPrefs(NodePrefs& dst, const NodePrefs& src);

/* The hash of the hop after this node in a direct packet (plain direct:
 * path[1]; TRACE: the entry after ours in the payload). False when this node
 * is the last hop or the packet is too short to say. */
bool nextHopAfterSelf(const mesh::Packet* pkt, const uint8_t** hash, uint8_t* len);

/* A direct packet arrived on `side` and its next hop matches neighbours heard
 * on the sides set in `matching_sides` (bit 0 side a, bit 1 side b). True if
 * it matched our hash by collision and is not ours to carry: the next hop was
 * heard on the arrival side and not on the other. */
bool isDirectCollision(uint8_t matching_sides, uint8_t side);

/* Cross-radio TX hold. True while the other radio is receiving a packet, for
 * at most `max_ms` from when it was first seen receiving; then false until
 * that reception ends. `hold_start` (0 = none) is the caller's state. */
bool holdForOtherRadio(bool other_receiving, uint32_t now, uint32_t max_ms, uint32_t* hold_start);

/* A CLI line, as a side sees it before running it. */
struct CliRoute {
	enum Kind : uint8_t {
		LOCAL,   /* run on the side that received it (a shared key, or unsuffixed over LoRa) */
		SIDE,    /* run on `side`, with the suffix removed */
		BOTH,    /* run on both sides (serial `advert` without a suffix) */
		ERROR,   /* reply with `error` */
	};
	Kind kind;
	uint8_t side;
	const char* error;
};

/* Classifies `line` (no "xx|" reply header) and strips a `.a`, `.b` or
 * `.peer` suffix from its key in place. `remote` is true for a line that came
 * over LoRa, `local_side` the side it came in on. `err` (at least 96 bytes)
 * receives the error text. */
CliRoute routeCliLine(char* line, bool remote, uint8_t local_side, char* err, size_t err_cap);

/* True if this `set`/`get` key (without suffix) is per radio. */
bool isSideKey(const char* key, size_t len);

}  // namespace forwarder

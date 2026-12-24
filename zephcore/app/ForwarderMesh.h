/*
 * SPDX-License-Identifier: MIT
 * ForwarderMesh - the forwarder role: one node identity on two radios
 *
 * Each radio is a ForwarderSide, a RepeaterMesh that never retransmits on its
 * own radio: every packet it would repeat goes to the other side instead, if
 * the `fwd` rules let it cross. Both sides share one identity, dedup table,
 * ACL, regions, neighbours and time sync (RepeaterShared); each has its own
 * name, radio settings, send queue and contention estimate. Not to be
 * confused with a repeater: a forwarder does not repeat on either network
 * (docs/adr/0015-forwarder-role.md).
 */

#pragma once

#include "RepeaterMesh.h"
#include <adapters/radio/LoRaRadio.h>
#include <helpers/ForwarderPolicy.h>
#include <helpers/ForwarderRules.h>

class ForwarderMesh;

class ForwarderSide : public RepeaterMesh {
	ForwarderMesh& _fwd;
	ForwarderSide* _peer = nullptr;
	mesh::LoRaRadio& _lora;
	uint32_t _peer_hold_start = 0;

public:
	ForwarderSide(ForwarderMesh& fwd, uint8_t side, mesh::MainBoard& board, mesh::LoRaRadio& radio,
		      mesh::MillisecondClock& ms, mesh::RNG& rng, mesh::RTCClock& rtc,
		      mesh::MeshTables& tables, RepeaterShared& shared, mesh::PacketManager& mgr);

	void setPeer(ForwarderSide* peer) { _peer = peer; }
	uint8_t side() const { return _side; }
	mesh::LoRaRadio& lora() { return _lora; }
	void begin(RepeaterDataStore* store);

	void handleCommand(uint32_t sender_timestamp, char* command, char* reply) override;
	void savePrefs() override;
	void onDefaultRegionChanged(const RegionEntry* r) override;
	const char* getRole() override { return "forwarder"; }

	/* The other side hands over a packet it received; it goes out here. */
	void acceptForward(mesh::Packet* pkt, uint8_t priority);
	void acceptAcks(mesh::Packet* pkt, uint32_t delay_millis);
	/* The CLI as a plain repeater side runs it (no side routing). */
	void runOwnCommand(uint32_t sender_timestamp, char* command, char* reply) {
		RepeaterMesh::handleCommand(sender_timestamp, command, reply);
	}
	/* Copy the node's settings from the other side; save if they changed. */
	void takeSharedPrefs(const NodePrefs& from);

protected:
	bool roleAllowsForward(const mesh::Packet* packet) override;
	void queueRetransmit(mesh::Packet* pkt, uint8_t priority, uint32_t delay_millis) override;
	void routeDirectRecvAcks(mesh::Packet* packet, uint32_t delay_millis) override;
	/* The side that transmits draws the delay (acceptForward()). */
	uint32_t getDirectRetransmitDelay(const mesh::Packet* packet) override { (void)packet; return 0; }
	bool holdTxForOtherRadio(uint32_t now) override;
	/* Side a's budget for both sides: one node, one budget. */
	mesh::MacFailThrottle& macFails() override {
		return (_side == forwarder::SIDE_A || _peer == nullptr) ? mesh::Mesh::macFails()
									 : _peer->mesh::Mesh::macFails();
	}

private:
	bool isDirectCollision(const mesh::Packet* pkt);
	uint32_t forwardDelay();
};

class ForwarderMesh : public ForwarderRules::Matcher {
public:
	ForwarderMesh(mesh::MainBoard& board, mesh::LoRaRadio& radio_a, mesh::LoRaRadio& radio_b,
		      mesh::MillisecondClock& ms, mesh::RNG& rng, mesh::RTCClock& rtc,
		      mesh::MeshTables& tables, RepeaterShared& shared,
		      mesh::PacketManager& mgr_a, mesh::PacketManager& mgr_b);

	ForwarderSide& side(uint8_t s) { return s == forwarder::SIDE_A ? _a : _b; }
	void begin(RepeaterDataStore* store);
	void loop();
	void flushPendingWrites();

	/* A packet from side `from` may cross to the other side; counts it. */
	bool allowsCrossing(uint8_t from, const mesh::Packet* pkt);
	/* `fwd ...`; false if the line is not one. */
	bool handleFwdCommand(const char* line, char* reply, size_t cap);
	void noteCrossed(uint8_t from) { _crossed[from & 1]++; }

	/* ForwarderRules::Matcher */
	void hashtagKey(const char* name, uint8_t key[ForwarderRules::KEY_SIZE]) override;
	bool inRegion(const mesh::Packet* pkt, const ForwarderRules::Rule& r) override;
	bool fromChannel(const mesh::Packet* pkt, const uint8_t key[ForwarderRules::KEY_SIZE]) override;

private:
	RepeaterShared& _shared;
	ForwarderSide _a, _b;
	ForwarderRules _rules;
	RepeaterDataStore* _store = nullptr;
	uint32_t _crossed[2] = {0, 0};

	void loadRules();
	void saveRules();
};

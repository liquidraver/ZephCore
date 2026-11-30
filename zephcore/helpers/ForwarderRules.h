/*
 * SPDX-License-Identifier: MIT
 * ForwarderRules - which packets the forwarder role carries to the other radio
 *
 * An ordered rule list, first match wins, then a default action. Each rule
 * names the directions it covers (a>b, b>a or both), an action and any number
 * of match fields that must all hold. Pure logic and its `fwd` text commands;
 * cryptography and region lookup are behind Matcher so the engine runs on the
 * host (docs/adr/0015-forwarder-role.md).
 */

#pragma once

#include <mesh/Packet.h>
#include <stddef.h>
#include <stdint.h>

class ForwarderRules {
public:
	static constexpr int MAX_RULES = 16;
	static constexpr int LABEL_MAX = 31;  /* region/channel label, without the NUL */
	static constexpr int KEY_SIZE = 16;
	static constexpr size_t RULE_BLOB = 6 + 2 * (1 + (LABEL_MAX + 1) + KEY_SIZE);

	enum : uint8_t { DIR_A_TO_B = 1, DIR_B_TO_A = 2, DIR_BOTH = 3 };
	enum : uint8_t { ROUTE_UFLOOD = 1, ROUTE_TFLOOD = 2, ROUTE_DIRECT = 4,
			 ROUTE_FLOOD = ROUTE_UFLOOD | ROUTE_TFLOOD };

	struct Rule {
		uint8_t dirs;          /* DIR_* */
		bool allow;
		uint8_t routes;        /* ROUTE_* mask, 0 = any */
		uint16_t types;        /* bit per PAYLOAD_TYPE_*, 0 = any */
		int8_t max_hops;       /* -1 = any */
		bool has_region;
		bool region_keyed;     /* public '#name' (or a bare name): key below; '$name': region map */
		char region[LABEL_MAX + 1];
		uint8_t region_key[KEY_SIZE];
		bool has_channel;
		char channel[LABEL_MAX + 1];
		uint8_t channel_key[KEY_SIZE];
	};

	/* The parts that need the node: hashing and the region map. */
	class Matcher {
	public:
		virtual ~Matcher() {}
		/* Key of a public '#name' (region or channel): sha256(name)[0:16]. */
		virtual void hashtagKey(const char* name, uint8_t key[KEY_SIZE]) = 0;
		/* True if the packet's transport code is the region's. */
		virtual bool inRegion(const mesh::Packet* pkt, const Rule& r) = 0;
		/* True if a GRP_TXT/GRP_DATA packet verifies with this channel key. */
		virtual bool fromChannel(const mesh::Packet* pkt, const uint8_t key[KEY_SIZE]) = 0;
	};

	ForwarderRules() { clear(); }

	bool defaultAllow() const { return _default_allow; }
	int count() const { return _num; }
	const Rule& rule(int i) const { return _rules[i]; }
	uint32_t hits(int i) const { return _hits[i]; }
	uint32_t defaultHits() const { return _default_hits; }
	void clear();
	void resetHits();

	/* Index of the matching rule, or -1 for the default. No side effects. */
	int match(uint8_t dir, const mesh::Packet* pkt, Matcher& m) const;
	/* The decision for one crossing; counts the hit. */
	bool allows(uint8_t dir, const mesh::Packet* pkt, Matcher& m);

	/* Parses a rule from "<dir> <allow|deny> [field=value ...]". False with a
	 * reason in *err on a bad line. */
	static bool parseRule(char* text, Rule* out, Matcher& m, const char** err);
	/* The rule as parseRule() reads it back. */
	static int formatRule(const Rule& r, char* buf, size_t cap);

	bool insert(int idx, const Rule& r);  /* false: list full or bad index */
	bool remove(int idx);

	static constexpr size_t BLOB_MAX = 4 + MAX_RULES * RULE_BLOB;
	size_t save(uint8_t* buf, size_t cap) const;  /* bytes written, 0 if cap is short */
	bool load(const uint8_t* buf, size_t len);    /* false leaves the rules cleared */

	/* Runs `fwd ...`. Returns false if the line is not one of ours; *changed
	 * is set when the persisted state changed. */
	bool command(const char* line, char* reply, size_t cap, bool* changed, Matcher& m);

private:
	bool _default_allow;
	int _num;
	Rule _rules[MAX_RULES];
	uint32_t _hits[MAX_RULES];
	uint32_t _default_hits;

	static bool ruleMatches(const Rule& r, uint8_t dir, const mesh::Packet* pkt, Matcher& m);
};

/*
 * SPDX-License-Identifier: MIT
 * ForwarderPolicy - the forwarder role's pure decisions
 */

#include "ForwarderPolicy.h"

#include <stdio.h>
#include <string.h>

namespace forwarder {

void copySharedPrefs(NodePrefs& dst, const NodePrefs& src)
{
	NodePrefs mine = dst;
	dst = src;
	memcpy(dst.node_name, mine.node_name, sizeof(dst.node_name));
	dst.freq = mine.freq;
	dst.bw = mine.bw;
	dst.sf = mine.sf;
	dst.cr = mine.cr;
	dst.tx_power_dbm = mine.tx_power_dbm;
	dst.airtime_factor = mine.airtime_factor;
	dst.rx_delay_base = mine.rx_delay_base;
	dst.tx_delay_factor = mine.tx_delay_factor;
	dst.direct_tx_delay_factor = mine.direct_tx_delay_factor;
	dst.interference_threshold = mine.interference_threshold;
	dst.rx_boost = mine.rx_boost;
	dst.fem_rxgain = mine.fem_rxgain;
	dst.rx_duty_cycle = mine.rx_duty_cycle;
	dst.cad_auto = mine.cad_auto;
	dst.cad_offset = mine.cad_offset;
	dst.probe_interval = mine.probe_interval;
	dst.cad_busycap = mine.cad_busycap;
	dst.cad_base = mine.cad_base;
	dst.cad_ceiling = mine.cad_ceiling;
	memcpy(dst.extra_sf, mine.extra_sf, sizeof(dst.extra_sf));
	dst.advert_interval = mine.advert_interval;
	dst.flood_advert_interval = mine.flood_advert_interval;
	dst.path_hash_mode = mine.path_hash_mode;
}

bool nextHopAfterSelf(const mesh::Packet* pkt, const uint8_t** hash, uint8_t* len)
{
	if (!pkt->isRouteDirect()) return false;
	if (pkt->getPayloadType() == PAYLOAD_TYPE_TRACE) {
		/* tag(4) auth(4) flags(1), then the route's hashes; path_len counts
		 * the SNRs gathered so far, so ours is entry path_len. */
		if (pkt->payload_len < 9) return false;
		uint8_t entry = (uint8_t)(1u << (pkt->payload[8] & 0x03));
		uint16_t ours = (uint16_t)pkt->path_len * entry;
		uint16_t avail = pkt->payload_len - 9;
		if (ours + 2u * entry > avail) return false;
		*hash = &pkt->payload[9 + ours + entry];
		*len = entry;
		return true;
	}
	if (pkt->getPathHashCount() < 2) return false;
	*hash = &pkt->path[pkt->getPathHashSize()];
	*len = pkt->getPathHashSize();
	return true;
}

/* Keys of `set`/`get` that each radio has its own value for. */
static const char* const SIDE_KEYS[] = {
	"name", "radio", "freq", "tx", "af", "dutycycle", "rxdelay", "txdelay",
	"direct.txdelay", "int.thresh", "agc.reset.interval", "cad.auto",
	"cad.busycap", "cad.ceiling", "cad.offset", "cad.reset", "cad.stats", "probe.interval",
	"lbt.cadsym", "lbt.stats", "freqerr", "dc.restarts", "extra.sf",
	"radio.rxgain", "radio.fem.rxgain", "rxduty", "advert.interval",
	"flood.advert.interval", "path.hash.mode",
};

/* Commands that act on one radio. */
static const char* const SIDE_COMMANDS[] = {
	"tempradio", "advert", "advert.zerohop", "stats-radio", "stats-packets",
	"discover.neighbors",
};

static bool inList(const char* const* list, size_t n, const char* key, size_t len)
{
	for (size_t i = 0; i < n; i++) {
		if (strlen(list[i]) == len && memcmp(list[i], key, len) == 0) return true;
	}
	return false;
}

bool isSideKey(const char* key, size_t len)
{
	return inList(SIDE_KEYS, sizeof(SIDE_KEYS) / sizeof(SIDE_KEYS[0]), key, len);
}

static bool isSideCommand(const char* word, size_t len)
{
	return inList(SIDE_COMMANDS, sizeof(SIDE_COMMANDS) / sizeof(SIDE_COMMANDS[0]), word, len);
}

CliRoute routeCliLine(char* line, bool remote, uint8_t local_side, char* err, size_t err_cap)
{
	CliRoute r = { CliRoute::LOCAL, local_side, err };
	err[0] = 0;

	/* The key is the token after set/get, else the first token. */
	char* key = line;
	bool is_setget = strncmp(line, "set ", 4) == 0 || strncmp(line, "get ", 4) == 0;
	if (is_setget) {
		key = line + 4;
		while (*key == ' ') key++;
	}
	size_t len = strcspn(key, " ");
	if (len == 0) return r;

	/* An optional side suffix. */
	int target = -1;   /* 0/1, or 2 for .peer */
	size_t base = len;
	if (len > 2 && key[len - 2] == '.' && (key[len - 1] == 'a' || key[len - 1] == 'b')) {
		target = key[len - 1] - 'a';
		base = len - 2;
	} else if (len > 5 && memcmp(&key[len - 5], ".peer", 5) == 0) {
		target = 2;
		base = len - 5;
	}

	bool per_side = is_setget ? isSideKey(key, base) : isSideCommand(key, base);
	bool clear_stats = !is_setget && strcmp(line, "clear stats") == 0;

	if (target >= 0 && !per_side) {
		snprintf(err, err_cap, "Err - %.*s is shared by both radios, no suffix", (int)base, key);
		r.kind = CliRoute::ERROR;
		return r;
	}
	if (target == 2 && !remote) {
		snprintf(err, err_cap, "Err - .peer is for remote admin; use %.*s.a or %.*s.b",
			 (int)base, key, (int)base, key);
		r.kind = CliRoute::ERROR;
		return r;
	}
	if (target >= 0) {
		memmove(&key[base], &key[len], strlen(&key[len]) + 1);
		r.kind = CliRoute::SIDE;
		r.side = target == 2 ? (uint8_t)(local_side ^ 1) : (uint8_t)target;
		return r;
	}
	if (clear_stats) {
		r.kind = CliRoute::BOTH;
		return r;
	}
	if (per_side && !remote) {
		bool advert = (base == 6 && memcmp(key, "advert", 6) == 0)
			      || (base == 14 && memcmp(key, "advert.zerohop", 14) == 0);
		if (!is_setget && advert) {  /* an advert from each radio */
			r.kind = CliRoute::BOTH;
			return r;
		}
		snprintf(err, err_cap, "Err - %.*s is per radio, use %.*s.a or %.*s.b",
			 (int)base, key, (int)base, key, (int)base, key);
		r.kind = CliRoute::ERROR;
		return r;
	}
	return r;
}

bool isDirectCollision(uint8_t matching_sides, uint8_t side)
{
	return (matching_sides & (1u << side)) && !(matching_sides & (1u << (side ^ 1)));
}

bool holdForOtherRadio(bool other_receiving, uint32_t now, uint32_t max_ms, uint32_t* hold_start)
{
	if (!other_receiving) {
		*hold_start = 0;
		return false;
	}
	if (*hold_start == 0) {
		*hold_start = now ? now : 1;  /* 0 is "none" */
		return max_ms > 0;
	}
	return now - *hold_start < max_ms;
}

}  // namespace forwarder

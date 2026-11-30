/*
 * SPDX-License-Identifier: MIT
 * ForwarderRules - which packets the forwarder role carries to the other radio
 */

#include "ForwarderRules.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

using mesh::Packet;

static const uint8_t BLOB_MAGIC = 'W';
static const uint8_t BLOB_VERSION = 1;

static const struct {
	const char* name;
	uint8_t type;
} TYPE_NAMES[] = {
	{ "req", PAYLOAD_TYPE_REQ },
	{ "resp", PAYLOAD_TYPE_RESPONSE },
	{ "txt", PAYLOAD_TYPE_TXT_MSG },
	{ "ack", PAYLOAD_TYPE_ACK },
	{ "advert", PAYLOAD_TYPE_ADVERT },
	{ "grp_txt", PAYLOAD_TYPE_GRP_TXT },
	{ "grp_data", PAYLOAD_TYPE_GRP_DATA },
	{ "anon_req", PAYLOAD_TYPE_ANON_REQ },
	{ "path", PAYLOAD_TYPE_PATH },
	{ "trace", PAYLOAD_TYPE_TRACE },
	{ "multipart", PAYLOAD_TYPE_MULTIPART },
	{ "control", PAYLOAD_TYPE_CONTROL },
	{ "raw", PAYLOAD_TYPE_RAW_CUSTOM },
};

static const struct {
	const char* name;
	uint8_t mask;
} ROUTE_NAMES[] = {
	{ "flood", ForwarderRules::ROUTE_FLOOD },
	{ "uflood", ForwarderRules::ROUTE_UFLOOD },
	{ "tflood", ForwarderRules::ROUTE_TFLOOD },
	{ "direct", ForwarderRules::ROUTE_DIRECT },
};

static const char* const DIR_NAMES[] = { "", "a>b", "b>a", "both" };

void ForwarderRules::clear()
{
	_default_allow = false;
	_num = 0;
	memset(_rules, 0, sizeof(_rules));
	resetHits();
}

void ForwarderRules::resetHits()
{
	memset(_hits, 0, sizeof(_hits));
	_default_hits = 0;
}

static uint8_t routeOf(const Packet* pkt)
{
	if (pkt->isRouteDirect()) return ForwarderRules::ROUTE_DIRECT;
	return pkt->hasTransportCodes() ? ForwarderRules::ROUTE_TFLOOD : ForwarderRules::ROUTE_UFLOOD;
}

bool ForwarderRules::ruleMatches(const Rule& r, uint8_t dir, const Packet* pkt, Matcher& m)
{
	if (!(r.dirs & dir)) return false;
	if (r.routes && !(r.routes & routeOf(pkt))) return false;
	if (r.types && !(r.types & (1u << pkt->getPayloadType()))) return false;
	if (r.max_hops >= 0 && pkt->getPathHashCount() > r.max_hops) return false;
	if (r.has_region && !m.inRegion(pkt, r)) return false;
	if (r.has_channel) {
		uint8_t t = pkt->getPayloadType();
		if (t != PAYLOAD_TYPE_GRP_TXT && t != PAYLOAD_TYPE_GRP_DATA) return false;
		if (!m.fromChannel(pkt, r.channel_key)) return false;
	}
	return true;
}

int ForwarderRules::match(uint8_t dir, const Packet* pkt, Matcher& m) const
{
	for (int i = 0; i < _num; i++) {
		if (ruleMatches(_rules[i], dir, pkt, m)) return i;
	}
	return -1;
}

bool ForwarderRules::allows(uint8_t dir, const Packet* pkt, Matcher& m)
{
	int i = match(dir, pkt, m);
	if (i < 0) {
		_default_hits++;
		return _default_allow;
	}
	_hits[i]++;
	return _rules[i].allow;
}

bool ForwarderRules::insert(int idx, const Rule& r)
{
	if (_num >= MAX_RULES || idx < 0 || idx > _num) return false;
	for (int k = _num; k > idx; k--) {
		_rules[k] = _rules[k - 1];
		_hits[k] = _hits[k - 1];
	}
	_rules[idx] = r;
	_hits[idx] = 0;
	_num++;
	return true;
}

bool ForwarderRules::remove(int idx)
{
	if (idx < 0 || idx >= _num) return false;
	for (int k = idx; k < _num - 1; k++) {
		_rules[k] = _rules[k + 1];
		_hits[k] = _hits[k + 1];
	}
	_num--;
	memset(&_rules[_num], 0, sizeof(Rule));
	_hits[_num] = 0;
	return true;
}

/* ---- parsing ---- */

static int hexNibble(char c)
{
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	if (c >= 'A' && c <= 'F') return c - 'A' + 10;
	return -1;
}

static bool parseKeyHex(const char* s, uint8_t key[ForwarderRules::KEY_SIZE])
{
	if (strlen(s) != 2 * ForwarderRules::KEY_SIZE) return false;
	for (int i = 0; i < ForwarderRules::KEY_SIZE; i++) {
		int hi = hexNibble(s[2 * i]), lo = hexNibble(s[2 * i + 1]);
		if (hi < 0 || lo < 0) return false;
		key[i] = (uint8_t)((hi << 4) | lo);
	}
	return true;
}

/* Splits on commas in place; calls f for each non-empty item. */
template <typename F>
static bool forEachItem(char* list, F f)
{
	bool any = false;
	for (char* item = list; item; ) {
		char* comma = strchr(item, ',');
		if (comma) *comma++ = 0;
		if (*item) {
			if (!f(item)) return false;
			any = true;
		}
		item = comma;
	}
	return any;
}

static bool nameFits(const char* s)
{
	size_t n = strlen(s);
	return n > 0 && n <= (size_t)ForwarderRules::LABEL_MAX;
}

bool ForwarderRules::parseRule(char* text, Rule* out, Matcher& m, const char** err)
{
	Rule r;
	memset(&r, 0, sizeof(r));
	r.max_hops = -1;

	char* tok[12];
	int n = 0;
	for (char* t = text; *t && n < 12; ) {
		while (*t == ' ') *t++ = 0;
		if (!*t) break;
		tok[n++] = t;
		while (*t && *t != ' ') t++;
	}
	if (n < 2) { *err = "need <a>b|b>a|both> <allow|deny>"; return false; }

	if (strcmp(tok[0], "a>b") == 0) r.dirs = DIR_A_TO_B;
	else if (strcmp(tok[0], "b>a") == 0) r.dirs = DIR_B_TO_A;
	else if (strcmp(tok[0], "both") == 0) r.dirs = DIR_BOTH;
	else { *err = "direction is a>b, b>a or both"; return false; }

	if (strcmp(tok[1], "allow") == 0) r.allow = true;
	else if (strcmp(tok[1], "deny") == 0) r.allow = false;
	else { *err = "action is allow or deny"; return false; }

	for (int i = 2; i < n; i++) {
		char* t = tok[i];
		if (strncmp(t, "hops<=", 6) == 0 || strncmp(t, "hops=", 5) == 0) {
			const char* v = t + (t[4] == '<' ? 6 : 5);
			char* end;
			long h = strtol(v, &end, 10);
			if (*v == 0 || *end != 0 || h < 0 || h > 63) { *err = "hops<= takes 0-63"; return false; }
			r.max_hops = (int8_t)h;
			continue;
		}
		char* eq = strchr(t, '=');
		if (!eq) { *err = "fields are route=, type=, region=, channel=, hops<="; return false; }
		*eq = 0;
		char* v = eq + 1;
		if (strcmp(t, "route") == 0) {
			bool ok = forEachItem(v, [&](char* item) {
				for (auto& rn : ROUTE_NAMES) {
					if (strcmp(item, rn.name) == 0) { r.routes |= rn.mask; return true; }
				}
				return false;
			});
			if (!ok) { *err = "route is flood, uflood, tflood or direct"; return false; }
		} else if (strcmp(t, "type") == 0) {
			bool ok = forEachItem(v, [&](char* item) {
				for (auto& tn : TYPE_NAMES) {
					if (strcmp(item, tn.name) == 0) { r.types |= (uint16_t)(1u << tn.type); return true; }
				}
				return false;
			});
			if (!ok) { *err = "unknown type (fwd help)"; return false; }
		} else if (strcmp(t, "region") == 0) {
			if (!nameFits(v)) { *err = "region name: 1-31 chars"; return false; }
			r.has_region = true;
			strcpy(r.region, v);
			/* As RegionMap: '$name' is private (keys in the region map), any
			 * other name is the public hashtag region '#name'. */
			if (v[0] == '#') {
				r.region_keyed = true;
				m.hashtagKey(v, r.region_key);
			} else if (v[0] != '$') {
				if (strlen(v) >= (size_t)LABEL_MAX) { *err = "region name: 1-30 chars without #"; return false; }
				char tag[LABEL_MAX + 2];
				snprintf(tag, sizeof(tag), "#%s", v);
				r.region_keyed = true;
				m.hashtagKey(tag, r.region_key);
			}
		} else if (strcmp(t, "channel") == 0) {
			r.has_channel = true;
			if (v[0] == '#') {
				if (!nameFits(v)) { *err = "channel name: 1-31 chars"; return false; }
				strcpy(r.channel, v);
				m.hashtagKey(v, r.channel_key);
			} else if (parseKeyHex(v, r.channel_key)) {
				memcpy(r.channel, v, 8);  /* label: first 4 key bytes */
				r.channel[8] = 0;
			} else {
				*err = "channel is #name or a 32-hex-char key";
				return false;
			}
		} else {
			*err = "fields are route=, type=, region=, channel=, hops<=";
			return false;
		}
	}
	*out = r;
	return true;
}

int ForwarderRules::formatRule(const Rule& r, char* buf, size_t cap)
{
	int n = snprintf(buf, cap, "%s %s", DIR_NAMES[r.dirs & 3], r.allow ? "allow" : "deny");
	auto put = [&](const char* fmt, const char* s) {
		if (n >= 0 && (size_t)n < cap) n += snprintf(buf + n, cap - n, fmt, s);
	};
	if (r.routes) {
		if (r.routes == ROUTE_FLOOD) {
			put(" route=%s", "flood");
		} else {
			bool first = true;
			for (auto& rn : ROUTE_NAMES) {
				if (rn.mask == ROUTE_FLOOD || !(r.routes & rn.mask)) continue;
				put(first ? " route=%s" : ",%s", rn.name);
				first = false;
			}
		}
	}
	if (r.types) {
		bool first = true;
		for (auto& tn : TYPE_NAMES) {
			if (!(r.types & (1u << tn.type))) continue;
			put(first ? " type=%s" : ",%s", tn.name);
			first = false;
		}
	}
	if (r.has_region) put(" region=%s", r.region);
	if (r.has_channel) put(" channel=%s", r.channel);
	if (r.max_hops >= 0 && n >= 0 && (size_t)n < cap) {
		n += snprintf(buf + n, cap - n, " hops<=%d", r.max_hops);
	}
	return n;
}

/* ---- persistence ---- */

size_t ForwarderRules::save(uint8_t* buf, size_t cap) const
{
	size_t need = 4 + (size_t)_num * RULE_BLOB;
	if (cap < need) return 0;
	size_t i = 0;
	buf[i++] = BLOB_MAGIC;
	buf[i++] = BLOB_VERSION;
	buf[i++] = _default_allow ? 1 : 0;
	buf[i++] = (uint8_t)_num;
	for (int k = 0; k < _num; k++) {
		const Rule& r = _rules[k];
		buf[i++] = r.dirs;
		buf[i++] = r.allow ? 1 : 0;
		buf[i++] = r.routes;
		buf[i++] = (uint8_t)(r.types & 0xFF);
		buf[i++] = (uint8_t)(r.types >> 8);
		buf[i++] = (uint8_t)r.max_hops;
		buf[i++] = (uint8_t)((r.has_region ? 1 : 0) | (r.region_keyed ? 2 : 0));
		memcpy(&buf[i], r.region, LABEL_MAX + 1); i += LABEL_MAX + 1;
		memcpy(&buf[i], r.region_key, KEY_SIZE); i += KEY_SIZE;
		buf[i++] = r.has_channel ? 1 : 0;
		memcpy(&buf[i], r.channel, LABEL_MAX + 1); i += LABEL_MAX + 1;
		memcpy(&buf[i], r.channel_key, KEY_SIZE); i += KEY_SIZE;
	}
	return i;
}

bool ForwarderRules::load(const uint8_t* buf, size_t len)
{
	clear();
	if (len < 4 || buf[0] != BLOB_MAGIC || buf[1] != BLOB_VERSION) return false;
	int n = buf[3];
	if (n > MAX_RULES || len < 4 + (size_t)n * RULE_BLOB) return false;

	Rule rules[MAX_RULES];
	size_t i = 4;
	for (int k = 0; k < n; k++) {
		Rule& r = rules[k];
		memset(&r, 0, sizeof(r));
		r.dirs = buf[i++];
		r.allow = buf[i++] != 0;
		r.routes = buf[i++];
		r.types = (uint16_t)(buf[i] | (buf[i + 1] << 8)); i += 2;
		r.max_hops = (int8_t)buf[i++];
		uint8_t rf = buf[i++];
		r.has_region = (rf & 1) != 0;
		r.region_keyed = (rf & 2) != 0;
		memcpy(r.region, &buf[i], LABEL_MAX + 1); i += LABEL_MAX + 1;
		memcpy(r.region_key, &buf[i], KEY_SIZE); i += KEY_SIZE;
		r.has_channel = buf[i++] != 0;
		memcpy(r.channel, &buf[i], LABEL_MAX + 1); i += LABEL_MAX + 1;
		memcpy(r.channel_key, &buf[i], KEY_SIZE); i += KEY_SIZE;
		r.region[LABEL_MAX] = 0;
		r.channel[LABEL_MAX] = 0;
		if (r.dirs < DIR_A_TO_B || r.dirs > DIR_BOTH || r.max_hops < -1 || r.max_hops > 63
		    || (r.routes & ~(ROUTE_FLOOD | ROUTE_DIRECT))) {
			return false;
		}
	}
	_default_allow = (buf[2] & 1) != 0;
	_num = n;
	memcpy(_rules, rules, sizeof(Rule) * n);
	return true;
}

/* ---- text commands ---- */

static const char* HELP =
	"fwd [list [n]|stats [n]|clear|default allow|deny|add|ins <n>|del <n>] "
	"rule: <a>b|b>a|both> <allow|deny> route= type= region= channel= hops<=";

bool ForwarderRules::command(const char* line, char* reply, size_t cap, bool* changed, Matcher& m)
{
	*changed = false;
	if (strcmp(line, "fwd") != 0 && strncmp(line, "fwd ", 4) != 0) return false;

	char buf[160];
	snprintf(buf, sizeof(buf), "%s", line[3] ? line + 4 : "");
	char* arg = buf;
	while (*arg == ' ') arg++;

	if (*arg == 0 || strncmp(arg, "list", 4) == 0 || strncmp(arg, "stats", 5) == 0) {
		/* `fwd list <n>` starts at rule n, for replies the radio cannot carry whole. */
		bool stats = arg[0] == 's';
		const char* from = arg + (stats ? 5 : (*arg ? 4 : 0));
		if (*from && *from != ' ') {
			snprintf(reply, cap, "Err - %s", HELP);
			return true;
		}
		int first = *from ? atoi(from) - 1 : 0;
		if (first < 0) first = 0;
		size_t n = 0;
		for (int i = first; i < _num && n < cap; i++) {
			char rule[96];
			if (stats) {
				snprintf(rule, sizeof(rule), "%u", (unsigned)_hits[i]);
			} else {
				formatRule(_rules[i], rule, sizeof(rule));
			}
			n += snprintf(reply + n, cap - n, "%d:%s\n", i + 1, rule);
		}
		if (n < cap) {
			if (stats) {
				snprintf(reply + n, cap - n, "default:%u", (unsigned)_default_hits);
			} else {
				snprintf(reply + n, cap - n, "default %s", _default_allow ? "allow" : "deny");
			}
		}
		return true;
	}
	if (strcmp(arg, "help") == 0) {
		snprintf(reply, cap, "%s", HELP);
		return true;
	}
	if (strcmp(arg, "clear") == 0) {
		bool had = _num > 0;
		bool allow = _default_allow;
		clear();
		_default_allow = allow;
		*changed = had;
		snprintf(reply, cap, "OK - rules cleared, default %s", allow ? "allow" : "deny");
		return true;
	}
	if (strncmp(arg, "default ", 8) == 0) {
		const char* v = arg + 8;
		if (strcmp(v, "allow") != 0 && strcmp(v, "deny") != 0) {
			snprintf(reply, cap, "Err - fwd default allow|deny");
			return true;
		}
		bool allow = strcmp(v, "allow") == 0;
		*changed = allow != _default_allow;
		_default_allow = allow;
		snprintf(reply, cap, "OK - default %s", v);
		return true;
	}
	if (strncmp(arg, "del ", 4) == 0) {
		int idx = atoi(arg + 4);
		if (!remove(idx - 1)) {
			snprintf(reply, cap, "Err - no rule %d", idx);
		} else {
			*changed = true;
			snprintf(reply, cap, "OK - rule %d deleted", idx);
		}
		return true;
	}
	int at = _num;
	char* text = nullptr;
	if (strncmp(arg, "add ", 4) == 0) {
		text = arg + 4;
	} else if (strncmp(arg, "ins ", 4) == 0) {
		char* end;
		long idx = strtol(arg + 4, &end, 10);
		if (end == arg + 4 || *end != ' ' || idx < 1 || idx > _num + 1) {
			snprintf(reply, cap, "Err - fwd ins <1-%d> <rule>", _num + 1);
			return true;
		}
		at = (int)idx - 1;
		text = end + 1;
	} else {
		snprintf(reply, cap, "Err - %s", HELP);
		return true;
	}

	Rule r;
	const char* err = "";
	if (!parseRule(text, &r, m, &err)) {
		snprintf(reply, cap, "Err - %s", err);
		return true;
	}
	if (!insert(at, r)) {
		snprintf(reply, cap, "Err - rule list full (%d)", MAX_RULES);
		return true;
	}
	*changed = true;
	char rule[96];
	formatRule(r, rule, sizeof(rule));
	snprintf(reply, cap, "OK - %d:%s", at + 1, rule);
	return true;
}

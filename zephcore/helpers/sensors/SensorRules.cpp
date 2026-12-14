/*
 * SPDX-License-Identifier: MIT
 * ZephCore - sensor role configuration (SensorRules.h).
 */

#include "SensorRules.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BLOB_VERSION 1

namespace {

struct TypeName {
	const char *name;
	uint8_t type;
};

/* LPP types a rule or series may use: those with a fixed numeric encoding. */
const TypeName TYPES[] = {
	{"volt", 116}, {"temp", 103}, {"hum", 104}, {"press", 115}, {"curr", 117},
	{"power", 128}, {"lux", 101}, {"alt", 121}, {"analog", 2}, {"generic", 100},
	{"pct", 120}, {"dist", 130},
};

/* Splits s in place on spaces; returns the token count (at most max). The last
 * token keeps the rest of the line when rest_last is set. */
int split(char *s, char *tok[], int max, bool rest_last)
{
	int n = 0;
	while (*s && n < max) {
		while (*s == ' ') s++;
		if (!*s) break;
		tok[n++] = s;
		if (rest_last && n == max) break;
		while (*s && *s != ' ') s++;
		if (*s) *s++ = 0;
	}
	return n;
}

bool parseUint(const char *s, uint32_t lo, uint32_t hi, uint32_t *out)
{
	char *end;
	unsigned long v = strtoul(s, &end, 10);
	if (end == s || *end || v < lo || v > hi) return false;
	*out = (uint32_t)v;
	return true;
}

bool parseFloat(const char *s, float *out)
{
	char *end;
	float v = strtof(s, &end);
	if (end == s || *end) return false;
	*out = v;
	return true;
}

void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
uint32_t get32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

}  // namespace

void SensorRules::setDefaults()
{
	num_rules = 0;
	num_series = 0;
	read_interval_secs = 60;
	SensorRule low = {1, 116, 0, 0, 3.6f, 3.7f, "Battery is low"};
	SensorRule crit = {1, 116, 0, 1, 3.4f, 3.5f, "Battery is critical!"};
	rules[num_rules++] = crit;
	rules[num_rules++] = low;
	series[num_series++] = {1, 116, 288, 300};
	resetStates();
}

void SensorRules::resetStates()
{
	memset(active, 0, sizeof(active));
}

bool SensorRules::update(int i, bool have, float value)
{
	if (i < 0 || i >= num_rules) return false;
	if (!have) return active[i];
	const SensorRule &r = rules[i];
	if (!active[i]) {
		active[i] = r.above ? value > r.threshold : value < r.threshold;
	} else {
		active[i] = !(r.above ? value <= r.clear : value >= r.clear);
	}
	return active[i];
}

int SensorRules::slotsUsed() const
{
	int n = 0;
	for (int i = 0; i < num_series; i++) n += series[i].slots;
	return n;
}

int SensorRules::typeFromName(const char *name)
{
	char *end;
	unsigned long num = strtoul(name, &end, 10);
	bool numeric = end != name && !*end;
	for (const TypeName &t : TYPES) {
		if (numeric ? num == t.type : strcmp(name, t.name) == 0) return t.type;
	}
	return -1;
}

const char *SensorRules::typeName(uint8_t lpp_type)
{
	for (const TypeName &t : TYPES) {
		if (t.type == lpp_type) return t.name;
	}
	return "?";
}

bool SensorRules::handleCommand(const char *command, char *reply, size_t cap, bool *changed)
{
	char buf[160];
	char *tok[9];
	*changed = false;
	if (strlen(command) >= sizeof(buf)) return false;
	strcpy(buf, command);

	if (strcmp(buf, "get sensor.interval") == 0) {
		snprintf(reply, cap, "> %u", (unsigned)read_interval_secs);
		return true;
	}
	if (strncmp(buf, "set sensor.interval ", 20) == 0) {
		uint32_t v;
		if (!parseUint(buf + 20, SENSOR_READ_INTERVAL_MIN, SENSOR_READ_INTERVAL_MAX, &v)) {
			snprintf(reply, cap, "Err - sensor.interval %u-%u s", SENSOR_READ_INTERVAL_MIN,
				 SENSOR_READ_INTERVAL_MAX);
			return true;
		}
		read_interval_secs = v;
		*changed = true;
		snprintf(reply, cap, "OK - sensor.interval=%u s", (unsigned)v);
		return true;
	}

	bool is_alert = strcmp(buf, "alert") == 0 || strncmp(buf, "alert ", 6) == 0;
	bool is_series = strcmp(buf, "series") == 0 || strncmp(buf, "series ", 7) == 0;
	if (!is_alert && !is_series) return false;

	int n = split(buf, tok, is_alert ? 9 : 6, is_alert);
	const char *sub = n > 1 ? tok[1] : "list";

	if (strcmp(sub, "list") == 0) {
		size_t ofs = 0;
		reply[0] = 0;
		int count = is_alert ? num_rules : num_series;
		if (count == 0) {
			snprintf(reply, cap, is_alert ? "> no alerts" : "> no series");
			return true;
		}
		for (int i = 0; i < count && ofs + 1 < cap; i++) {
			int w;
			if (is_alert) {
				const SensorRule &r = rules[i];
				w = snprintf(reply + ofs, cap - ofs, "%s%d ch%u %s%c%g clr%g %s %s%s", i ? "\n" : "",
					     i + 1, r.channel, typeName(r.lpp_type), r.above ? '>' : '<',
					     (double)r.threshold, (double)r.clear, r.high_pri ? "hi" : "lo", r.text,
					     active[i] ? " *" : "");
			} else {
				const SensorSeriesCfg &s = series[i];
				w = snprintf(reply + ofs, cap - ofs, "%s%d ch%u %s %us x%u", i ? "\n" : "", i + 1,
					     s.channel, typeName(s.lpp_type), (unsigned)s.interval_secs, s.slots);
			}
			if (w < 0 || (size_t)w >= cap - ofs) break;
			ofs += (size_t)w;
		}
		return true;
	}

	if (strcmp(sub, "del") == 0) {
		uint32_t idx;
		int count = is_alert ? num_rules : num_series;
		if (n != 3 || !parseUint(tok[2], 1, (uint32_t)count, &idx)) {
			snprintf(reply, cap, "Err - %s del <1-%d>", is_alert ? "alert" : "series", count);
			return true;
		}
		if (is_alert) {
			for (int i = (int)idx - 1; i + 1 < num_rules; i++) rules[i] = rules[i + 1];
			num_rules--;
		} else {
			for (int i = (int)idx - 1; i + 1 < num_series; i++) series[i] = series[i + 1];
			num_series--;
		}
		resetStates();
		*changed = true;
		snprintf(reply, cap, "OK");
		return true;
	}

	if (strcmp(sub, "add") != 0) {
		snprintf(reply, cap, is_alert ? "Err - alert [list|add|del]" : "Err - series [list|add|del]");
		return true;
	}

	uint32_t ch;
	int type = n > 3 ? typeFromName(tok[3]) : -1;
	if (n < 4 || !parseUint(tok[2], 1, 255, &ch) || type < 0) {
		snprintf(reply, cap, "Err - bad channel or type");
		return true;
	}

	if (is_series) {
		uint32_t interval, slots;
		if (n != 6 || !parseUint(tok[4], SENSOR_READ_INTERVAL_MIN, SENSOR_READ_INTERVAL_MAX, &interval) ||
		    !parseUint(tok[5], 2, 65535, &slots)) {
			snprintf(reply, cap, "Err - series add <ch> <type> <interval s> <slots>");
			return true;
		}
		if (num_series >= SENSOR_MAX_SERIES) {
			snprintf(reply, cap, "Err - max %d series", SENSOR_MAX_SERIES);
			return true;
		}
		if (slotsUsed() + (int)slots > SENSOR_SERIES_SLOTS) {
			snprintf(reply, cap, "Err - %d slots free", SENSOR_SERIES_SLOTS - slotsUsed());
			return true;
		}
		series[num_series++] = {(uint8_t)ch, (uint8_t)type, (uint16_t)slots, interval};
		*changed = true;
		snprintf(reply, cap, "OK");
		return true;
	}

	/* alert add <ch> <type> <below|above> <threshold> <clear> <hi|lo> <text> */
	SensorRule r;
	memset(&r, 0, sizeof(r));
	if (n != 9 || !(strcmp(tok[4], "below") == 0 || strcmp(tok[4], "above") == 0) ||
	    !parseFloat(tok[5], &r.threshold) || !parseFloat(tok[6], &r.clear) ||
	    !(strcmp(tok[7], "hi") == 0 || strcmp(tok[7], "lo") == 0)) {
		snprintf(reply, cap, "Err - alert add <ch> <type> <below|above> <threshold> <clear> <hi|lo> <text>");
		return true;
	}
	r.channel = (uint8_t)ch;
	r.lpp_type = (uint8_t)type;
	r.above = strcmp(tok[4], "above") == 0;
	r.high_pri = strcmp(tok[7], "hi") == 0;
	if (r.above ? r.clear > r.threshold : r.clear < r.threshold) {
		snprintf(reply, cap, "Err - clear must be %s the threshold", r.above ? "at or below" : "at or above");
		return true;
	}
	if (strlen(tok[8]) > SENSOR_RULE_TEXT_MAX) {
		snprintf(reply, cap, "Err - text max %d chars", SENSOR_RULE_TEXT_MAX);
		return true;
	}
	if (num_rules >= SENSOR_MAX_RULES) {
		snprintf(reply, cap, "Err - max %d alerts", SENSOR_MAX_RULES);
		return true;
	}
	strcpy(r.text, tok[8]);
	rules[num_rules++] = r;
	resetStates();
	*changed = true;
	snprintf(reply, cap, "OK");
	return true;
}

size_t SensorRules::save(uint8_t *buf, size_t cap) const
{
	if (cap < SENSOR_RULES_BLOB_MAX) return 0;
	size_t o = 0;
	buf[o++] = BLOB_VERSION;
	put32(&buf[o], read_interval_secs); o += 4;
	buf[o++] = num_rules;
	for (int i = 0; i < num_rules; i++) {
		const SensorRule &r = rules[i];
		buf[o++] = r.channel;
		buf[o++] = r.lpp_type;
		buf[o++] = r.above;
		buf[o++] = r.high_pri;
		memcpy(&buf[o], &r.threshold, 4); o += 4;
		memcpy(&buf[o], &r.clear, 4); o += 4;
		uint8_t len = (uint8_t)strnlen(r.text, SENSOR_RULE_TEXT_MAX);
		buf[o++] = len;
		memcpy(&buf[o], r.text, len); o += len;
	}
	buf[o++] = num_series;
	for (int i = 0; i < num_series; i++) {
		const SensorSeriesCfg &s = series[i];
		buf[o++] = s.channel;
		buf[o++] = s.lpp_type;
		memcpy(&buf[o], &s.slots, 2); o += 2;
		put32(&buf[o], s.interval_secs); o += 4;
	}
	return o;
}

bool SensorRules::load(const uint8_t *buf, size_t len)
{
	SensorRules t;
	size_t o = 0;
	if (len < 7 || buf[o++] != BLOB_VERSION) return false;
	t.read_interval_secs = get32(&buf[o]); o += 4;
	if (t.read_interval_secs < SENSOR_READ_INTERVAL_MIN || t.read_interval_secs > SENSOR_READ_INTERVAL_MAX) return false;
	t.num_rules = buf[o++];
	if (t.num_rules > SENSOR_MAX_RULES) return false;
	for (int i = 0; i < t.num_rules; i++) {
		SensorRule &r = t.rules[i];
		if (o + 13 > len) return false;
		r.channel = buf[o++];
		r.lpp_type = buf[o++];
		r.above = buf[o++] != 0;
		r.high_pri = buf[o++] != 0;
		memcpy(&r.threshold, &buf[o], 4); o += 4;
		memcpy(&r.clear, &buf[o], 4); o += 4;
		uint8_t tl = buf[o++];
		if (tl == 0 || tl > SENSOR_RULE_TEXT_MAX || o + tl > len) return false;
		memcpy(r.text, &buf[o], tl); o += tl;
		r.text[tl] = 0;
		if (typeFromName(typeName(r.lpp_type)) != r.lpp_type) return false;
	}
	if (o + 1 > len) return false;
	t.num_series = buf[o++];
	if (t.num_series > SENSOR_MAX_SERIES) return false;
	for (int i = 0; i < t.num_series; i++) {
		SensorSeriesCfg &s = t.series[i];
		if (o + 8 > len) return false;
		s.channel = buf[o++];
		s.lpp_type = buf[o++];
		memcpy(&s.slots, &buf[o], 2); o += 2;
		s.interval_secs = get32(&buf[o]); o += 4;
		if (s.slots < 2 || typeFromName(typeName(s.lpp_type)) != s.lpp_type) return false;
	}
	if (o != len || t.slotsUsed() > SENSOR_SERIES_SLOTS) return false;
	*this = t;
	resetStates();
	return true;
}

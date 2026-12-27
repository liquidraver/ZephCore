/*
 * SPDX-License-Identifier: MIT
 * FwdFilter - dead-pair back-off for flood requests on a repeater
 */

#include "FwdFilter.h"

#include <stdio.h>
#include <string.h>

using mesh::Packet;

static const uint8_t BLOB_MAGIC = 'F';
static const uint8_t BLOB_VERSION = 3;

static_assert(sizeof(FwdFilter::Slot) == 16, "slot layout");

/* Minutes from `t` to `now` on the 16-bit clock. */
static inline uint16_t age(uint16_t now, uint16_t t)
{
	return (uint16_t)(now - t);
}

bool FwdFilter::isAddressedTo(const Packet* pkt, uint8_t self_hash)
{
	switch (pkt->getPayloadType()) {
	case PAYLOAD_TYPE_REQ:
	case PAYLOAD_TYPE_RESPONSE:
	case PAYLOAD_TYPE_TXT_MSG:
	case PAYLOAD_TYPE_PATH:
	case PAYLOAD_TYPE_ANON_REQ:
		return pkt->payload_len >= 1 && pkt->payload[0] == self_hash;
	default:
		return false;
	}
}

FwdFilter::Slot* FwdFilter::find(bool anon, const uint8_t* key, uint8_t dst)
{
	for (int i = 0; i < SLOTS; i++) {
		Slot& s = _slots[i];
		if ((s.flags & F_USED) && ((s.flags & F_ANON) != 0) == anon && s.dst == dst &&
		    memcmp(s.key, key, sizeof(s.key)) == 0) {
			_last = i;
			return &s;
		}
	}
	return nullptr;
}

/* A free slot, else the least worth keeping: live pairs and dead pairs idle for
 * KEEP_DEAD_MIN before recently heard dead ones, then the lowest streak plus
 * rate, then the longest unheard. */
FwdFilter::Slot* FwdFilter::allocate(uint16_t now)
{
	int victim = -1;
	bool v_keep = false;
	unsigned v_score = 0;
	uint16_t v_age = 0;
	for (int i = 0; i < SLOTS; i++) {
		const Slot& s = _slots[i];
		if (!(s.flags & F_USED)) {
			victim = i;
			break;
		}
		bool keep = (s.flags & F_DEAD) && age(now, s.t_use) < KEEP_DEAD_MIN;
		unsigned score = (unsigned)s.streak + s.rate;
		uint16_t a = age(now, s.t_use);
		if (victim < 0 || keep < v_keep || (keep == v_keep && (score < v_score ||
		    (score == v_score && a > v_age)))) {
			victim = i;
			v_keep = keep;
			v_score = score;
			v_age = a;
		}
	}
	_last = victim;
	if (_slots[victim].flags & F_USED) emit(EV_EVICT, _slots[victim], now);
	memset(&_slots[victim], 0, sizeof(Slot));
	return &_slots[victim];
}

/* The requester's entry, a free one, else the one with the shortest streak,
 * then the longest unheard. */
FwdFilter::Requester* FwdFilter::requesterFor(bool anon, const uint8_t* key, uint16_t now)
{
	for (int i = 0; i < RQ_SLOTS; i++) {
		Requester& r = _rq[i];
		if ((r.flags & F_USED) && ((r.flags & F_ANON) != 0) == anon && memcmp(r.key, key, sizeof(r.key)) == 0) {
			return &r;
		}
	}
	int victim = 0;
	for (int i = 0; i < RQ_SLOTS; i++) {
		const Requester& r = _rq[i];
		const Requester& v = _rq[victim];
		if (!(r.flags & F_USED)) {
			victim = i;
			break;
		}
		if (r.streak < v.streak || (r.streak == v.streak && age(now, r.t_use) > age(now, v.t_use))) victim = i;
	}
	Requester& r = _rq[victim];
	memset(&r, 0, sizeof(r));
	memcpy(r.key, key, sizeof(r.key));
	r.flags = F_USED | (anon ? F_ANON : 0);
	r.t_use = now;
	r.t_fwd = (uint16_t)(now - HOLD_MIN);  /* never forwarded: the first hold is open */
	return &r;
}

bool FwdFilter::sweeping(const Requester& r, uint16_t now)
{
	if (!(r.flags & F_USED) || r.streak < SWEEP_AFTER) return false;
	if (!(r.flags & F_SPAN) && age(now, r.t_streak) < SPAN_MIN) return false;
	int n = 0;
	for (int i = 0; i < 4; i++) {
		for (uint8_t b = r.targets[i]; b; b &= (uint8_t)(b - 1)) n++;
	}
	return n >= SWEEP_TARGETS;
}

/* The pair's unanswered requests are spread over long enough for it to die. */
bool FwdFilter::spanMet(const Slot& s, uint16_t now)
{
	if (s.flags & F_SPAN) return true;
	uint16_t span = (s.flags & F_ANSWERED) ? ANSWERED_SPAN_MIN : SPAN_MIN;
	return s.streak > 0 && age(now, s.t_streak) >= span;
}

int FwdFilter::numSweepers(uint16_t now) const
{
	int n = 0;
	for (int i = 0; i < RQ_SLOTS; i++) n += sweeping(_rq[i], now) ? 1 : 0;
	return n;
}

bool FwdFilter::onRequest(const Packet* pkt, uint16_t now, bool enforce, uint8_t self_hash, bool sweep)
{
	_last = -1;
	_last_swept = false;
	if (!pkt->isRouteFlood()) return false;
	uint8_t type = pkt->getPayloadType();
	bool anon;
	uint8_t key[4] = {};
	if (type == PAYLOAD_TYPE_REQ && pkt->payload_len >= 2) {
		anon = false;
		key[0] = pkt->payload[1];
	} else if (type == PAYLOAD_TYPE_ANON_REQ && pkt->payload_len >= 1 + PUB_KEY_SIZE) {
		anon = true;
		memcpy(key, &pkt->payload[1], sizeof(key));
	} else {
		return false;
	}
	if (isAddressedTo(pkt, self_hash)) return false;

	uint8_t dst = pkt->payload[0];
	Slot* s = find(anon, key, dst);
	if (!s) {
		s = allocate(now);
		memcpy(s->key, key, sizeof(key));
		s->dst = dst;
		s->flags = F_USED | (anon ? F_ANON : 0);
	}
	s->t_use = now;
	if (s->rate < 255) s->rate++;
	_dirty = true;

	/* The sweeper rule judges the requester as it was before this request. */
	Requester* r = requesterFor(anon, key, now);
	bool swept = enforce && sweep && sweeping(*r, now) &&
		     ((s->flags & (F_ANSWERED | F_DEAD)) != F_ANSWERED) && age(now, r->t_fwd) < HOLD_MIN;
	if (r->streak == 0) {
		r->t_streak = now;
		r->flags &= ~F_SPAN;
	} else if (age(now, r->t_streak) >= SPAN_MIN) {
		r->flags |= F_SPAN;
	}
	if (r->streak < 255) r->streak++;
	r->targets[(dst >> 3) & 3] |= (uint8_t)(1 << (dst & 7));
	r->t_use = now;

	bool span = spanMet(*s, now);
	if (span) s->flags |= F_SPAN;  /* latched before the minute clock can wrap past it */
	if (s->streak >= DEAD_AFTER && span) {
		if (!(s->flags & F_DEAD)) {
			s->flags |= F_DEAD;
			_urgent = true;
			emit(EV_DEAD, *s, now);
		}
		if (enforce && age(now, s->t_fwd) < HOLD_MIN) {
			if (s->refused < 0xFFFF) s->refused++;
			if (anon) _refused_anon++; else _refused_req++;
			return true;
		}
		if (enforce && !swept) {
			_probes++;
			emit(EV_PROBE, *s, now);
		}
	}
	if (swept) {
		_refused_sweep++;
		_last_swept = true;
		return true;
	}
	r->t_fwd = now;
	s->t_fwd = now;
	if (s->streak == 0) {
		s->t_streak = now;
		s->flags &= ~F_SPAN;
	}
	if (s->streak < STREAK_MAX) s->streak++;
	return false;
}

void FwdFilter::noteReply(const Packet* pkt, uint16_t now)
{
	uint8_t type = pkt->getPayloadType();
	if ((type != PAYLOAD_TYPE_RESPONSE && type != PAYLOAD_TYPE_PATH && type != PAYLOAD_TYPE_TXT_MSG) ||
	    pkt->payload_len < 2) {
		return;
	}
	uint8_t requester = pkt->payload[0], target = pkt->payload[1];
	for (int i = 0; i < SLOTS; i++) {
		Slot& s = _slots[i];
		if (!(s.flags & F_USED) || s.key[0] != requester || s.dst != target) continue;
		if (s.flags & F_DEAD) {
			_urgent = true;
			emit(EV_ALIVE, s, now);
		} else if (s.streak > 0) {
			emit(EV_ANSWER, s, now);
		}
		s.flags &= ~(F_DEAD | F_SPAN);
		s.flags |= F_ANSWERED;
		s.streak = 0;
		s.t_use = now;
		_dirty = true;
	}
	for (int i = 0; i < RQ_SLOTS; i++) {
		Requester& r = _rq[i];
		if (!(r.flags & F_USED) || r.key[0] != requester) continue;
		if (!(r.targets[(target >> 3) & 3] & (uint8_t)(1 << (target & 7)))) continue;  /* not one it asked */
		r.flags &= ~F_SPAN;
		r.streak = 0;
		memset(r.targets, 0, sizeof(r.targets));
	}
}

void FwdFilter::hourly(uint16_t now)
{
	for (int i = 0; i < SLOTS; i++) {
		Slot& s = _slots[i];
		if (!(s.flags & F_USED)) continue;
		if (age(now, s.t_use) >= TIMEOUT_MIN) {
			if (s.flags & F_DEAD) _urgent = true;
			emit(EV_TIMEOUT, s, now);
			memset(&s, 0, sizeof(s));
			_timed_out++;
			_dirty = true;
			continue;
		}
		if (s.rate) {
			s.rate >>= 1;
			_dirty = true;
		}
		/* Latch the span before the minute clock can wrap past it. */
		if (!(s.flags & F_SPAN) && spanMet(s, now)) {
			s.flags |= F_SPAN;
			_dirty = true;
		}
	}
	for (int i = 0; i < RQ_SLOTS; i++) {
		Requester& r = _rq[i];
		if (!(r.flags & F_USED)) continue;
		if (age(now, r.t_use) >= RQ_IDLE_MIN) {
			memset(&r, 0, sizeof(r));
		} else if (r.streak > 0 && age(now, r.t_streak) >= SPAN_MIN) {
			r.flags |= F_SPAN;
		}
	}
	_last = -1;
}

void FwdFilter::clear()
{
	memset(_slots, 0, sizeof(_slots));
	memset(_rq, 0, sizeof(_rq));
	_last = -1;
	_last_swept = false;
	clearCounters();
	_dirty = _urgent = false;
}

void FwdFilter::clearCounters()
{
	_refused_req = _refused_anon = _probes = _timed_out = _refused_sweep = 0;
}

int FwdFilter::numUsed() const
{
	int n = 0;
	for (int i = 0; i < SLOTS; i++) n += (_slots[i].flags & F_USED) ? 1 : 0;
	return n;
}

int FwdFilter::numDead() const
{
	int n = 0;
	for (int i = 0; i < SLOTS; i++) n += (_slots[i].flags & (F_USED | F_DEAD)) == (F_USED | F_DEAD) ? 1 : 0;
	return n;
}

void FwdFilter::fmtPair(char* out, size_t cap, const Slot& s)
{
	if (s.flags & F_ANON) {
		snprintf(out, cap, "%02x%02x%02x%02x>%02x", s.key[0], s.key[1], s.key[2], s.key[3], s.dst);
	} else {
		snprintf(out, cap, "%02x>%02x", s.key[0], s.dst);
	}
}

const char* FwdFilter::eventName(Event ev)
{
	static const char* const names[] = {"dead", "alive", "answer", "probe", "evict", "timeout"};
	return ev <= EV_TIMEOUT ? names[ev] : "?";
}

/* ---- storage ---- */

static void put16(uint8_t* p, uint16_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
}

static uint16_t get16(const uint8_t* p)
{
	return (uint16_t)(p[0] | (p[1] << 8));
}

/* Record: key[4], dst, flags (F_ANON, F_DEAD, F_ANSWERED) | streak << 3, rate, refused,
 * then the ages of the three times, all little-endian. */
bool FwdFilter::save(Put put, void* ctx, uint16_t now) const
{
	uint8_t hdr[HDR_SIZE] = {BLOB_MAGIC, BLOB_VERSION, (uint8_t)numUsed(), 0};
	if (!put(hdr, sizeof(hdr), ctx)) return false;
	for (int i = 0; i < SLOTS; i++) {
		const Slot& s = _slots[i];
		if (!(s.flags & F_USED)) continue;
		uint8_t r[REC_SIZE];
		memcpy(r, s.key, 4);
		r[4] = s.dst;
		r[5] = (uint8_t)(((s.flags >> 1) & 0x07) | ((s.streak & 0x1F) << 3));
		r[6] = s.rate;
		put16(&r[7], s.refused);
		put16(&r[9], age(now, s.t_streak));
		put16(&r[11], age(now, s.t_fwd));
		put16(&r[13], age(now, s.t_use));
		if (!put(r, sizeof(r), ctx)) return false;
	}
	return true;
}

bool FwdFilter::load(Get get, void* ctx, size_t total_len, uint16_t now)
{
	clear();
	uint8_t hdr[HDR_SIZE];
	if (total_len < HDR_SIZE || !get(hdr, sizeof(hdr), ctx)) return false;
	if (hdr[0] != BLOB_MAGIC || hdr[1] != BLOB_VERSION || hdr[2] > SLOTS || hdr[3] != 0 ||
	    total_len != HDR_SIZE + (size_t)hdr[2] * REC_SIZE) {
		return false;
	}
	int n = 0;
	for (int k = 0; k < hdr[2]; k++) {
		uint8_t r[REC_SIZE];
		if (!get(r, sizeof(r), ctx)) {
			clear();
			return false;
		}
		uint16_t use_age = get16(&r[13]);
		if (use_age >= TIMEOUT_MIN) {
			_dirty = true;
			continue;
		}
		Slot& s = _slots[n++];
		memcpy(s.key, r, 4);
		s.dst = r[4];
		s.flags = (uint8_t)(F_USED | ((r[5] & 0x07) << 1));
		if (s.flags & F_DEAD) s.flags |= F_SPAN;
		s.streak = (uint8_t)(r[5] >> 3);
		s.rate = r[6];
		s.refused = get16(&r[7]);
		s.t_streak = (uint16_t)(now - get16(&r[9]));
		s.t_fwd = (uint16_t)(now - get16(&r[11]));
		s.t_use = (uint16_t)(now - use_age);
	}
	return true;
}

/* ---- text commands ---- */

/* Appends `item` (with a leading separator) if it fits with room for a
 * trailing '+'; otherwise appends '+' and returns false. */
static bool appendItem(char* reply, size_t cap, size_t* len, const char* item, char sep)
{
	size_t need = strlen(item) + 1;
	if (*len + need + 2 > cap) {
		if (*len + 2 <= cap) {
			reply[(*len)++] = '+';
			reply[*len] = 0;
		}
		return false;
	}
	reply[(*len)++] = sep;
	strcpy(&reply[*len], item);
	*len += need - 1;
	return true;
}

static void fmtAge(char* out, size_t cap, uint16_t minutes)
{
	if (minutes < 60) {
		snprintf(out, cap, "%um", (unsigned)minutes);
	} else if (minutes < 48 * 60) {
		snprintf(out, cap, "%uh", (unsigned)(minutes / 60));
	} else {
		snprintf(out, cap, "%ud", (unsigned)(minutes / (24 * 60)));
	}
}

/* Sweepers, "bf>* u212 3m" (unanswered, last heard), then dead pairs, most
 * refused first: "b1>80 r47 5m" (refused, last heard). */
void FwdFilter::listDead(char* reply, size_t cap, uint16_t now) const
{
	bool shown[SLOTS] = {};
	size_t len = (size_t)snprintf(reply, cap, ">");
	int listed = 0;
	for (int i = 0; i < RQ_SLOTS; i++) {
		const Requester& r = _rq[i];
		if (!sweeping(r, now)) continue;
		char ago[8], item[32];
		fmtAge(ago, sizeof(ago), age(now, r.t_use));
		if (r.flags & F_ANON) {
			snprintf(item, sizeof(item), "%02x%02x%02x%02x>* u%u %s", r.key[0], r.key[1], r.key[2], r.key[3],
				 (unsigned)r.streak, ago);
		} else {
			snprintf(item, sizeof(item), "%02x>* u%u %s", r.key[0], (unsigned)r.streak, ago);
		}
		if (!appendItem(reply, cap, &len, item, ' ')) return;
		listed++;
	}
	for (;;) {
		int best = -1;
		for (int i = 0; i < SLOTS; i++) {
			const Slot& s = _slots[i];
			if (shown[i] || (s.flags & (F_USED | F_DEAD)) != (F_USED | F_DEAD)) continue;
			if (best < 0 || s.refused > _slots[best].refused) best = i;
		}
		if (best < 0) break;
		shown[best] = true;
		char pair[16], ago[8], item[32];
		fmtPair(pair, sizeof(pair), _slots[best]);
		fmtAge(ago, sizeof(ago), age(now, _slots[best].t_use));
		snprintf(item, sizeof(item), "%s r%u %s", pair, (unsigned)_slots[best].refused, ago);
		if (!appendItem(reply, cap, &len, item, ' ')) return;
		listed++;
	}
	if (listed == 0) snprintf(reply, cap, "> (none)");
}

/* Busiest pairs first: "22>67 40/h dead", "ec>bc 12/h", "5f>80 2/h u5". The
 * rate is the hourly-halved count over two. */
void FwdFilter::listTop(char* reply, size_t cap) const
{
	bool shown[SLOTS] = {};
	size_t len = (size_t)snprintf(reply, cap, ">");
	int listed = 0;
	for (;;) {
		int best = -1;
		for (int i = 0; i < SLOTS; i++) {
			if (shown[i] || !(_slots[i].flags & F_USED)) continue;
			if (best < 0 || _slots[i].rate > _slots[best].rate) best = i;
		}
		if (best < 0) break;
		shown[best] = true;
		const Slot& s = _slots[best];
		char pair[16], item[32];
		fmtPair(pair, sizeof(pair), s);
		int k = snprintf(item, sizeof(item), "%s %u%s/h", pair, (unsigned)((s.rate + 1) / 2),
				 s.rate == 255 ? "+" : "");
		if (s.flags & F_DEAD) {
			snprintf(item + k, sizeof(item) - k, " dead");
		} else if (s.streak > 0) {
			snprintf(item + k, sizeof(item) - k, " u%u", (unsigned)s.streak);
		}
		if (!appendItem(reply, cap, &len, item, ' ')) return;
		listed++;
	}
	if (listed == 0) snprintf(reply, cap, "> (none)");
}

FwdFilter::Cmd FwdFilter::command(const char* line, char* reply, size_t cap, uint16_t now, bool enabled, bool sweep)
{
	while (*line == ' ') line++;
	if (strncmp(line, "filter", 6) != 0 || (line[6] != 0 && line[6] != ' ')) return CMD_NOT_OURS;
	const char* arg = line + 6;
	while (*arg == ' ') arg++;
	size_t n = strlen(arg);
	while (n > 0 && arg[n - 1] == ' ') n--;

	if (n == 0 || (n == 6 && strncmp(arg, "status", 6) == 0)) {
		snprintf(reply, cap, "> %s, pairs %d/%d, dead %d, refused req:%u anon:%u, probes %u, timed out %u, "
			 "sweepers %s %d, refused %u",
			 enabled ? "on" : "off", numUsed(), SLOTS, numDead(), (unsigned)_refused_req,
			 (unsigned)_refused_anon, (unsigned)_probes, (unsigned)_timed_out, sweep ? "on" : "off",
			 numSweepers(now), (unsigned)_refused_sweep);
		return CMD_DONE;
	}
	if (n == 11 && strncmp(arg, "sweepers on", 11) == 0) {
		snprintf(reply, cap, "OK - sweepers on");
		return CMD_SWEEP_ON;
	}
	if (n == 12 && strncmp(arg, "sweepers off", 12) == 0) {
		snprintf(reply, cap, "OK - sweepers off");
		return CMD_SWEEP_OFF;
	}
	if (n == 2 && strncmp(arg, "on", 2) == 0) {
		snprintf(reply, cap, "OK - filter on");
		return CMD_ON;
	}
	if (n == 3 && strncmp(arg, "off", 3) == 0) {
		snprintf(reply, cap, "OK - filter off");
		return CMD_OFF;
	}
	if (n == 4 && strncmp(arg, "dead", 4) == 0) {
		listDead(reply, cap, now);
		return CMD_DONE;
	}
	if (n == 3 && strncmp(arg, "top", 3) == 0) {
		listTop(reply, cap);
		return CMD_DONE;
	}
	if (n == 5 && strncmp(arg, "clear", 5) == 0) {
		clear();
		snprintf(reply, cap, "OK");
		return CMD_CLEARED;
	}
	snprintf(reply, cap, "Err - filter [on|off|status|dead|top|clear|sweepers on|off]");
	return CMD_DONE;
}

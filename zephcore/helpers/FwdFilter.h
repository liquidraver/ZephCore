/*
 * SPDX-License-Identifier: MIT
 * FwdFilter - dead-pair back-off for flood requests on a repeater
 *
 * Tracks flood REQ and ANON_REQ by (requester, target) pair. A pair whose
 * requests go unanswered DEAD_AFTER times over at least SPAN_MIN is dead: one
 * request per HOLD_MIN is forwarded, the rest are refused, until a reply from
 * the target to the requester is heard. A pair that has been answered dies only
 * after ANSWERED_SPAN_MIN without a reply. A requester with SWEEP_AFTER unanswered
 * requests to SWEEP_TARGETS targets over SPAN_MIN is a sweeper: one of its
 * requests per HOLD_MIN is forwarded, except to targets that have answered it,
 * until a reply to it from one of the targets it asked is heard. Pure logic
 * and its text commands, no I/O; times are a 16-bit minute clock supplied by
 * the caller
 * (devdocs/lld/07-server-roles.md section 35).
 */

#pragma once

#include <mesh/Packet.h>
#include <stddef.h>
#include <stdint.h>

class FwdFilter {
public:
	static constexpr int SLOTS = 128;
	static constexpr uint8_t DEAD_AFTER = 8;           /* unanswered requests */
	static constexpr uint16_t SPAN_MIN = 120;          /* ... spread over at least this */
	static constexpr uint16_t ANSWERED_SPAN_MIN = 7 * 24 * 60;  /* ... or this, once a reply was heard */
	static constexpr uint16_t HOLD_MIN = 60;           /* a dead pair: one forward per hold */
	static constexpr uint16_t TIMEOUT_MIN = 7 * 24 * 60;  /* forgotten when unheard this long */
	static constexpr uint16_t KEEP_DEAD_MIN = 6 * 60;  /* a dead pair outranks live ones this long */
	static constexpr uint8_t STREAK_MAX = 31;
	static constexpr int RQ_SLOTS = 16;
	static constexpr uint8_t SWEEP_AFTER = 16;         /* unanswered requests of one requester */
	static constexpr int SWEEP_TARGETS = 8;            /* ... to at least this many targets */
	static constexpr uint16_t RQ_IDLE_MIN = 24 * 60;   /* a requester is forgotten when unheard this long */

	/* The stored table: 4-byte header, then REC_SIZE bytes per pair. */
	static constexpr size_t HDR_SIZE = 4;
	static constexpr size_t REC_SIZE = 15;
	static constexpr size_t BLOB_MAX = HDR_SIZE + SLOTS * REC_SIZE;

	enum Cmd : uint8_t { CMD_NOT_OURS, CMD_DONE, CMD_CLEARED, CMD_ON, CMD_OFF, CMD_SWEEP_ON, CMD_SWEEP_OFF };

	struct Slot {
		uint8_t key[4];   /* REQ: source byte, then zeros; ANON_REQ: sender key prefix */
		uint8_t dst;      /* target hash byte */
		uint8_t flags;    /* F_* */
		uint8_t streak;   /* forwarded requests since the last reply, at most STREAK_MAX */
		uint8_t rate;     /* requests, halved every hour */
		uint16_t refused;
		uint16_t t_streak, t_fwd, t_use;  /* minute clock: streak start, last forward, last heard */
	};
	/* F_ANSWERED: a reply was heard. F_SPAN is not in the stored table: a dead
	 * pair has it, a live one meets its span again from the stored age. */
	enum : uint8_t { F_USED = 1, F_ANON = 2, F_DEAD = 4, F_ANSWERED = 8, F_SPAN = 16 };

	/* One requester across all its targets (RAM only). F_USED, F_ANON, F_SPAN. */
	struct Requester {
		uint8_t key[4];
		uint8_t flags;
		uint8_t streak;      /* requests since the last reply to it, at most 255 */
		uint16_t t_streak, t_fwd, t_use;
		uint8_t targets[4];  /* bit (target & 31): targets asked since the last reply */
	};

	/* Changes reported to an optional hook (diagnostic logging): a pair died,
	 * revived, was answered after `streak` unanswered requests, had a probe
	 * forwarded, was evicted or timed out. The slot is as it was before a
	 * reset or removal. */
	enum Event : uint8_t { EV_DEAD, EV_ALIVE, EV_ANSWER, EV_PROBE, EV_EVICT, EV_TIMEOUT };
	typedef void (*EventFn)(Event ev, const Slot& s, uint16_t now, void* ctx);
	void setEventHook(EventFn fn, void* ctx) { _hook = fn; _hook_ctx = ctx; }
	static const char* eventName(Event ev);
	static void formatPair(char* out, size_t cap, const Slot& s) { fmtPair(out, cap, s); }

	/* True if the packet's first payload byte is `self_hash` on a type that
	 * starts with a destination hash. */
	static bool isAddressedTo(const mesh::Packet* pkt, uint8_t self_hash);

	/* A flood REQ or ANON_REQ this node would forward: tracks its pair and its
	 * requester and returns true if it is refused (only when `enforce`; the
	 * sweeper rule only when `sweep` too). Requests addressed to this node are
	 * not tracked. Call once per distinct packet. */
	bool onRequest(const mesh::Packet* pkt, uint16_t now, bool enforce, uint8_t self_hash, bool sweep = true);

	/* Any received RESPONSE, PATH or TXT_MSG: a reply revives its pairs and
	 * clears every requester with that first key byte that has asked the
	 * replying target (by its target set). */
	void noteReply(const mesh::Packet* pkt, uint16_t now);

	/* Once an hour: forget pairs unheard for TIMEOUT_MIN and requesters unheard
	 * for RQ_IDLE_MIN, halve the rates. */
	void hourly(uint16_t now);

	/* Forget every pair and requester and zero the counters. */
	void clear();
	void clearCounters();

	/* Unsaved changes, and changes worth saving soon (a pair died or revived). */
	bool dirty() const { return _dirty; }
	bool urgent() const { return _urgent; }
	void markSaved() { _dirty = _urgent = false; }

	int numUsed() const;
	int numDead() const;
	const Slot& slot(int i) const { return _slots[i]; }
	uint32_t refusedReq() const { return _refused_req; }
	uint32_t refusedAnon() const { return _refused_anon; }
	uint32_t probes() const { return _probes; }
	uint32_t timedOut() const { return _timed_out; }
	uint32_t refusedSweep() const { return _refused_sweep; }
	int numSweepers(uint16_t now) const;

	/* The pair of the last onRequest() call, or null if it was not tracked, and
	 * whether that call was refused by the sweeper rule. */
	const Slot* lastSlot() const { return _last < 0 ? nullptr : &_slots[_last]; }
	bool lastSwept() const { return _last_swept; }

	/* Writes the table through `put`; false if a put failed. */
	typedef bool (*Put)(const uint8_t* buf, size_t len, void* ctx);
	bool save(Put put, void* ctx, uint16_t now) const;

	/* Replaces the table with a stored one of `total_len` bytes, read through
	 * `get` (exactly `len` bytes or false). False if it is not a valid table:
	 * the table is then empty. Pairs unheard for TIMEOUT_MIN are dropped. */
	typedef bool (*Get)(uint8_t* buf, size_t len, void* ctx);
	bool load(Get get, void* ctx, size_t total_len, uint16_t now);

	/* Runs `filter ...`. CMD_NOT_OURS if the line is not a filter command;
	 * CMD_ON / CMD_OFF and CMD_SWEEP_ON / CMD_SWEEP_OFF ask the caller to store
	 * a switch; CMD_CLEARED asks it to store the empty table. */
	Cmd command(const char* line, char* reply, size_t cap, uint16_t now, bool enabled, bool sweep = true);

private:
	Slot _slots[SLOTS] = {};
	Requester _rq[RQ_SLOTS] = {};
	int _last = -1;
	bool _last_swept = false;
	EventFn _hook = nullptr;
	void* _hook_ctx = nullptr;
	bool _dirty = false, _urgent = false;
	uint32_t _refused_req = 0, _refused_anon = 0, _probes = 0, _timed_out = 0, _refused_sweep = 0;

	Slot* find(bool anon, const uint8_t* key, uint8_t dst);
	Slot* allocate(uint16_t now);
	Requester* requesterFor(bool anon, const uint8_t* key, uint16_t now);
	static bool sweeping(const Requester& r, uint16_t now);
	static bool spanMet(const Slot& s, uint16_t now);
	void emit(Event ev, const Slot& s, uint16_t now) const { if (_hook) _hook(ev, s, now, _hook_ctx); }
	static void fmtPair(char* out, size_t cap, const Slot& s);
	void listDead(char* reply, size_t cap, uint16_t now) const;
	void listTop(char* reply, size_t cap) const;
};

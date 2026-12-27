#include "test.h"
#include <FwdFilter.h>
#include <string.h>
#include <string>
#include <vector>
using namespace mesh;

static const uint8_t SELF = 0x42;

static Packet req(uint8_t dst, uint8_t src, uint8_t route = ROUTE_TYPE_FLOOD) {
    Packet p;
    p.header = route | (PAYLOAD_TYPE_REQ << PH_TYPE_SHIFT);
    p.payload[0] = dst; p.payload[1] = src; p.payload_len = 20;
    return p;
}
static Packet anon(uint8_t dst, uint32_t key) {
    Packet p;
    p.header = ROUTE_TYPE_FLOOD | (PAYLOAD_TYPE_ANON_REQ << PH_TYPE_SHIFT);
    p.payload[0] = dst;
    p.payload[1] = (uint8_t)(key >> 24); p.payload[2] = (uint8_t)(key >> 16);
    p.payload[3] = (uint8_t)(key >> 8); p.payload[4] = (uint8_t)key;
    p.payload_len = 1 + PUB_KEY_SIZE + 2 + 16;
    return p;
}
static Packet reply(uint8_t type, uint8_t dst, uint8_t src, uint8_t route = ROUTE_TYPE_DIRECT) {
    Packet p;
    p.header = route | (type << PH_TYPE_SHIFT);
    p.payload[0] = dst; p.payload[1] = src; p.payload_len = 20;
    return p;
}
/* Sends `n` requests `gap` minutes apart from `t`; returns how many were refused. */
static int burst(FwdFilter& f, const Packet& p, uint16_t& t, int n, uint16_t gap, bool enforce = true) {
    int refused = 0;
    for (int i = 0; i < n; i++, t += gap) refused += f.onRequest(&p, t, enforce, SELF) ? 1 : 0;
    return refused;
}
static FwdFilter::Cmd run(FwdFilter& f, const char* line, char* r, uint16_t now = 0, bool on = true) {
    r[0] = 0;
    return f.command(line, r, 161, now, on);
}

struct Mem { std::vector<uint8_t> b; size_t pos = 0; };
static bool memPut(const uint8_t* buf, size_t len, void* ctx) {
    Mem* m = (Mem*)ctx; m->b.insert(m->b.end(), buf, buf + len); return true;
}
static bool memGet(uint8_t* buf, size_t len, void* ctx) {
    Mem* m = (Mem*)ctx;
    if (m->pos + len > m->b.size()) return false;
    memcpy(buf, &m->b[m->pos], len); m->pos += len; return true;
}

TEST(filter_dead_rule, "UNIT-FILTER-001", "A pair is dead after 8 unanswered requests over 2 h; one per hour passes") {
    FwdFilter f;
    Packet p = req(0x80, 0xB1);
    uint16_t t = 0;
    // 8 requests within an hour: many, but not old enough.
    CHECK(burst(f, p, t, 8, 5) == 0); CHECK(f.numDead() == 0);
    // Still unanswered at 2 h: dead. The last forward was 85 min ago, so this one
    // passes as the hour's probe; the hold then counts from it.
    CHECK(!f.onRequest(&p, 120, true, SELF)); CHECK(f.numDead() == 1); CHECK(f.urgent());
    CHECK(f.probes() == 1);
    CHECK(f.onRequest(&p, 150, true, SELF));
    CHECK(f.onRequest(&p, 179, true, SELF));
    CHECK(!f.onRequest(&p, 180, true, SELF)); CHECK(f.probes() == 2);
    CHECK(f.onRequest(&p, 181, true, SELF));
    CHECK(f.refusedReq() == 3 && f.refusedAnon() == 0);
    // Seven unanswered over many hours is not enough.
    FwdFilter g;
    Packet q = req(0x15, 0xB1); t = 0;
    CHECK(burst(g, q, t, 7, 60) == 0); CHECK(g.numDead() == 0);
    // Off: the state still grows and the pair dies, nothing is refused.
    FwdFilter h; t = 0;
    CHECK(burst(h, p, t, 20, 15, false) == 0); CHECK(h.numDead() == 1);
    CHECK(h.refusedReq() == 0 && h.probes() == 0);
    // Switched on later it uses what it gathered.
    CHECK(h.onRequest(&p, t, true, SELF));
}

TEST(filter_reply, "UNIT-FILTER-002", "Any reply from the target revives the pair; ANON pairs keyed by sender key") {
    FwdFilter f;
    Packet p = req(0x80, 0xB1);
    uint16_t t = 0;
    burst(f, p, t, 10, 15);
    CHECK(f.numDead() == 1);
    f.markSaved();
    // Replies for other pairs change nothing.
    Packet other = reply(PAYLOAD_TYPE_RESPONSE, 0x80, 0xB1);   // the wrong way round
    f.noteReply(&other, t); CHECK(f.numDead() == 1);
    Packet ack = reply(PAYLOAD_TYPE_ACK, 0xB1, 0x80);
    f.noteReply(&ack, t); CHECK(f.numDead() == 1);
    // A direct RESPONSE, a flooded PATH or a TXT_MSG from 80 to B1 revives it.
    uint8_t types[] = {PAYLOAD_TYPE_RESPONSE, PAYLOAD_TYPE_PATH, PAYLOAD_TYPE_TXT_MSG};
    for (uint8_t ty : types) {
        Packet r = reply(ty, 0xB1, 0x80, ty == PAYLOAD_TYPE_PATH ? ROUTE_TYPE_FLOOD : ROUTE_TYPE_DIRECT);
        f.clear();
        burst(f, p, t, 10, 15);
        CHECK(f.numDead() == 1);
        f.markSaved();
        f.noteReply(&r, t);
        CHECK(f.numDead() == 0); CHECK(f.urgent());
        CHECK(!f.onRequest(&p, t, true, SELF));
    }
    // ANON_REQ: keyed by 4 bytes of the sender key, revived by a reply to its first byte.
    FwdFilter g;
    Packet a1 = anon(0xAF, 0x3E2FC4FF), a2 = anon(0xAF, 0x3E000001);
    t = 0;
    burst(g, a1, t, 10, 15);
    CHECK(g.numDead() == 1);
    CHECK(!g.onRequest(&a2, t, true, SELF));   // same first byte, other key: its own pair
    CHECK(g.onRequest(&a1, t, true, SELF)); CHECK(g.refusedAnon() == 3);
    Packet r = reply(PAYLOAD_TYPE_RESPONSE, 0x3E, 0xAF);
    g.noteReply(&r, t);
    CHECK(g.numDead() == 0);
}

TEST(filter_answered, "UNIT-FILTER-012", "Forged requests cannot kill an answered pair for 7 days, across a restart") {
    const uint16_t WEEK = FwdFilter::ANSWERED_SPAN_MIN;
    FwdFilter f;
    Packet p = req(0x80, 0xB1);
    Packet r = reply(PAYLOAD_TYPE_RESPONSE, 0xB1, 0x80);
    CHECK(!f.onRequest(&p, 0, true, SELF));
    f.noteReply(&r, 1);
    // One request every 15 min and no reply: all pass, hourly ticks included.
    uint16_t t = 2;
    for (; t < 3000; t += 15) {
        CHECK(!f.onRequest(&p, t, true, SELF));
        if (t % 60 < 15) f.hourly(t);
    }
    CHECK(f.numDead() == 0);
    // The protection and its age survive a restart.
    Mem m;
    CHECK(f.save(memPut, &m, t));
    FwdFilter g;
    CHECK(g.load(memGet, &m, m.b.size(), 0));
    CHECK(g.slot(0).flags & FwdFilter::F_ANSWERED); CHECK(!(g.slot(0).flags & FwdFilter::F_SPAN));
    uint16_t start = (uint16_t)(0 - (t - 2));        // the streak's first request, on the new clock
    uint16_t u = 0;
    for (; (uint16_t)(u - start) < WEEK; u += 15) CHECK(!g.onRequest(&p, u, true, SELF));
    CHECK(g.numDead() == 0);
    // Seven days without a reply: dead like any other pair.
    CHECK(g.onRequest(&p, u, true, SELF)); CHECK(g.numDead() == 1);
    // A dead answered pair is still dead after a restart; a reply revives it for another 7 days.
    Mem d;
    CHECK(g.save(memPut, &d, u));
    FwdFilter h;
    CHECK(h.load(memGet, &d, d.b.size(), 0)); CHECK(h.numDead() == 1);
    CHECK(h.onRequest(&p, 1, true, SELF));
    h.noteReply(&r, 2);
    uint16_t v = 3;
    CHECK(burst(h, p, v, 40, 15) == 0); CHECK(h.numDead() == 0);
    // Only the answered pair is protected: the same requester to another target dies after 2 h.
    Packet q = req(0x81, 0xB1);
    v = 700;
    CHECK(burst(h, q, v, 10, 15) > 0); CHECK(h.numDead() == 1);
}

TEST(filter_untracked, "UNIT-FILTER-003", "Only flood REQ and ANON_REQ to others are tracked") {
    FwdFilter f;
    uint16_t t = 0;
    Packet mine = req(SELF, 0xB1);
    Packet direct = req(0x80, 0xB1, ROUTE_TYPE_DIRECT);
    Packet txt = reply(PAYLOAD_TYPE_TXT_MSG, 0x80, 0xB1, ROUTE_TYPE_FLOOD);
    Packet grp = req(0x80, 0xB1); grp.header = ROUTE_TYPE_FLOOD | (PAYLOAD_TYPE_GRP_TXT << PH_TYPE_SHIFT);
    Packet shortanon = anon(0x80, 1); shortanon.payload_len = PUB_KEY_SIZE;
    Packet shortreq = req(0x80, 0xB1); shortreq.payload_len = 1;
    for (const Packet* p : {&mine, &direct, &txt, &grp, &shortanon, &shortreq}) {
        uint16_t u = t;
        CHECK(burst(f, *p, u, 20, 15) == 0);
    }
    CHECK(f.numUsed() == 0); CHECK(f.lastSlot() == nullptr);
    Packet tr = req(0x80, 0xB1, ROUTE_TYPE_TRANSPORT_FLOOD);
    burst(f, tr, t, 1, 1);
    CHECK(f.numUsed() == 1); CHECK(f.lastSlot() && f.lastSlot()->dst == 0x80);
}

TEST(filter_eviction, "UNIT-FILTER-004", "Full table: one-off pairs go first, busy and recently dead pairs stay") {
    FwdFilter f;
    uint16_t t = 0;
    Packet dead = req(0x80, 0xB1);
    burst(f, dead, t, 10, 15);                      // dead, heard at t = 135
    Packet busy = req(0x67, 0x22);
    uint16_t u = t;
    for (int i = 0; i < 20; i++) {                  // answered every time
        f.onRequest(&busy, u, true, SELF);
        Packet r = reply(PAYLOAD_TYPE_RESPONSE, 0x22, 0x67);
        f.noteReply(&r, u);
    }
    for (int i = 0; i < 400; i++) {                 // one-offs
        Packet p = req((uint8_t)(i & 0xFF), (uint8_t)(0x10 + (i >> 8)));
        f.onRequest(&p, (uint16_t)(t + 1), true, SELF);
    }
    CHECK(f.numUsed() == FwdFilter::SLOTS);
    CHECK(f.numDead() == 1);
    bool busy_kept = false;
    for (int i = 0; i < FwdFilter::SLOTS; i++) {
        const FwdFilter::Slot& s = f.slot(i);
        if (s.key[0] == 0x22 && s.dst == 0x67) busy_kept = true;
    }
    CHECK(busy_kept);
    // Against busier live pairs, a dead pair keeps its slot only while it was
    // heard within 6 h (last heard at 135).
    for (uint16_t later : {(uint16_t)(135 + 6 * 60 - 1), (uint16_t)(135 + 6 * 60)}) {
        FwdFilter g;
        t = 0;
        burst(g, dead, t, 10, 15);
        for (int i = 0; i < FwdFilter::SLOTS - 1; i++) {
            Packet b = req(0x77, (uint8_t)i);
            Packet r = reply(PAYLOAD_TYPE_RESPONSE, (uint8_t)i, 0x77);
            for (int k = 0; k < 30; k++) { g.onRequest(&b, later, true, SELF); g.noteReply(&r, later); }
        }
        CHECK(g.numUsed() == FwdFilter::SLOTS);
        Packet n = req(0x99, 0x98);
        g.onRequest(&n, later, true, SELF);
        CHECK(g.numDead() == (later < 135 + 6 * 60 ? 1 : 0));
    }
}

TEST(filter_hourly, "UNIT-FILTER-005", "Hourly: rates halve, pairs unheard for 7 days are forgotten, the clock wraps") {
    FwdFilter f;
    Packet p = req(0x80, 0xB1);
    uint16_t t = 0xFF00;                            // across the 16-bit wrap
    burst(f, p, t, 10, 15);
    CHECK(f.numDead() == 1);
    uint16_t last = (uint16_t)(t - 15);
    uint8_t rate = f.slot(0).rate;
    f.hourly(t);
    CHECK(f.slot(0).rate == rate / 2); CHECK(f.slot(0).flags & FwdFilter::F_SPAN);
    f.hourly((uint16_t)(last + FwdFilter::TIMEOUT_MIN - 1));
    CHECK(f.numUsed() == 1);
    f.markSaved();
    f.hourly((uint16_t)(last + FwdFilter::TIMEOUT_MIN));
    CHECK(f.numUsed() == 0); CHECK(f.timedOut() == 1); CHECK(f.dirty()); CHECK(f.urgent());
    // A reply keeps the pair alive past the timeout.
    FwdFilter g;
    t = 0;
    burst(g, p, t, 1, 1);
    Packet r = reply(PAYLOAD_TYPE_PATH, 0xB1, 0x80);
    g.noteReply(&r, 5000);
    g.hourly((uint16_t)(FwdFilter::TIMEOUT_MIN + 10));
    CHECK(g.numUsed() == 1);
}

TEST(filter_persist, "UNIT-FILTER-006", "Save and load keep pairs and their ages; anything else loads empty") {
    FwdFilter f;
    uint16_t t = 100;
    Packet p = req(0x80, 0xB1);
    burst(f, p, t, 10, 15);
    f.onRequest(&p, t, true, SELF);                 // refused once
    Packet a = anon(0xAF, 0x3E2FC4FF);
    burst(f, a, t, 2, 5);
    Mem m;
    CHECK(f.save(memPut, &m, t));
    CHECK(m.b.size() == FwdFilter::HDR_SIZE + 2 * FwdFilter::REC_SIZE);
    // Loaded after a reboot (clock at 3): same pairs, same ages.
    FwdFilter g;
    CHECK(g.load(memGet, &m, m.b.size(), 3));
    CHECK(g.numUsed() == 2 && g.numDead() == 1);
    CHECK(!g.dirty());
    char r1[161], r2[161];
    run(f, "filter dead", r1, t); run(g, "filter dead", r2, 3);
    CHECK(strcmp(r1, r2) == 0);
    CHECK(g.onRequest(&p, 3, true, SELF));          // still inside the hold
    // The largest table fits the stated maximum.
    FwdFilter full;
    for (int i = 0; i < FwdFilter::SLOTS; i++) { Packet q = req(1, (uint8_t)i); full.onRequest(&q, 0, true, SELF); }
    Mem mf;
    CHECK(full.save(memPut, &mf, 0)); CHECK(mf.b.size() == FwdFilter::BLOB_MAX);
    // Ages are kept across a reboot (time switched off does not count); pairs
    // saved past the timeout are dropped at load, and the file is due a rewrite.
    Mem old;
    CHECK(f.save(memPut, &old, (uint16_t)(t + FwdFilter::TIMEOUT_MIN)));
    FwdFilter h;
    CHECK(h.load(memGet, &old, old.b.size(), 0));
    CHECK(h.numUsed() == 0 && h.dirty());
    // Not a v3 table: refused, and the table is empty.
    std::vector<std::vector<uint8_t>> bad = {
        {}, {'F', 1, 0, 0, 0, 0},                     // the old blacklist format
        {'F', 2, 0, 0},                               // v2: no answered mark
        {'F', 3, 1, 0}, {'X', 3, 0, 0}, {'F', 3, 0, 1},
        {'F', 3, 200, 0},
    };
    Mem extra = m; extra.b.push_back(0); bad.push_back(extra.b);
    for (auto& b : bad) {
        Mem x; x.b = b;
        FwdFilter k;
        burst(k, p, t, 1, 1);
        CHECK(!k.load(memGet, &x, x.b.size(), 0));
        CHECK(k.numUsed() == 0);
    }
}

TEST(filter_commands, "UNIT-FILTER-007", "filter status, on, off, dead, top and clear") {
    FwdFilter f;
    char r[161];
    CHECK(run(f, "get filter", r) == FwdFilter::CMD_NOT_OURS);
    CHECK(run(f, "filters", r) == FwdFilter::CMD_NOT_OURS);
    CHECK(run(f, "filter", r) == FwdFilter::CMD_DONE);
    CHECK(strcmp(r, "> on, pairs 0/128, dead 0, refused req:0 anon:0, probes 0, timed out 0, sweepers on 0, refused 0") == 0);
    CHECK(run(f, "filter status", r, 0, false) == FwdFilter::CMD_DONE); CHECK(strncmp(r, "> off,", 6) == 0);
    CHECK(run(f, "filter on", r) == FwdFilter::CMD_ON);
    CHECK(run(f, "filter off ", r) == FwdFilter::CMD_OFF);
    CHECK(run(f, "filter dead", r) == FwdFilter::CMD_DONE); CHECK(strcmp(r, "> (none)") == 0);
    CHECK(run(f, "filter top", r) == FwdFilter::CMD_DONE); CHECK(strcmp(r, "> (none)") == 0);
    CHECK(run(f, "filter rpt add dead", r) == FwdFilter::CMD_DONE);
    CHECK(strcmp(r, "Err - filter [on|off|status|dead|top|clear|sweepers on|off]") == 0);

    uint16_t t = 0;
    Packet p = req(0x80, 0xB1);
    burst(f, p, t, 10, 15);
    f.onRequest(&p, t, true, SELF);
    Packet a = anon(0xAF, 0x3E2FC4FF);
    uint16_t u = 0;
    burst(f, a, u, 3, 1);
    run(f, "filter dead", r, (uint16_t)(t + 5));
    CHECK(strcmp(r, "> b1>80 r3 5m") == 0);
    run(f, "filter top", r);
    CHECK(strcmp(r, "> b1>80 6/h dead 3e2fc4ff>af 2/h u3") == 0);
    run(f, "filter", r);
    CHECK(strcmp(r, "> on, pairs 2/128, dead 1, refused req:3 anon:0, probes 0, timed out 0, sweepers on 0, refused 0") == 0);

    // A long list stops at the reply size with '+' (one requester per pair: no sweeper).
    for (int i = 0; i < 40; i++) {
        Packet q = req(0x55, (uint8_t)(0x60 + i));
        uint16_t v = 0;
        burst(f, q, v, 10, 15);
    }
    run(f, "filter dead", r, t);
    CHECK(strlen(r) < 161); CHECK(r[strlen(r) - 1] == '+');

    CHECK(run(f, "filter clear", r) == FwdFilter::CMD_CLEARED);
    CHECK(f.numUsed() == 0 && f.refusedReq() == 0);
    f.clearCounters();
    CHECK(f.probes() == 0);
}

static std::string g_events;
static void recordEvent(FwdFilter::Event ev, const FwdFilter::Slot& s, uint16_t, void*) {
    char pair[16];
    FwdFilter::formatPair(pair, sizeof(pair), s);
    g_events += std::string(FwdFilter::eventName(ev)) + ":" + pair + ":" + std::to_string(s.streak) + " ";
}

TEST(filter_events, "UNIT-FILTER-008", "The event hook sees deaths, probes, answers, revivals, evictions and timeouts") {
    FwdFilter f;
    g_events.clear();
    f.setEventHook(recordEvent, nullptr);
    Packet p = req(0x80, 0xB1);
    uint16_t t = 0;
    burst(f, p, t, 8, 15);                              // t = 0..105, streak 8
    f.onRequest(&p, 200, true, SELF);                   // dead, and the hour's probe
    Packet r = reply(PAYLOAD_TYPE_RESPONSE, 0xB1, 0x80);
    f.noteReply(&r, 201);                               // revived
    f.onRequest(&p, 202, true, SELF);
    f.onRequest(&p, 203, true, SELF);
    f.noteReply(&r, 204);                               // answered after 2
    f.noteReply(&r, 205);                               // nothing outstanding: no event
    CHECK(g_events == "dead:b1>80:8 probe:b1>80:8 alive:b1>80:9 answer:b1>80:2 ");
    g_events.clear();
    for (int i = 0; i < FwdFilter::SLOTS; i++) { Packet q = req(1, (uint8_t)i); f.onRequest(&q, 206, true, SELF); }
    CHECK(g_events.rfind("evict:", 0) == 0);
    g_events.clear();
    f.hourly((uint16_t)(206 + FwdFilter::TIMEOUT_MIN));
    CHECK(g_events.find("timeout:") == 0);
    CHECK(f.numUsed() == 0);
}

/* One request each to `n` targets from `first`, `gap` minutes apart from `t`; returns how many were refused. */
static int sweepTargets(FwdFilter& f, uint8_t src, uint8_t first, int n, uint16_t& t, uint16_t gap, bool sweep = true) {
    int refused = 0;
    for (int i = 0; i < n; i++, t += gap) {
        Packet p = req((uint8_t)(first + i), src);
        refused += f.onRequest(&p, t, true, SELF, sweep) ? 1 : 0;
    }
    return refused;
}

TEST(filter_sweeper, "UNIT-FILTER-009", "A requester unanswered by 8+ targets 16 times over 2 h is held to one request per hour") {
    FwdFilter f;
    uint16_t t = 0;
    // 16 requests to 16 targets reach 150 min: the 17th, at 160, finds a sweeper.
    CHECK(sweepTargets(f, 0xBF, 0x01, 16, t, 10) == 0);
    CHECK(f.numSweepers(t) == 1);
    CHECK(sweepTargets(f, 0xBF, 0x11, 4, t, 10) == 4);             // 160..190, last forward at 150
    CHECK(f.lastSwept()); CHECK(f.refusedSweep() == 4);
    CHECK(f.refusedReq() == 0 && f.numDead() == 0);                 // not the pair rule
    t = 210;
    CHECK(sweepTargets(f, 0xBF, 0x30, 1, t, 0) == 0);              // the hour's request
    CHECK(sweepTargets(f, 0xBF, 0x31, 1, t, 10) == 1);
    // Another requester is not held.
    CHECK(sweepTargets(f, 0x22, 0x31, 1, t, 0) == 0);
    // A message to the requester's byte from a node it never asked (another node
    // with the same hash talking) leaves it a sweeper.
    Packet chat = reply(PAYLOAD_TYPE_TXT_MSG, 0xBF, 0x38, ROUTE_TYPE_FLOOD);
    f.noteReply(&chat, t);
    CHECK(f.numSweepers(t) == 1);
    CHECK(sweepTargets(f, 0xBF, 0x41, 1, t, 1) == 1);
    // A reply from a target it asked clears it; it must sweep again to be held.
    Packet r = reply(PAYLOAD_TYPE_RESPONSE, 0xBF, 0x05);
    f.noteReply(&r, t);
    CHECK(f.numSweepers(t) == 0);
    CHECK(sweepTargets(f, 0xBF, 0x40, 1, t, 1) == 0);

    // Too few targets is the pair rule's business, not a sweep.
    FwdFilter g;
    t = 0;
    for (int i = 0; i < 30; i++, t += 10) {
        Packet p = req((uint8_t)(0x80 + i % 3), 0xB1);
        g.onRequest(&p, t, true, SELF);
    }
    CHECK(g.numSweepers(t) == 0); CHECK(g.refusedSweep() == 0);

    // Off (switch or whole filter): tracked, nothing held by it.
    for (int mode = 0; mode < 2; mode++) {
        FwdFilter h;
        t = 0;
        int refused = 0;
        for (int i = 0; i < 30; i++, t += 10) {
            Packet p = req((uint8_t)(0x01 + i), 0xBF);
            refused += h.onRequest(&p, t, mode == 1 ? false : true, SELF, mode == 0 ? false : true) ? 1 : 0;
        }
        CHECK(refused == 0); CHECK(h.numSweepers(t) == 1);
    }
}

TEST(filter_sweeper_answered, "UNIT-FILTER-010", "A sweeper's answered targets pass; a held probe is not counted as one") {
    FwdFilter f;
    uint16_t t = 0;
    Packet good = req(0x60, 0xBF);
    f.onRequest(&good, t, true, SELF);
    Packet r = reply(PAYLOAD_TYPE_RESPONSE, 0xBF, 0x60);
    f.noteReply(&r, ++t);
    t = 10;
    sweepTargets(f, 0xBF, 0x01, 20, t, 10);                         // sweeper from 170
    CHECK(f.numSweepers(t) == 1);
    for (int i = 0; i < 5; i++, t++) CHECK(!f.onRequest(&good, t, true, SELF));
    Packet other = req(0x61, 0xBF);
    CHECK(f.onRequest(&other, t, true, SELF));
    // A dead pair of the sweeper: its hourly probe is due, but the requester's hold wins.
    FwdFilter g;
    t = 0;
    Packet dead = req(0x80, 0xBF);
    burst(g, dead, t, 8, 15);                                       // 0..105, streak 8
    sweepTargets(g, 0xBF, 0x01, 10, t, 5);                          // 120..165; held from 160, last forward 155
    CHECK(g.numSweepers(t) == 1);
    uint32_t held = g.refusedSweep();
    uint16_t at = (uint16_t)(105 + FwdFilter::HOLD_MIN + 5);        // the pair's hold is over, the requester's is not
    CHECK(g.onRequest(&dead, at, true, SELF));
    CHECK(g.numDead() == 1 && g.probes() == 0 && g.refusedSweep() == held + 1 && g.refusedReq() == 0);
}

TEST(filter_sweeper_table, "UNIT-FILTER-011", "16 requesters: sweepers keep their slot; idle ones go after a day; clear and listing") {
    FwdFilter f;
    uint16_t t = 0;
    sweepTargets(f, 0xBF, 0x01, 20, t, 10);
    for (int i = 0; i < 40; i++) {                                  // one-off requesters
        Packet p = req(0x01, (uint8_t)(0x10 + i));
        f.onRequest(&p, t, true, SELF);
    }
    CHECK(f.numSweepers(t) == 1);
    Packet a = anon(0x20, 0x5FAA2D0B);
    for (int i = 0; i < 20; i++, t += 10) { a.payload[0] = (uint8_t)(0x20 + i); f.onRequest(&a, t, true, SELF); }
    CHECK(f.numSweepers(t) == 2);
    char r[161];
    run(f, "filter dead", r, t);
    CHECK(strncmp(r, "> bf>* u", 8) == 0 || strncmp(r, "> 5faa2d0b>* u", 14) == 0);
    CHECK(strstr(r, "bf>* u") && strstr(r, "5faa2d0b>* u20 10m"));
    run(f, "filter", r, t);
    CHECK(strstr(r, ", sweepers on 2, refused ") != nullptr);
    // Unheard for a day: forgotten at the hourly tick (bf last heard at 190, 5faa2d0b at 390).
    uint16_t day = (uint16_t)(390 + FwdFilter::RQ_IDLE_MIN - 1);
    f.hourly(day);
    CHECK(f.numSweepers(day) == 1);
    CHECK(strstr((run(f, "filter dead", r, day), r), "bf>*") == nullptr);
    f.hourly((uint16_t)(day + 1));
    CHECK(f.numSweepers((uint16_t)(day + 1)) == 0);
    // filter clear forgets requesters too.
    FwdFilter g;
    t = 0;
    sweepTargets(g, 0xBF, 0x01, 20, t, 10);
    CHECK(run(g, "filter clear", r, t) == FwdFilter::CMD_CLEARED);
    CHECK(g.numSweepers(t) == 0 && g.refusedSweep() == 0);
    CHECK(sweepTargets(g, 0xBF, 0x40, 1, t, 1) == 0);
    // The switch.
    CHECK(run(g, "filter sweepers off", r) == FwdFilter::CMD_SWEEP_OFF);
    CHECK(run(g, "filter  sweepers on ", r) == FwdFilter::CMD_SWEEP_ON);
    r[0] = 0; g.command("filter status", r, 161, 0, true, false);
    CHECK(strstr(r, ", sweepers off 0, refused 0") != nullptr);
}

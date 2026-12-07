// RouteHold and TextRepeats (helpers/RouteHold.h, LLD 06): which routes delivered, which texts repeat.
#include "test.h"

#include <helpers/RouteHold.h>

#include <cstdint>
#include <cstring>

namespace {
const uint8_t BOB[6] = {0xB0, 1, 2, 3, 4, 5};
const uint8_t ANN[6] = {0xA0, 1, 2, 3, 4, 5};

uint32_t fp(uint8_t len, uint8_t a, uint8_t b = 0) {
    const uint8_t path[4] = {a, b, 0x11, 0x22};
    return routeFingerprint(path, len, sizeof(path));
}
}  // namespace

TEST(route_fingerprint, "UNIT-RHOLD-001",
     "A route's fingerprint covers its length byte and the bytes it names, and nothing past them") {
    CHECK(fp(1, 0x42) == fp(1, 0x42, 0x99));                       // the byte past a 1-hop route is not part of it
    CHECK(fp(1, 0x42) != fp(1, 0x43));
    CHECK(fp(2, 0x42, 0x10) != fp(2, 0x42, 0x11));
    CHECK(fp(0x41, 0x42, 0x10) != fp(2, 0x42, 0x10));              // one 2-byte hop is not two 1-byte hops
    CHECK(fp(0, 0) != fp(1, 0));                                     // zero hops is a route of its own
    const uint8_t big[2] = {1, 2};
    CHECK(routeFingerprint(big, 63, sizeof(big)) == routeFingerprint(big, 63, sizeof(big)));  // bounded read
}

TEST(route_hold_rules, "UNIT-RHOLD-002",
     "A route is held once a direct text over it was ACKed; two misses in a row or a release end the hold; a miss on another route counts nothing") {
    RouteHold h;
    CHECK(!h.holds(BOB, fp(1, 0x42)));
    h.delivered(BOB, fp(1, 0x42), 1000);
    CHECK(h.holds(BOB, fp(1, 0x42)));
    CHECK(!h.holds(BOB, fp(1, 0x43)));                               // only the route that delivered
    CHECK(!h.holds(ANN, fp(1, 0x42)));
    h.missed(BOB, fp(1, 0x43));                                      // sent over another route: not counted
    h.missed(BOB, fp(1, 0x42));
    CHECK(h.holds(BOB, fp(1, 0x42)));                                // one miss keeps it
    h.delivered(BOB, fp(1, 0x42), 2000);                             // a delivery clears the count
    h.missed(BOB, fp(1, 0x42));
    CHECK(h.holds(BOB, fp(1, 0x42)));
    h.missed(BOB, fp(1, 0x42));
    CHECK(!h.holds(BOB, fp(1, 0x42)));                               // two in a row end it
    h.delivered(BOB, fp(1, 0x42), 3000);
    h.release(BOB);
    CHECK(!h.holds(BOB, fp(1, 0x42)));
}

TEST(route_hold_capacity, "UNIT-RHOLD-003",
     "With every slot taken, a new delivery replaces the route proven longest ago") {
    RouteHold h;
    uint8_t key[6] = {0, 1, 2, 3, 4, 5};
    for (int i = 0; i < RouteHold::SLOTS; ++i) {
        key[0] = uint8_t(0x10 + i);
        h.delivered(key, fp(1, uint8_t(i)), 1000u + uint32_t(i));
    }
    key[0] = 0x10;
    h.delivered(key, fp(1, 0), 5000);                                // the oldest proves again: now the newest
    h.delivered(BOB, fp(1, 0x42), 6000);                             // replaces 0x11, now the oldest
    CHECK(h.holds(BOB, fp(1, 0x42)));
    CHECK(h.holds(key, fp(1, 0)));
    key[0] = 0x11;
    CHECK(!h.holds(key, fp(1, 1)));
    key[0] = 0x12;
    CHECK(h.holds(key, fp(1, 2)));
}

TEST(text_repeats, "UNIT-RHOLD-004",
     "The first repeat of a text (same sender and timestamp) is reported once; other senders and timestamps are new texts") {
    TextRepeats r;
    CHECK(!r.repeat(BOB, 100));
    CHECK(!r.repeat(ANN, 100));
    CHECK(!r.repeat(BOB, 101));
    CHECK(r.repeat(BOB, 100));
    CHECK(!r.repeat(BOB, 100));                                      // once per text
    CHECK(r.repeat(ANN, 100));
    for (uint32_t t = 200; t < 200 + TextRepeats::SLOTS; ++t) CHECK(!r.repeat(BOB, t));
    CHECK(!r.repeat(BOB, 101));                                      // pushed out of the ring: a new text again
}

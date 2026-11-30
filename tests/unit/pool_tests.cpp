#include "test.h"
#include <mesh/StaticPoolPacketManager.h>
#include <set>
using namespace mesh;

TEST(pool_capacity, "UNIT-POOL-001", "Exhaust reclaim and reuse all pool slots") {
    StaticPoolPacketManager pool;
    std::set<Packet*> allocated;
    for (int i = 0; i < 32; ++i) {
        auto p = pool.allocNew(); CHECK(p != nullptr); CHECK(allocated.insert(p).second);
    }
    CHECK(pool.allocNew() == nullptr && pool.getFreeCount() == 0);
    for (auto p : allocated) pool.free(p);
    CHECK(pool.getFreeCount() == 32);
    for (int i = 0; i < 1000; ++i) {
        auto p = pool.allocNew(); CHECK(allocated.count(p) == 1); pool.free(p);
        CHECK(pool.getFreeCount() == 32);
    }
    pool.free(nullptr); CHECK(pool.getFreeCount() == 32);
}
TEST(pool_priority, "UNIT-POOL-002", "Only due packets dispatch in priority and tie order") {
    StaticPoolPacketManager pool;
    auto a = pool.allocNew(), b = pool.allocNew(), c = pool.allocNew();
    pool.queueOutbound(a, 2, 100); pool.queueOutbound(b, 1, 101); pool.queueOutbound(c, 2, 100);
    CHECK(pool.getNextOutbound(99) == nullptr);
    CHECK(pool.getOutboundCount(100) == 2 && pool.peekNextOutboundPriority(100) == 2);
    CHECK(pool.getNextOutbound(101) == b); pool.free(b);
    CHECK(pool.getNextOutbound(101) == a); pool.free(a);
    CHECK(pool.getNextOutbound(101) == c); pool.free(c);
    CHECK(pool.getOutboundTotal() == 0 && pool.getFreeCount() == 32);
}
TEST(pool_reschedule, "UNIT-POOL-003", "Remove and dispatch across clock wrap") {
    StaticPoolPacketManager pool;
    auto p = pool.allocNew(); pool.queueOutbound(p, 0, 0x10u);
    CHECK(pool.getOutboundByIdx(0) == p); CHECK(pool.getOutboundSchedule(0) == 0x10u);
    CHECK(pool.getNextOutbound(0xFFFFFFF0u) == nullptr);
    CHECK(pool.getNextOutbound(0x0Fu) == nullptr);
    CHECK(pool.getNextOutbound(0x10u) == p); pool.free(p);
    p = pool.allocNew(); pool.queueOutbound(p, 2, 500);
    CHECK(pool.removeOutboundByIdx(0) == p); pool.free(p);
    CHECK(pool.removeOutboundByIdx(0) == nullptr);
    CHECK(pool.getFreeCount() == 32);
}
TEST(pool_requeue_front, "UNIT-POOL-005", "Requeued packet goes first among equal priorities only") {
    StaticPoolPacketManager pool;
    auto a = pool.allocNew(), b = pool.allocNew(), c = pool.allocNew();
    pool.queueOutbound(a, 2, 100); pool.queueOutbound(b, 2, 100); pool.queueOutbound(c, 1, 100);
    CHECK(pool.getNextOutbound(100) == c);
    pool.requeueOutbound(c, 1, 100);
    CHECK(pool.getOutboundByIdx(0) == c && pool.getOutboundSchedule(0) == 100);
    CHECK(pool.getNextOutbound(100) == c); pool.free(c);
    CHECK(pool.getNextOutbound(100) == a);
    pool.requeueOutbound(a, 2, 100);
    CHECK(pool.getNextOutbound(100) == a); pool.free(a);  // not behind b
    c = pool.allocNew(); pool.queueOutbound(c, 1, 100);
    CHECK(pool.getNextOutbound(100) == c);
    pool.requeueOutbound(c, 3, 100);                     // priority still beats position
    CHECK(pool.getNextOutbound(100) == b); pool.free(b);
    CHECK(pool.getNextOutbound(100) == c); pool.free(c);
    CHECK(pool.getOutboundTotal() == 0 && pool.getFreeCount() == 32);
}
TEST(pool_alloc_fails, "UNIT-POOL-006", "Allocations from an empty pool are counted, others are not") {
    StaticPoolPacketManager pool;
    uint32_t before = pool.getAllocFails();   // process-global pool: count the difference
    std::vector<Packet*> held;
    for (int i = 0; i < 32; ++i) held.push_back(pool.allocNew());
    CHECK(pool.getAllocFails() == before);
    CHECK(pool.allocNew() == nullptr && pool.allocNew() == nullptr);
    CHECK(pool.getAllocFails() == before + 2);
    pool.free(held.back()); held.pop_back();
    held.push_back(pool.allocNew());
    CHECK(held.back() != nullptr && pool.getAllocFails() == before + 2);
    for (auto p : held) pool.free(p);
    CHECK(pool.getFreeCount() == 32);
}
TEST(pool_sequence, "UNIT-POOL-004", "Seeded pool ownership conservation") {
    StaticPoolPacketManager pool;
    // Initialize the process-global pool through its public allocation API.
    auto initial = pool.allocNew(); pool.free(initial);
    std::vector<Packet*> held;
    uint32_t seed = 0x12345678;
    for (unsigned step = 0; step < 5000; ++step) {
        switch (nextRandom(seed) % 3) {
        case 0: if (auto p = pool.allocNew()) held.push_back(p); break;
        case 1: if (!held.empty()) { pool.queueOutbound(held.back(), nextRandom(seed) % 4, 0); held.pop_back(); } break;
        case 2: if (auto p = pool.getNextOutbound(0)) pool.free(p); break;
        }
        CHECK(pool.getFreeCount() + pool.getOutboundTotal() + int(held.size()) == 32);
        std::set<Packet*> owned(held.begin(), held.end());
        CHECK(owned.size() == held.size());
        for (int i = 0; i < pool.getOutboundTotal(); ++i) CHECK(owned.insert(pool.getOutboundByIdx(i)).second);
    }
    for (auto p : held) pool.free(p);
    while (auto p = pool.getNextOutbound(0)) pool.free(p);
    CHECK(pool.getFreeCount() == 32);
}
TEST(pool_two_managers, "UNIT-POOL-007", "Managers share one pool but keep their own send queues") {
    StaticPoolPacketManager a, b;
    auto pa = a.allocNew(), pb = b.allocNew();
    CHECK(pa != nullptr && pb != nullptr && pa != pb);
    CHECK(a.getFreeCount() == 30 && b.getFreeCount() == 30);
    a.queueOutbound(pa, 1, 0); b.queueOutbound(pb, 1, 0);
    CHECK(a.getOutboundTotal() == 1 && b.getOutboundTotal() == 1);
    CHECK(a.getNextOutbound(0) == pa && a.getNextOutbound(0) == nullptr);
    CHECK(b.getNextOutbound(0) == pb);
    b.free(pa); a.free(pb);  // freed by the other manager: back in the one pool
    CHECK(a.getFreeCount() == 32 && b.getFreeCount() == 32);
}

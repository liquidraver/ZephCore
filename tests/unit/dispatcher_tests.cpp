#include "dispatcher_fixture.h"
#include <mesh/LbtBackoff.h>
#include <cstring>
#include <set>
using namespace test_support;

TEST(dispatch_send, "UNIT-DISPATCH-001", "Immediate wake delayed dispatch and exactly-once completion") {
    Fixture f; f.begin();
    f.dispatcher.sendPacket(f.packet(), 2, 20);
    CHECK(f.dispatcher.wakes == std::vector<uint32_t>({20}));
    f.clock.now = 119; f.dispatcher.loop(); CHECK(f.radio.attempts == 0);
    f.clock.now = 120; f.dispatcher.loop();
    CHECK(f.radio.sent == std::vector<std::vector<uint8_t>>({{9, 0, 0xAA}}));
    CHECK(f.pool.getFreeCount() == 31 && f.dispatcher.getNumSentFlood() == 0);
    f.complete(); f.dispatcher.loop();
    CHECK(f.radio.finished == 1 && f.pool.getFreeCount() == 32);
    CHECK(f.dispatcher.getNumSentFlood() == 1 && f.dispatcher.getTotalAirTime() == 100);
    f.dispatcher.sendPacket(f.packet(), 2, 0); CHECK(f.dispatcher.wakes.back() == 0);
    f.dispatcher.loop(); f.complete(); CHECK(f.pool.getFreeCount() == 32);
}
TEST(dispatch_timeout, "UNIT-DISPATCH-002", "TX timeout releases ownership and next send recovers") {
    Fixture f; f.begin(); f.dispatcher.sendPacket(f.packet(), 0); f.dispatcher.loop();
    f.clock.now = 400; f.dispatcher.loop(); CHECK(f.pool.getFreeCount() == 31);
    f.clock.now = 401; f.dispatcher.loop();  // expired, but the radio has not concluded: hold
    CHECK(f.dispatcher.failures == 0 && f.radio.finished == 0 && f.pool.getFreeCount() == 31);
    f.radio.accept = false;                       // keeps the retry in the queue
    f.radio.active = false; f.dispatcher.loop();  // the radio's own TX watchdog gave up
    CHECK(f.radio.finished == 1 && f.radio.sent.size() == 1 && f.pool.getFreeCount() == 31);
    f.radio.accept = true; f.clock.now = 601; f.dispatcher.loop();         // the one retry, lost too
    f.clock.now = 902; f.radio.active = false; f.dispatcher.loop();
    CHECK(f.radio.finished == 2 && f.radio.sent.size() == 2 && f.pool.getFreeCount() == 32);
    CHECK(f.dispatcher.getNumSentFlood() == 0 && f.dispatcher.getTotalAirTime() == 0);
    f.dispatcher.sendPacket(f.packet(), 0); f.dispatcher.loop(); f.complete();
    CHECK(f.dispatcher.getNumSentFlood() == 1 && f.pool.getFreeCount() == 32);
}
TEST(dispatch_refusal, "UNIT-DISPATCH-003", "Driver refusal preserves priority schedule and accounting") {
    Fixture f; f.begin(); f.radio.accept = false;
    auto p = f.packet(); f.dispatcher.sendPacket(p, 3); f.dispatcher.loop();
    // Re-queued due now; the retry (200) is held by next_tx_time, so the wait
    // for a reception end still sees a due packet.
    CHECK(f.pool.getOutboundByIdx(0) == p && f.pool.getOutboundSchedule(0) == 100);
    CHECK(f.pool.peekNextOutboundPriority(200) == 3);
    CHECK(f.dispatcher.getTotalAirTime() == 0 && f.dispatcher.getNumSentFlood() == 0);
    f.clock.now = 199; f.dispatcher.loop(); CHECK(f.radio.attempts == 1);
    f.radio.accept = true; f.clock.now = 200; f.dispatcher.loop(); f.complete();
    CHECK(f.radio.attempts == 2 && f.pool.getFreeCount() == 32);
}
TEST(dispatch_lbt, "UNIT-DISPATCH-004", "LBT starvation survives interleaved retry-gap wakes") {
    Fixture f; f.begin(); f.radio.accept = false;
    f.dispatcher.sendPacket(f.packet(), 1);
    for (unsigned now = 100; now <= 60200; now += 100) {
        f.clock.now = now; f.dispatcher.loop();
        f.clock.now = now + 50; f.dispatcher.loop(); // RX wake while nothing is due
    }
    CHECK((f.dispatcher.getErrFlags() & ERR_EVENT_CAD_TIMEOUT) != 0);
    CHECK(f.radio.relaxations == 1 && f.radio.recoveries == 0);
    CHECK(f.dispatcher.getNumSentFlood() == 0 && f.pool.getOutboundTotal() == 1);
    f.radio.accept = true; f.clock.now = 60300; f.dispatcher.loop(); f.complete();
    CHECK(f.pool.getFreeCount() == 32);
    f.radio.accept = false; f.dispatcher.sendPacket(f.packet(), 1); f.dispatcher.loop();
    CHECK(f.radio.relaxations == 1); // successful send ended the old streak
    f.radio.accept = true; f.clock.now += 100; f.dispatcher.loop(); f.complete();
}
TEST(dispatch_final_gate, "UNIT-DISPATCH-005", "Final RX gate requeues without driver call or lost priority") {
    Fixture f; f.begin(); f.radio.block_final_gate = true;
    auto p = f.packet(); f.dispatcher.sendPacket(p, 3); f.dispatcher.loop();
    CHECK(f.radio.attempts == 0 && f.pool.getOutboundByIdx(0) == p);
    CHECK(f.pool.peekNextOutboundPriority(200) == 3 && f.dispatcher.wakes.back() == 100);
    f.radio.block_final_gate = false; f.clock.now = 200; f.dispatcher.loop(); f.complete();
    CHECK(f.pool.getFreeCount() == 32);
}
TEST(dispatch_busy_recovery, "UNIT-DISPATCH-006", "Persistent RX busy recovers and resumes sending") {
    Fixture f; f.begin(); f.radio.receiving = true;
    f.dispatcher.sendPacket(f.packet(), 0);
    f.clock.now = 101; f.dispatcher.loop(); CHECK(f.radio.attempts == 0);
    f.clock.now = 4102; f.dispatcher.loop(); CHECK(f.radio.recoveries == 0);
    f.clock.now = 10102; f.dispatcher.loop();
    CHECK(f.radio.recoveries == 1 && f.radio.attempts == 1);
    CHECK((f.dispatcher.getErrFlags() & ERR_EVENT_CAD_TIMEOUT) != 0);
    f.complete(); CHECK(f.pool.getFreeCount() == 32);
}
TEST(dispatch_budget, "UNIT-DISPATCH-007", "Airtime budget gates and refills at the exact threshold") {
    Fixture f; f.begin(10); // 100ms initial budget, 50ms admission threshold
    f.dispatcher.sendPacket(f.packet(), 0); f.dispatcher.loop(); f.complete();
    f.dispatcher.sendPacket(f.packet(), 0); f.dispatcher.loop();
    CHECK(f.radio.attempts == 1 && f.dispatcher.wakes.back() == 501);
    f.clock.now = 599; f.dispatcher.loop(); CHECK(f.radio.attempts == 1);
    f.clock.now = 609; f.dispatcher.loop(); CHECK(f.radio.attempts == 2);
    f.complete(); CHECK(f.pool.getFreeCount() == 32);
}
TEST(dispatch_admin_budget, "UNIT-DISPATCH-008", "Due admin packet can transmit after budget depletion") {
    Fixture f; f.begin(10);
    f.dispatcher.sendPacket(f.packet(), 0); f.dispatcher.loop(); f.complete();
    f.dispatcher.sendPacket(f.packet(PAYLOAD_TYPE_REQ), 0, 10);
    f.dispatcher.loop(); CHECK(f.radio.attempts == 1);
    f.clock.now += 10; f.dispatcher.loop(); CHECK(f.radio.attempts == 2);
    f.complete(); CHECK(f.pool.getFreeCount() == 32);
}
TEST(dispatch_rx_drain, "UNIT-DISPATCH-009", "One wake drains RX ring rejects invalid packets and returns slots") {
    Fixture f; f.begin();
    f.radio.incoming = {{8}, {9, 0, 0xAA}, {0x49, 0, 0xAA}, {9, 0xC0, 0xAA}, {10, 0, 0xBB}};
    f.dispatcher.loop();
    CHECK(f.radio.incoming.empty() && f.dispatcher.received.size() == 2);
    CHECK(f.dispatcher.received[0]._snr == -9);
    CHECK(f.dispatcher.getNumRecvFlood() == 1 && f.dispatcher.getNumRecvDirect() == 1);
    CHECK(f.dispatcher.getReceiveAirTime() == 200 && f.pool.getFreeCount() == 32);
}
TEST(dispatch_rx_ownership, "UNIT-DISPATCH-010", "Manual hold and delayed retransmit retain correct ownership") {
    Fixture f; f.begin(); f.dispatcher.action = ACTION_MANUAL_HOLD;
    f.radio.incoming = {{9, 0, 0xAA}}; f.dispatcher.loop();
    CHECK(f.dispatcher.held.size() == 1 && f.pool.getFreeCount() == 31);
    f.dispatcher.releasePacket(f.dispatcher.held[0]); f.dispatcher.held.clear();
    f.dispatcher.action = ACTION_RETRANSMIT_DELAYED(3, 200);
    f.radio.incoming = {{9, 0, 0xBB}}; f.dispatcher.loop();
    CHECK(f.pool.getOutboundTotal() == 1 && f.radio.attempts == 0);
    CHECK(f.dispatcher.wakes.back() == 200 && f.pool.peekNextOutboundPriority(300) == 3);
    f.clock.now = 300; f.dispatcher.loop(); f.complete(); CHECK(f.pool.getFreeCount() == 32);
}
TEST(dispatch_maintenance, "UNIT-DISPATCH-011", "Maintenance never consumes TX completion and reports CAD changes") {
    Fixture f; f.begin(); f.dispatcher.sendPacket(f.packet(), 0); f.dispatcher.loop();
    f.radio.completion = true; auto queries = f.radio.completion_queries;
    f.dispatcher.maintenanceLoop(); CHECK(f.radio.completion_queries == queries && f.radio.completion);
    f.radio.cad_offset = 2; f.dispatcher.maintenanceLoop(); f.dispatcher.maintenanceLoop();
    CHECK(f.dispatcher.offsets == std::vector<int8_t>({2}));
    CHECK(f.radio.cad_ticks == 3 && f.radio.radio_ticks == 3);
    f.dispatcher.loop(); CHECK(f.dispatcher.getNumSentFlood() == 1 && f.pool.getFreeCount() == 32);
}
TEST(dispatch_stall, "UNIT-DISPATCH-012", "Stall watchdog latches without perpetual immediate deadline") {
    Fixture f; f.begin(); f.radio.recv_mode = false; f.dispatcher.maintenanceLoop();
    CHECK(f.dispatcher.msUntilNextMaintenance() == 8000);
    f.clock.now += 8001; f.dispatcher.maintenanceLoop();
    CHECK((f.dispatcher.getErrFlags() & ERR_EVENT_STARTRX_TIMEOUT) != 0);
    CHECK(f.dispatcher.msUntilNextMaintenance() == mesh::MAINTENANCE_IDLE);
    f.radio.maintenance = 75; CHECK(f.dispatcher.msUntilNextMaintenance() == 75);
}
TEST(dispatch_invalid_send, "UNIT-DISPATCH-013", "Invalid outbound packet releases slot without queue wake") {
    Fixture f; f.begin();
    auto p = f.packet(); p->path_len = 0xC0; f.dispatcher.sendPacket(p, 0);
    p = f.packet(); p->payload_len = 185; f.dispatcher.sendPacket(p, 0);
    CHECK(f.pool.getFreeCount() == 32 && f.pool.getOutboundTotal() == 0 && f.dispatcher.wakes.empty());
    std::vector<mesh::Packet*> held;
    for (int i = 0; i < 32; ++i) held.push_back(f.packet());
    CHECK(f.dispatcher.obtainNewPacket() == nullptr);
    CHECK((f.dispatcher.getErrFlags() & ERR_EVENT_FULL) != 0);
    for (auto slot : held) f.dispatcher.releasePacket(slot);
    f.dispatcher.resetStats(); CHECK(f.dispatcher.getErrFlags() == 0);
}
TEST(dispatch_truncated_header, "UNIT-DISPATCH-014", "Dispatcher parser rejects incomplete route headers before reading") {
    Fixture f; f.begin();
    for (uint8_t header : {0x08, 0x09, 0x0A, 0x0B}) {
        unsigned required = (header == 0x08 || header == 0x0B) ? 6 : 2;
        for (unsigned len = 1; len < required; ++len) {
            std::vector<uint8_t> input(len, 0); if (len) input[0] = header;
            mesh::Packet p;
            CHECK(!f.dispatcher.tryParsePacket(&p, input.data(), len));
        }
    }
    mesh::Packet p;
    CHECK(!f.dispatcher.tryParsePacket(&p, nullptr, 0));
    CHECK(!f.dispatcher.tryParsePacket(&p, nullptr, -1));
    std::vector<uint8_t> oversized(256, 0);
    CHECK(!f.dispatcher.tryParsePacket(&p, oversized.data(), 256));
}
TEST(dispatch_airtime_reset, "UNIT-DISPATCH-015", "TX accounting uses modem airtime across stats reset while active") {
    Fixture f; f.begin();
    f.dispatcher.sendPacket(f.packet(PAYLOAD_TYPE_TXT_MSG, ROUTE_TYPE_DIRECT), 0);
    f.dispatcher.loop(); f.clock.now = 350;
    f.dispatcher.resetStats(); f.complete();
    CHECK(f.dispatcher.getNumSentDirect() == 1 && f.dispatcher.getNumSentFlood() == 0);
    CHECK(f.dispatcher.getTotalAirTime() == 100); // wall time was 250ms
    CHECK(f.radio.finished == 1 && f.pool.getFreeCount() == 32);
}
TEST(dispatch_clock_wrap, "UNIT-DISPATCH-016", "Delayed send and TX expiry operate across clock wrap") {
    Fixture f; f.clock.now = 0xFFFFFFF0u; f.begin();
    f.dispatcher.sendPacket(f.packet(), 1, 32);
    f.clock.now = 0x0Fu; f.dispatcher.loop(); CHECK(f.radio.attempts == 0);
    f.clock.now = 0x10u; f.dispatcher.loop(); CHECK(f.radio.attempts == 1);
    f.clock.now = 0x10u + 301u; f.dispatcher.loop(); CHECK(f.dispatcher.failures == 0);
    f.radio.active = false; f.dispatcher.loop();                      // expired: failed and sent again
    CHECK(f.dispatcher.failures == 1 && f.radio.attempts == 2);
    f.complete(); CHECK(f.pool.getFreeCount() == 32);
}
TEST(dispatch_generated_rx, "UNIT-DISPATCH-017", "Generated dispatcher inputs obey version header and path bounds") {
    Fixture f; f.begin(); uint32_t seed = 0xD15CA7C4;
    for (unsigned len = 0; len <= 255; ++len) for (unsigned n = 0; n < 16; ++n) {
        std::vector<uint8_t> input(len);
        for (auto& b : input) b = nextRandom(seed) >> 24;
        mesh::Packet p;
        if (f.dispatcher.tryParsePacket(&p, input.data(), len)) {
            CHECK(p.getPayloadVer() == 0 && p.getPathHashSize() <= 3);
            CHECK(p.getPathByteLen() <= 64 && p.payload_len <= 184);
            CHECK(p.getRawLength() == int(len));
        }
    }
    // Retain the existing Dispatcher contract for a complete, empty-payload frame.
    // Packet::readFrom has a stricter nonempty-payload contract; don't conflate them.
    const uint8_t empty[] = {9, 0}; mesh::Packet p;
    CHECK(f.dispatcher.tryParsePacket(&p, empty, sizeof(empty)) && p.payload_len == 0);
}
TEST(dispatch_post_busy_hold, "UNIT-DISPATCH-018", "Busy deferral holds every transmit until the retry even after the channel clears") {
    Fixture f; f.begin(); f.radio.receiving = true;
    f.dispatcher.sendPacket(f.packet(), 0); f.dispatcher.loop();
    CHECK(f.radio.attempts == 0 && f.dispatcher.wakes.back() == 101);
    f.radio.receiving = false; f.clock.now = 150; f.dispatcher.loop();  // RX ended
    CHECK(f.radio.attempts == 0 && f.dispatcher.wakes.back() == 51);
    f.clock.now = 200; f.dispatcher.loop(); CHECK(f.radio.attempts == 1);
    f.complete(); CHECK(f.pool.getFreeCount() == 32);
}
TEST(dispatch_lbt_backoff_state, "UNIT-DISPATCH-019", "LBT refusals are counted, RX busy is not, a send resets the count") {
    Fixture f; f.begin(); f.radio.receiving = true;
    f.dispatcher.sendPacket(f.packet(), 0); f.dispatcher.loop();         // RX-busy deferral
    f.radio.receiving = false; f.radio.accept = false;
    f.clock.now = 200; f.dispatcher.loop();                              // LBT refusal 1
    f.clock.now = 300; f.dispatcher.loop();                              // LBT refusal 2
    CHECK(f.dispatcher.refusals_seen == std::vector<uint8_t>({0, 0, 1}));
    f.radio.accept = true; f.clock.now = 400; f.dispatcher.loop();
    CHECK(f.radio.sent.size() == 1 && f.dispatcher.getLbtStreakMaxMs() == 200);
    f.complete(); f.dispatcher.sendPacket(f.packet(), 0);
    f.radio.accept = false; f.clock.now = 500; f.dispatcher.loop();
    CHECK(f.dispatcher.refusals_seen.back() == 0);                       // the send reset it
    f.radio.accept = true; f.clock.now = 600; f.dispatcher.loop(); f.complete();
    CHECK(f.pool.getFreeCount() == 32);
}
TEST(dispatch_lbt_status, "UNIT-DISPATCH-020", "lbt.stats reports streaks, stays inside its buffer and clears with stats") {
    Fixture f; f.begin(); f.radio.accept = false;
    f.dispatcher.sendPacket(f.packet(), 0); f.dispatcher.loop();
    f.clock.now = 200; f.dispatcher.loop(); f.clock.now = 250;
    char buf[64];
    int n = f.dispatcher.formatLbtStatus(buf, sizeof(buf));
    CHECK(std::strcmp(buf, "streak:150ms max:150ms ref:2 ceil:0") == 0 && n == int(std::strlen(buf)));
    char tiny[8];
    n = f.dispatcher.formatLbtStatus(tiny, sizeof(tiny));
    CHECK(n == 7 && std::strlen(tiny) == 7);
    f.radio.accept = true; f.clock.now = 300; f.dispatcher.loop(); f.complete();
    CHECK(f.dispatcher.getLbtStreakMaxMs() == 200);
    f.dispatcher.resetStats(); CHECK(f.dispatcher.getLbtStreakMaxMs() == 0);
}
TEST(dispatch_rx_end_retry, "UNIT-DISPATCH-021", "A deferral retries one backoff after the reception ends, not on its own timer") {
    Fixture f; f.begin(); f.radio.receiving = true;
    f.dispatcher.sendPacket(f.packet(), 0); f.dispatcher.loop();       // hold-rx, fallback 200
    f.radio.receiving = false; f.radio.rx_end_seq = 1;
    f.clock.now = 150; f.dispatcher.loop();                            // reception ended
    CHECK(f.radio.attempts == 0 && f.dispatcher.wakes.back() == 101);
    f.clock.now = 200; f.dispatcher.loop(); CHECK(f.radio.attempts == 0);
    f.clock.now = 250; f.dispatcher.loop(); CHECK(f.radio.attempts == 1);
    f.complete();
    // An LBT refusal waits for the packet it heard the same way, and the
    // re-queued packet stays due so the end is noticed.
    f.radio.accept = false; f.dispatcher.sendPacket(f.packet(), 0);
    f.clock.now = 300; f.dispatcher.loop();                            // refused, retry 400
    CHECK(f.radio.attempts == 2 && f.pool.getOutboundCount(300) == 1);
    f.radio.accept = true; f.radio.rx_end_seq = 2;
    f.clock.now = 330; f.dispatcher.loop(); CHECK(f.radio.attempts == 2);
    f.clock.now = 400; f.dispatcher.loop(); CHECK(f.radio.attempts == 2);
    f.clock.now = 430; f.dispatcher.loop(); CHECK(f.radio.attempts == 3);
    f.complete(); CHECK(f.pool.getFreeCount() == 32);
}
TEST(dispatch_rx_stuck, "UNIT-DISPATCH-022", "Recovery needs 10 s of RX busy with no reception ending") {
    Fixture f; f.begin(); f.radio.receiving = true;
    f.dispatcher.sendPacket(f.packet(), 0); f.dispatcher.loop();       // busy since 100
    f.clock.now = 6000; f.radio.rx_end_seq = 1; f.dispatcher.loop();  // one ended, the next began
    f.clock.now = 6100; f.dispatcher.loop();                           // busy since 6100
    f.clock.now = 15000; f.dispatcher.loop();
    CHECK(f.radio.recoveries == 0 && f.radio.attempts == 0);
    f.clock.now = 16200; f.dispatcher.loop();
    CHECK(f.radio.recoveries == 1 && f.radio.attempts == 1);
    f.complete(); CHECK(f.pool.getFreeCount() == 32);
}
TEST(dispatch_rx_end_stamp, "UNIT-DISPATCH-023", "The retry counts from the stamped reception end, a stale stamp from now") {
    Fixture f; f.begin(); f.radio.receiving = true;
    f.dispatcher.sendPacket(f.packet(), 0); f.dispatcher.loop();       // hold at 100
    f.radio.receiving = false; f.radio.rx_end_seq = 1; f.radio.rx_end_ms = 150;
    f.clock.now = 190; f.dispatcher.loop();                            // noticed 40 ms late
    CHECK(f.radio.attempts == 0 && f.dispatcher.wakes.back() == 61);   // due 150 + 100
    f.clock.now = 249; f.dispatcher.loop(); CHECK(f.radio.attempts == 0);
    f.clock.now = 250; f.dispatcher.loop(); CHECK(f.radio.attempts == 1);
    f.complete();
    f.radio.receiving = true; f.dispatcher.sendPacket(f.packet(), 0);
    f.clock.now = 3000; f.dispatcher.loop();                           // hold
    f.radio.receiving = false; f.radio.rx_end_seq = 2; f.radio.rx_end_ms = 500;
    f.clock.now = 3010; f.dispatcher.loop();                           // stamp 2.5 s old: from now
    f.clock.now = 3109; f.dispatcher.loop(); CHECK(f.radio.attempts == 1);
    f.clock.now = 3110; f.dispatcher.loop(); CHECK(f.radio.attempts == 2);
    f.complete(); CHECK(f.pool.getFreeCount() == 32);
}
TEST(lbt_backoff, "UNIT-LBT-001", "LBT backoff delays fill whole slots of a fixed window") {
    using namespace mesh;
    std::set<uint32_t> seen;
    for (uint32_t rnd = 0; rnd < 1000; ++rnd) {
        uint32_t d = lbtBackoffDelayMs(398, 12, rnd * 2654435761u);
        CHECK(d >= 12 && d <= 396 && d % 12 == 0);
        seen.insert(d);
    }
    CHECK(seen.size() == 33);                                          // every slot reachable
    CHECK(lbtBackoffDelayMs(398, 0, 0) == 10);                         // fallback slot
    CHECK(lbtBackoffDelayMs(5, 12, 0) == 12 && lbtBackoffDelayMs(5, 12, 1) == 24);
    CHECK(lbtBackoffDelayMs(2500, 12, 0xFFFFFFFFu) <= 2500);          // slow preset: one packet
}
TEST(dispatch_hold_no_stale, "UNIT-DISPATCH-024", "A transmit hold ends at its time and does not return half a clock wrap later") {
    Fixture f; f.begin();                                              // boot at 100, never defers
    f.clock.now = 100u + 0x80000001u;                                  // 24.9 days of uptime
    f.dispatcher.sendPacket(f.packet(), 0); f.dispatcher.loop();
    CHECK(f.radio.attempts == 1); f.complete();
    Fixture g; g.begin(); g.radio.receiving = true;
    g.dispatcher.sendPacket(g.packet(), 0); g.dispatcher.loop();       // hold until 200
    g.radio.receiving = false; g.clock.now = 200; g.dispatcher.loop();
    CHECK(g.radio.attempts == 1); g.complete();
    g.clock.now = 200u + 0x80000001u;                                  // 24.9 days after that hold
    g.dispatcher.sendPacket(g.packet(), 0); g.dispatcher.loop();
    CHECK(g.radio.attempts == 2); g.complete();
    CHECK(g.pool.getFreeCount() == 32);
}
TEST(dispatch_budget_long_idle, "UNIT-DISPATCH-025", "Budget refill survives a long silence and keeps the division remainder") {
    Fixture f; f.dispatcher.window = 3600000; f.begin(10);             // 360 s budget
    f.radio.airtime = 400000;                                          // one send drains it
    f.dispatcher.sendPacket(f.packet(), 0); f.dispatcher.loop(); f.complete();
    CHECK(f.dispatcher.getRemainingTxBudget() == 0);
    f.radio.airtime = 100;
    f.clock.now = 100u + 429496800u;                                   // 4.97 days: elapsed * 10 passes 2^32
    f.dispatcher.sendPacket(f.packet(), 0); f.dispatcher.loop();
    CHECK(f.radio.attempts == 2 && f.dispatcher.getRemainingTxBudget() == 360000);
    f.complete();
    Fixture g; g.begin(10);                                            // 100 ms budget, 50 ms threshold
    g.dispatcher.sendPacket(g.packet(), 0); g.dispatcher.loop(); g.complete();
    g.dispatcher.sendPacket(g.packet(), 0); g.dispatcher.loop();       // budget 0: held
    g.clock.now = 115; g.dispatcher.loop(); CHECK(g.dispatcher.getRemainingTxBudget() == 1);
    g.clock.now = 130; g.dispatcher.loop(); CHECK(g.dispatcher.getRemainingTxBudget() == 3);  // 5 ms carried
    g.clock.now = 600; g.dispatcher.loop(); CHECK(g.radio.attempts == 2);
    g.complete(); CHECK(g.pool.getFreeCount() == 32);
    Fixture h; h.begin(11);                                            // 110 ms budget
    h.dispatcher.sendPacket(h.packet(), 0); h.dispatcher.loop(); h.complete();
    h.dispatcher.sendPacket(h.packet(), 0);
    for (uint32_t t = 100; t <= 200; t += 10) { h.clock.now = t; h.dispatcher.loop(); }
    CHECK(h.radio.attempts == 1 && h.dispatcher.getRemainingTxBudget() == 21);  // 10 + 11 % of 100 ms
    h.clock.now = 1000; h.dispatcher.loop(); h.complete(); CHECK(h.pool.getFreeCount() == 32);
}
TEST(dispatch_refusal_order, "UNIT-DISPATCH-026", "Refused or gated packet keeps its place ahead of equal priorities") {
    const std::vector<std::vector<uint8_t>> order({{9, 0, 0xAA}, {9, 0, 0xBB}});
    for (int gate = 0; gate < 2; ++gate) {
        Fixture f; f.begin();
        if (gate) f.radio.block_final_gate = true; else f.radio.accept = false;
        auto a = f.packet(), b = f.packet(); b->payload[0] = 0xBB;
        f.dispatcher.sendPacket(a, 3); f.dispatcher.sendPacket(b, 3);
        f.dispatcher.loop();                                           // a picked, refused / gated
        CHECK(f.radio.attempts == unsigned(1 - gate) && f.pool.getOutboundByIdx(0) == a);
        f.radio.accept = true; f.radio.block_final_gate = false;
        f.clock.now = 200; f.dispatcher.loop(); f.complete();
        f.dispatcher.loop(); f.complete();
        CHECK(f.radio.sent == order && f.pool.getFreeCount() == 32);
    }
}
TEST(dispatch_lbt_ceiling, "UNIT-DISPATCH-027", "cad.ceiling sends without LBT once the first refusal is that old") {
    Fixture f; f.begin(); f.radio.accept = false; f.dispatcher.ceiling = 1000;
    f.dispatcher.sendPacket(f.packet(), 1); f.dispatcher.loop();          // first refusal at 100
    for (uint32_t t = 200; t <= 1000; t += 100) { f.clock.now = t; f.dispatcher.loop(); }
    CHECK(f.radio.attempts == 10 && f.radio.no_lbt == 0 && f.radio.sent.empty());
    f.clock.now = 1100; f.dispatcher.loop();                               // 1000 ms after it
    CHECK(f.radio.no_lbt == 1 && f.radio.sent.size() == 1);
    CHECK(f.dispatcher.lbtStats().find("ref:10 ceil:1") != std::string::npos);  // streak not ended
    f.complete();
    f.dispatcher.sendPacket(f.packet(), 1);                                // a new packet: own clock
    f.clock.now = 1200; f.dispatcher.loop(); f.clock.now = 1300; f.dispatcher.loop();
    CHECK(f.radio.no_lbt == 1 && f.radio.sent.size() == 1);
    f.radio.accept = true; f.clock.now = 1400; f.dispatcher.loop(); f.complete();
    CHECK(f.radio.no_lbt == 1 && f.radio.sent.size() == 2 && f.pool.getFreeCount() == 32);
    CHECK(f.dispatcher.lbtStats().find("ref:0 ceil:1") != std::string::npos);   // a clear send ends it

    Fixture g; g.begin(); g.radio.accept = false;                          // no ceiling: never forced
    g.dispatcher.sendPacket(g.packet(), 1);
    for (uint32_t t = 100; t <= 5000; t += 100) { g.clock.now = t; g.dispatcher.loop(); }
    CHECK(g.radio.no_lbt == 0 && g.radio.sent.empty());
    g.radio.accept = true; g.clock.now = 5100; g.dispatcher.loop(); g.complete();
}
namespace {
// Hands every retransmit to a peer Dispatcher, as the forwarder role does.
struct HandoffDispatcher : test_support::Dispatcher {
    mesh::Dispatcher* peer = nullptr;
    using test_support::Dispatcher::Dispatcher;
    void queueRetransmit(mesh::Packet* pkt, uint8_t priority, uint32_t delay_millis) override {
        static_cast<HandoffDispatcher*>(peer)->acceptHandoff(pkt, priority, delay_millis);
    }
    void acceptHandoff(mesh::Packet* pkt, uint8_t priority, uint32_t delay_millis) {
        mesh::Dispatcher::queueRetransmit(pkt, priority, delay_millis);
    }
};
}
TEST(dispatch_retransmit_handoff, "UNIT-DISPATCH-028", "A retransmit handed to a peer Dispatcher goes out on the peer radio only") {
    Clock clock; Radio ra, rb;
    StaticPoolPacketManager pa, pb;
    HandoffDispatcher a(ra, clock, pa), b(rb, clock, pb);
    a.peer = &b; b.peer = &a;
    { auto p = pa.allocNew(); pa.free(p); }
    a.begin(); b.begin();
    a.action = ACTION_RETRANSMIT_DELAYED(1, 30);
    ra.incoming.push_back({0x09, 0x00, 0xAA});  // flood TXT_MSG, no path
    a.loop();
    CHECK(a.received.size() == 1 && pa.getOutboundTotal() == 0 && pb.getOutboundTotal() == 1);
    CHECK(b.wakes == std::vector<uint32_t>({30}) && a.wakes.empty());
    clock.now += 30; a.loop(); b.loop();
    CHECK(ra.attempts == 0 && rb.sent == std::vector<std::vector<uint8_t>>({{0x09, 0x00, 0xAA}}));
    rb.completion = true; b.loop();
    CHECK(pa.getFreeCount() == 32);
}
namespace {
struct PeerHoldDispatcher : test_support::Dispatcher {
    bool peer_receiving = false;
    using test_support::Dispatcher::Dispatcher;
    bool holdTxForOtherRadio(uint32_t) override { return peer_receiving; }
};
}
TEST(dispatch_peer_hold, "UNIT-DISPATCH-029", "A hold for another radio defers TX without counting toward RX-stuck recovery") {
    Clock clock; Radio radio; StaticPoolPacketManager pool;
    PeerHoldDispatcher d(radio, clock, pool);
    { auto p = pool.allocNew(); pool.free(p); }
    d.begin(); d.peer_receiving = true;
    auto p = d.obtainNewPacket(); p->header = ROUTE_TYPE_FLOOD | (PAYLOAD_TYPE_TXT_MSG << 2); p->payload_len = 1;
    d.sendPacket(p, 1);
    for (int i = 0; i < 100; i++) { clock.now += 100; d.loop(); }   // 10 s, past the stuck duration
    CHECK(radio.attempts == 0 && radio.recoveries == 0);
    CHECK((d.getErrFlags() & ERR_EVENT_CAD_TIMEOUT) == 0 && pool.getOutboundTotal() == 1);
    d.peer_receiving = false; clock.now += 100; d.loop();
    CHECK(radio.attempts == 1);
    radio.completion = true; d.loop(); CHECK(pool.getFreeCount() == 32);
}
TEST(dispatch_freeze_resume, "UNIT-DISPATCH-030", "A busy channel freezes the backoff: the retry resumes the unspent part, not a fresh draw") {
    Fixture f; f.begin(); f.radio.rx_end_ms = 100;                     // the count runs from 100
    f.dispatcher.sendPacket(f.packet(), 0, 300);                       // due 400
    f.radio.receiving = true; f.clock.now = 400; f.dispatcher.loop();  // stopped at 400
    CHECK(f.radio.attempts == 0);
    f.radio.receiving = false; f.radio.rx_end_seq = 1;
    f.radio.rx_start_ms = 350; f.radio.rx_end_ms = 480;                // began 50 ms before the stop
    f.clock.now = 480; f.dispatcher.loop();
    CHECK(f.radio.attempts == 0 && f.dispatcher.wakes.back() == 51);  // 50 left, from the end
    f.clock.now = 529; f.dispatcher.loop(); CHECK(f.radio.attempts == 0);
    f.clock.now = 530; f.dispatcher.loop(); CHECK(f.radio.attempts == 1);
    f.complete();
}
TEST(dispatch_freeze_bounds, "UNIT-DISPATCH-031", "A frozen remainder is whole slots, capped by the window, and unknown starts draw afresh") {
    auto run = [](uint32_t start, uint32_t window, uint32_t count_end) {
        Fixture f; f.begin(); f.dispatcher.lbt_window = window; f.radio.rx_end_ms = count_end;
        f.dispatcher.sendPacket(f.packet(), 0, 300);
        f.radio.receiving = true; f.clock.now = 400; f.dispatcher.loop();
        f.radio.receiving = false; f.radio.rx_end_seq = 1;
        f.radio.rx_start_ms = start; f.radio.rx_end_ms = 480;
        f.clock.now = 480; f.dispatcher.loop();
        return f.dispatcher.wakes.back() - 1;                          // ms to the retry
    };
    CHECK(run(50, 0, 100) == 300);    // began before the count: none of it was spent
    CHECK(run(50, 200, 100) == 200);  // capped by the window
    CHECK(run(355, 0, 100) == 50);    // 45 ms rounds up to whole 10 ms slots
    CHECK(run(400, 0, 100) == 10);    // stopped right at the start: one slot
    CHECK(run(0, 0, 100) == 100);     // undecoded reception: fresh draw
    CHECK(run(450, 0, 100) == 100);   // began after the stop: not what stopped it
    CHECK(run(350, 0, 0) == 100);     // count start unknown: fresh draw
}
TEST(dispatch_freeze_refusal, "UNIT-DISPATCH-032", "An LBT refusal freezes the count like a hold, and a transmit clears it") {
    Fixture f; f.begin(); f.radio.rx_end_ms = 100; f.radio.accept = false;
    f.dispatcher.sendPacket(f.packet(), 0, 300);
    f.clock.now = 400; f.dispatcher.loop(); CHECK(f.radio.attempts == 1);  // CAD busy
    f.radio.accept = true; f.radio.rx_end_seq = 1;
    f.radio.rx_start_ms = 380; f.radio.rx_end_ms = 600;
    f.clock.now = 600; f.dispatcher.loop(); CHECK(f.dispatcher.wakes.back() == 21);
    f.clock.now = 620; f.dispatcher.loop(); CHECK(f.radio.attempts == 2);
    f.complete();
    // Nothing frozen now: the next deferral's reception end draws afresh.
    f.radio.receiving = true; f.dispatcher.sendPacket(f.packet(), 0);
    f.clock.now = 700; f.dispatcher.loop();
    f.radio.receiving = false; f.radio.rx_end_seq = 2; f.radio.rx_start_ms = 0; f.radio.rx_end_ms = 750;
    f.clock.now = 750; f.dispatcher.loop(); CHECK(f.dispatcher.wakes.back() == 101);
}
TEST(dispatch_freeze_first_stop, "UNIT-DISPATCH-034", "Repeated holds inside one reception keep the first stop, not the last") {
    Fixture f; f.begin(); f.radio.rx_end_ms = 100;
    f.dispatcher.sendPacket(f.packet(), 0, 300);                       // due 400
    f.radio.receiving = true; f.clock.now = 400; f.dispatcher.loop();  // stop at 400, fallback 500
    f.clock.now = 500; f.dispatcher.loop();                            // fallback ends mid-reception
    f.clock.now = 600; f.dispatcher.loop();
    CHECK(f.radio.attempts == 0);
    f.radio.receiving = false; f.radio.rx_end_seq = 1;
    f.radio.rx_start_ms = 350; f.radio.rx_end_ms = 650;
    f.clock.now = 650; f.dispatcher.loop();
    CHECK(f.dispatcher.wakes.back() == 51);                            // 400 - 350, not 600 - 350
}
TEST(dispatch_freeze_late_wake, "UNIT-DISPATCH-035", "A remainder never outgrows the hold it came from, even after a late wake") {
    Fixture f; f.begin(); f.radio.rx_end_ms = 100;
    f.dispatcher.sendPacket(f.packet(), 0, 300);
    f.radio.receiving = true; f.clock.now = 400; f.dispatcher.loop();
    f.radio.receiving = false; f.radio.rx_end_seq = 1;
    f.radio.rx_start_ms = 350; f.radio.rx_end_ms = 480;
    f.clock.now = 480; f.dispatcher.loop();                            // hold 50, due 530
    f.radio.receiving = true; f.clock.now = 545; f.dispatcher.loop();  // noticed 15 ms late
    f.radio.receiving = false; f.radio.rx_end_seq = 2;
    f.radio.rx_start_ms = 470; f.radio.rx_end_ms = 800;                // start estimate before the count
    f.clock.now = 800; f.dispatcher.loop();
    CHECK(f.dispatcher.wakes.back() == 51);                            // 530 - 480, not 545 - 480
}
TEST(dispatch_tx_retry, "UNIT-DISPATCH-036", "A transmit the radio did not finish is sent once more, first in line and with LBT") {
    Fixture f; f.begin(); f.dispatcher.ceiling = 1000;
    auto a = f.packet(), b = f.packet(); b->payload[0] = 0xBB;
    auto give_up = [&f] { f.clock.now += 5000; f.radio.active = false; f.dispatcher.loop(); };
    f.radio.accept = false; f.dispatcher.sendPacket(a, 3); f.dispatcher.loop();
    f.radio.accept = true; f.clock.now = 1200; f.dispatcher.loop();   // sent past cad.ceiling
    CHECK(f.radio.no_lbt == 1 && f.radio.sent.size() == 1);
    f.dispatcher.sendPacket(b, 3); give_up();                         // retried at once, ahead of b
    CHECK(f.radio.sent.size() == 2 && f.radio.sent[1] == f.radio.sent[0] && f.radio.no_lbt == 1);
    CHECK(f.dispatcher.failures == 2 && f.dispatcher.getNumSentFlood() == 0 && f.dispatcher.getTotalAirTime() == 0);
    give_up();                                                        // fails again: dropped, b follows
    CHECK(f.radio.sent.size() == 3 && f.radio.sent[2].back() == 0xBB && f.pool.getFreeCount() == 31);
    f.complete(); CHECK(f.dispatcher.getNumSentFlood() == 1 && f.pool.getFreeCount() == 32);

    f.dispatcher.sendPacket(f.packet(), 3); f.dispatcher.loop(); give_up();  // a reused slot retries again
    CHECK(f.radio.sent.size() == 5);
    f.complete(); CHECK(f.dispatcher.getNumSentFlood() == 2 && f.pool.getFreeCount() == 32);
}
TEST(dispatch_budget_relayed_admin, "UNIT-DISPATCH-037", "A relayed admin packet waits for the budget like any other") {
    for (uint8_t type : {PAYLOAD_TYPE_REQ, PAYLOAD_TYPE_RESPONSE, PAYLOAD_TYPE_ANON_REQ, PAYLOAD_TYPE_CONTROL}) {
        Fixture f; f.begin(10);  // 100 ms budget, 50 ms threshold
        f.dispatcher.sendPacket(f.packet(), 0); f.dispatcher.loop(); f.complete();
        f.dispatcher.action = ACTION_RETRANSMIT_DELAYED(0, 1);
        f.radio.incoming = {{uint8_t((type << 2) | ROUTE_TYPE_FLOOD), 0, 0xBB}}; f.dispatcher.loop();
        f.clock.now += 10; f.dispatcher.loop();
        CHECK(f.radio.attempts == 1 && f.pool.getOutboundTotal() == 1);
        CHECK(f.dispatcher.wakes.back() > 400);
        f.clock.now += 600; f.dispatcher.loop(); CHECK(f.radio.attempts == 2);
        f.complete(); CHECK(f.pool.getFreeCount() == 32);
    }
}
TEST(dispatch_budget_only_own_admin, "UNIT-DISPATCH-038", "Over budget only the node's own admin packets go, best priority first, and a refused one keeps its place") {
    Fixture f; f.begin(10);
    f.dispatcher.sendPacket(f.packet(), 0); f.dispatcher.loop(); f.complete();
    auto text = f.packet(), low = f.packet(PAYLOAD_TYPE_REQ), high = f.packet(PAYLOAD_TYPE_RESPONSE);
    low->payload[0] = 0x01; high->payload[0] = 0x02;
    f.dispatcher.sendPacket(text, 0); f.dispatcher.sendPacket(low, 3); f.dispatcher.sendPacket(high, 2);
    f.radio.accept = false; f.dispatcher.loop();
    CHECK(f.radio.sent.size() == 1 && f.pool.getOutboundByIdx(0) == high && f.pool.getOutboundPriority(0) == 2);
    f.radio.accept = true; f.clock.now += 100; f.dispatcher.loop();
    CHECK(f.radio.sent.size() == 2 && f.radio.sent[1].back() == 0x02);
    f.complete();                                                      // then the other, the text still waits
    CHECK(f.radio.sent.size() == 3 && f.radio.sent[2].back() == 0x01);
    f.complete();
    CHECK(f.radio.sent.size() == 3 && f.pool.getOutboundTotal() == 1 && f.pool.getOutboundByIdx(0) == text);
    f.clock.now += 600; f.dispatcher.loop();
    CHECK(f.radio.sent.size() == 4 && f.radio.sent[3].back() == 0xAA);
    f.complete(); CHECK(f.pool.getFreeCount() == 32);
}

// The role's drain timer: one wake, replaced by every new request.
static std::vector<uint32_t> sendTimes(Fixture& f, uint32_t until) {
    std::vector<uint32_t> at;
    size_t seen = 0;
    uint32_t wake = UINT32_MAX, tx_end = UINT32_MAX;
    for (; f.clock.now <= until; ++f.clock.now) {
        if (f.dispatcher.wakes.size() > seen) { seen = f.dispatcher.wakes.size(); wake = f.clock.now + f.dispatcher.wakes.back(); }
        bool run = false;
        if (f.clock.now >= tx_end) { tx_end = UINT32_MAX; f.radio.completion = true; run = true; }
        if (f.clock.now >= wake) { wake = UINT32_MAX; run = true; }
        if (!run) continue;
        size_t sent = f.radio.sent.size();
        f.dispatcher.loop();
        if (f.radio.sent.size() > sent) { at.push_back(f.clock.now); tx_end = f.clock.now + 100; }
        if (f.dispatcher.wakes.size() > seen) { seen = f.dispatcher.wakes.size(); wake = f.clock.now + f.dispatcher.wakes.back(); }
    }
    return at;
}
TEST(dispatch_wake_each, "UNIT-DISPATCH-039", "Every delayed packet is sent when due, whatever is queued after it") {
    using Times = std::vector<uint32_t>;
    { Fixture f; f.begin();   // the later one first: its wake must come back after the other is sent
      f.dispatcher.sendPacket(f.packet(), 2, 1500); f.dispatcher.sendPacket(f.packet(), 2, 0);
      CHECK(sendTimes(f, 5000) == Times({100, 1600})); }
    { Fixture f; f.begin();   // the earlier one first: the second must not take its wake
      f.dispatcher.sendPacket(f.packet(), 2, 200); f.dispatcher.sendPacket(f.packet(), 2, 1500);
      CHECK(sendTimes(f, 5000) == Times({300, 1600})); }
    { Fixture f; f.begin();
      for (uint32_t d : {900, 300, 1200, 600}) f.dispatcher.sendPacket(f.packet(), 2, d);
      CHECK(sendTimes(f, 5000) == Times({400, 700, 1000, 1300})); }
}
TEST(dispatch_wake_forward, "UNIT-DISPATCH-040", "A forward keeps its wake when another reception and forward come in between") {
    Fixture f; f.begin();
    f.dispatcher.action = ACTION_RETRANSMIT_DELAYED(1, 700);
    f.radio.incoming.push_back({9, 0, 0x01}); f.dispatcher.loop();
    f.clock.now = 300; f.dispatcher.action = ACTION_RETRANSMIT_DELAYED(1, 50);
    f.radio.incoming.push_back({9, 0, 0x02}); f.dispatcher.loop();
    CHECK(sendTimes(f, 5000) == (std::vector<uint32_t>({350, 800})));
}

// app/CompanionMesh.cpp: the queue of messages waiting for the app, with the
// real functions cut out at configure time.
#include "test.h"
#include <app/CompanionProtocol.h>
#include <helpers/OfflineQueue.h>
#include <zephyr/logging/log.h>

#include <cstdint>
#include <cstring>
#include <deque>
#include <random>
#include <vector>

#define OFFLINE_QUEUE_SIZE 8
#define MAX_FRAME_SIZE 176

namespace {

struct Clock { int64_t getMillis() const { return 0; } };

struct CompanionMesh {
    OfflineQueue<OFFLINE_QUEUE_SIZE, 172> _offline_queue;
    bool _sync_pending = false;
    int64_t _last_sync_req_ms = 0, _vcontact_hold_expiry = 0;
    bool _vcontact_hold_msgwait = false;
    Clock clock, *_ms = &clock;
    std::vector<uint8_t> frame;  // the last one written to the app

    bool writeFrame(const uint8_t *data, size_t len) { frame.assign(data, data + len); return true; }
    void pushMsgWaiting() {}
    void addToOfflineQueue(const uint8_t *data, size_t len);
    bool peekOfflineMessage(uint8_t *dest, size_t &len);
    void confirmOfflineMessage();
    bool handleCmdSyncNextMessage(const uint8_t *data, size_t len);

    void add(uint8_t type, uint8_t id) {
        uint8_t msg[172] = {type, id};  // full length: OFFLINE_QUEUE_SIZE of them fill the queue
        addToOfflineQueue(msg, sizeof(msg));
    }
    // One request of the app: the id it gets, or -1 for "no more messages".
    int next() {
        handleCmdSyncNextMessage(nullptr, 0);
        return frame[0] == PACKET_NO_MORE_MSGS ? -1 : frame[1];
    }
};

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"
#include "offline_queue.inc"
#pragma GCC diagnostic pop

std::vector<int> drain(CompanionMesh &m) {
    std::vector<int> got;
    for (int id; (id = m.next()) >= 0;) got.push_back(id);
    return got;
}

}  // namespace

TEST(offline_queue_drop_sent_head, "UNIT-OFFLINE-001", "A message arriving on a full queue while the app syncs costs only the one the app already has") {
    for (uint8_t type : {(uint8_t)PACKET_CHANNEL_MSG_V3, (uint8_t)PACKET_CONTACT_MSG_V3}) {
        CompanionMesh m;
        for (uint8_t id = 0; id < OFFLINE_QUEUE_SIZE; id++) m.add(type, id);
        CHECK(m.next() == 0);
        m.add(type, 8);  // drops message 0, which was sent
        CHECK((drain(m) == std::vector<int>{1, 2, 3, 4, 5, 6, 7, 8}));
    }
}

TEST(offline_queue_drop_other, "UNIT-OFFLINE-002", "Dropping a channel message behind the sent one leaves the sent one to be confirmed") {
    CompanionMesh m;
    m.add(PACKET_CONTACT_MSG_V3, 0);
    for (uint8_t id = 1; id < OFFLINE_QUEUE_SIZE; id++) m.add(PACKET_CHANNEL_MSG_V3, id);
    CHECK(m.next() == 0);
    m.add(PACKET_CONTACT_MSG_V3, 8);  // drops channel message 1
    CHECK((drain(m) == std::vector<int>{2, 3, 4, 5, 6, 7, 8}));
}

TEST(offline_queue_short_frames, "UNIT-OFFLINE-003", "Short messages use only the room they need") {
    CompanionMesh m;
    uint8_t msg[20] = {PACKET_CONTACT_MSG_V3};
    for (int id = 0; id < 8 * 173 / 21; id++) {
        msg[1] = (uint8_t)id;
        m.addToOfflineQueue(msg, sizeof(msg));
    }
    CHECK(m._offline_queue.count() == 65);
    CHECK(m.next() == 0);
    m.addToOfflineQueue(msg, sizeof(msg));  // 19 bytes were free: one more goes
    CHECK(m._offline_queue.count() == 65);
    CHECK(m.next() == 1);
}

TEST(offline_queue_model, "UNIT-OFFLINE-004", "Any mix of lengths comes out as from a plain list with the same byte budget") {
    static const uint32_t CAP = OFFLINE_QUEUE_SIZE * 173;
    std::mt19937 rng(1);
    OfflineQueue<OFFLINE_QUEUE_SIZE, 172> q;
    std::deque<std::vector<uint8_t>> model;
    auto used = [&] { size_t n = 0; for (auto &f : model) n += 1 + f.size(); return n; };
    bool was_full = false;
    for (int step = 0; step < 20000; step++) {
        if (rng() % 5 < 3) {
            std::vector<uint8_t> f(rng() % 4 ? 1 + rng() % 172 : 172);
            for (auto &b : f) b = (uint8_t)rng();
            f[0] = rng() % 3 ? PACKET_CONTACT_MSG_V3 : PACKET_CHANNEL_MSG_V3;
            bool head_dropped = false;
            while (used() + 1 + f.size() > CAP) {
                size_t i = 0;
                while (i < model.size() && model[i][0] != PACKET_CHANNEL_MSG_V3) i++;
                if (i == model.size()) i = 0;
                head_dropped |= i == 0;
                model.erase(model.begin() + (long)i);
                was_full = true;
            }
            model.push_back(f);
            CHECK(q.add(f.data(), f.size(), isChannelMessage) == head_dropped);
            if (head_dropped) CHECK(q.count() >= OFFLINE_QUEUE_SIZE);  // never fewer than it was sized for
        } else {
            q.pop();
            if (!model.empty()) model.pop_front();
        }
        CHECK((size_t)q.count() == model.size());
        uint8_t buf[172];
        size_t len = 0;
        CHECK(q.peek(buf, len) == !model.empty());
        if (!model.empty()) CHECK(std::vector<uint8_t>(buf, buf + len) == model.front());
    }
    CHECK(was_full);
}

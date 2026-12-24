// app/CompanionMesh.cpp: the queue of messages waiting for the app, with the
// real functions cut out at configure time.
#include "test.h"
#include <app/CompanionProtocol.h>
#include <zephyr/logging/log.h>

#include <cstdint>
#include <cstring>
#include <vector>

#define OFFLINE_QUEUE_SIZE 8
#define MAX_FRAME_SIZE 176

namespace {

struct Clock { int64_t getMillis() const { return 0; } };

struct CompanionMesh {
    struct QueuedFrame { uint8_t len; uint8_t buf[172]; };
    QueuedFrame _offline_queue[OFFLINE_QUEUE_SIZE] = {};
    int _offline_queue_head = 0, _offline_queue_tail = 0, _offline_queue_count = 0;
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
        uint8_t msg[2] = {type, id};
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

// app/CompanionMesh.cpp: the texts waiting for an ACK, with the real functions
// cut out at configure time.
#include "test.h"
#include <helpers/RouteHold.h>
#include <helpers/ContactInfo.h>

#include <cstring>
#include <vector>

#define ACK_TABLE_SIZE 4
#define PUSH_CODE_SEND_CONFIRMED 0x82

namespace {

void put_le32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = uint8_t(v >> (8 * i)); }
bool ui_joystick_try_match_ack(uint32_t, uint8_t *) { return false; }

struct Clock { uint32_t now = 1000; int64_t getMillis() const { return now; } };

struct CompanionMesh {
    struct AckEntry {
        uint32_t expected_ack;
        uint32_t sent_time;
        uint8_t pub_key[6];
        bool active : 1;
        bool direct : 1;
        bool missed : 1;
        uint32_t route_fp;
        uint32_t wait_ms;
    };
    AckEntry _ack_table[ACK_TABLE_SIZE] = {};
    RouteHold _route_hold;
    Clock clock, *_ms = &clock;
    std::vector<ContactInfo> contacts;
    int confirmed = 0;

    ContactInfo *lookupContactByPubKey(const uint8_t *key, int len) {
        for (auto &c : contacts) if (memcmp(c.id.pub_key, key, len) == 0) return &c;
        return nullptr;
    }
    void sendPush(uint8_t code, const uint8_t *, size_t) { confirmed += code == PUSH_CODE_SEND_CONFIRMED; }
    ContactInfo *checkConnectionsAck(const uint8_t *) { return nullptr; }
    void addPendingAck(uint32_t expected, const ContactInfo &to, bool direct, uint32_t wait_ms);
    bool findAndRemoveAck(uint32_t ack, AckEntry *out);
    void countMissedAcks();
    ContactInfo *processAck(const uint8_t *data);

    ContactInfo *ack(uint32_t crc) {
        uint8_t data[4];
        memcpy(data, &crc, 4);
        return processAck(data);
    }
};

#include "pending_ack.inc"

ContactInfo contact(uint8_t n) {
    ContactInfo c{};
    memset(c.id.pub_key, n, PUB_KEY_SIZE);
    return c;
}

}  // namespace

TEST(ack_after_contact_removed, "UNIT-ACK-001", "An ACK finds its contact after an earlier contact was deleted") {
    CompanionMesh m;
    m.contacts = {contact(1), contact(2), contact(3)};
    m.addPendingAck(0xAABBCCDD, m.contacts[1], false, 0);
    m.contacts.erase(m.contacts.begin());
    ContactInfo *c = m.ack(0xAABBCCDD);
    CHECK(c != nullptr && c->id.pub_key[0] == 2);
    CHECK(m.confirmed == 1);
    CHECK(m.ack(0xAABBCCDD) == nullptr && m.confirmed == 1);  // once
}

TEST(ack_of_removed_contact, "UNIT-ACK-002", "An ACK for a deleted contact is not credited to the one in its place") {
    CompanionMesh m;
    m.contacts = {contact(1), contact(2)};
    m.addPendingAck(7, m.contacts[0], true, 500);
    m.contacts.erase(m.contacts.begin());
    m.clock.now += 1000;
    m.countMissedAcks();
    CHECK(m.ack(7) == nullptr && m.confirmed == 0);
}

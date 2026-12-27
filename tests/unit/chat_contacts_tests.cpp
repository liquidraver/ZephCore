#include "test.h"
#include "dispatcher_fixture.h"
#include <BaseChatMesh.h>
#include <cstring>
#include <AdvertDataHelpers.h>
#include <RoutingPolicy.h>
#include <stdexcept>
#include <utility>

extern int (*test_mac_then_decrypt)(const uint8_t*, uint8_t*, const uint8_t*, int);
extern bool test_sha256_zeros;

namespace {
struct Rng : mesh::RNG {
    void random(uint8_t *dest, size_t len) override { memset(dest, 0x42, len); }
};
struct Rtc : mesh::RTCClock {
    uint32_t now = 1700000000;
    uint32_t getCurrentTime() override { return now; }
    void setCurrentTime(uint32_t t) override { now = t; }
};
struct Tables : mesh::MeshTables {
    bool wasSeen(const mesh::Packet*) override { return false; }
    void markSeen(const mesh::Packet*) override {}
    void clear(const mesh::Packet*) override {}
};
struct ChatMesh : BaseChatMesh {
    ChatMesh(mesh::Radio& r, mesh::MillisecondClock& ms, mesh::RNG& rng, mesh::RTCClock& rtc,
             mesh::PacketManager& mgr, mesh::MeshTables& t) : BaseChatMesh(r, ms, rng, rtc, mgr, t) {}
    void onDiscoveredContact(ContactInfo&, bool, uint8_t, const uint8_t*) override {}
    ContactInfo* ack_from = nullptr;
    ContactInfo* processAck(const uint8_t*) override { return ack_from; }
    int path_retries = 0;
    void handleReturnPathRetry(const ContactInfo&, const uint8_t*, uint8_t) override { ++path_retries; }
    using BaseChatMesh::onAckRecv;
    void onContactPathUpdated(const ContactInfo&) override {}
    void onMessageRecv(const ContactInfo&, mesh::Packet*, uint32_t, const char*) override {}
    void onCommandDataRecv(const ContactInfo&, mesh::Packet*, uint32_t, const char*) override {}
    void onCLICommandRecv(const ContactInfo&, mesh::Packet*, uint32_t, const char*, char*) override {}
    void onSignedMessageRecv(const ContactInfo&, mesh::Packet*, uint32_t, const uint8_t*, const char*) override {}
    uint32_t calcFloodTimeoutMillisFor(uint32_t) const override { return 1000; }
    uint32_t calcDirectTimeoutMillisFor(uint32_t, uint8_t) const override { return 1000; }
    void onSendTimeout() override {}
    void onChannelMessageRecv(const mesh::GroupChannel&, mesh::Packet*, uint32_t, const char*) override {}
    uint8_t onContactRequest(const ContactInfo&, uint32_t, const uint8_t*, uint8_t, uint8_t*) override { return 0; }
    void onContactResponse(const ContactInfo&, const uint8_t*, uint8_t) override {}
    using BaseChatMesh::searchPeersByHash;
    bool forward = false;
    bool allowPacketForward(const mesh::Packet*) override { return forward; }
    bool repeated = false;
    bool isRepeatedText(const ContactInfo&, uint32_t) override { return repeated; }
    mesh::MacFailThrottle* shared_fails = nullptr;  // another Mesh's budget, as a forwarder side uses
    mesh::MacFailThrottle& macFails() override { return shared_fails ? *shared_fails : ownFails(); }
    mesh::MacFailThrottle& ownFails() { return mesh::Mesh::macFails(); }
};
struct ChatFixture {
    test_support::Clock clock;
    test_support::Radio radio;
    StaticPoolPacketManager pool;
    Rng rng;
    Rtc rtc;
    Tables tables;
    ChatMesh mesh{radio, clock, rng, rtc, pool, tables};
};
ContactInfo makeContact(uint8_t first_byte, uint8_t type, const char *name) {
    ContactInfo c{};
    for (int i = 0; i < PUB_KEY_SIZE; ++i) c.id.pub_key[i] = uint8_t(i + 1);
    c.id.pub_key[0] = first_byte;
    c.type = type;
    strncpy(c.name, name, sizeof(c.name) - 1);
    return c;
}
}  // namespace

TEST(empty_slot_skipped, "UNIT-CHAT-001", "An empty contact slot (all-zero key) matches no lookup") {
    ChatFixture f;
    ContactInfo empty{};                       // what a cleared anon slot holds
    empty.type = ADV_TYPE_NONE;
    CHECK(empty.isEmptySlot());
    CHECK(f.mesh.addContact(empty));           // occupies a slot inside num_contacts
    ContactInfo real = makeContact(0x00, ADV_TYPE_CHAT, "alice");
    CHECK(!real.isEmptySlot());
    CHECK(f.mesh.addContact(real));

    const uint8_t zero_hash[1] = {0x00};
    CHECK(f.mesh.searchPeersByHash(zero_hash) == 1);  // only the real contact with hash 0x00

    uint8_t zero_key[PUB_KEY_SIZE] = {0};
    CHECK(f.mesh.lookupContactByPubKey(zero_key, PUB_KEY_SIZE) == nullptr);
    CHECK(f.mesh.lookupContactByPubKey(zero_key, 1) != nullptr);
    CHECK(f.mesh.lookupContactByPubKey(zero_key, 1)->id.matches(real.id));

    ContactInfo *by_name = f.mesh.searchContactsByPrefix("");
    CHECK(by_name != nullptr && strcmp(by_name->name, "alice") == 0);

    CHECK(!f.mesh.removeContact(empty));       // the empty slot is not a removable match
    CHECK(f.mesh.removeContact(real));
    CHECK(f.mesh.searchPeersByHash(zero_hash) == 0);
}

TEST(group_msg_negative_len, "UNIT-CHAT-002", "sendGroupMessage refuses a negative text length") {
    ChatFixture f;
    mesh::GroupChannel ch{};
    CHECK(!f.mesh.sendGroupMessage(1700000000, ch, "me", "x", -4));
}
TEST(trace_partial_hash, "UNIT-CHAT-003", "A TRACE ending in a partial hash entry is not forwarded") {
    ChatFixture f; f.mesh.forward = true;
    uint8_t seed[SEED_SIZE]; memset(seed, 7, sizeof(seed));
    f.mesh.self_id.fromSeed(seed);
    const uint8_t *pub = f.mesh.self_id.pub_key;
    f.mesh.begin();
    // Prime every pool slot so payload[12] holds the second byte of our key.
    for (int i = 0; i < 32; ++i) {
        std::vector<uint8_t> raw(2 + 13, 0);
        raw[0] = uint8_t((0x0C << 2) | ROUTE_TYPE_DIRECT); raw[2 + 12] = pub[1];
        f.radio.incoming.push_back(raw);
    }
    f.mesh.loop();
    CHECK(f.pool.getFreeCount() == 32);
    // 2-byte hashes, one hop done, a 3-byte hash list: one whole entry, then only the first byte of ours.
    f.radio.incoming.push_back({uint8_t((PAYLOAD_TYPE_TRACE << 2) | ROUTE_TYPE_DIRECT), 1, 0x55,
                                1, 2, 3, 4, 5, 6, 7, 8, 0x01, 0xEE, 0xEE, pub[0]});
    f.mesh.loop();
    CHECK(f.radio.attempts == 0 && f.pool.getOutboundTotal() == 0 && f.pool.getFreeCount() == 32);
}
TEST(zero_key_advert, "UNIT-CHAT-004", "An all-zero-key advert with an all-zero signature is dropped, not stored or relayed") {
    ChatFixture f; f.mesh.forward = true;
    uint8_t seed[SEED_SIZE]; memset(seed, 7, sizeof(seed));
    f.mesh.self_id.fromSeed(seed);
    f.mesh.begin();
    uint8_t app[32]; AdvertDataBuilder builder(ADV_TYPE_CHAT, "Z"); int app_len = builder.encodeTo(app);
    for (uint32_t n = 0; n < 8; ++n) {
        std::vector<uint8_t> raw = {uint8_t((PAYLOAD_TYPE_ADVERT << 2) | ROUTE_TYPE_FLOOD), 0};
        raw.insert(raw.end(), PUB_KEY_SIZE, 0);                     // pub key
        uint32_t ts = 1700000000 + n; raw.insert(raw.end(), (uint8_t*)&ts, (uint8_t*)&ts + 4);
        raw.insert(raw.end(), SIGNATURE_SIZE, 0);                   // signature
        raw.insert(raw.end(), app, app + app_len);
        f.radio.incoming.push_back(raw);
        f.mesh.loop();
        f.clock.now += 5000; f.radio.completion = true; f.mesh.loop(); f.mesh.loop();
    }
    CHECK(f.mesh.getNumContacts() == 0);
    CHECK(f.radio.sent.empty());
}
TEST(type_none_advert, "UNIT-CHAT-013", "A signed advert of type NONE is not stored, so repeats cannot take a new slot each; a CHAT advert is") {
    ChatFixture f;
    uint8_t seed[SEED_SIZE]; memset(seed, 7, sizeof(seed));
    f.mesh.self_id.fromSeed(seed);
    f.mesh.begin();
    mesh::LocalIdentity sender; memset(seed, 9, sizeof(seed)); sender.fromSeed(seed);
    auto advert = [&](uint8_t type) {
        uint8_t app[32]; AdvertDataBuilder builder(type, "N"); int app_len = builder.encodeTo(app);
        f.rtc.now += 10;
        mesh::Packet *p = f.mesh.createAdvert(sender, app, app_len);
        uint8_t buf[MAX_TRANS_UNIT]; uint8_t len = p->writeTo(buf);
        f.pool.free(p);
        f.radio.incoming.push_back(std::vector<uint8_t>(buf, buf + len));
        f.mesh.loop();
    };
    for (int n = 0; n < 3; ++n) advert(ADV_TYPE_NONE);
    CHECK(f.mesh.getNumContacts() == 0);
    advert(ADV_TYPE_CHAT);
    CHECK(f.mesh.getNumContacts() == 1);
}
TEST(anon_req_small_order_sender, "UNIT-CHAT-005", "An ANON_REQ from a small-order sender key is dropped before key exchange and decryption") {
    // Utils::MACThenDecrypt throws in the host build, so reaching decryption shows as an exception.
    auto reachesDecrypt = [](const uint8_t sender[PUB_KEY_SIZE]) {
        ChatFixture f;
        uint8_t seed[SEED_SIZE]; memset(seed, 7, sizeof(seed));
        f.mesh.self_id.fromSeed(seed);
        f.mesh.begin();
        std::vector<uint8_t> raw = {uint8_t((PAYLOAD_TYPE_ANON_REQ << 2) | ROUTE_TYPE_FLOOD), 0, f.mesh.self_id.pub_key[0]};
        raw.insert(raw.end(), sender, sender + PUB_KEY_SIZE);
        raw.insert(raw.end(), 2 + 16, 0x5A);                        // MAC + one cipher block
        f.radio.incoming.push_back(raw);
        try { f.mesh.loop(); } catch (const std::runtime_error&) { return true; }
        return false;
    };
    uint8_t zero[PUB_KEY_SIZE] = {};
    CHECK(!reachesDecrypt(zero));
    mesh::LocalIdentity peer; uint8_t peer_seed[SEED_SIZE]; memset(peer_seed, 9, sizeof(peer_seed));
    peer.fromSeed(peer_seed);
    CHECK(reachesDecrypt(peer.pub_key));                            // control: a real key is decrypted
}
TEST(ack_flood_path_retry, "UNIT-CHAT-006", "A flood ACK for us from a contact with a known path re-sends the return path, then is marked do-not-retransmit") {
    auto ackOnRoute = [](uint8_t route, uint8_t out_path_len) {
        ChatFixture f;
        ContactInfo c = makeContact(0x11, ADV_TYPE_CHAT, "bob");
        c.out_path_len = out_path_len;
        f.mesh.ack_from = &c;
        mesh::Packet pkt;
        pkt.header = uint8_t((PAYLOAD_TYPE_ACK << 2) | route);
        pkt.path_len = 0;
        f.mesh.onAckRecv(&pkt, 0x12345678);
        CHECK(pkt.isMarkedDoNotRetransmit());
        return f.mesh.path_retries;
    };
    CHECK(ackOnRoute(ROUTE_TYPE_FLOOD, 0) == 1);
    CHECK(ackOnRoute(ROUTE_TYPE_TRANSPORT_FLOOD, 2) == 1);
    CHECK(ackOnRoute(ROUTE_TYPE_FLOOD, OUT_PATH_UNKNOWN) == 0);     // no path of ours to re-send
    CHECK(ackOnRoute(ROUTE_TYPE_DIRECT, 0) == 0);                   // the peer already routes directly
}
TEST(mac_fail_throttle_budget, "UNIT-CHAT-007", "A source hash that spent its failed-datagram budget is blocked until its window ends; other hashes are not") {
    mesh::MacFailThrottle t;
    const uint32_t t0 = 0xFFFFF000u;                                // the window spans the millis wrap
    for (int n = 0; n < mesh::MacFailThrottle::BUDGET; ++n) {
        CHECK(!t.blocked(0x11, t0 + n));
        t.fail(0x11, t0 + n);
    }
    CHECK(t.blocked(0x11, t0 + 10));
    CHECK(!t.blocked(0x12, t0 + 10));
    CHECK(t.blocked(0x11, t0 + mesh::MacFailThrottle::WINDOW_MS - 1));
    CHECK(!t.blocked(0x11, t0 + mesh::MacFailThrottle::WINDOW_MS));
}
TEST(mac_fail_throttle_mesh, "UNIT-CHAT-008", "Datagrams for us that no contact accepts stop being decrypted for that source hash once its budget is spent, until the window ends") {
    static int calls;
    calls = 0;
    struct ResetHook { ~ResetHook() { test_mac_then_decrypt = nullptr; } } reset;
    test_mac_then_decrypt = [](const uint8_t*, uint8_t*, const uint8_t*, int) { ++calls; return 0; };
    ChatFixture f;
    uint8_t seed[SEED_SIZE]; memset(seed, 7, sizeof(seed));
    f.mesh.self_id.fromSeed(seed);
    mesh::LocalIdentity peer; uint8_t peer_seed[SEED_SIZE]; memset(peer_seed, 9, sizeof(peer_seed));
    peer.fromSeed(peer_seed);
    ContactInfo c = makeContact(0, ADV_TYPE_CHAT, "bob");
    memcpy(c.id.pub_key, peer.pub_key, PUB_KEY_SIZE);
    CHECK(f.mesh.addContact(c));
    f.mesh.begin();
    auto send = [&f, &peer](uint8_t fill) {
        std::vector<uint8_t> raw = {uint8_t((PAYLOAD_TYPE_TXT_MSG << 2) | ROUTE_TYPE_FLOOD), 0, f.mesh.self_id.pub_key[0], peer.pub_key[0]};
        raw.insert(raw.end(), 2 + 16, fill);                       // MAC + one cipher block, distinct per try
        f.radio.incoming.push_back(raw);
        f.mesh.loop();
    };
    const int budget = mesh::MacFailThrottle::BUDGET;
    for (int n = 0; n < budget; ++n) send(uint8_t(n));
    CHECK(calls == budget);
    send(100);
    CHECK(calls == budget);                                         // budget spent: not decrypted
    f.clock.now += mesh::MacFailThrottle::WINDOW_MS;
    send(101);
    CHECK(calls == budget + 1);                                     // the next window decrypts again
}
TEST(mac_fail_throttle_shared, "UNIT-CHAT-009", "Two Meshes of one node (forwarder sides) spend one failed-datagram budget") {
    static int calls;
    calls = 0;
    struct ResetHook { ~ResetHook() { test_mac_then_decrypt = nullptr; } } reset;
    test_mac_then_decrypt = [](const uint8_t*, uint8_t*, const uint8_t*, int) { ++calls; return 0; };
    ChatFixture a, b;
    b.mesh.shared_fails = &a.mesh.ownFails();
    uint8_t seed[SEED_SIZE]; memset(seed, 7, sizeof(seed));
    mesh::LocalIdentity peer; uint8_t peer_seed[SEED_SIZE]; memset(peer_seed, 9, sizeof(peer_seed));
    peer.fromSeed(peer_seed);
    for (ChatFixture* f : {&a, &b}) {
        f->mesh.self_id.fromSeed(seed);
        ContactInfo c = makeContact(0, ADV_TYPE_CHAT, "bob");
        memcpy(c.id.pub_key, peer.pub_key, PUB_KEY_SIZE);
        CHECK(f->mesh.addContact(c));
        f->mesh.begin();
    }
    auto send = [&peer](ChatFixture& f, uint8_t fill) {
        std::vector<uint8_t> raw = {uint8_t((PAYLOAD_TYPE_TXT_MSG << 2) | ROUTE_TYPE_FLOOD), 0, f.mesh.self_id.pub_key[0], peer.pub_key[0]};
        raw.insert(raw.end(), 2 + 16, fill);
        f.radio.incoming.push_back(raw);
        f.mesh.loop();
    };
    const int budget = mesh::MacFailThrottle::BUDGET;
    for (int n = 0; n < budget / 2; ++n) send(a, uint8_t(n));
    for (int n = budget / 2; n < budget; ++n) send(b, uint8_t(n));  // spends the same budget
    CHECK(calls == budget);
    send(a, 100);
    send(b, 101);
    CHECK(calls == budget);                                         // spent on both
}
TEST(trace_visit_cap, "UNIT-CHAT-010", "A TRACE whose hash list names this node 4 times is forwarded, 5 times is not") {
    for (int visits : {4, 5}) {
        ChatFixture f; f.mesh.forward = true;
        uint8_t seed[SEED_SIZE]; memset(seed, 7, sizeof(seed));
        f.mesh.self_id.fromSeed(seed);
        f.mesh.begin();
        // 1-byte hashes (flags 0), no hop done yet: the first entry is this node's, then other nodes between visits.
        std::vector<uint8_t> raw = {uint8_t((PAYLOAD_TYPE_TRACE << 2) | ROUTE_TYPE_DIRECT), 0, 1, 2, 3, 4, 5, 6, 7, 8, 0x00};
        for (int v = 0; v < visits; ++v) {
            raw.push_back(f.mesh.self_id.pub_key[0]);
            raw.push_back(uint8_t(f.mesh.self_id.pub_key[0] ^ 0x5A));
        }
        f.radio.incoming.push_back(raw);
        f.mesh.loop();
        CHECK(f.radio.attempts == (visits == 4 ? 1 : 0));
    }
}

TEST(repeated_text_ack_floods, "UNIT-CHAT-011",
     "A direct text is ACKed direct over the known route; the first repeat of one already received gets its ACK flooded") {
    static std::vector<uint8_t> plain;
    struct ResetHooks { ~ResetHooks() { test_mac_then_decrypt = nullptr; test_sha256_zeros = false; } } reset;
    test_mac_then_decrypt = [](const uint8_t*, uint8_t* dest, const uint8_t*, int) {
        memcpy(dest, plain.data(), plain.size()); return int(plain.size()); };
    test_sha256_zeros = true;
    const uint32_t ts = 1700000100;
    plain.assign((const uint8_t*)&ts, (const uint8_t*)&ts + 4);
    plain.push_back(0x00);                                           // TXT_TYPE_PLAIN, attempt 0
    plain.push_back('h'); plain.push_back('i');
    plain.resize(16, 0);
    // The header of the ACK sent for a direct text, the hook saying whether it is a repeat.
    auto ackHeader = [](bool repeated) {
        ChatFixture f; f.mesh.repeated = repeated;
        uint8_t seed[SEED_SIZE]; memset(seed, 7, sizeof(seed));
        f.mesh.self_id.fromSeed(seed);
        mesh::LocalIdentity peer; uint8_t peer_seed[SEED_SIZE]; memset(peer_seed, 9, sizeof(peer_seed));
        peer.fromSeed(peer_seed);
        ContactInfo c = makeContact(0, ADV_TYPE_CHAT, "bob");
        memcpy(c.id.pub_key, peer.pub_key, PUB_KEY_SIZE);
        c.out_path_len = 1;                                          // a route is known
        c.out_path[0] = 0x42;
        CHECK(f.mesh.addContact(c));
        f.mesh.begin();
        std::vector<uint8_t> raw = {uint8_t((PAYLOAD_TYPE_TXT_MSG << 2) | ROUTE_TYPE_DIRECT), 0,
                                    f.mesh.self_id.pub_key[0], peer.pub_key[0]};
        raw.insert(raw.end(), 2 + 16, 0x33);
        f.radio.incoming.push_back(raw);
        f.mesh.loop();
        for (int n = 0; n < 4 && f.radio.sent.empty(); ++n) { f.clock.now += 5000; f.radio.completion = true; f.mesh.loop(); }
        CHECK(f.radio.sent.size() == 1);
        return f.radio.sent.empty() ? uint8_t(0) : f.radio.sent[0][0];
    };
    const uint8_t first = ackHeader(false);
    CHECK(((first >> PH_TYPE_SHIFT) & PH_TYPE_MASK) == PAYLOAD_TYPE_ACK);
    CHECK((first & PH_ROUTE_MASK) == ROUTE_TYPE_DIRECT);
    const uint8_t again = ackHeader(true);
    CHECK(((again >> PH_TYPE_SHIFT) & PH_TYPE_MASK) == PAYLOAD_TYPE_ACK);
    CHECK((again & PH_ROUTE_MASK) == ROUTE_TYPE_FLOOD);
}

TEST(flood_ack_path_priority, "UNIT-CHAT-012",
     "A forwarded flooded ACK or path return is queued at priority 0; any other forwarded flood at its hop count") {
    struct RecordingPool : StaticPoolPacketManager {
        std::vector<std::pair<uint8_t, uint8_t>> queued;   // payload type, priority
        void queueOutbound(mesh::Packet* p, uint8_t pri, uint32_t at) override {
            queued.push_back({p->getPayloadType(), pri});
            StaticPoolPacketManager::queueOutbound(p, pri, at);
        }
    };
    test_support::Clock clock; test_support::Radio radio; RecordingPool pool;
    Rng rng; Rtc rtc; Tables tables;
    ChatMesh mesh{radio, clock, rng, rtc, pool, tables};
    mesh.forward = true;
    uint8_t seed[SEED_SIZE]; memset(seed, 7, sizeof(seed));
    mesh.self_id.fromSeed(seed);
    mesh.begin();
    const uint8_t other = uint8_t(mesh.self_id.pub_key[0] ^ 0x5A);       // addressed to someone else
    auto flood = [&](uint8_t type, std::vector<uint8_t> payload) {
        std::vector<uint8_t> raw = {uint8_t((type << 2) | ROUTE_TYPE_FLOOD), 3, 0x11, 0x22, 0x33};   // 3 hops so far
        raw.insert(raw.end(), payload.begin(), payload.end());
        radio.incoming.push_back(raw);
        mesh.loop();
    };
    flood(PAYLOAD_TYPE_TXT_MSG, {other, 0x01, 0xAA, 0xBB, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,
                                 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F, 0x10});
    flood(PAYLOAD_TYPE_ACK, {0xDE, 0xAD, 0xBE, 0xEF});
    flood(PAYLOAD_TYPE_PATH, {other, 0x02, 0xAA, 0xBB, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18,
                              0x19, 0x1A, 0x1B, 0x1C, 0x1D, 0x1E, 0x1F, 0x20});
    CHECK(pool.queued.size() == 3);
    for (auto& q : pool.queued) {
        if (q.first == PAYLOAD_TYPE_TXT_MSG) CHECK(q.second == 4);         // hop count after our hash is added
        else CHECK(q.second == 0);
    }
}

TEST(flood_hop_count_limit, "UNIT-CHAT-015", "A flood with 62 one-byte hops is forwarded as 63; one with 63 is not, as the count has 6 bits") {
    for (int hops : {62, 63}) {
        ChatFixture f; f.mesh.forward = true;
        uint8_t seed[SEED_SIZE]; memset(seed, 7, sizeof(seed));
        f.mesh.self_id.fromSeed(seed);
        f.mesh.begin();
        std::vector<uint8_t> raw = {uint8_t((PAYLOAD_TYPE_ACK << 2) | ROUTE_TYPE_FLOOD), uint8_t(hops)};
        raw.insert(raw.end(), hops, uint8_t(f.mesh.self_id.pub_key[0] ^ 0x5A));
        raw.insert(raw.end(), {0xDE, 0xAD, 0xBE, 0xEF});
        f.radio.incoming.push_back(raw);
        f.mesh.loop();
        f.clock.now += 5000; f.mesh.loop();
        CHECK(f.radio.sent.size() == (hops == 62 ? 1u : 0u));
        if (hops == 62) CHECK(f.radio.sent[0][1] == 63);
    }
}
TEST(multi_ack_once, "UNIT-CHAT-016", "The multipart and the plain form of one ACK count as one packet, forwarded or delivered, in either order") {
    struct SeenTables : mesh::MeshTables {             // keyed as the packet hash: type and payload
        std::vector<std::vector<uint8_t>> seen;
        static std::vector<uint8_t> key(const mesh::Packet* p) {
            std::vector<uint8_t> k{p->getPayloadType()};
            k.insert(k.end(), p->payload, p->payload + p->payload_len); return k;
        }
        bool wasSeen(const mesh::Packet* p) override { return std::find(seen.begin(), seen.end(), key(p)) != seen.end(); }
        void markSeen(const mesh::Packet* p) override { seen.push_back(key(p)); }
        void clear(const mesh::Packet*) override {}
    };
    struct AckMesh : ChatMesh {
        using ChatMesh::ChatMesh;
        int acks = 0;
        ContactInfo* processAck(const uint8_t*) override { ++acks; return nullptr; }
    };
    for (bool relay : {true, false}) for (bool multi_first : {true, false}) {
        test_support::Clock clock; test_support::Radio radio; StaticPoolPacketManager pool;
        Rng rng; Rtc rtc; SeenTables tables;
        AckMesh mesh{radio, clock, rng, rtc, pool, tables};
        mesh.forward = true;
        uint8_t seed[SEED_SIZE]; memset(seed, 7, sizeof(seed));
        mesh.self_id.fromSeed(seed);
        mesh.begin();
        auto recv = [&](uint8_t type, std::vector<uint8_t> payload) {
            std::vector<uint8_t> raw = {uint8_t((type << 2) | ROUTE_TYPE_DIRECT), uint8_t(relay ? 2 : 0)};
            if (relay) raw.insert(raw.end(), {mesh.self_id.pub_key[0], 0x22});
            raw.insert(raw.end(), payload.begin(), payload.end());
            radio.incoming.push_back(raw);
            mesh.loop();
        };
        for (bool multi : {multi_first, !multi_first}) {
            if (multi) recv(PAYLOAD_TYPE_MULTIPART, {uint8_t((1 << 4) | PAYLOAD_TYPE_ACK), 0xDE, 0xAD, 0xBE, 0xEF});
            else recv(PAYLOAD_TYPE_ACK, {0xDE, 0xAD, 0xBE, 0xEF});
        }
        for (int i = 0; i < 4; ++i) { clock.now += 2000; radio.completion = true; mesh.loop(); mesh.loop(); }
        if (relay) CHECK(radio.sent.size() == 1);      // multi.acks 0 on this relay: one plain ACK
        else CHECK(mesh.acks == 1 && radio.sent.empty());
    }
}

TEST(stored_contacts_over_limit, "UNIT-CHAT-014", "With more contacts on flash than fit, the favourites and the most recently changed ones are loaded, in any stored order") {
    const int extra = 40;
    for (bool newest_first : {false, true}) {
        ChatFixture f;
        for (int n = 0; n < MAX_CONTACTS + extra; ++n) {
            int age = newest_first ? n : MAX_CONTACTS + extra - 1 - n;   // 0 = changed last
            ContactInfo c = makeContact(0, ADV_TYPE_CHAT, "x");
            memset(c.id.pub_key, 0x55, PUB_KEY_SIZE);
            c.id.pub_key[0] = uint8_t(age); c.id.pub_key[1] = uint8_t(age >> 8);
            c.lastmod = 1700000000u - uint32_t(age);
            c.flags = age >= MAX_CONTACTS + extra - 3 ? 0x01 : 0;        // the three oldest are favourites
            f.mesh.addStoredContact(c);
        }
        CHECK(f.mesh.getNumContacts() == MAX_CONTACTS);
        for (int age = 0; age < MAX_CONTACTS + extra; ++age) {
            uint8_t key[PUB_KEY_SIZE]; memset(key, 0x55, sizeof(key));
            key[0] = uint8_t(age); key[1] = uint8_t(age >> 8);
            bool expected = age < MAX_CONTACTS - 3 || age >= MAX_CONTACTS + extra - 3;
            CHECK((f.mesh.lookupContactByPubKey(key, PUB_KEY_SIZE) != nullptr) == expected);
        }
    }
}
TEST(max_reply_len, "UNIT-POLICY-004", "maxReplyLen() is exactly what a reply packet takes, for every path length") {
    ChatFixture f;
    ContactInfo to = makeContact(0x11, ADV_TYPE_CHAT, "a");
    uint8_t secret[PUB_KEY_SIZE] = {}, data[MAX_PACKET_PAYLOAD] = {};
    // The stub cipher throws: reaching it means the length was accepted.
    auto accepted = [&](const mesh::Packet &req, size_t len) {
        try {
            return (req.isRouteFlood()
                ? f.mesh.createPathReturn(to.id, secret, req.path, req.path_len, PAYLOAD_TYPE_RESPONSE, data, len)
                : f.mesh.createDatagram(PAYLOAD_TYPE_RESPONSE, to.id, secret, data, len)) != nullptr;
        } catch (const std::runtime_error&) { return true; }
    };
    for (uint8_t route : {ROUTE_TYPE_DIRECT, ROUTE_TYPE_FLOOD}) {
        for (auto [size, hops] : {std::pair<int, int>{1, 0}, {1, 5}, {2, 12}, {3, 21}}) {
            mesh::Packet req;
            req.header = route | (PAYLOAD_TYPE_REQ << PH_TYPE_SHIFT);
            req.setPathHashSizeAndCount(size, hops);
            size_t max = mesh::maxReplyLen(&req);
            CHECK(accepted(req, max));
            CHECK(!accepted(req, max + 1));
        }
    }
}

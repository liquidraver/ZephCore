#include "test.h"
#include <gdfu_session.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/crc.h>
#include <errno.h>
#include <string.h>
#include <algorithm>

/* Runs adapters/ota/gdfu_session.c against a RAM slot and plays the proxy. */
namespace {
constexpr uint32_t TARGET = 0xA1B2C3D4;
constexpr uint64_t SESSION = 0x1122334455667788ull;
constexpr uint16_t FWID = 0xE123;
constexpr uint32_t STORE_ADDR = 0x7D6000;                      /* slot1 of a 16 MB board */

int64_t now_ms;
std::vector<uint8_t> slot;
int writes, erases, activations, power, activate_ret, write_ret, erase_ret;
size_t capacity;
gdfu_inflate inflater;

int64_t uptime() { return now_ms; }
int begin(uint32_t size) {
    if (size > capacity) return -EFBIG;
    slot.assign(capacity, 0);
    return 0;
}
int erase(uint32_t off, uint32_t len) {
    CHECK((STORE_ADDR + off + len) % GDFU_ERASE_BLOCK == 0);   /* ends on a flash block */
    if (erase_ret) return erase_ret;
    erases++;
    for (size_t i = off; i < std::min<size_t>(off + len, slot.size()); i++) slot[i] = 0xFF;
    return 0;
}
int write(uint32_t off, const uint8_t *d, uint16_t len) {
    if (write_ret) return write_ret;
    if (off + len > slot.size()) return -EFBIG;
    for (uint16_t i = 0; i < len; i++) CHECK(slot[off + i] == 0xFF);
    memcpy(&slot[off], d, len);
    writes++;
    return 0;
}
int read(uint32_t off, uint8_t *d, uint16_t len) { memcpy(d, &slot[off], len); return 0; }
int activate() { activations++; return activate_ret; }
int set_power(int8_t dbm) { power = dbm; return 0; }
const gdfu_session_ops OPS = {uptime, begin, erase, write, read, activate, set_power};

struct Reply { bool sent; uint8_t type; uint32_t offset; uint32_t seq; uint16_t length; };

struct Proxy {
    gdfu_session s;
    uint32_t seq = 0;
    uint8_t flags = 0;
    std::vector<uint8_t> image;

    explicit Proxy(size_t size = 1000) {
        now_ms = 1000; writes = erases = activations = power = activate_ret = write_ret = erase_ret = 0;
        capacity = 4096;
        gdfu_session_init(&s, &OPS, &inflater, TARGET, FWID, 2, STORE_ADDR);
        uint32_t rnd = 7;
        for (size_t i = 0; i < size; i++) image.push_back((uint8_t)(nextRandom(rnd) >> 24));
        const uint8_t magic[4] = {0x3d, 0xb8, 0xf3, 0x96};
        memcpy(image.data(), magic, 4);
    }
    Reply send(uint8_t type, uint32_t offset, const std::vector<uint8_t>& p, uint32_t target = TARGET,
               uint64_t session = SESSION, uint8_t profile = 2) {
        uint8_t raw[GDFU_MAX_FRAME_SIZE], out[GDFU_MAX_FRAME_SIZE];
        gdfu_frame f = {};
        f.type = type; f.profile = profile; f.target_id = target; f.session_id = session;
        f.flags = flags; f.sequence = seq; f.offset = offset; f.length = (uint16_t)p.size(); f.payload = p.data();
        size_t n = gdfu_session_rx(&s, raw, gdfu_frame_encode(&f, raw), out);
        if (n == 0) return {};
        gdfu_frame r;
        CHECK(gdfu_frame_decode(out, n, &r));
        CHECK(r.target_id == target && r.session_id == session && r.sequence == seq);
        return {true, r.type, r.offset, r.sequence, r.length};
    }
    std::vector<uint8_t> startPayload(uint32_t size, uint8_t mode = 4) {
        std::vector<uint8_t> p(16);
        p[0] = mode;
        for (int i = 0; i < 4; i++) p[12 + i] = (uint8_t)(size >> (8 * i));
        return p;
    }
    std::vector<uint8_t> initPacket(uint16_t fwid = FWID) {
        uint16_t crc = crc16_itu_t(0xFFFF, image.data(), image.size());
        return {0x52, 0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 1, 0,
                (uint8_t)fwid, (uint8_t)(fwid >> 8), (uint8_t)crc, (uint8_t)(crc >> 8)};
    }
    Reply start() { seq = 0; return send(GDFU_PKT_START, 0, startPayload((uint32_t)image.size())); }
    Reply data(uint32_t offset, const std::vector<uint8_t>& p) { return send(GDFU_PKT_DATA, offset, p); }
    void sendImage() {
        for (size_t off = 0; off < image.size(); off += 192) {
            std::vector<uint8_t> p(image.begin() + off, image.begin() + std::min(off + 192, image.size()));
            while (p.size() % 4) p.push_back(0xFF);
            seq++;
            Reply r = data(14 + (uint32_t)off, p);
            CHECK(r.type == GDFU_PKT_ACK && r.offset == 14 + off + p.size());
        }
    }
    void upload() {
        CHECK(start().type == GDFU_PKT_ACK);
        seq++;
        Reply r = data(0, initPacket());
        CHECK(r.type == GDFU_PKT_ACK && r.offset == 14);
        sendImage();
        seq++;
    }
};
/* A zlib stream of stored blocks, padded as the package is. */
std::vector<uint8_t> zlibStored(const std::vector<uint8_t>& d, size_t block) {
    std::vector<uint8_t> z = {0x78, 0xDA};
    uint32_t a = 1, b = 0;
    for (uint8_t c : d) { a = (a + c) % 65521; b = (b + a) % 65521; }
    for (size_t off = 0; off < d.size(); off += block) {
        size_t n = std::min(block, d.size() - off);
        z.push_back(off + n == d.size());
        for (size_t v : {n, ~n}) { z.push_back((uint8_t)v); z.push_back((uint8_t)(v >> 8)); }
        z.insert(z.end(), d.begin() + off, d.begin() + off + n);
    }
    for (uint32_t v : {b >> 8, b, a >> 8, a}) z.push_back((uint8_t)v);
    while (z.size() % 4) z.push_back(0xFF);
    return z;
}
bool isNack(const Reply& r, uint32_t code) { return r.sent && r.type == GDFU_PKT_NACK && r.offset == code; }
bool isAck(const Reply& r, uint32_t offset) { return r.sent && r.type == GDFU_PKT_ACK && r.offset == offset; }
}

TEST(gdfu_vector, "UNIT-GDFU-001", "The protocol's test vector decodes, encodes back, and fails with a wrong CRC") {
    uint8_t v[] = {0x47, 0x44, 0x46, 0x55, 1, 4, 1, 0, 1, 2, 3, 4, 1, 2, 3, 4, 5, 6, 7, 8, 0x0A, 0x0B, 0x0C, 0x0D,
                   0x10, 0x11, 0x12, 0x13, 0, 2, 0xAA, 0xBB, 0x67, 0xF3, 0x21, 0x8B};
    gdfu_frame f;
    uint8_t out[GDFU_MAX_FRAME_SIZE];
    CHECK(gdfu_frame_decode(v, sizeof(v), &f));
    CHECK(f.type == 4 && f.profile == 1 && f.target_id == 0x01020304 && f.session_id == 0x0102030405060708ull);
    CHECK(f.sequence == 0x0A0B0C0D && f.offset == 0x10111213 && f.length == 2 && f.payload[1] == 0xBB);
    CHECK(gdfu_frame_encode(&f, out) == sizeof(v) && memcmp(out, v, sizeof(v)) == 0);
    CHECK(!gdfu_frame_decode(v, sizeof(v) - 1, &f));
    v[sizeof(v) - 1] = 0x8A;
    CHECK(!gdfu_frame_decode(v, sizeof(v), &f));
}

TEST(gdfu_upload, "UNIT-GDFU-002", "An upload lands in the slot, is activated once, and exits after the ACK window") {
    Proxy p(1002);                              /* ragged: the last chunk is padded */
    p.upload();
    CHECK(memcmp(slot.data(), p.image.data(), p.image.size()) == 0);
    CHECK(activations == 0);
    CHECK(isAck(p.send(GDFU_PKT_FINISH, 0, {}), 14 + 1004));
    now_ms += 5000;
    CHECK(isAck(p.send(GDFU_PKT_FINISH, 0, {}), 14 + 1004));   /* its ACK was lost */
    CHECK(activations == 1);
    CHECK(gdfu_session_poll(&p.s) == GDFU_FINISHED);
    now_ms += GDFU_FINISH_ACK_WINDOW_MS - 5000;                /* the repeat does not extend it */
    CHECK(gdfu_session_poll(&p.s) == GDFU_EXIT);
}

TEST(gdfu_duplicates, "UNIT-GDFU-003", "A repeated START or DATA is ACKed again without a second write") {
    Proxy p;
    CHECK(isAck(p.start(), 0));
    CHECK(isAck(p.start(), 0));
    p.seq = 1;
    CHECK(isAck(p.data(0, p.initPacket()), 14));
    CHECK(isAck(p.data(0, p.initPacket()), 14));
    p.seq = 2;
    std::vector<uint8_t> chunk(p.image.begin(), p.image.begin() + 192);
    CHECK(isAck(p.data(14, chunk), 206) && isAck(p.data(14, chunk), 206));
    CHECK(writes == 1);
    p.seq = 3;
    CHECK(isNack(p.data(14, chunk), GDFU_NACK_SEQUENCE));      /* new sequence, old offset */
    CHECK(isNack(p.data(400, chunk), GDFU_NACK_SEQUENCE));     /* a gap */
    CHECK(writes == 1);
}

TEST(gdfu_start_checks, "UNIT-GDFU-004", "START is refused for a wrong profile, session, mode or size") {
    Proxy p;
    CHECK(isNack(p.send(GDFU_PKT_START, 0, p.startPayload(1000), TARGET, SESSION, 1), GDFU_NACK_PROFILE));
    CHECK(isNack(p.send(GDFU_PKT_START, 0, p.startPayload(1000), TARGET, 0), GDFU_NACK_PROFILE));
    CHECK(isNack(p.send(GDFU_PKT_START, 0, p.startPayload(1000, 3)), GDFU_NACK_IMAGE_META));
    CHECK(isNack(p.send(GDFU_PKT_START, 0, p.startPayload(0)), GDFU_NACK_IMAGE_META));
    CHECK(isNack(p.send(GDFU_PKT_START, 0, p.startPayload(5000)), GDFU_NACK_IMAGE_META));
    CHECK(gdfu_session_poll(&p.s) == GDFU_ADVERTISING);
    CHECK(isAck(p.start(), 0));
    CHECK(isNack(p.send(GDFU_PKT_START, 0, p.startPayload(1000), TARGET, SESSION + 1), GDFU_NACK_BUSY));
    CHECK(gdfu_session_poll(&p.s) == GDFU_RECEIVING);
}

TEST(gdfu_addressing, "UNIT-GDFU-005", "Another target's frame is ignored; another session's is refused") {
    Proxy p;
    CHECK(!p.send(GDFU_PKT_START, 0, p.startPayload(1000), TARGET + 1).sent);
    CHECK(isNack(p.data(0, p.initPacket()), GDFU_NACK_SESSION));
    CHECK(isAck(p.start(), 0));
    CHECK(isNack(p.send(GDFU_PKT_DATA, 0, p.initPacket(), TARGET, SESSION + 1), GDFU_NACK_SESSION));
}

TEST(gdfu_wrong_board, "UNIT-GDFU-006", "A package for another board, or not an MCUboot image, is refused before any write") {
    for (uint16_t fwid : {(uint16_t)0x00B6, (uint16_t)0xFFFE, (uint16_t)0xE124}) {
        Proxy p;
        p.start();
        CHECK(isNack(p.data(0, p.initPacket(fwid)), GDFU_NACK_IMAGE_META));
        CHECK(gdfu_session_poll(&p.s) == GDFU_ADVERTISING);
    }
    Proxy p;
    p.image[0] = 0;
    p.start();
    p.seq = 1;
    p.data(0, p.initPacket());
    p.seq = 2;
    CHECK(isNack(p.data(14, std::vector<uint8_t>(p.image.begin(), p.image.begin() + 192)), GDFU_NACK_IMAGE_META));
    CHECK(writes == 0);
}

TEST(gdfu_init_bounds, "UNIT-GDFU-007", "An init packet whose SoftDevice count exceeds the frame is refused") {
    Proxy p;
    p.start();
    auto init = p.initPacket();
    init[8] = init[9] = 0xFF;
    CHECK(isNack(p.data(0, init), GDFU_NACK_IMAGE_META));
    p.start();
    CHECK(isNack(p.data(0, {0x52, 0}), GDFU_NACK_IMAGE_META));
}

TEST(gdfu_finish_checks, "UNIT-GDFU-008", "FINISH refuses a short or corrupt image and never activates it") {
    Proxy p;
    p.start();
    p.seq = 1;
    p.data(0, p.initPacket());
    CHECK(isNack(p.send(GDFU_PKT_FINISH, 0, {}), GDFU_NACK_IMAGE_CRC));
    p.upload();                                                /* a fresh session after the refusal */
    slot[500] ^= 1;                                            /* a bad flash cell */
    CHECK(isNack(p.send(GDFU_PKT_FINISH, 0, {}), GDFU_NACK_IMAGE_CRC));
    CHECK(activations == 0);
    p.upload();
    activate_ret = -EIO;
    CHECK(isNack(p.send(GDFU_PKT_FINISH, 0, {}), GDFU_NACK_FLASH));
    CHECK(gdfu_session_poll(&p.s) == GDFU_ADVERTISING);
}

TEST(gdfu_overrun, "UNIT-GDFU-009", "Data past the announced size, a ragged chunk and a flash error are refused") {
    Proxy p;
    p.start();
    p.seq = 1;
    p.data(0, p.initPacket());
    p.sendImage();
    p.seq++;
    CHECK(isNack(p.data(14 + 1000, {1, 2, 3, 4}), GDFU_NACK_IMAGE_META));
    p.start();
    p.seq = 1;
    p.data(0, p.initPacket());
    p.seq = 2;
    CHECK(isNack(p.data(14, {1, 2, 3}), GDFU_NACK_MALFORMED));
    write_ret = -EIO;
    CHECK(isNack(p.data(14, std::vector<uint8_t>(p.image.begin(), p.image.begin() + 4)), GDFU_NACK_FLASH));
}

TEST(gdfu_timeouts, "UNIT-GDFU-010", "A silent session ends after 30 s, an unused mode after 10 min") {
    Proxy p;
    p.start();
    CHECK(isAck(p.send(GDFU_PKT_SET_TX_POWER, 0, {20}), 0) && power == 20);
    now_ms += GDFU_SESSION_TIMEOUT_MS - 1;
    CHECK(gdfu_session_poll(&p.s) == GDFU_RECEIVING);
    /* A stranger's frame does not hold the session open */
    p.send(GDFU_PKT_DATA, 0, p.initPacket(), TARGET, SESSION + 1);
    now_ms += 1;
    CHECK(gdfu_session_poll(&p.s) == GDFU_ADVERTISING && power == GDFU_DEFAULT_TX_POWER_DBM);
    now_ms += GDFU_IDLE_TIMEOUT_MS - GDFU_SESSION_TIMEOUT_MS - 1;
    CHECK(gdfu_session_poll(&p.s) == GDFU_ADVERTISING);
    now_ms += 1;
    CHECK(gdfu_session_poll(&p.s) == GDFU_EXIT);
}

TEST(gdfu_control, "UNIT-GDFU-011", "TX power is bounded, agrees on the fast link only when offered, and ABORT returns to advertising") {
    Proxy p;
    p.start();
    CHECK(isNack(p.send(GDFU_PKT_SET_TX_POWER, 0, {9}), GDFU_NACK_MALFORMED));
    CHECK(isNack(p.send(GDFU_PKT_SET_TX_POWER, 0, {23}), GDFU_NACK_MALFORMED));
    CHECK(isNack(p.send(GDFU_PKT_SET_TX_POWER, 0, {}), GDFU_NACK_MALFORMED));
    Reply r = p.send(GDFU_PKT_SET_TX_POWER, 0, {22, 1});
    CHECK(isAck(r, 0) && r.length == 1 && power == 22 && p.s.fast);
    r = p.send(GDFU_PKT_SET_TX_POWER, 0, {22});
    CHECK(isAck(r, 0) && r.length == 0 && !p.s.fast);
    CHECK(isAck(p.send(GDFU_PKT_ABORT, 0, {}), 0));
    CHECK(gdfu_session_poll(&p.s) == GDFU_ADVERTISING && power == GDFU_DEFAULT_TX_POWER_DBM);
}

TEST(gdfu_beacon_profile, "UNIT-GDFU-012", "The beacon carries ID and band; the band follows the LoRa frequency") {
    Proxy p;
    uint8_t out[GDFU_MAX_FRAME_SIZE];
    gdfu_frame f;
    CHECK(gdfu_frame_decode(out, gdfu_session_beacon(&p.s, out), &f));
    CHECK(f.type == GDFU_PKT_BEACON && f.target_id == TARGET && f.profile == 2 && f.session_id == 0);
    CHECK(f.length == 2 && f.payload[0] == 0 && f.payload[1] == GDFU_CAP_FAST_LINK);
    CHECK(gdfu_profile_frequency(gdfu_profile_for_mhz(433.65f)) == 433175000);
    CHECK(gdfu_profile_frequency(gdfu_profile_for_mhz(869.618f)) == 864100000);
    CHECK(gdfu_profile_frequency(gdfu_profile_for_mhz(910.525f)) == 915000000);
}

TEST(gdfu_compressed, "UNIT-GDFU-013", "A compressed image is stored inflated, across the window's end") {
    Proxy p(70001);
    std::vector<uint8_t> plain = p.image;
    p.image = zlibStored(plain, 9001);
    capacity = 80000;
    p.upload();
    CHECK(isAck(p.send(GDFU_PKT_FINISH, 0, {}), 14 + (uint32_t)p.image.size()) && activations == 1);
    CHECK(memcmp(slot.data(), plain.data(), plain.size()) == 0);
    CHECK(slot[70001] == 0xFF && p.s.stored == 70004);
}

TEST(gdfu_compressed_bad, "UNIT-GDFU-014", "A compressed image that is corrupt, cut short or not MCUboot's is refused") {
    auto last = [](Proxy& p) {
        Reply r = {};
        p.start();
        p.seq = 1;
        p.data(0, p.initPacket());
        for (size_t off = 0; off < p.image.size() && r.type != GDFU_PKT_NACK; off += 192) {
            p.seq++;
            r = p.data(14 + (uint32_t)off, {p.image.begin() + off, p.image.begin() + std::min(off + 192, p.image.size())});
        }
        if (r.type == GDFU_PKT_ACK) { p.seq++; r = p.send(GDFU_PKT_FINISH, 0, {}); }
        return r;
    };
    Proxy bad;
    bad.image = zlibStored(bad.image, 500);
    bad.image[300] ^= 1;                                       /* the package's CRC matches, the stream's does not */
    CHECK(isNack(last(bad), GDFU_NACK_IMAGE_META));
    Proxy cut;
    cut.image = zlibStored(cut.image, 500);
    cut.image.resize(800);
    CHECK(isNack(last(cut), GDFU_NACK_IMAGE_CRC));
    Proxy other;
    other.image[0] = 0;
    other.image = zlibStored(other.image, 500);
    CHECK(isNack(last(other), GDFU_NACK_IMAGE_META) && writes == 0);
    CHECK(activations == 0);
}

TEST(gdfu_compressed_overrun, "UNIT-GDFU-015", "An image that inflates past the store is refused") {
    Proxy p(4400);
    p.image = zlibStored(p.image, 4400);
    gdfu_inflate_init(&inflater);
    CHECK(isNack(p.start(), GDFU_NACK_IMAGE_META));            /* larger than the store as sent */
    slot.assign(4096, 0xFF);
    auto sink = [](void *, const uint8_t *d, uint32_t len) {
        static uint32_t off;
        int ret = write(off, d, (uint16_t)len);
        off += len;
        return ret;
    };
    CHECK(gdfu_inflate_feed(&inflater, p.image.data(), p.image.size(), sink, nullptr) == -EFBIG);
}

TEST(gdfu_fast_link, "UNIT-GDFU-016", "On the fast link only a burst's last frame is answered, and a gap is reported by offset") {
    Proxy p;
    auto chunk = [&p](int i) { return std::vector<uint8_t>(p.image.begin() + 192 * i, p.image.begin() + 192 * (i + 1)); };
    auto frame = [&](uint32_t seq, int i, bool more) {
        p.seq = seq;
        p.flags = more ? GDFU_FLAG_MORE : 0;
        return p.data(14 + 192 * i, chunk(i));
    };
    p.start();
    CHECK(!p.s.fast_reply);
    p.seq = 1;
    CHECK(p.send(GDFU_PKT_SET_TX_POWER, 0, {10, 1}).length == 1 && !p.s.fast_reply);
    p.seq = 2;
    CHECK(isAck(p.data(0, p.initPacket()), 14) && p.s.fast_reply);
    CHECK(!frame(3, 0, true).sent && !frame(4, 1, true).sent);
    CHECK(isAck(frame(5, 2, false), 14 + 192 * 3) && writes == 3);
    CHECK(isAck(frame(5, 2, false), 14 + 192 * 3) && writes == 3);   /* its ACK was lost */
    CHECK(!frame(7, 4, true).sent);                                  /* frame 3 was lost */
    CHECK(isAck(frame(7, 4, false), 14 + 192 * 3) && writes == 3);
    CHECK(isAck(frame(8, 3, false), 14 + 192 * 4) && writes == 4);
    p.flags = 0;
    p.send(GDFU_PKT_ABORT, 0, {});
    CHECK(!p.s.fast && !p.s.fast_reply);
}

TEST(gdfu_more_on_old_link, "UNIT-GDFU-017", "Without the fast link every frame is answered, MORE or not") {
    Proxy p;
    p.start();
    p.seq = 1;
    p.flags = GDFU_FLAG_MORE;
    CHECK(isAck(p.data(0, p.initPacket()), 14) && !p.s.fast_reply);
    p.seq = 2;
    CHECK(isNack(p.data(400, {1, 2, 3, 4}), GDFU_NACK_SEQUENCE));
}

TEST(gdfu_erase, "UNIT-GDFU-018", "START erases twice the announced size in one call, and an image that grows past it gets the next flash block") {
    Proxy p(100000);
    capacity = 0x7C0000;                                       /* an 8 MB slot */
    CHECK(isAck(p.start(), 0) && erases == 1 && p.s.erased == 0x810000 - STORE_ADDR);   /* for 200000 bytes */
    p.s.erased = 0x7E0000 - STORE_ADDR;                        /* as if START had erased to the first block end only */
    std::fill(slot.begin() + p.s.erased, slot.end(), 0);
    p.seq = 1;
    p.data(0, p.initPacket());
    p.sendImage();
    p.seq++;
    CHECK(erases == 2 && p.s.erased == 0x7F0000 - STORE_ADDR);
    CHECK(isAck(p.send(GDFU_PKT_FINISH, 0, {}), 14 + 100000) && activations == 1);
}

TEST(gdfu_erase_error, "UNIT-GDFU-019", "A failed erase refuses START, and ends a session when it comes later") {
    Proxy p;
    erase_ret = -EIO;
    CHECK(isNack(p.start(), GDFU_NACK_FLASH) && gdfu_session_poll(&p.s) == GDFU_ADVERTISING);
    erase_ret = 0;
    CHECK(isAck(p.start(), 0));
    p.seq = 1;
    p.data(0, p.initPacket());
    p.s.erased = 0;
    erase_ret = -EIO;
    p.seq = 2;
    CHECK(isNack(p.data(14, std::vector<uint8_t>(p.image.begin(), p.image.begin() + 192)), GDFU_NACK_FLASH));
    CHECK(writes == 0 && gdfu_session_poll(&p.s) == GDFU_ADVERTISING);
}

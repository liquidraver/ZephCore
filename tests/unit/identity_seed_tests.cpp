// adapters/rng/ZephyrRNG.cpp: when the identity seed counts as random, with the real functions cut out at configure time.
#include "test.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <sys/types.h>

namespace {

struct Rebooted {};

std::function<int(uint8_t*, size_t)> csrand;
bool beat;

int sys_csrand_get(void* dst, size_t len) { return csrand((uint8_t*)dst, len); }
ssize_t hwinfo_get_device_id(uint8_t* id, size_t len) { memset(id, 0x5A, len); return (ssize_t)len; }

struct Utils {
    static void cryptoPanicReboot(const char*) { throw Rebooted(); }
    static void secureZeroize(void* buf, size_t len) { memset(buf, 0, len); }
};

struct beat_stats {};
bool sample_two_clock_beat(uint8_t*, size_t, size_t, uint32_t, beat_stats*) { return beat; }
void report_beat(const char*, const beat_stats*) {}

int extract_via_aes_ctr(const uint8_t* pool, size_t, uint8_t* out, size_t len, char*, size_t) {
    memcpy(out, pool, len);
    out[0] = 1;  // never the degenerate output, which has its own check
    return 0;
}

struct ZephyrRNG {
    static void mixIdentitySeed(uint8_t* out, size_t out_len, const uint8_t* extra = nullptr, size_t extra_len = 0);
};

#define HAVE_TWO_CLOCK_BEAT 1
#define RNG_RPT(...) do { if (false) printf(__VA_ARGS__); } while (0)
#include "identity_seed.inc"
#undef RNG_RPT
#undef HAVE_TWO_CLOCK_BEAT

bool reboots() {
    uint8_t seed[32];
    try { ZephyrRNG::mixIdentitySeed(seed, sizeof(seed)); } catch (const Rebooted&) { return true; }
    return false;
}

int good(uint8_t* dst, size_t len) {
    static uint32_t state = 1;
    for (size_t i = 0; i < len; i++) dst[i] = (uint8_t)(nextRandom(state) >> 24);
    return 0;
}
int failed(uint8_t*, size_t) { return -5; }
int stuck(uint8_t* dst, size_t len) { memset(dst, 0xA7, len); return 0; }
int stuckWord(uint8_t* dst, size_t len) {
    static const uint8_t word[4] = {0x12, 0x34, 0x56, 0x78};
    for (size_t i = 0; i < len; i++) dst[i] = word[i % 4];
    return 0;
}

}  // namespace

TEST(identity_seed_stuck_rng, "UNIT-IDENTITY-SEED-001", "A hardware RNG that reports success but is stuck does not make an identity") {
    beat = false;
    for (auto source : {failed, stuck, stuckWord}) {
        csrand = source;
        CHECK(reboots());
    }
    csrand = good;
    CHECK(!reboots());
}

TEST(identity_seed_one_source, "UNIT-IDENTITY-SEED-002", "One working source is enough: either draw, or the two-clock beat") {
    for (bool first : {true, false}) {
        int calls = 0;
        beat = false;
        csrand = [&](uint8_t* dst, size_t len) { return (calls++ == 0) == first ? good(dst, len) : stuck(dst, len); };
        CHECK(!reboots());
        CHECK(calls == 2);
    }
    beat = true;
    for (auto source : {failed, stuck}) {
        csrand = source;
        CHECK(!reboots());
    }
}

TEST(identity_seed_threshold, "UNIT-IDENTITY-SEED-003", "A draw needs 32 distinct values among its 64 bytes") {
    beat = false;
    for (int distinct : {31, 32}) {
        csrand = [&](uint8_t* dst, size_t len) {
            for (size_t i = 0; i < len; i++) dst[i] = (uint8_t)(i % (size_t)distinct);
            return 0;
        };
        CHECK(reboots() == (distinct < 32));
    }
}

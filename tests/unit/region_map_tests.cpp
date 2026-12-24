// helpers/RegionMap.cpp: the table keeps to its size.
#include "test.h"
#include <RegionMap.h>
#include <SHA256.h>

#include <cstdio>
#include <cstring>

// Region keys are not under test.
SHA256::SHA256() {}
void SHA256::reset() {}
void SHA256::clear() {}
void SHA256::update(const void *, size_t) {}
void SHA256::finalize(void *hash, size_t len) { memset(hash, 0, len); }
void SHA256::resetHMAC(const void *, size_t) {}
void SHA256::finalizeHMAC(const void *, size_t, void *hash, size_t len) { memset(hash, 1, len); }

TEST(region_full, "UNIT-REGION-001", "A full table takes no new region, with or without an id, and still moves the ones it has") {
    static TransportKeyStore keys;
    static RegionMap map(keys);
    char name[16];
    for (int i = 0; i < MAX_REGION_ENTRIES; i++) {
        snprintf(name, sizeof(name), "r%d", i);
        CHECK(map.putRegion(name, 0, i % 2 ? 0 : 100 + i) != nullptr);
    }
    CHECK(map.getCount() == MAX_REGION_ENTRIES);
    CHECK(map.putRegion("extra", 0) == nullptr);
    CHECK(map.putRegion("extra", 0, 7) == nullptr);
    CHECK(map.getCount() == MAX_REGION_ENTRIES);
    RegionEntry *r0 = map.findByName("r0");
    CHECK(r0 != nullptr && r0->id == 100);
    RegionEntry *moved = map.putRegion("r1", r0->id);
    CHECK(moved != nullptr && moved->parent == r0->id);
    CHECK(map.getWildcard().isWildcard());
}

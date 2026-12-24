// helpers/SharedSecretCache.h: the secrets of the contacts used last.
#include "test.h"
#include <helpers/ContactInfo.h>
#include <helpers/SharedSecretCache.h>

#include <array>
#include <cstring>
#include <vector>

namespace {

using Secret = std::array<uint8_t, PUB_KEY_SIZE>;

mesh::LocalIdentity makeIdentity(uint8_t n) {
    uint8_t seed[SEED_SIZE];
    memset(seed, n, sizeof(seed));
    mesh::LocalIdentity id;
    id.fromSeed(seed);
    return id;
}

Secret direct(const mesh::LocalIdentity &self, const mesh::Identity &peer) {
    Secret s;
    self.calcSharedSecret(s.data(), peer);
    return s;
}

bool same(const uint8_t *got, const Secret &want) { return memcmp(got, want.data(), want.size()) == 0; }

}  // namespace

TEST(shared_secret_many, "UNIT-SECRET-001", "More contacts than the cache holds: each always gets its own secret") {
    const mesh::LocalIdentity self = makeIdentity(1);
    std::vector<ContactInfo> contacts(20);
    for (size_t i = 0; i < contacts.size(); i++) contacts[i].id = makeIdentity((uint8_t)(10 + i));
    for (int round = 0; round < 3; round++) {
        for (size_t i = 0; i < contacts.size(); i++) {
            const ContactInfo &c = contacts[(i * 7 + (size_t)round) % contacts.size()];
            CHECK(same(c.getSharedSecret(self), direct(self, c.id)));
            CHECK(same(c.getSharedSecret(self), direct(self, c.id)));
        }
    }
}

TEST(shared_secret_lru, "UNIT-SECRET-002", "The secret unused longest makes room; one in use stays where it is") {
    const mesh::LocalIdentity self = makeIdentity(1);
    SharedSecretCache cache;
    std::vector<mesh::LocalIdentity> peers;
    for (int i = 0; i <= SharedSecretCache::SIZE; i++) peers.push_back(makeIdentity((uint8_t)(10 + i)));
    std::vector<const uint8_t *> at;
    for (int i = 0; i < SharedSecretCache::SIZE; i++) at.push_back(cache.get(self, peers[(size_t)i]));
    CHECK(cache.get(self, peers[0]) == at[0]);
    CHECK(cache.get(self, peers[SharedSecretCache::SIZE]) == at[1]);
    CHECK(cache.get(self, peers[0]) == at[0] && same(at[0], direct(self, peers[0])));
    CHECK(same(at[1], direct(self, peers[SharedSecretCache::SIZE])));
}

TEST(shared_secret_identity, "UNIT-SECRET-003", "A new identity of the node drops the secrets of the old one") {
    const mesh::LocalIdentity a = makeIdentity(1), b = makeIdentity(2);
    ContactInfo c{};
    c.id = makeIdentity(10);
    CHECK(same(c.getSharedSecret(a), direct(a, c.id)));
    CHECK(same(c.getSharedSecret(b), direct(b, c.id)));
    CHECK(direct(a, c.id) != direct(b, c.id));
}

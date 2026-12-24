// helpers/ClientACL.cpp: eviction (upstream d6045b57, 0b1713f8) and the empty-prefix guard (73afcffa).
#include "test.h"
#include <ClientACL.h>
#include <cstring>

namespace {
mesh::LocalIdentity key(uint8_t n) {
    uint8_t seed[SEED_SIZE];
    memset(seed, n, sizeof(seed));
    mesh::LocalIdentity id;
    id.fromSeed(seed);
    return id;
}

// Fills the table: entry i gets `perms` (or what perms_of returns) and last_activity 100 + i.
void fill(ClientACL &acl, uint8_t (*perms_of)(int), bool shared = false) {
    for (int i = 0; i < MAX_CLIENTS; i++) {
        ClientInfo *c = acl.putClient(key(uint8_t(i + 1)), perms_of(i), shared);
        CHECK(c != nullptr);
        c->last_activity = 100 + i;
    }
    CHECK(acl.getNumClients() == MAX_CLIENTS);
}

bool present(ClientACL &acl, uint8_t n) {
    return acl.getClient(key(n).pub_key, PUB_KEY_SIZE) != nullptr;
}
}

TEST(acl_admins_kept, "UNIT-ACL-001", "A full table of admins refuses a new client instead of evicting an admin") {
    ClientACL acl;
    fill(acl, [](int) -> uint8_t { return PERM_ACL_ADMIN; });
    CHECK(acl.putClient(key(200), 0) == nullptr);
    CHECK(acl.putClient(key(200), 0, true) == nullptr);
    for (int i = 0; i < MAX_CLIENTS; i++) CHECK(present(acl, uint8_t(i + 1)));
    mesh::LocalIdentity self = key(250);
    CHECK(!acl.applyPermissions(self, key(200).pub_key, PUB_KEY_SIZE, PERM_ACL_READ_WRITE));
}

TEST(acl_shared_login_eviction, "UNIT-ACL-002", "Unsaved entries go first; a shared-password login never evicts a saved one") {
    ClientACL acl;
    // Saved read-write entries, except entry 5 (a guest, unsaved).
    fill(acl, [](int i) -> uint8_t { return i == 5 ? PERM_ACL_GUEST : PERM_ACL_READ_WRITE; });
    ClientInfo *c = acl.putClient(key(200), 0, true);
    CHECK(c != nullptr && c->shared_login);
    CHECK(!present(acl, 6) && present(acl, 1));   // the guest went, not the least active saved entry
    c->last_activity = 500;
    // Only saved entries and one fresh shared login: a new shared login takes the shared slot.
    CHECK(acl.putClient(key(201), 0, true) != nullptr);
    CHECK(!present(acl, 200));
    // No unsaved entry left after a setperm-style promotion: shared logins are refused,
    // a password (admin) login evicts the least active non-admin.
    acl.getClient(key(201).pub_key, PUB_KEY_SIZE)->permissions = PERM_ACL_READ_WRITE;
    acl.getClient(key(201).pub_key, PUB_KEY_SIZE)->shared_login = false;
    acl.getClient(key(201).pub_key, PUB_KEY_SIZE)->last_activity = 600;
    CHECK(acl.putClient(key(202), 0, true) == nullptr);
    CHECK(acl.putClient(key(202), 0) != nullptr);
    CHECK(!present(acl, 1) && present(acl, 2));
}

TEST(acl_known_client, "UNIT-ACL-003", "A known key returns its entry and keeps its role and shared flag") {
    ClientACL acl;
    ClientInfo *c = acl.putClient(key(1), 0);
    c->permissions = PERM_ACL_ADMIN;
    CHECK(acl.putClient(key(1), 0, true) == c);
    CHECK(c->isAdmin() && !c->shared_login);
}

TEST(acl_empty_prefix, "UNIT-ACL-004", "setperm with an empty key prefix deletes nothing") {
    ClientACL acl;
    acl.putClient(key(1), PERM_ACL_READ_WRITE);
    acl.putClient(key(2), PERM_ACL_READ_WRITE);
    mesh::LocalIdentity self = key(250);
    CHECK(!acl.applyPermissions(self, key(1).pub_key, 0, PERM_ACL_GUEST));
    CHECK(acl.getNumClients() == 2);
    CHECK(acl.applyPermissions(self, key(1).pub_key, 1, PERM_ACL_GUEST));   // a 1-byte prefix still works
    CHECK(acl.getNumClients() == 1 && present(acl, 2));
}

TEST(acl_setperm_clears_shared, "UNIT-ACL-005", "setperm on a shared-password login makes it a saved entry") {
    ClientACL acl;
    ClientInfo *c = acl.putClient(key(1), PERM_ACL_READ_ONLY, true);
    CHECK(c->shared_login);
    mesh::LocalIdentity self = key(250);
    CHECK(acl.applyPermissions(self, key(1).pub_key, PUB_KEY_SIZE, PERM_ACL_READ_WRITE));
    CHECK(!c->shared_login && c->permissions == PERM_ACL_READ_WRITE);
}

TEST(acl_side_follows, "UNIT-ACL-006", "The forwarder side of a client stays with it when another entry is deleted") {
    ClientACL acl;
    acl.putClient(key(1), PERM_ACL_READ_WRITE);
    acl.putClient(key(2), PERM_ACL_READ_WRITE)->side = 1;
    acl.putClient(key(3), PERM_ACL_READ_WRITE);
    mesh::LocalIdentity self = key(250);
    CHECK(acl.applyPermissions(self, key(1).pub_key, PUB_KEY_SIZE, PERM_ACL_GUEST));
    CHECK(acl.getClient(key(2).pub_key, PUB_KEY_SIZE)->side == 1);
    CHECK(acl.getClient(key(3).pub_key, PUB_KEY_SIZE)->side == 0);
    CHECK(acl.putClient(key(4), PERM_ACL_READ_WRITE)->side == 0);     // the slot left behind
}

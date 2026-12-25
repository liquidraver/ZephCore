// The companion's lazy contacts save, one chunk file per loop pass: the real
// functions cut out of CompanionMesh.cpp at configure time.
#include "test.h"
#include <zephyr/logging/log.h>

#include <cstdint>

namespace {

struct Clock { int64_t t = 1000; int64_t getMillis() const { return t; } };
struct BaseChatMesh { int passes = 0; void loop() { passes++; } };
struct CompanionMesh;

struct zephcore_chunks_step { uint32_t idx, pos; };

// As the chunk store: one file per call with step, everything without.
struct Store {
    int files = 0, writes = 0, restarts = 0;
    void saveContacts(CompanionMesh *, zephcore_chunks_step *step = nullptr) {
        if (!step) { writes += files; files = 0; return; }
        if (step->idx == 0) restarts++;
        if (files > 0) { files--; writes++; step->idx++; } else { *step = {}; }
    }
    void saveChannels(CompanionMesh *) {}
};

struct CompanionMesh : BaseChatMesh {
    Clock clock, *_ms = &clock;
    Store store, *_store = &store;
    zephcore_chunks_step _contacts_step = {};
    int64_t _dirty_contacts_expiry = 0, _dirty_channels_expiry = 0;
    static constexpr int64_t LAZY_WRITE_DELAY_MS = 5000, LAZY_WRITE_LIVENESS_MS = 3600000;
    void drainPendingChannelInfos() {}
    void countMissedAcks() {}
    void loop();
    void markContactsDirty(bool substantive = true);
    bool contactsSaveDue() const;
    void flushDirtyContacts();
    void flushDirtyChannels();
};

#include "contacts_save.inc"

}  // namespace

TEST(contacts_save_per_pass, "UNIT-COMP-SAVE-001", "A due contacts save writes one file per loop pass and asks for the next pass") {
    CompanionMesh m;
    m.store.files = 13;
    m.markContactsDirty();
    m.loop();
    CHECK(!m.contactsSaveDue() && m.store.writes == 0);
    m.clock.t += 5000;
    for (int i = 1; i <= 13; i++) {
        CHECK(m.contactsSaveDue());
        m.loop();
        CHECK(m.store.writes == i);
    }
    m.loop();
    CHECK(!m.contactsSaveDue() && m._dirty_contacts_expiry == 0 && m.store.restarts == 1);
}

TEST(contacts_save_change_and_flush, "UNIT-COMP-SAVE-002", "A change during the save delays the rest; a flush before a reboot finishes it") {
    CompanionMesh m;
    m.store.files = 13;
    m.markContactsDirty();
    m.clock.t += 5000;
    m.loop();
    m.markContactsDirty(false);
    CHECK(m._contacts_step.idx == 0);   // its record may be in a file already written
    CHECK(m.contactsSaveDue());   // a liveness change does not
    m.markContactsDirty();
    CHECK(!m.contactsSaveDue());
    m.loop();
    CHECK(m.store.writes == 1);
    m.flushDirtyContacts();
    CHECK(m.store.writes == 13 && m._dirty_contacts_expiry == 0);
}

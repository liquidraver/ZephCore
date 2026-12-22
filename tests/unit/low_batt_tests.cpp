// Low-battery policy of the server roles (helpers/LowBattPolicy.h).
#include "test.h"
#include "LowBattPolicy.h"

namespace {
const LowBattPolicy::Limits LIM = { 3300, 3200, 3600 };

LowBattPolicy::Result feed(LowBattPolicy& p, uint16_t mv, int n, bool auto_on = true, bool manual = false) {
    LowBattPolicy::Result r = { false, false };
    for (int i = 0; i < n; i++) r = p.update(mv, LIM, auto_on, manual);
    return r;
}
}

TEST(lowbatt_eco, "UNIT-LOWB-001", "Three readings in a row below the eco limit enter eco; three at the resume limit leave it") {
    LowBattPolicy p;
    feed(p, 3299, 2);
    CHECK(!p.autoEco());
    feed(p, 3300, 1);      // at the limit is not below it: starts over
    feed(p, 3299, 2);
    CHECK(!p.autoEco());
    CHECK(!feed(p, 3299, 1).hibernate);
    CHECK(p.autoEco());
    feed(p, 3599, 10);
    CHECK(p.autoEco());
    feed(p, 3600, 2);
    CHECK(p.autoEco());
    feed(p, 3600, 1);
    CHECK(!p.autoEco());
}

TEST(lowbatt_sleep, "UNIT-LOWB-002", "Hibernate needs three readings in a row below the sleep limit") {
    LowBattPolicy p;
    CHECK(!feed(p, 3199, 2).hibernate);
    CHECK(!feed(p, 3200, 1).hibernate);
    CHECK(!feed(p, 3199, 2).hibernate);
    CHECK(feed(p, 3199, 1).hibernate);
}

TEST(lowbatt_no_cell, "UNIT-LOWB-003", "No battery reading never triggers, and never ends eco") {
    LowBattPolicy p;
    CHECK(!feed(p, 0, 10).hibernate);
    CHECK(!feed(p, 1999, 10).hibernate);
    CHECK(!p.autoEco());
    feed(p, 3250, 3);
    CHECK(p.autoEco());
    feed(p, 0, 10);
    CHECK(p.autoEco());
    CHECK(!LowBattPolicy::hibernateAtBoot(0, LIM, true));
    CHECK(!LowBattPolicy::hibernateAtBoot(1999, LIM, false));
}

TEST(lowbatt_auto_off, "UNIT-LOWB-004", "Off or on external power: nothing triggers, and automatic eco ends at once") {
    LowBattPolicy p;
    CHECK(!feed(p, 3000, 10, false).hibernate);
    CHECK(!p.autoEco());
    feed(p, 3250, 3);
    CHECK(p.autoEco());
    feed(p, 3250, 1, false);
    CHECK(!p.autoEco());
    CHECK(!feed(p, 3100, 2).hibernate);   // counts start over
    CHECK(feed(p, 3100, 1).hibernate);
}

TEST(lowbatt_manual, "UNIT-LOWB-005", "Manual eco ends when the battery recovers to the resume limit, automatic mode on or off") {
    LowBattPolicy p;
    CHECK(!feed(p, 3500, 3, false, true).clear_manual);
    CHECK(!feed(p, 3600, 2, false, true).clear_manual);
    CHECK(feed(p, 3600, 1, false, true).clear_manual);
    CHECK(!p.autoEco());
    LowBattPolicy q;
    feed(q, 3250, 3, true, true);
    CHECK(q.autoEco());
    CHECK(feed(q, 3650, 3, true, true).clear_manual);
    CHECK(!q.autoEco());
}

TEST(lowbatt_manual_full, "UNIT-LOWB-006", "Manual eco set on a charged battery holds until it has been below the limit and back") {
    LowBattPolicy p;
    CHECK(!feed(p, 4100, 20, false, true).clear_manual);
    feed(p, 3590, 1, false, true);                          // one sagging reading does not count
    CHECK(!feed(p, 4100, 3, false, true).clear_manual);
    feed(p, 3590, 3, false, true);
    CHECK(feed(p, 3600, 3, false, true).clear_manual);
    // Switched off and on again: starts over.
    feed(p, 3500, 3, false, true);
    feed(p, 3700, 1, false, false);
    CHECK(!feed(p, 3700, 5, false, true).clear_manual);
}

TEST(lowbatt_boot, "UNIT-LOWB-007", "Boot: a hibernating node waits for the resume limit, any other only for the sleep limit") {
    CHECK(LowBattPolicy::hibernateAtBoot(3199, LIM, false));
    CHECK(!LowBattPolicy::hibernateAtBoot(3200, LIM, false));
    CHECK(LowBattPolicy::hibernateAtBoot(3599, LIM, true));
    CHECK(!LowBattPolicy::hibernateAtBoot(3600, LIM, true));
}

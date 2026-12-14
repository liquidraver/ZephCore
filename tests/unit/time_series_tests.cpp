// helpers/sensors/TimeSeriesData: the sensor role's reading history (min/max/avg requests).
#include "test.h"
#include "sensors/TimeSeriesData.h"

#include <cmath>

namespace {
struct Clock : mesh::RTCClock {
    uint32_t now = 0;
    uint32_t getCurrentTime() override { return now; }
    void setCurrentTime(uint32_t value) override { now = value; }
};

const uint32_t ALL = 0xFFFFFFFFu;  // start_secs_ago covering the whole ring

MinMaxAvg query(const TimeSeriesData& s, Clock& c, uint32_t start_ago, uint32_t end_ago) {
    MinMaxAvg d;
    s.calcMinMaxAvg(&c, start_ago, end_ago, &d, 1, 116);
    return d;
}

bool same(float a, float b) { return std::fabs(a - b) < 1e-5f; }
}

TEST(ts_empty, "UNIT-TS-001", "A series with no reading reports NaN, not 0") {
    float slots[8]; Clock c; c.now = 5000;
    TimeSeriesData s(slots, 8, 300);
    MinMaxAvg d = query(s, c, ALL, 0);
    CHECK(std::isnan(d._min) && std::isnan(d._max) && std::isnan(d._avg));
    CHECK(d._channel == 1 && d._lpp_type == 116);
}

TEST(ts_first_reading, "UNIT-TS-002", "The first reading is kept at once, even before the clock passes the interval") {
    float slots[8]; Clock c; c.now = 60;
    TimeSeriesData s(slots, 8, 300);
    s.recordData(&c, 4.2f);
    MinMaxAvg d = query(s, c, 3600, 0);
    CHECK(same(d._min, 4.2f) && same(d._max, 4.2f) && same(d._avg, 4.2f));
}

TEST(ts_partial_ring, "UNIT-TS-003", "Min/max/avg over a part-filled ring count only the readings (no zeros)") {
    float slots[288]; Clock c; c.now = 1000;
    TimeSeriesData s(slots, 288, 300);
    s.recordData(&c, 4.0f);
    c.now += 300; s.recordData(&c, 4.2f);
    c.now += 300; s.recordData(&c, 4.1f);
    MinMaxAvg d = query(s, c, 3600, 0);
    CHECK(same(d._min, 4.0f) && same(d._max, 4.2f) && same(d._avg, 4.1f));
}

TEST(ts_one_per_interval, "UNIT-TS-004", "A second reading inside the same interval is not recorded") {
    float slots[8]; Clock c; c.now = 1000;
    TimeSeriesData s(slots, 8, 300);
    s.recordData(&c, 1.0f);
    c.now += 100; s.recordData(&c, 9.0f);
    c.now += 199; s.recordData(&c, 9.0f);
    MinMaxAvg d = query(s, c, ALL, 0);
    CHECK(same(d._max, 1.0f) && same(d._avg, 1.0f));
}

TEST(ts_gap, "UNIT-TS-005", "Intervals without a reading stay empty, so older readings keep their age") {
    float slots[8]; Clock c; c.now = 1000;
    TimeSeriesData s(slots, 8, 300);
    s.recordData(&c, 1.0f);                  // age 1200 at the end
    c.now = 1300; s.recordData(&c, 2.0f);    // age 900
    c.now = 2200; s.recordData(&c, 3.0f);    // age 0; 1600 and 1900 had no reading
    MinMaxAvg d = query(s, c, 1000, 800);    // only the reading 900 s ago
    CHECK(same(d._min, 2.0f) && same(d._max, 2.0f));
    d = query(s, c, 800, 200);               // the two empty intervals
    CHECK(std::isnan(d._avg));
    d = query(s, c, ALL, 0);
    CHECK(same(d._min, 1.0f) && same(d._max, 3.0f) && same(d._avg, 2.0f));
}

TEST(ts_grid, "UNIT-TS-006", "Readings sit on the interval grid from the first one, so late reads do not drift it") {
    float slots[8]; Clock c; c.now = 1000;
    TimeSeriesData s(slots, 8, 300);
    s.recordData(&c, 1.0f);
    c.now = 1350; s.recordData(&c, 2.0f);    // slot 1300
    c.now = 1610; s.recordData(&c, 3.0f);    // slot 1600: 1610 is 310 s after 1300, but on the grid
    c.now = 1600;
    MinMaxAvg d = query(s, c, 1, 0);
    CHECK(same(d._avg, 3.0f));
    d = query(s, c, 301, 299);
    CHECK(same(d._avg, 2.0f));
    d = query(s, c, 601, 599);
    CHECK(same(d._avg, 1.0f));
}

TEST(ts_clock_jump, "UNIT-TS-007", "A forward clock jump longer than the ring empties it before the new reading") {
    float slots[4]; Clock c; c.now = 100;
    TimeSeriesData s(slots, 4, 300);
    s.recordData(&c, 1.0f);
    c.now = 400; s.recordData(&c, 2.0f);
    c.now = 1797258000u; s.recordData(&c, 7.0f);   // first time sync: boot clock to real time
    MinMaxAvg d = query(s, c, ALL, 0);
    CHECK(same(d._min, 7.0f) && same(d._max, 7.0f) && same(d._avg, 7.0f));
}

TEST(ts_wrap, "UNIT-TS-008", "A full ring keeps the newest readings") {
    float slots[4]; Clock c; c.now = 1000;
    TimeSeriesData s(slots, 4, 300);
    for (int i = 1; i <= 6; i++) {
        s.recordData(&c, (float)i);
        c.now += 300;
    }
    c.now -= 300;
    MinMaxAvg d = query(s, c, ALL, 0);
    CHECK(same(d._min, 3.0f) && same(d._max, 6.0f) && same(d._avg, 4.5f));
}

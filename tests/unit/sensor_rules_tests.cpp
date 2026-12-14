// helpers/sensors/SensorRules: the sensor role's alert rules, series and read interval.
#include "test.h"
#include "sensors/SensorRules.h"

#include <cstring>
#include <string>

namespace {
std::string cmd(SensorRules& r, const char* line, bool* changed = nullptr) {
    char reply[161];
    bool ch = false;
    reply[0] = 0;
    CHECK(r.handleCommand(line, reply, sizeof(reply), &ch));
    if (changed) *changed = ch;
    return reply;
}
}

TEST(sr_defaults, "UNIT-SR-001", "Defaults are upstream's demo: battery critical and low, the battery every 5 min for 24 h, 60 s reads") {
    SensorRules r;
    CHECK(r.num_rules == 2 && r.num_series == 1 && r.read_interval_secs == 60);
    CHECK(r.rules[0].high_pri && r.rules[0].threshold == 3.4f && r.rules[0].clear == 3.5f);
    CHECK(!r.rules[1].high_pri && r.rules[1].threshold == 3.6f && r.rules[1].clear == 3.7f);
    CHECK(r.series[0].channel == 1 && r.series[0].lpp_type == 116 && r.series[0].slots == 288 && r.series[0].interval_secs == 300);
}

TEST(sr_hysteresis_below, "UNIT-SR-002", "A below rule fires under the threshold and clears only at or above the clear value") {
    SensorRules r;                                   // rule 1: low battery, < 3.6, clears at 3.7
    CHECK(!r.update(1, true, 3.65f));
    CHECK(r.update(1, true, 3.59f));
    CHECK(r.update(1, true, 3.61f));                 // above the threshold, under clear: stays
    CHECK(r.update(1, true, 3.69f));
    CHECK(!r.update(1, true, 3.70f));
    CHECK(!r.update(1, true, 3.62f));                // inactive, above threshold: stays off
}

TEST(sr_hysteresis_above, "UNIT-SR-003", "An above rule fires over the threshold and clears only at or below the clear value") {
    SensorRules r;
    CHECK(cmd(r, "alert add 2 analog above 0.30 0.20 hi Dose rate high") == "OK");
    int i = r.num_rules - 1;
    CHECK(!r.update(i, true, 0.30f));
    CHECK(r.update(i, true, 0.31f));
    CHECK(r.update(i, true, 0.25f));
    CHECK(!r.update(i, true, 0.20f));
}

TEST(sr_missing_value, "UNIT-SR-004", "A value missing from a read leaves the rule's state as it was") {
    SensorRules r;
    CHECK(r.update(1, true, 3.0f));
    CHECK(r.update(1, false, 0.0f));
    CHECK(!r.update(0, false, 0.0f));
}

TEST(sr_alert_cli, "UNIT-SR-005", "alert add/list/del, with the clear value checked against the direction") {
    SensorRules r;
    bool changed;
    CHECK(cmd(r, "alert add 1 temp above 40 35 lo Too warm in the box", &changed) == "OK" && changed);
    CHECK(r.num_rules == 3 && r.rules[2].lpp_type == 103 && r.rules[2].above && !r.rules[2].high_pri);
    CHECK(std::strcmp(r.rules[2].text, "Too warm in the box") == 0);
    CHECK(cmd(r, "alert add 1 temp above 40 45 lo x", &changed).rfind("Err - clear must be at or below", 0) == 0 && !changed);
    CHECK(cmd(r, "alert add 1 volt below 3.3 3.2 hi x").rfind("Err - clear must be at or above", 0) == 0);
    CHECK(cmd(r, "alert add 1 nosuchtype below 1 2 hi x").rfind("Err - bad channel or type", 0) == 0);
    CHECK(cmd(r, "alert add 0 volt below 1 2 hi x").rfind("Err - bad channel or type", 0) == 0);
    CHECK(cmd(r, "alert add 1 volt sideways 1 2 hi x").rfind("Err - alert add", 0) == 0);
    CHECK(cmd(r, "alert list") == "1 ch1 volt<3.4 clr3.5 hi Battery is critical!\n2 ch1 volt<3.6 clr3.7 lo Battery is low\n3 ch1 temp>40 clr35 lo Too warm in the box");
    CHECK(cmd(r, "alert del 1", &changed) == "OK" && changed && r.num_rules == 2);
    CHECK(std::strcmp(r.rules[0].text, "Battery is low") == 0);
    CHECK(cmd(r, "alert del 3").rfind("Err - alert del <1-2>", 0) == 0);
}

TEST(sr_alert_limits, "UNIT-SR-006", "Alert text and count are bounded") {
    SensorRules r;
    CHECK(cmd(r, "alert add 1 volt below 1 2 hi 12345678901234567890123456789012345678901").rfind("Err - text max 40", 0) == 0);
    while (r.num_rules < SENSOR_MAX_RULES) CHECK(cmd(r, "alert add 1 volt below 1 2 hi t") == "OK");
    CHECK(cmd(r, "alert add 1 volt below 1 2 hi t").rfind("Err - max", 0) == 0);
}

TEST(sr_active_marker, "UNIT-SR-007", "alert list marks the active rules, and a change of the rules clears their states") {
    SensorRules r;
    r.update(1, true, 3.5f);
    CHECK(cmd(r, "alert").find("Battery is low *") != std::string::npos);
    CHECK(cmd(r, "alert add 1 temp above 40 35 lo warm") == "OK");
    CHECK(!r.isActive(1));
}

TEST(sr_series_cli, "UNIT-SR-008", "series add/list/del, within the slot pool") {
    SensorRules r;
    CHECK(cmd(r, "series add 2 generic 60 120") == "OK");
    CHECK(cmd(r, "series") == "1 ch1 volt 300s x288\n2 ch2 generic 60s x120");
    std::string err = cmd(r, "series add 1 temp 300 1000");
    CHECK(err == "Err - " + std::to_string(SENSOR_SERIES_SLOTS - 408) + " slots free");
    CHECK(cmd(r, "series add 1 temp 5 10").rfind("Err - series add", 0) == 0);   // interval under 10 s
    CHECK(cmd(r, "series add 1 gps 300 10").rfind("Err - bad channel or type", 0) == 0);
    CHECK(cmd(r, "series del 1") == "OK" && r.num_series == 1 && r.series[0].lpp_type == 100);
}

TEST(sr_interval_cli, "UNIT-SR-009", "get/set sensor.interval, 10 s to 1 day") {
    SensorRules r;
    bool changed;
    CHECK(cmd(r, "get sensor.interval") == "> 60");
    CHECK(cmd(r, "set sensor.interval 300", &changed) == "OK - sensor.interval=300 s" && changed);
    CHECK(r.read_interval_secs == 300);
    CHECK(cmd(r, "set sensor.interval 5", &changed).rfind("Err", 0) == 0 && !changed);
    CHECK(cmd(r, "set sensor.interval 86401").rfind("Err", 0) == 0);
    CHECK(r.read_interval_secs == 300);
}

TEST(sr_not_ours, "UNIT-SR-010", "Other commands fall through to the shared CLI") {
    SensorRules r;
    char reply[64];
    bool changed;
    CHECK(!r.handleCommand("get radio", reply, sizeof(reply), &changed));
    CHECK(!r.handleCommand("alerts", reply, sizeof(reply), &changed));
    CHECK(!r.handleCommand("set sensor.intervalx 5", reply, sizeof(reply), &changed));
}

TEST(sr_save_load, "UNIT-SR-011", "save/load round-trips the configuration; damaged blobs are refused and change nothing") {
    SensorRules a;
    CHECK(cmd(a, "alert add 2 analog above 0.3 0.2 hi Dose rate high") == "OK");
    CHECK(cmd(a, "series add 2 analog 60 60") == "OK");
    CHECK(cmd(a, "set sensor.interval 120") == "OK - sensor.interval=120 s");
    uint8_t blob[SENSOR_RULES_BLOB_MAX];
    size_t len = a.save(blob, sizeof(blob));
    CHECK(len > 0);
    SensorRules b;
    CHECK(cmd(b, "alert del 1") == "OK");
    CHECK(b.load(blob, len));
    CHECK(b.num_rules == 3 && b.num_series == 2 && b.read_interval_secs == 120);
    CHECK(std::strcmp(b.rules[2].text, "Dose rate high") == 0 && b.rules[2].above && b.rules[2].high_pri);
    CHECK(b.rules[2].threshold == 0.3f && b.rules[2].clear == 0.2f);
    CHECK(b.series[1].lpp_type == 2 && b.series[1].slots == 60 && b.series[1].interval_secs == 60);

    SensorRules c;
    CHECK(!c.load(blob, len - 1));                  // truncated
    uint8_t bad[SENSOR_RULES_BLOB_MAX];
    std::memcpy(bad, blob, len);
    bad[0] = 2;                                      // unknown version
    CHECK(!c.load(bad, len));
    std::memcpy(bad, blob, len);
    bad[5] = SENSOR_MAX_RULES + 1;                   // rule count over the table
    CHECK(!c.load(bad, len));
    CHECK(c.num_rules == 2 && c.num_series == 1);    // defaults untouched
}

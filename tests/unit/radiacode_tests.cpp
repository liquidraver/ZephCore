// adapters/sensors/radiacode_proto.c: request framing, response reassembly and the DATA_BUF
// records, against notifications captured from an RC-110 (firmware 4.15).
#include "test.h"
#include "radiacode_proto.h"
#include "radiacode_capture.h"

#include <cmath>
#include <cstring>
#include <string>

namespace {
bool near(float a, double b, double tol) { return std::fabs(a - b) <= tol; }

template <size_t N>
rc_rsp_result feed_all(rc_rsp &r, const uint8_t *req, const rc_capture_chunk (&chunks)[N]) {
    rc_rsp_begin(&r, req);
    rc_rsp_result res = RC_RSP_MORE;
    for (size_t i = 0; i < N; i++) {
        res = rc_rsp_feed(&r, chunks[i].data, chunks[i].len);
        if (res != RC_RSP_MORE && i + 1 != N) return RC_RSP_ERROR;   // done early
    }
    return res;
}

std::string dose(float usvh) {
    char b[24];
    rc_format_dose_rate(b, sizeof(b), usvh);
    return b;
}
}

TEST(radiacode_requests, "UNIT-RADIACODE-001", "Requests match the bytes the device answered in the capture") {
    uint8_t req[RC_REQ_MAX];
    CHECK(rc_req_build(req, RC_CMD_SET_EXCHANGE, 0, true, RC_EXCHANGE_ARG) == sizeof(rc_cap_exchange_req));
    CHECK(memcmp(req, rc_cap_exchange_req, sizeof(rc_cap_exchange_req)) == 0);
    CHECK(rc_req_build(req, RC_CMD_RD_VIRT_SFR, 1, true, RC_VSFR_TEMP_DEGC) == sizeof(rc_cap_temp_req));
    CHECK(memcmp(req, rc_cap_temp_req, sizeof(rc_cap_temp_req)) == 0);
    CHECK(rc_req_build(req, RC_CMD_RD_VIRT_STRING, 2, true, RC_VS_DATA_BUF) == sizeof(rc_cap_databuf0_req));
    CHECK(memcmp(req, rc_cap_databuf0_req, sizeof(rc_cap_databuf0_req)) == 0);
    CHECK(rc_req_build(req, RC_CMD_SET_EXCHANGE, 33, false, 0) == 8);
    CHECK(req[7] == (0x80 | 1));    // the sequence number wraps at 32
}

TEST(radiacode_register, "UNIT-RADIACODE-002", "A register read gives its retcode and value") {
    rc_rsp r;
    CHECK(feed_all(r, rc_cap_exchange_req, rc_cap_exchange) == RC_RSP_DONE);
    CHECK(feed_all(r, rc_cap_temp_req, rc_cap_temp) == RC_RSP_DONE);
    CHECK(rc_rsp_retcode(&r) == 1);
    uint32_t v = rc_rsp_value(&r);
    float t;
    memcpy(&t, &v, sizeof(t));
    CHECK(near(t, 23.926, 0.001));
}

TEST(radiacode_databuf, "UNIT-RADIACODE-003", "DATA_BUF: every record parsed, the real-time reading in uSv/h") {
    rc_rsp r;
    CHECK(feed_all(r, rc_cap_databuf0_req, rc_cap_databuf0) == RC_RSP_DONE);
    CHECK(rc_rsp_retcode(&r) == 1);
    CHECK(!r.rec.desync);
    CHECK(r.rec.st == RC_REC_HDR && r.rec.have == 0);   // ended on a record boundary
    CHECK(r.rec.count == 9);
    CHECK(r.rec.has_rt);
    CHECK(near(r.rec.rt.cps, 12.9677, 0.0001));
    CHECK(near(r.rec.rt.dose_usvh, 0.074108, 0.000001));
    CHECK(near(r.rec.rt.cps_err_pct, 4.9, 0.001));
    CHECK(near(r.rec.rt.dose_err_pct, 15.0, 0.001));
    CHECK(r.rec.rt.flags == 0x4040);
}

TEST(radiacode_databuf_history, "UNIT-RADIACODE-004", "Replayed history: the live RareData is taken, not the older ones; record (0,4) is 6 bytes") {
    rc_rsp r;
    CHECK(feed_all(r, rc_cap_databuf1_req, rc_cap_databuf1) == RC_RSP_DONE);
    CHECK(!r.rec.desync);
    CHECK(r.rec.st == RC_REC_HDR && r.rec.have == 0);
    CHECK(r.rec.count == 15);
    CHECK(near(r.rec.rt.dose_usvh, 0.077221, 0.000001));
    CHECK(r.rec.has_rare);
    CHECK(r.rec.rare.duration_s == 8473212u);
    CHECK(near(r.rec.rare.dose_usv, 226.52, 0.01));
    CHECK(near(r.rec.rare.temp_c, 23.92, 0.001));
    CHECK(near(r.rec.rare.charge_pct, 91.82, 0.001));
}

TEST(radiacode_split, "UNIT-RADIACODE-005", "The same response fed a byte at a time parses the same") {
    rc_rsp r;
    rc_rsp_begin(&r, rc_cap_databuf1_req);
    rc_rsp_result res = RC_RSP_MORE;
    for (const auto &c : rc_cap_databuf1) {
        // the length word must arrive whole: the first notification is fed as is
        if (!r.started) { res = rc_rsp_feed(&r, c.data, c.len); continue; }
        for (size_t i = 0; i < c.len; i++) res = rc_rsp_feed(&r, &c.data[i], 1);
    }
    CHECK(res == RC_RSP_DONE);
    CHECK(r.rec.count == 15);
    CHECK(r.rec.rare.duration_s == 8473212u);
}

TEST(radiacode_errors, "UNIT-RADIACODE-006", "Wrong echo, overrun and unknown records are reported, not parsed") {
    rc_rsp r;
    uint8_t other[RC_REQ_MAX];
    rc_req_build(other, RC_CMD_RD_VIRT_STRING, 5, true, RC_VS_DATA_BUF);    // another sequence number
    rc_rsp_begin(&r, other);
    CHECK(rc_rsp_feed(&r, rc_cap_databuf0[0].data, rc_cap_databuf0[0].len) == RC_RSP_ERROR);

    CHECK(feed_all(r, rc_cap_temp_req, rc_cap_temp) == RC_RSP_DONE);
    CHECK(rc_rsp_feed(&r, rc_cap_temp[0].data, 1) == RC_RSP_ERROR);       // a byte past the end

    // RD_VIRT_STRING with one record of an unknown group, then a RealTime: the stream stops.
    const uint8_t req[] = {0x08, 0, 0, 0, 0x26, 0x08, 0, 0x80, 0x00, 0x01, 0, 0};
    const uint8_t rsp[] = {0x1b, 0, 0, 0, 0x26, 0x08, 0, 0x80, 1, 0, 0, 0, 0x0f, 0, 0, 0,
                           0x10, 0, 0x7f, 0, 0, 0, 0,
                           0x11, 0, 0, 0, 0, 0, 0, 1};
    rc_rsp_begin(&r, req);
    CHECK(rc_rsp_feed(&r, rsp, sizeof(rsp)) == RC_RSP_DONE);
    CHECK(r.rec.desync);
    CHECK(!r.rec.has_rt);
}

TEST(radiacode_format, "UNIT-RADIACODE-007", "Dose rate shows uSv/h in 0.01 steps, with the micro sign in UTF-8") {
    CHECK(dose(0.0741f) == "0.07 \xC2\xB5Sv/h");
    CHECK(dose(0.0f) == "0.00 \xC2\xB5Sv/h");
    CHECK(dose(0.0851f) == "0.09 \xC2\xB5Sv/h");
    CHECK(dose(12.345f) == "12.35 \xC2\xB5Sv/h");
}

TEST(radiacode_history_only, "UNIT-RADIACODE-008", "RareData days older than the real-time record is history, not taken") {
    rc_rsp r;
    CHECK(feed_all(r, rc_cap_databuf2_req, rc_cap_databuf2) == RC_RSP_DONE);
    CHECK(!r.rec.desync);
    CHECK(r.rec.count == 11);
    CHECK(near(r.rec.rt.dose_usvh, 0.075070, 0.000001));
    CHECK(!r.rec.has_rare);     // two RareData, both ~2.8 days before the real-time record
}

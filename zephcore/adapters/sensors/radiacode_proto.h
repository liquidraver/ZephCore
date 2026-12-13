/*
 * SPDX-License-Identifier: MIT
 *
 * Radiacode BLE protocol: request framing, response reassembly and the
 * DATA_BUF record stream, without Zephyr. Measured on an RC-110 with firmware
 * 4.15; the layout and the units are in LLD 10 (Radiacode).
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RC_CMD_SET_EXCHANGE   0x0007
#define RC_CMD_RD_VIRT_SFR    0x0824
#define RC_CMD_RD_VIRT_STRING 0x0826

#define RC_EXCHANGE_ARG       0xFF12FF01u   /* bytes 01 ff 12 ff */
#define RC_VS_DATA_BUF        0x0100u
#define RC_VSFR_TEMP_DEGC     0x8024u

#define RC_REQ_MAX            12

/* `set rad duty`: 0 (on request only) or MIN..MAX seconds. MIN is also the
 * least time between two reads, however they are asked for. */
#define RC_DUTY_MIN_S         30u
#define RC_DUTY_MAX_S         604800u   /* one week */
#define RC_DUTY_DEFAULT_S     3600u

static inline uint32_t rc_clamp_duty(uint32_t s)
{
	if (s == 0) {
		return 0;
	}
	return s < RC_DUTY_MIN_S ? RC_DUTY_MIN_S : (s > RC_DUTY_MAX_S ? RC_DUTY_MAX_S : s);
}

/* A request: <len32><cmd16><0><0x80|seq>[arg32]. Returns its length. */
size_t rc_req_build(uint8_t out[RC_REQ_MAX], uint16_t cmd, uint8_t seq, bool has_arg, uint32_t arg);

struct rc_realtime {
	float cps;
	float cps_err_pct;
	float dose_usvh;
	float dose_err_pct;
	uint16_t flags;
};

struct rc_rare {
	uint32_t duration_s;    /* of the accumulated dose */
	float dose_usv;         /* accumulated since the device's dose reset */
	float temp_c;
	float charge_pct;
	uint16_t flags;
};

enum rc_rec_state { RC_REC_HDR, RC_REC_BODY, RC_REC_BLOCK, RC_REC_SKIP, RC_REC_STOP };

/* DATA_BUF records, fed byte by byte: a record may span notifications. */
struct rc_records {
	enum rc_rec_state st;
	uint8_t buf[16];
	uint8_t have;
	uint8_t need;
	uint8_t eid, gid;
	int32_t ts;             /* the record's time, 10 ms units */
	int32_t rt_ts;          /* the real-time record's */
	int16_t next_seq;       /* -1 before the first record */
	uint32_t skip;
	uint16_t count;
	bool desync;            /* unknown record or sequence jump: rest ignored */
	bool has_rt;
	struct rc_realtime rt;  /* the last one */
	bool has_rare;
	struct rc_rare rare;    /* live, not replayed history: see RC_RARE_LIVE_WINDOW */
};

/* A RareData record is live when it is this close to the buffer's real-time
 * record (10 ms units, 10 min); replayed history is days older. */
#define RC_RARE_LIVE_WINDOW   60000

/* One response, reassembled from notifications. */
struct rc_rsp {
	uint8_t expect[4];      /* the request's header, echoed first */
	uint16_t cmd;
	bool started;
	uint32_t total;         /* payload bytes after the length word */
	uint32_t pos;
	uint8_t fixed[8];       /* payload bytes 4..11 */
	uint32_t flen;          /* RD_VIRT_STRING: data length */
	struct rc_records rec;
};

enum rc_rsp_result { RC_RSP_MORE = 0, RC_RSP_DONE = 1, RC_RSP_ERROR = -1 };

void rc_rsp_begin(struct rc_rsp *r, const uint8_t *req);
enum rc_rsp_result rc_rsp_feed(struct rc_rsp *r, const uint8_t *data, size_t len);

/* After DONE: the retcode of an RD_VIRT_SFR / RD_VIRT_STRING (1 = ok) and,
 * for RD_VIRT_SFR, its 32-bit value. */
uint32_t rc_rsp_retcode(const struct rc_rsp *r);
uint32_t rc_rsp_value(const struct rc_rsp *r);

/* Dose rate for display: uSv/h in 0.01 steps, as telemetry sends it, with the
 * micro sign in UTF-8. */
int rc_format_dose_rate(char *buf, size_t cap, float usvh);

#ifdef __cplusplus
}
#endif

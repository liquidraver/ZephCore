/*
 * SPDX-License-Identifier: MIT
 * Radiacode BLE protocol. See radiacode_proto.h.
 */

#include "radiacode_proto.h"

#include <stdio.h>
#include <string.h>

static uint16_t le16(const uint8_t *p)
{
	return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static float lef(const uint8_t *p)
{
	uint32_t u = le32(p);
	float f;

	memcpy(&f, &u, sizeof(f));
	return f;
}

static void put32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}

size_t rc_req_build(uint8_t out[RC_REQ_MAX], uint16_t cmd, uint8_t seq, bool has_arg, uint32_t arg)
{
	size_t body = has_arg ? 8 : 4;

	put32(out, (uint32_t)body);
	out[4] = (uint8_t)cmd;
	out[5] = (uint8_t)(cmd >> 8);
	out[6] = 0;
	out[7] = (uint8_t)(0x80 | (seq & 0x1F));
	if (has_arg) {
		put32(&out[8], arg);
	}
	return 4 + body;
}

/* Body length of a fixed-size record (event id 0), 0 if unknown. */
static uint8_t rec_body_len(uint8_t eid, uint8_t gid)
{
	static const uint8_t len0[] = {
		16,  /* 0 RealTimeData: cps f, dose f, cps_err u16, dose_err u16, flags u16, rt_flags u16 */
		8,   /* 1 RawData */
		16,  /* 2 DoseRateDB */
		14,  /* 3 RareData: duration u32, dose f, temp u16, charge u16, flags u16 */
		6,   /* 4 UserData (16 in the cdump library; 6 measured on 4.15) */
		16,  /* 5 ScheduleData */
		6,   /* 6 AccelData */
		4,   /* 7 Event */
		6,   /* 8 RawCountRate */
		6,   /* 9 RawDoseRate */
	};

	return (eid == 0 && gid < sizeof(len0)) ? len0[gid] : 0;
}

/* Sample size of an event-id-1 block, 0 if unknown. */
static uint8_t block_sample_len(uint8_t eid, uint8_t gid)
{
	if (eid != 1) {
		return 0;
	}
	switch (gid) {
	case 1: return 8;
	case 2: return 16;
	case 3: return 14;
	default: return 0;
	}
}

static void rec_decode(struct rc_records *p)
{
	const uint8_t *b = p->buf;

	if (p->eid != 0) {
		return;
	}
	if (p->gid == 0) {
		p->rt.cps = lef(&b[0]);
		p->rt.dose_usvh = lef(&b[4]) * 1e4f;
		p->rt.cps_err_pct = le16(&b[8]) / 10.0f;
		p->rt.dose_err_pct = le16(&b[10]) / 10.0f;
		p->rt.flags = le16(&b[12]);
		p->rt_ts = p->ts;
		p->has_rt = true;
	} else if (p->gid == 3) {
		/* The buffer replays stored history: only a record near the
		 * real-time one (which comes first) is live; of those, the one
		 * with the longest accumulation. */
		uint32_t duration = le32(&b[0]);
		int64_t age = (int64_t)p->rt_ts - p->ts;

		if (!p->has_rt || age > RC_RARE_LIVE_WINDOW || age < -RC_RARE_LIVE_WINDOW) {
			return;
		}
		if (p->has_rare && duration <= p->rare.duration_s) {
			return;
		}
		p->rare.duration_s = duration;
		p->rare.dose_usv = lef(&b[4]) * 1e4f;
		p->rare.temp_c = ((int)le16(&b[8]) - 2000) / 100.0f;
		p->rare.charge_pct = le16(&b[10]) / 100.0f;
		p->rare.flags = le16(&b[12]);
		p->has_rare = true;
	}
}

static void rec_byte(struct rc_records *p, uint8_t c)
{
	switch (p->st) {
	case RC_REC_HDR:
		p->buf[p->have++] = c;
		if (p->have < 7) {
			return;
		}
		if (p->next_seq >= 0 && p->buf[0] != p->next_seq) {
			p->desync = true;
			p->st = RC_REC_STOP;
			return;
		}
		p->next_seq = (int16_t)((p->buf[0] + 1) & 0xFF);
		p->eid = p->buf[1];
		p->gid = p->buf[2];
		p->ts = (int32_t)le32(&p->buf[3]);
		p->have = 0;
		p->count++;
		if (rec_body_len(p->eid, p->gid)) {
			p->need = rec_body_len(p->eid, p->gid);
			p->st = RC_REC_BODY;
		} else if (block_sample_len(p->eid, p->gid)) {
			p->need = 6;    /* samples u16, sample time u32 */
			p->st = RC_REC_BLOCK;
		} else {
			p->desync = true;
			p->st = RC_REC_STOP;
		}
		return;
	case RC_REC_BODY:
	case RC_REC_BLOCK:
		p->buf[p->have++] = c;
		if (p->have < p->need) {
			return;
		}
		p->have = 0;
		if (p->st == RC_REC_BODY) {
			rec_decode(p);
			p->st = RC_REC_HDR;
		} else {
			p->skip = (uint32_t)le16(&p->buf[0]) * block_sample_len(p->eid, p->gid);
			p->st = p->skip ? RC_REC_SKIP : RC_REC_HDR;
		}
		return;
	case RC_REC_SKIP:
		if (--p->skip == 0) {
			p->st = RC_REC_HDR;
		}
		return;
	case RC_REC_STOP:
		return;
	}
}

void rc_rsp_begin(struct rc_rsp *r, const uint8_t *req)
{
	memset(r, 0, sizeof(*r));
	memcpy(r->expect, &req[4], 4);
	r->cmd = le16(&req[4]);
	r->rec.next_seq = -1;
}

enum rc_rsp_result rc_rsp_feed(struct rc_rsp *r, const uint8_t *data, size_t len)
{
	if (!r->started) {
		if (len < 4) {
			return RC_RSP_ERROR;
		}
		uint32_t total = le32(data);

		if (total < 4 || total > 0x10000) {
			return RC_RSP_ERROR;
		}
		r->total = total;
		r->started = true;
		data += 4;
		len -= 4;
	}
	for (size_t i = 0; i < len; i++) {
		uint8_t c = data[i];
		uint32_t at = r->pos++;

		if (at >= r->total) {
			return RC_RSP_ERROR;
		}
		if (at < 4) {
			if (c != r->expect[at]) {
				return RC_RSP_ERROR;
			}
		} else if (at < 12) {
			r->fixed[at - 4] = c;
			if (at == 11 && r->cmd == RC_CMD_RD_VIRT_STRING) {
				r->flen = le32(&r->fixed[4]);
			}
		} else if (r->cmd == RC_CMD_RD_VIRT_STRING && at - 12 < r->flen) {
			rec_byte(&r->rec, c);
		}
	}
	return r->pos == r->total ? RC_RSP_DONE : RC_RSP_MORE;
}

uint32_t rc_rsp_retcode(const struct rc_rsp *r)
{
	return r->pos >= 8 ? le32(&r->fixed[0]) : 0;
}

uint32_t rc_rsp_value(const struct rc_rsp *r)
{
	return r->pos >= 12 ? le32(&r->fixed[4]) : 0;
}

int rc_format_dose_rate(char *buf, size_t cap, float usvh)
{
	return snprintf(buf, cap, "%.2f \xC2\xB5Sv/h", (double)usvh);   /* U+00B5 MICRO SIGN, UTF-8 */
}

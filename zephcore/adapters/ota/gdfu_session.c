/*
 * SPDX-License-Identifier: MIT
 * GDFU v1 target: frame codec and update session. See gdfu_session.h.
 */

#include "gdfu_session.h"

#include <errno.h>
#include <string.h>

#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/util.h>

#define GDFU_VERSION    1

/* Nordic dfu_start_packet_t: [mode][3 pad][sd size][bl size][app size], LE */
#define START_LEN       16
#define START_MODE_APP  0x04

/* Nordic init packet: device type, revision, app version, SoftDevice count */
#define INIT_HEAD_LEN   10
#define INIT_DEVICE_TYPE 0x0052

#define MCUBOOT_MAGIC   0x96f3b83dU

#define STORE_CHUNK     4096

static const uint8_t gdfu_magic[4] = {'G', 'D', 'F', 'U'};

size_t gdfu_frame_encode(const struct gdfu_frame *frame, uint8_t *out)
{
	size_t len = GDFU_HEADER_SIZE + frame->length;

	if (frame->length > GDFU_MAX_PAYLOAD) {
		return 0;
	}

	memcpy(out, gdfu_magic, sizeof(gdfu_magic));
	out[4] = GDFU_VERSION;
	out[5] = frame->type;
	out[6] = frame->profile;
	out[7] = frame->flags;
	sys_put_be32(frame->target_id, &out[8]);
	sys_put_be64(frame->session_id, &out[12]);
	sys_put_be32(frame->sequence, &out[20]);
	sys_put_be32(frame->offset, &out[24]);
	sys_put_be16(frame->length, &out[28]);
	if (frame->length > 0) {
		memcpy(&out[GDFU_HEADER_SIZE], frame->payload, frame->length);
	}
	sys_put_be32(crc32_ieee(out, len), &out[len]);

	return len + GDFU_CRC_SIZE;
}

bool gdfu_frame_decode(const uint8_t *buf, size_t len, struct gdfu_frame *frame)
{
	if (len < GDFU_HEADER_SIZE + GDFU_CRC_SIZE ||
	    memcmp(buf, gdfu_magic, sizeof(gdfu_magic)) != 0 ||
	    buf[4] != GDFU_VERSION || (buf[7] & ~GDFU_FLAG_MORE) != 0) {
		return false;
	}

	frame->length = sys_get_be16(&buf[28]);
	if (frame->length > GDFU_MAX_PAYLOAD ||
	    len != (size_t)GDFU_HEADER_SIZE + frame->length + GDFU_CRC_SIZE ||
	    sys_get_be32(&buf[len - GDFU_CRC_SIZE]) != crc32_ieee(buf, len - GDFU_CRC_SIZE)) {
		return false;
	}

	frame->type = buf[5];
	frame->profile = buf[6];
	frame->flags = buf[7];
	frame->target_id = sys_get_be32(&buf[8]);
	frame->session_id = sys_get_be64(&buf[12]);
	frame->sequence = sys_get_be32(&buf[20]);
	frame->offset = sys_get_be32(&buf[24]);
	frame->payload = &buf[GDFU_HEADER_SIZE];

	return true;
}

/* Back to advertising, at the default power. */
static void recover(struct gdfu_session *s)
{
	(void)s->ops->set_tx_power(GDFU_DEFAULT_TX_POWER_DBM);
	s->state = GDFU_ADVERTISING;
	s->session_id = 0;
	s->app_size = 0;
	s->init_len = 0;
	s->confirmed = 0;
	s->fast = false;
}

void gdfu_session_init(struct gdfu_session *s, const struct gdfu_session_ops *ops,
		       struct gdfu_inflate *inflate, uint32_t target_id, uint16_t fwid,
		       uint8_t profile, uint32_t store_addr)
{
	memset(s, 0, sizeof(*s));
	s->ops = ops;
	s->inflate = inflate;
	s->target_id = target_id;
	s->fwid = fwid;
	s->profile = profile;
	s->store_addr = store_addr;
	s->state = GDFU_ADVERTISING;
	s->last_ms = ops->uptime_ms();
}

enum gdfu_state gdfu_session_poll(struct gdfu_session *s)
{
	int64_t idle = s->ops->uptime_ms() - s->last_ms;

	if (s->state == GDFU_RECEIVING && idle >= GDFU_SESSION_TIMEOUT_MS) {
		recover(s);
	} else if ((s->state == GDFU_ADVERTISING && idle >= GDFU_IDLE_TIMEOUT_MS) ||
		   (s->state == GDFU_FINISHED && idle >= GDFU_FINISH_ACK_WINDOW_MS)) {
		s->state = GDFU_EXIT;
	}

	return s->state;
}

size_t gdfu_session_beacon(const struct gdfu_session *s, uint8_t *out)
{
	/* [board ID][capabilities]: 0 is a board not in GDFU's list */
	static const uint8_t payload[2] = {0, GDFU_CAP_FAST_LINK};
	const struct gdfu_frame frame = {
		.type = GDFU_PKT_BEACON,
		.profile = s->profile,
		.target_id = s->target_id,
		.length = sizeof(payload),
		.payload = payload,
	};

	return gdfu_frame_encode(&frame, out);
}

static size_t reply(const struct gdfu_session *s, const struct gdfu_frame *rx, uint8_t type,
		    uint32_t offset, const uint8_t *payload, uint16_t length, uint8_t *out)
{
	const struct gdfu_frame frame = {
		.type = type,
		.profile = s->profile,
		.target_id = rx->target_id,
		.session_id = rx->session_id,
		.sequence = rx->sequence,
		.offset = offset,
		.length = length,
		.payload = payload,
	};

	return gdfu_frame_encode(&frame, out);
}

static size_t ack(const struct gdfu_session *s, const struct gdfu_frame *rx, uint8_t *out)
{
	return reply(s, rx, GDFU_PKT_ACK, s->confirmed, NULL, 0, out);
}

static size_t nack(const struct gdfu_session *s, const struct gdfu_frame *rx, enum gdfu_nack code,
		   uint8_t *out)
{
	return reply(s, rx, GDFU_PKT_NACK, code, NULL, 0, out);
}

static size_t fail(struct gdfu_session *s, const struct gdfu_frame *rx, enum gdfu_nack code,
		   uint8_t *out)
{
	recover(s);
	return nack(s, rx, code, out);
}

/* In one call, up to the end of a flash block */
static int erase_to(struct gdfu_session *s, uint32_t end)
{
	int ret;

	if (end <= s->erased) {
		return 0;
	}
	end = ROUND_UP(s->store_addr + end, GDFU_ERASE_BLOCK) - s->store_addr;
	ret = s->ops->erase(s->erased, end - s->erased);
	if (ret == 0) {
		s->erased = end;
	}
	return ret;
}

static size_t rx_start(struct gdfu_session *s, const struct gdfu_frame *rx, uint8_t *out)
{
	uint32_t size;
	int ret;

	if (s->state == GDFU_RECEIVING && rx->session_id == s->session_id) {
		s->last_ms = s->ops->uptime_ms();
		return ack(s, rx, out);   /* our ACK was lost */
	}
	if (s->state != GDFU_ADVERTISING) {
		return nack(s, rx, GDFU_NACK_BUSY, out);
	}
	if (rx->profile != s->profile || rx->session_id == 0) {
		return nack(s, rx, GDFU_NACK_PROFILE, out);
	}
	if (rx->length != START_LEN || rx->payload[0] != START_MODE_APP ||
	    sys_get_le32(&rx->payload[4]) != 0 || sys_get_le32(&rx->payload[8]) != 0) {
		return nack(s, rx, GDFU_NACK_IMAGE_META, out);
	}
	size = sys_get_le32(&rx->payload[12]);
	if (size == 0) {
		return nack(s, rx, GDFU_NACK_IMAGE_META, out);
	}

	/* The size is the compressed one, and firmware inflates to less than
	 * twice that. store() erases what lies beyond, which costs resends. */
	s->erased = 0;
	ret = s->ops->begin(size);
	if (ret == 0) {
		ret = erase_to(s, 2 * size);
	}
	s->last_ms = s->ops->uptime_ms();
	if (ret != 0) {
		return nack(s, rx, ret == -EFBIG ? GDFU_NACK_IMAGE_META : GDFU_NACK_FLASH, out);
	}

	s->state = GDFU_RECEIVING;
	s->session_id = rx->session_id;
	s->app_size = size;
	s->rx_crc = 0xFFFF;
	s->stored = 0;
	s->stored_crc = 0;
	return ack(s, rx, out);
}

/* The package must be made for this board: its SoftDevice list names our ID. */
static bool init_packet_ok(struct gdfu_session *s, const struct gdfu_frame *rx)
{
	uint32_t count;

	if (rx->length < INIT_HEAD_LEN + 2 || sys_get_le16(rx->payload) != INIT_DEVICE_TYPE) {
		return false;
	}
	count = sys_get_le16(&rx->payload[8]);
	if (rx->length < INIT_HEAD_LEN + 2 * count + 2) {
		return false;
	}
	for (uint32_t i = 0; i < count; i++) {
		if (sys_get_le16(&rx->payload[INIT_HEAD_LEN + 2 * i]) == s->fwid) {
			s->app_crc = sys_get_le16(&rx->payload[INIT_HEAD_LEN + 2 * count]);
			return true;
		}
	}
	return false;
}

/* Write the next piece of the image, which must start as an MCUboot image. */
static int store(void *ctx, const uint8_t *data, uint32_t len)
{
	struct gdfu_session *s = ctx;

	if (s->stored == 0 && sys_get_le32(data) != MCUBOOT_MAGIC) {
		return -EBADMSG;
	}
	while (len > 0) {
		uint16_t n = len < STORE_CHUNK ? (uint16_t)len : STORE_CHUNK;
		int ret = erase_to(s, s->stored + n);

		if (ret == 0) {
			ret = s->ops->write(s->stored, data, n);
		}
		if (ret != 0) {
			return ret;
		}
		s->stored_crc = crc32_ieee_update(s->stored_crc, data, n);
		s->stored += n;
		data += n;
		len -= n;
	}
	return 0;
}

static int rx_image(struct gdfu_session *s, uint32_t offset, const struct gdfu_frame *rx)
{
	uint32_t left = s->app_size - offset;

	if (offset == 0) {
		s->compressed = gdfu_inflate_match(rx->payload, rx->length);
		if (s->compressed) {
			gdfu_inflate_init(s->inflate);
		}
	}
	s->rx_crc = crc16_itu_t(s->rx_crc, rx->payload, rx->length < left ? rx->length : left);

	return s->compressed ? gdfu_inflate_feed(s->inflate, rx->payload, rx->length, store, s)
			     : store(s, rx->payload, rx->length);
}

static size_t rx_data(struct gdfu_session *s, const struct gdfu_frame *rx, uint8_t *out)
{
	/* The sender waits for an answer to the last frame of a burst only */
	const bool more = s->fast && (rx->flags & GDFU_FLAG_MORE) != 0;
	uint32_t image_offset;
	int ret;

	s->fast_reply = s->fast;

	if (s->init_len != 0 && rx->sequence == s->last_sequence &&
	    rx->offset == s->last_offset) {
		return more ? 0 : ack(s, rx, out);   /* our ACK was lost */
	}
	if (s->fast && rx->offset != s->confirmed) {
		return more ? 0 : ack(s, rx, out);   /* resend from there */
	}
	if (rx->length == 0 || rx->offset != s->confirmed) {
		return nack(s, rx, GDFU_NACK_SEQUENCE, out);
	}

	if (s->init_len == 0) {
		if (!init_packet_ok(s, rx)) {
			return fail(s, rx, GDFU_NACK_IMAGE_META, out);
		}
		s->init_len = rx->length;
	} else {
		if ((rx->length % 4) != 0) {
			return nack(s, rx, GDFU_NACK_MALFORMED, out);
		}
		image_offset = s->confirmed - s->init_len;
		/* The last chunk is padded to a word */
		if (image_offset >= s->app_size ||
		    rx->length > ((s->app_size - image_offset + 3) & ~3U)) {
			return fail(s, rx, GDFU_NACK_IMAGE_META, out);
		}
		ret = rx_image(s, image_offset, rx);
		if (ret != 0) {
			return fail(s, rx,
				    ret == -EBADMSG || ret == -EFBIG ? GDFU_NACK_IMAGE_META
								     : GDFU_NACK_FLASH,
				    out);
		}
	}

	s->confirmed += rx->length;
	s->last_sequence = rx->sequence;
	s->last_offset = rx->offset;
	return more ? 0 : ack(s, rx, out);
}

/* Received whole and intact, and it reads back from flash as written. */
static bool image_ok(const struct gdfu_session *s)
{
	uint8_t buf[GDFU_MAX_PAYLOAD];
	uint32_t crc = 0;

	if (s->init_len == 0 || s->confirmed - s->init_len < s->app_size ||
	    s->rx_crc != s->app_crc || (s->compressed && !s->inflate->done)) {
		return false;
	}
	for (uint32_t off = 0; off < s->stored;) {
		uint32_t left = s->stored - off;
		uint16_t n = left < sizeof(buf) ? (uint16_t)left : (uint16_t)sizeof(buf);

		if (s->ops->read(off, buf, n) != 0) {
			return false;
		}
		crc = crc32_ieee_update(crc, buf, n);
		off += n;
	}
	return crc == s->stored_crc;
}

static size_t rx_finish(struct gdfu_session *s, const struct gdfu_frame *rx, uint8_t *out)
{
	if (s->state == GDFU_FINISHED) {
		return ack(s, rx, out);
	}
	if (!image_ok(s)) {
		return fail(s, rx, GDFU_NACK_IMAGE_CRC, out);
	}
	if (s->ops->activate() != 0) {
		return fail(s, rx, GDFU_NACK_FLASH, out);
	}
	s->state = GDFU_FINISHED;
	s->last_ms = s->ops->uptime_ms();
	return ack(s, rx, out);
}

static size_t rx_set_tx_power(struct gdfu_session *s, const struct gdfu_frame *rx, uint8_t *out)
{
	uint8_t agreed;

	/* A second byte offers capabilities; the ACK names those taken on. */
	if (rx->length < 1 || rx->length > 2 || rx->payload[0] < GDFU_DEFAULT_TX_POWER_DBM ||
	    rx->payload[0] > GDFU_MAX_TX_POWER_DBM) {
		return nack(s, rx, GDFU_NACK_MALFORMED, out);
	}
	if (s->ops->set_tx_power((int8_t)rx->payload[0]) != 0) {
		return nack(s, rx, GDFU_NACK_RADIO, out);
	}
	agreed = rx->length == 2 ? rx->payload[1] & GDFU_CAP_FAST_LINK : 0;
	s->fast = agreed != 0;
	return reply(s, rx, GDFU_PKT_ACK, s->confirmed, &agreed, rx->length - 1, out);
}

size_t gdfu_session_rx(struct gdfu_session *s, const uint8_t *buf, size_t len, uint8_t *out)
{
	struct gdfu_frame rx;

	s->fast_reply = false;
	/* Another target's frame gets no answer: a NACK would pass for its own. */
	if (!gdfu_frame_decode(buf, len, &rx) || rx.target_id != s->target_id) {
		return 0;
	}
	if (rx.type == GDFU_PKT_START) {
		return rx_start(s, &rx, out);
	}
	if (s->session_id == 0 || rx.session_id != s->session_id) {
		return nack(s, &rx, GDFU_NACK_SESSION, out);
	}
	if (s->state == GDFU_FINISHED) {
		return rx.type == GDFU_PKT_FINISH ? rx_finish(s, &rx, out) : 0;
	}

	s->last_ms = s->ops->uptime_ms();
	switch (rx.type) {
	case GDFU_PKT_SET_TX_POWER:
		return rx_set_tx_power(s, &rx, out);
	case GDFU_PKT_DATA:
		return rx_data(s, &rx, out);
	case GDFU_PKT_FINISH:
		return rx_finish(s, &rx, out);
	case GDFU_PKT_ABORT:
		recover(s);
		return ack(s, &rx, out);
	default:
		return 0;
	}
}

uint8_t gdfu_profile_for_mhz(float mhz)
{
	return mhz < 600.0f ? 1 : mhz < 900.0f ? 2 : 3;
}

uint32_t gdfu_profile_frequency(uint8_t profile)
{
	return profile == 1 ? 433175000U : profile == 2 ? 864100000U : 915000000U;
}

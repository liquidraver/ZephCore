/*
 * SPDX-License-Identifier: MIT
 * GDFU v1 target: frame codec and update session, without the radio.
 *
 * Protocol: gdfu-bootloader docs/PROTOCOL_DFU_GFSK.md
 * (https://github.com/jbrazio/gdfu-bootloader, (c) 2026 Joao Brazio, MIT).
 * The image is an MCUboot image, plain or as a zlib stream.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "gdfu_inflate.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GDFU_HEADER_SIZE    30
#define GDFU_CRC_SIZE       4
#define GDFU_MAX_PAYLOAD    192
#define GDFU_MAX_FRAME_SIZE (GDFU_HEADER_SIZE + GDFU_MAX_PAYLOAD + GDFU_CRC_SIZE)

#define GDFU_BEACON_INTERVAL_MS   5000
#define GDFU_SESSION_TIMEOUT_MS   30000
#define GDFU_FINISH_ACK_WINDOW_MS 12000
#define GDFU_IDLE_TIMEOUT_MS      600000

#define GDFU_CAP_FAST_LINK 0x01
#define GDFU_FLAG_MORE     0x01   /* another DATA frame of the burst follows */

/* The flash erases these far faster than sectors, at aligned addresses only */
#define GDFU_ERASE_BLOCK 65536U

#define GDFU_DEFAULT_TX_POWER_DBM 10
#define GDFU_MAX_TX_POWER_DBM     22

enum gdfu_type {
	GDFU_PKT_BEACON = 1,
	GDFU_PKT_START = 2,
	GDFU_PKT_DATA = 4,
	GDFU_PKT_ACK = 5,
	GDFU_PKT_NACK = 6,
	GDFU_PKT_FINISH = 8,
	GDFU_PKT_ABORT = 10,
	GDFU_PKT_SET_TX_POWER = 12,
};

enum gdfu_nack {
	GDFU_NACK_PROFILE = 2,
	GDFU_NACK_SESSION = 4,
	GDFU_NACK_MALFORMED = 5,
	GDFU_NACK_SEQUENCE = 6,
	GDFU_NACK_IMAGE_META = 8,
	GDFU_NACK_IMAGE_CRC = 9,
	GDFU_NACK_FLASH = 11,
	GDFU_NACK_RADIO = 13,
	GDFU_NACK_BUSY = 14,
};

struct gdfu_frame {
	uint8_t type;
	uint8_t profile;
	uint8_t flags;
	uint32_t target_id;
	uint64_t session_id;
	uint32_t sequence;
	uint32_t offset;
	uint16_t length;
	const uint8_t *payload;   /* into the decoded buffer */
};

/* out holds GDFU_MAX_FRAME_SIZE. Returns the frame length, 0 if too long. */
size_t gdfu_frame_encode(const struct gdfu_frame *frame, uint8_t *out);
bool gdfu_frame_decode(const uint8_t *buf, size_t len, struct gdfu_frame *frame);

/* The image store and the radio. All return 0 or -errno. */
struct gdfu_session_ops {
	int64_t (*uptime_ms)(void);
	/* Clear the end of the store; -EFBIG when size bytes do not fit. */
	int (*begin)(uint32_t size);
	/* Erase, as far as the store reaches */
	int (*erase)(uint32_t offset, uint32_t len);
	/* -EFBIG past the end of the store */
	int (*write)(uint32_t offset, const uint8_t *data, uint16_t len);
	int (*read)(uint32_t offset, uint8_t *data, uint16_t len);
	/* Boot the stored image from the next reset on. */
	int (*activate)(void);
	int (*set_tx_power)(int8_t dbm);
};

enum gdfu_state {
	GDFU_ADVERTISING,
	GDFU_RECEIVING,
	GDFU_FINISHED,     /* image activated, repeating the FINISH ACK */
	GDFU_EXIT,         /* reset now */
};

struct gdfu_session {
	const struct gdfu_session_ops *ops;
	struct gdfu_inflate *inflate;
	uint32_t target_id;
	uint16_t fwid;             /* SoftDevice ID a package must name */
	uint8_t profile;
	enum gdfu_state state;
	uint64_t session_id;
	int64_t last_ms;           /* entry, last session frame, or activation */
	uint32_t app_size;         /* as sent, compressed or not */
	uint32_t init_len;         /* 0 until the init packet is in */
	uint32_t confirmed;        /* offset, init packet included */
	uint32_t last_sequence;
	uint32_t last_offset;
	uint16_t app_crc;
	uint16_t rx_crc;           /* of the app_size bytes as received */
	uint32_t stored;           /* image bytes written, and their CRC-32 */
	uint32_t stored_crc;
	uint32_t store_addr;       /* flash address of the store */
	uint32_t erased;           /* the store is erased up to here */
	bool compressed;
	bool fast;                 /* fast link agreed for this session */
	bool fast_reply;           /* the last reply goes out with its timing */
};

void gdfu_session_init(struct gdfu_session *s, const struct gdfu_session_ops *ops,
		       struct gdfu_inflate *inflate, uint32_t target_id, uint16_t fwid,
		       uint8_t profile, uint32_t store_addr);

/* Apply the timeouts and return the state. */
enum gdfu_state gdfu_session_poll(struct gdfu_session *s);

size_t gdfu_session_beacon(const struct gdfu_session *s, uint8_t *out);

/* Handle one received frame. Returns the length of the reply in out, 0 for none. */
size_t gdfu_session_rx(struct gdfu_session *s, const uint8_t *buf, size_t len, uint8_t *out);

/* GDFU band profile for a LoRa frequency: 1 = 433, 2 = 868, 3 = 915 MHz. */
uint8_t gdfu_profile_for_mhz(float mhz);
uint32_t gdfu_profile_frequency(uint8_t profile);

#ifdef __cplusplus
}
#endif

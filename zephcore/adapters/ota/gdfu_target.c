/*
 * SPDX-License-Identifier: MIT
 * GDFU target: the radio, the flash slot and the mode request.
 */

#include "gdfu_target.h"
#include "gdfu_session.h"
#include "../../helpers/pm_sleep_guard.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/dfu/mcuboot.h>
#include <zephyr/drivers/hwinfo.h>
#include <zephyr/drivers/lora.h>
#include <zephyr/drivers/lora/sx126x_ext.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(gdfu_target);

#define SLOT_ID PARTITION_ID(slot1_partition)

/* A reply starts this long after the frame it answers: older peers restart
 * their TCXO and are not receiving earlier. */
#define REPLY_TURNAROUND_MS 8
/* On the fast link 3 ms, and one for the clock's resolution */
#define FAST_TURNAROUND_MS  4

/* Longest wait for a frame, so the session timeouts are checked. */
#define RX_WINDOW_MS 2000

/* Survives the reset and the bootloader, as ZephyrRTCClock's backup time. */
#if defined(CONFIG_SOC_FAMILY_ESPRESSIF_ESP32)
#define REQUEST_ATTR Z_GENERIC_SECTION(.rtc_noinit)
#else
#define REQUEST_ATTR __noinit
#endif
#define REQUEST_MAGIC 0x47444600U   /* "GDF", profile in the low byte */
static REQUEST_ATTR uint32_t request;
static REQUEST_ATTR int32_t max_tx_power;   /* valid with the request */
static uint8_t profile;

static const struct device *const radio = DEVICE_DT_GET(DT_ALIAS(lora0));
static const struct flash_area *slot;
static int8_t tx_power;

struct rx_frame {
	int64_t at;                          /* uptime when it was read, ms */
	uint16_t len;
	uint8_t data[GDFU_MAX_FRAME_SIZE];
};

/* One burst of the fast link */
K_MSGQ_DEFINE(rx_queue, sizeof(struct rx_frame), 4, 8);

uint32_t gdfu_target_id(void)
{
	uint8_t mac[6] = {0};
	uint32_t id;

	(void)hwinfo_get_device_id(mac, sizeof(mac));
	id = sys_get_be32(&mac[2]);
	return id != 0 ? id : 0x01020304U;
}

void gdfu_target_request(float lora_mhz, int8_t tx_power_dbm)
{
	max_tx_power = MIN(tx_power_dbm, CONFIG_ZEPHCORE_MAX_TX_POWER_DBM);
	request = REQUEST_MAGIC | gdfu_profile_for_mhz(lora_mhz);
}

bool gdfu_target_take_request(void)
{
	uint32_t taken = request;

	request = 0;
	profile = taken & 0xFF;
	return (taken & ~0xFFU) == REQUEST_MAGIC && profile >= 1 && profile <= 3;
}

static int64_t op_uptime_ms(void)
{
	return k_uptime_get();
}

static uint32_t store_size(void)
{
	ssize_t trailer = boot_get_trailer_status_offset(slot->fa_size);

	return trailer > 0 ? (uint32_t)trailer : 0;
}

/* The block the MCUboot trailer starts in, up to the end of the slot */
static uint32_t end_blocks(void)
{
	return ROUND_DOWN(slot->fa_off + store_size(), GDFU_ERASE_BLOCK) - slot->fa_off;
}

static int op_begin(uint32_t size)
{
	int ret;

	if (size > store_size()) {
		return -EFBIG;
	}
	LOG_INF("receiving %u bytes", size);
	ret = flash_area_erase(slot, end_blocks(), slot->fa_size - end_blocks());
	if (ret != 0) {
		LOG_ERR("slot erase failed: %d", ret);
	}
	return ret;
}

static int op_erase(uint32_t offset, uint32_t len)
{
	int ret;

	if (offset >= end_blocks()) {
		return 0;   /* op_begin() did */
	}
	ret = flash_area_erase(slot, offset, MIN(len, end_blocks() - offset));
	if (ret != 0) {
		LOG_ERR("slot erase failed: %d", ret);
	}
	return ret;
}

static int op_write(uint32_t offset, const uint8_t *data, uint16_t len)
{
	if (offset + len > store_size()) {
		return -EFBIG;
	}
	return flash_area_write(slot, offset, data, len);
}

static int op_read(uint32_t offset, uint8_t *data, uint16_t len)
{
	return flash_area_read(slot, offset, data, len);
}

static int op_activate(void)
{
	int ret = boot_request_upgrade(BOOT_UPGRADE_PERMANENT);

	LOG_INF("image complete, upgrade request: %d", ret);
	return ret;
}

/* On the radio driver's work queue */
static void on_frame(const struct device *dev, uint8_t *data, uint16_t size, int16_t rssi,
		     int8_t snr, void *user_data)
{
	static struct rx_frame frame;

	ARG_UNUSED(dev);
	ARG_UNUSED(rssi);
	ARG_UNUSED(snr);
	ARG_UNUSED(user_data);

	if (data == NULL || size > sizeof(frame.data)) {
		return;
	}
	frame.at = k_uptime_get();
	frame.len = size;
	memcpy(frame.data, data, size);
	(void)k_msgq_put(&rx_queue, &frame, K_NO_WAIT);
}

static void listen(void)
{
	int ret = lora_recv_async(radio, on_frame, NULL);

	if (ret < 0) {
		LOG_ERR("RX failed: %d", ret);
	}
}

static int op_set_tx_power(int8_t dbm)
{
	struct lora_modem_config_gfsk cfg = {
		.frequency = gdfu_profile_frequency(profile),
		.bitrate = 80000,
		.freq_deviation = 28000,
		.bandwidth = 187200,
		.pulse_shape = LORA_GFSK_PULSE_SHAPE_BT_0_5,
		.sync_word = {0x13, 0x37},
		.sync_word_len = 2,
		.preamble_len = 4,
		.tx_power = MIN(dbm, max_tx_power),
		.whitening = true,
	};
	int ret;

	if (cfg.tx_power == tx_power) {
		return 0;
	}
	/* Not while a reception runs */
	(void)lora_recv_async(radio, NULL, NULL);
	ret = lora_config_gfsk(radio, &cfg);
	if (ret == 0) {
		tx_power = cfg.tx_power;
	} else {
		LOG_ERR("GFSK config failed: %d", ret);
	}
	listen();
	return ret;
}

static const struct gdfu_session_ops ops = {
	.uptime_ms = op_uptime_ms,
	.begin = op_begin,
	.erase = op_erase,
	.write = op_write,
	.read = op_read,
	.activate = op_activate,
	.set_tx_power = op_set_tx_power,
};

/* Send, and listen again. What came in before is older than the reply. */
static void send_frame(uint8_t *frame, size_t len)
{
	int ret;

	(void)lora_recv_async(radio, NULL, NULL);
	k_msgq_purge(&rx_queue);
	ret = lora_send(radio, frame, len);

	if (ret < 0) {
		LOG_WRN("TX failed: %d", ret);
	}
	listen();
}

void gdfu_target_run(void)
{
	static struct gdfu_session session;
	static struct rx_frame rx;
	static uint8_t tx[GDFU_MAX_FRAME_SIZE];
	struct gdfu_inflate *inflate;
	int64_t beacon_at = 0;
	enum gdfu_state state;

	if (!device_is_ready(radio) || flash_area_open(SLOT_ID, &slot) != 0) {
		LOG_ERR("radio or update slot not available");
		return;
	}

	/* From the RAM left over at link time; the system heap is the WiFi
	 * driver's. The reset frees it. */
	inflate = malloc(sizeof(*inflate));
	if (inflate == NULL) {
		LOG_ERR("no memory for the inflater");
		return;
	}

	zc_pm_block_sleep();
	tx_power = INT8_MIN;   /* not configured yet */
	if (sx126x_set_gdfu_link(radio, true) != 0 ||
	    op_set_tx_power(GDFU_DEFAULT_TX_POWER_DBM) != 0) {
		return;
	}
	gdfu_session_init(&session, &ops, inflate, gdfu_target_id(), ZEPHCORE_GDFU_FWID, profile,
			  slot->fa_off);
	LOG_INF("GDFU target 0x%08x, %u Hz", session.target_id,
		gdfu_profile_frequency(profile));

	while ((state = gdfu_session_poll(&session)) != GDFU_EXIT) {
		int32_t window = RX_WINDOW_MS;
		size_t reply;

		if (state == GDFU_ADVERTISING) {
			int64_t now = k_uptime_get();

			if (now >= beacon_at) {
				send_frame(tx, gdfu_session_beacon(&session, tx));
				beacon_at = now + GDFU_BEACON_INTERVAL_MS;
			}
			window = CLAMP(beacon_at - k_uptime_get(), 1, RX_WINDOW_MS);
		}

		if (k_msgq_get(&rx_queue, &rx, K_MSEC(window)) != 0) {
			continue;
		}
		reply = gdfu_session_rx(&session, rx.data, rx.len, tx);
		if (reply > 0) {
			k_sleep(K_TIMEOUT_ABS_MS(rx.at + (session.fast_reply
								 ? FAST_TURNAROUND_MS
								 : REPLY_TURNAROUND_MS)));
			send_frame(tx, reply);
		}
	}
	LOG_INF("leaving GDFU mode");
}

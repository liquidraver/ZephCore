/*
 * SPDX-License-Identifier: MIT
 * Radiacode over BLE. See ZephyrRadiacode.h; protocol in radiacode_proto.c.
 */

#include "ZephyrRadiacode.h"

#include <stdio.h>
#include <string.h>

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>

LOG_MODULE_REGISTER(radiacode, CONFIG_ZEPHCORE_SENSORS_LOG_LEVEL);

#define SCAN_MS  10000   /* looking for an advertisement */
#define READ_MS  20000   /* a whole read, scan included */

static const struct bt_uuid_128 svc_uuid = BT_UUID_INIT_128(
	BT_UUID_128_ENCODE(0xe63215e5, 0x7003, 0x49d8, 0x96b0, 0xb024798fb901));
static const struct bt_uuid_128 write_uuid = BT_UUID_INIT_128(
	BT_UUID_128_ENCODE(0xe63215e6, 0x7003, 0x49d8, 0x96b0, 0xb024798fb901));
static const struct bt_uuid_128 notify_uuid = BT_UUID_INIT_128(
	BT_UUID_128_ENCODE(0xe63215e7, 0x7003, 0x49d8, 0x96b0, 0xb024798fb901));

/* Posted by callbacks and the timer, consumed by radiacode_process(). */
#define F_FOUND        BIT(0)
#define F_CONNECTED    BIT(1)
#define F_CONN_FAIL    BIT(2)
#define F_DISCONNECTED BIT(3)
#define F_DISC_OK      BIT(4)
#define F_DISC_FAIL    BIT(5)
#define F_SUBSCRIBED   BIT(6)
#define F_SUB_FAIL     BIT(7)
#define F_RSP_DONE     BIT(8)
#define F_RSP_ERR      BIT(9)

enum rc_state { ST_OFF, ST_IDLE, ST_SCAN, ST_CONNECT, ST_DISCOVER, ST_SUBSCRIBE, ST_XFER, ST_DISCONNECT };

static atomic_t cb_flags;
static radiacode_event_cb_t event_cb;
static struct k_work_delayable wake_work;

/* Written by BLE callbacks before they post their flag. */
static atomic_t scan_taken;
static bt_addr_le_t found_addr;
static uint16_t h_write, h_notify;
static atomic_t rsp_active;
static struct rc_rsp rsp;
static atomic_t disc_reason;

static struct bt_gatt_discover_params disc_params;
static struct bt_gatt_discover_params ccc_disc_params;
static struct bt_gatt_subscribe_params sub_params;

/* Main thread only. */
static bool bt_ready;
static enum rc_state state = ST_OFF;
static bool enabled;
static uint32_t duty_s = RC_DUTY_DEFAULT_S;
static bool want_read;
static bool started;
static int64_t last_start_ms;
static int64_t deadline_ms;
static int64_t scan_deadline_ms;
static struct bt_conn *conn;
static bool addr_known;
static bt_addr_le_t addr;
static bool used_cached;
static uint8_t req_seq;
static uint8_t xfer_step;
static struct radiacode_reading cur;
static bool have_last;
static struct radiacode_reading last;
static char last_error[40];

static void post(atomic_val_t f)
{
	atomic_or(&cb_flags, f);
	if (event_cb) {
		event_cb();
	}
}

static void wake_handler(struct k_work *work)
{
	ARG_UNUSED(work);
	if (event_cb) {
		event_cb();
	}
}

static bool ad_has_service(struct bt_data *d, void *user_data)
{
	bool *hit = user_data;

	if (d->type == BT_DATA_UUID128_ALL || d->type == BT_DATA_UUID128_SOME) {
		for (size_t i = 0; i + 16 <= d->data_len; i += 16) {
			if (memcmp(&d->data[i], svc_uuid.val, 16) == 0) {
				*hit = true;
				return false;
			}
		}
	}
	return true;
}

static void scan_cb(const bt_addr_le_t *a, int8_t rssi, uint8_t adv_type, struct net_buf_simple *ad)
{
	bool hit = false;

	ARG_UNUSED(rssi);
	ARG_UNUSED(adv_type);
	bt_data_parse(ad, ad_has_service, &hit);
	if (hit && atomic_cas(&scan_taken, 0, 1)) {
		bt_addr_le_copy(&found_addr, a);
		post(F_FOUND);
	}
}

static void connected_cb(struct bt_conn *c, uint8_t err)
{
	ARG_UNUSED(c);
	post(err ? F_CONN_FAIL : F_CONNECTED);
}

static void disconnected_cb(struct bt_conn *c, uint8_t reason)
{
	ARG_UNUSED(c);
	atomic_set(&disc_reason, reason);
	post(F_DISCONNECTED);
}

BT_CONN_CB_DEFINE(radiacode_conn_cbs) = {
	.connected = connected_cb,
	.disconnected = disconnected_cb,
};

static uint8_t discover_cb(struct bt_conn *c, const struct bt_gatt_attr *attr,
			   struct bt_gatt_discover_params *params)
{
	ARG_UNUSED(c);
	ARG_UNUSED(params);
	if (attr == NULL) {
		post(h_write && h_notify ? F_DISC_OK : F_DISC_FAIL);
		return BT_GATT_ITER_STOP;
	}
	const struct bt_gatt_chrc *chrc = attr->user_data;

	if (bt_uuid_cmp(chrc->uuid, &write_uuid.uuid) == 0) {
		h_write = chrc->value_handle;
	} else if (bt_uuid_cmp(chrc->uuid, &notify_uuid.uuid) == 0) {
		h_notify = chrc->value_handle;
	}
	return BT_GATT_ITER_CONTINUE;
}

static uint8_t notify_cb(struct bt_conn *c, struct bt_gatt_subscribe_params *params,
			 const void *data, uint16_t length)
{
	ARG_UNUSED(c);
	ARG_UNUSED(params);
	if (data == NULL) {
		return BT_GATT_ITER_STOP;   /* unsubscribed by the disconnect */
	}
	if (atomic_get(&rsp_active)) {
		enum rc_rsp_result r = rc_rsp_feed(&rsp, data, length);

		if (r != RC_RSP_MORE) {
			atomic_clear(&rsp_active);
			post(r == RC_RSP_DONE ? F_RSP_DONE : F_RSP_ERR);
		}
	}
	return BT_GATT_ITER_CONTINUE;
}

static void subscribe_cb(struct bt_conn *c, uint8_t err, struct bt_gatt_subscribe_params *params)
{
	ARG_UNUSED(c);
	ARG_UNUSED(params);
	post(err ? F_SUB_FAIL : F_SUBSCRIBED);
}

/* ---- main thread ---- */

static void release_conn(void)
{
	if (conn) {
		bt_conn_unref(conn);
		conn = NULL;
	}
}

static void to_idle(void)
{
	atomic_clear(&rsp_active);
	release_conn();
	state = enabled ? ST_IDLE : ST_OFF;
}

static void fail(const char *why)
{
	snprintf(last_error, sizeof(last_error), "%s", why);
	LOG_WRN("read failed: %s", why);
	atomic_clear(&rsp_active);
	if (state == ST_SCAN) {
		bt_le_scan_stop();
		to_idle();
	} else if (conn && bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN) == 0) {
		state = ST_DISCONNECT;
	} else {
		to_idle();
	}
}

static void start_scan(int64_t now)
{
	atomic_set(&scan_taken, 0);
	int err = bt_le_scan_start(BT_LE_SCAN_ACTIVE, scan_cb);

	if (err) {
		char why[24];

		snprintf(why, sizeof(why), "scan error %d", err);
		fail(why);
		return;
	}
	state = ST_SCAN;
	scan_deadline_ms = MIN(now + SCAN_MS, deadline_ms);
}

static void start_connect(int64_t now)
{
	int err = bt_conn_le_create(&addr, BT_CONN_LE_CREATE_CONN, BT_LE_CONN_PARAM_DEFAULT, &conn);

	if (err) {
		conn = NULL;
		if (used_cached) {
			addr_known = false;
			used_cached = false;
			start_scan(now);
			return;
		}
		fail("connect error");
		return;
	}
	state = ST_CONNECT;
}

static void start_read(int64_t now)
{
	want_read = false;
	started = true;
	last_start_ms = now;
	deadline_ms = now + READ_MS;
	memset(&cur, 0, sizeof(cur));
	cur.rssi = RADIACODE_RSSI_NONE;
	used_cached = addr_known;
	if (addr_known) {
		start_connect(now);
	} else {
		start_scan(now);
	}
}

static void send_step(void)
{
	uint8_t req[RC_REQ_MAX];
	size_t len;

	switch (xfer_step) {
	case 0:
		len = rc_req_build(req, RC_CMD_SET_EXCHANGE, req_seq++, true, RC_EXCHANGE_ARG);
		break;
	case 1:
		len = rc_req_build(req, RC_CMD_RD_VIRT_SFR, req_seq++, true, RC_VSFR_TEMP_DEGC);
		break;
	default:
		len = rc_req_build(req, RC_CMD_RD_VIRT_STRING, req_seq++, true, RC_VS_DATA_BUF);
		break;
	}
	rc_rsp_begin(&rsp, req);
	atomic_set(&rsp_active, 1);
	if (bt_gatt_write_without_response(conn, h_write, req, len, false) != 0) {
		fail("write error");
	}
}

/* HCI Read RSSI on the open connection (CONFIG_BT_CTLR_CONN_RSSI). */
static int8_t read_conn_rssi(void)
{
	struct bt_hci_cp_read_rssi *cp;
	struct bt_hci_rp_read_rssi *rp;
	struct net_buf *buf;
	struct net_buf *rsp = NULL;
	uint16_t handle;
	int8_t rssi = RADIACODE_RSSI_NONE;

	if (bt_hci_get_conn_handle(conn, &handle) != 0) {
		return rssi;
	}
	buf = bt_hci_cmd_alloc(K_NO_WAIT);
	if (buf == NULL) {
		return rssi;
	}
	cp = net_buf_add(buf, sizeof(*cp));
	cp->handle = sys_cpu_to_le16(handle);
	if (bt_hci_cmd_send_sync(BT_HCI_OP_READ_RSSI, net_buf_take_plain(&buf), &rsp) == 0) {
		rp = (void *)rsp->data;
		if (rp->status == 0) {
			rssi = rp->rssi;
		}
		net_buf_unref(rsp);
	}
	return rssi;
}

static void finish_read(void)
{
	cur.at_ms = k_uptime_get();
	if (!cur.has_rare && have_last && last.has_rare) {
		cur.has_rare = true;
		cur.rare = last.rare;
		cur.rare_at_ms = last.rare_at_ms;
	}
	last = cur;
	have_last = true;
	last_error[0] = '\0';
	LOG_INF("%.1f cps, %.4f uSv/h, rssi %d", (double)cur.rt.cps, (double)cur.rt.dose_usvh, cur.rssi);
}

static void step_done(void)
{
	if (xfer_step == 1 && rc_rsp_retcode(&rsp) == 1) {
		uint32_t v = rc_rsp_value(&rsp);

		memcpy(&cur.temp_c, &v, sizeof(cur.temp_c));
		cur.has_temp = true;
	}
	if (xfer_step == 2) {
		if (rc_rsp_retcode(&rsp) != 1 || !rsp.rec.has_rt) {
			fail("no reading in data");
			return;
		}
		cur.rt = rsp.rec.rt;
		cur.rssi = read_conn_rssi();
		if (rsp.rec.has_rare) {
			cur.has_rare = true;
			cur.rare = rsp.rec.rare;
			cur.rare_at_ms = k_uptime_get();
		}
		finish_read();
		if (bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN) == 0) {
			state = ST_DISCONNECT;
		} else {
			to_idle();
		}
		return;
	}
	xfer_step++;
	send_step();
}

static void handle_flags(atomic_val_t f, int64_t now)
{
	if ((f & F_DISCONNECTED) && state >= ST_DISCOVER && state <= ST_XFER) {
		/* The HCI reason and where: discover, subscribe or request 0-2. */
		snprintf(last_error, sizeof(last_error), "disconnected 0x%02x at %s",
			 (unsigned)atomic_get(&disc_reason),
			 state == ST_DISCOVER ? "discover" : state == ST_SUBSCRIBE ? "subscribe" :
			 xfer_step == 0 ? "req 0" : xfer_step == 1 ? "req 1" : "req 2");
		LOG_WRN("read failed: %s", last_error);
		to_idle();
		return;
	}
	switch (state) {
	case ST_SCAN:
		if (f & F_FOUND) {
			bt_le_scan_stop();
			bt_addr_le_copy(&addr, &found_addr);
			addr_known = true;
			used_cached = false;
			start_connect(now);
		}
		break;
	case ST_CONNECT:
		if (f & F_CONNECTED) {
			h_write = 0;
			h_notify = 0;
			memset(&disc_params, 0, sizeof(disc_params));
			disc_params.func = discover_cb;
			disc_params.start_handle = BT_ATT_FIRST_ATTRIBUTE_HANDLE;
			disc_params.end_handle = BT_ATT_LAST_ATTRIBUTE_HANDLE;
			disc_params.type = BT_GATT_DISCOVER_CHARACTERISTIC;
			state = ST_DISCOVER;
			if (bt_gatt_discover(conn, &disc_params) != 0) {
				fail("discover error");
			}
		} else if (f & F_CONN_FAIL) {
			release_conn();
			if (used_cached) {
				addr_known = false;
				used_cached = false;
				start_scan(now);
			} else {
				snprintf(last_error, sizeof(last_error), "connect failed");
				to_idle();
			}
		}
		break;
	case ST_DISCOVER:
		if (f & F_DISC_OK) {
			memset(&sub_params, 0, sizeof(sub_params));
			sub_params.notify = notify_cb;
			sub_params.subscribe = subscribe_cb;
			sub_params.value = BT_GATT_CCC_NOTIFY;
			sub_params.value_handle = h_notify;
			sub_params.ccc_handle = BT_GATT_AUTO_DISCOVER_CCC_HANDLE;
			sub_params.end_handle = BT_ATT_LAST_ATTRIBUTE_HANDLE;
			sub_params.disc_params = &ccc_disc_params;
			state = ST_SUBSCRIBE;
			if (bt_gatt_subscribe(conn, &sub_params) != 0) {
				fail("subscribe error");
			}
		} else if (f & F_DISC_FAIL) {
			fail("not a radiacode");
		}
		break;
	case ST_SUBSCRIBE:
		if (f & F_SUBSCRIBED) {
			state = ST_XFER;
			xfer_step = 0;
			send_step();
		} else if (f & F_SUB_FAIL) {
			fail("subscribe failed");
		}
		break;
	case ST_XFER:
		if (f & F_RSP_DONE) {
			step_done();
		} else if (f & F_RSP_ERR) {
			fail("bad response");
		}
		break;
	case ST_DISCONNECT:
		if (f & (F_DISCONNECTED | F_CONN_FAIL)) {
			to_idle();
		}
		break;
	default:
		break;
	}
}

static void rearm(int64_t now)
{
	int64_t at = -1;

	if (state == ST_SCAN) {
		at = scan_deadline_ms;
	} else if (state > ST_SCAN && state != ST_DISCONNECT) {
		/* ST_DISCONNECT ends with the disconnected callback, past the
		 * deadline after a timeout: no timer for it. */
		at = deadline_ms;
	} else if (state == ST_IDLE && duty_s && started) {
		at = last_start_ms + (int64_t)duty_s * 1000;
	}
	if (at < 0) {
		k_work_cancel_delayable(&wake_work);
	} else {
		k_work_reschedule(&wake_work, K_MSEC(at > now ? at - now : 0));
	}
}

void radiacode_process(void)
{
	int64_t now = k_uptime_get();

	handle_flags(atomic_clear(&cb_flags), now);
	if (state == ST_SCAN && now >= scan_deadline_ms) {
		fail("no radiacode found");
	} else if (state > ST_SCAN && state != ST_DISCONNECT && now >= deadline_ms) {
		fail("timeout");
	}
	if (state == ST_OFF && enabled && bt_ready) {
		state = ST_IDLE;
	}
	if (state == ST_IDLE) {
		if (!enabled) {
			state = ST_OFF;
		} else if (want_read || !started ||
			   (duty_s && now >= last_start_ms + (int64_t)duty_s * 1000)) {
			start_read(now);
		}
	}
	rearm(now);
}

int radiacode_init(radiacode_event_cb_t cb)
{
	event_cb = cb;
	k_work_init_delayable(&wake_work, wake_handler);
	int err = bt_enable(NULL);

	if (err) {
		snprintf(last_error, sizeof(last_error), "bluetooth error %d", err);
		LOG_ERR("bt_enable: %d", err);
		return err;
	}
	bt_ready = true;
	return 0;
}

void radiacode_set_enabled(bool on)
{
	if (on && !enabled) {
		started = false;    /* read now */
	}
	enabled = on;
	if (event_cb) {
		event_cb();
	}
}

bool radiacode_is_enabled(void)
{
	return enabled;
}

void radiacode_set_duty(uint32_t seconds)
{
	duty_s = rc_clamp_duty(seconds);
	if (event_cb) {
		event_cb();
	}
}

bool radiacode_request_read(void)
{
	if (!enabled || state > ST_IDLE) {
		return false;
	}
	if (started && k_uptime_get() - last_start_ms < (int64_t)RC_DUTY_MIN_S * 1000) {
		return false;
	}
	want_read = true;
	if (event_cb) {
		event_cb();
	}
	return true;
}

bool radiacode_get(struct radiacode_reading *out)
{
	if (have_last) {
		*out = last;
	}
	return have_last;
}

bool radiacode_busy(void)
{
	return state > ST_IDLE;
}

const char *radiacode_last_error(void)
{
	return last_error;
}

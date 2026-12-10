/*
 * SPDX-License-Identifier: MIT
 * GDFU proxy mode (BLE <-> GFSK), Zephyr port of the lusoFW proxy.
 *
 * BLE side: the GDFU proxy GATT protocol (service 7e4c2a10-8b31-4f9d-a600-
 * 000000000000), implemented from its published description. It is
 * registered dynamically on a second BLE identity, so the companion's GATT
 * table and address are untouched. GFSK side: gdfu_frame (GDFU bootloader,
 * MIT) and gdfu_radio.
 */
#include "gdfu_proxy.h"
#include "gdfu_frame.h"
#include "gdfu_radio.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/random/random.h>
#include <zephyr/sys/reboot.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/logging/log.h>
#if defined(CONFIG_BT_SETTINGS)
#include <zephyr/settings/settings.h>
#endif
#if IS_ENABLED(CONFIG_ZEPHCORE_UI_DISPLAY)
#include "ui/display.h"
#endif
#include "ZephyrBLE.h"

LOG_MODULE_REGISTER(gdfu_proxy, CONFIG_ZEPHCORE_MAIN_LOG_LEVEL);

/* ---------------------------------------------------------------- constants */
enum { ST_IDLE = 0x01, ST_BUSY = 0x02, ST_STREAMING = 0x03, ST_ERROR = 0x04 };
enum { CMD_SELECT = 0x01, CMD_START = 0x02, CMD_ABORT = 0x03, CMD_RESET_RADIO = 0x04,
       CMD_FINISH = 0x05 };
enum { E_TXP_RANGE = 2, E_TARGET = 3, E_SESSION = 4, E_MALFORMED = 5, E_RETRY = 7,
       E_RADIO = 13 };
enum { FE_COMMAND = 1, FE_BUSY = 2, FE_NO_SPACE = 4 };

#define MAX_RETRIES       5
#define START_TOTAL_MS    30000u   /* target erases its app area before the ACK */
#define START_RESEND_MS   2500u    /* duplicates of START are re-ACKed */
#define TXPWR_TOTAL_MS    10000u
#define DATA_TOTAL_MS     10000u
#define DATA_RESEND_MS    400u
#define FINISH_TOTAL_MS   10000u
#define ABORT_ACK_MS      2000u
#define SESSION_TIMEOUT   30000u
#define BEACON_TTL_MS     15000u
#define IDLE_RESET_MS     (20u * 60u * 1000u)
#define MAX_CHUNK         192
#define QUEUE_CHUNKS      8
#define MAX_TARGETS       16
#define PROFILE_MASK      0x07     /* 433, 868 and 915: the antenna decides what works */
#define RELEASE_STR       "zephcore-proxy-1.0"

#if DT_NODE_EXISTS(DT_ALIAS(gdfu_proxy_btn))
#define PROXY_BTN_NODE DT_ALIAS(gdfu_proxy_btn)
#define PROXY_BTN_HELD 1           /* held while the node boots */
#elif DT_NODE_EXISTS(DT_ALIAS(sw0))
#define PROXY_BTN_NODE DT_ALIAS(sw0)
#define PROXY_BTN_HELD 0           /* pressed within the window after boot */
#define PROXY_WINDOW_MS 3000
#endif

#ifndef CONFIG_ZEPHCORE_GDFU_PROXY_PROFILE
#define CONFIG_ZEPHCORE_GDFU_PROXY_PROFILE 2
#endif

/* ---------------------------------------------------------------- state */
static uint8_t g_profile = CONFIG_ZEPHCORE_GDFU_PROXY_PROFILE;
static uint8_t g_tx_dbm = 10;
static volatile bool g_radio_reinit;

static struct bt_conn *g_conn;
static volatile bool g_connected;
static volatile bool g_disconnect_req;
static volatile bool g_adv_restart;
static uint32_t g_last_app_ms;
static uint8_t g_bt_id;

static volatile uint8_t g_state = ST_IDLE;
static volatile uint8_t g_err;
static volatile uint32_t g_accepted;
static uint32_t g_confirmed;
static volatile bool g_flow_busy;
static volatile bool g_status_dirty = true;

static volatile bool g_cmd_pending;
static uint8_t g_cmd_buf[1 + MAX_CHUNK];
static uint16_t g_cmd_len;
static volatile bool g_abort_req;
static volatile bool g_chain_running;
static bool g_finish_pending;

static bool g_streaming;
static bool g_session_open;
static uint32_t g_target;
static uint64_t g_session;
static uint32_t g_seq;
static uint32_t g_last_target_ms;
static uint32_t g_total;
static bool g_done_ok;

struct chunk { uint16_t len; uint8_t data[MAX_CHUNK]; };
static struct chunk g_q[QUEUE_CHUNKS];
static volatile uint8_t g_q_head, g_q_count;
static struct k_spinlock g_q_lock;

struct target { uint32_t id; uint8_t profile; int8_t rssi; uint8_t board; uint32_t seen; };
static struct target g_targets[MAX_TARGETS];
static uint8_t g_ntargets;
static uint32_t g_rx_pkts, g_rx_frames, g_rx_beacons;

static uint8_t g_txbuf[GDFU_MAX_FRAME_SIZE];
static uint8_t g_rxbuf[256];
static gdfu_frame_t g_frame;
static gdfu_frame_t g_rxframe;

static char g_log[3][24];
static uint8_t g_log_n, g_log_head;
static uint32_t g_last_draw_ms;

static inline uint32_t now_ms(void) { return k_uptime_get_32(); }

/* ---------------------------------------------------------------- GATT values */
struct gval {
	uint8_t buf[1 + MAX_TARGETS * 9];
	uint16_t len;
};
static struct gval v_ver, v_rel, v_rcfg, v_txp, v_disc, v_stat, v_fdata, v_fstat, v_fstor;

static void gval_set(struct gval *v, const uint8_t *data, uint16_t len)
{
	if (len > sizeof(v->buf)) {
		len = sizeof(v->buf);
	}
	memcpy(v->buf, data, len);
	v->len = len;
}

static ssize_t read_gval(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			 void *buf, uint16_t len, uint16_t offset)
{
	const struct gval *v = attr->user_data;
	return bt_gatt_attr_read(conn, attr, buf, len, offset, v->buf, v->len);
}

#define GDFU_UUID(x) BT_UUID_INIT_128(BT_UUID_128_ENCODE(0x7e4c2a10, 0x8b31, 0x4f9d, 0xa600, (uint64_t)(x)))
static const struct bt_uuid_128 u_svc = GDFU_UUID(0x0000);
static const struct bt_uuid_128 u_ver = GDFU_UUID(0x0001);
static const struct bt_uuid_128 u_rel = GDFU_UUID(0x0002);
static const struct bt_uuid_128 u_rcfg = GDFU_UUID(0x0010);
static const struct bt_uuid_128 u_txp = GDFU_UUID(0x0011);
static const struct bt_uuid_128 u_disc = GDFU_UUID(0x0020);
static const struct bt_uuid_128 u_cmd = GDFU_UUID(0x0030);
static const struct bt_uuid_128 u_data = GDFU_UUID(0x0031);
static const struct bt_uuid_128 u_stat = GDFU_UUID(0x0032);
static const struct bt_uuid_128 u_fcmd = GDFU_UUID(0x0040);
static const struct bt_uuid_128 u_fdata = GDFU_UUID(0x0041);
static const struct bt_uuid_128 u_fstat = GDFU_UUID(0x0042);
static const struct bt_uuid_128 u_fstor = GDFU_UUID(0x0043);

static ssize_t write_rcfg(struct bt_conn *, const struct bt_gatt_attr *, const void *, uint16_t,
			  uint16_t, uint8_t);
static ssize_t write_txp(struct bt_conn *, const struct bt_gatt_attr *, const void *, uint16_t,
			 uint16_t, uint8_t);
static ssize_t write_cmd(struct bt_conn *, const struct bt_gatt_attr *, const void *, uint16_t,
			 uint16_t, uint8_t);
static ssize_t write_data(struct bt_conn *, const struct bt_gatt_attr *, const void *, uint16_t,
			  uint16_t, uint8_t);
static ssize_t write_fcmd(struct bt_conn *, const struct bt_gatt_attr *, const void *, uint16_t,
			  uint16_t, uint8_t);
static ssize_t write_fdata(struct bt_conn *, const struct bt_gatt_attr *, const void *, uint16_t,
			   uint16_t, uint8_t);

#define RW (BT_GATT_PERM_READ | BT_GATT_PERM_WRITE)
static struct bt_gatt_attr gdfu_attrs[] = {
	BT_GATT_PRIMARY_SERVICE(&u_svc),
	BT_GATT_CHARACTERISTIC(&u_ver.uuid, BT_GATT_CHRC_READ, BT_GATT_PERM_READ,
			       read_gval, NULL, &v_ver),
	BT_GATT_CHARACTERISTIC(&u_rel.uuid, BT_GATT_CHRC_READ, BT_GATT_PERM_READ,
			       read_gval, NULL, &v_rel),
	BT_GATT_CHARACTERISTIC(&u_rcfg.uuid, BT_GATT_CHRC_READ | BT_GATT_CHRC_WRITE, RW,
			       read_gval, write_rcfg, &v_rcfg),
	BT_GATT_CHARACTERISTIC(&u_txp.uuid, BT_GATT_CHRC_READ | BT_GATT_CHRC_WRITE, RW,
			       read_gval, write_txp, &v_txp),
	BT_GATT_CHARACTERISTIC(&u_disc.uuid, BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY,
			       BT_GATT_PERM_READ, read_gval, NULL, &v_disc),
	BT_GATT_CCC(NULL, RW),
	BT_GATT_CHARACTERISTIC(&u_cmd.uuid, BT_GATT_CHRC_WRITE, BT_GATT_PERM_WRITE,
			       NULL, write_cmd, NULL),
	BT_GATT_CHARACTERISTIC(&u_data.uuid, BT_GATT_CHRC_WRITE | BT_GATT_CHRC_WRITE_WITHOUT_RESP,
			       BT_GATT_PERM_WRITE, NULL, write_data, NULL),
	BT_GATT_CHARACTERISTIC(&u_stat.uuid, BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY,
			       BT_GATT_PERM_READ, read_gval, NULL, &v_stat),
	BT_GATT_CCC(NULL, RW),
	BT_GATT_CHARACTERISTIC(&u_fcmd.uuid, BT_GATT_CHRC_WRITE, BT_GATT_PERM_WRITE,
			       NULL, write_fcmd, NULL),
	BT_GATT_CHARACTERISTIC(&u_fdata.uuid, BT_GATT_CHRC_READ | BT_GATT_CHRC_WRITE, RW,
			       read_gval, write_fdata, &v_fdata),
	BT_GATT_CHARACTERISTIC(&u_fstat.uuid, BT_GATT_CHRC_READ, BT_GATT_PERM_READ,
			       read_gval, NULL, &v_fstat),
	BT_GATT_CHARACTERISTIC(&u_fstor.uuid, BT_GATT_CHRC_READ, BT_GATT_PERM_READ,
			       read_gval, NULL, &v_fstor),
};
static struct bt_gatt_service gdfu_svc = BT_GATT_SERVICE(gdfu_attrs);

/* Value attributes of the notifying characteristics (declaration + 1). */
#define ATTR_DISC (&gdfu_attrs[10])
#define ATTR_STAT (&gdfu_attrs[17])

static void notify(const struct bt_gatt_attr *attr, const uint8_t *data, uint16_t len)
{
	if (g_conn) {
		(void)bt_gatt_notify(g_conn, attr, data, len);   /* -ENOTCONN / not subscribed: nothing to do */
	}
}

/* ---------------------------------------------------------------- helpers */
static inline void be16(uint8_t *p, uint16_t v) { p[0] = v >> 8; p[1] = v; }
static inline void be32(uint8_t *p, uint32_t v)
{
	p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v;
}
static inline uint32_t rbe32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
static inline uint32_t rle32(const uint8_t *p)
{
	return ((uint32_t)p[3] << 24) | ((uint32_t)p[2] << 16) | ((uint32_t)p[1] << 8) | p[0];
}

static void log_event(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(g_log[g_log_head], sizeof(g_log[0]), fmt, ap);
	va_end(ap);
	LOG_INF("%s", g_log[g_log_head]);
	g_log_head = (g_log_head + 1) % 3;
	if (g_log_n < 3) {
		g_log_n++;
	}
}

static const char *pkt_name(uint8_t t)
{
	switch (t) {
	case 2: return "START";
	case 4: return "DATA";
	case 5: return "ACK";
	case 6: return "NACK";
	case 8: return "FINISH";
	case 10: return "ABORT";
	case 12: return "TXPWR";
	default: return "?";
	}
}

static void set_state(uint8_t st, uint8_t err)
{
	g_state = st;
	g_err = err;
	g_status_dirty = true;
}

static uint8_t reported_state(void)
{
	return (g_state == ST_STREAMING && g_flow_busy) ? ST_BUSY : g_state;
}

static void publish_status(void)
{
	uint8_t b[10];

	b[0] = reported_state();
	be32(&b[1], g_accepted);
	be32(&b[5], g_confirmed);
	b[9] = g_err;
	gval_set(&v_stat, b, sizeof(b));
	notify(ATTR_STAT, b, sizeof(b));
	g_status_dirty = false;
}

static void write_radio_config(void)
{
	uint8_t b[18];

	b[0] = g_profile;
	be32(&b[1], gdfu_radio_profile_freq(g_profile));
	b[5] = g_tx_dbm;
	be32(&b[6], 80000u);
	be32(&b[10], 28000u);
	be32(&b[14], 187200u);
	gval_set(&v_rcfg, b, sizeof(b));
}

static uint64_t random_session(void)
{
	uint64_t v = 0;

	sys_rand_get(&v, sizeof(v));
	return v ? v : 1;
}

static void clear_queue(void)
{
	k_spinlock_key_t key = k_spin_lock(&g_q_lock);
	g_q_head = 0;
	g_q_count = 0;
	g_flow_busy = false;
	k_spin_unlock(&g_q_lock, key);
}

static void clear_transfer(void)
{
	clear_queue();
	g_streaming = false;
	g_session_open = false;
	g_finish_pending = false;
	g_session = 0;
	g_status_dirty = true;
}

/* ---------------------------------------------------------------- discovery */
static void on_beacon(const gdfu_frame_t *f, int8_t rssi)
{
	if (f->target_id == 0) {
		return;
	}
	uint8_t const board = f->length >= 1 ? f->payload[0] : 0;
	uint32_t const now = now_ms();

	for (uint8_t i = 0; i < g_ntargets; i++) {
		if (g_targets[i].id == f->target_id) {
			g_targets[i].profile = (uint8_t)f->profile;
			g_targets[i].rssi = rssi;
			g_targets[i].board = board;
			g_targets[i].seen = now;
			return;
		}
	}
	uint8_t slot = g_ntargets;
	if (g_ntargets < MAX_TARGETS) {
		g_ntargets++;
	} else {
		slot = 0;   /* full: replace the oldest */
		for (uint8_t i = 1; i < MAX_TARGETS; i++) {
			if (g_targets[i].seen < g_targets[slot].seen) {
				slot = i;
			}
		}
	}
	g_targets[slot] = (struct target){ f->target_id, (uint8_t)f->profile, rssi, board, now };
}

static void expire_targets(void)
{
	uint32_t const now = now_ms();
	uint8_t j = 0;

	for (uint8_t i = 0; i < g_ntargets; i++) {
		if (now - g_targets[i].seen < BEACON_TTL_MS) {
			g_targets[j++] = g_targets[i];
		}
	}
	g_ntargets = j;
}

static bool target_live(uint32_t id)
{
	expire_targets();
	for (uint8_t i = 0; i < g_ntargets; i++) {
		if (g_targets[i].id == id) {
			return true;
		}
	}
	return false;
}

static void publish_discovery(void)
{
	uint8_t b[1 + MAX_TARGETS * 9];
	uint32_t const now = now_ms();

	expire_targets();
	uint8_t const n = g_ntargets;
	b[0] = n;
	for (uint8_t i = 0; i < n; i++) {
		uint8_t *e = &b[1 + i * 8];
		be32(e, g_targets[i].id);
		e[4] = g_targets[i].profile;
		e[5] = (uint8_t)g_targets[i].rssi;
		uint32_t const left = BEACON_TTL_MS - (now - g_targets[i].seen);
		be16(&e[6], (uint16_t)((left + 999) / 1000));
	}
	for (uint8_t i = 0; i < n; i++) {
		b[1 + n * 8 + i] = g_targets[i].board;
	}
	uint16_t const len = 1 + n * 9;
	gval_set(&v_disc, b, len);
	notify(ATTR_DISC, b, len);
}

/* ---------------------------------------------------------------- display */
static const char *state_name(void)
{
	switch (reported_state()) {
	case ST_IDLE: return g_done_ok ? "DONE" : "IDLE";
	case ST_BUSY: return "BUSY";
	case ST_STREAMING: return "SENDING";
	default: return "ERROR";
	}
}

static void draw_screen(void)
{
#if IS_ENABLED(CONFIG_ZEPHCORE_UI_DISPLAY)
	char line[32];
	int const lh = mc_display_font_height() + 2;
	uint32_t const f = gdfu_radio_profile_freq(g_profile);

	mc_display_clear();
	if (g_log_n == 0) {
		mc_display_text(0, 0, "GDFU PROXY", true);
		snprintf(line, sizeof(line), "%u.%03u MHz %ddBm", (unsigned)(f / 1000000u),
			 (unsigned)((f / 1000u) % 1000u), g_tx_dbm);
		mc_display_text(0, lh, line, false);
		snprintf(line, sizeof(line), "App:%s %s", g_connected ? "on" : "--", state_name());
		mc_display_text(0, 2 * lh, line, false);
		snprintf(line, sizeof(line), "T:%u rx%u/%u/%u", g_ntargets, (unsigned)g_rx_pkts,
			 (unsigned)g_rx_frames, (unsigned)g_rx_beacons);
		mc_display_text(0, 3 * lh, line, false);
		mc_display_text(0, 4 * lh, "RESET = exit", false);
	} else {
		if (g_state == ST_ERROR) {
			snprintf(line, sizeof(line), "%s e%u", state_name(), g_err);
		} else if (g_total) {
			snprintf(line, sizeof(line), "%s %u%%", state_name(),
				 (unsigned)(g_done_ok ? 100 : (uint64_t)g_confirmed * 100 / g_total));
		} else {
			snprintf(line, sizeof(line), "%s", state_name());
		}
		mc_display_text(0, 0, line, true);
		snprintf(line, sizeof(line), "rx%u/%u/%u", (unsigned)g_rx_pkts,
			 (unsigned)g_rx_frames, (unsigned)g_rx_beacons);
		mc_display_text(0, lh, line, false);
		for (uint8_t i = 0; i < g_log_n; i++) {
			uint8_t const idx = (g_log_head + 3 - g_log_n + i) % 3;
			mc_display_text(0, (2 + i) * lh, g_log[idx], false);
		}
	}
	mc_display_finalize();
	mc_display_reset_auto_off();   /* the proxy screen stays on */
#endif
}

/* ---------------------------------------------------------------- RF */
static bool rx_frame(uint32_t timeout_ms)
{
	size_t len = 0;
	int8_t rssi = 0;

	if (!gdfu_radio_recv(g_rxbuf, sizeof(g_rxbuf), &len, &rssi, timeout_ms)) {
		return false;
	}
	g_rx_pkts++;
	if (!gdfu_frame_decode(g_rxbuf, len, &g_rxframe)) {
		return false;
	}
	g_rx_frames++;
	if (g_rxframe.type == GDFU_PKT_BEACON) {
		g_rx_beacons++;
		on_beacon(&g_rxframe, rssi);
	}
	return true;
}

enum { RF_TIMEOUT = 0, RF_ACK = 1, RF_ABORTED = -1000 };

/* Sends one frame and waits up to total_ms for its ACK/NACK, re-sending the
 * same frame (same sequence) every resend_ms; the target re-ACKs duplicates.
 * Returns RF_ACK, -nack_code, RF_TIMEOUT or RF_ABORTED. */
static int exchange(uint8_t type, uint32_t offset, const uint8_t *payload, uint16_t len,
		    uint32_t total_ms, uint32_t resend_ms, uint32_t *ack_offset, bool abortable)
{
	memset(&g_frame, 0, sizeof(g_frame));
	g_frame.type = (gdfu_packet_type_t)type;
	g_frame.profile = (gdfu_profile_id_t)g_profile;
	g_frame.target_id = g_target;
	g_frame.session_id = g_session;
	g_frame.sequence = g_seq;
	g_frame.offset = offset;
	g_frame.length = len;
	if (len) {
		memcpy(g_frame.payload, payload, len);
	}
	size_t n = 0;
	if (!gdfu_frame_encode(&g_frame, g_txbuf, sizeof(g_txbuf), &n)) {
		return -(int)E_MALFORMED;
	}

	/* Redraw only before transmitting: while waiting the radio stays in RX. */
	if (now_ms() - g_last_draw_ms >= 1000) {
		g_last_draw_ms = now_ms();
		draw_screen();
	}

	uint32_t const t0 = now_ms();
	uint8_t sends = 0;
	uint32_t next_tx = t0;

	while (now_ms() - t0 < total_ms) {
		if (abortable && g_abort_req) {
			return RF_ABORTED;
		}
		if ((int32_t)(now_ms() - next_tx) >= 0) {
			k_msleep(4);   /* turnaround: the target gets back into RX */
			bool const sent = gdfu_radio_send(g_txbuf, n, 200);
			sends++;
			if (type != GDFU_PKT_DATA || g_seq < 4 || (g_seq % 50) == 0 || !sent || sends > 2) {
				log_event("TX %s s%u%s%s", pkt_name(type), (unsigned)g_seq,
					  sends > 1 ? " re" : "", sent ? "" : " FAIL");
			}
			if (!sent) {
				return -(int)E_RADIO;
			}
			next_tx = now_ms() + resend_ms;
		}
		int32_t const until_tx = (int32_t)(next_tx - now_ms());
		uint32_t const left = total_ms - (now_ms() - t0);
		uint32_t win = left < 100 ? left : 100;
		if (until_tx > 0 && (uint32_t)until_tx < win) {
			win = until_tx;
		}
		if (win == 0) {
			win = 1;
		}
		if (!rx_frame(win)) {
			continue;
		}
		const gdfu_frame_t *r = &g_rxframe;
		if (r->type != GDFU_PKT_BEACON &&
		    (r->type != GDFU_PKT_ACK || type != GDFU_PKT_DATA || g_seq < 4)) {
			log_event("RX %s%s s%u o%u", pkt_name(r->type),
				  r->session_id == g_session ? "" : "!ses",
				  (unsigned)r->sequence, (unsigned)r->offset);
		}
		if (r->target_id != g_target || r->session_id != g_session || r->sequence != g_seq) {
			continue;
		}
		if (r->type == GDFU_PKT_ACK) {
			g_last_target_ms = now_ms();
			if (ack_offset) {
				*ack_offset = r->offset;
			}
			return RF_ACK;
		}
		if (r->type == GDFU_PKT_NACK) {
			g_last_target_ms = now_ms();
			return -(int)(r->offset ? r->offset : E_RETRY);
		}
	}
	log_event("%s timeout x%u", pkt_name(type), sends);
	return RF_TIMEOUT;
}

static void send_abort(uint8_t attempts)
{
	if (!g_session_open) {
		return;
	}
	g_seq++;
	for (uint8_t i = 0; i < attempts; i++) {
		if (exchange(GDFU_PKT_ABORT, 0, NULL, 0, ABORT_ACK_MS, ABORT_ACK_MS, NULL, false) ==
		    RF_ACK) {
			break;
		}
	}
}

static uint8_t err_from(int r)
{
	if (r < 0 && r > -256) {
		return (uint8_t)(-r);
	}
	return E_RETRY;
}

static void fail_session(uint8_t err)
{
	log_event("FAIL e%u at %u", err, (unsigned)g_confirmed);
	send_abort(1);
	clear_transfer();
	set_state(ST_ERROR, err);
}

/* ---------------------------------------------------------------- command chains */
static void do_start(const uint8_t *payload, uint16_t len)
{
	uint8_t start[16];

	if (g_target == 0 || !target_live(g_target)) {
		set_state(ST_ERROR, E_TARGET);
		return;
	}
	if (len > MAX_CHUNK) {
		set_state(ST_ERROR, E_MALFORMED);
		return;
	}
	g_log_n = 0;
	g_log_head = 0;
	log_event("START pl=%u", len);

	if (len == 16) {
		memcpy(start, payload, 16);
	} else {   /* no payload: application-only probe */
		memset(start, 0, sizeof(start));
		start[0] = 0x04;
	}
	g_total = rle32(&start[4]) + rle32(&start[8]) + rle32(&start[12]);

	clear_transfer();
	g_accepted = 0;
	g_confirmed = 0;
	g_done_ok = false;
	g_chain_running = true;
	set_state(ST_BUSY, 0);
	publish_status();

	g_session = random_session();
	g_seq = 0;
	int r = exchange(GDFU_PKT_START, 0, start, sizeof(start), START_TOTAL_MS, START_RESEND_MS,
			 NULL, true);
	if (r != RF_ACK) {
		g_chain_running = false;
		clear_transfer();
		set_state(r == RF_ABORTED ? ST_IDLE : ST_ERROR, r == RF_ABORTED ? 0 : err_from(r));
		return;
	}
	g_session_open = true;
	g_last_target_ms = now_ms();

	g_seq++;
	uint8_t const p = g_tx_dbm;
	r = exchange(GDFU_PKT_SET_TX_POWER, 0, &p, 1, TXPWR_TOTAL_MS, 1000, NULL, true);
	g_chain_running = false;
	if (r != RF_ACK) {
		if (r == RF_ABORTED) {
			send_abort(1);
			clear_transfer();
			set_state(ST_IDLE, 0);
			return;
		}
		fail_session(err_from(r));
		return;
	}
	g_streaming = true;
	set_state(ST_STREAMING, 0);
}

static void do_finish(void)
{
	g_finish_pending = false;
	g_chain_running = true;
	set_state(ST_BUSY, 0);
	publish_status();
	g_seq++;
	int const r = exchange(GDFU_PKT_FINISH, g_confirmed, NULL, 0, FINISH_TOTAL_MS, 1000, NULL,
			       true);
	g_chain_running = false;
	if (r == RF_ACK) {
		g_done_ok = true;
		clear_transfer();
		set_state(ST_IDLE, 0);
	} else if (r == RF_ABORTED) {
		send_abort(1);
		clear_transfer();
		set_state(ST_IDLE, 0);
	} else {
		fail_session(err_from(r));
	}
}

static void pump_data(void)
{
	static uint8_t payload[MAX_CHUNK + 4];

	if (g_q_count == 0) {
		return;
	}
	struct chunk *c = &g_q[g_q_head];
	uint16_t len = c->len;

	memcpy(payload, c->data, len);
	if (g_confirmed > 0) {   /* application bytes: word-aligned, pad with 0xFF */
		while (len & 3u) {
			payload[len++] = 0xFF;
		}
	}
	g_seq++;
	uint32_t ack = 0;
	int const r = exchange(GDFU_PKT_DATA, g_confirmed, payload, len, DATA_TOTAL_MS,
			       DATA_RESEND_MS, &ack, true);
	if (r == RF_ACK) {
		k_spinlock_key_t key = k_spin_lock(&g_q_lock);
		g_q_head = (g_q_head + 1) % QUEUE_CHUNKS;
		g_q_count--;
		g_flow_busy = false;
		k_spin_unlock(&g_q_lock, key);
		g_confirmed = ack;
		g_status_dirty = true;
	} else if (r != RF_ABORTED) {
		fail_session(err_from(r));
	}
}

static void handle_command(void)
{
	uint8_t const cmd = g_cmd_buf[0];
	const uint8_t *pl = &g_cmd_buf[1];
	uint16_t const pl_len = g_cmd_len ? g_cmd_len - 1 : 0;

	switch (cmd) {
	case CMD_SELECT:
		if (pl_len >= 4 && target_live(rbe32(pl))) {
			g_target = rbe32(pl);
			set_state(ST_IDLE, 0);
		} else {
			set_state(ST_ERROR, E_TARGET);
		}
		break;
	case CMD_START:
		if (g_streaming || g_session_open) {
			set_state(ST_BUSY, 0);
			break;
		}
		do_start(pl, pl_len);
		break;
	case CMD_FINISH:
		if (g_streaming) {
			g_finish_pending = true;   /* runs once the queue has drained */
		} else {
			set_state(ST_ERROR, E_SESSION);
		}
		break;
	case CMD_RESET_RADIO:
		clear_transfer();
		g_radio_reinit = true;
		set_state(ST_IDLE, 0);
		break;
	default:
		set_state(ST_ERROR, E_MALFORMED);
		break;
	}
}

/* ---------------------------------------------------------------- GATT writes (BT RX thread) */
static bool busy_for_config(void)
{
	return g_cmd_pending || g_chain_running || g_streaming || g_session_open;
}

static ssize_t write_cmd(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			 const void *buf, uint16_t len, uint16_t offset, uint8_t flags)
{
	const uint8_t *data = buf;

	if (len == 0) {
		return len;
	}
	g_last_app_ms = now_ms();
	if (data[0] == CMD_ABORT) {
		g_abort_req = true;
		return len;
	}
	if (g_cmd_pending || g_chain_running) {   /* one chain at a time */
		g_status_dirty = true;
		return len;
	}
	uint16_t const n = len > sizeof(g_cmd_buf) ? sizeof(g_cmd_buf) : len;
	memcpy(g_cmd_buf, data, n);
	g_cmd_len = n;
	g_cmd_pending = true;
	return len;
}

static ssize_t write_data(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			  const void *buf, uint16_t len, uint16_t offset, uint8_t flags)
{
	g_last_app_ms = now_ms();
	if (!g_streaming || len == 0 || len > MAX_CHUNK) {
		return len;   /* not forwarded before STREAMING */
	}
	k_spinlock_key_t key = k_spin_lock(&g_q_lock);
	if (g_q_count >= QUEUE_CHUNKS) {
		g_flow_busy = true;
	} else {
		struct chunk *c = &g_q[(g_q_head + g_q_count) % QUEUE_CHUNKS];
		memcpy(c->data, buf, len);
		c->len = len;
		g_q_count++;
		g_accepted += len;
	}
	k_spin_unlock(&g_q_lock, key);
	g_status_dirty = true;
	return len;
}

static ssize_t write_rcfg(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			  const void *buf, uint16_t len, uint16_t offset, uint8_t flags)
{
	const uint8_t *data = buf;

	if (len >= 1 && !busy_for_config() && data[0] >= 1 && data[0] <= 3 &&
	    (PROFILE_MASK & (1u << (data[0] - 1)))) {
		g_profile = data[0];
		g_radio_reinit = true;
	} else if (busy_for_config()) {
		g_status_dirty = true;
	}
	write_radio_config();   /* reads always show the effective value */
	return len;
}

static ssize_t write_txp(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			 const void *buf, uint16_t len, uint16_t offset, uint8_t flags)
{
	int8_t const v = len >= 1 ? ((const int8_t *)buf)[0] : 0;

	if (busy_for_config()) {
		g_status_dirty = true;
	} else if (v >= 10 && v <= 22) {
		g_tx_dbm = (uint8_t)v;
		g_radio_reinit = true;
	} else {
		set_state(ST_ERROR, E_TXP_RANGE);
	}
	gval_set(&v_txp, &g_tx_dbm, 1);
	write_radio_config();
	return len;
}

/* No package cache: the app streams the package over DATA_STREAM. */
static ssize_t write_fcmd(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			  const void *buf, uint16_t len, uint16_t offset, uint8_t flags)
{
	const uint8_t *data = buf;
	uint8_t st[10] = { 0 };

	st[1] = FE_NO_SPACE;
	if (len >= 1 && data[0] == 1) {   /* LIST_ENTRY: empty list */
		static const uint8_t none[5];
		st[1] = 0;
		gval_set(&v_fdata, none, sizeof(none));
	} else if (len == 0) {
		st[1] = FE_COMMAND;
	} else if (busy_for_config()) {
		st[1] = FE_BUSY;
	}
	gval_set(&v_fstat, st, sizeof(st));
	return len;
}

static ssize_t write_fdata(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			   const void *buf, uint16_t len, uint16_t offset, uint8_t flags)
{
	return len;
}

/* ---------------------------------------------------------------- connections */
static bool conn_is_proxy(struct bt_conn *conn)
{
	struct bt_conn_info info;

	return bt_conn_get_info(conn, &info) == 0 && info.id == g_bt_id;
}

static void proxy_connected(struct bt_conn *conn, uint8_t err)
{
	if (err || !conn_is_proxy(conn)) {
		return;
	}
	if (g_conn == NULL) {
		g_conn = bt_conn_ref(conn);
	}
	g_connected = true;
	g_last_app_ms = now_ms();
}

static void proxy_disconnected(struct bt_conn *conn, uint8_t reason)
{
	if (conn != g_conn) {
		return;
	}
	bt_conn_unref(g_conn);
	g_conn = NULL;
	g_connected = false;
	g_disconnect_req = true;
	g_adv_restart = true;
	g_last_app_ms = now_ms();
}

static struct bt_conn_cb proxy_conn_cb = {
	.connected = proxy_connected,
	.disconnected = proxy_disconnected,
};

static const struct bt_data adv_ad[] = {
	BT_DATA_BYTES(BT_DATA_FLAGS, (BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR)),
	BT_DATA_BYTES(BT_DATA_UUID128_ALL,
		      BT_UUID_128_ENCODE(0x7e4c2a10, 0x8b31, 0x4f9d, 0xa600, 0x000000000000ULL)),
};
static const struct bt_data adv_sd[] = {
	BT_DATA(BT_DATA_NAME_COMPLETE, "GFSK DFU PROXY", sizeof("GFSK DFU PROXY") - 1),
};

static int start_adv(void)
{
	const struct bt_le_adv_param p = {
		.id = g_bt_id,
		.options = BT_LE_ADV_OPT_CONN | BT_LE_ADV_OPT_USE_IDENTITY,
		.interval_min = 32,    /* 20 ms */
		.interval_max = 244,   /* 152.5 ms */
	};
	int err = bt_le_adv_start(&p, adv_ad, ARRAY_SIZE(adv_ad), adv_sd, ARRAY_SIZE(adv_sd));

	return err == -EALREADY ? 0 : err;
}

/* A second identity with its own static random address: phones cache a GATT
 * table per address, so the companion's cached table (NUS) must not be reused
 * for the proxy's service. */
static int proxy_identity(void)
{
	bt_addr_le_t ids[CONFIG_BT_ID_MAX];
	size_t count = ARRAY_SIZE(ids);

	bt_id_get(ids, &count);
	if (count >= 2) {
		return 1;
	}
	bt_addr_le_t addr = ids[0];
	addr.type = BT_ADDR_LE_RANDOM;
	addr.a.val[3] ^= 0x5A;
	addr.a.val[4] ^= 0xA5;
	addr.a.val[5] |= 0xC0;   /* static random: two top bits set */
	return bt_id_create(&addr, NULL);
}

static bool ble_begin(void)
{
	uint8_t ver[8] = { 1, 1, 0, 0, 0, 0, 0, 0 };   /* protocol 1, proxy 1.0.0 */
	uint8_t zero10[10] = { 0 };
	static const uint8_t none[5];
	int err;

	be16(&ver[4], PROFILE_MASK);
	be16(&ver[6], MAX_CHUNK);
	gval_set(&v_ver, ver, sizeof(ver));
	gval_set(&v_rel, (const uint8_t *)RELEASE_STR, sizeof(RELEASE_STR) - 1);
	write_radio_config();
	gval_set(&v_txp, &g_tx_dbm, 1);
	gval_set(&v_fstat, zero10, sizeof(zero10));
	gval_set(&v_fstor, zero10, sizeof(zero10));   /* no package cache */
	gval_set(&v_fdata, none, sizeof(none));
	gval_set(&v_disc, zero10, 1);
	publish_status();

	zephcore_ble_set_enabled(false);   /* the companion's advertising stays off */
	err = bt_enable(NULL);
	if (err) {
		LOG_ERR("bt_enable: %d", err);
		return false;
	}
#if defined(CONFIG_BT_SETTINGS)
	settings_load_subtree("bt");
#endif
	err = proxy_identity();
	if (err < 0) {
		LOG_ERR("bt_id_create: %d", err);
		return false;
	}
	g_bt_id = (uint8_t)err;
	bt_conn_cb_register(&proxy_conn_cb);
	err = bt_gatt_service_register(&gdfu_svc);
	if (err) {
		LOG_ERR("gatt register: %d", err);
		return false;
	}
	err = start_adv();
	if (err) {
		LOG_ERR("adv start: %d", err);
		return false;
	}
	return true;
}

/* ---------------------------------------------------------------- entry points */
bool gdfu_proxy_requested(void)
{
#ifdef PROXY_BTN_NODE
	static const struct gpio_dt_spec btn = GPIO_DT_SPEC_GET(PROXY_BTN_NODE, gpios);

	/* gpio-keys has configured the pin (pull, interrupt); only read it here. */
	if (!gpio_is_ready_dt(&btn)) {
		return false;
	}
#if PROXY_BTN_HELD
	return gpio_pin_get_dt(&btn) > 0;
#else
	for (int64_t t0 = k_uptime_get(); k_uptime_get() - t0 < PROXY_WINDOW_MS; k_msleep(10)) {
		if (gpio_pin_get_dt(&btn) > 0) {
			return true;
		}
	}
	return false;
#endif
#else
	return false;
#endif
}

void gdfu_proxy_run(void)
{
#if DT_NODE_EXISTS(DT_ALIAS(led0))
	static const struct gpio_dt_spec led = GPIO_DT_SPEC_GET(DT_ALIAS(led0), gpios);
	bool const has_led = gpio_is_ready_dt(&led) &&
			     gpio_pin_configure_dt(&led, GPIO_OUTPUT_INACTIVE) == 0;
#else
	bool const has_led = false;
#endif
	bool led_on = false;
	uint32_t last_pub = 0, last_led = 0;

	LOG_INF("GDFU proxy mode");
#if IS_ENABLED(CONFIG_ZEPHCORE_UI_DISPLAY)
	mc_display_on();
#endif
	bool const radio_ok = gdfu_radio_begin(g_profile, g_tx_dbm);
	bool const ble_ok = ble_begin();

	if (!radio_ok) {
		set_state(ST_ERROR, E_RADIO);
		log_event("radio init FAIL");
	}
	if (!ble_ok) {
		log_event("BLE init FAIL");
	}
	g_last_app_ms = now_ms();

	for (;;) {
		if (g_radio_reinit) {
			g_radio_reinit = false;
			if (!gdfu_radio_begin(g_profile, g_tx_dbm)) {
				set_state(ST_ERROR, E_RADIO);
			}
		}
		if (g_adv_restart) {
			g_adv_restart = false;
			if (start_adv() != 0) {
				g_adv_restart = true;   /* conn object not recycled yet */
			}
		}
		if (g_abort_req) {
			g_abort_req = false;
			g_cmd_pending = false;
			log_event("app ABORT");
			send_abort(1);
			clear_transfer();
			set_state(ST_IDLE, 0);
		}
		if (g_disconnect_req) {
			g_disconnect_req = false;
			g_cmd_pending = false;
			send_abort(MAX_RETRIES);
			clear_transfer();
			if (g_state != ST_ERROR) {
				set_state(ST_IDLE, 0);
			}
		}

		if (g_cmd_pending) {
			handle_command();
			g_cmd_pending = false;
		} else if (g_streaming) {
			if (g_q_count > 0) {
				pump_data();
			} else if (g_finish_pending) {
				do_finish();
			} else {
				k_msleep(2);
			}
			if (g_streaming && now_ms() - g_last_target_ms > SESSION_TIMEOUT) {
				fail_session(E_SESSION);
			}
		} else {
			rx_frame(50);   /* listen for beacons */
		}

		uint32_t const now = now_ms();
		if (g_status_dirty) {
			publish_status();
		}
		if (now - last_pub >= 1000) {
			last_pub = now;
			publish_discovery();
			draw_screen();
		}
		if (has_led && now - last_led >= (g_streaming ? 100u : 500u)) {
			last_led = now;
			led_on = !led_on;
#if DT_NODE_EXISTS(DT_ALIAS(led0))
			gpio_pin_set_dt(&led, led_on ? 1 : 0);
#endif
		}
		if (!g_connected && !g_streaming && now - g_last_app_ms > IDLE_RESET_MS) {
			sys_reboot(SYS_REBOOT_COLD);   /* back to the companion */
		}
	}
}

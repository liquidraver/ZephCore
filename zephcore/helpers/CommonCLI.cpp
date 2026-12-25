/*
 * SPDX-License-Identifier: MIT
 * CommonCLI - Common CLI command handlers for repeaters
 */

#include "CommonCLI.h"
#include "battery_curve.h"
#include "led_gate.h"
#include "buzzer_gate.h"
#include "pm_sleep_guard.h"
#include <helpers/ui/ui_task.h>
#if IS_ENABLED(CONFIG_ZEPHCORE_UI_DISPLAY)
#include <helpers/ui/display.h>
#endif
#include <helpers/MeshTimeSync.h>
#include <helpers/OffgridPolicy.h>
#include <helpers/LoopWakeStats.h>
extern "C" void power_diag_line(int n, char *out, size_t cap);  /* TEMPORARY: helpers/power_diag.c */
#include <helpers/time_sync.h>
#include <helpers/TxtDataHelpers.h>
#include <helpers/AdvertDataHelpers.h>
#include <adapters/board/ZephyrBoard.h>
#include <adapters/gps/ZephyrGPSManager.h>
#include <helpers/gps_cli_text.h>
#ifdef CONFIG_ZEPHCORE_RADIACODE
#include <adapters/sensors/ZephyrRadiacode.h>
#endif
#ifdef CONFIG_ZEPHCORE_LOW_BATTERY
#include <app/LowBattery.h>
#endif
#ifdef ZEPHCORE_COMPANION
#include <adapters/ble/ZephyrBLE.h>  /* ZEPHCORE_BLE_NAME_PREFIX */
#endif
#ifdef CONFIG_ZEPHCORE_GPS_GUARD
#include <helpers/gps_guard.h>
#endif
#include <zephyr/logging/log.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>
#include <time.h>

#if IS_ENABLED(CONFIG_ZEPHCORE_WIFI_OTA)
#include "wifi_ota.h"
#endif
#if defined(CONFIG_SOC_SERIES_NRF52)
#include <nrfx.h>
#endif
#if IS_ENABLED(CONFIG_ZEPHCORE_BLE_OTA)
#include "ble_ota.h"
#endif
#if IS_ENABLED(CONFIG_ZEPHCORE_GDFU)
#include "gdfu_target.h"
#endif

/* Radio parameter ranges come from NodePrefs.h so the CLI, the BLE companion
 * protocol and the prefs loader cannot drift apart. */

LOG_MODULE_REGISTER(zephcore_cli, CONFIG_ZEPHCORE_DATASTORE_LOG_LEVEL);

// Helper: robust atoi
static uint32_t _atoi(const char* sp) {
	uint32_t n = 0;
	while (*sp && *sp >= '0' && *sp <= '9') {
		n *= 10;
		n += (*sp++ - '0');
	}
	return n;
}

/* ---- "default" keyword + strict numeric parsing for the `set` path ----
 * atoi()/atof() fold any non-number to 0, which is "off" on several knobs.
 * Every `set` with a default takes the literal `default` and rejects
 * trailing garbage. */

/* The GPS guard's fence centre follows the configured position on a server;
 * a companion has none (its lat/lon follows the GPS), as upstream. */
static void gpsGuardReference(const NodePrefs* p) {
#if defined(CONFIG_ZEPHCORE_GPS_GUARD) && !defined(ZEPHCORE_COMPANION)
	gps_guard_set_reference(p->node_lat, p->node_lon);
#else
	ARG_UNUSED(p);
#endif
}

/* The defaults are read out of initNodePrefs() itself rather than restated as
 * constants here, so `set <x> default` cannot drift from what a factory-fresh
 * node actually boots with.  File-scope statics (not a function-local one) to
 * avoid emitting a __cxa_guard for the lazy init. */
static NodePrefs s_cli_defaults;
static bool s_cli_defaults_ready = false;

static const NodePrefs* cliDefaults() {
	if (!s_cli_defaults_ready) {
		initNodePrefs(&s_cli_defaults);
		s_cli_defaults_ready = true;
	}
	return &s_cli_defaults;
}

/* ---- leds.radio / leds.hb mode names ----------------------------------- */
/*
 * Which LEDs this board has, so the CLI can say when a setting it stored
 * does nothing here. Mirrors the aliases the drivers use: lora-tx-led or
 * lora-tx-pwm-led, led0 with an led1 fallback.
 */
#define CLI_HAS_RADIO_LED  (DT_NODE_EXISTS(DT_ALIAS(lora_tx_led)) || \
			     DT_NODE_EXISTS(DT_ALIAS(lora_tx_pwm_led)))
#define CLI_HAS_HB_LED     (DT_NODE_HAS_PROP(DT_ALIAS(led0), gpios) || \
			    DT_NODE_HAS_PROP(DT_ALIAS(led1), gpios))

struct CliModeName { const char* name; uint8_t val; };

static const CliModeName LEDS_RADIO_NAMES[] = {
	{ "tx",  LEDS_RADIO_TX  },
	{ "rx",  LEDS_RADIO_RX  },
	{ "all", LEDS_RADIO_ALL },
	{ "off", LEDS_RADIO_OFF },
};

static const CliModeName LEDS_HB_NAMES[] = {
	{ "all",    LEDS_HB_ALL    },
	{ "hb",     LEDS_HB_HB     },
	{ "unread", LEDS_HB_UNREAD },
	{ "off",    LEDS_HB_OFF    },
};

static const char* cliModeName(const CliModeName* tbl, size_t n, uint8_t v) {
	for (size_t i = 0; i < n; i++) {
		if (tbl[i].val == v) return tbl[i].name;
	}
	return "?";
}

/* Returns the mode value, or -1 if the argument matches nothing. "default"
 * resolves through cliDefaults() like every other setting. */
static int cliModeValue(const CliModeName* tbl, size_t n, const char* arg, uint8_t def_val);

static const char* cliSkipSpace(const char* s) {
	while (*s == ' ') s++;
	return s;
}

static bool cliIsDefault(const char* arg) {
	const char* s = cliSkipSpace(arg);
	if (strncmp(s, "default", 7) != 0) return false;
	return *cliSkipSpace(s + 7) == '\0';
}

static int cliModeValue(const CliModeName* tbl, size_t n, const char* arg, uint8_t def_val) {
	const char* s = cliSkipSpace(arg);
	if (cliIsDefault(s)) return (int)def_val;
	for (size_t i = 0; i < n; i++) {
		if (strcmp(s, tbl[i].name) == 0) return (int)tbl[i].val;
	}
	return -1;
}

/* Integer argument, or "default".  false = unparseable; the caller reports
 * usage rather than acting on a silently-zeroed value. */
static bool cliNum(const char* arg, long def_val, long* out) {
	const char* s = cliSkipSpace(arg);
	if (cliIsDefault(s)) { *out = def_val; return true; }
	char* end = NULL;
	long v = strtol(s, &end, 10);
	if (end == s || *cliSkipSpace(end) != '\0') return false;
	*out = v;
	return true;
}

/* Float argument, or "default".  NaN is rejected here so range checks in the
 * callers (every comparison against NaN is false) cannot pass it through. */
static bool cliDouble(const char* arg, double def_val, double* out) {
	const char* s = cliSkipSpace(arg);
	if (cliIsDefault(s)) { *out = def_val; return true; }
	char* end = NULL;
	double v = strtod(s, &end);
	if (end == s || *cliSkipSpace(end) != '\0') return false;
	if (v != v) return false;
	*out = v;
	return true;
}

static bool cliFloat(const char* arg, float def_val, float* out) {
	double v;
	if (!cliDouble(arg, def_val, &v)) return false;
	*out = (float)v;
	return true;
}

/* on / off / 1 / 0 / default -> 1 or 0; -1 when unrecognised.  Replaces the
 * hand-rolled copy of this ladder in a dozen setters, each of which accepted a
 * bare leading '0'/'1' and ignored whatever followed. */
static int cliOnOff(const char* arg, int def_val) {
	const char* s = cliSkipSpace(arg);
	if (cliIsDefault(s)) return def_val;
	if (strcmp(s, "on") == 0 || strcmp(s, "1") == 0) return 1;
	if (strcmp(s, "off") == 0 || strcmp(s, "0") == 0) return 0;
	return -1;
}

#ifdef CONFIG_ZEPHCORE_RADIACODE
/* `get rad`: the last read, then whether one is under way and the last
 * failure. It also starts a fresh read, as a telemetry request does.
 * LLD 10 (Radiacode). */
static void radAppend(char* reply, size_t* n, const char* fmt, ...) __attribute__((format(printf, 3, 4)));
static void radAppend(char* reply, size_t* n, const char* fmt, ...) {
	if (*n >= CLI_REPLY_SIZE) return;
	va_list ap;
	va_start(ap, fmt);
	int w = vsnprintf(reply + *n, CLI_REPLY_SIZE - *n, fmt, ap);
	va_end(ap);
	if (w > 0) *n += (size_t)w;
}

static void radCliStatus(char* reply) {
	size_t n = 0;
	struct radiacode_reading rd;
	bool queued = radiacode_request_read();
	if (!radiacode_is_enabled()) {
		radAppend(reply, &n, "> off");
	} else if (!radiacode_get(&rd)) {
		radAppend(reply, &n, "> on, no reading yet");
	} else {
		char dose[20], age[12];
		rc_format_dose_rate(dose, sizeof(dose), rd.rt.dose_usvh);
		gps_cli_duration(age, sizeof(age), (uint32_t)((k_uptime_get() - rd.at_ms) / 1000));
		radAppend(reply, &n, "> %s, %.0f cpm", dose, (double)(rd.rt.cps * 60.0f));
		if (rd.has_temp) radAppend(reply, &n, ", %.1fC", (double)rd.temp_c);
		if (rd.has_rare) {
			radAppend(reply, &n, ", bat %u%%, %.1f \xC2\xB5Sv", (unsigned)(rd.rare.charge_pct + 0.5f),
				  (double)rd.rare.dose_usv);
		}
		if (rd.rssi != RADIACODE_RSSI_NONE) radAppend(reply, &n, ", rssi %d", rd.rssi);
		radAppend(reply, &n, ", %s ago", age);
	}
	if (queued || radiacode_busy()) radAppend(reply, &n, ", reading");
	if (radiacode_last_error()[0]) radAppend(reply, &n, ", err: %s", radiacode_last_error());
}
#endif

#if IS_ENABLED(CONFIG_ZEPHCORE_MEM_STATS)
#include <zephyr/sys/iterable_sections.h>

struct mem_stats_walk {
	int want;
	int idx;
	char *reply;
};

static void memStatsThread(const struct k_thread *t, void *u)
{
	struct mem_stats_walk *w = (struct mem_stats_walk *)u;
	size_t unused = 0;

	if (w->idx++ != w->want) {
		return;
	}
	const char *name = k_thread_name_get((k_tid_t)t);
	size_t size = t->stack_info.size;

	if (k_thread_stack_space_get(t, &unused) != 0) {
		unused = 0;
	}
	snprintf(w->reply, CLI_REPLY_SIZE, "t %d %s prio=%d size=%u peak=%u free=%u", w->want,
		 (name && name[0]) ? name : "?", t->base.prio, (unsigned)size,
		 (unsigned)(size - unused), (unsigned)unused);
}

/* `get mem <n>`: one line per call -- threads first, then every k_heap. */
static void memStatsLine(int n, char *reply)
{
	struct mem_stats_walk w = { n, 0, reply };

	reply[0] = '\0';
	/* Unlocked: the callback scans a whole stack for its high-water mark,
	 * and k_thread_foreach() holds the thread-list spinlock (interrupts off)
	 * across it -- a few hundred us on nRF52, past the BLE controller's
	 * 150 us inter-frame deadline: an advertising event asserted
	 * (lll_adv.c "Radio ISR latency") and rebooted the node. */
	k_thread_foreach_unlocked(memStatsThread, &w);
	if (reply[0] != '\0') {
		return;
	}
	int h = w.idx;

	STRUCT_SECTION_FOREACH(k_heap, heap) {
		if (h++ != n) {
			continue;
		}
		struct sys_memory_stats st;

		sys_heap_runtime_stats_get(&heap->heap, &st);
		snprintf(reply, CLI_REPLY_SIZE, "h %d %p size=%u alloc=%u peak=%u", n, (void *)heap,
			 (unsigned)(st.allocated_bytes + st.free_bytes),
			 (unsigned)st.allocated_bytes, (unsigned)st.max_allocated_bytes);
		return;
	}
	snprintf(reply, CLI_REPLY_SIZE, "end");
}
#endif /* CONFIG_ZEPHCORE_MEM_STATS */

static bool isValidName(const char* n) {
	while (*n) {
		if (*n == '[' || *n == ']' || *n == '\\' || *n == ':' ||
		    *n == ',' || *n == '?' || *n == '*') return false;
		n++;
	}
	return true;
}

#define MIN_LOCAL_ADVERT_INTERVAL   60

void CommonCLI::savePrefs() {
	if (_prefs->advert_interval * 2 < MIN_LOCAL_ADVERT_INTERVAL) {
		_prefs->advert_interval = 0;  // turn off, now that device has been manually configured
	}
	_callbacks->savePrefs();
}

/* Drop everything the adaptive-CAD controller has learned: on `set
 * cad.reset` and on every change of preset.
 *
 * preset_pending = the new preset is in _prefs but the radio still runs the
 * old one until the reboot. applyCadPrefs() then stamps cad_base from the
 * preset being left, so the stamp is cleared again (0 = no anchor). */
void CommonCLI::resetCadState(bool preset_pending) {
	_prefs->cad_offset = cliDefaults()->cad_offset;
	_prefs->cad_base = 0;
	_callbacks->resetCadStats();
	_callbacks->applyCadPrefs();
	if (preset_pending) {
		_prefs->cad_base = 0;
	}
	savePrefs();
}

/* Own adverts carry the ZephCore FEAT2 tag (CONFIG_ZEPHCORE_ADVERT_TAG). */
static uint8_t encodeAdvert(AdvertDataBuilder &builder, uint8_t *app_data)
{
	ZC_TAG_ADVERT(builder);
	return builder.encodeTo(app_data);
}

uint8_t CommonCLI::buildAdvertData(uint8_t node_type, uint8_t* app_data) {
	if (_prefs->advert_loc_policy == ADVERT_LOC_NONE) {
		AdvertDataBuilder builder(node_type, _prefs->node_name);
		return encodeAdvert(builder, app_data);
	} else if (_prefs->advert_loc_policy == ADVERT_LOC_SHARE) {
		AdvertDataBuilder builder(node_type, _prefs->node_name,
					 _sensors->node_lat, _sensors->node_lon);
		return encodeAdvert(builder, app_data);
	} else {
		AdvertDataBuilder builder(node_type, _prefs->node_name,
					 _prefs->node_lat, _prefs->node_lon);
		return encodeAdvert(builder, app_data);
	}
}

/* How long past the initial delay we keep waiting for the transport to drain,
 * and how often we look.  The poll MUST re-schedule rather than sleep: this
 * handler runs on the system work queue, which is the same queue that drains
 * the BLE TX ring — blocking here would stall the very thing being waited on
 * and guarantee the timeout. */
#define REBOOT_TX_DRAIN_GRACE_MS 3000
#define REBOOT_TX_POLL_MS          20

void CommonCLI::rebootWorkHandler(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	CommonCLI *self = CONTAINER_OF(dwork, CommonCLI, _reboot_work);

	/* Hold the reset until the companion app has actually been told what
	 * happened — the CLI reply and, more importantly, the delivery-ack for the
	 * command that asked for this reboot.  Losing that ack is what makes the
	 * app resend the command, and a resend of "reboot" arrives after RAM has
	 * been zeroed, so the v-contact dedup ring cannot recognise it and the
	 * command runs a second time. */
	if (!self->_callbacks->transportTxIdle() &&
	    k_uptime_get() < self->_reboot_deadline_ms) {
		k_work_reschedule(&self->_reboot_work, K_MSEC(REBOOT_TX_POLL_MS));
		return;
	}

	switch (self->_pending_reboot) {
	case REBOOT_DFU:
		static_cast<mesh::ZephyrBoard*>(self->_board)->rebootToBootloader();
		break;
	case REBOOT_OTA:
		/* reply already sent; startOTAUpdate will reset */
		char dummy[80];
		self->_board->startOTAUpdate(self->_prefs->node_name, dummy);
		break;
	case REBOOT_POWEROFF:
		self->_board->powerOff();  // doesn't return
		break;
	case REBOOT_NORMAL:
	default:
		self->_board->reboot();
		break;
	}
}

void CommonCLI::scheduleReboot(uint8_t type)
{
	_pending_reboot = type;
	/* 2 second delay - enough for LoRa reply to be transmitted.  On a
	 * companion the handler then keeps deferring in REBOOT_TX_POLL_MS steps
	 * until the BLE/USB transport has drained, up to the grace below. */
	_reboot_deadline_ms = k_uptime_get() + 2000 + REBOOT_TX_DRAIN_GRACE_MS;
	k_work_schedule(&_reboot_work, K_SECONDS(2));
}

/* CLI commands are case-sensitive, matching upstream Arduino MeshCore. Do
 * not fold the input buffer: a value can be the second token (`password
 * <value>`). */
void CommonCLI::handleCommand(uint32_t sender_timestamp, const char* command, char* reply) {
	if (handleRadioCmd(sender_timestamp, command, reply)) {  // is a radio CLI command?
		return;
	}
	// hook for variant-specific CLI processing
	if (_board->handleCommand(command, sender_timestamp, reply)) {
		return;
	}

	if (strcmp(command, "start dfu") == 0) {
		/* Reboot into the chip's own firmware-update mode: the UF2 bootloader on
		 * nRF52, the ROM download mode on ESP32-S3. Other platforms have no
		 * bootloader this command can reach, so they must not reboot. */
#if defined(CONFIG_SOC_SERIES_ESP32S3)
		strcpy(reply, "OK - rebooting to ESP32 download mode");
		scheduleReboot(REBOOT_DFU);
#elif defined(CONFIG_SOC_SERIES_NRF52)
		strcpy(reply, "OK - rebooting to UF2 DFU");
		scheduleReboot(REBOOT_DFU);
#elif defined(CONFIG_SOC_FAMILY_ESPRESSIF_ESP32)
		strcpy(reply, "Err: no DFU mode here - esptool resets this chip itself");
#else
		strcpy(reply, "Err: no DFU bootloader on this chip - flash over SWD");
#endif
	} else if (strcmp(command, "start gdfu.proxy") == 0) {
		/* GDFU Companion Bootloader only: its 0xA8 entry is the proxy. */
		switch (static_cast<mesh::ZephyrBoard *>(_board)->gdfuBootloader()) {
		case mesh::ZephyrBoard::GDFU_BL_PROXY:
			strcpy(reply, "OK - rebooting to GDFU proxy");
			scheduleReboot(REBOOT_OTA);
			break;
		case mesh::ZephyrBoard::GDFU_BL_TARGET:
			strcpy(reply, "Err: GDFU target bootloader - use start ota");
			break;
		default:
			strcpy(reply, "Err: no GDFU Companion Bootloader");
			break;
		}
	} else if (memcmp(command, "start ota", 9) == 0) {
#if IS_ENABLED(CONFIG_ZEPHCORE_WIFI_OTA)
		/* ESP32: Start WiFi AP + HTTP OTA server (no reboot) */
		int ota_ret = wifi_ota_start(_prefs->node_name, _board->getManufacturerName());
		if (ota_ret == 0) {
			snprintf(reply, CLI_REPLY_SIZE, "Started: http://%s/update",
				 CONFIG_ZEPHCORE_OTA_AP_IP);
		} else if (ota_ret == -EALREADY) {
			strcpy(reply, "OTA already active");
		} else {
			snprintf(reply, CLI_REPLY_SIZE, "Error starting OTA: %d", ota_ret);
		}
#elif IS_ENABLED(CONFIG_ZEPHCORE_BLE_OTA)
		/* ESP32 companion: open the MCUmgr-over-BLE window (no reboot) */
		int ota_ret = ble_ota_start();
		if (ota_ret == 0) {
			snprintf(reply, CLI_REPLY_SIZE, "BLE OTA open for %u s",
				 (unsigned)CONFIG_ZEPHCORE_BLE_OTA_WINDOW_S);
		} else if (ota_ret == -EALREADY) {
			snprintf(reply, CLI_REPLY_SIZE, "BLE OTA already open (%u s left)",
				 (unsigned)ble_ota_remaining_s());
		} else {
			snprintf(reply, CLI_REPLY_SIZE, "Error starting BLE OTA: %d", ota_ret);
		}
#elif defined(CONFIG_SOC_SERIES_NRF52)
		/* nRF52: GPREGRET 0xA8 enters the Adafruit bootloader's BLE OTA DFU, or the
		 * GFSK radio DFU of the GDFU bootloader (https://github.com/jbrazio/gdfu-bootloader).
		 * GDFU gets the target ID it beacons, FICR DEVICEADDR[0], as the reply. */
		char bl_ver[32];
		if (_board->getBootloaderVersion(bl_ver, sizeof(bl_ver)) &&
		    strncmp(bl_ver, "gdfu-", 5) == 0) {
			sprintf(reply, "OK: 0x%08lx",
				 (unsigned long)NRF_FICR->DEVICEADDR[0]);
		} else {
			strcpy(reply, "OK - rebooting to BLE OTA DFU");
		}
		scheduleReboot(REBOOT_OTA);
#else
		/* No OTA path in this build: never reboot. */
		strcpy(reply, "Err: no OTA in this build - flash over USB");
#endif
	} else if (strcmp(command, "start gdfu") == 0) {
#if IS_ENABLED(CONFIG_ZEPHCORE_GDFU)
		/* The reply of nRF52's `start ota` with the GDFU bootloader */
		snprintf(reply, CLI_REPLY_SIZE, "OK: 0x%08lx", (unsigned long)gdfu_target_id());
		gdfu_target_request(_prefs->freq, _prefs->tx_power_dbm);
		scheduleReboot(REBOOT_NORMAL);
#else
		strcpy(reply, "Err: no GDFU target in this build");
#endif
	} else if (memcmp(command, "stop ota", 8) == 0) {
#if IS_ENABLED(CONFIG_ZEPHCORE_WIFI_OTA)
		if (wifi_ota_is_active()) {
			wifi_ota_stop();
			strcpy(reply, "OTA stopped");
		} else {
			strcpy(reply, "OTA not active");
		}
#elif IS_ENABLED(CONFIG_ZEPHCORE_BLE_OTA)
		strcpy(reply, ble_ota_stop() == 0 ? "BLE OTA closed" : "OTA not active");
#else
		strcpy(reply, "Not supported");
#endif
	} else if (memcmp(command, "poweroff", 8) == 0 || memcmp(command, "shutdown", 8) == 0) {
		/* Upstream calls powerOff() inline; deferred like reboot, so the reply
		 * and its delivery-ack leave first. */
		strcpy(reply, "OK - powering off");
		scheduleReboot(REBOOT_POWEROFF);
	} else if (memcmp(command, "reboot", 6) == 0) {
		strcpy(reply, "OK - rebooting");
		scheduleReboot(REBOOT_NORMAL);
	} else if (memcmp(command, "clkreboot", 9) == 0) {
		getRTCClock()->resetCurrentTime(1715770351);  // 15 May 2024, 8:50pm
		/* Deferred like every other reboot path: called inline this reset the
		 * board before the reply — and before any delivery-ack — could leave
		 * the TX queue. */
		strcpy(reply, "OK - clock reset, rebooting");
		scheduleReboot(REBOOT_NORMAL);
	} else if (memcmp(command, "advert.zerohop", 14) == 0) {
		_callbacks->sendSelfAdvertisement(1500, false);  // 0-hop (direct) advert
		strcpy(reply, "OK - zerohop advert sent");
	} else if (memcmp(command, "advert", 6) == 0) {
		_callbacks->sendSelfAdvertisement(1500, true);
		strcpy(reply, "OK - Advert sent");
	} else if (memcmp(command, "clock sync", 10) == 0) {
		uint32_t curr = getRTCClock()->getCurrentTime();
		uint32_t target = sender_timestamp + 1;
		if (sender_timestamp > curr || target >= FIRMWARE_BUILD_EPOCH) {
			getRTCClock()->setCurrentTime(target);
			time_sync_report(TIME_SYNC_CLI);
			MeshTimeSync* ts = _callbacks->getMeshTimeSync();
			if (ts) ts->noteManualSync((uint32_t)(k_uptime_get() / 1000));
			if (target < curr) {
				snprintf(reply, CLI_REPLY_SIZE, "OK - clock slewing back %u s",
					 (unsigned)(curr - target));
			} else {
				uint32_t now = getRTCClock()->getCurrentTime();
				time_t t = (time_t)now;
				struct tm *tm = gmtime(&t);
				snprintf(reply, CLI_REPLY_SIZE, "OK - clock set: %02d:%02d - %d/%d/%d UTC",
					 tm->tm_hour, tm->tm_min, tm->tm_mday, tm->tm_mon + 1, tm->tm_year + 1900);
			}
		} else {
			strcpy(reply, "ERR: clock cannot go before the build day");
		}
	} else if (memcmp(command, "clock", 5) == 0) {
		uint32_t now = getRTCClock()->getCurrentTime();
		time_t t = (time_t)now;
		struct tm *tm = gmtime(&t);
		snprintf(reply, CLI_REPLY_SIZE, "%02d:%02d - %d/%d/%d UTC",
			 tm->tm_hour, tm->tm_min, tm->tm_mday, tm->tm_mon + 1, tm->tm_year + 1900);
	} else if (memcmp(command, "time ", 5) == 0) {
		uint32_t secs = _atoi(&command[5]);
		uint32_t curr = getRTCClock()->getCurrentTime();
		if (secs > curr || secs >= FIRMWARE_BUILD_EPOCH) {
			getRTCClock()->setCurrentTime(secs);
			time_sync_report(TIME_SYNC_CLI);
			MeshTimeSync* ts = _callbacks->getMeshTimeSync();
			if (ts) ts->noteManualSync((uint32_t)(k_uptime_get() / 1000));
			if (secs < curr) {
				snprintf(reply, CLI_REPLY_SIZE, "OK - clock slewing back %u s",
					 (unsigned)(curr - secs));
			} else {
				time_t t = (time_t)secs;
				struct tm *tm = gmtime(&t);
				snprintf(reply, CLI_REPLY_SIZE, "OK - clock set: %02d:%02d - %d/%d/%d UTC",
					 tm->tm_hour, tm->tm_min, tm->tm_mday, tm->tm_mon + 1, tm->tm_year + 1900);
			}
		} else {
			strcpy(reply, "(ERR: clock cannot go before the build day)");
		}
#ifndef ZEPHCORE_COMPANION  /* no region map on a companion */
	} else if (_region_map && memcmp(command, "region", 6) == 0) {
		handleRegionCmdCopy(sender_timestamp, command, reply);
#endif
	} else if (memcmp(command, "neighbors", 9) == 0) {
		_callbacks->formatNeighborsReply(reply);
	} else if (memcmp(command, "neighbor.remove ", 16) == 0) {
		const char* hex = &command[16];
		uint8_t pubkey[PUB_KEY_SIZE];
		int hex_len = strlen(hex);
		if (hex_len > PUB_KEY_SIZE * 2) hex_len = PUB_KEY_SIZE * 2;
		int pubkey_len = hex_len / 2;
		if (mesh::Utils::fromHex(pubkey, pubkey_len, hex)) {
			_callbacks->removeNeighbor(pubkey, pubkey_len);
			strcpy(reply, "OK");
		} else {
			strcpy(reply, "ERR: bad pubkey");
		}
	} else if (memcmp(command, "tempradio ", 10) == 0) {
		snprintf(tmp, sizeof(tmp), "%.*s", (int)(sizeof(tmp) - 1), &command[10]);
		const char* parts[5];
		int num = mesh::Utils::parseTextParts(tmp, parts, 5);
		float freq = num > 0 ? strtof(parts[0], nullptr) : 0.0f;
		float bw = num > 1 ? strtof(parts[1], nullptr) : 0.0f;
		uint8_t sf = num > 2 ? atoi(parts[2]) : 0;
		uint8_t cr = num > 3 ? atoi(parts[3]) : 0;
		int temp_timeout_mins = num > 4 ? atoi(parts[4]) : 0;
		if (freq >= ZC_RADIO_FREQ_MIN_MHZ && freq <= ZC_RADIO_FREQ_MAX_MHZ && sf >= 5 && sf <= 12 &&
		    cr >= 5 && cr <= 8 && zcRadioBwValid(bw) && temp_timeout_mins > 0 &&
		    temp_timeout_mins <= ZC_TEMPRADIO_MAX_MINS) {
			_callbacks->applyTempRadioParams(freq, bw, sf, cr, temp_timeout_mins);
			snprintf(reply, CLI_REPLY_SIZE, "OK - temp params for %d mins", temp_timeout_mins);
		} else {
			snprintf(reply, CLI_REPLY_SIZE, "Error: freq 150-2500, bw %s (a LoRa bandwidth), sf 5-12, cr 5-8, timeout 1-%d", ZC_RADIO_BW_RANGE_STR, ZC_TEMPRADIO_MAX_MINS);
		}
	} else if (memcmp(command, "password ", 9) == 0) {
		if (command[9] == 0) {
			strcpy(reply, "Error: empty admin password");	/* would disable admin login by password */
		} else {
			char pw[sizeof(_prefs->password)];
			StrHelper::strzcpy(pw, &command[9], sizeof(pw));
			if (strcmp(pw, _prefs->guest_password) == 0 ||
			    (_prefs->ro_password[0] && strcmp(pw, _prefs->ro_password) == 0)) {
				strcpy(reply, "Error, must differ from guest and ro passwords");
			} else {
				strcpy(_prefs->password, pw);
				savePrefs();
				snprintf(reply, CLI_REPLY_SIZE, "password now: %s", _prefs->password);
			}
		}
	} else if (memcmp(command, "clear stats", 11) == 0) {
		_callbacks->clearStats();
		strcpy(reply, "(OK - stats reset)");
	/*
	 * GET commands
	 */
	} else if (memcmp(command, "get ", 4) == 0) {
		handleGetCmd(sender_timestamp, command, reply);
	/*
	 * SET commands
	 */
	} else if (memcmp(command, "set ", 4) == 0) {
		handleSetCmd(sender_timestamp, command, reply);
	} else if (sender_timestamp == 0 && strcmp(command, "erase") == 0) {
		bool s = _callbacks->formatFileSystem();
		if (s) {
			/* formatFileSystem() flattens the mounted NVS bonds partition,
			 * leaving stale in-RAM bond state.  Reboot (deferred so this
			 * reply transmits first) so NVS + the BT stack re-init cleanly. */
			snprintf(reply, CLI_REPLY_SIZE, "File system erase: OK - rebooting");
			scheduleReboot(REBOOT_NORMAL);
		} else {
			snprintf(reply, CLI_REPLY_SIZE, "File system erase: Err");
		}
	} else if (memcmp(command, "ver", 3) == 0) {
		snprintf(reply, CLI_REPLY_SIZE, "%s (Build: %s)", _callbacks->getFirmwareVer(), _callbacks->getBuildDate());
	} else if (memcmp(command, "board", 5) == 0) {
		snprintf(reply, CLI_REPLY_SIZE, "%s", _board->getManufacturerName());
	} else if (strcmp(command, "power") == 0) {
		const char* usb_state = _board->hasUsbPowerDetect()
					    ? (_board->isUsbPowered() ? "yes" : "no")
					    : "n/a";
		const char* solar_state = _board->hasSolarChargerDetect()
					      ? (_board->isSolarChargerActive() ? "yes" : "no")
					      : "n/a";
		snprintf(reply, 160, "batt:%u mV usb:%s solar_chg:%s ext:%s charger:%s",
			 (unsigned)_board->getBattMilliVolts(),
			 usb_state,
			 solar_state,
			 _board->isExternalPowered() ? "yes" : "no",
			 _board->isChargerActive() ? "yes" : "no");
	} else if (memcmp(command, "sensor get ", 11) == 0) {
		const char* key = command + 11;
		const char* val = _sensors->getSettingByKey(key);
		if (val != nullptr) {
			snprintf(reply, CLI_REPLY_SIZE, "> %s", val);
		} else {
			strcpy(reply, "null");
		}
	} else if (memcmp(command, "sensor set ", 11) == 0) {
		snprintf(tmp, sizeof(tmp), "%.*s", (int)(sizeof(tmp) - 1), &command[11]);
		const char* parts[2];
		int num = mesh::Utils::parseTextParts(tmp, parts, 2, ' ');
		const char* key = (num > 0) ? parts[0] : "";
		const char* value = (num > 1) ? parts[1] : "null";
		if (_sensors->setSettingValue(key, value)) {
			strcpy(reply, "ok");
		} else {
			strcpy(reply, "can't find custom var");
		}
	} else if (memcmp(command, "sensor list", 11) == 0) {
		char* dp = reply;
		int start = 0;
		int end = _sensors->getNumSettings();
		if (strlen(command) > 11) {
			start = _atoi(command + 12);
		}
		if (start < 0 || start >= end) {
			strcpy(reply, "no custom var");
		} else {
			/* As upstream 017db61c, but sized by replyCap(): entries that do
			 * not fit move to the next page, one oversized entry is truncated,
			 * and room is kept for the "... next:N" hint. */
			const int reply_max = (int)replyCap(sender_timestamp);
			const int next_reserve = 16;  // room for "... next:NNN"
			snprintf(dp, reply_max, "%d vars\n", end);
			dp = strchr(dp, 0);
			int i;
			for (i = start; i < end; i++) {
				const char* name = _sensors->getSettingName(i);
				const char* value = _sensors->getSettingValue(i);
				if (name == NULL) name = "?";
				if (value == NULL) value = "";
				int room = reply_max - next_reserve - (int)(dp - reply);
				int need = snprintf(NULL, 0, "%s=%s\n", name, value);
				if (need >= room && i > start) break;  // continue on the next page
				snprintf(dp, room, "%s=%s\n", name, value);
				dp = strchr(dp, 0);
				if (need >= room) { i++; break; }
			}
			if (i < end) {
				snprintf(dp, reply_max - (int)(dp - reply), "... next:%d", i);
			} else if (dp > reply && *(dp - 1) == '\n') {
				*(dp - 1) = 0;  // remove last CR
			}
		}
	} else if (memcmp(command, "gps", 3) == 0 && handleGpsCmd(sender_timestamp, command, reply)) {
		/* upstream's CommonGpsPrefs commands, see handleGpsCmd() */
	} else if (memcmp(command, "gps setloc", 10) == 0) {
		_prefs->node_lat = _sensors->node_lat;
		_prefs->node_lon = _sensors->node_lon;
		gpsGuardReference(_prefs);
		savePrefs();
		strcpy(reply, "OK");
	} else if (memcmp(command, "gps advert", 10) == 0) {
		if (strlen(command) == 10) {
			switch (_prefs->advert_loc_policy) {
				case ADVERT_LOC_NONE:  strcpy(reply, "> none"); break;
				case ADVERT_LOC_PREFS: strcpy(reply, "> prefs"); break;
				case ADVERT_LOC_SHARE: strcpy(reply, "> share"); break;
				default: strcpy(reply, "Error, invalid policy");
			}
		} else if (memcmp(command + 11, "none", 4) == 0) {
			_prefs->advert_loc_policy = ADVERT_LOC_NONE;
			savePrefs();
			strcpy(reply, "OK");
		} else if (memcmp(command + 11, "share", 5) == 0) {
			_prefs->advert_loc_policy = ADVERT_LOC_SHARE;
			savePrefs();
			strcpy(reply, "OK");
		} else if (memcmp(command + 11, "prefs", 5) == 0) {
			_prefs->advert_loc_policy = ADVERT_LOC_PREFS;
			savePrefs();
			strcpy(reply, "OK");
		} else {
			strcpy(reply, "Error, invalid policy");
		}
	} else if (memcmp(command, "powersaving on", 14) == 0) {
		/* Upstream's replies.  ESP32 light-sleep builds: allowed again
		 * once the console window closes (upstream ESP32 waits 2 min
		 * from boot).  nRF always idles in System ON, which is what
		 * upstream's nRF branch turns on, so it is simply stored. */
#if ZC_PM_LIGHT_SLEEP
		_prefs->powersaving_enabled = 1;
		savePrefs();
		zc_pm_set_powersaving(true);
		uint32_t win_s = zc_pm_console_window_remaining_ms() / 1000U;
		if (win_s > 0) {
			snprintf(reply, CLI_REPLY_SIZE, "on - After %u s (console window)",
				 (unsigned)win_s);
		} else {
			strcpy(reply, "on - Immediate effect");
		}
#elif defined(CONFIG_SOC_FAMILY_NORDIC_NRF)
		_prefs->powersaving_enabled = 1;
		savePrefs();
		strcpy(reply, "on - Immediate effect");
#else
		strcpy(reply, "Board not supported");
#endif
	} else if (memcmp(command, "powersaving off", 15) == 0) {
		_prefs->powersaving_enabled = 0;
		savePrefs();
		zc_pm_set_powersaving(false);
		strcpy(reply, "off");
	} else if (memcmp(command, "powersaving", 11) == 0) {
		strcpy(reply, _prefs->powersaving_enabled ? "on" : "off");
	} else if (memcmp(command, "log start", 9) == 0) {
		_callbacks->setLoggingOn(true);
		strcpy(reply, "   logging on");
	} else if (memcmp(command, "log stop", 8) == 0) {
		_callbacks->setLoggingOn(false);
		strcpy(reply, "   logging off");
	} else if (memcmp(command, "log erase", 9) == 0) {
		_callbacks->eraseLogFile();
		strcpy(reply, "   log erased");
	} else if (sender_timestamp == 0 && memcmp(command, "log", 3) == 0) {
		_callbacks->dumpLogFile();
		strcpy(reply, "   EOF");
	} else if (sender_timestamp == 0 && memcmp(command, "stats-packets", 13) == 0 &&
		   (command[13] == 0 || command[13] == ' ')) {
		_callbacks->formatPacketStatsReply(reply);
	} else if (sender_timestamp == 0 && memcmp(command, "stats-radio", 11) == 0 &&
		   (command[11] == 0 || command[11] == ' ')) {
		_callbacks->formatRadioStatsReply(reply);
	} else if (sender_timestamp == 0 && memcmp(command, "stats-core", 10) == 0 &&
		   (command[10] == 0 || command[10] == ' ')) {
		_callbacks->formatStatsReply(reply);
	} else {
		strcpy(reply, "Unknown command");
	}
}

/* Radio keys, first, as upstream's CommonRadioPrefs::handleCommand. The
 * branches keep their relative order: several match on a prefix (radio vs
 * radio.rxgain, freq vs freqerr). */
/* The GPS manager's state as the `gps` replies need it. */
static void gpsCliView(struct gps_cli_view* v) {
	struct gps_state_info gsi;
	struct gps_position pos;

	memset(v, 0, sizeof(*v));
	gps_get_state_info(&gsi);
	v->on = gps_is_enabled();
	v->activity = gsi.state == GPS_STATE_INFO_ACQUIRING ? GPS_CLI_ACTIVE
		    : gsi.state == GPS_STATE_INFO_STANDBY ? GPS_CLI_WAITING : GPS_CLI_INACTIVE;
	v->acq_s = gsi.acquiring_s;
	v->period_s = gps_get_poll_interval_sec();
	if (gps_get_last_known_position(&pos)) {
		int64_t age_ms = k_uptime_get() - pos.timestamp_ms;

		v->has_fix = true;
		v->sats = pos.satellites;
		v->fix_age_s = (uint32_t)(age_ms / 1000);
		/* Live: still acquiring and a fix in the last 2 s (1 Hz NMEA) */
		v->fix_live = gsi.state == GPS_STATE_INFO_ACQUIRING && age_ms <= 2000;
		v->lat = pos.latitude_ndeg / 1e9;
		v->lon = pos.longitude_ndeg / 1e9;
	}
}

/* Upstream's GPS commands (CommonGpsPrefs::handleCommand, upstream 6c9600e1
 * and after) over ZephyrGPSManager. `gps period` is the duty interval of
 * `set gps duty` (prefs gps_interval). False: not one of them. LLD 10. */
bool CommonCLI::handleGpsCmd(uint32_t sender_timestamp, const char* command, char* reply) {
	const size_t cap = replyCap(sender_timestamp);
	const bool found = _sensors->isGPSDetected();

	if (strcmp(command, "gps") == 0 || strcmp(command, "gps fix") == 0) {
		if (!found) {
			strcpy(reply, "Error, gps provider not found");
			return true;
		}
		struct gps_cli_view v;
		gpsCliView(&v);
		if (command[3] == '\0') {
			gps_cli_status(reply, cap, &v);
		} else {
			gps_cli_fix(reply, cap, &v);
		}
	} else if (memcmp(command, "gps once", 8) == 0) {  // before "gps on"
		/* `-s` is accepted: every validated fix sets the clock here. */
		switch (found ? gps_start_once() : GPS_ONCE_UNAVAILABLE) {
			case GPS_ONCE_FROM_OFF:   strcpy(reply, "OK - turning on and acquiring"); break;
			case GPS_ONCE_WOKEN:      strcpy(reply, "OK - waking gps"); break;
			case GPS_ONCE_ALREADY_ON: strcpy(reply, "OK - gps already on"); break;
			default:                  strcpy(reply, "Error, gps provider not found"); break;
		}
	} else if (memcmp(command, "gps on", 6) == 0 || memcmp(command, "gps off", 7) == 0) {
		const bool on = command[5] == 'n';
		if (_sensors->setSettingValue("gps", on ? "1" : "0")) {
			_prefs->gps_enabled = on ? 1 : 0;
			savePrefs();
			strcpy(reply, "OK");
		} else {
			strcpy(reply, "Error, gps toggle not found");
		}
	} else if (strcmp(command, "gps period") == 0) {
		uint32_t s = gps_get_poll_interval_sec();  // now-effective, as `get gps duty`
		if (s == 0) strcpy(reply, "> 0 (continuous)");
		else snprintf(reply, cap, "> %lu", (unsigned long)s);
	} else if (memcmp(command, "gps period ", 11) == 0) {
		uint32_t s;
		if (!gps_cli_parse_period(command + 11, &s)) {
			strcpy(reply, "Error, invalid gps period");
		} else if (!found) {
			strcpy(reply, "Error, gps provider not found");
		} else {
			/* As upstream: a period also turns the GPS on. Clamped as `set gps duty`. */
			_prefs->gps_interval = clampGpsInterval(s);
			gps_set_poll_interval_sec(_prefs->gps_interval);
			_sensors->setSettingValue("gps", "1");
			_prefs->gps_enabled = 1;
			savePrefs();
			strcpy(reply, "OK");
		}
	} else if (strcmp(command, "gps firstfix") == 0) {
		if (!found) {
			strcpy(reply, "Error, gps provider not found");
		} else {
			gps_cli_first_fix(reply, cap, gps_get_first_fix_timeout_sec());
		}
	} else if (memcmp(command, "gps firstfix ", 13) == 0) {
		uint32_t s;
		if (!found) {
			strcpy(reply, "Error, gps provider not found");
		} else if (!gps_cli_parse_period(command + 13, &s) || s > GPS_FIRST_FIX_TIMEOUT_MAX_SEC) {
			strcpy(reply, "Error, invalid first fix timeout");
		} else {
			gps_set_first_fix_timeout_sec(s);
			_prefs->gps_first_fix = (int32_t)s;
			savePrefs();
			strcpy(reply, "OK");
		}
	} else if (memcmp(command, "gps sync", 8) == 0) {
		/* No LocationProvider::syncTime(): a fresh fix sets the clock
		 * (gps_fix_callback in the mains). */
		if (!found) {
			strcpy(reply, "Error, gps provider not found");
		} else if (!gps_is_enabled()) {
			strcpy(reply, "Error, gps is off");
		} else {
			gps_request_fresh_fix();
			strcpy(reply, "OK");
		}
	} else if (strcmp(command, "gps fix_stats") == 0) {
		if (!found) {
			strcpy(reply, "Error, gps provider not found");
		} else {
			struct gps_fix_stats st;
			gps_get_fix_stats(&st);
			gps_cli_fix_stats(reply, cap, st.last_ttff_ms, st.max_ttff_ms,
					  st.consecutive_fixes, st.consecutive_misses);
		}
#ifdef CONFIG_ZEPHCORE_GPS_GUARD
	} else if (memcmp(command, "gps guard", 9) == 0 || memcmp(command, "gps fence", 9) == 0 ||
		   strcmp(command, "gps ref") == 0) {
		if (!found) {
			strcpy(reply, "Error, gps guard not supported");
		} else if (strcmp(command, "gps guard") == 0) {
			reply[0] = '>';
			reply[1] = ' ';
			gps_guard_format_status(reply + 2, cap - 2);
		} else if (strcmp(command, "gps guard on") == 0 || strcmp(command, "gps guard off") == 0) {
			const bool on = command[11] == 'n';
			gps_guard_set_enabled(on);
			_prefs->gps_guard = on ? 1 : 0;
			savePrefs();
			strcpy(reply, "OK");
		} else if (strcmp(command, "gps guard accept") == 0) {
			switch (gps_guard_accept()) {
				case 0:       strcpy(reply, "OK - clock set from GPS"); break;
				case -ENOENT: strcpy(reply, "Error, no time alert"); break;
				default:      strcpy(reply, "Error, no current trusted fix with the alerted time"); break;
			}
		} else if (strcmp(command, "gps fence") == 0) {
			snprintf(reply, cap, "> %lu", (unsigned long)gps_guard_get_fence());
		} else if (memcmp(command, "gps fence ", 10) == 0) {
			char* end;
			unsigned long metres = strtoul(command + 10, &end, 10);
			if (command[10] < '0' || command[10] > '9' || *end != '\0' ||
			    metres > GPS_GUARD_FENCE_MAX_M) {
				strcpy(reply, "Error, invalid fence");
			} else {
				gps_guard_set_fence((uint32_t)metres);
				_prefs->gps_fence = (int32_t)metres;
				savePrefs();
				strcpy(reply, "OK");
			}
		} else if (strcmp(command, "gps ref") == 0) {
			double lat, lon;
			gps_guard_get_reference(&lat, &lon);
			snprintf(reply, cap, "> %.6f, %.6f", lat, lon);
		} else {
			return false;
		}
#endif
	} else if (strcmp(command, "gps diag") == 0) {
		/* Upstream asks the LocationProvider; here the GPS manager formats
		 * the fields it has (see gps_format_diagnostics). */
		if (!found) {
			strcpy(reply, "Error, gps provider not found");
		} else {
			int n = snprintf(reply, cap, "> req:%u ", gps_is_enabled() ? 1U : 0U);
			if (n > 0 && (size_t)n < cap) {
				gps_format_diagnostics(reply + n, cap - n);
			}
		}
	} else {
		return false;
	}
	return true;
}

bool CommonCLI::handleRadioCmd(uint32_t sender_timestamp, const char* command, char* reply) {
	if (memcmp(command, "get ", 4) == 0) {
		const char* config = &command[4];
		if (memcmp(config, "dutycycle", 9) == 0) {
			float dc = 100.0f / (_prefs->airtime_factor + 1.0f);
			int dc_int = (int)dc;
			int dc_frac = (int)((dc - dc_int) * 10.0f + 0.5f);
			snprintf(reply, CLI_REPLY_SIZE, "> %d.%d%%", dc_int, dc_frac);
		} else if (memcmp(config, "af", 2) == 0) {
			snprintf(reply, CLI_REPLY_SIZE, "> %.2f", (double)_prefs->airtime_factor);
		} else if (memcmp(config, "int.thresh", 10) == 0) {
			snprintf(reply, CLI_REPLY_SIZE, "> %u", (uint32_t)_prefs->interference_threshold);
		} else if (memcmp(config, "agc.reset.interval", 18) == 0) {
			strcpy(reply, "Removed - AGC reset not needed");
		} else if (memcmp(config, "multi.acks", 10) == 0) {
			snprintf(reply, CLI_REPLY_SIZE, "> %u", (uint32_t)_prefs->multi_acks);
		} else if (memcmp(config, "radio.fem.rxgain", 16) == 0) {
			/* on/off, not 0/1 -- MeshCore apps parse this as a boolean word. */
			snprintf(reply, CLI_REPLY_SIZE, "> %s", _prefs->fem_rxgain ? "on" : "off");
		} else if (memcmp(config, "radio.rxgain", 12) == 0) {
			snprintf(reply, CLI_REPLY_SIZE, "> %s", _prefs->rx_boost ? "on" : "off");
		} else if (memcmp(config, "radio", 5) == 0) {
			/* Arduino renders bw with a trailing-zero-stripped formatter, so
			 * 250 kHz prints as "250", not "250.0".  Match it. */
			char bw[16];
			snprintf(bw, sizeof(bw), "%.3f", (double)_prefs->bw);
			StrHelper::stripTrailingZeros(bw);
			snprintf(reply, CLI_REPLY_SIZE, "> %.3f,%s,%u,%u",
			       (double)_prefs->freq, bw,
			       (uint32_t)_prefs->sf, (uint32_t)_prefs->cr);
		} else if (memcmp(config, "rxdelay", 7) == 0) {
			snprintf(reply, CLI_REPLY_SIZE, "> adaptive (rxdelay deprecated)");
		} else if (memcmp(config, "txdelay", 7) == 0) {
			float est = _callbacks->getContentionEstimate();
			snprintf(reply, CLI_REPLY_SIZE, "> slots (est=%.1f win=%u)",
				 (double)est, (unsigned)_callbacks->getLbtWindowSlots());
		} else if (memcmp(config, "direct.txdelay", 14) == 0) {
			snprintf(reply, CLI_REPLY_SIZE, "> adaptive (direct.txdelay deprecated)");
		} else if (memcmp(config, "path.hash.mode", 14) == 0) {
			snprintf(reply, CLI_REPLY_SIZE, "> %d", (uint32_t)_prefs->path_hash_mode);
		} else if (strcmp(config, "tx") == 0) {
			/* Plain number, matching upstream Arduino MeshCore's "> %d". */
			snprintf(reply, CLI_REPLY_SIZE, "> %d", (int)_prefs->tx_power_dbm);
		} else if (memcmp(config, "freqerr", 7) == 0) {
			/* MUST stay above "freq", a 4-char prefix match that would swallow this
			 * one. Carrier frequency error of received packets, LR2021 only;
			 * diagnostic. */
			int n = snprintf(reply, CLI_REPLY_SIZE, "> ");
			if (_callbacks->formatFreqErrorStatus(reply + n,
							      CLI_REPLY_SIZE - n) == 0) {
				strcpy(reply, "not available");
			}
		} else if (memcmp(config, "freq", 4) == 0) {
			snprintf(reply, CLI_REPLY_SIZE, "> %.3f", (double)_prefs->freq);
		} else {
			return false;
		}
		return true;
	}
	if (memcmp(command, "set ", 4) == 0) {
		const char* config = &command[4];
		if (memcmp(config, "dutycycle ", 10) == 0) {
			/* Floor is 10%, not Arduino's 1%: airtime_factor is clamped to 0..9, so
			 * a lower duty cycle would not survive a reload. */
			float dc;
			if (!cliFloat(&config[10], 100.0f / (cliDefaults()->airtime_factor + 1.0f), &dc)) {
				strcpy(reply, "ERROR: dutycycle must be 10-100, or default");
			} else if (dc < 10 || dc > 100) {
				strcpy(reply, "ERROR: dutycycle must be 10-100");
			} else {
				_prefs->airtime_factor = (100.0f / dc) - 1.0f;
				savePrefs();
				float actual = 100.0f / (_prefs->airtime_factor + 1.0f);
				int a_int = (int)actual;
				int a_frac = (int)((actual - a_int) * 10.0f + 0.5f);
				snprintf(reply, CLI_REPLY_SIZE, "OK - %d.%d%%", a_int, a_frac);
			}
		} else if (memcmp(config, "af ", 3) == 0) {
			/* Range-checked (upstream f722794e), and not only for tidiness:
			 * every role computes its duty cycle as 100/(af+1), so af=-1 is a
			 * live divide-by-zero and af<-1 yields a negative percentage that
			 * wraps through uint8_t.  sanitizeNodePrefs() bounds the field to
			 * 0..9 but only on load, so an out-of-range value set at runtime
			 * is in force until the next reboot. */
			float af;
			if (!cliFloat(&config[3], cliDefaults()->airtime_factor, &af)) {
				strcpy(reply, "Error: expected a number or default");
			} else if (af < 0.0f || af > ZC_AIRTIME_FACTOR_MAX) {
				strcpy(reply, "Error: af must be 0-9");
			} else {
				_prefs->airtime_factor = af;
				savePrefs();
				strcpy(reply, "OK");
			}
		} else if (memcmp(config, "int.thresh ", 11) == 0) {
			/* Companion runtime never reads this (getInterferenceThreshold is
			 * only overridden in Repeater/RoomServer) — reject instead of a
			 * false OK. */
			if (strcmp(_callbacks->getRole(), "companion") == 0) {
				strcpy(reply, "Error: not supported on companion");
			} else {
				long v;
				if (!cliNum(&config[11], cliDefaults()->interference_threshold, &v) || v < 0 || v > 255) {
					strcpy(reply, "Error: range 0-255, or default");
				} else {
					_prefs->interference_threshold = (uint8_t)v;
					savePrefs();
					strcpy(reply, "OK");
				}
			}
		} else if (memcmp(config, "agc.reset.interval ", 19) == 0) {
			/* Removed. The prefs byte is kept for the legacy on-disk layout. */
			strcpy(reply, "Removed - AGC reset not needed");
		} else if (memcmp(config, "multi.acks ", 11) == 0) {
			long val;
			if (cliNum(&config[11], cliDefaults()->multi_acks, &val) &&
			    (val == 0 || val == 1)) {
				_prefs->multi_acks = (uint8_t)val;
				savePrefs();
				strcpy(reply, "OK");
			} else {
				strcpy(reply, "Error: must be 0, 1 or default");
			}
		} else if (memcmp(config, "radio ", 6) == 0) {
			snprintf(tmp, sizeof(tmp), "%.*s", (int)(sizeof(tmp) - 1), &config[6]);
			const char* parts[4];
			int num = mesh::Utils::parseTextParts(tmp, parts, 4);
			/* "set radio default" restores all four together — they are one
			 * interop-critical set and resetting them piecemeal can leave a
			 * node on a combination no other node uses. */
			bool want_def = (num == 1 && cliIsDefault(parts[0]));
			float freq = want_def ? cliDefaults()->freq : (num > 0 ? strtof(parts[0], nullptr) : 0.0f);
			float bw = want_def ? cliDefaults()->bw : (num > 1 ? strtof(parts[1], nullptr) : 0.0f);
			uint8_t sf = want_def ? cliDefaults()->sf : (num > 2 ? (uint8_t)atoi(parts[2]) : 0);
			uint8_t cr = want_def ? cliDefaults()->cr : (num > 3 ? (uint8_t)atoi(parts[3]) : 0);
			if (freq >= ZC_RADIO_FREQ_MIN_MHZ && freq <= ZC_RADIO_FREQ_MAX_MHZ && sf >= 5 && sf <= 12 &&
			    cr >= 5 && cr <= 8 && zcRadioBwValid(bw)) {
				/* Snapshot old params, then mutate _prefs and save so later
				 * savePrefs() calls (set af, set name, ...) don't clobber
				 * the new values with stale RAM. Freeze the running radio on
				 * the old params via override so the on-air config doesn't
				 * change until reboot. */
				float   old_freq = _prefs->freq;
				float   old_bw   = _prefs->bw;
				uint8_t old_sf   = _prefs->sf;
				uint8_t old_cr   = _prefs->cr;
				_prefs->freq = freq;
				_prefs->bw   = bw;
				_prefs->sf   = sf;
				_prefs->cr   = cr;
				mesh::offgridFreqEdited(*_prefs);
				_callbacks->savePrefs();
				_callbacks->freezeRadioParams(old_freq, old_bw, old_sf, old_cr);
				/* Anything that moves the channel or the detPeak base table
				 * invalidates the learned CAD offset and every statistic
				 * behind it — see resetCadState().  Coding rate does neither
				 * (it changes airtime, not the threshold or the band), so a
				 * cr-only edit keeps a converged offset. */
				if (freq != old_freq || bw != old_bw || sf != old_sf) {
					resetCadState(true);
					strcpy(reply, "OK - reboot to apply (CAD reset)");
				} else {
					strcpy(reply, "OK - reboot to apply");
				}
			} else {
				strcpy(reply, "Error: freq 150-2500, bw 7-500 (a LoRa bandwidth), sf 5-12, cr 5-8, or default");
			}
		} else if (memcmp(config, "rxdelay ", 8) == 0) {
			_prefs->rx_delay_base = cliIsDefault(&config[8]) ? cliDefaults()->rx_delay_base
															 : (float)atof(&config[8]);
			savePrefs();
			strcpy(reply, "OK (ignored: rxdelay is now adaptive)");
		} else if (memcmp(config, "txdelay ", 8) == 0) {
			_prefs->tx_delay_factor = cliIsDefault(&config[8]) ? cliDefaults()->tx_delay_factor
															   : (float)atof(&config[8]);
			savePrefs();
			strcpy(reply, "OK (ignored: txdelay is now adaptive)");
		} else if (memcmp(config, "direct.txdelay ", 15) == 0) {
			_prefs->direct_tx_delay_factor = cliIsDefault(&config[15])
											 ? cliDefaults()->direct_tx_delay_factor
											 : (float)atof(&config[15]);
			savePrefs();
			strcpy(reply, "OK (ignored: direct.txdelay is now adaptive)");
		} else if (memcmp(config, "path.hash.mode ", 15) == 0) {
			config += 15;
			long mode;
			if (cliNum(config, cliDefaults()->path_hash_mode, &mode) &&
			    mode >= 0 && mode < 3) {
				_prefs->path_hash_mode = (uint8_t)mode;
				savePrefs();
				strcpy(reply, "OK");
			} else {
				strcpy(reply, "Error, must be 0, 1, 2 or default");
			}
		} else if (memcmp(config, "tx ", 3) == 0) {
			long parsed;
			int max_tx = 30;
#ifdef CONFIG_ZEPHCORE_MAX_TX_POWER_DBM
			max_tx = CONFIG_ZEPHCORE_MAX_TX_POWER_DBM;
#endif
			if (!cliNum(&config[3], cliDefaults()->tx_power_dbm, &parsed) ||
			    parsed < -9 || parsed > max_tx) {
				snprintf(reply, CLI_REPLY_SIZE, "Error: range -9 to %d dBm, or default", max_tx);
			} else {
				_prefs->tx_power_dbm = (int8_t)parsed;
				savePrefs();
				_callbacks->setTxPower(_prefs->tx_power_dbm);
				snprintf(reply, CLI_REPLY_SIZE, "OK - tx power=%d dBm",
					 (int)_prefs->tx_power_dbm);
			}
		} else if (sender_timestamp == 0 && memcmp(config, "freq ", 5) == 0) {
			float f;
			if (cliFloat(&config[5], cliDefaults()->freq, &f) &&
			    f >= 150.0f && f <= 2500.0f) {
				float old_freq = _prefs->freq;
				_prefs->freq = f;
				mesh::offgridFreqEdited(*_prefs);
				savePrefs();
				/* Keep _prefs->freq = f in RAM so a later savePrefs() (from any
				 * other "set" command before reboot) can't rewrite the old freq
				 * back; freeze the running radio on the old freq until reboot,
				 * mirroring the "set radio" handler above. */
				_callbacks->freezeRadioParams(old_freq, _prefs->bw, _prefs->sf, _prefs->cr);
				/* New channel, new interference: the offset and the statistics
				 * behind it were learned somewhere else.  See resetCadState(). */
				if (f != old_freq) {
					resetCadState(true);
					strcpy(reply, "OK - reboot to apply (CAD reset)");
				} else {
					strcpy(reply, "OK - reboot to apply");
				}
			} else {
				strcpy(reply, "Error: range 150-2500 MHz, or default");
			}
		} else if (memcmp(config, "radio.fem.rxgain ", 17) == 0) {
			int val = cliOnOff(&config[17], cliDefaults()->fem_rxgain);
			if (val == 0 || val == 1) {
				/* Same shape as radio.rxgain: always save, then apply live and
				 * report when the radio driver has no FEM gate. */
				_prefs->fem_rxgain = (uint8_t)val;
				savePrefs();
				if (_callbacks->setFemRxGain(val == 1)) {
					snprintf(reply, CLI_REPLY_SIZE, "OK - radio.fem.rxgain=%d", _prefs->fem_rxgain);
				} else {
					strcpy(reply, "Error: unsupported");
				}
			} else {
				strcpy(reply, "Error: must be 0, 1, on, or off");
			}
		} else if (memcmp(config, "radio.rxgain ", 13) == 0) {
			int val = cliOnOff(&config[13], cliDefaults()->rx_boost);
			if (val == 0 || val == 1) {
				/* Always save (upstream f3d4d8cd), then apply live and
				 * report when the radio has no RX boost feature. */
				_prefs->rx_boost = (uint8_t)val;
				savePrefs();
				if (_callbacks->setRxBoostedGain(val == 1)) {
					snprintf(reply, CLI_REPLY_SIZE, "OK - radio.rxgain=%d", _prefs->rx_boost);
				} else {
					strcpy(reply, "Error: unsupported");
				}
			} else {
				strcpy(reply, "Error: must be 0, 1, on, or off");
			}
		} else {
			return false;
		}
		return true;
	}
	return false;
}

void CommonCLI::handleGetCmd(uint32_t sender_timestamp, const char* command, char* reply) {
	const char* config = &command[4];
	if (strcmp(config, "pm") == 0) {
		if (zc_pm_format_stats(reply, CLI_REPLY_SIZE) == 0) {
			strcpy(reply, "Error: no light sleep on this build");
		}
		return;
	}
	/* MUST stay above the "leds" branch: that one compares only the first
	 * four characters, so "leds.radio"/"leds.hb"/"leds.brightness" all
	 * match it and would otherwise return the master switch instead. */
	if (memcmp(config, "leds.radio", 10) == 0) {
		snprintf(reply, CLI_REPLY_SIZE, "> %s%s",
			 cliModeName(LEDS_RADIO_NAMES, 4, _prefs->leds_radio_mode),
			 CLI_HAS_RADIO_LED ? "" : " (no radio LED on this board)");
	} else if (memcmp(config, "leds.hb", 7) == 0) {
		snprintf(reply, CLI_REPLY_SIZE, "> %s%s",
			 cliModeName(LEDS_HB_NAMES, 4, _prefs->leds_hb_mode),
			 CLI_HAS_HB_LED ? "" : " (no heartbeat LED on this board)");
	} else if (memcmp(config, "leds.brightness", 15) == 0) {
		snprintf(reply, CLI_REPLY_SIZE, "> %u%%", (unsigned)_prefs->led_brightness);
	} else if (memcmp(config, "leds", 4) == 0) {
		snprintf(reply, CLI_REPLY_SIZE, "> %s", _prefs->leds_disabled ? "off" : "on");
#ifndef ZEPHCORE_REPEATER
	} else if (memcmp(config, "buzzer", 6) == 0) {
		uint8_t mode = zephcore_buzzer_mode_from_prefs(_prefs->buzzer_quiet);
		snprintf(reply, CLI_REPLY_SIZE, "> %u (%s)", mode,
			 zephcore_buzzer_mode_name(mode));
#endif
#ifdef CONFIG_ZEPHCORE_ROLE_ROOM_SERVER
	/* Room server only: nothing else reads allow_read_only. The pref itself
	 * stays for the legacy on-disk layout. */
	} else if (memcmp(config, "allow.read.only", 15) == 0) {
		snprintf(reply, CLI_REPLY_SIZE, "> %s", _prefs->allow_read_only ? "on" : "off");
#endif
#if defined(CONFIG_ZEPHCORE_ROLE_REPEATER) || defined(CONFIG_ZEPHCORE_ROLE_FORWARDER)
	/* Repeater and forwarder: nothing else forwards floods. */
#ifdef CONFIG_ZEPHCORE_LOW_BATTERY
	} else if (strcmp(config, "lowbatt") == 0) {
		snprintf(reply, CLI_REPLY_SIZE, "> %s, eco %u sleep %u resume %u mV, now %u mV%s",
			 _prefs->lowbatt_on ? "on" : "off", _prefs->lowbatt_eco_mv,
			 _prefs->lowbatt_sleep_mv, _prefs->lowbatt_resume_mv,
			 _board->getBattMilliVolts(), low_battery_auto_eco() ? ", eco" : "");
	} else if (strcmp(config, "eco") == 0) {
		snprintf(reply, CLI_REPLY_SIZE, "> %s", _prefs->eco_on ? "on" :
			 low_battery_auto_eco() ? "on (low battery)" : "off");
#endif
	} else if (memcmp(config, "twin.guard", 10) == 0) {
		snprintf(reply, CLI_REPLY_SIZE, "> %s, %u refused", _prefs->twin_guard ? "on" : "off",
			 (unsigned)_callbacks->getTwinsRefused());
#endif
#ifdef CONFIG_ZEPHCORE_RADIACODE
	} else if (strcmp(config, "rad duty") == 0) {
		if (_prefs->rad_duty == 0) strcpy(reply, "> 0 (on request)");
		else snprintf(reply, CLI_REPLY_SIZE, "> %lu", (unsigned long)_prefs->rad_duty);
	} else if (strcmp(config, "rad") == 0) {
		radCliStatus(reply);
#endif
	} else if (memcmp(config, "flood.advert.interval", 21) == 0) {
		snprintf(reply, CLI_REPLY_SIZE, "> %u", (uint32_t)_prefs->flood_advert_interval);
	} else if (memcmp(config, "advert.interval", 15) == 0) {
		snprintf(reply, CLI_REPLY_SIZE, "> %u", ((uint32_t)_prefs->advert_interval) * 2);
	} else if (memcmp(config, "advert.loc", 10) == 0) {
		switch (_prefs->advert_loc_policy) {
			case ADVERT_LOC_NONE:  strcpy(reply, "> none"); break;
			case ADVERT_LOC_PREFS: strcpy(reply, "> prefs"); break;
			case ADVERT_LOC_SHARE: strcpy(reply, "> share"); break;
			default: strcpy(reply, "Error, invalid policy");
		}
	} else if (memcmp(config, "guest.password", 14) == 0) {
		snprintf(reply, CLI_REPLY_SIZE, "> %s", _prefs->guest_password);
	} else if (memcmp(config, "ro.password", 11) == 0) {
		snprintf(reply, CLI_REPLY_SIZE, "> %s", _prefs->ro_password);
	} else if (sender_timestamp == 0 && memcmp(config, "prv.key", 7) == 0) {
		uint8_t prv_key[PRV_KEY_SIZE];
		int len = _callbacks->getSelfId().writeTo(prv_key, PRV_KEY_SIZE);
		mesh::Utils::toHex(tmp, prv_key, len);
		snprintf(reply, CLI_REPLY_SIZE, "> %s", tmp);
#ifdef ZEPHCORE_COMPANION
	} else if (strcmp(config, "ble.name") == 0) {
		/* Upstream's companion (#3754): the saved name, or the default */
		if (_prefs->ble_name[0]) {
			snprintf(reply, replyCap(sender_timestamp), "> %s", _prefs->ble_name);
		} else {
			snprintf(reply, replyCap(sender_timestamp), "> %s%s", ZEPHCORE_BLE_NAME_PREFIX, _prefs->node_name);
		}
#endif
	} else if (memcmp(config, "name", 4) == 0) {
		snprintf(reply, CLI_REPLY_SIZE, "> %s", _prefs->node_name);
	} else if (memcmp(config, "repeat", 6) == 0) {
		bool on = _callbacks->hasOffgridMode() ? _callbacks->isOffgridActive() : !_prefs->disable_fwd;
		snprintf(reply, CLI_REPLY_SIZE, "> %s", on ? "on" : "off");
	} else if (memcmp(config, "lat", 3) == 0) {
		snprintf(reply, CLI_REPLY_SIZE, "> %.6f", _prefs->node_lat);
	} else if (memcmp(config, "lon", 3) == 0) {
		snprintf(reply, CLI_REPLY_SIZE, "> %.6f", _prefs->node_lon);
	} else if (memcmp(config, "flood.max.advert", 16) == 0) {
		snprintf(reply, CLI_REPLY_SIZE, "> %u", (uint32_t)_prefs->flood_max_advert);
	} else if (memcmp(config, "flood.max.unscoped", 18) == 0) {
		snprintf(reply, CLI_REPLY_SIZE, "> %u", (uint32_t)_prefs->flood_max_unscoped);
	} else if (memcmp(config, "flood.max", 9) == 0) {
		snprintf(reply, CLI_REPLY_SIZE, "> %u", (uint32_t)_prefs->flood_max);
	} else if (memcmp(config, "owner.info", 10) == 0) {
		*reply++ = '>';
		*reply++ = ' ';
		const char* sp = _prefs->owner_info;
		while (*sp) {
			*reply++ = (*sp == '\n') ? '|' : *sp;
			sp++;
		}
		*reply = 0;
	} else if (memcmp(config, "loop.detect", 11) == 0) {
		if (_prefs->loop_detect == LOOP_DETECT_OFF) {
			strcpy(reply, "> off");
		} else if (_prefs->loop_detect == LOOP_DETECT_MINIMAL) {
			strcpy(reply, "> minimal");
		} else if (_prefs->loop_detect == LOOP_DETECT_MODERATE) {
			strcpy(reply, "> moderate");
		} else {
			strcpy(reply, "> strict");
		}
	} else if (memcmp(config, "public.key", 10) == 0) {
		strcpy(reply, "> ");
		mesh::Utils::toHex(&reply[2], _callbacks->getSelfId().pub_key, PUB_KEY_SIZE);
	} else if (memcmp(config, "role", 4) == 0) {
		snprintf(reply, CLI_REPLY_SIZE, "> %s", _callbacks->getRole());
	} else if (memcmp(config, "pwrmgt.support", 14) == 0) {
		/* Upstream's replies. "supported" here: VBUS detection and the
		 * boot battery voltage (nRF52); reset and shutdown reasons are on
		 * every platform. */
#if defined(CONFIG_SOC_SERIES_NRF52)
		strcpy(reply, "> supported");
#else
		strcpy(reply, "> unsupported");
#endif
	} else if (memcmp(config, "pwrmgt.source", 13) == 0) {
#if defined(CONFIG_SOC_SERIES_NRF52)
		strcpy(reply, _board->isExternalPowered() ? "> external" : "> battery");
#else
		strcpy(reply, "ERROR: Power management not supported");
#endif
	} else if (memcmp(config, "pwrmgt.bootreason", 17) == 0) {
		snprintf(reply, CLI_REPLY_SIZE, "> Reset: %s; Shutdown: %s",
			 _board->getResetReasonString(_board->getResetReason()),
			 _board->getShutdownReasonString(_board->getShutdownReason()));
	} else if (memcmp(config, "pwrmgt.bootmv", 13) == 0) {
#if defined(CONFIG_SOC_SERIES_NRF52)
		snprintf(reply, CLI_REPLY_SIZE, "> %u mV", _board->getBootVoltage());
#else
		strcpy(reply, "ERROR: Power management not supported");
#endif
	} else if (memcmp(config, "bootloader.ver", 14) == 0) {
		char ver[32];
		if (_board->getBootloaderVersion(ver, sizeof(ver))) {
			snprintf(reply, CLI_REPLY_SIZE, "> %s", ver);
		} else {
			strcpy(reply, "> unknown");
		}
	} else if (memcmp(config, "adc.multiplier", 14) == 0) {
		float adc_mult = _board->getAdcMultiplier();
		if (adc_mult == 0.0f) {
			strcpy(reply, "Error: unsupported by this board");
		} else {
			uint16_t mv = _board->getBattMilliVolts();
			uint16_t target_mv = battery_curve_default.ocv_mv[0];
			if (mv > 0) {
				snprintf(reply, CLI_REPLY_SIZE, "> %.3f  (%u mV, target >= %u mV for 100%%)",
					 (double)adc_mult, mv, target_mv);
			} else {
				snprintf(reply, CLI_REPLY_SIZE, "> %.3f  (no ADC reading)", (double)adc_mult);
			}
		}
	} else if (memcmp(config, "rxduty", 6) == 0) {
		snprintf(reply, CLI_REPLY_SIZE, "> %d", (int)_prefs->rx_duty_cycle);
	} else if (memcmp(config, "display.rotate", 14) == 0) {
#if IS_ENABLED(CONFIG_ZEPHCORE_UI_DISPLAY) && MC_DISPLAY_ROTATE_SUPPORTED
		// Report the live panel state, not the stored byte: they only
		// differ if a rotation was refused, and that is exactly the case
		// worth seeing.
		snprintf(reply, CLI_REPLY_SIZE, "> %d", mc_display_is_rotated() ? 1 : 0);
#else
		strcpy(reply, "> unsupported (panel cannot rotate)");
#endif
	} else if (memcmp(config, "input.rotate", 12) == 0) {
		snprintf(reply, CLI_REPLY_SIZE, "> %d", zephcore_input_is_flipped() ? 1 : 0);
	} else if (memcmp(config, "tz.offset", 9) == 0) {
		char hours[TZ_OFFSET_TEXT_LEN];
		tz_offset_format_hours(tz_offset_minutes(_prefs->tz_offset), hours, sizeof(hours));
		snprintf(reply, CLI_REPLY_SIZE, "> %s", hours);
	} else if (memcmp(config, "gps diag", 8) == 0) {
		/* What the last module-configuration attempt actually did.
		 * Self-limits on the remote path like cad.stats/meshtimesync:
		 * gps_get_diag_report() bounds itself by the length it is
		 * handed, and the full report (long module version + wide
		 * counters + the no-GPS_SAT_DIAG tail) can exceed the
		 * caller's packet buffer. */
		size_t cap = replyCap(sender_timestamp);
		reply[0] = '>'; reply[1] = ' ';
		gps_get_diag_report(reply + 2, cap - 2);
	} else if (memcmp(config, "gps standby", 11) == 0) {
		snprintf(reply, CLI_REPLY_SIZE, "> %u", (unsigned)_prefs->gps_standby_max);
	} else if (memcmp(config, "gps duty", 8) == 0) {
		uint32_t s = gps_get_poll_interval_sec();  // now-effective value
		if (s == 0) strcpy(reply, "> always on (0)");
		else snprintf(reply, CLI_REPLY_SIZE, "> %u", (unsigned)s);
	} else if (memcmp(config, "gps", 3) == 0) {
		/* The detail behind the `gps` line: duty-cycle state, fix age,
		 * position. Per-constellation counts are in get gps diag. */
		if (!_sensors->isGPSDetected()) {
			strcpy(reply, "> not found");
		} else if (!gps_is_enabled()) {
			strcpy(reply, "> off");
		} else {
			static const char* const state_str[] = { "off", "standby", "acquiring" };
			struct gps_state_info gsi;
			struct gps_position pos;
			gps_get_state_info(&gsi);
			const char* state = gsi.state < 3 ? state_str[gsi.state] : "unknown";
			if (gps_get_last_known_position(&pos)) {
				snprintf(reply, CLI_REPLY_SIZE,
					 "> on state=%s sats=%u fix=%us ago lat=%.6f lon=%.6f",
					 state, gsi.satellites, gsi.last_fix_age_s,
					 pos.latitude_ndeg / 1e9, pos.longitude_ndeg / 1e9);
			} else if (gsi.next_search_s > 0) {
				snprintf(reply, CLI_REPLY_SIZE, "> on state=%s sats=%u no fix next=%us",
					 state, gsi.satellites, gsi.next_search_s);
			} else {
				snprintf(reply, CLI_REPLY_SIZE, "> on state=%s sats=%u no fix",
					 state, gsi.satellites);
			}
		}
#if IS_ENABLED(CONFIG_ZEPHCORE_MEM_STATS)
	} else if (memcmp(config, "mem", 3) == 0) {
		memStatsLine(atoi(&config[3]), reply);
#endif
#if IS_ENABLED(CONFIG_ZEPHCORE_POWER_DIAG)
	} else if (memcmp(config, "pwr", 3) == 0) {
		power_diag_line(atoi(&config[3]), reply, replyCap(sender_timestamp));
#endif
#if IS_ENABLED(CONFIG_ZEPHCORE_LOOP_WAKE_STATS)
	} else if (memcmp(config, "loop.wakes", 10) == 0) {
		loopWakeFormat(reply, replyCap(sender_timestamp));
#endif
	} else if (memcmp(config, "dc.restarts", 11) == 0) {
		snprintf(reply, CLI_REPLY_SIZE, "> %u",
			 (uint32_t)_callbacks->getDutyCycleTimeoutRestarts());
	} else if (memcmp(config, "probe.interval", 14) == 0) {
		/* Seconds between periodic radio measurements — the noise-floor
		 * sample and the CAD probe that consumes it.  0 = probing off. */
		snprintf(reply, CLI_REPLY_SIZE, "> %u",
			 (uint32_t)_prefs->probe_interval);
	} else if (memcmp(config, "cad.stats", 9) == 0) {
		/* Runtime state + per-level probe stats live in the radio.
		 * ZephCore-only; must stay ahead of the "cad" prefix match below.
		 * Remote replies get the truncated buffer like meshtimesync. */
		size_t cap = replyCap(sender_timestamp);
		int n = snprintf(reply, cap, "> ");
		if (_callbacks->formatCadStatus(reply + n, (int)cap - n) == 0) {
			strcpy(reply, "not available");
		}
#ifdef CONFIG_ZEPHCORE_LBT_LOGGING
	} else if (memcmp(config, "lbt.cadsym", 10) == 0) {
		snprintf(reply, CLI_REPLY_SIZE, "> %u", (unsigned)_callbacks->getLbtCadSymbols());
#endif
	} else if (memcmp(config, "lbt.stats", 9) == 0) {
		/* Listen-before-talk outcomes; remote replies are truncated like cad.stats. */
		size_t cap = replyCap(sender_timestamp);
		int n = snprintf(reply, cap, "> ");
		if (_callbacks->formatLbtStats(reply + n, (int)cap - n) == 0) {
			strcpy(reply, "not available");
		}
	} else if (memcmp(config, "cad.auto", 8) == 0) {
		snprintf(reply, CLI_REPLY_SIZE, "> %s",
			 _prefs->cad_auto ? "on" : "off");
	} else if (memcmp(config, "cad.offset", 10) == 0) {
		snprintf(reply, CLI_REPLY_SIZE, "> %d", (int)_prefs->cad_offset);
	} else if (memcmp(config, "cad.ceiling", 11) == 0) {
		snprintf(reply, CLI_REPLY_SIZE, "> %u", (unsigned)_prefs->cad_ceiling);
	} else if (memcmp(config, "cad.busycap", 11) == 0) {
		if (_prefs->cad_busycap == 0) {
			strcpy(reply, "> 0 (off)");
		} else {
			snprintf(reply, CLI_REPLY_SIZE, "> %u",
				 (unsigned)_prefs->cad_busycap);
		}
	} else if (strcmp(config, "cad") == 0) {
		/* ZephCore always does CAD, so the answer is a constant; apps parse the
		 * word. Exact match: a prefix test would answer every `get cad.*`. */
		strcpy(reply, "> on");
	} else if (memcmp(config, "extra.sf", 8) == 0) {
		/* No "> " prefix, and the empty case is a sentence -- both match
		 * Arduino MeshCore exactly. */
		char* dp = reply;
		int shown = 0;
		for (int i = 0; i < EXTRA_SF_MAX && _prefs->extra_sf[i] != 0; i++) {
			dp += sprintf(dp, "%s%u", shown++ ? "," : "",
				      (unsigned)_prefs->extra_sf[i]);
		}
		if (shown == 0) {
			strcpy(reply, "No extra SF configured");
		}
	} else if (memcmp(config, "meshtimesync", 12) == 0) {
		MeshTimeSync* ts = _callbacks->getMeshTimeSync();
		if (ts == nullptr) {
			strcpy(reply, "not available");
		} else {
			/* Only the local USB CLI (sender_timestamp == 0) gets the
			 * full evidence table; remote replies are truncated to the
			 * packet buffer. */
			size_t cap = replyCap(sender_timestamp);
			ts->formatStatus(reply, cap, getRTCClock()->getCurrentTime(),
					 (uint32_t)(k_uptime_get() / 1000),
					 _prefs->meshtimesync != 0);
		}
	} else {
		snprintf(reply, replyCap(sender_timestamp), "??: %s", config);
	}
}

void CommonCLI::handleSetCmd(uint32_t sender_timestamp, const char* command, char* reply) {
	const char* config = &command[4];
	if (memcmp(config, "leds.radio ", 11) == 0) {
		/* What the LoRa activity LED reacts to. Below the master switch:
		 * "set leds off" keeps it dark whatever this says. */
		int m = cliModeValue(LEDS_RADIO_NAMES, 4, &config[11],
				     cliDefaults()->leds_radio_mode);
		if (m < 0) {
			strcpy(reply, "Error: must be tx, rx, all, off or default");
		} else {
			_prefs->leds_radio_mode = (uint8_t)m;
			zephcore_leds_set_radio_mode((uint8_t)m);
			savePrefs();
			snprintf(reply, CLI_REPLY_SIZE, "OK%s",
				 CLI_HAS_RADIO_LED ? "" : " (no radio LED on this board)");
		}
	} else if (memcmp(config, "leds.hb ", 8) == 0) {
		/* What the heartbeat LED reacts to. "unread" is the same cycle
		 * widening its pulse, not a separate blink — see led_gate.h. */
		int m = cliModeValue(LEDS_HB_NAMES, 4, &config[8],
				     cliDefaults()->leds_hb_mode);
		if (m < 0) {
			strcpy(reply, "Error: must be hb, unread, all, off or default");
		} else {
			_prefs->leds_hb_mode = (uint8_t)m;
			zephcore_leds_set_hb_mode((uint8_t)m);
			savePrefs();
			snprintf(reply, CLI_REPLY_SIZE, "OK%s",
				 CLI_HAS_HB_LED ? "" : " (no heartbeat LED on this board)");
		}
	} else if (memcmp(config, "leds.brightness ", 16) == 0) {
		const char *val = &config[16];
		char *endptr = (char *)val;
		long pct = strtol(val, &endptr, 10);
		bool trailing_pct = (*endptr == '%' && *(endptr + 1) == '\0');
		if (endptr == val || (*endptr != '\0' && !trailing_pct) ||
		    pct < 0 || pct > 100) {
			strcpy(reply, "Error: must be 0-100");
		} else {
			_prefs->led_brightness = (uint8_t)pct;
			zephcore_led_set_brightness_pct((uint8_t)pct);
			savePrefs();
			snprintf(reply, CLI_REPLY_SIZE, "OK - leds.brightness=%ld%%", pct);
		}
	} else if (memcmp(config, "leds ", 5) == 0) {
		/* Master switch for every LED on the node: heartbeat, unread-message
		 * and LoRa TX activity, plus the message and shutdown flashes. Not
		 * the display backlight (that has its own UI brightness setting). */
		int on = cliOnOff(&config[5], cliDefaults()->leds_disabled ? 0 : 1);
		if (on < 0) {
			strcpy(reply, "Error: must be on, off or default");
		} else {
			_prefs->leds_disabled = on ? 0 : 1;
			zephcore_leds_set_disabled(_prefs->leds_disabled != 0);
			savePrefs();
			strcpy(reply, "OK");
		}
#ifndef ZEPHCORE_REPEATER
	} else if (memcmp(config, "buzzer ", 7) == 0) {
		/* 0 = silent, 1 = sound + vibration, 2 = vibration only,
		 * 3 = sound only. Modes 2 and 3 only mean something on a board
		 * with a vibration motor, which most boards don't have. */
		const char* val = &config[7];
		int mode;
		if (memcmp(val, "vibrate", 7) == 0 || val[0] == '2') {
			mode = ZEPHCORE_BUZZER_VIBRATE;
		} else if (memcmp(val, "sound", 5) == 0 || val[0] == '3') {
			mode = ZEPHCORE_BUZZER_SOUND;
		} else if (memcmp(val, "on", 2) == 0 || val[0] == '1') {
			mode = ZEPHCORE_BUZZER_ON;
		} else if (memcmp(val, "off", 3) == 0 || val[0] == '0') {
			mode = ZEPHCORE_BUZZER_OFF;
		} else if (cliIsDefault(val)) {
			mode = zephcore_buzzer_mode_from_prefs(cliDefaults()->buzzer_quiet);
		} else {
			mode = -1;
		}
		if (mode < 0) {
			strcpy(reply, "Error: 0 (silent), 1 (sound+vib), 2 (vibrate), 3 (sound) or default");
		} else if ((mode == ZEPHCORE_BUZZER_VIBRATE || mode == ZEPHCORE_BUZZER_SOUND) &&
			   !zephcore_buzzer_has_vibrate()) {
			strcpy(reply, "Error: no vibration motor on this board - use 0 or 1");
		} else {
			_prefs->buzzer_quiet = zephcore_buzzer_prefs_from_mode((uint8_t)mode);
			zephcore_buzzer_set_mode((uint8_t)mode, false);
			ui_set_buzzer_mode((uint8_t)mode);
			savePrefs();
			strcpy(reply, "OK");
		}
#endif
	} else if (memcmp(config, "cad.auto ", 9) == 0) {
		int on = cliOnOff(&config[9], cliDefaults()->cad_auto);
		if (on >= 0) {
			_prefs->cad_auto = (uint8_t)on;
			_callbacks->applyCadPrefs();
			savePrefs();
			strcpy(reply, "OK");
		} else {
			strcpy(reply, "Error: must be on, off or default");
		}
	} else if (memcmp(config, "cad.offset ", 11) == 0) {
		long val;
		if (!cliNum(&config[11], cliDefaults()->cad_offset, &val)) {
			snprintf(reply, CLI_REPLY_SIZE, "Error: expected %d..%d or default",
				 CAD_OFFSET_MIN, CAD_OFFSET_MAX);
		} else if (val < CAD_OFFSET_MIN || val > CAD_OFFSET_MAX) {
			snprintf(reply, CLI_REPLY_SIZE, "Error: offset range is %d..%d",
				 CAD_OFFSET_MIN, CAD_OFFSET_MAX);
		} else {
			_prefs->cad_offset = (int8_t)val;
			_callbacks->applyCadPrefs();
			savePrefs();
			strcpy(reply, "OK");
		}
	/* Governs every periodic radio measurement, not just CAD — the
	 * noise-floor sampler and the CAD probe share one reading. */
	} else if (memcmp(config, "probe.interval ", 15) == 0) {
		long val;
		if (!cliNum(&config[15], cliDefaults()->probe_interval, &val)) {
			strcpy(reply, "Error: interval is 0 (probing off), 10-255 seconds, or default");
		} else if (val != 0 && (val < 10 || val > 255)) {
			strcpy(reply, "Error: interval is 0 (probing off) or 10-255 seconds");
		} else {
			_prefs->probe_interval = (uint8_t)val;
			_callbacks->applyCadPrefs();
			savePrefs();
			strcpy(reply, "OK");
		}
	} else if (memcmp(config, "cad.busycap ", 12) == 0) {
		long val;
		if (!cliNum(&config[12], cliDefaults()->cad_busycap, &val)) {
			strcpy(reply, "Error: busycap is 0 (off), 10-90 percent, or default");
		} else if (val != 0 && (val < 10 || val > 90)) {
			strcpy(reply, "Error: busycap is 0 (off) or 10-90 percent");
		} else {
			_prefs->cad_busycap = (uint8_t)val;
			_callbacks->applyCadPrefs();
			savePrefs();
			strcpy(reply, "OK");
		}
	} else if (memcmp(config, "cad.ceiling ", 12) == 0) {
		long val;
		if (!cliNum(&config[12], cliDefaults()->cad_ceiling, &val) ||
		    val < CAD_CEILING_MIN_S || val > CAD_CEILING_MAX_S) {
			strcpy(reply, "Error: ceiling is 5-59 seconds, or default");
		} else {
			_prefs->cad_ceiling = (uint8_t)val;  /* read per transmit, applies at once */
			savePrefs();
			strcpy(reply, "OK");
		}
	} else if (memcmp(config, "cad.reset", 9) == 0) {
		/* Reset the offset and the base anchor as well, not only the statistics.
		 * preset_pending = false: the radio runs the preset this reset is for. */
		resetCadState(false);
		snprintf(reply, CLI_REPLY_SIZE,
			 "OK - CAD probe stats cleared, detPeak offset reset to %d",
			 (int)_prefs->cad_offset);
	} else if (memcmp(config, "extra.sf ", 9) == 0) {
		/* LR2021 side detectors: up to 3 extra SFs received alongside
		 * `sf`.  "0" / "off" clears the set.  The chip-side constraints
		 * (each > sf, distinct, spread <= 4, BW>=500 caps the count) are
		 * enforced in the driver, so an accepted set is a valid one. */
		char tmp[32];
		const char* parts[EXTRA_SF_MAX + 1];
		uint8_t sfs[EXTRA_SF_MAX] = {0};
		StrHelper::strncpy(tmp, &config[9], sizeof(tmp));
		int num = mesh::Utils::parseTextParts(tmp, parts, EXTRA_SF_MAX + 1, ' ');
		if (num == 1 && (strcmp(parts[0], "0") == 0 || strcmp(parts[0], "off") == 0)) {
			num = 0;
		}
		if (num > EXTRA_SF_MAX) {
			sprintf(reply, "Error: at most %d extra SFs", EXTRA_SF_MAX);
		} else {
			for (int i = 0; i < num; i++) sfs[i] = (uint8_t)atoi(parts[i]);
			if (_callbacks->configSideDetectors(sfs, (uint8_t)num)) {
				memset(_prefs->extra_sf, 0, sizeof(_prefs->extra_sf));
				for (int i = 0; i < num; i++) _prefs->extra_sf[i] = sfs[i];
				savePrefs();
				strcpy(reply, num ? "OK - extra SFs set" : "OK - extra SFs cleared");
			} else {
				strcpy(reply, "Error: unsupported or invalid extra SF config");
			}
		}
#ifdef CONFIG_ZEPHCORE_ROLE_ROOM_SERVER
	/* Room server only -- see the matching guard on the `get` side. */
	} else if (memcmp(config, "allow.read.only ", 16) == 0) {
		int on = cliOnOff(&config[16], cliDefaults()->allow_read_only);
		if (on >= 0) {
			_prefs->allow_read_only = (uint8_t)on;
			savePrefs();
			strcpy(reply, "OK");
		} else {
			strcpy(reply, "Error: must be on, off or default");
		}
#endif
#if defined(CONFIG_ZEPHCORE_ROLE_REPEATER) || defined(CONFIG_ZEPHCORE_ROLE_FORWARDER)
	/* See the matching guard on the `get` side. */
#ifdef CONFIG_ZEPHCORE_LOW_BATTERY
	} else if (memcmp(config, "lowbatt ", 8) == 0) {
		int on = cliOnOff(&config[8], cliDefaults()->lowbatt_on);
		if (on < 0) {
			strcpy(reply, "Error: must be on or off");
		} else if (on && _board->getBattMilliVolts() == 0) {
			strcpy(reply, "Error: this board has no battery reading");
		} else {
			_prefs->lowbatt_on = (uint8_t)on;
			savePrefs();
			snprintf(reply, CLI_REPLY_SIZE, "OK - lowbatt is now %s", on ? "ON" : "OFF");
		}
	} else if (memcmp(config, "lowbatt.mv ", 11) == 0) {
		long eco = cliDefaults()->lowbatt_eco_mv;
		long sleep = cliDefaults()->lowbatt_sleep_mv;
		long resume = cliDefaults()->lowbatt_resume_mv;
		char* end = nullptr;
		if (!cliIsDefault(&config[11])) {
			/* A missing number parses as 0, which the limits refuse. */
			eco = strtol(&config[11], &end, 10);
			sleep = strtol(end, &end, 10);
			resume = strtol(end, &end, 10);
		}
		if ((end && *cliSkipSpace(end) != '\0') || !lowbattLimitsValid(eco, sleep, resume)) {
			snprintf(reply, CLI_REPLY_SIZE, "Error: <eco> <sleep> <resume> mV, %d-%d, sleep < eco < resume",
				 LOWBATT_MV_MIN, LOWBATT_MV_MAX);
		} else {
			_prefs->lowbatt_eco_mv = (uint16_t)eco;
			_prefs->lowbatt_sleep_mv = (uint16_t)sleep;
			_prefs->lowbatt_resume_mv = (uint16_t)resume;
			savePrefs();
			snprintf(reply, CLI_REPLY_SIZE, "OK - eco %ld sleep %ld resume %ld mV", eco, sleep, resume);
		}
	} else if (memcmp(config, "eco ", 4) == 0) {
		int on = cliOnOff(&config[4], cliDefaults()->eco_on);
		if (on < 0) {
			strcpy(reply, "Error: must be on or off");
		} else {
			_prefs->eco_on = (uint8_t)on;  /* the event loop applies it */
			savePrefs();
			strcpy(reply, on ? "OK - eco is now ON" :
			       low_battery_auto_eco() ? "OK - eco stays on: low battery" : "OK - eco is now OFF");
		}
#endif
	} else if (memcmp(config, "twin.guard ", 11) == 0) {
		int on = cliOnOff(&config[11], cliDefaults()->twin_guard);
		if (on >= 0) {
			_prefs->twin_guard = (uint8_t)on;  /* read per packet, applies at once */
			savePrefs();
			strcpy(reply, "OK");
		} else {
			strcpy(reply, "Error: must be on, off or default");
		}
#endif
#ifdef CONFIG_ZEPHCORE_RADIACODE
	} else if (memcmp(config, "rad duty ", 9) == 0) {
		uint32_t s = RC_DUTY_DEFAULT_S;
		const char* arg = cliSkipSpace(&config[9]);
		if (!cliIsDefault(arg) && !gps_cli_parse_period(arg, &s)) {
			strcpy(reply, "Error, invalid rad duty");
		} else {
			_prefs->rad_duty = rc_clamp_duty(s);
			radiacode_set_duty(_prefs->rad_duty);
			savePrefs();
			if (_prefs->rad_duty == 0) strcpy(reply, "OK - rad duty=0 (on request)");
			else snprintf(reply, CLI_REPLY_SIZE, "OK - rad duty=%lu s", (unsigned long)_prefs->rad_duty);
		}
	} else if (memcmp(config, "rad ", 4) == 0) {
		int on = cliOnOff(&config[4], 0);
		if (on < 0) {
			strcpy(reply, "Error: must be on, off or default");
		} else {
			_prefs->rad_on = (uint8_t)on;
			radiacode_set_enabled(on != 0);
			savePrefs();
			strcpy(reply, "OK");
		}
#endif
	} else if (memcmp(config, "flood.advert.interval ", 22) == 0) {
		long hours;
		if (!cliNum(&config[22], cliDefaults()->flood_advert_interval, &hours)) {
			strcpy(reply, "Error: expected 0, 3-168 hours, or default");
		} else if ((hours > 0 && hours < 3) || (hours > 168)) {
			strcpy(reply, "Error: interval range is 3-168 hours");
		} else {
			_prefs->flood_advert_interval = (uint8_t)hours;
			_callbacks->updateFloodAdvertTimer();
			savePrefs();
			strcpy(reply, "OK");
		}
	} else if (memcmp(config, "advert.interval ", 16) == 0) {
		long mins;
		if (!cliNum(&config[16], (long)cliDefaults()->advert_interval * 2, &mins)) {
			snprintf(reply, CLI_REPLY_SIZE,
				 "Error: expected 0, %d-240 minutes, or default",
				 MIN_LOCAL_ADVERT_INTERVAL);
		} else if ((mins > 0 && mins < MIN_LOCAL_ADVERT_INTERVAL) || (mins > 240)) {
			snprintf(reply, CLI_REPLY_SIZE, "Error: interval range is %d-240 minutes", MIN_LOCAL_ADVERT_INTERVAL);
		} else {
			_prefs->advert_interval = (uint8_t)(mins / 2);
			_callbacks->updateAdvertTimer();
			savePrefs();
			strcpy(reply, "OK");
		}
	} else if (memcmp(config, "advert.loc ", 11) == 0) {
		/* As upstream bed72861; the same setting as `gps advert <policy>` */
		if (memcmp(config + 11, "none", 4) == 0) {
			_prefs->advert_loc_policy = ADVERT_LOC_NONE;
		} else if (memcmp(config + 11, "share", 5) == 0) {
			_prefs->advert_loc_policy = ADVERT_LOC_SHARE;
		} else if (memcmp(config + 11, "prefs", 5) == 0) {
			_prefs->advert_loc_policy = ADVERT_LOC_PREFS;
		} else {
			strcpy(reply, "Error, invalid policy");
			return;
		}
		savePrefs();
		strcpy(reply, "OK");
	} else if (memcmp(config, "guest.password ", 15) == 0) {
		char pw[sizeof(_prefs->guest_password)];
		StrHelper::strzcpy(pw, &config[15], sizeof(pw));
		if (pw[0] && (strcmp(pw, _prefs->password) == 0 || strcmp(pw, _prefs->ro_password) == 0)) {
			strcpy(reply, "Error, must differ from admin and ro passwords");
		} else {
			strcpy(_prefs->guest_password, pw);
			savePrefs();
			strcpy(reply, "OK");
		}
	} else if (memcmp(config, "ro.password", 11) == 0 && (config[11] == 0 || config[11] == ' ')) {
		char pw[sizeof(_prefs->ro_password)];
		StrHelper::strzcpy(pw, config[11] ? &config[12] : "", sizeof(pw));	/* no value clears it */
		if (pw[0] && (strcmp(pw, _prefs->password) == 0 || strcmp(pw, _prefs->guest_password) == 0)) {
			strcpy(reply, "Error, must differ from admin and guest passwords");
		} else {
			strcpy(_prefs->ro_password, pw);
			savePrefs();
			strcpy(reply, "OK");
		}
	} else if (memcmp(config, "prv.key ", 8) == 0) {
		uint8_t prv_key[PRV_KEY_SIZE];
		bool success = mesh::Utils::fromHex(prv_key, PRV_KEY_SIZE, &config[8]);
		if (success && mesh::LocalIdentity::validatePrivateKey(prv_key)) {
			mesh::LocalIdentity new_id;
			new_id.readFrom(prv_key, PRV_KEY_SIZE);
			_callbacks->saveIdentity(new_id);
			strcpy(reply, "OK, reboot to apply! New pubkey: ");
			mesh::Utils::toHex(&reply[33], new_id.pub_key, PUB_KEY_SIZE);
		} else {
			strcpy(reply, "Error, bad key");
		}
#ifdef ZEPHCORE_COMPANION
	} else if (strcmp(config, "ble.name") == 0) {
		/* Upstream's companion (#3754); read at boot */
		_prefs->ble_name[0] = '\0';
		savePrefs();
		snprintf(reply, replyCap(sender_timestamp), "> BLE name reset to %s%s (reboot to apply)",
			 ZEPHCORE_BLE_NAME_PREFIX, _prefs->node_name);
	} else if (memcmp(config, "ble.name ", 9) == 0) {
		if (isValidName(&config[9])) {
			StrHelper::strncpy(_prefs->ble_name, &config[9], sizeof(_prefs->ble_name));
			savePrefs();
			snprintf(reply, replyCap(sender_timestamp), "> BLE name is now %s (reboot to apply)",
				 _prefs->ble_name);
		} else {
			strcpy(reply, "Error, bad chars");
		}
#endif
	} else if (memcmp(config, "name ", 5) == 0) {
		if (isValidName(&config[5])) {
			StrHelper::strncpy(_prefs->node_name, &config[5], sizeof(_prefs->node_name));
			savePrefs();
			_callbacks->onNodeNameChanged();
			strcpy(reply, "OK");
		} else {
			strcpy(reply, "Error: name cannot contain [ ] \\ : , ? *");
		}
	} else if (memcmp(config, "repeat ", 7) == 0) {
		bool on = memcmp(&config[7], "on", 2) == 0;
		if (_callbacks->hasOffgridMode() && (on || memcmp(&config[7], "off", 3) == 0)) {
			/* Local only: it moves the node to another frequency. */
			if (sender_timestamp == 0) {
				_callbacks->setOffgridMode(on, reply);
			} else {
				strcpy(reply, "Error: local only");
			}
		} else if (on) {
			_prefs->disable_fwd = 0;
			savePrefs();
			strcpy(reply, "OK - repeat is now ON");
		} else if (memcmp(&config[7], "off", 3) == 0) {
			_prefs->disable_fwd = 1;
			savePrefs();
			strcpy(reply, "OK - repeat is now OFF");
		} else {
			strcpy(reply, "Error: must be on or off");
		}
	} else if (memcmp(config, "lat ", 4) == 0) {
		double v;
		if (cliDouble(&config[4], cliDefaults()->node_lat, &v) && v >= -90.0 && v <= 90.0) {
			_prefs->node_lat = v;
			gpsGuardReference(_prefs);
			savePrefs();
			strcpy(reply, "OK");
		} else {
			strcpy(reply, "Error: range -90 to 90, or default");
		}
	} else if (memcmp(config, "lon ", 4) == 0) {
		double v;
		if (cliDouble(&config[4], cliDefaults()->node_lon, &v) && v >= -180.0 && v <= 180.0) {
			_prefs->node_lon = v;
			gpsGuardReference(_prefs);
			savePrefs();
			strcpy(reply, "OK");
		} else {
			strcpy(reply, "Error: range -180 to 180, or default");
		}
	} else if (memcmp(config, "flood.max.advert ", 17) == 0) {
		long m;
		if (cliNum(&config[17], cliDefaults()->flood_max_advert, &m) && m >= 0 && m <= 64) {
			_prefs->flood_max_advert = (uint8_t)m;
			savePrefs();
			strcpy(reply, "OK");
		} else {
			strcpy(reply, "Error: range 0-64, or default");
		}
	} else if (memcmp(config, "flood.max.unscoped ", 19) == 0) {
		long m;
		if (cliNum(&config[19], cliDefaults()->flood_max_unscoped, &m) && m >= 0 && m <= 64) {
			_prefs->flood_max_unscoped = (uint8_t)m;
			savePrefs();
			strcpy(reply, "OK");
		} else {
			strcpy(reply, "Error: range 0-64, or default");
		}
	} else if (memcmp(config, "flood.max ", 10) == 0) {
		long m;
		if (cliNum(&config[10], cliDefaults()->flood_max, &m) && m >= 0 && m <= 64) {
			_prefs->flood_max = (uint8_t)m;
			savePrefs();
			strcpy(reply, "OK");
		} else {
			strcpy(reply, "Error: range 0-64, or default");
		}
	} else if (memcmp(config, "owner.info ", 11) == 0) {
		config += 11;
		char* dp = _prefs->owner_info;
		while (*config && dp - _prefs->owner_info < (int)sizeof(_prefs->owner_info) - 1) {
			*dp++ = (*config == '|') ? '\n' : *config;
			config++;
		}
		*dp = 0;
		savePrefs();
		strcpy(reply, "OK");
	} else if (memcmp(config, "loop.detect ", 12) == 0) {
		/* Loop detection runs only in the Repeater/RoomServer forward
		 * path — companions never consult loop_detect. */
		if (strcmp(_callbacks->getRole(), "companion") == 0) {
			strcpy(reply, "Error: not supported on companion");
			return;
		}
		config += 12;
		uint8_t mode;
		if (memcmp(config, "off", 3) == 0) {
			mode = LOOP_DETECT_OFF;
		} else if (memcmp(config, "minimal", 7) == 0) {
			mode = LOOP_DETECT_MINIMAL;
		} else if (memcmp(config, "moderate", 8) == 0) {
			mode = LOOP_DETECT_MODERATE;
		} else if (memcmp(config, "strict", 6) == 0) {
			mode = LOOP_DETECT_STRICT;
		} else if (cliIsDefault(config)) {
			mode = cliDefaults()->loop_detect;
		} else {
			mode = 0xFF;
			strcpy(reply, "Error, must be: off, minimal, moderate, strict, or default");
		}
		if (mode != 0xFF) {
			_prefs->loop_detect = mode;
			savePrefs();
			strcpy(reply, "OK");
		}
	} else if (strcmp(config, "adc.multiplier target") == 0) {
		strcpy(reply, "Error: need mV target  (e.g. set adc.multiplier target 4173)");
	} else if (memcmp(config, "adc.multiplier target ", 22) == 0) {
		/* Calibrate against a known voltage measured with a multimeter. */
		uint16_t target_mv = (uint16_t)atoi(&config[22]);
		uint16_t current_mv = _board->getBattMilliVolts();
		if (current_mv == 0) {
			strcpy(reply, "Error: no ADC reading on this board");
		} else if (target_mv < 3000 || target_mv > 4400) {
			strcpy(reply, "Error: target out of range (3000-4400 mV)");
		} else {
			float current_mult = _board->getAdcMultiplier();
			float new_mult = current_mult * (float)target_mv / (float)current_mv;
			_prefs->adc_multiplier = new_mult;
			if (_board->setAdcMultiplier(new_mult)) {
				savePrefs();
				snprintf(reply, CLI_REPLY_SIZE,
					 "OK - multiplier %.3f -> %.3f  (%u -> %u mV)",
					 (double)current_mult, (double)new_mult,
					 current_mv, target_mv);
			} else {
				_prefs->adc_multiplier = 0.0f;
				strcpy(reply, "Error: unsupported by this board");
			}
		}
	} else if (memcmp(config, "adc.multiplier full", 19) == 0) {
		/* Calibrate: board must be on a full charge. Scales the current
		 * multiplier so the ADC reads the board's curve 100% point. */
		uint16_t current_mv = _board->getBattMilliVolts();
		if (current_mv == 0) {
			strcpy(reply, "Error: no ADC reading on this board");
		} else {
			uint16_t target_mv = battery_curve_default.ocv_mv[0];
			float current_mult = _board->getAdcMultiplier();
			float new_mult = current_mult * (float)target_mv / (float)current_mv;
			_prefs->adc_multiplier = new_mult;
			if (_board->setAdcMultiplier(new_mult)) {
				savePrefs();
				snprintf(reply, CLI_REPLY_SIZE,
					 "OK - multiplier %.3f -> %.3f  (%u -> %u mV)",
					 (double)current_mult, (double)new_mult,
					 current_mv, target_mv);
			} else {
				_prefs->adc_multiplier = 0.0f;
				strcpy(reply, "Error: unsupported by this board");
			}
		}
	} else if (memcmp(config, "adc.multiplier ", 15) == 0) {
		const char *arg = &config[15];
		/* 0 is valid (resets to the DTS default). cliFloat() rejects the
		 * non-numeric input that atof() used to fold into a 0 here, so the
		 * old "distinguish from literal 0" dance is gone. Upper bound
		 * covers all real divider/reference combinations with margin. */
		float val;
		bool bad = !cliFloat(arg, cliDefaults()->adc_multiplier, &val);
		if (!bad) bad = (val != 0.0f && val < 100.0f) || val > 30000.0f || val < 0.0f;
		if (bad) {
			strcpy(reply, "Error: invalid multiplier (0 to reset, 100-30000, or default)");
		} else if (_board->setAdcMultiplier(val)) {
			_prefs->adc_multiplier = val;
			savePrefs();
			if (val == 0.0f) {
				strcpy(reply, "OK - using default board multiplier");
			} else {
				snprintf(reply, CLI_REPLY_SIZE, "OK - multiplier set to %.3f", (double)val);
			}
		} else {
			strcpy(reply, "Error: unsupported by this board");
		}
#ifdef CONFIG_ZEPHCORE_LBT_LOGGING
	} else if (memcmp(config, "lbt.cadsym ", 11) == 0) {
		/* Trial switch: RAM only, reboots to the default (LLD 03 §20). */
		int n = atoi(&config[11]);
		if (n > 0 && n < 256 && _callbacks->setLbtCadSymbols((uint8_t)n)) {
			snprintf(reply, CLI_REPLY_SIZE, "OK - lbt.cadsym=%u (RAM only)",
				 (unsigned)_callbacks->getLbtCadSymbols());
		} else {
			strcpy(reply, "Error: 4, 8 or 16");
		}
#endif
	} else if (memcmp(config, "rxduty ", 7) == 0) {
		int val = cliOnOff(&config[7], cliDefaults()->rx_duty_cycle);
		if (val == 0 || val == 1) {
			_prefs->rx_duty_cycle = (uint8_t)val;
			savePrefs();
			snprintf(reply, CLI_REPLY_SIZE, "OK - rxduty=%d (reboot to apply)", _prefs->rx_duty_cycle);
		} else {
			strcpy(reply, "Error: must be 0, 1, on, or off");
		}
	} else if (memcmp(config, "display.rotate ", 15) == 0) {
		// Rotate the panel 180 degrees for cases that mount it upside down.
		// Applied immediately -- the SSD1306/SH1106 remap is two bytes on
		// the wire and the next frame comes out flipped, no redraw needed.
		int val = cliOnOff(&config[15], cliDefaults()->display_rotate);
		if (val != 0 && val != 1) {
			strcpy(reply, "Error: must be 0, 1, on, or off");
		} else {
#if IS_ENABLED(CONFIG_ZEPHCORE_UI_DISPLAY)
			int ret = mc_display_set_rotated(val == 1);
			if (ret == 0) {
				// Persist only what the panel actually did, so a stored
				// value can never disagree with what the screen shows.
				_prefs->display_rotate = (uint8_t)val;
				savePrefs();
				snprintf(reply, CLI_REPLY_SIZE, "OK - display.rotate=%d", val);
			} else if (ret == -ENOTSUP) {
				strcpy(reply, "Error: this panel cannot rotate");
			} else {
				snprintf(reply, CLI_REPLY_SIZE, "Error: rotate failed (%d)", ret);
			}
#else
			strcpy(reply, "Error: no display");
#endif
		}
	} else if (memcmp(config, "input.rotate ", 13) == 0) {
		// Swap the joystick/D-pad axes to match an upside-down mount.
		// Deliberately separate from display.rotate: a case can flip the
		// screen without flipping the stick, and boards whose panel cannot
		// rotate can still need the axis swap.
		int val = cliOnOff(&config[13], cliDefaults()->input_rotate);
		if (val == 0 || val == 1) {
			zephcore_input_set_flipped(val == 1);
			_prefs->input_rotate = (uint8_t)val;
			savePrefs();
			snprintf(reply, CLI_REPLY_SIZE, "OK - input.rotate=%d", val);
		} else {
			strcpy(reply, "Error: must be 0, 1, on, or off");
		}
	} else if (memcmp(config, "tz.offset ", 10) == 0) {
		// Hours from UTC in quarter-hour steps, for the on-device clock display
		// only; the RTC, `clock` and `time <epoch>` stay UTC.
		float val;
		if (!cliFloat(&config[10], cliDefaults()->tz_offset, &val)) {
			snprintf(reply, CLI_REPLY_SIZE, "Error: expected %d..%d or default",
				 TZ_OFFSET_MIN, TZ_OFFSET_MAX);
		} else if (val < TZ_OFFSET_MIN || val > TZ_OFFSET_MAX) {
			snprintf(reply, CLI_REPLY_SIZE, "Error: offset range is %d..%d",
				 TZ_OFFSET_MIN, TZ_OFFSET_MAX);
		} else if (!tz_offset_valid(val)) {
			strcpy(reply, "Error: offset must be whole quarter hours (e.g. 5.5, 5.75)");
		} else {
			char hours[TZ_OFFSET_TEXT_LEN];
			_prefs->tz_offset = tz_offset_sanitize(val);
			savePrefs();
			tz_offset_format_hours(tz_offset_minutes(_prefs->tz_offset), hours, sizeof(hours));
			snprintf(reply, CLI_REPLY_SIZE, "OK - tz.offset=%s", hours);
		}
	} else if (memcmp(config, "gps diag", 8) == 0) {
		// set gps diag <0|1|on|off> — arm module-configuration reporting.
		// Not persisted: clears on reboot, by design.
		/* Not persisted, so "default" means the boot state: off. */
		int val = cliOnOff(config + 8, 0);
		if (val == 0 || val == 1) {
			gps_set_diag(val == 1);
			if (val == 1) {
				strcpy(reply, "OK - gps diag on; run 'gps off' then 'gps on', "
					      "then 'get gps diag'");
			} else {
				strcpy(reply, "OK - gps diag off");
			}
		} else {
			strcpy(reply, "usage: set gps diag <0|1|on|off>");
		}
	} else if (memcmp(config, "gps standby", 11) == 0) {
		// set gps standby <seconds> | default   (0 = always the full power-off)
		const char* arg = config + 11;
		while (*arg == ' ') arg++;
		char* end = NULL;
		unsigned long parsed = strtoul(arg, &end, 10);
		bool is_default = strcmp(arg, "default") == 0;
		if (!is_default && (*arg == '\0' || end == arg || *end != '\0' || parsed > GPS_INTERVAL_MAX_SEC)) {
			strcpy(reply, "usage: set gps standby <seconds> | default  (0 = always power off)");
		} else {
			uint32_t val = is_default ? GPS_STANDBY_MAX_DEFAULT_SEC : (uint32_t)parsed;
			_prefs->gps_standby_max = val;
			gps_set_standby_max_sec(val);            // applies at the next standby
			savePrefs();
			snprintf(reply, CLI_REPLY_SIZE, "OK - gps standby=%u s", (unsigned)val);
		}
	} else if (memcmp(config, "gps duty", 8) == 0) {
		// set gps duty <seconds> | default   (0 = always on)
		const char* arg = config + 8;
		while (*arg == ' ') arg++;
		uint32_t val = 0;
		bool ok = true;
		if (*arg == '\0') {
			ok = false;
		} else if (strcmp(arg, "default") == 0) {
			val = _callbacks->getDefaultGpsIntervalSec();
		} else {
			char* end = NULL;
			unsigned long parsed = strtoul(arg, &end, 10);
			// reject non-numeric, fractions, or trailing garbage
			if (end == arg || *end != '\0') ok = false;
			else val = (uint32_t)parsed;
		}
		if (!ok) {
			strcpy(reply, "usage: set gps duty <seconds> | default  (0 = always on)");
		} else {
			val = clampGpsInterval(val);  // 0 = always on
			_prefs->gps_interval = val;
			gps_set_poll_interval_sec(val);          // apply live
			savePrefs();
			if (val == 0) strcpy(reply, "OK - gps duty=0 (always on)");
			else snprintf(reply, CLI_REPLY_SIZE, "OK - gps duty=%u s", (unsigned)val);
		}
	} else if (memcmp(config, "meshtimesync ", 13) == 0) {
		int on = cliOnOff(&config[13], cliDefaults()->meshtimesync);
		if (_callbacks->getMeshTimeSync() == nullptr) {
			strcpy(reply, "not available");
		} else if (on < 0) {
			strcpy(reply, "Error: must be on, off or default");
		} else {
			_prefs->meshtimesync = (uint8_t)on;
			savePrefs();
			snprintf(reply, CLI_REPLY_SIZE, "OK - meshtimesync %s", on ? "on" : "off");
		}
	} else {
		snprintf(reply, replyCap(sender_timestamp), "unknown config: %s", config);
	}
}


#ifndef ZEPHCORE_COMPANION  /* the companion has no region map */

/* ---- region CLI (upstream CommonCLI::handleRegionCmd) ---- */

/* parseTextParts needs a writable command; ours arrives const. The copy lives
 * here, not in handleCommand, so it costs stack only for a region command. */
__attribute__((noinline)) void CommonCLI::handleRegionCmdCopy(uint32_t sender_timestamp, const char* command, char* reply) {
	char buf[CLI_REPLY_SIZE];
	strncpy(buf, command, sizeof(buf) - 1);
	buf[sizeof(buf) - 1] = 0;
	handleRegionCmd(sender_timestamp, buf, reply);
}

static char* skipSpaces(char* s) {
	while (*s == ' ') s++;
	return s;
}

static void rtrimSpaces(char* s) {
	char* e = s + strlen(s);
	while (e > s && e[-1] == ' ') *--e = '\0';
}

static char* takeToken(char** cursor) {
	char* p = skipSpaces(*cursor);
	if (*p == '\0') { *cursor = p; return nullptr; }
	char* tok = p;
	while (*p && *p != ' ') p++;
	if (*p) *p++ = '\0';
	*cursor = p;
	return tok;
}

static char* splitNameJump(char* tok) {
	for (char* q = tok; *q; q++) {
		if (*q == '|' || *q == ',') {
			*q = '\0';
			char* jump = skipSpaces(q + 1);
			rtrimSpaces(jump);
			return jump;
		}
	}
	return nullptr;
}

static bool processRegionDefSegment(RegionMap* map, char* tok, RegionEntry** cursor, char* reply, int cap) {
	char* jump = splitNameJump(tok);
	char* name = skipSpaces(tok);
	if (*name == '\0') { snprintf(reply, cap, "Err - empty name"); return false; }
	if (jump && *jump == '\0') { snprintf(reply, cap, "Err - empty jump"); return false; }

	RegionEntry* r = map->putRegion(name, (*cursor)->id);
	if (r == NULL) { snprintf(reply, cap, "Err - put failed: %s", name); return false; }
	r->flags = 0;

	if (jump) {
		RegionEntry* j = map->findByNamePrefix(jump);
		if (j == NULL) { snprintf(reply, cap, "Err - unknown jump: %s", jump); return false; }
		*cursor = j;
	} else {
		*cursor = r;
	}
	return true;
}

void CommonCLI::handleRegionCmd(uint32_t sender_timestamp, char* command, char* reply) {
	reply[0] = 0;
	// ZEPHCORE: upstream writes up to 160 bytes; a remote reply behind a reflected
	// "xx|" prefix has only CLI_REMOTE_REPLY_SIZE - 3, so a large region map
	// overran the caller's buffer by 2 bytes.
	const int cap = replyCap(sender_timestamp) < 160 ? (int)replyCap(sender_timestamp) : 160;

	// `region def`: must run before parseTextParts mutates the buffer
	char* cmd = skipSpaces(command);
	if (strncmp(cmd, "region def", 10) == 0 && (cmd[10] == ' ' || cmd[10] == '\0')) {
		char* payload = skipSpaces(cmd + 10);
		rtrimSpaces(payload);
		if (*payload == '\0') { snprintf(reply, cap, "Err - empty def"); return; }

		RegionEntry* cursor = &_region_map->getWildcard();
		for (char* tok; (tok = takeToken(&payload)) != nullptr; ) {
			if (!processRegionDefSegment(_region_map, tok, &cursor, reply, cap)) return;
		}
		_region_map->exportTo(reply, cap);
		return;
	}

	const char* parts[4];
	int n = mesh::Utils::parseTextParts(command, parts, 4, ' ');
	if (n == 1) {
		_region_map->exportTo(reply, cap);
	} else if (n >= 2 && strcmp(parts[1], "load") == 0) {
		_callbacks->startRegionsLoad();
	} else if (n >= 2 && strcmp(parts[1], "save") == 0) {
		_prefs->discovery_mod_timestamp = getRTCClock()->getCurrentTime();   // this node is now 'modified' (for discovery info)
		savePrefs();
		bool success = _callbacks->saveRegions();
		strcpy(reply, success ? "OK" : "Err - save failed");
	} else if (n >= 3 && strcmp(parts[1], "allowf") == 0) {
		auto region = _region_map->findByNamePrefix(parts[2]);
		if (region) {
			region->flags &= ~REGION_DENY_FLOOD;
			strcpy(reply, "OK");
		} else {
			strcpy(reply, "Err - unknown region");
		}
	} else if (n >= 3 && strcmp(parts[1], "denyf") == 0) {
		auto region = _region_map->findByNamePrefix(parts[2]);
		if (region) {
			region->flags |= REGION_DENY_FLOOD;
			strcpy(reply, "OK");
		} else {
			strcpy(reply, "Err - unknown region");
		}
	} else if (n >= 3 && strcmp(parts[1], "get") == 0) {
		auto region = _region_map->findByNamePrefix(parts[2]);
		if (region) {
			auto parent = _region_map->findById(region->parent);
			if (parent && parent->id != 0) {
				sprintf(reply, " %s (%s) %s", region->name, parent->name, (region->flags & REGION_DENY_FLOOD) ? "" : "F");
			} else {
				sprintf(reply, " %s %s", region->name, (region->flags & REGION_DENY_FLOOD) ? "" : "F");
			}
		} else {
			strcpy(reply, "Err - unknown region");
		}
	} else if (n >= 3 && strcmp(parts[1], "home") == 0) {
		auto home = _region_map->findByNamePrefix(parts[2]);
		if (home) {
			_region_map->setHomeRegion(home);
			sprintf(reply, " home is now %s", home->name);
		} else {
			strcpy(reply, "Err - unknown region");
		}
	} else if (n == 2 && strcmp(parts[1], "home") == 0) {
		auto home = _region_map->getHomeRegion();
		sprintf(reply, " home is %s", home ? home->name : "*");
	} else if (n >= 3 && strcmp(parts[1], "default") == 0) {
		if (strcmp(parts[2], "<null>") == 0) {
			_region_map->setDefaultRegion(NULL);
			_callbacks->onDefaultRegionChanged(NULL);
			_callbacks->saveRegions();  // persist in one atomic step
			sprintf(reply, " default scope is now <null>");
		} else {
			auto def = _region_map->findByNamePrefix(parts[2]);
			if (def == NULL) {
				def = _region_map->putRegion(parts[2], 0);  // auto-create the default region
			}
			if (def) {
				def->flags = 0;   // make sure allow flood enabled
				_region_map->setDefaultRegion(def);
				_callbacks->onDefaultRegionChanged(def);
				_callbacks->saveRegions();  // persist in one atomic step
				sprintf(reply, " default scope is now %s", def->name);
			} else {
				strcpy(reply, "Err - region table full");
			}
		}
	} else if (n == 2 && strcmp(parts[1], "default") == 0) {
		auto def = _region_map->getDefaultRegion();
		sprintf(reply, " default scope is %s", def ? def->name : "<null>");
	} else if (n >= 3 && strcmp(parts[1], "put") == 0) {
		auto parent = n >= 4 ? _region_map->findByNamePrefix(parts[3]) : &(_region_map->getWildcard());
		if (parent == NULL) {
			strcpy(reply, "Err - unknown parent");
		} else {
			auto region = _region_map->putRegion(parts[2], parent->id);
			if (region == NULL) {
				strcpy(reply, "Err - unable to put");
			} else {
				region->flags = 0;   // New default: enable flood
				strcpy(reply, "OK - (flood allowed)");
			}
		}
	} else if (n >= 3 && strcmp(parts[1], "remove") == 0) {
		auto region = _region_map->findByName(parts[2]);
		if (region) {
			if (_region_map->removeRegion(*region)) {
				/* the default scope ends with its region */
				_callbacks->onDefaultRegionChanged(_region_map->getDefaultRegion());
				strcpy(reply, "OK");
			} else {
				strcpy(reply, "Err - not empty");
			}
		} else {
			strcpy(reply, "Err - not found");
		}
	} else if (n >= 3 && strcmp(parts[1], "list") == 0) {
		uint8_t mask = 0;
		bool invert = false;
		
		if (strcmp(parts[2], "allowed") == 0) {
			mask = REGION_DENY_FLOOD;
			invert = false;  // list regions that DON'T have DENY flag
		} else if (strcmp(parts[2], "denied") == 0) {
			mask = REGION_DENY_FLOOD;
			invert = true;   // list regions that DO have DENY flag
		} else {
			strcpy(reply, "Err - use 'allowed' or 'denied'");
			return;
		}
		
		int len = _region_map->exportNamesTo(reply, cap, mask, invert);
		if (len == 0) {
			strcpy(reply, "-none-");
		}
	} else {
		strcpy(reply, "Err - ??");
	}
}

#endif  /* ZEPHCORE_COMPANION */

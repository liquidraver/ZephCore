/*
 * SPDX-License-Identifier: MIT
 * ZephCore - shared composition root of the server roles (USB CLI, Event-Driven)
 *
 * The repeater and the room server both run from here: server_main() is
 * called by main_repeater.cpp / main_room_server.cpp with the role's
 * ServerRole.  Servers use the USB serial CLI for configuration (no BLE).
 */

#include <stdio.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(zephcore_server_main, CONFIG_ZEPHCORE_MAIN_LOG_LEVEL);

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/sys/ring_buffer.h>
#include <zephyr/drivers/hwinfo.h>
#include <zephyr/sys/reboot.h>
#include "oled_power.h"
#include "boot_prefs.h"

/* BLE controller assert handler — BT is compiled even for the servers (via zephcore_common.conf) */
#if IS_ENABLED(CONFIG_BT_CTLR_ASSERT_HANDLER)
extern "C" void bt_ctlr_assert_handle(char *file, uint32_t line)
{
	LOG_ERR("!!! BLE CONTROLLER ASSERT: %s:%u !!!", file ? file : "?", line);
	k_sleep(K_MSEC(100));
	sys_reboot(SYS_REBOOT_COLD);
}
#endif

/* USB CDC ACM init + 1200-baud DFU + DTR callbacks (shared with companion).
 * Gated on the class driver, as the CMake condition that compiles
 * ZephyrUSBCDC.cpp: the DT node can exist without it. */
#define ZEPHCORE_USB_STACK \
	(IS_ENABLED(CONFIG_USB_CDC_ACM) || IS_ENABLED(CONFIG_USBD_CDC_ACM_CLASS))

#if ZEPHCORE_USB_STACK && !IS_ENABLED(CONFIG_CDC_ACM_SERIAL_INITIALIZE_AT_BOOT)
#include <ZephyrUSBCDC.h>
#endif

#include "server_main_common.h"
#include "mesh_events.h"
#include <app/LowBattery.h>
#include "../adapters/datastore/ZephyrFsFormat.h"
#include <helpers/LoopWakeStats.h>
#include <helpers/pm_sleep_guard.h>
#include <Serial.h>
#include <adapters/clock/ZephyrRTCDiscover.h>
#include <ZephyrSensorManager.h>
#if IS_ENABLED(CONFIG_ZEPHCORE_RADIACODE)
#include <ZephyrRadiacode.h>
#endif
#include <zephyr_poweroff.h>
#if IS_ENABLED(CONFIG_ZEPHCORE_ROLE_FORWARDER)
#include <helpers/ForwarderPolicy.h>
#endif

/* UI subsystem (display, buttons, buzzer) */
#include "ui_task.h"
#include "ui_radio_state.h"
#if IS_ENABLED(CONFIG_ZEPHCORE_UI_DISPLAY)
#include "display.h"
#endif

/* A real ui_* implementation is linked (not the headless stubs). Mirrors the
 * CMake condition that selects the stubs, not the display devicetree node. */
#define ZEPHCORE_HAS_UI (IS_ENABLED(CONFIG_ZEPHCORE_UI_DESIGN_BUTTON) || \
			 IS_ENABLED(CONFIG_ZEPHCORE_UI_DESIGN_JOYSTICK))

#if IS_ENABLED(CONFIG_ZEPHCORE_WIFI_OTA)
#include "wifi_ota.h"
#endif
#if IS_ENABLED(CONFIG_ZEPHCORE_GDFU)
#include "gdfu_target.h"
#endif

/* LED configuration */
/* With a PWM LED, led0 is the same pin and belongs to the PWM driver. */
#if DT_NODE_HAS_PROP(DT_ALIAS(led0), gpios) && !IS_ENABLED(CONFIG_ZEPHCORE_LED_PWM)
#define LED0_NODE DT_ALIAS(led0)
static const struct gpio_dt_spec led0 = GPIO_DT_SPEC_GET(LED0_NODE, gpios);
#endif
#if DT_NODE_HAS_PROP(DT_ALIAS(led1), gpios)
#define LED1_NODE DT_ALIAS(led1)
static const struct gpio_dt_spec led1 = GPIO_DT_SPEC_GET(LED1_NODE, gpios);
#endif

/* USB CLI configuration */
#define USB_RING_BUF_SIZE 512
#define CLI_LINE_BUF_SIZE 256

/* Event bits: the shared ones are in mesh_events.h. */
#define MESH_EVENT_INIT_ADVERT   BIT(MESH_EVENT_ROLE_BASE)      /* Deferred boot advert — send on main thread */
#define MESH_EVENT_WAKE          BIT(MESH_EVENT_ROLE_BASE + 1)  /* Off-main state set; run loop() promptly */
#define MESH_EVENT_RADIACODE     BIT(MESH_EVENT_ROLE_BASE + 2)  /* Radiacode BLE step or timer (ZephyrRadiacode.h) */
#define MESH_EVENT_PERSIST       BIT(MESH_EVENT_ROLE_BASE + 3)  /* Flush deferred writes: a reboot/power-off waits on it */
#define MESH_EVENT_ALL           (MESH_EVENT_LORA_RX | MESH_EVENT_LORA_TX_DONE | MESH_EVENT_CLI_RX | MESH_EVENT_MAINTENANCE | MESH_EVENT_GPS_ACTION | MESH_EVENT_TX_DRAIN | MESH_EVENT_INIT_ADVERT | MESH_EVENT_WAKE | MESH_EVENT_RADIACODE | MESH_EVENT_PERSIST)

/* Maintenance is deadline-driven: after every pass a one-shot is armed for the
 * mesh's soonest deadline. MAINTENANCE_BACKSTOP_MS caps the wait,
 * MAINTENANCE_MIN_MS floors it. */
#define MAINTENANCE_BACKSTOP_MS CONFIG_ZEPHCORE_MAINTENANCE_BACKSTOP_MS
#define MAINTENANCE_MIN_MS      50

/* Event object for mesh loop */
static struct k_event mesh_events;

/* USB CDC state */
static const struct device *usb_dev;
static uint8_t usb_ring_buf_data[USB_RING_BUF_SIZE];
static struct ring_buf usb_ring_buf;
static char cli_line_buf[CLI_LINE_BUF_SIZE];
static char cli_reply_buf[256];
static uint16_t cli_line_idx;
/* Last byte seen by cli_rx_bytes, for collapsing CRLF/LFCR pairs. Persists
 * across calls, so a pair split across two USB packets still
 * compares correctly. */
static uint8_t cli_prev_byte;

/* The whole CLI runs on the MAIN thread: byte assembly and echo
 * (cli_rx_bytes) as well as handleCommand(), which mutates the lock-free
 * packet pool / dispatcher that loop() also touches.  Keeping the echo there
 * too makes main the console's only writer, so an echoed keystroke can never
 * land inside a packet-log line (it did when the echo ran on sysworkq, which
 * preempts main).  A finished line still passes through the queue. */
struct cli_cmd_line { char buf[CLI_LINE_BUF_SIZE]; };
K_MSGQ_DEFINE(cli_cmd_queue, sizeof(struct cli_cmd_line), 4, 4);

/* Set by the ISR when usb_ring_buf is full and it stopped reading the port;
 * main re-enables RX once it has drained the ring.  Unread bytes wait in the
 * USB driver (the host is NAKed), so a long paste is never cut. */
static atomic_t cli_rx_paused;

/* Work items for event-driven processing */
static void maintenance_timer_fn(struct k_timer *timer);
static void tx_drain_work_fn(struct k_work *work);
static void initial_advert_work_fn(struct k_work *work);
K_WORK_DELAYABLE_DEFINE(tx_drain_work, tx_drain_work_fn);
#if IS_ENABLED(CONFIG_ZEPHCORE_ROLE_FORWARDER)
/* The forwarder's second radio has its own send queue, so its own drain wake:
 * one shared delayable would let one side's reschedule push back the other's. */
K_WORK_DELAYABLE_DEFINE(tx_drain_work_b, tx_drain_work_fn);
#endif
K_WORK_DELAYABLE_DEFINE(initial_advert_work, initial_advert_work_fn);

/* One-shot maintenance wake, re-armed after every loop pass (see
 * arm_maintenance_wake).  Not periodic — the period is the deadline. */
K_TIMER_DEFINE(maintenance_timer, maintenance_timer_fn, NULL);

/* The running role; set by server_main() once the mesh is wired up, and the
 * guard for every path that can run before that. */
#ifdef ZEPHCORE_LORA
static const ServerRole *server_role;
static void refresh_ui_radio_state(void);

/* The thread running server_event_loop(), once it is running. */
static k_tid_t mesh_thread;
static K_SEM_DEFINE(persist_done, 0, 1);

/* Bounds a reboot/power-off requested off the main thread, as the companion's:
 * past this the node goes down anyway rather than hang on a wedged main thread. */
#define PERSIST_WAIT_MS 5000

/* zephyr_poweroff.h: every clean reboot and power-off path calls this. */
extern "C" void zephcore_persist_before_off(void)
{
	if (!server_role) {
		return;
	}
	if (!mesh_thread || k_current_get() == mesh_thread) {
		server_role->flush_pending();
		return;
	}
	/* The mesh state belongs to the main thread: hand the flush over. */
	k_sem_reset(&persist_done);
	k_event_post(&mesh_events, MESH_EVENT_PERSIST);
	if (k_sem_take(&persist_done, K_MSEC(PERSIST_WAIT_MS)) != 0) {
		LOG_WRN("persist before off: main thread did not flush in %d ms",
			PERSIST_WAIT_MS);
	}
}
#endif

/* Print string to USB serial */
static void cli_print(const char *str)
{
	if (!usb_dev) return;
	while (*str) {
		uart_poll_out(usb_dev, *str++);
	}
}

/* Arduino's `Serial` for upstream-text CLI output (compat/Serial.h). */
ConsoleSerial Serial;

size_t ConsoleSerial::write(const uint8_t *buffer, size_t size)
{
	if (!usb_dev) return 0;
	for (size_t i = 0; i < size; i++) {
		uart_poll_out(usb_dev, buffer[i]);
	}
	return size;
}

/* USB CDC UART interrupt callback */
static void cli_uart_isr(const struct device *dev, void *user_data)
{
	ARG_UNUSED(user_data);

	for (;;) {
		uart_irq_update(dev);
		if (uart_irq_is_pending(dev) <= 0) {
			break;
		}

		if (uart_irq_rx_ready(dev)) {
			uint8_t buf[64];
			uint32_t room = MIN(sizeof(buf), ring_buf_space_get(&usb_ring_buf));
			if (room == 0) {
				/* Ring full: stop reading, main resumes (cli_rx_paused). */
				atomic_set(&cli_rx_paused, 1);
				uart_irq_rx_disable(dev);
				k_event_post(&mesh_events, MESH_EVENT_CLI_RX);
				break;
			}
			int recv_len = uart_fifo_read(dev, buf, room);
			if (recv_len > 0) {
				ring_buf_put(&usb_ring_buf, buf, recv_len);
				k_event_post(&mesh_events, MESH_EVENT_CLI_RX);
			}
		}
	}
}

#if IS_ENABLED(CONFIG_ZEPHCORE_PACKET_LOGGING)
/* A packet line ended the echo of a half-typed command (helpers/PacketLog.h).
 * Main thread only, like everything that writes the console. */
static bool cli_echo_cut;

extern "C" void zc_console_line_start(void)
{
	if (cli_line_idx > 0 && !cli_echo_cut) {
		cli_print("\r\n");
		cli_echo_cut = true;
	}
}

/* Before echoing more of a cut command, reprint what was typed so far. */
static void cli_echo_resume(void)
{
	if (cli_echo_cut && usb_dev) {
		for (uint16_t i = 0; i < cli_line_idx; i++) {
			uart_poll_out(usb_dev, cli_line_buf[i]);
		}
	}
	cli_echo_cut = false;
}
#else
static inline void cli_echo_resume(void) {}
#endif

/* CLI RX, on the main thread - assembles line-based CLI commands.
 * Matches Arduino behavior: echo each char, then "  -> reply" on enter.
 * Returns true after queueing one finished line (the caller runs it before
 * reading on, so a pasted block cannot overflow the 4-deep queue), false once
 * the ring is empty.
 */
static bool cli_rx_bytes(void)
{
	uint8_t byte;

	while (ring_buf_get(&usb_ring_buf, &byte, 1) == 1) {
		const uint8_t prev = cli_prev_byte;
		cli_prev_byte = byte;

		/* Process the command on \r or \n, collapsing a CRLF pair: skip a terminator
		 * that directly follows a different one. Blank lines are dispatched
		 * (`region load` commits on one). */
		if (byte == '\r' || byte == '\n') {
			if ((prev == '\r' || prev == '\n') && byte != prev) {
				continue;   /* tail of a CRLF/LFCR pair */
			}
			cli_line_buf[cli_line_idx] = '\0';

			/* Debug: log received command */
			if (cli_line_idx > 0) {
				LOG_INF("CLI cmd len=%d: %.40s%s", cli_line_idx,
					cli_line_buf, cli_line_idx > 40 ? "..." : "");
			}

			/* Queue it for process_cli_commands(), which the caller
			 * runs before reading on; the reply + trailing newline are
			 * emitted there. */
			struct cli_cmd_line c;
			strncpy(c.buf, cli_line_buf, sizeof(c.buf) - 1);
			c.buf[sizeof(c.buf) - 1] = '\0';
			cli_line_idx = 0;
			cli_echo_resume();   /* nothing left to reprint: just clears */
			if (k_msgq_put(&cli_cmd_queue, &c, K_NO_WAIT) == 0) {
				return true;
			}
			cli_print("\r\n  -> busy\r\n");
		} else if (byte == 0x7F || byte == 0x08) {
			/* Backspace - echo backspace sequence */
			if (cli_line_idx > 0) {
				cli_echo_resume();
				cli_line_idx--;
				if (usb_dev) {
					uart_poll_out(usb_dev, '\b');
					uart_poll_out(usb_dev, ' ');
					uart_poll_out(usb_dev, '\b');
				}
			}
		} else if (cli_line_idx < sizeof(cli_line_buf) - 1) {
			/* Echo character back (like Arduino) */
			cli_echo_resume();
			if (usb_dev) {
				uart_poll_out(usb_dev, byte);
			}
			cli_line_buf[cli_line_idx++] = (char)byte;
		}
	}
	return false;
}

#ifdef ZEPHCORE_LORA
/* Run queued CLI commands on the MAIN thread (see cli_cmd_queue).  Output is
 * "\r\n", then "  -> reply\r\n" when there is a reply: the same bytes as the
 * old inline path, but the echoed line is ended BEFORE the command runs, so
 * one that prints straight to the console (get acl) starts on its own line. */
static void process_cli_commands(void)
{
	struct cli_cmd_line c;
	while (server_role && k_msgq_get(&cli_cmd_queue, &c, K_NO_WAIT) == 0) {
		cli_reply_buf[0] = '\0';
		cli_print("\r\n");
		server_role->handle_command(c.buf, cli_reply_buf);
		refresh_ui_radio_state();
		if (cli_reply_buf[0] != '\0') {
			cli_print("  -> ");
			cli_print(cli_reply_buf);
			cli_print("\r\n");
		}
	}
}
#endif

/* Maintenance deadline expired — wake the mesh loop to run the pass. */
static void maintenance_timer_fn(struct k_timer *timer)
{
	ARG_UNUSED(timer);
	k_event_post(&mesh_events, MESH_EVENT_MAINTENANCE);
}

/* Ask the mesh for its soonest pending deadline and arm the one-shot for it,
 * after every loop pass. The backstop is a ceiling on the wait, so it must
 * stay well above the shortest recurring deadline. */
static void arm_maintenance_wake(void)
{
	uint32_t delay = MAINTENANCE_BACKSTOP_MS;
	uint32_t next = MAINTENANCE_BACKSTOP_MS;

#ifdef ZEPHCORE_LORA
	if (server_role) {
		next = server_role->mesh->msUntilNextMaintenance();
		if (server_role->mesh_b) {
			next = mesh::maintenanceSooner(next, server_role->mesh_b->msUntilNextMaintenance());
		}

		if (next < delay) {
			delay = next;
		}
	}
#endif

	if (delay < MAINTENANCE_MIN_MS) {
		delay = MAINTENANCE_MIN_MS;
	}

	/* Both figures, because which one is binding is the whole diagnosis:
	 *   next=15000 armed=15000  — a real deadline won; working as intended
	 *   next=15000 armed=5000   — the backstop is clamping (it must stay
	 *                             above the noise-floor/CAD intervals)
	 *   next=0     armed=50     — a deadline reports due but its state is
	 *                             not advancing; repeated = spin
	 * mesh::MAINTENANCE_IDLE (0x7FFFFFFF) as `next` means nothing pending. */
	LOG_DBG("maint: next=%u armed=%u", (unsigned)next, (unsigned)delay);

	k_timer_start(&maintenance_timer, K_MSEC(delay), K_NO_WAIT);
}

#ifdef ZEPHCORE_LORA
/* LoRa RX callback - called from ISR context when packet received */
static void lora_rx_callback(void *user_data)
{
	ARG_UNUSED(user_data);
	k_event_post(&mesh_events, MESH_EVENT_LORA_RX);
}

/* LoRa TX complete callback */
static void lora_tx_done_callback(void *user_data)
{
	ARG_UNUSED(user_data);
	k_event_post(&mesh_events, MESH_EVENT_LORA_TX_DONE);
}

/* TX drain — Dispatcher queued a packet with a delay.
 * Schedule a precise wake so checkSend runs when the delay expires. */
static void tx_drain_work_fn(struct k_work *work)
{
	ARG_UNUSED(work);
	k_event_post(&mesh_events, MESH_EVENT_TX_DRAIN);
}

/* Deferred initial advertisement — gives GPS time to get a fix at boot.
 * Runs on sysworkq (the 10 s delay timer), so it must NOT send the advert
 * here: sendSelfAdvertisement() mutates the packet pool / dispatcher shared
 * with loop().  Post an event and let the main thread send it. */
static void initial_advert_work_fn(struct k_work *work)
{
	ARG_UNUSED(work);
	k_event_post(&mesh_events, MESH_EVENT_INIT_ADVERT);
}

/* user_data is the side's drain work (tx_drain_work, tx_drain_work_b). */
static void tx_queued_callback(uint32_t delay_ms, void *user_data)
{
	k_work_reschedule((struct k_work_delayable *)user_data, K_MSEC(delay_ms));
}

/* Off-main code (MQTT CONNACK, SNTP) set state that loop() must drain.  Post
 * only — this runs on the MQTT publisher / WiFi thread, and k_event_post is
 * the sole thing safe to do from there. */
static void wake_callback(void *user_data)
{
	ARG_UNUSED(user_data);
	k_event_post(&mesh_events, MESH_EVENT_WAKE);
}
#endif

/* Global instances */
mesh::ZephyrRTCClock rtc_clock;

/* GPS event callback - called when GPS work handlers need the main thread
 * to process a state transition (wake from standby, fix done, timeout).
 * Runs from system work queue context — just posts an event, no blocking. */
static void gps_event_callback(void)
{
	k_event_post(&mesh_events, MESH_EVENT_GPS_ACTION);
}

#if IS_ENABLED(CONFIG_ZEPHCORE_RADIACODE)
/* BLE callbacks and the reader's timer: wake the main loop. */
static void radiacode_event_callback(void)
{
	k_event_post(&mesh_events, MESH_EVENT_RADIACODE);
}
#endif

static RepeaterDataStore data_store;

static uint32_t rtc_now(void)
{
	return rtc_clock.getCurrentTime();
}

/* GPS fix callback (main thread, from gps_process_event()) - syncs RTC from
 * GPS time.
 * Servers do NOT update prefs lat/lon from GPS — prefs coordinates are the
 * user's manually-set position used for adverts.  Precise GPS position is
 * served only via telemetry requests (gps_get_last_known_position). */
static void gps_fix_callback(double lat, double lon, int64_t utc_time)
{
	if (utc_time > 0) {
		LOG_INF("GPS fix: RTC sync time=%lld", utc_time);
		rtc_clock.setCurrentTime((uint32_t)utc_time);
#ifdef ZEPHCORE_LORA
		/* Arm the mesh time-sync drift envelope. */
		if (server_role) {
			server_role->note_gps_time_sync();
		}
#endif
	}

	/* The live position: `gps setloc` and `gps advert share` read it. */
	sensors.node_lat = lat;
	sensors.node_lon = lon;

	int lat_deg = (int)lat;
	int lon_deg = (int)lon;
	int lat_frac = (int)((lat - lat_deg) * 1000000);
	int lon_frac = (int)((lon - lon_deg) * 1000000);
	if (lat_frac < 0) lat_frac = -lat_frac;
	if (lon_frac < 0) lon_frac = -lon_frac;
	LOG_INF("GPS fix: lat=%d.%06d lon=%d.%06d",
		lat_deg, lat_frac, lon_deg, lon_frac);
}

#ifdef ZEPHCORE_LORA
mesh::ZephyrBoard zephyr_board;

static uint16_t get_battery_mv(void)
{
	return zephyr_board.getBattMilliVolts();
}

/* Radio is constructed with no prefs pointer; server_main() binds it to the
 * role's _prefs via setPrefs() before the role's begin(). */

static const struct device *const lora_dev = DEVICE_DT_GET(DT_ALIAS(lora0));
mesh::LoRaRadio lora_radio(lora_dev, zephyr_board);
#if IS_ENABLED(CONFIG_ZEPHCORE_ROLE_FORWARDER)
static const struct device *const lora_dev_b = DEVICE_DT_GET(DT_ALIAS(lora1));
mesh::LoRaRadio lora_radio_b(lora_dev_b, zephyr_board);
#endif

mesh::ZephyrMillisecondClock ms_clock;
mesh::ZephyrRNG zephyr_rng;
SimpleMeshTables mesh_tables;

/* Strong override of the weak stub in ui_mesh_actions_stubs.c: keep the prefs
 * copy in step when the LEDs page toggles, so "get leds" reports what the node
 * is actually doing. RAM only — a server has no deferred-save path off the UI
 * thread, so a UI toggle lasts until reboot; "set leds" is what persists. */
extern "C" void mesh_set_leds_disabled(bool disabled)
{
	if (server_role) {
		server_role->prefs->leds_disabled = disabled ? 1 : 0;
	}
}

static void refresh_ui_radio_state(void)
{
	if (!server_role) {
		return;
	}

	ui_push_radio_state(lora_radio);
}
#endif

#ifdef ZEPHCORE_LORA
/* RX gain, duty cycle, CAD and side detectors from one radio's prefs. */
static void apply_radio_prefs(mesh::LoRaRadio &radio, NodePrefs *prefs, CommonCLICallbacks *callbacks)
{
	/* Apply RX boost and duty cycle from prefs */
	radio.setRxBoost(prefs->rx_boost != 0);
	radio.setFemRxEnable(prefs->fem_rxgain != 0);
	radio.enableRxDutyCycle(prefs->rx_duty_cycle != 0);
	radio.setCadParams(prefs->cad_auto != 0, prefs->cad_offset,
				prefs->probe_interval, prefs->cad_busycap,
				prefs->cad_base);
	/* Write back the (offset, base) actually in force.  setCadParams() may
	 * have re-anchored the offset across a base-table change, and the pair
	 * has to be persisted for the NEXT upgrade to have an anchor of its own.
	 * Guarded so a node whose base has not moved never writes flash at boot. */
	if (prefs->cad_base != radio.cadBasePeak() ||
	    prefs->cad_offset != radio.getCadOffset()) {
		prefs->cad_offset = radio.getCadOffset();
		prefs->cad_base = radio.cadBasePeak();
		callbacks->savePrefs();
	}

	/* LR2021 side detectors (multi-SF RX) from prefs.  extra_sf is a
	 * zero-terminated list; a rejected set (SF/BW changed since it was
	 * saved) just leaves the feature off, and non-LR2021 radios report it
	 * unsupported. */
	{
		uint8_t n = 0;
		while (n < EXTRA_SF_MAX && prefs->extra_sf[n] != 0) n++;
		if (n > 0 && !radio.configSideDetectors(prefs->extra_sf, n)) {
			LOG_WRN("extra.sf %u SFs rejected for current SF/BW — side detectors off", n);
		}
	}
}
#endif

/* Server event loop */
static void server_event_loop(void)
{
	LOG_INF("starting event-driven loop");
#ifdef ZEPHCORE_LORA
	mesh_thread = k_current_get();
#endif

	/* Print startup banner (no prompt - Arduino style) */
	cli_print("\r\n=== ZephCore ");
	cli_print(server_role->name);
	cli_print(" ===\r\n");

	/* Eco kept from the last run applies before the first wait. */
	low_battery_tick();

	/* Arm the first maintenance wake; every pass below re-arms it. */
	arm_maintenance_wake();

	for (;;) {
		/* Wait for any mesh event - blocks until signaled */
		uint32_t events = k_event_wait(&mesh_events, MESH_EVENT_ALL, false, K_FOREVER);
		k_event_clear(&mesh_events, events);
		loopWakeNote(events);

#ifdef ZEPHCORE_LORA
		/* A reboot/power-off on another thread is waiting for this. */
		if (events & MESH_EVENT_PERSIST) {
			server_role->flush_pending();
			k_sem_give(&persist_done);
		}
#endif

		/* GPS state transitions must run on main thread (GNSS driver
		 * modem_chat blocks on system work queue semaphore). */
		if (events & MESH_EVENT_GPS_ACTION) {
			gps_process_event();
			ui_set_gps_available(gps_is_available());  /* the boot probe may clear it */
		}

#if IS_ENABLED(CONFIG_ZEPHCORE_RADIACODE)
		if (events & MESH_EVENT_RADIACODE) {
			radiacode_process();
		}
#endif

		/* Console input: assemble + echo, then run each finished line here
		 * (main thread) BEFORE loop() drains any outbound packets it
		 * enqueued — keeps all mesh-state mutation, and every console
		 * write, on the main thread (see cli_cmd_queue). */
		if (events & MESH_EVENT_CLI_RX) {
			while (cli_rx_bytes()) {
#ifdef ZEPHCORE_LORA
				process_cli_commands();
#endif
			}
			if (atomic_cas(&cli_rx_paused, 1, 0) && usb_dev) {
				uart_irq_rx_enable(usb_dev);
			}
		}

#ifdef ZEPHCORE_LORA

		/* Deferred boot advert — sent on the main thread (see
		 * initial_advert_work_fn); loop() below drains the queued packet. */
		if (server_role && (events & MESH_EVENT_INIT_ADVERT)) {
			LOG_INF("Sending deferred initial advertisement");
			server_role->callbacks->sendSelfAdvertisement(500, false);
			if (server_role->callbacks_b) {
				server_role->callbacks_b->sendSelfAdvertisement(500, false);
			}
		}

		/* Packet processing — only on radio/CLI/TX events */
		if (server_role &&
		    (events & (MESH_EVENT_LORA_RX | MESH_EVENT_LORA_TX_DONE |
			       MESH_EVENT_CLI_RX | MESH_EVENT_TX_DRAIN |
			       MESH_EVENT_WAKE))) {
			server_role->loop();
		}
#endif

#ifdef ZEPHCORE_LORA
		/* Radio maintenance runs on every pass, whatever woke us: each item is
		 * deadline-gated, and on a busy node it rides along on packet wakes. After
		 * packet processing, so an inbound frame is handled first. */
		if (server_role) {
			server_role->mesh->maintenanceLoop();
			if (server_role->mesh_b) {
				server_role->mesh_b->maintenanceLoop();
			}
		}
#endif

		/* A maintenance deadline came due — run the time-based work too. */
		if (events & MESH_EVENT_MAINTENANCE) {
#ifdef ZEPHCORE_LORA
			/* Drive loop() so time-based actions (advert timers,
			 * tempradio set/revert, contacts flush, uplink status)
			 * still fire when no LoRa/CLI traffic wakes the loop. */
			if (server_role) {
				server_role->loop();
			}
#endif

#if ZEPHCORE_HAS_UI
			ui_set_clock(rtc_clock.getCurrentTime());
			/* Display offset only; the epoch above stays UTC. */
			if (server_role) {
				ui_set_tz(tz_offset_minutes(server_role->prefs->tz_offset));
			}

#ifdef ZEPHCORE_LORA
			/* Refresh live radio state (noise floor, TX power
			 * reduction, RX/TX mode, packet counters).  Headless
			 * servers compile this out entirely — every ui_set_*
			 * below it is a weak no-op there (ui_headless_stubs.c),
			 * so the whole block was pure work for nothing. */
			refresh_ui_radio_state();

			/* Battery is now refreshed lazily from ui_pages_render() with
			 * a 30 s freshness guard — no periodic ADC fire here. */
#endif
#endif /* ZEPHCORE_HAS_UI */
		}

		/* Rides on whatever woke the loop. */
		low_battery_tick();

		/* Re-arm for the soonest deadline this pass left behind.  Done for
		 * every wake, not just maintenance ones: a CLI command, an inbound
		 * packet or a GPS fix can all create or clear a deadline. */
		arm_maintenance_wake();
	}
}

int server_main(const ServerRole &role)
{
#ifdef ZEPHCORE_LORA
	/* Clear any stale bootloader magic from previous sessions.
	 * Prevents nRF52 boards from re-entering bootloader after reboot. */
	zephyr_board.clearBootloaderMagic();
#endif

	/* USB CDC init up front so the host can enumerate, then wait for the
	 * host to open the port (DTR asserted) — event-driven via the usbd
	 * message callback.  Unplugged → 2 s timeout, no banner; attached →
	 * banner reaches the user the moment the port opens. */
#if ZEPHCORE_USB_STACK && DT_HAS_COMPAT_STATUS_OKAY(zephyr_cdc_acm_uart) && \
	!IS_ENABLED(CONFIG_CDC_ACM_SERIAL_INITIALIZE_AT_BOOT) && \
	(IS_ENABLED(CONFIG_USB_CDC_ACM) || IS_ENABLED(CONFIG_USBD_CDC_ACM_CLASS))
	zephcore_usbd_init();
	zephcore_usbd_wait_dtr(2000);
#endif
	LOG_INF("=== ZephCore %s starting ===", role.name);

#if IS_ENABLED(CONFIG_ZEPHCORE_WIFI_OTA)
	/* Confirm MCUboot image early — if we just booted after OTA,
	 * this marks the image as good so MCUboot keeps it. */
	wifi_ota_confirm_image();
#endif

	/* Configure LEDs */
#if DT_NODE_HAS_PROP(DT_ALIAS(led0), gpios) && !IS_ENABLED(CONFIG_ZEPHCORE_LED_PWM)
	if (gpio_is_ready_dt(&led0)) {
		gpio_pin_configure_dt(&led0, GPIO_OUTPUT_INACTIVE);
	}
#endif
#if DT_NODE_HAS_PROP(DT_ALIAS(led1), gpios)
	if (gpio_is_ready_dt(&led1)) {
		gpio_pin_configure_dt(&led1, GPIO_OUTPUT_INACTIVE);
	}
#endif

#if IS_ENABLED(CONFIG_ZEPHCORE_GDFU)
	/* `start gdfu` asked for this boot: no mesh, display dark, GPS off. */
	if (gdfu_target_take_request()) {
#if IS_ENABLED(CONFIG_ZEPHCORE_UI_DISPLAY)
		if (mc_display_init() == 0) {
			mc_display_off();
		}
#else
		oled_sleep();
#endif
		gps_ensure_power_state(false);
		gdfu_target_run();
		(void)rtc_clock.getCurrentTime();  /* backs the time up for the next boot */
		sys_reboot(SYS_REBOOT_COLD);
	}
#endif

	/* First boot on a volume that is not this role's: erase everything (LittleFS,
	 * bond NVS, QSPI). Self-limiting: this boot writes the role's data. */
	if (!data_store.hasRoleData()) {
		LOG_WRN("Volume holds no data for this role - formatting before first boot");
		if (!zephcore_fs_format_all(nullptr)) {
			LOG_ERR("First-boot format failed - /lfs is not mounted");
		}
	}

	/* Initialize the server data store */
	if (!data_store.begin()) {
		LOG_ERR("RepeaterDataStore init failed");
	}

	/* Initialize sensor manager */
	sensors.begin();
#ifdef ZEPHCORE_LORA
	zephyr_board.captureBootVoltage();
#endif
	/* Take the shutdown marker now, so it describes this boot only. */
	{
		uint8_t sdr = zephcore_shutdown_reason();

		if (sdr != ZC_SHUTDOWN_NONE) {
			LOG_INF("Last shutdown: %s", zephcore_shutdown_reason_str(sdr));
		}
	}

	/* Restore wall-clock time from a battery-backed hardware RTC if present
	 * (shown tagged "L" until the next GPS/CLI sync; no-op if no RTC). */
	{
		uint32_t rtc_epoch;
		if (zephcore_rtc_restore(&rtc_epoch)) {
			rtc_clock.seedCurrentTime(rtc_epoch);
		}
	}

	/* GPS callbacks only.  Duty interval and repeater mode are applied by
	 * apply_boot_prefs() after loadPrefs() below. */
	if (gps_is_available()) {
		gps_set_fix_callback(gps_fix_callback);
		gps_set_event_callback(gps_event_callback);
		gps_set_clock_source(rtc_now);
	}

	/* Initialize UI (display + buttons).  Shows splash screen, then auto-
	 * transitions to STATUS page.  Display sleeps after auto-off timeout;
	 * user button is the only wake source for a server. */
	ui_init();
#if !IS_ENABLED(CONFIG_ZEPHCORE_UI_DISPLAY)
	oled_sleep();
#endif

	/* Log environment sensor availability */
	if (env_sensors_available()) {
		LOG_INF("Environment sensors available");
	}

#ifdef ZEPHCORE_LORA
	server_role = &role;

	/* Initialize mesh event object BEFORE begin() — radio callbacks post events */
	k_event_init(&mesh_events);

	/* Set LoRa callbacks for event-driven packet processing */
	lora_radio.setRxCallback(lora_rx_callback, nullptr);
	lora_radio.setTxDoneCallback(lora_tx_done_callback, nullptr);
	role.mesh->setTxQueuedCallback(tx_queued_callback, &tx_drain_work);
	role.mesh->setWakeCallback(wake_callback, nullptr);
#if IS_ENABLED(CONFIG_ZEPHCORE_ROLE_FORWARDER)
	lora_radio_b.setRxCallback(lora_rx_callback, nullptr);
	lora_radio_b.setTxDoneCallback(lora_tx_done_callback, nullptr);
	role.mesh_b->setTxQueuedCallback(tx_queued_callback, &tx_drain_work_b);
	role.mesh_b->setWakeCallback(wake_callback, nullptr);
#endif

	/* Load or generate identity BEFORE begin(). First-boot keygen runs
	 * the layered entropy mixer + Ed25519 derive + reserved-prefix
	 * guard inside ZephyrRNG::generateFirstBootIdentity. */
	mesh::LocalIdentity self_identity;
	if (!data_store.loadIdentity(self_identity)) {
		LOG_INF("No identity found, generating new keypair...");
		mesh::ZephyrRNG::generateFirstBootIdentity(self_identity);
		data_store.saveIdentity(self_identity);
		LOG_INF("New identity saved");
	}
	role.mesh->self_id = self_identity;
	if (role.mesh_b) {
		role.mesh_b->self_id = self_identity;  /* one node, one identity */
	}

	/* Log the node ID (first 8 bytes of public key) */
	LOG_INF("%s ID: %02x%02x%02x%02x%02x%02x%02x%02x...", role.name,
		self_identity.pub_key[0], self_identity.pub_key[1],
		self_identity.pub_key[2], self_identity.pub_key[3],
		self_identity.pub_key[4], self_identity.pub_key[5],
		self_identity.pub_key[6], self_identity.pub_key[7]);

	/* Load persisted prefs and bind the radio to _prefs BEFORE begin() — the
	 * radio reads freq/bw/sf/cr through this pointer during Mesh::begin() →
	 * Dispatcher::begin() → Radio::begin().  Without this, the radio would
	 * configure on NodePrefs defaults (869.618 MHz) regardless of saved
	 * settings: CLI readback looked correct but the hardware stayed on EU.
	 * Every role binds this way; begin() refuses to start without it. */
	data_store.loadPrefs(*role.prefs);
	low_battery_boot(zephyr_board, rtc_clock, *role.prefs, *role.callbacks);
	lora_radio.setPrefs(role.prefs);
#if IS_ENABLED(CONFIG_ZEPHCORE_ROLE_FORWARDER)
	/* Side b: prefs_b.json over a copy of side a, so a missing file (first
	 * boot, or a repeater reflashed as a forwarder) starts from side a's
	 * settings; its name is set below.  Side a's file is authoritative for
	 * the shared fields: the two files are written one after the other. */
	*role.prefs_b = *role.prefs;
	bool prefs_b_loaded = data_store.loadSidePrefs(*role.prefs_b);
	forwarder::copySharedPrefs(*role.prefs_b, *role.prefs);
	lora_radio_b.setPrefs(role.prefs_b);
#endif

	/* LED gate and GPS duty from prefs.  After loadPrefs() and ui_init(),
	 * before begin() -- see boot_prefs.h. */
	apply_boot_prefs(role.prefs, true);
#if IS_ENABLED(CONFIG_ZEPHCORE_RADIACODE)
	if (radiacode_init(radiacode_event_callback) == 0) {
		radiacode_set_duty(role.prefs->rad_duty);
		radiacode_set_enabled(role.prefs->rad_on != 0);
	}
#endif
	/* Until the first fix, the position is the configured one. */
	sensors.node_lat = role.prefs->node_lat;
	sensors.node_lon = role.prefs->node_lon;

	/* Start mesh with data store - loads ACL, regions */
	role.begin(&data_store);

	/* Generate default node name from hardware device ID if not set.  The
	 * role's bare prefix (its constructor default) counts as unset, and so
	 * does "Repeater": the store wrote that for every server role until
	 * 2026-09, and deployed room servers still carry it. */
	NodePrefs* prefs = role.prefs;
	if (strlen(prefs->node_name) == 0 || strcmp(prefs->node_name, "Repeater") == 0 ||
	    strcmp(prefs->node_name, role.name_prefix) == 0) {
		uint8_t dev_id[8];
		ssize_t id_len = hwinfo_get_device_id(dev_id, sizeof(dev_id));
		if (id_len >= 4) {
			snprintf(prefs->node_name, sizeof(prefs->node_name),
				 "%s-%02X%02X%02X%02X", role.name_prefix,
				 dev_id[0], dev_id[1], dev_id[2], dev_id[3]);
		}
	}

	/* ESP32 light sleep: `powersaving off` holds a sleep lock. No-op elsewhere. */
	zc_pm_set_powersaving(prefs->powersaving_enabled != 0);

	apply_radio_prefs(lora_radio, prefs, role.callbacks);
#if IS_ENABLED(CONFIG_ZEPHCORE_ROLE_FORWARDER)
	/* Side b's name: side a's with "-B" until one is set. */
	if (!prefs_b_loaded) {
		snprintf(role.prefs_b->node_name, sizeof(role.prefs_b->node_name), "%.29s-B",
			 prefs->node_name);
		role.callbacks_b->savePrefs();
	}
	apply_radio_prefs(lora_radio_b, role.prefs_b, role.callbacks_b);
#endif

	/* Physical mounting orientation, from prefs.  Both are immediate and
	 * cheap: the panel rotation is a two-byte SEGMENT_MAP/COM_SCAN remap and
	 * the axis swap is a flag the input callbacks read per event.  A panel
	 * that cannot rotate logs a warning and stays in its native orientation
	 * rather than failing the boot. */
	zephcore_input_set_flipped(prefs->input_rotate != 0);
#if IS_ENABLED(CONFIG_ZEPHCORE_UI_DISPLAY)
	if (prefs->display_rotate) {
		mc_display_set_rotated(true);
	}
#endif

	/* Feed initial UI state from loaded prefs */
	ui_set_node_name(prefs->node_name);
	refresh_ui_radio_state();
	ui_set_battery_provider(get_battery_mv, []() { return zephyr_board.getBattPercent(); });
	ui_set_battery(zephyr_board.getBattMilliVolts(), zephyr_board.getBattPercent());
	ui_set_gps_available(gps_is_available());

	/* Defer initial advertisement by 10s — gives GPS time for a quick fix.
	 * Advert payload (including coords) is built when the work fires. */
	LOG_INF("Initial advertisement scheduled in 10s");
	k_work_schedule(&initial_advert_work, K_SECONDS(10));
#endif

	/* USB CDC was initialized earlier (right after clearBootloaderMagic).
	 * Just acquire the device handle for the CLI's UART IRQ binding below. */
#if ZEPHCORE_USB_STACK && DT_HAS_COMPAT_STATUS_OKAY(zephyr_cdc_acm_uart)
	usb_dev = DEVICE_DT_GET_ONE(zephyr_cdc_acm_uart);
#else
	/* No CDC ACM class driver (e.g. ESP32 usb_serial, or an ESP32-S3 server
	 * built without esp32s3_usb.conf where the cdc_acm DT node exists but the
	 * class isn't compiled) — use the chosen console UART. */
	usb_dev = DEVICE_DT_GET(DT_CHOSEN(zephyr_console));
#endif
	if (device_is_ready(usb_dev)) {
		LOG_INF("USB CDC device ready: %s", usb_dev->name);
		ring_buf_init(&usb_ring_buf, sizeof(usb_ring_buf_data), usb_ring_buf_data);

		/* Set up UART interrupt callback */
		uart_irq_callback_set(usb_dev, cli_uart_isr);
		uart_irq_rx_enable(usb_dev);
	} else {
		LOG_ERR("USB CDC device not ready");
		usb_dev = NULL;
	}

	/*
	 * Event-driven architecture: main thread runs the server event loop.
	 * No BLE - all configuration via USB serial CLI.
	 */
#ifdef ZEPHCORE_LORA
	server_event_loop();  /* Never returns */
#else
	for (;;) {
		k_sleep(K_FOREVER);
	}
#endif

	return 0;
}

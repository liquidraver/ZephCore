/*
 * SPDX-License-Identifier: MIT
 * ZephCore Observer — listen-only LoRa node with WiFi+MQTT forwarding.
 *
 * Every received LoRa packet is published to an MQTT broker in
 * meshcoretomqtt-compatible JSON format.  All parameters (WiFi, MQTT,
 * IATA, radio) are runtime-configurable via serial CLI and stored in
 * LittleFS.  Nothing is hardcoded.
 *
 * Event loop:
 *   LORA_RX  → ObserverMesh::loop() → enqueuePacket() → mqtt_publisher_commit()
 *   CLI_RX   → ObserverMesh::handleCLI() (set/get commands)
 */

#include <stdio.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/sys/ring_buffer.h>
#include <zephyr/logging/log.h>

#define CLI_REPLY_SIZE 256

/* The CDC-ACM device object exists only when the class driver is compiled.
 * A board overlay may expose a cdc_acm_uart DT node unconditionally (the shared
 * esp32s3_usb_otg.dtsi does), so gate the device-get on the Kconfig class, not
 * on DT_HAS_COMPAT_STATUS_OKAY alone, or DEVICE_DT_GET_ONE references an
 * undefined device ordinal (e.g. an ESP32-S3 observer without esp32s3_usb.conf). */
#define ZEPHCORE_USB_STACK \
	(IS_ENABLED(CONFIG_USB_CDC_ACM) || IS_ENABLED(CONFIG_USBD_CDC_ACM_CLASS))

LOG_MODULE_REGISTER(zephcore_observer_main, CONFIG_ZEPHCORE_MAIN_LOG_LEVEL);

#include <app/RepeaterDataStore.h>
#include "../adapters/datastore/ZephyrFsFormat.h"
#include <app/ObserverMesh.h>
#include <adapters/clock/ZephyrRTCClock.h>
#include <src/RadioIncludes.h>
#include <ZephyrWiFiStation.h>
#include <ZephyrMQTTPublisher.h>
#include "observer_creds.h"
#include <helpers/boot_prefs.h>
#include <src/mesh_events.h>

/* ========== LED (optional) ========== */

/* With a PWM LED, led0 is the same pin and belongs to the PWM driver. */
#if DT_NODE_HAS_PROP(DT_ALIAS(led0), gpios) && !IS_ENABLED(CONFIG_ZEPHCORE_LED_PWM)
#include <zephyr/drivers/gpio.h>
#define LED0_NODE DT_ALIAS(led0)
static const struct gpio_dt_spec led0 = GPIO_DT_SPEC_GET(LED0_NODE, gpios);
#endif

/* ========== Event loop bits ========== */

/* The shared bits are in mesh_events.h; these are the observer's own. */
#define MESH_EVENT_STATUS       BIT(MESH_EVENT_ROLE_BASE)      /* 300 s status publish */
#define MESH_EVENT_MQTT_CONNECT BIT(MESH_EVENT_ROLE_BASE + 1)  /* MQTT (re)connected — publish status+self-advert on main */
#define MESH_EVENT_ALL       (MESH_EVENT_LORA_RX | MESH_EVENT_CLI_RX | MESH_EVENT_MAINTENANCE | MESH_EVENT_STATUS | MESH_EVENT_MQTT_CONNECT)

/* Floor on the maintenance wake, as on the servers: a deadline reported as
 * due now never arms a zero-length timer. */
#define MAINTENANCE_MIN_MS      50

static struct k_event mesh_events;

/* ========== USB serial CLI ========== */

#define USB_RING_BUF_SIZE 512
#define CLI_LINE_BUF_SIZE 256

static const struct device *usb_dev;
static uint8_t  usb_ring_data[USB_RING_BUF_SIZE];
static struct   ring_buf usb_ring_buf;
static char     cli_line[CLI_LINE_BUF_SIZE];
static char     cli_reply[CLI_REPLY_SIZE];
static uint16_t cli_line_idx;

static void cli_print(const char *s)
{
	if (!usb_dev) return;
	while (*s) uart_poll_out(usb_dev, *s++);
}

static void cli_println(const char *s)
{
	cli_print(s);
	cli_print("\r\n");
}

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
			int n = uart_fifo_read(dev, buf, sizeof(buf));
			if (n > 0) {
				ring_buf_put(&usb_ring_buf, buf, n);
				k_event_post(&mesh_events, MESH_EVENT_CLI_RX);
			}
		}
	}
}

/* ========== LoRa callbacks ========== */

static void lora_rx_callback(void *user_data)
{
	ARG_UNUSED(user_data);
	k_event_post(&mesh_events, MESH_EVENT_LORA_RX);
}

static void status_timer_fn(struct k_timer *timer)
{
	ARG_UNUSED(timer);
	k_event_post(&mesh_events, MESH_EVENT_STATUS);
}

K_TIMER_DEFINE(status_timer, status_timer_fn, NULL);

static void maintenance_timer_fn(struct k_timer *timer)
{
	ARG_UNUSED(timer);
	k_event_post(&mesh_events, MESH_EVENT_MAINTENANCE);
}

K_TIMER_DEFINE(maintenance_timer, maintenance_timer_fn, NULL);

/* Observer never transmits — TX done callback not needed */

/* ========== Help banner ========== */

/* Forward references */
static mesh::ObserverMesh *s_mesh_ptr;
static struct ObserverCreds s_creds;

static void print_banner(void)
{
	char line[192];

	cli_println("\r\n=== ZephCore Observer ===");

	if (s_mesh_ptr) {
		const char *name = s_mesh_ptr->getNodePrefs()->node_name;
		const char *key  = s_mesh_ptr->getPubkeyHex();
		snprintf(line, sizeof(line), "Node:  %s", name);
		cli_println(line);
		snprintf(line, sizeof(line), "Key:   %.32s...", key);
		cli_println(line);

		NodePrefs *p = s_mesh_ptr->getNodePrefs();
		snprintf(line, sizeof(line),
			 "Radio: %.3f MHz  BW%.1f  SF%u  CR%u  TX%ddBm",
			 (double)p->freq, (double)p->bw,
			 p->sf, p->cr, p->tx_power_dbm);
		cli_println(line);
	}

	cli_println("");

	snprintf(line, sizeof(line), "WiFi:  %-14s (SSID: %s)",
		 zc_wifi_station_is_connected() ? "CONNECTED" : "DISCONNECTED",
		 s_creds.wifi_ssid[0] ? s_creds.wifi_ssid : "not set");
	cli_println(line);

	snprintf(line, sizeof(line), "MQTT:  %-14s (host: %s)",
		 mqtt_publisher_is_connected() ? "CONNECTED" : "DISCONNECTED",
		 s_creds.mqtt_host[0] ? s_creds.mqtt_host : "not set");
	cli_println(line);

	snprintf(line, sizeof(line), "IATA:  %s",
		 s_creds.mqtt_iata[0] ? s_creds.mqtt_iata : "not set");
	cli_println(line);

	cli_println("");
	cli_println("--- Configure: network ---");
	cli_println("set wifi.ssid <name>       WiFi network name");
	cli_println("set wifi.psk  <password>   WiFi password (empty = open)");
	cli_println("set mqtt.host <hostname>   MQTT broker hostname");
	cli_println("set mqtt.port <port>       MQTT broker port (default 8883)");
	cli_println("set mqtt.tls  <0|1>        TLS on/off (default 1)");
	cli_println("set mqtt.user <username>   MQTT username");
	cli_println("set mqtt.password <pass>   MQTT password");
	cli_println("set mqtt.iata <code>       Location code (e.g. BUD BTS VIE SEA)");
	cli_println("");
	cli_println("--- Configure: node ---");
	cli_println("set name      <name>       Node display name");
	cli_println("set lat       <-90..90>    Latitude, decimal degrees");
	cli_println("set lon       <-180..180>  Longitude, decimal degrees");
	cli_println("                           (lat+lon+non-default name = self-advert)");
	cli_println("set meshtimesync <on|off>  Mesh clock consensus correction");
	cli_println("");
	cli_println("--- Configure: radio ---");
	cli_println("set freq      <MHz|Hz>     300-1000 (e.g. 869.618 or 869618000)");
	cli_println("set sf        <7-12>       Spreading factor");
	cli_println("set bw        <idx|kHz>    0=125 1=250 2=500 3=62.5 4=41.7 5=31.25");
	cli_println("set cr        <5-8>        Coding rate");
	cli_println("");
	cli_println("--- Query ---");
	cli_println("get name                   Node display name");
	cli_println("get role                   Node role (observer)");
	cli_println("get board                  Board name");
	cli_println("get version                Firmware version and build date");
	cli_println("get public.key             Node public key (hex)");
	cli_println("get radio                  LoRa radio parameters");
	cli_println("get lat / get lon          Configured position");
	cli_println("get wifi.ssid              Configured WiFi network");
	cli_println("get wifi.status            WiFi connection state");
	cli_println("get mqtt.status            MQTT connection state");
	cli_println("get mqtt.host              MQTT broker hostname");
	cli_println("get mqtt.port              MQTT broker port");
	cli_println("get mqtt.tls               MQTT TLS on/off");
	cli_println("get mqtt.user              MQTT username");
	cli_println("get mqtt.iata              Location code");
	cli_println("get meshtimesync           Time-sync consensus state (dry-run)");
	cli_println("");
	cli_println("--- System ---");
	cli_println("reboot                     Restart the node");
	cli_println("erase                      Factory reset: erase all settings, then restart");
	cli_println("help                       Show this screen");
	cli_println("=========================");
}

/* ========== CLI RX processing ========== */

#if IS_ENABLED(CONFIG_ZEPHCORE_PACKET_LOGGING)
/* A packet line ended the echo of a half-typed command (helpers/PacketLog.h). */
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
			uart_poll_out(usb_dev, cli_line[i]);
		}
	}
	cli_echo_cut = false;
}
#else
static inline void cli_echo_resume(void) {}
#endif

/* `reboot` and `erase`: handled here, beside the board and the data store,
 * not in ObserverMesh. Defined below the global instances. */
static bool cli_system_command(const char *line, char *reply, size_t reply_size);

static void process_cli_rx(void)
{
	uint8_t byte;
	while (ring_buf_get(&usb_ring_buf, &byte, 1) == 1) {
		if (byte == '\r' || byte == '\n') {
			if (cli_line_idx > 0) {
				cli_line[cli_line_idx] = '\0';
				LOG_DBG("CLI: %s", cli_line);

				cli_reply[0] = '\0';
				bool want_banner = false;
				if (cli_system_command(cli_line, cli_reply, sizeof(cli_reply))) {
					/* reply set; the node resets shortly */
				} else if (s_mesh_ptr) {
					want_banner = s_mesh_ptr->handleCLI(
						cli_line, cli_reply,
						sizeof(cli_reply));
				}

				if (want_banner) {
					print_banner();
				} else if (cli_reply[0] != '\0') {
					cli_print("\r\n  -> ");
					cli_println(cli_reply);
				}
				cli_line_idx = 0;
			}
			cli_echo_resume();   /* nothing left to reprint: just clears */
			cli_print("\r\n");
		} else if (byte == 0x7F || byte == 0x08) {
			if (cli_line_idx > 0) {
				cli_echo_resume();
				cli_line_idx--;
				uart_poll_out(usb_dev, '\b');
				uart_poll_out(usb_dev, ' ');
				uart_poll_out(usb_dev, '\b');
			}
		} else if (cli_line_idx < sizeof(cli_line) - 1) {
			cli_echo_resume();
			uart_poll_out(usb_dev, byte);
			cli_line[cli_line_idx++] = (char)byte;
		}
	}
}

/* ========== Time sync callback ========== */

static mesh::ZephyrRTCClock s_rtc_clock;

/* SNTP callback runs on the WiFi thread; the mesh time-sync module is
 * main-thread-only, so just flag the sync and let the event loop arm it. */
static atomic_t s_sntp_synced;

static void time_sync_cb(uint32_t unix_ts)
{
	s_rtc_clock.setCurrentTime(unix_ts);
	atomic_set(&s_sntp_synced, 1);
	LOG_INF("RTC synced from SNTP: %u", unix_ts);
}

/* ========== Global instances ========== */

static mesh::ZephyrBoard    s_board;
static mesh::ZephyrMillisecondClock s_ms_clock;

static const struct device *const lora_dev = DEVICE_DT_GET(DT_ALIAS(lora0));

/* Radio is constructed with no prefs pointer; main() binds it to the mesh's
 * NodePrefs via setPrefs() before observer_mesh.begin(). */

static mesh::LoRaRadio lora_radio(lora_dev, s_board);

static mesh::ObserverMesh observer_mesh(lora_radio, s_ms_clock, s_rtc_clock);
static RepeaterDataStore  data_store;

/* ========== reboot / erase ========== */

/* Deferred so the reply reaches the console before the reset. */
static void cli_reboot_work_fn(struct k_work *work)
{
	ARG_UNUSED(work);
	s_board.reboot();
}

static K_WORK_DELAYABLE_DEFINE(cli_reboot_work, cli_reboot_work_fn);

/* Same commands and replies as the repeater's CLI (helpers/CommonCLI.cpp).
 * `erase` is the factory reset: the whole volume, WiFi and MQTT settings
 * included, then a reboot onto defaults. */
static bool cli_system_command(const char *line, char *reply, size_t reply_size)
{
	if (strcmp(line, "reboot") == 0) {
		snprintf(reply, reply_size, "OK - rebooting");
		k_work_schedule(&cli_reboot_work, K_MSEC(500));
		return true;
	}
	if (strcmp(line, "erase") == 0) {
		if (data_store.formatFileSystem()) {
			snprintf(reply, reply_size, "File system erase: OK - rebooting");
			k_work_schedule(&cli_reboot_work, K_MSEC(500));
		} else {
			snprintf(reply, reply_size, "File system erase: Err");
		}
		return true;
	}
	return false;
}

/* ========== main() ========== */

int main(void)
{
	/* Brief boot delay — lets USB enumerate before first log */
	k_sleep(K_MSEC(1500));
	LOG_INF("=== ZephCore Observer starting ===");

	/* Configure LED */
#if DT_NODE_HAS_PROP(DT_ALIAS(led0), gpios) && !IS_ENABLED(CONFIG_ZEPHCORE_LED_PWM)
	if (gpio_is_ready_dt(&led0)) {
		gpio_pin_configure_dt(&led0, GPIO_OUTPUT_INACTIVE);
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

	/* Initialize LittleFS data store */
	if (!data_store.begin()) {
		LOG_ERR("RepeaterDataStore init failed");
	}

	/* Load observer credentials (WiFi, MQTT, IATA) */
	memset(&s_creds, 0, sizeof(s_creds));
	observer_creds_init(&s_creds);
	observer_creds_load(&s_creds, data_store.getBasePath());

	/* Init event object BEFORE any callbacks */
	k_event_init(&mesh_events);

	/* LoRa RX callback — observer never needs TX done */
	lora_radio.setRxCallback(lora_rx_callback, nullptr);

	/* Bind the radio to the mesh's NodePrefs before begin(): the radio reads
	 * freq/bw/sf/cr through this pointer at begin() and on every reconfigure. */
	lora_radio.setPrefs(observer_mesh.getNodePrefs());

	/* Initialize and start mesh (loads prefs + identity from flash) */
	s_mesh_ptr = &observer_mesh;
	observer_mesh.begin(&data_store, &s_creds);

	/* Generate a default node name based on pubkey if still generic */
	NodePrefs *prefs = observer_mesh.getNodePrefs();
	/* "Observer" is deliberately NOT in this list: it is a name a user can set,
	 * and regenerating it here made `set name Observer` silently revert on every
	 * reboot.  "Repeater" is the name the shared store wrote on first boot
	 * until 2026-09, so it still counts as unset. */
	if (strlen(prefs->node_name) == 0 ||
	    strcmp(prefs->node_name, "Repeater") == 0) {
		/* Use first 4 bytes of pubkey for uniqueness */
		const char *hex = observer_mesh.getPubkeyHex();
		snprintf(prefs->node_name, sizeof(prefs->node_name),
			 "Observer-%.8s", hex);
		data_store.savePrefs(*prefs);
	}

	/* Apply the persisted LED master switch. The observer has no CLI of its own
	 * to change it, but a unit reflashed from a repeater build keeps the setting
	 * — and it still drives lora-tx-led on TX-capable boards. */
	apply_boot_prefs(prefs, false);
	gps_park();  /* unused here; see ZephyrGPSManager.h */

	/* Initialize USB serial for CLI */
#if ZEPHCORE_USB_STACK && DT_HAS_COMPAT_STATUS_OKAY(zephyr_cdc_acm_uart)
	usb_dev = DEVICE_DT_GET_ONE(zephyr_cdc_acm_uart);
#else
	/* ESP32 native USB / other console UART, or a cdc_acm DT node present
	 * without the class driver compiled — fall back to the chosen console. */
	usb_dev = DEVICE_DT_GET(DT_CHOSEN(zephyr_console));
#endif
	if (device_is_ready(usb_dev)) {
		ring_buf_init(&usb_ring_buf, sizeof(usb_ring_data), usb_ring_data);
		uart_irq_callback_set(usb_dev, cli_uart_isr);
		uart_irq_rx_enable(usb_dev);
		LOG_INF("Serial CLI ready: %s", usb_dev->name);
	} else {
		LOG_WRN("Serial device not ready — CLI unavailable");
		usb_dev = nullptr;
	}

	/* Print welcome banner */
	print_banner();

	/* Start WiFi (non-blocking — MQTT thread waits for WIFI_READY_BIT) */
	zc_wifi_station_start(s_creds.wifi_ssid, s_creds.wifi_psk, time_sync_cb,
			      true /* WiFi power save */);

	/* Start MQTT publisher thread */
	char client_id[64];
	snprintf(client_id, sizeof(client_id), "%s", prefs->node_name);
	mqtt_publisher_start(&s_creds, client_id,
			     observer_mesh.getStatusTopic(),
			     observer_mesh.getPacketsTopic());

	/* Publish self-advert once on each MQTT connect so CoreScope can pin
	 * this observer on the map (requires lat/lon to be configured). */
	mqtt_publisher_set_connect_cb([]() {
		/* Runs on the MQTT publisher thread — defer to the main loop. Publishing
		 * here would race the main-thread producer on the publisher's staging
		 * buffer; publishSelfAdvert() also signs + formats. */
		k_event_post(&mesh_events, MESH_EVENT_MQTT_CONNECT);
	});
	k_timer_start(&status_timer, K_SECONDS(300), K_SECONDS(300));

	LOG_INF("Observer event loop running");

	/* ========== Event loop ========== */
	for (;;) {
		uint32_t ev = k_event_wait(&mesh_events, MESH_EVENT_ALL,
					   false, K_FOREVER);
		k_event_clear(&mesh_events, ev);

		if (ev & MESH_EVENT_LORA_RX) {
			observer_mesh.loop();
		}

		/* Radio maintenance (noise floor, AGC watchdog, image recal) on
		 * every pass, then sleep until its soonest deadline. */
		observer_mesh.maintenanceLoop();
		uint32_t next = observer_mesh.msUntilNextMaintenance();

		if (next != mesh::MAINTENANCE_IDLE) {
			k_timer_start(&maintenance_timer, K_MSEC(MAX(next, MAINTENANCE_MIN_MS)), K_NO_WAIT);
		}

		if (ev & MESH_EVENT_CLI_RX) {
			process_cli_rx();
		}
		if (atomic_cas(&s_sntp_synced, 1, 0)) {
			/* SNTP set the clock — arm suppression + drift envelope. */
			observer_mesh.noteTrustedTimeSync();
		}
		if (ev & MESH_EVENT_STATUS) {
			observer_mesh.publishStatus("online");
			observer_mesh.timeSyncTick();
		}
		if (ev & MESH_EVENT_MQTT_CONNECT) {
			observer_mesh.publishStatus("online");
			observer_mesh.publishSelfAdvert();
		}
	}

	return 0;
}

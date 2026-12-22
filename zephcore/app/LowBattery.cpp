/*
 * SPDX-License-Identifier: MIT
 * See LowBattery.h.
 */

#include "LowBattery.h"

#include <helpers/LowBattPolicy.h>
#include <ZephyrGPSManager.h>
#include <zephyr_poweroff.h>
#include "led_gate.h"
#if IS_ENABLED(CONFIG_ZEPHCORE_RADIACODE)
#include <ZephyrRadiacode.h>
#endif

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

/* As the CMake condition that compiles ZephyrUSBCDC.cpp. */
#define LOWBATT_USB_CDC \
	((IS_ENABLED(CONFIG_USB_CDC_ACM) || IS_ENABLED(CONFIG_USBD_CDC_ACM_CLASS)) && \
	 !IS_ENABLED(CONFIG_CDC_ACM_SERIAL_INITIALIZE_AT_BOOT))
#if LOWBATT_USB_CDC
#include <ZephyrUSBCDC.h>
#endif

LOG_MODULE_REGISTER(zephcore_lowbatt, CONFIG_ZEPHCORE_MAIN_LOG_LEVEL);

#define CHECK_INTERVAL_MS  30000
#define HIBERNATE_CHECK_MS (10 * 60 * 1000)

static mesh::MainBoard *s_board;
static NodePrefs *s_prefs;
static CommonCLICallbacks *s_callbacks;
static LowBattPolicy s_policy;
static int64_t s_next_check_ms;
static bool s_eco_applied;

static LowBattPolicy::Limits limits(void)
{
	return { s_prefs->lowbatt_eco_mv, s_prefs->lowbatt_sleep_mv, s_prefs->lowbatt_resume_mv };
}

/* A host with the console open counts on boards that cannot sense VBUS. */
static bool external_power(void)
{
#if LOWBATT_USB_CDC
	if (zephcore_usbd_is_dtr_active()) {
		return true;
	}
#endif
	return s_board->isExternalPowered();
}

/* Sleeps until the next check; true if a host opened the console meanwhile. */
static bool hibernate_wait(void)
{
#if LOWBATT_USB_CDC
	int ret = zephcore_usbd_wait_dtr(HIBERNATE_CHECK_MS);

	if (ret != -ENODEV) {
		return ret == 0;
	}
#endif
	k_msleep(HIBERNATE_CHECK_MS);
	return false;
}

void low_battery_boot(mesh::MainBoard &board, mesh::RTCClock &clock, NodePrefs &prefs,
		      CommonCLICallbacks &callbacks)
{
	s_board = &board;
	s_prefs = &prefs;
	s_callbacks = &callbacks;

	if (!prefs.lowbatt_on || external_power()) {
		return;
	}
	board.setAdcMultiplier(prefs.adc_multiplier);

	bool was_hibernating = zephcore_shutdown_reason() == ZC_SHUTDOWN_LOW_VOLTAGE;
	uint16_t mv = board.getBattMilliVolts();

	if (!LowBattPolicy::hibernateAtBoot(mv, limits(), was_hibernating)) {
		return;
	}
	LOG_WRN("Battery %u mV: hibernating until %u mV", mv, prefs.lowbatt_resume_mv);

	/* Parks the receiver and releases its UART, which would hold a clock on. */
	gps_ensure_power_state(false);
	zephcore_loads_off();

	/* An unreadable battery ends the wait: the next boot decides again. */
	while (!hibernate_wait() && !external_power() &&
	       LowBattPolicy::hibernateAtBoot(board.getBattMilliVolts(), limits(), true)) {
		(void)clock.getCurrentTime();  /* keeps the copy that survives a reset fresh */
	}
	(void)clock.getCurrentTime();

	/* A clean boot brings every load back up. Its battery check still uses the
	 * resume limit, and `get pwrmgt.bootreason` says why the node was down. */
	zephcore_shutdown_reason_save(ZC_SHUTDOWN_LOW_VOLTAGE);
	board.reboot();
}

static void apply_eco(bool eco)
{
	LOG_INF("Eco %s", eco ? "on" : "off");
	s_eco_applied = eco;
	zephcore_leds_set_disabled(eco || s_prefs->leds_disabled);
	if (gps_is_available()) {
		gps_enable(!eco && s_prefs->gps_enabled);
	}
#if IS_ENABLED(CONFIG_ZEPHCORE_RADIACODE)
	radiacode_set_enabled(!eco && s_prefs->rad_on);
#endif
}

static void check_battery(void)
{
	uint16_t mv = s_board->getBattMilliVolts();
	bool auto_on = s_prefs->lowbatt_on && !external_power();
	LowBattPolicy::Result r = s_policy.update(mv, limits(), auto_on, s_prefs->eco_on);

	if (r.clear_manual || (r.hibernate && s_prefs->eco_on)) {
		s_prefs->eco_on = 0;
		s_callbacks->savePrefs();
	}
	if (r.hibernate) {
		LOG_WRN("Battery %u mV: rebooting into hibernate", mv);
		zephcore_shutdown_reason_save(ZC_SHUTDOWN_LOW_VOLTAGE);
		s_board->reboot();
	}
}

void low_battery_tick(void)
{
	if (!s_prefs->lowbatt_on) {
		s_policy.autoOff();
	}
	if (s_prefs->lowbatt_on || s_prefs->eco_on) {
		int64_t now = k_uptime_get();

		if (now >= s_next_check_ms) {
			s_next_check_ms = now + CHECK_INTERVAL_MS;
			check_battery();
		}
	}
	if (low_battery_eco_active() != s_eco_applied) {
		apply_eco(!s_eco_applied);
	}
}

bool low_battery_eco_active(void)
{
	return s_policy.autoEco() || (s_prefs && s_prefs->eco_on);
}

bool low_battery_auto_eco(void)
{
	return s_policy.autoEco();
}

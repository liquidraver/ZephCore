/*
 * SPDX-License-Identifier: MIT
 * LR11xx Zephyr LoRa driver
 *
 * Implements the Zephyr lora_driver_api with the Semtech lr11xx_driver SDK. The
 * operations run on the shared handling (common/lora_radio.c) and the ZephCore
 * operation layer (common/lora_radio_zc.c); this file is the chip (ADR 0016).
 */

#define DT_DRV_COMPAT semtech_lr1110

#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/drivers/lora.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <string.h>
#include <math.h>

#include <zephyr/drivers/lora/lr11xx_lora.h>
#include <zephyr/drivers/lora/zc_lora_timing.h>
#include "lr11xx_cad_peak.h"
#include "lr11xx_hal_zephyr.h"
#include "lr11xx_radio.h"
#include "lr11xx_radio_types.h"
#include "lr11xx_system.h"
#include "lr11xx_system_types.h"
#include "lr11xx_regmem.h"
#include "lora_radio.h"
#include "lora_radio_zc.h"

LOG_MODULE_REGISTER(lr11xx_lora, CONFIG_LORA_LOG_LEVEL);

/* Dedicated DIO1 work queue — keeps LoRa interrupt processing off the
 * system work queue so USB/BLE/timer work items cannot delay packet RX. */
#define LR11XX_DIO1_WQ_STACK_SIZE 2560

/* Wedge-recovery watchdog — its own low-priority queue so the confirm poll
 * (a BUSY-high dwell of up to LR11XX_WEDGE_CONFIRM_MS) never blocks DIO1 RX
 * processing. */
#define LR11XX_WEDGE_WQ_STACK_SIZE 1024

#define LR11XX_WEDGE_CHECK_MS   3000  /* base cadence between health checks     */
#define LR11XX_WEDGE_IDLE_MS   12000  /* only probe after this much DIO1 silence */
#define LR11XX_WEDGE_CONFIRM_MS  250  /* continuous BUSY-high past this = wedged */

/* GetVersion "use case" byte — which member of the family answered. */
#define LR11XX_TYPE_LR1110  0x01
#define LR11XX_TYPE_LR1120  0x02
#define LR11XX_TYPE_LR1121  0x03

/* Below 0x0303 SetLoRaSyncWord is ignored and the radio is deaf to the mesh.
 * Logged, not refused (upstream refuses): a diagnosable radio beats an absent
 * one, and the firmware seen in the field (0x0307, 0x0401) clears it. */
#define LR11XX_MIN_FW_SYNC_WORD  0x0303

/* DriveDiosInSleepMode first exists in LR1110 firmware 0x0306 (SDK note). */
#define LR11XX_MIN_FW_DRIVE_DIO  0x0306

/* ── Driver data structures ─────────────────────────────────────────── */

struct lr11xx_config {
	/* Must be first */
	struct lora_radio_config common;
	struct spi_dt_spec bus;
	struct gpio_dt_spec reset;
	struct gpio_dt_spec busy;
	struct gpio_dt_spec dio1;
	uint16_t tcxo_voltage_mv;
	uint32_t tcxo_startup_delay_ms;
	bool rx_boosted;
	/* RF switch DIO bitmasks */
	uint8_t rfswitch_enable;
	uint8_t rfswitch_standby;
	uint8_t rfswitch_rx;
	uint8_t rfswitch_tx;
	uint8_t rfswitch_tx_hp;
	uint8_t rfswitch_gnss;
	/* PA config */
	uint8_t pa_hp_sel;
	uint8_t pa_duty_cycle;
	/* Work-queue stacks, one per instance: a node can carry two radios. */
	k_thread_stack_t *dio1_wq_stack;
	k_thread_stack_t *wedge_wq_stack;
};

struct lr11xx_data {
	/* Must be first */
	struct lora_radio_data common;
	/* ZephCore operations; must be second (LORA_RADIO_ZC) */
	struct lora_radio_zc zc;

	struct lr11xx_hal_context hal_ctx;

	/* Cached modem config from lora_config() */
	struct lora_modem_config modem_cfg;

	/* Interrupt work queue, also the lora_radio one */
	struct k_work_q dio1_wq;

	bool rx_boost_enabled;
	bool rx_boost_applied;  /* RX boost register written to hardware */

	/* The chip is known to be in STDBY_RC (a packet ended the reception, or
	 * a standby was issued), so the next RX entry needs no SetStandby. */
	bool in_standby;

	/* The interrupt status as read, before irq_get() filtered it */
	uint32_t last_irq_raw;

	/* Deferred hardware init — heavy SPI/radio work runs on first config() */
	bool hw_initialized;

	/* The firmware takes DriveDiosInSleepMode; set by lr11xx_hw_init(). */
	bool drive_dio_in_sleep;

	/* DIO1 stuck-HIGH detection: counts consecutive passes that leave the
	 * line high. Five mean a hung LR1110: hardware reset. */
	int dio1_stuck_count;

	/* Last DIO1 proof of life, for the wedge watchdog (BUSY stuck high, DIO1
	 * silent: a command that raced the DC sleep phase). */
	uint32_t last_dio1_ms;
	struct k_work_delayable wedge_work;
	struct k_work_q wedge_wq;

	/* SNR of the last received packet in quarter dB, as the chip reports it.
	 * Written before the RX callback. */
	int8_t last_snr_x4;
};

BUILD_ASSERT(LORA_RADIO_ZC_LAYOUT_OK(struct lr11xx_data, common, zc));

/* ── Helpers ────────────────────────────────────────────────────────── */

static lr11xx_radio_lora_bw_t bw_enum_to_lr11xx(enum lora_signal_bandwidth bw)
{
	switch (bw) {
	case BW_10_KHZ:  return LR11XX_RADIO_LORA_BW_10;
	case BW_15_KHZ:  return LR11XX_RADIO_LORA_BW_15;
	case BW_20_KHZ:  return LR11XX_RADIO_LORA_BW_20;
	case BW_31_KHZ:  return LR11XX_RADIO_LORA_BW_31;
	case BW_41_KHZ:  return LR11XX_RADIO_LORA_BW_41;
	case BW_62_KHZ:  return LR11XX_RADIO_LORA_BW_62;
	case BW_125_KHZ: return LR11XX_RADIO_LORA_BW_125;
	case BW_250_KHZ: return LR11XX_RADIO_LORA_BW_250;
	case BW_500_KHZ: return LR11XX_RADIO_LORA_BW_500;
	default:         return LR11XX_RADIO_LORA_BW_125;
	}
}

static lr11xx_radio_lora_cr_t cr_enum_to_lr11xx(enum lora_coding_rate cr)
{
	switch (cr) {
	case CR_4_5: return LR11XX_RADIO_LORA_CR_4_5;
	case CR_4_6: return LR11XX_RADIO_LORA_CR_4_6;
	case CR_4_7: return LR11XX_RADIO_LORA_CR_4_7;
	case CR_4_8: return LR11XX_RADIO_LORA_CR_4_8;
	default:     return LR11XX_RADIO_LORA_CR_4_8;
	}
}

static lr11xx_system_tcxo_supply_voltage_t get_tcxo_voltage(uint16_t mv)
{
	if (mv >= 3300) return LR11XX_SYSTEM_TCXO_CTRL_3_3V;
	if (mv >= 3000) return LR11XX_SYSTEM_TCXO_CTRL_3_0V;
	if (mv >= 2700) return LR11XX_SYSTEM_TCXO_CTRL_2_7V;
	if (mv >= 2400) return LR11XX_SYSTEM_TCXO_CTRL_2_4V;
	if (mv >= 2200) return LR11XX_SYSTEM_TCXO_CTRL_2_2V;
	if (mv >= 1800) return LR11XX_SYSTEM_TCXO_CTRL_1_8V;
	return LR11XX_SYSTEM_TCXO_CTRL_1_6V;
}

/* TCXO start-up time for SetTcxoMode, in 32.768 kHz RTC steps, rounded up. */
static uint32_t lr11xx_tcxo_steps(const struct lr11xx_config *cfg)
{
	return (cfg->tcxo_startup_delay_ms * 32768U + 999U) / 1000U;
}

/* The bandwidths the chip has. bw_enum_to_lr11xx() maps everything else to
 * 125 kHz, so lr11xx_lora_config() refuses it first. */
static bool lr11xx_bw_supported(enum lora_signal_bandwidth bw)
{
	switch (bw) {
	case BW_10_KHZ: case BW_15_KHZ: case BW_20_KHZ: case BW_31_KHZ:
	case BW_41_KHZ: case BW_62_KHZ: case BW_125_KHZ: case BW_250_KHZ:
	case BW_500_KHZ:
		return true;
	default:
		return false;
	}
}

/* Get kHz value from Zephyr BW enum — needed for duty cycle timing */
static float bw_enum_to_khz(enum lora_signal_bandwidth bw)
{
	return lr11xx_radio_get_lora_bw_in_hz(bw_enum_to_lr11xx(bw)) / 1000.0f;
}

/* Keep the IRQ and RF-switch DIOs driven while the chip sleeps, including the
 * sleep phase of SetRxDutyCycle; undriven, the IRQ line can float into a false
 * DIO1 edge (LLD 04 §19). A reset clears it, so every init path calls this. */
static void lr11xx_apply_dio_sleep_drive(struct lr11xx_data *data)
{
	if (!data->drive_dio_in_sleep) {
		return;
	}

	if (lr11xx_system_drive_dio_in_sleep_mode(&data->hal_ctx, true) !=
	    LR11XX_STATUS_OK) {
		LOG_WRN("DriveDiosInSleepMode failed");
	}
}

static inline int lr11xx_status(lr11xx_status_t st)
{
	return st == LR11XX_STATUS_OK ? 0 : -EIO;
}

static inline bool op_is_rx(enum lora_radio_op op)
{
	return op == LORA_RADIO_OP_RX || op == LORA_RADIO_OP_RX_DUTY_CYCLE;
}

/* ── Hardware reset (BUSY stuck recovery) ───────────────────────────── */

static void lr11xx_hardware_reset(struct lr11xx_data *data,
				  const struct lr11xx_config *cfg)
{
	void *ctx = &data->hal_ctx;

	LOG_INF("LR1110 hardware reset (BUSY stuck recovery)");

	lr11xx_hal_reset(ctx);

	/* TCXO */
	if (cfg->tcxo_voltage_mv > 0) {
		lr11xx_system_set_tcxo_mode(ctx, get_tcxo_voltage(cfg->tcxo_voltage_mv),
					    lr11xx_tcxo_steps(cfg));
	}

	lr11xx_system_set_reg_mode(ctx, LR11XX_SYSTEM_REG_MODE_DCDC);

	/* RF switch */
	lr11xx_system_rfswitch_cfg_t rfsw = {
		.enable  = cfg->rfswitch_enable,
		.standby = cfg->rfswitch_standby,
		.rx      = cfg->rfswitch_rx,
		.tx      = cfg->rfswitch_tx,
		.tx_hp   = cfg->rfswitch_tx_hp,
		.tx_hf   = 0,
		.gnss    = cfg->rfswitch_gnss,
		.wifi    = 0,
	};
	lr11xx_system_set_dio_as_rf_switch(ctx, &rfsw);

	lr11xx_apply_dio_sleep_drive(data);

	lr11xx_system_calibrate(ctx, 0x3F);

	/* Tight ±2 MHz image calibration around actual frequency */
	uint16_t freq_mhz = data->modem_cfg.frequency / 1000000;
	lr11xx_system_calibrate_image_in_mhz(ctx, freq_mhz - 2, freq_mhz + 2);

	lr11xx_radio_set_rx_tx_fallback_mode(ctx, LR11XX_RADIO_FALLBACK_STDBY_RC);

	lr11xx_radio_set_pkt_type(ctx, LR11XX_RADIO_PKT_TYPE_LORA);

	lr11xx_system_clear_errors(ctx);
	lr11xx_system_clear_irq_status(ctx, LR11XX_SYSTEM_IRQ_ALL_MASK);

	/* RX boost lost on hardware reset — flag it for re-apply in
	 * start_rx after modem config (where radio is fully configured). */
	data->rx_boost_applied = false;
	data->in_standby = true;

	lr11xx_hal_enable_dio1_irq(&data->hal_ctx);
}

/* ── Apply modem configuration ──────────────────────────────────────── */

/* Share the LDRO decision between the hardware and its airtime estimate. */
static uint8_t lr11xx_ldro(const struct lora_modem_config *mc)
{
	uint32_t bw_hz = lr11xx_radio_get_lora_bw_in_hz(bw_enum_to_lr11xx(mc->bandwidth));

	/* The rule every family shares; Semtech's table above already holds the
	 * true bandwidths. */
	return zc_lora_ldro((uint8_t)mc->datarate, bw_hz);
}

static void lr11xx_apply_modem_config(struct lr11xx_data *data,
				      const struct lr11xx_config *cfg,
				      bool tx_mode)
{
	void *ctx = &data->hal_ctx;
	struct lora_modem_config *mc = &data->modem_cfg;

	lr11xx_radio_set_rf_freq(ctx, mc->frequency);

	lr11xx_radio_mod_params_lora_t mod = {
		.sf   = (lr11xx_radio_lora_sf_t)mc->datarate,
		.bw   = bw_enum_to_lr11xx(mc->bandwidth),
		.cr   = cr_enum_to_lr11xx(mc->coding_rate),
		.ldro = lr11xx_ldro(mc),
	};
	lr11xx_radio_set_lora_mod_params(ctx, &mod);

	lr11xx_radio_pkt_params_lora_t pkt = {
		.preamble_len_in_symb = mc->preamble_len,
		.header_type = LR11XX_RADIO_LORA_PKT_EXPLICIT,
		.pld_len_in_bytes = 255,
		.crc = mc->packet_crc_disable ? LR11XX_RADIO_LORA_CRC_OFF
					      : LR11XX_RADIO_LORA_CRC_ON,
		.iq = mc->iq_inverted ? LR11XX_RADIO_LORA_IQ_INVERTED
				      : LR11XX_RADIO_LORA_IQ_STANDARD,
	};
	lr11xx_radio_set_lora_pkt_params(ctx, &pkt);

	lr11xx_radio_set_lora_sync_word(ctx, mc->public_network ? 0x34 : 0x12);

	if (tx_mode) {
		/* PA config BEFORE TX params — the power byte in SetTxParams
		 * is interpreted against the currently selected PA (Semtech
		 * convention; RadioLib LR11x0::setOutputPower orders it the
		 * same).  Reversed order only bites the first TX after a
		 * (hardware) reset, when the chip default PA is still live. */
		lr11xx_radio_pa_cfg_t pa = {
			.pa_sel = LR11XX_RADIO_PA_SEL_HP,
			.pa_reg_supply = LR11XX_RADIO_PA_REG_SUPPLY_VBAT,
			.pa_duty_cycle = cfg->pa_duty_cycle,
			.pa_hp_sel = cfg->pa_hp_sel,
		};
		lr11xx_radio_set_pa_cfg(ctx, &pa);
		lr11xx_radio_set_tx_params(ctx, mc->tx_power,
					   LR11XX_RADIO_RAMP_48_US);
	}

	lr11xx_system_set_dio_irq_params(
		ctx,
		LR11XX_SYSTEM_IRQ_RX_DONE | LR11XX_SYSTEM_IRQ_TX_DONE |
		LR11XX_SYSTEM_IRQ_TIMEOUT | LR11XX_SYSTEM_IRQ_CRC_ERROR |
		LR11XX_SYSTEM_IRQ_HEADER_ERROR |
		/* HEADER_VALID on DIO1: the only thing that can stamp header_seen_at_ms
		 * while a duty cycle forbids the poll any bus access. Safe to route (at
		 * most once per real packet, after sync word + header CRC), unlike
		 * PREAMBLE_DETECTED; same split as the SX126x. */
		LR11XX_SYSTEM_IRQ_SYNC_WORD_HEADER_VALID |
		/* CAD_DONE/DETECTED on DIO1, or the blocking LBT CAD never completes (its
		 * semaphore is given by the DIO1 handler). Inert outside a CAD. */
		LR11XX_SYSTEM_IRQ_CAD_DONE | LR11XX_SYSTEM_IRQ_CAD_DETECTED,
		0);
}

static uint32_t lr11xx_airtime(const struct device *dev, uint32_t data_len);
static uint32_t lr11xx_preamble_grace_ms(struct lr11xx_data *data);
static uint32_t lr11xx_max_payload_ms(struct lr11xx_data *data);
static uint32_t lr11xx_cad_rx_timeout_steps(struct lr11xx_data *data);

/* ── Operations (lora_radio_ops) ────────────────────────────────────── */

/* The chip checks the payload CRC only when the received explicit header says
 * one is present (UM Sec 7.2.14).  With CRC configured on, a header without it
 * is a misread header or noise, and its payload is unchecked. */
static bool lr11xx_rx_header_lacks_crc(struct lr11xx_data *data)
{
	bool crc_present = true;
	lr11xx_radio_lora_cr_t cr;

	if (data->modem_cfg.packet_crc_disable ||
	    lr11xx_radio_get_lora_rx_info(&data->hal_ctx, &crc_present, &cr) !=
		    LR11XX_STATUS_OK) {
		return false;
	}
	return !crc_present;
}

/* HAL DIO1 callback: proof of life for the wedge watchdog, then the shared
 * interrupt work. */
static void lr11xx_dio1_callback(void *user_data)
{
	const struct device *dev = user_data;
	struct lr11xx_data *data = dev->data;

	data->last_dio1_ms = k_uptime_get_32();
	lora_radio_irq(dev);
}

/* Standby wakes the chip from any sleep, and is the sanctioned end of a duty
 * cycle (UM §7.2.6). A chip that will not take it gets a hardware reset. */
static int lr11xx_wake(const struct device *dev)
{
	struct lr11xx_data *data = dev->data;
	const struct lr11xx_config *cfg = dev->config;

	data->hal_ctx.radio_is_sleeping = true;
	if (lr11xx_system_set_standby(&data->hal_ctx, LR11XX_SYSTEM_STANDBY_CFG_RC) !=
	    LR11XX_STATUS_OK) {
		LOG_ERR("standby failed — triggering HW reset");
		lr11xx_hardware_reset(data, cfg);
	}
	data->in_standby = true;
	return 0;
}

/* At rest the chip stays in STDBY_RC, where every operation leaves it */
static int lr11xx_sleep(const struct device *dev)
{
	struct lr11xx_data *data = dev->data;

	data->in_standby = true;
	return 0;
}

static int lr11xx_stop(const struct device *dev, enum lora_radio_op op)
{
	struct lr11xx_data *data = dev->data;

	ARG_UNUSED(op);
	data->in_standby = true;
	return lr11xx_status(lr11xx_system_set_standby(&data->hal_ctx,
						       LR11XX_SYSTEM_STANDBY_CFG_RC));
}

/* Read and clear the interrupts. Always clear ALL: the LR1110 raises CMD_ERROR
 * when ClearIrq's mask excludes that bit (all FW versions). A header error
 * while our own header is valid is a foreign signal over our packet, not its
 * end, so it is not reported. A failed read reports nothing: the DIO1 line
 * stays high and irq_rearm() reads again. */
static int lr11xx_irq_get(const struct device *dev, uint32_t *irq_out)
{
	struct lr11xx_data *data = dev->data;
	lr11xx_system_irq_mask_t raw = 0;
	lr11xx_status_t rc = lr11xx_system_get_irq_status(&data->hal_ctx, &raw);
	uint32_t irq;

	lr11xx_system_clear_irq_status(&data->hal_ctx, LR11XX_SYSTEM_IRQ_ALL_MASK);
	if (rc != LR11XX_STATUS_OK) {
		LOG_ERR("Failed to read IRQ status (rc=%d)", rc);
		*irq_out = 0;
		return 0;
	}

	/* CMD_ERROR is benign on this firmware; ERROR (bit 23) is a real fault. */
	if (raw & LR11XX_SYSTEM_IRQ_ERROR) {
		LOG_ERR("IRQ hardware ERROR: 0x%08x", raw);
	}
	if (raw != 0) {
		data->dio1_stuck_count = 0;
	}

	data->last_irq_raw = raw;
	irq = raw;
	if ((irq & LR11XX_SYSTEM_IRQ_HEADER_ERROR) &&
	    ((irq & LR11XX_SYSTEM_IRQ_SYNC_WORD_HEADER_VALID) || data->zc.rx_packet_active)) {
		irq &= ~LR11XX_SYSTEM_IRQ_HEADER_ERROR;
	}

	lora_radio_zc_irq_note(dev, irq);
	*irq_out = irq;
	return 0;
}

static int lr11xx_rx_prepare(const struct device *dev);

/* Hardware reset, then back to the operation in flight: a reception is
 * re-entered, anything else ends. Lock held. */
static void lr11xx_recover(const struct device *dev)
{
	struct lr11xx_data *data = dev->data;
	const struct lr11xx_config *cfg = dev->config;

	lr11xx_hardware_reset(data, cfg);

	if (op_is_rx(data->common.op)) {
		if (lr11xx_rx_prepare(dev) < 0) {
			lora_radio_op_abort(dev, -EIO);
			return;
		}
		lora_radio_rx_restart(dev);
	} else if (data->common.op != LORA_RADIO_OP_NONE) {
		lora_radio_op_abort(dev, -EIO);
	}
}

/* DIO1 still high after a pass: a new IRQ arrived meanwhile, and the
 * edge-triggered pin will not fire again, so run the work again. Five passes
 * in a row that leave it high mean a stuck chip: hardware reset. */
static void lr11xx_irq_rearm(const struct device *dev)
{
	struct lr11xx_data *data = dev->data;

	if (!gpio_pin_get_dt(&data->hal_ctx.dio1)) {
		data->dio1_stuck_count = 0;
		return;
	}

	if (++data->dio1_stuck_count >= 5) {
		LOG_ERR("DIO1 stuck HIGH for %d cycles — hardware reset",
			data->dio1_stuck_count);
		data->dio1_stuck_count = 0;
		lr11xx_recover(dev);
	} else {
		lora_radio_irq(dev);
	}
}

static int lr11xx_tx_start(const struct device *dev, const uint8_t *buf, uint32_t data_len)
{
	struct lr11xx_data *data = dev->data;
	const struct lr11xx_config *cfg = dev->config;
	void *ctx = &data->hal_ctx;
	int ret;

	lr11xx_hal_disable_dio1_irq(&data->hal_ctx);

	/* Apply TX config */
	lr11xx_apply_modem_config(data, cfg, true);

	/* Set TX packet length */
	lr11xx_radio_pkt_params_lora_t pkt = {
		.preamble_len_in_symb = data->modem_cfg.preamble_len,
		.header_type = LR11XX_RADIO_LORA_PKT_EXPLICIT,
		.pld_len_in_bytes = (uint8_t)data_len,
		.crc = data->modem_cfg.packet_crc_disable
			? LR11XX_RADIO_LORA_CRC_OFF
			: LR11XX_RADIO_LORA_CRC_ON,
		.iq = data->modem_cfg.iq_inverted
			? LR11XX_RADIO_LORA_IQ_INVERTED
			: LR11XX_RADIO_LORA_IQ_STANDARD,
	};
	lr11xx_radio_set_lora_pkt_params(ctx, &pkt);

	/* Write TX buffer */
	lr11xx_regmem_write_buffer8(ctx, buf, data_len);

	/* Clear IRQ, enable DIO1 */
	lr11xx_system_clear_irq_status(ctx, LR11XX_SYSTEM_IRQ_ALL_MASK);
	lr11xx_hal_enable_dio1_irq(&data->hal_ctx);

	/* Chip TX timeout (UM §7.2.3: it stops the transmission) scaled from
	 * airtime +25% +500 ms, floored at the old 10 s, saturated at 24 bits: the
	 * SDK's ms helper overflows above 131 s. */
	{
		uint32_t air_ms = lr11xx_airtime(dev, data_len);
		uint32_t tmo_ms = air_ms + (air_ms / 4U) + 500U;
		uint32_t steps;

		if (tmo_ms < 10000U) {
			tmo_ms = 10000U;
		}
		steps = zc_lora_ms_to_steps24(tmo_ms, 32768U);
		LOG_DBG("SET_TX: airtime=%u ms, timeout=%u ms (%u steps)",
			air_ms, tmo_ms, steps);
		ret = lr11xx_status(lr11xx_radio_set_tx_with_timeout_in_rtc_step(ctx, steps));
	}

	data->in_standby = false;
	return ret;
}

/* Set the radio up for the receptions that follow: the RX modem config, and
 * RX boost, written once. Not re-applied per re-arm: the LR11xx retains its
 * configuration across the duty-cycle sleep (UM §7.2.6); only the SX126x
 * needs a retention list. Do not port that fix here by analogy. */
static int lr11xx_rx_prepare(const struct device *dev)
{
	struct lr11xx_data *data = dev->data;
	const struct lr11xx_config *cfg = dev->config;

	lr11xx_system_clear_irq_status(&data->hal_ctx, LR11XX_SYSTEM_IRQ_ALL_MASK);
	lr11xx_apply_modem_config(data, cfg, false);

	if (data->rx_boost_enabled && !data->rx_boost_applied) {
		lr11xx_radio_cfg_rx_boosted(&data->hal_ctx, true);
		data->rx_boost_applied = true;
	}

	return 0;
}

/* Out of whatever the chip is doing, unless it is known to be in standby
 * already (after a packet the loop falls back to STDBY_RC): free on the
 * per-packet path, and the remedy UM §7.2.6 prescribes where a duty cycle may
 * still run. A chip that rejects it will not take a reception either. */
static int lr11xx_rx_enter_standby(struct lr11xx_data *data)
{
	lr11xx_system_stat1_t s1 = { 0 };

	if (data->in_standby) {
		return 0;
	}

	lr11xx_system_set_standby(&data->hal_ctx, LR11XX_SYSTEM_STANDBY_CFG_RC);
	data->in_standby = true;

	/* Safe to poll: the standby ended any live cycle */
	if (lr11xx_system_get_status(&data->hal_ctx, &s1, NULL, NULL) == LR11XX_STATUS_OK &&
	    s1.command_status != LR11XX_SYSTEM_CMD_STATUS_OK &&
	    s1.command_status != LR11XX_SYSTEM_CMD_STATUS_DATA) {
		LOG_WRN("standby rejected (cmd=%d) before RX entry", (int)s1.command_status);
		return -EIO;
	}
	return 0;
}

/* Listen for timeout_ms, continuous when 0. Continuous RX is checked, as no
 * duty cycle makes the poll a hazard; a chip that did not enter RX gets one
 * full re-entry. */
static int lr11xx_rx_start(const struct device *dev, uint32_t timeout_ms)
{
	struct lr11xx_data *data = dev->data;
	const struct lr11xx_config *cfg = dev->config;
	void *ctx = &data->hal_ctx;
	/* 0xFFFFFF is the RTC-step value for continuous RX; set_rx() converts
	 * from ms and would overflow to ~131 s. */
	uint32_t steps = timeout_ms == 0 ? 0xFFFFFFU : zc_lora_ms_to_steps24(timeout_ms, 32768U);
	lr11xx_system_stat2_t s2 = { 0 };
	int ret;

	ret = lr11xx_rx_enter_standby(data);
	if (ret < 0) {
		return ret;
	}

	lr11xx_system_clear_irq_status(ctx, LR11XX_SYSTEM_IRQ_ALL_MASK);
	lora_radio_zc_rx_reset(dev);

	ret = lr11xx_status(lr11xx_radio_set_rx_with_timeout_in_rtc_step(ctx, steps));
	data->in_standby = false;
	if (ret < 0) {
		return ret;
	}

	if (lr11xx_system_get_status(ctx, NULL, &s2, NULL) == LR11XX_STATUS_OK &&
	    s2.chip_mode != LR11XX_SYSTEM_CHIP_MODE_RX) {
		LOG_WRN("RX entry: chip is in mode %d, not RX — full re-entry", (int)s2.chip_mode);
		lr11xx_system_set_standby(ctx, LR11XX_SYSTEM_STANDBY_CFG_RC);
		lr11xx_apply_modem_config(data, cfg, false);
		lr11xx_system_clear_irq_status(ctx, LR11XX_SYSTEM_IRQ_ALL_MASK);
		ret = lr11xx_status(lr11xx_radio_set_rx_with_timeout_in_rtc_step(ctx, steps));
	}

	return ret;
}

/* SetRxDutyCycle(MODE_RX): a preamble detect extends the window to
 * 2*rx + sleep natively, so no StopTimerOnPreamble and no parked-RX
 * watchdog are needed. Window sizing belongs to the adapter. RTC steps from
 * the caller's microseconds: the window rounds up and the sleep down, so the
 * deaf time never exceeds the adapter's budget. Not verified after the
 * command: that GetStatus NSS edge would end the cycle it checks. */
static int lr11xx_rx_duty_cycle_start(const struct device *dev, uint32_t rx_us,
				      uint32_t sleep_us)
{
	struct lr11xx_data *data = dev->data;
	void *ctx = &data->hal_ctx;
	uint32_t rx_steps = (uint32_t)(((uint64_t)rx_us * 32768U + 999999U) / 1000000U);
	uint32_t slp_steps = (uint32_t)(((uint64_t)sleep_us * 32768U) / 1000000U);
	int ret;

	rx_steps = CLAMP(rx_steps, 1U, 0x00FFFFFFU);
	slp_steps = CLAMP(slp_steps, 1U, 0x00FFFFFFU);

	ret = lr11xx_rx_enter_standby(data);
	if (ret < 0) {
		return ret;
	}

	lr11xx_system_clear_irq_status(ctx, LR11XX_SYSTEM_IRQ_ALL_MASK);
	lora_radio_zc_rx_reset(dev);

	ret = lr11xx_status(lr11xx_radio_set_rx_duty_cycle_with_timings_in_rtc_step(
		ctx, rx_steps, slp_steps, LR11XX_RADIO_RX_DUTY_CYCLE_MODE_RX));
	data->in_standby = false;
	return ret;
}

/* Read the packet behind an RX done, CRC error or header error interrupt.
 * Delivered unless CRC_ERROR, a header error with no valid header, or a
 * header without the payload-CRC flag. */
static int lr11xx_rx_read(const struct device *dev, uint32_t irq, uint8_t *buf, uint8_t size,
			  int16_t *rssi, int8_t *snr)
{
	struct lr11xx_data *data = dev->data;
	void *ctx = &data->hal_ctx;
	lr11xx_radio_rx_buffer_status_t rx_stat;
	int len = -EIO;

	if ((irq & LR11XX_SYSTEM_IRQ_RX_DONE) &&
	    !(irq & (LR11XX_SYSTEM_IRQ_CRC_ERROR | LR11XX_SYSTEM_IRQ_HEADER_ERROR))) {
		if (lr11xx_rx_header_lacks_crc(data)) {
			LOG_WRN("RX rejected: header without CRC");
		} else if (lr11xx_radio_get_rx_buffer_status(ctx, &rx_stat) == LR11XX_STATUS_OK &&
			   rx_stat.pld_len_in_bytes > 0) {
			/* GetPacketStatus read here rather than through the SDK, which
			 * rounds the SNR to whole dB: RssiPkt, SnrPkt (quarter dB),
			 * SignalRssiPkt. Conversions as lr11xx_radio_get_lora_pkt_status(). */
			static const uint8_t pkt_status_cmd[2] = { 0x02, 0x04 };
			uint8_t pkt_raw[3] = { 0 };

			lr11xx_hal_read(ctx, pkt_status_cmd, sizeof(pkt_status_cmd),
					pkt_raw, sizeof(pkt_raw));
			*rssi = -(int16_t)(pkt_raw[0] >> 1);
			*snr = (int8_t)(((int8_t)pkt_raw[1] + 2) >> 2);
			data->last_snr_x4 = (int8_t)pkt_raw[1];

			len = MIN(rx_stat.pld_len_in_bytes, size);
			lr11xx_regmem_read_buffer8(ctx, buf, rx_stat.buffer_start_pointer, len);
		} else {
			LOG_WRN("RX: invalid length");
		}
	} else {
		LOG_DBG("RX error: CRC=%d HDR=%d RXDONE=%d",
			(irq & LR11XX_SYSTEM_IRQ_CRC_ERROR) ? 1 : 0,
			(irq & LR11XX_SYSTEM_IRQ_HEADER_ERROR) ? 1 : 0,
			(irq & LR11XX_SYSTEM_IRQ_RX_DONE) ? 1 : 0);
	}

	/* LR1110 errata: a header error drifts the reported buffer start +4 per
	 * later packet until a standby resets it (after the payload is read),
	 * and the RX buffer base shifts 4 bytes per packet until cleared
	 * (RadioLib does the same clear). */
	if (data->last_irq_raw & LR11XX_SYSTEM_IRQ_HEADER_ERROR) {
		lr11xx_system_set_standby(ctx, LR11XX_SYSTEM_STANDBY_CFG_RC);
		data->in_standby = true;
	}
	lr11xx_regmem_clear_rxbuffer(ctx);

	/* After RX_DONE or CRC_ERROR the loop has fallen back to STDBY_RC */
	if (irq & (LR11XX_SYSTEM_IRQ_RX_DONE | LR11XX_SYSTEM_IRQ_CRC_ERROR)) {
		data->in_standby = true;
	}

	return len;
}

static uint32_t lr11xx_airtime(const struct device *dev, uint32_t data_len)
{
	struct lr11xx_data *data = dev->data;
	struct lora_modem_config *mc = &data->modem_cfg;

	/* Use Semtech's calculation, including SF5/6 synchronization and the
	 * actual LDRO/CRC configuration.  The old SF>=11 && BW<=125 shortcut
	 * underestimated SF10/BW62.5 and SF12/BW250, including the TX watchdog
	 * budgets derived from this API. */
	lr11xx_radio_mod_params_lora_t mod = {
		.sf = (lr11xx_radio_lora_sf_t)mc->datarate,
		.bw = bw_enum_to_lr11xx(mc->bandwidth),
		.cr = cr_enum_to_lr11xx(mc->coding_rate),
		.ldro = lr11xx_ldro(mc),
	};
	lr11xx_radio_pkt_params_lora_t pkt = {
		.preamble_len_in_symb = mc->preamble_len,
		.header_type = LR11XX_RADIO_LORA_PKT_EXPLICIT,
		.pld_len_in_bytes = (uint8_t)data_len,
		.crc = mc->packet_crc_disable ? LR11XX_RADIO_LORA_CRC_OFF
					      : LR11XX_RADIO_LORA_CRC_ON,
	};
	return lr11xx_radio_get_lora_time_on_air_in_ms(&pkt, &mod);
}

/* Blocking-CAD wait budget scaled to the actual CAD duration:
 * nSym * Tsym + startup radio-side, plus IRQ latency margin.  A fixed
 * 200 ms fits 2-symbol CAD everywhere but is exceeded by 4-symbol CAD
 * on slow presets (SF12 @ 62.5 kHz = ~262 ms). */
static uint32_t lr11xx_cad_timeout_ms(struct lr11xx_data *data)
{
	struct lora_modem_config *mc = &data->modem_cfg;
	uint8_t sf = (uint8_t)mc->datarate;
	uint8_t symb_nb = mc->cad.symbol_num ?
			  (uint8_t)mc->cad.symbol_num : 2;
	uint32_t bw_hz = (uint32_t)(bw_enum_to_khz(mc->bandwidth) * 1000.0f);

	if (bw_hz == 0 || sf < 5 || sf > 12) {
		return 200;
	}

	uint32_t tsym_us = ((1UL << sf) * 1000000UL) / bw_hz;
	/* +1 symbol covers radio startup + internal processing tail */
	uint32_t ms = ((symb_nb + 1U) * tsym_us) / 1000U + 100U;

	return MAX(ms, 200U);
}

/* Grace period for the PREAMBLE_DETECTED -> SYNC_WORD_HEADER_VALID gap,
 * SF/BW-aware — same formula as the SX126x driver: (preamble_len + 8)
 * symbols covers worst-case preamble remainder + sync word + header
 * decode with margin. */
static uint32_t lr11xx_preamble_grace_ms(struct lr11xx_data *data)
{
	return zc_lora_preamble_grace_ms(
		(uint8_t)data->modem_cfg.datarate,
		(uint32_t)(bw_enum_to_khz(data->modem_cfg.bandwidth) * 1000.0f),
		data->modem_cfg.preamble_len);
}

/* Payload-phase bound for the header latch (zc_lora_timing.h). */
static uint32_t lr11xx_max_payload_ms(struct lr11xx_data *data)
{
	return zc_lora_max_payload_ms(
		(uint8_t)data->modem_cfg.datarate,
		(uint32_t)(bw_enum_to_khz(data->modem_cfg.bandwidth) * 1000.0f));
}

/* CAD_RX Rx bound in RTC steps (32768 Hz), 64-bit and saturated: the SDK
 * helper overflows above 131 s, which SF12/BW7.81 (~273 s) exceeds. */
static uint32_t lr11xx_cad_rx_timeout_steps(struct lr11xx_data *data)
{
	return zc_lora_ms_to_steps24(lr11xx_max_payload_ms(data), 32768U);
}

/* Settle after Rx entry before the first GetRssiInst: 16 RSSI averaging
 * windows (DS Table 13-82), the same model as the C++ sampler, floored at
 * the old 1 ms. */
static uint32_t lr11xx_rssi_settle_us(struct lr11xx_data *data)
{
	uint32_t bw_khz = (uint32_t)bw_enum_to_khz(data->modem_cfg.bandwidth);
	uint32_t settle;

	if (bw_khz == 0) {
		return 1000U;
	}
	settle = ((936U + bw_khz - 1U) / bw_khz) * 16U;

	return settle < 1000U ? 1000U : settle;
}

/* Sleep the whole millisecond, busy-wait only the remainder.  k_sleep() rounds
 * up to a tick and the tick period is a board Kconfig, so asking it for a
 * sub-millisecond excess is not portable; this keeps the old wait exactly and
 * adds the deficit on top. */
static void lr11xx_rssi_settle(struct lr11xx_data *data)
{
	uint32_t settle_us = lr11xx_rssi_settle_us(data);

	k_sleep(K_MSEC(1));
	if (settle_us > 1000U) {
		k_busy_wait(settle_us - 1000U);
	}
}

/* ── LR11xx extension API ───────────────────────────────────────────── */

/* Is a duty-cycled reception under way? Ask before standing the cycle down,
 * which would end it; with a cycle armed the gate cannot see the preamble
 * phase. Reading IRQs before a stand-down is safe. A preamble past its grace
 * with no header is stale. Lock held. */
static bool lr11xx_dc_rx_in_flight(const struct device *dev)
{
	struct lr11xx_data *data = dev->data;
	lr11xx_system_irq_mask_t irq = 0;

	if (data->common.op != LORA_RADIO_OP_RX_DUTY_CYCLE) {
		return false;
	}
	if (lr11xx_system_get_irq_status(&data->hal_ctx, &irq) != LR11XX_STATUS_OK) {
		return false;
	}
	if (irq & LR11XX_SYSTEM_IRQ_SYNC_WORD_HEADER_VALID) {
		return true;
	}
	if (irq & LR11XX_SYSTEM_IRQ_PREAMBLE_DETECTED) {
		uint32_t now = k_uptime_get_32();
		uint32_t seen = (uint32_t)atomic_get(&data->zc.preamble_seen_at_ms);

		if (seen == 0) {
			atomic_set(&data->zc.preamble_seen_at_ms, (atomic_val_t)(now == 0 ? 1U : now));
			return true;
		}
		return (now - seen) < lr11xx_preamble_grace_ms(data);
	}
	return false;
}

/* Bracket for reading RSSI in a reception. Any NSS edge in the duty-cycle
 * sleep phase silently ends the cycle (UM §7.2.6) and BUSY cannot tell sleep
 * from Rx on this family, so a duty cycle is stood down into continuous Rx
 * for the reading, after the front-end settle; lr11xx_rssi_end() re-arms it.
 * False when there is nothing to read. Lock held. LLD 04 §13. */
static bool lr11xx_rssi_begin(const struct device *dev)
{
	struct lr11xx_data *data = dev->data;

	if (data->common.op == LORA_RADIO_OP_RX) {
		return true;
	}
	if (data->common.op != LORA_RADIO_OP_RX_DUTY_CYCLE) {
		return false;
	}

	lr11xx_system_set_standby(&data->hal_ctx, LR11XX_SYSTEM_STANDBY_CFG_RC);
	lr11xx_radio_set_rx_with_timeout_in_rtc_step(&data->hal_ctx, 0xFFFFFF);
	data->in_standby = false;
	return true;
}

static void lr11xx_rssi_end(const struct device *dev)
{
	struct lr11xx_data *data = dev->data;

	if (data->common.op == LORA_RADIO_OP_RX_DUTY_CYCLE) {
		lora_radio_rx_restart(dev);
	}
}

int16_t lr11xx_get_rssi_inst(const struct device *dev)
{
	struct lr11xx_data *data = dev->data;
	int8_t rssi;
	int16_t out = -128;

	/* Non-blocking: a contended bus means the sampler simply retries.  -128
	 * is the sentinel LoRaRadio::triggerNoiseFloorCalibrate expects. */
	if (k_mutex_lock(&data->common.lock, K_NO_WAIT) != 0) {
		return -128;
	}
	if (lr11xx_dc_rx_in_flight(dev) || !lr11xx_rssi_begin(dev)) {
		k_mutex_unlock(&data->common.lock);
		return -128;
	}
	if (data->common.op == LORA_RADIO_OP_RX_DUTY_CYCLE) {
		lr11xx_rssi_settle(data);
	}

	if (lr11xx_radio_get_rssi_inst(&data->hal_ctx, &rssi) == LR11XX_STATUS_OK) {
		out = (int16_t)rssi;
	}

	lr11xx_rssi_end(dev);
	k_mutex_unlock(&data->common.lock);

	return out;
}

int lr11xx_get_rssi_burst(const struct device *dev, int16_t *out, int n,
			 uint32_t spacing_us)
{
	struct lr11xx_data *data = dev->data;
	bool dc;
	int got = 0;

	/* One stand-down for the whole burst: a per-sample read cost eight cycle
	 * tear-downs, latch wipes and settles per sampling interval. */
	if (k_mutex_lock(&data->common.lock, K_NO_WAIT) != 0) {
		return 0;
	}
	/* A packet already on its way in: same verdict as a preamble landing
	 * inside the window -- the caller abandons the burst and retries. */
	if (lr11xx_dc_rx_in_flight(dev)) {
		k_mutex_unlock(&data->common.lock);
		return -EBUSY;
	}
	dc = data->common.op == LORA_RADIO_OP_RX_DUTY_CYCLE;
	if (!lr11xx_rssi_begin(dev)) {
		k_mutex_unlock(&data->common.lock);
		return 0;
	}
	if (dc) {
		/* Clear the latched reception bits so the check after the loop sees
		 * only what arrived inside the window (the cycle is already down). */
		lr11xx_system_clear_irq_status(&data->hal_ctx,
					       LR11XX_SYSTEM_IRQ_PREAMBLE_DETECTED |
					       LR11XX_SYSTEM_IRQ_SYNC_WORD_HEADER_VALID |
					       LR11XX_SYSTEM_IRQ_CMD_ERROR);
		lr11xx_rssi_settle(data);
	}

	for (int i = 0; i < n; i++) {
		int8_t rssi;

		if (i) {
			k_busy_wait(spacing_us);
		}
		if (lr11xx_radio_get_rssi_inst(&data->hal_ctx, &rssi) != LR11XX_STATUS_OK) {
			break;
		}
		out[i] = (int16_t)rssi;
		got++;
	}

	/* A reception inside the window contaminates the samples: report -EAGAIN.
	 * Only this bracket can see it; the re-arm clears the latch before the
	 * caller's own isReceiving() re-check runs. */
	if (dc) {
		lr11xx_system_irq_mask_t irq = 0;

		if (lr11xx_system_get_irq_status(&data->hal_ctx, &irq) == LR11XX_STATUS_OK &&
		    (irq & (LR11XX_SYSTEM_IRQ_PREAMBLE_DETECTED |
			    LR11XX_SYSTEM_IRQ_SYNC_WORD_HEADER_VALID))) {
			got = -EAGAIN;
		}
	}

	lr11xx_rssi_end(dev);
	k_mutex_unlock(&data->common.lock);

	return got;
}

/* Payload phase from the DIO1-stamped latch; with a duty cycle armed that is
 * the only answer (no bus access, and BUSY is high in sleep and in Rx). */
bool lr11xx_is_receiving(const struct device *dev)
{
	return lora_radio_zc_is_receiving(dev);
}

uint32_t lr11xx_get_dc_timeout_restarts(const struct device *dev)
{
	return lora_radio_zc_dc_restarts(dev);
}

void lr11xx_reset_dc_timeout_restarts(const struct device *dev)
{
	lora_radio_zc_reset_dc_restarts(dev);
}

int8_t lr11xx_get_last_snr_x4(const struct device *dev)
{
	struct lr11xx_data *data = dev->data;

	return data->last_snr_x4;
}

uint32_t lr11xx_get_wakeup_time_us(const struct device *dev)
{
	const struct lr11xx_config *cfg = dev->config;
	/* Context restore + PLL lock (~1.5 ms) plus the TCXO startup delay
	 * where fitted.  Per the LR11xx SetRxDutyCycle model the wake
	 * transition is deaf time between sleep and RX, counting against the
	 * adapter's preamble-catch budget — same accounting as the SX126x. */
	uint32_t us = 1500;

	if (cfg->tcxo_voltage_mv > 0) {
		us += cfg->tcxo_startup_delay_ms * 1000U;
	}
	return us;
}

void lr11xx_set_rx_boost(const struct device *dev, bool enable)
{
	struct lr11xx_data *data = dev->data;

	/* Skip if already in the desired state — SetRxBoosted is a
	 * persistent register, redundant calls are wasteful. */
	if (data->rx_boost_enabled == enable) {
		return;
	}

	data->rx_boost_enabled = enable;
	LOG_DBG("RX boost %s", enable ? "enabled" : "disabled");

	k_mutex_lock(&data->common.lock, K_FOREVER);
	if (op_is_rx(data->common.op)) {
		/* In a reception the radio is configured: apply now, standing a
		 * duty cycle down around the write (any command in its sleep
		 * phase would end it). */
		bool dc = data->common.op == LORA_RADIO_OP_RX_DUTY_CYCLE;

		if (dc) {
			lr11xx_system_set_standby(&data->hal_ctx, LR11XX_SYSTEM_STANDBY_CFG_RC);
			data->in_standby = true;
		}
		lr11xx_radio_cfg_rx_boosted(&data->hal_ctx, enable);
		/* Clear spurious CMD_ERROR from SetRxBoosted (FW artifact) */
		lr11xx_system_clear_irq_status(&data->hal_ctx, LR11XX_SYSTEM_IRQ_ALL_MASK);
		data->rx_boost_applied = enable;
		if (dc) {
			lora_radio_rx_restart(dev);
		}
	} else {
		/* Applied at the next RX entry, with the radio configured */
		data->rx_boost_applied = false;
	}
	k_mutex_unlock(&data->common.lock);
}

/* ── Extension API: receiver hygiene ─────────────────────────────────
 *
 * Warm sleep, then recalibrate (as Arduino's lr11x0ResetAGC()).
 * calibrate(0x3F) here includes image rejection and reverts it to
 * 902-928 MHz, so the image cal is re-issued afterwards. */
static void lr11xx_recalibrate_locked(struct lr11xx_data *data)
{
	void *ctx = &data->hal_ctx;
	lr11xx_system_sleep_cfg_t sleep_cfg = {
		.is_warm_start = true,
		.is_rtc_timeout = false,
	};

	lr11xx_system_set_sleep(ctx, sleep_cfg, 0);
	k_sleep(K_USEC(500));
	data->hal_ctx.radio_is_sleeping = true;

	lr11xx_system_set_standby(ctx, LR11XX_SYSTEM_STANDBY_CFG_RC);
	lr11xx_system_calibrate(ctx, 0x3F);

	if (data->common.configured) {
		uint16_t freq_mhz = data->modem_cfg.frequency / 1000000;

		lr11xx_system_calibrate_image_in_mhz(ctx, freq_mhz - 4,
						     freq_mhz + 4);
	}

	/* Settle before handing the chip back: wait_on_busy() can miss a BUSY that
	 * has not risen yet, and a SetRxDutyCycle into a calibrating chip is
	 * dropped (deaf until the next reset). */
	k_sleep(K_MSEC(10));

	if (data->rx_boost_enabled) {
		lr11xx_radio_cfg_rx_boosted(ctx, true);
		data->rx_boost_applied = true;
	}

	data->in_standby = true;
}

/* Redo the frequency-dependent calibrations after temperature drift. Not
 * an AGC reset: that is an SX126x remedy, and on this part it cost packets.
 * Ends the reception; the caller re-enters it with startReceive(). */
void lr11xx_recalibrate(const struct device *dev)
{
	struct lr11xx_data *data = dev->data;

	if (!data->common.configured) {
		return;
	}

	/* Bounded, for the same reason sx126x_reset_agc() bounds its own: a long
	 * packet holds this lock for its full airtime, and K_FOREVER would stall
	 * the dispatcher thread for all of it. */
	if (k_mutex_lock(&data->common.lock, K_MSEC(50)) != 0) {
		LOG_DBG("recalibrate: lock busy, deferring");
		return;
	}
	if (lr11xx_dc_rx_in_flight(dev)) {
		LOG_DBG("recalibrate: reception in flight, deferring");
		k_mutex_unlock(&data->common.lock);
		return;
	}

	lora_radio_zc_recv_async(dev, NULL, NULL);

	if (lora_radio_op_begin(dev, LORA_RADIO_OP_CONFIG) < 0) {
		LOG_DBG("recalibrate: radio busy, deferring");
		k_mutex_unlock(&data->common.lock);
		return;
	}

	lr11xx_recalibrate_locked(data);

	lora_radio_op_end(dev, 0);
	k_mutex_unlock(&data->common.lock);
}

uint8_t lr11xx_cad_peak_min(void)
{
	return LR11XX_CAD_PEAK_MIN;
}

uint8_t lr11xx_cad_peak_max(void)
{
	return LR11XX_CAD_PEAK_MAX;
}

/* Start the configured CAD on a claimed radio out of RX */
static int lr11xx_cad_start(const struct device *dev)
{
	struct lr11xx_data *data = dev->data;
	void *ctx = &data->hal_ctx;
	struct lora_modem_config *mc = &data->modem_cfg;

	uint8_t sf = (uint8_t)mc->datarate;
	/* Both the table lookup and the timeout need the symbol count, so it is
	 * resolved before the base peak rather than after it. */
	uint8_t symb_nb = mc->cad.symbol_num ? (uint8_t)mc->cad.symbol_num : 2;
	uint16_t bw_khz = (uint16_t)bw_enum_to_khz(mc->bandwidth);
	uint8_t detect_peak = lr11xx_cad_detect_peak(sf, bw_khz, symb_nb);

	if (mc->cad.detection_peak != 0) {
		detect_peak = mc->cad.detection_peak;
	} else if (data->zc.cad_peak_offset != 0) {
		/* Adaptive-CAD operating offset (base +/- learned delta).
		 * LR11xx detPeak scale is ~50-85 — never mix with SX126x. */
		int peak = (int)detect_peak + data->zc.cad_peak_offset;

		if (peak < LR11XX_CAD_PEAK_MIN) {
			peak = LR11XX_CAD_PEAK_MIN;
		} else if (peak > LR11XX_CAD_PEAK_MAX) {
			peak = LR11XX_CAD_PEAK_MAX;
		}
		detect_peak = (uint8_t)peak;
	}
	if (data->zc.cad_probe_peak != 0) {
		/* One-shot calibration probe: absolute peak wins over all. */
		detect_peak = data->zc.cad_probe_peak;
	}

	lr11xx_radio_cad_params_t cad = {
		.cad_symb_nb = symb_nb,
		.cad_detect_peak = detect_peak,
		.cad_detect_min = mc->cad.detection_minimum ? mc->cad.detection_minimum : 10,
		/* Per-CAD exit: the probe continues into Rx on a detection, LBT does not.
		 * Detection itself is identical. cad_timeout is in 32768 Hz RTC steps
		 * (the SDK prose says 31.25 us; it is wrong). */
		/* Always CAD_ONLY on the wire: the chip's own CAD_RX exit leaves it in Rx
		 * but deaf (14% of packets lost, 2026-09-02). The DIO1 handler arms the
		 * follow-on Rx with a plain SetRx instead, as on the SX126x. */
		.cad_exit_mode = LR11XX_RADIO_CAD_EXIT_MODE_STANDBYRC,
		.cad_timeout = 0,
	};

	if (lr11xx_radio_set_cad_params(ctx, &cad) != LR11XX_STATUS_OK) {
		return -EIO;
	}

	lr11xx_system_clear_irq_status(ctx, LR11XX_SYSTEM_IRQ_ALL_MASK);
	lora_radio_zc_rx_reset(dev);
	data->in_standby = false;

	return lr11xx_status(lr11xx_radio_set_cad(ctx));
}

/* ── Chip ops for the operation layer ───────────────────────────────── */

static int lr11xx_zc_irq_peek(const struct device *dev, uint32_t *irq)
{
	struct lr11xx_data *data = dev->data;
	lr11xx_system_irq_mask_t status = 0;
	int ret = lr11xx_status(lr11xx_system_get_irq_status(&data->hal_ctx, &status));

	*irq = status;
	return ret;
}

/* CMD_ERROR goes with every partial clear: the LR1110 sets it whenever
 * ClearIrq's mask excludes it (all FW versions). */
static int lr11xx_zc_irq_clear(const struct device *dev, uint32_t mask)
{
	struct lr11xx_data *data = dev->data;

	return lr11xx_status(lr11xx_system_clear_irq_status(
		&data->hal_ctx, mask | LR11XX_SYSTEM_IRQ_CMD_ERROR));
}

static bool lr11xx_zc_lbt(const struct device *dev)
{
	struct lr11xx_data *data = dev->data;

	return data->modem_cfg.cad.mode == LORA_CAD_MODE_LBT;
}

/* CAD_ONLY left the chip in STBY_RC: arm the follow-on Rx with the normal
 * SetRx, bounded by the max-payload figure so a terminal IRQ is certain. */
static int lr11xx_zc_cad_rx_arm(const struct device *dev)
{
	struct lr11xx_data *data = dev->data;

	data->in_standby = false;
	return lr11xx_status(lr11xx_radio_set_rx_with_timeout_in_rtc_step(
		&data->hal_ctx, lr11xx_cad_rx_timeout_steps(data)));
}

static uint32_t lr11xx_zc_cad_timeout_ms(const struct device *dev)
{
	return lr11xx_cad_timeout_ms(dev->data);
}

static uint32_t lr11xx_zc_preamble_grace_ms(const struct device *dev)
{
	return lr11xx_preamble_grace_ms(dev->data);
}

static uint32_t lr11xx_zc_max_payload_ms(const struct device *dev)
{
	return lr11xx_max_payload_ms(dev->data);
}

static int lr11xx_zc_cad_stop(const struct device *dev)
{
	return lr11xx_stop(dev, LORA_RADIO_OP_CAD);
}

static const struct lora_radio_ops lr11xx_radio_ops = {
	.irq_tx_done = LR11XX_SYSTEM_IRQ_TX_DONE,
	/* A CRC or header error ends a reception too, and reaches the callback
	 * as a failed one (rx_errors) */
	.irq_rx_done = LR11XX_SYSTEM_IRQ_RX_DONE | LR11XX_SYSTEM_IRQ_CRC_ERROR |
		       LR11XX_SYSTEM_IRQ_HEADER_ERROR,
	.irq_timeout = LR11XX_SYSTEM_IRQ_TIMEOUT,
	.sleeps = false,
	.rx_errors = true,
	.wake = lr11xx_wake,
	.sleep = lr11xx_sleep,
	.stop = lr11xx_stop,
	.irq_get = lr11xx_irq_get,
	.irq_rearm = lr11xx_irq_rearm,
	.irq_other = lora_radio_zc_irq_other,
	.tx_start = lr11xx_tx_start,
	.rx_prepare = lr11xx_rx_prepare,
	.rx_start = lr11xx_rx_start,
	.rx_duty_cycle_start = lr11xx_rx_duty_cycle_start,
	.rx_read = lr11xx_rx_read,
	.airtime = lr11xx_airtime,
};

static const struct lora_radio_zc_ops lr11xx_zc_ops = {
	.irq_preamble = LR11XX_SYSTEM_IRQ_PREAMBLE_DETECTED,
	.irq_header_valid = LR11XX_SYSTEM_IRQ_SYNC_WORD_HEADER_VALID,
	.irq_header_err = LR11XX_SYSTEM_IRQ_HEADER_ERROR,
	.irq_timeout = LR11XX_SYSTEM_IRQ_TIMEOUT,
	.irq_cad_done = LR11XX_SYSTEM_IRQ_CAD_DONE,
	.irq_cad_detected = LR11XX_SYSTEM_IRQ_CAD_DETECTED,
	.irq_terminal = LR11XX_SYSTEM_IRQ_RX_DONE | LR11XX_SYSTEM_IRQ_CRC_ERROR |
			LR11XX_SYSTEM_IRQ_HEADER_ERROR | LR11XX_SYSTEM_IRQ_TIMEOUT,
	.irq_rx_proof = LR11XX_SYSTEM_IRQ_RX_DONE | LR11XX_SYSTEM_IRQ_CRC_ERROR |
			LR11XX_SYSTEM_IRQ_HEADER_ERROR,
	.irq_gate = LR11XX_SYSTEM_IRQ_PREAMBLE_DETECTED |
		    LR11XX_SYSTEM_IRQ_SYNC_WORD_HEADER_VALID | LR11XX_SYSTEM_IRQ_HEADER_ERROR,
	.dc_no_poll = true,
	.busy_when_contended = false,
	.irq_peek = lr11xx_zc_irq_peek,
	.irq_clear = lr11xx_zc_irq_clear,
	.lbt = lr11xx_zc_lbt,
	.cad_start = lr11xx_cad_start,
	.cad_stop = lr11xx_zc_cad_stop,
	.cad_rx_arm = lr11xx_zc_cad_rx_arm,
	.cad_base_peak = lr11xx_cad_base_peak,
	.cad_peak_min = lr11xx_cad_peak_min,
	.cad_peak_max = lr11xx_cad_peak_max,
	.cad_timeout_ms = lr11xx_zc_cad_timeout_ms,
	.preamble_grace_ms = lr11xx_zc_preamble_grace_ms,
	.max_payload_ms = lr11xx_zc_max_payload_ms,
};

/* ── Extension API: adaptive CAD ────────────────────────────────────── */

uint8_t lr11xx_cad_base_peak(const struct device *dev)
{
	struct lr11xx_data *data = dev->data;

	/* Must mirror lr11xx_cad_start()'s lookup exactly — bandwidth and symbol
	 * count included.  This is what `get cad` prints as the base and what
	 * the C++ staircase offsets from, so a base that disagreed with the
	 * peak actually programmed would make every rung a lie. */
	return lr11xx_cad_detect_peak(
		(uint8_t)data->modem_cfg.datarate,
		(uint16_t)bw_enum_to_khz(data->modem_cfg.bandwidth),
		data->modem_cfg.cad.symbol_num
			? (uint8_t)data->modem_cfg.cad.symbol_num : 2);
}

void lr11xx_cad_set_peak_offset(const struct device *dev, int8_t offset)
{
	lora_radio_zc_cad_set_peak_offset(dev, offset);
}

int lr11xx_cad_probe(const struct device *dev, int8_t peak_offset)
{
	return lora_radio_zc_cad_probe(dev, peak_offset);
}

uint32_t lr11xx_cad_rx_timeout_ms(const struct device *dev)
{
	struct lr11xx_data *data = dev->data;

	/* Derived from the exact step count do_cad() programs, so the caller's
	 * wait and the chip's deadline cannot drift apart -- including when the
	 * 24-bit saturation in lr11xx_cad_rx_timeout_steps() shortens it. */
	return (uint32_t)(((uint64_t)lr11xx_cad_rx_timeout_steps(data) * 1000U)
			  / 32768U);
}

int lr11xx_cad_rx_outcome(const struct device *dev)
{
	return lora_radio_zc_cad_rx_outcome(dev);
}

/* ── Deferred hardware init ─────────────────────────────────────────── */

static int lr11xx_hw_init(struct lr11xx_data *data,
			  const struct lr11xx_config *cfg)
{
	void *ctx = &data->hal_ctx;

	LOG_INF("LR11xx hardware init starting");

	/* Hardware reset + chip detection with retry.  Noisy power-up or
	 * slow TCXO startup can cause the first attempt to fail.  RadioLib
	 * retries up to 10 times — we use 3 which is plenty for Zephyr
	 * where POST_KERNEL init runs well after power stabilises. */
	lr11xx_system_version_t ver;
	bool found = false;

	for (int attempt = 0; attempt < 3; attempt++) {
		lr11xx_hal_status_t hal_rc = lr11xx_hal_reset(ctx);
		if (hal_rc != LR11XX_HAL_STATUS_OK) {
			LOG_WRN("LR11xx reset failed (attempt %d)", attempt);
			k_msleep(10);
			continue;
		}

		lr11xx_status_t st = lr11xx_system_get_version(ctx, &ver);
		if (st == LR11XX_STATUS_OK) {
			found = true;
			break;
		}

		LOG_WRN("LR11xx get_version failed (attempt %d)", attempt);
		k_msleep(10);
	}

	if (!found) {
		LOG_ERR("LR11xx not found after 3 attempts");
		return -EIO;
	}

	LOG_INF("LR11xx HW:0x%02X Type:0x%02X FW:0x%04X",
		ver.hw, ver.type, ver.fw);

	if (ver.type == LR11XX_TYPE_LR1110 && ver.fw < LR11XX_MIN_FW_SYNC_WORD) {
		LOG_ERR("LR1110 FW 0x%04X < 0x%04X: sync word cannot be changed, "
			"node will stay on the public sync word and be invisible "
			"to the mesh — upgrade the chip firmware",
			ver.fw, LR11XX_MIN_FW_SYNC_WORD);
	}

	/* The chip's own power-on calibration runs before it knows a TCXO is fitted
	 * (UM §2.4.1), so a TCXO board latches HF_XOSC_START_ERR at reset. Clear
	 * that here, so the check after Calibrate reports only this init's errors
	 * (LLD 04 §20). */
	{
		uint16_t reset_errors = 0;

		lr11xx_system_get_errors(ctx, &reset_errors);
		if (reset_errors) {
			LOG_INF("Errors latched at reset: 0x%04x (cleared before TCXO setup)",
				reset_errors);
		}
		lr11xx_system_clear_errors(ctx);
	}

	/* TCXO */
	if (cfg->tcxo_voltage_mv > 0) {
		lr11xx_system_set_tcxo_mode(ctx,
					    get_tcxo_voltage(cfg->tcxo_voltage_mv),
					    lr11xx_tcxo_steps(cfg));
		LOG_DBG("TCXO: %dmV", cfg->tcxo_voltage_mv);
	}

	/* DC-DC */
	lr11xx_system_set_reg_mode(ctx, LR11XX_SYSTEM_REG_MODE_DCDC);

	/* RF switch */
	lr11xx_system_rfswitch_cfg_t rfsw = {
		.enable  = cfg->rfswitch_enable,
		.standby = cfg->rfswitch_standby,
		.rx      = cfg->rfswitch_rx,
		.tx      = cfg->rfswitch_tx,
		.tx_hp   = cfg->rfswitch_tx_hp,
		.tx_hf   = 0,
		.gnss    = cfg->rfswitch_gnss,
		.wifi    = 0,
	};
	lr11xx_system_set_dio_as_rf_switch(ctx, &rfsw);
	LOG_INF("RF switch: en=0x%02x rx=0x%02x tx=0x%02x txhp=0x%02x",
		rfsw.enable, rfsw.rx, rfsw.tx, rfsw.tx_hp);

	data->drive_dio_in_sleep = !(ver.type == LR11XX_TYPE_LR1110 &&
				     ver.fw < LR11XX_MIN_FW_DRIVE_DIO);
	if (!data->drive_dio_in_sleep) {
		LOG_WRN("LR1110 FW 0x%04X < 0x%04X: DIOs float in sleep, "
			"duty-cycle RX relies on the board's IRQ pull-down",
			ver.fw, LR11XX_MIN_FW_DRIVE_DIO);
	}
	lr11xx_apply_dio_sleep_drive(data);

	/* Calibrate all 6 blocks (LF RC, HF RC, PLL, ADC, IMG, PLL TX).
	 * LR11xx has 6 cal blocks (0x3F), not 7 like SX126x. */
	lr11xx_system_calibrate(ctx, 0x3F);
	LOG_INF("Calibration OK");

	/* After RX/TX, fall back to STBY_RC (not FS).  Without this the
	 * chip may linger in FS mode, affecting RX chain re-init. */
	lr11xx_radio_set_rx_tx_fallback_mode(ctx, LR11XX_RADIO_FALLBACK_STDBY_RC);

	/* LoRa mode */
	lr11xx_radio_set_pkt_type(ctx, LR11XX_RADIO_PKT_TYPE_LORA);

	/* Clear any errors accumulated during init (calibration, TCXO, etc.)
	 * and any pending IRQ bits — otherwise CMD_ERROR (bit 22) will fire
	 * DIO1 immediately after we enable it. */
	uint16_t sys_errors = 0;
	lr11xx_system_get_errors(ctx, &sys_errors);
	if (sys_errors) {
		LOG_WRN("System errors at init: 0x%04x — clearing", sys_errors);
	}
	lr11xx_system_clear_errors(ctx);
	lr11xx_system_clear_irq_status(ctx, LR11XX_SYSTEM_IRQ_ALL_MASK);

	/* Enable DIO1 */
	lr11xx_hal_enable_dio1_irq(&data->hal_ctx);

	/* Set default boost from DTS — actual hardware register write
	 * is deferred to start_rx() where the radio is fully configured
	 * (frequency, modulation, pkt params).  RadioLib/Arduino calls
	 * SetRxBoosted after full configuration.  Calling it here (before
	 * frequency is set) triggers CMD_ERROR on all LR1110 FW versions. */
	data->rx_boost_enabled = cfg->rx_boosted;
	data->rx_boost_applied = false;

	data->hw_initialized = true;
	LOG_INF("LR11xx driver ready");
	return 0;
}

/* ── Driver API: config ─────────────────────────────────────────────── */

static int lr11xx_apply_config(const struct device *dev, const void *cfg_in)
{
	struct lr11xx_data *data = dev->data;
	const struct lora_modem_config *config = cfg_in;
	uint16_t freq_mhz = config->frequency / 1000000;

	memcpy(&data->modem_cfg, config, sizeof(*config));

	/* Tight ±2 MHz image calibration for the configured frequency; the modem
	 * parameters themselves are written at RX and TX entry */
	return lr11xx_status(lr11xx_system_calibrate_image_in_mhz(&data->hal_ctx,
								  freq_mhz - 2, freq_mhz + 2));
}

static int lr11xx_lora_config(const struct device *dev,
			      const struct lora_modem_config *config)
{
	struct lr11xx_data *data = dev->data;
	const struct lr11xx_config *cfg = dev->config;
	int ret;

	if (!lr11xx_bw_supported(config->bandwidth)) {
		LOG_ERR("Unsupported bandwidth: %d kHz", (int)config->bandwidth);
		return -EINVAL;
	}

	/* Deferred hardware init — first config() triggers the heavy work */
	if (!data->hw_initialized) {
		k_mutex_lock(&data->common.lock, K_FOREVER);
		ret = lr11xx_hw_init(data, cfg);
		k_mutex_unlock(&data->common.lock);
		if (ret != 0) {
			LOG_ERR("Hardware init failed: %d", ret);
			return ret;
		}
	}

	ret = lora_radio_configure(dev, lr11xx_apply_config, config);
	if (ret == 0) {
		LOG_INF("config: %uHz SF%d BW%d CR%d pwr=%d tx=%d",
			config->frequency, config->datarate, config->bandwidth,
			config->coding_rate, config->tx_power, config->tx);
	}
	return ret;
}

/* ── Wedge-recovery watchdog ────────────────────────────────────────── */

/* Wedge watchdog: BUSY continuously high past any legitimate DC cycle with
 * no DIO1 for 12 s can only be a wedge; hardware reset and re-arm. Reads
 * the BUSY GPIO only, so it cannot disturb the chip. */
static void lr11xx_wedge_watchdog_handler(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct lr11xx_data *data = CONTAINER_OF(dwork, struct lr11xx_data,
						wedge_work);
	const struct device *dev = data->common.dev;

	/* Only monitor steady RX. */
	if (!op_is_rx(data->common.op) || !data->common.configured) {
		goto rearm;
	}

	/* Recent DIO1 activity = chip provably alive. */
	if ((k_uptime_get_32() - data->last_dio1_ms) < LR11XX_WEDGE_IDLE_MS) {
		goto rearm;
	}

	/* Idle: either quiet RF (chip still DC-cycling) or a wedge.  Poll BUSY
	 * continuously for one confirm window — a healthy chip shows a low edge
	 * within a cycle; a wedge stays high the whole window. */
	{
		uint32_t start = k_uptime_get_32();
		bool saw_low = false;

		while ((k_uptime_get_32() - start) < LR11XX_WEDGE_CONFIRM_MS) {
			if (!gpio_pin_get_dt(&data->hal_ctx.busy)) {
				saw_low = true;
				break;
			}
			k_msleep(2);
		}
		if (saw_low) {
			goto rearm;   /* alive */
		}
	}

	LOG_ERR("LR11xx wedge (BUSY stuck, DIO1 silent >%ums) — hardware reset",
		LR11XX_WEDGE_IDLE_MS);
	k_mutex_lock(&data->common.lock, K_FOREVER);
	if (op_is_rx(data->common.op)) {
		lr11xx_recover(dev);
	}
	k_mutex_unlock(&data->common.lock);
	data->last_dio1_ms = k_uptime_get_32();

rearm:
	k_work_schedule_for_queue(&data->wedge_wq, &data->wedge_work,
				  K_MSEC(LR11XX_WEDGE_CHECK_MS));
}

/* ── Driver init (lightweight — runs at POST_KERNEL) ────────────────── */

static int lr11xx_lora_init(const struct device *dev)
{
	struct lr11xx_data *data = dev->data;
	const struct lr11xx_config *cfg = dev->config;
	int ret;

	data->hw_initialized = false;

	lora_radio_init(dev);
	lora_radio_zc_init(dev, &lr11xx_zc_ops);

	/* Dedicated DIO1 work queue at high priority, for lora_radio's work */
	k_work_queue_start(&data->dio1_wq, cfg->dio1_wq_stack,
			   LR11XX_DIO1_WQ_STACK_SIZE,
			   K_PRIO_COOP(7),
			   &(const struct k_work_queue_config){ .name = "lr11xx_dio1" });

	/* Wedge-recovery watchdog on its own queue (see handler).  Same priority
	 * as DIO1 so it never preempts RX; its confirm poll yields every 2 ms. */
	k_work_init_delayable(&data->wedge_work, lr11xx_wedge_watchdog_handler);
	k_work_queue_start(&data->wedge_wq, cfg->wedge_wq_stack,
			   LR11XX_WEDGE_WQ_STACK_SIZE,
			   K_PRIO_COOP(7),
			   &(const struct k_work_queue_config){ .name = "lr11xx_wedge" });
	data->last_dio1_ms = k_uptime_get_32();
	k_work_schedule_for_queue(&data->wedge_wq, &data->wedge_work,
				  K_MSEC(LR11XX_WEDGE_CHECK_MS));

	/* Check SPI bus */
	if (!spi_is_ready_dt(&cfg->bus)) {
		LOG_ERR("SPI bus not ready");
		return -ENODEV;
	}

	/* Fill HAL context from DTS config */
	memset(&data->hal_ctx, 0, sizeof(data->hal_ctx));
	data->hal_ctx.spi_dev = cfg->bus.bus;
	data->hal_ctx.spi_cfg = cfg->bus.config;
	/* The HAL drives NSS by hand: clear both cs_is_gpio and the port so
	 * spi_context_cs_control() leaves CS alone. */
	data->hal_ctx.spi_cfg.cs.cs_is_gpio = false;
	data->hal_ctx.spi_cfg.cs.gpio.port = NULL;
	data->hal_ctx.nss.port = cfg->bus.config.cs.gpio.port;
	data->hal_ctx.nss.pin = cfg->bus.config.cs.gpio.pin;
	data->hal_ctx.nss.dt_flags = cfg->bus.config.cs.gpio.dt_flags;
	data->hal_ctx.reset = cfg->reset;
	data->hal_ctx.busy = cfg->busy;
	data->hal_ctx.dio1 = cfg->dio1;
	data->hal_ctx.tcxo_voltage_mv = cfg->tcxo_voltage_mv;
	data->hal_ctx.tcxo_startup_us = cfg->tcxo_startup_delay_ms * 1000;
	data->hal_ctx.radio_is_sleeping = false;

	/* Init HAL GPIOs */
	ret = lr11xx_hal_init(&data->hal_ctx);
	if (ret != 0) {
		LOG_ERR("HAL init failed: %d", ret);
		return ret;
	}

	lr11xx_hal_set_dio1_callback(&data->hal_ctx, lr11xx_dio1_callback, (void *)dev);

	LOG_INF("LR11xx driver registered (hw init deferred to first config)");
	return 0;
}

/* ── Device instantiation ───────────────────────────────────────────── */

static DEVICE_API(lora, lr11xx_lora_api) = {
	.config     = lr11xx_lora_config,
	.airtime    = lora_radio_airtime,
	.send       = lora_radio_send,
	.send_async = lora_radio_zc_send_async,
	.recv       = lora_radio_recv,
	.recv_async = lora_radio_zc_recv_async,
	.cad        = lora_radio_zc_cad,
	.cad_async  = lora_radio_zc_cad_async,
	/* MODE_RX sniff: same preamble-detect-and-extend (2*rx+sleep) as the
	 * SX126x, sized by the shared adapter math. */
	.recv_duty_cycle_async = lora_radio_zc_recv_duty_cycle_async,
};

#define LR11XX_INIT(n)                                                     \
	K_THREAD_STACK_DEFINE(lr11xx_dio1_wq_stack_##n,                    \
			      LR11XX_DIO1_WQ_STACK_SIZE);                  \
	K_THREAD_STACK_DEFINE(lr11xx_wedge_wq_stack_##n,                   \
			      LR11XX_WEDGE_WQ_STACK_SIZE);                 \
	static struct lr11xx_data lr11xx_data_##n;                         \
	static const struct lr11xx_config lr11xx_config_##n = {            \
		.common = { .ops = &lr11xx_radio_ops,                      \
			    .work_q = &lr11xx_data_##n.dio1_wq },          \
		.bus = SPI_DT_SPEC_INST_GET(n,                             \
			SPI_WORD_SET(8) | SPI_OP_MODE_CONTROLLER |         \
			SPI_TRANSFER_MSB),                                 \
		.reset = GPIO_DT_SPEC_INST_GET(n, reset_gpios),            \
		.busy  = GPIO_DT_SPEC_INST_GET(n, busy_gpios),            \
		.dio1  = GPIO_DT_SPEC_INST_GET(n, irq_gpios),            \
		.tcxo_voltage_mv =                                         \
			DT_INST_PROP_OR(n, tcxo_voltage, 0),           \
		.tcxo_startup_delay_ms =                                   \
			DT_INST_PROP_OR(n, tcxo_power_startup_delay_ms, 5),     \
		.rx_boosted = DT_INST_PROP(n, rx_boosted),                 \
		.rfswitch_enable  = DT_INST_PROP_OR(n, rfsw_enable, 0),\
		.rfswitch_standby = DT_INST_PROP_OR(n, rfsw_standby,0),\
		.rfswitch_rx      = DT_INST_PROP_OR(n, rfsw_rx, 0),   \
		.rfswitch_tx      = DT_INST_PROP_OR(n, rfsw_tx, 0),   \
		.rfswitch_tx_hp   = DT_INST_PROP_OR(n, rfsw_tx_hp, 0),\
		.rfswitch_gnss    = DT_INST_PROP_OR(n, rfsw_gnss, 0), \
		.pa_hp_sel        = DT_INST_PROP_OR(n, pa_hp_sel, 7),     \
		.pa_duty_cycle    = DT_INST_PROP_OR(n, pa_duty_cycle, 4), \
		.dio1_wq_stack    = lr11xx_dio1_wq_stack_##n,              \
		.wedge_wq_stack   = lr11xx_wedge_wq_stack_##n,             \
	};                                                                 \
	DEVICE_DT_INST_DEFINE(n, lr11xx_lora_init, NULL,                   \
			      &lr11xx_data_##n, &lr11xx_config_##n,        \
			      POST_KERNEL, CONFIG_LORA_INIT_PRIORITY,      \
			      &lr11xx_lora_api);

DT_INST_FOREACH_STATUS_OKAY(LR11XX_INIT)

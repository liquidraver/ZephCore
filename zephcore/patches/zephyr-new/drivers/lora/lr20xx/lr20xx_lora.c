/*
 * SPDX-License-Identifier: MIT
 * LR20xx Zephyr LoRa driver
 *
 * Implements the standard Zephyr lora_driver_api using the Semtech lr20xx_driver
 * SDK. All SPI access, DIO1 IRQ handling, and radio state management is internal.
 */

#define DT_DRV_COMPAT semtech_lr2021

#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/drivers/lora.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <string.h>
#include <math.h>

#include <zephyr/drivers/lora/lr20xx_lora.h>
#include "lr20xx_hal_zephyr.h"
#include "lr20xx_radio_common.h"
#include "lr20xx_radio_common_types.h"
#include "lr20xx_radio_lora.h"
#include "lr20xx_radio_lora_types.h"
#include "lr20xx_radio_fifo.h"
#include "lr20xx_system.h"
#include "lr20xx_system_types.h"
#include "lr20xx_workarounds.h"
#include "lr20xx_regmem.h"
#include "lr20xx_pram.h"
#include <zephyr/drivers/lora/zc_lora_timing.h>

#include "lora_radio.h"
#include "lora_radio_zc.h"

LOG_MODULE_REGISTER(lr20xx_lora, CONFIG_LORA_LOG_LEVEL);

/* Dedicated DIO1 work queue — keeps LoRa interrupt processing off the system
 * work queue.  4 KB (siblings use 2560): lr20xx_hardware_reset() runs from this
 * handler and carries the PRAM load, which they have no equivalent of. */
#define LR20XX_DIO1_WQ_STACK_SIZE 4096

/* Hardware limit on concurrent LoRa side detectors (ConfigureSideDetectors
 * takes n in [0:3]). */
#define LR20XX_MAX_SIDE_DETECTORS 3

/* ── Driver data structures ─────────────────────────────────────────── */

struct lr20xx_config {
	/* Must be first */
	struct lora_radio_config common;
	struct spi_dt_spec bus;
	struct gpio_dt_spec reset;
	struct gpio_dt_spec busy;
	struct gpio_dt_spec dio1;
	uint16_t tcxo_voltage_mv;
	uint32_t tcxo_startup_delay_ms;
	bool rx_boosted;
	/* SIMO DC-DC instead of the LDO (needs the LXA/LXB inductor fitted) */
	bool regulator_dcdc;
	/* lr20xx_system_temp_comp_mode_t; applied only when no TCXO is in use */
	uint8_t xtal_temp_comp;
	/* Chip-side DIO wired to the MCU IRQ line (5..11) */
	uint8_t irq_dio;
	/* RF switch DIO bitmasks (bit 0 = DIO5, bit 1 = DIO6, ...) */
	uint8_t rfswitch_enable;
	uint8_t rfswitch_standby;
	/* RX masks are split per band: a front end that shuts its sub-GHz PA
	 * down during 2.4 GHz RX (Meshnology W12 / GC1109 CSD) needs the two
	 * to differ.  Boards that set only the combined `rfswitch-rx` get the
	 * same mask in both, which is the pre-split behaviour. */
	uint8_t rfswitch_rx_lf;
	uint8_t rfswitch_rx_hf;
	uint8_t rfswitch_tx;
	uint8_t rfswitch_tx_hp;
	k_thread_stack_t *dio1_wq_stack;  /* one per instance: a node can carry two radios */
};

struct lr20xx_data {
	/* Must be first */
	struct lora_radio_data common;
	/* ZephCore operations; must be second (LORA_RADIO_ZC) */
	struct lora_radio_zc zc;

	struct lr20xx_hal_context hal_ctx;

	/* Cached modem config from lora_config() */
	struct lora_modem_config modem_cfg;

	/* Interrupt work queue, also the lora_radio one */
	struct k_work_q dio1_wq;

	bool rx_boost_enabled;
	bool rx_boost_applied;

	/* Deferred hardware init */
	bool hw_initialized;

	/* Chip-side DIO carrying the IRQ line, cached from the devicetree at
	 * hw init.  Reporting only — so the debug dump can name the pin this
	 * board actually wired instead of assuming one. */
	uint8_t irq_dio;

	/* DIO1 stuck-HIGH detection */
	int dio1_stuck_count;
	bool tcxo_disabled;   /* set when the TCXO fallback has already fired */

	/* The last interrupt pass carried nothing the operation handling acts on
	 * (chip errors only, or stray bits): irq_rearm() checks the receiver. */
	bool irq_unhandled;

	/* LoRa side detectors — up to 3 extra spreading factors demodulated
	 * concurrently with the main one, on the same bandwidth.  Stored here
	 * because the chip forgets them on every SetModulationParams, so they
	 * have to be re-issued after each apply_modem_config, and because CAD
	 * has to switch them off (see lr20xx_apply_side_detectors).
	 * side_det_num == 0 means the feature is off. */
	uint8_t side_det_sf[LR20XX_MAX_SIDE_DETECTORS];
	uint8_t side_det_num;
	bool side_det_applied;   /* currently programmed into the chip */

	/* Carrier frequency error, accumulated from received packets.  Only the
	 * mean over many peers says anything about our own reference; theirs
	 * cancel, ours does not.  Diagnostic only — nothing acts on it. */
	int32_t freq_off_last_hz;
	int32_t freq_off_min_hz;
	int32_t freq_off_max_hz;
	int64_t freq_off_sum_hz;
	uint32_t freq_off_count;

	/* SNR of the last received packet in quarter dB, as the chip reports it.
	 * Written before the RX callback. */
	int8_t last_snr_x4;
};

BUILD_ASSERT(LORA_RADIO_ZC_LAYOUT_OK(struct lr20xx_data, common, zc));

/* ── Debug: dump full chip state (log builds only) ──────────────────── */

#if IS_ENABLED(CONFIG_LOG)
/* One line of chip state.  Takes the whole driver instance: the old signature
 * took a command context and a HAL context separately, and every one of the
 * nine call sites passed the same object twice. */
static void dump_chip_state(struct lr20xx_data *data, const char *label)
{
	struct lr20xx_hal_context *hal = &data->hal_ctx;
	void *ctx = hal;
	lr20xx_system_stat1_t s1 = {0};
	lr20xx_system_stat2_t s2 = {0};
	lr20xx_system_irq_mask_t irq = 0;
	lr20xx_system_errors_t err = 0;

	/* Sample the pins before any SPI: NSS asserts BUSY (DS §5), so a later
	 * read reports its own footprint. In Rx, BUSY goes low once ready. */
	int busy = gpio_pin_get_dt(&hal->busy);
	int dio = gpio_pin_get_dt(&hal->dio1);

	lr20xx_system_get_status(ctx, &s1, &s2, &irq);
	lr20xx_system_get_errors(ctx, &err);

	/* Name the DIO the board actually uses.  This was hardcoded "DIO9",
	 * which is right on promicro_lr2021 and wrong on meshtracker_x1 (DIO8,
	 * per irq-dio in its DTS and the Seeed block diagram) — a label that is
	 * correct on one board and silently lying on another is worse than one
	 * that is obviously generic. */
	LOG_INF("[%s] cmd=%d mode=%d err=0x%04x irq=0x%08x BUSY=%d DIO%u=%d",
		label, s1.command_status, s2.chip_mode, err, irq, busy,
		(unsigned)data->irq_dio, dio);
}
#define DUMP_CHIP_STATE(data, label) dump_chip_state(data, label)
#else
#define DUMP_CHIP_STATE(data, label) do { } while (0)
#endif /* IS_ENABLED(CONFIG_LOG) */

/* ── Helpers ────────────────────────────────────────────────────────── */

static lr20xx_radio_lora_bw_t bw_enum_to_lr20xx(enum lora_signal_bandwidth bw)
{
	switch (bw) {
	case BW_31_KHZ:  return LR20XX_RADIO_LORA_BW_31;
	case BW_41_KHZ:  return LR20XX_RADIO_LORA_BW_41;
	case BW_62_KHZ:  return LR20XX_RADIO_LORA_BW_62;
	case BW_125_KHZ: return LR20XX_RADIO_LORA_BW_125;
	case BW_250_KHZ: return LR20XX_RADIO_LORA_BW_250;
	case BW_500_KHZ: return LR20XX_RADIO_LORA_BW_500;
	/* The wide set. Nothing in the sub-GHz plans reaches these, but they are
	 * the ordinary bandwidths for 2.4 GHz LoRa — 203/406/812 are the
	 * SX128x-compatible steps, which is what other 2.4 GHz gear speaks. */
	case BW_200_KHZ:  return LR20XX_RADIO_LORA_BW_203;
	case BW_400_KHZ:  return LR20XX_RADIO_LORA_BW_406;
	case BW_800_KHZ:  return LR20XX_RADIO_LORA_BW_812;
	case BW_1000_KHZ: return LR20XX_RADIO_LORA_BW_1000;
	default:         return LR20XX_RADIO_LORA_BW_125;
	}
}

/* The bandwidths bw_enum_to_lr20xx() knows. It maps everything else to
 * 125 kHz, so lr20xx_lora_config() refuses it first; the chip has nothing
 * below 31.25 kHz. */
static bool lr20xx_bw_supported(enum lora_signal_bandwidth bw)
{
	switch (bw) {
	case BW_31_KHZ: case BW_41_KHZ: case BW_62_KHZ: case BW_125_KHZ:
	case BW_250_KHZ: case BW_500_KHZ: case BW_200_KHZ: case BW_400_KHZ:
	case BW_800_KHZ: case BW_1000_KHZ:
		return true;
	default:
		return false;
	}
}

static lr20xx_radio_lora_cr_t cr_enum_to_lr20xx(enum lora_coding_rate cr)
{
	switch (cr) {
	case CR_4_5: return LR20XX_RADIO_LORA_CR_4_5;
	case CR_4_6: return LR20XX_RADIO_LORA_CR_4_6;
	case CR_4_7: return LR20XX_RADIO_LORA_CR_4_7;
	case CR_4_8: return LR20XX_RADIO_LORA_CR_4_8;
	default:     return LR20XX_RADIO_LORA_CR_4_8;
	}
}

/* SetTcxoMode's start_time is the deadline by which the 32 MHz oscillator must
 * be detected, counted in 32 MHz clock periods (datasheet S6.11.3) — NOT in
 * 32.768 kHz RTC ticks, which is what every other timeout on this chip uses.
 * Getting that wrong turns a 5 ms allowance into 5 us, no TCXO starts that
 * fast, and the chip raises HF_XOSC_START_ERR exactly as documented. */
static inline uint32_t tcxo_start_time_periods(uint32_t delay_ms)
{
	return delay_ms * 32000U;   /* 32000 periods per ms at 32 MHz */
}

static lr20xx_system_tcxo_supply_voltage_t get_tcxo_voltage(uint16_t mv)
{
	if (mv >= 3300) return LR20XX_SYSTEM_TCXO_CTRL_3_3V;
	if (mv >= 3000) return LR20XX_SYSTEM_TCXO_CTRL_3_0V;
	if (mv >= 2700) return LR20XX_SYSTEM_TCXO_CTRL_2_7V;
	if (mv >= 2400) return LR20XX_SYSTEM_TCXO_CTRL_2_4V;
	if (mv >= 2200) return LR20XX_SYSTEM_TCXO_CTRL_2_2V;
	if (mv >= 1800) return LR20XX_SYSTEM_TCXO_CTRL_1_8V;
	/* DS Table 6-65 value 0x01.  No board declares 1700 mV today — this is
	 * future-proofing, not a fix: without it such a board would silently be
	 * supplied 1.6 V. */
	if (mv >= 1700) return LR20XX_SYSTEM_TCXO_CTRL_1_7V;
	return LR20XX_SYSTEM_TCXO_CTRL_1_6V;
}

/* True bandwidth in Hz for the Zephyr BW enum, from the table every radio
 * family shares (zc_lora_timing.h). An unknown enum reads as 125 kHz. */
static uint32_t lr20xx_bw_hz(enum lora_signal_bandwidth bw)
{
	uint32_t hz = zc_lora_bw_hz((uint16_t)bw);

	return hz ? hz : 125000U;
}

/* LDRO rule: symbol time > 16.38 ms, NOT the SF-based rule DS 9.9.1
 * recommends.  Deliberate: LDRO must match between transmitter and receiver,
 * and the rest of the mesh (SX126x, RadioLib) uses symbol time.  One copy so
 * apply_modem_config, apply_side_detectors and airtime cannot disagree. */
static inline bool lr20xx_ldro_enabled(uint8_t sf, uint32_t bw_hz)
{
	return zc_lora_ldro(sf, bw_hz);
}

/* The CAD symbol count actually programmed.  LoRaRadio asks for
 * LORA_CAD_SYMB_4 via mc->cad.symbol_num; the 4 here is the fallback when it is
 * left zero.  Single source so the CAD window, its detPeak (DS Table 6-19 is
 * 2-D over both) and the blocking-wait budget can never disagree. */
static inline uint8_t lr20xx_cad_symb_nb(const struct lora_modem_config *mc)
{
	return mc->cad.symbol_num ? (uint8_t)mc->cad.symbol_num : 4;
}

/* ── IRQ DIO ────────────────────────────────────────────────────────── */

static inline lr20xx_system_dio_t lr20xx_irq_dio(const struct lr20xx_config *cfg)
{
	return (lr20xx_system_dio_t)cfg->irq_dio;
}

/* DIO5 can only be pulled up; every other DIO gets a pull-down. */
static inline lr20xx_system_dio_drive_t
lr20xx_irq_dio_pull(const struct lr20xx_config *cfg)
{
	return cfg->irq_dio == LR20XX_SYSTEM_DIO_5
		       ? LR20XX_SYSTEM_DIO_DRIVE_PULL_UP
		       : LR20XX_SYSTEM_DIO_DRIVE_PULL_DOWN;
}

/* ── Configure RF switch DIOs ───────────────────────────────────────── */

/* DIO5..DIO11 inclusive — the full RF-switch-capable range on this chip.
 * Bit i of every rfswitch-* mask is DIO(5 + i), so the masks stay uint8_t. */
#define LR20XX_RFSWITCH_DIO_COUNT \
	(LR20XX_SYSTEM_DIO_11 - LR20XX_SYSTEM_DIO_5 + 1)

static void lr20xx_configure_rfswitch(void *ctx, const struct lr20xx_config *cfg)
{
	/* RF switch: DIO5..DIO11 = enable bits 0..6; each enabled DIO is driven
	 * high in the modes whose mask has its bit. All seven bits matter (the W12
	 * drives its whole sub-GHz FEM from DIO9-11). */
	for (int i = 0; i < LR20XX_RFSWITCH_DIO_COUNT; i++) {
		if (!(cfg->rfswitch_enable & BIT(i))) {
			continue;
		}

		lr20xx_system_dio_t dio = (lr20xx_system_dio_t)(LR20XX_SYSTEM_DIO_5 + i);

		/* Never repurpose the interrupt line.  A board that sets the IRQ
		 * DIO's bit in rfswitch-enable by mistake would otherwise have its
		 * only IRQ pin switched to RF-switch duty here, and the driver
		 * would then wait forever on TX_DONE/RX_DONE with no way to tell
		 * why.  Skipping it turns a silent hang into a warning. */
		if (dio == lr20xx_irq_dio(cfg)) {
			LOG_WRN("rfswitch: DIO%d is the IRQ line, not configuring "
				"it as an RF switch", (int)dio);
			continue;
		}

		/* Set this DIO function to RF switch control */
		lr20xx_system_set_dio_function(ctx, dio,
					       LR20XX_SYSTEM_DIO_FUNC_RF_SWITCH,
					       LR20XX_SYSTEM_DIO_DRIVE_NONE);

		/* Build the per-DIO mode bitmask:
		 * which operational modes drive this DIO HIGH */
		lr20xx_system_dio_rf_switch_cfg_t sw_cfg = 0;

		if (cfg->rfswitch_standby & BIT(i)) {
			sw_cfg |= LR20XX_SYSTEM_DIO_RF_SWITCH_WHEN_STANDBY;
		}
		if (cfg->rfswitch_rx_lf & BIT(i)) {
			sw_cfg |= LR20XX_SYSTEM_DIO_RF_SWITCH_WHEN_RX_LF;
		}
		if (cfg->rfswitch_rx_hf & BIT(i)) {
			sw_cfg |= LR20XX_SYSTEM_DIO_RF_SWITCH_WHEN_RX_HF;
		}
		if (cfg->rfswitch_tx & BIT(i)) {
			sw_cfg |= LR20XX_SYSTEM_DIO_RF_SWITCH_WHEN_TX_LF;
		}
		if (cfg->rfswitch_tx_hp & BIT(i)) {
			sw_cfg |= LR20XX_SYSTEM_DIO_RF_SWITCH_WHEN_TX_HF;
		}

		lr20xx_system_set_dio_rf_switch_cfg(ctx, dio, sw_cfg);
	}
}

/* ── PA power lookup table (LF / sub-GHz) ─────────────────────────────
 *
 * Semtech's smtc_shield_lr2021_common_pa_lf_pwr_cfg (usp v1.3.0,
 * examples/radio_hal/pa_tables_lr20xx_common.c, Clear BSD), its whole-dBm
 * entries from -10 to +22 dBm.  half_power is in HALF-dBm (the SDK parameter is
 * named power_half_dbm).  The three fields are a matched triple per power level
 * — do not override one from devicetree.  See ARCHITECTURE.md 5.5.1 and
 * LLD 05 §21. */
struct lr20xx_pa_pwr_entry {
	int8_t  half_power;      /* -> SetTxParams, in half-dBm */
	uint8_t pa_duty_cycle;   /* -> SetPaConfig pa_lf_duty_cycle */
	uint8_t pa_lf_slices;    /* -> SetPaConfig pa_lf_slices */
};

#define LR20XX_LF_MIN_PWR (-10)
#define LR20XX_LF_MAX_PWR 22

static const struct lr20xx_pa_pwr_entry pa_lf_table[] = {
	{  -8, 3, 0 }, /* -10 dBm */
	{  -6, 3, 0 }, /*  -9 dBm */
	{   0, 1, 0 }, /*  -8 dBm */
	{   2, 1, 0 }, /*  -7 dBm */
	{   2, 2, 0 }, /*  -6 dBm */
	{   4, 2, 0 }, /*  -5 dBm */
	{   8, 0, 1 }, /*  -4 dBm */
	{   6, 1, 2 }, /*  -3 dBm */
	{   6, 5, 0 }, /*  -2 dBm */
	{  12, 1, 1 }, /*  -1 dBm */
	{  16, 1, 0 }, /*   0 dBm */
	{  18, 1, 0 }, /*   1 dBm */
	{  18, 2, 0 }, /*   2 dBm */
	{  20, 2, 0 }, /*   3 dBm */
	{  22, 2, 0 }, /*   4 dBm */
	{  16, 5, 1 }, /*   5 dBm */
	{  28, 0, 1 }, /*   6 dBm */
	{  28, 0, 2 }, /*   7 dBm */
	{  28, 4, 0 }, /*   8 dBm */
	{  30, 1, 2 }, /*   9 dBm */
	{  32, 1, 2 }, /*  10 dBm */
	{  28, 4, 2 }, /*  11 dBm */
	{  30, 4, 2 }, /*  12 dBm */
	{  32, 4, 2 }, /*  13 dBm */
	{  34, 4, 2 }, /*  14 dBm */
	{  36, 4, 2 }, /*  15 dBm */
	{  34, 7, 3 }, /*  16 dBm */
	{  38, 4, 4 }, /*  17 dBm */
	{  38, 5, 7 }, /*  18 dBm */
	{  40, 5, 7 }, /*  19 dBm */
	{  42, 5, 6 }, /*  20 dBm */
	{  44, 5, 6 }, /*  21 dBm */
	{  44, 7, 7 }, /*  22 dBm */
};

BUILD_ASSERT(ARRAY_SIZE(pa_lf_table) ==
		     (size_t)(LR20XX_LF_MAX_PWR - LR20XX_LF_MIN_PWR + 1),
	     "PA LF table must span [LR20XX_LF_MIN_PWR, LR20XX_LF_MAX_PWR] "
	     "exactly — an off-by-one here silently mis-sets every power level");

/* ── PA power lookup table (HF / 2.4 GHz + S-band) ────────────────────
 *
 * Semtech's smtc_shield_lr2021_common_pa_hf_pwr_cfg from the same file, its
 * whole-dBm entries from -17 to +12 dBm.  DS rev 2.2 Table 7-21 differs from
 * it at some levels; untested on hardware (LLD 05 §21).
 *
 * Field reuse is Semtech's, not ours: on the HF path `pa_duty_cycle` goes to
 * pa_hf_duty_cycle, and `pa_lf_slices` carries the LF PA's "unused" default of
 * 7 (DS §7.4.1). pa_lf_duty_cycle takes its own unused default of 6. */
#define LR20XX_HF_MIN_PWR (-17)
#define LR20XX_HF_MAX_PWR 12

static const struct lr20xx_pa_pwr_entry pa_hf_table[] = {
	{  -39, 28, 7 }, /* -17 dBm */
	{  -38, 18, 7 }, /* -16 dBm */
	{  -35, 19, 7 }, /* -15 dBm */
	{  -31, 24, 7 }, /* -14 dBm */
	{  -29, 19, 7 }, /* -13 dBm */
	{  -26, 24, 7 }, /* -12 dBm */
	{  -24, 17, 7 }, /* -11 dBm */
	{  -21, 23, 7 }, /* -10 dBm */
	{  -19, 18, 7 }, /*  -9 dBm */
	{  -17, 16, 7 }, /*  -8 dBm */
	{  -14, 21, 7 }, /*  -7 dBm */
	{  -12, 18, 7 }, /*  -6 dBm */
	{  -10, 16, 7 }, /*  -5 dBm */
	{   -8, 16, 7 }, /*  -4 dBm */
	{   -5, 24, 7 }, /*  -3 dBm */
	{   -2, 27, 7 }, /*  -2 dBm */
	{    1, 29, 7 }, /*  -1 dBm */
	{    2, 26, 7 }, /*   0 dBm */
	{    4, 25, 7 }, /*   1 dBm */
	{    7, 28, 7 }, /*   2 dBm */
	{    8, 20, 7 }, /*   3 dBm */
	{   11, 28, 7 }, /*   4 dBm */
	{   13, 27, 7 }, /*   5 dBm */
	{   16, 30, 7 }, /*   6 dBm */
	{   17, 28, 7 }, /*   7 dBm */
	{   17, 16, 7 }, /*   8 dBm */
	{   22, 30, 7 }, /*   9 dBm */
	{   24, 30, 7 }, /*  10 dBm */
	{   24, 26, 7 }, /*  11 dBm */
	{   24, 16, 7 }, /*  12 dBm */
};

BUILD_ASSERT(ARRAY_SIZE(pa_hf_table) ==
		     (size_t)(LR20XX_HF_MAX_PWR - LR20XX_HF_MIN_PWR + 1),
	     "PA HF table must span [LR20XX_HF_MIN_PWR, LR20XX_HF_MAX_PWR] "
	     "exactly — an off-by-one here silently mis-sets every power level");

/* DS §7.4.1: "Only values from 16-31 are authorized… If the HF PA is not used,
 * set the parameter to 16 (default)."  Semtech's BSP writes 16 here too. */
#define LR20XX_PA_HF_DUTY_CYCLE_UNUSED 16

/* Unused-LF defaults, for when the HF PA is the one driving.  Same source. */
#define LR20XX_PA_LF_DUTY_CYCLE_UNUSED 6
#define LR20XX_PA_LF_SLICES_UNUSED     7

/* LF or HF path. 1.5 GHz is Semtech's split (ral_lr20xx_bsp.c), in the dead
 * zone between the LF (150-960 MHz) and HF (1.9-2.5 GHz) paths. */
#define LR20XX_HF_BAND_THRESHOLD_HZ 1500000000U

static inline bool lr20xx_freq_is_hf(uint32_t freq_hz)
{
	return freq_hz >= LR20XX_HF_BAND_THRESHOLD_HZ;
}

static inline lr20xx_radio_common_rx_path_t lr20xx_rx_path_for(uint32_t freq_hz)
{
	return lr20xx_freq_is_hf(freq_hz) ? LR20XX_RADIO_COMMON_RX_PATH_HF
					  : LR20XX_RADIO_COMMON_RX_PATH_LF;
}

/* PA configuration for a power level: band first, then clamp to that band
 * (+22 dBm LF, +12 dBm HF), then its table (ral_lr20xx_bsp_get_tx_cfg()). */
static void lr20xx_get_pa_cfg_for_power(int8_t power_dbm, uint32_t freq_hz,
					lr20xx_radio_common_pa_cfg_t *pa,
					int8_t *half_power_out)
{
	if (lr20xx_freq_is_hf(freq_hz)) {
		if (power_dbm < LR20XX_HF_MIN_PWR) {
			power_dbm = LR20XX_HF_MIN_PWR;
		}
		if (power_dbm > LR20XX_HF_MAX_PWR) {
			power_dbm = LR20XX_HF_MAX_PWR;
		}

		const struct lr20xx_pa_pwr_entry *e =
			&pa_hf_table[power_dbm - LR20XX_HF_MIN_PWR];

		pa->pa_sel           = LR20XX_RADIO_COMMON_PA_SEL_HF;
		pa->pa_lf_mode       = LR20XX_RADIO_COMMON_PA_LF_MODE_FSM;
		pa->pa_lf_duty_cycle = LR20XX_PA_LF_DUTY_CYCLE_UNUSED;
		pa->pa_lf_slices     = e->pa_lf_slices;
		pa->pa_hf_duty_cycle = e->pa_duty_cycle;

		*half_power_out = e->half_power;
		return;
	}

	if (power_dbm < LR20XX_LF_MIN_PWR) {
		power_dbm = LR20XX_LF_MIN_PWR;
	}
	if (power_dbm > LR20XX_LF_MAX_PWR) {
		power_dbm = LR20XX_LF_MAX_PWR;
	}

	int idx = power_dbm - LR20XX_LF_MIN_PWR;
	const struct lr20xx_pa_pwr_entry *e = &pa_lf_table[idx];

	pa->pa_sel           = LR20XX_RADIO_COMMON_PA_SEL_LF;
	pa->pa_lf_mode       = LR20XX_RADIO_COMMON_PA_LF_MODE_FSM;
	pa->pa_lf_duty_cycle = e->pa_duty_cycle;
	pa->pa_lf_slices     = e->pa_lf_slices;
	pa->pa_hf_duty_cycle = LR20XX_PA_HF_DUTY_CYCLE_UNUSED;

	*half_power_out = e->half_power;
}

static lr20xx_status_t lr20xx_calibrate_front_end(void *ctx, uint32_t freq_hz);
static void lr20xx_apply_supply_cfg(struct lr20xx_data *data,
				    const struct lr20xx_config *cfg, bool pram_loaded);

/* ── Firmware Patch RAM (PRAM) ──────────────────────────────────────── */

/* Load and activate the firmware Patch RAM (DS §22: most workarounds live
 * there; use is "highly recommended"). Volatile across reset and cold start,
 * kept by retention sleep. Best-effort: a failure is a warning. Returns true
 * when the chip confirmed the patch. */
static bool lr20xx_load_pram(struct lr20xx_data *data)
{
	void *ctx = &data->hal_ctx;
	lr20xx_system_version_t chip = { 0 };
	lr20xx_patch_version_t pram = { 0 };
	lr20xx_status_t rc;

	/* The PRAM is chip-specific (DS §22.3.1): only the LR2021 image (0x01/0x18)
	 * is vendored, since the driver binds only to semtech,lr2021. */
	if (lr20xx_system_get_version(ctx, &chip) != LR20XX_STATUS_OK) {
		LOG_WRN("PRAM: get_version failed — skipping patch load");
		return false;
	}
	if (chip.major != 0x01 || chip.minor != 0x18) {
		LOG_WRN("PRAM: chip reports FW %u.%u, not the LR2021's 1.24 — "
			"no matching patch image vendored, skipping",
			chip.major, chip.minor);
		return false;
	}

	/* Writes the image at 0x801000 (DS §22.3.1) and activates it. */
	rc = lr20xx_pram_load_pram_lr2021(ctx);
	if (rc != LR20XX_STATUS_OK) {
		LOG_ERR("PRAM: load/enable failed (rc=%d) — running unpatched", rc);
		return false;
	}

	/* Magic word at 0x800FF8 and the version against the image (DS §22.3.2) —
	 * the only proof the chip took this patch, worth the reads on a path that
	 * runs once per reset. */
	if (lr20xx_pram_check_pram_lr2021(ctx) != LR20XX_STATUS_OK ||
	    lr20xx_pram_get_version(ctx, &pram) != LR20XX_STATUS_OK ||
	    !pram.is_pram_loaded) {
		LOG_ERR("PRAM: not confirmed after load — running unpatched");
		return false;
	}

	LOG_INF("PRAM loaded: type=0x%02x version=0x%02x",
		pram.pram_type, pram.pram_version);
	return true;
}

/* ── Hardware reset (BUSY stuck recovery) ───────────────────────────── */

static void lr20xx_hardware_reset(struct lr20xx_data *data,
				  const struct lr20xx_config *cfg)
{
	void *ctx = &data->hal_ctx;

	LOG_WRN("LR2021 hardware reset (BUSY stuck recovery)");

	lr20xx_hal_reset(ctx);

	/* The reset wiped the patch — DS §22.3: "The PRAM is lost after a reset
	 * or a cold start", and §22.3.1 requires it be reloaded "after a reset,
	 * as part of the reset sequence". */
	bool pram_loaded = lr20xx_load_pram(data);

	/* The reset dropped the regulator mode and temperature compensation. */
	lr20xx_apply_supply_cfg(data, cfg, pram_loaded);

	/* Not after an XTAL fallback: the reset would otherwise re-arm the TCXO
	 * the board turned out not to have. */
	if (cfg->tcxo_voltage_mv > 0 && !data->tcxo_disabled) {
		/* Timeout in RTC ticks (30.52 µs/tick) */
		lr20xx_system_set_tcxo_mode(ctx,
					    get_tcxo_voltage(cfg->tcxo_voltage_mv),
					    tcxo_start_time_periods(cfg->tcxo_startup_delay_ms));
	}

	/* No cfg_lfclk (tried against LF_XOSC_START_ERR: no effect); the LF clock
	 * stays on the RC default. */

	lr20xx_configure_rfswitch(ctx, cfg);

	lr20xx_system_set_dio_function(ctx, lr20xx_irq_dio(cfg),
				       LR20XX_SYSTEM_DIO_FUNC_IRQ,
				       lr20xx_irq_dio_pull(cfg));

	lr20xx_radio_common_set_rx_tx_fallback_mode(ctx,
						    LR20XX_RADIO_FALLBACK_STDBY_RC);

	lr20xx_radio_common_set_pkt_type(ctx, LR20XX_RADIO_COMMON_PKT_TYPE_LORA);

	lr20xx_system_clear_errors(ctx);
	lr20xx_system_clear_irq_status(ctx, LR20XX_SYSTEM_IRQ_ALL_MASK);

	/* No delay after Calibrate — DS §6.4.1: "Upon completion of the
	 * calibration, the chip automatically enters Standby RC mode", BUSY
	 * deasserts, and the next command's check_device_ready() waits on it. */
	lr20xx_system_calibrate(ctx, 0x6F);

	/* The reset wiped the front-end calibration — DS §6.4.2: "There is no
	 * Front End calibration performed after a POR or cold start".  Every
	 * caller of this function is post-config (the stuck-DIO1 recovery and
	 * the standby failure on a claim), and an RX entry or a transmit
	 * follows, so calibrate for the frequency about to be used. */
	if (data->common.configured) {
		lr20xx_calibrate_front_end(ctx, data->modem_cfg.frequency);
	}

	data->rx_boost_applied = false;

	lr20xx_hal_enable_dio1_irq(&data->hal_ctx);

	LOG_WRN("LR2021 recovered from hardware reset");
}

/* ── Front-end calibration ──────────────────────────────────────────── */

/* CalibFE can fail on RSSI saturation from a nearby interferer; retrying is
 * the cure (RadioLib retries 10x). Otherwise every set_rx is rejected with
 * RXFREQ_NO_FRONT_END_CALIB, which looks like a broken RX path. */
#define LR20XX_MAX_CAL_ATTEMPTS 10

/* Front-end calibration at the operating frequency: point-based (4 MHz
 * steps, bit 15 = HF), both neighbours, nearest first. Never on the Tx/Rx
 * path: the values survive retention sleep (DS §6.4.2). */
static lr20xx_status_t lr20xx_calibrate_front_end(void *ctx, uint32_t freq_hz)
{
	/* DS §6.4.2: "Frequencies are given in 4MHz steps (Ex: 900MHz ->
	 * 0x00E1)".  Passing an exact multiple makes the SDK's ceil a no-op, so
	 * each slot lands on precisely the grid point intended. */
	const uint32_t step = 4000000U;
	uint32_t lo = (freq_hz / step) * step;
	uint32_t hi = ((freq_hz + step - 1U) / step) * step;
	uint32_t first = lo, second = 0;

	if (lo != hi) {
		/* Nearest neighbour first: it goes in slot 1, which is also the
		 * slot the chip's no-argument default would overwrite. */
		if ((freq_hz - lo) <= (hi - freq_hz)) {
			first = lo;
			second = hi;
		} else {
			first = hi;
			second = lo;
		}
	}

	/* Always the full 8-byte CalibFE (unused slots 0, documented no-ops): the
	 * short form lined up with the CMD_PERR seen across this call. */
	const lr20xx_radio_common_rx_path_t cal_path =
		lr20xx_rx_path_for(freq_hz);
	lr20xx_radio_common_front_end_calibration_value_t fe_cal[3] = {
		{ .rx_path = cal_path, .frequency_in_hertz = first },
		{ .rx_path = cal_path, .frequency_in_hertz = second },
		{ .rx_path = cal_path, .frequency_in_hertz = 0 },
	};

	for (int i = 0; i < LR20XX_MAX_CAL_ATTEMPTS; i++) {
		lr20xx_system_errors_t errs = 0;
		lr20xx_system_stat1_t s1 = { 0 };
		bool rejected = false;
		lr20xx_status_t rc;

		lr20xx_system_clear_errors(ctx);

		rc = lr20xx_radio_common_calibrate_front_end_helper(ctx, fe_cal, 3);

		/* rc covers the SPI write only; a CalibFE from Rx/Tx answers CMD_FAIL in the
		 * status (DS §6.4.2). Read it before get_errors() (Stat is the previous
		 * command): 0x2 CMD_OK, 0x3 CMD_DAT, anything else rejected. */
		if (lr20xx_system_get_status(ctx, &s1, NULL, NULL) ==
		    LR20XX_STATUS_OK) {
			rejected = (s1.command_status != 2 &&
				    s1.command_status != 3);
		}

		lr20xx_system_get_errors(ctx, &errs);

		if (rejected) {
			/* Not retried: the chip refused on mode grounds, and
			 * repeating the command from the same mode cannot help. */
			LOG_ERR("FE cal(%u Hz) REJECTED (cmd_status=%d) — CalibFE "
				"needs STDBY_RC/XOSC/FS, not Rx or Tx (DS §6.4.2); "
				"front end left uncalibrated",
				freq_hz, s1.command_status);
			return LR20XX_STATUS_ERROR;
		}

		if (rc == LR20XX_STATUS_OK &&
		    !(errs & LR20XX_SYSTEM_ERRORS_SRC_SATURATION_CALIB_MASK)) {
			/* Report the grid points actually programmed, not just
			 * the operating frequency — the two differ, and a
			 * bring-up log that hides that is how the 4 MHz
			 * quantisation goes unnoticed. */
			LOG_DBG("FE cal(%u Hz -> %u/%u MHz) ok on attempt %d "
				"(errors=0x%04x)", freq_hz,
				first / 1000000U, second / 1000000U,
				i + 1, errs);
			return LR20XX_STATUS_OK;
		}

		if (!(errs & LR20XX_SYSTEM_ERRORS_SRC_SATURATION_CALIB_MASK)) {
			LOG_ERR("FE cal(%u Hz) failed: rc=%d errors=0x%04x "
				"(not saturation — retrying will not help)",
				freq_hz, rc, errs);
			return (rc != LR20XX_STATUS_OK) ? rc : LR20XX_STATUS_ERROR;
		}

		LOG_WRN("FE cal(%u Hz) RSSI saturation (errors=0x%04x), "
			"attempt %d/%d", freq_hz, errs, i + 1,
			LR20XX_MAX_CAL_ATTEMPTS);
		k_msleep(5);
	}

	LOG_ERR("FE cal(%u Hz) gave up after %d attempts — RX will be refused",
		freq_hz, LR20XX_MAX_CAL_ATTEMPTS);
	return LR20XX_STATUS_ERROR;
}

/* ── Apply modem configuration ──────────────────────────────────────── */

/* Bring-up only: read the chip's own command status and name the command that
 * failed. Return codes from the SDK reflect the SPI write, not whether the chip
 * accepted the command, so a rejection is otherwise invisible until it shows up
 * as a CmdError IRQ several commands later. */
#if IS_ENABLED(CONFIG_LOG)
static void lr20xx_check_cmd(void *ctx, const char *what)
{
	lr20xx_system_stat1_t s1 = {0};

	if (lr20xx_system_get_status(ctx, &s1, NULL, NULL) != LR20XX_STATUS_OK) {
		return;
	}
	/* 2 = CMD_OK, 3 = CMD_DAT (successful read) */
	if (s1.command_status != 2 && s1.command_status != 3) {
		LOG_ERR("command REJECTED after %s: cmd=%d", what,
			s1.command_status);
	}
}
#define CHECK_CMD(ctx, what) lr20xx_check_cmd((ctx), (what))
#else
#define CHECK_CMD(ctx, what) do { } while (0)
#endif

/* Regulator and crystal options from devicetree, re-issued after every reset
 * (both are lost with it). Caller holds the chip in STDBY_RC, which SetRegMode
 * requires (DS §6.3.18). Rationale and measurements: LLD 05 §20.
 *  - SIMO DC-DC (`regulator-dcdc`) only with the PRAM confirmed: the patch
 *    carries Semtech's DC-DC workarounds (SDK v2.0.2 removed the host ones).
 *  - Crystal self-heating compensation in Tx (`xtal-temp-comp`, DS §6.12.1)
 *    only without a TCXO, which makes the chip refuse the command. The NTC
 *    input is not used. */
static void lr20xx_apply_supply_cfg(struct lr20xx_data *data,
				    const struct lr20xx_config *cfg, bool pram_loaded)
{
	void *ctx = &data->hal_ctx;
	bool tcxo = cfg->tcxo_voltage_mv > 0 && !data->tcxo_disabled;

	if (cfg->regulator_dcdc) {
		if (pram_loaded) {
			lr20xx_system_set_reg_mode(ctx, LR20XX_SYSTEM_REG_MODE_DCDC);
			CHECK_CMD(ctx, "set_reg_mode(DCDC)");
		} else {
			LOG_WRN("regulator-dcdc ignored: no PRAM, staying on LDO");
		}
	}

	if (!tcxo && cfg->xtal_temp_comp != LR20XX_SYSTEM_TEMP_COMP_MODE_DISABLED) {
		lr20xx_system_set_temp_comp_cfg(ctx,
			(lr20xx_system_temp_comp_mode_t)cfg->xtal_temp_comp, false);
		CHECK_CMD(ctx, "set_temp_comp_cfg");
	}
}

/* Program the side-detector set (or clear it). SetModulationParams drops
 * them, so re-run after every modem reconfigure; caller holds spi_mutex.
 * Off for CAD: CAD needs the main SF higher than every side SF, Rx lower. */
static void lr20xx_apply_side_detectors(struct lr20xx_data *data, bool enable)
{
	void *ctx = &data->hal_ctx;
	lr20xx_radio_lora_side_detector_cfg_t det[LR20XX_MAX_SIDE_DETECTORS];
	uint8_t syncwords[LR20XX_MAX_SIDE_DETECTORS];
	uint8_t n = enable ? data->side_det_num : 0;
	uint32_t bw_hz;

	if (n == 0) {
		if (!data->side_det_applied) {
			return;   /* already off — don't spend an SPI command */
		}
		lr20xx_radio_lora_configure_side_detectors(ctx, NULL, 0);
		data->side_det_applied = false;
		return;
	}

	bw_hz = lr20xx_bw_hz(data->modem_cfg.bandwidth);

	for (uint8_t i = 0; i < n; i++) {
		det[i].sf = (lr20xx_radio_lora_sf_t)data->side_det_sf[i];
		/* Same LDRO rule as the main modem config — evaluated per side
		 * detector, since each runs at its own SF and a longer symbol
		 * crosses the 16.38 ms threshold before the main one does. */
		det[i].ppm = lr20xx_ldro_enabled(data->side_det_sf[i], bw_hz)
				     ? LR20XX_RADIO_LORA_PPM_1_4
				     : LR20XX_RADIO_LORA_NO_PPM;
		det[i].iq = data->modem_cfg.iq_inverted
				? LR20XX_RADIO_LORA_IQ_INVERTED
				: LR20XX_RADIO_LORA_IQ_STANDARD;
		/* One mesh, one sync word: side detectors carry the same
		 * public/private word as the main detector. */
		syncwords[i] = data->modem_cfg.public_network ? 0x34 : 0x12;
	}

	lr20xx_radio_lora_configure_side_detectors(ctx, det, n);
	CHECK_CMD(ctx, "configure_side_detectors");
	lr20xx_radio_lora_set_side_detector_syncwords(ctx, syncwords, n);
	CHECK_CMD(ctx, "set_side_detector_syncwords");
	data->side_det_applied = true;

	LOG_DBG("side detectors: %u active (SF%u/%u/%u)", n,
		data->side_det_sf[0],
		n > 1 ? data->side_det_sf[1] : 0,
		n > 2 ? data->side_det_sf[2] : 0);
}

static void lr20xx_apply_modem_config(struct lr20xx_data *data,
				      const struct lr20xx_config *cfg,
				      bool tx_mode)
{
	void *ctx = &data->hal_ctx;
	struct lora_modem_config *mc = &data->modem_cfg;
	lr20xx_status_t rc;

	/* Standby first: SetPacketType and CalibFE are refused from Rx/Tx (CMD_FAIL,
	 * surfacing commands later), and this runs on the TX path while in RX. */
	lr20xx_system_set_standby_mode(ctx, LR20XX_SYSTEM_STANDBY_MODE_RC);
	CHECK_CMD(ctx, "set_standby");

	rc = lr20xx_radio_common_set_pkt_type(ctx, LR20XX_RADIO_COMMON_PKT_TYPE_LORA);
	LOG_DBG("modem_cfg: set_pkt_type=%d", rc);
	CHECK_CMD(ctx, "set_pkt_type");

	/* No FE calibration here: this runs three times per transmitted packet and
	 * DS 6.4.2 keeps the values on chip.  See ARCHITECTURE.md 5.5.1. */
	rc = lr20xx_radio_common_set_rf_freq(ctx, mc->frequency);
	LOG_DBG("modem_cfg: set_rf_freq(%u)=%d", mc->frequency, rc);
	CHECK_CMD(ctx, "set_rf_freq");

	/* Always configure the RX path after setting frequency
	 * (reference does this on every set_rf_freq call).
	 *
	 * The path follows the frequency: ral_lr20xx_bsp_get_rx_cfg() picks HF
	 * at or above 1.5 GHz and LF below.  Getting this wrong is not subtle —
	 * receiving 2.4 GHz down the sub-GHz path is simply deaf. */
	rc = lr20xx_radio_common_set_rx_path(
		ctx, lr20xx_rx_path_for(mc->frequency),
		data->rx_boost_enabled
			? LR20XX_RADIO_COMMON_RX_PATH_BOOST_MODE_7
			: LR20XX_RADIO_COMMON_RX_PATH_BOOST_MODE_NONE);
	data->rx_boost_applied = data->rx_boost_enabled;
	CHECK_CMD(ctx, "set_rx_path");

	uint32_t bw_hz = lr20xx_bw_hz(mc->bandwidth);

	lr20xx_radio_lora_mod_params_t mod = {
		.sf  = (lr20xx_radio_lora_sf_t)mc->datarate,
		.bw  = bw_enum_to_lr20xx(mc->bandwidth),
		.cr  = cr_enum_to_lr20xx(mc->coding_rate),
		.ppm = lr20xx_ldro_enabled((uint8_t)mc->datarate, bw_hz)
			       ? LR20XX_RADIO_LORA_PPM_1_4
			       : LR20XX_RADIO_LORA_NO_PPM,
	};
	rc = lr20xx_radio_lora_set_modulation_params(ctx, &mod);
	LOG_DBG("modem_cfg: set_mod(SF%d BW%d CR%d PPM%d)=%d",
		mod.sf, mod.bw, mod.cr, mod.ppm, rc);
	CHECK_CMD(ctx, "set_mod_params");
	/* SetModulationParams disables every side detector, chip-side. */
	data->side_det_applied = false;

	/* DCDC workaround removed — LDO mode, RadioLib doesn't do it */

	lr20xx_radio_lora_pkt_params_t pkt = {
		.preamble_len_in_symb = mc->preamble_len,
		.pkt_mode = LR20XX_RADIO_LORA_PKT_EXPLICIT,
		.pld_len_in_bytes = 255,
		.crc = mc->packet_crc_disable ? LR20XX_RADIO_LORA_CRC_DISABLED
					      : LR20XX_RADIO_LORA_CRC_ENABLED,
		.iq = mc->iq_inverted ? LR20XX_RADIO_LORA_IQ_INVERTED
				      : LR20XX_RADIO_LORA_IQ_STANDARD,
	};
	rc = lr20xx_radio_lora_set_packet_params(ctx, &pkt);
	LOG_DBG("modem_cfg: set_pkt(pre=%d len=%d crc=%d iq=%d)=%d",
		pkt.preamble_len_in_symb, pkt.pld_len_in_bytes,
		pkt.crc, pkt.iq, rc);
	CHECK_CMD(ctx, "set_pkt_params");

	rc = lr20xx_radio_lora_set_syncword(ctx,
				       mc->public_network ? 0x34 : 0x12);
	LOG_DBG("modem_cfg: set_syncword(0x%02x)=%d",
		mc->public_network ? 0x34 : 0x12, rc);
	CHECK_CMD(ctx, "set_syncword");

	if (tx_mode) {
		/* PA config + TX params from Semtech's reference tables, picked
		 * per band from the frequency just programmed above.
		 * DS §7.4.3: SetPaConfig must precede SetTxParams. */
		lr20xx_radio_common_pa_cfg_t pa;
		int8_t half_power;

		lr20xx_get_pa_cfg_for_power(mc->tx_power, mc->frequency,
					    &pa, &half_power);
		rc = lr20xx_radio_common_set_pa_cfg(ctx, &pa);
		LOG_DBG("modem_cfg: set_pa_cfg(sel=%d mode=%d duty=%d slices=%d hf_duty=%d)=%d",
			pa.pa_sel, pa.pa_lf_mode, pa.pa_lf_duty_cycle,
			pa.pa_lf_slices, pa.pa_hf_duty_cycle, rc);

		rc = lr20xx_radio_common_set_tx_params(ctx, half_power,
						  LR20XX_RADIO_COMMON_RAMP_48_US);
		LOG_DBG("modem_cfg: set_tx_params(%d half-dBm = %d.%d dBm, ramp=0x05)=%d",
			half_power, half_power / 2,
			(half_power & 1) ? 5 : 0, rc);
	}

	/* DIO1 events: the handled ones plus HEADER_VALID (the only RX-busy answer
	 * with a duty cycle armed; fires once per real packet). PREAMBLE_DETECTED
	 * stays off: it fires on noise, and the safety path would restart RX over
	 * the arriving packet. Same split as the SX126x. */
	rc = lr20xx_system_set_dio_irq_cfg(ctx, lr20xx_irq_dio(cfg),
		LR20XX_SYSTEM_IRQ_RX_DONE |
		LR20XX_SYSTEM_IRQ_SYNC_WORD_HEADER_VALID |
		LR20XX_SYSTEM_IRQ_TX_DONE |
		LR20XX_SYSTEM_IRQ_CAD_DONE |
		LR20XX_SYSTEM_IRQ_CAD_DETECTED |
		LR20XX_SYSTEM_IRQ_TIMEOUT |
		LR20XX_SYSTEM_IRQ_CRC_ERROR |
		LR20XX_SYSTEM_IRQ_LORA_HEADER_ERROR |
		LR20XX_SYSTEM_IRQ_ERROR |
		LR20XX_SYSTEM_IRQ_CMD_ERROR);
	LOG_DBG("modem_cfg: set_dio_irq=%d", rc);
	CHECK_CMD(ctx, "set_dio_irq");

	/* Re-arm side detectors for RX; leave them off for the TX path (their
	 * constraints are RX-directional, and set_mod_params just cleared
	 * them anyway). */
	lr20xx_apply_side_detectors(data, !tx_mode);

	DUMP_CHIP_STATE(data, tx_mode ? "modem-TX" : "modem-RX");
}

/* ── Operation helpers ──────────────────────────────────────────────── */

static inline int lr20xx_status(lr20xx_status_t st)
{
	return st == LR20XX_STATUS_OK ? 0 : -EIO;
}

static inline bool op_is_rx(enum lora_radio_op op)
{
	return op == LORA_RADIO_OP_RX || op == LORA_RADIO_OP_RX_DUTY_CYCLE;
}

/* RTC tick backing SetRx timeouts; the field is 24 bits, so the ceiling is
 * 16777215/32768 = 512 s -- three orders above any packet we send. */
#define LR20XX_RTC_FREQ_HZ                  32768U

static uint32_t lr20xx_lora_airtime(const struct device *dev, uint32_t data_len);
static uint32_t lr20xx_preamble_grace_ms(struct lr20xx_data *data);
static uint32_t lr20xx_max_payload_ms(struct lr20xx_data *data);

/* Packet parameters with the given payload length. In explicit-header RX the
 * length is a filter: longer packets end in a header error. */
static void lr20xx_set_pkt_params(struct lr20xx_data *data, uint8_t pld_len)
{
	lr20xx_radio_lora_pkt_params_t pkt = {
		.preamble_len_in_symb = data->modem_cfg.preamble_len,
		.pkt_mode = LR20XX_RADIO_LORA_PKT_EXPLICIT,
		.pld_len_in_bytes = pld_len,
		.crc = data->modem_cfg.packet_crc_disable
			? LR20XX_RADIO_LORA_CRC_DISABLED
			: LR20XX_RADIO_LORA_CRC_ENABLED,
		.iq = data->modem_cfg.iq_inverted
			? LR20XX_RADIO_LORA_IQ_INVERTED
			: LR20XX_RADIO_LORA_IQ_STANDARD,
	};

	lr20xx_radio_lora_set_packet_params(&data->hal_ctx, &pkt);
}
/* Warm sleep + Calibrate (Semtech's AGC remedy shape). No CalibFE after it:
 * Calibrate here excludes image/front end (DS Table 6-28) and CalibFE
 * survives retention. No post-Calibrate delay: BUSY covers it. Caller
 * holds spi_mutex. */
static void lr20xx_recalibrate_locked(struct lr20xx_data *data)
{
	void *ctx = &data->hal_ctx;
	lr20xx_system_sleep_cfg_t sleep_cfg = {
		.is_clk_32k_enabled       = false,
		/* Retention: keeps the modem config and the PRAM image (DS
		 * §22.3).  A cold sleep here would drop both. */
		.is_ram_retention_enabled = true,
	};

	lr20xx_system_set_sleep_mode(ctx, &sleep_cfg, 0);
	lr20xx_system_set_standby_mode(ctx, LR20XX_SYSTEM_STANDBY_MODE_RC);

	/* 0x6F = every block in Table 6-28.  Legal only outside Rx/Tx, which the
	 * standby above guarantees. */
	lr20xx_system_calibrate(ctx, 0x6F);

	/* Re-assert the Rx path after calibrating AAF and MU, both of which are
	 * receive-chain blocks.  Retention preserves the setting across the sleep
	 * (see the note in lr20xx_apply_rx_duty_cycle), but nothing documents what
	 * Calibrate leaves behind — and both Arduino helpers re-apply boost here
	 * for the same reason.  One command. */
	if (data->rx_boost_enabled) {
		lr20xx_radio_common_set_rx_path(
			ctx, lr20xx_rx_path_for(data->modem_cfg.frequency),
			LR20XX_RADIO_COMMON_RX_PATH_BOOST_MODE_7);
		data->rx_boost_applied = true;
	}

	/* Front end only on the drift path.  Image/FE calibration is valid for a
	 * temperature range rather than forever (DS: "necessary if there is a
	 * frequency change > 10MHz, or a temperature change > 10 C"), so it is
	 * exactly what a temperature swing invalidates.  (This used to be
	 * conditional, skipped by an "AGC reset" caller that no longer exists —
	 * that fault belongs to the SX126x, not to this part.) */
	if (data->common.configured) {
		lr20xx_calibrate_front_end(ctx, data->modem_cfg.frequency);
	}
}

/* ── Duty-cycle ownership ─────────────────────────────────────────────
 *
 * As on the LR11xx (DS §6.3.8 is word for word UM §7.2.6): any NSS edge in
 * the sleep phase ends the loop, and BUSY is high in sleep and in Rx alike.
 * So nothing talks to a duty-cycling chip without standing the cycle down
 * with SetStandby first (never an NSS poke: that caused the X1's CMD_PERR
 * storm), and the re-arm is explicit. The chip answers SetRxDutyCycle with
 * CMD_FAIL while in Rx (measured; DS §6.3.5 says it of SetRx), so every arm
 * starts from standby. LLD 05 §13. */

/* Is a duty-cycled reception under way? Ask before standing the cycle down,
 * which would end it (the LR11xx lost ~1 packet in 40 without this); with a
 * cycle armed the gate cannot see the preamble phase. Non-destructive status
 * read; a preamble past its grace is stale. Lock held. */
static bool lr20xx_dc_rx_in_flight(const struct device *dev)
{
	struct lr20xx_data *data = dev->data;
	lr20xx_system_irq_mask_t irq = 0;

	if (data->common.op != LORA_RADIO_OP_RX_DUTY_CYCLE) {
		return false;
	}
	if (lr20xx_system_get_status(&data->hal_ctx, NULL, NULL, &irq) != LR20XX_STATUS_OK) {
		return false;
	}
	if (irq & LR20XX_SYSTEM_IRQ_SYNC_WORD_HEADER_VALID) {
		return true;
	}
	if (irq & LR20XX_SYSTEM_IRQ_PREAMBLE_DETECTED) {
		uint32_t now = k_uptime_get_32();
		uint32_t seen = (uint32_t)atomic_get(&data->zc.preamble_seen_at_ms);

		if (seen == 0) {
			atomic_set(&data->zc.preamble_seen_at_ms,
				   (atomic_val_t)(now == 0 ? 1U : now));
			return true;
		}
		return (now - seen) < lr20xx_preamble_grace_ms(data);
	}
	return false;
}

/* Redo the frequency-dependent calibrations after temperature drift (warm
 * sleep, Calibrate, RX-boost re-apply, CalibFE). Not an AGC reset. Ends the
 * reception; the caller re-enters it with startReceive(). */
void lr20xx_recalibrate(const struct device *dev)
{
	struct lr20xx_data *data = dev->data;

	if (!data->common.configured) {
		return;
	}

	/* Bounded: a long packet holds this lock for its full airtime, and
	 * K_FOREVER would stall the dispatcher thread for all of it. */
	if (k_mutex_lock(&data->common.lock, K_MSEC(50)) != 0) {
		LOG_DBG("recalibrate: lock busy, deferring");
		return;
	}
	if (lr20xx_dc_rx_in_flight(dev)) {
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

	lr20xx_recalibrate_locked(data);

	lora_radio_op_end(dev, 0);
	k_mutex_unlock(&data->common.lock);
}

/* Is the receiver still live?  Conservative: true (leave it alone) whenever it
 * cannot tell.  Never probes an armed duty cycle — GetStatus asserts NSS and an
 * NSS edge terminates the cycle (DS 6.3.8); a duty cycle also re-arms itself
 * from every terminal event.  Lock held. */
static bool lr20xx_rx_confirmed_live(struct lr20xx_data *data)
{
	lr20xx_system_stat2_t s2 = {0};

	if (data->common.op == LORA_RADIO_OP_RX_DUTY_CYCLE) {
		return true;
	}

	if (lr20xx_system_get_status(&data->hal_ctx, NULL, &s2, NULL) !=
	    LR20XX_STATUS_OK) {
		return false;
	}
	return s2.chip_mode == LR20XX_SYSTEM_CHIP_MODE_RX;
}

/* IRQ bit 16 means "call get_errors" per the datasheet; bit 17 is a rejected
 * host command. Both are useless on their own — the error word names the
 * actual fault. Throttled: these can fire every RX restart. */
static void lr20xx_log_chip_errors(void *ctx, const char *what)
{
	static const struct {
		uint16_t mask;
		const char *name;
	} err_names[] = {
		{ BIT(0),  "HF_XOSC_START" },
		{ BIT(1),  "LF_XOSC_START" },
		{ BIT(2),  "PLL_LOCK" },
		{ BIT(3),  "LF_RC_CALIB" },
		{ BIT(4),  "HF_RC_CALIB" },
		{ BIT(5),  "PLL_CALIB" },
		{ BIT(6),  "AAF_CALIB" },
		{ BIT(7),  "IMG_CALIB" },
		{ BIT(8),  "CHIP_BUSY" },
		{ BIT(9),  "RXFREQ_NO_FRONT_END_CALIB" },
		{ BIT(10), "MEAS_UNIT_ADC_CALIB" },
		{ BIT(11), "PA_OFFSET_CALIB" },
		{ BIT(12), "PPF_CALIB" },
		{ BIT(13), "SRC_CALIB" },
		{ BIT(14), "SRC_SATURATION_CALIB" },
		{ BIT(15), "SRC_TOLERANCE_CALIB" },
	};
	static uint32_t seen;
	lr20xx_system_errors_t errs = 0;

	if (lr20xx_system_get_errors(ctx, &errs) != LR20XX_STATUS_OK) {
		LOG_ERR("chip %s error; get_errors() failed too", what);
		return;
	}

	/* First few in full, then one in 64 — the console cannot keep up */
	if (seen++ >= 4 && (seen & 0x3F) != 0) {
		return;
	}

	LOG_ERR("chip %s error: errors=0x%04x", what, errs);
	for (int i = 0; i < (int)ARRAY_SIZE(err_names); i++) {
		if (errs & err_names[i].mask) {
			LOG_ERR("    %s", err_names[i].name);
		}
	}
}

/* Fold one packet's frequency error into the stats. Values past +/-200 kHz
 * are not a real carrier error: dropped. */
#define LR20XX_FREQ_OFFSET_SANE_HZ 200000

static void lr20xx_track_freq_offset(struct lr20xx_data *data, int32_t off_hz)
{
	if (off_hz > LR20XX_FREQ_OFFSET_SANE_HZ ||
	    off_hz < -LR20XX_FREQ_OFFSET_SANE_HZ) {
		static bool warned;

		if (!warned) {
			warned = true;
			LOG_WRN("freq offset %d Hz is out of range; ignoring "
				"further outliers", off_hz);
		}
		return;
	}

	data->freq_off_last_hz = off_hz;

	if (data->freq_off_count == 0) {
		data->freq_off_min_hz = off_hz;
		data->freq_off_max_hz = off_hz;
	} else if (off_hz < data->freq_off_min_hz) {
		data->freq_off_min_hz = off_hz;
	} else if (off_hz > data->freq_off_max_hz) {
		data->freq_off_max_hz = off_hz;
	}

	/* Freeze the count rather than wrap it to zero (a divisor below). */
	if (data->freq_off_count == UINT32_MAX) {
		return;
	}
	data->freq_off_sum_hz += off_hz;
	data->freq_off_count++;

	LOG_DBG("freq offset: %d Hz", off_hz);

	/* Periodic INFO summary every 16 packets: the mean over many peers is the
	 * number that says anything about this node's own reference. */
	if ((data->freq_off_count & 0x0F) == 0) {
		LOG_INF("freq offset: mean %d Hz (min %d, max %d, %u pkts)",
			(int)(data->freq_off_sum_hz /
			      (int64_t)data->freq_off_count),
			data->freq_off_min_hz, data->freq_off_max_hz,
			data->freq_off_count);
	}
}

/* Chip errors, supply faults and the stuck-DIO1 counter: bookkeeping that
 * changes no radio state. */
static void lr20xx_irq_status_notes(struct lr20xx_data *data, uint32_t irq)
{
	void *ctx = &data->hal_ctx;

	if (irq & (LR20XX_SYSTEM_IRQ_ERROR | LR20XX_SYSTEM_IRQ_CMD_ERROR)) {
		lr20xx_log_chip_errors(ctx, (irq & LR20XX_SYSTEM_IRQ_CMD_ERROR)
					    ? "cmd rejected" : "hardware");
		/* Latched until cleared, or every later poll re-reports it */
		lr20xx_system_clear_errors(ctx);
	}

	/* Supply faults, observed passively: these bits latch in the status word
	 * regardless of DIO1 routing, so noticing them here costs nothing and
	 * changes no behaviour.  Deliberately NOT added to the DIO1 mask — no
	 * branch handles them, so they would fall into the safety restart. */
	if (irq & (LR20XX_SYSTEM_IRQ_LOW_BATTERY |
		   LR20XX_SYSTEM_IRQ_PA_OVP_OCP)) {
		uint16_t vbat_mv = 0;

		lr20xx_system_get_vbat(ctx, LR20XX_SYSTEM_VALUE_FORMAT_UNIT,
				       LR20XX_SYSTEM_MEAS_RES_12_BITS, &vbat_mv);
		LOG_ERR("SUPPLY FAULT: %s%s (chip VBAT now %u mV)",
			(irq & LR20XX_SYSTEM_IRQ_LOW_BATTERY) ? "LOW_BATTERY " : "",
			(irq & LR20XX_SYSTEM_IRQ_PA_OVP_OCP) ? "PA_OVP/OCP" : "",
			vbat_mv);
	}

	/* Error-only IRQs are not progress. Resetting the counter on them let
	 * an error that re-fires on every RX restart spin forever, never
	 * reaching the stuck-DIO1 escape hatch below. */
	if (irq & ~(LR20XX_SYSTEM_IRQ_ERROR | LR20XX_SYSTEM_IRQ_CMD_ERROR)) {
		data->dio1_stuck_count = 0;
	}
}

/* The chip checks the payload CRC only when the received explicit header says
 * one is present; the packet status reports that flag.  With CRC configured
 * on, a header without it is a misread header or noise, and its payload is
 * unchecked. */
static bool lr20xx_rx_header_lacks_crc(struct lr20xx_data *data)
{
	lr20xx_radio_lora_packet_status_t st;

	if (data->modem_cfg.packet_crc_disable ||
	    lr20xx_radio_lora_get_packet_status(&data->hal_ctx, &st) !=
		    LR20XX_STATUS_OK) {
		return false;
	}
	return st.crc == LR20XX_RADIO_LORA_CRC_DISABLED;
}

/* ── Operations (lora_radio_ops) ────────────────────────────────────── */

/* HAL DIO1 callback: the shared interrupt work */
static void lr20xx_dio1_callback(void *user_data)
{
	lora_radio_irq((const struct device *)user_data);
}

/* Standby wakes the chip from any state and is the sanctioned end of a duty
 * cycle (DS §6.3.8). A chip that will not take it gets a hardware reset. */
static int lr20xx_wake(const struct device *dev)
{
	struct lr20xx_data *data = dev->data;

	if (lr20xx_system_set_standby_mode(&data->hal_ctx, LR20XX_SYSTEM_STANDBY_MODE_RC) !=
	    LR20XX_STATUS_OK) {
		LOG_ERR("standby failed — triggering HW reset");
		lr20xx_hardware_reset(data, dev->config);
	}
	return 0;
}

/* At rest the chip stays in STDBY_RC, where every operation leaves it */
static int lr20xx_sleep(const struct device *dev)
{
	ARG_UNUSED(dev);
	return 0;
}

/* Standby ends any operation. Out of a duty cycle, also clear the CMD_PERR the
 * HAL's clockless wake frame provokes: left set it holds DIO1 high. */
static int lr20xx_stop(const struct device *dev, enum lora_radio_op op)
{
	struct lr20xx_data *data = dev->data;
	int ret = lr20xx_status(lr20xx_system_set_standby_mode(&data->hal_ctx,
							       LR20XX_SYSTEM_STANDBY_MODE_RC));

	if (op == LORA_RADIO_OP_RX_DUTY_CYCLE) {
		lr20xx_system_clear_errors(&data->hal_ctx);
		lr20xx_system_clear_irq_status(&data->hal_ctx, LR20XX_SYSTEM_IRQ_CMD_ERROR);
	}
	return ret;
}

/* Read and clear the interrupts in one command. Chip errors and supply faults
 * are logged here; neither ends an operation. A failed read reports nothing:
 * the DIO1 line stays high and irq_rearm() reads again. */
static int lr20xx_irq_get(const struct device *dev, uint32_t *irq_out)
{
	struct lr20xx_data *data = dev->data;
	lr20xx_system_irq_mask_t irq = 0;
	lr20xx_status_t rc = lr20xx_system_get_and_clear_irq_status(&data->hal_ctx, &irq);

	if (rc != LR20XX_STATUS_OK) {
		LOG_ERR("Failed to read IRQ status (rc=%d)", rc);
		*irq_out = 0;
		return 0;
	}

	lr20xx_irq_status_notes(data, irq);

	if ((irq & LR20XX_SYSTEM_IRQ_TIMEOUT) && data->common.op == LORA_RADIO_OP_TX) {
		/* DS §6.3.6: TX_DONE will never come */
		LOG_ERR("TX timeout — chip stopped the transmission, packet lost");
	}

	data->irq_unhandled = irq != 0 &&
		!(irq & (LR20XX_SYSTEM_IRQ_RX_DONE | LR20XX_SYSTEM_IRQ_CRC_ERROR |
			 LR20XX_SYSTEM_IRQ_LORA_HEADER_ERROR | LR20XX_SYSTEM_IRQ_TIMEOUT |
			 LR20XX_SYSTEM_IRQ_SYNC_WORD_HEADER_VALID | LR20XX_SYSTEM_IRQ_TX_DONE |
			 LR20XX_SYSTEM_IRQ_CAD_DONE));

	lora_radio_zc_irq_note(dev, irq);
	*irq_out = irq;
	return 0;
}

static int lr20xx_rx_prepare(const struct device *dev);

/* Hardware reset, then back to the operation in flight: a reception is
 * re-entered, anything else ends. Lock held. */
static void lr20xx_recover(const struct device *dev)
{
	struct lr20xx_data *data = dev->data;

	lr20xx_hardware_reset(data, dev->config);

	if (op_is_rx(data->common.op)) {
		if (lr20xx_rx_prepare(dev) < 0) {
			lora_radio_op_abort(dev, -EIO);
			return;
		}
		lora_radio_rx_restart(dev);
	} else if (data->common.op != LORA_RADIO_OP_NONE) {
		lora_radio_op_abort(dev, -EIO);
	}
}

/* After a pass. One with nothing to act on (errors only, or stray bits)
 * leaves a continuous reception alone unless the chip demonstrably left Rx:
 * re-issuing a refused command is what turned one refusal into a hardware
 * reset. Then the edge-triggered DIO1: still high means a new IRQ arrived
 * meanwhile, so run the work again; five passes in a row that leave it high
 * mean a stuck chip: hardware reset. Lock held. */
static void lr20xx_irq_rearm(const struct device *dev)
{
	struct lr20xx_data *data = dev->data;

	if (data->irq_unhandled && data->common.op == LORA_RADIO_OP_RX &&
	    !lr20xx_rx_confirmed_live(data)) {
		LOG_WRN("DIO1: IRQ left the chip out of RX — restarting");
		lora_radio_rx_restart(dev);
	}
	data->irq_unhandled = false;

	if (!gpio_pin_get_dt(&data->hal_ctx.dio1)) {
		data->dio1_stuck_count = 0;
		return;
	}

	if (++data->dio1_stuck_count >= 5) {
		LOG_ERR("DIO1 stuck HIGH for %d cycles — hardware reset",
			data->dio1_stuck_count);
		data->dio1_stuck_count = 0;
		lr20xx_recover(dev);
	} else {
		lora_radio_irq(dev);
	}
}

/* Never shorten the Tx safeguard below what shipped before it was scaled. */
#define LR20XX_TX_TIMEOUT_FLOOR_MS          5000U

/* From standby into the TX config: modem with the PA, this packet's length,
 * and the payload in an empty TX FIFO. The FIFO appends and Tx reads from its
 * head: bytes a busy CAD, an abort or a Tx timeout left unsent would go out in
 * place of this packet (LLD 05 §19). */
static void lr20xx_tx_stage(struct lr20xx_data *data, const struct lr20xx_config *cfg,
			    const uint8_t *buf, uint32_t data_len)
{
	void *ctx = &data->hal_ctx;

	lr20xx_system_clear_errors(ctx);
	lr20xx_system_clear_irq_status(ctx, LR20XX_SYSTEM_IRQ_ALL_MASK);
	lr20xx_apply_modem_config(data, cfg, true);
	lr20xx_set_pkt_params(data, (uint8_t)data_len);
	lr20xx_radio_fifo_clear_tx(ctx);
	lr20xx_radio_fifo_write_tx(ctx, buf, (uint16_t)data_len);
}

static int lr20xx_tx_start(const struct device *dev, const uint8_t *buf, uint32_t data_len)
{
	struct lr20xx_data *data = dev->data;
	void *ctx = &data->hal_ctx;
	int ret;

	lr20xx_hal_disable_dio1_irq(&data->hal_ctx);
	lr20xx_tx_stage(data, dev->config, buf, data_len);

	/* Clear ALL errors + IRQs right before set_tx */
	lr20xx_system_clear_errors(ctx);
	lr20xx_system_clear_irq_status(ctx, LR20XX_SYSTEM_IRQ_ALL_MASK);

	lr20xx_hal_enable_dio1_irq(&data->hal_ctx);

	/* Chip TX safeguard (DS §6.3.6: it stops the transmission): airtime +25%
	 * +500 ms, floored at the old 5 s, saturated at 24 bits of RTC steps; the
	 * SDK's ms helper overflows above 131 s. */
	{
		uint32_t tx_air_ms = lr20xx_lora_airtime(dev, data_len);
		uint32_t tx_tmo_ms = tx_air_ms + (tx_air_ms / 4U) + 500U;
		uint32_t tx_tmo_steps;

		if (tx_tmo_ms < LR20XX_TX_TIMEOUT_FLOOR_MS) {
			tx_tmo_ms = LR20XX_TX_TIMEOUT_FLOOR_MS;
		}
		tx_tmo_steps = zc_lora_ms_to_steps24(tx_tmo_ms, LR20XX_RTC_FREQ_HZ);

		LOG_DBG("SET_TX: airtime=%u ms, timeout=%u ms (%u steps)",
			tx_air_ms, tx_tmo_ms, tx_tmo_steps);
		ret = lr20xx_status(lr20xx_radio_common_set_tx_with_timeout_in_rtc_step(
			ctx, tx_tmo_steps));
	}

	/* Command status here is SET_TX's own (2=accepted, 1=rejected,
	 * 0=not executed) and the mode should have left standby. */
	DUMP_CHIP_STATE(data, "post-SET_TX");

	return ret;
}

/* Set the radio up for the receptions that follow: an empty RX FIFO (as the
 * Semtech reference does) and the RX modem config, which carries the RX path
 * with its boost and the side detectors. */
static int lr20xx_rx_prepare(const struct device *dev)
{
	struct lr20xx_data *data = dev->data;

	lr20xx_system_clear_irq_status(&data->hal_ctx, LR20XX_SYSTEM_IRQ_ALL_MASK);
	lr20xx_radio_fifo_clear_rx(&data->hal_ctx);
	lr20xx_apply_modem_config(data, dev->config, false);
	return 0;
}

/* Before every RX entry: the side detectors a CAD switched off (their SF
 * constraint is the inverse of the Rx one), and the payload length a transmit
 * or a CAD_LBT staged. Left alone, a node silently stops hearing every packet
 * bigger than its own last transmission; RadioLib restores it on each RX
 * entry for the same reason. */
static void lr20xx_rx_rearm_prep(const struct device *dev)
{
	struct lr20xx_data *data = dev->data;

	lr20xx_system_clear_irq_status(&data->hal_ctx, LR20XX_SYSTEM_IRQ_ALL_MASK);
	lora_radio_zc_rx_reset(dev);
	lr20xx_apply_side_detectors(data, true);
	lr20xx_set_pkt_params(data, 255);
	CHECK_CMD(&data->hal_ctx, "rx set_pkt_params");
}

/* Listen for timeout_ms, continuous when 0. Continuous RX never leaves Rx
 * after a packet, so a chip still in Rx is left there: a SetRx would only earn
 * a CMD_FAIL, and a mode change costs ~0.7 ms per packet. Otherwise SetRx,
 * checked (no duty cycle makes the poll a hazard); a chip that did not enter
 * RX gets one full re-entry. */
static int lr20xx_rx_start(const struct device *dev, uint32_t timeout_ms)
{
	struct lr20xx_data *data = dev->data;
	void *ctx = &data->hal_ctx;
	uint32_t steps = timeout_ms == 0 ? 0xFFFFFFU
					 : zc_lora_ms_to_steps24(timeout_ms, LR20XX_RTC_FREQ_HZ);
	lr20xx_system_stat2_t s2 = { 0 };
	int ret;

	lr20xx_rx_rearm_prep(dev);

	if (timeout_ms == 0 &&
	    lr20xx_system_get_status(ctx, NULL, &s2, NULL) == LR20XX_STATUS_OK &&
	    s2.chip_mode == LR20XX_SYSTEM_CHIP_MODE_RX) {
		return 0;
	}

	ret = lr20xx_status(lr20xx_radio_common_set_rx_with_timeout_in_rtc_step(ctx, steps));
	CHECK_CMD(ctx, "set_rx");
	if (ret < 0) {
		return ret;
	}

	if (lr20xx_system_get_status(ctx, NULL, &s2, NULL) == LR20XX_STATUS_OK &&
	    s2.chip_mode != LR20XX_SYSTEM_CHIP_MODE_RX) {
		LOG_WRN("RX entry: chip is in mode %d, not RX — full re-entry", s2.chip_mode);
		lr20xx_rx_prepare(dev);
		lr20xx_system_clear_irq_status(ctx, LR20XX_SYSTEM_IRQ_ALL_MASK);
		ret = lr20xx_status(lr20xx_radio_common_set_rx_with_timeout_in_rtc_step(ctx, steps));
	}

	DUMP_CHIP_STATE(data, "post-SET_RX");
	return ret;
}

/* SetRxDutyCycle(MODE_RX) on the caller's periods: a preamble detect extends
 * the window natively. RTC steps from the caller's microseconds: the window
 * rounds up and the sleep down, so the deaf time never exceeds the adapter's
 * budget. The second field is cycle_time (rx + sleep), not the sleep (DS
 * Table 6-14; the SDK calls it sleep_period): cycle_time < rx_max_time is a
 * CMD_ERR, which is what the X1 showed the moment a cycle armed. Armed from
 * standby, checked: a header error does not end the loop, and an NSS edge
 * into a live cycle is the race DS §6.3.8 warns about (observed: CMD_ERROR,
 * DIO1 stuck high, ~88 ms deaf per noise header error). Not verified after
 * the command: that GetStatus would end the cycle it checks. No RX-boost
 * re-apply: the LR2021 retains it across the sleep (DS §4.4.1, §6.3.8,
 * §7.3.4); only the SX126x needs a retention list. */
static int lr20xx_rx_duty_cycle_start(const struct device *dev, uint32_t rx_us,
				      uint32_t sleep_us)
{
	struct lr20xx_data *data = dev->data;
	void *ctx = &data->hal_ctx;
	uint32_t rx_steps = (uint32_t)(((uint64_t)rx_us * 32768U + 999999U) / 1000000U);
	uint32_t slp_steps = (uint32_t)(((uint64_t)sleep_us * 32768U) / 1000000U);
	lr20xx_system_stat1_t s1 = { 0 };

	rx_steps = CLAMP(rx_steps, 1U, 0x007FFFFFU);
	slp_steps = CLAMP(slp_steps, 1U, 0x007FFFFFU);

	lr20xx_system_set_standby_mode(ctx, LR20XX_SYSTEM_STANDBY_MODE_RC);

	/* Safe to poll: the standby ended any live cycle */
	if (lr20xx_system_get_status(ctx, &s1, NULL, NULL) == LR20XX_STATUS_OK &&
	    s1.command_status != 2 && s1.command_status != 3) {
		LOG_WRN("standby rejected (cmd=%d) before duty-cycle arm — full re-entry",
			s1.command_status);
		lr20xx_rx_prepare(dev);
	}

	lr20xx_rx_rearm_prep(dev);

	/* The CMD_PERR the HAL's clockless wake frame provokes says nothing about
	 * the command below; left set it holds DIO1 high and poisons the arm. */
	lr20xx_system_clear_errors(ctx);
	lr20xx_system_clear_irq_status(ctx, LR20XX_SYSTEM_IRQ_CMD_ERROR);

	LOG_DBG("RX duty cycle: rx=%u sleep=%u cycle=%u RTC steps",
		rx_steps, slp_steps, rx_steps + slp_steps);
	return lr20xx_status(lr20xx_radio_common_set_rx_duty_cycle_with_timing_in_rtc_step(
		ctx, rx_steps, rx_steps + slp_steps, LR20XX_RADIO_COMMON_RX_DUTY_CYCLE_MODE_RX));
}

/* Read the packet behind an RX done, CRC error or header error interrupt.
 * Delivered only on a clean RX_DONE whose header carries the payload-CRC
 * flag: RX_DONE and CRC_ERROR co-fire on a failed packet, and a good packet
 * coalesced with a header error may be misaligned in the FIFO. Whatever a
 * failed packet left in the RX FIFO is dropped, so the next read starts
 * aligned. */
static int lr20xx_rx_read(const struct device *dev, uint32_t irq, uint8_t *buf, uint8_t size,
			  int16_t *rssi, int8_t *snr)
{
	struct lr20xx_data *data = dev->data;
	void *ctx = &data->hal_ctx;
	lr20xx_radio_lora_packet_status_t pkt_stat;
	uint16_t pkt_len = 0;
	int len;

	if (!(irq & LR20XX_SYSTEM_IRQ_RX_DONE) ||
	    (irq & (LR20XX_SYSTEM_IRQ_CRC_ERROR | LR20XX_SYSTEM_IRQ_LORA_HEADER_ERROR))) {
		LOG_WRN("RX error: CRC=%d HDR=%d RXDONE=%d",
			(irq & LR20XX_SYSTEM_IRQ_CRC_ERROR) ? 1 : 0,
			(irq & LR20XX_SYSTEM_IRQ_LORA_HEADER_ERROR) ? 1 : 0,
			(irq & LR20XX_SYSTEM_IRQ_RX_DONE) ? 1 : 0);
		lr20xx_radio_fifo_clear_rx(ctx);
		return -EIO;
	}

	if (lr20xx_rx_header_lacks_crc(data)) {
		LOG_WRN("RX rejected: header without CRC");
		lr20xx_radio_fifo_clear_rx(ctx);
		return -EIO;
	}

	lr20xx_radio_common_get_rx_packet_length(ctx, &pkt_len);
	if (pkt_len == 0 || pkt_len > 255) {
		LOG_WRN("RX: invalid len %d", pkt_len);
		lr20xx_radio_fifo_clear_rx(ctx);
		return -EIO;
	}

	lr20xx_radio_lora_get_packet_status(ctx, &pkt_stat);
	len = MIN(pkt_len, size);
	lr20xx_radio_fifo_read_rx(ctx, buf, (uint16_t)len);

	/* The packet RSSI, as on the other families. The callback carries whole
	 * dB; the quarter-dB reading is kept for lr20xx_get_last_snr_x4(). */
	*rssi = pkt_stat.rssi_pkt_in_dbm;
	*snr = ((int8_t)pkt_stat.snr_pkt_raw + 2) >> 2;
	data->last_snr_x4 = (int8_t)pkt_stat.snr_pkt_raw;

	/* Carrier frequency error, GetLoraPacketStatus freq_offset (DS rev 2.2
	 * §9.9.9); implausible values are dropped as junk. */
	lr20xx_track_freq_offset(data, pkt_stat.freq_offset_hz);

	return len;
}

/* ── Driver API: config ─────────────────────────────────────────────── */

static int lr20xx_hw_init(struct lr20xx_data *data,
			  const struct lr20xx_config *cfg);

/* Front-end calibration at the operating frequency.  This is the ONE place it
 * belongs on a configured radio: DS §6.4.2 keeps the values on chip across
 * every sleep this driver issues, and Semtech's own ral_lr20xx_init()
 * calibrates at init and never on the Tx/Rx path.  The claim's wake left the
 * chip in STDBY_RC, which CalibFE needs (DS §6.4.2).  A failed calibration is
 * logged and does not fail the config. */
static int lr20xx_apply_config(const struct device *dev, const void *cfg_in)
{
	struct lr20xx_data *data = dev->data;
	const struct lora_modem_config *config = cfg_in;

	memcpy(&data->modem_cfg, config, sizeof(*config));

	lr20xx_calibrate_front_end(&data->hal_ctx, config->frequency);

	DUMP_CHIP_STATE(data, "config-FEcal");
	return 0;
}

static int lr20xx_lora_config(const struct device *dev,
			      const struct lora_modem_config *config)
{
	struct lr20xx_data *data = dev->data;
	int ret;

	if (!lr20xx_bw_supported(config->bandwidth)) {
		LOG_ERR("Unsupported bandwidth: %d kHz", (int)config->bandwidth);
		return -EINVAL;
	}

	if (!data->hw_initialized) {
		k_mutex_lock(&data->common.lock, K_FOREVER);
		ret = lr20xx_hw_init(data, dev->config);
		k_mutex_unlock(&data->common.lock);
		if (ret != 0) {
			LOG_ERR("Hardware init failed: %d", ret);
			return ret;
		}
	}

	ret = lora_radio_configure(dev, lr20xx_apply_config, config);
	if (ret == 0) {
		LOG_DBG("config: %uHz SF%d BW%d CR%d pwr=%d tx=%d",
			config->frequency, config->datarate, config->bandwidth,
			config->coding_rate, config->tx_power, config->tx);
	}
	return ret;
}

/* ── Driver API: airtime ────────────────────────────────────────────── */

static uint32_t lr20xx_lora_airtime(const struct device *dev,
				    uint32_t data_len)
{
	struct lr20xx_data *data = dev->data;
	struct lora_modem_config *mc = &data->modem_cfg;

	uint8_t sf = (uint8_t)mc->datarate;
	float bw = (float)lr20xx_bw_hz(mc->bandwidth);
	uint8_t cr = (uint8_t)mc->coding_rate + 4;

	float ts = (float)(1 << sf) / bw;
	/* Must be the predicate the modem is actually programmed with, not an
	 * SF-based approximation of it — see lr20xx_ldro_enabled(). */
	int de = lr20xx_ldro_enabled(sf, (uint32_t)bw) ? 1 : 0;
	float n_payload = 8.0f + fmaxf(
		ceilf((8.0f * data_len - 4.0f * sf + 28.0f + 16.0f) /
		      (4.0f * (sf - 2.0f * de))) * cr,
		0.0f);
	float t_preamble = (mc->preamble_len + 4.25f) * ts;
	float t_payload = n_payload * ts;

	return (uint32_t)((t_preamble + t_payload) * 1000.0f);
}

/* Blocking-CAD wait budget scaled to the actual CAD duration:
 * nSym * Tsym + startup radio-side, plus IRQ latency margin.  A fixed
 * 200 ms fits 2-symbol CAD everywhere but is exceeded by 4-symbol CAD
 * on slow presets (SF12 @ 62.5 kHz = ~262 ms). */
static uint32_t lr20xx_cad_timeout_ms(struct lr20xx_data *data)
{
	struct lora_modem_config *mc = &data->modem_cfg;
	uint8_t sf = (uint8_t)mc->datarate;
	/* The symbol count lr20xx_cad_arm() programs, so the budget fits the
	 * window actually run. */
	uint8_t symb_nb = lr20xx_cad_symb_nb(mc);
	uint32_t bw_hz = lr20xx_bw_hz(mc->bandwidth);

	if (bw_hz == 0 || sf < 5 || sf > 12) {
		return 200;
	}

	uint32_t tsym_us = ((1UL << sf) * 1000000UL) / bw_hz;
	/* +1 symbol covers radio startup + internal processing tail */
	uint32_t ms = ((symb_nb + 1U) * tsym_us) / 1000U + 100U;

	return MAX(ms, 200U);
}

/* ── LR20xx extension API ───────────────────────────────────────────── */

/* Settle after Rx entry before the first GetRssiInst: 16 RSSI averaging
 * windows (DS Table 13-82), the same model as the C++ sampler, floored at
 * the old 1 ms. */
static uint32_t lr20xx_rssi_settle_us(struct lr20xx_data *data)
{
	uint32_t bw_khz = lr20xx_bw_hz(data->modem_cfg.bandwidth) / 1000U;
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
static void lr20xx_rssi_settle(struct lr20xx_data *data)
{
	uint32_t settle_us = lr20xx_rssi_settle_us(data);

	k_sleep(K_MSEC(1));
	if (settle_us > 1000U) {
		k_busy_wait(settle_us - 1000U);
	}
}

static bool lr20xx_rssi_begin(const struct device *dev)
{
	struct lr20xx_data *data = dev->data;

	if (data->common.op == LORA_RADIO_OP_RX) {
		return true;
	}
	if (data->common.op != LORA_RADIO_OP_RX_DUTY_CYCLE) {
		return false;
	}

	/* The stand-down leaves the chip in standby: enter continuous Rx for the
	 * reading (after the front-end settle); lr20xx_rssi_end() re-arms the
	 * cycle, from standby again. */
	lr20xx_system_set_standby_mode(&data->hal_ctx, LR20XX_SYSTEM_STANDBY_MODE_RC);
	lr20xx_radio_common_set_rx_with_timeout_in_rtc_step(&data->hal_ctx, 0xFFFFFF);
	return true;
}

static void lr20xx_rssi_end(const struct device *dev)
{
	struct lr20xx_data *data = dev->data;

	if (data->common.op == LORA_RADIO_OP_RX_DUTY_CYCLE) {
		lora_radio_rx_restart(dev);
	}
}

int16_t lr20xx_get_rssi_inst(const struct device *dev)
{
	struct lr20xx_data *data = dev->data;
	int16_t rssi = 0;
	uint8_t half_dbm = 0;
	int16_t out = -128;

	/* Non-blocking: a contended bus means the sampler retries next tick.
	 * -128 is the sentinel LoRaRadio::triggerNoiseFloorCalibrate wants. */
	if (k_mutex_lock(&data->common.lock, K_NO_WAIT) != 0) {
		return -128;
	}
	if (lr20xx_dc_rx_in_flight(dev) || !lr20xx_rssi_begin(dev)) {
		k_mutex_unlock(&data->common.lock);
		return -128;
	}
	if (data->common.op == LORA_RADIO_OP_RX_DUTY_CYCLE) {
		lr20xx_rssi_settle(data);
	}

	if (lr20xx_radio_common_get_rssi_inst(&data->hal_ctx, &rssi,
					      &half_dbm) == LR20XX_STATUS_OK) {
		out = rssi;
	}

	lr20xx_rssi_end(dev);
	k_mutex_unlock(&data->common.lock);

	return out;
}

/* Grace period for the PREAMBLE_DETECTED -> SYNC_WORD_HEADER_VALID gap,
 * SF/BW-aware — same formula as the LR11xx and SX126x drivers:
 * (preamble_len + 8) symbols covers worst-case preamble remainder + sync word
 * + header decode with margin. */
static uint32_t lr20xx_preamble_grace_ms(struct lr20xx_data *data)
{
	return zc_lora_preamble_grace_ms(
		(uint8_t)data->modem_cfg.datarate,
		lr20xx_bw_hz(data->modem_cfg.bandwidth),
		data->modem_cfg.preamble_len);
}

/* Upper bound on the payload phase: max-length packet airtime at the current
 * SF/BW, CR 4/8, LDRO on (the larger symbol count, i.e. the safer bound), +25%
 * +100 ms.  A stuck-state safety net, not a timing mechanism — continuous RX has
 * no symbol timer, so a header whose packet never completes would pin the TX
 * gate until reboot. */
static uint32_t lr20xx_max_payload_ms(struct lr20xx_data *data)
{
	return zc_lora_max_payload_ms(
		(uint8_t)data->modem_cfg.datarate,
		lr20xx_bw_hz(data->modem_cfg.bandwidth));
}

int lr20xx_get_rssi_burst(const struct device *dev, int16_t *out, int n,
			 uint32_t spacing_us)
{
	struct lr20xx_data *data = dev->data;
	bool dc;
	int got = 0;

	/* One stand-down for the whole burst: a per-sample read cost eight cycle
	 * tear-downs, latch wipes and settles per sampling interval. */
	if (k_mutex_lock(&data->common.lock, K_NO_WAIT) != 0) {
		return 0;
	}
	/* A packet already on its way in: same verdict as a preamble landing
	 * inside the window -- the caller abandons the burst and retries. */
	if (lr20xx_dc_rx_in_flight(dev)) {
		k_mutex_unlock(&data->common.lock);
		return -EBUSY;
	}
	dc = data->common.op == LORA_RADIO_OP_RX_DUTY_CYCLE;
	if (!lr20xx_rssi_begin(dev)) {
		k_mutex_unlock(&data->common.lock);
		return 0;
	}
	if (dc) {
		/* Clear the latched reception bits so the check after the loop sees only
		 * what arrived inside the window (the cycle is already down). No CMD_ERROR
		 * in the mask: that is an LR11xx quirk. */
		lr20xx_system_clear_irq_status(&data->hal_ctx,
					       LR20XX_SYSTEM_IRQ_PREAMBLE_DETECTED |
					       LR20XX_SYSTEM_IRQ_SYNC_WORD_HEADER_VALID);
		lr20xx_rssi_settle(data);
	}

	for (int i = 0; i < n; i++) {
		int16_t rssi = 0;
		uint8_t half_dbm = 0;

		if (i) {
			k_busy_wait(spacing_us);
		}
		if (lr20xx_radio_common_get_rssi_inst(&data->hal_ctx, &rssi,
						      &half_dbm) != LR20XX_STATUS_OK) {
			break;
		}
		out[i] = rssi;
		got++;
	}

	/* A reception inside the window contaminates the samples: report -EAGAIN.
	 * Only this bracket can see it; the re-arm clears the latch before the
	 * caller's own isReceiving() re-check runs. */
	if (dc) {
		lr20xx_system_irq_mask_t irq = 0;

		if (lr20xx_system_get_status(&data->hal_ctx, NULL, NULL, &irq) ==
		    LR20XX_STATUS_OK &&
		    (irq & (LR20XX_SYSTEM_IRQ_PREAMBLE_DETECTED |
			    LR20XX_SYSTEM_IRQ_SYNC_WORD_HEADER_VALID))) {
			got = -EAGAIN;
		}
	}

	lr20xx_rssi_end(dev);
	k_mutex_unlock(&data->common.lock);

	return got;
}

/* Payload phase from the DIO1-stamped latch; with a duty cycle armed that is
 * the only answer (no bus access, and BUSY is high in sleep and in Rx). */
bool lr20xx_is_receiving(const struct device *dev)
{
	return lora_radio_zc_is_receiving(dev);
}

uint32_t lr20xx_get_freq_offset(const struct device *dev,
				struct lr20xx_freq_offset_stats *out)
{
	struct lr20xx_data *data = dev->data;
	uint32_t count;

	if (out == NULL) {
		return 0;
	}

	/* Blocking lock: this is a diagnostic reader on the CLI/telemetry path,
	 * not the TX gate, so waiting is cheap and a torn read of a 64-bit sum
	 * against the interrupt work is not. */
	k_mutex_lock(&data->common.lock, K_FOREVER);

	count = data->freq_off_count;
	out->count = count;
	out->last_hz = data->freq_off_last_hz;
	out->min_hz = count ? data->freq_off_min_hz : 0;
	out->max_hz = count ? data->freq_off_max_hz : 0;
	out->mean_hz = count
			       ? (int32_t)(data->freq_off_sum_hz / (int64_t)count)
			       : 0;

	k_mutex_unlock(&data->common.lock);

	return count;
}

void lr20xx_reset_freq_offset(const struct device *dev)
{
	struct lr20xx_data *data = dev->data;

	k_mutex_lock(&data->common.lock, K_FOREVER);
	data->freq_off_last_hz = 0;
	data->freq_off_min_hz = 0;
	data->freq_off_max_hz = 0;
	data->freq_off_sum_hz = 0;
	data->freq_off_count = 0;
	k_mutex_unlock(&data->common.lock);
}

uint32_t lr20xx_get_dc_timeout_restarts(const struct device *dev)
{
	return lora_radio_zc_dc_restarts(dev);
}

void lr20xx_reset_dc_timeout_restarts(const struct device *dev)
{
	lora_radio_zc_reset_dc_restarts(dev);
}

int8_t lr20xx_get_last_snr_x4(const struct device *dev)
{
	struct lr20xx_data *data = dev->data;

	return data->last_snr_x4;
}

uint32_t lr20xx_get_wakeup_time_us(const struct device *dev)
{
	const struct lr20xx_config *cfg = dev->config;

	/* DS Table 3-23: warm start (retention) 1 ms + STDBY_RC->Rx 115 us,
	 * rounded to 1200 for margin, plus the TCXO restart — duty-cycle sleep
	 * powers the VTCXO regulator down.  See ARCHITECTURE.md 5.5.1. */
	uint32_t us = 1200;

	if (cfg->tcxo_voltage_mv > 0) {
		us += cfg->tcxo_startup_delay_ms * 1000U;
	}
	return us;
}

int lr20xx_configure_side_detectors(const struct device *dev,
				    const uint8_t *sfs, uint8_t num)
{
	struct lr20xx_data *data = dev->data;
	uint8_t main_sf = (uint8_t)data->modem_cfg.datarate;
	uint8_t lowest = main_sf, highest = main_sf;
	uint8_t max_allowed = LR20XX_MAX_SIDE_DETECTORS;

	if (num > LR20XX_MAX_SIDE_DETECTORS) {
		return -EINVAL;
	}

	/* DS 9.9.6, checked here so the chip's limits live next to the chip:
	 * main SF below every side SF, all distinct, highest-lowest <= 4,
	 * BW > 500 kHz caps the count at 2, main SF >= 10 caps it at 1.  The last
	 * two are independent rules — the vendor header makes the SF one
	 * conditional on the BW one, which accepts sets the chip rejects. */
	if (data->modem_cfg.bandwidth >= BW_500_KHZ && max_allowed > 2) {
		max_allowed = 2;
	}
	if (main_sf >= 10 && max_allowed > 1) {
		max_allowed = 1;
	}
	if (num > max_allowed) {
		return -EINVAL;
	}

	for (uint8_t i = 0; i < num; i++) {
		if (sfs[i] < 5 || sfs[i] > 12 || sfs[i] <= main_sf) {
			return -EINVAL;
		}
		for (uint8_t j = 0; j < i; j++) {
			if (sfs[j] == sfs[i]) {
				return -EINVAL;
			}
		}
		if (sfs[i] < lowest)  { lowest = sfs[i]; }
		if (sfs[i] > highest) { highest = sfs[i]; }
	}
	if (highest - lowest > 4) {
		return -EINVAL;
	}

	k_mutex_lock(&data->common.lock, K_FOREVER);

	data->side_det_num = num;
	for (uint8_t i = 0; i < num; i++) {
		data->side_det_sf[i] = sfs[i];
	}

	/* Take effect now: the command needs the chip out of Rx, and the RX
	 * modem config re-applies the set.  Not receiving: the next RX entry
	 * picks the stored set up. */
	if (op_is_rx(data->common.op)) {
		lr20xx_stop(dev, data->common.op);
		lr20xx_rx_prepare(dev);
		lora_radio_rx_restart(dev);
	} else {
		data->side_det_applied = false;
	}

	k_mutex_unlock(&data->common.lock);

	LOG_INF("side detectors configured: %u", num);
	return 0;
}

void lr20xx_set_rx_boost(const struct device *dev, bool enable)
{
	struct lr20xx_data *data = dev->data;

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
			lr20xx_system_set_standby_mode(&data->hal_ctx,
						       LR20XX_SYSTEM_STANDBY_MODE_RC);
		}
		/* Keep the band: SetRxPath carries both, so re-sending it with
		 * a hardcoded LF would quietly drop a 2.4 GHz node onto the
		 * sub-GHz path the moment `set rx.boost` was toggled. */
		lr20xx_radio_common_set_rx_path(
			&data->hal_ctx,
			lr20xx_rx_path_for(data->modem_cfg.frequency),
			enable ? LR20XX_RADIO_COMMON_RX_PATH_BOOST_MODE_7
			       : LR20XX_RADIO_COMMON_RX_PATH_BOOST_MODE_NONE);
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

/* ── Driver API: CAD ────────────────────────────────────────────────── */

/* DS Table 6-19: rows = CAD symbols 1..4, columns = SF5..SF12 (we normally
 * use 4). A higher detPeak is a less sensitive CAD; adaptive CAD offsets
 * from this base. */
static const uint8_t lr20xx_cad_peak_table[4][8] = {
	/*        SF5 SF6 SF7 SF8 SF9 SF10 SF11 SF12 */
	/* 1 */ { 60, 60, 60, 64, 64, 66,  70,  74 },
	/* 2 */ { 56, 56, 56, 58, 58, 60,  64,  68 },
	/* 3 */ { 51, 51, 52, 54, 56, 60,  60,  65 },
	/* 4 */ { 51, 51, 51, 54, 56, 60,  60,  64 },
};

/* The detPeak range this driver programs, exported so the controller's
 * window matches. 48 is three below the lowest documented cell (51). */
#define LR20XX_CAD_PEAK_MIN 48
#define LR20XX_CAD_PEAK_MAX 90

uint8_t lr20xx_cad_peak_min(void)
{
	return LR20XX_CAD_PEAK_MIN;
}

uint8_t lr20xx_cad_peak_max(void)
{
	return LR20XX_CAD_PEAK_MAX;
}

static uint8_t lr20xx_cad_detect_peak(uint8_t sf, uint8_t symb_nb)
{
	if (sf < 5 || sf > 12) {
		sf = 9;   /* mid-range fallback, matches the old default of 56 */
	}
	/* Counts above 4 are not tabulated; the 4-symbol row is the most
	 * sensitive, and a longer window is never less sensitive than it. */
	if (symb_nb < 1) {
		symb_nb = 1;
	} else if (symb_nb > 4) {
		symb_nb = 4;
	}
	return lr20xx_cad_peak_table[symb_nb - 1][sf - 5];
}

/* Configure and start a LoRa CAD on a radio out of RX.  exit_tx: CAD_LBT, the
 * chip transmits the staged packet itself on a clear channel, with tx_timeout
 * in 32 MHz periods; otherwise CAD_ONLY, back to STDBY_RC. */
static int lr20xx_cad_arm(const struct device *dev, bool exit_tx, uint32_t tx_timeout)
{
	struct lr20xx_data *data = dev->data;
	void *ctx = &data->hal_ctx;
	struct lora_modem_config *mc = &data->modem_cfg;

	uint8_t sf = (uint8_t)mc->datarate;
	uint8_t symb_nb = lr20xx_cad_symb_nb(mc);
	lr20xx_radio_lora_cad_params_t cad = {
		.cad_symb_nb = symb_nb,
		/* Fast CAD (pnr_delta 8, the vendor's recommendation): shortens the common
		 * no-detection case (DS §6.3.11). A materially lower busy rate in
		 * `get cad` would mean CAD stopped detecting, not a quieter channel. */
		.pnr_delta = 8,
		/* The two CAD commands have different exit-mode encodings — generic
		 * RSSI CAD (DS Table 6-22) is 0x01 for Tx, LoRa CAD (Table 6-18) is
		 * 0x10.  Always the SDK enum, never RadioLib's constants: RadioLib
		 * calls the *other* command.  The probe never uses the chip's CAD_RX
		 * exit (bounded by the 524 ms cad_timeout): CAD_ONLY, then a plain
		 * SetRx (lr20xx_zc_cad_rx_arm()). */
		.cad_exit_mode = exit_tx ? LR20XX_RADIO_LORA_CAD_EXIT_MODE_TX
					 : LR20XX_RADIO_LORA_CAD_EXIT_MODE_STANDBYRC,
		/* DS §6.3.11 (ds.txt:9435): "cad_timeout defines the timeout
		 * duration after CAD for Rx (CAD_RX) or Tx (CAD_LBT), expressed
		 * in periods of 32MHz crystal oscillator."  NOT the "PLL step of
		 * 31.25us" the vendor header's doc comment claims, and not RTC
		 * steps — getting this wrong truncates transmissions. */
		.cad_timeout_in_pll_step = exit_tx ? tx_timeout : 0,
		/* Peak is looked up for the window actually programmed, so the
		 * two can never drift apart (DS Table 6-19 is 2-D). */
		.cad_detect_peak = lr20xx_cad_detect_peak(sf, symb_nb),
	};

	if (mc->cad.detection_peak != 0) {
		cad.cad_detect_peak = mc->cad.detection_peak;
	} else if (data->zc.cad_peak_offset != 0) {
		/* Adaptive-CAD operating offset (base +/- learned delta).
		 * LR20xx detPeak scale matches LR11xx (~48-90). */
		int peak = (int)cad.cad_detect_peak + data->zc.cad_peak_offset;

		if (peak < LR20XX_CAD_PEAK_MIN) {
			peak = LR20XX_CAD_PEAK_MIN;
		} else if (peak > LR20XX_CAD_PEAK_MAX) {
			peak = LR20XX_CAD_PEAK_MAX;
		}
		cad.cad_detect_peak = (uint8_t)peak;
	}
	if (data->zc.cad_probe_peak != 0) {
		/* One-shot calibration probe: absolute peak wins over all. */
		cad.cad_detect_peak = data->zc.cad_probe_peak;
	}

	/* Side detectors must be off for CAD: normal Rx needs the main SF
	 * below every side SF, CAD needs it above — the two cannot hold at
	 * once.  The next RX entry puts them back. */
	lr20xx_apply_side_detectors(data, false);

	lr20xx_radio_lora_configure_cad_params(ctx, &cad);
	CHECK_CMD(ctx, "configure_cad_params");

	lr20xx_system_clear_irq_status(ctx, LR20XX_SYSTEM_IRQ_ALL_MASK);
	lora_radio_zc_rx_reset(dev);

	if (lr20xx_radio_lora_set_cad(ctx) != LR20XX_STATUS_OK) {
		return -EIO;
	}
	CHECK_CMD(ctx, "set_cad");
	return 0;
}

static int lr20xx_cad_start(const struct device *dev)
{
	return lr20xx_cad_arm(dev, false, 0);
}

/* ── Hardware CAD_LBT ─────────────────────────────────────────────────
 *
 * CadExitMode 0x10 (DS Table 6-18): CAD, then on a clear channel straight to
 * Tx, closing the host's CAD_DONE -> SetTx gap; on a busy one the chip falls
 * back to STDBY_RC without transmitting. Payload and packet params staged
 * before SetLoraCAD; DIO1 stays on (CAD_DONE and TX_DONE both arrive on it).
 * cad_timeout is also the Tx timeout: 24 bits of 32 MHz = 524 ms, so longer
 * transmits take the host path. ARCHITECTURE.md 5.5.1. */
#define LR20XX_CAD_LBT_MAX_TX_TIMEOUT_STEPS 0x00FFFFFFU
#define LR20XX_CAD_LBT_STEPS_PER_MS         32000U

static int lr20xx_cad_tx_start(const struct device *dev, const uint8_t *buf, uint32_t data_len)
{
	uint32_t airtime_ms = lr20xx_lora_airtime(dev, data_len);
	uint32_t tx_timeout_ms = airtime_ms + (airtime_ms / 4U) + 50U;

	if ((uint64_t)tx_timeout_ms * LR20XX_CAD_LBT_STEPS_PER_MS >
	    LR20XX_CAD_LBT_MAX_TX_TIMEOUT_STEPS) {
		LOG_DBG("CAD_LBT: airtime %u ms needs %u ms Tx timeout, over the "
			"524 ms cad_timeout ceiling — using host CAD->TX",
			airtime_ms, tx_timeout_ms);
		return -ENOTSUP;
	}

	lr20xx_tx_stage(dev->data, dev->config, buf, data_len);
	return lr20xx_cad_arm(dev, true, tx_timeout_ms * LR20XX_CAD_LBT_STEPS_PER_MS);
}

/* ── Chip ops for the operation layer ───────────────────────────────── */

/* Non-destructive status read: lr20xx_system_get_status() clears nothing */
static int lr20xx_zc_irq_peek(const struct device *dev, uint32_t *irq)
{
	struct lr20xx_data *data = dev->data;
	lr20xx_system_irq_mask_t status = 0;
	int ret = lr20xx_status(lr20xx_system_get_status(&data->hal_ctx, NULL, NULL, &status));

	*irq = status;
	return ret;
}

static int lr20xx_zc_irq_clear(const struct device *dev, uint32_t mask)
{
	struct lr20xx_data *data = dev->data;

	return lr20xx_status(lr20xx_system_clear_irq_status(&data->hal_ctx, mask));
}

static bool lr20xx_zc_lbt(const struct device *dev)
{
	struct lr20xx_data *data = dev->data;

	return data->modem_cfg.cad.mode == LORA_CAD_MODE_LBT;
}

/* CAD_ONLY left the chip in STDBY_RC: arm the follow-on Rx with the call the
 * normal receive path uses, bounded by max-length-packet airtime, so whichever
 * terminal IRQ follows is the probe's ground truth. RTC steps, not the 524 ms
 * cad_timeout field. */
static int lr20xx_zc_cad_rx_arm(const struct device *dev)
{
	struct lr20xx_data *data = dev->data;

	return lr20xx_status(lr20xx_radio_common_set_rx_with_timeout_in_rtc_step(
		&data->hal_ctx,
		zc_lora_ms_to_steps24(lr20xx_max_payload_ms(data), LR20XX_RTC_FREQ_HZ)));
}

static int lr20xx_zc_cad_stop(const struct device *dev)
{
	return lr20xx_stop(dev, LORA_RADIO_OP_CAD);
}

static uint32_t lr20xx_zc_cad_timeout_ms(const struct device *dev)
{
	return lr20xx_cad_timeout_ms(dev->data);
}

static uint32_t lr20xx_zc_preamble_grace_ms(const struct device *dev)
{
	return lr20xx_preamble_grace_ms(dev->data);
}

static uint32_t lr20xx_zc_max_payload_ms(const struct device *dev)
{
	return lr20xx_max_payload_ms(dev->data);
}

static const struct lora_radio_ops lr20xx_radio_ops = {
	.irq_tx_done = LR20XX_SYSTEM_IRQ_TX_DONE,
	/* A CRC or header error ends a reception too, and reaches the callback
	 * as a failed one (rx_errors) */
	.irq_rx_done = LR20XX_SYSTEM_IRQ_RX_DONE | LR20XX_SYSTEM_IRQ_CRC_ERROR |
		       LR20XX_SYSTEM_IRQ_LORA_HEADER_ERROR,
	.irq_timeout = LR20XX_SYSTEM_IRQ_TIMEOUT,
	.sleeps = false,
	.rx_errors = true,
	.wake = lr20xx_wake,
	.sleep = lr20xx_sleep,
	.stop = lr20xx_stop,
	.irq_get = lr20xx_irq_get,
	.irq_rearm = lr20xx_irq_rearm,
	.irq_other = lora_radio_zc_irq_other,
	.tx_start = lr20xx_tx_start,
	.rx_prepare = lr20xx_rx_prepare,
	.rx_start = lr20xx_rx_start,
	.rx_duty_cycle_start = lr20xx_rx_duty_cycle_start,
	.rx_read = lr20xx_rx_read,
	.airtime = lr20xx_lora_airtime,
};

static const struct lora_radio_zc_ops lr20xx_zc_ops = {
	.irq_preamble = LR20XX_SYSTEM_IRQ_PREAMBLE_DETECTED,
	.irq_header_valid = LR20XX_SYSTEM_IRQ_SYNC_WORD_HEADER_VALID,
	.irq_header_err = LR20XX_SYSTEM_IRQ_LORA_HEADER_ERROR,
	.irq_timeout = LR20XX_SYSTEM_IRQ_TIMEOUT,
	.irq_cad_done = LR20XX_SYSTEM_IRQ_CAD_DONE,
	.irq_cad_detected = LR20XX_SYSTEM_IRQ_CAD_DETECTED,
	.irq_terminal = LR20XX_SYSTEM_IRQ_RX_DONE | LR20XX_SYSTEM_IRQ_CRC_ERROR |
			LR20XX_SYSTEM_IRQ_LORA_HEADER_ERROR | LR20XX_SYSTEM_IRQ_TIMEOUT,
	.irq_rx_proof = LR20XX_SYSTEM_IRQ_RX_DONE | LR20XX_SYSTEM_IRQ_CRC_ERROR |
			LR20XX_SYSTEM_IRQ_LORA_HEADER_ERROR,
	.irq_gate = LR20XX_SYSTEM_IRQ_PREAMBLE_DETECTED |
		    LR20XX_SYSTEM_IRQ_SYNC_WORD_HEADER_VALID |
		    LR20XX_SYSTEM_IRQ_LORA_HEADER_ERROR,
	/* DS §6.3.8: any NSS edge in the duty-cycle sleep phase ends the cycle */
	.dc_no_poll = true,
	.busy_when_contended = false,
	.irq_peek = lr20xx_zc_irq_peek,
	.irq_clear = lr20xx_zc_irq_clear,
	.lbt = lr20xx_zc_lbt,
	.cad_start = lr20xx_cad_start,
	.cad_tx_start = lr20xx_cad_tx_start,
	.cad_stop = lr20xx_zc_cad_stop,
	.cad_rx_arm = lr20xx_zc_cad_rx_arm,
	.cad_base_peak = lr20xx_cad_base_peak,
	.cad_peak_min = lr20xx_cad_peak_min,
	.cad_peak_max = lr20xx_cad_peak_max,
	.cad_timeout_ms = lr20xx_zc_cad_timeout_ms,
	.preamble_grace_ms = lr20xx_zc_preamble_grace_ms,
	.max_payload_ms = lr20xx_zc_max_payload_ms,
};

/* ── Extension API: adaptive CAD ────────────────────────────────────── */

void lr20xx_cad_set_peak_offset(const struct device *dev, int8_t offset)
{
	lora_radio_zc_cad_set_peak_offset(dev, offset);
}

uint8_t lr20xx_cad_base_peak(const struct device *dev)
{
	struct lr20xx_data *data = dev->data;

	return lr20xx_cad_detect_peak((uint8_t)data->modem_cfg.datarate,
				      lr20xx_cad_symb_nb(&data->modem_cfg));
}

int lr20xx_cad_probe(const struct device *dev, int8_t peak_offset)
{
	return lora_radio_zc_cad_probe(dev, peak_offset);
}

uint32_t lr20xx_cad_rx_timeout_ms(const struct device *dev)
{
	struct lr20xx_data *data = dev->data;

	/* Same bound the probe's follow-on SetRx programs, so the caller's wait
	 * and the chip's deadline cannot drift apart. */
	return lr20xx_max_payload_ms(data);
}

int lr20xx_cad_rx_outcome(const struct device *dev)
{
	return lora_radio_zc_cad_rx_outcome(dev);
}

/* ── Deferred hardware init ─────────────────────────────────────────── */

static int lr20xx_hw_init(struct lr20xx_data *data,
			  const struct lr20xx_config *cfg)
{
	void *ctx = &data->hal_ctx;

	LOG_INF("LR20xx hardware init starting");

	data->irq_dio = cfg->irq_dio;

	lr20xx_system_version_t ver;
	bool found = false;

	for (int attempt = 0; attempt < 3; attempt++) {
		lr20xx_hal_status_t hal_rc = lr20xx_hal_reset(ctx);
		if (hal_rc != LR20XX_HAL_STATUS_OK) {
			LOG_WRN("LR20xx reset failed (attempt %d)", attempt);
			k_msleep(10);
			continue;
		}

		lr20xx_status_t st = lr20xx_system_get_version(ctx, &ver);
		if (st == LR20XX_STATUS_OK) {
			found = true;
			break;
		}

		LOG_WRN("LR20xx get_version failed (attempt %d)", attempt);
		k_msleep(10);
	}

	if (!found) {
		LOG_ERR("LR20xx not found after 3 attempts");
		return -EIO;
	}

	LOG_INF("LR20xx SDK get_version: major=%u minor=%u", ver.major, ver.minor);

	/* Only base FW 1.24 (0x01/0x18) is documented; anything else is logged,
	 * not refused. */
	if (ver.major != 0x01 || ver.minor != 0x18) {
		LOG_WRN("Unexpected LR2021 FW %u.%u (datasheet documents 1.24)",
			ver.major, ver.minor);
	}

	/* Patch the firmware before anything is configured or calibrated — DS
	 * §22.3.1: load "after a reset, as part of the reset sequence".  The
	 * TCXO→XTAL fallback below re-enters this function, which resets the chip
	 * again and so reaches this point again; that is required, since the
	 * reset drops the patch. */
	bool pram_loaded = lr20xx_load_pram(data);

	DUMP_CHIP_STATE(data, "post-reset");

	/* Regulator mode, then crystal temperature compensation; both are no-ops
	 * on a board that asks for neither. */
	lr20xx_apply_supply_cfg(data, cfg, pram_loaded);

	/* A board declaring a TCXO that has a crystal fails HF_XOSC_START and every
	 * later command is rejected; fall back to XTAL (as MeshCore's CustomLR2021). */
	if (cfg->tcxo_voltage_mv > 0 && !data->tcxo_disabled) {
		uint32_t tcxo_ticks = tcxo_start_time_periods(cfg->tcxo_startup_delay_ms);
		lr20xx_status_t tcxo_rc = lr20xx_system_set_tcxo_mode(ctx,
					    get_tcxo_voltage(cfg->tcxo_voltage_mv),
					    tcxo_ticks);
		LOG_DBG("init: set_tcxo(%dmV, %u ticks)=%d",
			cfg->tcxo_voltage_mv, tcxo_ticks, tcxo_rc);
	} else {
		LOG_DBG("init: TCXO disabled (XTAL mode)");
	}

	/* No cfg_lfclk: the LF clock stays on the RC default. */
	lr20xx_status_t st;

	lr20xx_configure_rfswitch(ctx, cfg);
	LOG_DBG("RF switch: en=0x%02x stby=0x%02x rxlf=0x%02x rxhf=0x%02x "
		"tx=0x%02x txhp=0x%02x",
		cfg->rfswitch_enable, cfg->rfswitch_standby,
		cfg->rfswitch_rx_lf, cfg->rfswitch_rx_hf,
		cfg->rfswitch_tx, cfg->rfswitch_tx_hp);

	st = lr20xx_system_set_dio_function(ctx, lr20xx_irq_dio(cfg),
				       LR20XX_SYSTEM_DIO_FUNC_IRQ,
				       lr20xx_irq_dio_pull(cfg));

	st = lr20xx_radio_common_set_rx_tx_fallback_mode(ctx,
						    LR20XX_RADIO_FALLBACK_STDBY_RC);

	DUMP_CHIP_STATE(data, "pre-cal");

	lr20xx_system_clear_errors(ctx);
	lr20xx_system_clear_irq_status(ctx, LR20XX_SYSTEM_IRQ_ALL_MASK);

	/* Calibrate all analog blocks (0x6F); hal_write already waits on BUSY. */
	st = lr20xx_system_calibrate(ctx, 0x6F);

	DUMP_CHIP_STATE(data, "post-cal");

	/* The 32 MHz reference is what calibration needs, so this is where a
	 * wrong clock source shows up. One retry only — if XTAL fails too, the
	 * fault is not the clock config and looping would just hide it. */
	{
		lr20xx_system_errors_t clk_err = 0;

		lr20xx_system_get_errors(ctx, &clk_err);
		if ((clk_err & LR20XX_SYSTEM_ERRORS_HF_XOSC_START_MASK) &&
		    cfg->tcxo_voltage_mv > 0 && !data->tcxo_disabled) {
			LOG_WRN("HF XOSC did not start with TCXO at %d mV "
				"(errors=0x%04x) — retrying in XTAL mode",
				cfg->tcxo_voltage_mv, clk_err);
			data->tcxo_disabled = true;
			return lr20xx_hw_init(data, cfg);
		}
	}

	/* No FE calibration here: lora_config(), this function's only caller,
	 * calibrates at the operating frequency the moment it returns. */

	/* Verify: set packet type to LoRa and read it back */
	st = lr20xx_radio_common_set_pkt_type(ctx, LR20XX_RADIO_COMMON_PKT_TYPE_LORA);

	lr20xx_radio_common_pkt_type_t pkt_readback = 0xFF;
	lr20xx_radio_common_get_pkt_type(ctx, &pkt_readback);

	DUMP_CHIP_STATE(data, "init-done");

	/* Debug: the chip's own supply voltage after MU calibration. Well below
	 * 3000 mV while powered means a floating or miswired VBAT pin (the
	 * LOW_BATTERY + aborted-TX signature). */
	{
		uint16_t vbat_mv = 0;
		lr20xx_status_t vrc = lr20xx_system_get_vbat(ctx,
			LR20XX_SYSTEM_VALUE_FORMAT_UNIT,
			LR20XX_SYSTEM_MEAS_RES_12_BITS, &vbat_mv);
		LOG_INF("init: chip VBAT reads %u mV (rc=%d)", vbat_mv, vrc);
	}

	lr20xx_system_clear_errors(ctx);
	lr20xx_hal_enable_dio1_irq(&data->hal_ctx);

	data->rx_boost_enabled = cfg->rx_boosted;
	data->rx_boost_applied = false;

	data->hw_initialized = true;
	LOG_INF("LR20xx driver ready");
	return 0;
}

/* ── Driver init (lightweight — runs at POST_KERNEL) ────────────────── */

static int lr20xx_lora_init(const struct device *dev)
{
	struct lr20xx_data *data = dev->data;
	const struct lr20xx_config *cfg = dev->config;
	int ret;

	data->hw_initialized = false;

	lora_radio_init(dev);
	lora_radio_zc_init(dev, &lr20xx_zc_ops);

	k_work_queue_start(&data->dio1_wq, cfg->dio1_wq_stack,
			   LR20XX_DIO1_WQ_STACK_SIZE,
			   K_PRIO_COOP(7),
			   &(const struct k_work_queue_config){ .name = "lr20xx_dio1" });

	if (!spi_is_ready_dt(&cfg->bus)) {
		LOG_ERR("SPI bus not ready");
		return -ENODEV;
	}

	memset(&data->hal_ctx, 0, sizeof(data->hal_ctx));
	data->hal_ctx.spi_dev = cfg->bus.bus;
	data->hal_ctx.spi_cfg = cfg->bus.config;
	/* Manual NSS control — disable SPI peripheral CS */
	data->hal_ctx.spi_cfg.cs.cs_is_gpio = false;
	data->hal_ctx.spi_cfg.cs.gpio.port = NULL;
	data->hal_ctx.nss.port  = cfg->bus.config.cs.gpio.port;
	data->hal_ctx.nss.pin   = cfg->bus.config.cs.gpio.pin;
	data->hal_ctx.nss.dt_flags = cfg->bus.config.cs.gpio.dt_flags;
	data->hal_ctx.reset = cfg->reset;
	data->hal_ctx.busy  = cfg->busy;
	data->hal_ctx.dio1  = cfg->dio1;
	data->hal_ctx.radio_is_sleeping = false;

	ret = lr20xx_hal_init(&data->hal_ctx);
	if (ret != 0) {
		LOG_ERR("HAL init failed: %d", ret);
		return ret;
	}

	lr20xx_hal_set_dio1_callback(&data->hal_ctx, lr20xx_dio1_callback, (void *)dev);

	LOG_INF("LR20xx driver registered (hw init deferred to first config)");
	return 0;
}

/* ── Device instantiation ───────────────────────────────────────────── */

static DEVICE_API(lora, lr20xx_lora_api) = {
	.config          = lr20xx_lora_config,
	.airtime         = lora_radio_airtime,
	.send            = lora_radio_send,
	.send_async      = lora_radio_zc_send_async,
	.recv            = lora_radio_recv,
	.recv_async      = lora_radio_zc_recv_async,
	.cad             = lora_radio_zc_cad,
	.cad_async       = lora_radio_zc_cad_async,
	.recv_duty_cycle_async = lora_radio_zc_recv_duty_cycle_async,
};

#define LR20XX_INIT(n)                                                       \
	K_THREAD_STACK_DEFINE(lr20xx_dio1_wq_stack_##n,                      \
			      LR20XX_DIO1_WQ_STACK_SIZE);                    \
	static struct lr20xx_data lr20xx_data_##n;                           \
	static const struct lr20xx_config lr20xx_config_##n = {              \
		.common = { .ops = &lr20xx_radio_ops,                        \
			    .work_q = &lr20xx_data_##n.dio1_wq },            \
		.bus = SPI_DT_SPEC_INST_GET(n,                               \
			SPI_WORD_SET(8) | SPI_OP_MODE_CONTROLLER |           \
			SPI_TRANSFER_MSB),                                   \
		.reset = GPIO_DT_SPEC_INST_GET(n, reset_gpios),              \
		.busy  = GPIO_DT_SPEC_INST_GET(n, busy_gpios),              \
		.dio1  = GPIO_DT_SPEC_INST_GET(n, irq_gpios),              \
		.tcxo_voltage_mv =                                           \
			DT_INST_PROP_OR(n, tcxo_voltage, 0),             \
		.tcxo_startup_delay_ms =                                     \
			DT_INST_PROP_OR(n, tcxo_power_startup_delay_ms, 5),       \
		.rx_boosted       = DT_INST_PROP(n, rx_boosted),            \
		.regulator_dcdc   = DT_INST_PROP(n, regulator_dcdc),        \
		/* enum index = LR20XX_SYSTEM_TEMP_COMP_MODE_* value */      \
		.xtal_temp_comp   = DT_INST_ENUM_IDX(n, xtal_temp_comp),    \
		.irq_dio          = DT_INST_PROP_OR(n, irq_dio, 9),         \
		.rfswitch_enable  = DT_INST_PROP_OR(n, rfsw_enable, 0), \
		.rfswitch_standby = DT_INST_PROP_OR(n, rfsw_standby, 0),\
		/* rfswitch-rx-lf / -hf are optional and carry no binding      \
		 * default, so an absent one falls back to the combined       \
		 * rfswitch-rx — which keeps every pre-split board (e.g.      \
		 * promicro_lr2021) byte-identical. */                        \
		.rfswitch_rx_lf   = DT_INST_PROP_OR(n, rfsw_rx_lf,      \
				    DT_INST_PROP_OR(n, rfsw_rx, 0)),    \
		.rfswitch_rx_hf   = DT_INST_PROP_OR(n, rfsw_rx_hf,      \
				    DT_INST_PROP_OR(n, rfsw_rx, 0)),    \
		.rfswitch_tx      = DT_INST_PROP_OR(n, rfsw_tx, 0),     \
		.rfswitch_tx_hp   = DT_INST_PROP_OR(n, rfsw_tx_hp, 0),  \
		.dio1_wq_stack    = lr20xx_dio1_wq_stack_##n,                \
	};                                                                   \
	DEVICE_DT_INST_DEFINE(n, lr20xx_lora_init, NULL,                     \
			      &lr20xx_data_##n, &lr20xx_config_##n,          \
			      POST_KERNEL, CONFIG_LORA_INIT_PRIORITY,        \
			      &lr20xx_lora_api);

DT_INST_FOREACH_STATUS_OKAY(LR20XX_INIT)
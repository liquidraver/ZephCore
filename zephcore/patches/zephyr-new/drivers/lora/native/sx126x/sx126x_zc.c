/*
 * SPDX-License-Identifier: Apache-2.0
 * The SX126x on the ZephCore operation layer (sx126x_zc.h).
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/lora.h>
#include <zephyr/sys/byteorder.h>

#include "sx126x.h"
#include "sx126x_zc.h"
#include <zephyr/drivers/lora/sx126x_ext.h>
#include <zephyr/drivers/lora/zc_lora_timing.h>

#include <zephyr/logging/log.h>
LOG_MODULE_DECLARE(sx126x, CONFIG_LORA_LOG_LEVEL);

/* Floor of the parked-RX watchdog period, so fast presets do not poll the bus */
#define SX126X_DC_WATCHDOG_MIN_MS 250

/* -- Chip ops for the operation layer -- */

static int sx126x_zc_irq_peek(const struct device *dev, uint32_t *irq)
{
	uint16_t status = 0;
	int ret = sx126x_get_irq_status(dev, &status);

	*irq = status;
	return ret;
}

static int sx126x_zc_irq_clear(const struct device *dev, uint32_t mask)
{
	return sx126x_clear_irq_status(dev, (uint16_t)mask);
}

static bool sx126x_zc_dc_asleep(const struct device *dev)
{
	return sx126x_hal_is_busy(dev);
}

static bool sx126x_zc_lbt(const struct device *dev)
{
	struct sx126x_data *data = dev->data;

	return data->config.cad.mode == LORA_CAD_MODE_LBT;
}

static int sx126x_zc_cad_stop(const struct device *dev)
{
	return sx126x_set_standby(dev, SX126X_STANDBY_RC);
}

/* CAD_ONLY has left the chip in STDBY_RC: an explicit SetRx re-programs the
 * RTC, which a CAD_RX exit does not after SetRxDutyCycle. The 24-bit field
 * saturates (SF12/BW7.81). */
static int sx126x_zc_cad_rx_arm(const struct device *dev)
{
	struct sx126x_data *data = dev->data;
	uint32_t tmo = zc_lora_ms_to_steps24(sx126x_max_payload_ms(data), 64000U);
	uint8_t rxbuf[3];

	sys_put_be24(tmo, rxbuf);
	return sx126x_hal_write_cmd(dev, SX126X_CMD_SET_RX, rxbuf, 3);
}

static uint32_t sx126x_zc_cad_timeout_ms(const struct device *dev)
{
	return sx126x_cad_timeout_ms(dev->data);
}

static uint32_t sx126x_zc_preamble_grace_ms(const struct device *dev)
{
	return sx126x_preamble_grace_ms(dev->data);
}

static uint32_t sx126x_zc_max_payload_ms(const struct device *dev)
{
	return sx126x_max_payload_ms(dev->data);
}

static const struct lora_radio_zc_ops sx126x_zc_ops = {
	.irq_preamble = SX126X_IRQ_PREAMBLE_DETECTED,
	.irq_header_valid = SX126X_IRQ_HEADER_VALID,
	.irq_header_err = SX126X_IRQ_HEADER_ERR,
	.irq_timeout = SX126X_IRQ_RX_TX_TIMEOUT,
	.irq_cad_done = SX126X_IRQ_CAD_DONE,
	.irq_cad_detected = SX126X_IRQ_CAD_ACTIVITY_DETECTED,
	.irq_terminal = SX126X_IRQ_RX_DONE | SX126X_IRQ_CRC_ERR | SX126X_IRQ_RX_TX_TIMEOUT,
	.irq_rx_proof = SX126X_IRQ_RX_DONE | SX126X_IRQ_CRC_ERR,
	.irq_gate = SX126X_IRQ_PREAMBLE_DETECTED | SX126X_IRQ_SYNC_WORD_VALID |
		    SX126X_IRQ_HEADER_VALID | SX126X_IRQ_HEADER_ERR,
	.dc_no_poll = false,
	.busy_when_contended = true,
	.dc_asleep = sx126x_zc_dc_asleep,
	.irq_peek = sx126x_zc_irq_peek,
	.irq_clear = sx126x_zc_irq_clear,
	.lbt = sx126x_zc_lbt,
	.cad_start = sx126x_cad_start,
	.cad_stop = sx126x_zc_cad_stop,
	.cad_rx_arm = sx126x_zc_cad_rx_arm,
	.cad_base_peak = sx126x_cad_base_peak,
	.cad_peak_min = sx126x_cad_peak_min,
	.cad_peak_max = sx126x_cad_peak_max,
	.cad_timeout_ms = sx126x_zc_cad_timeout_ms,
	.preamble_grace_ms = sx126x_zc_preamble_grace_ms,
	.max_payload_ms = sx126x_zc_max_payload_ms,
};

/* -- Duty-cycle parked-RX watchdog -- */

/* Twice the preamble grace: two sightings one period apart cannot be one
 * packet's preamble-to-header gap at any preset. */
static uint32_t zc_dc_watchdog_ms(struct sx126x_data *data)
{
	return MAX(2U * sx126x_preamble_grace_ms(data), SX126X_DC_WATCHDOG_MIN_MS);
}

static struct k_work_q *zc_work_q(const struct device *dev)
{
	const struct lora_radio_data *common = dev->data;

	return common->irq_workq != NULL ? common->irq_workq : &k_sys_work_q;
}

void sx126x_zc_dc_watchdog_kick(const struct device *dev)
{
	struct sx126x_data *data = dev->data;

	data->dc_watchdog_strikes = 0;
	k_work_reschedule_for_queue(zc_work_q(dev), &data->dc_watchdog_work,
				    K_MSEC(zc_dc_watchdog_ms(data)));
}

/* StopTimerOnPreamble parks the chip in full RX after a false preamble
 * detect (AN1200.36 sec 3): nothing is lost, but the duty cycle stops. On the
 * interrupt work queue; ends itself when the duty cycle does. */
static void zc_dc_watchdog_handler(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct sx126x_data *data = CONTAINER_OF(dwork, struct sx126x_data, dc_watchdog_work);
	const struct device *dev = data->common.dev;
	uint16_t irq_status = 0;
	bool parked = false;

	if (k_mutex_lock(&data->common.lock, K_NO_WAIT) != 0) {
		/* Another operation owns the chip right now: not parked */
		data->dc_watchdog_strikes = 0;
		goto rearm;
	}

	if (data->common.op != LORA_RADIO_OP_RX_DUTY_CYCLE) {
		k_mutex_unlock(&data->common.lock);
		return;
	}

	/* A packet mid-decode, or BUSY in the sleep phase: cycling normally */
	if (!data->zc.rx_packet_active && !sx126x_hal_is_busy(dev) &&
	    sx126x_get_irq_status(dev, &irq_status) == 0) {
		parked = (irq_status & SX126X_IRQ_PREAMBLE_DETECTED) &&
			 !(irq_status & SX126X_IRQ_HEADER_VALID);
	}

	if (!parked) {
		data->dc_watchdog_strikes = 0;
		k_mutex_unlock(&data->common.lock);
		goto rearm;
	}

	if (++data->dc_watchdog_strikes < 2) {
		k_mutex_unlock(&data->common.lock);
		goto rearm;
	}

	lora_radio_zc_count_dc_restart(dev);
	/* Re-arms the cycle, which kicks this watchdog again */
	lora_radio_rx_restart(dev);
	k_mutex_unlock(&data->common.lock);
	return;

rearm:
	k_work_schedule_for_queue(zc_work_q(dev), dwork, K_MSEC(zc_dc_watchdog_ms(data)));
}

void sx126x_zc_init(const struct device *dev)
{
	struct sx126x_data *data = dev->data;

	lora_radio_zc_init(dev, &sx126x_zc_ops);
	data->dc_watchdog_strikes = 0;
	k_work_init_delayable(&data->dc_watchdog_work, zc_dc_watchdog_handler);
}

/* -- Extension API (sx126x_ext.h) answered by the operation layer -- */

bool sx126x_is_receiving(const struct device *dev)
{
	return lora_radio_zc_is_receiving(dev);
}

void sx126x_lbt_rx_evidence(const struct device *dev, uint8_t *pre_flags,
			    uint32_t *foreign_ms, uint32_t *foreign_count)
{
	lora_radio_zc_lbt_rx_evidence(dev, pre_flags, foreign_ms, foreign_count);
}

uint32_t sx126x_get_dc_timeout_restarts(const struct device *dev)
{
	return lora_radio_zc_dc_restarts(dev);
}

void sx126x_reset_dc_timeout_restarts(const struct device *dev)
{
	lora_radio_zc_reset_dc_restarts(dev);
}

void sx126x_cad_set_peak_offset(const struct device *dev, int8_t offset)
{
	lora_radio_zc_cad_set_peak_offset(dev, offset);
}

int sx126x_cad_probe(const struct device *dev, int8_t peak_offset)
{
	return lora_radio_zc_cad_probe(dev, peak_offset);
}

int sx126x_cad_rx_outcome(const struct device *dev)
{
	return lora_radio_zc_cad_rx_outcome(dev);
}

uint32_t sx126x_cad_rx_timeout_ms(const struct device *dev)
{
	/* The figure the probe's Rx is bounded by */
	return sx126x_max_payload_ms(dev->data);
}

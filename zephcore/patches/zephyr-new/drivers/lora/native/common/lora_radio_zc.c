/*
 * SPDX-License-Identifier: Apache-2.0
 * ZephCore operations on a radio driven by lora_radio.c (lora_radio_zc.h).
 * Everything here runs under the radio lock, except the lock-free reads of
 * the RX-busy gate. devdocs/lld/03-radio-contract.md.
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/lora.h>

#include "lora_radio_zc.h"

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(lora_radio_zc, CONFIG_LORA_LOG_LEVEL);

static inline bool op_is_rx(enum lora_radio_op op)
{
	return op == LORA_RADIO_OP_RX || op == LORA_RADIO_OP_RX_DUTY_CYCLE;
}

/* What the radio gets on top of twice the airtime, as in lora_radio.c */
#define ZC_TX_MARGIN_MS 100U
/* How much longer than the radio the host waits. With the margin this stays
 * under the adapter's own wait, twice the airtime plus 1 s, so the adapter is
 * told of the failure and re-enters its reception. */
#define ZC_TX_GRACE_MS  500U

static inline const struct lora_radio_ops *radio_ops(const struct device *dev)
{
	const struct lora_radio_config *config = dev->config;

	return config->ops;
}

/* -- RX-busy gate -- */

static void zc_reset_rx_busy(struct lora_radio_zc *zc)
{
	zc->rx_packet_active = false;
	atomic_set(&zc->preamble_seen_at_ms, 0);
	atomic_set(&zc->header_seen_at_ms, 0);
	atomic_set(&zc->raw_header_seen_at_ms, 0);
}

static inline atomic_val_t zc_now_stamp(void)
{
	uint32_t now = k_uptime_get_32();

	/* 0 means "not tracking" */
	return (atomic_val_t)(now == 0 ? 1U : now);
}

/* While a CAD_RX is armed, a preamble, header or header error means a LoRa
 * transmitter was there, whether or not anything decodes. */
static void zc_cad_rx_note(struct lora_radio_zc *zc, uint32_t irq)
{
	const struct lora_radio_zc_ops *ops = zc->ops;

	if ((irq & (ops->irq_preamble | ops->irq_header_valid | ops->irq_header_err)) &&
	    atomic_get(&zc->cad_rx_state) == LORA_RADIO_ZC_CAD_RX_ARMED) {
		atomic_set(&zc->cad_rx_signal, 1);
	}
}

/* Resolve an armed CAD_RX; true when this call resolved it */
static bool zc_cad_rx_resolve(struct lora_radio_zc *zc, int outcome)
{
	return atomic_cas(&zc->cad_rx_state, LORA_RADIO_ZC_CAD_RX_ARMED, outcome);
}

void lora_radio_zc_rx_reset(const struct device *dev)
{
	zc_reset_rx_busy(LORA_RADIO_ZC(dev));
}

void lora_radio_zc_count_dc_restart(const struct device *dev)
{
	atomic_inc(&LORA_RADIO_ZC(dev)->dc_timeout_restarts);
}

void lora_radio_zc_irq_note(const struct device *dev, uint32_t irq)
{
	struct lora_radio_data *common = dev->data;
	struct lora_radio_zc *zc = LORA_RADIO_ZC(dev);
	const struct lora_radio_zc_ops *ops = zc->ops;

	zc_cad_rx_note(zc, irq);

	/* Proof that a transmitter was there, decoded or not: what a CAD_RX
	 * waits for. */
	if (irq & ops->irq_rx_proof) {
		zc_cad_rx_resolve(zc, LORA_RADIO_ZC_CAD_RX_PACKET);
	}

	if (irq & ops->irq_timeout) {
		bool was_cad_rx = zc_cad_rx_resolve(zc, atomic_get(&zc->cad_rx_signal) ?
						    LORA_RADIO_ZC_CAD_RX_PREAMBLE :
						    LORA_RADIO_ZC_CAD_RX_TMOUT);

		/* A duty-cycle timeout is a false preamble the cycle is re-armed
		 * after; the probe's own timeout is not. */
		if (common->op == LORA_RADIO_OP_RX_DUTY_CYCLE && !was_cad_rx) {
			atomic_inc(&zc->dc_timeout_restarts);
		}
	}

	if (irq & ops->irq_terminal) {
		zc_reset_rx_busy(zc);
	} else if ((irq & ops->irq_header_valid) && op_is_rx(common->op)) {
		/* Payload phase: the latch holds the gate until a terminal
		 * interrupt or its deadline. */
		zc->rx_packet_active = true;
		atomic_set(&zc->preamble_seen_at_ms, 0);
		atomic_set(&zc->header_seen_at_ms, zc_now_stamp());
	}
}

/* May the gate touch the bus now? Lock held or not needed. */
static bool zc_bus_allowed(const struct device *dev)
{
	struct lora_radio_data *common = dev->data;
	const struct lora_radio_zc_ops *ops = LORA_RADIO_ZC(dev)->ops;

	return !(ops->dc_no_poll && common->op == LORA_RADIO_OP_RX_DUTY_CYCLE);
}

/* Drop the sticky reception bits and the gate's state. Lock held. */
static void zc_release_gate(const struct device *dev)
{
	struct lora_radio_zc *zc = LORA_RADIO_ZC(dev);

	if (zc_bus_allowed(dev)) {
		zc->ops->irq_clear(dev, zc->ops->irq_gate);
	}
	zc_reset_rx_busy(zc);
}

bool lora_radio_zc_is_receiving(const struct device *dev)
{
	struct lora_radio_data *common = dev->data;
	struct lora_radio_zc *zc = LORA_RADIO_ZC(dev);
	const struct lora_radio_zc_ops *ops = zc->ops;
	uint32_t irq_status = 0;
	uint32_t now, seen;

	/* Payload phase, bounded by the longest packet's airtime: in continuous
	 * RX no terminal interrupt is guaranteed. */
	if (zc->rx_packet_active) {
		seen = (uint32_t)atomic_get(&zc->header_seen_at_ms);
		now = k_uptime_get_32();

		if (seen == 0 || (now - seen) < ops->max_payload_ms(dev)) {
			return true;
		}
		if (k_mutex_lock(&common->lock, K_NO_WAIT) != 0) {
			return true;
		}
		LOG_WRN("RX latch stuck %u ms after HEADER_VALID, releasing TX gate",
			now - seen);
		zc_release_gate(dev);
		k_mutex_unlock(&common->lock);
		return false;
	}

	/* A duty-cycled reception the chip forbids the bus in: the latch above
	 * is the only answer. */
	if (!zc_bus_allowed(dev)) {
		return false;
	}

	if (k_mutex_lock(&common->lock, K_NO_WAIT) != 0) {
		/* The interrupt work may be reading a packet right now */
		return ops->busy_when_contended && op_is_rx(common->op);
	}

	/* Duty-cycle sleep phase: nothing is being received, and a status read
	 * would wait for the next RX window. */
	if (common->op == LORA_RADIO_OP_RX_DUTY_CYCLE && ops->dc_asleep != NULL &&
	    ops->dc_asleep(dev)) {
		k_mutex_unlock(&common->lock);
		return false;
	}

	if (ops->irq_peek(dev, &irq_status) < 0) {
		irq_status = 0;
	}
	zc_cad_rx_note(zc, irq_status);

	/* A raw HEADER_VALID the interrupt work has not handled, bounded like the
	 * latch: if DIO1 stops arriving nothing else clears it. */
	if (irq_status & ops->irq_header_valid) {
		now = k_uptime_get_32();
		seen = (uint32_t)atomic_get(&zc->raw_header_seen_at_ms);

		if (seen == 0) {
			atomic_set(&zc->raw_header_seen_at_ms, zc_now_stamp());
			k_mutex_unlock(&common->lock);
			return true;
		}
		if ((now - seen) < ops->max_payload_ms(dev)) {
			k_mutex_unlock(&common->lock);
			return true;
		}
		LOG_WRN("HEADER_VALID stuck %u ms with no work handler "
			"(DIO1 not arriving?), releasing TX gate",
			now - seen);
		zc_release_gate(dev);
		k_mutex_unlock(&common->lock);
		return false;
	}

	/* PREAMBLE_DETECTED is not on DIO1 and never clears itself: busy for an
	 * SF-aware grace, then taken for a foreign sync word and released. */
	if (irq_status & ops->irq_preamble) {
		now = k_uptime_get_32();
		seen = (uint32_t)atomic_get(&zc->preamble_seen_at_ms);

		if (seen == 0) {
			atomic_set(&zc->preamble_seen_at_ms, zc_now_stamp());
			k_mutex_unlock(&common->lock);
			return true;
		}
		if ((now - seen) < ops->preamble_grace_ms(dev)) {
			k_mutex_unlock(&common->lock);
			return true;
		}
		atomic_set(&zc->foreign_pre_ms, (atomic_val_t)seen);
		atomic_inc(&zc->foreign_pre_count);
		ops->irq_clear(dev, ops->irq_preamble);
		atomic_set(&zc->preamble_seen_at_ms, 0);
		k_mutex_unlock(&common->lock);
		return false;
	}

	atomic_set(&zc->preamble_seen_at_ms, 0);
	atomic_set(&zc->raw_header_seen_at_ms, 0);
	k_mutex_unlock(&common->lock);
	return false;
}

void lora_radio_zc_lbt_rx_evidence(const struct device *dev, uint8_t *pre_flags,
				   uint32_t *foreign_ms, uint32_t *foreign_count)
{
	struct lora_radio_zc *zc = LORA_RADIO_ZC(dev);

	*pre_flags = (uint8_t)atomic_get(&zc->lbt_pre_flags);
	*foreign_ms = (uint32_t)atomic_get(&zc->foreign_pre_ms);
	*foreign_count = (uint32_t)atomic_get(&zc->foreign_pre_count);
}

uint32_t lora_radio_zc_dc_restarts(const struct device *dev)
{
	return (uint32_t)atomic_get(&LORA_RADIO_ZC(dev)->dc_timeout_restarts);
}

void lora_radio_zc_reset_dc_restarts(const struct device *dev)
{
	atomic_set(&LORA_RADIO_ZC(dev)->dc_timeout_restarts, 0);
}

/* -- Claiming the radio from a reception -- */

/*
 * Claim the radio for op. A reception in flight is taken over, not ended: its
 * callback stays registered and rx_resume remembers it. The chip is awake and
 * still receiving on return. Lock held.
 */
static int zc_claim(const struct device *dev, enum lora_radio_op op, bool *was_rx)
{
	struct lora_radio_data *common = dev->data;
	struct lora_radio_zc *zc = LORA_RADIO_ZC(dev);
	int ret;

	*was_rx = false;
	zc->rx_resume = LORA_RADIO_OP_NONE;

	if (common->op == LORA_RADIO_OP_NONE) {
		return lora_radio_op_begin(dev, op);
	}

	if (!op_is_rx(common->op) || common->waiter != NULL) {
		return -EBUSY;
	}

	ret = radio_ops(dev)->wake(dev);
	if (ret < 0) {
		return ret;
	}

	zc->rx_resume = common->op;
	common->op = op;
	*was_rx = true;

	return 0;
}

/* Take the chip out of the reception it was claimed from. Lock held. */
static int zc_leave_rx(const struct device *dev)
{
	struct lora_radio_zc *zc = LORA_RADIO_ZC(dev);

	if (zc->rx_resume == LORA_RADIO_OP_NONE) {
		return 0;
	}

	return radio_ops(dev)->stop(dev, zc->rx_resume);
}

/*
 * Give the radio back: to the reception it was claimed from when resume is
 * set and that reception still has its callback, otherwise to rest. Lock held.
 */
static void zc_release(const struct device *dev, int status, bool resume)
{
	struct lora_radio_data *common = dev->data;
	struct lora_radio_zc *zc = LORA_RADIO_ZC(dev);
	enum lora_radio_op rx = zc->rx_resume;

	zc->rx_resume = LORA_RADIO_OP_NONE;

	if (resume && rx != LORA_RADIO_OP_NONE && common->rx_cb != NULL) {
		common->op = rx;
		lora_radio_rx_restart(dev);
		return;
	}

	lora_radio_op_end(dev, status);
}

/* -- CAD -- */

/*
 * Run a CAD on a claimed radio and wait for its verdict: 1 activity, 0 none,
 * negative on error. The lock is released while waiting; the operation stays
 * LORA_RADIO_OP_CAD unless the probe's positive verdict resumed the reception,
 * or a clear verdict handed the radio to the transmit the CAD started itself
 * (tx_buf, when the chip can; zc->cad_tx says it did).
 */
static int zc_cad_run(const struct device *dev, k_timeout_t timeout, const uint8_t *tx_buf,
		      uint32_t tx_len)
{
	struct lora_radio_data *common = dev->data;
	struct lora_radio_zc *zc = LORA_RADIO_ZC(dev);
	const struct lora_radio_zc_ops *ops = zc->ops;
	struct lora_radio_waiter waiter = {0};
	int ret;

	ret = zc_leave_rx(dev);
	if (ret < 0) {
		return ret;
	}

	common->op = LORA_RADIO_OP_CAD;

	ret = -ENOTSUP;
	if (tx_buf != NULL && ops->cad_tx_start != NULL) {
		ret = ops->cad_tx_start(dev, tx_buf, tx_len);
		zc->cad_tx = (ret == 0);
	}
	if (ret == -ENOTSUP) {
		ret = ops->cad_start(dev);
	}
	if (ret < 0) {
		return ret;
	}

	lora_radio_register_waiter(common, &waiter);

	k_mutex_unlock(&common->lock);
	ret = k_sem_take(&waiter.done, timeout);
	k_mutex_lock(&common->lock, K_FOREVER);

	if (ret != 0 && common->waiter == &waiter) {
		/* No verdict: stop the CAD ourselves */
		common->waiter = NULL;
		ret = ops->cad_stop(dev);
		if (ret == 0) {
			ret = ops->irq_clear(dev, ops->irq_cad_done | ops->irq_cad_detected);
		}
		return ret < 0 ? ret : -ETIMEDOUT;
	}

	return waiter.status;
}

/* The CAD verdict, on the interrupt work queue with the lock held */
void lora_radio_zc_irq_other(const struct device *dev, uint32_t irq)
{
	struct lora_radio_data *common = dev->data;
	struct lora_radio_zc *zc = LORA_RADIO_ZC(dev);
	const struct lora_radio_zc_ops *ops = zc->ops;
	struct lora_radio_waiter *waiter = common->waiter;
	bool detected;

	if (common->op != LORA_RADIO_OP_CAD || !(irq & ops->irq_cad_done)) {
		return;
	}

	detected = (irq & ops->irq_cad_detected) != 0;
	LOG_DBG("CAD done: %s", detected ? "activity" : "free");

	if (zc->cad_tx && !detected) {
		/* The chip is transmitting: the radio is the transmit's now, so its
		 * end is handled as any other, in this pass too */
		common->op = LORA_RADIO_OP_TX;
		common->tx_async_signal = zc->cad_tx_signal;
		zc->rx_resume = LORA_RADIO_OP_NONE;
		if (waiter != NULL) {
			common->waiter = NULL;
			waiter->status = 0;
			k_sem_give(&waiter->done);
		}
		if (irq & radio_ops(dev)->irq_tx_done) {
			lora_radio_op_end(dev, 0);
		}
		return;
	}

	if (zc->cad_exit_rx && detected) {
		/* The probe stays on the signal it found: a bounded Rx, armed now
		 * within the preamble the CAD saw, so a terminal interrupt is
		 * guaranteed. */
		atomic_set(&zc->cad_rx_signal, 0);
		atomic_set(&zc->cad_rx_state, LORA_RADIO_ZC_CAD_RX_ARMED);
		if (ops->cad_rx_arm(dev) == 0 && zc->rx_resume != LORA_RADIO_OP_NONE) {
			/* The reception goes on in that Rx, before the waiting
			 * caller runs again: its packet must not be missed. */
			common->op = zc->rx_resume;
			zc->rx_resume = LORA_RADIO_OP_NONE;
		}
	}

	if (zc->cad_cb != NULL) {
		lora_cad_cb cb = zc->cad_cb;
		void *user_data = zc->cad_user_data;

		zc->cad_cb = NULL;
		zc->cad_user_data = NULL;
		if (common->op == LORA_RADIO_OP_CAD) {
			zc_release(dev, 0, false);
		}
		k_mutex_unlock(&common->lock);
		cb(dev, detected, user_data);
		k_mutex_lock(&common->lock, K_FOREVER);
	} else if (waiter != NULL) {
		common->waiter = NULL;
		waiter->status = detected ? 1 : 0;
		k_sem_give(&waiter->done);
	}
}

/* Blocking CAD; *in_rx says the probe left the radio in the reception */
static int zc_cad(const struct device *dev, k_timeout_t timeout, bool *in_rx)
{
	struct lora_radio_data *common = dev->data;
	bool was_rx;
	int ret;

	*in_rx = false;

	k_mutex_lock(&common->lock, K_FOREVER);

	if (!common->configured) {
		ret = -EINVAL;
		goto unlock;
	}

	ret = zc_claim(dev, LORA_RADIO_OP_CAD, &was_rx);
	if (ret < 0) {
		goto unlock;
	}

	ret = zc_cad_run(dev, timeout, NULL, 0);

	if (common->op == LORA_RADIO_OP_CAD) {
		/* Back to rest: the caller re-enters its reception */
		zc_release(dev, 0, false);
	} else {
		*in_rx = true;
	}

unlock:
	k_mutex_unlock(&common->lock);
	return ret;
}

int lora_radio_zc_cad(const struct device *dev, k_timeout_t timeout)
{
	bool in_rx;

	return zc_cad(dev, timeout, &in_rx);
}

int lora_radio_zc_cad_async(const struct device *dev, lora_cad_cb cb, void *user_data)
{
	struct lora_radio_data *common = dev->data;
	struct lora_radio_zc *zc = LORA_RADIO_ZC(dev);
	bool was_rx;
	int ret = 0;

	k_mutex_lock(&common->lock, K_FOREVER);

	if (cb == NULL) {
		if (common->op == LORA_RADIO_OP_CAD && zc->cad_cb != NULL) {
			zc->cad_cb = NULL;
			zc->cad_user_data = NULL;
			lora_radio_op_abort(dev, -EAGAIN);
		}
		goto unlock;
	}

	if (!common->configured) {
		ret = -EINVAL;
		goto unlock;
	}

	ret = zc_claim(dev, LORA_RADIO_OP_CAD, &was_rx);
	if (ret < 0) {
		goto unlock;
	}

	ret = zc_leave_rx(dev);
	if (ret == 0) {
		common->op = LORA_RADIO_OP_CAD;
		zc->cad_cb = cb;
		zc->cad_user_data = user_data;
		ret = zc->ops->cad_start(dev);
	}
	if (ret < 0) {
		zc->cad_cb = NULL;
		zc->cad_user_data = NULL;
		zc_release(dev, ret, false);
	}

unlock:
	k_mutex_unlock(&common->lock);
	return ret;
}

void lora_radio_zc_cad_set_peak_offset(const struct device *dev, int8_t offset)
{
	LORA_RADIO_ZC(dev)->cad_peak_offset = offset;
}

int lora_radio_zc_cad_probe(const struct device *dev, int8_t peak_offset)
{
	struct lora_radio_zc *zc = LORA_RADIO_ZC(dev);
	const struct lora_radio_zc_ops *ops = zc->ops;
	int peak = CLAMP((int)ops->cad_base_peak(dev) + peak_offset, ops->cad_peak_min(),
			 ops->cad_peak_max());
	bool in_rx;
	int ret;

	/* Probes and LBT both run on the mesh thread, so no other CAD is in
	 * flight: plain flags are enough. */
	zc->cad_probe_peak = (uint8_t)peak;
	zc->cad_exit_rx = true;
	atomic_set(&zc->cad_rx_state, LORA_RADIO_ZC_CAD_RX_IDLE);
	ret = zc_cad(dev, K_MSEC(ops->cad_timeout_ms(dev)), &in_rx);
	zc->cad_exit_rx = false;
	zc->cad_probe_peak = 0;

	if (ret > 0 && !in_rx) {
		/* No reception to stay in: the radio went to rest, so there is
		 * no outcome to wait for. */
		atomic_set(&zc->cad_rx_state, LORA_RADIO_ZC_CAD_RX_IDLE);
		return 1;
	}

	/* 2: the chip is in Rx on the signal it detected; the caller must not
	 * re-enter Rx, and reads the outcome from the outcome call. */
	return ret > 0 ? 2 : ret;
}

int lora_radio_zc_cad_rx_outcome(const struct device *dev)
{
	struct lora_radio_zc *zc = LORA_RADIO_ZC(dev);
	atomic_val_t st = atomic_get(&zc->cad_rx_state);

	if (st != LORA_RADIO_ZC_CAD_RX_PACKET && st != LORA_RADIO_ZC_CAD_RX_TMOUT &&
	    st != LORA_RADIO_ZC_CAD_RX_PREAMBLE) {
		return 0;
	}

	atomic_set(&zc->cad_rx_state, LORA_RADIO_ZC_CAD_RX_IDLE);
	/* 1 packet, 2 nothing seen, 3 preamble/header but nothing decoded */
	return (st == LORA_RADIO_ZC_CAD_RX_PACKET) ? 1 :
	       (st == LORA_RADIO_ZC_CAD_RX_PREAMBLE) ? 3 : 2;
}

/* -- Transmit -- */

/* Nobody waits to give up on an async transmit: lora_radio's watchdog ends one
 * whose end the radio never reports. Lock held. */
static void zc_tx_watch(struct lora_radio_data *common, uint32_t timeout_ms)
{
	k_ticks_t ticks = k_ms_to_ticks_ceil64(timeout_ms + ZC_TX_GRACE_MS);

	common->tx_deadline = k_uptime_ticks() + ticks;
	(void)k_work_reschedule(&common->tx_watchdog, K_TICKS(ticks));
}

/*
 * Transmit, from rest or straight from a running reception. With LBT the CAD
 * runs first; a busy channel or a failed CAD gives the radio back to the
 * reception it was taken from, and returns -EBUSY or the error.
 */
int lora_radio_zc_send_async(const struct device *dev, uint8_t *data_buf, uint32_t data_len,
			     struct k_poll_signal *async)
{
	struct lora_radio_data *common = dev->data;
	struct lora_radio_zc *zc = LORA_RADIO_ZC(dev);
	const struct lora_radio_zc_ops *zops = zc->ops;
	const struct lora_radio_ops *ops = radio_ops(dev);
	uint32_t timeout_ms;
	bool was_rx;
	int ret;

	k_mutex_lock(&common->lock, K_FOREVER);

	if (!common->configured) {
		LOG_ERR("Not configured");
		ret = -EINVAL;
		goto unlock;
	}

	if (data_len == 0 || data_len > LORA_RADIO_MAX_PAYLOAD_LEN) {
		LOG_ERR("Payload length %u", data_len);
		ret = -EINVAL;
		goto unlock;
	}

	if (ops->tx_check != NULL) {
		ret = ops->tx_check(dev, data_len);
		if (ret < 0) {
			goto unlock;
		}
	}

	ret = zc_claim(dev, LORA_RADIO_OP_TX, &was_rx);
	if (ret < 0) {
		if (ret == -EBUSY) {
			LOG_ERR("Busy");
		}
		goto unlock;
	}

	zc_reset_rx_busy(zc);

	/* The radio's own limit, as lora_radio_tx_start() gives it */
	timeout_ms = 2U * ops->airtime(dev, data_len) + ZC_TX_MARGIN_MS;

	if (zops->lbt(dev)) {
		/* What the receiver had latched before CAD replaces it */
		uint32_t pre_irq = 0;
		atomic_val_t pre = 0;

		if (was_rx && zops->irq_peek(dev, &pre_irq) == 0) {
			pre = ((pre_irq & zops->irq_preamble) ? LORA_RADIO_ZC_LBT_PRE_PREAMBLE : 0) |
			      ((pre_irq & zops->irq_header_valid) ? LORA_RADIO_ZC_LBT_PRE_HEADER : 0) |
			      ((pre_irq & zops->irq_header_err) ? LORA_RADIO_ZC_LBT_PRE_HEADER_ERR : 0);
		}
		atomic_set(&zc->lbt_pre_flags, pre);

		zc->cad_tx_signal = async;
		ret = zc_cad_run(dev, K_MSEC(zops->cad_timeout_ms(dev)), data_buf, data_len);
		if (zc->cad_tx) {
			zc->cad_tx = false;
			zc->cad_tx_signal = NULL;
			if (ret == 0) {
				/* The chip took CAD -> TX itself */
				zc_tx_watch(common, timeout_ms);
				goto unlock;
			}
		}
		zc->cad_tx_signal = NULL;
		if (ret != 0) {
			if (ret > 0) {
				LOG_DBG("LBT: channel busy");
				ret = -EBUSY;
			} else {
				LOG_WRN("LBT: CAD failed (%d), restoring RX", ret);
			}
			zc_release(dev, ret, true);
			goto unlock;
		}
		common->op = LORA_RADIO_OP_TX;
	} else {
		ret = zc_leave_rx(dev);
		if (ret < 0) {
			zc_release(dev, ret, true);
			goto unlock;
		}
	}

	/* A transmit ends at rest; the caller re-enters its reception */
	zc->rx_resume = LORA_RADIO_OP_NONE;

	ret = ops->tx_start(dev, data_buf, data_len, timeout_ms);
	if (ret < 0) {
		lora_radio_op_end(dev, ret);
		goto unlock;
	}

	common->tx_async_signal = async;
	lora_radio_register_waiter(common, NULL);
	zc_tx_watch(common, timeout_ms);

unlock:
	k_mutex_unlock(&common->lock);
	return ret;
}

/* -- Receive -- */

/* Stop any reception and forget its callback. Lock held. */
static void zc_rx_cancel(const struct device *dev)
{
	struct lora_radio_data *common = dev->data;
	struct lora_radio_zc *zc = LORA_RADIO_ZC(dev);

	common->rx_cb = NULL;
	common->rx_cb_user_data = NULL;
	zc->rx_resume = LORA_RADIO_OP_NONE;
	zc_reset_rx_busy(zc);

	if (op_is_rx(common->op) && common->waiter == NULL) {
		lora_radio_op_abort(dev, -EAGAIN);
	}
}

/* A reception already running only takes the new callback */
int lora_radio_zc_recv_async(const struct device *dev, lora_recv_cb cb, void *user_data)
{
	struct lora_radio_data *common = dev->data;
	int ret = 0;

	k_mutex_lock(&common->lock, K_FOREVER);

	if (cb == NULL) {
		zc_rx_cancel(dev);
	} else if (op_is_rx(common->op) && common->waiter == NULL) {
		common->rx_cb = cb;
		common->rx_cb_user_data = user_data;
	} else {
		ret = lora_radio_recv_async(dev, cb, user_data);
	}

	k_mutex_unlock(&common->lock);
	return ret;
}

/*
 * A running reception is switched to the duty cycle in place, and left alone
 * when it already cycles on these periods. Explicit periods only: the window
 * sizing belongs to the caller.
 */
int lora_radio_zc_recv_duty_cycle_async(const struct device *dev, k_timeout_t rx_period,
					k_timeout_t sleep_period, lora_recv_cb cb,
					void *user_data)
{
	struct lora_radio_data *common = dev->data;
	uint32_t rx_us, sleep_us;
	int ret = 0;

	if (cb == NULL) {
		return lora_radio_zc_recv_async(dev, NULL, NULL);
	}

	if (K_TIMEOUT_EQ(rx_period, K_FOREVER) || K_TIMEOUT_EQ(sleep_period, K_FOREVER)) {
		LOG_ERR("recv_duty_cycle: explicit rx/sleep periods required");
		return -EINVAL;
	}

	rx_us = k_ticks_to_us_ceil32(rx_period.ticks);
	sleep_us = k_ticks_to_us_ceil32(sleep_period.ticks);

	k_mutex_lock(&common->lock, K_FOREVER);

	if (!op_is_rx(common->op) || common->waiter != NULL) {
		ret = lora_radio_recv_duty_cycle_async(dev, rx_period, sleep_period, cb,
						       user_data);
		goto unlock;
	}

	common->rx_cb = cb;
	common->rx_cb_user_data = user_data;

	if (common->op == LORA_RADIO_OP_RX_DUTY_CYCLE && common->duty_cycle.rx_us == rx_us &&
	    common->duty_cycle.sleep_us == sleep_us) {
		goto unlock;
	}

	/* Out of the running reception (a duty cycle may be in its sleep
	 * phase), then into the cycle on the new periods */
	ret = radio_ops(dev)->stop(dev, common->op);
	if (ret < 0) {
		lora_radio_op_abort(dev, ret);
		goto unlock;
	}

	common->duty_cycle.rx_us = rx_us;
	common->duty_cycle.sleep_us = sleep_us;
	common->op = LORA_RADIO_OP_RX_DUTY_CYCLE;

	lora_radio_rx_restart(dev);
	if (common->op == LORA_RADIO_OP_NONE) {
		/* The restart failed and ended the reception */
		ret = -EIO;
	} else {
		LOG_DBG("recv_duty_cycle: re-armed in place rx=%uus sleep=%uus", rx_us,
			sleep_us);
	}

unlock:
	k_mutex_unlock(&common->lock);
	return ret;
}

void lora_radio_zc_init(const struct device *dev, const struct lora_radio_zc_ops *ops)
{
	struct lora_radio_zc *zc = LORA_RADIO_ZC(dev);

	zc->ops = ops;
	zc->rx_resume = LORA_RADIO_OP_NONE;
	zc_reset_rx_busy(zc);
	atomic_set(&zc->dc_timeout_restarts, 0);
	atomic_set(&zc->cad_rx_state, LORA_RADIO_ZC_CAD_RX_IDLE);
}

/*
 * SPDX-License-Identifier: Apache-2.0
 * ZephCore operations on a radio driven by the shared operation handling
 * (lora_radio.c): transmit with listen-before-talk from a running reception,
 * CAD and the calibration probe, receptions re-entered in place, and the
 * RX-busy gate. The chip's part is a struct lora_radio_zc_ops.
 * devdocs/lld/03-radio-contract.md, ADR 0016.
 */

#ifndef ZEPHYR_DRIVERS_LORA_NATIVE_COMMON_LORA_RADIO_ZC_H_
#define ZEPHYR_DRIVERS_LORA_NATIVE_COMMON_LORA_RADIO_ZC_H_

#include <zephyr/kernel.h>
#include <zephyr/drivers/lora.h>

#include "lora_radio.h"

/* cad_rx_state values */
#define LORA_RADIO_ZC_CAD_RX_IDLE     0
#define LORA_RADIO_ZC_CAD_RX_ARMED    1
#define LORA_RADIO_ZC_CAD_RX_PACKET   2
#define LORA_RADIO_ZC_CAD_RX_TMOUT    3
#define LORA_RADIO_ZC_CAD_RX_PREAMBLE 4

/* lbt_pre_flags bits */
#define LORA_RADIO_ZC_LBT_PRE_PREAMBLE   0x01
#define LORA_RADIO_ZC_LBT_PRE_HEADER     0x02
#define LORA_RADIO_ZC_LBT_PRE_HEADER_ERR 0x04

/* What the operations need from the chip. Called with the radio lock held. */
struct lora_radio_zc_ops {
	/* Interrupt status bits, as irq_get() and irq_peek() report them */
	uint32_t irq_preamble;
	uint32_t irq_header_valid;
	uint32_t irq_header_err;
	uint32_t irq_timeout;
	uint32_t irq_cad_done;
	uint32_t irq_cad_detected;
	/* Bits that end a reception, for the gate */
	uint32_t irq_terminal;
	/* Bits that prove a transmitter was there: what a CAD_RX waits for */
	uint32_t irq_rx_proof;
	/* The sticky reception bits the gate drops when a bound runs out */
	uint32_t irq_gate;

	/* No bus access during a duty-cycled reception: the gate answers from
	 * the header latch alone (LR11xx: any NSS edge in the sleep phase ends
	 * the cycle). */
	bool dc_no_poll;
	/* The gate reports "receiving" when the lock is taken during a
	 * reception, else "not receiving". */
	bool busy_when_contended;
	/* Optional. The chip is in its duty-cycle sleep phase and takes no
	 * command (SX126x: BUSY high). */
	bool (*dc_asleep)(const struct device *dev);

	/* Read the interrupt status without clearing it */
	int (*irq_peek)(const struct device *dev, uint32_t *irq);
	/* Clear the given interrupt bits */
	int (*irq_clear)(const struct device *dev, uint32_t mask);

	/* Whether the configuration asks for LBT before a transmit */
	bool (*lbt)(const struct device *dev);
	/* Start the configured CAD on a claimed radio out of RX */
	int (*cad_start)(const struct device *dev);
	/* Optional. Start a CAD that transmits buf by itself on a clear channel
	 * and falls back to standby on a busy one; -ENOTSUP, before touching the
	 * chip, when this transmit does not fit and the CAD runs alone. */
	int (*cad_tx_start)(const struct device *dev, const uint8_t *buf, uint32_t len);
	/* Stop a CAD that gave no verdict */
	int (*cad_stop)(const struct device *dev);
	/* Arm the probe's bounded Rx after a positive CAD */
	int (*cad_rx_arm)(const struct device *dev);
	uint8_t (*cad_base_peak)(const struct device *dev);
	uint8_t (*cad_peak_min)(void);
	uint8_t (*cad_peak_max)(void);

	/* Blocking-CAD wait, the PREAMBLE_DETECTED grace and the payload bound */
	uint32_t (*cad_timeout_ms)(const struct device *dev);
	uint32_t (*preamble_grace_ms)(const struct device *dev);
	uint32_t (*max_payload_ms)(const struct device *dev);
};

/* State of the operations. The second member of the driver data, right
 * after struct lora_radio_data. */
struct lora_radio_zc {
	const struct lora_radio_zc_ops *ops;

	/* The reception a transmit or CAD took the radio from, resumed when
	 * that one hands it back; LORA_RADIO_OP_NONE when there was none. */
	enum lora_radio_op rx_resume;

	/* RX-busy gate. rx_packet_active is promoted on HEADER_VALID and
	 * dropped on every terminal interrupt, RX (re)start and transmit; the
	 * timestamps (k_uptime ms, 0 = not tracking) bound the latch, a raw
	 * HEADER_VALID nobody handled, and the preamble grace. */
	bool rx_packet_active;
	atomic_t header_seen_at_ms;
	atomic_t raw_header_seen_at_ms;
	atomic_t preamble_seen_at_ms;

	/* False-preamble re-arms of the duty cycle, for `get dc.restarts` */
	atomic_t dc_timeout_restarts;

	/* CAD */
	lora_cad_cb cad_cb;
	void *cad_user_data;
	/* The CAD in flight is the calibration probe, which stays in RX on a
	 * positive verdict; cad_rx_state then records what resolved it. */
	bool cad_exit_rx;
	atomic_t cad_rx_state;
	atomic_t cad_rx_signal;
	int8_t cad_peak_offset;
	uint8_t cad_probe_peak;
	/* The CAD in flight transmits by itself on a clear channel; the verdict
	 * then hands the radio to the transmit, with this signal. */
	bool cad_tx;
	struct k_poll_signal *cad_tx_signal;

	/* LBT diagnostics */
	atomic_t lbt_pre_flags;
	atomic_t foreign_pre_ms;
	atomic_t foreign_pre_count;
};

/* The layout every driver on this layer starts its data with */
struct lora_radio_zc_head {
	struct lora_radio_data common;
	struct lora_radio_zc zc;
};

#define LORA_RADIO_ZC(dev) (&((struct lora_radio_zc_head *)(dev)->data)->zc)

/* For the driver's BUILD_ASSERT on its data layout */
#define LORA_RADIO_ZC_LAYOUT_OK(type, common_field, zc_field)                                 \
	(offsetof(type, common_field) == 0 &&                                                  \
	 offsetof(type, zc_field) == offsetof(struct lora_radio_zc_head, zc))

void lora_radio_zc_init(const struct device *dev, const struct lora_radio_zc_ops *ops);

/* Called by the chip code, lock held */
/* With every interrupt status read: CAD_RX signal and resolution, the header
 * latch, terminal resets, the duty-cycle restart count. */
void lora_radio_zc_irq_note(const struct device *dev, uint32_t irq);
/* A reception starts or ends: nothing is being received any more */
void lora_radio_zc_rx_reset(const struct device *dev);
/* lora_radio_ops.irq_other: the CAD verdict */
void lora_radio_zc_irq_other(const struct device *dev, uint32_t irq);
/* Count a duty-cycle re-arm the chip code made itself */
void lora_radio_zc_count_dc_restart(const struct device *dev);

/* LoRa driver API */
int lora_radio_zc_send_async(const struct device *dev, uint8_t *data_buf, uint32_t data_len,
			     struct k_poll_signal *async);
int lora_radio_zc_recv_async(const struct device *dev, lora_recv_cb cb, void *user_data);
int lora_radio_zc_recv_duty_cycle_async(const struct device *dev, k_timeout_t rx_period,
					k_timeout_t sleep_period, lora_recv_cb cb,
					void *user_data);
int lora_radio_zc_cad(const struct device *dev, k_timeout_t timeout);
int lora_radio_zc_cad_async(const struct device *dev, lora_cad_cb cb, void *user_data);

/* Extension API, wrapped by each driver's own header */
bool lora_radio_zc_is_receiving(const struct device *dev);
int lora_radio_zc_cad_probe(const struct device *dev, int8_t peak_offset);
int lora_radio_zc_cad_rx_outcome(const struct device *dev);
void lora_radio_zc_cad_set_peak_offset(const struct device *dev, int8_t offset);
uint32_t lora_radio_zc_dc_restarts(const struct device *dev);
void lora_radio_zc_reset_dc_restarts(const struct device *dev);
void lora_radio_zc_lbt_rx_evidence(const struct device *dev, uint8_t *pre_flags,
				   uint32_t *foreign_ms, uint32_t *foreign_count);

#endif /* ZEPHYR_DRIVERS_LORA_NATIVE_COMMON_LORA_RADIO_ZC_H_ */

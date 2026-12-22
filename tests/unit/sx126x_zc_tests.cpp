#include "test.h"
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>
#include <zephyr/drivers/lora/zc_lora_timing.h>

namespace {
// The ZephCore radio operations (lora_radio_zc.c) and the SX126x parked-RX watchdog (sx126x_zc.c)
// in the fake environment of lora_radio_zc_fakes.h.
#include "lora_radio_zc_fakes.h"
} // namespace

TEST(zc_lbt_busy_resumes, "UNIT-SX126X-ZC-001", "LBT busy from a running reception hands the radio back to it") {
	Radio r(LORA_RADIO_OP_RX_DUTY_CYCLE);
	chip.irq = SX126X_IRQ_PREAMBLE_DETECTED;
	r.cadVerdict(true);
	k_poll_signal sig{};
	uint8_t buf[4]{};
	CHECK(lora_radio_zc_send_async(&r.dev, buf, 4, &sig) == -EBUSY);
	CHECK(r.d.common.op == LORA_RADIO_OP_RX_DUTY_CYCLE && r.d.common.rx_cb == rx_cb_a);
	CHECK(chip.count("stop_dc") == 1 && chip.count("cad_start") == 1 && chip.count("rearm_dc") == 1);
	CHECK(chip.count("tx_start") == 0 && chip.count("idle") == 0 && r.d.common.tx_async_signal == nullptr);
	CHECK(r.d.zc.lbt_pre_flags == LORA_RADIO_ZC_LBT_PRE_PREAMBLE && r.d.zc.rx_resume == LORA_RADIO_OP_NONE);
	CHECK(r.unlocked());
}
TEST(zc_lbt_clear_transmits, "UNIT-SX126X-ZC-002", "LBT clear from a running reception transmits and leaves it for the caller") {
	Radio r(LORA_RADIO_OP_RX);
	r.d.zc.rx_packet_active = true;
	r.cadVerdict(false);
	k_poll_signal sig{};
	uint8_t buf[4]{};
	CHECK(lora_radio_zc_send_async(&r.dev, buf, 4, &sig) == 0);
	CHECK(r.d.common.op == LORA_RADIO_OP_TX && r.d.common.tx_async_signal == &sig);
	CHECK(chip.count("stop_rx") == 1 && chip.count("cad_start") == 1 && chip.count("tx_start") == 1);
	CHECK(chip.count("rearm_rx") == 0 && r.d.zc.rx_resume == LORA_RADIO_OP_NONE && !r.d.zc.rx_packet_active);
	CHECK(r.unlocked());
}
TEST(zc_lbt_from_rest, "UNIT-SX126X-ZC-003", "LBT busy on a radio at rest puts it back to rest") {
	Radio r;
	r.cadVerdict(true);
	uint8_t buf[4]{};
	CHECK(lora_radio_zc_send_async(&r.dev, buf, 4, nullptr) == -EBUSY);
	CHECK(r.d.common.op == LORA_RADIO_OP_NONE && chip.count("idle") == 1 && chip.count("stop_rx") == 0);
	r.d.lbt = false;
	CHECK(lora_radio_zc_send_async(&r.dev, buf, 4, nullptr) == 0 && r.d.common.op == LORA_RADIO_OP_TX);
	CHECK(chip.count("cad_start") == 1 && r.unlocked());
	CHECK(lora_radio_zc_send_async(&r.dev, buf, 4, nullptr) == -EBUSY);
	CHECK(lora_radio_zc_send_async(&r.dev, buf, 0, nullptr) == -EINVAL);
}
TEST(zc_cad_timeout, "UNIT-SX126X-ZC-004", "A CAD with no verdict is stopped and the reception restored") {
	Radio r(LORA_RADIO_OP_RX);
	chip.irq = SX126X_IRQ_CAD_DONE;
	uint8_t buf[4]{};
	CHECK(lora_radio_zc_send_async(&r.dev, buf, 4, nullptr) == -ETIMEDOUT);
	CHECK(r.d.common.waiter == nullptr && chip.irq == 0 && chip.count("standby") == 1);
	CHECK(r.d.common.op == LORA_RADIO_OP_RX && chip.count("rearm_rx") == 1 && chip.count("tx_start") == 0);
	CHECK(r.unlocked());
}
TEST(zc_probe_stays_in_rx, "UNIT-SX126X-ZC-005", "A positive probe resumes the reception in its bounded Rx before the caller runs") {
	Radio r(LORA_RADIO_OP_RX_DUTY_CYCLE);
	lora_radio_op op_when_verdict = LORA_RADIO_OP_NONE;
	interrupt_work = [&r, &op_when_verdict] {
		lora_radio_zc_irq_other(&r.dev, SX126X_IRQ_CAD_DONE | SX126X_IRQ_CAD_ACTIVITY_DETECTED);
		op_when_verdict = r.d.common.op;
	};
	CHECK(lora_radio_zc_cad_probe(&r.dev, 3) == 2);
	CHECK(op_when_verdict == LORA_RADIO_OP_RX_DUTY_CYCLE && r.d.common.op == LORA_RADIO_OP_RX_DUTY_CYCLE);
	CHECK(chip.count("set_rx_bounded") == 1 && chip.count("idle") == 0 && r.d.common.rx_cb == rx_cb_a);
	CHECK(r.d.zc.cad_rx_state == LORA_RADIO_ZC_CAD_RX_ARMED && !r.d.zc.cad_exit_rx && r.d.zc.cad_probe_peak == 0);
	// Its terminal interrupt resolves it, and a duty-cycle timeout it causes is not counted.
	lora_radio_zc_irq_note(&r.dev, SX126X_IRQ_RX_TX_TIMEOUT);
	CHECK(lora_radio_zc_cad_rx_outcome(&r.dev) == 2 && r.d.zc.dc_timeout_restarts == 0);
	CHECK(lora_radio_zc_cad_rx_outcome(&r.dev) == 0 && r.unlocked());
}
TEST(zc_probe_at_rest_or_free, "UNIT-SX126X-ZC-006", "A probe with nothing to stay in, or a free channel, ends at rest") {
	{
		Radio r;
		r.cadVerdict(true);
		CHECK(lora_radio_zc_cad_probe(&r.dev, 0) == 1);
		CHECK(r.d.common.op == LORA_RADIO_OP_NONE && r.d.zc.cad_rx_state == LORA_RADIO_ZC_CAD_RX_IDLE);
	}
	{
		Radio r(LORA_RADIO_OP_RX);
		r.cadVerdict(false);
		CHECK(lora_radio_zc_cad_probe(&r.dev, 0) == 0);
		CHECK(r.d.common.op == LORA_RADIO_OP_NONE && chip.count("idle") == 1 && chip.count("rearm_rx") == 0);
		CHECK(chip.count("set_rx_bounded") == 0 && r.unlocked());
	}
}
TEST(zc_recv_in_place, "UNIT-SX126X-ZC-007", "Entering a reception that already runs only takes the callback") {
	{
		Radio r(LORA_RADIO_OP_RX_DUTY_CYCLE);
		CHECK(lora_radio_zc_recv_async(&r.dev, rx_cb_b, nullptr) == 0);
		CHECK(r.d.common.rx_cb == rx_cb_b && r.d.common.op == LORA_RADIO_OP_RX_DUTY_CYCLE && chip.log.empty());
		CHECK(lora_radio_zc_recv_duty_cycle_async(&r.dev, {10000}, {50000}, rx_cb_a, nullptr) == 0);
		CHECK(r.d.common.rx_cb == rx_cb_a && chip.log.empty());
		// New periods: out of the running cycle (it may be asleep), then re-armed on them.
		CHECK(lora_radio_zc_recv_duty_cycle_async(&r.dev, {10000}, {60000}, rx_cb_a, nullptr) == 0);
		CHECK(r.d.common.duty_cycle.sleep_us == 60000);
		CHECK(chip.log == std::vector<std::string>({"stop_dc", "rearm_dc"}));
	}
	Radio c(LORA_RADIO_OP_RX);
	CHECK(lora_radio_zc_recv_duty_cycle_async(&c.dev, {10000}, {50000}, rx_cb_a, nullptr) == 0);
	CHECK(c.d.common.op == LORA_RADIO_OP_RX_DUTY_CYCLE && chip.count("stop_rx") == 1 &&
	      chip.count("rearm_dc") == 1 && c.unlocked());
	chip.bus_error = -EIO;
	CHECK(lora_radio_zc_recv_duty_cycle_async(&c.dev, {10000}, {70000}, rx_cb_a, nullptr) == -EIO);
	CHECK(c.d.common.op == LORA_RADIO_OP_NONE && c.d.common.rx_cb == nullptr);
}
TEST(zc_recv_fresh_and_cancel, "UNIT-SX126X-ZC-008", "A reception starts fresh from rest; cancel ends any reception") {
	{
		Radio r;
		CHECK(lora_radio_zc_recv_duty_cycle_async(&r.dev, {10000}, {50000}, rx_cb_a, nullptr) == 0);
		CHECK(chip.count("fresh_dc") == 1 && r.d.common.op == LORA_RADIO_OP_RX_DUTY_CYCLE);
		CHECK(lora_radio_zc_recv_duty_cycle_async(&r.dev, K_FOREVER, {50000}, rx_cb_a, nullptr) == -EINVAL);
		r.d.zc.rx_packet_active = true;
		CHECK(lora_radio_zc_recv_async(&r.dev, nullptr, nullptr) == 0);
		CHECK(chip.count("abort") == 1 && r.d.common.op == LORA_RADIO_OP_NONE && !r.d.zc.rx_packet_active);
	}
	Radio t(LORA_RADIO_OP_RX);
	t.d.common.op = LORA_RADIO_OP_TX;  // a transmit took over the reception
	CHECK(lora_radio_zc_recv_async(&t.dev, nullptr, nullptr) == 0);
	CHECK(t.d.common.op == LORA_RADIO_OP_TX && t.d.common.rx_cb == nullptr && chip.count("abort") == 0);
	CHECK(lora_radio_zc_recv_async(&t.dev, rx_cb_a, nullptr) == -EBUSY && t.unlocked());
}
TEST(zc_irq_note, "UNIT-SX126X-ZC-009", "Header latch, terminal reset and the duty-cycle restart count") {
	Radio r(LORA_RADIO_OP_RX);
	lora_radio_zc_irq_note(&r.dev, SX126X_IRQ_HEADER_VALID);
	CHECK(r.d.zc.rx_packet_active && r.d.zc.header_seen_at_ms == atomic_val_t(now_ms));
	lora_radio_zc_irq_note(&r.dev, SX126X_IRQ_HEADER_VALID | SX126X_IRQ_RX_DONE);
	CHECK(!r.d.zc.rx_packet_active && r.d.zc.header_seen_at_ms == 0);
	r.d.common.op = LORA_RADIO_OP_TX;
	lora_radio_zc_irq_note(&r.dev, SX126X_IRQ_HEADER_VALID);
	CHECK(!r.d.zc.rx_packet_active);
	lora_radio_zc_irq_note(&r.dev, SX126X_IRQ_RX_TX_TIMEOUT);
	CHECK(r.d.zc.dc_timeout_restarts == 0);
	r.d.common.op = LORA_RADIO_OP_RX_DUTY_CYCLE;
	lora_radio_zc_irq_note(&r.dev, SX126X_IRQ_RX_TX_TIMEOUT);
	CHECK(r.d.zc.dc_timeout_restarts == 1);
	r.d.zc.cad_rx_state = LORA_RADIO_ZC_CAD_RX_ARMED;
	lora_radio_zc_irq_note(&r.dev, SX126X_IRQ_PREAMBLE_DETECTED);
	lora_radio_zc_irq_note(&r.dev, SX126X_IRQ_CRC_ERR);
	CHECK(r.d.zc.cad_rx_state == LORA_RADIO_ZC_CAD_RX_PACKET && r.d.zc.dc_timeout_restarts == 1);
	// A radio whose header error proves a transmitter (LR11xx) resolves on it too.
	r.ops.irq_rx_proof |= SX126X_IRQ_HEADER_ERR;
	r.d.zc.cad_rx_state = LORA_RADIO_ZC_CAD_RX_ARMED;
	lora_radio_zc_irq_note(&r.dev, SX126X_IRQ_HEADER_ERR);
	CHECK(r.d.zc.cad_rx_state == LORA_RADIO_ZC_CAD_RX_PACKET);
}
TEST(zc_dc_watchdog, "UNIT-SX126X-ZC-010", "Two parked sightings re-arm the duty cycle; anything else waits") {
	Radio r(LORA_RADIO_OP_RX_DUTY_CYCLE);
	k_work *w = &r.d.dc_watchdog_work.work;
	chip.irq = SX126X_IRQ_PREAMBLE_DETECTED;
	zc_dc_watchdog_handler(w);
	CHECK(r.d.dc_watchdog_strikes == 1 && r.d.dc_watchdog_work.delay_ms == 250);
	zc_dc_watchdog_handler(w);
	CHECK(chip.count("rearm_dc") == 1 && r.d.zc.dc_timeout_restarts == 1);
	r.d.dc_watchdog_strikes = 0;
	chip.irq = SX126X_IRQ_PREAMBLE_DETECTED | SX126X_IRQ_HEADER_VALID;
	zc_dc_watchdog_handler(w);
	zc_dc_watchdog_handler(w);
	CHECK(chip.count("rearm_dc") == 1 && r.d.dc_watchdog_strikes == 0);
	chip.irq = SX126X_IRQ_PREAMBLE_DETECTED; chip.busy = true;
	zc_dc_watchdog_handler(w);
	zc_dc_watchdog_handler(w);
	CHECK(chip.count("rearm_dc") == 1 && chip.count("get_irq") == 4);
	r.d.common.op = LORA_RADIO_OP_RX;
	r.d.dc_watchdog_work.scheduled = false;
	zc_dc_watchdog_handler(w);
	CHECK(!r.d.dc_watchdog_work.scheduled && r.unlocked());
}

TEST(zc_cad_lbt_clear, "UNIT-SX126X-ZC-011", "CAD_LBT clear hands the radio to the transmit the chip started itself") {
	Radio r(LORA_RADIO_OP_RX_DUTY_CYCLE);
	r.lr20xxPolicy();
	r.cadVerdict(false);
	k_poll_signal sig{};
	uint8_t buf[4]{};
	CHECK(lora_radio_zc_send_async(&r.dev, buf, 4, &sig) == 0);
	CHECK(r.d.common.op == LORA_RADIO_OP_TX && r.d.common.tx_async_signal == &sig && r.d.common.waiter == nullptr);
	CHECK(chip.count("stop_dc") == 1 && chip.count("cad_tx_start") == 1);
	CHECK(chip.count("cad_start") == 0 && chip.count("tx_start") == 0 && chip.count("rearm_dc") == 0);
	CHECK(!r.d.zc.cad_tx && r.d.zc.cad_tx_signal == nullptr && r.d.zc.rx_resume == LORA_RADIO_OP_NONE);
	CHECK(r.unlocked());
	// TX_DONE in the same pass as the verdict ends the transmit at once
	Radio q(LORA_RADIO_OP_RX);
	q.lr20xxPolicy();
	q.cadVerdict(false, SX126X_IRQ_TX_DONE);
	CHECK(lora_radio_zc_send_async(&q.dev, buf, 4, &sig) == 0);
	CHECK(q.d.common.op == LORA_RADIO_OP_NONE && chip.count("idle") == 1 && chip.count("rearm_rx") == 0);
	CHECK(q.unlocked());
}
TEST(zc_cad_lbt_busy, "UNIT-SX126X-ZC-012", "CAD_LBT busy hands the radio back to the reception; no timeout transmits") {
	Radio r(LORA_RADIO_OP_RX_DUTY_CYCLE);
	r.lr20xxPolicy();
	r.cadVerdict(true);
	uint8_t buf[4]{};
	CHECK(lora_radio_zc_send_async(&r.dev, buf, 4, nullptr) == -EBUSY);
	CHECK(r.d.common.op == LORA_RADIO_OP_RX_DUTY_CYCLE && r.d.common.rx_cb == rx_cb_a);
	CHECK(chip.count("cad_tx_start") == 1 && chip.count("rearm_dc") == 1 && chip.count("tx_start") == 0);
	CHECK(!r.d.zc.cad_tx && r.d.zc.cad_tx_signal == nullptr && r.unlocked());
	// No verdict: the CAD (and any transmit it started) is stopped, the reception restored
	Radio q(LORA_RADIO_OP_RX);
	q.lr20xxPolicy();
	CHECK(lora_radio_zc_send_async(&q.dev, buf, 4, nullptr) == -ETIMEDOUT);
	CHECK(q.d.common.op == LORA_RADIO_OP_RX && chip.count("standby") == 1 && chip.count("rearm_rx") == 1);
	CHECK(!q.d.zc.cad_tx && q.unlocked());
}
TEST(zc_cad_lbt_too_long, "UNIT-SX126X-ZC-013", "A transmit CAD_LBT cannot carry takes the host CAD, then SetTx") {
	Radio r(LORA_RADIO_OP_RX);
	r.lr20xxPolicy();
	r.cadVerdict(false);
	k_poll_signal sig{};
	uint8_t buf[200]{};
	CHECK(lora_radio_zc_send_async(&r.dev, buf, 200, &sig) == 0);
	CHECK(chip.count("cad_tx_start") == 0 && chip.count("cad_start") == 1 && chip.count("tx_start") == 1);
	CHECK(r.d.common.op == LORA_RADIO_OP_TX && r.d.common.tx_async_signal == &sig && !r.d.zc.cad_tx);
	// A plain CAD never transmits, even on a CAD_LBT chip
	Radio q(LORA_RADIO_OP_RX);
	q.lr20xxPolicy();
	q.cadVerdict(false);
	bool in_rx = true;
	CHECK(zc_cad(&q.dev, K_MSEC(200), &in_rx) == 0 && !in_rx);
	CHECK(chip.count("cad_tx_start") == 0 && chip.count("cad_start") == 1 && q.d.common.op == LORA_RADIO_OP_NONE);
	CHECK(q.unlocked());
}
TEST(zc_tx_timeout, "UNIT-SX126X-ZC-014", "A transmit gives the radio twice its airtime plus 100 ms, as upstream's lora_radio does") {
	Radio r;
	r.d.lbt = false;
	chip.airtime_ms = 1315;
	uint8_t buf[51]{};
	CHECK(lora_radio_zc_send_async(&r.dev, buf, 51, nullptr) == 0);
	CHECK(chip.count("tx_start") == 1 && chip.tx_timeout_ms == 2 * 1315 + 100);
	CHECK(r.unlocked());
}
TEST(zc_tx_watchdog, "UNIT-SX126X-ZC-015", "A transmit whose end is never reported is given up before the adapter stops waiting") {
	uint8_t buf[4]{};
	// The adapter waits twice the airtime plus 1 s (LoRaRadio::txWaitBudgetMs())
	auto armed = [](const Radio &r) {
		const lora_radio_data &c = r.d.common;
		return c.op == LORA_RADIO_OP_TX && c.tx_watchdog.scheduled &&
		       c.tx_deadline == k_uptime_ticks() + int64_t(c.tx_watchdog.delay_ms) * 1000 &&
		       c.tx_watchdog.delay_ms > 2 * chip.airtime_ms + 100 &&
		       c.tx_watchdog.delay_ms < 2 * chip.airtime_ms + 1000;
	};
	{	// SetTx by the host
		Radio r(LORA_RADIO_OP_RX);
		chip.airtime_ms = 1315;
		r.cadVerdict(false);
		CHECK(lora_radio_zc_send_async(&r.dev, buf, 4, nullptr) == 0 && armed(r) && r.unlocked());
	}
	{	// CAD -> TX by the chip
		Radio r(LORA_RADIO_OP_RX);
		r.lr20xxPolicy();
		r.cadVerdict(false);
		CHECK(lora_radio_zc_send_async(&r.dev, buf, 4, nullptr) == 0 && armed(r) && r.unlocked());
	}
	{	// A busy channel transmits nothing
		Radio r(LORA_RADIO_OP_RX);
		r.cadVerdict(true);
		CHECK(lora_radio_zc_send_async(&r.dev, buf, 4, nullptr) == -EBUSY && !r.d.common.tx_watchdog.scheduled);
	}
	{	// Refused by the chip
		Radio r;
		r.d.lbt = false;
		chip.bus_error = -EIO;
		CHECK(lora_radio_zc_send_async(&r.dev, buf, 4, nullptr) == -EIO && !r.d.common.tx_watchdog.scheduled);
	}
}

// Fake environment for the ZephCore radio operation layer (lora_radio_zc.c) and the SX126x
// watchdog (sx126x_zc.c), compiled from the real sources by extract_sx126x_helpers.py. Include
// inside an anonymous namespace. lora_radio's operation state is a plain struct and its
// primitives are recorded fakes; the chip is an IRQ word, a BUSY line and a command log. A blocked
// caller's wait runs whatever the test queued as the interrupt work that ends it.
#pragma once
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>
#include <zephyr/drivers/lora/zc_lora_timing.h>

using atomic_val_t = long;
using atomic_t = atomic_val_t;
inline atomic_val_t atomic_get(const atomic_t *a) { return *a; }
inline void atomic_set(atomic_t *a, atomic_val_t v) { *a = v; }
inline void atomic_inc(atomic_t *a) { ++*a; }
inline bool atomic_cas(atomic_t *a, atomic_val_t old, atomic_val_t v) { if (*a != old) return false; *a = v; return true; }

struct k_timeout_t { int64_t ticks; };  // ticks are microseconds here
constexpr k_timeout_t K_NO_WAIT{0}, K_FOREVER{-1};
inline k_timeout_t K_MSEC(uint32_t ms) { return {int64_t(ms) * 1000}; }
inline bool K_TIMEOUT_EQ(k_timeout_t a, k_timeout_t b) { return a.ticks == b.ticks; }
inline uint32_t k_ticks_to_us_ceil32(int64_t t) { return uint32_t(t); }
#define CLAMP(v, lo, hi) ((v) < (lo) ? (lo) : (v) > (hi) ? (hi) : (v))
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#define CONTAINER_OF(ptr, type, field) ((type *)(((char *)(ptr)) - offsetof(type, field)))
template<typename... Args> void log_boundary(Args...) {}
#define LOG_DBG(...) log_boundary(__VA_ARGS__)
#define LOG_WRN(...) log_boundary(__VA_ARGS__)
#define LOG_ERR(...) log_boundary(__VA_ARGS__)

inline uint32_t now_ms = 5000;
inline uint32_t k_uptime_get_32() { return now_ms; }

struct k_mutex { int depth = 0; bool contended = false; unsigned locks = 0, unlocks = 0; };
inline int k_mutex_lock(k_mutex *m, k_timeout_t t)
{
	if (m->contended && t.ticks == 0) return -1;
	++m->depth; ++m->locks; return 0;
}
inline void k_mutex_unlock(k_mutex *m) { --m->depth; ++m->unlocks; }
struct k_sem { int count; };
inline void k_sem_give(k_sem *s) { ++s->count; }
inline std::function<void()> interrupt_work;  // what runs while a caller waits
inline int k_sem_take(k_sem *s, k_timeout_t)
{
	if (interrupt_work) { auto work = interrupt_work; interrupt_work = nullptr; work(); }
	if (s->count > 0) { --s->count; return 0; }
	return -EAGAIN;
}
struct k_work { int unused; };
struct k_work_delayable { k_work work; bool scheduled; uint32_t delay_ms; };
struct k_work_q { int unused; };
inline k_work_delayable *k_work_delayable_from_work(k_work *w) { return CONTAINER_OF(w, k_work_delayable, work); }
inline void k_work_schedule_for_queue(k_work_q *, k_work_delayable *d, k_timeout_t t)
{
	d->scheduled = true; d->delay_ms = uint32_t(t.ticks / 1000);
}
using k_ticks_t = int64_t;
inline k_timeout_t K_TICKS(k_ticks_t t) { return {t}; }
inline k_ticks_t k_ms_to_ticks_ceil64(uint32_t ms) { return k_ticks_t(ms) * 1000; }
inline k_ticks_t k_uptime_ticks() { return k_ticks_t(now_ms) * 1000; }
inline int k_work_reschedule(k_work_delayable *d, k_timeout_t t)
{
	d->scheduled = true; d->delay_ms = uint32_t(t.ticks / 1000);
	return 1;
}
struct k_poll_signal { int raised; };

enum lora_radio_op { LORA_RADIO_OP_NONE, LORA_RADIO_OP_CONFIG, LORA_RADIO_OP_TX, LORA_RADIO_OP_CW,
	LORA_RADIO_OP_RX, LORA_RADIO_OP_RX_DUTY_CYCLE, LORA_RADIO_OP_CAD };
struct device;
using lora_recv_cb = void (*)(const device *, uint8_t *, uint16_t, int16_t, int8_t, void *);
using lora_cad_cb = void (*)(const device *, bool, void *);
struct lora_radio_waiter { k_sem done; int status = 0; };
constexpr uint32_t LORA_RADIO_MAX_PAYLOAD_LEN = 255;
struct lora_radio_data {
	const device *dev;
	k_mutex lock;
	lora_radio_op op;
	bool configured;
	lora_radio_waiter *waiter;
	lora_recv_cb rx_cb;
	void *rx_cb_user_data;
	struct { uint32_t rx_us, sleep_us; } duty_cycle;
	k_poll_signal *tx_async_signal;
	k_work_delayable tx_watchdog;
	int64_t tx_deadline;
};

constexpr int LORA_RADIO_ZC_CAD_RX_IDLE = 0, LORA_RADIO_ZC_CAD_RX_ARMED = 1, LORA_RADIO_ZC_CAD_RX_PACKET = 2,
	LORA_RADIO_ZC_CAD_RX_TMOUT = 3, LORA_RADIO_ZC_CAD_RX_PREAMBLE = 4;
constexpr uint8_t LORA_RADIO_ZC_LBT_PRE_PREAMBLE = 1, LORA_RADIO_ZC_LBT_PRE_HEADER = 2,
	LORA_RADIO_ZC_LBT_PRE_HEADER_ERR = 4;

struct lora_radio_zc_ops {
	uint32_t irq_preamble, irq_header_valid, irq_header_err, irq_timeout, irq_cad_done, irq_cad_detected;
	uint32_t irq_terminal, irq_rx_proof, irq_gate;
	bool dc_no_poll, busy_when_contended;
	bool (*dc_asleep)(const device *);
	int (*irq_peek)(const device *, uint32_t *);
	int (*irq_clear)(const device *, uint32_t);
	bool (*lbt)(const device *);
	int (*cad_start)(const device *);
	int (*cad_tx_start)(const device *, const uint8_t *, uint32_t);
	int (*cad_stop)(const device *);
	int (*cad_rx_arm)(const device *);
	uint8_t (*cad_base_peak)(const device *);
	uint8_t (*cad_peak_min)();
	uint8_t (*cad_peak_max)();
	uint32_t (*cad_timeout_ms)(const device *);
	uint32_t (*preamble_grace_ms)(const device *);
	uint32_t (*max_payload_ms)(const device *);
};
struct lora_radio_zc {
	const lora_radio_zc_ops *ops;
	lora_radio_op rx_resume;
	bool rx_packet_active;
	atomic_t header_seen_at_ms, raw_header_seen_at_ms, preamble_seen_at_ms;
	atomic_t dc_timeout_restarts;
	lora_cad_cb cad_cb;
	void *cad_user_data;
	bool cad_exit_rx;
	atomic_t cad_rx_state, cad_rx_signal;
	int8_t cad_peak_offset;
	uint8_t cad_probe_peak;
	bool cad_tx;
	k_poll_signal *cad_tx_signal;
	atomic_t lbt_pre_flags, foreign_pre_ms, foreign_pre_count;
};
// The SX126x layout: common, then zc, then the watchdog the SX126x keeps itself
struct sx126x_data {
	lora_radio_data common;
	lora_radio_zc zc;
	bool lbt;
	k_work_delayable dc_watchdog_work;
	uint8_t dc_watchdog_strikes;
};
// dev->data is void * in C; this proxy converts to both views the code takes of it
struct DataPtr {
	sx126x_data *p;
	operator sx126x_data *() const { return p; }
	operator lora_radio_data *() const { return &p->common; }
	sx126x_data *operator->() const { return p; }
};
struct device { DataPtr data; };
#define LORA_RADIO_ZC(dev) (&(dev)->data->zc)

// SX126x interrupt bits (DS Table 13-29)
constexpr uint32_t SX126X_IRQ_TX_DONE = 1u << 0, SX126X_IRQ_RX_DONE = 1u << 1,
	SX126X_IRQ_PREAMBLE_DETECTED = 1u << 2, SX126X_IRQ_SYNC_WORD_VALID = 1u << 3,
	SX126X_IRQ_HEADER_VALID = 1u << 4, SX126X_IRQ_HEADER_ERR = 1u << 5, SX126X_IRQ_CRC_ERR = 1u << 6,
	SX126X_IRQ_CAD_DONE = 1u << 7, SX126X_IRQ_CAD_ACTIVITY_DETECTED = 1u << 8,
	SX126X_IRQ_RX_TX_TIMEOUT = 1u << 9;
constexpr uint32_t SX126X_DC_WATCHDOG_MIN_MS = 250;

// Everything the chip and lora_radio were asked to do, in order.
struct Chip {
	uint32_t irq = 0;
	bool busy = false;
	int bus_error = 0;
	uint32_t airtime_ms = 40;
	uint32_t tx_timeout_ms = 0;
	std::vector<std::string> log;
	void note(const std::string &s) { log.push_back(s); }
	int count(const std::string &s) const { int n = 0; for (auto &l : log) n += (l == s); return n; }
};
inline Chip chip;

inline int chip_irq_peek(const device *, uint32_t *s) { chip.note("get_irq"); *s = chip.irq; return chip.bus_error; }
inline int chip_irq_clear(const device *, uint32_t mask) { chip.note("clear_irq"); chip.irq &= ~mask; return 0; }
inline bool chip_dc_asleep(const device *) { return chip.busy; }
inline bool chip_lbt(const device *dev) { return dev->data->lbt; }
inline int chip_cad_start(const device *) { chip.note("cad_start"); return chip.bus_error; }
// CAD_LBT: a chip that transmits by itself on a clear channel; a long packet does not fit
inline int chip_cad_tx_start(const device *, const uint8_t *, uint32_t len)
{
	if (len > 100) return -ENOTSUP;
	chip.note("cad_tx_start");
	return chip.bus_error;
}
inline int chip_cad_stop(const device *) { chip.note("standby"); return 0; }
inline int chip_cad_rx_arm(const device *) { chip.note("set_rx_bounded"); return chip.bus_error; }
inline uint8_t chip_base_peak(const device *) { return 20; }
inline uint8_t chip_peak_min() { return 12; }
inline uint8_t chip_peak_max() { return 48; }
inline uint32_t chip_cad_timeout_ms(const device *) { return 200; }
inline uint32_t chip_grace_ms(const device *) { return 100; }
inline uint32_t chip_max_payload_ms(const device *) { return 500; }

// The SX126x's policy; tests switch to the LR11xx one (dc_no_poll, not busy when contended).
inline lora_radio_zc_ops sx126x_like_ops()
{
	lora_radio_zc_ops o{};
	o.irq_preamble = SX126X_IRQ_PREAMBLE_DETECTED;
	o.irq_header_valid = SX126X_IRQ_HEADER_VALID;
	o.irq_header_err = SX126X_IRQ_HEADER_ERR;
	o.irq_timeout = SX126X_IRQ_RX_TX_TIMEOUT;
	o.irq_cad_done = SX126X_IRQ_CAD_DONE;
	o.irq_cad_detected = SX126X_IRQ_CAD_ACTIVITY_DETECTED;
	o.irq_terminal = SX126X_IRQ_RX_DONE | SX126X_IRQ_CRC_ERR | SX126X_IRQ_RX_TX_TIMEOUT;
	o.irq_rx_proof = SX126X_IRQ_RX_DONE | SX126X_IRQ_CRC_ERR;
	o.irq_gate = SX126X_IRQ_PREAMBLE_DETECTED | SX126X_IRQ_SYNC_WORD_VALID | SX126X_IRQ_HEADER_VALID |
		     SX126X_IRQ_HEADER_ERR;
	o.dc_no_poll = false;
	o.busy_when_contended = true;
	o.dc_asleep = chip_dc_asleep;
	o.irq_peek = chip_irq_peek;
	o.irq_clear = chip_irq_clear;
	o.lbt = chip_lbt;
	o.cad_start = chip_cad_start;
	o.cad_stop = chip_cad_stop;
	o.cad_rx_arm = chip_cad_rx_arm;
	o.cad_base_peak = chip_base_peak;
	o.cad_peak_min = chip_peak_min;
	o.cad_peak_max = chip_peak_max;
	o.cad_timeout_ms = chip_cad_timeout_ms;
	o.preamble_grace_ms = chip_grace_ms;
	o.max_payload_ms = chip_max_payload_ms;
	return o;
}

struct lora_radio_ops {
	uint32_t irq_tx_done;
	int (*wake)(const device *);
	int (*stop)(const device *, lora_radio_op);
	int (*tx_check)(const device *, uint32_t);
	int (*tx_start)(const device *, const uint8_t *, uint32_t, uint32_t);
	uint32_t (*airtime)(const device *, uint32_t);
};
inline const lora_radio_ops fake_radio_ops = {
	SX126X_IRQ_TX_DONE,
	[](const device *) { chip.note("wake"); return 0; },
	[](const device *, lora_radio_op op) { chip.note(op == LORA_RADIO_OP_RX_DUTY_CYCLE ? "stop_dc" : "stop_rx"); return 0; },
	[](const device *, uint32_t) { return 0; },
	[](const device *, const uint8_t *, uint32_t, uint32_t timeout_ms) {
		chip.note("tx_start"); chip.tx_timeout_ms = timeout_ms; return chip.bus_error;
	},
	[](const device *, uint32_t) { return chip.airtime_ms; },
};
inline const lora_radio_ops *radio_ops(const device *) { return &fake_radio_ops; }

inline int lora_radio_op_begin(const device *dev, lora_radio_op op)
{
	if (dev->data->common.op != LORA_RADIO_OP_NONE) return -EBUSY;
	dev->data->common.op = op;
	return 0;
}
inline void lora_radio_op_end(const device *dev, int)
{
	lora_radio_data &c = dev->data->common;
	c.rx_cb = nullptr; c.rx_cb_user_data = nullptr; c.waiter = nullptr; c.tx_async_signal = nullptr;
	c.tx_watchdog.scheduled = false;
	chip.note("idle");
	c.op = LORA_RADIO_OP_NONE;
}
inline void lora_radio_op_abort(const device *dev, int status) { chip.note("abort"); lora_radio_op_end(dev, status); }
inline void lora_radio_register_waiter(lora_radio_data *d, lora_radio_waiter *w) { if (w) w->done.count = 0; d->waiter = w; }
inline void lora_radio_rx_restart(const device *dev)
{
	chip.note(dev->data->common.op == LORA_RADIO_OP_RX_DUTY_CYCLE ? "rearm_dc" : "rearm_rx");
	if (chip.bus_error) lora_radio_op_abort(dev, chip.bus_error);
}
inline int lora_radio_recv_async(const device *dev, lora_recv_cb cb, void *ud)
{
	int ret = lora_radio_op_begin(dev, LORA_RADIO_OP_RX);
	if (ret == 0) { chip.note("fresh_rx"); dev->data->common.rx_cb = cb; dev->data->common.rx_cb_user_data = ud; }
	return ret;
}
inline int lora_radio_recv_duty_cycle_async(const device *dev, k_timeout_t rx, k_timeout_t sleep, lora_recv_cb cb, void *ud)
{
	int ret = lora_radio_op_begin(dev, LORA_RADIO_OP_RX_DUTY_CYCLE);
	if (ret == 0) {
		chip.note("fresh_dc");
		dev->data->common.duty_cycle.rx_us = uint32_t(rx.ticks); dev->data->common.duty_cycle.sleep_us = uint32_t(sleep.ticks);
		dev->data->common.rx_cb = cb; dev->data->common.rx_cb_user_data = ud;
	}
	return ret;
}

// sx126x_zc.c's watchdog needs these SX126x calls
inline k_work_q work_q;
inline k_work_q *zc_work_q(const device *) { return &work_q; }
inline bool sx126x_hal_is_busy(const device *) { return chip.busy; }
inline int sx126x_get_irq_status(const device *, uint16_t *s) { chip.note("get_irq"); *s = uint16_t(chip.irq); return chip.bus_error; }
inline uint32_t sx126x_preamble_grace_ms(sx126x_data *) { return 100; }

#include "lora_radio_zc.inc"
#include "sx126x_zc.inc"

inline void rx_cb_a(const device *, uint8_t *, uint16_t, int16_t, int8_t, void *) {}
inline void rx_cb_b(const device *, uint8_t *, uint16_t, int16_t, int8_t, void *) {}

// One radio: SX126x policy, LBT on, optionally already in a reception
struct Radio {
	sx126x_data d{};
	device dev{{&d}};
	lora_radio_zc_ops ops = sx126x_like_ops();
	explicit Radio(lora_radio_op op = LORA_RADIO_OP_NONE)
	{
		chip = Chip{};
		interrupt_work = nullptr;
		d.common.dev = &dev;
		d.common.configured = true;
		d.zc.ops = &ops;
		d.lbt = true;
		if (op != LORA_RADIO_OP_NONE) {
			d.common.op = op;
			d.common.rx_cb = rx_cb_a;
			d.common.duty_cycle.rx_us = 10000; d.common.duty_cycle.sleep_us = 50000;
		}
	}
	Radio(const Radio &) = delete;
	// The LR11xx policy: no bus in a duty cycle, not busy when contended, no BUSY test
	void lr11xxPolicy() { ops.dc_no_poll = true; ops.busy_when_contended = false; ops.dc_asleep = nullptr; }
	// The LR20xx: the LR11xx policy, and CAD_LBT
	void lr20xxPolicy() { lr11xxPolicy(); ops.cad_tx_start = chip_cad_tx_start; }
	// The interrupt work for a CAD verdict, as lora_radio dispatches it
	void cadVerdict(bool detected, uint32_t also = 0)
	{
		interrupt_work = [this, detected, also] {
			lora_radio_zc_irq_other(&dev, SX126X_IRQ_CAD_DONE | (detected ? SX126X_IRQ_CAD_ACTIVITY_DETECTED : 0) |
							      also);
		};
	}
	bool unlocked() const { return d.common.lock.depth == 0; }
	bool lockBalanced() const { return d.common.lock.locks == d.common.lock.unlocks; }
};

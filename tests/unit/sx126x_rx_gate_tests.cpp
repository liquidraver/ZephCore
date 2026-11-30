#include "test.h"
#include <cstdint>

namespace {
// The generated include is sx126x_is_receiving() from patch 0003. The chip is modeled as an IRQ
// status word and a BUSY line; the driver lock, clock and atomics are plain fakes.
using atomic_val_t = long;
using atomic_t = atomic_val_t;
constexpr int K_NO_WAIT = 0;
enum { SX126X_STATE_RX = 1, SX126X_STATE_TX = 2 };
constexpr uint16_t SX126X_IRQ_PREAMBLE_DETECTED = 1u << 2, SX126X_IRQ_SYNC_WORD_VALID = 1u << 3,
	SX126X_IRQ_HEADER_VALID = 1u << 4, SX126X_IRQ_HEADER_ERR = 1u << 5;
struct k_mutex { bool contended = false; unsigned locks = 0, unlocks = 0; };
struct sx126x_data {
	bool rx_packet_active = false, rx_duty_cycle_enabled = false, busy = false;
	atomic_t state = SX126X_STATE_RX, header_seen_at_ms = 0, raw_header_seen_at_ms = 0;
	atomic_t preamble_seen_at_ms = 0, foreign_pre_ms = 0, foreign_pre_count = 0;
	k_mutex lock;
	uint16_t irq = 0;
	unsigned status_reads = 0, warnings = 0;
};
struct device { sx126x_data *data; };
uint32_t now_ms = 1000;
uint32_t k_uptime_get_32() { return now_ms; }
atomic_val_t atomic_get(const atomic_t *a) { return *a; }
void atomic_set(atomic_t *a, atomic_val_t v) { *a = v; }
void atomic_inc(atomic_t *a) { ++*a; }
int k_mutex_lock(k_mutex *m, int) { if (m->contended) return -1; ++m->locks; return 0; }
void k_mutex_unlock(k_mutex *m) { ++m->unlocks; }
uint32_t sx126x_max_payload_ms(sx126x_data *) { return 500; }
uint32_t sx126x_preamble_grace_ms(sx126x_data *) { return 100; }
bool sx126x_hal_is_busy(const device *dev) { return dev->data->busy; }
int sx126x_get_irq_status(const device *dev, uint16_t *s) { ++dev->data->status_reads; *s = dev->data->irq; return 0; }
int sx126x_clear_irq_status(const device *dev, uint16_t mask) { dev->data->irq &= uint16_t(~mask); return 0; }
void sx126x_cad_rx_note(sx126x_data *, uint16_t) {}
void sx126x_reset_rx_busy_signals(sx126x_data *d)
{
	d->rx_packet_active = false;
	d->header_seen_at_ms = d->raw_header_seen_at_ms = d->preamble_seen_at_ms = 0;
}
template<typename... Args> void log_boundary(Args...) {}
#define LOG_WRN(...) (++data->warnings, log_boundary(__VA_ARGS__))
#include "sx126x_rx_gate.inc"
#undef LOG_WRN

bool lockBalanced(const sx126x_data &d) { return d.lock.locks == d.lock.unlocks; }
} // namespace

TEST(sx126x_gate_dc_sleep, "UNIT-SX126X-GATE-001", "Duty-cycle sleep phase reports idle without a status read") {
	sx126x_data d; device dev{&d};
	d.rx_duty_cycle_enabled = true; d.busy = true; d.irq = SX126X_IRQ_PREAMBLE_DETECTED;
	CHECK(!sx126x_is_receiving(&dev));
	CHECK(d.status_reads == 0 && d.lock.locks == 1 && lockBalanced(d));
	CHECK(d.irq == SX126X_IRQ_PREAMBLE_DETECTED && d.preamble_seen_at_ms == 0);
}
TEST(sx126x_gate_busy_outside_dc, "UNIT-SX126X-GATE-002", "BUSY outside the duty-cycle RX sleep still reads the status") {
	for (bool dc : {false, true}) {
		sx126x_data d; device dev{&d};
		d.rx_duty_cycle_enabled = dc; d.busy = true; d.irq = SX126X_IRQ_PREAMBLE_DETECTED;
		if (dc) d.state = SX126X_STATE_TX;
		CHECK(sx126x_is_receiving(&dev));
		CHECK(d.status_reads == 1 && lockBalanced(d) && d.preamble_seen_at_ms == atomic_val_t(now_ms));
	}
}
TEST(sx126x_gate_dc_reception, "UNIT-SX126X-GATE-003", "Latch, contention and preamble grace still hold in duty cycle") {
	sx126x_data d; device dev{&d};
	d.rx_duty_cycle_enabled = true; d.busy = true;
	d.rx_packet_active = true; d.header_seen_at_ms = now_ms - 10;
	CHECK(sx126x_is_receiving(&dev) && d.lock.locks == 0 && d.status_reads == 0);
	d.rx_packet_active = false; d.header_seen_at_ms = 0;
	d.lock.contended = true;
	CHECK(sx126x_is_receiving(&dev) && d.status_reads == 0);
	d.lock.contended = false; d.busy = false; d.irq = SX126X_IRQ_PREAMBLE_DETECTED;
	CHECK(sx126x_is_receiving(&dev) && d.preamble_seen_at_ms == atomic_val_t(now_ms));
	now_ms += 50;
	CHECK(sx126x_is_receiving(&dev));
	now_ms += 60;
	CHECK(!sx126x_is_receiving(&dev) && d.foreign_pre_count == 1 && d.irq == 0);
	CHECK(d.status_reads == 3 && lockBalanced(d));
}

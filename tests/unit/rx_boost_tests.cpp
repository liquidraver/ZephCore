// The RX gain setting of the SX126x and LR11xx drivers: applied at once during a
// reception, else at the next RX entry, on and off alike.
#include "test.h"
#include <cstdint>
#include <vector>

#define K_FOREVER 0
#define LOG_DBG(...) (void)0
#define k_mutex_lock(lock, timeout) (++*(lock))
#define k_mutex_unlock(lock) (--*(lock))

namespace {
enum lora_radio_op { LORA_RADIO_OP_NONE, LORA_RADIO_OP_TX, LORA_RADIO_OP_RX, LORA_RADIO_OP_RX_DUTY_CYCLE };
struct common_data { int lock = 0; lora_radio_op op = LORA_RADIO_OP_NONE; };
}

namespace sx126x {
struct sx126x_data { common_data common; bool rx_boost_enabled = true; std::vector<bool> writes; };
struct device { sx126x_data *data; };
int sx126x_set_rx_gain(const device *dev, bool boosted)
{
	CHECK(dev->data->common.lock == 1);
	dev->data->writes.push_back(boosted);
	return 0;
}
#include "sx126x_rx_boost.inc"
}

namespace lr11xx {
struct lr11xx_config {};
struct lr11xx_data {
	common_data common;
	bool rx_boost_enabled = false, rx_boost_applied = false;
	bool hal_ctx = false;      // the chip's setting
	unsigned restarts = 0;
};
struct device { lr11xx_data *data; const lr11xx_config *config; };
#define LR11XX_SYSTEM_IRQ_ALL_MASK 0
void lr11xx_wake(const device *) {}
void lr11xx_standby(lr11xx_data *) {}
void lr11xx_system_clear_irq_status(bool *, int) {}
void lr11xx_apply_modem_config(lr11xx_data *, const lr11xx_config *, bool) {}
void lr11xx_radio_cfg_rx_boosted(bool *chip, bool on) { *chip = on; }
void lora_radio_rx_restart(const device *dev) { ++dev->data->restarts; }
#include "lr11xx_rx_boost.inc"
}

TEST(rx_boost_sx126x, "UNIT-RXGAIN-001", "SX126x: the gain is written during a reception, and only kept for the next one otherwise") {
	for (auto op : {LORA_RADIO_OP_NONE, LORA_RADIO_OP_TX, LORA_RADIO_OP_RX, LORA_RADIO_OP_RX_DUTY_CYCLE}) {
		sx126x::sx126x_data d; d.common.op = op;
		sx126x::device dev{&d};
		sx126x::sx126x_set_rx_boost(&dev, false);
		CHECK(!d.rx_boost_enabled && d.common.lock == 0);
		CHECK(d.writes.size() == (op >= LORA_RADIO_OP_RX ? 1u : 0u));
	}
}

TEST(rx_boost_lr11xx, "UNIT-RXGAIN-002", "LR11xx: a change while not receiving reaches the chip at the next RX entry, off as well as on") {
	lr11xx::lr11xx_data d; lr11xx::lr11xx_config cfg;
	lr11xx::device dev{&d, &cfg};
	for (bool on : {true, false, true}) {
		d.common.op = LORA_RADIO_OP_TX;
		lr11xx::lr11xx_set_rx_boost(&dev, on);
		CHECK(d.hal_ctx == !on);
		lr11xx::lr11xx_rx_prepare(&dev);
		CHECK(d.hal_ctx == on);
	}
	d.common.op = LORA_RADIO_OP_RX_DUTY_CYCLE;
	lr11xx::lr11xx_set_rx_boost(&dev, false);
	CHECK(!d.hal_ctx && d.restarts == 1 && d.common.lock == 0);
	d.hal_ctx = d.rx_boost_applied = false;      // a chip reset, boost wanted again
	d.common.op = LORA_RADIO_OP_NONE;
	lr11xx::lr11xx_set_rx_boost(&dev, true);
	lr11xx::lr11xx_rx_prepare(&dev);
	CHECK(d.hal_ctx);
}

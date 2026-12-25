#include "test.h"
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace {
// sx126x_stop() from the driver patch. The chip is a mode, a BUSY line and a command log; it can
// lose standby commands, as the SX1262 does when one meets its duty cycle falling asleep.
enum lora_radio_op { LORA_RADIO_OP_NONE, LORA_RADIO_OP_TX, LORA_RADIO_OP_RX, LORA_RADIO_OP_RX_DUTY_CYCLE, LORA_RADIO_OP_CAD };
struct sx126x_data { bool gdfu_link; struct { lora_radio_op op; } common; };
struct device { sx126x_data *data; };
#define SX126X_STANDBY_RC 0x00
#define SX126X_STANDBY_XOSC 0x01
#define SX126X_CMD_GET_STATUS 0xC0
#define SX126X_STATUS_CHIP_MODE_MASK 0x70
#define SX126X_CHIP_MODE_STBY_RC 0x02
#define FIELD_GET(mask, value) (((value) & (mask)) / ((mask) & ~((mask) - 1)))

struct Chip {
	uint8_t mode = 5;  // RX
	bool busy = false;
	int lose = 0;             // standby commands still to be lost
	bool asleep_after_loss = false;
	int standby_error = 0;
	uint8_t standby_mode = 0xFF;  // the last one asked for
	std::vector<std::string> log;
} chip;

bool sx126x_hal_is_busy(const device *) { return chip.busy; }
int sx126x_hal_wakeup(const device *) { chip.log.push_back("wake"); chip.busy = false; return 0; }
int sx126x_set_standby(const device *, uint8_t mode)
{
	chip.standby_mode = mode;
	chip.log.push_back("standby");
	if (chip.standby_error) return chip.standby_error;
	if (chip.lose > 0) { --chip.lose; chip.busy = chip.asleep_after_loss; return 0; }
	chip.mode = SX126X_CHIP_MODE_STBY_RC;
	return 0;
}
int sx126x_hal_read_cmd(const device *, uint8_t opcode, uint8_t *data, size_t len)
{
	CHECK(opcode == SX126X_CMD_GET_STATUS && len == 1);
	chip.log.push_back("status");
	data[0] = uint8_t(0x80 | (chip.mode << 4) | (2 << 1));  // reserved bit and command status set
	return 0;
}
#include "sx126x_stop.inc"

using Log = std::vector<std::string>;
sx126x_data data;
device dev{&data};
} // namespace

TEST(sx126x_stop_plain, "UNIT-SX126X-STOP-001", "Outside a duty cycle a stop is one standby") {
	for (auto op : {LORA_RADIO_OP_RX, LORA_RADIO_OP_TX}) {
		chip = Chip{};
		CHECK(sx126x_stop(&dev, op) == 0 && chip.log == Log({"standby"}));
	}
}
TEST(sx126x_stop_dc, "UNIT-SX126X-STOP-002", "A duty cycle is stopped once, woken first when asleep") {
	chip = Chip{};
	CHECK(sx126x_stop(&dev, LORA_RADIO_OP_RX_DUTY_CYCLE) == 0);
	CHECK(chip.log == Log({"standby", "status"}));
	chip = Chip{}; chip.busy = true;
	CHECK(sx126x_stop(&dev, LORA_RADIO_OP_RX_DUTY_CYCLE) == 0);
	CHECK(chip.log == Log({"wake", "standby", "status"}));
}
TEST(sx126x_stop_dc_lost, "UNIT-SX126X-STOP-003", "A standby lost as the duty cycle falls asleep is sent again") {
	for (bool asleep : {false, true}) {
		chip = Chip{}; chip.lose = 1; chip.asleep_after_loss = asleep;
		CHECK(sx126x_stop(&dev, LORA_RADIO_OP_RX_DUTY_CYCLE) == 0);
		CHECK(chip.mode == SX126X_CHIP_MODE_STBY_RC);
		CHECK(chip.log == (asleep ? Log({"standby", "wake", "standby", "status"})
					  : Log({"standby", "status", "standby", "status"})));
	}
}
TEST(sx126x_stop_bounded, "UNIT-SX126X-STOP-004", "The repeat is bounded and a bus error is returned") {
	chip = Chip{}; chip.lose = 100;
	(void)sx126x_stop(&dev, LORA_RADIO_OP_RX_DUTY_CYCLE);
	CHECK(chip.lose == 98);
	chip = Chip{}; chip.standby_error = -ETIMEDOUT;
	CHECK(sx126x_stop(&dev, LORA_RADIO_OP_RX_DUTY_CYCLE) == -ETIMEDOUT && chip.log == Log({"standby"}));
}
TEST(sx126x_stop_gdfu, "UNIT-SX126X-STOP-005", "The GDFU link stops with the oscillator running, others on RC") {
	for (bool gdfu : {false, true}) {
		chip = Chip{}; data.gdfu_link = gdfu; data.common.op = LORA_RADIO_OP_RX;
		CHECK(sx126x_stop(&dev, LORA_RADIO_OP_RX) == 0);
		CHECK(chip.standby_mode == (gdfu ? SX126X_STANDBY_XOSC : SX126X_STANDBY_RC));
	}
	data.gdfu_link = false;
}
TEST(sx126x_stop_handover, "UNIT-SX126X-STOP-006", "A CAD or a transmit taking over a reception keeps the oscillator on; a stop for its own sake does not") {
	for (auto next : {LORA_RADIO_OP_CAD, LORA_RADIO_OP_TX, LORA_RADIO_OP_RX}) {
		chip = Chip{}; data.common.op = next;
		CHECK(sx126x_stop(&dev, LORA_RADIO_OP_RX) == 0);
		CHECK(chip.standby_mode == (next == LORA_RADIO_OP_RX ? SX126X_STANDBY_RC : SX126X_STANDBY_XOSC));
	}
}

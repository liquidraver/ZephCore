#include "test.h"
#include <cerrno>
#include <cstdint>
#include <string>

namespace {
// lora_radio_op_abort() from the driver patch. The chip is one interrupt word.
enum lora_radio_op { LORA_RADIO_OP_NONE, LORA_RADIO_OP_TX, LORA_RADIO_OP_RX };
struct device;
struct lora_radio_ops {
	uint32_t irq_tx_done;
	int (*stop)(const device *dev, lora_radio_op op);
	int (*irq_get)(const device *dev, uint32_t *irq);
};
struct lora_radio_config { const lora_radio_ops *ops; };
struct lora_radio_data { lora_radio_op op; bool irq_stale; };
struct device { const lora_radio_config *config; lora_radio_data *data; };

constexpr uint32_t TX_DONE = 0x01, OTHER = 0x40;
uint32_t pending;
int read_error, ended_with;
std::string order;

const lora_radio_ops ops{TX_DONE,
	[](const device *, lora_radio_op) { order += "stop "; return 0; },
	[](const device *, uint32_t *irq) { order += "irq "; if (read_error == 0) *irq = pending; return read_error; }};
const lora_radio_config config{&ops};
void lora_radio_op_end(const device *dev, int status)
{
	order += "end"; ended_with = status; dev->data->op = LORA_RADIO_OP_NONE;
}
#include "lora_radio_abort.inc"

int aborted(lora_radio_op op, uint32_t irq, int error = 0)
{
	lora_radio_data data{op, false};
	device dev{&config, &data};
	pending = irq; read_error = error; order.clear();
	lora_radio_op_abort(&dev, -ETIMEDOUT);
	CHECK(order == "stop irq end" && data.irq_stale == (error < 0));
	return ended_with;
}
} // namespace

TEST(lora_abort_tx, "UNIT-LORA-ABORT-001", "An abandoned transmit is a success only when its TX done is pending") {
	CHECK(aborted(LORA_RADIO_OP_TX, TX_DONE) == 0);
	CHECK(aborted(LORA_RADIO_OP_TX, TX_DONE | OTHER) == 0);
	CHECK(aborted(LORA_RADIO_OP_TX, 0) == -ETIMEDOUT);
	CHECK(aborted(LORA_RADIO_OP_TX, OTHER) == -ETIMEDOUT);
	CHECK(aborted(LORA_RADIO_OP_TX, TX_DONE, -EIO) == -ETIMEDOUT);  // flags not read: unknown
	CHECK(aborted(LORA_RADIO_OP_RX, TX_DONE) == -ETIMEDOUT);
}

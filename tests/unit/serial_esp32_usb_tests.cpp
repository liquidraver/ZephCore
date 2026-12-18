#include "test.h"

namespace {
// serial_esp32_usb_irq_rx_enable() from patch 0023, against a fake FIFO and
// interrupt mask.
constexpr unsigned USB_SERIAL_JTAG_INTR_SERIAL_OUT_RECV_PKT = 1u << 2;

struct AnyData {  // void * as C converts it
	void *p;
	template <class T> operator T *() const { return static_cast<T *>(p); }
};
struct device { AnyData data; };
typedef void (*uart_irq_callback_user_data_t)(const struct device *dev, void *user_data);
struct serial_esp32_usb_data {
	uart_irq_callback_user_data_t irq_cb;
	void *irq_cb_data;
};

unsigned raw, enabled, fifo, locked, calls;

void usb_serial_jtag_ll_clr_intsts_mask(unsigned mask) { raw &= ~mask; }
void usb_serial_jtag_ll_ena_intr_mask(unsigned mask) { enabled |= mask; }
bool usb_serial_jtag_ll_rxfifo_data_available() { return fifo != 0; }
unsigned irq_lock() { return locked++; }
void irq_unlock(unsigned key) { locked = key; }

#include "serial_esp32_usb.inc"

void packet(unsigned bytes)
{
	fifo = bytes;
	raw |= USB_SERIAL_JTAG_INTR_SERIAL_OUT_RECV_PKT;
}

void reset(unsigned bytes)
{
	raw = enabled = fifo = locked = calls = 0;
	if (bytes) packet(bytes);
}

void drain(const struct device *, void *user_data)
{
	++calls;
	CHECK(locked == 1);
	*static_cast<unsigned *>(user_data) += fifo;
	fifo = 0;
}

void pause_rx(const struct device *, void *)
{
	++calls;
	enabled &= ~USB_SERIAL_JTAG_INTR_SERIAL_OUT_RECV_PKT;
}
} // namespace

TEST(esp32_usb_rx_waiting, "UNIT-ESPUSB-001", "Enabling RX delivers a packet that arrived before, with interrupts locked") {
	unsigned received = 0;
	serial_esp32_usb_data data = {drain, &received};
	device dev = {{&data}};

	reset(5);
	serial_esp32_usb_irq_rx_enable(&dev);
	CHECK(received == 5);
	CHECK(locked == 0);
	CHECK(enabled == USB_SERIAL_JTAG_INTR_SERIAL_OUT_RECV_PKT);
}

TEST(esp32_usb_rx_idle, "UNIT-ESPUSB-002", "Nothing waiting, or no callback set: only the interrupt is enabled") {
	unsigned received = 0;
	serial_esp32_usb_data data = {drain, &received};
	device dev = {{&data}};

	reset(0);
	serial_esp32_usb_irq_rx_enable(&dev);
	CHECK(calls == 0);
	CHECK(enabled == USB_SERIAL_JTAG_INTR_SERIAL_OUT_RECV_PKT);

	data.irq_cb = nullptr;
	reset(5);
	serial_esp32_usb_irq_rx_enable(&dev);
	CHECK(fifo == 5);
	CHECK(enabled == USB_SERIAL_JTAG_INTR_SERIAL_OUT_RECV_PKT);
}

TEST(esp32_usb_rx_paused, "UNIT-ESPUSB-003", "A callback that turns RX off again (its buffer is full) leaves it off") {
	serial_esp32_usb_data data = {pause_rx, nullptr};
	device dev = {{&data}};

	reset(5);
	serial_esp32_usb_irq_rx_enable(&dev);
	CHECK(calls == 1);
	CHECK(enabled == 0);
	CHECK(fifo == 5);
}

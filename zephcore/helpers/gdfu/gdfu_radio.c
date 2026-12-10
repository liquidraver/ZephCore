/*
 * SPDX-License-Identifier: MIT
 * GDFU GFSK radio for the proxy. Port of the GDFU bootloader SX1262 HAL
 * (MIT, Copyright (c) 2026 Joao Brazio; see LICENSE-GDFU-MIT.txt) to Zephyr
 * SPI/GPIO, with the pins, RF switch and TCXO taken from DT_ALIAS(lora0).
 */
#include "gdfu_radio.h"

#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/spi.h>

#define LORA_NODE DT_ALIAS(lora0)

#if !DT_NODE_HAS_COMPAT(LORA_NODE, semtech_sx1262) && \
	!DT_NODE_HAS_COMPAT(LORA_NODE, semtech_sx1268)
#error "GDFU proxy: lora0 must be an SX1262 or SX1268"
#endif

#define SX_SET_STANDBY              0x80
#define SX_SET_TX                   0x83
#define SX_SET_RX                   0x82
#define SX_SET_RF_FREQUENCY         0x86
#define SX_CALIBRATE                0x89
#define SX_CALIBRATE_IMAGE          0x98
#define SX_SET_PACKET_TYPE          0x8A
#define SX_SET_TX_PARAMS            0x8E
#define SX_SET_MODULATION_PARAMS    0x8B
#define SX_SET_PACKET_PARAMS        0x8C
#define SX_SET_BUFFER_BASE_ADDRESS  0x8F
#define SX_SET_DIO_IRQ_PARAMS       0x08
#define SX_CLEAR_IRQ_STATUS         0x02
#define SX_SET_DIO2_AS_RF_SWITCH    0x9D
#define SX_SET_DIO3_AS_TCXO         0x97
#define SX_SET_PA_CONFIG            0x95
#define SX_WRITE_BUFFER             0x0E
#define SX_READ_BUFFER              0x1E
#define SX_WRITE_REGISTER           0x0D
#define SX_READ_REGISTER            0x1D
#define SX_GET_RX_BUFFER_STATUS     0x13
#define SX_GET_PACKET_STATUS        0x14

/* GDFU GFSK, all profiles: 80 kbit/s, +-28 kHz, BT 0.5, RX BW 187.2 kHz,
 * 32-bit preamble, 16-bit detector, sync 0x13 0x37, variable length,
 * 2-byte CRC, whitening on. */
#define GDFU_BITRATE_BPS   80000u
#define GDFU_DEVIATION_HZ  28000u

static const struct spi_dt_spec spi =
	SPI_DT_SPEC_GET(LORA_NODE, SPI_WORD_SET(8) | SPI_TRANSFER_MSB | SPI_OP_MODE_MASTER);
static const struct gpio_dt_spec reset = GPIO_DT_SPEC_GET(LORA_NODE, reset_gpios);
static const struct gpio_dt_spec busy = GPIO_DT_SPEC_GET(LORA_NODE, busy_gpios);
static const struct gpio_dt_spec dio1 = GPIO_DT_SPEC_GET(LORA_NODE, dio1_gpios);
static const struct gpio_dt_spec rxen = GPIO_DT_SPEC_GET_OR(LORA_NODE, rx_enable_gpios, {0});
static const struct gpio_dt_spec txen = GPIO_DT_SPEC_GET_OR(LORA_NODE, tx_enable_gpios, {0});
static const struct gpio_dt_spec ant = GPIO_DT_SPEC_GET_OR(LORA_NODE, antenna_enable_gpios, {0});

static uint8_t cur_profile = 1;

uint32_t gdfu_radio_profile_freq(uint8_t profile)
{
	switch (profile) {
	case 2: return 864100000u;
	case 3: return 915000000u;
	default: return 433175000u;
	}
}

static bool wait_busy(uint32_t timeout_us)
{
	while (gpio_pin_get_dt(&busy) > 0) {
		if (timeout_us == 0) {
			return false;
		}
		k_busy_wait(1);
		timeout_us--;
	}
	return true;
}

static bool cmd_write(const uint8_t *cmd, size_t len)
{
	if (!wait_busy(10000)) {
		return false;
	}
	const struct spi_buf b = { .buf = (void *)cmd, .len = len };
	const struct spi_buf_set tx = { .buffers = &b, .count = 1 };
	return spi_write_dt(&spi, &tx) == 0;
}

/* SX126x read: opcode (+ params), then the status byte, then data.
 * rbuf[0] is the status. */
static bool cmd_read(const uint8_t *wbuf, size_t wlen, uint8_t *rbuf, size_t rlen)
{
	static const uint8_t nop[256];   /* NOP (0x00) bytes clocked out while reading */

	if (rlen > sizeof(nop) || !wait_busy(10000)) {
		return false;
	}
	const struct spi_buf txb[2] = {
		{ .buf = (void *)wbuf, .len = wlen },
		{ .buf = (void *)nop, .len = rlen },
	};
	const struct spi_buf rxb[2] = {
		{ .buf = NULL, .len = wlen },
		{ .buf = rbuf, .len = rlen },
	};
	const struct spi_buf_set tx = { .buffers = txb, .count = 2 };
	const struct spi_buf_set rx = { .buffers = rxb, .count = 2 };
	return spi_transceive_dt(&spi, &tx, &rx) == 0;
}

static void front_end_rx(bool on)
{
	if (rxen.port) {
		gpio_pin_set_dt(&rxen, on ? 1 : 0);
	}
	if (txen.port) {
		gpio_pin_set_dt(&txen, on ? 0 : 1);
	}
}

bool gdfu_radio_begin(uint8_t profile, uint8_t tx_dbm)
{
	cur_profile = (profile >= 1 && profile <= 3) ? profile : 1;

	if (!spi_is_ready_dt(&spi)) {
		return false;
	}
	/* The LoRa driver owns DIO1's interrupt; it must not see our IRQs. */
	gpio_pin_interrupt_configure_dt(&dio1, GPIO_INT_DISABLE);
	gpio_pin_configure_dt(&dio1, GPIO_INPUT);
	gpio_pin_configure_dt(&busy, GPIO_INPUT);
	gpio_pin_configure_dt(&reset, GPIO_OUTPUT_INACTIVE);
	if (rxen.port) {
		gpio_pin_configure_dt(&rxen, GPIO_OUTPUT_INACTIVE);
	}
	if (txen.port) {
		gpio_pin_configure_dt(&txen, GPIO_OUTPUT_INACTIVE);
	}
	if (ant.port) {
		gpio_pin_configure_dt(&ant, GPIO_OUTPUT_ACTIVE);
	}

	gpio_pin_set_dt(&reset, 1);
	k_msleep(2);
	gpio_pin_set_dt(&reset, 0);
	k_msleep(15);

	const uint8_t standby[2] = { SX_SET_STANDBY, 0x00 };
	if (!cmd_write(standby, sizeof(standby))) {
		return false;
	}

#if DT_NODE_HAS_PROP(LORA_NODE, dio3_tcxo_voltage)
	{
		uint32_t const t = DT_PROP_OR(LORA_NODE, tcxo_power_startup_delay_ms, 5) * 64u;
		const uint8_t tcxo[5] = { SX_SET_DIO3_AS_TCXO,
					  DT_PROP(LORA_NODE, dio3_tcxo_voltage),
					  (uint8_t)(t >> 16), (uint8_t)(t >> 8), (uint8_t)t };
		if (!cmd_write(tcxo, sizeof(tcxo))) {
			return false;
		}
	}
#endif
#if DT_PROP(LORA_NODE, dio2_tx_enable)
	{
		const uint8_t rfsw[2] = { SX_SET_DIO2_AS_RF_SWITCH, 0x01 };
		if (!cmd_write(rfsw, sizeof(rfsw))) {
			return false;
		}
	}
#endif

	const uint8_t cal[2] = { SX_CALIBRATE, 0x7F };
	cmd_write(cal, sizeof(cal));
	k_msleep(5);

	uint32_t const freq = gdfu_radio_profile_freq(cur_profile);
	uint8_t cimg[3] = { SX_CALIBRATE_IMAGE, 0x6B, 0x6F };   /* 430-440 MHz */
	if (freq > 900000000u) {
		cimg[1] = 0xE1; cimg[2] = 0xE9;                 /* 902-928 MHz */
	} else if (freq > 800000000u) {
		cimg[1] = 0xD7; cimg[2] = 0xDB;                 /* 863-870 MHz */
	}
	cmd_write(cimg, sizeof(cimg));
	k_msleep(5);

	const uint8_t pkt_type[2] = { SX_SET_PACKET_TYPE, 0x00 };   /* GFSK */
	if (!cmd_write(pkt_type, sizeof(pkt_type))) {
		return false;
	}

	uint32_t const rf = (uint32_t)(((uint64_t)freq << 25) / 32000000ULL);
	const uint8_t freq_cmd[5] = { SX_SET_RF_FREQUENCY, (uint8_t)(rf >> 24),
				      (uint8_t)(rf >> 16), (uint8_t)(rf >> 8), (uint8_t)rf };
	if (!cmd_write(freq_cmd, sizeof(freq_cmd))) {
		return false;
	}

	const uint8_t pa[5] = { SX_SET_PA_CONFIG, 0x04, 0x07, 0x00, 0x01 };
	if (!cmd_write(pa, sizeof(pa))) {
		return false;
	}
	if (!gdfu_radio_set_tx_power(tx_dbm)) {
		return false;
	}

	uint32_t const br = (32u * 32000000u) / GDFU_BITRATE_BPS;
	uint32_t const fdev = (uint32_t)(((uint64_t)GDFU_DEVIATION_HZ << 25) / 32000000u);
	const uint8_t mod[9] = { SX_SET_MODULATION_PARAMS,
				 (uint8_t)(br >> 16), (uint8_t)(br >> 8), (uint8_t)br,
				 0x09,   /* Gaussian BT 0.5 */
				 0x12,   /* RX BW 187.2 kHz */
				 (uint8_t)(fdev >> 16), (uint8_t)(fdev >> 8), (uint8_t)fdev };
	if (!cmd_write(mod, sizeof(mod))) {
		return false;
	}

	const uint8_t pkt[10] = { SX_SET_PACKET_PARAMS, 0x00, 0x20, 0x05, 0x10, 0x00, 0x01,
				  0xFF, 0x02, 0x01 };
	if (!cmd_write(pkt, sizeof(pkt))) {
		return false;
	}

	const uint8_t sync[6] = { SX_WRITE_REGISTER, 0x06, 0xC0, 0x13, 0x37, 0x00 };
	if (!cmd_write(sync, sizeof(sync))) {
		return false;
	}

	{	/* SX126x datasheet 15.1: GFSK TX modulation, set bit 2 of 0x0889 */
		const uint8_t rd[3] = { SX_READ_REGISTER, 0x08, 0x89 };
		uint8_t rsp[2] = { 0 };
		cmd_read(rd, sizeof(rd), rsp, sizeof(rsp));
		const uint8_t wr[4] = { SX_WRITE_REGISTER, 0x08, 0x89, (uint8_t)(rsp[1] | 0x04) };
		cmd_write(wr, sizeof(wr));
	}
	{	/* RX boosted gain */
		const uint8_t wr[4] = { SX_WRITE_REGISTER, 0x08, 0xAC, 0x96 };
		cmd_write(wr, sizeof(wr));
	}

	const uint8_t base[3] = { SX_SET_BUFFER_BASE_ADDRESS, 0x00, 0x00 };
	if (!cmd_write(base, sizeof(base))) {
		return false;
	}

	/* TxDone | RxDone | CrcErr | Timeout on DIO1 */
	const uint8_t irq[9] = { SX_SET_DIO_IRQ_PARAMS, 0x02, 0x43, 0x02, 0x43,
				 0x00, 0x00, 0x00, 0x00 };
	return cmd_write(irq, sizeof(irq));
}

bool gdfu_radio_set_tx_power(uint8_t dbm)
{
	if (dbm < 10 || dbm > 22) {
		return false;
	}
	const uint8_t tx[3] = { SX_SET_TX_PARAMS, dbm, 0x04 };
	return cmd_write(tx, sizeof(tx));
}

void gdfu_radio_standby(void)
{
	front_end_rx(false);
	const uint8_t standby[2] = { SX_SET_STANDBY, 0x00 };
	cmd_write(standby, sizeof(standby));
}

bool gdfu_radio_send(const uint8_t *buf, size_t len, uint32_t timeout_ms)
{
	static uint8_t tx_buf[258];

	if (len > 255) {
		return false;
	}
	const uint8_t standby[2] = { SX_SET_STANDBY, 0x00 };
	cmd_write(standby, sizeof(standby));

	const uint8_t pkt[10] = { SX_SET_PACKET_PARAMS, 0x00, 0x20, 0x05, 0x10, 0x00, 0x01,
				  (uint8_t)len, 0x02, 0x01 };
	cmd_write(pkt, sizeof(pkt));

	const uint8_t clr[3] = { SX_CLEAR_IRQ_STATUS, 0xFF, 0xFF };
	cmd_write(clr, sizeof(clr));

	tx_buf[0] = SX_WRITE_BUFFER;
	tx_buf[1] = 0x00;
	memcpy(&tx_buf[2], buf, len);
	if (!cmd_write(tx_buf, len + 2)) {
		return false;
	}

	front_end_rx(false);
	const uint8_t tx_cmd[4] = { SX_SET_TX, 0x00, 0x00, 0x00 };
	if (!cmd_write(tx_cmd, sizeof(tx_cmd))) {
		return false;
	}

	int64_t const t0 = k_uptime_get();
	while (k_uptime_get() - t0 < timeout_ms) {
		if (gpio_pin_get_dt(&dio1) > 0) {
			cmd_write(clr, sizeof(clr));
			cmd_write(standby, sizeof(standby));
			return true;
		}
		k_msleep(1);
	}
	cmd_write(standby, sizeof(standby));
	return false;
}

bool gdfu_radio_recv(uint8_t *buf, size_t cap, size_t *out_len, int8_t *rssi,
		     uint32_t timeout_ms)
{
	static uint8_t rx_raw[256];

	const uint8_t standby[2] = { SX_SET_STANDBY, 0x00 };
	cmd_write(standby, sizeof(standby));

	const uint8_t pkt[10] = { SX_SET_PACKET_PARAMS, 0x00, 0x20, 0x05, 0x10, 0x00, 0x01,
				  0xFF, 0x02, 0x01 };
	cmd_write(pkt, sizeof(pkt));

	const uint8_t clr[3] = { SX_CLEAR_IRQ_STATUS, 0xFF, 0xFF };
	cmd_write(clr, sizeof(clr));

	front_end_rx(true);
	const uint8_t rx_cmd[4] = { SX_SET_RX, 0xFF, 0xFF, 0xFF };   /* continuous RX */
	if (!cmd_write(rx_cmd, sizeof(rx_cmd))) {
		return false;
	}

	int64_t const t0 = k_uptime_get();
	while (k_uptime_get() - t0 < timeout_ms) {
		if (gpio_pin_get_dt(&dio1) > 0) {
			cmd_write(clr, sizeof(clr));

			const uint8_t st_cmd[1] = { SX_GET_RX_BUFFER_STATUS };
			uint8_t st[3] = { 0 };
			if (!cmd_read(st_cmd, sizeof(st_cmd), st, sizeof(st))) {
				break;
			}
			uint8_t const plen = st[1];
			uint8_t const off = st[2];
			if (plen == 0 || plen > cap) {
				break;
			}
			if (rssi) {
				const uint8_t ps_cmd[1] = { SX_GET_PACKET_STATUS };
				uint8_t ps[4] = { 0 };   /* status, RxStatus, RssiSync, RssiAvg */
				cmd_read(ps_cmd, sizeof(ps_cmd), ps, sizeof(ps));
				*rssi = (int8_t)(-(int)ps[2] / 2);
			}
			const uint8_t rb_cmd[2] = { SX_READ_BUFFER, off };
			if (!cmd_read(rb_cmd, sizeof(rb_cmd), rx_raw, (size_t)plen + 1)) {
				break;
			}
			memcpy(buf, &rx_raw[1], plen);
			*out_len = plen;
			front_end_rx(false);
			cmd_write(standby, sizeof(standby));
			return true;
		}
		k_msleep(1);
	}
	front_end_rx(false);
	cmd_write(standby, sizeof(standby));
	return false;
}

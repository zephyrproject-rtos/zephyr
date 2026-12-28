/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include <zephyr/drivers/lora/sx127x_emul.h>

#define RADIO_NODE DT_NODELABEL(radio)

#define REG_FIFO           0x00U
#define REG_OPMODE         0x01U
#define REG_BITRATEMSB     0x02U
#define REG_BITRATELSB     0x03U
#define REG_FRFMSB         0x06U
#define REG_RXCONFIG       0x0DU
#define REG_RSSITHRESH     0x10U
#define REG_RSSIVALUE      0x11U
#define REG_PREAMBLEDETECT 0x1FU
#define REG_PREAMBLEMSB    0x25U
#define REG_PREAMBLELSB    0x26U
#define REG_SYNCCONFIG     0x27U
#define REG_SYNCVALUE1     0x28U
#define REG_PACKETCONFIG1  0x30U
#define REG_PACKETCONFIG2  0x31U
#define REG_PAYLOADLENGTH  0x32U
#define REG_NODEADRS       0x33U
#define REG_FIFOTHRESH     0x35U
#define REG_IMAGECAL       0x3BU
#define REG_IRQFLAGS1      0x3EU
#define REG_IRQFLAGS2      0x3FU
#define REG_DIOMAPPING1    0x40U
#define REG_VERSION        0x42U
#define REG_LR_FIFOADDRPTR 0x0DU
#define REG_LR_RSSIVALUE   0x1BU
#define REG_LR_MODEMCONFIG 0x1DU

#define OPMODE_SLEEP   0x00U
#define OPMODE_STANDBY 0x01U
#define OPMODE_TX      0x03U
#define OPMODE_RX      0x05U
#define OPMODE_LORA    0x80U

#define IRQ1_MODE_READY      BIT(7)
#define IRQ1_RSSI            BIT(3)
#define IRQ1_PREAMBLE_DETECT BIT(1)
#define IRQ1_SYNC_MATCH      BIT(0)
#define IRQ2_FIFO_FULL       BIT(7)
#define IRQ2_FIFO_EMPTY      BIT(6)
#define IRQ2_FIFO_LEVEL      BIT(5)
#define IRQ2_FIFO_OVERRUN    BIT(4)
#define IRQ2_PACKET_SENT     BIT(3)
#define IRQ2_PAYLOAD_READY   BIT(2)

/* RX: DIO0 PayloadReady, DIO1 FifoLevel, DIO2 SyncAddress, DIO3 FifoEmpty */
#define DIOMAPPING1_RX   0x0CU
/* TX: DIO0 PacketSent, DIO1 FifoLevel, DIO3 FifoEmpty */
#define DIOMAPPING1_TX   0x00U
#define RXCONFIG_RESTART 0x4EU

#define FREQ_HZ      868000000U
#define BITRATE      9600U
#define PREAMBLE_LEN 4U
#define SYNC_0       0xE6U
#define SYNC_1       0xD0U
#define RSSI_DBM     (-70)
/* Value of the LoRa RSSI register at 0 dBm */
#define LR_RSSI_0DBM 157
#define SOURCE_A     1U
#define SOURCE_B     2U

#define FIFO_SIZE  64U
#define DIO_COUNT  4U
#define STREAM_MAX 512U

#define TICK_NS ((int64_t)NSEC_PER_SEC / CONFIG_SYS_CLOCK_TICKS_PER_SEC)

static const struct emul *const radio = EMUL_DT_GET(RADIO_NODE);
static const struct spi_dt_spec radio_spi =
	SPI_DT_SPEC_GET(RADIO_NODE, SPI_WORD_SET(8) | SPI_TRANSFER_MSB);
static const struct gpio_dt_spec dio[DIO_COUNT] = {
	GPIO_DT_SPEC_GET_BY_IDX(RADIO_NODE, dio_gpios, 0),
	GPIO_DT_SPEC_GET_BY_IDX(RADIO_NODE, dio_gpios, 1),
	GPIO_DT_SPEC_GET_BY_IDX(RADIO_NODE, dio_gpios, 2),
	GPIO_DT_SPEC_GET_BY_IDX(RADIO_NODE, dio_gpios, 3),
};

static struct gpio_callback dio_cb;
static struct k_sem dio_rise[DIO_COUNT];
static struct k_sem dio_fall[DIO_COUNT];
static int64_t dio_rise_ns[DIO_COUNT];
static uint32_t dio_rise_count[DIO_COUNT];

static uint8_t tx_stream[STREAM_MAX];
static size_t tx_stream_len;
static uint32_t tx_end_count;
static bool tx_last_end;
static uint32_t tx_freq_hz;
static uint32_t tx_bitrate;

static int64_t now_ns(void)
{
	return (int64_t)k_cyc_to_ns_floor64(k_cycle_get_64());
}

static int64_t byte_ns(void)
{
	return (int64_t)DIV_ROUND_UP(8ULL * NSEC_PER_SEC, BITRATE);
}

static void dio_handler(const struct device *port, struct gpio_callback *cb, gpio_port_pins_t pins)
{
	ARG_UNUSED(port);
	ARG_UNUSED(cb);

	for (size_t i = 0U; i < DIO_COUNT; i++) {
		if ((pins & BIT(dio[i].pin)) == 0U) {
			continue;
		}

		if (gpio_pin_get_dt(&dio[i]) == 1) {
			dio_rise_ns[i] = now_ns();
			dio_rise_count[i]++;
			k_sem_give(&dio_rise[i]);
		} else {
			k_sem_give(&dio_fall[i]);
		}
	}
}

static void tx_cb(const struct emul *target, uint32_t freq_hz, uint32_t bitrate,
		  const uint8_t *data, size_t len, bool end, void *user_data)
{
	ARG_UNUSED(target);
	ARG_UNUSED(user_data);

	/* Called from interrupt context: the tests check tx_stream_len against sizeof(tx_stream) */
	if (tx_stream_len < sizeof(tx_stream)) {
		memcpy(&tx_stream[tx_stream_len], data,
		       MIN(len, sizeof(tx_stream) - tx_stream_len));
	}

	tx_stream_len += len;
	tx_freq_hz = freq_hz;
	tx_bitrate = bitrate;
	tx_last_end = end;
	if (end) {
		tx_end_count++;
	}
}

static uint8_t reg_read(uint8_t addr)
{
	uint8_t tx[2] = {addr & 0x7FU, 0U};
	uint8_t rx[2] = {0U};
	const struct spi_buf tx_buf = {.buf = tx, .len = sizeof(tx)};
	const struct spi_buf rx_buf = {.buf = rx, .len = sizeof(rx)};
	const struct spi_buf_set tx_set = {.buffers = &tx_buf, .count = 1U};
	const struct spi_buf_set rx_set = {.buffers = &rx_buf, .count = 1U};

	zassert_ok(spi_transceive_dt(&radio_spi, &tx_set, &rx_set));

	return rx[1];
}

static void reg_write(uint8_t addr, uint8_t val)
{
	uint8_t tx[2] = {addr | 0x80U, val};
	const struct spi_buf tx_buf = {.buf = tx, .len = sizeof(tx)};
	const struct spi_buf_set tx_set = {.buffers = &tx_buf, .count = 1U};

	zassert_ok(spi_write_dt(&radio_spi, &tx_set));
}

static void burst_write(uint8_t addr, const uint8_t *buf, size_t len)
{
	uint8_t cmd = addr | 0x80U;
	const struct spi_buf tx_bufs[] = {
		{.buf = &cmd, .len = 1U},
		{.buf = (void *)buf, .len = len},
	};
	const struct spi_buf_set tx_set = {.buffers = tx_bufs, .count = ARRAY_SIZE(tx_bufs)};

	zassert_ok(spi_write_dt(&radio_spi, &tx_set));
}

static void burst_read(uint8_t addr, uint8_t *buf, size_t len)
{
	uint8_t cmd = addr & 0x7FU;
	const struct spi_buf tx_bufs[] = {
		{.buf = &cmd, .len = 1U},
		{.buf = NULL, .len = len},
	};
	const struct spi_buf rx_bufs[] = {
		{.buf = NULL, .len = 1U},
		{.buf = buf, .len = len},
	};
	const struct spi_buf_set tx_set = {.buffers = tx_bufs, .count = ARRAY_SIZE(tx_bufs)};
	const struct spi_buf_set rx_set = {.buffers = rx_bufs, .count = ARRAY_SIZE(rx_bufs)};

	zassert_ok(spi_transceive_dt(&radio_spi, &tx_set, &rx_set));
}

static int dio_get(size_t i)
{
	return gpio_pin_get_dt(&dio[i]);
}

static void radio_config(uint8_t dio_mapping, uint8_t fifo_thresh)
{
	uint32_t frf = (uint32_t)(((uint64_t)FREQ_HZ << 19) / 32000000ULL);
	uint16_t br = 32000000U / BITRATE;
	uint8_t frf_regs[] = {frf >> 16, frf >> 8, frf};
	uint8_t sync[] = {SYNC_0, SYNC_1};

	reg_write(REG_OPMODE, OPMODE_STANDBY);
	burst_write(REG_FRFMSB, frf_regs, sizeof(frf_regs));
	reg_write(REG_BITRATEMSB, br >> 8);
	reg_write(REG_BITRATELSB, br & 0xFFU);
	reg_write(REG_PREAMBLEMSB, 0U);
	reg_write(REG_PREAMBLELSB, PREAMBLE_LEN);
	reg_write(REG_PREAMBLEDETECT, 0xCFU);
	reg_write(REG_SYNCCONFIG, 0x11U);
	burst_write(REG_SYNCVALUE1, sync, sizeof(sync));
	reg_write(REG_PACKETCONFIG1, 0x08U);
	reg_write(REG_PACKETCONFIG2, 0x40U);
	reg_write(REG_PAYLOADLENGTH, 0U);
	reg_write(REG_FIFOTHRESH, fifo_thresh);
	reg_write(REG_DIOMAPPING1, dio_mapping);
}

/* Over-the-air frame: preamble, sync word and payload */
static size_t make_frame(uint8_t *buf, size_t preamble_len, const uint8_t *payload, size_t len)
{
	memset(buf, 0xAA, preamble_len);
	buf[preamble_len] = SYNC_0;
	buf[preamble_len + 1U] = SYNC_1;
	memcpy(&buf[preamble_len + 2U], payload, len);

	return preamble_len + 2U + len;
}

static void assert_elapsed(int64_t start, int64_t end, size_t bytes, int64_t ticks)
{
	int64_t elapsed = end - start;
	int64_t expected = (int64_t)bytes * byte_ns();

	zassert_true(elapsed >= expected - 1000, "elapsed %lld ns, expected %lld ns",
		     (long long)elapsed, (long long)expected);
	zassert_true(elapsed <= expected + ticks * TICK_NS + 1000000,
		     "elapsed %lld ns, expected %lld ns", (long long)elapsed, (long long)expected);
}

static void *suite_setup(void)
{
	gpio_port_pins_t pins = 0U;

	for (size_t i = 0U; i < DIO_COUNT; i++) {
		zassert_true(gpio_is_ready_dt(&dio[i]));
		pins |= BIT(dio[i].pin);
		k_sem_init(&dio_rise[i], 0, K_SEM_MAX_LIMIT);
		k_sem_init(&dio_fall[i], 0, K_SEM_MAX_LIMIT);
	}

	gpio_init_callback(&dio_cb, dio_handler, pins);
	zassert_ok(gpio_add_callback_dt(&dio[0], &dio_cb));

	return NULL;
}

static void before(void *fixture)
{
	ARG_UNUSED(fixture);

	for (size_t i = 0U; i < DIO_COUNT; i++) {
		zassert_ok(gpio_pin_configure_dt(&dio[i], GPIO_INPUT));
		zassert_ok(gpio_pin_interrupt_configure_dt(&dio[i], GPIO_INT_EDGE_BOTH));
	}

	sx127x_emul_set_tx_callback(radio, tx_cb, NULL);
	sx127x_emul_set_noise_floor(radio, -120);
	sx127x_emul_reset(radio);

	/* Let carriers of a previous test fade out */
	k_msleep(100);

	for (size_t i = 0U; i < DIO_COUNT; i++) {
		k_sem_reset(&dio_rise[i]);
		k_sem_reset(&dio_fall[i]);
		dio_rise_count[i] = 0U;
	}

	tx_stream_len = 0U;
	tx_end_count = 0U;
	tx_last_end = false;
}

ZTEST(sx127x_emul, test_registers)
{
	uint8_t vals[] = {0x11U, 0x22U, 0x33U, 0x44U};
	uint8_t readback[sizeof(vals)];

	zassert_equal(reg_read(REG_VERSION), 0x12U);
	zassert_equal(reg_read(REG_OPMODE), 0x09U);
	zassert_equal(reg_read(REG_BITRATEMSB), 0x1AU);
	zassert_equal(reg_read(REG_BITRATELSB), 0x0BU);
	zassert_equal(reg_read(REG_SYNCCONFIG), 0x93U);
	zassert_equal(reg_read(REG_PAYLOADLENGTH), 0x40U);
	zassert_equal(reg_read(REG_FIFOTHRESH), 0x0FU);
	zassert_equal(reg_read(REG_IRQFLAGS1), IRQ1_MODE_READY);
	zassert_equal(reg_read(REG_IRQFLAGS2), IRQ2_FIFO_EMPTY);
	zassert_equal(sx127x_emul_get_mode(radio), SX127X_EMUL_MODE_STANDBY);

	/* Burst access auto-increments the address */
	burst_write(REG_SYNCVALUE1, vals, sizeof(vals));
	burst_read(REG_SYNCVALUE1, readback, sizeof(readback));
	zassert_mem_equal(readback, vals, sizeof(vals));
	zassert_equal(reg_read(REG_SYNCVALUE1 + 3U), 0x44U);

	/* Read-only and self-clearing bits */
	reg_write(REG_VERSION, 0U);
	zassert_equal(reg_read(REG_VERSION), 0x12U);
	reg_write(REG_RXCONFIG, RXCONFIG_RESTART);
	zassert_equal(reg_read(REG_RXCONFIG), 0x0EU);
	reg_write(REG_IMAGECAL, 0x41U);
	zassert_equal(reg_read(REG_IMAGECAL) & BIT(5), 0U);

	/* Back-end access */
	sx127x_emul_reg_poke(radio, REG_NODEADRS, 0x5AU);
	zassert_equal(reg_read(REG_NODEADRS), 0x5AU);
	zassert_equal(sx127x_emul_reg_peek(radio, REG_NODEADRS), 0x5AU);
	sx127x_emul_reset(radio);
	zassert_equal(reg_read(REG_NODEADRS), 0U);

	/* LoRa modem: own register bank, FSK registers preserved */
	reg_write(REG_RXCONFIG, 0x0EU);
	reg_write(REG_OPMODE, OPMODE_SLEEP);
	reg_write(REG_OPMODE, OPMODE_LORA | OPMODE_SLEEP);
	zassert_equal(reg_read(REG_OPMODE), OPMODE_LORA);
	zassert_true(sx127x_emul_is_lora(radio));
	zassert_equal(reg_read(REG_LR_MODEMCONFIG), 0x72U);
	reg_write(REG_LR_FIFOADDRPTR, 0x10U);
	zassert_equal(reg_read(REG_LR_FIFOADDRPTR), 0x10U);
	reg_write(REG_OPMODE, OPMODE_LORA | OPMODE_STANDBY);
	zassert_equal(sx127x_emul_get_mode(radio), SX127X_EMUL_MODE_STANDBY);
	reg_write(REG_OPMODE, OPMODE_SLEEP);
	zassert_false(sx127x_emul_is_lora(radio));
	zassert_equal(reg_read(REG_RXCONFIG), 0x0EU);
	zassert_equal(reg_read(REG_VERSION), 0x12U);
}

ZTEST(sx127x_emul, test_fifo)
{
	uint8_t data[FIFO_SIZE];
	uint8_t readback[sizeof(data)];

	for (size_t i = 0U; i < sizeof(data); i++) {
		data[i] = (uint8_t)(i * 7U);
	}

	reg_write(REG_DIOMAPPING1, DIOMAPPING1_TX);
	reg_write(REG_FIFOTHRESH, 0x83U);
	zassert_equal(dio_get(3), 1, "FifoEmpty on DIO3");
	zassert_equal(dio_get(1), 0, "FifoLevel on DIO1");

	burst_write(REG_FIFO, data, 3U);
	zassert_equal(reg_read(REG_IRQFLAGS2), 0U);
	zassert_equal(dio_get(3), 0);
	zassert_equal(dio_get(1), 0);

	reg_write(REG_FIFO, data[3]);
	zassert_equal(reg_read(REG_IRQFLAGS2), IRQ2_FIFO_LEVEL);
	zassert_equal(dio_get(1), 1);
	zassert_equal(k_sem_take(&dio_rise[1], K_NO_WAIT), 0);

	burst_write(REG_FIFO, &data[4], sizeof(data) - 4U);
	zassert_equal(sx127x_emul_get_fifo_count(radio), 64U);
	zassert_equal(reg_read(REG_IRQFLAGS2), IRQ2_FIFO_FULL | IRQ2_FIFO_LEVEL);
	reg_write(REG_FIFO, 0xFFU);
	zassert_equal(reg_read(REG_IRQFLAGS2),
		      IRQ2_FIFO_FULL | IRQ2_FIFO_LEVEL | IRQ2_FIFO_OVERRUN);

	/* FIFO reads do not increment the address */
	zassert_equal(sx127x_emul_reg_peek(radio, REG_FIFO), data[0]);
	readback[0] = reg_read(REG_FIFO);
	burst_read(REG_FIFO, &readback[1], sizeof(readback) - 1U);
	zassert_mem_equal(readback, data, sizeof(data));
	zassert_equal(reg_read(REG_IRQFLAGS2), IRQ2_FIFO_EMPTY | IRQ2_FIFO_OVERRUN);
	zassert_equal(dio_get(3), 1);
	zassert_equal(dio_get(1), 0);
	zassert_equal(k_sem_take(&dio_fall[1], K_NO_WAIT), 0);
	zassert_equal(reg_read(REG_FIFO), 0U);

	/* Writing FifoOverrun clears the FIFO and the flag */
	burst_write(REG_FIFO, data, 10U);
	reg_write(REG_IRQFLAGS2, IRQ2_FIFO_OVERRUN);
	zassert_equal(reg_read(REG_IRQFLAGS2), IRQ2_FIFO_EMPTY);
	zassert_equal(sx127x_emul_get_fifo_count(radio), 0U);

	/* As on an SX1276, FifoLevel moves with the bytes, not with the threshold */
	burst_write(REG_FIFO, data, 10U);
	zassert_equal(reg_read(REG_IRQFLAGS2), IRQ2_FIFO_LEVEL);
	reg_write(REG_FIFOTHRESH, 0x80U | 31U);
	zassert_equal(reg_read(REG_IRQFLAGS2), IRQ2_FIFO_LEVEL,
		      "FifoLevel kept until a byte moves");
	(void)reg_read(REG_FIFO);
	zassert_equal(reg_read(REG_IRQFLAGS2), 0U);
	reg_write(REG_FIFOTHRESH, 0x83U);
	zassert_equal(reg_read(REG_IRQFLAGS2), 0U, "FifoLevel raised before a byte moved");
	reg_write(REG_FIFO, 0x42U);
	zassert_equal(reg_read(REG_IRQFLAGS2), IRQ2_FIFO_LEVEL);
	reg_write(REG_IRQFLAGS2, IRQ2_FIFO_OVERRUN);
	zassert_equal(reg_read(REG_IRQFLAGS2), IRQ2_FIFO_EMPTY);

	/* DIO1 mapped to FifoEmpty, FIFO lost in sleep mode */
	reg_write(REG_DIOMAPPING1, 0x10U);
	zassert_equal(dio_get(1), 1);
	reg_write(REG_FIFO, 0x42U);
	zassert_equal(dio_get(1), 0);
	reg_write(REG_OPMODE, OPMODE_SLEEP);
	zassert_equal(dio_get(1), 1);
}

ZTEST(sx127x_emul, test_tx)
{
	uint8_t payload[20];
	uint8_t expected[sizeof(payload) + PREAMBLE_LEN + 2U];
	int64_t start;

	for (size_t i = 0U; i < sizeof(payload); i++) {
		payload[i] = (uint8_t)(0x10U + i);
	}

	(void)make_frame(expected, PREAMBLE_LEN, payload, sizeof(payload));

	/* Start on FifoNotEmpty, threshold never reached */
	radio_config(DIOMAPPING1_TX, 0x80U | 63U);
	burst_write(REG_FIFO, payload, sizeof(payload));
	start = now_ns();
	reg_write(REG_OPMODE, OPMODE_TX);
	zassert_equal(sx127x_emul_get_mode(radio), SX127X_EMUL_MODE_TX);
	zassert_equal(dio_get(0), 0);

	zassert_ok(k_sem_take(&dio_rise[0], K_MSEC(500)), "no PacketSent");
	assert_elapsed(start, dio_rise_ns[0], sizeof(expected), 2);
	zassert_equal(reg_read(REG_IRQFLAGS2), IRQ2_FIFO_EMPTY | IRQ2_PACKET_SENT);

	zassert_equal(tx_stream_len, sizeof(expected));
	zassert_mem_equal(tx_stream, expected, sizeof(expected));
	zassert_equal(tx_end_count, 1U);
	zassert_true(tx_last_end);
	zassert_equal(tx_freq_hz, FREQ_HZ);
	zassert_equal(tx_bitrate, BITRATE);

	/* PacketSent clears when leaving TX, no further transmission */
	reg_write(REG_OPMODE, OPMODE_STANDBY);
	zassert_equal(dio_get(0), 0);
	zassert_equal(reg_read(REG_IRQFLAGS2), IRQ2_FIFO_EMPTY);
	zassert_equal(tx_end_count, 1U);
	zassert_equal(tx_stream_len, sizeof(expected));
}

ZTEST(sx127x_emul, test_tx_refill)
{
	static uint8_t payload[150];
	static uint8_t expected[sizeof(payload) + PREAMBLE_LEN + 2U];
	size_t written;
	int64_t start;

	for (size_t i = 0U; i < sizeof(payload); i++) {
		payload[i] = (uint8_t)(i * 3U);
	}

	(void)make_frame(expected, PREAMBLE_LEN, payload, sizeof(payload));

	radio_config(DIOMAPPING1_TX, 0x80U | 16U);
	burst_write(REG_FIFO, payload, 64U);
	written = 64U;
	k_sem_reset(&dio_fall[1]);
	start = now_ns();
	reg_write(REG_OPMODE, OPMODE_TX);

	while (written < sizeof(payload)) {
		size_t len;

		zassert_ok(k_sem_take(&dio_fall[1], K_MSEC(500)), "no FifoLevel falling edge");
		zassert_equal(reg_read(REG_IRQFLAGS2) & IRQ2_PACKET_SENT, 0U);
		zassert_equal(sx127x_emul_get_fifo_count(radio), 16U);
		len = MIN(sizeof(payload) - written, 64U - 16U);
		burst_write(REG_FIFO, &payload[written], len);
		written += len;
	}

	zassert_ok(k_sem_take(&dio_rise[0], K_MSEC(500)), "no PacketSent");
	zassert_true(dio_rise_ns[0] - start >= (int64_t)sizeof(expected) * byte_ns());
	zassert_equal(dio_rise_count[0], 1U);
	zassert_equal(tx_stream_len, sizeof(expected));
	zassert_mem_equal(tx_stream, expected, sizeof(expected));
	zassert_equal(tx_end_count, 1U);
}

ZTEST(sx127x_emul, test_tx_abort)
{
	uint8_t payload[30] = {0};

	radio_config(DIOMAPPING1_TX, 0x80U | 63U);
	burst_write(REG_FIFO, payload, sizeof(payload));
	reg_write(REG_OPMODE, OPMODE_TX);
	k_msleep(10);
	reg_write(REG_OPMODE, OPMODE_STANDBY);

	zassert_equal(tx_end_count, 1U);
	zassert_true(tx_last_end);
	zassert_true(tx_stream_len > 0U);
	zassert_true(tx_stream_len < sizeof(payload) + PREAMBLE_LEN + 2U);
	zassert_equal(dio_rise_count[0], 0U);
}

/* In continuous mode, DIO1 mapped to 00 is the data clock */
ZTEST(sx127x_emul, test_tx_continuous_dclk)
{
	radio_config(DIOMAPPING1_TX, 0x80U | 63U);
	reg_write(REG_PACKETCONFIG2, 0x00U);
	reg_write(REG_OPMODE, OPMODE_TX);
	k_msleep(100);
	reg_write(REG_OPMODE, OPMODE_STANDBY);

	/*
	 * One cycle per byte time, 120 in 100 ms at 9600 bit/s, but each edge waits for a
	 * timeout: with a coarse tick, fewer of them are seen
	 */
	zassert_between_inclusive(dio_rise_count[1], 4U, 125U, "%u data clock cycles",
				  dio_rise_count[1]);

	/* Not in packet mode */
	dio_rise_count[1] = 0U;
	reg_write(REG_PACKETCONFIG2, 0x40U);
	reg_write(REG_OPMODE, OPMODE_TX);
	k_msleep(100);
	reg_write(REG_OPMODE, OPMODE_STANDBY);
	zassert_equal(dio_rise_count[1], 0U);
}

ZTEST(sx127x_emul, test_rx)
{
	uint8_t payload[40];
	uint8_t frame[sizeof(payload) + 8U];
	uint8_t readback[sizeof(payload)];
	size_t len;
	int64_t start;

	for (size_t i = 0U; i < sizeof(payload); i++) {
		payload[i] = (uint8_t)(0x30U + i);
	}

	len = make_frame(frame, 6U, payload, sizeof(payload));

	radio_config(DIOMAPPING1_RX, 0x83U);
	reg_write(REG_OPMODE, OPMODE_RX);
	zassert_equal(reg_read(REG_RSSIVALUE), 240U);

	start = now_ns();
	zassert_ok(
		sx127x_emul_air_receive(radio, SOURCE_A, FREQ_HZ, BITRATE, frame, len, RSSI_DBM));
	zassert_equal(reg_read(REG_RSSIVALUE), (uint8_t)(-2 * RSSI_DBM));
	zassert_equal(sx127x_emul_get_fifo_count(radio), 0U);

	/* FifoLevel rises once 4 payload bytes are in the FIFO */
	zassert_ok(k_sem_take(&dio_rise[1], K_MSEC(500)), "no FifoLevel");
	assert_elapsed(start, dio_rise_ns[1], 6U + 2U + 4U, 4);
	zassert_equal(dio_rise_count[2], 1U, "SyncAddress on DIO2");
	zassert_equal(reg_read(REG_IRQFLAGS1) & (IRQ1_PREAMBLE_DETECT | IRQ1_SYNC_MATCH),
		      IRQ1_PREAMBLE_DETECT | IRQ1_SYNC_MATCH);
	zassert_equal(sx127x_emul_get_fifo_count(radio), 4U);

	for (size_t i = 0U; i < 4U; i++) {
		zassert_equal(reg_read(REG_IRQFLAGS2) & IRQ2_FIFO_EMPTY, 0U);
		readback[i] = reg_read(REG_FIFO);
	}

	/* Length known from the header */
	reg_write(REG_PAYLOADLENGTH, sizeof(payload));
	zassert_ok(k_sem_take(&dio_rise[0], K_MSEC(500)), "no PayloadReady");
	assert_elapsed(start, dio_rise_ns[0], len, 5);
	zassert_equal(sx127x_emul_get_fifo_count(radio), sizeof(payload) - 4U);
	burst_read(REG_FIFO, &readback[4], sizeof(payload) - 4U);
	zassert_mem_equal(readback, payload, sizeof(payload));

	/* PayloadReady clears when the FIFO is read empty */
	zassert_equal(dio_get(0), 0);
	zassert_equal(reg_read(REG_IRQFLAGS2) & IRQ2_PAYLOAD_READY, 0U);

	k_msleep(10);
	zassert_equal(reg_read(REG_RSSIVALUE), 240U);
	zassert_equal(sx127x_emul_get_fifo_count(radio), 0U);
}

ZTEST(sx127x_emul, test_rx_busy_poll)
{
	uint8_t payload[24];
	uint8_t frame[sizeof(payload) + 8U];
	uint8_t readback[sizeof(payload)];
	size_t received = 0U;
	size_t len;
	int64_t start;

	for (size_t i = 0U; i < sizeof(payload); i++) {
		payload[i] = (uint8_t)(0xA0U ^ i);
	}

	len = make_frame(frame, 6U, payload, sizeof(payload));
	radio_config(DIOMAPPING1_RX, 0x83U);
	reg_write(REG_OPMODE, OPMODE_RX);
	start = now_ns();
	zassert_ok(
		sx127x_emul_air_receive(radio, SOURCE_A, FREQ_HZ, BITRATE, frame, len, RSSI_DBM));

	/* Bytes keep arriving while the CPU busy-waits */
	while (received < sizeof(payload)) {
		zassert_true(now_ns() - start < 200000000LL, "timeout after %zu bytes", received);
		if ((reg_read(REG_IRQFLAGS2) & IRQ2_FIFO_EMPTY) == 0U) {
			readback[received] = reg_read(REG_FIFO);
			received++;
		} else {
			k_busy_wait(100);
		}
	}

	zassert_mem_equal(readback, payload, sizeof(payload));
	assert_elapsed(start, now_ns(), len, 2);
}

ZTEST(sx127x_emul, test_rx_mismatch)
{
	uint8_t payload[16] = {0};
	uint8_t frame[sizeof(payload) + 8U];
	size_t len = make_frame(frame, 6U, payload, sizeof(payload));

	radio_config(DIOMAPPING1_RX, 0x83U);
	reg_write(REG_OPMODE, OPMODE_RX);

	/* Other channel: no carrier, nothing received */
	zassert_ok(sx127x_emul_air_receive(radio, SOURCE_A, FREQ_HZ + 100000U, BITRATE, frame, len,
					   RSSI_DBM));
	zassert_equal(reg_read(REG_RSSIVALUE), 240U);
	k_msleep(50);
	zassert_equal(sx127x_emul_get_fifo_count(radio), 0U);
	zassert_equal(reg_read(REG_IRQFLAGS1) & IRQ1_PREAMBLE_DETECT, 0U);

	/* Same channel, other bit rate: carrier but no demodulation */
	zassert_ok(sx127x_emul_air_receive(radio, SOURCE_A, FREQ_HZ, BITRATE * 2U, frame, len,
					   RSSI_DBM));
	zassert_equal(reg_read(REG_RSSIVALUE), (uint8_t)(-2 * RSSI_DBM));
	k_msleep(50);
	zassert_equal(sx127x_emul_get_fifo_count(radio), 0U);
	zassert_equal(reg_read(REG_IRQFLAGS1) & IRQ1_PREAMBLE_DETECT, 0U);

	/* Not in RX: bytes are lost */
	reg_write(REG_OPMODE, OPMODE_STANDBY);
	zassert_ok(
		sx127x_emul_air_receive(radio, SOURCE_A, FREQ_HZ, BITRATE, frame, len, RSSI_DBM));
	k_msleep(50);
	reg_write(REG_OPMODE, OPMODE_RX);
	zassert_equal(sx127x_emul_get_fifo_count(radio), 0U);

	/* Within the frequency tolerance */
	zassert_ok(sx127x_emul_air_receive(radio, SOURCE_A, FREQ_HZ + 3000U, BITRATE, frame, len,
					   RSSI_DBM));
	k_msleep(50);
	zassert_equal(sx127x_emul_get_fifo_count(radio), sizeof(payload));
}

ZTEST(sx127x_emul, test_rssi)
{
	uint8_t carrier[60] = {0};

	radio_config(DIOMAPPING1_RX, 0x83U);
	reg_write(REG_RSSITHRESH, 180U);
	reg_write(REG_OPMODE, OPMODE_RX);
	zassert_equal(reg_read(REG_RSSIVALUE), 240U);

	sx127x_emul_set_noise_floor(radio, -100);
	zassert_equal(reg_read(REG_RSSIVALUE), 200U);
	zassert_equal(reg_read(REG_IRQFLAGS1) & IRQ1_RSSI, 0U);

	zassert_ok(sx127x_emul_air_receive(radio, SOURCE_A, FREQ_HZ, BITRATE, carrier,
					   sizeof(carrier), -50));
	zassert_equal(reg_read(REG_RSSIVALUE), 100U);
	zassert_equal(reg_read(REG_IRQFLAGS1) & IRQ1_RSSI, IRQ1_RSSI);

	k_msleep(20);
	zassert_equal(reg_read(REG_RSSIVALUE), 100U, "carrier still on air");
	k_msleep(60);
	zassert_equal(reg_read(REG_RSSIVALUE), 200U);
}

/* In LoRa reception, 15 dB too low until 25 periods of the bandwidth after the start */
ZTEST(sx127x_emul, test_lora_rssi_start)
{
	static const struct {
		uint8_t bandwidth;
		uint32_t start_us;
	} cases[] = {{9U, 50U}, {8U, 100U}, {7U, 200U}, {0U, 3201U}};

	radio_config(DIOMAPPING1_RX, 0x83U);
	reg_write(REG_OPMODE, OPMODE_SLEEP);
	reg_write(REG_OPMODE, OPMODE_LORA | OPMODE_SLEEP);
	reg_write(REG_OPMODE, OPMODE_LORA | OPMODE_STANDBY);
	sx127x_emul_set_noise_floor(radio, -90);
	ARRAY_FOR_EACH_PTR(cases, c) {
		/* Coding rate 4/5 */
		reg_write(REG_LR_MODEMCONFIG, (c->bandwidth << 4) | 0x02U);
		reg_write(REG_OPMODE, OPMODE_LORA | OPMODE_RX);
		k_busy_wait(c->start_us - 2U);
		zassert_equal(reg_read(REG_LR_RSSIVALUE), LR_RSSI_0DBM - 105, "too early, %u",
			      c->bandwidth);
		k_busy_wait(4U);
		zassert_equal(reg_read(REG_LR_RSSIVALUE), LR_RSSI_0DBM - 90, "%u", c->bandwidth);
		reg_write(REG_OPMODE, OPMODE_LORA | OPMODE_STANDBY);
	}
}

ZTEST(sx127x_emul, test_write_counts)
{
	static const uint8_t vals[] = {0x12U, 0x34U, 0x56U};

	sx127x_emul_clear_write_counts(radio);
	reg_write(REG_NODEADRS, 1U);
	reg_write(REG_NODEADRS, 1U);
	burst_write(REG_SYNCVALUE1, vals, sizeof(vals));
	burst_write(REG_FIFO, vals, sizeof(vals));
	(void)reg_read(REG_FIFOTHRESH);
	sx127x_emul_reg_poke(radio, REG_FIFOTHRESH, 1U);
	zassert_equal(sx127x_emul_get_write_count(radio, REG_NODEADRS), 2U);
	for (uint8_t i = 0U; i < sizeof(vals); i++) {
		zassert_equal(sx127x_emul_get_write_count(radio, REG_SYNCVALUE1 + i), 1U);
	}
	zassert_equal(sx127x_emul_get_write_count(radio, REG_SYNCVALUE1 + sizeof(vals)), 0U);
	zassert_equal(sx127x_emul_get_write_count(radio, REG_FIFO), sizeof(vals));
	zassert_equal(sx127x_emul_get_write_count(radio, REG_FIFOTHRESH), 0U);

	sx127x_emul_reset(radio);
	zassert_equal(sx127x_emul_get_write_count(radio, REG_NODEADRS), 2U);
	sx127x_emul_clear_write_counts(radio);
	zassert_equal(sx127x_emul_get_write_count(radio, REG_NODEADRS), 0U);
}

ZTEST(sx127x_emul, test_rx_restart)
{
	uint8_t payload[20];
	uint8_t frame[sizeof(payload) + 8U];
	size_t len;

	for (size_t i = 0U; i < sizeof(payload); i++) {
		payload[i] = (uint8_t)(0x40U + i);
	}

	len = make_frame(frame, 6U, payload, sizeof(payload));
	radio_config(DIOMAPPING1_RX, 0x83U);
	reg_write(REG_OPMODE, OPMODE_RX);
	zassert_ok(
		sx127x_emul_air_receive(radio, SOURCE_A, FREQ_HZ, BITRATE, frame, len, RSSI_DBM));

	zassert_ok(k_sem_take(&dio_rise[1], K_MSEC(500)), "no FifoLevel");
	zassert_equal(sx127x_emul_get_fifo_count(radio), 4U);

	/* Restart: back to preamble search, the FIFO is kept */
	reg_write(REG_RXCONFIG, RXCONFIG_RESTART);
	zassert_equal(reg_read(REG_IRQFLAGS1) & (IRQ1_PREAMBLE_DETECT | IRQ1_SYNC_MATCH), 0U);
	k_msleep(50);
	zassert_equal(sx127x_emul_get_fifo_count(radio), 4U);
	zassert_equal(reg_read(REG_IRQFLAGS1) & IRQ1_PREAMBLE_DETECT, 0U);
}

ZTEST(sx127x_emul, test_rx_back_to_back)
{
	uint8_t payload[2][10];
	uint8_t stream[2 * (sizeof(payload[0]) + 8U)];
	uint8_t readback[sizeof(payload[0])];
	size_t len = 0U;
	int64_t start;

	for (size_t i = 0U; i < sizeof(payload[0]); i++) {
		payload[0][i] = (uint8_t)(0x50U + i);
		payload[1][i] = (uint8_t)(0x60U + i);
	}

	len += make_frame(&stream[len], 6U, payload[0], sizeof(payload[0]));
	len += make_frame(&stream[len], 6U, payload[1], sizeof(payload[1]));

	radio_config(DIOMAPPING1_RX, 0x83U);
	reg_write(REG_PAYLOADLENGTH, sizeof(payload[0]));
	reg_write(REG_OPMODE, OPMODE_RX);

	/* One transmission delivered in chunks */
	start = now_ns();
	for (size_t off = 0U; off < len; off += 7U) {
		zassert_ok(sx127x_emul_air_receive(radio, SOURCE_A, FREQ_HZ, BITRATE, &stream[off],
						   MIN(7U, len - off), RSSI_DBM));
	}

	for (size_t frame = 0U; frame < 2U; frame++) {
		zassert_ok(k_sem_take(&dio_rise[0], K_MSEC(500)), "no PayloadReady %zu", frame);
		assert_elapsed(start, dio_rise_ns[0], (frame + 1U) * (sizeof(payload[0]) + 8U), 6);
		burst_read(REG_FIFO, readback, sizeof(readback));
		zassert_mem_equal(readback, payload[frame], sizeof(readback));
		zassert_equal(dio_get(0), 0);
		reg_write(REG_RXCONFIG, RXCONFIG_RESTART);
	}

	k_msleep(20);
	zassert_equal(sx127x_emul_get_fifo_count(radio), 0U);
}

ZTEST(sx127x_emul, test_rx_collision)
{
	uint8_t payload[2][20];
	uint8_t frame[2][sizeof(payload[0]) + 8U];
	uint8_t readback[sizeof(payload[0])];
	size_t len;

	for (size_t i = 0U; i < sizeof(payload[0]); i++) {
		payload[0][i] = (uint8_t)(0x80U + i);
		payload[1][i] = (uint8_t)(0xC0U + i);
	}

	len = make_frame(frame[0], 6U, payload[0], sizeof(payload[0]));
	(void)make_frame(frame[1], 6U, payload[1], sizeof(payload[1]));

	radio_config(DIOMAPPING1_RX, 0x83U);
	reg_write(REG_PAYLOADLENGTH, sizeof(payload[0]));
	reg_write(REG_OPMODE, OPMODE_RX);

	/* A second transmitter starts during the payload of the first one */
	zassert_ok(sx127x_emul_air_receive(radio, SOURCE_A, FREQ_HZ, BITRATE, frame[0], len,
					   RSSI_DBM));
	zassert_ok(k_sem_take(&dio_rise[1], K_MSEC(500)), "no FifoLevel");
	zassert_ok(sx127x_emul_air_receive(radio, SOURCE_B, FREQ_HZ, BITRATE, frame[1], len,
					   RSSI_DBM));

	/* The receiver stays on the first carrier, whose overlapped bytes are corrupted */
	zassert_ok(k_sem_take(&dio_rise[0], K_MSEC(500)), "no PayloadReady");
	burst_read(REG_FIFO, readback, sizeof(readback));
	zassert_mem_equal(readback, payload[0], 4U);
	zassert_true(memcmp(&readback[4], &payload[0][4], sizeof(readback) - 4U) != 0,
		     "overlapped bytes received intact");

	/* The second transmission is lost */
	reg_write(REG_RXCONFIG, RXCONFIG_RESTART);
	k_msleep(50);
	zassert_equal(dio_rise_count[2], 1U, "second sync word detected");
	zassert_equal(sx127x_emul_get_fifo_count(radio), 0U);

	/* Without overlap, the second transmitter is received */
	zassert_ok(sx127x_emul_air_receive(radio, SOURCE_B, FREQ_HZ, BITRATE, frame[1], len,
					   RSSI_DBM));
	zassert_ok(k_sem_take(&dio_rise[0], K_MSEC(500)), "no PayloadReady");
	burst_read(REG_FIFO, readback, sizeof(readback));
	zassert_mem_equal(readback, payload[1], sizeof(readback));
}

ZTEST(sx127x_emul, test_loopback)
{
	uint8_t payload[12];
	uint8_t readback[sizeof(payload)];

	for (size_t i = 0U; i < sizeof(payload); i++) {
		payload[i] = (uint8_t)(0x70U + i);
	}

	/* Transmit, then play the transmitted stream back to the receiver */
	radio_config(DIOMAPPING1_TX, 0x80U | 63U);
	burst_write(REG_FIFO, payload, sizeof(payload));
	reg_write(REG_OPMODE, OPMODE_TX);
	zassert_ok(k_sem_take(&dio_rise[0], K_MSEC(500)), "no PacketSent");

	radio_config(DIOMAPPING1_RX, 0x83U);
	reg_write(REG_PAYLOADLENGTH, sizeof(payload));
	reg_write(REG_OPMODE, OPMODE_RX);
	zassert_true(tx_stream_len <= sizeof(tx_stream));
	zassert_ok(sx127x_emul_air_receive(radio, SOURCE_A, tx_freq_hz, tx_bitrate, tx_stream,
					   tx_stream_len, RSSI_DBM));
	zassert_ok(k_sem_take(&dio_rise[0], K_MSEC(500)), "no PayloadReady");
	burst_read(REG_FIFO, readback, sizeof(readback));
	zassert_mem_equal(readback, payload, sizeof(payload));
}

ZTEST_SUITE(sx127x_emul, NULL, suite_setup, before, NULL, NULL);

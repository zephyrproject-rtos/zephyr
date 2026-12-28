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
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include <zephyr/drivers/lora/sx126x_emul.h>
#include <zephyr/drivers/lora/sx127x_emul.h>

#define RADIO_NODE DT_NODELABEL(radio)
#define PEER_NODE  DT_NODELABEL(peer)

#define CMD_CLR_IRQ_STATUS       0x02U
#define CMD_CLR_DEVICE_ERRORS    0x07U
#define CMD_SET_DIO_IRQ_PARAMS   0x08U
#define CMD_WRITE_REGISTER       0x0DU
#define CMD_WRITE_BUFFER         0x0EU
#define CMD_GET_IRQ_STATUS       0x12U
#define CMD_GET_RX_BUFFER_STATUS 0x13U
#define CMD_GET_PACKET_STATUS    0x14U
#define CMD_GET_RSSI_INST        0x15U
#define CMD_GET_DEVICE_ERRORS    0x17U
#define CMD_READ_REGISTER        0x1DU
#define CMD_READ_BUFFER          0x1EU
#define CMD_SET_STANDBY          0x80U
#define CMD_SET_RX               0x82U
#define CMD_SET_TX               0x83U
#define CMD_SET_SLEEP            0x84U
#define CMD_SET_RF_FREQUENCY     0x86U
#define CMD_SET_PACKET_TYPE      0x8AU
#define CMD_SET_MODULATION       0x8BU
#define CMD_SET_PACKET_PARAMS    0x8CU
#define CMD_SET_BUFFER_BASE      0x8FU
#define CMD_SET_FALLBACK_MODE    0x93U
#define CMD_SET_RX_DUTY_CYCLE    0x94U
#define CMD_SET_DIO3_AS_TCXO     0x97U
#define CMD_STOP_TIMER_PREAMBLE  0x9FU
#define CMD_SET_LORA_SYMB_NUM    0xA0U
#define CMD_GET_STATUS           0xC0U
#define CMD_SET_TX_CW            0xD1U

#define REG_RETENTION_LIST 0x029FU
#define REG_PKT_CTRL1      0x06B8U
#define REG_PAYLOAD_LEN    0x06BBU
#define REG_SYNC_WORD      0x06C0U
#define REG_LORA_SYNC_WORD 0x0740U
#define REG_TX_ADDR_PTR    0x0802U
#define REG_RX_ADDR_PTR    0x0803U
#define REG_TX_MODULATION  0x0889U
#define REG_RX_GAIN        0x08ACU

#define INFINITE_SEQUENCE BIT(1)

#define IRQ_TX_DONE           BIT(0)
#define IRQ_RX_DONE           BIT(1)
#define IRQ_PREAMBLE_DETECTED BIT(2)
#define IRQ_SYNC_WORD_VALID   BIT(3)
#define IRQ_HEADER_VALID      BIT(4)
#define IRQ_CRC_ERR           BIT(6)
#define IRQ_TIMEOUT           BIT(9)
#define IRQ_ALL               0x03FFU

#define STANDBY_RC       0x00U
#define STANDBY_XOSC     0x01U
#define SLEEP_COLD       0x00U
#define SLEEP_WARM       0x04U
#define FALLBACK_XOSC    0x30U
#define RX_CONTINUOUS    0xFFFFFFU
#define DETECT_8_BITS    0x04U
/* Receiver bandwidth, and more than the time from SetRx to the RSSI with it */
#define BW_23_4_KHZ      0x15U
#define RSSI_START_US    650U
#define CRC_OFF          0x01U
#define CRC_2_BYTES_INV  0x06U
#define ERROR_XOSC_START BIT(5)
#define TCXO_DELAY_MS    5U
#define RSSI_LOWEST      0xFFU
#define TIMEOUT_MS(ms)   ((ms) * 64U)

/* SX1276 */
#define PEER_REG_FIFO       0x00U
#define PEER_REG_OPMODE     0x01U
#define PEER_REG_FIFOTHRESH 0x35U
#define PEER_REG_IRQFLAGS2  0x3FU
#define PEER_OPMODE_STANDBY 0x01U
#define PEER_OPMODE_TX      0x03U
#define PEER_OPMODE_RX      0x05U
#define PEER_PAYLOAD_READY  BIT(2)

#define FREQ_HZ      868000000U
#define BITRATE      9600U
#define PREAMBLE_LEN 5U
#define SYNC_0       0xE6U
#define SYNC_1       0xD0U
#define HEADER_LEN   (PREAMBLE_LEN + 2U)
#define RSSI_DBM     (-70)
#define SOURCE_A     1U
#define SOURCE_B     2U

#define LONG_LEN   600U
#define STREAM_MAX 1024U
/* Distance kept between the length and the pointer it would otherwise match at once */
#define MARGIN     8U

#define TICK_NS ((int64_t)NSEC_PER_SEC / CONFIG_SYS_CLOCK_TICKS_PER_SEC)

static const struct emul *const radio = EMUL_DT_GET(RADIO_NODE);
static const struct emul *const peer = EMUL_DT_GET(PEER_NODE);
static const struct spi_dt_spec radio_spi =
	SPI_DT_SPEC_GET(RADIO_NODE, SPI_WORD_SET(8) | SPI_TRANSFER_MSB);
static const struct spi_dt_spec peer_spi =
	SPI_DT_SPEC_GET(PEER_NODE, SPI_WORD_SET(8) | SPI_TRANSFER_MSB);
static const struct gpio_dt_spec busy = GPIO_DT_SPEC_GET(RADIO_NODE, busy_gpios);
static const struct gpio_dt_spec dio1 = GPIO_DT_SPEC_GET(RADIO_NODE, dio1_gpios);

static struct gpio_callback dio1_cb;
static K_SEM_DEFINE(dio1_rise, 0, K_SEM_MAX_LIMIT);
static int64_t dio1_rise_ns;

static uint8_t tx_stream[STREAM_MAX];
static size_t tx_stream_len;
static uint32_t tx_end_count;
static uint32_t tx_freq_hz;
static uint32_t tx_bitrate;

/* LoRa packets on air */
static uint8_t lora_packet[255];
static size_t lora_packet_len;
static uint32_t lora_packet_count;
static uint32_t lora_freq_hz;
static struct sx127x_emul_lora_params lora_params;

static uint8_t payload[LONG_LEN];
static uint8_t frame[LONG_LEN + HEADER_LEN];
static uint8_t readback[LONG_LEN];

static int64_t now_ns(void)
{
	return (int64_t)k_cyc_to_ns_floor64(k_cycle_get_64());
}

static int64_t byte_ns(void)
{
	return (int64_t)DIV_ROUND_UP(8ULL * NSEC_PER_SEC, BITRATE);
}

static void dio1_handler(const struct device *port, struct gpio_callback *cb, gpio_port_pins_t pins)
{
	ARG_UNUSED(port);
	ARG_UNUSED(cb);
	ARG_UNUSED(pins);

	dio1_rise_ns = now_ns();
	k_sem_give(&dio1_rise);
}

static void tx_cb(const struct emul *target, uint32_t freq_hz, uint32_t bitrate,
		  const uint8_t *data, size_t len, bool end, void *user_data)
{
	ARG_UNUSED(target);
	ARG_UNUSED(user_data);

	/* Called from interrupt context: the tests check tx_stream_len */
	if (tx_stream_len < sizeof(tx_stream)) {
		memcpy(&tx_stream[tx_stream_len], data,
		       MIN(len, sizeof(tx_stream) - tx_stream_len));
	}

	tx_stream_len += len;
	tx_freq_hz = freq_hz;
	tx_bitrate = bitrate;
	tx_end_count += end ? 1U : 0U;
}

static void lora_tx_cb(const struct emul *target, uint32_t freq_hz,
		       const struct sx127x_emul_lora_params *params, const uint8_t *data,
		       size_t len, void *user_data)
{
	ARG_UNUSED(target);
	ARG_UNUSED(user_data);

	lora_freq_hz = freq_hz;
	lora_params = *params;
	lora_packet_len = len;
	memcpy(lora_packet, data, len);
	lora_packet_count++;
}

/* What the peer sends arrives at the radio, and the other way around */
static void peer_tx_cb(const struct emul *target, uint32_t freq_hz, uint32_t bitrate,
		       const uint8_t *data, size_t len, bool end, void *user_data)
{
	ARG_UNUSED(target);
	ARG_UNUSED(end);
	ARG_UNUSED(user_data);

	(void)sx126x_emul_air_receive(radio, SOURCE_A, freq_hz, bitrate, data, len, RSSI_DBM);
}

static void radio_tx_cb(const struct emul *target, uint32_t freq_hz, uint32_t bitrate,
			const uint8_t *data, size_t len, bool end, void *user_data)
{
	ARG_UNUSED(target);
	ARG_UNUSED(end);
	ARG_UNUSED(user_data);

	(void)sx127x_emul_air_receive(peer, SOURCE_A, freq_hz, bitrate, data, len, RSSI_DBM);
}

/* Transfer without waiting for BUSY. rx, if any, gets what follows the hdr. */
static void transfer(const struct spi_dt_spec *spi, const uint8_t *hdr, size_t hdr_len,
		     const uint8_t *tx, uint8_t *rx, size_t len)
{
	const struct spi_buf tx_bufs[] = {
		{.buf = (void *)hdr, .len = hdr_len},
		{.buf = (void *)tx, .len = len},
	};
	const struct spi_buf rx_bufs[] = {
		{.buf = NULL, .len = hdr_len},
		{.buf = rx, .len = len},
	};
	const struct spi_buf_set tx_set = {.buffers = tx_bufs, .count = ARRAY_SIZE(tx_bufs)};
	const struct spi_buf_set rx_set = {.buffers = rx_bufs, .count = ARRAY_SIZE(rx_bufs)};

	zassert_ok(spi_transceive_dt(spi, &tx_set, (rx != NULL) ? &rx_set : NULL));
}

static void wait_ready(void)
{
	zassert_true(WAIT_FOR(gpio_pin_get_dt(&busy) == 0, 100U * USEC_PER_MSEC, k_msleep(1)),
		     "BUSY stays high");
}

static void command(uint8_t opcode, const uint8_t *args, size_t len)
{
	wait_ready();
	transfer(&radio_spi, &opcode, 1U, args, NULL, len);
}

#define COMMAND(opcode, ...)                                                                       \
	command(opcode, (const uint8_t[]){__VA_ARGS__}, sizeof((const uint8_t[]){__VA_ARGS__}))

static void query(uint8_t opcode, uint8_t *vals, size_t len)
{
	const uint8_t hdr[] = {opcode, 0U};

	wait_ready();
	transfer(&radio_spi, hdr, sizeof(hdr), NULL, vals, len);
}

static void reg_write(uint16_t addr, uint8_t val)
{
	COMMAND(CMD_WRITE_REGISTER, addr >> 8, addr & 0xFFU, val);
}

static uint8_t reg_read(uint16_t addr)
{
	const uint8_t hdr[] = {CMD_READ_REGISTER, addr >> 8, addr & 0xFFU, 0U};
	uint8_t val;

	wait_ready();
	transfer(&radio_spi, hdr, sizeof(hdr), NULL, &val, 1U);

	return val;
}

static void buffer_write(uint8_t offset, const uint8_t *data, size_t len)
{
	const uint8_t hdr[] = {CMD_WRITE_BUFFER, offset};

	wait_ready();
	transfer(&radio_spi, hdr, sizeof(hdr), data, NULL, len);
}

static void buffer_read(uint8_t offset, uint8_t *data, size_t len)
{
	const uint8_t hdr[] = {CMD_READ_BUFFER, offset, 0U};

	wait_ready();
	transfer(&radio_spi, hdr, sizeof(hdr), NULL, data, len);
}

static uint16_t irq_get(void)
{
	uint8_t vals[2];

	query(CMD_GET_IRQ_STATUS, vals, sizeof(vals));

	return sys_get_be16(vals);
}

static void irq_clear(uint16_t irq)
{
	COMMAND(CMD_CLR_IRQ_STATUS, irq >> 8, irq & 0xFFU);
}

static void irq_setup(uint16_t irq)
{
	COMMAND(CMD_SET_DIO_IRQ_PARAMS, irq >> 8, irq & 0xFFU, irq >> 8, irq & 0xFFU, 0U, 0U, 0U,
		0U);
}

static void set_tx(uint32_t timeout)
{
	COMMAND(CMD_SET_TX, timeout >> 16, timeout >> 8, timeout);
}

/* Without a look at BUSY, which only changes on ticks */
static void start_rx(uint32_t timeout)
{
	COMMAND(CMD_SET_RX, timeout >> 16, timeout >> 8, timeout);
}

static void set_rx(uint32_t timeout)
{
	start_rx(timeout);
	wait_ready();
}

/* Length long enough not to end a wake-up too early: 20 us at 8 MHz */
static void wake_pulse(void)
{
	const uint8_t tx[20] = {CMD_GET_STATUS};

	transfer(&radio_spi, tx, sizeof(tx), NULL, NULL, 0U);
}

static void packet_params(uint8_t len, bool variable, uint8_t crc, bool whitening)
{
	COMMAND(CMD_SET_PACKET_PARAMS, 0U, PREAMBLE_LEN * 8U, DETECT_8_BITS, 16U, 0U, variable, len,
		crc, whitening);
}

static void modulation(uint8_t bandwidth)
{
	uint32_t br = 32U * 32000000U / BITRATE;

	COMMAND(CMD_SET_MODULATION, br >> 16, br >> 8, br, 0U, bandwidth, 0U, 0x13U, 0xA9U);
}

static void radio_config(void)
{
	uint32_t frf = (uint32_t)(((uint64_t)FREQ_HZ << 25) / 32000000ULL);

	COMMAND(CMD_SET_DIO3_AS_TCXO, 2U, 0U, 0x01U, 0x40U);
	COMMAND(CMD_CLR_DEVICE_ERRORS, 0U, 0U);
	COMMAND(CMD_SET_STANDBY, STANDBY_XOSC);
	COMMAND(CMD_SET_FALLBACK_MODE, FALLBACK_XOSC);
	COMMAND(CMD_SET_BUFFER_BASE, 0U, 0U);
	COMMAND(CMD_SET_PACKET_TYPE, 0U);
	COMMAND(CMD_SET_RF_FREQUENCY, frf >> 24, frf >> 16, frf >> 8, frf);
	modulation(BW_23_4_KHZ);
	packet_params(0xFFU, false, CRC_OFF, false);
	reg_write(REG_SYNC_WORD, SYNC_0);
	reg_write(REG_SYNC_WORD + 1U, SYNC_1);
	irq_setup(IRQ_TX_DONE | IRQ_RX_DONE | IRQ_CRC_ERR | IRQ_SYNC_WORD_VALID | IRQ_TIMEOUT);
}

/* Over-the-air frame: preamble, sync word and the first bytes of payload[] */
static size_t make_frame(size_t len)
{
	memset(frame, 0x55, PREAMBLE_LEN);
	frame[PREAMBLE_LEN] = SYNC_0;
	frame[PREAMBLE_LEN + 1U] = SYNC_1;
	memcpy(&frame[HEADER_LEN], payload, len);

	return HEADER_LEN + len;
}

static void receive_frame(size_t len)
{
	zassert_ok(sx126x_emul_air_receive(radio, SOURCE_A, FREQ_HZ, BITRATE, frame,
					   make_frame(len), RSSI_DBM));
}

static void wait_irq(uint16_t irq)
{
	zassert_ok(k_sem_take(&dio1_rise, K_SECONDS(2)), "no interrupt");
	zassert_equal(irq_get(), irq, "status 0x%04x", irq_get());
	irq_clear(irq);
	zassert_equal(gpio_pin_get_dt(&dio1), 0);
}

static void assert_elapsed(int64_t start, int64_t end, size_t bytes)
{
	int64_t elapsed = end - start;
	int64_t expected = (int64_t)bytes * byte_ns();

	zassert_between_inclusive(elapsed, expected - 1000, expected + 2 * TICK_NS + 500000,
				  "elapsed %lld ns, expected %lld ns", (long long)elapsed,
				  (long long)expected);
}

static void *suite_setup(void)
{
	for (size_t i = 0U; i < sizeof(payload); i++) {
		/* No period of 256 bytes: a wrong turn of the buffer shows */
		payload[i] = (uint8_t)(i ^ (i >> 8) * 0x35U);
	}

	zassert_true(gpio_is_ready_dt(&busy));
	zassert_true(gpio_is_ready_dt(&dio1));
	gpio_init_callback(&dio1_cb, dio1_handler, BIT(dio1.pin));
	zassert_ok(gpio_add_callback_dt(&dio1, &dio1_cb));

	return NULL;
}

static void before(void *fixture)
{
	ARG_UNUSED(fixture);

	zassert_ok(gpio_pin_configure_dt(&busy, GPIO_INPUT));
	zassert_ok(gpio_pin_configure_dt(&dio1, GPIO_INPUT));
	zassert_ok(gpio_pin_interrupt_configure_dt(&dio1, GPIO_INT_EDGE_TO_ACTIVE));

	sx127x_emul_reset(peer);
	sx127x_emul_set_tx_callback(peer, NULL, NULL);
	sx126x_emul_set_tx_callback(radio, tx_cb, NULL);
	sx126x_emul_set_lora_tx_callback(radio, lora_tx_cb, NULL);
	sx126x_emul_set_cmd_callback(radio, NULL, NULL);
	sx126x_emul_set_noise_floor(radio, -120);
	sx126x_emul_set_revision(radio, SX126X_EMUL_REVISION_Y);
	sx126x_emul_set_len_match(radio, SX126X_EMUL_LEN_MATCH_POINTER);
	sx126x_emul_set_reset_to_sleep(radio, false);
	sx126x_emul_set_idle_noise(radio, true);
	sx126x_emul_set_xosc_fault(radio, false);
	sx126x_emul_reset(radio);

	/* Let carriers of a previous test fade out */
	k_msleep(1000);

	sx126x_emul_clear_faults(radio);
	sx126x_emul_clear_cmds(radio);
	k_sem_reset(&dio1_rise);
	memset(readback, 0, sizeof(readback));
	tx_stream_len = 0U;
	tx_end_count = 0U;
	lora_packet_count = 0U;
}

ZTEST(sx126x_emul, test_registers_and_buffer)
{
	uint8_t vals[4] = {1U, 2U, 3U, 4U};
	uint8_t status;
	uint8_t nop = CMD_GET_STATUS;

	zassert_equal(reg_read(REG_PKT_CTRL1), 0x21U);
	zassert_equal(reg_read(REG_PAYLOAD_LEN), 0x0FU);
	zassert_equal(reg_read(REG_SYNC_WORD), 0x97U);

	/* The buffer is a ring */
	buffer_write(254U, vals, sizeof(vals));
	zassert_equal(sx126x_emul_buffer_peek(radio, 255U), 2U);
	zassert_equal(sx126x_emul_buffer_peek(radio, 1U), 4U);
	buffer_read(254U, readback, sizeof(vals));
	zassert_mem_equal(readback, vals, sizeof(vals));

	/* SetPacketParams owns the length register */
	packet_params(77U, false, CRC_OFF, false);
	zassert_equal(reg_read(REG_PAYLOAD_LEN), 77U);

	transfer(&radio_spi, &nop, 1U, NULL, &status, 1U);
	zassert_equal(FIELD_GET(GENMASK(6, 4), status), SX126X_EMUL_MODE_STDBY_RC);
	zassert_equal(sx126x_emul_get_faults(radio), 0U);

	/* Unknown, truncated, not in this state */
	COMMAND(0x55U, 0U);
	zassert_equal(sx126x_emul_get_faults(radio), SX126X_EMUL_FAULT_COMMAND);
	sx126x_emul_clear_faults(radio);
	COMMAND(CMD_SET_RF_FREQUENCY, 0U, 0U);
	zassert_equal(sx126x_emul_get_faults(radio), SX126X_EMUL_FAULT_COMMAND);
	sx126x_emul_clear_faults(radio);
	set_tx(0U);
	zassert_equal(sx126x_emul_get_faults(radio), SX126X_EMUL_FAULT_COMMAND);
	zassert_equal(sx126x_emul_get_mode(radio), SX126X_EMUL_MODE_STDBY_RC);
}

ZTEST(sx126x_emul, test_recording)
{
	struct sx126x_emul_cmd cmd;

	COMMAND(CMD_SET_STANDBY, STANDBY_RC);
	irq_clear(0x0123U);
	zassert_equal(sx126x_emul_get_cmd_count(radio), 2U);
	zassert_ok(sx126x_emul_get_cmd(radio, 0U, &cmd));
	zassert_equal(cmd.opcode, CMD_SET_STANDBY);
	zassert_ok(sx126x_emul_get_cmd(radio, 1U, &cmd));
	zassert_equal(cmd.opcode, CMD_CLR_IRQ_STATUS);
	zassert_equal(cmd.mode, SX126X_EMUL_MODE_STDBY_RC);
	zassert_equal(cmd.len, 2U);
	zassert_equal(sys_get_be16(cmd.data), 0x0123U);
	zassert_equal(sx126x_emul_get_cmd(radio, 2U, &cmd), -ENOENT);

	for (size_t i = 0U; i < SX126X_EMUL_CMD_COUNT; i++) {
		irq_clear((uint16_t)i);
	}
	zassert_equal(sx126x_emul_get_cmd(radio, 1U, &cmd), -ENOENT, "overwritten");
	zassert_ok(sx126x_emul_get_cmd(radio, 2U, &cmd));
	zassert_equal(sys_get_be16(cmd.data), 0U);
}

ZTEST(sx126x_emul, test_busy)
{
	uint8_t errors[2];
	int64_t start;

	/* A board with a TCXO: the crystal the chip looks for after a reset is not there */
	query(CMD_GET_DEVICE_ERRORS, errors, sizeof(errors));
	zassert_equal(sys_get_be16(errors), ERROR_XOSC_START);

	COMMAND(CMD_SET_DIO3_AS_TCXO, 2U, 0U, 0x01U, 0x40U);
	COMMAND(CMD_CLR_DEVICE_ERRORS, 0U, 0U);
	start = now_ns();
	COMMAND(CMD_SET_STANDBY, STANDBY_XOSC);
	zassert_equal(gpio_pin_get_dt(&busy), 1);
	zassert_equal(sx126x_emul_get_faults(radio), 0U);

	/* Ignored while BUSY is high */
	transfer(&radio_spi, (const uint8_t[]){CMD_SET_STANDBY, STANDBY_RC}, 2U, NULL, NULL, 0U);
	zassert_equal(sx126x_emul_get_faults(radio), SX126X_EMUL_FAULT_BUSY);
	wait_ready();
	zassert_true(now_ns() - start >= TCXO_DELAY_MS * NSEC_PER_MSEC, "TCXO start");
	zassert_equal(sx126x_emul_get_mode(radio), SX126X_EMUL_MODE_STDBY_XOSC);
	query(CMD_GET_DEVICE_ERRORS, errors, sizeof(errors));
	zassert_equal(sys_get_be16(errors), 0U);

	/* The TCXO runs already */
	radio_config();
	set_tx(0U);
	zassert_equal(gpio_pin_get_dt(&busy), 1);
	k_busy_wait(105);
	zassert_equal(irq_get(), 0U, "accessible again");
	COMMAND(CMD_SET_STANDBY, STANDBY_XOSC);
	zassert_equal(gpio_pin_get_dt(&busy), 0);
	zassert_equal(sx126x_emul_get_mode(radio), SX126X_EMUL_MODE_STDBY_XOSC);
	zassert_equal(sx126x_emul_get_faults(radio), SX126X_EMUL_FAULT_BUSY);
}

ZTEST(sx126x_emul, test_sleep)
{
	const uint8_t retain[] = {1U, REG_RX_GAIN >> 8, REG_RX_GAIN & 0xFFU};

	radio_config();
	for (size_t i = 0U; i < sizeof(retain); i++) {
		reg_write(REG_RETENTION_LIST + i, retain[i]);
	}
	reg_write(REG_RX_GAIN, 0x96U);
	reg_write(REG_TX_MODULATION, 0x05U);
	buffer_write(0U, payload, 16U);

	COMMAND(CMD_SET_SLEEP, SLEEP_WARM);
	zassert_equal(sx126x_emul_get_mode(radio), SX126X_EMUL_MODE_SLEEP);
	k_msleep(20);
	zassert_equal(gpio_pin_get_dt(&busy), 1, "BUSY is high in sleep mode");

	wake_pulse();
	zassert_equal(gpio_pin_get_dt(&busy), 1);
	wait_ready();
	zassert_equal(sx126x_emul_get_mode(radio), SX126X_EMUL_MODE_STDBY_RC);
	zassert_equal(reg_read(REG_SYNC_WORD), SYNC_0);
	zassert_equal(reg_read(REG_RX_GAIN), 0x96U, "in the retention list");
	zassert_equal(reg_read(REG_TX_MODULATION), 0x01U, "not in the retention list");
	buffer_read(0U, readback, 16U);
	zassert_true(memcmp(readback, payload, 16U) != 0, "buffer retained");

	/* The base addresses are back to their reset value */
	packet_params(4U, false, CRC_OFF, false);
	set_tx(0U);
	wait_irq(IRQ_TX_DONE);
	zassert_equal(reg_read(REG_TX_ADDR_PTR), 0x84U);
	zassert_equal(sx126x_emul_get_faults(radio), 0U);

	/* NSS low again too early */
	COMMAND(CMD_SET_SLEEP, SLEEP_WARM);
	k_busy_wait(400);
	wake_pulse();
	zassert_equal(sx126x_emul_get_faults(radio), SX126X_EMUL_FAULT_SLEEP_ACCESS);
	zassert_equal(sx126x_emul_get_mode(radio), SX126X_EMUL_MODE_SLEEP);

	/* NSS low for 2 us only */
	sx126x_emul_clear_faults(radio);
	k_busy_wait(500);
	transfer(&radio_spi, (const uint8_t[]){CMD_GET_STATUS, 0U}, 2U, NULL, NULL, 0U);
	zassert_equal(sx126x_emul_get_faults(radio), SX126X_EMUL_FAULT_SHORT_WAKE);
	wait_ready();

	/* A cold start loses the configuration */
	COMMAND(CMD_SET_SLEEP, SLEEP_COLD);
	k_busy_wait(500);
	wake_pulse();
	wait_ready();
	zassert_equal(reg_read(REG_SYNC_WORD), 0x97U);
}

ZTEST(sx126x_emul, test_reset)
{
	radio_config();
	set_tx(0U);
	k_msleep(20);
	sx126x_emul_reset(radio);
	zassert_equal(tx_end_count, 1U);
	zassert_equal(gpio_pin_get_dt(&busy), 1);
	k_msleep(20);
	zassert_equal(gpio_pin_get_dt(&busy), 0, "starts by itself");
	zassert_equal(reg_read(REG_SYNC_WORD), 0x97U);

	/* As in the STM32WL when it was asleep */
	sx126x_emul_set_reset_to_sleep(radio, true);
	sx126x_emul_reset(radio);
	k_msleep(20);
	zassert_equal(gpio_pin_get_dt(&busy), 1);
	zassert_equal(sx126x_emul_get_mode(radio), SX126X_EMUL_MODE_SLEEP);
	wake_pulse();
	wait_ready();
	zassert_equal(sx126x_emul_get_mode(radio), SX126X_EMUL_MODE_STDBY_RC);
	zassert_equal(sx126x_emul_get_faults(radio), 0U);
}

ZTEST(sx126x_emul, test_tx)
{
	size_t len = make_frame(40U);
	int64_t start;

	radio_config();
	packet_params(40U, false, CRC_OFF, false);
	buffer_write(0U, payload, 40U);
	start = now_ns();
	set_tx(TIMEOUT_MS(1000U));
	wait_irq(IRQ_TX_DONE);
	assert_elapsed(start, dio1_rise_ns, len);
	zassert_equal(tx_stream_len, len);
	zassert_mem_equal(tx_stream, frame, len);
	zassert_equal(tx_end_count, 1U);
	zassert_equal(tx_bitrate, BITRATE);
	zassert_within(tx_freq_hz, FREQ_HZ, 1U);
	zassert_equal(sx126x_emul_get_mode(radio), SX126X_EMUL_MODE_STDBY_XOSC, "fallback mode");
	zassert_equal(reg_read(REG_TX_ADDR_PTR), 40U, "the end of the packet");

	/* Aborted: no TxDone */
	set_tx(0U);
	k_msleep(20);
	COMMAND(CMD_SET_STANDBY, STANDBY_XOSC);
	zassert_equal(tx_end_count, 2U);
	k_msleep(50);
	zassert_equal(irq_get(), 0U);

	/* A timeout ends in standby on the RC oscillator, whatever the fallback mode */
	set_tx(TIMEOUT_MS(20U));
	wait_irq(IRQ_TIMEOUT);
	zassert_equal(sx126x_emul_get_mode(radio), SX126X_EMUL_MODE_STDBY_RC);
	zassert_equal(sx126x_emul_get_faults(radio), 0U);

	/* A continuous wave never ends and carries no bytes */
	tx_stream_len = 0U;
	COMMAND(CMD_SET_TX_CW);
	k_msleep(100);
	zassert_equal(sx126x_emul_get_mode(radio), SX126X_EMUL_MODE_TX);
	zassert_equal(tx_stream_len, 0U);
}

/* Send payload[] in one packet, moving the length while it is on air */
static void send_long(void)
{
	uint32_t total = 255U;
	uint32_t done = 0U;
	uint8_t last = 0U;

	packet_params(255U, false, CRC_OFF, false);
	buffer_write(0U, payload, 255U);
	set_tx(0U);
	reg_write(REG_PKT_CTRL1, reg_read(REG_PKT_CTRL1) | INFINITE_SEQUENCE);

	while (total < LONG_LEN && irq_get() == 0U) {
		uint8_t ptr;
		size_t len;

		k_msleep(100);
		ptr = reg_read(REG_TX_ADDR_PTR);
		done += (uint8_t)(ptr - last);
		last = ptr;
		len = MIN(256U - MARGIN - (total - done), LONG_LEN - total);
		buffer_write((uint8_t)total, &payload[total], len);
		total += len;
		reg_write(REG_PAYLOAD_LEN, (uint8_t)total);
	}

	wait_irq(IRQ_TX_DONE);
	reg_write(REG_PKT_CTRL1, reg_read(REG_PKT_CTRL1) & ~INFINITE_SEQUENCE);
}

ZTEST(sx126x_emul, test_tx_long)
{
	static const enum sx126x_emul_len_match matches[] = {
		SX126X_EMUL_LEN_MATCH_POINTER,
		SX126X_EMUL_LEN_MATCH_LAST_BYTE,
	};
	size_t len = make_frame(LONG_LEN);

	radio_config();
	ARRAY_FOR_EACH(matches, i) {
		sx126x_emul_set_len_match(radio, matches[i]);
		tx_stream_len = 0U;
		send_long();
		zassert_equal(tx_stream_len, len, "%zu bytes on air", tx_stream_len);
		zassert_mem_equal(tx_stream, frame, len);
		/* 1 past the end, and kept in standby */
		zassert_equal(reg_read(REG_TX_ADDR_PTR), (uint8_t)(LONG_LEN + 1U));
		COMMAND(CMD_SET_STANDBY, STANDBY_XOSC);
		zassert_equal(reg_read(REG_TX_ADDR_PTR), (uint8_t)(LONG_LEN + 1U));
	}

	/* Revision Z keeps the length SetTx found */
	sx126x_emul_set_revision(radio, SX126X_EMUL_REVISION_Z);
	tx_stream_len = 0U;
	send_long();
	zassert_equal(tx_stream_len, HEADER_LEN + 255U);
	zassert_mem_equal(tx_stream, frame, tx_stream_len);
	zassert_equal(sx126x_emul_get_faults(radio), 0U);
}

ZTEST(sx126x_emul, test_infinite_sequence_left_set)
{
	radio_config();
	reg_write(REG_PKT_CTRL1, reg_read(REG_PKT_CTRL1) | INFINITE_SEQUENCE);
	packet_params(10U, false, CRC_OFF, false);
	set_tx(0U);
	zassert_equal(sx126x_emul_get_faults(radio), SX126X_EMUL_FAULT_INFINITE_SEQUENCE);
	k_msleep(400);
	zassert_equal(irq_get(), 0U, "the packet ended");
	zassert_true(tx_stream_len > HEADER_LEN + 256U);
	COMMAND(CMD_SET_STANDBY, STANDBY_XOSC);

	sx126x_emul_clear_faults(radio);
	set_rx(RX_CONTINUOUS);
	zassert_equal(sx126x_emul_get_faults(radio), SX126X_EMUL_FAULT_INFINITE_SEQUENCE);
	COMMAND(CMD_SET_STANDBY, STANDBY_XOSC);

	sx126x_emul_clear_faults(radio);
	COMMAND(CMD_SET_SLEEP, SLEEP_WARM);
	zassert_equal(sx126x_emul_get_faults(radio), SX126X_EMUL_FAULT_INFINITE_SEQUENCE);
}

ZTEST(sx126x_emul, test_rx)
{
	uint8_t vals[3];
	int64_t start;

	radio_config();
	packet_params(20U, false, CRC_OFF, false);
	set_rx(RX_CONTINUOUS);
	k_busy_wait(RSSI_START_US);
	query(CMD_GET_RSSI_INST, vals, 1U);
	zassert_equal(vals[0], 240U);

	start = now_ns();
	receive_frame(20U);
	query(CMD_GET_RSSI_INST, vals, 1U);
	zassert_equal(vals[0], -2 * RSSI_DBM);

	zassert_ok(k_sem_take(&dio1_rise, K_SECONDS(1)), "no sync word");
	assert_elapsed(start, dio1_rise_ns, HEADER_LEN);
	irq_clear(IRQ_SYNC_WORD_VALID);
	wait_irq(IRQ_RX_DONE);
	assert_elapsed(start, dio1_rise_ns, HEADER_LEN + 20U);
	query(CMD_GET_RX_BUFFER_STATUS, vals, 2U);
	zassert_equal(vals[0], 20U);
	zassert_equal(vals[1], 0U);
	query(CMD_GET_PACKET_STATUS, vals, 3U);
	zassert_equal(vals[1], -2 * RSSI_DBM);
	buffer_read(0U, readback, 20U);
	zassert_mem_equal(readback, payload, 20U);

	/* Continuous reception goes on, the next packet is stored after this one */
	zassert_equal(sx126x_emul_get_mode(radio), SX126X_EMUL_MODE_RX);
	receive_frame(20U);
	k_msleep(50);
	zassert_equal(irq_get(), IRQ_SYNC_WORD_VALID | IRQ_RX_DONE);
	query(CMD_GET_RX_BUFFER_STATUS, vals, 2U);
	zassert_equal(vals[0], 20U);
	zassert_equal(vals[1], 20U);
	irq_clear(IRQ_ALL);

	/* Single reception ends in the fallback mode */
	set_rx(TIMEOUT_MS(500U));
	receive_frame(20U);
	k_msleep(50);
	zassert_equal(irq_get(), IRQ_SYNC_WORD_VALID | IRQ_RX_DONE);
	zassert_equal(sx126x_emul_get_mode(radio), SX126X_EMUL_MODE_STDBY_XOSC);
	irq_clear(IRQ_ALL);

	/* Not listening */
	receive_frame(20U);
	k_msleep(50);
	zassert_equal(irq_get(), 0U);

	k_sem_reset(&dio1_rise);
	set_rx(TIMEOUT_MS(50U));
	wait_irq(IRQ_TIMEOUT);
	zassert_equal(sx126x_emul_get_mode(radio), SX126X_EMUL_MODE_STDBY_RC);
	zassert_equal(sx126x_emul_get_faults(radio), 0U);
}

/* The receiver reports no signal until some time after SetRx, the longer the narrower it is */
ZTEST(sx126x_emul, test_rssi_start)
{
	static const struct {
		uint8_t bandwidth;
		uint32_t start_us;
	} cases[] = {
		{0x1EU, 1284U}, {0x1DU, 714U}, {0x15U, 620U}, {0x14U, 384U},
		{0x13U, 267U},  {0x1AU, 220U}, {0x0AU, 196U}, {0x09U, 173U},
	};
	static const uint8_t get_rssi[] = {CMD_GET_RSSI_INST, 0U};
	uint8_t rssi;

	radio_config();
	packet_params(255U, false, CRC_OFF, false);
	zassert_ok(sx126x_emul_air_receive(radio, SOURCE_A, FREQ_HZ, BITRATE, frame,
					   make_frame(200U), RSSI_DBM));
	ARRAY_FOR_EACH_PTR(cases, c) {
		modulation(c->bandwidth);
		COMMAND(CMD_SET_RX, 0xFFU, 0xFFU, 0xFFU);
		/* Not after a look at BUSY, which only changes on ticks */
		k_busy_wait(c->start_us - 2U);
		transfer(&radio_spi, get_rssi, sizeof(get_rssi), NULL, &rssi, 1U);
		zassert_equal(rssi, RSSI_LOWEST, "too early, 0x%02x", c->bandwidth);
		k_busy_wait(4U);
		transfer(&radio_spi, get_rssi, sizeof(get_rssi), NULL, &rssi, 1U);
		zassert_equal(rssi, -2 * RSSI_DBM, "0x%02x", c->bandwidth);
		COMMAND(CMD_SET_STANDBY, STANDBY_XOSC);
	}

	/* Later when the TCXO has to start first */
	modulation(BW_23_4_KHZ);
	COMMAND(CMD_SET_STANDBY, STANDBY_RC);
	COMMAND(CMD_SET_RX, 0xFFU, 0xFFU, 0xFFU);
	k_busy_wait(TCXO_DELAY_MS * USEC_PER_MSEC + RSSI_START_US - 50U);
	transfer(&radio_spi, get_rssi, sizeof(get_rssi), NULL, &rssi, 1U);
	zassert_equal(rssi, RSSI_LOWEST);
	k_busy_wait(100U);
	transfer(&radio_spi, get_rssi, sizeof(get_rssi), NULL, &rssi, 1U);
	zassert_equal(rssi, -2 * RSSI_DBM);
	zassert_equal(sx126x_emul_get_faults(radio), 0U);

	/* No such bandwidth */
	COMMAND(CMD_SET_STANDBY, STANDBY_XOSC);
	modulation(0x10U);
	zassert_equal(sx126x_emul_get_faults(radio), SX126X_EMUL_FAULT_COMMAND);
}

static void start_long_rx(void)
{
	packet_params(255U, false, CRC_OFF, false);
	irq_clear(IRQ_ALL);
	k_sem_reset(&dio1_rise);
	set_rx(RX_CONTINUOUS);
	receive_frame(LONG_LEN);
	wait_irq(IRQ_SYNC_WORD_VALID);
}

ZTEST(sx126x_emul, test_rx_long)
{
	static const enum sx126x_emul_len_match matches[] = {
		SX126X_EMUL_LEN_MATCH_POINTER,
		SX126X_EMUL_LEN_MATCH_LAST_BYTE,
	};

	radio_config();
	/* Receptions work so on both revisions */
	sx126x_emul_set_revision(radio, SX126X_EMUL_REVISION_Z);
	/* Nor does the pointer move on past the end of the packet */
	sx126x_emul_set_idle_noise(radio, false);
	ARRAY_FOR_EACH(matches, i) {
		uint32_t done = 0U;

		sx126x_emul_set_len_match(radio, matches[i]);
		start_long_rx();
		while (done < LONG_LEN) {
			uint8_t ptr;
			size_t len;

			k_msleep(50);
			ptr = reg_read(REG_RX_ADDR_PTR);
			len = (uint8_t)(ptr - (uint8_t)done);
			zassert_true(done + len <= LONG_LEN);
			buffer_read((uint8_t)done, &readback[done], len);
			reg_write(REG_PAYLOAD_LEN, (uint8_t)(ptr - MARGIN));
			done += len;
			zassert_equal(irq_get(), 0U, "ended after %u bytes", done);
		}

		zassert_mem_equal(readback, payload, LONG_LEN);
		COMMAND(CMD_SET_STANDBY, STANDBY_XOSC);
		k_msleep(100);
	}

	/* Nobody moves the length: the packet ends there, with nothing overwritten */
	start_long_rx();
	wait_irq(IRQ_RX_DONE);
	zassert_equal(reg_read(REG_RX_ADDR_PTR), 255U);
	buffer_read(0U, readback, 255U);
	zassert_mem_equal(readback, payload, 255U);
	zassert_equal(sx126x_emul_get_faults(radio), 0U);
}

ZTEST(sx126x_emul, test_len_match_readings)
{
	radio_config();

	/* One byte behind the pointer: a whole buffer later, or at once */
	start_long_rx();
	k_msleep(50);
	reg_write(REG_PAYLOAD_LEN, reg_read(REG_RX_ADDR_PTR) - 1U);
	zassert_equal(irq_get(), 0U);
	k_msleep(100);
	zassert_equal(irq_get(), 0U);
	COMMAND(CMD_SET_STANDBY, STANDBY_XOSC);
	k_msleep(1000);

	sx126x_emul_set_len_match(radio, SX126X_EMUL_LEN_MATCH_LAST_BYTE);
	start_long_rx();
	k_msleep(50);
	reg_write(REG_PAYLOAD_LEN, reg_read(REG_RX_ADDR_PTR) - 1U);
	zassert_equal(irq_get(), IRQ_RX_DONE);
}

ZTEST(sx126x_emul, test_rx_impaired)
{
	uint8_t rssi;

	radio_config();
	packet_params(20U, false, CRC_OFF, false);
	set_rx(RX_CONTINUOUS);
	k_busy_wait(RSSI_START_US);

	/* Other channel, then other bit rate */
	zassert_ok(sx126x_emul_air_receive(radio, SOURCE_A, FREQ_HZ + 100000U, BITRATE, frame,
					   make_frame(20U), RSSI_DBM));
	query(CMD_GET_RSSI_INST, &rssi, 1U);
	zassert_equal(rssi, 240U);
	k_msleep(50);
	zassert_ok(sx126x_emul_air_receive(radio, SOURCE_A, FREQ_HZ, BITRATE * 2U, frame,
					   make_frame(20U), RSSI_DBM));
	query(CMD_GET_RSSI_INST, &rssi, 1U);
	zassert_equal(rssi, -2 * RSSI_DBM);
	k_msleep(50);
	zassert_equal(irq_get(), 0U);

	/* A second transmitter starts during the payload of the first one */
	receive_frame(20U);
	wait_irq(IRQ_SYNC_WORD_VALID);
	zassert_ok(sx126x_emul_air_receive(radio, SOURCE_B, FREQ_HZ, BITRATE, frame,
					   make_frame(20U), RSSI_DBM));
	wait_irq(IRQ_RX_DONE);
	buffer_read(0U, readback, 20U);
	zassert_true(memcmp(readback, payload, 20U) != 0, "overlapped bytes received intact");
}

/* The receiver takes noise for the rest of a packet when the carrier ends too early */
ZTEST(sx126x_emul, test_rx_noise)
{
	const uint8_t len = 100U;
	int64_t start;
	uint8_t rssi;

	for (unsigned int i = 0U; i < 2U; i++) {
		bool noise = (i == 0U);

		radio_config();
		sx126x_emul_set_idle_noise(radio, noise);
		packet_params(len, false, CRC_OFF, false);
		irq_clear(IRQ_ALL);
		k_sem_reset(&dio1_rise);
		set_rx(RX_CONTINUOUS);
		start = now_ns();
		receive_frame(30U);
		wait_irq(IRQ_SYNC_WORD_VALID);

		if (!noise) {
			k_msleep(200);
			zassert_equal(irq_get(), 0U);
			zassert_equal(reg_read(REG_RX_ADDR_PTR), 30U);
			COMMAND(CMD_SET_STANDBY, STANDBY_XOSC);
			continue;
		}

		wait_irq(IRQ_RX_DONE);
		/* The noise starts within the two bytes, or ticks, the carrier may take to go on */
		zassert_between_inclusive(dio1_rise_ns - start,
					  (int64_t)(HEADER_LEN + len) * byte_ns(),
					  (int64_t)(HEADER_LEN + len) * byte_ns() +
						  MAX(2 * byte_ns(), 2 * TICK_NS) + 2 * TICK_NS);
		buffer_read(0U, readback, len);
		zassert_mem_equal(readback, payload, 30U);
		zassert_true(memcmp(&readback[30], &payload[30], len - 30U) != 0);
		query(CMD_GET_RSSI_INST, &rssi, 1U);
		zassert_equal(rssi, 240U, "No carrier");

		/* It does not pass for a packet */
		k_msleep(500);
		zassert_equal(irq_get(), 0U);
		COMMAND(CMD_SET_STANDBY, STANDBY_XOSC);
	}

	zassert_equal(sx126x_emul_get_faults(radio), 0U);
}

/* The sleep phases lose what sleep mode does */
ZTEST(sx126x_emul, test_duty_cycle)
{
	radio_config();
	reg_write(REG_TX_MODULATION, 0x05U);
	/* 20 ms on, 30 ms asleep, in steps of 15.625 us */
	COMMAND(CMD_SET_RX_DUTY_CYCLE, 0x00U, 0x05U, 0x00U, 0x00U, 0x07U, 0x80U);
	zassert_equal(sx126x_emul_get_mode(radio), SX126X_EMUL_MODE_RX);
	k_msleep(100);
	COMMAND(CMD_SET_STANDBY, STANDBY_XOSC);
	zassert_equal(reg_read(REG_SYNC_WORD), SYNC_0);
	zassert_equal(reg_read(REG_TX_MODULATION), 0x01U);

	packet_params(4U, false, CRC_OFF, false);
	set_tx(0U);
	wait_irq(IRQ_TX_DONE);
	zassert_equal(reg_read(REG_TX_ADDR_PTR), 0x84U);
	zassert_equal(sx126x_emul_get_faults(radio), 0U);
}

/* A TCXO that does not start */
ZTEST(sx126x_emul, test_xosc_fault)
{
	uint8_t errors[2];

	radio_config();
	query(CMD_GET_DEVICE_ERRORS, errors, sizeof(errors));
	zassert_equal(sys_get_be16(errors), 0U);

	sx126x_emul_set_xosc_fault(radio, true);
	COMMAND(CMD_SET_STANDBY, STANDBY_RC);
	COMMAND(CMD_SET_STANDBY, STANDBY_XOSC);
	query(CMD_GET_DEVICE_ERRORS, errors, sizeof(errors));
	zassert_equal(sys_get_be16(errors), ERROR_XOSC_START);
}

/* One transfer fails, without or with an effect on the chip */
ZTEST(sx126x_emul, test_transfer_fault)
{
	const uint8_t write[] = {CMD_WRITE_REGISTER, REG_SYNC_WORD >> 8, REG_SYNC_WORD & 0xFFU,
				 0x12U};
	const struct spi_buf buf = {.buf = (void *)write, .len = sizeof(write)};
	const struct spi_buf_set set = {.buffers = &buf, .count = 1U};

	radio_config();
	sx126x_emul_fail_transfer(radio, SX126X_EMUL_TRANSFER_LOST);
	zassert_equal(spi_write_dt(&radio_spi, &set), -EIO);
	zassert_equal(reg_read(REG_SYNC_WORD), SYNC_0);
	sx126x_emul_fail_transfer(radio, SX126X_EMUL_TRANSFER_REPORTED);
	zassert_equal(spi_write_dt(&radio_spi, &set), -EIO);
	wait_ready();
	zassert_equal(reg_read(REG_SYNC_WORD), 0x12U);
}

/* A second interrupt comes between the read of the status and its clearing */
static void raise_on_clear(const struct emul *target, const struct sx126x_emul_cmd *cmd,
			   void *user_data)
{
	ARG_UNUSED(user_data);

	if (cmd->opcode == CMD_CLR_IRQ_STATUS) {
		sx126x_emul_raise_irq(target, IRQ_RX_DONE | IRQ_PREAMBLE_DETECTED);
	}
}

ZTEST(sx126x_emul, test_dio1_level)
{
	radio_config();
	sx126x_emul_raise_irq(radio, IRQ_SYNC_WORD_VALID);
	zassert_ok(k_sem_take(&dio1_rise, K_NO_WAIT));

	sx126x_emul_set_cmd_callback(radio, raise_on_clear, NULL);
	irq_clear(IRQ_SYNC_WORD_VALID);
	zassert_equal(irq_get(), IRQ_RX_DONE, "PreambleDetected is not enabled");
	zassert_equal(gpio_pin_get_dt(&dio1), 1);
	zassert_equal(k_sem_take(&dio1_rise, K_NO_WAIT), -EBUSY, "edge while high");
}

static void peer_write(uint8_t addr, const uint8_t *vals, size_t len)
{
	uint8_t cmd = addr | 0x80U;

	transfer(&peer_spi, &cmd, 1U, vals, NULL, len);
}

static void peer_write_reg(uint8_t addr, uint8_t val)
{
	peer_write(addr, &val, 1U);
}

static uint8_t peer_read_reg(uint8_t addr)
{
	uint8_t val;

	transfer(&peer_spi, &addr, 1U, NULL, &val, 1U);

	return val;
}

/* Variable length, whitening and CRC-16-CCITT on both sides */
static void link_config(void)
{
	uint32_t frf = (uint32_t)(((uint64_t)FREQ_HZ << 19) / 32000000ULL);
	uint16_t br = 32000000U / BITRATE;
	const uint8_t regs[][2] = {
		{PEER_REG_OPMODE, PEER_OPMODE_STANDBY},
		{0x02U, br >> 8},
		{0x03U, br & 0xFFU},
		{0x06U, frf >> 16},
		{0x07U, (frf >> 8) & 0xFFU},
		{0x08U, frf & 0xFFU},
		/* Preamble detector of 3 bytes, preamble, sync word of 2 bytes */
		{0x1FU, 0xCFU},
		{0x25U, 0U},
		{0x26U, PREAMBLE_LEN},
		{0x27U, 0x11U},
		{0x28U, SYNC_0},
		{0x29U, SYNC_1},
		{0x30U, 0xD0U},
		{0x31U, 0x40U},
		{0x32U, 0xFFU},
		{PEER_REG_FIFOTHRESH, 0x8FU},
	};

	ARRAY_FOR_EACH(regs, i) {
		peer_write_reg(regs[i][0], regs[i][1]);
	}

	radio_config();
	packet_params(0xFFU, true, CRC_2_BYTES_INV, true);
	/* Whitening seed 0x1FF */
	reg_write(REG_PKT_CTRL1, reg_read(REG_PKT_CTRL1) | BIT(0));
	reg_write(REG_PKT_CTRL1 + 1U, 0xFFU);
}

ZTEST(sx126x_emul, test_from_sx1276)
{
	uint8_t vals[2];
	uint8_t len = 30U;

	link_config();
	set_rx(RX_CONTINUOUS);

	sx127x_emul_set_tx_callback(peer, peer_tx_cb, NULL);
	peer_write(PEER_REG_FIFO, &len, 1U);
	peer_write(PEER_REG_FIFO, payload, len);
	peer_write_reg(PEER_REG_OPMODE, PEER_OPMODE_TX);

	wait_irq(IRQ_SYNC_WORD_VALID);
	wait_irq(IRQ_RX_DONE);
	query(CMD_GET_RX_BUFFER_STATUS, vals, sizeof(vals));
	zassert_equal(vals[0], len);
	buffer_read(vals[1], readback, len);
	zassert_mem_equal(readback, payload, len);
}

ZTEST(sx126x_emul, test_to_sx1276)
{
	uint8_t len = 30U;

	link_config();
	peer_write_reg(PEER_REG_OPMODE, PEER_OPMODE_RX);

	sx126x_emul_set_tx_callback(radio, radio_tx_cb, NULL);
	packet_params(len, true, CRC_2_BYTES_INV, true);
	buffer_write(0U, payload, len);
	set_tx(0U);
	wait_irq(IRQ_TX_DONE);
	k_msleep(20);

	zassert_true((peer_read_reg(PEER_REG_IRQFLAGS2) & PEER_PAYLOAD_READY) != 0U);
	zassert_equal(peer_read_reg(PEER_REG_FIFO), len);
	for (size_t i = 0U; i < len; i++) {
		readback[i] = peer_read_reg(PEER_REG_FIFO);
	}
	zassert_mem_equal(readback, payload, len);
}

ZTEST(sx126x_emul, test_crc_error)
{
	uint8_t bad[] = {0x55U, 0x55U, 0x55U, SYNC_0, SYNC_1, 2U, 0x12U, 0x34U, 0U, 0U};

	radio_config();
	packet_params(0xFFU, true, CRC_2_BYTES_INV, false);
	set_rx(RX_CONTINUOUS);
	zassert_ok(sx126x_emul_air_receive(radio, SOURCE_A, FREQ_HZ, BITRATE, bad, sizeof(bad),
					   RSSI_DBM));
	k_msleep(50);
	zassert_equal(irq_get(), IRQ_SYNC_WORD_VALID | IRQ_RX_DONE | IRQ_CRC_ERR);
}

/* Bandwidth codes of SetModulationParams */
#define LORA_BW_7_8_KHZ 0x00U
#define LORA_BW_62_KHZ  0x03U
#define LORA_BW_125_KHZ 0x04U
#define LORA_BW_500_KHZ 0x06U

/* SF7, 125 kHz, 4/5, 8 symbols of preamble, header and CRC, for packets of up to len bytes */
static void lora_radio_config(uint8_t len)
{
	radio_config();
	COMMAND(CMD_SET_PACKET_TYPE, 1U);
	COMMAND(CMD_SET_MODULATION, 7U, LORA_BW_125_KHZ, 1U, 0U);
	COMMAND(CMD_SET_PACKET_PARAMS, 0U, 8U, 0U, len, 1U, 0U);
	irq_setup(IRQ_TX_DONE | IRQ_RX_DONE | IRQ_CRC_ERR | IRQ_HEADER_VALID | IRQ_TIMEOUT);
	irq_clear(IRQ_ALL);
	k_sem_reset(&dio1_rise);
}

/* A packet sent as lora_radio_config() sets the radio */
static struct sx127x_emul_lora_params lora_params_default(void)
{
	return (struct sx127x_emul_lora_params){
		.bandwidth_hz = 125000U,
		.preamble_len = 8U,
		.spreading_factor = 7U,
		.coding_rate = 1U,
		.sync_word = 0x12U,
		.crc = true,
	};
}

/* Member by member: the padding of the structure has no defined value */
static void check_lora_params(const struct sx127x_emul_lora_params *params,
			      const struct sx127x_emul_lora_params *expected)
{
	zassert_equal(params->bandwidth_hz, expected->bandwidth_hz, "%u Hz", params->bandwidth_hz);
	zassert_equal(params->preamble_len, expected->preamble_len, "%u symbols",
		      params->preamble_len);
	zassert_equal(params->spreading_factor, expected->spreading_factor, "SF%u",
		      params->spreading_factor);
	zassert_equal(params->coding_rate, expected->coding_rate, "4/%u", params->coding_rate + 4U);
	zassert_equal(params->sync_word, expected->sync_word, "0x%02x", params->sync_word);
	zassert_equal(params->implicit_header, expected->implicit_header);
	zassert_equal(params->crc, expected->crc);
	zassert_equal(params->iq_inverted, expected->iq_inverted);
	zassert_equal(params->low_data_rate_optimize, expected->low_data_rate_optimize);
}

static void receive_lora(const struct sx127x_emul_lora_params *params, uint32_t freq_hz, size_t len,
			 int16_t rssi)
{
	zassert_ok(sx126x_emul_air_receive_lora(radio, SOURCE_A, freq_hz, params, payload, len,
						rssi));
}

/* A LoRa packet is on air for its time, with the modulation the chip is set to */
ZTEST(sx126x_emul, test_lora_tx)
{
	struct sx127x_emul_lora_params expected = lora_params_default();
	int64_t start;

	lora_radio_config(20U);
	reg_write(REG_LORA_SYNC_WORD, 0x14U);
	reg_write(REG_LORA_SYNC_WORD + 1U, 0x24U);
	buffer_write(0U, payload, 20U);
	/* 8 symbols of preamble and 20 bytes take 56.576 ms */
	zassert_equal(sx126x_emul_lora_airtime_ns(&expected, 20U), 56576000LL);
	start = now_ns();
	set_tx(0U);
	k_msleep(20);
	zassert_equal(lora_packet_count, 1U, "given when it starts");
	wait_irq(IRQ_TX_DONE);
	zassert_between_inclusive(dio1_rise_ns - start, 56576000LL,
				  56576000LL + 2 * TICK_NS + 500000, "%lld ns",
				  (long long)(dio1_rise_ns - start));
	zassert_equal(tx_stream_len, 0U);
	zassert_equal(lora_packet_count, 1U);
	zassert_equal(lora_packet_len, 20U);
	zassert_mem_equal(lora_packet, payload, 20U);
	check_lora_params(&lora_params, &expected);
	zassert_within(lora_freq_hz, FREQ_HZ, 1U);
	zassert_equal(sx126x_emul_get_mode(radio), SX126X_EMUL_MODE_STDBY_XOSC);

	/* All other settings, from another place of the buffer */
	COMMAND(CMD_SET_BUFFER_BASE, 250U, 0U);
	buffer_write(250U, &payload[100], 30U);
	COMMAND(CMD_SET_MODULATION, 12U, LORA_BW_62_KHZ, 4U, 1U);
	COMMAND(CMD_SET_PACKET_PARAMS, 0U, 10U, 1U, 30U, 0U, 1U);
	reg_write(REG_LORA_SYNC_WORD, 0x34U);
	reg_write(REG_LORA_SYNC_WORD + 1U, 0x44U);
	expected = (struct sx127x_emul_lora_params){
		.bandwidth_hz = 62500U,
		.preamble_len = 10U,
		.spreading_factor = 12U,
		.coding_rate = 4U,
		.sync_word = 0x34U,
		.implicit_header = true,
		.iq_inverted = true,
		.low_data_rate_optimize = true,
	};
	set_tx(0U);
	k_msleep(20);
	zassert_equal(lora_packet_count, 2U);
	zassert_equal(lora_packet_len, 30U);
	zassert_mem_equal(lora_packet, &payload[100], 30U);
	check_lora_params(&lora_params, &expected);

	/* Aborted */
	COMMAND(CMD_SET_STANDBY, STANDBY_XOSC);
	zassert_equal(irq_get(), 0U);

	/* No such coding rate */
	COMMAND(CMD_SET_MODULATION, 7U, LORA_BW_125_KHZ, 5U, 0U);
	zassert_equal(sx126x_emul_get_faults(radio), SX126X_EMUL_FAULT_COMMAND);
}

/* A modulation the chip does not have is refused, and leaves the one before */
ZTEST(sx126x_emul, test_lora_invalid_modulation)
{
	static const uint8_t invalid[][4] = {
		/* Spreading factor, bandwidth and coding rate */
		{4U, LORA_BW_125_KHZ, 1U, 0U},
		{8U, 0x07U, 2U, 0U},
		{8U, 0xFFU, 2U, 0U},
		{8U, LORA_BW_500_KHZ, 0U, 1U},
	};
	struct sx127x_emul_lora_params params = lora_params_default();

	lora_radio_config(255U);
	COMMAND(CMD_SET_LORA_SYMB_NUM, 0U);
	reg_write(REG_LORA_SYNC_WORD, 0x14U);
	reg_write(REG_LORA_SYNC_WORD + 1U, 0x24U);
	ARRAY_FOR_EACH(invalid, i) {
		command(CMD_SET_MODULATION, invalid[i], sizeof(invalid[i]));
		zassert_equal(sx126x_emul_get_faults(radio), SX126X_EMUL_FAULT_COMMAND);
		sx126x_emul_clear_faults(radio);

		set_rx(RX_CONTINUOUS);
		receive_lora(&params, FREQ_HZ, 20U, RSSI_DBM);
		wait_irq(IRQ_RX_DONE | IRQ_HEADER_VALID);
		COMMAND(CMD_SET_STANDBY, STANDBY_XOSC);
	}
	zassert_equal(sx126x_emul_get_faults(radio), 0U);
}

static void check_lora_packet(uint8_t start, uint8_t len, int16_t rssi, int8_t snr)
{
	uint8_t vals[3];

	query(CMD_GET_RX_BUFFER_STATUS, vals, 2U);
	zassert_equal(vals[0], len);
	zassert_equal(vals[1], start);
	buffer_read(start, readback, len);
	zassert_mem_equal(readback, payload, len);
	query(CMD_GET_PACKET_STATUS, vals, 3U);
	zassert_equal(vals[0], -2 * rssi, "RSSI %u", vals[0]);
	zassert_equal((int8_t)vals[1], 4 * snr, "SNR %d", (int8_t)vals[1]);
}

ZTEST(sx126x_emul, test_lora_rx)
{
	struct sx127x_emul_lora_params params = lora_params_default();
	int64_t start;
	uint8_t val;

	lora_radio_config(40U);
	COMMAND(CMD_SET_LORA_SYMB_NUM, 0U);
	reg_write(REG_LORA_SYNC_WORD, 0x14U);
	reg_write(REG_LORA_SYNC_WORD + 1U, 0x24U);

	/* In a continuous reception, packets are stored one after the other */
	set_rx(RX_CONTINUOUS);
	start = now_ns();
	receive_lora(&params, FREQ_HZ, 20U, RSSI_DBM);
	k_msleep(20);
	query(CMD_GET_RSSI_INST, &val, 1U);
	zassert_equal(val, -2 * RSSI_DBM, "Carrier");
	wait_irq(IRQ_RX_DONE | IRQ_HEADER_VALID);
	zassert_between_inclusive(dio1_rise_ns - start, 56576000LL,
				  56576000LL + 2 * TICK_NS + 500000);
	check_lora_packet(0U, 20U, RSSI_DBM, 10);
	query(CMD_GET_RSSI_INST, &val, 1U);
	zassert_equal(val, 240U, "No carrier");
	receive_lora(&params, FREQ_HZ, 40U, -115);
	wait_irq(IRQ_RX_DONE | IRQ_HEADER_VALID);
	check_lora_packet(20U, 40U, -115, 5);
	/* Below the noise, which is what the channel measures */
	receive_lora(&params, FREQ_HZ, 10U, -126);
	wait_irq(IRQ_RX_DONE | IRQ_HEADER_VALID);
	check_lora_packet(60U, 10U, -120, -6);

	/* Not received: too long, or not what the receiver is set to */
	receive_lora(&params, FREQ_HZ, 41U, RSSI_DBM);
	k_msleep(200);
	receive_lora(&params, FREQ_HZ + 100000U, 20U, RSSI_DBM);
	k_msleep(200);
	for (unsigned int i = 0U; i < 5U; i++) {
		params = lora_params_default();
		params.bandwidth_hz = (i == 0U) ? 250000U : params.bandwidth_hz;
		params.spreading_factor = (i == 1U) ? 8U : params.spreading_factor;
		params.sync_word = (i == 2U) ? 0x34U : params.sync_word;
		params.iq_inverted = (i == 3U);
		params.implicit_header = (i == 4U);
		receive_lora(&params, FREQ_HZ, 20U, RSSI_DBM);
		k_msleep(200);
	}
	zassert_equal(irq_get(), 0U);

	/* Listening too late for the preamble */
	params = lora_params_default();
	COMMAND(CMD_SET_STANDBY, STANDBY_XOSC);
	receive_lora(&params, FREQ_HZ, 20U, RSSI_DBM);
	k_msleep(20);
	set_rx(RX_CONTINUOUS);
	k_msleep(200);
	zassert_equal(irq_get(), 0U);

	/* Two at a time */
	receive_lora(&params, FREQ_HZ, 20U, RSSI_DBM);
	k_msleep(20);
	receive_lora(&params, FREQ_HZ, 20U, RSSI_DBM);
	wait_irq(IRQ_RX_DONE | IRQ_HEADER_VALID | IRQ_CRC_ERR);
	wait_irq(IRQ_RX_DONE | IRQ_HEADER_VALID | IRQ_CRC_ERR);
	COMMAND(CMD_SET_STANDBY, STANDBY_XOSC);

	params.coding_rate = 0U;
	zassert_equal(sx126x_emul_air_receive_lora(radio, SOURCE_A, FREQ_HZ, &params, payload, 20U,
						   RSSI_DBM),
		      -EINVAL);
	zassert_equal(sx126x_emul_get_faults(radio), 0U);
}

/* A reception of one packet ends with it, or with its timeout if no packet has started */
ZTEST(sx126x_emul, test_lora_rx_timeout)
{
	struct sx127x_emul_lora_params params = lora_params_default();
	int64_t start;

	lora_radio_config(255U);
	COMMAND(CMD_SET_LORA_SYMB_NUM, 0U);
	start = now_ns();
	set_rx(TIMEOUT_MS(50U));
	wait_irq(IRQ_TIMEOUT);
	zassert_between_inclusive(dio1_rise_ns - start, 50 * NSEC_PER_MSEC,
				  50 * NSEC_PER_MSEC + 2 * TICK_NS + 500000);
	zassert_equal(sx126x_emul_get_mode(radio), SX126X_EMUL_MODE_STDBY_RC);

	reg_write(REG_LORA_SYNC_WORD, 0x14U);
	reg_write(REG_LORA_SYNC_WORD + 1U, 0x24U);
	COMMAND(CMD_SET_STANDBY, STANDBY_XOSC);
	/* Not rounded up to ticks: the header has to come before the timeout */
	start_rx(TIMEOUT_MS(50U));
	k_busy_wait(20U * USEC_PER_MSEC);
	receive_lora(&params, FREQ_HZ, 60U, RSSI_DBM);
	wait_irq(IRQ_RX_DONE | IRQ_HEADER_VALID);
	check_lora_packet(0U, 60U, RSSI_DBM, 10);
	zassert_equal(sx126x_emul_get_mode(radio), SX126X_EMUL_MODE_STDBY_XOSC);
	k_msleep(100);
	zassert_equal(irq_get(), 0U);
	zassert_equal(sx126x_emul_get_faults(radio), 0U);
}

/*
 * The header of a packet stops the timeout, its sync word if it has none, and its preamble only
 * after StopTimerOnPreamble. A packet that starts too late for that is lost.
 */
ZTEST(sx126x_emul, test_lora_rx_timeout_limit)
{
	static const struct {
		uint8_t sf;
		bool implicit;
		bool preamble;
		/* From the start of the packet, in microseconds */
		uint32_t stop_us;
	} cases[] = {
		/* 8 symbols of preamble, 4.25 of sync word and 8 of header, of 1.024 ms each */
		{7U, false, false, 20736U},
		{7U, true, false, 12544U},
		{7U, false, true, 4096U},
		/* 6.25 of sync word, of 256 us */
		{5U, false, false, 5696U},
	};
	struct sx127x_emul_lora_params params = lora_params_default();
	uint16_t irq;

	lora_radio_config(60U);
	COMMAND(CMD_SET_LORA_SYMB_NUM, 0U);
	reg_write(REG_LORA_SYNC_WORD, 0x14U);
	reg_write(REG_LORA_SYNC_WORD + 1U, 0x24U);
	ARRAY_FOR_EACH_PTR(cases, c) {
		/* 62 us from standby to reception */
		uint32_t latest_us = 62U + 50U * USEC_PER_MSEC - c->stop_us;

		params.spreading_factor = c->sf;
		params.implicit_header = c->implicit;
		COMMAND(CMD_SET_MODULATION, c->sf, LORA_BW_125_KHZ, 1U, 0U);
		COMMAND(CMD_SET_PACKET_PARAMS, 0U, 8U, c->implicit, 60U, 1U, 0U);
		COMMAND(CMD_STOP_TIMER_PREAMBLE, c->preamble);

		COMMAND(CMD_SET_STANDBY, STANDBY_XOSC);
		wait_ready();
		start_rx(TIMEOUT_MS(50U));
		k_busy_wait(latest_us - 50U);
		receive_lora(&params, FREQ_HZ, 60U, RSSI_DBM);
		irq = IRQ_RX_DONE | (c->implicit ? 0U : IRQ_HEADER_VALID);
		wait_irq(irq);

		COMMAND(CMD_SET_STANDBY, STANDBY_XOSC);
		wait_ready();
		start_rx(TIMEOUT_MS(50U));
		k_busy_wait(latest_us + 50U);
		receive_lora(&params, FREQ_HZ, 60U, RSSI_DBM);
		wait_irq(IRQ_TIMEOUT);
		zassert_equal(sx126x_emul_get_mode(radio), SX126X_EMUL_MODE_STDBY_RC);
		k_msleep(200);
		zassert_equal(irq_get(), 0U);
	}
	zassert_equal(sx126x_emul_get_faults(radio), 0U);
}

/* Until SetLoRaSymbNumTimeout has been sent, no LoRa reception goes on, not even without timeout */
ZTEST(sx126x_emul, test_lora_symb_timeout)
{
	struct sx127x_emul_lora_params params = lora_params_default();
	int64_t start;

	lora_radio_config(255U);
	reg_write(REG_LORA_SYNC_WORD, 0x14U);
	reg_write(REG_LORA_SYNC_WORD + 1U, 0x24U);
	for (unsigned int i = 0U; i < 3U; i++) {
		/* Without the start of the TCXO, which standby on the RC oscillator stops */
		wait_ready();
		start = now_ns();
		COMMAND(CMD_SET_RX, 0xFFU, 0xFFU, 0xFFU);
		wait_irq(IRQ_TIMEOUT);
		zassert_true(dio1_rise_ns - start < 2 * TICK_NS + NSEC_PER_MSEC);
		zassert_equal(sx126x_emul_get_mode(radio), SX126X_EMUL_MODE_STDBY_RC);
		COMMAND(CMD_SET_STANDBY, STANDBY_XOSC);
	}

	/* What it sets stays through the other modem and sleep */
	COMMAND(CMD_SET_LORA_SYMB_NUM, 0U);
	radio_config();
	lora_radio_config(255U);
	set_rx(RX_CONTINUOUS);
	k_msleep(1000);
	zassert_equal(irq_get(), 0U);
	COMMAND(CMD_SET_STANDBY, STANDBY_RC);
	COMMAND(CMD_SET_SLEEP, SLEEP_WARM);
	k_msleep(20);
	wake_pulse();
	COMMAND(CMD_SET_STANDBY, STANDBY_XOSC);
	set_rx(RX_CONTINUOUS);
	receive_lora(&params, FREQ_HZ, 60U, RSSI_DBM);
	wait_irq(IRQ_RX_DONE | IRQ_HEADER_VALID);

	/* A number of symbols, of 1.024 ms here, which a packet stops */
	COMMAND(CMD_SET_LORA_SYMB_NUM, 100U);
	COMMAND(CMD_SET_STANDBY, STANDBY_XOSC);
	start = now_ns();
	set_rx(RX_CONTINUOUS);
	wait_irq(IRQ_TIMEOUT);
	zassert_between_inclusive(dio1_rise_ns - start, 102400000LL,
				  102400000LL + 2 * TICK_NS + 500000);
	COMMAND(CMD_SET_STANDBY, STANDBY_XOSC);
	set_rx(RX_CONTINUOUS);
	k_msleep(20);
	receive_lora(&params, FREQ_HZ, 100U, RSSI_DBM);
	wait_irq(IRQ_RX_DONE | IRQ_HEADER_VALID);
	zassert_equal(sx126x_emul_get_mode(radio), SX126X_EMUL_MODE_RX);
	COMMAND(CMD_SET_STANDBY, STANDBY_XOSC);

	/* One whose preamble has just begun does not */
	start_rx(RX_CONTINUOUS);
	k_busy_wait(102400U - 3U * 1024U);
	receive_lora(&params, FREQ_HZ, 20U, RSSI_DBM);
	wait_irq(IRQ_TIMEOUT);
	k_msleep(200);
	zassert_equal(irq_get(), 0U);

	/* A reset loses it */
	sx126x_emul_reset(radio);
	lora_radio_config(255U);
	COMMAND(CMD_SET_RX, 0xFFU, 0xFFU, 0xFFU);
	wait_irq(IRQ_TIMEOUT);
	zassert_equal(sx126x_emul_get_faults(radio), 0U);
}

/* In LoRa reception, no signal until 128 periods of the bandwidth after the start */
ZTEST(sx126x_emul, test_lora_rssi_start)
{
	static const struct {
		uint8_t sf;
		uint8_t bandwidth;
		uint32_t start_us;
	} cases[] = {
		/* 62 us from standby to reception */
		{7U, LORA_BW_500_KHZ, 62U + 256U},   {12U, LORA_BW_500_KHZ, 62U + 256U},
		{7U, LORA_BW_125_KHZ, 62U + 1024U},  {9U, LORA_BW_125_KHZ, 62U + 1024U},
		{7U, LORA_BW_7_8_KHZ, 62U + 16389U},
	};
	static const uint8_t get_rssi[] = {CMD_GET_RSSI_INST, 0U};
	uint8_t rssi;

	lora_radio_config(255U);
	COMMAND(CMD_SET_LORA_SYMB_NUM, 0U);
	sx126x_emul_set_noise_floor(radio, -90);
	ARRAY_FOR_EACH_PTR(cases, c) {
		COMMAND(CMD_SET_MODULATION, c->sf, c->bandwidth, 1U, 0U);
		COMMAND(CMD_SET_RX, 0xFFU, 0xFFU, 0xFFU);
		/* Not after a look at BUSY, which only changes on ticks */
		k_busy_wait(c->start_us - 2U);
		transfer(&radio_spi, get_rssi, sizeof(get_rssi), NULL, &rssi, 1U);
		zassert_equal(rssi, RSSI_LOWEST, "too early, 0x%02x", c->bandwidth);
		k_busy_wait(4U);
		transfer(&radio_spi, get_rssi, sizeof(get_rssi), NULL, &rssi, 1U);
		zassert_equal(rssi, 180U, "0x%02x", c->bandwidth);
		COMMAND(CMD_SET_STANDBY, STANDBY_XOSC);
	}
	zassert_equal(sx126x_emul_get_faults(radio), 0U);
}

ZTEST_SUITE(sx126x_emul, NULL, suite_setup, before, NULL, NULL);

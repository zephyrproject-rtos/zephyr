/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * Native SX126x driver against the SX1262 emulator: the test plays the other end of the link
 * through the emulator back-end, and checks the commands the radio gets. Not all of what the
 * emulator assumes was measured on a chip, see its header: these tests do not prove the rest.
 */

#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/gpio/gpio_emul.h>
#include <zephyr/drivers/lora.h>
#include <zephyr/drivers/lora/sx126x_emul.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#define LORA_NODE DT_ALIAS(lora0)

#define FREQ_HZ      868000000U
#define FREQ_STEP_HZ 1U
#define BITRATE      9600U
#define PREAMBLE_LEN 5U
#define SYNC_LEN     2U
#define AIR_HDR_LEN  (PREAMBLE_LEN + SYNC_LEN)
#define PACKET_HDR   4U
#define RSSI_DBM     (-80)
#define SOURCE       1U

/* A high bit rate: a packet of the header and 2 bytes takes less than 300 us */
#define HI_BITRATE 166667U

#define PACKET_MAX 4000U
/* What the radio sends of a packet at most: one that goes round its buffer is not longer */
#define AIR_MAX    (PACKET_MAX + 512U)

#define CMD_CLR_IRQ_STATUS       0x02U
#define CMD_WRITE_REGISTER       0x0DU
#define CMD_GET_RX_BUFFER_STATUS 0x13U
#define CMD_READ_BUFFER          0x1EU
#define CMD_SET_STANDBY          0x80U
#define CMD_SET_RX               0x82U
#define CMD_SET_TX               0x83U
#define CMD_SET_SLEEP            0x84U
#define CMD_SET_RF_FREQUENCY     0x86U
#define CMD_SET_PACKET_TYPE      0x8AU
#define CMD_SET_MODULATION       0x8BU
#define CMD_SET_PACKET_PARAMS    0x8CU
#define CMD_SET_TX_PARAMS        0x8EU
#define CMD_CALIBRATE_IMAGE      0x98U

#define REG_PAYLOAD_LEN   0x06BBU
#define REG_PKT_CTRL1     0x06B8U
#define REG_RX_ADDR_PTR   0x0803U
#define REG_TX_MODULATION 0x0889U
#define REG_TX_CLAMP      0x08D8U
#define REG_OCP           0x08E7U

#define INFINITE_SEQUENCE BIT(1)
#define TX_CLAMP          0x1EU
#define OCP_140_MA        0x38U
#define STANDBY_RC        0x00U

#define IRQ_RX_DONE BIT(1)
#define IRQ_CRC_ERR BIT(6)

static const struct device *const lora_dev = DEVICE_DT_GET(LORA_NODE);
static const struct emul *const radio = EMUL_DT_GET(LORA_NODE);

static const struct gpio_dt_spec antenna = GPIO_DT_SPEC_GET(LORA_NODE, antenna_enable_gpios);
static const struct gpio_dt_spec tx_switch = GPIO_DT_SPEC_GET(LORA_NODE, tx_enable_gpios);
static const struct gpio_dt_spec rx_switch = GPIO_DT_SPEC_GET(LORA_NODE, rx_enable_gpios);

/* Lengths around those of the header, of a stretch served at a time, and of the ring */
static const uint16_t packet_lengths[] = {
	PACKET_HDR, 5U, 20U, 21U, 127U, 128U, 129U, 247U, 248U, 249U, 250U, 251U, 252U, 253U,
	254U, 255U, 256U, 257U, 376U, 511U, 512U, 1000U, PACKET_MAX,
};

static const enum sx126x_emul_len_match len_matches[] = {
	SX126X_EMUL_LEN_MATCH_POINTER,
	SX126X_EMUL_LEN_MATCH_LAST_BYTE,
};

/* What the emulated chip sent */
static struct {
	uint8_t data[AIR_MAX];
	size_t len;
	unsigned int ends;
	uint32_t freq_hz;
	uint32_t bitrate;
} air;

/* The last packet the emulated chip sent with its LoRa modem */
static struct {
	uint8_t data[255];
	size_t len;
	unsigned int packets;
	uint32_t freq_hz;
	struct sx127x_emul_lora_params params;
} lora_air;

/* The packet the fill callback sends */
static struct {
	size_t len;
	size_t pos;
	/* Most bytes given at a time */
	size_t max;
	/* Position from which the callback fails, or blocks once for a time */
	size_t fail_at;
	size_t block_at;
	uint32_t block_us;
} tx;

/* The packet that comes in, and what the callbacks got of it */
static struct {
	/* What the length callback returns */
	int len;
	atomic_t hdr_calls;
	size_t drained;
	/* Position from which the drain callback blocks once, for a time */
	size_t block_at;
	uint32_t block_us;
	/* Once more from a later position */
	size_t block_next_at;
	uint32_t block_next_us;
	bool corrupt;
	atomic_t packets;
	uint16_t size;
	int16_t rssi;
} rx;

static K_SEM_DEFINE(rx_sem, 0, K_SEM_MAX_LIMIT);

/* Byte of a packet, which repeats neither in the ring nor in what is moved at a time */
static uint8_t pattern(size_t pos)
{
	return (uint8_t)(pos * 7U + (pos >> 8) * 3U + 1U);
}

static bool pattern_matches(const uint8_t *data, size_t pos, size_t len)
{
	for (size_t i = 0U; i < len; i++) {
		if (data[i] != pattern(pos + i)) {
			return false;
		}
	}

	return true;
}

static uint32_t bytes_to_us(uint32_t bytes)
{
	return (uint32_t)DIV_ROUND_UP((uint64_t)bytes * BITS_PER_BYTE * USEC_PER_SEC, BITRATE);
}

/* The driver can be late by that much more: ticks a timer and a sleep are rounded up to */
static uint32_t ticks_us(void)
{
	return 4U * DIV_ROUND_UP(USEC_PER_SEC, CONFIG_SYS_CLOCK_TICKS_PER_SEC);
}

static void air_cb(const struct emul *target, uint32_t freq_hz, uint32_t bitrate,
		   const uint8_t *data, size_t len, bool end, void *user_data)
{
	ARG_UNUSED(target);
	ARG_UNUSED(user_data);

	air.freq_hz = freq_hz;
	air.bitrate = bitrate;
	len = MIN(len, sizeof(air.data) - air.len);
	memcpy(&air.data[air.len], data, len);
	air.len += len;
	air.ends += end ? 1U : 0U;
}

static void lora_air_cb(const struct emul *target, uint32_t freq_hz,
			const struct sx127x_emul_lora_params *params, const uint8_t *data,
			size_t len, void *user_data)
{
	ARG_UNUSED(target);
	ARG_UNUSED(user_data);

	memcpy(lora_air.data, data, len);
	lora_air.len = len;
	lora_air.packets++;
	lora_air.freq_hz = freq_hz;
	lora_air.params = *params;
}

static int fill_cb(const struct device *dev, uint8_t *buf, size_t size, void *user_data)
{
	size_t len = MIN(MIN(size, tx.max), tx.len - tx.pos);

	zassert_equal_ptr(dev, lora_dev);
	zassert_equal_ptr(user_data, &tx);
	zassert_true(size > 0U);

	if (tx.pos >= tx.fail_at) {
		return -EIO;
	}

	if (tx.pos >= tx.block_at) {
		tx.block_at = SIZE_MAX;
		k_sleep(K_USEC(tx.block_us));
	}

	for (size_t i = 0U; i < len; i++) {
		buf[i] = pattern(tx.pos + i);
	}
	tx.pos += len;

	return (int)len;
}

static int len_cb(const struct device *dev, const uint8_t *hdr, size_t hdr_len, void *user_data)
{
	zassert_equal_ptr(dev, lora_dev);
	zassert_equal_ptr(user_data, &rx);

	atomic_inc(&rx.hdr_calls);
	if (!pattern_matches(hdr, 0U, hdr_len)) {
		rx.corrupt = true;
	}
	rx.drained = 0U;

	return rx.len;
}

static void drain_cb(const struct device *dev, const uint8_t *data, size_t len, void *user_data)
{
	zassert_equal_ptr(dev, lora_dev);
	zassert_equal_ptr(user_data, &rx);

	if (!pattern_matches(data, rx.drained, len)) {
		rx.corrupt = true;
	}
	rx.drained += len;

	if (rx.drained >= rx.block_at) {
		rx.block_at = SIZE_MAX;
		k_sleep(K_USEC(rx.block_us));
	} else if (rx.drained >= rx.block_next_at) {
		rx.block_next_at = SIZE_MAX;
		k_sleep(K_USEC(rx.block_next_us));
	}
}

static void recv_cb(const struct device *dev, uint8_t *data, uint16_t size, int16_t rssi,
		    int8_t snr, void *user_data)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(snr);
	ARG_UNUSED(user_data);

	if (!pattern_matches(data, 0U, size)) {
		rx.corrupt = true;
	}
	rx.size = size;
	rx.rssi = rssi;
	atomic_inc(&rx.packets);
	k_sem_give(&rx_sem);
}

/* A low bit rate, packets streamed both ways */
static struct lora_modem_config_gfsk stream_config(void)
{
	return (struct lora_modem_config_gfsk){
		.frequency = FREQ_HZ,
		.bitrate = BITRATE,
		.freq_deviation = 4800U,
		.bandwidth = 20282U,
		.pulse_shape = LORA_GFSK_PULSE_SHAPE_BT_0_5,
		.sync_word = {0xE6U, 0xD0U},
		.sync_word_len = SYNC_LEN,
		.preamble_len = PREAMBLE_LEN,
		.preamble_detect_len = 3U,
		.packet_crc_disable = true,
		.packet_len_cb = len_cb,
		.packet_len_user_data = &rx,
		.packet_len_hdr = PACKET_HDR,
		.tx_fill_cb = fill_cb,
		.tx_fill_user_data = &tx,
		.rx_drain_cb = drain_cb,
		.rx_drain_user_data = &rx,
	};
}

/* The same, the radio finding the length in a byte of its own, its whitening and CRC on */
static struct lora_modem_config_gfsk variable_config(void)
{
	struct lora_modem_config_gfsk config = stream_config();

	config.packet_crc_disable = false;
	config.whitening = true;
	config.packet_len_cb = NULL;
	config.packet_len_hdr = 0U;
	config.tx_fill_cb = NULL;
	config.rx_drain_cb = NULL;

	return config;
}

/* All packets of one length, without anything of the radio's own */
static struct lora_modem_config_gfsk fixed_config(uint8_t len)
{
	struct lora_modem_config_gfsk config = variable_config();

	config.packet_crc_disable = true;
	config.whitening = false;
	config.fixed_len = true;
	config.payload_len = len;

	return config;
}

static struct lora_modem_config lora_config_default(void)
{
	return (struct lora_modem_config){
		.frequency = FREQ_HZ,
		.bandwidth = BW_125_KHZ,
		.datarate = SF_7,
		.coding_rate = CR_4_5,
		.preamble_len = 8U,
		.tx_power = 10,
		.tx = true,
	};
}

/*
 * Preamble of a packet sent before the blocking reception starts: the radio takes 6 ms, that is
 * 8 bytes, to wake up and to start its TCXO
 */
#define LONG_PREAMBLE_LEN 30U

/* Make the other end send len bytes of the pattern, preamble bytes of preamble before them */
static void air_send(size_t len, size_t preamble)
{
	static uint8_t buf[256];
	const size_t queue = 768U;
	size_t queued = preamble + SYNC_LEN;
	size_t pos = 0U;

	memset(buf, 0xAA, preamble);
	buf[preamble] = 0xE6U;
	buf[preamble + 1U] = 0xD0U;
	zassert_ok(sx126x_emul_air_receive(radio, SOURCE, FREQ_HZ, BITRATE, buf, queued, RSSI_DBM));

	while (pos < len) {
		size_t n = MIN(len - pos, sizeof(buf));

		/* The emulator holds 1024 bytes */
		if (queued + n > queue) {
			k_sleep(K_USEC(bytes_to_us(n)));
			queued -= n;
		}

		for (size_t i = 0U; i < n; i++) {
			buf[i] = pattern(pos + i);
		}
		zassert_ok(sx126x_emul_air_receive(radio, SOURCE, FREQ_HZ, BITRATE, buf, n,
						   RSSI_DBM));
		pos += n;
		queued += n;
	}
}

/* Have len bytes of noise continue what the other end sends, up to what it sends next */
static void air_noise(size_t len)
{
	static uint8_t buf[256];

	zassert_true(len <= sizeof(buf));
	for (size_t i = 0U; i < len; i++) {
		buf[i] = (uint8_t)(0x11U + (i % 5U) * 0x22U);
	}
	zassert_ok(sx126x_emul_air_receive(radio, SOURCE, FREQ_HZ, BITRATE, buf, len,
					   RSSI_DBM - 30));
}

/* Longest time until a packet that is on air is received */
static k_timeout_t air_timeout(size_t len)
{
	return K_USEC(bytes_to_us(MIN(len, 1024U) + 64U));
}

static void rx_expect(int len)
{
	rx.len = len;
	rx.drained = 0U;
	atomic_set(&rx.packets, 0);
	atomic_set(&rx.hdr_calls, 0);
	k_sem_reset(&rx_sem);
}

/* Receive a packet of the stream configuration, the receiver being on */
static void check_received(size_t len, size_t preamble)
{
	rx_expect((int)len);
	air_send(len, preamble);
	zassert_ok(k_sem_take(&rx_sem, air_timeout(len)), "%zu bytes not received", len);
	zassert_equal(rx.size, MIN(len, 255U), "%u bytes of %zu", rx.size, len);
	zassert_equal(rx.drained, len, "%zu bytes of %zu drained", rx.drained, len);
	zassert_false(rx.corrupt, "%zu bytes corrupted", len);
	zassert_equal(rx.rssi, RSSI_DBM);

	/* Reported once, and the receiver listens again */
	k_msleep(5);
	zassert_equal(atomic_get(&rx.packets), 1);
	zassert_equal(atomic_get(&rx.hdr_calls), 1);
	zassert_equal(sx126x_emul_get_mode(radio), SX126X_EMUL_MODE_RX);
	zassert_equal(sx126x_emul_reg_peek(radio, REG_RX_ADDR_PTR), 0U);
}

/* Send a packet, of which the first start bytes are given at once. Returns the result. */
static int stream_send(size_t start, size_t len)
{
	static uint8_t buf[255];

	for (size_t i = 0U; i < start; i++) {
		buf[i] = pattern(i);
	}

	tx.len = len;
	tx.pos = start;
	air.len = 0U;
	air.ends = 0U;

	return lora_send(lora_dev, buf, start);
}

/* The packet of len bytes is what was on air, in one piece */
static void check_sent(size_t len)
{
	static const uint8_t hdr[AIR_HDR_LEN] = {0x55U, 0x55U, 0x55U, 0x55U, 0x55U, 0xE6U, 0xD0U};

	zassert_equal(air.ends, 1U, "%u transmissions", air.ends);
	zassert_equal(air.len, AIR_HDR_LEN + len, "%zu bytes on air for %zu", air.len, len);
	zassert_mem_equal(air.data, hdr, sizeof(hdr));
	zassert_true(pattern_matches(&air.data[AIR_HDR_LEN], 0U, len), "%zu bytes corrupted", len);
	zassert_within(air.freq_hz, FREQ_HZ, FREQ_STEP_HZ);
	zassert_equal(air.bitrate, BITRATE);
}

static size_t count_cmds(uint8_t opcode)
{
	size_t total = sx126x_emul_get_cmd_count(radio);
	struct sx126x_emul_cmd cmd;
	size_t count = 0U;

	zassert_true(total <= SX126X_EMUL_CMD_COUNT, "Commands lost");
	for (size_t i = 0U; i < total; i++) {
		zassert_ok(sx126x_emul_get_cmd(radio, i, &cmd));
		count += (cmd.opcode == opcode) ? 1U : 0U;
	}

	return count;
}

/* Whether the radio was told to stop its TCXO */
static bool standby_rc_sent(void)
{
	size_t total = sx126x_emul_get_cmd_count(radio);
	struct sx126x_emul_cmd cmd;

	for (size_t i = 0U; i < total; i++) {
		zassert_ok(sx126x_emul_get_cmd(radio, i, &cmd));
		if (cmd.opcode == CMD_SET_STANDBY && cmd.data[0] == STANDBY_RC) {
			return true;
		}
	}

	return false;
}

static uint8_t idle_mode(void)
{
	return IS_ENABLED(CONFIG_LORA_SX126X_NATIVE_SLEEP) ? SX126X_EMUL_MODE_SLEEP
							   : SX126X_EMUL_MODE_STDBY_RC;
}

static void *suite_setup(void)
{
	zassert_true(device_is_ready(lora_dev), "LoRa device not ready");
	zassert_equal(sx126x_emul_get_faults(radio), 0U, "Faults 0x%x at start-up",
		      sx126x_emul_get_faults(radio));

	return NULL;
}

static void before(void *fixture)
{
	ARG_UNUSED(fixture);

	/* Let what a previous test put on air end */
	k_sleep(K_USEC(bytes_to_us(1024U)));

	memset(&air, 0, sizeof(air));
	memset(&lora_air, 0, sizeof(lora_air));
	memset(&tx, 0, sizeof(tx));
	memset(&rx, 0, sizeof(rx));
	tx.max = SIZE_MAX;
	tx.fail_at = SIZE_MAX;
	tx.block_at = SIZE_MAX;
	rx.block_at = SIZE_MAX;
	rx.block_next_at = SIZE_MAX;
	k_sem_reset(&rx_sem);

	sx126x_emul_set_tx_callback(radio, air_cb, NULL);
	sx126x_emul_set_lora_tx_callback(radio, lora_air_cb, NULL);
	sx126x_emul_set_len_match(radio, SX126X_EMUL_LEN_MATCH_POINTER);
	sx126x_emul_set_revision(radio, IS_ENABLED(CONFIG_LORA_SX126X_NATIVE_LONG_TX)
						? SX126X_EMUL_REVISION_Y
						: SX126X_EMUL_REVISION_Z);
	sx126x_emul_clear_faults(radio);
	sx126x_emul_clear_cmds(radio);
}

static void after(void *fixture)
{
	ARG_UNUSED(fixture);

	sx126x_emul_set_cmd_callback(radio, NULL, NULL);
	(void)lora_recv_async(lora_dev, NULL, NULL);
	(void)lora_keep_awake(lora_dev, false);
	zassert_equal(sx126x_emul_get_faults(radio), 0U, "Faults 0x%x",
		      sx126x_emul_get_faults(radio));
}

/* Transmission of packets the fill callback goes on with */

ZTEST(sx126x_stream, test_tx_lengths)
{
	static const uint16_t starts[] = {1U, 100U, 255U};
	/* Bytes the callback gives at a time: a short return does not end the packet */
	static const size_t chunks[] = {SIZE_MAX, 13U};
	struct lora_modem_config_gfsk config = stream_config();

	zassert_ok(lora_config_gfsk(lora_dev, &config));
	zassert_ok(stream_send(1U, 1U));
	check_sent(1U);

	ARRAY_FOR_EACH(packet_lengths, i) {
		size_t len = packet_lengths[i];

		if (len > 255U && !IS_ENABLED(CONFIG_LORA_SX126X_NATIVE_LONG_TX)) {
			continue;
		}

		ARRAY_FOR_EACH(len_matches, j) {
			sx126x_emul_set_len_match(radio, len_matches[j]);
			tx.max = chunks[(i + j) % ARRAY_SIZE(chunks)];
			zassert_ok(stream_send(MIN(starts[i % ARRAY_SIZE(starts)], len), len),
				   "%zu bytes", len);
			check_sent(len);
			zassert_equal(tx.pos, len);
			zassert_equal(sx126x_emul_reg_peek(radio, REG_PKT_CTRL1) &
					      INFINITE_SEQUENCE,
				      0U);
		}
	}
}

/* A radio that takes no new length while it sends refuses a longer packet, nothing on air */
ZTEST(sx126x_stream, test_tx_long_refused)
{
	struct lora_modem_config_gfsk config = stream_config();

	Z_TEST_SKIP_IFDEF(CONFIG_LORA_SX126X_NATIVE_LONG_TX);

	zassert_ok(lora_config_gfsk(lora_dev, &config));
	sx126x_emul_clear_cmds(radio);
	zassert_equal(stream_send(10U, 256U), -ENOTSUP);
	zassert_equal(stream_send(255U, 1000U), -ENOTSUP);
	zassert_equal(count_cmds(CMD_SET_TX), 0U);
	zassert_equal(air.len, 0U);
	zassert_equal(sx126x_emul_get_mode(radio), idle_mode());

	zassert_ok(stream_send(10U, 255U));
	check_sent(255U);
}

/* One taken for a radio that does, and does not, reports the packet it cuts short */
ZTEST(sx126x_stream, test_tx_long_not_taken)
{
	struct lora_modem_config_gfsk config = stream_config();

	Z_TEST_SKIP_IFNDEF(CONFIG_LORA_SX126X_NATIVE_LONG_TX);

	sx126x_emul_set_revision(radio, SX126X_EMUL_REVISION_Z);
	zassert_ok(lora_config_gfsk(lora_dev, &config));
	zassert_equal(stream_send(10U, 600U), -EIO);
	zassert_equal(stream_send(10U, 300U), -EIO);
	zassert_ok(stream_send(10U, 255U));
	check_sent(255U);
}

/*
 * The first refill has 127 bytes on air to come, the later ones 120. The packet fails when one
 * comes later, the last one included: the radio has ended it where the data did.
 */
ZTEST(sx126x_stream, test_tx_late_refill)
{
	static const struct {
		size_t len;
		size_t block_at;
		uint32_t slack;
	} refills[] = {
		/* The first of several, then the only one */
		{600U, 255U, 127U},
		{300U, 255U, 127U},
		/* The second of several, then the last one */
		{800U, 376U, 120U},
		{400U, 376U, 120U},
		/* One of a single byte: the end only moves by one */
		{256U, 255U, 127U},
	};
	struct lora_modem_config_gfsk config = stream_config();

	Z_TEST_SKIP_IFNDEF(CONFIG_LORA_SX126X_NATIVE_LONG_TX);

	zassert_ok(lora_config_gfsk(lora_dev, &config));
	ARRAY_FOR_EACH_PTR(refills, r) {
		tx.block_at = r->block_at;
		tx.block_us = bytes_to_us(r->slack - 1U) - ticks_us();
		zassert_ok(stream_send(100U, r->len), "%zu bytes, in time", r->len);
		check_sent(r->len);
		zassert_equal(tx.block_at, SIZE_MAX, "Not blocked");

		tx.block_at = r->block_at;
		tx.block_us = bytes_to_us(r->slack + 1U);
		zassert_equal(stream_send(100U, r->len), -EIO, "%zu bytes, late", r->len);
		zassert_true(air.len < AIR_HDR_LEN + r->len);

		/* The radio sends the next packet as if nothing had happened */
		zassert_ok(stream_send(20U, 60U));
		check_sent(60U);
	}
}

ZTEST(sx126x_stream, test_tx_abort)
{
	struct lora_modem_config_gfsk config = stream_config();

	zassert_ok(lora_config_gfsk(lora_dev, &config));

	/* Before anything is on air */
	tx.fail_at = 0U;
	zassert_equal(stream_send(10U, 200U), -ECANCELED);
	zassert_equal(air.len, 0U);
	tx.fail_at = SIZE_MAX;
	zassert_ok(stream_send(10U, 200U));
	check_sent(200U);

	if (!IS_ENABLED(CONFIG_LORA_SX126X_NATIVE_LONG_TX)) {
		return;
	}

	/* On air */
	tx.fail_at = 300U;
	zassert_equal(stream_send(10U, 1000U), -ECANCELED);
	zassert_equal(air.ends, 1U);
	zassert_equal(sx126x_emul_get_mode(radio), idle_mode());
	tx.fail_at = SIZE_MAX;
	zassert_ok(stream_send(20U, 60U));
	check_sent(60U);
	zassert_ok(stream_send(20U, 600U));
	check_sent(600U);
}

/* Reception of packets whose end the driver finds */

ZTEST(sx126x_stream, test_rx_lengths)
{
	/* As sent, and longer ones: a sender may stretch its preamble */
	static const uint8_t preambles[] = {PREAMBLE_LEN, 15U, 40U};
	struct lora_modem_config_gfsk config = stream_config();

	zassert_ok(lora_config_gfsk(lora_dev, &config));
	ARRAY_FOR_EACH(len_matches, j) {
		sx126x_emul_set_len_match(radio, len_matches[j]);
		zassert_ok(lora_recv_async(lora_dev, recv_cb, NULL));
		ARRAY_FOR_EACH(packet_lengths, i) {
			check_received(packet_lengths[i], preambles[i % ARRAY_SIZE(preambles)]);
		}

		zassert_ok(lora_recv_async(lora_dev, NULL, NULL));
	}
}

ZTEST(sx126x_stream, test_rx_header)
{
	static const uint8_t hdr_lens[] = {1U, PACKET_HDR, LORA_GFSK_PACKET_LEN_HDR_MAX};
	struct lora_modem_config_gfsk config = stream_config();
	static uint8_t buf[255];
	int16_t rssi;
	int8_t snr;

	/* Without the drain callback, a packet is no longer than the driver holds */
	config.rx_drain_cb = NULL;
	ARRAY_FOR_EACH(hdr_lens, i) {
		uint8_t hdr_len = hdr_lens[i];
		const int bad_lens[] = {-EINVAL, 0, hdr_len - 1, 256};

		config.packet_len_hdr = hdr_len;
		zassert_ok(lora_config_gfsk(lora_dev, &config));
		zassert_ok(lora_recv_async(lora_dev, recv_cb, NULL));

		/* Dropped without a word, and the receiver listens again */
		ARRAY_FOR_EACH(bad_lens, j) {
			rx_expect(bad_lens[j]);
			air_send(40U, PREAMBLE_LEN);
			k_sleep(air_timeout(40U));
			zassert_equal(atomic_get(&rx.packets), 0);
			zassert_equal(atomic_get(&rx.hdr_calls), 1);
			zassert_equal(sx126x_emul_get_mode(radio), SX126X_EMUL_MODE_RX);
		}

		/* Nothing behind the header, and the longest */
		rx_expect(hdr_len);
		air_send(hdr_len, PREAMBLE_LEN);
		zassert_ok(k_sem_take(&rx_sem, air_timeout(hdr_len)));
		zassert_equal(rx.size, hdr_len);
		k_msleep(20);

		rx_expect(255);
		air_send(255U, PREAMBLE_LEN);
		zassert_ok(k_sem_take(&rx_sem, air_timeout(255U)));
		zassert_equal(rx.size, 255U);
		zassert_false(rx.corrupt);
		zassert_ok(lora_recv_async(lora_dev, NULL, NULL));
		k_msleep(20);
	}

	/* The blocking reception takes one packet, or none */
	rx_expect(60);
	air_send(60U, LONG_PREAMBLE_LEN);
	zassert_equal(lora_recv(lora_dev, buf, sizeof(buf), K_MSEC(200), &rssi, &snr), 60);
	zassert_true(pattern_matches(buf, 0U, 60U));
	zassert_equal(rssi, RSSI_DBM);
	zassert_equal(lora_recv(lora_dev, buf, sizeof(buf), K_MSEC(50), &rssi, &snr), -EAGAIN);
	zassert_equal(sx126x_emul_get_mode(radio), idle_mode());
}

/* The next packet starts right behind the one before */
ZTEST(sx126x_stream, test_rx_back_to_back)
{
	struct lora_modem_config_gfsk config = stream_config();

	zassert_ok(lora_config_gfsk(lora_dev, &config));
	zassert_ok(lora_recv_async(lora_dev, recv_cb, NULL));
	rx_expect(50);
	for (unsigned int i = 0U; i < 8U; i++) {
		air_send(50U, PREAMBLE_LEN);
	}

	for (unsigned int i = 0U; i < 8U; i++) {
		zassert_ok(k_sem_take(&rx_sem, air_timeout(50U)), "Packet %u", i);
	}
	zassert_false(rx.corrupt);
}

/*
 * A packet drained too late is dropped, never delivered with bytes of the next turn of the ring,
 * and the receiver goes on.
 */
static void check_late_drain(uint32_t late_us, bool expect_packet)
{
	bool received;

	rx_expect(800);
	air_send(800U, PREAMBLE_LEN);
	k_sleep(K_USEC(bytes_to_us(MIN(800U, 1024U)) + late_us));
	received = atomic_get(&rx.packets) != 0;
	zassert_false(rx.corrupt, "Corrupted, %u us late", late_us);
	zassert_equal(received, expect_packet, "%s, %u us late",
		      received ? "Received" : "Dropped", late_us);
	if (received) {
		zassert_equal(atomic_get(&rx.packets), 1);
		zassert_equal(rx.drained, 800U);
	}

	check_received(50U, PREAMBLE_LEN);
}

ZTEST(sx126x_stream, test_rx_late_drain)
{
	struct lora_modem_config_gfsk config = stream_config();

	zassert_ok(lora_config_gfsk(lora_dev, &config));
	ARRAY_FOR_EACH(len_matches, j) {
		sx126x_emul_set_len_match(radio, len_matches[j]);
		zassert_ok(lora_recv_async(lora_dev, recv_cb, NULL));

		/* The drain callback of the first stretch blocks: the ring holds 248 bytes more */
		for (uint32_t bytes = 40U; bytes <= 600U; bytes += 40U) {
			rx.block_at = PACKET_HDR + 1U;
			rx.block_us = bytes_to_us(bytes);
			check_late_drain(rx.block_us, bytes <= 240U);
			zassert_equal(rx.block_at, SIZE_MAX, "Not blocked");
		}

		zassert_ok(lora_recv_async(lora_dev, NULL, NULL));
	}
}

/* Block the driver before it moves the end of the ring on */
static void block_on_match(const struct emul *target, const struct sx126x_emul_cmd *cmd,
			   void *user_data)
{
	uint32_t *block_us = user_data;

	ARG_UNUSED(target);

	if (cmd->opcode == CMD_WRITE_REGISTER && sys_get_be16(cmd->data) == REG_PAYLOAD_LEN &&
	    cmd->mode == SX126X_EMUL_MODE_RX && *block_us != 0U) {
		uint32_t us = *block_us;

		*block_us = 0U;
		k_sleep(K_USEC(us));
	}
}

ZTEST(sx126x_stream, test_rx_late_match)
{
	struct lora_modem_config_gfsk config = stream_config();
	uint32_t block_us = 0U;

	zassert_ok(lora_config_gfsk(lora_dev, &config));
	sx126x_emul_set_cmd_callback(radio, block_on_match, &block_us);
	ARRAY_FOR_EACH(len_matches, j) {
		sx126x_emul_set_len_match(radio, len_matches[j]);
		zassert_ok(lora_recv_async(lora_dev, recv_cb, NULL));

		/* At that point 132 bytes are in, and the ring ends 123 bytes later */
		for (uint32_t bytes = 20U; bytes <= 500U; bytes += 20U) {
			block_us = bytes_to_us(bytes);
			check_late_drain(bytes_to_us(bytes), bytes <= 120U);
			zassert_equal(block_us, 0U, "Not blocked");
		}

		zassert_ok(lora_recv_async(lora_dev, NULL, NULL));
	}
}

static uint32_t block_work_us;

/* Hold up the system work queue, which the driver runs in */
static void block_queue(struct k_work *work)
{
	ARG_UNUSED(work);

	k_sleep(K_USEC(block_work_us));
}

static K_WORK_DEFINE(block_work, block_queue);

/*
 * The driver comes for the first bytes of a packet when the radio has filled the ring, or has
 * even found the next packet and writes it over this one
 */
ZTEST(sx126x_stream, test_rx_late_search)
{
	struct lora_modem_config_gfsk config = stream_config();

	zassert_ok(lora_config_gfsk(lora_dev, &config));
	ARRAY_FOR_EACH(len_matches, j) {
		sx126x_emul_set_len_match(radio, len_matches[j]);
		zassert_ok(lora_recv_async(lora_dev, recv_cb, NULL));
		for (uint32_t late = 230U; late <= 510U; late += 10U) {
			rx_expect(50);
			block_work_us = bytes_to_us(AIR_HDR_LEN + late);
			k_work_submit(&block_work);
			air_send(50U, PREAMBLE_LEN);
			air_noise(215U);
			air_send(50U, PREAMBLE_LEN);
			k_sleep(K_USEC(bytes_to_us(600U)));
			zassert_false(rx.corrupt, "Corrupted, %u bytes late", late);

			check_received(50U, PREAMBLE_LEN);
		}

		zassert_ok(lora_recv_async(lora_dev, NULL, NULL));
	}
}

/*
 * The drain callback holds the driver up in the last stretch, while the radio would go on past
 * the end of the packet, up to the next one
 */
ZTEST(sx126x_stream, test_rx_slow_last_drain)
{
	static const uint16_t blocks[] = {0U, 100U, 200U, 260U, 280U, 300U, 340U};
	struct lora_modem_config_gfsk config = stream_config();

	zassert_ok(lora_config_gfsk(lora_dev, &config));
	ARRAY_FOR_EACH(len_matches, j) {
		sx126x_emul_set_len_match(radio, len_matches[j]);
		zassert_ok(lora_recv_async(lora_dev, recv_cb, NULL));
		ARRAY_FOR_EACH(blocks, i) {
			rx_expect(401);
			rx.block_at = 260U;
			rx.block_us = bytes_to_us(150U);
			rx.block_next_at = 324U;
			rx.block_next_us = bytes_to_us(blocks[i]);
			air_send(401U, PREAMBLE_LEN);
			air_noise(109U);
			air_send(401U, PREAMBLE_LEN);
			zassert_ok(k_sem_take(&rx_sem, K_SECONDS(1)), "%u bytes", blocks[i]);
			zassert_equal(rx.drained, 401U);
			zassert_false(rx.corrupt, "Corrupted, blocked for %u bytes", blocks[i]);
			k_sleep(K_USEC(bytes_to_us(1024U)));
		}

		zassert_ok(lora_recv_async(lora_dev, NULL, NULL));
	}
}

/*
 * The driver comes for a packet that is over, and the drain callback of its first bytes holds it up
 * while the radio would go on, up to the next packet
 */
ZTEST(sx126x_stream, test_rx_slow_header_drain)
{
	struct lora_modem_config_gfsk config = stream_config();

	zassert_ok(lora_config_gfsk(lora_dev, &config));
	ARRAY_FOR_EACH(len_matches, j) {
		sx126x_emul_set_len_match(radio, len_matches[j]);
		zassert_ok(lora_recv_async(lora_dev, recv_cb, NULL));
		for (uint32_t bytes = 180U; bytes <= 480U; bytes += 20U) {
			rx_expect(50);
			rx.block_at = PACKET_HDR;
			rx.block_us = bytes_to_us(bytes);
			block_work_us = bytes_to_us(AIR_HDR_LEN + 50U + 20U);
			k_work_submit(&block_work);
			air_send(50U, PREAMBLE_LEN);
			air_noise(215U);
			air_send(50U, PREAMBLE_LEN);
			zassert_ok(k_sem_take(&rx_sem, K_SECONDS(1)), "%u bytes", bytes);
			zassert_equal(rx.block_at, SIZE_MAX, "Not blocked");
			zassert_equal(rx.size, 50U);
			k_sleep(K_USEC(bytes_to_us(600U)));
			zassert_false(rx.corrupt, "Corrupted, blocked for %u bytes", bytes);
		}

		zassert_ok(lora_recv_async(lora_dev, NULL, NULL));
	}
}

/*
 * The end the radio finds in the noise behind a packet, while that is drained, is not the end of
 * the next reception
 */
ZTEST(sx126x_stream, test_rx_leaves_no_interrupt)
{
	static const uint8_t lens[] = {200U, 247U};
	struct lora_modem_config_gfsk stream = stream_config();
	struct lora_modem_config_gfsk fixed = fixed_config(20U);
	static uint8_t buf[255];
	int16_t rssi;
	int8_t snr;

	for (unsigned int i = 0U; i < 8U; i++) {
		uint8_t len = lens[i % 2U];
		bool packet = (i & 2U) != 0U;

		zassert_ok(lora_keep_awake(lora_dev, i >= 4U));
		zassert_ok(lora_config_gfsk(lora_dev, &stream));
		rx_expect(len);
		rx.block_at = len;
		rx.block_us = bytes_to_us(80U);
		air_send(len, LONG_PREAMBLE_LEN);
		zassert_equal(lora_recv(lora_dev, buf, sizeof(buf), K_MSEC(700), &rssi, &snr), len);

		zassert_ok(lora_config_gfsk(lora_dev, &fixed));
		if (packet) {
			air_send(20U, LONG_PREAMBLE_LEN);
		}
		memset(buf, 0, sizeof(buf));
		zassert_equal(lora_recv(lora_dev, buf, sizeof(buf), K_MSEC(300), &rssi, &snr),
			      packet ? 20 : -EAGAIN, "After %u bytes", len);
		if (packet) {
			zassert_true(pattern_matches(buf, 0U, 20U));
		}
	}
}

/* The radio finds an end after the driver has read the status, right before it is stopped */
static void raise_on_stop(const struct emul *target, const struct sx126x_emul_cmd *cmd,
			  void *user_data)
{
	bool *pending = user_data;

	if (cmd->opcode == CMD_SET_STANDBY && cmd->mode == SX126X_EMUL_MODE_RX && *pending) {
		*pending = false;
		sx126x_emul_raise_irq(target, IRQ_RX_DONE);
	}
}

ZTEST(sx126x_stream, test_rx_interrupt_at_end)
{
	struct lora_modem_config_gfsk stream = stream_config();
	struct lora_modem_config_gfsk fixed = fixed_config(20U);
	static uint8_t buf[255];
	int16_t rssi;
	int8_t snr;

	for (unsigned int i = 0U; i < 2U; i++) {
		bool pending = true;

		zassert_ok(lora_keep_awake(lora_dev, i != 0U));
		zassert_ok(lora_config_gfsk(lora_dev, &stream));
		rx_expect(60);
		air_send(60U, LONG_PREAMBLE_LEN);
		sx126x_emul_set_cmd_callback(radio, raise_on_stop, &pending);
		zassert_equal(lora_recv(lora_dev, buf, sizeof(buf), K_MSEC(200), &rssi, &snr), 60);
		sx126x_emul_set_cmd_callback(radio, NULL, NULL);
		zassert_false(pending);

		zassert_ok(lora_config_gfsk(lora_dev, &fixed));
		zassert_equal(lora_recv(lora_dev, buf, sizeof(buf), K_MSEC(100), &rssi, &snr),
			      -EAGAIN);
	}
}

/* Linear congruential generator, for the same values in every run */
static uint32_t rand_below(uint32_t limit)
{
	static uint32_t state = 1U;

	state = state * 1103515245U + 12345U;

	return (state >> 16) % limit;
}

/* Whatever holds the driver up, no packet is delivered with bytes that are not its own */
ZTEST(sx126x_stream, test_rx_random_delays)
{
	struct lora_modem_config_gfsk config = stream_config();

	zassert_ok(lora_config_gfsk(lora_dev, &config));
	for (unsigned int i = 0U; i < 200U; i++) {
		uint32_t len = PACKET_HDR + rand_below(400U);
		uint32_t gap = rand_below(250U);
		uint32_t count = 1U + rand_below(3U);
		uint32_t block = rand_below(500U);

		sx126x_emul_set_len_match(radio, len_matches[i % ARRAY_SIZE(len_matches)]);
		zassert_ok(lora_recv_async(lora_dev, recv_cb, NULL));
		rx_expect((int)len);
		rx.block_us = bytes_to_us(block);
		block_work_us = rx.block_us;
		if (rand_below(2U) != 0U) {
			k_work_submit(&block_work);
		} else {
			rx.block_at = rand_below(len);
		}

		for (uint32_t j = 0U; j < count; j++) {
			air_send(len, PREAMBLE_LEN);
			air_noise(gap);
			k_sleep(K_USEC(bytes_to_us(AIR_HDR_LEN + len + gap - 1U)));
		}
		k_sleep(K_USEC(bytes_to_us(1024U)));
		zassert_false(rx.corrupt, "%u: %u of %u bytes, %u apart, %u late", i, count, len,
			      gap, block);
		zassert_true(atomic_get(&rx.packets) <= count);
		if (atomic_get(&rx.packets) != 0) {
			zassert_equal(rx.size, MIN(len, 255U));
		}

		rx.block_at = SIZE_MAX;
		check_received(300U, PREAMBLE_LEN);
		zassert_ok(lora_recv_async(lora_dev, NULL, NULL));
	}
}

/* The signal strength is that of the packet, even of one that is over before the driver comes */
ZTEST(sx126x_stream, test_rx_rssi_short)
{
	static const uint8_t preamble[] = {0xAAU, 0xAAU, 0xAAU, 0xAAU, 0xAAU,
					   0xAAU, 0xAAU, 0xE6U, 0xD0U};
	struct lora_modem_config_gfsk config = stream_config();
	uint8_t buf[sizeof(preamble) + 10U];

	config.bitrate = HI_BITRATE;
	config.freq_deviation = 41667U;
	config.bandwidth = 238000U;
	zassert_ok(lora_config_gfsk(lora_dev, &config));
	zassert_ok(lora_recv_async(lora_dev, recv_cb, NULL));
	memcpy(buf, preamble, sizeof(preamble));
	for (uint8_t len = PACKET_HDR; len <= 10U; len++) {
		for (size_t i = 0U; i < len; i++) {
			buf[sizeof(preamble) + i] = pattern(i);
		}

		/* The start of the packet moves within a tick */
		for (unsigned int i = 0U; i < 8U; i++) {
			rx_expect(len);
			zassert_ok(sx126x_emul_air_receive(radio, SOURCE, FREQ_HZ, HI_BITRATE,
							   &buf[i % 4U],
							   sizeof(preamble) - (i % 4U) + len,
							   RSSI_DBM));
			zassert_ok(k_sem_take(&rx_sem, K_MSEC(20)), "%u bytes not received", len);
			zassert_equal(rx.size, len);
			zassert_false(rx.corrupt);
			zassert_equal(rx.rssi, RSSI_DBM, "%d dBm for %u bytes", rx.rssi, len);
			k_msleep(5);
		}
	}
}

/* A reception stopped at any time leaves nothing behind, its timer included */
ZTEST(sx126x_stream, test_rx_abort)
{
	struct lora_modem_config_gfsk config = stream_config();

	zassert_ok(lora_config_gfsk(lora_dev, &config));
	for (uint32_t bytes = 1U; bytes < 280U; bytes += 9U) {
		zassert_ok(lora_recv_async(lora_dev, recv_cb, NULL));
		rx_expect(280);
		air_send(280U, PREAMBLE_LEN);
		k_sleep(K_USEC(bytes_to_us(bytes)));
		zassert_ok(lora_recv_async(lora_dev, NULL, NULL));
		zassert_equal(sx126x_emul_get_mode(radio), idle_mode());

		/* The next operation starts at once, with the packet still on air */
		zassert_ok(stream_send(20U, 200U));
		check_sent(200U);
		k_sleep(air_timeout(280U));
		zassert_equal(atomic_get(&rx.packets), 0);
	}

	zassert_ok(lora_recv_async(lora_dev, recv_cb, NULL));
	check_received(300U, PREAMBLE_LEN);
}

/* Packets whose end the radio finds */

/* PN9 whitening seeded with 0x1FF, of everything behind the sync word */
static void pn9(uint8_t *buf, size_t len)
{
	uint16_t lfsr = 0x1FFU;

	for (size_t i = 0U; i < len; i++) {
		buf[i] ^= (uint8_t)lfsr;
		for (unsigned int b = 0U; b < BITS_PER_BYTE; b++) {
			lfsr = (lfsr >> 1) | (((lfsr ^ (lfsr >> 5)) & 1U) << 8);
		}
	}
}

/* Length byte, len bytes of the pattern and their CRC, whitened. Returns its length. */
static size_t variable_frame(uint8_t *frame, uint8_t len)
{
	size_t size = 1U + len;
	uint16_t crc;

	frame[0] = len;
	for (size_t i = 0U; i < len; i++) {
		frame[1U + i] = pattern(i);
	}

	crc = ~crc16(0x1021U, 0x1D0FU, frame, size);
	sys_put_be16(crc, &frame[size]);
	size += 2U;
	pn9(frame, size);

	return size;
}

ZTEST(sx126x_gfsk, test_variable)
{
	static uint8_t frame[LONG_PREAMBLE_LEN + SYNC_LEN + 1U + 255U + 2U];
	uint8_t *const body = &frame[LONG_PREAMBLE_LEN + SYNC_LEN];
	static const uint8_t lens[] = {1U, 32U, 255U};
	struct lora_modem_config_gfsk config = variable_config();
	static uint8_t buf[255];
	int16_t rssi;
	int8_t snr;

	memset(frame, 0xAA, LONG_PREAMBLE_LEN);
	memcpy(&frame[LONG_PREAMBLE_LEN], config.sync_word, SYNC_LEN);
	zassert_ok(lora_config_gfsk(lora_dev, &config));
	ARRAY_FOR_EACH(lens, i) {
		size_t len = variable_frame(body, lens[i]);

		zassert_ok(stream_send(lens[i], lens[i]));
		zassert_equal(air.len, AIR_HDR_LEN + len);
		zassert_mem_equal(&air.data[AIR_HDR_LEN], body, len);

		zassert_ok(sx126x_emul_air_receive(radio, SOURCE, FREQ_HZ, BITRATE, frame,
						   LONG_PREAMBLE_LEN + SYNC_LEN + len, RSSI_DBM));
		zassert_equal(lora_recv(lora_dev, buf, sizeof(buf), K_MSEC(400), &rssi, &snr),
			      lens[i]);
		zassert_true(pattern_matches(buf, 0U, lens[i]));
		zassert_equal(rssi, RSSI_DBM);

		/* A bit error */
		body[1] ^= BIT(3);
		zassert_ok(sx126x_emul_air_receive(radio, SOURCE, FREQ_HZ, BITRATE, frame,
						   LONG_PREAMBLE_LEN + SYNC_LEN + len, RSSI_DBM));
		zassert_equal(lora_recv(lora_dev, buf, sizeof(buf), K_MSEC(400), &rssi, &snr),
			      -EIO);
	}
}

ZTEST(sx126x_gfsk, test_fixed)
{
	const uint8_t len = 32U;
	struct lora_modem_config_gfsk config = fixed_config(len);

	zassert_ok(lora_config_gfsk(lora_dev, &config));
	zassert_equal(stream_send(len - 1U, len - 1U), -EINVAL);
	zassert_ok(stream_send(len, len));
	check_sent(len);

	/* More than the ring holds: the radio stores a packet behind the one before */
	zassert_ok(lora_recv_async(lora_dev, recv_cb, NULL));
	for (unsigned int i = 0U; i < 20U; i++) {
		air_send(len, PREAMBLE_LEN);
	}

	for (unsigned int i = 0U; i < 20U; i++) {
		zassert_ok(k_sem_take(&rx_sem, air_timeout(len)), "Packet %u", i);
		zassert_equal(rx.size, len);
		zassert_false(rx.corrupt, "Packet %u", i);
	}
}

/* The detector stays shorter than the sync word, whatever is asked for */
ZTEST(sx126x_gfsk, test_preamble_detector)
{
	static const struct {
		uint8_t sync_word_len;
		uint8_t detect_len;
		uint8_t preamble_len;
		/* 0 is off, 4 to 7 are 1 to 4 bytes */
		uint8_t detector;
	} cases[] = {
		{1U, 8U, 10U, 0U}, {2U, 3U, 5U, 4U},  {2U, 8U, 10U, 4U}, {3U, 8U, 10U, 5U},
		{4U, 8U, 10U, 6U}, {8U, 8U, 10U, 7U}, {8U, 0U, 10U, 4U}, {8U, 8U, 2U, 5U},
	};
	struct sx126x_emul_cmd cmd;

	ARRAY_FOR_EACH_PTR(cases, c) {
		struct lora_modem_config_gfsk config = stream_config();
		unsigned int found = 0U;

		config.sync_word_len = c->sync_word_len;
		config.preamble_detect_len = c->detect_len;
		config.preamble_len = c->preamble_len;
		zassert_ok(lora_config_gfsk(lora_dev, &config));
		sx126x_emul_clear_cmds(radio);
		zassert_ok(stream_send(4U, 10U));
		zassert_ok(lora_recv_async(lora_dev, recv_cb, NULL));
		zassert_ok(lora_recv_async(lora_dev, NULL, NULL));

		for (size_t i = 0U; i < sx126x_emul_get_cmd_count(radio); i++) {
			zassert_ok(sx126x_emul_get_cmd(radio, i, &cmd));
			if (cmd.opcode == CMD_SET_PACKET_PARAMS) {
				zassert_equal(cmd.data[2], c->detector, "Sync word of %u: 0x%02x",
					      c->sync_word_len, cmd.data[2]);
				found++;
			}
		}

		/* One for each direction */
		zassert_equal(found, 2U);
	}
}

/* Bits of preamble the radio is set to in a transmission and in a reception */
static void check_preamble_bits(const struct lora_modem_config_gfsk *config, size_t len,
				uint16_t rx_bits)
{
	const uint16_t bits[] = {config->preamble_len * BITS_PER_BYTE, rx_bits};
	struct sx126x_emul_cmd cmd;
	unsigned int found = 0U;

	zassert_ok(lora_config_gfsk(lora_dev, config));
	sx126x_emul_clear_cmds(radio);
	zassert_ok(stream_send(len, len));
	zassert_ok(lora_recv_async(lora_dev, recv_cb, NULL));
	zassert_ok(lora_recv_async(lora_dev, NULL, NULL));

	for (size_t i = 0U; i < sx126x_emul_get_cmd_count(radio); i++) {
		zassert_ok(sx126x_emul_get_cmd(radio, i, &cmd));
		if (cmd.opcode == CMD_SET_PACKET_PARAMS) {
			zassert_true(found < ARRAY_SIZE(bits));
			zassert_equal(sys_get_be16(cmd.data), bits[found], "%u bits",
				      sys_get_be16(cmd.data));
			found++;
		}
	}
	zassert_equal(found, ARRAY_SIZE(bits));
}

/* The preamble of a packet of the caller's framing has any length */
ZTEST(sx126x_gfsk, test_preamble_length)
{
	struct lora_modem_config_gfsk config = stream_config();

	check_preamble_bits(&config, 10U, UINT16_MAX);

	config = fixed_config(10U);
	check_preamble_bits(&config, 10U, UINT16_MAX);

	config = variable_config();
	check_preamble_bits(&config, 10U, PREAMBLE_LEN * BITS_PER_BYTE);
}

ZTEST(sx126x_gfsk, test_rssi_and_airtime)
{
	struct lora_modem_config_gfsk config = stream_config();
	int16_t rssi;

	zassert_ok(lora_config_gfsk(lora_dev, &config));
	zassert_equal(lora_airtime(lora_dev, 200U),
		      DIV_ROUND_UP((AIR_HDR_LEN + 200U) * BITS_PER_BYTE * MSEC_PER_SEC, BITRATE));

	zassert_equal(lora_rssi(lora_dev, &rssi), -EBUSY);
	sx126x_emul_set_noise_floor(radio, -95);
	zassert_ok(lora_recv_async(lora_dev, recv_cb, NULL));
	zassert_ok(lora_rssi(lora_dev, &rssi));
	zassert_equal(rssi, -95);
	sx126x_emul_set_noise_floor(radio, -120);
	zassert_ok(lora_recv_async(lora_dev, NULL, NULL));

	config = variable_config();
	zassert_ok(lora_config_gfsk(lora_dev, &config));
	zassert_equal(lora_airtime(lora_dev, 200U),
		      DIV_ROUND_UP((AIR_HDR_LEN + 1U + 200U + 2U) * BITS_PER_BYTE * MSEC_PER_SEC,
				   BITRATE));
}

/* Read the RSSI. Returns how long that took. */
static uint32_t timed_rssi(int16_t *rssi)
{
	uint32_t start = k_cycle_get_32();

	zassert_ok(lora_rssi(lora_dev, rssi));

	return k_cyc_to_us_floor32(k_cycle_get_32() - start);
}

/*
 * The level read right after the start of a reception is the one on the channel, not the lowest one
 * that the radio reports until its receiver has settled. Only that read waits.
 */
ZTEST(sx126x_gfsk, test_rssi_start)
{
	/* From the narrowest filter of the radio to the widest one, and between two filters */
	static const struct {
		uint32_t bandwidth;
		uint32_t filter;
	} cases[] = {
		{0U, 4800U},         {1000U, 4800U},      {4800U, 4800U},
		{9700U, 9700U},      {19500U, 19500U},    {20282U, 23400U},
		{23400U, 23400U},    {46900U, 46900U},    {93800U, 93800U},
		{156200U, 156200U},  {234300U, 234300U},  {467000U, 467000U},
	};
	struct lora_modem_config_gfsk configs[] = {stream_config(), fixed_config(20U)};
	int16_t rssi;

	sx126x_emul_set_noise_floor(radio, -95);
	for (unsigned int i = 0U; i < 2U * ARRAY_SIZE(configs); i++) {
		struct lora_modem_config_gfsk *config = &configs[i / 2U];

		zassert_ok(lora_keep_awake(lora_dev, (i % 2U) != 0U));
		ARRAY_FOR_EACH(cases, j) {
			uint32_t bandwidth = cases[j].bandwidth;
			uint32_t settling_us = 150U + 11U * USEC_PER_SEC / cases[j].filter;
			uint32_t us;

			config->bandwidth = bandwidth;
			zassert_ok(lora_config_gfsk(lora_dev, config));
			zassert_ok(lora_recv_async(lora_dev, recv_cb, NULL));
			us = timed_rssi(&rssi);
			zassert_equal(rssi, -95, "%d dBm at %u Hz", rssi, bandwidth);
			zassert_true(us <= settling_us + USEC_PER_SEC / cases[j].filter + 10U,
				     "%u us at %u Hz", us, bandwidth);
			for (unsigned int k = 0U; k < 3U; k++) {
				us = timed_rssi(&rssi);
				zassert_equal(rssi, -95);
				zassert_true(us < 10U, "Waited %u us again", us);
			}

			/* The receiver has settled by itself */
			zassert_ok(lora_recv_async(lora_dev, NULL, NULL));
			zassert_ok(lora_recv_async(lora_dev, recv_cb, NULL));
			k_sleep(K_USEC(2U * settling_us));
			us = timed_rssi(&rssi);
			zassert_equal(rssi, -95);
			zassert_true(us < 10U, "Waited %u us for nothing", us);
			zassert_ok(lora_recv_async(lora_dev, NULL, NULL));
		}
	}

	sx126x_emul_set_noise_floor(radio, -120);
}

ZTEST(sx126x_gfsk, test_config_errors)
{
	struct lora_modem_config_gfsk config = stream_config();

	config.fixed_len = true;
	config.payload_len = 10U;
	zassert_equal(lora_config_gfsk(lora_dev, &config), -EINVAL, "fixed and callback");

	config = stream_config();
	config.packet_len_hdr = 0U;
	zassert_equal(lora_config_gfsk(lora_dev, &config), -EINVAL);
	config.packet_len_hdr = LORA_GFSK_PACKET_LEN_HDR_MAX + 1U;
	zassert_equal(lora_config_gfsk(lora_dev, &config), -EINVAL);

	/* The callbacks that stream need the one that tells the length */
	config = stream_config();
	config.packet_len_cb = NULL;
	zassert_equal(lora_config_gfsk(lora_dev, &config), -EINVAL);

	/* The radio cannot do these for a packet whose end moves */
	config = stream_config();
	config.packet_crc_disable = false;
	zassert_equal(lora_config_gfsk(lora_dev, &config), -ENOTSUP);
	config = stream_config();
	config.whitening = true;
	zassert_equal(lora_config_gfsk(lora_dev, &config), -ENOTSUP);

	/* Nor listen for it now and then, or send nothing */
	config = stream_config();
	zassert_ok(lora_config_gfsk(lora_dev, &config));
	zassert_equal(lora_recv_duty_cycle_async(lora_dev, K_MSEC(20), K_MSEC(30), recv_cb, NULL),
		      -ENOTSUP);
	zassert_equal(stream_send(0U, 10U), -EINVAL);
}

/* What the radio is told, and when it is awake */

/* Commands that configure the radio, apart from the packet parameters an operation sets */
static size_t count_config_cmds(void)
{
	return count_cmds(CMD_SET_PACKET_TYPE) + count_cmds(CMD_CALIBRATE_IMAGE) +
	       count_cmds(CMD_SET_RF_FREQUENCY) + count_cmds(CMD_SET_TX_PARAMS) +
	       count_cmds(CMD_SET_MODULATION);
}

ZTEST(sx126x_power, test_config_changes_only)
{
	struct lora_modem_config_gfsk config = stream_config();
	struct lora_modem_config lora = lora_config_default();

	zassert_ok(lora_keep_awake(lora_dev, true));
	zassert_ok(lora_config(lora_dev, &lora));
	sx126x_emul_clear_cmds(radio);
	zassert_ok(lora_config_gfsk(lora_dev, &config));
	zassert_equal(count_config_cmds(), 5U);

	/* Nothing at all for the same one again */
	sx126x_emul_clear_cmds(radio);
	zassert_ok(lora_config_gfsk(lora_dev, &config));
	zassert_equal(sx126x_emul_get_cmd_count(radio), 0U);

	/* Another channel of the band, another power */
	config.frequency += 200000U;
	zassert_ok(lora_config_gfsk(lora_dev, &config));
	zassert_equal(sx126x_emul_get_cmd_count(radio), 1U);
	zassert_equal(count_cmds(CMD_SET_RF_FREQUENCY), 1U);
	config.frequency = FREQ_HZ;
	config.tx_power = 5;
	zassert_ok(lora_config_gfsk(lora_dev, &config));
	zassert_equal(count_cmds(CMD_SET_TX_PARAMS), 1U);
	zassert_equal(count_cmds(CMD_SET_MODULATION), 0U);

	/* All of it after a LoRa configuration or a continuous wave */
	zassert_ok(lora_config(lora_dev, &lora));
	sx126x_emul_clear_cmds(radio);
	zassert_ok(lora_config_gfsk(lora_dev, &config));
	zassert_equal(count_config_cmds(), 5U);
	zassert_ok(stream_send(20U, 60U));
	check_sent(60U);

	zassert_ok(lora_test_cw(lora_dev, FREQ_HZ + 1000000U, 0, 1));
	/* The channel is set again already */
	zassert_ok(stream_send(20U, 60U));
	check_sent(60U);
	sx126x_emul_clear_cmds(radio);
	zassert_ok(lora_config_gfsk(lora_dev, &config));
	zassert_equal(count_cmds(CMD_SET_PACKET_TYPE), 1U);
	zassert_equal(count_cmds(CMD_SET_MODULATION), 1U);
	zassert_ok(stream_send(20U, 60U));
	check_sent(60U);

	/* The radio keeps its configuration asleep, with the registers written directly */
	zassert_ok(lora_keep_awake(lora_dev, false));
	zassert_equal(sx126x_emul_get_mode(radio), idle_mode());
	sx126x_emul_clear_cmds(radio);
	zassert_ok(lora_config_gfsk(lora_dev, &config));
	zassert_equal(count_config_cmds(), 0U);
	zassert_ok(lora_recv_async(lora_dev, recv_cb, NULL));
	zassert_equal(sx126x_emul_reg_peek(radio, REG_TX_CLAMP) & TX_CLAMP, TX_CLAMP);
	zassert_equal(sx126x_emul_reg_peek(radio, REG_OCP), OCP_140_MA);
	zassert_equal(sx126x_emul_reg_peek(radio, REG_TX_MODULATION) & BIT(2), BIT(2));
	check_received(60U, PREAMBLE_LEN);
}

/* Fail the transfer that comes after a number of others */
struct transfer_failure {
	int countdown;
	enum sx126x_emul_transfer_fault fault;
};

static void fail_on_countdown(const struct emul *target, const struct sx126x_emul_cmd *cmd,
			      void *user_data)
{
	struct transfer_failure *failure = user_data;

	ARG_UNUSED(cmd);

	if (failure->countdown-- == 0) {
		sx126x_emul_fail_transfer(target, failure->fault);
	}
}

static const enum sx126x_emul_transfer_fault transfer_faults[] = {
	SX126X_EMUL_TRANSFER_LOST,
	SX126X_EMUL_TRANSFER_REPORTED,
};

/* A configuration that fails halfway is completed by the next one */
ZTEST(sx126x_power, test_config_failure)
{
	struct lora_modem_config_gfsk config = stream_config();
	struct lora_modem_config lora = lora_config_default();
	size_t transfers;

	zassert_ok(lora_keep_awake(lora_dev, true));
	zassert_ok(lora_config(lora_dev, &lora));
	sx126x_emul_clear_cmds(radio);
	zassert_ok(lora_config_gfsk(lora_dev, &config));
	transfers = sx126x_emul_get_cmd_count(radio);

	ARRAY_FOR_EACH(transfer_faults, i) {
		for (size_t n = 0U; n < transfers; n++) {
			struct transfer_failure failure = {
				.countdown = (int)n,
				.fault = transfer_faults[i],
			};

			zassert_ok(lora_config(lora_dev, &lora));
			sx126x_emul_clear_cmds(radio);

			/* Reported, but for the transfer that leaves the radio in standby */
			sx126x_emul_set_cmd_callback(radio, fail_on_countdown, &failure);
			if (lora_config_gfsk(lora_dev, &config) == 0) {
				zassert_equal(n, transfers - 1U, "Transfer %zu", n);
			}
			sx126x_emul_set_cmd_callback(radio, NULL, NULL);
			zassert_ok(lora_config_gfsk(lora_dev, &config), "Transfer %zu", n);
			zassert_true(count_config_cmds() >= 5U, "Transfer %zu", n);
			/*
			 * A radio left in a mode the driver does not know is woken up. BUSY does
			 * not tell whether it sleeps or starts its TCXO: that may be too early.
			 */
			sx126x_emul_clear_faults(radio);

			zassert_ok(stream_send(20U, 60U));
			check_sent(60U);
			zassert_ok(lora_recv_async(lora_dev, recv_cb, NULL));
			check_received(60U, PREAMBLE_LEN);
			zassert_ok(lora_recv_async(lora_dev, NULL, NULL));
		}
	}
}

/* An operation that fails leaves the driver not sure of what the radio has: it sets all of it */
ZTEST(sx126x_power, test_config_after_failure)
{
	struct lora_modem_config_gfsk config = stream_config();
	const size_t len = IS_ENABLED(CONFIG_LORA_SX126X_NATIVE_LONG_TX) ? 300U : 200U;
	size_t transfers;

	for (unsigned int i = 0U; i < 2U * ARRAY_SIZE(transfer_faults); i++) {
		zassert_ok(lora_keep_awake(lora_dev, (i % 2U) != 0U));
		zassert_ok(lora_config_gfsk(lora_dev, &config));
		zassert_ok(stream_send(20U, len));
		sx126x_emul_clear_cmds(radio);
		zassert_ok(stream_send(20U, len));
		transfers = sx126x_emul_get_cmd_count(radio);

		for (size_t n = 0U; n < transfers; n++) {
			struct transfer_failure failure = {
				.countdown = (int)n,
				.fault = transfer_faults[i / 2U],
			};

			/* Reported, but for the transfer that puts the radio to sleep */
			sx126x_emul_set_cmd_callback(radio, fail_on_countdown, &failure);
			if (stream_send(20U, len) == 0) {
				zassert_equal(n, transfers - 1U, "Transfer %zu", n);
			}
			sx126x_emul_set_cmd_callback(radio, NULL, NULL);

			sx126x_emul_clear_cmds(radio);
			zassert_ok(lora_config_gfsk(lora_dev, &config), "Transfer %zu", n);
			zassert_equal(count_config_cmds(), 5U, "%zu settings after transfer %zu",
				      count_config_cmds(), n);
			zassert_ok(stream_send(20U, len), "Transfer %zu", n);
			check_sent(len);
			zassert_ok(lora_recv_async(lora_dev, recv_cb, NULL));
			check_received(300U, PREAMBLE_LEN);
			zassert_ok(lora_recv_async(lora_dev, NULL, NULL));
		}
	}
}

/* A wake-up that fails is made up for by the next one, also of a radio that is to stay awake */
ZTEST(sx126x_power, test_wake_failure)
{
	struct lora_modem_config_gfsk config = stream_config();

	ARRAY_FOR_EACH(transfer_faults, i) {
		struct transfer_failure failure = {.fault = transfer_faults[i]};

		zassert_ok(lora_keep_awake(lora_dev, false));
		zassert_ok(lora_config_gfsk(lora_dev, &config));
		zassert_equal(sx126x_emul_get_mode(radio), idle_mode());
		zassert_ok(lora_keep_awake(lora_dev, true));

		sx126x_emul_set_cmd_callback(radio, fail_on_countdown, &failure);
		zassert_not_ok(stream_send(20U, 60U));
		sx126x_emul_set_cmd_callback(radio, NULL, NULL);

		zassert_ok(lora_config_gfsk(lora_dev, &config));
		zassert_ok(stream_send(20U, 60U));
		check_sent(60U);
	}
}

/* The radio ends up asleep although the command that stops its reception fails */
ZTEST(sx126x_power, test_stop_failure)
{
	struct lora_modem_config_gfsk config = stream_config();

	ARRAY_FOR_EACH(transfer_faults, i) {
		struct transfer_failure failure = {.fault = transfer_faults[i]};

		zassert_ok(lora_config_gfsk(lora_dev, &config));
		zassert_ok(lora_recv_async(lora_dev, recv_cb, NULL));
		sx126x_emul_set_cmd_callback(radio, fail_on_countdown, &failure);
		(void)lora_recv_async(lora_dev, NULL, NULL);
		sx126x_emul_set_cmd_callback(radio, NULL, NULL);
		zassert_true(failure.countdown < 0);
		zassert_equal(sx126x_emul_get_mode(radio), idle_mode(), "In mode %u",
			      sx126x_emul_get_mode(radio));
		zassert_equal(sx126x_emul_get_faults(radio), 0U);

		zassert_ok(lora_recv_async(lora_dev, recv_cb, NULL));
		check_received(60U, PREAMBLE_LEN);
		zassert_ok(lora_recv_async(lora_dev, NULL, NULL));
	}
}

/* The settings of a radio that sleeps by itself in a duty cycle, though it is kept awake */
ZTEST(sx126x_power, test_duty_cycle_kept_awake)
{
	struct lora_modem_config_gfsk config = fixed_config(20U);
	struct lora_modem_config_gfsk stream = stream_config();

	zassert_ok(lora_keep_awake(lora_dev, true));
	for (unsigned int i = 0U; i < 2U; i++) {
		zassert_ok(lora_config_gfsk(lora_dev, &config));
		zassert_ok(lora_recv_duty_cycle_async(lora_dev, K_MSEC(20), K_MSEC(30), recv_cb,
						      NULL));
		k_msleep(100);
		if (i != 0U) {
			/* It gets a packet, and sleeps no more after it */
			rx_expect(20);
			air_send(20U, PREAMBLE_LEN);
			zassert_ok(k_sem_take(&rx_sem, air_timeout(20U)));
			zassert_false(rx.corrupt);
		}
		zassert_ok(lora_recv_duty_cycle_async(lora_dev, K_MSEC(20), K_MSEC(30), NULL,
						      NULL));
		zassert_ok(stream_send(20U, 20U));
		check_sent(20U);

		zassert_ok(lora_config_gfsk(lora_dev, &stream));
		zassert_ok(lora_recv_async(lora_dev, recv_cb, NULL));
		check_received(300U, PREAMBLE_LEN);
		zassert_ok(lora_recv_async(lora_dev, NULL, NULL));
	}
}

/* A radio whose TCXO does not start is not taken for one that works */
ZTEST(sx126x_power, test_tcxo_does_not_start)
{
	const struct device *const dev = DEVICE_DT_GET(DT_NODELABEL(bad_tcxo));

	sx126x_emul_set_xosc_fault(EMUL_DT_GET(DT_NODELABEL(bad_tcxo)), true);
	zassert_not_ok(device_init(dev));
	zassert_false(device_is_ready(dev));
}

ZTEST(sx126x_power, test_keep_awake)
{
	struct lora_modem_config_gfsk config = stream_config();
	int64_t start;

	config.tx_power = 7;
	zassert_ok(lora_config_gfsk(lora_dev, &config));
	zassert_equal(sx126x_emul_get_mode(radio), idle_mode());

	/* A sleeping radio is left alone */
	sx126x_emul_clear_cmds(radio);
	start = k_uptime_ticks();
	zassert_ok(lora_keep_awake(lora_dev, true));
	zassert_ok(lora_keep_awake(lora_dev, false));
	zassert_equal(sx126x_emul_get_cmd_count(radio), 0U);
	zassert_equal(k_uptime_ticks(), start);

	/*
	 * Kept awake, the TCXO runs from one operation to the next, and every operation gets the
	 * interrupts that end it
	 */
	zassert_ok(lora_keep_awake(lora_dev, true));
	zassert_ok(lora_config_gfsk(lora_dev, &config));
	zassert_equal(sx126x_emul_get_mode(radio), SX126X_EMUL_MODE_STDBY_XOSC);
	zassert_ok(lora_recv_async(lora_dev, recv_cb, NULL));
	for (unsigned int i = 0U; i < 3U; i++) {
		check_received(60U, PREAMBLE_LEN);

		sx126x_emul_clear_cmds(radio);
		start = k_uptime_ticks();
		zassert_ok(lora_recv_async(lora_dev, NULL, NULL));
		zassert_ok(stream_send(20U, 60U));
		check_sent(60U);
		zassert_true(k_ticks_to_us_floor64(k_uptime_ticks() - start) <
				     bytes_to_us(AIR_HDR_LEN + 60U) + USEC_PER_MSEC,
			     "The transmission waited for the TCXO");
		zassert_equal(sx126x_emul_get_mode(radio), SX126X_EMUL_MODE_STDBY_XOSC);
		zassert_equal(gpio_emul_output_get_dt(&antenna), 0);

		start = k_uptime_ticks();
		zassert_ok(lora_recv_async(lora_dev, recv_cb, NULL));
		zassert_true(k_ticks_to_us_floor64(k_uptime_ticks() - start) < USEC_PER_MSEC,
			     "The reception waited for the TCXO");
		zassert_false(standby_rc_sent());
		zassert_equal(count_cmds(CMD_SET_SLEEP), 0U);
	}

	/* Let go: asleep at the end of the operation */
	zassert_ok(lora_keep_awake(lora_dev, false));
	zassert_equal(sx126x_emul_get_mode(radio), SX126X_EMUL_MODE_RX);
	zassert_ok(lora_recv_async(lora_dev, NULL, NULL));
	zassert_equal(sx126x_emul_get_mode(radio), idle_mode());

	/* And at once between operations */
	zassert_ok(lora_keep_awake(lora_dev, true));
	zassert_ok(stream_send(20U, 60U));
	zassert_equal(sx126x_emul_get_mode(radio), SX126X_EMUL_MODE_STDBY_XOSC);
	zassert_ok(lora_keep_awake(lora_dev, false));
	zassert_equal(sx126x_emul_get_mode(radio), idle_mode());
}

ZTEST(sx126x_power, test_rf_switch)
{
	struct lora_modem_config_gfsk config = stream_config();
	static uint8_t buf[100];

	zassert_ok(lora_config_gfsk(lora_dev, &config));
	zassert_ok(lora_recv_async(lora_dev, recv_cb, NULL));
	zassert_equal(gpio_emul_output_get_dt(&antenna), 1);
	zassert_equal(gpio_emul_output_get_dt(&rx_switch), 1);
	zassert_equal(gpio_emul_output_get_dt(&tx_switch), 0);
	/* Still so after a packet, which passes through standby */
	check_received(60U, PREAMBLE_LEN);
	zassert_equal(gpio_emul_output_get_dt(&rx_switch), 1);
	zassert_ok(lora_recv_async(lora_dev, NULL, NULL));
	zassert_equal(gpio_emul_output_get_dt(&antenna), 0);
	zassert_equal(gpio_emul_output_get_dt(&rx_switch), 0);

	zassert_ok(lora_send_async(lora_dev, buf, sizeof(buf), NULL));
	zassert_equal(gpio_emul_output_get_dt(&antenna), 1);
	zassert_equal(gpio_emul_output_get_dt(&rx_switch), 0);
	zassert_equal(gpio_emul_output_get_dt(&tx_switch), 1);
	k_sleep(air_timeout(sizeof(buf)));
	zassert_equal(gpio_emul_output_get_dt(&antenna), 0);
	zassert_equal(gpio_emul_output_get_dt(&tx_switch), 0);
}

/* An interrupt raised after the status was read, and before that is cleared */
static void raise_on_clear(const struct emul *target, const struct sx126x_emul_cmd *cmd,
			   void *user_data)
{
	bool *pending = user_data;

	if (cmd->opcode == CMD_CLR_IRQ_STATUS && *pending) {
		*pending = false;
		sx126x_emul_raise_irq(target, IRQ_RX_DONE);
	}
}

/* It gives no edge on DIO1, which stays high */
ZTEST(sx126x_power, test_interrupt_without_edge)
{
	struct lora_modem_config_gfsk config = fixed_config(32U);
	bool pending = false;

	zassert_ok(lora_config_gfsk(lora_dev, &config));
	zassert_ok(lora_recv_async(lora_dev, recv_cb, NULL));
	sx126x_emul_set_cmd_callback(radio, raise_on_clear, &pending);
	sx126x_emul_clear_cmds(radio);
	pending = true;
	sx126x_emul_raise_irq(radio, IRQ_CRC_ERR);
	k_msleep(5);
	zassert_false(pending);
	zassert_equal(count_cmds(CMD_GET_RX_BUFFER_STATUS), 1U, "RX done not handled");
}

/* The LoRa modem, between GFSK packets */
ZTEST(sx126x_power, test_lora)
{
	struct lora_modem_config_gfsk gfsk = stream_config();
	struct lora_modem_config config = lora_config_default();
	uint8_t buf[20] = {0};
	int64_t start;

	for (unsigned int i = 0U; i < 4U; i++) {
		zassert_ok(lora_keep_awake(lora_dev, (i % 2U) != 0U));
		zassert_ok(lora_config(lora_dev, &config));
		start = k_uptime_get();
		zassert_ok(lora_send(lora_dev, buf, sizeof(buf)));
		zassert_true(k_uptime_get() - start >= lora_airtime(lora_dev, sizeof(buf)) - 1);
		zassert_ok(lora_recv_async(lora_dev, recv_cb, NULL));
		zassert_equal(sx126x_emul_get_mode(radio), SX126X_EMUL_MODE_RX);
		zassert_ok(lora_recv_async(lora_dev, NULL, NULL));
		zassert_ok(lora_recv_duty_cycle_async(lora_dev, K_MSEC(20), K_MSEC(30), recv_cb,
						      NULL));
		k_msleep(100);
		zassert_ok(lora_recv_duty_cycle_async(lora_dev, K_MSEC(20), K_MSEC(30), NULL,
						      NULL));
		zassert_ok(lora_send(lora_dev, buf, sizeof(buf)));

		zassert_ok(lora_config_gfsk(lora_dev, &gfsk));
		zassert_ok(stream_send(20U, 60U));
		check_sent(60U);
		zassert_ok(lora_recv_async(lora_dev, recv_cb, NULL));
		check_received(300U, PREAMBLE_LEN);
		zassert_ok(lora_recv_async(lora_dev, NULL, NULL));
	}
}

/* The modulation of a packet sent as lora_config_default() sets the radio */
static const struct sx127x_emul_lora_params lora_params_default = {
	.bandwidth_hz = 125000U,
	.preamble_len = 8U,
	.spreading_factor = 7U,
	.coding_rate = 1U,
	.sync_word = 0x12U,
	.crc = true,
};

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

/* Receive a LoRa packet of len bytes of the pattern, the receiver being on */
static void check_lora_received(const struct sx127x_emul_lora_params *params, size_t len)
{
	uint8_t data[255];

	for (size_t i = 0U; i < len; i++) {
		data[i] = pattern(i);
	}

	rx_expect(0);
	zassert_ok(sx126x_emul_air_receive_lora(radio, SOURCE, FREQ_HZ, params, data, len,
						RSSI_DBM));
	zassert_ok(k_sem_take(&rx_sem, K_NSEC(sx126x_emul_lora_airtime_ns(params, len) +
					      10 * NSEC_PER_MSEC)),
		   "%zu bytes not received", len);
	zassert_equal(rx.size, len);
	zassert_false(rx.corrupt);
	zassert_equal(rx.rssi, RSSI_DBM);
	zassert_equal(sx126x_emul_get_mode(radio), SX126X_EMUL_MODE_RX);
}

ZTEST(sx126x_lora, test_tx)
{
	struct lora_modem_config config = lora_config_default();
	struct sx127x_emul_lora_params expected = lora_params_default;
	uint8_t data[255];
	int64_t start;

	for (size_t i = 0U; i < sizeof(data); i++) {
		data[i] = pattern(i);
	}

	zassert_ok(lora_config(lora_dev, &config));
	start = k_uptime_get();
	zassert_ok(lora_send(lora_dev, data, 20U));
	zassert_true(k_uptime_get() - start >= lora_airtime(lora_dev, 20U) - 1);
	zassert_equal(lora_air.packets, 1U);
	zassert_equal(lora_air.len, 20U);
	zassert_mem_equal(lora_air.data, data, 20U);
	zassert_within(lora_air.freq_hz, FREQ_HZ, FREQ_STEP_HZ);
	check_lora_params(&lora_air.params, &expected);
	zassert_equal(sx126x_emul_get_mode(radio), idle_mode());

	/* The longest packet */
	zassert_ok(lora_send(lora_dev, data, sizeof(data)));
	zassert_equal(lora_air.packets, 2U);
	zassert_equal(lora_air.len, sizeof(data));
	zassert_mem_equal(lora_air.data, data, sizeof(data));

	/* Other settings */
	config.bandwidth = BW_62_KHZ;
	config.datarate = SF_11;
	config.coding_rate = CR_4_8;
	config.preamble_len = 12U;
	config.sync_word = 0x34U;
	config.iq_inverted = true;
	config.packet_crc_disable = true;
	expected = (struct sx127x_emul_lora_params){
		.bandwidth_hz = 62500U,
		.preamble_len = 12U,
		.spreading_factor = 11U,
		.coding_rate = 4U,
		.sync_word = 0x34U,
		.iq_inverted = true,
		.low_data_rate_optimize = true,
	};
	zassert_ok(lora_config(lora_dev, &config));
	zassert_ok(lora_send(lora_dev, data, 20U));
	zassert_equal(lora_air.packets, 3U);
	zassert_equal(lora_air.len, 20U);
	zassert_mem_equal(lora_air.data, data, 20U);
	check_lora_params(&lora_air.params, &expected);
	zassert_equal(air.len, 0U, "Bytes of the GFSK modem");
}

/* A reception goes on until it is stopped, whether packets come in or not */
ZTEST(sx126x_lora, test_rx)
{
	struct lora_modem_config config = lora_config_default();
	struct sx127x_emul_lora_params params = lora_params_default;
	uint8_t buf[255] = {0};
	int16_t rssi;
	int8_t snr;

	config.tx = false;
	zassert_ok(lora_config(lora_dev, &config));
	zassert_ok(lora_recv_async(lora_dev, recv_cb, NULL));
	for (unsigned int i = 0U; i < 3U; i++) {
		k_sleep(K_SECONDS(30));
		zassert_equal(sx126x_emul_get_mode(radio), SX126X_EMUL_MODE_RX, "Ended by itself");
		check_lora_received(&params, 1U);
		check_lora_received(&params, 40U);
		check_lora_received(&params, 255U);
	}

	/* What another modulation carries is not received */
	rx_expect(0);
	params.spreading_factor = 8U;
	zassert_ok(sx126x_emul_air_receive_lora(radio, SOURCE, FREQ_HZ, &params, buf, 20U,
						RSSI_DBM));
	k_msleep(300);
	zassert_equal(atomic_get(&rx.packets), 0);
	zassert_ok(lora_recv_async(lora_dev, NULL, NULL));
	zassert_equal(sx126x_emul_get_mode(radio), idle_mode());

	/* A blocking one takes its whole time */
	int64_t start = k_uptime_get();

	zassert_equal(lora_recv(lora_dev, buf, sizeof(buf), K_MSEC(200), &rssi, &snr), -EAGAIN);
	zassert_true(k_uptime_get() - start >= 200);
}

/*
 * Calibrations of the image since the commands were last cleared. Each is followed by standby:
 * without it, an STM32WLE5 sometimes never receives anything afterwards.
 */
static size_t check_calibrations(void)
{
	size_t total = sx126x_emul_get_cmd_count(radio);
	struct sx126x_emul_cmd cmd;
	size_t count = 0U;

	zassert_true(total <= SX126X_EMUL_CMD_COUNT, "Commands lost");
	for (size_t i = 0U; i < total; i++) {
		zassert_ok(sx126x_emul_get_cmd(radio, i, &cmd));
		if (cmd.opcode != CMD_CALIBRATE_IMAGE) {
			continue;
		}

		count++;
		zassert_ok(sx126x_emul_get_cmd(radio, i + 1U, &cmd), "Nothing after it");
		zassert_equal(cmd.opcode, CMD_SET_STANDBY, "0x%02x after it", cmd.opcode);
		zassert_equal(cmd.data[0], STANDBY_RC);
	}

	return count;
}

/*
 * A LoRa configuration calibrates the image again, as the temperature may have changed, but not
 * when the radio is awake already and kept so
 */
ZTEST(sx126x_lora, test_calibration)
{
	struct lora_modem_config_gfsk gfsk = stream_config();
	struct lora_modem_config config = lora_config_default();
	bool sleeps = IS_ENABLED(CONFIG_LORA_SX126X_NATIVE_SLEEP);

	for (unsigned int i = 0U; i < 2U; i++) {
		bool awake = i != 0U;

		config.frequency = FREQ_HZ;
		zassert_ok(lora_keep_awake(lora_dev, awake));

		/* Another modem */
		zassert_ok(lora_config(lora_dev, &config));
		sx126x_emul_clear_cmds(radio);
		zassert_ok(lora_config_gfsk(lora_dev, &gfsk));
		zassert_equal(check_calibrations(), 1U);
		sx126x_emul_clear_cmds(radio);
		zassert_ok(lora_config(lora_dev, &config));
		zassert_equal(check_calibrations(), 1U);

		/* The same again */
		sx126x_emul_clear_cmds(radio);
		zassert_ok(lora_config(lora_dev, &config));
		zassert_equal(check_calibrations(), awake ? 0U : 1U);

		/* Another band */
		sx126x_emul_clear_cmds(radio);
		config.frequency = 434000000U;
		zassert_ok(lora_config(lora_dev, &config));
		zassert_equal(check_calibrations(), 1U);
		sx126x_emul_clear_cmds(radio);
		config.frequency = FREQ_HZ;
		zassert_ok(lora_config(lora_dev, &config));
		zassert_equal(check_calibrations(), 1U);

		zassert_ok(lora_recv_async(lora_dev, recv_cb, NULL));
		check_lora_received(&lora_params_default, 60U);
		zassert_ok(lora_recv_async(lora_dev, NULL, NULL));
	}

	/* Kept awake from now on, but asleep until the first configuration */
	for (unsigned int i = 0U; i < 2U; i++) {
		zassert_ok(lora_keep_awake(lora_dev, false));
		zassert_ok(lora_keep_awake(lora_dev, true));
		zassert_equal(sx126x_emul_get_mode(radio), idle_mode());
		sx126x_emul_clear_cmds(radio);
		zassert_ok(lora_config(lora_dev, &config));
		zassert_equal(check_calibrations(), sleeps ? 1U : 0U);
		for (unsigned int j = 0U; j < 3U; j++) {
			sx126x_emul_clear_cmds(radio);
			config.tx = !config.tx;
			zassert_ok(lora_config(lora_dev, &config));
			zassert_equal(check_calibrations(), 0U);
		}

		/* The calibrated radio receives, and stays calibrated */
		zassert_ok(lora_recv_async(lora_dev, recv_cb, NULL));
		check_lora_received(&lora_params_default, 60U);
		zassert_ok(lora_recv_async(lora_dev, NULL, NULL));
		sx126x_emul_clear_cmds(radio);
		zassert_ok(lora_config(lora_dev, &config));
		zassert_equal(check_calibrations(), 0U);
	}

	/* An operation that wakes the radio up calibrates nothing, nor does what follows it */
	zassert_ok(lora_keep_awake(lora_dev, false));
	zassert_ok(lora_keep_awake(lora_dev, true));
	sx126x_emul_clear_cmds(radio);
	zassert_ok(lora_recv_async(lora_dev, recv_cb, NULL));
	zassert_ok(lora_recv_async(lora_dev, NULL, NULL));
	zassert_ok(lora_config(lora_dev, &config));
	zassert_equal(check_calibrations(), 0U);
}

/* As with GFSK, a configuration only tells the radio what changes */
ZTEST(sx126x_lora, test_config_changes_only)
{
	struct lora_modem_config_gfsk gfsk = stream_config();
	struct lora_modem_config config = lora_config_default();
	struct sx127x_emul_lora_params expected = lora_params_default;
	uint8_t buf[20] = {0};

	zassert_ok(lora_keep_awake(lora_dev, true));
	zassert_ok(lora_config_gfsk(lora_dev, &gfsk));
	sx126x_emul_clear_cmds(radio);
	zassert_ok(lora_config(lora_dev, &config));
	zassert_equal(count_config_cmds(), 5U);

	/* The same again, and the other direction */
	sx126x_emul_clear_cmds(radio);
	zassert_ok(lora_config(lora_dev, &config));
	zassert_equal(sx126x_emul_get_cmd_count(radio), 0U);
	config.tx = !config.tx;
	zassert_ok(lora_config(lora_dev, &config));
	zassert_equal(sx126x_emul_get_cmd_count(radio), 0U);

	/* Another channel of the band, power, modulation and sync word, one at a time */
	config.frequency += 200000U;
	zassert_ok(lora_config(lora_dev, &config));
	zassert_equal(sx126x_emul_get_cmd_count(radio), 1U);
	zassert_equal(count_cmds(CMD_SET_RF_FREQUENCY), 1U);

	sx126x_emul_clear_cmds(radio);
	config.tx_power = 5;
	zassert_ok(lora_config(lora_dev, &config));
	zassert_equal(count_config_cmds(), 1U);
	zassert_equal(count_cmds(CMD_SET_TX_PARAMS), 1U);

	sx126x_emul_clear_cmds(radio);
	config.datarate = SF_8;
	expected.spreading_factor = 8U;
	zassert_ok(lora_config(lora_dev, &config));
	zassert_equal(sx126x_emul_get_cmd_count(radio), 1U);
	zassert_equal(count_cmds(CMD_SET_MODULATION), 1U);

	sx126x_emul_clear_cmds(radio);
	config.sync_word = 0x34U;
	expected.sync_word = 0x34U;
	zassert_ok(lora_config(lora_dev, &config));
	zassert_equal(sx126x_emul_get_cmd_count(radio), 1U);
	zassert_equal(count_cmds(CMD_WRITE_REGISTER), 1U);

	/* The packets are sent with all of that, also after an operation and a configuration */
	config.tx = true;
	for (unsigned int i = 0U; i < 2U; i++) {
		zassert_ok(lora_send(lora_dev, buf, sizeof(buf)));
		zassert_equal(lora_air.packets, i + 1U);
		zassert_within(lora_air.freq_hz, config.frequency, FREQ_STEP_HZ);
		check_lora_params(&lora_air.params, &expected);
		sx126x_emul_clear_cmds(radio);
		zassert_ok(lora_config(lora_dev, &config));
		zassert_equal(sx126x_emul_get_cmd_count(radio), 0U);
	}

	/* All of it after the other modem */
	zassert_ok(lora_config_gfsk(lora_dev, &gfsk));
	sx126x_emul_clear_cmds(radio);
	zassert_ok(lora_config(lora_dev, &config));
	zassert_equal(count_config_cmds(), 5U);
	zassert_ok(lora_send(lora_dev, buf, sizeof(buf)));
	check_lora_params(&lora_air.params, &expected);

	/* Only the calibration after sleep, which keeps the rest, then nothing again */
	zassert_ok(lora_keep_awake(lora_dev, false));
	zassert_ok(lora_keep_awake(lora_dev, true));
	sx126x_emul_clear_cmds(radio);
	zassert_ok(lora_config(lora_dev, &config));
	zassert_equal(count_config_cmds(), IS_ENABLED(CONFIG_LORA_SX126X_NATIVE_SLEEP) ? 1U : 0U);
	zassert_equal(count_cmds(CMD_CALIBRATE_IMAGE), count_config_cmds());
	zassert_equal(count_cmds(CMD_WRITE_REGISTER), 0U);
	sx126x_emul_clear_cmds(radio);
	zassert_ok(lora_config(lora_dev, &config));
	zassert_equal(sx126x_emul_get_cmd_count(radio), 0U);
	zassert_ok(lora_send(lora_dev, buf, sizeof(buf)));
	check_lora_params(&lora_air.params, &expected);
}

/*
 * A packet that starts as soon as a transmission is over, as an answer does, is received although
 * the application configures the other direction first. The shortest symbols leave the least time:
 * 4 symbols of the preamble, 1 ms.
 */
ZTEST(sx126x_lora, test_turnaround)
{
	struct lora_modem_config config = lora_config_default();
	struct sx127x_emul_lora_params params = lora_params_default;
	uint8_t data[20];

	for (size_t i = 0U; i < sizeof(data); i++) {
		data[i] = pattern(i);
	}

	config.bandwidth = BW_500_KHZ;
	params.bandwidth_hz = 500000U;
	zassert_ok(lora_keep_awake(lora_dev, true));
	for (unsigned int i = 0U; i < 3U; i++) {
		config.tx = true;
		zassert_ok(lora_config(lora_dev, &config));
		zassert_ok(lora_send(lora_dev, data, sizeof(data)));

		rx_expect(0);
		zassert_ok(sx126x_emul_air_receive_lora(radio, SOURCE, FREQ_HZ, &params, data,
							sizeof(data), RSSI_DBM));
		config.tx = false;
		zassert_ok(lora_config(lora_dev, &config));
		zassert_ok(lora_recv_async(lora_dev, recv_cb, NULL));
		zassert_ok(k_sem_take(&rx_sem, K_MSEC(100)), "Answer lost");
		zassert_equal(rx.size, sizeof(data));
		zassert_false(rx.corrupt);
		zassert_ok(lora_recv_async(lora_dev, NULL, NULL));
	}
}

/* What the reception needs stays set in the other modem, in sleep, and after a new start */
ZTEST(sx126x_lora, test_rx_after_switch)
{
	struct lora_modem_config_gfsk gfsk = stream_config();
	struct lora_modem_config config = lora_config_default();

	for (unsigned int i = 0U; i < 4U; i++) {
		zassert_ok(lora_keep_awake(lora_dev, (i % 2U) != 0U));

		zassert_ok(lora_config_gfsk(lora_dev, &gfsk));
		zassert_ok(lora_recv_async(lora_dev, recv_cb, NULL));
		check_received(300U, PREAMBLE_LEN);
		zassert_ok(lora_recv_async(lora_dev, NULL, NULL));

		zassert_ok(lora_config(lora_dev, &config));
		for (unsigned int j = 0U; j < 2U; j++) {
			/* Asleep in between, unless kept awake */
			k_msleep(50);
			zassert_ok(lora_recv_async(lora_dev, recv_cb, NULL));
			k_msleep(500);
			check_lora_received(&lora_params_default, 60U);
			zassert_ok(lora_recv_async(lora_dev, NULL, NULL));
		}
	}

	zassert_ok(lora_config_gfsk(lora_dev, &gfsk));
	zassert_ok(lora_recv_async(lora_dev, recv_cb, NULL));
	check_received(20U, PREAMBLE_LEN);
}

/*
 * As with GFSK, the level read right after the start is the one on the channel. The time that takes
 * depends on the bandwidth, not on the spreading factor.
 */
ZTEST(sx126x_lora, test_rssi_start)
{
	static const struct {
		enum lora_signal_bandwidth bandwidth;
		uint32_t hz;
	} cases[] = {
		{BW_7_KHZ, 7810U},     {BW_15_KHZ, 15630U},   {BW_31_KHZ, 31250U},
		{BW_62_KHZ, 62500U},   {BW_125_KHZ, 125000U}, {BW_250_KHZ, 250000U},
		{BW_500_KHZ, 500000U},
	};
	static const enum lora_datarate datarates[] = {SF_7, SF_12};
	struct lora_modem_config config = lora_config_default();
	int16_t rssi;
	uint32_t us;

	config.tx = false;
	sx126x_emul_set_noise_floor(radio, -95);
	for (unsigned int i = 0U; i < 2U * ARRAY_SIZE(datarates); i++) {
		zassert_ok(lora_keep_awake(lora_dev, (i % 2U) != 0U));
		config.datarate = datarates[i / 2U];
		ARRAY_FOR_EACH_PTR(cases, c) {
			uint32_t settling_us = 150U + 128U * USEC_PER_SEC / c->hz;

			config.bandwidth = c->bandwidth;
			zassert_ok(lora_config(lora_dev, &config));
			zassert_ok(lora_recv_async(lora_dev, recv_cb, NULL));
			us = timed_rssi(&rssi);
			zassert_equal(rssi, -95, "%d dBm at %u Hz", rssi, c->hz);
			zassert_true(us <= settling_us + 10U, "%u us at %u Hz", us, c->hz);
			us = timed_rssi(&rssi);
			zassert_equal(rssi, -95);
			zassert_true(us < 10U, "Waited %u us again", us);
			zassert_ok(lora_recv_async(lora_dev, NULL, NULL));
		}
	}

	sx126x_emul_set_noise_floor(radio, -120);
}

ZTEST_SUITE(sx126x_stream, NULL, suite_setup, before, after, NULL);
ZTEST_SUITE(sx126x_gfsk, NULL, NULL, before, after, NULL);
ZTEST_SUITE(sx126x_power, NULL, NULL, before, after, NULL);
ZTEST_SUITE(sx126x_lora, NULL, NULL, before, after, NULL);

/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * Native SX127x driver against the SX1276 emulator: the test plays the other end of the link
 * through the emulator back-end.
 */

#include <stdlib.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/gpio/gpio_emul.h>
#include <zephyr/drivers/lora.h>
#include <zephyr/drivers/lora/sx127x_emul.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#define LORA_NODE DT_ALIAS(lora0)

#define FREQ_HZ      868100000U
#define FREQ_STEP_HZ 62U
#define RSSI_DBM     (-70)
#define NOISE_DBM    (-120)
#define SOURCE       7U
#define SOURCE_2     8U

#define GFSK_BITRATE 50000U
#define GFSK_FDEV    25000U
#define GFSK_BW      100000U
#define PREAMBLE_LEN 4U

#define REG_OPMODE          0x01U
#define REG_PA_CONFIG       0x09U
#define REG_PA_RAMP         0x0AU
#define REG_OCP             0x0BU
#define REG_RX_BW           0x12U
#define REG_FDEV_LSB        0x05U
#define REG_BITRATE_MSB     0x02U
#define REG_FDEV_MSB        0x04U
#define REG_FRF_MSB         0x06U
#define REG_PREAMBLE_DETECT 0x1FU
#define REG_PA_DAC          0x4DU

#define REG_LR_MODEM_CONFIG_2 0x1EU
#define REG_LR_PAYLOAD_LENGTH 0x22U
#define REG_LR_IF_FREQ_1      0x2FU
#define REG_LR_IF_FREQ_2      0x30U
#define REG_LR_DETECT_OPT     0x31U
#define REG_LR_HIGH_BW_OPT_1  0x36U
#define REG_LR_HIGH_BW_OPT_2  0x3AU

/* Start-up time of a crystal. The driver has waited for a TCXO before it wakes the radio. */
#define OSC_STARTUP_US (DT_NODE_HAS_PROP(LORA_NODE, tcxo_power_gpios) ? 0U : 250U)

#define STREAM_MAX 600U
#define AIR_SLOTS  4U

static const struct device *const lora_dev = DEVICE_DT_GET(LORA_NODE);
static const struct emul *const radio = EMUL_DT_GET(LORA_NODE);

static const struct gpio_dt_spec rfi = GPIO_DT_SPEC_GET(LORA_NODE, rfi_enable_gpios);
static const struct gpio_dt_spec rfo = GPIO_DT_SPEC_GET(LORA_NODE, rfo_enable_gpios);
static const struct gpio_dt_spec boost = GPIO_DT_SPEC_GET(LORA_NODE, pa_boost_enable_gpios);
static const struct gpio_dt_spec tcxo = GPIO_DT_SPEC_GET_OR(LORA_NODE, tcxo_power_gpios, {0});

/* What the emulated chip sent with its FSK modem */
static uint8_t fsk_stream[STREAM_MAX];
static size_t fsk_stream_len;
static uint32_t fsk_freq_hz;
static uint32_t fsk_bitrate;
static K_SEM_DEFINE(fsk_end, 0, 1);

/* What the emulated chip sent with its LoRa modem, and the RF switches at that time */
static uint8_t lora_packet[256];
static size_t lora_packet_len;
static uint32_t lora_freq_hz;
static struct sx127x_emul_lora_params lora_params;
static int lora_rfo;
static int lora_boost;
static K_SEM_DEFINE(lora_sent, 0, 1);

/* Transmissions of the other end, started from a timer */
struct air_slot {
	struct k_timer timer;
	bool lora;
	uint32_t source;
	struct sx127x_emul_lora_params params;
	uint8_t data[STREAM_MAX];
	size_t len;
	int16_t rssi;
};

static struct air_slot air[AIR_SLOTS];

/* Packets received asynchronously */
static uint8_t async_data[4][256];
static int async_len[4];
static int16_t async_rssi[4];
static atomic_t async_count;
static K_SEM_DEFINE(async_sem, 0, 4);

/* Calls of the packet length callback */
static atomic_t len_cb_calls;

static void fsk_tx_cb(const struct emul *target, uint32_t freq_hz, uint32_t bitrate,
		      const uint8_t *data, size_t len, bool end, void *user_data)
{
	ARG_UNUSED(target);
	ARG_UNUSED(user_data);

	fsk_freq_hz = freq_hz;
	fsk_bitrate = bitrate;
	len = MIN(len, STREAM_MAX - fsk_stream_len);
	memcpy(&fsk_stream[fsk_stream_len], data, len);
	fsk_stream_len += len;

	if (end) {
		k_sem_give(&fsk_end);
	}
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
	lora_rfo = gpio_emul_output_get_dt(&rfo);
	lora_boost = gpio_emul_output_get_dt(&boost);
	k_sem_give(&lora_sent);
}

static void air_expiry(struct k_timer *timer)
{
	struct air_slot *slot = CONTAINER_OF(timer, struct air_slot, timer);

	if (slot->lora) {
		(void)sx127x_emul_air_receive_lora(radio, slot->source, FREQ_HZ, &slot->params,
						   slot->data, slot->len, slot->rssi);
	} else {
		(void)sx127x_emul_air_receive(radio, slot->source, FREQ_HZ, GFSK_BITRATE,
					      slot->data, slot->len, slot->rssi);
	}
}

/* Make the other end send FSK bytes in delay_ms */
static void air_fsk_at(size_t idx, uint32_t delay_ms, const uint8_t *data, size_t len)
{
	struct air_slot *slot = &air[idx];

	slot->lora = false;
	slot->source = SOURCE;
	memcpy(slot->data, data, len);
	slot->len = len;
	slot->rssi = RSSI_DBM;
	k_timer_start(&slot->timer, K_MSEC(delay_ms), K_NO_WAIT);
}

/* Make the other end send a LoRa packet in delay_ms */
static void air_lora_at(size_t idx, uint32_t delay_ms, uint32_t source,
			const struct sx127x_emul_lora_params *params, const uint8_t *data,
			size_t len, int16_t rssi)
{
	struct air_slot *slot = &air[idx];

	slot->lora = true;
	slot->source = source;
	slot->params = *params;
	memcpy(slot->data, data, len);
	slot->len = len;
	slot->rssi = rssi;
	k_timer_start(&slot->timer, K_MSEC(delay_ms), K_NO_WAIT);
}

static void fill(uint8_t *buf, size_t len, uint8_t seed)
{
	for (size_t i = 0U; i < len; i++) {
		buf[i] = (uint8_t)(seed + i * 7U);
	}
}

/* PN9 whitening of the SX127x, seeded with 0x1FF */
static void pn9(uint8_t *buf, size_t len)
{
	uint16_t lfsr = 0x1FFU;

	for (size_t i = 0U; i < len; i++) {
		buf[i] ^= (uint8_t)lfsr;
		for (int b = 0; b < 8; b++) {
			uint16_t bit = (lfsr ^ (lfsr >> 5)) & 1U;

			lfsr = (lfsr >> 1) | (bit << 8);
		}
	}
}

/*
 * The over-the-air frame of a GFSK packet: preamble, sync word, then the length byte when it
 * is variable, the payload and the CRC-16-CCITT, whitened when set to.
 */
static size_t gfsk_frame(const struct lora_modem_config_gfsk *cfg, const uint8_t *payload,
			 size_t len, bool length_byte, uint8_t *frame)
{
	size_t pos = 0U;
	size_t body;
	uint16_t crc;

	memset(frame, 0xAA, cfg->preamble_len);
	pos += cfg->preamble_len;
	memcpy(&frame[pos], cfg->sync_word, cfg->sync_word_len);
	pos += cfg->sync_word_len;

	body = pos;
	if (length_byte) {
		frame[pos++] = (uint8_t)len;
	}

	memcpy(&frame[pos], payload, len);
	pos += len;

	if (!cfg->packet_crc_disable) {
		crc = ~crc16(0x1021U, 0x1D0FU, &frame[body], pos - body);
		frame[pos++] = (uint8_t)(crc >> 8);
		frame[pos++] = (uint8_t)crc;
	}

	if (cfg->whitening) {
		pn9(&frame[body], pos - body);
	}

	return pos;
}

static struct lora_modem_config_gfsk gfsk_config(void)
{
	return (struct lora_modem_config_gfsk){
		.frequency = FREQ_HZ,
		.bitrate = GFSK_BITRATE,
		.freq_deviation = GFSK_FDEV,
		.bandwidth = GFSK_BW,
		.pulse_shape = LORA_GFSK_PULSE_SHAPE_BT_0_5,
		.sync_word = {0xE6U, 0xD0U, 0x2BU},
		.sync_word_len = 3U,
		.preamble_len = PREAMBLE_LEN,
		.tx_power = 14,
	};
}

static struct lora_modem_config lora_config_default(void)
{
	return (struct lora_modem_config){
		.frequency = FREQ_HZ,
		.bandwidth = BW_125_KHZ,
		.datarate = SF_7,
		.coding_rate = CR_4_5,
		.preamble_len = 8U,
		.tx_power = 14,
	};
}

/* Emulator parameters of a packet sent as config sets the radio */
static struct sx127x_emul_lora_params lora_params_of(const struct lora_modem_config *config)
{
	static const struct {
		enum lora_signal_bandwidth bw;
		uint32_t hz;
	} bw[] = {
		{BW_7_KHZ, 7810U},     {BW_41_KHZ, 41670U},   {BW_62_KHZ, 62500U},
		{BW_125_KHZ, 125000U}, {BW_250_KHZ, 250000U}, {BW_500_KHZ, 500000U},
	};
	struct sx127x_emul_lora_params params = {
		.preamble_len = config->preamble_len,
		.spreading_factor = config->datarate,
		.coding_rate = config->coding_rate,
		.sync_word = (config->sync_word != 0U) ? config->sync_word
			     : config->public_network  ? 0x34U
						       : 0x12U,
		.implicit_header = config->explicit_header_disable,
		.crc = !config->packet_crc_disable,
		.iq_inverted = config->iq_inverted,
	};

	ARRAY_FOR_EACH(bw, i) {
		if (bw[i].bw == config->bandwidth) {
			params.bandwidth_hz = bw[i].hz;
		}
	}

	/* Symbols longer than 16 ms */
	params.low_data_rate_optimize =
		(BIT64(config->datarate) * USEC_PER_SEC) / params.bandwidth_hz > 16000U;

	return params;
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

static uint8_t expected_sleep_mode(void)
{
	return IS_ENABLED(CONFIG_LORA_SX127X_NATIVE_SLEEP) ? SX127X_EMUL_MODE_SLEEP
							   : SX127X_EMUL_MODE_STANDBY;
}

static void check_tcxo(bool on)
{
	if (tcxo.port != NULL) {
		zassert_equal(gpio_emul_output_get_dt(&tcxo), on ? 1 : 0);
	}
}

/* Read the RSSI. Returns how long that took. */
static uint32_t rssi_read_us(int16_t *rssi)
{
	uint32_t start = k_cycle_get_32();

	zassert_ok(lora_rssi(lora_dev, rssi));

	return k_cyc_to_us_floor32(k_cycle_get_32() - start);
}

/* What the start of the oscillator adds to the first RSSI read of a reception started now */
static uint32_t osc_wait_us(void)
{
	return (sx127x_emul_get_mode(radio) == SX127X_EMUL_MODE_SLEEP) ? OSC_STARTUP_US : 0U;
}

static void async_cb(const struct device *dev, uint8_t *data, uint16_t size, int16_t rssi,
		     int8_t snr, void *user_data)
{
	atomic_val_t idx = atomic_inc(&async_count);

	ARG_UNUSED(dev);
	ARG_UNUSED(snr);
	ARG_UNUSED(user_data);

	if (idx < ARRAY_SIZE(async_data)) {
		memcpy(async_data[idx], data, size);
		async_len[idx] = size;
		async_rssi[idx] = rssi;
	}

	k_sem_give(&async_sem);
}

static void *suite_setup(void)
{
	zassert_true(device_is_ready(lora_dev), "LoRa device not ready");

	ARRAY_FOR_EACH_PTR(air, slot) {
		k_timer_init(&slot->timer, air_expiry, NULL);
	}

	return NULL;
}

static void before(void *fixture)
{
	ARG_UNUSED(fixture);

	sx127x_emul_set_tx_callback(radio, fsk_tx_cb, NULL);
	sx127x_emul_set_lora_tx_callback(radio, lora_tx_cb, NULL);
	sx127x_emul_set_noise_floor(radio, NOISE_DBM);

	/* Let what a previous test put on air fade out */
	k_msleep(50);

	fsk_stream_len = 0U;
	lora_packet_len = 0U;
	k_sem_reset(&fsk_end);
	k_sem_reset(&lora_sent);
	k_sem_reset(&async_sem);
	atomic_set(&async_count, 0);
	atomic_set(&len_cb_calls, 0);
}

static void after(void *fixture)
{
	ARG_UNUSED(fixture);

	ARRAY_FOR_EACH_PTR(air, slot) {
		k_timer_stop(&slot->timer);
	}

	(void)lora_recv_async(lora_dev, NULL, NULL);
	(void)lora_keep_awake(lora_dev, false);
}

/* LoRa */

ZTEST(sx127x_lora, test_tx)
{
	struct lora_modem_config config = lora_config_default();
	struct sx127x_emul_lora_params expected = lora_params_of(&config);
	uint8_t payload[20];
	int64_t start;

	fill(payload, sizeof(payload), 0x10U);
	config.tx = true;
	zassert_ok(lora_config(lora_dev, &config));
	zassert_equal(sx127x_emul_get_mode(radio), expected_sleep_mode());
	zassert_true(sx127x_emul_is_lora(radio));

	start = k_uptime_get();
	zassert_ok(lora_send(lora_dev, payload, sizeof(payload)));
	zassert_true(k_uptime_get() - start >= lora_airtime(lora_dev, sizeof(payload)) - 1,
		     "TX done before the packet could be on air");
	zassert_ok(k_sem_take(&lora_sent, K_NO_WAIT));

	zassert_within(lora_freq_hz, FREQ_HZ, FREQ_STEP_HZ);
	zassert_equal(lora_packet_len, sizeof(payload));
	zassert_mem_equal(lora_packet, payload, sizeof(payload));
	check_lora_params(&lora_params, &expected);
	zassert_equal(sx127x_emul_get_mode(radio), expected_sleep_mode());
}

ZTEST(sx127x_lora, test_tx_options)
{
	struct lora_modem_config config = lora_config_default();
	struct sx127x_emul_lora_params expected;
	uint8_t payload[10];

	fill(payload, sizeof(payload), 0x20U);

	/* Long symbols turn the low data rate optimization on */
	config.datarate = SF_12;
	config.public_network = true;
	config.iq_inverted = true;
	config.packet_crc_disable = true;
	zassert_ok(lora_config(lora_dev, &config));
	zassert_ok(lora_send(lora_dev, payload, sizeof(payload)));
	expected = lora_params_of(&config);
	zassert_true(expected.low_data_rate_optimize);
	check_lora_params(&lora_params, &expected);

	/* Implicit header, the length is fixed */
	config = lora_config_default();
	config.sync_word = 0x56U;
	config.explicit_header_disable = true;
	config.implicit_packet_length = sizeof(payload);
	zassert_ok(lora_config(lora_dev, &config));
	zassert_equal(lora_send(lora_dev, payload, sizeof(payload) - 1U), -EINVAL);
	zassert_ok(lora_send(lora_dev, payload, sizeof(payload)));
	expected = lora_params_of(&config);
	check_lora_params(&lora_params, &expected);
	zassert_equal(lora_packet_len, sizeof(payload));

	/* SF6 needs the implicit header */
	config.datarate = SF_6;
	zassert_ok(lora_config(lora_dev, &config));
	zassert_ok(lora_send(lora_dev, payload, sizeof(payload)));
	zassert_equal(lora_params.spreading_factor, 6U);

	/* The longest packet */
	uint8_t big[255];

	fill(big, sizeof(big), 0x30U);
	config = lora_config_default();
	zassert_ok(lora_config(lora_dev, &config));
	zassert_ok(lora_send(lora_dev, big, sizeof(big)));
	zassert_equal(lora_packet_len, sizeof(big));
	zassert_mem_equal(lora_packet, big, sizeof(big));
}

ZTEST(sx127x_lora, test_rx)
{
	struct lora_modem_config config = lora_config_default();
	struct sx127x_emul_lora_params params = lora_params_of(&config);
	uint8_t payload[40];
	uint8_t buf[64];
	int16_t rssi;
	int8_t snr;
	int len;

	fill(payload, sizeof(payload), 0x40U);
	zassert_ok(lora_config(lora_dev, &config));

	air_lora_at(0, 5, SOURCE, &params, payload, sizeof(payload), RSSI_DBM);
	len = lora_recv(lora_dev, buf, sizeof(buf), K_MSEC(500), &rssi, &snr);
	zassert_equal(len, sizeof(payload));
	zassert_mem_equal(buf, payload, sizeof(payload));
	zassert_within(rssi, RSSI_DBM, 1);
	zassert_equal(snr, 10);
	zassert_equal(sx127x_emul_get_mode(radio), expected_sleep_mode());

	/* Below the noise floor */
	air_lora_at(0, 5, SOURCE, &params, payload, sizeof(payload), NOISE_DBM - 5);
	len = lora_recv(lora_dev, buf, sizeof(buf), K_MSEC(500), &rssi, &snr);
	zassert_equal(len, sizeof(payload));
	zassert_equal(snr, -5);
	zassert_within(rssi, NOISE_DBM - 5, 1);

	/* Inverted IQ is not received by a normal receiver */
	params.iq_inverted = true;
	air_lora_at(0, 5, SOURCE, &params, payload, sizeof(payload), RSSI_DBM);
	len = lora_recv(lora_dev, buf, sizeof(buf), K_MSEC(200), &rssi, &snr);
	zassert_equal(len, -EAGAIN);

	/* Nor another spreading factor */
	params = lora_params_of(&config);
	params.spreading_factor = 8U;
	air_lora_at(0, 5, SOURCE, &params, payload, sizeof(payload), RSSI_DBM);
	len = lora_recv(lora_dev, buf, sizeof(buf), K_MSEC(200), &rssi, &snr);
	zassert_equal(len, -EAGAIN);
}

/* SX1276 errata 2.1 and 2.3, as loramac-node applies them */
ZTEST(sx127x_lora, test_errata)
{
	static const struct {
		enum lora_signal_bandwidth bw;
		uint8_t if_freq_1;
	} cases[] = {
		{BW_7_KHZ, 0x48U},   {BW_41_KHZ, 0x44U},  {BW_62_KHZ, 0x40U},
		{BW_125_KHZ, 0x40U}, {BW_250_KHZ, 0x40U},
	};
	struct lora_modem_config config;
	struct sx127x_emul_lora_params params;
	uint8_t payload[8];
	uint8_t buf[16];
	int16_t rssi;
	int8_t snr;

	fill(payload, sizeof(payload), 0x70U);

	ARRAY_FOR_EACH(cases, i) {
		config = lora_config_default();
		config.bandwidth = cases[i].bw;
		zassert_ok(lora_config(lora_dev, &config));
		zassert_equal(sx127x_emul_reg_peek(radio, REG_LR_DETECT_OPT) & 0x80U, 0U);
		zassert_equal(sx127x_emul_reg_peek(radio, REG_LR_IF_FREQ_1), cases[i].if_freq_1);
		zassert_equal(sx127x_emul_reg_peek(radio, REG_LR_IF_FREQ_2), 0U);
		zassert_equal(sx127x_emul_reg_peek(radio, REG_LR_HIGH_BW_OPT_1), 0x03U);
	}

	config = lora_config_default();
	config.bandwidth = BW_500_KHZ;
	zassert_ok(lora_config(lora_dev, &config));
	zassert_equal(sx127x_emul_reg_peek(radio, REG_LR_DETECT_OPT) & 0x80U, 0x80U);
	zassert_equal(sx127x_emul_reg_peek(radio, REG_LR_HIGH_BW_OPT_1), 0x02U);
	zassert_equal(sx127x_emul_reg_peek(radio, REG_LR_HIGH_BW_OPT_2), 0x64U);

	/* Narrow: received on the channel with the receiver tuned above it, sent on it */
	config = lora_config_default();
	config.bandwidth = BW_41_KHZ;
	zassert_ok(lora_config(lora_dev, &config));
	params = lora_params_of(&config);
	air_lora_at(0, 5, SOURCE, &params, payload, sizeof(payload), RSSI_DBM);
	zassert_equal(lora_recv(lora_dev, buf, sizeof(buf), K_MSEC(1000), &rssi, &snr),
		      sizeof(payload));
	zassert_mem_equal(buf, payload, sizeof(payload));
	zassert_ok(lora_send(lora_dev, payload, sizeof(payload)));
	zassert_within(lora_freq_hz, FREQ_HZ, FREQ_STEP_HZ);
}

ZTEST(sx127x_lora, test_rx_crc_error)
{
	struct lora_modem_config config = lora_config_default();
	struct sx127x_emul_lora_params params = lora_params_of(&config);
	uint8_t payload[30];
	uint8_t buf[64];
	int16_t rssi;
	int8_t snr;

	fill(payload, sizeof(payload), 0x50U);
	zassert_ok(lora_config(lora_dev, &config));

	/* Two packets overlapping with the same spreading factor collide */
	air_lora_at(0, 5, SOURCE, &params, payload, sizeof(payload), RSSI_DBM);
	air_lora_at(1, 15, SOURCE_2, &params, payload, sizeof(payload), RSSI_DBM);
	zassert_equal(lora_recv(lora_dev, buf, sizeof(buf), K_MSEC(500), &rssi, &snr), -EIO);
}

ZTEST(sx127x_lora, test_rx_async)
{
	struct lora_modem_config config = lora_config_default();
	struct sx127x_emul_lora_params params = lora_params_of(&config);
	uint8_t payload[3][16];
	int16_t rssi;

	zassert_ok(lora_config(lora_dev, &config));
	sx127x_emul_set_noise_floor(radio, -100);

	for (size_t i = 0U; i < ARRAY_SIZE(payload); i++) {
		fill(payload[i], sizeof(payload[i]), (uint8_t)(0x60U + i));
		air_lora_at(i, 20U + 150U * i, SOURCE, &params, payload[i], sizeof(payload[i]),
			    RSSI_DBM - (int16_t)i);
	}

	zassert_ok(lora_recv_async(lora_dev, async_cb, NULL));
	zassert_equal(sx127x_emul_get_mode(radio), SX127X_EMUL_MODE_RX);

	/* Channel strength while nothing is on air */
	zassert_ok(lora_rssi(lora_dev, &rssi));
	zassert_within(rssi, -100, 1);

	for (size_t i = 0U; i < ARRAY_SIZE(payload); i++) {
		zassert_ok(k_sem_take(&async_sem, K_MSEC(500)));
		zassert_equal(async_len[i], sizeof(payload[i]));
		zassert_mem_equal(async_data[i], payload[i], sizeof(payload[i]));
		zassert_within(async_rssi[i], RSSI_DBM - (int)i, 1);
	}

	zassert_ok(lora_recv_async(lora_dev, NULL, NULL));
	zassert_equal(sx127x_emul_get_mode(radio), expected_sleep_mode());
}

/* A reception goes on until it is stopped, also after the other modem and after sleep */
ZTEST(sx127x_lora, test_rx_after_switch)
{
	struct lora_modem_config config = lora_config_default();
	struct sx127x_emul_lora_params params = lora_params_of(&config);
	struct lora_modem_config_gfsk gfsk = gfsk_config();
	uint8_t frame[STREAM_MAX];
	uint8_t payload[60];
	size_t frame_len;

	fill(payload, sizeof(payload), 0x70U);
	frame_len = gfsk_frame(&gfsk, payload, sizeof(payload), true, frame);
	for (unsigned int i = 0U; i < 4U; i++) {
		zassert_ok(lora_keep_awake(lora_dev, (i % 2U) != 0U));

		zassert_ok(lora_config_gfsk(lora_dev, &gfsk));
		atomic_set(&async_count, 0);
		zassert_ok(lora_recv_async(lora_dev, async_cb, NULL));
		air_fsk_at(0, 20U, frame, frame_len);
		zassert_ok(k_sem_take(&async_sem, K_MSEC(500)));
		zassert_equal(async_len[0], sizeof(payload));
		zassert_mem_equal(async_data[0], payload, sizeof(payload));
		zassert_ok(lora_recv_async(lora_dev, NULL, NULL));

		zassert_ok(lora_config(lora_dev, &config));
		for (unsigned int j = 0U; j < 2U; j++) {
			atomic_set(&async_count, 0);
			zassert_ok(lora_recv_async(lora_dev, async_cb, NULL));
			k_sleep(K_SECONDS(30));
			zassert_equal(sx127x_emul_get_mode(radio), SX127X_EMUL_MODE_RX);
			air_lora_at(0, 1U, SOURCE, &params, payload, sizeof(payload), RSSI_DBM);
			zassert_ok(k_sem_take(&async_sem, K_MSEC(500)));
			zassert_equal(async_len[0], sizeof(payload));
			zassert_mem_equal(async_data[0], payload, sizeof(payload));
			zassert_ok(lora_recv_async(lora_dev, NULL, NULL));
		}
	}

	zassert_ok(lora_keep_awake(lora_dev, false));
}

/* Registers written since the counts were last cleared, apart from the mode and the length */
static unsigned int count_config_writes(void)
{
	unsigned int count = 0U;

	for (uint8_t addr = REG_OPMODE + 1U; addr <= REG_PA_DAC; addr++) {
		if (addr != REG_LR_PAYLOAD_LENGTH) {
			count += sx127x_emul_get_write_count(radio, addr);
		}
	}

	return count;
}

/* A configuration that only changes the direction or the power does not write the rest again */
ZTEST(sx127x_lora, test_config_changes_only)
{
	struct lora_modem_config config = lora_config_default();
	struct lora_modem_config_gfsk gfsk = gfsk_config();
	struct sx127x_emul_lora_params expected;
	uint8_t payload[20];

	fill(payload, sizeof(payload), 0x80U);
	for (unsigned int i = 0U; i < 2U; i++) {
		config = lora_config_default();
		zassert_ok(lora_keep_awake(lora_dev, i != 0U));
		zassert_ok(lora_config_gfsk(lora_dev, &gfsk));
		sx127x_emul_clear_write_counts(radio);
		zassert_ok(lora_config(lora_dev, &config));
		zassert_true(sx127x_emul_get_write_count(radio, REG_LR_MODEM_CONFIG_2) > 0U,
			     "not written after the other modem");

		/* A transmission leaves its length, which a reception needs to be the longest */
		config.tx = true;
		zassert_ok(lora_config(lora_dev, &config));
		zassert_ok(lora_send(lora_dev, payload, sizeof(payload)));
		config.tx = false;
		sx127x_emul_clear_write_counts(radio);
		zassert_ok(lora_config(lora_dev, &config));
		zassert_equal(count_config_writes(), 0U, "%u registers written",
			      count_config_writes());
		zassert_equal(sx127x_emul_reg_peek(radio, REG_LR_PAYLOAD_LENGTH), UINT8_MAX);

		/* Another power */
		config.tx_power = 5;
		sx127x_emul_clear_write_counts(radio);
		zassert_ok(lora_config(lora_dev, &config));
		zassert_true(sx127x_emul_get_write_count(radio, REG_PA_CONFIG) > 0U);
		zassert_equal(sx127x_emul_get_write_count(radio, REG_LR_MODEM_CONFIG_2), 0U);

		/* Another frequency or modulation, then as it was: everything */
		for (unsigned int j = 0U; j < 4U; j++) {
			if (j < 2U) {
				config.frequency = (j == 0U) ? FREQ_HZ + 200000U : FREQ_HZ;
			} else {
				config.datarate = (j == 2U) ? SF_9 : SF_7;
			}
			sx127x_emul_clear_write_counts(radio);
			zassert_ok(lora_config(lora_dev, &config));
			zassert_true(sx127x_emul_get_write_count(radio, REG_LR_MODEM_CONFIG_2) > 0U,
				     "change %u not written", j);
			zassert_ok(lora_send(lora_dev, payload, sizeof(payload)));
			expected = lora_params_of(&config);
			check_lora_params(&lora_params, &expected);
			zassert_within(lora_freq_hz, config.frequency, FREQ_STEP_HZ);
		}

		/* A continuous wave uses the other modem */
		sx127x_emul_clear_write_counts(radio);
		zassert_ok(lora_test_cw(lora_dev, FREQ_HZ + 1000000U, 0, 1));
		zassert_ok(lora_config(lora_dev, &config));
		zassert_true(sx127x_emul_get_write_count(radio, REG_LR_MODEM_CONFIG_2) > 0U);
		zassert_ok(lora_send(lora_dev, payload, sizeof(payload)));
		check_lora_params(&lora_params, &expected);
		zassert_within(lora_freq_hz, FREQ_HZ, FREQ_STEP_HZ);
	}

	zassert_ok(lora_keep_awake(lora_dev, false));
}

/*
 * The level read right after the start of a reception is the one on the channel. The time that
 * takes depends on the bandwidth, and only the first read waits for it.
 */
ZTEST(sx127x_lora, test_rssi_start)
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
	uint32_t osc_us;
	int16_t rssi;
	uint32_t us;

	sx127x_emul_set_noise_floor(radio, -95);
	/* A change of modem starts the oscillator again: not in what follows */
	zassert_ok(lora_config(lora_dev, &config));
	k_busy_wait(OSC_STARTUP_US + 1U);
	for (unsigned int i = 0U; i < 2U * ARRAY_SIZE(datarates); i++) {
		zassert_ok(lora_keep_awake(lora_dev, (i % 2U) != 0U));
		config.datarate = datarates[i / 2U];
		ARRAY_FOR_EACH_PTR(cases, c) {
			uint32_t settling_us = 60U + DIV_ROUND_UP(25U * USEC_PER_SEC, c->hz);

			config.bandwidth = c->bandwidth;
			zassert_ok(lora_config(lora_dev, &config));
			for (unsigned int k = 0U; k < 2U; k++) {
				osc_us = osc_wait_us();
				zassert_ok(lora_recv_async(lora_dev, async_cb, NULL));
				us = rssi_read_us(&rssi);
				zassert_equal(rssi, -95, "%d dBm at %u Hz", rssi, c->hz);
				zassert_true(us <= osc_us + settling_us + 10U, "%u us at %u Hz", us,
					     c->hz);
				us = rssi_read_us(&rssi);
				zassert_equal(rssi, -95);
				zassert_true(us < 10U, "Waited %u us again", us);
				zassert_ok(lora_recv_async(lora_dev, NULL, NULL));
			}
		}
	}

	zassert_ok(lora_keep_awake(lora_dev, false));
}

ZTEST(sx127x_lora, test_airtime)
{
	static const struct {
		enum lora_datarate sf;
		enum lora_signal_bandwidth bw;
		bool implicit;
		uint8_t len;
	} cases[] = {
		{SF_7, BW_125_KHZ, false, 20},  {SF_9, BW_250_KHZ, false, 51},
		{SF_12, BW_125_KHZ, false, 51}, {SF_10, BW_500_KHZ, false, 1},
		{SF_6, BW_125_KHZ, true, 30},   {SF_6, BW_500_KHZ, true, 255},
		{SF_8, BW_125_KHZ, true, 12},
	};
	struct lora_modem_config config;
	struct sx127x_emul_lora_params params;
	int64_t emul_ns;

	ARRAY_FOR_EACH(cases, i) {
		config = lora_config_default();
		config.datarate = cases[i].sf;
		config.bandwidth = cases[i].bw;
		config.explicit_header_disable = cases[i].implicit;
		config.implicit_packet_length = cases[i].len;
		zassert_ok(lora_config(lora_dev, &config));

		params = lora_params_of(&config);
		emul_ns = sx127x_emul_lora_airtime_ns(&params, cases[i].len);
		zassert_within((int64_t)lora_airtime(lora_dev, cases[i].len) * NSEC_PER_MSEC,
			       emul_ns, NSEC_PER_MSEC / 2 + 1, "case %zu: %u ms vs %lld ns", i,
			       lora_airtime(lora_dev, cases[i].len), emul_ns);
	}

	/* A LoRaWAN frame of 64 bytes at SF12/125 kHz: 2793 ms in the LoRa calculators */
	config = lora_config_default();
	config.datarate = SF_12;
	zassert_ok(lora_config(lora_dev, &config));
	zassert_equal(lora_airtime(lora_dev, 64), 2793);
}

ZTEST(sx127x_lora, test_config_errors)
{
	struct lora_modem_config config;

	config = lora_config_default();
	config.datarate = SF_5;
	zassert_equal(lora_config(lora_dev, &config), -EINVAL);

	config = lora_config_default();
	config.datarate = SF_6;
	zassert_equal(lora_config(lora_dev, &config), -EINVAL, "SF6 needs the implicit header");

	config = lora_config_default();
	config.bandwidth = BW_200_KHZ;
	zassert_equal(lora_config(lora_dev, &config), -EINVAL);

	config = lora_config_default();
	config.frequency = 169400000U;
	config.bandwidth = BW_250_KHZ;
	zassert_equal(lora_config(lora_dev, &config), -EINVAL);
	config.bandwidth = BW_125_KHZ;
	zassert_ok(lora_config(lora_dev, &config));

	config = lora_config_default();
	config.frequency = 1100000000U;
	zassert_equal(lora_config(lora_dev, &config), -EINVAL);

	config = lora_config_default();
	config.coding_rate = 0;
	zassert_equal(lora_config(lora_dev, &config), -EINVAL);

	config = lora_config_default();
	config.cad.mode = LORA_CAD_MODE_LBT;
	zassert_equal(lora_config(lora_dev, &config), -ENOTSUP);

	/* No duty-cycled reception */
	config = lora_config_default();
	zassert_ok(lora_config(lora_dev, &config));
	zassert_equal(lora_recv_duty_cycle(lora_dev, K_MSEC(10), K_MSEC(10), NULL, 0, K_MSEC(10),
					   NULL, NULL),
		      -ENOSYS);
}

/* GFSK */

/*
 * A configuration only writes the registers it changes: a value the test puts in a register
 * the configuration leaves alone stays, while the one it changes is written. A LoRa
 * configuration in between, which has other registers at the same addresses, has everything
 * written again.
 */
ZTEST(sx127x_gfsk, test_config_changes_only)
{
	struct lora_modem_config_gfsk config = gfsk_config();
	struct lora_modem_config lora = lora_config_default();
	uint8_t pa_config;
	uint8_t fdev;

	zassert_ok(lora_config_gfsk(lora_dev, &config));
	fdev = sx127x_emul_reg_peek(radio, REG_FDEV_LSB);
	pa_config = sx127x_emul_reg_peek(radio, REG_PA_CONFIG);

	sx127x_emul_reg_poke(radio, REG_FDEV_LSB, fdev ^ 0xFFU);
	config.tx_power = 2;
	zassert_ok(lora_config_gfsk(lora_dev, &config));
	zassert_equal(sx127x_emul_reg_peek(radio, REG_FDEV_LSB), fdev ^ 0xFFU,
		      "an unchanged register was written");
	zassert_not_equal(sx127x_emul_reg_peek(radio, REG_PA_CONFIG), pa_config,
			  "the new power was not written");

	/* Nothing changes at all: not even the mode */
	zassert_ok(lora_config_gfsk(lora_dev, &config));
	zassert_equal(sx127x_emul_reg_peek(radio, REG_FDEV_LSB), fdev ^ 0xFFU);

	zassert_ok(lora_config(lora_dev, &lora));
	zassert_ok(lora_config_gfsk(lora_dev, &config));
	zassert_equal(sx127x_emul_reg_peek(radio, REG_FDEV_LSB), fdev,
		      "the GFSK registers were not written again after a LoRa configuration");
}

/* The registers are rounded down, so that they match the Sub-IoT SX127x driver */
ZTEST(sx127x_gfsk, test_config_rounded_down)
{
	struct lora_modem_config_gfsk config = gfsk_config();

	/* 14139801.6 synthesizer steps, 191.9996 crystal periods a bit, 682.7 steps */
	config.frequency = 863025000U;
	config.bitrate = 166667U;
	config.freq_deviation = 41667U;
	config.bandwidth = 250000U;
	zassert_ok(lora_config_gfsk(lora_dev, &config));

	zassert_equal(sx127x_emul_reg_peek(radio, REG_FRF_MSB), 0xD7U);
	zassert_equal(sx127x_emul_reg_peek(radio, REG_FRF_MSB + 1U), 0xC1U);
	zassert_equal(sx127x_emul_reg_peek(radio, REG_FRF_MSB + 2U), 0x99U);
	zassert_equal(sx127x_emul_reg_peek(radio, REG_BITRATE_MSB), 0x00U);
	zassert_equal(sx127x_emul_reg_peek(radio, REG_BITRATE_MSB + 1U), 0xBFU);
	zassert_equal(sx127x_emul_reg_peek(radio, REG_FDEV_MSB), 0x02U);
	zassert_equal(sx127x_emul_reg_peek(radio, REG_FDEV_MSB + 1U), 0xAAU);
}

ZTEST(sx127x_gfsk, test_preamble_detector)
{
	struct lora_modem_config_gfsk config = gfsk_config();

	/* Left to the driver: 2 bytes, 10 chip errors */
	zassert_ok(lora_config_gfsk(lora_dev, &config));
	zassert_equal(sx127x_emul_reg_peek(radio, REG_PREAMBLE_DETECT), 0xAAU);

	config.preamble_detect_len = 3U;
	config.preamble_detect_tol = 15U;
	zassert_ok(lora_config_gfsk(lora_dev, &config));
	zassert_equal(sx127x_emul_reg_peek(radio, REG_PREAMBLE_DETECT), 0xCFU);

	/* The longest detector of the radio is 3 bytes, and no errors is a tolerance */
	config.preamble_detect_len = 5U;
	config.preamble_detect_tol = 0U;
	zassert_ok(lora_config_gfsk(lora_dev, &config));
	zassert_equal(sx127x_emul_reg_peek(radio, REG_PREAMBLE_DETECT), 0xC0U);

	/* And it is no longer than the preamble */
	config.preamble_len = 1U;
	config.preamble_detect_tol = 10U;
	zassert_ok(lora_config_gfsk(lora_dev, &config));
	zassert_equal(sx127x_emul_reg_peek(radio, REG_PREAMBLE_DETECT), 0x8AU);

	/* A tolerance without a length is left to the driver, as the length */
	config.preamble_len = 5U;
	config.preamble_detect_len = 0U;
	config.preamble_detect_tol = 3U;
	zassert_ok(lora_config_gfsk(lora_dev, &config));
	zassert_equal(sx127x_emul_reg_peek(radio, REG_PREAMBLE_DETECT), 0xAAU);

	/* Out of range only for a detector the caller sets */
	config.preamble_detect_tol = 32U;
	zassert_ok(lora_config_gfsk(lora_dev, &config));
	zassert_equal(sx127x_emul_reg_peek(radio, REG_PREAMBLE_DETECT), 0xAAU);
	config.preamble_detect_len = 2U;
	zassert_equal(lora_config_gfsk(lora_dev, &config), -EINVAL);
}

ZTEST(sx127x_gfsk, test_tx_variable)
{
	struct lora_modem_config_gfsk config = gfsk_config();
	uint8_t payload[20];
	uint8_t frame[64];
	size_t len;

	fill(payload, sizeof(payload), 0x01U);
	zassert_ok(lora_config_gfsk(lora_dev, &config));
	zassert_false(sx127x_emul_is_lora(radio));
	zassert_ok(lora_send(lora_dev, payload, sizeof(payload)));
	zassert_ok(k_sem_take(&fsk_end, K_MSEC(100)));

	len = gfsk_frame(&config, payload, sizeof(payload), true, frame);
	zassert_equal(fsk_stream_len, len);
	zassert_mem_equal(fsk_stream, frame, len);
	zassert_within(fsk_freq_hz, FREQ_HZ, FREQ_STEP_HZ);
	zassert_equal(fsk_bitrate, GFSK_BITRATE);
	zassert_equal(sx127x_emul_get_mode(radio), expected_sleep_mode());
}

/* Longer than the FIFO, whitened: the FIFO is refilled while the packet goes out */
ZTEST(sx127x_gfsk, test_tx_long)
{
	struct lora_modem_config_gfsk config = gfsk_config();
	static uint8_t payload[255];
	static uint8_t frame[STREAM_MAX];
	size_t len;

	config.whitening = true;
	fill(payload, sizeof(payload), 0x02U);
	zassert_ok(lora_config_gfsk(lora_dev, &config));
	zassert_ok(lora_send(lora_dev, payload, sizeof(payload)));
	zassert_ok(k_sem_take(&fsk_end, K_MSEC(100)));

	len = gfsk_frame(&config, payload, sizeof(payload), true, frame);
	zassert_equal(fsk_stream_len, len);
	zassert_mem_equal(fsk_stream, frame, len);

	/* Fixed length, no CRC */
	fsk_stream_len = 0U;
	config.whitening = false;
	config.packet_crc_disable = true;
	config.fixed_len = true;
	config.payload_len = 100U;
	zassert_ok(lora_config_gfsk(lora_dev, &config));
	zassert_equal(lora_send(lora_dev, payload, 99U), -EINVAL);
	zassert_ok(lora_send(lora_dev, payload, 100U));
	zassert_ok(k_sem_take(&fsk_end, K_MSEC(100)));
	len = gfsk_frame(&config, payload, 100U, false, frame);
	zassert_equal(fsk_stream_len, len);
	zassert_mem_equal(fsk_stream, frame, len);
}

ZTEST(sx127x_gfsk, test_rx_variable)
{
	struct lora_modem_config_gfsk config = gfsk_config();
	uint8_t payload[30];
	uint8_t frame[64];
	uint8_t buf[64];
	int16_t rssi;
	int8_t snr;
	size_t len;

	fill(payload, sizeof(payload), 0x03U);
	zassert_ok(lora_config_gfsk(lora_dev, &config));

	len = gfsk_frame(&config, payload, sizeof(payload), true, frame);
	air_fsk_at(0, 5, frame, len);
	zassert_equal(lora_recv(lora_dev, buf, sizeof(buf), K_MSEC(500), &rssi, &snr),
		      sizeof(payload));
	zassert_mem_equal(buf, payload, sizeof(payload));
	zassert_within(rssi, RSSI_DBM, 1);
	zassert_equal(sx127x_emul_get_mode(radio), expected_sleep_mode());

	/* An empty packet */
	len = gfsk_frame(&config, payload, 0U, true, frame);
	air_fsk_at(0, 5, frame, len);
	zassert_equal(lora_recv(lora_dev, buf, sizeof(buf), K_MSEC(500), &rssi, &snr), 0);
}

/* Longer than the FIFO: it is drained while the packet comes in */
ZTEST(sx127x_gfsk, test_rx_long)
{
	struct lora_modem_config_gfsk config = gfsk_config();
	static uint8_t payload[255];
	static uint8_t frame[STREAM_MAX];
	static uint8_t buf[255];
	int16_t rssi;
	int8_t snr;
	size_t len;

	fill(payload, sizeof(payload), 0x04U);

	/* Variable length, whitened */
	config.whitening = true;
	zassert_ok(lora_config_gfsk(lora_dev, &config));
	len = gfsk_frame(&config, payload, sizeof(payload), true, frame);
	air_fsk_at(0, 5, frame, len);
	zassert_equal(lora_recv(lora_dev, buf, sizeof(buf), K_MSEC(500), &rssi, &snr),
		      sizeof(payload));
	zassert_mem_equal(buf, payload, sizeof(payload));

	/* Fixed length */
	config.whitening = false;
	config.fixed_len = true;
	config.payload_len = 200U;
	zassert_ok(lora_config_gfsk(lora_dev, &config));
	len = gfsk_frame(&config, payload, 200U, false, frame);
	air_fsk_at(0, 5, frame, len);
	zassert_equal(lora_recv(lora_dev, buf, sizeof(buf), K_MSEC(500), &rssi, &snr), 200);
	zassert_mem_equal(buf, payload, 200U);

	/* The driver's own transmission, fed back */
	fsk_stream_len = 0U;
	config.fixed_len = false;
	config.whitening = true;
	zassert_ok(lora_config_gfsk(lora_dev, &config));
	zassert_ok(lora_send(lora_dev, payload, 180U));
	zassert_ok(k_sem_take(&fsk_end, K_MSEC(100)));
	memcpy(frame, fsk_stream, fsk_stream_len);
	air_fsk_at(0, 5, frame, fsk_stream_len);
	zassert_equal(lora_recv(lora_dev, buf, sizeof(buf), K_MSEC(500), &rssi, &snr), 180);
	zassert_mem_equal(buf, payload, 180U);
}

ZTEST(sx127x_gfsk, test_rx_crc)
{
	struct lora_modem_config_gfsk config = gfsk_config();
	uint8_t payload[100];
	uint8_t frame[128];
	uint8_t buf[128];
	int16_t rssi;
	int8_t snr;
	size_t len;

	fill(payload, sizeof(payload), 0x05U);
	config.whitening = true;
	zassert_ok(lora_config_gfsk(lora_dev, &config));

	/* A corrupted byte fails the CRC */
	len = gfsk_frame(&config, payload, sizeof(payload), true, frame);
	frame[len - 10U] ^= 0x10U;
	air_fsk_at(0, 5, frame, len);
	zassert_equal(lora_recv(lora_dev, buf, sizeof(buf), K_MSEC(500), &rssi, &snr), -EIO);

	/* Asynchronously, it is dropped and the next one comes through */
	zassert_ok(lora_recv_async(lora_dev, async_cb, NULL));
	air_fsk_at(0, 5, frame, len);
	len = gfsk_frame(&config, payload, sizeof(payload), true, frame);
	air_fsk_at(1, 100, frame, len);
	zassert_ok(k_sem_take(&async_sem, K_MSEC(500)));
	zassert_equal(atomic_get(&async_count), 1);
	zassert_equal(async_len[0], sizeof(payload));
	zassert_mem_equal(async_data[0], payload, sizeof(payload));
	zassert_ok(lora_recv_async(lora_dev, NULL, NULL));

	/* Without CRC, it is not checked */
	config.packet_crc_disable = true;
	zassert_ok(lora_config_gfsk(lora_dev, &config));
	len = gfsk_frame(&config, payload, sizeof(payload), true, frame);
	frame[len - 10U] ^= 0x10U;
	air_fsk_at(0, 5, frame, len);
	zassert_equal(lora_recv(lora_dev, buf, sizeof(buf), K_MSEC(500), &rssi, &snr),
		      sizeof(payload));
	zassert_mem_equal(buf, payload, sizeof(payload) - 10U);
	zassert_true(memcmp(buf, payload, sizeof(payload)) != 0);
}

/* The length is in the first two bytes, in a way the radio does not know */
static int packet_len(const struct device *dev, const uint8_t *hdr, size_t hdr_len, void *user_data)
{
	zassert_equal_ptr(dev, lora_dev);
	atomic_inc((atomic_t *)user_data);

	if (hdr_len != 2U || hdr[0] != 0x5AU) {
		return -EINVAL;
	}

	return hdr[1] ^ 0xFF;
}

ZTEST(sx127x_gfsk, test_packet_len_cb)
{
	struct lora_modem_config_gfsk config = gfsk_config();
	static uint8_t payload[255];
	static uint8_t frame[STREAM_MAX];
	static uint8_t buf[255];
	int16_t rssi;
	int8_t snr;
	size_t len;

	fill(payload, sizeof(payload), 0x06U);
	payload[0] = 0x5AU;
	config.whitening = true;
	config.packet_crc_disable = true;
	config.packet_len_cb = packet_len;
	config.packet_len_user_data = &len_cb_calls;
	config.packet_len_hdr = 2U;
	zassert_ok(lora_config_gfsk(lora_dev, &config));

	/* Sent as given, without a length byte */
	payload[1] = (uint8_t)(150U ^ 0xFFU);
	zassert_ok(lora_send(lora_dev, payload, 150U));
	zassert_ok(k_sem_take(&fsk_end, K_MSEC(100)));
	len = gfsk_frame(&config, payload, 150U, false, frame);
	zassert_equal(fsk_stream_len, len);
	zassert_mem_equal(fsk_stream, frame, len);

	/* Received up to the length the callback tells */
	air_fsk_at(0, 5, frame, len);
	zassert_equal(lora_recv(lora_dev, buf, sizeof(buf), K_MSEC(500), &rssi, &snr), 150);
	zassert_mem_equal(buf, payload, 150U);
	zassert_equal(atomic_get(&len_cb_calls), 1);
	zassert_within(rssi, RSSI_DBM, 1);

	/* Short and long ones */
	payload[1] = (uint8_t)(2U ^ 0xFFU);
	len = gfsk_frame(&config, payload, 2U, false, frame);
	air_fsk_at(0, 5, frame, len);
	zassert_equal(lora_recv(lora_dev, buf, sizeof(buf), K_MSEC(500), &rssi, &snr), 2);
	zassert_mem_equal(buf, payload, 2U);

	payload[1] = (uint8_t)(255U ^ 0xFFU);
	len = gfsk_frame(&config, payload, 255U, false, frame);
	air_fsk_at(0, 5, frame, len);
	zassert_equal(lora_recv(lora_dev, buf, sizeof(buf), K_MSEC(500), &rssi, &snr), 255);
	zassert_mem_equal(buf, payload, 255U);

	/* A header the callback refuses drops the packet, and the next one is received */
	atomic_set(&len_cb_calls, 0);
	payload[0] = 0x00U;
	payload[1] = (uint8_t)(40U ^ 0xFFU);
	len = gfsk_frame(&config, payload, 40U, false, frame);
	air_fsk_at(0, 5, frame, len);
	payload[0] = 0x5AU;
	/* Shorter than its header: dropped too */
	payload[1] = (uint8_t)(1U ^ 0xFFU);
	len = gfsk_frame(&config, payload, 40U, false, frame);
	air_fsk_at(1, 50, frame, len);
	payload[1] = (uint8_t)(60U ^ 0xFFU);
	len = gfsk_frame(&config, payload, 60U, false, frame);
	air_fsk_at(2, 100, frame, len);
	zassert_equal(lora_recv(lora_dev, buf, sizeof(buf), K_MSEC(500), &rssi, &snr), 60);
	zassert_mem_equal(buf, payload, 60U);
	zassert_equal(atomic_get(&len_cb_calls), 3);

	/* Back to back: the receiver is restarted at the end of the first one */
	payload[1] = (uint8_t)(30U ^ 0xFFU);
	len = gfsk_frame(&config, payload, 30U, false, frame);
	air_fsk_at(0, 5, frame, len);
	air_fsk_at(1, 5 + DIV_ROUND_UP(len * 8U * MSEC_PER_SEC, GFSK_BITRATE), frame, len);
	zassert_ok(lora_recv_async(lora_dev, async_cb, NULL));
	zassert_ok(k_sem_take(&async_sem, K_MSEC(500)));
	zassert_ok(k_sem_take(&async_sem, K_MSEC(500)));
	zassert_ok(lora_recv_async(lora_dev, NULL, NULL));
	zassert_equal(async_len[0], 30);
	zassert_equal(async_len[1], 30);
	zassert_mem_equal(async_data[1], payload, 30U);

	/* Without whitening, the frame is the payload */
	config.whitening = false;
	zassert_ok(lora_config_gfsk(lora_dev, &config));
	payload[1] = (uint8_t)(60U ^ 0xFFU);
	len = gfsk_frame(&config, payload, 60U, false, frame);
	air_fsk_at(0, 5, frame, len);
	zassert_equal(lora_recv(lora_dev, buf, sizeof(buf), K_MSEC(500), &rssi, &snr), 60);
	zassert_mem_equal(buf, payload, 60U);
}

/* Packets streamed through the TX fill and RX drain callbacks */
#define REG_PAYLOAD_LENGTH 0x32U

static struct {
	uint8_t src[STREAM_MAX];
	size_t src_len;
	size_t src_pos;
	/* Fill calls, and the one that fails, 0 for none */
	unsigned int fills;
	unsigned int fail_at;
	uint8_t drained[STREAM_MAX];
	size_t drained_len;
} stream;

/* The length of a streamed packet is in its first 2 bytes, big endian */
static int stream_len(const struct device *dev, const uint8_t *hdr, size_t hdr_len, void *user_data)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(user_data);

	stream.drained_len = 0U;

	return (hdr_len == 2U) ? sys_get_be16(hdr) : -EINVAL;
}

static int stream_fill(const struct device *dev, uint8_t *buf, size_t size, void *user_data)
{
	size_t len = MIN(size, stream.src_len - stream.src_pos);

	zassert_equal_ptr(dev, lora_dev);
	zassert_equal_ptr(user_data, &stream);
	zassert_true(size > 0U);

	stream.fills++;
	if (stream.fills == stream.fail_at) {
		return -EIO;
	}

	memcpy(buf, &stream.src[stream.src_pos], len);
	stream.src_pos += len;

	return (int)len;
}

static void stream_drain(const struct device *dev, const uint8_t *data, size_t len, void *user_data)
{
	zassert_equal_ptr(dev, lora_dev);
	zassert_equal_ptr(user_data, &stream);

	len = MIN(len, sizeof(stream.drained) - stream.drained_len);
	memcpy(&stream.drained[stream.drained_len], data, len);
	stream.drained_len += len;
}

/* Send a packet of len bytes, of which the first start go to lora_send() */
static int stream_send(size_t start, size_t len)
{
	sys_put_be16(len, stream.src);
	stream.src_len = len;
	stream.src_pos = start;
	stream.fills = 0U;
	fsk_stream_len = 0U;

	return lora_send(lora_dev, stream.src, start);
}

/* Packets longer than the driver holds, streamed both ways */
ZTEST(sx127x_gfsk, test_stream)
{
	struct lora_modem_config_gfsk config = gfsk_config();
	static uint8_t frame[STREAM_MAX + 16U];
	size_t len;

	fill(stream.src, sizeof(stream.src), 0x0BU);
	config.whitening = true;
	config.packet_crc_disable = true;
	config.packet_len_hdr = 2U;
	config.tx_fill_cb = stream_fill;
	config.tx_fill_user_data = &stream;
	config.rx_drain_cb = stream_drain;
	config.rx_drain_user_data = &stream;

	/* Both need the packet length callback */
	zassert_equal(lora_config_gfsk(lora_dev, &config), -EINVAL);
	config.packet_len_cb = stream_len;
	zassert_ok(lora_config_gfsk(lora_dev, &config));

	/* Continued from the callback, past the buffer of the driver */
	zassert_ok(stream_send(100U, 500U));
	zassert_ok(k_sem_take(&fsk_end, K_MSEC(200)));
	len = gfsk_frame(&config, stream.src, 500U, false, frame);
	zassert_equal(fsk_stream_len, len);
	zassert_mem_equal(fsk_stream, frame, len);
	zassert_equal(stream.src_pos, 500U);
	zassert_equal(sx127x_emul_get_mode(radio), expected_sleep_mode());

	/* Ending within the buffer of the driver: sent with its length set */
	zassert_ok(stream_send(20U, 50U));
	zassert_ok(k_sem_take(&fsk_end, K_MSEC(100)));
	len = gfsk_frame(&config, stream.src, 50U, false, frame);
	zassert_equal(fsk_stream_len, len);
	zassert_mem_equal(fsk_stream, frame, len);
	zassert_equal(sx127x_emul_reg_peek(radio, REG_PAYLOAD_LENGTH), 50U);
	zassert_equal(stream.fills, 2U);

	/* All of it given to lora_send() */
	zassert_ok(stream_send(30U, 30U));
	zassert_ok(k_sem_take(&fsk_end, K_MSEC(100)));
	zassert_equal(fsk_stream_len, gfsk_frame(&config, stream.src, 30U, false, frame));
	zassert_equal(stream.fills, 1U);

	/* A callback that fails aborts the transmission */
	stream.fail_at = 3U;
	zassert_true(stream_send(10U, 500U) < 0);
	stream.fail_at = 0U;
	zassert_equal(sx127x_emul_get_mode(radio), expected_sleep_mode());

	/* Received through the drain callback, the receive callback gets the first bytes */
	sys_put_be16(500U, stream.src);
	len = gfsk_frame(&config, stream.src, 500U, false, frame);
	air_fsk_at(0, 5, frame, len);
	atomic_set(&async_count, 0);
	zassert_ok(lora_recv_async(lora_dev, async_cb, NULL));
	zassert_ok(k_sem_take(&async_sem, K_MSEC(500)));
	zassert_equal(stream.drained_len, 500U);
	zassert_mem_equal(stream.drained, stream.src, 500U);
	zassert_equal(async_len[0], 255);
	zassert_mem_equal(async_data[0], stream.src, 255U);

	/* A short one, as without the callback */
	sys_put_be16(60U, stream.src);
	len = gfsk_frame(&config, stream.src, 60U, false, frame);
	air_fsk_at(0, 5, frame, len);
	zassert_ok(k_sem_take(&async_sem, K_MSEC(500)));
	zassert_ok(lora_recv_async(lora_dev, NULL, NULL));
	zassert_equal(stream.drained_len, 60U);
	zassert_mem_equal(stream.drained, stream.src, 60U);
	zassert_equal(async_len[1], 60);
	zassert_mem_equal(async_data[1], stream.src, 60U);
}

/* Time the system work queue, which runs the interrupt handling of the driver, is kept busy */
static uint32_t stall_us;

static void stall_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	/* Sleeping holds the work queue up while the radio goes on, unlike a busy wait */
	k_usleep(stall_us);
}

static K_WORK_DELAYABLE_DEFINE(stall_work, stall_handler);

/* Delay the interrupt handling of the driver: from delay_ms on, for us */
static void stall_irq_at(uint32_t delay_ms, uint32_t us)
{
	stall_us = us;
	(void)k_work_schedule(&stall_work, K_MSEC(delay_ms));
}

/* An empty variable-length packet does not leave the receiver deaf */
ZTEST(sx127x_gfsk, test_empty_packet)
{
	struct lora_modem_config_gfsk config = gfsk_config();
	static uint8_t payload[20];
	static uint8_t frame[STREAM_MAX];
	size_t len;

	fill(payload, sizeof(payload), 0x44U);
	zassert_ok(lora_config_gfsk(lora_dev, &config));

	len = gfsk_frame(&config, payload, 0U, true, frame);
	air_fsk_at(0, 5, frame, len);
	len = gfsk_frame(&config, payload, sizeof(payload), true, frame);
	air_fsk_at(1, 20, frame, len);

	zassert_ok(lora_recv_async(lora_dev, async_cb, NULL));
	zassert_ok(k_sem_take(&async_sem, K_MSEC(500)));
	zassert_ok(lora_recv_async(lora_dev, NULL, NULL));
	zassert_equal(atomic_get(&async_count), 1);
	zassert_equal(async_len[0], sizeof(payload));
	zassert_mem_equal(async_data[0], payload, sizeof(payload));
}

ZTEST(sx127x_gfsk, test_late_interrupts)
{
	struct lora_modem_config_gfsk config = gfsk_config();
	static uint8_t payload[255];
	static uint8_t frame[STREAM_MAX];
	static uint8_t buf[255];
	/* Time on air of a full FIFO */
	uint32_t fifo_us = 64U * 8U * USEC_PER_SEC / GFSK_BITRATE;
	int16_t rssi;
	int ret;
	int8_t snr;
	size_t len;

	fill(payload, sizeof(payload), 0x31U);
	payload[0] = 0x5AU;
	config.whitening = true;
	config.packet_crc_disable = true;
	config.packet_len_cb = packet_len;
	config.packet_len_user_data = &len_cb_calls;
	config.packet_len_hdr = 2U;
	zassert_ok(lora_config_gfsk(lora_dev, &config));

	/* The header is read when much more than it is in: the packet still ends where it should */
	payload[1] = (uint8_t)(200U ^ 0xFFU);
	len = gfsk_frame(&config, payload, 200U, false, frame);
	stall_irq_at(5, fifo_us / 2U);
	air_fsk_at(0, 5, frame, len);
	ret = lora_recv(lora_dev, buf, sizeof(buf), K_MSEC(500), &rssi, &snr);
	zassert_equal(ret, 200);
	zassert_mem_equal(buf, payload, 200U);

	/* Too late, the FIFO overflows: the packet is lost, the receiver listens again */
	air_fsk_at(0, 5, frame, len);
	stall_irq_at(5, 2U * fifo_us);
	payload[1] = (uint8_t)(60U ^ 0xFFU);
	len = gfsk_frame(&config, payload, 60U, false, frame);
	air_fsk_at(1, 60, frame, len);
	zassert_equal(lora_recv(lora_dev, buf, sizeof(buf), K_MSEC(500), &rssi, &snr), 60);
	zassert_mem_equal(buf, payload, 60U);

	/* A transmission whose FIFO is not refilled in time fails */
	config = gfsk_config();
	zassert_ok(lora_config_gfsk(lora_dev, &config));
	stall_irq_at(1, 2U * fifo_us);
	ret = lora_send(lora_dev, payload, 200U);
	zassert_equal(ret, -EIO);

	/* And the radio works again */
	zassert_ok(lora_send(lora_dev, payload, 100U));
}

ZTEST(sx127x_gfsk, test_rssi_and_airtime)
{
	struct lora_modem_config_gfsk config = gfsk_config();
	int16_t rssi;

	zassert_ok(lora_config_gfsk(lora_dev, &config));

	/* Preamble, sync word, length byte, payload and CRC */
	zassert_equal(lora_airtime(lora_dev, 10U),
		      DIV_ROUND_UP((PREAMBLE_LEN + 3U + 1U + 10U + 2U) * 8U * MSEC_PER_SEC,
				   GFSK_BITRATE));

	config.packet_len_cb = packet_len;
	config.packet_len_user_data = &len_cb_calls;
	config.packet_len_hdr = 2U;
	config.packet_crc_disable = true;
	zassert_ok(lora_config_gfsk(lora_dev, &config));
	zassert_equal(lora_airtime(lora_dev, 200U),
		      DIV_ROUND_UP((PREAMBLE_LEN + 3U + 200U) * 8U * MSEC_PER_SEC, GFSK_BITRATE));

	sx127x_emul_set_noise_floor(radio, -95);
	zassert_ok(lora_recv_async(lora_dev, async_cb, NULL));
	zassert_ok(lora_rssi(lora_dev, &rssi));
	zassert_within(rssi, -95, 1);
	zassert_ok(lora_recv_async(lora_dev, NULL, NULL));
	zassert_equal(lora_rssi(lora_dev, &rssi), -EBUSY);
}

/* The RSSI is read once the receiver filter has started up and 8 samples are in, not before */
ZTEST(sx127x_gfsk, test_rssi_settling)
{
	/* Bandwidth across both sidebands, start-up time of the filter plus the samples */
	static const struct {
		uint32_t bandwidth;
		uint32_t settling_us;
	} filters[] = {
		{500000U, 66U + 8U},   {166666U, 126U + 24U},  {GFSK_BW, 151U + 40U},
		{20282U, 631U + 200U}, {5200U, 2447U + 1000U},
	};
	/* Bus transfers and kernel calls around the wait */
	const uint32_t margin_us = 50U;
	struct lora_modem_config_gfsk config = gfsk_config();
	uint32_t elapsed;
	uint32_t wait_us;
	int16_t rssi;

	/* A change of modem starts the oscillator again: not in what follows */
	zassert_ok(lora_config_gfsk(lora_dev, &config));
	k_busy_wait(OSC_STARTUP_US + 1U);
	ARRAY_FOR_EACH_PTR(filters, filter) {
		config.bandwidth = filter->bandwidth;
		zassert_ok(lora_config_gfsk(lora_dev, &config));

		wait_us = osc_wait_us() + filter->settling_us;
		zassert_ok(lora_recv_async(lora_dev, async_cb, NULL));
		elapsed = rssi_read_us(&rssi);
		zassert_between_inclusive(elapsed + margin_us, wait_us, wait_us + (2U * margin_us),
					  "Bandwidth %u: read after %u us", filter->bandwidth,
					  elapsed);

		/* Settled for the rest of the reception */
		elapsed = rssi_read_us(&rssi);
		zassert_true(elapsed < margin_us, "Read again after %u us", elapsed);
		zassert_ok(lora_recv_async(lora_dev, NULL, NULL));

		/* The time the caller let go by since the start counts */
		wait_us = osc_wait_us() + filter->settling_us;
		zassert_ok(lora_recv_async(lora_dev, async_cb, NULL));
		k_busy_wait(wait_us + margin_us);
		elapsed = rssi_read_us(&rssi);
		zassert_true(elapsed < margin_us, "Read late after %u us", elapsed);
		zassert_ok(lora_recv_async(lora_dev, NULL, NULL));
	}
}

/* Without a sync word nothing is received, but the channel can be measured */
ZTEST(sx127x_gfsk, test_no_sync_word)
{
	struct lora_modem_config_gfsk config = gfsk_config();
	uint8_t payload[10];
	uint8_t buf[32];
	int16_t rssi;
	int8_t snr;

	config.sync_word_len = 0U;
	zassert_ok(lora_config_gfsk(lora_dev, &config));

	sx127x_emul_set_noise_floor(radio, -95);
	zassert_equal(lora_energy_detect(lora_dev, -90, K_MSEC(10)), 0);
	zassert_equal(lora_energy_detect(lora_dev, -100, K_MSEC(10)), 1);
	zassert_equal(lora_recv(lora_dev, buf, sizeof(buf), K_MSEC(100), &rssi, &snr), -EAGAIN);

	fill(payload, sizeof(payload), 0x70U);
	zassert_ok(lora_send(lora_dev, payload, sizeof(payload)));
}

ZTEST(sx127x_gfsk, test_config)
{
	struct lora_modem_config_gfsk config = gfsk_config();
	static const struct {
		uint32_t bandwidth;
		uint8_t reg;
	} bw[] = {
		{0U, 0x17U},      {5208U, 0x17U},   {5209U, 0x0FU},   {100000U, 0x0BU},
		{100001U, 0x03U}, {250000U, 0x02U}, {400000U, 0x09U}, {500000U, 0x01U},
	};
	static const struct {
		enum lora_gfsk_pulse_shape shape;
		uint8_t reg;
	} shapes[] = {
		{LORA_GFSK_PULSE_SHAPE_NONE, 0x00U},
		{LORA_GFSK_PULSE_SHAPE_BT_0_3, 0x60U},
		{LORA_GFSK_PULSE_SHAPE_BT_0_5, 0x40U},
		{LORA_GFSK_PULSE_SHAPE_BT_1_0, 0x20U},
	};

	/* The narrowest filter at least as wide as asked for */
	ARRAY_FOR_EACH(bw, i) {
		config.bandwidth = bw[i].bandwidth;
		zassert_ok(lora_config_gfsk(lora_dev, &config));
		zassert_equal(sx127x_emul_reg_peek(radio, REG_RX_BW), bw[i].reg, "%u Hz: 0x%02x",
			      bw[i].bandwidth, sx127x_emul_reg_peek(radio, REG_RX_BW));
	}

	config = gfsk_config();
	ARRAY_FOR_EACH(shapes, i) {
		config.pulse_shape = shapes[i].shape;
		zassert_ok(lora_config_gfsk(lora_dev, &config));
		zassert_equal(sx127x_emul_reg_peek(radio, REG_PA_RAMP) & 0x60U, shapes[i].reg);
	}
}

ZTEST(sx127x_gfsk, test_config_errors)
{
	struct lora_modem_config_gfsk config;

	config = gfsk_config();
	config.bandwidth = 500001U;
	zassert_equal(lora_config_gfsk(lora_dev, &config), -ENOTSUP);

	config = gfsk_config();
	config.pulse_shape = LORA_GFSK_PULSE_SHAPE_BT_0_7;
	zassert_equal(lora_config_gfsk(lora_dev, &config), -ENOTSUP);

	config = gfsk_config();
	config.pulse_shape = (enum lora_gfsk_pulse_shape)42;
	zassert_equal(lora_config_gfsk(lora_dev, &config), -EINVAL);

	config = gfsk_config();
	config.bitrate = 1000U;
	zassert_equal(lora_config_gfsk(lora_dev, &config), -EINVAL);

	config = gfsk_config();
	config.bitrate = 300001U;
	zassert_equal(lora_config_gfsk(lora_dev, &config), -EINVAL);

	config = gfsk_config();
	config.freq_deviation = 200000U;
	config.bitrate = 200000U;
	zassert_equal(lora_config_gfsk(lora_dev, &config), -EINVAL);

	config = gfsk_config();
	config.sync_word_len = LORA_GFSK_SYNC_WORD_MAX + 1U;
	zassert_equal(lora_config_gfsk(lora_dev, &config), -EINVAL);

	config = gfsk_config();
	config.sync_word_len = 0U;
	zassert_ok(lora_config_gfsk(lora_dev, &config));

	config = gfsk_config();
	config.sync_word[1] = 0x00U;
	zassert_equal(lora_config_gfsk(lora_dev, &config), -ENOTSUP);

	config = gfsk_config();
	config.fixed_len = true;
	zassert_equal(lora_config_gfsk(lora_dev, &config), -EINVAL, "no payload length");

	config.payload_len = 10U;
	config.packet_len_cb = packet_len;
	config.packet_len_user_data = &len_cb_calls;
	config.packet_len_hdr = 2U;
	zassert_equal(lora_config_gfsk(lora_dev, &config), -EINVAL, "fixed and callback");

	config = gfsk_config();
	config.packet_crc_disable = true;
	config.packet_len_cb = packet_len;
	config.packet_len_user_data = &len_cb_calls;
	config.packet_len_hdr = 0U;
	zassert_equal(lora_config_gfsk(lora_dev, &config), -EINVAL);
	config.packet_len_hdr = LORA_GFSK_PACKET_LEN_HDR_MAX + 1U;
	zassert_equal(lora_config_gfsk(lora_dev, &config), -EINVAL);
	config.packet_len_hdr = LORA_GFSK_PACKET_LEN_HDR_MAX;
	zassert_ok(lora_config_gfsk(lora_dev, &config));

	/* The CRC is not checked in the unlimited length mode the callback needs */
	config.packet_crc_disable = false;
	zassert_equal(lora_config_gfsk(lora_dev, &config), -ENOTSUP);

	config = gfsk_config();
	config.frequency = 100000000U;
	zassert_equal(lora_config_gfsk(lora_dev, &config), -EINVAL);

	/* Sync word bytes of all 8, a long preamble */
	config = gfsk_config();
	memset(config.sync_word, 0x5BU, LORA_GFSK_SYNC_WORD_MAX);
	config.sync_word_len = LORA_GFSK_SYNC_WORD_MAX;
	config.preamble_len = LORA_GFSK_PREAMBLE_MAX;
	zassert_ok(lora_config_gfsk(lora_dev, &config));
}

/* Power and RF path */

ZTEST(sx127x_power, test_sleep)
{
	struct lora_modem_config config = lora_config_default();
	bool sleeps = IS_ENABLED(CONFIG_LORA_SX127X_NATIVE_SLEEP);

	zassert_ok(lora_config(lora_dev, &config));
	zassert_equal(sx127x_emul_get_mode(radio), expected_sleep_mode());
	check_tcxo(!sleeps);
	zassert_equal(gpio_emul_output_get_dt(&rfi), 0);
	zassert_equal(gpio_emul_output_get_dt(&rfo), 0);
	zassert_equal(gpio_emul_output_get_dt(&boost), 0);

	/*
	 * The sleeping radio takes a configuration with the TCXO off: no start-up time. Time
	 * only moves on when a thread waits.
	 */
	if (sleeps) {
		int64_t start = k_uptime_ticks();

		zassert_ok(lora_config(lora_dev, &config));
		zassert_equal(k_uptime_ticks(), start, "configuration waited for the TCXO");
		zassert_equal(sx127x_emul_get_mode(radio), SX127X_EMUL_MODE_SLEEP);
		check_tcxo(false);
	}

	/* Receiving: TCXO on, receive path */
	zassert_ok(lora_recv_async(lora_dev, async_cb, NULL));
	zassert_equal(sx127x_emul_get_mode(radio), SX127X_EMUL_MODE_RX);
	check_tcxo(true);
	zassert_equal(gpio_emul_output_get_dt(&rfi), 1);
	zassert_equal(gpio_emul_output_get_dt(&rfo), 0);
	zassert_equal(gpio_emul_output_get_dt(&boost), 0);

	zassert_ok(lora_recv_async(lora_dev, NULL, NULL));
	zassert_equal(sx127x_emul_get_mode(radio), expected_sleep_mode());
	check_tcxo(!sleeps);
	zassert_equal(gpio_emul_output_get_dt(&rfi), 0);

	/* The configuration survives sleep: the modem in use too */
	zassert_true(sx127x_emul_is_lora(radio));
	zassert_ok(lora_send(lora_dev, (uint8_t *)"wake", 4U));
	zassert_equal(lora_params.spreading_factor, 7U);

	struct lora_modem_config_gfsk gfsk = gfsk_config();

	zassert_ok(lora_config_gfsk(lora_dev, &gfsk));
	zassert_false(sx127x_emul_is_lora(radio));
	zassert_ok(lora_send(lora_dev, (uint8_t *)"wake", 4U));
	zassert_ok(k_sem_take(&fsk_end, K_MSEC(100)));
	zassert_equal(sx127x_emul_get_mode(radio), expected_sleep_mode());
}

ZTEST(sx127x_power, test_keep_awake)
{
	struct lora_modem_config config = lora_config_default();
	bool sleeps = IS_ENABLED(CONFIG_LORA_SX127X_NATIVE_SLEEP);
	int64_t start;

	zassert_ok(lora_config(lora_dev, &config));
	zassert_ok(lora_keep_awake(lora_dev, true));

	/* The first operation wakes the radio, which then waits in standby, TCXO on */
	zassert_ok(lora_send(lora_dev, (uint8_t *)"one", 3U));
	zassert_equal(sx127x_emul_get_mode(radio), SX127X_EMUL_MODE_STANDBY);
	check_tcxo(true);
	zassert_equal(gpio_emul_output_get_dt(&rfo), 0);
	zassert_equal(gpio_emul_output_get_dt(&boost), 0);

	/* The next operation starts at once. Time only moves on when a thread waits. */
	start = k_uptime_ticks();
	zassert_ok(lora_recv_async(lora_dev, async_cb, NULL));
	zassert_equal(k_uptime_ticks(), start, "the operation waited for the TCXO");
	zassert_equal(sx127x_emul_get_mode(radio), SX127X_EMUL_MODE_RX);
	zassert_ok(lora_recv_async(lora_dev, NULL, NULL));
	zassert_equal(sx127x_emul_get_mode(radio), SX127X_EMUL_MODE_STANDBY);
	zassert_equal(gpio_emul_output_get_dt(&rfi), 0);

	/* A configuration leaves it in standby too */
	zassert_ok(lora_config(lora_dev, &config));
	zassert_equal(sx127x_emul_get_mode(radio), SX127X_EMUL_MODE_STANDBY);
	check_tcxo(true);

	/* Let go: asleep at once */
	zassert_ok(lora_keep_awake(lora_dev, false));
	zassert_equal(sx127x_emul_get_mode(radio), expected_sleep_mode());
	check_tcxo(!sleeps);
}

/* RSSI settling times of the modems as lora_config_default() and gfsk_config() set them */
#define LORA_SETTLING_US (60U + 200U)
#define GFSK_SETTLING_US (151U + 40U)

/* The first RSSI read of a reception takes wait_us, and no other one waits */
static void check_first_read(uint32_t wait_us)
{
	int16_t rssi;
	uint32_t us;

	zassert_ok(lora_recv_async(lora_dev, async_cb, NULL));
	us = rssi_read_us(&rssi);
	zassert_within(rssi, -95, 1);
	zassert_between_inclusive(us, wait_us, wait_us + 10U, "%u us, not %u", us, wait_us);
	us = rssi_read_us(&rssi);
	zassert_true(us < 10U, "Waited %u us again", us);
	zassert_ok(lora_recv_async(lora_dev, NULL, NULL));
}

/*
 * A radio that leaves sleep starts its crystal, and its receiver once that runs: the first RSSI
 * read waits for both. It does not when the oscillator runs already: a TCXO, or the crystal of a
 * radio kept awake, unless a change of modem took it through sleep.
 */
ZTEST(sx127x_power, test_oscillator_start)
{
	struct lora_modem_config config = lora_config_default();
	struct lora_modem_config_gfsk gfsk = gfsk_config();
	uint32_t wake_us = IS_ENABLED(CONFIG_LORA_SX127X_NATIVE_SLEEP) ? OSC_STARTUP_US : 0U;

	sx127x_emul_set_noise_floor(radio, -95);
	zassert_ok(lora_config_gfsk(lora_dev, &gfsk));
	k_busy_wait(OSC_STARTUP_US + 1U);

	/* Asleep between the receptions */
	check_first_read(wake_us + GFSK_SETTLING_US);
	check_first_read(wake_us + GFSK_SETTLING_US);

	/* Kept awake after the first one. A configuration of the same modem changes nothing. */
	zassert_ok(lora_keep_awake(lora_dev, true));
	check_first_read(wake_us + GFSK_SETTLING_US);
	check_first_read(GFSK_SETTLING_US);
	gfsk.frequency += 200000U;
	zassert_ok(lora_config_gfsk(lora_dev, &gfsk));
	check_first_read(GFSK_SETTLING_US);

	/* The other modem, which the awake radio only takes in sleep mode */
	zassert_ok(lora_config(lora_dev, &config));
	check_first_read(OSC_STARTUP_US + LORA_SETTLING_US);
	check_first_read(LORA_SETTLING_US);
	zassert_ok(lora_config_gfsk(lora_dev, &gfsk));
	check_first_read(OSC_STARTUP_US + GFSK_SETTLING_US);
	check_first_read(GFSK_SETTLING_US);

	/* The time since then counts, also that of a transmission */
	zassert_ok(lora_config(lora_dev, &config));
	k_busy_wait(100U);
	check_first_read(((OSC_STARTUP_US > 0U) ? OSC_STARTUP_US - 100U : 0U) + LORA_SETTLING_US);
	zassert_ok(lora_config_gfsk(lora_dev, &gfsk));
	zassert_ok(lora_config(lora_dev, &config));
	zassert_ok(lora_send(lora_dev, (uint8_t *)"one", 3U));
	check_first_read(LORA_SETTLING_US);

	/* Asleep again */
	zassert_ok(lora_keep_awake(lora_dev, false));
	check_first_read(wake_us + LORA_SETTLING_US);
}

ZTEST(sx127x_power, test_tx_power)
{
	struct lora_modem_config config = lora_config_default();

	/* With switches for both outputs, PA_BOOST takes what RFO cannot give */
	config.tx_power = 10;
	zassert_ok(lora_config(lora_dev, &config));
	zassert_ok(lora_send(lora_dev, (uint8_t *)"rfo", 3U));
	zassert_equal(lora_rfo, 1);
	zassert_equal(lora_boost, 0);
	zassert_equal(sx127x_emul_reg_peek(radio, REG_PA_CONFIG), 0x7AU);
	zassert_equal(sx127x_emul_reg_peek(radio, REG_PA_DAC) & 0x07U, 0x04U);

	config.tx_power = 17;
	zassert_ok(lora_config(lora_dev, &config));
	zassert_ok(lora_send(lora_dev, (uint8_t *)"boost", 5U));
	zassert_equal(lora_rfo, 0);
	zassert_equal(lora_boost, 1);
	zassert_equal(sx127x_emul_reg_peek(radio, REG_PA_CONFIG), 0x8FU);
	zassert_equal(sx127x_emul_reg_peek(radio, REG_PA_DAC) & 0x07U, 0x04U);

	config.tx_power = 22;
	zassert_ok(lora_config(lora_dev, &config));
	zassert_equal(sx127x_emul_reg_peek(radio, REG_PA_CONFIG), 0x8FU, "+20 dBm at most");
	zassert_equal(sx127x_emul_reg_peek(radio, REG_PA_DAC) & 0x07U, 0x07U);
	zassert_equal(sx127x_emul_reg_peek(radio, REG_OCP), 0x3BU);

	config.tx_power = -10;
	zassert_ok(lora_config(lora_dev, &config));
	zassert_equal(sx127x_emul_reg_peek(radio, REG_PA_CONFIG), 0x00U, "-4 dBm at least");
	zassert_equal(sx127x_emul_reg_peek(radio, REG_OCP), 0x2BU);
}

static uint8_t cw_mode;
static bool cw_lora;
static uint32_t cw_dio1_start;
static uint32_t cw_dio1_end;

/* DIO1 interrupts the driver would take: the callback runs only while it has them on */
static const struct gpio_dt_spec dio1 = GPIO_DT_SPEC_GET_BY_IDX(LORA_NODE, dio_gpios, 1);
static struct gpio_callback dio1_cb;
static atomic_t dio1_irqs;

static void dio1_handler(const struct device *port, struct gpio_callback *cb, uint32_t pins)
{
	ARG_UNUSED(port);
	ARG_UNUSED(cb);
	ARG_UNUSED(pins);

	atomic_inc(&dio1_irqs);
}

static void cw_check(struct k_work *work)
{
	ARG_UNUSED(work);

	cw_mode = sx127x_emul_get_mode(radio);
	cw_lora = sx127x_emul_is_lora(radio);
	cw_dio1_start = atomic_get(&dio1_irqs);
}

static void cw_check_end(struct k_work *work)
{
	ARG_UNUSED(work);

	cw_dio1_end = atomic_get(&dio1_irqs);
}

static K_WORK_DELAYABLE_DEFINE(cw_work, cw_check);
static K_WORK_DELAYABLE_DEFINE(cw_end_work, cw_check_end);

ZTEST(sx127x_power, test_cw)
{
	struct lora_modem_config config = lora_config_default();

	zassert_ok(lora_config(lora_dev, &config));

	gpio_init_callback(&dio1_cb, dio1_handler, BIT(dio1.pin));
	zassert_ok(gpio_add_callback_dt(&dio1, &dio1_cb));

	cw_mode = 0xFFU;
	k_work_schedule(&cw_work, K_MSEC(100));
	k_work_schedule(&cw_end_work, K_MSEC(900));
	zassert_ok(lora_test_cw(lora_dev, FREQ_HZ, 10, 1));
	zassert_ok(gpio_remove_callback_dt(&dio1, &dio1_cb));
	zassert_equal(cw_mode, SX127X_EMUL_MODE_TX);
	zassert_false(cw_lora, "carrier sent with the FSK modem");

	/* The data clock on DIO1 does not reach the driver */
	zassert_equal(cw_dio1_end, cw_dio1_start, "%u DIO1 interrupts during the carrier",
		      cw_dio1_end - cw_dio1_start);
	zassert_equal(gpio_emul_output_get_dt(&rfo), 0);

	/* The LoRa configuration is back */
	zassert_true(sx127x_emul_is_lora(radio));
	zassert_ok(lora_send(lora_dev, (uint8_t *)"after", 5U));
	zassert_equal(lora_params.spreading_factor, 7U);
	zassert_equal(lora_packet_len, 5U);

	zassert_equal(lora_test_cw(lora_dev, 50000000U, 10, 1), -EINVAL);
}

ZTEST_SUITE(sx127x_lora, NULL, suite_setup, before, after, NULL);
ZTEST_SUITE(sx127x_gfsk, NULL, suite_setup, before, after, NULL);
ZTEST_SUITE(sx127x_power, NULL, suite_setup, before, after, NULL);

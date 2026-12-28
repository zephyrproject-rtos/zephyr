/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * FSK modem of the SX1276 and SX1278 in packet mode. Packets of up to 255 bytes go through the
 * 64-byte FIFO: it is filled ahead of a transmission and refilled when it runs low, and drained
 * while a packet comes in, both from the interrupt handling.
 *
 * A packet whose length the caller decodes, with packet_len_cb, is received in unlimited length
 * mode: the packet handler never ends it, the driver reads the FIFO up to the length it got from
 * the callback and then restarts the receiver, as the Sub-IoT SX127x driver did. A packet that
 * the caller continues with tx_fill_cb is sent in unlimited length mode too, refilled from the
 * callback, and ends when the FIFO runs empty: it has no length limit. One the callback ends
 * within the buffer of the driver is sent with a fixed length. With rx_drain_cb, the
 * bytes of a packet received go to the callback as they are read from the FIFO, and those past
 * the buffer are read into a chunk on the stack: a packet has no length limit either.
 */

#include <string.h>

#include <zephyr/drivers/lora.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>

#include "sx127x.h"

#include <zephyr/logging/log.h>
LOG_MODULE_DECLARE(sx127x, CONFIG_LORA_LOG_LEVEL);

#define SX127X_GFSK_BITRATE_MIN    1200U
#define SX127X_GFSK_BITRATE_MAX    300000U
#define SX127X_GFSK_FDEV_MIN_HZ    600U
#define SX127X_GFSK_FDEV_MAX_HZ    200000U
/* Deviation plus half the bit rate must stay within this */
#define SX127X_GFSK_FDEV_BR_MAX_HZ 250000U

#define SX127X_GFSK_RX_BW_EXP_MIN 1U
#define SX127X_GFSK_RX_BW_EXP_MAX 7U

/* Bytes moved through the FIFO at a time: half of it, the threshold sits just below */
#define SX127X_GFSK_CHUNK 32U

/* Payload length that selects the unlimited length mode, with the fixed packet format */
#define SX127X_GFSK_LEN_UNLIMITED 0U
/* Length a variable-length packet may announce */
#define SX127X_GFSK_VARIABLE_MAX  255U

/*
 * Preamble bytes the receiver must see before it looks for the sync word: the
 * longest detector of the radio, and the one Semtech recommends, with a
 * tolerance of 10 chips, when the caller leaves it to the driver.
 */
#define SX127X_GFSK_PREAMBLE_DETECT_MAX 3U
#define SX127X_GFSK_PREAMBLE_DETECT_DEF 2U

/* RSSI samples the radio averages, the reset value of RssiSmoothing */
#define SX127X_GFSK_RSSI_SAMPLES 8U

static bool sx127x_gfsk_variable(const struct lora_modem_config_gfsk *gfsk)
{
	return !gfsk->fixed_len && gfsk->packet_len_cb == NULL;
}

/*
 * Receive bandwidth, across both sidebands: 16 MHz / (mantissa * 2^exponent), with a mantissa of
 * 16, 20 or 24 and an exponent of 1 to 7, 5.2 to 500 kHz. Take the narrowest filter at least as
 * wide as requested.
 */
static int sx127x_gfsk_rx_bw(uint32_t bandwidth, uint8_t *reg)
{
	static const uint8_t mant[] = {24U, 20U, 16U};

	for (uint8_t e = SX127X_GFSK_RX_BW_EXP_MAX; e >= SX127X_GFSK_RX_BW_EXP_MIN; e--) {
		for (uint8_t i = 0U; i < ARRAY_SIZE(mant); i++) {
			uint32_t bw = (uint32_t)(SX127X_XTAL_HZ / 2U / ((uint32_t)mant[i] << e));

			if (bw >= bandwidth) {
				/* RxBwMant: 0 for 16, 1 for 20, 2 for 24 */
				*reg = (uint8_t)(((ARRAY_SIZE(mant) - 1U - i) << 3) | e);
				return 0;
			}
		}
	}

	return -ENOTSUP;
}

/*
 * Time the RSSI takes to be valid once the receiver is on: the start-up time of its filter, then
 * the samples the radio averages, which take 1 / (4 * RxBw) each, RxBw being the bandwidth of one
 * sideband.
 */
static uint32_t sx127x_gfsk_rssi_wait_us(uint32_t bandwidth)
{
	/*
	 * Start-up times of the data sheet in microseconds, with a margin of 5%, from the widest
	 * filter (250 kHz on one sideband) to the narrowest (2.6 kHz)
	 */
	static const uint16_t startup_us[] = {
		66,  78,  89,  105, 88,  126,  125,  151,  177,  226,  277,
		329, 427, 529, 631, 831, 1033, 1239, 1638, 2037, 2447,
	};
	uint32_t bw_khz;
	uint8_t bw_mant;
	uint8_t bw_exp;
	uint8_t reg;

	if (sx127x_gfsk_rx_bw(bandwidth, &reg) < 0) {
		return 0U;
	}

	bw_mant = reg >> 3;
	bw_exp = reg & BIT_MASK(3);
	bw_khz = (uint32_t)(SX127X_XTAL_HZ / ((16U + (4U * bw_mant)) << (bw_exp + 2U))) / 1000U;

	return startup_us[((bw_exp - SX127X_GFSK_RX_BW_EXP_MIN) * 3U) + bw_mant] +
	       ((SX127X_GFSK_RSSI_SAMPLES * USEC_PER_MSEC) / (4U * bw_khz));
}

static int sx127x_gfsk_shaping(enum lora_gfsk_pulse_shape shape, uint8_t *reg)
{
	switch (shape) {
	case LORA_GFSK_PULSE_SHAPE_NONE:
		*reg = SX127X_PA_RAMP_SHAPING_NONE;
		return 0;
	case LORA_GFSK_PULSE_SHAPE_BT_0_3:
		*reg = SX127X_PA_RAMP_SHAPING_BT_03;
		return 0;
	case LORA_GFSK_PULSE_SHAPE_BT_0_5:
		*reg = SX127X_PA_RAMP_SHAPING_BT_05;
		return 0;
	case LORA_GFSK_PULSE_SHAPE_BT_1_0:
		*reg = SX127X_PA_RAMP_SHAPING_BT_1;
		return 0;
	case LORA_GFSK_PULSE_SHAPE_BT_0_7:
		LOG_ERR("BT 0.7 pulse shape not supported");
		return -ENOTSUP;
	default:
		LOG_ERR("Invalid pulse shape: %d", shape);
		return -EINVAL;
	}
}

static int sx127x_gfsk_validate(const struct device *dev, const struct lora_modem_config_gfsk *gfsk)
{
	uint8_t reg;
	int ret;

	ret = sx127x_check_frequency(dev, gfsk->frequency);
	if (ret < 0) {
		return ret;
	}

	if (gfsk->bitrate < SX127X_GFSK_BITRATE_MIN || gfsk->bitrate > SX127X_GFSK_BITRATE_MAX) {
		LOG_ERR("GFSK bit rate out of range: %u", gfsk->bitrate);
		return -EINVAL;
	}

	if (gfsk->freq_deviation < SX127X_GFSK_FDEV_MIN_HZ ||
	    gfsk->freq_deviation > SX127X_GFSK_FDEV_MAX_HZ) {
		LOG_ERR("GFSK deviation out of range: %u", gfsk->freq_deviation);
		return -EINVAL;
	}

	if (gfsk->freq_deviation + gfsk->bitrate / 2U > SX127X_GFSK_FDEV_BR_MAX_HZ) {
		LOG_ERR("GFSK deviation and bit rate occupy too much bandwidth");
		return -EINVAL;
	}

	/* Without a detector length, the driver chooses the tolerance too */
	if ((gfsk->preamble_detect_len != 0U) &&
	    (gfsk->preamble_detect_tol > SX127X_PREAMBLE_DETECT_TOL_MAX)) {
		LOG_ERR("GFSK preamble detector tolerance out of range: %u",
			gfsk->preamble_detect_tol);
		return -EINVAL;
	}

	if (gfsk->sync_word_len > LORA_GFSK_SYNC_WORD_MAX) {
		LOG_ERR("GFSK sync word too long: %u", gfsk->sync_word_len);
		return -EINVAL;
	}

	for (uint8_t i = 0U; i < gfsk->sync_word_len; i++) {
		if (gfsk->sync_word[i] == 0U) {
			LOG_ERR("GFSK sync word bytes cannot be 0x00");
			return -ENOTSUP;
		}
	}

	if (gfsk->preamble_len > LORA_GFSK_PREAMBLE_MAX) {
		LOG_ERR("GFSK preamble too long: %u", gfsk->preamble_len);
		return -EINVAL;
	}

	if (gfsk->fixed_len && gfsk->payload_len == 0U) {
		LOG_ERR("Fixed-length GFSK needs a payload length");
		return -EINVAL;
	}

	if (gfsk->packet_len_cb != NULL) {
		if (gfsk->fixed_len) {
			LOG_ERR("Packet length callback and fixed length are exclusive");
			return -EINVAL;
		}

		if (gfsk->packet_len_hdr == 0U ||
		    gfsk->packet_len_hdr > MIN(LORA_GFSK_PACKET_LEN_HDR_MAX, SX127X_GFSK_CHUNK)) {
			LOG_ERR("Packet length header must be 1 to %u bytes",
				MIN(LORA_GFSK_PACKET_LEN_HDR_MAX, SX127X_GFSK_CHUNK));
			return -EINVAL;
		}

		/* The packet handler does not check a CRC in unlimited length mode */
		if (!gfsk->packet_crc_disable) {
			LOG_ERR("Packet length callback needs the CRC disabled");
			return -ENOTSUP;
		}
	} else if ((gfsk->tx_fill_cb != NULL) || (gfsk->rx_drain_cb != NULL)) {
		LOG_ERR("Streaming callbacks need the packet length callback");
		return -EINVAL;
	}

	if (sx127x_gfsk_rx_bw(gfsk->bandwidth, &reg) < 0) {
		LOG_ERR("Unsupported GFSK bandwidth: %u Hz", gfsk->bandwidth);
		return -ENOTSUP;
	}

	return sx127x_gfsk_shaping(gfsk->pulse_shape, &reg);
}

/* Payload length, 11 bits */
static int sx127x_gfsk_set_payload_len(const struct device *dev, uint16_t len)
{
	int ret;

	ret = sx127x_write_reg(dev, SX127X_REG_PAYLOAD_LENGTH, (uint8_t)len);
	if (ret < 0) {
		return ret;
	}

	return sx127x_write_reg(dev, SX127X_REG_PACKET_CONFIG_2,
				SX127X_PACKET_CONFIG_2_PACKET_MODE |
					((uint8_t)(len >> 8) & SX127X_PACKET_CONFIG_2_LEN_MSB));
}

static int sx127x_gfsk_set_threshold(const struct device *dev, uint8_t threshold)
{
	struct sx127x_data *data = dev->data;

	data->fsk.threshold = threshold;

	return sx127x_write_reg(dev, SX127X_REG_FIFO_THRESH,
				SX127X_FIFO_THRESH_TX_NOT_EMPTY | threshold);
}

/* Empty the FIFO, and clear the overrun with it */
static int sx127x_gfsk_fifo_clear(const struct device *dev)
{
	return sx127x_write_reg(dev, SX127X_REG_IRQ_FLAGS_2, SX127X_IRQ2_FIFO_OVERRUN);
}

int sx127x_gfsk_apply(const struct device *dev, const void *cfg)
{
	const struct lora_modem_config_gfsk *gfsk = cfg;
	struct sx127x_data *data = dev->data;
	/* Rounded down, as the SX126x driver and the Sub-IoT SX127x driver do */
	uint32_t bitrate = SX127X_XTAL_HZ / gfsk->bitrate;
	uint32_t fdev = (uint32_t)(((uint64_t)gfsk->freq_deviation << 19) / SX127X_XTAL_HZ);
	uint8_t detect = 0U;
	uint8_t shaping;
	uint8_t packet;
	uint8_t bw;
	bool known = data->gfsk_regs_valid;
	bool sync_known =
		known && (data->gfsk_config.sync_word_len == gfsk->sync_word_len) &&
		(memcmp(data->gfsk_config.sync_word, gfsk->sync_word, gfsk->sync_word_len) == 0);
	int ret;

	/* Written again in full if this fails half way: the sync word kept below included */
	data->gfsk_regs_valid = false;
	/* The LoRa modem has other registers at the same addresses */
	data->lora_regs_valid = false;
	data->gfsk_config = *gfsk;
	data->gfsk = true;

	ret = sx127x_gfsk_rx_bw(gfsk->bandwidth, &bw);
	if (ret < 0) {
		return ret;
	}

	ret = sx127x_gfsk_shaping(gfsk->pulse_shape, &shaping);
	if (ret < 0) {
		return ret;
	}

	if (gfsk->preamble_len > 0U) {
		uint8_t size = (gfsk->preamble_detect_len != 0U) ? gfsk->preamble_detect_len
								 : SX127X_GFSK_PREAMBLE_DETECT_DEF;

		size = (uint8_t)MIN(MIN(size, SX127X_GFSK_PREAMBLE_DETECT_MAX), gfsk->preamble_len);
		detect = SX127X_PREAMBLE_DETECT_ON | SX127X_PREAMBLE_DETECT_SIZE(size) |
			 ((gfsk->preamble_detect_len != 0U) ? gfsk->preamble_detect_tol
							    : SX127X_PREAMBLE_DETECT_TOL);
	}

	/* The CRC is kept on errors so that the packet is reported rather than dropped */
	packet = SX127X_PACKET_CONFIG_1_CRC_KEEP;
	if (sx127x_gfsk_variable(gfsk)) {
		packet |= SX127X_PACKET_CONFIG_1_VARIABLE;
	}

	if (gfsk->whitening) {
		packet |= SX127X_PACKET_CONFIG_1_WHITENING;
	}

	if (!gfsk->packet_crc_disable) {
		packet |= SX127X_PACKET_CONFIG_1_CRC_ON;
	}

	ret = sx127x_config_carrier(dev, false, gfsk->frequency, gfsk->tx_power);
	if (ret < 0) {
		return ret;
	}

	const uint8_t regs[][2] = {
		{SX127X_REG_BITRATE_MSB, (uint8_t)(bitrate >> 8)},
		{SX127X_REG_BITRATE_MSB + 1U, (uint8_t)bitrate},
		{SX127X_REG_BITRATE_FRAC, 0U},
		{SX127X_REG_FDEV_MSB, (uint8_t)(fdev >> 8)},
		{SX127X_REG_FDEV_MSB + 1U, (uint8_t)fdev},
		{SX127X_REG_PA_RAMP, shaping | SX127X_PA_RAMP_40_US},
		{SX127X_REG_RX_CONFIG,
		 (detect != 0U) ? SX127X_RX_CONFIG_AGC_PREAMBLE : SX127X_RX_CONFIG_AGC},
		{SX127X_REG_RX_BW, bw},
		{SX127X_REG_AFC_BW, bw},
		{SX127X_REG_PREAMBLE_DETECT, detect},
		{SX127X_REG_PREAMBLE_MSB, (uint8_t)(gfsk->preamble_len >> 8)},
		{SX127X_REG_PREAMBLE_MSB + 1U, (uint8_t)gfsk->preamble_len},
		{SX127X_REG_SYNC_CONFIG,
		 (gfsk->sync_word_len != 0U)
			 ? (SX127X_SYNC_CONFIG_ON | SX127X_SYNC_CONFIG_SIZE(gfsk->sync_word_len))
			 : 0U},
		{SX127X_REG_PACKET_CONFIG_1, packet},
		{SX127X_REG_DIO_MAPPING, SX127X_DIO_MAPPING_FSK},
	};

	BUILD_ASSERT(ARRAY_SIZE(regs) == SX127X_GFSK_REGS);

	for (size_t i = 0U; i < ARRAY_SIZE(regs); i++) {
		if (known && data->gfsk_regs[i] == regs[i][1]) {
			continue;
		}

		ret = sx127x_write_reg(dev, regs[i][0], regs[i][1]);
		if (ret < 0) {
			return ret;
		}

		data->gfsk_regs[i] = regs[i][1];
	}

	if (!sync_known && (gfsk->sync_word_len != 0U)) {
		ret = sx127x_write_regs(dev, SX127X_REG_SYNC_VALUE_1, gfsk->sync_word,
					gfsk->sync_word_len);
		if (ret < 0) {
			return ret;
		}
	}

	/* A variable length is checked against this one */
	ret = sx127x_gfsk_set_payload_len(dev, gfsk->fixed_len ? gfsk->payload_len
							       : SX127X_GFSK_VARIABLE_MAX);
	if (ret < 0) {
		return ret;
	}

	ret = sx127x_gfsk_set_threshold(dev, SX127X_GFSK_CHUNK - 1U);
	if (ret < 0) {
		return ret;
	}

	data->gfsk_regs_valid = true;
	data->has_config = true;
	LOG_DBG("Config: GFSK freq=%u, br=%u, fdev=%u, bw=%u, power=%d", gfsk->frequency,
		gfsk->bitrate, gfsk->freq_deviation, gfsk->bandwidth, gfsk->tx_power);

	return 0;
}

int sx127x_lora_config_gfsk(const struct device *dev, const struct lora_modem_config_gfsk *config)
{
	int ret;

	ret = sx127x_gfsk_validate(dev, config);
	if (ret < 0) {
		return ret;
	}

	return lora_radio_configure(dev, sx127x_gfsk_apply, config);
}

int sx127x_gfsk_tx_check(const struct device *dev, uint32_t len)
{
	struct sx127x_data *data = dev->data;
	const struct lora_modem_config_gfsk *gfsk = &data->gfsk_config;

	if (gfsk->fixed_len && len != gfsk->payload_len) {
		LOG_ERR("Fixed-length GFSK takes %u bytes, got %u", gfsk->payload_len, len);
		return -EINVAL;
	}

	if (gfsk->packet_len_cb != NULL && len == 0U) {
		LOG_ERR("Empty packet");
		return -EINVAL;
	}

	return 0;
}

/*
 * Get the next bytes of the packet being sent from the fill callback. Returns
 * their number, 0 once the packet is complete.
 */
static int sx127x_gfsk_tx_fill(const struct device *dev, uint8_t *buf, size_t size)
{
	struct sx127x_data *data = dev->data;
	const struct lora_modem_config_gfsk *gfsk = &data->gfsk_config;
	struct sx127x_fsk_xfer *xfer = &data->fsk;
	int ret;

	ret = gfsk->tx_fill_cb(dev, buf, size, gfsk->tx_fill_user_data);
	if ((ret < 0) || (ret > (int)size)) {
		LOG_DBG("TX aborted by the fill callback (%d)", ret);
		xfer->fill = false;
		return -ECANCELED;
	}

	if (ret == 0) {
		xfer->fill = false;
	}

	return ret;
}

int sx127x_gfsk_tx_start(const struct device *dev, const uint8_t *buf, uint32_t len)
{
	struct sx127x_data *data = dev->data;
	const struct lora_modem_config_gfsk *gfsk = &data->gfsk_config;
	struct sx127x_fsk_xfer *xfer = &data->fsk;
	int ret;

	xfer->active = false;
	xfer->len = 0U;
	if (sx127x_gfsk_variable(gfsk)) {
		xfer->buf[xfer->len++] = (uint8_t)len;
	}

	memcpy(&xfer->buf[xfer->len], buf, len);
	xfer->len += len;
	xfer->tx = true;

	/*
	 * Top the buffer up from the fill callback: a packet that ends within it
	 * goes out with its length set, as without the callback.
	 */
	xfer->fill = (gfsk->tx_fill_cb != NULL);
	while (xfer->fill && xfer->len < sizeof(xfer->buf)) {
		ret = sx127x_gfsk_tx_fill(dev, &xfer->buf[xfer->len],
					  sizeof(xfer->buf) - xfer->len);
		if (ret < 0) {
			return ret;
		}

		xfer->len += (uint16_t)ret;
	}

	xfer->pos = MIN(xfer->len, SX127X_FIFO_SIZE);

	ret = sx127x_write_reg(dev, SX127X_REG_DIO_MAPPING, SX127X_DIO_MAPPING_FSK);
	if (ret < 0) {
		return ret;
	}

	ret = sx127x_gfsk_fifo_clear(dev);
	if (ret < 0) {
		return ret;
	}

	/*
	 * Without a length byte, the radio needs to know where the packet ends. A
	 * packet that the fill callback continues goes out in unlimited length
	 * mode, which ends it when the FIFO runs empty, as the Sub-IoT SX127x
	 * driver does with all its packets.
	 */
	if (gfsk->packet_len_cb != NULL) {
		ret = sx127x_gfsk_set_payload_len(dev, xfer->fill ? SX127X_GFSK_LEN_UNLIMITED
								  : xfer->len);
		if (ret < 0) {
			return ret;
		}
	}

	/* Refilled when no more than a threshold's worth is left */
	ret = sx127x_gfsk_set_threshold(dev, SX127X_GFSK_CHUNK - 1U);
	if (ret < 0) {
		return ret;
	}

	ret = sx127x_write_regs(dev, SX127X_REG_FIFO, xfer->buf, xfer->pos);
	if (ret < 0) {
		return ret;
	}

	xfer->active = true;
	sx127x_set_rf_path(dev, true, true);

	ret = sx127x_set_mode(dev, SX127X_OPMODE_TX);
	if (ret < 0) {
		xfer->active = false;
	}

	return ret;
}

int sx127x_gfsk_rx_prepare(const struct device *dev)
{
	int ret;

	ret = sx127x_write_reg(dev, SX127X_REG_DIO_MAPPING, SX127X_DIO_MAPPING_FSK);
	if (ret < 0) {
		return ret;
	}

	sx127x_set_rf_path(dev, true, false);

	return 0;
}

/* Listen for the next packet, from the start */
int sx127x_gfsk_rx_start(const struct device *dev)
{
	struct sx127x_data *data = dev->data;
	const struct lora_modem_config_gfsk *gfsk = &data->gfsk_config;
	struct sx127x_fsk_xfer *xfer = &data->fsk;
	uint8_t threshold = 0U;
	int ret;

	xfer->active = false;
	ret = sx127x_set_mode(dev, SX127X_OPMODE_STANDBY);
	if (ret < 0) {
		return ret;
	}

	ret = sx127x_gfsk_fifo_clear(dev);
	if (ret < 0) {
		return ret;
	}

	/* The length is known up front for a fixed length only */
	xfer->len = gfsk->fixed_len ? gfsk->payload_len : 0U;
	xfer->pos = 0U;
	xfer->tx = false;
	xfer->rssi_done = false;
	xfer->crc_error = false;

	if (gfsk->packet_len_cb != NULL) {
		/* The driver ends the packet itself, once the header gave its length */
		ret = sx127x_gfsk_set_payload_len(dev, SX127X_GFSK_LEN_UNLIMITED);
		if (ret < 0) {
			return ret;
		}

		threshold = gfsk->packet_len_hdr - 1U;
	} else if (sx127x_gfsk_variable(gfsk)) {
		/*
		 * The length byte is read on the second byte: reading the last byte of the FIFO
		 * would clear a PayloadReady set meanwhile, which an empty packet raises at once.
		 */
		threshold = 1U;
	} else {
		/* Fixed length */
	}

	/* An interrupt on the first bytes, for the signal strength and the length */
	ret = sx127x_gfsk_set_threshold(dev, threshold);
	if (ret < 0) {
		return ret;
	}

	/* Without a sync word nothing tells where a packet starts: only the RSSI is of use */
	xfer->active = (gfsk->sync_word_len != 0U);

	data->rssi_settled = false;
	ret = sx127x_set_mode(dev, SX127X_OPMODE_RX);
	data->rx_start_cyc = k_cycle_get_32();
	if (ret < 0) {
		xfer->active = false;
	}

	return ret;
}

static int sx127x_gfsk_read_flags(const struct device *dev, uint8_t *flags)
{
	return sx127x_read_reg(dev, SX127X_REG_IRQ_FLAGS_2, flags);
}

/* Hand bytes of the packet being received to the drain callback, once its length is known */
static void sx127x_gfsk_rx_drain(const struct device *dev, const uint8_t *buf, uint16_t len)
{
	struct sx127x_data *data = dev->data;
	const struct lora_modem_config_gfsk *gfsk = &data->gfsk_config;

	if ((gfsk->rx_drain_cb != NULL) && (data->fsk.len != 0U) && (len > 0U)) {
		gfsk->rx_drain_cb(dev, buf, len, gfsk->rx_drain_user_data);
	}
}

static int sx127x_gfsk_fifo_read(const struct device *dev, uint16_t len)
{
	struct sx127x_data *data = dev->data;
	struct sx127x_fsk_xfer *xfer = &data->fsk;
	uint8_t chunk[SX127X_GFSK_CHUNK];
	uint16_t fit;
	uint16_t part;
	int ret;

	fit = 0U;
	if (xfer->pos < sizeof(xfer->buf)) {
		fit = (uint16_t)MIN(len, sizeof(xfer->buf) - xfer->pos);
	}
	if (fit > 0U) {
		ret = sx127x_read_regs(dev, SX127X_REG_FIFO, &xfer->buf[xfer->pos], fit);
		if (ret < 0) {
			return ret;
		}

		sx127x_gfsk_rx_drain(dev, &xfer->buf[xfer->pos], fit);
		xfer->pos += fit;
		len -= fit;
	}

	/* Past the buffer, which only a packet the drain callback takes reaches */
	while (len > 0U) {
		part = (uint16_t)MIN(len, sizeof(chunk));
		ret = sx127x_read_regs(dev, SX127X_REG_FIFO, chunk, part);
		if (ret < 0) {
			return ret;
		}

		sx127x_gfsk_rx_drain(dev, chunk, part);
		xfer->pos += part;
		len -= part;
	}

	return 0;
}

/*
 * The bytes to read before the packet is complete. The last byte of a packet the radio frames
 * itself stays in the FIFO until PayloadReady: reading it would clear PayloadReady and CrcOk.
 */
static uint16_t sx127x_gfsk_rx_limit(const struct device *dev)
{
	struct sx127x_data *data = dev->data;
	struct sx127x_fsk_xfer *xfer = &data->fsk;

	if (data->gfsk_config.packet_len_cb != NULL) {
		return xfer->len;
	}

	return (xfer->len > 0U) ? (xfer->len - 1U) : 0U;
}

/*
 * Set the threshold of the next interrupt, for the next chunk or the rest of the packet, and
 * read the flags. The SX127x updates FifoLevel when a byte enters or leaves the FIFO, not when
 * the threshold changes (seen on an SX1276): after a change, the flag can still tell more bytes
 * than the FIFO holds. So a byte is read after a change before the flag is trusted, unless the
 * FIFO is empty, which leaves nothing for it to count.
 */
static int sx127x_gfsk_rx_rearm(const struct device *dev, uint8_t *flags)
{
	struct sx127x_fsk_xfer *xfer = &((struct sx127x_data *)dev->data)->fsk;
	uint16_t limit = sx127x_gfsk_rx_limit(dev);
	uint8_t threshold;
	int ret;

	ret = sx127x_gfsk_read_flags(dev, flags);
	while (ret == 0 && xfer->pos < limit) {
		threshold = (uint8_t)(MIN(limit - xfer->pos, SX127X_GFSK_CHUNK) - 1U);
		if (threshold == xfer->threshold) {
			break;
		}

		ret = sx127x_gfsk_set_threshold(dev, threshold);
		if (ret == 0) {
			ret = sx127x_gfsk_read_flags(dev, flags);
		}

		if (ret < 0) {
			break;
		}

		if ((*flags & SX127X_IRQ2_FIFO_EMPTY) != 0U) {
			*flags &= ~SX127X_IRQ2_FIFO_LEVEL;
			break;
		}

		ret = sx127x_gfsk_fifo_read(dev, 1U);
		if (ret == 0) {
			ret = sx127x_gfsk_read_flags(dev, flags);
		}
	}

	return ret;
}

/*
 * The first bytes of a packet are in: take the signal strength, and learn the length from them
 * unless it is fixed. Returns 1 when the packet was dropped and the reception restarted.
 */
static int sx127x_gfsk_rx_header(const struct device *dev)
{
	struct sx127x_data *data = dev->data;
	const struct lora_modem_config_gfsk *gfsk = &data->gfsk_config;
	struct sx127x_fsk_xfer *xfer = &data->fsk;
	uint8_t val;
	/* Streamed, a packet can be longer than the driver holds */
	int max = (gfsk->rx_drain_cb != NULL) ? UINT16_MAX : LORA_RADIO_MAX_PAYLOAD_LEN;
	int total;
	int ret;

	if (!xfer->rssi_done) {
		ret = sx127x_read_reg(dev, SX127X_REG_RSSI_VALUE, &val);
		if (ret < 0) {
			return ret;
		}

		xfer->rssi = -(int16_t)(val / 2U);
		xfer->rssi_done = true;
	}

	if (xfer->len == 0U && !sx127x_gfsk_variable(gfsk)) {
		/* The caller decodes the length from the header */
		ret = sx127x_gfsk_fifo_read(dev, gfsk->packet_len_hdr);
		if (ret < 0) {
			return ret;
		}

		total = gfsk->packet_len_cb(dev, xfer->buf, gfsk->packet_len_hdr,
					    gfsk->packet_len_user_data);
		if (total < (int)gfsk->packet_len_hdr || total > max) {
			LOG_DBG("Packet dropped by its header: %d", total);
			ret = sx127x_gfsk_rx_start(dev);
			return (ret < 0) ? ret : 1;
		}

		xfer->len = (uint16_t)total;
		sx127x_gfsk_rx_drain(dev, xfer->buf, xfer->pos);
	} else if (xfer->len == 0U) {
		/* Variable length: the first byte gives the length */
		ret = sx127x_gfsk_fifo_read(dev, 1U);
		if (ret < 0) {
			return ret;
		}

		xfer->len = (uint16_t)xfer->buf[0] + 1U;
	} else {
		/* Fixed length, known up front */
	}

	return 0;
}

static int sx127x_gfsk_rx_irq(const struct device *dev, uint8_t flags, uint32_t *irq)
{
	struct sx127x_data *data = dev->data;
	struct sx127x_fsk_xfer *xfer = &data->fsk;
	bool unlimited = (data->gfsk_config.packet_len_cb != NULL);
	uint16_t limit;
	uint16_t known;
	uint16_t start;
	int ret;

	/*
	 * Debug level only, here and on the other errors of a packet: the radio receives or sends
	 * again right after, and a log line takes longer than the FIFO lasts
	 */
	if ((flags & SX127X_IRQ2_FIFO_OVERRUN) != 0U) {
		LOG_DBG("FIFO overrun");
		return sx127x_gfsk_rx_start(dev);
	}

	/* The radio framed the packet and has all of it */
	if (!unlimited && (flags & SX127X_IRQ2_PAYLOAD_READY) != 0U) {
		ret = sx127x_gfsk_rx_header(dev);
		if (ret != 0) {
			return MIN(ret, 0);
		}

		ret = sx127x_gfsk_fifo_read(dev, xfer->len - xfer->pos);
		if (ret < 0) {
			return ret;
		}

		xfer->active = false;
		xfer->crc_error =
			!data->gfsk_config.packet_crc_disable && (flags & SX127X_IRQ2_CRC_OK) == 0U;
		*irq |= SX127X_IRQ_RX_DONE | (xfer->crc_error ? SX127X_IRQ_CRC_ERROR : 0U);
		return 0;
	}

	/* Each pass reads what FifoLevel tells is in: more than the threshold */
	while ((flags & SX127X_IRQ2_FIFO_LEVEL) != 0U) {
		known = (uint16_t)xfer->threshold + 1U;
		start = xfer->pos;

		if (!xfer->rssi_done || xfer->len == 0U) {
			ret = sx127x_gfsk_rx_header(dev);
			if (ret != 0) {
				return MIN(ret, 0);
			}
		}

		known -= MIN(known, xfer->pos - start);
		limit = sx127x_gfsk_rx_limit(dev);
		if (xfer->pos < limit && known > 0U) {
			ret = sx127x_gfsk_fifo_read(dev, MIN(known, limit - xfer->pos));
			if (ret < 0) {
				return ret;
			}
		}

		ret = sx127x_gfsk_rx_rearm(dev, &flags);
		if (ret < 0) {
			return ret;
		}

		if (unlimited && xfer->pos == xfer->len) {
			/* Ends the packet: the receiver is restarted or stopped next */
			xfer->active = false;
			*irq |= SX127X_IRQ_RX_DONE;
			return 0;
		}

		if ((flags & SX127X_IRQ2_FIFO_OVERRUN) != 0U) {
			LOG_DBG("FIFO overrun");
			return sx127x_gfsk_rx_start(dev);
		}

		/* The last byte comes with PayloadReady, on DIO0 */
		if (xfer->pos >= limit) {
			break;
		}
	}

	return 0;
}

static int sx127x_gfsk_tx_irq(const struct device *dev, uint8_t flags, uint32_t *irq)
{
	struct sx127x_data *data = dev->data;
	struct sx127x_fsk_xfer *xfer = &data->fsk;
	uint16_t len;
	int ret;

	/* In unlimited length mode, the packet ends when the FIFO runs empty */
	if ((flags & SX127X_IRQ2_PACKET_SENT) != 0U && (xfer->fill || xfer->pos < xfer->len)) {
		LOG_DBG("FIFO underrun, the packet ended early");
		xfer->active = false;
		return -EIO;
	}

	if ((flags & SX127X_IRQ2_PACKET_SENT) != 0U) {
		/*
		 * PacketSent comes as the packet handler hands the last bit to the modulator,
		 * which shapes it for about a bit more: leaving TX at once cuts it, which a
		 * receiver sees at low bit rates. The Sub-IoT SX127x driver waits too.
		 */
		k_busy_wait(DIV_ROUND_UP(USEC_PER_SEC, data->gfsk_config.bitrate));
		xfer->active = false;
		*irq |= SX127X_IRQ_TX_DONE;
		return 0;
	}

	/* The radio ran out of data in the middle of the packet: what went out is corrupt */
	if ((flags & SX127X_IRQ2_FIFO_EMPTY) != 0U && (xfer->fill || xfer->pos < xfer->len)) {
		LOG_DBG("FIFO underrun");
		xfer->active = false;
		return -EIO;
	}

	/* Below the threshold, there is room for a chunk */
	while ((flags & SX127X_IRQ2_FIFO_LEVEL) == 0U && (xfer->fill || xfer->pos < xfer->len)) {
		if (xfer->pos == xfer->len) {
			ret = sx127x_gfsk_tx_fill(dev, xfer->buf, SX127X_GFSK_CHUNK);
			if (ret <= 0) {
				if (ret < 0) {
					xfer->active = false;
				}

				return ret;
			}

			xfer->pos = 0U;
			xfer->len = (uint16_t)ret;
		}

		len = (uint16_t)MIN(SX127X_GFSK_CHUNK, xfer->len - xfer->pos);
		ret = sx127x_write_regs(dev, SX127X_REG_FIFO, &xfer->buf[xfer->pos], len);
		if (ret < 0) {
			return ret;
		}

		xfer->pos += len;
		ret = sx127x_gfsk_read_flags(dev, &flags);
		if (ret < 0) {
			return ret;
		}
	}

	return 0;
}

int sx127x_gfsk_irq_get(const struct device *dev, uint32_t *irq)
{
	struct sx127x_data *data = dev->data;
	uint8_t flags;
	int ret;

	ret = sx127x_gfsk_read_flags(dev, &flags);
	if (ret < 0 || !data->fsk.active) {
		return ret;
	}

	if (data->fsk.tx) {
		return sx127x_gfsk_tx_irq(dev, flags, irq);
	}

	return sx127x_gfsk_rx_irq(dev, flags, irq);
}

int sx127x_gfsk_rx_read(const struct device *dev, uint32_t irq, uint8_t *buf, uint8_t size,
			int16_t *rssi, int8_t *snr)
{
	struct sx127x_data *data = dev->data;
	struct sx127x_fsk_xfer *xfer = &data->fsk;
	uint16_t offset = sx127x_gfsk_variable(&data->gfsk_config) ? 1U : 0U;
	uint16_t len;

	*rssi = xfer->rssi;
	*snr = 0;

	if ((irq & SX127X_IRQ_CRC_ERROR) != 0U) {
		LOG_DBG("CRC error");
		return -EIO;
	}

	len = (uint16_t)MIN(xfer->len - offset, size);
	memcpy(buf, &xfer->buf[offset], len);

	LOG_DBG("RX done: %u bytes, RSSI=%d", len, *rssi);

	return len;
}

uint32_t sx127x_gfsk_airtime(const struct device *dev, uint32_t len)
{
	struct sx127x_data *data = dev->data;
	const struct lora_modem_config_gfsk *gfsk = &data->gfsk_config;

	return lora_radio_gfsk_airtime_ms(gfsk, len,
					  sx127x_gfsk_variable(gfsk) ? BITS_PER_BYTE : 0U);
}

int sx127x_gfsk_rssi(const struct device *dev, int16_t *rssi)
{
	struct sx127x_data *data = dev->data;
	uint32_t elapsed;
	uint32_t wait;
	uint8_t val;
	int ret;

	/* The register holds no valid level before the receiver has settled */
	if (!data->rssi_settled) {
		wait = k_us_to_cyc_ceil32(sx127x_gfsk_rssi_wait_us(data->gfsk_config.bandwidth));
		elapsed = k_cycle_get_32() - data->rx_start_cyc;
		if (elapsed < wait) {
			k_busy_wait(k_cyc_to_us_ceil32(wait - elapsed));
		}

		data->rssi_settled = true;
	}

	ret = sx127x_read_reg(dev, SX127X_REG_RSSI_VALUE, &val);
	if (ret == 0) {
		*rssi = -(int16_t)(val / 2U);
	}

	return ret;
}

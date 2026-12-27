/*
 * Copyright (c) 2026 Carlo Caione <ccaione@baylibre.com>
 * Copyright (c) 2026 RAKwireless Technology Limited
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/lora.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include <string.h>

#include <zephyr/logging/log.h>
LOG_MODULE_DECLARE(sx126x, CONFIG_LORA_LOG_LEVEL);

#include "sx126x.h"
#include "sx126x_gfsk.h"
#include "sx126x_hal.h"
#include "sx126x_regs.h"

/*
 * Receive bandwidths the GFSK modem offers, smallest first, stated across
 * both sidebands the way the datasheet does (DS.SX1261-2.W.APP Rev 2.2,
 * Table 4-2). A request takes the narrowest filter at least as wide, so the
 * receiver is never narrower than what was asked for.
 */
static const struct {
	uint32_t bandwidth;
	uint8_t reg;
} sx126x_gfsk_bw[] = {
	{4800, SX126X_GFSK_BW_4800},     {5800, SX126X_GFSK_BW_5800},
	{7300, SX126X_GFSK_BW_7300},     {9700, SX126X_GFSK_BW_9700},
	{11700, SX126X_GFSK_BW_11700},   {14600, SX126X_GFSK_BW_14600},
	{19500, SX126X_GFSK_BW_19500},   {23400, SX126X_GFSK_BW_23400},
	{29300, SX126X_GFSK_BW_29300},   {39000, SX126X_GFSK_BW_39000},
	{46900, SX126X_GFSK_BW_46900},   {58600, SX126X_GFSK_BW_58600},
	{78200, SX126X_GFSK_BW_78200},   {93800, SX126X_GFSK_BW_93800},
	{117300, SX126X_GFSK_BW_117300}, {156200, SX126X_GFSK_BW_156200},
	{187200, SX126X_GFSK_BW_187200}, {234300, SX126X_GFSK_BW_234300},
	{312000, SX126X_GFSK_BW_312000}, {373600, SX126X_GFSK_BW_373600},
	{467000, SX126X_GFSK_BW_467000},
};

/* Index of the filter for a bandwidth */
static int sx126x_gfsk_find_bw(uint32_t bandwidth)
{
	for (int i = 0; i < ARRAY_SIZE(sx126x_gfsk_bw); i++) {
		if (sx126x_gfsk_bw[i].bandwidth >= bandwidth) {
			return i;
		}
	}

	return -ENOTSUP;
}

static int sx126x_gfsk_pulse_shape_to_reg(enum lora_gfsk_pulse_shape shape, uint8_t *reg)
{
	switch (shape) {
	case LORA_GFSK_PULSE_SHAPE_NONE:
		*reg = SX126X_GFSK_PULSE_SHAPE_OFF;
		return 0;
	case LORA_GFSK_PULSE_SHAPE_BT_0_3:
		*reg = SX126X_GFSK_PULSE_SHAPE_BT_03;
		return 0;
	case LORA_GFSK_PULSE_SHAPE_BT_0_5:
		*reg = SX126X_GFSK_PULSE_SHAPE_BT_05;
		return 0;
	case LORA_GFSK_PULSE_SHAPE_BT_0_7:
		*reg = SX126X_GFSK_PULSE_SHAPE_BT_07;
		return 0;
	case LORA_GFSK_PULSE_SHAPE_BT_1_0:
		*reg = SX126X_GFSK_PULSE_SHAPE_BT_10;
		return 0;
	default:
		return -EINVAL;
	}
}

static int sx126x_validate_gfsk_framing(const struct lora_modem_config_gfsk *gfsk)
{
	bool stream = gfsk->tx_fill_cb != NULL || gfsk->rx_drain_cb != NULL;

	if (gfsk->packet_len_cb == NULL) {
		if (stream) {
			LOG_ERR("Streaming callbacks need the packet length callback");
			return -EINVAL;
		}

		return 0;
	}

	if (gfsk->fixed_len) {
		LOG_ERR("Packet length callback and fixed length are exclusive");
		return -EINVAL;
	}

	if (gfsk->packet_len_hdr == 0U || gfsk->packet_len_hdr > LORA_GFSK_PACKET_LEN_HDR_MAX) {
		LOG_ERR("Packet length header must be 1 to %u bytes", LORA_GFSK_PACKET_LEN_HDR_MAX);
		return -EINVAL;
	}

	/* What moving the end of a packet while it is on air requires (AN5687 3.1) */
	if (!gfsk->packet_crc_disable || gfsk->whitening) {
		LOG_ERR("Packet length callback needs the CRC and whitening disabled");
		return -ENOTSUP;
	}

	return 0;
}

static int sx126x_validate_gfsk_config(const struct lora_modem_config_gfsk *gfsk)
{
	uint8_t reg;
	int ret;

	ret = sx126x_validate_gfsk_framing(gfsk);
	if (ret < 0) {
		return ret;
	}

	if (gfsk->bitrate < SX126X_GFSK_BR_MIN_BPS || gfsk->bitrate > SX126X_GFSK_BR_MAX_BPS) {
		LOG_ERR("GFSK bit rate out of range: %u", gfsk->bitrate);
		return -EINVAL;
	}

	if (gfsk->freq_deviation < SX126X_GFSK_FDEV_MIN_HZ ||
	    gfsk->freq_deviation > SX126X_GFSK_FDEV_MAX_HZ) {
		LOG_ERR("GFSK deviation out of range: %u", gfsk->freq_deviation);
		return -EINVAL;
	}

	if (gfsk->freq_deviation + gfsk->bitrate / 2 > SX126X_GFSK_FDEV_BR_MAX_HZ) {
		LOG_ERR("GFSK deviation and bit rate occupy too much bandwidth");
		return -EINVAL;
	}

	if (gfsk->sync_word_len > LORA_GFSK_SYNC_WORD_MAX) {
		LOG_ERR("GFSK sync word too long: %u", gfsk->sync_word_len);
		return -EINVAL;
	}

	if (gfsk->preamble_len > LORA_GFSK_PREAMBLE_MAX) {
		LOG_ERR("GFSK preamble too long: %u", gfsk->preamble_len);
		return -EINVAL;
	}

	if (sx126x_gfsk_find_bw(gfsk->bandwidth) < 0) {
		LOG_ERR("Unsupported GFSK bandwidth: %u Hz", gfsk->bandwidth);
		return -ENOTSUP;
	}

	return sx126x_gfsk_pulse_shape_to_reg(gfsk->pulse_shape, &reg);
}

static int sx126x_set_gfsk_modulation_params(const struct device *dev,
					     const struct lora_modem_config_gfsk *gfsk)
{
	uint8_t buf[8];
	uint8_t shape_reg;
	int bw;
	int ret;

	bw = sx126x_gfsk_find_bw(gfsk->bandwidth);
	if (bw < 0) {
		return bw;
	}

	ret = sx126x_gfsk_pulse_shape_to_reg(gfsk->pulse_shape, &shape_reg);
	if (ret < 0) {
		return ret;
	}

	sys_put_be24(SX126X_GFSK_BR_TO_REG(gfsk->bitrate), &buf[0]);
	buf[3] = shape_reg;
	buf[4] = sx126x_gfsk_bw[bw].reg;
	sys_put_be24(SX126X_FREQ_TO_REG(gfsk->freq_deviation), &buf[5]);

	return sx126x_write_setting(dev, SX126X_SETTING_MODULATION,
				    SX126X_CMD_SET_MODULATION_PARAMS, buf, sizeof(buf));
}

/*
 * Preamble length the receiver is set to, in bits. The receiver starts its search for the
 * preamble over after that long, so it must be the length sent, or the maximum when that length
 * varies (RM0461 4.5.5). It may vary when the framing is the caller's, and for packets of a fixed
 * length, which can follow each other with preambles shorter than the first one. The SX1261/2 data
 * sheet only gives this rule for LoRa.
 */
static uint16_t sx126x_gfsk_rx_preamble_bits(const struct lora_modem_config_gfsk *gfsk)
{
	if (gfsk->packet_len_cb != NULL || gfsk->fixed_len) {
		return SX126X_GFSK_PREAMBLE_LEN_MAX_BITS;
	}

	return gfsk->preamble_len * BITS_PER_BYTE;
}

/*
 * Preamble detector: no longer than asked for, than the radio has, nor than the preamble. It must
 * also be shorter than the sync word in all cases (DS_SX1261-2_V1.2, 6.2.2.1), which leaves none
 * for a sync word of one byte: the radio then looks for the sync word at once. It tolerates no
 * errors, preamble_detect_tol has no equivalent.
 */
static uint8_t sx126x_gfsk_detector(const struct lora_modem_config_gfsk *gfsk)
{
	uint16_t len = MIN(MAX(gfsk->preamble_detect_len, 1U), SX126X_GFSK_PREAMBLE_DETECT_MAX);

	len = MIN(len, MAX(gfsk->preamble_len, 1U));
	if (gfsk->sync_word_len > 0U) {
		len = MIN(len, gfsk->sync_word_len - 1U);
	}

	return (len > 0U) ? SX126X_GFSK_PREAMBLE_DETECT_BYTES(len)
			  : SX126X_GFSK_PREAMBLE_DETECT_OFF;
}

/* Set the ring address at which the packet ends */
static int sx126x_gfsk_set_match(const struct device *dev, uint8_t match)
{
	struct sx126x_data *data = dev->data;
	struct sx126x_gfsk_xfer *xfer = &data->xfer;
	int ret;

	if (xfer->match == match) {
		return 0;
	}

	xfer->match = SX126X_GFSK_MATCH_UNKNOWN;
	ret = sx126x_hal_write_regs(dev, SX126X_REG_GFSK_PAYLOAD_LEN, &match, sizeof(match));
	if (ret == 0) {
		xfer->match = match;
	}

	return ret;
}

int sx126x_set_gfsk_packet_params(const struct device *dev,
				  const struct lora_modem_config_gfsk *gfsk, uint8_t payload_len,
				  bool rx)
{
	struct sx126x_data *data = dev->data;
	bool own_len = gfsk->packet_len_cb != NULL;
	uint8_t buf[9];
	int ret;

	sys_put_be16(rx ? sx126x_gfsk_rx_preamble_bits(gfsk) : gfsk->preamble_len * BITS_PER_BYTE,
		     &buf[0]);
	buf[2] = sx126x_gfsk_detector(gfsk);
	buf[3] = gfsk->sync_word_len * BITS_PER_BYTE;
	buf[4] = SX126X_GFSK_ADDR_FILTER_OFF;
	/* The fixed format has no length byte, which the caller's framing does without too */
	buf[5] = (gfsk->fixed_len || own_len) ? SX126X_GFSK_PKT_FIX_LEN : SX126X_GFSK_PKT_VAR_LEN;
	/* A fixed-length frame carries no length byte, so the radio matches on this one */
	buf[6] = gfsk->fixed_len ? gfsk->payload_len : payload_len;
	buf[7] = gfsk->packet_crc_disable ? SX126X_GFSK_CRC_OFF : SX126X_GFSK_CRC_2_BYTES_INV;
	buf[8] = gfsk->whitening ? SX126X_GFSK_WHITENING_ON : SX126X_GFSK_WHITENING_OFF;

	/* The command sets the match register too, which a packet may have moved since */
	if (sx126x_setting_is(data, SX126X_SETTING_PACKET, buf, sizeof(buf)) &&
	    data->xfer.match == buf[6]) {
		return 0;
	}

	data->xfer.match = SX126X_GFSK_MATCH_UNKNOWN;
	ret = sx126x_hal_write_cmd(dev, SX126X_CMD_SET_PACKET_PARAMS, buf, sizeof(buf));
	if (ret < 0) {
		sx126x_forget_settings(data);
		return ret;
	}

	sx126x_setting_written(data, SX126X_SETTING_PACKET, buf, sizeof(buf));

	if (own_len) {
		/* Not left to the command: the end of the packet is counted from it */
		return sx126x_gfsk_set_match(dev, buf[6]);
	}

	data->xfer.match = buf[6];

	return 0;
}

static int sx126x_config_gfsk(const struct device *dev, const struct lora_modem_config_gfsk *gfsk)
{
	struct sx126x_data *data = dev->data;
	uint8_t buf[2];
	int ret;

	/* The packet parameters differ by direction: each operation sets its own as it starts */
	ret = sx126x_set_gfsk_modulation_params(dev, gfsk);
	if (ret < 0) {
		return ret;
	}

	if (gfsk->sync_word_len > 0 &&
	    !sx126x_setting_is(data, SX126X_SETTING_SYNC_WORD, gfsk->sync_word,
			       gfsk->sync_word_len)) {
		ret = sx126x_hal_write_regs(dev, SX126X_REG_GFSK_SYNC_WORD, gfsk->sync_word,
					    gfsk->sync_word_len);
		if (ret < 0) {
			return ret;
		}

		sx126x_setting_written(data, SX126X_SETTING_SYNC_WORD, gfsk->sync_word,
				       gfsk->sync_word_len);
	}

	if (!gfsk->packet_crc_disable) {
		sys_put_be16(SX126X_GFSK_CRC_INIT_CCITT, buf);
		ret = sx126x_hal_write_regs(dev, SX126X_REG_GFSK_CRC_INIT_MSB, buf, 2);
		if (ret < 0) {
			return ret;
		}

		sys_put_be16(SX126X_GFSK_CRC_POLY_CCITT, buf);
		ret = sx126x_hal_write_regs(dev, SX126X_REG_GFSK_CRC_POLY_MSB, buf, 2);
		if (ret < 0) {
			return ret;
		}
	}

	if (gfsk->whitening) {
		/* Only the low bit of the high byte belongs to the seed. What
		 * else the register holds is the radio's, so read it back and
		 * leave it alone.
		 */
		ret = sx126x_hal_read_regs(dev, SX126X_REG_GFSK_WHITENING_MSB, buf, 1);
		if (ret < 0) {
			return ret;
		}

		buf[0] = (buf[0] & ~SX126X_GFSK_WHITENING_MSB_MASK) |
			 ((SX126X_GFSK_WHITENING_INIT >> 8) & SX126X_GFSK_WHITENING_MSB_MASK);
		buf[1] = SX126X_GFSK_WHITENING_INIT & 0xFF;
		ret = sx126x_hal_write_regs(dev, SX126X_REG_GFSK_WHITENING_MSB, buf, 2);
		if (ret < 0) {
			return ret;
		}
	}

	return 0;
}

static int sx126x_apply_gfsk_config(const struct device *dev, const void *cfg)
{
	const struct lora_modem_config_gfsk *gfsk = cfg;
	struct sx126x_data *data = dev->data;
	const struct sx126x_hal_config *hal_config = dev->config;
	int ret;

	data->gfsk_config = *gfsk;

	ret = sx126x_set_packet_type(dev, SX126X_PACKET_TYPE_GFSK);
	if (ret < 0) {
		return ret;
	}

	ret = sx126x_config_carrier(dev, gfsk->frequency, gfsk->tx_power);
	if (ret < 0) {
		return ret;
	}

	ret = sx126x_config_gfsk(dev, gfsk);
	if (ret < 0) {
		return ret;
	}

	/* Boosting the receiver is a board property, not a modem one */
	ret = sx126x_set_rx_gain(dev, hal_config->rx_boosted);
	if (ret < 0) {
		return ret;
	}

	data->gfsk = true;
	LOG_DBG("Config: GFSK freq=%u, br=%u, fdev=%u, bw=%u, power=%d", gfsk->frequency,
		gfsk->bitrate, gfsk->freq_deviation, gfsk->bandwidth, gfsk->tx_power);

	return ret;
}

int sx126x_lora_config_gfsk(const struct device *dev, const struct lora_modem_config_gfsk *gfsk)
{
	int ret;

	ret = sx126x_validate_gfsk_config(gfsk);
	if (ret < 0) {
		return ret;
	}

	return lora_radio_configure(dev, sx126x_apply_gfsk_config, gfsk);
}

/*
 * Packets whose end the driver finds.
 *
 * The radio has no buffer level interrupt. Its 256-byte buffer is a ring, with an address that
 * tells how far the radio has got in it, and a packet ends where that address matches the payload
 * length register. The register can be moved while the packet is on air, so a packet can be of any
 * length (AN5687): a timer that follows the bytes on air tells when to move it, and the address
 * how far to. The timer only submits the interrupt work, so that a packet is served in one place,
 * with the driver locked, whatever the cause.
 */

/* Bytes of the ring served at a time, which leaves about as many for being late */
#define SX126X_GFSK_STRETCH 128U

/*
 * The match register is kept this many bytes short of a whole ring ahead of the radio. On an
 * STM32WLE5, a packet ends when the address gets to the match. The manuals are not clear about
 * that, and a match just behind the radio has been reported to end a packet at once.
 */
#define SX126X_GFSK_MATCH_MARGIN 8U
#define SX126X_GFSK_AHEAD        (SX126X_BUFFER_SIZE - SX126X_GFSK_MATCH_MARGIN)

/*
 * Bytes of a reception waited for at the end. The wait is this short for the clocks of both ends,
 * which can be a percent apart, not to matter.
 */
#define SX126X_GFSK_LAST_STRETCH 16U

static void sx126x_gfsk_timer_expired(struct k_timer *timer)
{
	lora_radio_irq(k_timer_user_data_get(timer));
}

void sx126x_gfsk_init(const struct device *dev)
{
	struct sx126x_data *data = dev->data;

	k_timer_init(&data->xfer.timer, sx126x_gfsk_timer_expired, NULL);
	k_timer_user_data_set(&data->xfer.timer, (void *)dev);
	data->xfer.match = SX126X_GFSK_MATCH_UNKNOWN;
}

void sx126x_gfsk_stop(const struct device *dev)
{
	struct sx126x_data *data = dev->data;

	/* A timer that expires meanwhile finds nothing to do */
	data->xfer.state = SX126X_GFSK_IDLE;
	k_timer_stop(&data->xfer.timer);
}

void sx126x_gfsk_sleep(const struct device *dev)
{
	struct sx126x_data *data = dev->data;

	data->xfer.match = SX126X_GFSK_MATCH_UNKNOWN;
}

/* Come back once the radio has moved by this many bytes */
static void sx126x_gfsk_wait_bytes(const struct device *dev, uint32_t bytes)
{
	struct sx126x_data *data = dev->data;
	uint64_t us = DIV_ROUND_UP((uint64_t)bytes * BITS_PER_BYTE * USEC_PER_SEC,
				   data->gfsk_config.bitrate);

	k_timer_start(&data->xfer.timer, K_USEC(us), K_NO_WAIT);
}

static int sx126x_gfsk_set_infinite(const struct device *dev, bool enable)
{
	struct sx126x_data *data = dev->data;
	uint8_t val;
	int ret;

	ret = sx126x_hal_read_regs(dev, SX126X_REG_GFSK_PKT_CTRL1, &val, sizeof(val));
	if (ret < 0) {
		return ret;
	}

	if (enable) {
		val |= SX126X_GFSK_PKT_CTRL1_INFINITE_SEQ;
	} else {
		val &= ~SX126X_GFSK_PKT_CTRL1_INFINITE_SEQ;
	}

	/* Assumed set until it is known not to be: left behind, the next packet would not end */
	data->xfer.infinite = true;
	ret = sx126x_hal_write_regs(dev, SX126X_REG_GFSK_PKT_CTRL1, &val, sizeof(val));
	if (ret == 0) {
		data->xfer.infinite = enable;
	}

	return ret;
}

int sx126x_gfsk_clean_up(const struct device *dev)
{
	struct sx126x_data *data = dev->data;

	return data->xfer.infinite ? sx126x_gfsk_set_infinite(dev, false) : 0;
}

/* Give up starting an operation, which may have the radio on air already */
static int sx126x_gfsk_start_failed(const struct device *dev, int err)
{
	struct sx126x_data *data = dev->data;

	sx126x_gfsk_stop(dev);

	/* The packet was refused, and the radio is as it was */
	if (err == -ECANCELED || err == -ENOTSUP) {
		return err;
	}

	/* Best effort: err tells what went wrong first */
	if (data->chip_mode == SX126X_CHIP_OTHER) {
		(void)sx126x_ensure_standby(dev, SX126X_STANDBY_XOSC);
	}

	(void)sx126x_gfsk_clean_up(dev);
	sx126x_forget_settings(data);

	return err;
}

/*
 * Load bytes from the fill callback behind the ones the radio has, up to space bytes. A short
 * return does not end the packet: the callback is asked until it returns 0 or the space is used.
 */
static int sx126x_gfsk_tx_fill(const struct device *dev, uint32_t space)
{
	struct sx126x_data *data = dev->data;
	const struct lora_modem_config_gfsk *gfsk = &data->gfsk_config;
	struct sx126x_gfsk_xfer *xfer = &data->xfer;
	size_t size;
	int len;
	int ret;

	while (xfer->fill && space > 0U) {
		size = MIN(space, sizeof(xfer->chunk));
		len = gfsk->tx_fill_cb(dev, xfer->chunk, size, gfsk->tx_fill_user_data);
		if (len < 0 || len > (int)size) {
			LOG_DBG("TX aborted by the fill callback (%d)", len);
			return -ECANCELED;
		}

		if (len == 0) {
			xfer->fill = false;
			break;
		}

		ret = sx126x_hal_write_buffer(dev, (uint8_t)xfer->total, xfer->chunk, len);
		if (ret < 0) {
			return ret;
		}

		xfer->total += len;
		space -= len;
	}

	return 0;
}

/* Fail if the packet goes on past what the radio takes in one go. Nothing is on air yet. */
static int sx126x_gfsk_tx_check_end(const struct device *dev)
{
	struct sx126x_data *data = dev->data;
	const struct lora_modem_config_gfsk *gfsk = &data->gfsk_config;
	struct sx126x_gfsk_xfer *xfer = &data->xfer;
	int len;

	if (!xfer->fill || sx126x_hal_can_extend_tx(dev)) {
		return 0;
	}

	/* The first chunk is full, and only the callback knows whether the packet ends with it */
	len = gfsk->tx_fill_cb(dev, xfer->chunk, 1U, gfsk->tx_fill_user_data);
	if (len == 0) {
		xfer->fill = false;
		return 0;
	}

	if (len < 0) {
		LOG_DBG("TX aborted by the fill callback (%d)", len);
		return -ECANCELED;
	}

	LOG_DBG("This radio sends no more than %u bytes", SX126X_MAX_PAYLOAD_LEN);

	return -ENOTSUP;
}

int sx126x_gfsk_tx_start(const struct device *dev, const uint8_t *buf, uint32_t len)
{
	struct sx126x_data *data = dev->data;
	const struct lora_modem_config_gfsk *gfsk = &data->gfsk_config;
	struct sx126x_gfsk_xfer *xfer = &data->xfer;
	const uint8_t start = 0U;
	int ret;

	sx126x_gfsk_stop(dev);
	xfer->total = len;
	xfer->done = 0U;
	xfer->last_ptr = start;
	xfer->fill = gfsk->tx_fill_cb != NULL;

	ret = sx126x_hal_write_buffer(dev, start, buf, len);
	if (ret < 0) {
		goto failed;
	}

	/* With a whole ring, the end would match the start */
	ret = sx126x_gfsk_tx_fill(dev, SX126X_MAX_PAYLOAD_LEN - len);
	if (ret == 0) {
		ret = sx126x_gfsk_tx_check_end(dev);
	}

	if (ret < 0) {
		goto failed;
	}

	ret = sx126x_gfsk_clean_up(dev);
	if (ret < 0) {
		goto failed;
	}

	ret = sx126x_set_gfsk_packet_params(dev, gfsk, (uint8_t)xfer->total, false);
	if (ret < 0) {
		goto failed;
	}

	ret = sx126x_hal_write_regs(dev, SX126X_REG_TX_ADDR_PTR, &start, sizeof(start));
	if (ret < 0) {
		goto failed;
	}

	ret = sx126x_apply_tx_modulation_workaround(dev, false);
	if (ret < 0) {
		goto failed;
	}

	sx126x_set_rf_path(dev, true, true);

	ret = sx126x_clear_irq_status(dev, SX126X_IRQ_ALL);
	if (ret < 0) {
		goto failed;
	}

	xfer->state = SX126X_GFSK_TX;

	/* A packet that goes on has no known duration: the driver ends it when the data stops */
	ret = sx126x_set_tx(dev, xfer->fill ? 0U : SX126X_TX_TIMEOUT_MS);
	if (ret < 0) {
		goto failed;
	}

	if (xfer->fill) {
		/* After the start of the transmission, the order of AN5687 3.2 */
		ret = sx126x_gfsk_set_infinite(dev, true);
		if (ret < 0) {
			goto failed;
		}

		sx126x_gfsk_wait_bytes(dev, gfsk->preamble_len + gfsk->sync_word_len +
						    SX126X_GFSK_STRETCH);
	}

	return 0;

failed:
	return sx126x_gfsk_start_failed(dev, ret);
}

static int sx126x_gfsk_tx_done(const struct device *dev, uint32_t *irq)
{
	struct sx126x_data *data = dev->data;
	struct sx126x_gfsk_xfer *xfer = &data->xfer;
	uint8_t ptr;
	int ret;

	/*
	 * A refill that comes too late moves an end the radio has reached already: the packet is
	 * cut short, and only the address tells. In an infinite sequence, the radio stops with it
	 * 1 past the end.
	 */
	if (xfer->infinite) {
		ret = sx126x_hal_read_regs(dev, SX126X_REG_TX_ADDR_PTR, &ptr, sizeof(ptr));
		if (ret < 0) {
			return ret;
		}

		if (xfer->fill || ptr != (uint8_t)(xfer->total + 1U)) {
			LOG_DBG("TX underrun, the packet ended early");
			return -EIO;
		}
	}

	sx126x_gfsk_stop(dev);
	*irq |= SX126X_IRQ_TX_DONE;

	return sx126x_gfsk_clean_up(dev);
}

/* Refill the ring behind the byte the radio is at */
static int sx126x_gfsk_tx_service(const struct device *dev)
{
	struct sx126x_data *data = dev->data;
	struct sx126x_gfsk_xfer *xfer = &data->xfer;
	uint32_t pending;
	uint8_t ptr;
	int ret;

	/* All of it is loaded: the radio ends the packet */
	if (!xfer->fill) {
		return 0;
	}

	ret = sx126x_hal_read_regs(dev, SX126X_REG_TX_ADDR_PTR, &ptr, sizeof(ptr));
	if (ret < 0) {
		return ret;
	}

	xfer->done += (uint8_t)(ptr - xfer->last_ptr);
	xfer->last_ptr = ptr;

	pending = xfer->total - xfer->done;
	if (pending > SX126X_MAX_PAYLOAD_LEN - SX126X_GFSK_STRETCH) {
		sx126x_gfsk_wait_bytes(dev,
				       pending - (SX126X_MAX_PAYLOAD_LEN - SX126X_GFSK_STRETCH));
		return 0;
	}

	/*
	 * Counted from here, not from the end of the refill: a callback that takes its time would
	 * leave less of it to the next refill
	 */
	sx126x_gfsk_wait_bytes(dev, SX126X_GFSK_STRETCH);

	ret = sx126x_gfsk_tx_fill(dev, SX126X_GFSK_AHEAD - pending);
	if (ret < 0) {
		return ret;
	}

	/* After the data, so that the radio does not get to bytes that are not there yet */
	ret = sx126x_gfsk_set_match(dev, (uint8_t)xfer->total);
	if (ret < 0) {
		return ret;
	}

	if (!xfer->fill) {
		k_timer_stop(&xfer->timer);
	}

	return 0;
}

/*
 * Listen for the next packet, from the start. All a packet leaves behind is set here: after one
 * that was delivered or dropped, this is what is called again.
 */
int sx126x_gfsk_rx_start(const struct device *dev)
{
	struct sx126x_data *data = dev->data;
	const struct lora_modem_config_gfsk *gfsk = &data->gfsk_config;
	struct sx126x_gfsk_xfer *xfer = &data->xfer;
	const uint8_t start = 0U;
	int ret;

	sx126x_gfsk_stop(dev);
	xfer->total = 0U;
	xfer->done = 0U;
	xfer->last_ptr = start;

	/* The radio still listens after a packet. The other mode would stop its TCXO. */
	ret = sx126x_ensure_standby(dev, SX126X_STANDBY_XOSC);
	if (ret < 0) {
		goto failed;
	}

	ret = sx126x_gfsk_clean_up(dev);
	if (ret < 0) {
		goto failed;
	}

	ret = sx126x_set_gfsk_packet_params(dev, gfsk, SX126X_MAX_PAYLOAD_LEN, true);
	if (ret < 0) {
		goto failed;
	}

	ret = sx126x_hal_write_regs(dev, SX126X_REG_RX_ADDR_PTR, &start, sizeof(start));
	if (ret < 0) {
		goto failed;
	}

	ret = sx126x_clear_irq_status(dev, SX126X_IRQ_ALL);
	if (ret < 0) {
		goto failed;
	}

	/* Without a sync word nothing tells where a packet starts: only the RSSI is of use */
	if (gfsk->sync_word_len != 0U) {
		xfer->state = SX126X_GFSK_RX_SEARCH;
	}

	ret = sx126x_set_rx(dev, 0U);
	if (ret < 0) {
		goto failed;
	}

	return 0;

failed:
	return sx126x_gfsk_start_failed(dev, ret);
}

/*
 * Time from the start of a reception until the radio reports a level: before that, it reports the
 * lowest one there is. The manuals do not give it. On an STM32WLE5, with receiver filters of
 * 9.7 kHz to 467 kHz, it is about 150 us and 11 periods of the bandwidth of the filter, measured
 * from before the command. Counted from after it, as here, that leaves a margin.
 */
static uint32_t sx126x_gfsk_rssi_wait_us(uint32_t bandwidth)
{
	int i = sx126x_gfsk_find_bw(bandwidth);

	/* The configuration has been checked */
	__ASSERT_NO_MSG(i >= 0);

	return 150U + DIV_ROUND_UP(12U * USEC_PER_SEC, sx126x_gfsk_bw[i].bandwidth);
}

void sx126x_gfsk_wait_rssi(const struct device *dev)
{
	struct sx126x_data *data = dev->data;
	uint32_t elapsed;
	uint32_t wait;

	if (data->rssi_settled) {
		return;
	}

	wait = k_us_to_cyc_ceil32(sx126x_gfsk_rssi_wait_us(data->gfsk_config.bandwidth));
	elapsed = k_cycle_get_32() - data->rx_start_cyc;
	if (elapsed < wait) {
		k_busy_wait(k_cyc_to_us_ceil32(wait - elapsed));
	}

	data->rssi_settled = true;
}

/*
 * The first bytes of a packet are in: learn the length. Returns 1 when the packet is to be
 * dropped.
 */
static int sx126x_gfsk_rx_header(const struct device *dev)
{
	struct sx126x_data *data = dev->data;
	const struct lora_modem_config_gfsk *gfsk = &data->gfsk_config;
	struct sx126x_gfsk_xfer *xfer = &data->xfer;
	uint8_t *buf = data->common.rx_buf;
	/* Streamed, a packet can be longer than the driver holds */
	int max = (gfsk->rx_drain_cb != NULL) ? UINT16_MAX : LORA_RADIO_MAX_PAYLOAD_LEN;
	int total;
	int ret;

	ret = sx126x_hal_read_buffer(dev, xfer->last_ptr, buf, gfsk->packet_len_hdr);
	if (ret < 0) {
		return ret;
	}

	total = gfsk->packet_len_cb(dev, buf, gfsk->packet_len_hdr, gfsk->packet_len_user_data);
	if (total < (int)gfsk->packet_len_hdr || total > max) {
		LOG_DBG("Packet dropped by its header: %d", total);
		return 1;
	}

	xfer->total = total;
	xfer->done = gfsk->packet_len_hdr;
	xfer->last_ptr += gfsk->packet_len_hdr;
	xfer->state = SX126X_GFSK_RX_BODY;

	return 0;
}

/* Move the end of the ring on, unless the packet ends well before it */
static int sx126x_gfsk_rx_extend(const struct device *dev)
{
	struct sx126x_data *data = dev->data;
	struct sx126x_gfsk_xfer *xfer = &data->xfer;
	uint8_t room = (uint8_t)(xfer->match - xfer->last_ptr);

	if (xfer->total - xfer->done + SX126X_GFSK_MATCH_MARGIN <= room) {
		return 0;
	}

	return sx126x_gfsk_set_match(dev, (uint8_t)(xfer->last_ptr + SX126X_GFSK_AHEAD));
}

/*
 * Take bytes of the packet from the ring. The end of the ring only moves on once they are read:
 * when this comes too late, the radio then stops at the end it has, and the packet is lost.
 * Moved first, the radio would write over bytes not read yet, with nothing to tell.
 */
static int sx126x_gfsk_rx_drain(const struct device *dev, uint32_t avail)
{
	struct sx126x_data *data = dev->data;
	const struct lora_modem_config_gfsk *gfsk = &data->gfsk_config;
	struct sx126x_gfsk_xfer *xfer = &data->xfer;
	uint8_t *buf;
	uint32_t len;
	int ret;

	while (avail > 0U) {
		/* The first bytes are also for the receive callback */
		if (xfer->done < sizeof(data->common.rx_buf)) {
			buf = &data->common.rx_buf[xfer->done];
			len = MIN(avail, sizeof(data->common.rx_buf) - xfer->done);
		} else {
			buf = xfer->chunk;
			len = MIN(avail, sizeof(xfer->chunk));
		}

		ret = sx126x_hal_read_buffer(dev, xfer->last_ptr, buf, len);
		if (ret < 0) {
			return ret;
		}

		xfer->last_ptr += len;
		xfer->done += len;
		avail -= len;

		/* Not after the callback, whose time would add to the delay */
		if (avail == 0U && xfer->done < xfer->total) {
			ret = sx126x_gfsk_rx_extend(dev);
			if (ret < 0) {
				return ret;
			}
		}

		if (gfsk->rx_drain_cb != NULL) {
			gfsk->rx_drain_cb(dev, buf, len, gfsk->rx_drain_user_data);
		}
	}

	return 0;
}

static int sx126x_gfsk_rx_service(const struct device *dev, uint32_t status, uint32_t *irq)
{
	struct sx126x_data *data = dev->data;
	const struct lora_modem_config_gfsk *gfsk = &data->gfsk_config;
	struct sx126x_gfsk_xfer *xfer = &data->xfer;
	uint8_t hdr_len = gfsk->packet_len_hdr;
	bool header = false;
	/* The radio has got to the end of the ring, and looks for the next packet */
	bool ended = (status & SX126X_IRQ_RX_DONE) != 0U;
	uint32_t missing;
	uint32_t rest;
	uint32_t wait;
	uint8_t avail;
	uint8_t ptr;
	int ret;

	if (xfer->state != SX126X_GFSK_RX_SEARCH) {
		if (ended && (status & SX126X_IRQ_SYNC_WORD_VALID) != 0U) {
			/* The next packet comes in: the address is no longer this one's */
			LOG_DBG("RX overrun");
			return sx126x_gfsk_rx_start(dev);
		}
	} else {
		if ((status & (SX126X_IRQ_SYNC_WORD_VALID | SX126X_IRQ_RX_DONE)) == 0U) {
			return 0;
		}

		xfer->state = SX126X_GFSK_RX_HEADER;
		if (!ended) {
			sx126x_gfsk_wait_bytes(dev, hdr_len);
		}

		/*
		 * The radio only gives the signal strength of a packet it has ended itself. Read
		 * now, and not with the header: a short packet at a high rate is over by then.
		 */
		ret = sx126x_get_rssi_inst(dev, &xfer->rssi);
		if (ret < 0 || !ended) {
			return ret;
		}
	}

	ret = sx126x_hal_read_regs(dev, SX126X_REG_RX_ADDR_PTR, &ptr, sizeof(ptr));
	if (ret < 0) {
		return ret;
	}

	/* A packet ends with the address at the match, or 1 ahead of it, see above */
	if (ended && (uint8_t)(ptr - (uint8_t)xfer->match) > 1U) {
		/* Beyond the end of the ring: a later packet is written over this one */
		LOG_DBG("RX overrun");
		return sx126x_gfsk_rx_start(dev);
	}

	avail = (uint8_t)(ptr - xfer->last_ptr);

	if (xfer->state == SX126X_GFSK_RX_HEADER) {
		if (avail < hdr_len) {
			if (ended) {
				LOG_DBG("RX ended in the header");
				return sx126x_gfsk_rx_start(dev);
			}

			sx126x_gfsk_wait_bytes(dev, hdr_len - avail);
			return 0;
		}

		ret = sx126x_gfsk_rx_header(dev);
		if (ret != 0) {
			return (ret < 0) ? ret : sx126x_gfsk_rx_start(dev);
		}

		avail -= hdr_len;
		header = true;
	}

	missing = xfer->total - xfer->done;
	if (ended && avail < missing) {
		/*
		 * Debug level only: the radio is to receive again at once, and a log line takes
		 * longer than a packet leaves
		 */
		LOG_DBG("RX overrun");
		return sx126x_gfsk_rx_start(dev);
	}

	avail = MIN(avail, missing);
	rest = missing - avail;
	if (rest > 0U) {
		/*
		 * Counted from here, not from the end of the drain: a callback that takes its time
		 * would leave less of it to the next drain
		 */
		wait = rest;
		if (wait > SX126X_GFSK_LAST_STRETCH) {
			wait = MIN(wait - SX126X_GFSK_LAST_STRETCH, SX126X_GFSK_STRETCH);
		}

		sx126x_gfsk_wait_bytes(dev, wait);
	} else {
		/*
		 * The radio does not know that the packet is over. Stopped before the drain, which
		 * may take long, it does not write over what the ring still holds of the packet.
		 * What it has raised since the status was read is not the next operation's.
		 */
		data->common.irq_stale = true;
		ret = sx126x_ensure_standby(dev, SX126X_STANDBY_XOSC);
		if (ret < 0) {
			return ret;
		}
	}

	/* The first bytes too, only now: the callback may take long */
	if (header && gfsk->rx_drain_cb != NULL) {
		gfsk->rx_drain_cb(dev, data->common.rx_buf, hdr_len, gfsk->rx_drain_user_data);
	}

	ret = sx126x_gfsk_rx_drain(dev, avail);
	if (ret < 0) {
		return ret;
	}

	if (rest == 0U) {
		sx126x_gfsk_stop(dev);
		*irq |= SX126X_IRQ_RX_DONE;
	}

	return 0;
}

int sx126x_gfsk_service(const struct device *dev, uint32_t *irq)
{
	struct sx126x_data *data = dev->data;
	uint32_t status = *irq;

	/* The end of a packet is what the driver finds, not what the radio tells */
	*irq &= ~(SX126X_IRQ_TX_DONE | SX126X_IRQ_RX_DONE | SX126X_IRQ_SYNC_WORD_VALID);

	switch (data->xfer.state) {
	case SX126X_GFSK_TX:
		if ((status & SX126X_IRQ_TX_DONE) != 0U) {
			return sx126x_gfsk_tx_done(dev, irq);
		}

		return sx126x_gfsk_tx_service(dev);
	case SX126X_GFSK_RX_SEARCH:
	case SX126X_GFSK_RX_HEADER:
	case SX126X_GFSK_RX_BODY:
		return sx126x_gfsk_rx_service(dev, status, irq);
	default:
		return 0;
	}
}

int sx126x_gfsk_rx_read(const struct device *dev, uint8_t *buf, uint8_t size, int16_t *rssi,
			int8_t *snr)
{
	struct sx126x_data *data = dev->data;
	struct sx126x_gfsk_xfer *xfer = &data->xfer;
	int len = MIN(xfer->done, size);

	/* The packet was read into the buffer of the operation layer as it came in */
	if (buf != data->common.rx_buf) {
		memcpy(buf, data->common.rx_buf, len);
	}

	*rssi = xfer->rssi;
	/* GFSK estimates no signal-to-noise ratio */
	*snr = 0;

	LOG_DBG("RX done: %u bytes, RSSI=%d", xfer->done, *rssi);

	return len;
}

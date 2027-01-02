/*
 * Copyright (c) 2026 Espressif Systems (Shanghai) Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT ams_as5048

#include <string.h>
#include <zephyr/device.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/drivers/emul_sensor.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/drivers/spi_emul.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include "ams_as5048_emul.h"

LOG_MODULE_REGISTER(ams_as5048_emul, CONFIG_SENSOR_LOG_LEVEL);

#define AS5048_EMUL_FRAME_BYTES 2U
#define AS5048_EMUL_MAX_BYTES   8U
#define AS5048_EMUL_PARITY_BIT  BIT(15)
#define AS5048_EMUL_RWN_BIT     BIT(14)
#define AS5048_EMUL_EF_BIT      BIT(14)
#define AS5048_EMUL_DATA_MASK   GENMASK(13, 0)
#define AS5048_EMUL_REG_NOP     0x0000U
#define AS5048_EMUL_REG_CLEAR   0x0001U
#define AS5048_EMUL_REG_ANGLE   0x3FFFU
#define AS5048_EMUL_STEPS       16384
#define AS5048_EMUL_FULL_DEG    360
/* 2^9 covers 360 degrees */
#define AS5048_EMUL_SHIFT       9

struct as5048_emul_data {
	uint16_t angle;
	uint16_t errors;
	/* Reply shifted out in the next frame */
	uint16_t reply;
};

static uint16_t as5048_emul_frame(uint16_t value, bool error)
{
	uint16_t frame = value & AS5048_EMUL_DATA_MASK;

	if (error) {
		frame |= AS5048_EMUL_EF_BIT;
	}
	if (__builtin_parity(frame) != 0) {
		frame |= AS5048_EMUL_PARITY_BIT;
	}

	return frame;
}

static void as5048_emul_command(struct as5048_emul_data *data, uint16_t cmd)
{
	uint16_t addr = cmd & AS5048_EMUL_DATA_MASK;

	if (__builtin_parity(cmd) != 0) {
		data->errors |= AS5048_EMUL_ERROR_PARITY;
		data->reply = as5048_emul_frame(0U, true);
		return;
	}

	if ((cmd & AS5048_EMUL_RWN_BIT) == 0U) {
		if (addr != AS5048_EMUL_REG_NOP) {
			data->errors |= AS5048_EMUL_ERROR_COMMAND;
		}
		data->reply = as5048_emul_frame(0U, data->errors != 0U);
		return;
	}

	switch (addr) {
	case AS5048_EMUL_REG_NOP:
		data->reply = as5048_emul_frame(0U, data->errors != 0U);
		break;
	case AS5048_EMUL_REG_CLEAR:
		data->reply = as5048_emul_frame(data->errors, data->errors != 0U);
		data->errors = 0U;
		break;
	case AS5048_EMUL_REG_ANGLE:
		data->reply = as5048_emul_frame(data->angle, data->errors != 0U);
		break;
	default:
		data->errors |= AS5048_EMUL_ERROR_COMMAND;
		data->reply = as5048_emul_frame(0U, true);
		break;
	}
}

static size_t as5048_emul_set_len(const struct spi_buf_set *set)
{
	size_t len = 0U;

	for (size_t i = 0U; (set != NULL) && (i < set->count); i++) {
		len += set->buffers[i].len;
	}

	return len;
}

/* Converts between buffer order and wire order of words of word_size bits */
static void as5048_emul_swap_words(uint8_t *buf, size_t len, uint8_t word_size)
{
	if (word_size != 16U) {
		return;
	}

	for (size_t i = 0U; (i + 1U) < len; i += 2U) {
		uint16_t word;

		memcpy(&word, &buf[i], sizeof(word));
		sys_put_be16(word, &buf[i]);
	}
}

static int as5048_emul_io(const struct emul *target, const struct spi_config *config,
			  const struct spi_buf_set *tx_bufs, const struct spi_buf_set *rx_bufs)
{
	struct as5048_emul_data *data = target->data;
	uint8_t word_size = SPI_WORD_SIZE_GET(config->operation);
	bool mode1 = SPI_MODE_GET(config->operation) == SPI_MODE_CPHA;
	bool msb = (config->operation & SPI_TRANSFER_LSB) == 0U;
	size_t len = MAX(as5048_emul_set_len(tx_bufs), as5048_emul_set_len(rx_bufs));
	uint8_t in[AS5048_EMUL_MAX_BYTES] = {0};
	uint8_t out[AS5048_EMUL_MAX_BYTES] = {0};
	size_t pos = 0U;

	if ((word_size != 8U) && (word_size != 16U)) {
		LOG_ERR("Unsupported word size %u", word_size);
		return -ENOTSUP;
	}

	if ((len == 0U) || (len > AS5048_EMUL_MAX_BYTES)) {
		LOG_ERR("Unsupported transfer length %zu", len);
		return -EINVAL;
	}

	for (size_t i = 0U; (tx_bufs != NULL) && (i < tx_bufs->count); i++) {
		const struct spi_buf *buf = &tx_bufs->buffers[i];

		if (buf->buf != NULL) {
			memcpy(&in[pos], buf->buf, buf->len);
		}
		pos += buf->len;
	}
	as5048_emul_swap_words(in, len, word_size);

	/* Each frame under one CSn low period shifts the previous one out, as in a daisy chain */
	sys_put_be16(data->reply, out);
	memcpy(&out[AS5048_EMUL_FRAME_BYTES], in, len - MIN(len, AS5048_EMUL_FRAME_BYTES));

	if (!mode1 || !msb || ((len % AS5048_EMUL_FRAME_BYTES) != 0U)) {
		data->errors |= AS5048_EMUL_ERROR_FRAMING;
		data->reply = as5048_emul_frame(0U, true);
	} else {
		as5048_emul_command(data, sys_get_be16(&in[len - AS5048_EMUL_FRAME_BYTES]));
	}

	as5048_emul_swap_words(out, len, word_size);
	pos = 0U;
	for (size_t i = 0U; (rx_bufs != NULL) && (i < rx_bufs->count); i++) {
		const struct spi_buf *buf = &rx_bufs->buffers[i];

		if (buf->buf != NULL) {
			memcpy(buf->buf, &out[pos], buf->len);
		}
		pos += buf->len;
	}

	return 0;
}

void as5048_emul_set_angle(const struct emul *target, uint16_t angle)
{
	struct as5048_emul_data *data = target->data;

	data->angle = angle & AS5048_EMUL_DATA_MASK;
}

void as5048_emul_set_errors(const struct emul *target, uint16_t errors)
{
	struct as5048_emul_data *data = target->data;

	data->errors = errors;
}

uint16_t as5048_emul_get_errors(const struct emul *target)
{
	const struct as5048_emul_data *data = target->data;

	return data->errors;
}

static int as5048_emul_set_channel(const struct emul *target, struct sensor_chan_spec ch,
				   const q31_t *value, int8_t shift)
{
	struct as5048_emul_data *data = target->data;
	int64_t scaled;
	int64_t steps;

	if (ch.chan_type != SENSOR_CHAN_ROTATION) {
		return -ENOTSUP;
	}

	/* Degrees are (value << shift) / 2^31 */
	scaled = (int64_t)*value << shift;
	steps = DIV_ROUND_CLOSEST(scaled * AS5048_EMUL_STEPS, AS5048_EMUL_FULL_DEG * BIT64(31));
	if ((steps < 0) || (steps > AS5048_EMUL_DATA_MASK)) {
		return -ERANGE;
	}

	data->angle = (uint16_t)steps;

	return 0;
}

static int as5048_emul_get_sample_range(const struct emul *target, struct sensor_chan_spec ch,
					q31_t *lower, q31_t *upper, q31_t *epsilon, int8_t *shift)
{
	ARG_UNUSED(target);

	if ((lower == NULL) || (upper == NULL) || (epsilon == NULL) || (shift == NULL)) {
		return -EINVAL;
	}

	if (ch.chan_type != SENSOR_CHAN_ROTATION) {
		return -ENOTSUP;
	}

	/* One step is 360 / 16384 degrees */
	*shift = AS5048_EMUL_SHIFT;
	*epsilon = (q31_t)((AS5048_EMUL_FULL_DEG * BIT64(31 - AS5048_EMUL_SHIFT)) /
			   AS5048_EMUL_STEPS);
	*lower = 0;
	*upper = *epsilon * (q31_t)AS5048_EMUL_DATA_MASK;

	return 0;
}

static int as5048_emul_init(const struct emul *target, const struct device *parent)
{
	struct as5048_emul_data *data = target->data;

	ARG_UNUSED(parent);

	data->angle = 0U;
	data->errors = 0U;
	data->reply = as5048_emul_frame(0U, false);

	return 0;
}

static const struct spi_emul_api as5048_emul_api = {
	.io = as5048_emul_io,
};

static const struct emul_sensor_driver_api as5048_emul_backend_api = {
	.set_channel = as5048_emul_set_channel,
	.get_sample_range = as5048_emul_get_sample_range,
};

#define AS5048_EMUL(n)                                                                             \
	static struct as5048_emul_data as5048_emul_data_##n;                                       \
	EMUL_DT_INST_DEFINE(n, as5048_emul_init, &as5048_emul_data_##n, NULL, &as5048_emul_api,    \
			    &as5048_emul_backend_api)

DT_INST_FOREACH_STATUS_OKAY(AS5048_EMUL)

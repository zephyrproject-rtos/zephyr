/*
 * Copyright (c) 2025, Felipe Neves
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT ams_as5048

#include <errno.h>
#include <zephyr/device.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>

LOG_MODULE_REGISTER(ams_as5048, CONFIG_SENSOR_LOG_LEVEL);

#define AS5048_REG_CLEAR_ERROR  0x0001
#define AS5048_REG_ANGLE        0x3FFF
#define AS5048_READ_BIT         BIT(14)
#define AS5048_PARITY_BIT       BIT(15)
#define AS5048_DATA_MASK        GENMASK(13, 0)
#define AS5048_ERROR_BIT        BIT(14)
#define AS5048_MAX_STEPS        16384
#define AS5048_FULL_ANGLE_DEG   360
#define AS5048_MICRO_DEGREE     1000000
#define AS5048_LOCK_TIMEOUT     K_MSEC(100)

struct as5048_config {
	struct spi_dt_spec spi;
};

struct as5048_data {
	struct k_mutex lock;
	uint16_t angle_raw;
};

static uint16_t as5048_build_read_command(uint16_t reg)
{
	uint16_t cmd = reg & AS5048_DATA_MASK;

	cmd |= AS5048_READ_BIT;

	/* Even parity across bits 0..14 (read bit + address). */
	if (__builtin_parity(cmd)) {
		cmd |= AS5048_PARITY_BIT;
	}

	return cmd;
}

static int as5048_sample_fetch(const struct device *dev, enum sensor_channel chan)
{
	struct as5048_data *data = dev->data;
	const struct as5048_config *cfg = dev->config;
	uint16_t cmd;
	uint16_t nop;
	uint16_t resp;
	const struct spi_buf cmd_buf = {.buf = &cmd, .len = sizeof(cmd)};
	const struct spi_buf nop_buf = {.buf = &nop, .len = sizeof(nop)};
	const struct spi_buf resp_buf = {.buf = &resp, .len = sizeof(resp)};
	const struct spi_buf_set cmd_set = {.buffers = &cmd_buf, .count = 1};
	const struct spi_buf_set nop_set = {.buffers = &nop_buf, .count = 1};
	const struct spi_buf_set resp_set = {.buffers = &resp_buf, .count = 1};
	uint16_t raw;
	int ret;

	if ((chan != SENSOR_CHAN_ALL) && (chan != SENSOR_CHAN_ROTATION)) {
		return -ENOTSUP;
	}

	cmd = sys_cpu_to_be16(as5048_build_read_command(AS5048_REG_ANGLE));
	nop = sys_cpu_to_be16(0x0000);

	ret = k_mutex_lock(&data->lock, AS5048_LOCK_TIMEOUT);
	if (ret < 0) {
		LOG_ERR("lock timeout (%d)", ret);
		return ret;
	}

	/* Send the command and the NOP in separate frames, the reply comes in the second */
	ret = spi_write_dt(&cfg->spi, &cmd_set);
	if (ret < 0) {
		LOG_ERR("spi write failed (%d)", ret);
		goto out;
	}

	ret = spi_transceive_dt(&cfg->spi, &nop_set, &resp_set);
	if (ret < 0) {
		LOG_ERR("spi transceive failed (%d)", ret);
		goto out;
	}

	raw = sys_be16_to_cpu(resp);

	if (__builtin_parity(raw) != 0) {
		LOG_ERR("AS5048 reply parity error (0x%04x)", raw);
		ret = -EIO;
		goto out;
	}

	if ((raw & AS5048_ERROR_BIT) != 0U) {
		LOG_ERR("AS5048 reported error (0x%04x)", raw);
		cmd = sys_cpu_to_be16(as5048_build_read_command(AS5048_REG_CLEAR_ERROR));
		(void)spi_write_dt(&cfg->spi, &cmd_set);
		ret = -EIO;
		goto out;
	}

	data->angle_raw = raw & AS5048_DATA_MASK;

out:
	k_mutex_unlock(&data->lock);

	return ret;
}

static int as5048_channel_get(const struct device *dev,
				 enum sensor_channel chan,
				 struct sensor_value *val)
{
	struct as5048_data *data = dev->data;

	if (chan != SENSOR_CHAN_ROTATION) {
		return -ENOTSUP;
	}

	int32_t scaled = (int32_t)data->angle_raw * AS5048_FULL_ANGLE_DEG;

	val->val1 = scaled / AS5048_MAX_STEPS;
	val->val2 = (int32_t)(((int64_t)(scaled % AS5048_MAX_STEPS) * AS5048_MICRO_DEGREE) /
			      AS5048_MAX_STEPS);

	return 0;
}

static int as5048_init(const struct device *dev)
{
	const struct as5048_config *cfg = dev->config;
	struct as5048_data *data = dev->data;

	if (!spi_is_ready_dt(&cfg->spi)) {
		LOG_ERR_DEVICE_NOT_READY(cfg->spi.bus);
		return -ENODEV;
	}

	k_mutex_init(&data->lock);

	return 0;
}

static DEVICE_API(sensor, as5048_api) = {
	.sample_fetch = as5048_sample_fetch,
	.channel_get = as5048_channel_get,
};

#define AS5048_INIT(inst)                                                                          \
	static struct as5048_data as5048_data_##inst;                                              \
	static const struct as5048_config as5048_config_##inst = {                                 \
		.spi = SPI_DT_SPEC_INST_GET(inst,                                                  \
					    SPI_WORD_SET(8) | SPI_TRANSFER_MSB | SPI_MODE_CPHA),   \
	};                                                                                         \
	SENSOR_DEVICE_DT_INST_DEFINE(inst, as5048_init, NULL, &as5048_data_##inst,                 \
				     &as5048_config_##inst, POST_KERNEL,                           \
				     CONFIG_SENSOR_INIT_PRIORITY, &as5048_api);

DT_INST_FOREACH_STATUS_OKAY(AS5048_INIT)

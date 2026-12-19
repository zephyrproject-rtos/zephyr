/*
 * Copyright (c) 2026 Enbo Fan
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/util.h>

#include "mt6835.h"

LOG_MODULE_REGISTER(mt6835, CONFIG_SENSOR_LOG_LEVEL);

static const struct mt6835_chip_info mt6835_chip_info __maybe_unused = {
	.res_bits = 21U,
	.angle_shift = 3U,
	.power_up_ms = 64U,
};

static const struct mt6835_chip_info mt6826s_chip_info __maybe_unused = {
	.res_bits = 15U,
	.angle_shift = 9U,
	.power_up_ms = 3U,
};

static inline uint16_t mt6835_build_header(uint8_t cmd, uint16_t addr)
{
	return FIELD_PREP(MT6835_CMD_MASK, cmd) | FIELD_PREP(MT6835_ADDR_MASK, addr);
}

static int mt6835_reg_read(const struct device *dev, uint16_t addr, uint8_t *val)
{
	const struct mt6835_config *cfg = dev->config;
	uint8_t tx_buf[MT6835_REG_FRAME_LEN] = {0};
	uint8_t rx_buf[MT6835_REG_FRAME_LEN] = {0};
	const struct spi_buf tx = {
		.buf = tx_buf,
		.len = sizeof(tx_buf),
	};
	const struct spi_buf rx = {
		.buf = rx_buf,
		.len = sizeof(rx_buf),
	};
	const struct spi_buf_set tx_set = {
		.buffers = &tx,
		.count = 1,
	};
	const struct spi_buf_set rx_set = {
		.buffers = &rx,
		.count = 1,
	};
	int ret;

	sys_put_be16(mt6835_build_header(MT6835_CMD_READ, addr), tx_buf);

	ret = spi_transceive_dt(&cfg->spi, &tx_set, &rx_set);
	if (ret < 0) {
		LOG_ERR("SPI read reg 0x%03x failed (%d)", addr, ret);
		return ret;
	}

	*val = rx_buf[2];
	return 0;
}

static int mt6835_reg_write(const struct device *dev, uint16_t addr, uint8_t val)
{
	const struct mt6835_config *cfg = dev->config;
	uint8_t tx_buf[MT6835_REG_FRAME_LEN];
	const struct spi_buf tx = {
		.buf = tx_buf,
		.len = sizeof(tx_buf),
	};
	const struct spi_buf_set tx_set = {
		.buffers = &tx,
		.count = 1,
	};
	int ret;

	sys_put_be16(mt6835_build_header(MT6835_CMD_WRITE, addr), tx_buf);
	tx_buf[2] = val;

	ret = spi_write_dt(&cfg->spi, &tx_set);
	if (ret < 0) {
		LOG_ERR("SPI write reg 0x%03x failed (%d)", addr, ret);
		return ret;
	}

	return 0;
}

static int mt6835_reg_update(const struct device *dev, uint16_t addr, uint8_t mask, uint8_t val)
{
	uint8_t old_val;
	uint8_t new_val;
	int ret;

	ret = mt6835_reg_read(dev, addr, &old_val);
	if (ret < 0) {
		return ret;
	}

	new_val = (old_val & ~mask) | (val & mask);
	if (new_val == old_val) {
		return 0;
	}

	return mt6835_reg_write(dev, addr, new_val);
}

static int mt6835_sample_fetch(const struct device *dev, enum sensor_channel chan)
{
	const struct mt6835_config *cfg = dev->config;
	struct mt6835_data *data = dev->data;
	uint8_t tx_buf[MT6835_BURST_FRAME_LEN] = {0};
	uint8_t rx_buf[MT6835_BURST_FRAME_LEN] = {0};
	const struct spi_buf tx = {
		.buf = tx_buf,
		.len = sizeof(tx_buf),
	};
	const struct spi_buf rx = {
		.buf = rx_buf,
		.len = sizeof(rx_buf),
	};
	const struct spi_buf_set tx_set = {
		.buffers = &tx,
		.count = 1,
	};
	const struct spi_buf_set rx_set = {
		.buffers = &rx,
		.count = 1,
	};
	uint32_t frame24;
	uint8_t status;
	int ret;

	if ((chan != SENSOR_CHAN_ALL) && (chan != SENSOR_CHAN_ROTATION)) {
		return -ENOTSUP;
	}

	sys_put_be16(mt6835_build_header(MT6835_CMD_BURST_READ, MT6835_REG_ANGLE_MSB), tx_buf);

	ret = spi_transceive_dt(&cfg->spi, &tx_set, &rx_set);
	if (ret < 0) {
		LOG_ERR("SPI burst read failed (%d)", ret);
		return ret;
	}

	if (IS_ENABLED(CONFIG_MT6835_CRC_CHECK)) {
		uint8_t expected = crc8(&rx_buf[2], MT6835_BURST_DATA_LEN, MT6835_CRC8_POLY,
					MT6835_CRC8_INIT, false);

		if (expected != rx_buf[5]) {
			LOG_ERR("CRC-8 mismatch: got 0x%02x, expected 0x%02x", rx_buf[5], expected);
			return -EIO;
		}
	}

	frame24 = sys_get_be24(&rx_buf[2]);
	status = frame24 & MT6835_STATUS_MASK;

	if ((status & MT6835_STATUS_UNDERVOLTAGE) != 0U) {
		LOG_WRN("Under-voltage warning (status=0x%02x)", status);
		data->status = status;
		return -EIO;
	}

	if ((status & MT6835_STATUS_WEAK_MAG) != 0U) {
		LOG_WRN("Weak magnetic field warning (status=0x%02x)", status);
		data->status = status;
		return -EIO;
	}

	if ((status & MT6835_STATUS_OVERSPEED) != 0U) {
		LOG_WRN("Rotation overspeed warning (status=0x%02x)", status);
	}

	data->angle_raw = frame24 >> cfg->chip->angle_shift;
	data->status = status;

	return 0;
}

static int mt6835_channel_get(const struct device *dev, enum sensor_channel chan,
			      struct sensor_value *val)
{
	const struct mt6835_config *cfg = dev->config;
	const struct mt6835_data *data = dev->data;
	uint32_t micro_deg;

	__ASSERT_NO_MSG(val != NULL);

	if (chan != SENSOR_CHAN_ROTATION) {
		return -ENOTSUP;
	}

	micro_deg = (uint32_t)(((uint64_t)data->angle_raw * MT6835_FULL_CIRCLE_UDEG) >>
			       cfg->chip->res_bits);

	val->val1 = micro_deg / MT6835_UDEG_PER_DEG;
	val->val2 = micro_deg % MT6835_UDEG_PER_DEG;

	return 0;
}

static int mt6835_attr_set(const struct device *dev, enum sensor_channel chan,
			   enum sensor_attribute attr, const struct sensor_value *val)
{
	uint64_t micro_deg;
	uint16_t zero_pos;
	int ret;

	__ASSERT_NO_MSG(val != NULL);

	if (chan != SENSOR_CHAN_ROTATION) {
		return -ENOTSUP;
	}

	if (attr != SENSOR_ATTR_OFFSET) {
		return -ENOTSUP;
	}

	if ((val->val1 < 0) || (val->val1 >= (int32_t)MT6835_FULL_CIRCLE_DEG) || (val->val2 < 0) ||
	    (val->val2 >= (int32_t)MT6835_UDEG_PER_DEG)) {
		return -EINVAL;
	}

	micro_deg = ((uint64_t)val->val1 * MT6835_UDEG_PER_DEG) + (uint64_t)val->val2;
	zero_pos =
		(uint16_t)(((micro_deg * MT6835_ZERO_POS_STEPS) + (MT6835_FULL_CIRCLE_UDEG / 2U)) /
			   MT6835_FULL_CIRCLE_UDEG);
	zero_pos &= (MT6835_ZERO_POS_STEPS - 1U);

	ret = mt6835_reg_write(dev, MT6835_REG_ZERO_POS_MSB, (uint8_t)(zero_pos >> 4));
	if (ret < 0) {
		return ret;
	}

	return mt6835_reg_update(dev, MT6835_REG_ZERO_POS_LSB, MT6835_ZERO_POS_LSB_MASK,
				 FIELD_PREP(MT6835_ZERO_POS_LSB_MASK, zero_pos & 0x0FU));
}

static int mt6835_attr_get(const struct device *dev, enum sensor_channel chan,
			   enum sensor_attribute attr, struct sensor_value *val)
{
	uint8_t msb;
	uint8_t lsb;
	uint16_t zero_pos;
	uint32_t micro_deg;
	int ret;

	__ASSERT_NO_MSG(val != NULL);

	if (chan != SENSOR_CHAN_ROTATION) {
		return -ENOTSUP;
	}

	if (attr != SENSOR_ATTR_OFFSET) {
		return -ENOTSUP;
	}

	ret = mt6835_reg_read(dev, MT6835_REG_ZERO_POS_MSB, &msb);
	if (ret < 0) {
		return ret;
	}

	ret = mt6835_reg_read(dev, MT6835_REG_ZERO_POS_LSB, &lsb);
	if (ret < 0) {
		return ret;
	}

	zero_pos = ((uint16_t)msb << 4) | FIELD_GET(MT6835_ZERO_POS_LSB_MASK, lsb);
	micro_deg =
		(uint32_t)(((uint64_t)zero_pos * MT6835_FULL_CIRCLE_UDEG) >> MT6835_ZERO_POS_BITS);

	val->val1 = micro_deg / MT6835_UDEG_PER_DEG;
	val->val2 = micro_deg % MT6835_UDEG_PER_DEG;

	return 0;
}

static int mt6835_init(const struct device *dev)
{
	const struct mt6835_config *cfg = dev->config;
	int64_t uptime;
	int ret;

	if (!spi_is_ready_dt(&cfg->spi)) {
		LOG_ERR_DEVICE_NOT_READY(cfg->spi.bus);
		return -ENODEV;
	}

	/* Ensure the encoder has finished power-on EEPROM loading before SPI access */
	uptime = k_uptime_get();
	if (uptime < cfg->chip->power_up_ms) {
		k_msleep((int32_t)(cfg->chip->power_up_ms - uptime));
	}

	if (cfg->has_rot_dir || cfg->has_hyst) {
		uint8_t mask = 0U;
		uint8_t val = 0U;

		if (cfg->has_rot_dir) {
			mask |= MT6835_ROT_DIR_MASK;
			val |= FIELD_PREP(MT6835_ROT_DIR_MASK, cfg->rot_dir);
		}
		if (cfg->has_hyst) {
			mask |= MT6835_HYST_MASK;
			val |= FIELD_PREP(MT6835_HYST_MASK, cfg->hyst);
		}

		ret = mt6835_reg_update(dev, MT6835_REG_ROT_HYST, mask, val);
		if (ret < 0) {
			return ret;
		}
	}

	if (cfg->has_bw) {
		ret = mt6835_reg_update(dev, MT6835_REG_BW, MT6835_BW_MASK,
					FIELD_PREP(MT6835_BW_MASK, cfg->bw));
		if (ret < 0) {
			return ret;
		}
	}

	return 0;
}

static DEVICE_API(sensor, mt6835_driver_api) = {
	.sample_fetch = mt6835_sample_fetch,
	.channel_get = mt6835_channel_get,
	.attr_set = mt6835_attr_set,
	.attr_get = mt6835_attr_get,
};

#define MT6835_SPI_OP                                                                              \
	(SPI_OP_MODE_CONTROLLER | SPI_WORD_SET(8) | SPI_TRANSFER_MSB | SPI_MODE_CPOL |             \
	 SPI_MODE_CPHA)

#define MT6835_DEFINE(inst, partno, chip_ptr)                                                      \
	static struct mt6835_data mt6835_data_##partno##_##inst;                                   \
	static const struct mt6835_config mt6835_config_##partno##_##inst = {                      \
		.spi = SPI_DT_SPEC_INST_GET(inst, MT6835_SPI_OP),                                  \
		.chip = (chip_ptr),                                                                \
		.has_rot_dir = DT_INST_NODE_HAS_PROP(inst, rotation_direction),                    \
		.rot_dir = DT_INST_ENUM_IDX_OR(inst, rotation_direction, 0),                       \
		.has_hyst = DT_INST_NODE_HAS_PROP(inst, hysteresis),                               \
		.hyst = DT_INST_PROP_OR(inst, hysteresis, 0),                                      \
		.has_bw = DT_INST_NODE_HAS_PROP(inst, bandwidth),                                  \
		.bw = DT_INST_PROP_OR(inst, bandwidth, 0),                                         \
	};                                                                                         \
	SENSOR_DEVICE_DT_INST_DEFINE(inst, mt6835_init, NULL, &mt6835_data_##partno##_##inst,      \
				     &mt6835_config_##partno##_##inst, POST_KERNEL,                \
				     CONFIG_SENSOR_INIT_PRIORITY, &mt6835_driver_api);

#define DT_DRV_COMPAT magntek_mt6835
DT_INST_FOREACH_STATUS_OKAY_VARGS(MT6835_DEFINE, mt6835, &mt6835_chip_info)

#undef DT_DRV_COMPAT
#define DT_DRV_COMPAT magntek_mt6826s
DT_INST_FOREACH_STATUS_OKAY_VARGS(MT6835_DEFINE, mt6826s, &mt6826s_chip_info)

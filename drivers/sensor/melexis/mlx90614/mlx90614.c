/*
 * Driver for the Melexis MLX90614 infrared thermometer (GY-906)
 *
 * Copyright (c) 2026 Florian Schuele
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT melexis_mlx90614

#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/drivers/sensor/mlx90614.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(mlx90614, CONFIG_SENSOR_LOG_LEVEL);

/* SMBus command opcodes: the 5 LSBs select the memory cell */
#define MLX90614_CMD_RAM(addr)    (0x00 | ((addr) & 0x1f))
#define MLX90614_CMD_EEPROM(addr) (0x20 | ((addr) & 0x1f))

/* RAM cells */
#define MLX90614_RAM_TA    0x06
#define MLX90614_RAM_TOBJ1 0x07
#define MLX90614_RAM_TOBJ2 0x08

/* EEPROM cells */
#define MLX90614_EEPROM_ID0 0x1c

/* MSb of a linearized temperature is an error flag */
#define MLX90614_TEMP_ERROR BIT(15)

/* One LSb of a linearized temperature is 0.02 K */
#define MLX90614_MICRO_KELVIN_PER_LSB 20000
#define MLX90614_ZERO_CELSIUS_MICRO_K 273150000

/* Time from power-on reset until the first results are in RAM */
#define MLX90614_POR_VALID_MS 250

struct mlx90614_config {
	struct i2c_dt_spec i2c;
	bool dual_zone;
};

struct mlx90614_data {
	uint16_t ta;
	uint16_t tobj1;
	uint16_t tobj2;
};

/*
 * SMBus "read word": command byte, repeated start, then LSB, MSB and PEC.
 * The PEC is a CRC-8 (x^8 + x^2 + x + 1) over every byte on the wire,
 * including both address bytes.
 */
static int mlx90614_read_word(const struct device *dev, uint8_t cmd, uint16_t *val)
{
	const struct mlx90614_config *cfg = dev->config;
	uint8_t rx[3];
	uint8_t frame[5];
	int ret;

	ret = i2c_write_read_dt(&cfg->i2c, &cmd, sizeof(cmd), rx, sizeof(rx));
	if (ret < 0) {
		LOG_DBG("Read of command 0x%02x failed: %d", cmd, ret);
		return ret;
	}

	frame[0] = (uint8_t)(cfg->i2c.addr << 1);
	frame[1] = cmd;
	frame[2] = (uint8_t)((cfg->i2c.addr << 1) | 1);
	frame[3] = rx[0];
	frame[4] = rx[1];

	if (crc8_ccitt(0, frame, sizeof(frame)) != rx[2]) {
		LOG_DBG("PEC mismatch on command 0x%02x", cmd);
		return -EIO;
	}

	*val = sys_get_le16(rx);

	return 0;
}

static int mlx90614_read_temp(const struct device *dev, uint8_t ram_addr, uint16_t *raw)
{
	uint16_t val;
	int ret;

	ret = mlx90614_read_word(dev, MLX90614_CMD_RAM(ram_addr), &val);
	if (ret < 0) {
		return ret;
	}

	if ((val & MLX90614_TEMP_ERROR) != 0) {
		LOG_DBG("Error flag set in RAM cell 0x%02x (0x%04x)", ram_addr, val);
		return -EIO;
	}

	*raw = val;

	return 0;
}

static int mlx90614_sample_fetch(const struct device *dev, enum sensor_channel chan)
{
	const struct mlx90614_config *cfg = dev->config;
	struct mlx90614_data *data = dev->data;
	bool all = (chan == SENSOR_CHAN_ALL);
	int ret;

	switch ((int)chan) {
	case SENSOR_CHAN_ALL:
	case SENSOR_CHAN_DIE_TEMP:
	case SENSOR_CHAN_AMBIENT_TEMP:
		break;
	case SENSOR_CHAN_MLX90614_OBJECT_TEMP_2:
		if (!cfg->dual_zone) {
			return -ENOTSUP;
		}
		break;
	default:
		return -ENOTSUP;
	}

	if (all || chan == SENSOR_CHAN_DIE_TEMP) {
		ret = mlx90614_read_temp(dev, MLX90614_RAM_TA, &data->ta);
		if (ret < 0) {
			return ret;
		}
	}

	if (all || chan == SENSOR_CHAN_AMBIENT_TEMP) {
		ret = mlx90614_read_temp(dev, MLX90614_RAM_TOBJ1, &data->tobj1);
		if (ret < 0) {
			return ret;
		}
	}

	if ((all && cfg->dual_zone) || (int)chan == SENSOR_CHAN_MLX90614_OBJECT_TEMP_2) {
		ret = mlx90614_read_temp(dev, MLX90614_RAM_TOBJ2, &data->tobj2);
		if (ret < 0) {
			return ret;
		}
	}

	return 0;
}

static void mlx90614_convert(uint16_t raw, struct sensor_value *val)
{
	/* Largest valid raw value is 0x7fff, so this cannot overflow */
	int32_t micro_c =
		(int32_t)raw * MLX90614_MICRO_KELVIN_PER_LSB - MLX90614_ZERO_CELSIUS_MICRO_K;

	val->val1 = micro_c / 1000000;
	val->val2 = micro_c % 1000000;
}

static int mlx90614_channel_get(const struct device *dev, enum sensor_channel chan,
				struct sensor_value *val)
{
	const struct mlx90614_config *cfg = dev->config;
	const struct mlx90614_data *data = dev->data;

	switch ((int)chan) {
	case SENSOR_CHAN_DIE_TEMP:
		mlx90614_convert(data->ta, val);
		break;
	case SENSOR_CHAN_AMBIENT_TEMP:
		mlx90614_convert(data->tobj1, val);
		break;
	case SENSOR_CHAN_MLX90614_OBJECT_TEMP_2:
		if (!cfg->dual_zone) {
			return -ENOTSUP;
		}
		mlx90614_convert(data->tobj2, val);
		break;
	default:
		return -ENOTSUP;
	}

	return 0;
}

static DEVICE_API(sensor, mlx90614_api) = {
	.sample_fetch = mlx90614_sample_fetch,
	.channel_get = mlx90614_channel_get,
};

static int mlx90614_init(const struct device *dev)
{
	const struct mlx90614_config *cfg = dev->config;
	int64_t por_remaining;
	uint16_t id;
	int ret;

	if (!i2c_is_ready_dt(&cfg->i2c)) {
		LOG_ERR("I2C bus %s not ready", cfg->i2c.bus->name);
		return -ENODEV;
	}

	/*
	 * The sensor is assumed to be powered together with the MCU: make
	 * sure its power-on routine has finished before talking to it.
	 */
	por_remaining = MLX90614_POR_VALID_MS - k_uptime_get();
	if (por_remaining > 0) {
		k_msleep((int32_t)por_remaining);
	}

	/* Probe: any EEPROM read with a valid PEC proves the part is there */
	ret = mlx90614_read_word(dev, MLX90614_CMD_EEPROM(MLX90614_EEPROM_ID0), &id);
	if (ret < 0) {
		LOG_ERR("No response from sensor at 0x%02x: %d", cfg->i2c.addr, ret);
		return ret;
	}

	LOG_DBG("ID word 0: 0x%04x", id);

	return 0;
}

#define MLX90614_DEFINE(inst)                                                                      \
	static struct mlx90614_data mlx90614_data_##inst;                                          \
                                                                                                   \
	static const struct mlx90614_config mlx90614_config_##inst = {                             \
		.i2c = I2C_DT_SPEC_INST_GET(inst),                                                 \
		.dual_zone = DT_INST_PROP(inst, dual_zone),                                        \
	};                                                                                         \
                                                                                                   \
	SENSOR_DEVICE_DT_INST_DEFINE(inst, mlx90614_init, NULL, &mlx90614_data_##inst,             \
				     &mlx90614_config_##inst, POST_KERNEL,                         \
				     CONFIG_SENSOR_INIT_PRIORITY, &mlx90614_api);

DT_INST_FOREACH_STATUS_OKAY(MLX90614_DEFINE)

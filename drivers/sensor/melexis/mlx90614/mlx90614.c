/*
 * Driver for the Melexis MLX90614 infrared thermometer (GY-906)
 *
 * Copyright (c) 2026 Florian Schuele
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/util.h>

#include "mlx90614.h"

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

/* Time from power-on reset until the first results are in RAM */
#define MLX90614_POR_VALID_MS 250

static const uint8_t mlx90614_cell_ram[MLX90614_CELL_COUNT] = {
	[MLX90614_CELL_TA] = MLX90614_RAM_TA,
	[MLX90614_CELL_TOBJ1] = MLX90614_RAM_TOBJ1,
	[MLX90614_CELL_TOBJ2] = MLX90614_RAM_TOBJ2,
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

/* Bitmask of the cells that back a channel, 0 if the device does not support it */
uint8_t mlx90614_chan_cells(const struct device *dev, uint16_t chan_type)
{
	const struct mlx90614_config *cfg = dev->config;
	uint8_t available = BIT(MLX90614_CELL_TA) | BIT(MLX90614_CELL_TOBJ1);
	int cell;

	if (cfg->dual_zone) {
		available |= BIT(MLX90614_CELL_TOBJ2);
	}

	if (chan_type == SENSOR_CHAN_ALL) {
		return available;
	}

	cell = mlx90614_chan_to_cell(chan_type);
	if (cell < 0) {
		return 0;
	}

	return available & BIT(cell);
}

/* Read the cells in a bitmask, in the order of their RAM addresses */
int mlx90614_read_cells(const struct device *dev, uint8_t cells, uint16_t raw[MLX90614_CELL_COUNT])
{
	int ret;

	for (int cell = 0; cell < MLX90614_CELL_COUNT; cell++) {
		if ((cells & BIT(cell)) == 0) {
			continue;
		}

		ret = mlx90614_read_temp(dev, mlx90614_cell_ram[cell], &raw[cell]);
		if (ret < 0) {
			return ret;
		}
	}

	return 0;
}

static int mlx90614_sample_fetch(const struct device *dev, enum sensor_channel chan)
{
	struct mlx90614_data *data = dev->data;
	uint8_t cells = mlx90614_chan_cells(dev, chan);

	if (cells == 0) {
		return -ENOTSUP;
	}

	return mlx90614_read_cells(dev, cells, data->raw);
}

static int mlx90614_channel_get(const struct device *dev, enum sensor_channel chan,
				struct sensor_value *val)
{
	const struct mlx90614_data *data = dev->data;
	int32_t micro_c;

	if (chan == SENSOR_CHAN_ALL || mlx90614_chan_cells(dev, chan) == 0) {
		return -ENOTSUP;
	}

	micro_c = mlx90614_raw_to_micro_celsius(data->raw[mlx90614_chan_to_cell(chan)]);

	val->val1 = micro_c / 1000000;
	val->val2 = micro_c % 1000000;

	return 0;
}

static DEVICE_API(sensor, mlx90614_api) = {
	.sample_fetch = mlx90614_sample_fetch,
	.channel_get = mlx90614_channel_get,
#ifdef CONFIG_SENSOR_ASYNC_API
	.submit = mlx90614_submit,
	.get_decoder = mlx90614_get_decoder,
#endif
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

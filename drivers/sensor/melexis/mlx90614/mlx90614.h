/*
 * Copyright (c) 2026 Florian Schuele
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_SENSOR_MELEXIS_MLX90614_MLX90614_H_
#define ZEPHYR_DRIVERS_SENSOR_MELEXIS_MLX90614_MLX90614_H_

#define DT_DRV_COMPAT melexis_mlx90614

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/drivers/sensor/mlx90614.h>

/* One LSb of a linearized temperature is 0.02 K */
#define MLX90614_MICRO_KELVIN_PER_LSB 20000
#define MLX90614_ZERO_CELSIUS_MICRO_K 273150000

/* Decoded temperatures are q31 values in the range of +/- 2^shift degrees Celsius */
#define MLX90614_TEMP_SHIFT 9

/* Temperature RAM cells, in the order of their RAM addresses */
enum mlx90614_cell {
	MLX90614_CELL_TA,
	MLX90614_CELL_TOBJ1,
	MLX90614_CELL_TOBJ2,
	MLX90614_CELL_COUNT,
};

struct mlx90614_config {
	struct i2c_dt_spec i2c;
	bool dual_zone;
};

struct mlx90614_data {
	uint16_t raw[MLX90614_CELL_COUNT];
};

/**
 * Encoded sample produced by the read and decode API: the raw cell values,
 * which are valid where the corresponding bit in @c cells is set.
 */
struct mlx90614_encoded_data {
	uint64_t timestamp;
	uint16_t raw[MLX90614_CELL_COUNT];
	uint8_t cells;
};

/* Temperature cell that backs a single channel, or -ENOTSUP */
static inline int mlx90614_chan_to_cell(uint16_t chan_type)
{
	switch (chan_type) {
	case SENSOR_CHAN_DIE_TEMP:
		return MLX90614_CELL_TA;
	case SENSOR_CHAN_AMBIENT_TEMP:
		return MLX90614_CELL_TOBJ1;
	case SENSOR_CHAN_MLX90614_OBJECT_TEMP_2:
		return MLX90614_CELL_TOBJ2;
	default:
		return -ENOTSUP;
	}
}

/* Largest valid raw value is 0x7fff, so this cannot overflow */
static inline int32_t mlx90614_raw_to_micro_celsius(uint16_t raw)
{
	return (int32_t)raw * MLX90614_MICRO_KELVIN_PER_LSB - MLX90614_ZERO_CELSIUS_MICRO_K;
}

uint8_t mlx90614_chan_cells(const struct device *dev, uint16_t chan_type);
int mlx90614_read_cells(const struct device *dev, uint8_t cells, uint16_t raw[MLX90614_CELL_COUNT]);

#ifdef CONFIG_SENSOR_ASYNC_API
void mlx90614_submit(const struct device *dev, struct rtio_iodev_sqe *iodev_sqe);
int mlx90614_get_decoder(const struct device *dev, const struct sensor_decoder_api **decoder);
#endif

#endif /* ZEPHYR_DRIVERS_SENSOR_MELEXIS_MLX90614_MLX90614_H_ */

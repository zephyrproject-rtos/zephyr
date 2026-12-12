/*
 * Copyright (c) 2025 Croxel, Inc.
 * Copyright (c) 2025 CogniPilot Foundation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_SENSOR_ICM4268X_ICM4268X_BUS_H_
#define ZEPHYR_DRIVERS_SENSOR_ICM4268X_ICM4268X_BUS_H_

#include <zephyr/kernel.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/rtio/rtio.h>

/** Bus the device is attached to */
union icm4268x_bus_cfg {
	struct spi_dt_spec spi;
	struct i2c_dt_spec i2c;
};

/** Register access functions of one bus type */
struct icm4268x_bus_io {
	/** Check that the bus is ready */
	bool (*is_ready)(const union icm4268x_bus_cfg *bus);
	/** Read @p len bytes starting at register @p reg */
	int (*read)(const union icm4268x_bus_cfg *bus, uint16_t reg, uint8_t *data, size_t len);
	/** Write one byte to register @p reg */
	int (*write)(const union icm4268x_bus_cfg *bus, uint16_t reg, uint8_t data);
	/** Configure the serial interface after a soft reset, may be NULL */
	int (*setup)(const union icm4268x_bus_cfg *bus);
};

extern const struct icm4268x_bus_io icm4268x_bus_io_spi;
extern const struct icm4268x_bus_io icm4268x_bus_io_i2c;

struct icm4268x_bus {
	struct {
		struct rtio *ctx;
		struct rtio_iodev *iodev;
	} rtio;
};

int icm4268x_prep_reg_read_rtio_async(const struct icm4268x_bus *bus, uint8_t reg, uint8_t *buf,
				      size_t size, struct rtio_sqe **out);

int icm4268x_prep_reg_write_rtio_async(const struct icm4268x_bus *bus, uint8_t reg,
				       const uint8_t *buf, size_t size, struct rtio_sqe **out);

int icm4268x_reg_read_rtio(const struct icm4268x_bus *bus, uint8_t start, uint8_t *buf, int size);

int icm4268x_reg_write_rtio(const struct icm4268x_bus *bus, uint8_t reg, const uint8_t *buf,
			    int size);

#endif /* ZEPHYR_DRIVERS_SENSOR_ICM4268X_ICM4268X_BUS_H_ */

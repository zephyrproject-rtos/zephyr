/*
 * Copyright (c) 2022 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/sys/util.h>
#include "icm4268x_bus.h"
#include "icm4268x_reg.h"

static inline int spi_write_register(const struct spi_dt_spec *bus, uint8_t reg, uint8_t data)
{
	const struct spi_buf buf[2] = {
		{
			.buf = &reg,
			.len = 1,
		},
		{
			.buf = &data,
			.len = 1,
		}
	};

	const struct spi_buf_set tx = {
		.buffers = buf,
		.count = 2,
	};

	return spi_write_dt(bus, &tx);
}

static inline int spi_read_register(const struct spi_dt_spec *bus, uint8_t reg, uint8_t *data,
				    size_t len)
{
	uint8_t tx_buffer = REG_SPI_READ_BIT | reg;

	const struct spi_buf tx_buf = {
		.buf = &tx_buffer,
		.len = 1,
	};

	const struct spi_buf_set tx = {
		.buffers = &tx_buf,
		.count = 1,
	};

	struct spi_buf rx_buf[2] = {
		{
			.buf = NULL,
			.len = 1,
		},
		{
			.buf = data,
			.len = len,
		}
	};

	const struct spi_buf_set rx = {
		.buffers = rx_buf,
		.count = 2,
	};

	return spi_transceive_dt(bus, &tx, &rx);
}

static bool icm4268x_spi_is_ready(const union icm4268x_bus_cfg *bus)
{
	return spi_is_ready_dt(&bus->spi);
}

static int icm4268x_spi_read(const union icm4268x_bus_cfg *bus, uint16_t reg, uint8_t *data,
			     size_t len)
{
	uint8_t address = FIELD_GET(REG_ADDRESS_MASK, reg);

	return spi_read_register(&bus->spi, address, data, len);
}

static int icm4268x_spi_write(const union icm4268x_bus_cfg *bus, uint16_t reg, uint8_t data)
{
	uint8_t address = FIELD_GET(REG_ADDRESS_MASK, reg);

	return spi_write_register(&bus->spi, address, data);
}

const struct icm4268x_bus_io icm4268x_bus_io_spi = {
	.is_ready = icm4268x_spi_is_ready,
	.read = icm4268x_spi_read,
	.write = icm4268x_spi_write,
};

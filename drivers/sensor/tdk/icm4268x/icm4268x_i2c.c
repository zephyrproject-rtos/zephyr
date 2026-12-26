/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/sys/util.h>
#include "icm4268x_bus.h"
#include "icm4268x_reg.h"

static bool icm4268x_i2c_is_ready(const union icm4268x_bus_cfg *bus)
{
	return i2c_is_ready_dt(&bus->i2c);
}

static int icm4268x_i2c_read(const union icm4268x_bus_cfg *bus, uint16_t reg, uint8_t *data,
			     size_t len)
{
	uint8_t address = FIELD_GET(REG_ADDRESS_MASK, reg);

	return i2c_burst_read_dt(&bus->i2c, address, data, len);
}

static int icm4268x_i2c_write(const union icm4268x_bus_cfg *bus, uint16_t reg, uint8_t data)
{
	uint8_t address = FIELD_GET(REG_ADDRESS_MASK, reg);

	return i2c_reg_write_byte_dt(&bus->i2c, address, data);
}

/* Disable the SPI interface so that a floating chip select does not corrupt I2C transfers */
static int icm4268x_i2c_setup(const union icm4268x_bus_cfg *bus)
{
	return i2c_reg_update_byte_dt(&bus->i2c, FIELD_GET(REG_ADDRESS_MASK, REG_INTF_CONFIG0),
				      MASK_UI_SIFS_CFG,
				      FIELD_PREP(MASK_UI_SIFS_CFG, BIT_UI_SIFS_CFG_DISABLE_SPI));
}

const struct icm4268x_bus_io icm4268x_bus_io_i2c = {
	.is_ready = icm4268x_i2c_is_ready,
	.read = icm4268x_i2c_read,
	.write = icm4268x_i2c_write,
	.setup = icm4268x_i2c_setup,
};

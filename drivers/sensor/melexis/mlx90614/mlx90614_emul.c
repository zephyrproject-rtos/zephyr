/*
 * Minimal I2C emulator of the MLX90614 for the driver tests
 *
 * Copyright (c) 2026 Florian Schuele
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT melexis_mlx90614

#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/i2c_emul.h>

#include "mlx90614_emul.h"

struct mlx90614_emul_data {
	uint16_t ram[32];
	uint16_t eeprom[32];
	bool corrupt_pec;
};

struct mlx90614_emul_cfg {
	uint16_t addr;
};

uint8_t mlx90614_emul_pec(const uint8_t *buf, size_t len)
{
	uint8_t crc = 0;

	for (size_t i = 0; i < len; i++) {
		crc ^= buf[i];
		for (int bit = 0; bit < 8; bit++) {
			crc = (crc & 0x80) ? (uint8_t)((crc << 1) ^ 0x07) : (uint8_t)(crc << 1);
		}
	}

	return crc;
}

void mlx90614_emul_set_ram(const struct emul *target, uint8_t addr, uint16_t val)
{
	struct mlx90614_emul_data *data = target->data;

	data->ram[addr & 0x1f] = val;
}

void mlx90614_emul_corrupt_pec(const struct emul *target, bool corrupt)
{
	struct mlx90614_emul_data *data = target->data;

	data->corrupt_pec = corrupt;
}

static int mlx90614_emul_transfer(const struct emul *target, struct i2c_msg *msgs, int num_msgs,
				  int addr)
{
	struct mlx90614_emul_data *data = target->data;
	uint8_t frame[5];
	uint16_t word;
	uint8_t cmd;

	/* Only "read word" is emulated: 1 command byte, then 3 bytes back */
	if (num_msgs != 2 || (msgs[0].flags & I2C_MSG_READ) || msgs[0].len != 1 ||
	    !(msgs[1].flags & I2C_MSG_READ) || msgs[1].len != 3) {
		return -EIO;
	}

	cmd = msgs[0].buf[0];
	if ((cmd & 0xe0) == 0x00) {
		word = data->ram[cmd & 0x1f];
	} else if ((cmd & 0xe0) == 0x20) {
		word = data->eeprom[cmd & 0x1f];
	} else {
		return -EIO;
	}

	frame[0] = (uint8_t)(addr << 1);
	frame[1] = cmd;
	frame[2] = (uint8_t)((addr << 1) | 1);
	frame[3] = (uint8_t)(word & 0xff);
	frame[4] = (uint8_t)(word >> 8);

	msgs[1].buf[0] = frame[3];
	msgs[1].buf[1] = frame[4];
	msgs[1].buf[2] = mlx90614_emul_pec(frame, sizeof(frame));
	if (data->corrupt_pec) {
		msgs[1].buf[2] ^= 0xff;
	}

	return 0;
}

static const struct i2c_emul_api mlx90614_emul_api = {
	.transfer = mlx90614_emul_transfer,
};

static int mlx90614_emul_init(const struct emul *target, const struct device *parent)
{
	ARG_UNUSED(target);
	ARG_UNUSED(parent);

	return 0;
}

#define MLX90614_EMUL(n)                                                                           \
	static struct mlx90614_emul_data mlx90614_emul_data_##n = {                                \
		.eeprom = {[0x04] = 0xffff, [0x0e] = DT_INST_REG_ADDR(n), [0x1c] = 0x1234},        \
	};                                                                                         \
	static const struct mlx90614_emul_cfg mlx90614_emul_cfg_##n = {                            \
		.addr = DT_INST_REG_ADDR(n),                                                       \
	};                                                                                         \
	EMUL_DT_INST_DEFINE(n, mlx90614_emul_init, &mlx90614_emul_data_##n,                        \
			    &mlx90614_emul_cfg_##n, &mlx90614_emul_api, NULL)

DT_INST_FOREACH_STATUS_OKAY(MLX90614_EMUL)

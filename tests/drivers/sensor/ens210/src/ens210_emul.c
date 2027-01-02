/*
 * Copyright (c) 2026 Testo SE & Co. KGaA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT ams_ens210

#include <errno.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/i2c_emul.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include "ens210.h"
#include "ens210_emul.h"

#define ENS210_EMUL_NUM_REGS 0x40

struct ens210_emul_data {
	uint8_t regs[ENS210_EMUL_NUM_REGS];
	/* Register pointer, kept between transfers like on the real device */
	uint8_t reg;
};

static uint8_t ens210_emul_crc7(uint32_t bitstream)
{
	uint32_t polynomial = (ENS210_CRC7_POLY << (ENS210_CRC7_DATA_WIDTH - 1));
	uint32_t bit = ENS210_CRC7_DATA_MSB << ENS210_CRC7_WIDTH;
	uint32_t val = (bitstream << ENS210_CRC7_WIDTH) | ENS210_CRC7_IVEC;

	while ((bit & (ENS210_CRC7_DATA_MASK << ENS210_CRC7_WIDTH)) != 0U) {
		if ((bit & val) != 0U) {
			val ^= polynomial;
		}

		bit >>= 1;
		polynomial >>= 1;
	}

	return (uint8_t)val;
}

void ens210_emul_set_value(const struct emul *target, uint8_t reg, uint16_t val, bool valid)
{
	struct ens210_emul_data *data = target->data;
	uint32_t bitstream = val | ((valid ? 1UL : 0UL) << 16);

	/* Value registers: 16 bit data (little endian), valid bit, 7 bit CRC */
	sys_put_le16(val, &data->regs[reg]);
	data->regs[reg + 2] = (valid ? BIT(0) : 0U) | (ens210_emul_crc7(bitstream) << 1);
}

void ens210_emul_corrupt_crc(const struct emul *target, uint8_t reg)
{
	struct ens210_emul_data *data = target->data;

	data->regs[reg + 2] ^= BIT(1);
}

static int ens210_emul_transfer(const struct emul *target, struct i2c_msg *msgs, int num_msgs,
				int addr)
{
	struct ens210_emul_data *data = target->data;

	ARG_UNUSED(addr);

	for (int i = 0; i < num_msgs; i++) {
		struct i2c_msg *msg = &msgs[i];
		bool is_read = (msg->flags & I2C_MSG_READ) != 0U;
		uint32_t pos = 0;

		if (!is_read) {
			if (msg->len < 1U) {
				return -EIO;
			}
			data->reg = msg->buf[0];
			pos = 1;
		}

		for (; pos < msg->len; pos++) {
			if (data->reg >= ENS210_EMUL_NUM_REGS) {
				return -EIO;
			}
			if (is_read) {
				msg->buf[pos] = data->regs[data->reg];
			} else {
				data->regs[data->reg] = msg->buf[pos];
			}
			data->reg++;
		}
	}

	return 0;
}

static int ens210_emul_init(const struct emul *target, const struct device *parent)
{
	struct ens210_emul_data *data = target->data;

	ARG_UNUSED(parent);

	memset(data, 0, sizeof(*data));
	sys_put_le16(ENS210_PART_ID, &data->regs[ENS210_REG_PART_ID]);
	/* The device is active */
	data->regs[ENS210_REG_SYS_STAT] = BIT(0);
	ens210_emul_set_value(target, ENS210_REG_T_VAL, 0, false);
	ens210_emul_set_value(target, ENS210_REG_H_VAL, 0, false);

	return 0;
}

static const struct i2c_emul_api ens210_emul_api = {
	.transfer = ens210_emul_transfer,
};

#define ENS210_EMUL_DEFINE(inst)                                                                   \
	static struct ens210_emul_data ens210_emul_data_##inst;                                    \
	EMUL_DT_INST_DEFINE(inst, ens210_emul_init, &ens210_emul_data_##inst, NULL,                \
			    &ens210_emul_api, NULL)

DT_INST_FOREACH_STATUS_OKAY(ENS210_EMUL_DEFINE)

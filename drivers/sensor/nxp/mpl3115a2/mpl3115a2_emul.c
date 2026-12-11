/*
 * Copyright (c) 2026 Testo SE & Co. KGaA
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT nxp_mpl3115a2

#include <zephyr/drivers/emul.h>
#include <zephyr/drivers/emul_sensor.h>
#include <zephyr/drivers/i2c_emul.h>
#include <zephyr/logging/log.h>

#include "mpl3115a2.h"

LOG_MODULE_DECLARE(mpl3115a2, CONFIG_SENSOR_LOG_LEVEL);

#define MPL3115A2_REG_OUT_P_MSB 0x01U
#define MPL3115A2_REG_OUT_T_MSB 0x04U

enum mpl3115a2_emul_channel {
	MPL3115A2_EMUL_PRESSURE,
	MPL3115A2_EMUL_ALTITUDE,
	MPL3115A2_EMUL_TEMPERATURE,
	MPL3115A2_EMUL_CHANNEL_COUNT,
};

struct mpl3115a2_emul_channel_info {
	enum sensor_channel type;
	int32_t min;
	int32_t max;
	int32_t lsb_per_unit;
	int8_t shift;
};

static const struct mpl3115a2_emul_channel_info mpl3115a2_emul_channels[] = {
	[MPL3115A2_EMUL_PRESSURE] = {SENSOR_CHAN_PRESS, 20, 110, MPL3115A2_PRESSURE_LSB_PER_KPA,
				     MPL3115A2_PRESSURE_SHIFT},
	[MPL3115A2_EMUL_ALTITUDE] = {SENSOR_CHAN_ALTITUDE, -698, 11775,
				     MPL3115A2_ALTITUDE_LSB_PER_M, MPL3115A2_ALTITUDE_SHIFT},
	[MPL3115A2_EMUL_TEMPERATURE] = {SENSOR_CHAN_AMBIENT_TEMP, -40, 85,
					MPL3115A2_TEMP_LSB_PER_CELSIUS, MPL3115A2_TEMP_SHIFT},
};

BUILD_ASSERT(ARRAY_SIZE(mpl3115a2_emul_channels) == MPL3115A2_EMUL_CHANNEL_COUNT);

struct mpl3115a2_emul_data {
	uint8_t regs[MPL3115A2_REG_COUNT];
	int32_t raw[MPL3115A2_EMUL_CHANNEL_COUNT];
};

static void mpl3115a2_emul_reset(struct mpl3115a2_emul_data *data)
{
	memset(data->regs, 0, sizeof(data->regs));
	data->regs[MPL3115A2_REG_WHO_AM_I] = MPL3115A2_WHO_AM_I_VALUE;
}

static void mpl3115a2_emul_convert(struct mpl3115a2_emul_data *data, uint8_t ctrl_reg1)
{
	enum mpl3115a2_emul_channel out_p_channel = (ctrl_reg1 & MPL3115A2_CTRL_REG1_ALT) != 0U
							    ? MPL3115A2_EMUL_ALTITUDE
							    : MPL3115A2_EMUL_PRESSURE;
	uint8_t pt_data_cfg = data->regs[MPL3115A2_REG_PT_DATA_CFG];

	sys_put_be24((uint32_t)data->raw[out_p_channel] << 4, &data->regs[MPL3115A2_REG_OUT_P_MSB]);
	sys_put_be16((uint16_t)data->raw[MPL3115A2_EMUL_TEMPERATURE] << 4,
		     &data->regs[MPL3115A2_REG_OUT_T_MSB]);

	if ((pt_data_cfg & MPL3115A2_PT_DATA_CFG_PDEFE) != 0U) {
		data->regs[MPL3115A2_REG_STATUS] |= MPL3115A2_STATUS_PDR;
	}
	if ((pt_data_cfg & MPL3115A2_PT_DATA_CFG_TDEFE) != 0U) {
		data->regs[MPL3115A2_REG_STATUS] |= MPL3115A2_STATUS_TDR;
	}
}

static void mpl3115a2_emul_write_reg(struct mpl3115a2_emul_data *data, uint8_t reg, uint8_t val)
{
	if (reg != MPL3115A2_REG_CTRL_REG1) {
		data->regs[reg] = val;
		return;
	}

	if ((val & MPL3115A2_CTRL_REG1_RST) != 0U) {
		mpl3115a2_emul_reset(data);
		return;
	}

	if ((val & MPL3115A2_CTRL_REG1_OST) != 0U) {
		mpl3115a2_emul_convert(data, val);
	}
	data->regs[reg] = val & ~MPL3115A2_CTRL_REG1_OST;
}

static uint8_t mpl3115a2_emul_read_reg(struct mpl3115a2_emul_data *data, uint8_t reg)
{
	uint8_t val = data->regs[reg];

	if (reg == MPL3115A2_REG_OUT_P_MSB) {
		data->regs[MPL3115A2_REG_STATUS] &= ~MPL3115A2_STATUS_PDR;
	} else if (reg == MPL3115A2_REG_OUT_T_MSB) {
		data->regs[MPL3115A2_REG_STATUS] &= ~MPL3115A2_STATUS_TDR;
	}

	return val;
}

static int mpl3115a2_emul_transfer(const struct emul *target, struct i2c_msg *msgs, int num_msgs,
				   int addr)
{
	struct mpl3115a2_emul_data *data = target->data;
	uint8_t reg;

	ARG_UNUSED(addr);

	if ((num_msgs < 1) || (msgs[0].len < 1U) || ((msgs[0].flags & I2C_MSG_READ) != 0U)) {
		return -EIO;
	}

	reg = msgs[0].buf[0];

	if (num_msgs == 1) {
		for (uint32_t i = 1U; i < msgs[0].len; i++) {
			if (reg >= MPL3115A2_REG_COUNT) {
				return -EIO;
			}
			mpl3115a2_emul_write_reg(data, reg++, msgs[0].buf[i]);
		}
		return 0;
	}

	if ((num_msgs != 2) || ((msgs[1].flags & I2C_MSG_READ) == 0U)) {
		return -EIO;
	}

	for (uint32_t i = 0U; i < msgs[1].len; i++) {
		if (reg >= MPL3115A2_REG_COUNT) {
			return -EIO;
		}
		msgs[1].buf[i] = mpl3115a2_emul_read_reg(data, reg++);
	}

	return 0;
}

static int mpl3115a2_emul_find_channel(struct sensor_chan_spec ch)
{
	if (ch.chan_idx != 0) {
		return -ENOTSUP;
	}

	for (int i = 0; i < MPL3115A2_EMUL_CHANNEL_COUNT; i++) {
		if (mpl3115a2_emul_channels[i].type == ch.chan_type) {
			return i;
		}
	}

	return -ENOTSUP;
}

static int mpl3115a2_emul_set_channel(const struct emul *target, struct sensor_chan_spec ch,
				      const q31_t *value, int8_t shift)
{
	struct mpl3115a2_emul_data *data = target->data;
	const struct mpl3115a2_emul_channel_info *info;
	int index = mpl3115a2_emul_find_channel(ch);

	if (index < 0) {
		return index;
	}

	if ((shift < 0) || (shift > 31)) {
		return -EINVAL;
	}

	info = &mpl3115a2_emul_channels[index];
	data->raw[index] =
		(int32_t)((int64_t)*value * info->lsb_per_unit * BIT64(shift) / BIT64(31));

	return 0;
}

static int mpl3115a2_emul_get_sample_range(const struct emul *target, struct sensor_chan_spec ch,
					   q31_t *lower, q31_t *upper, q31_t *epsilon,
					   int8_t *shift)
{
	const struct mpl3115a2_emul_channel_info *info;
	int index = mpl3115a2_emul_find_channel(ch);
	int64_t one_unit;

	ARG_UNUSED(target);

	if (index < 0) {
		return index;
	}

	info = &mpl3115a2_emul_channels[index];
	one_unit = BIT64(31 - info->shift);

	*shift = info->shift;
	*lower = (q31_t)(info->min * one_unit);
	*upper = (q31_t)(info->max * one_unit);
	/* One LSB lost in each direction of the q31 to register conversion */
	*epsilon = (q31_t)(one_unit / info->lsb_per_unit + 1);

	return 0;
}

static int mpl3115a2_emul_init(const struct emul *target, const struct device *parent)
{
	ARG_UNUSED(parent);

	mpl3115a2_emul_reset(target->data);

	return 0;
}

static const struct i2c_emul_api mpl3115a2_emul_i2c_api = {
	.transfer = mpl3115a2_emul_transfer,
};

static const struct emul_sensor_driver_api mpl3115a2_emul_sensor_api = {
	.set_channel = mpl3115a2_emul_set_channel,
	.get_sample_range = mpl3115a2_emul_get_sample_range,
};

#define MPL3115A2_EMUL_DEFINE(inst)                                                                \
	static struct mpl3115a2_emul_data mpl3115a2_emul_data_##inst;                              \
	EMUL_DT_INST_DEFINE(inst, mpl3115a2_emul_init, &mpl3115a2_emul_data_##inst, NULL,          \
			    &mpl3115a2_emul_i2c_api, &mpl3115a2_emul_sensor_api);

DT_INST_FOREACH_STATUS_OKAY(MPL3115A2_EMUL_DEFINE)

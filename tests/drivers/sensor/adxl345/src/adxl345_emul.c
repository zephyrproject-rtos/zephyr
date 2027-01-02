/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT adi_adxl345

#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/i2c_emul.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>

#include "adxl345.h"
#include "adxl345_emul.h"

#define ADXL345_EMUL_NUM_REGS 0x3a

/* Long enough for simulated time to advance while the driver polls */
#define ADXL345_EMUL_XFER_US 200

struct adxl345_emul_data {
	uint8_t regs[ADXL345_EMUL_NUM_REGS];
	bool status_error;
};

void adxl345_emul_power_on_reset(const struct emul *target)
{
	struct adxl345_emul_data *data = target->data;

	memset(data->regs, 0, sizeof(data->regs));
	data->regs[ADXL345_DEVICE_ID_REG] = ADXL345_PART_ID;
	data->regs[ADXL345_RATE_REG] = ADXL345_ODR_100HZ;
	/* X = 0 g, Y = 0 g, Z = 1 g in the default +/-8 g range */
	data->regs[ADXL345_X_AXIS_DATA_0_REG + 4] = 64;
}

void adxl345_emul_set_status_error(const struct emul *target, bool error)
{
	struct adxl345_emul_data *data = target->data;

	data->status_error = error;
}

static uint8_t adxl345_emul_read(const struct adxl345_emul_data *data, uint8_t reg)
{
	if (reg == ADXL345_INT_SOURCE) {
		/* There is no new data in standby */
		return (data->regs[ADXL345_POWER_CTL_REG] & ADXL345_ENABLE_MEASURE_BIT) != 0
			       ? ADXL345_INT_MAP_DATA_RDY_MSK
			       : 0;
	}

	return data->regs[reg];
}

static int adxl345_emul_transfer(const struct emul *target, struct i2c_msg *msgs, int num_msgs,
				 int addr)
{
	struct adxl345_emul_data *data = target->data;
	uint8_t reg;

	ARG_UNUSED(addr);

	k_busy_wait(ADXL345_EMUL_XFER_US);

	if (num_msgs < 1 || msgs[0].len < 1) {
		return -EIO;
	}

	reg = msgs[0].buf[0];

	if (data->status_error && reg == ADXL345_INT_SOURCE) {
		return -EIO;
	}

	for (int i = 0; i < num_msgs; i++) {
		/* The first byte of the first message is the register address */
		for (uint32_t j = (i == 0) ? 1 : 0; j < msgs[i].len; j++, reg++) {
			if (reg >= ADXL345_EMUL_NUM_REGS) {
				return -EIO;
			}

			if ((msgs[i].flags & I2C_MSG_READ) != 0) {
				msgs[i].buf[j] = adxl345_emul_read(data, reg);
			} else {
				data->regs[reg] = msgs[i].buf[j];
			}
		}
	}

	return 0;
}

static int adxl345_emul_init(const struct emul *target, const struct device *parent)
{
	ARG_UNUSED(parent);

	adxl345_emul_power_on_reset(target);

	return 0;
}

static const struct i2c_emul_api adxl345_emul_api = {
	.transfer = adxl345_emul_transfer,
};

#define ADXL345_EMUL_DEFINE(inst)                                                                  \
	static struct adxl345_emul_data adxl345_emul_data_##inst;                                  \
	EMUL_DT_INST_DEFINE(inst, adxl345_emul_init, &adxl345_emul_data_##inst, NULL,              \
			    &adxl345_emul_api, NULL);

DT_INST_FOREACH_STATUS_OKAY(ADXL345_EMUL_DEFINE)

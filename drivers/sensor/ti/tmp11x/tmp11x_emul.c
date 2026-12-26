/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Swarovski Optik AG & Co. KG
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT ti_tmp11x

#include <zephyr/device.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/i2c_emul.h>
#include <zephyr/drivers/emul_sensor.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>
#include <zephyr/sys/byteorder.h>

#include "tmp11x_emul.h"

LOG_MODULE_DECLARE(TMP11X, CONFIG_SENSOR_LOG_LEVEL);

#define TMP11X_NUM_REGS    (TMP11X_REG_DEVICE_ID + 1)
#define TMP11X_CFGR_STATUS (TMP11X_CFGR_DATA_READY | TMP11X_CFGR_HIGH_ALERT | TMP11X_CFGR_LOW_ALERT)

/* from tmp116 documentation pg. 1 */
#define TMP11X_MIN_TEMP (-55)
#define TMP11X_MAX_TEMP (150)

struct tmp11x_emul_data {
	uint16_t regs[TMP11X_NUM_REGS];
	int16_t temp_real;
};

void tmp11x_emul_set_reg(const struct emul *target, uint8_t reg, const uint16_t val)
{
	struct tmp11x_emul_data *data = target->data;

	__ASSERT_NO_MSG(reg < TMP11X_NUM_REGS);
	data->regs[reg] = val;
}

uint16_t tmp11x_emul_get_reg(const struct emul *target, uint8_t reg)
{
	struct tmp11x_emul_data *data = target->data;

	__ASSERT_NO_MSG(reg < TMP11X_NUM_REGS);

	return data->regs[reg];
}

void tmp11x_emul_reset(const struct emul *target)
{
	struct tmp11x_emul_data *data = target->data;

	memset(data->regs, 0, sizeof(data->regs));
	data->temp_real = 0;

	/* Set the device ID */
	data->regs[TMP11X_REG_DEVICE_ID] = TMP117_DEVICE_ID;
}

static void tmp11x_emul_temp_converter(const struct emul *target)
{
	struct tmp11x_emul_data *data = target->data;

	/* Set READY status bit to high to indicate data ready */
	data->regs[TMP11X_REG_CFGR] |= TMP11X_CFGR_DATA_READY;

	data->regs[TMP11X_REG_TEMP] = (uint16_t)data->temp_real;
}

static int tmp11x_emul_transfer_i2c(const struct emul *target, struct i2c_msg *msgs, int num_msgs,
				    int addr)
{
	struct tmp11x_emul_data *data = target->data;
	uint8_t regn;

	/* Dump into log */
	i2c_dump_msgs_rw(target->dev, msgs, num_msgs, addr, false);

	/* Validate message count and structure */
	if (num_msgs < 1) {
		LOG_ERR("Invalid number of messages: %d", num_msgs);
		return -EIO;
	}

	if (msgs->len < 1) {
		LOG_ERR("Unexpected msg0 length: %d", msgs->len);
		return -EIO;
	}

	regn = msgs->buf[0];

	/* Identify transaction type for MSG0 */
	bool is_read = FIELD_GET(I2C_MSG_READ, msgs->flags) == 1;
	bool is_stop = FIELD_GET(I2C_MSG_STOP, msgs->flags) == 1;

	if (!is_stop && !is_read) {
		msgs++;
		is_read = FIELD_GET(I2C_MSG_READ, msgs->flags) == 1;
		is_stop = FIELD_GET(I2C_MSG_STOP, msgs->flags) == 1;
	}

	if (regn >= TMP11X_NUM_REGS) {
		LOG_ERR("Invalid register 0x%02x", regn);
		return -EIO;
	}

	/* Perform transaction into mock registers */
	if (is_read) {
		/* 16bit registers */
		if (msgs->len != 2) {
			return -EIO;
		}
		sys_put_be16(data->regs[regn], msgs->buf);

		if (regn == TMP11X_REG_CFGR) {
			data->regs[TMP11X_REG_CFGR] &= ~TMP11X_CFGR_STATUS;
		}

	} else { /* is_write */
		if (msgs->len != 3) {
			return -EIO;
		}

		uint16_t val = sys_get_be16(&msgs->buf[1]);

		if (regn == TMP11X_REG_CFGR) {
			uint16_t mode;

			data->regs[regn] = (val & ~TMP11X_CFGR_STATUS) |
					   (data->regs[regn] & TMP11X_CFGR_STATUS);

			mode = data->regs[regn] & TMP11X_CFGR_MODE;

			if (mode == TMP11X_MODE_CONTINUOUS) {
				tmp11x_emul_temp_converter(target);
			} else if (mode == TMP11X_MODE_ONE_SHOT) {
				tmp11x_emul_temp_converter(target);
				data->regs[regn] = (data->regs[regn] & ~TMP11X_CFGR_MODE) |
						   TMP11X_MODE_SHUTDOWN;
			} else {
				/* do nothing in shutdown mode */
			}
		} else {
			data->regs[regn] = val;
		}
	}
	return 0;
}

static int tmp11x_emul_init(const struct emul *target, const struct device *parent)
{
	ARG_UNUSED(parent);
	tmp11x_emul_reset(target);

	return 0;
}

static int tmp11x_emul_set_channel(const struct emul *target, struct sensor_chan_spec ch,
				   const q31_t *value, int8_t shift)
{
	struct tmp11x_emul_data *data = target->data;

	if (ch.chan_type != SENSOR_CHAN_AMBIENT_TEMP) {
		return -ENOTSUP;
	}

	/* Convert q31 to millicelsius: physical = (q31 << shift) / BIT(31) */
	int64_t scaled_value = (int64_t)*value << shift;
	int64_t millicelsius = scaled_value * 1000 / (int64_t)BIT(31);

	/* Check the temperature range */
	if (millicelsius > (TMP11X_MAX_TEMP * 1000) || millicelsius < (TMP11X_MIN_TEMP * 1000)) {
		return -EINVAL;
	}

	data->temp_real = (int16_t)(millicelsius * 128 / 1000);

	if ((data->regs[TMP11X_REG_CFGR] & TMP11X_CFGR_MODE) == TMP11X_MODE_CONTINUOUS) {
		tmp11x_emul_temp_converter(target);
	}

	return 0;
}

static int tmp11x_emul_get_sample_range(const struct emul *target, struct sensor_chan_spec ch,
					q31_t *lower, q31_t *upper, q31_t *epsilon, int8_t *shift)
{
	if (lower == NULL || upper == NULL || epsilon == NULL || shift == NULL) {
		return -EINVAL;
	}

	if (ch.chan_type != SENSOR_CHAN_AMBIENT_TEMP) {
		return -ENOTSUP;
	}

	/* max supported temp int is 150C. 2^8 (256) covers this range. */
	*shift = 8;
	*lower = ((int64_t)TMP11X_MIN_TEMP * BIT(31)) >> *shift;
	*upper = ((int64_t)TMP11X_MAX_TEMP * BIT(31)) >> *shift;

	*epsilon = (BIT(31) / 128) >> *shift;

	return 0;
}

static const struct i2c_emul_api tmp11x_emul_api_i2c = {
	.transfer = tmp11x_emul_transfer_i2c,
};

static const struct emul_sensor_driver_api tmp11x_emul_backend_api = {
	.set_channel = tmp11x_emul_set_channel,
	.get_sample_range = tmp11x_emul_get_sample_range,
};

#define TMP11X_EMUL_DEFINE(inst)                                                                   \
	static struct tmp11x_emul_data tmp11x_emul_data_##inst;                                    \
	EMUL_DT_INST_DEFINE(inst, tmp11x_emul_init, &tmp11x_emul_data_##inst, NULL,                \
			    &tmp11x_emul_api_i2c, &tmp11x_emul_backend_api);

DT_INST_FOREACH_STATUS_OKAY(TMP11X_EMUL_DEFINE)

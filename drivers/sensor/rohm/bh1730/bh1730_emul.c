/*
 * Copyright (C) 2026 Swarovski Optik AG & Co KG
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT rohm_bh1730

#include <zephyr/device.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/drivers/emul_sensor.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/i2c_emul.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

#include "bh1730_emul.h"
#include "bh1730_reg.h"

LOG_MODULE_DECLARE(BH1730, CONFIG_SENSOR_LOG_LEVEL);

#define NUM_REGS (BH1730_REG_DATA1HIGH + 1)

struct bh1730_emul_data {
	uint8_t reg[NUM_REGS];
};

void bh1730_emul_set_reg(const struct emul *target, uint8_t reg_addr, const uint8_t *val,
			 size_t count)
{
	struct bh1730_emul_data *data = target->data;

	__ASSERT_NO_MSG(reg_addr + count <= NUM_REGS);
	memcpy(data->reg + reg_addr, val, count);
}

void bh1730_emul_get_reg(const struct emul *target, uint8_t reg_addr, uint8_t *val, size_t count)
{
	struct bh1730_emul_data *data = target->data;

	__ASSERT_NO_MSG(reg_addr + count <= NUM_REGS);
	memcpy(val, data->reg + reg_addr, count);
}

void bh1730_emul_reset(const struct emul *target)
{
	struct bh1730_emul_data *data = target->data;

	memset(data->reg, 0, NUM_REGS);
	data->reg[BH1730_REG_TIMING] = 0xDA;
	data->reg[BH1730_REG_GAIN] = 0x00;
	data->reg[BH1730_REG_ID] = BH1730_PART_ID;
}

static int bh1730_emul_handle_write(const struct emul *target, uint8_t regn, uint8_t value)
{
	struct bh1730_emul_data *data = target->data;

	if (regn >= NUM_REGS) {
		LOG_ERR("Invalid register 0x%02x", regn);
		return -EIO;
	}

	switch (regn) {
	case BH1730_REG_CONTROL:
		/* ADC enabled */
		if ((value & BH1730_CONTROL_ADC_EN) != 0U) {
			value |= BH1730_CONTROL_ADC_DATA_UPDATED;
		}
		break;
	case BH1730_REG_ID:
	case BH1730_REG_DATA0LOW:
	case BH1730_REG_DATA0HIGH:
	case BH1730_REG_DATA1LOW:
	case BH1730_REG_DATA1HIGH:
		return 0;
	default:
		break;
	}
	data->reg[regn] = value;
	return 0;
}

static int bh1730_emul_transfer_i2c(const struct emul *target, struct i2c_msg *msgs, int num_msgs,
				    int addr)
{
	struct bh1730_emul_data *data = target->data;

	i2c_dump_msgs_rw(target->dev, msgs, num_msgs, addr, false);

	if (num_msgs < 1) {
		LOG_ERR("Invalid number of messages: %d", num_msgs);
		return -EIO;
	}
	if (FIELD_GET(I2C_MSG_READ, msgs->flags)) {
		LOG_ERR("Unexpected read");
		return -EIO;
	}
	if (msgs->len < 1) {
		LOG_ERR("Unexpected msgs length %d", msgs->len);
		return -EIO;
	}

	uint8_t regn = msgs->buf[0];

	if ((regn & BH1730_CMD) == 0) {
		LOG_ERR("Missing CMD bit: 0x%02x", regn);
		return -EIO;
	}
	regn &= BH1730_CMD_ADDR_MASK;

	bool is_read = FIELD_GET(I2C_MSG_READ, msgs->flags) == 1;
	bool is_stop = FIELD_GET(I2C_MSG_STOP, msgs->flags) == 1;

	if (!is_stop && !is_read) {
		/* First message was a write with the register number, check next message */
		if (num_msgs < 2) {
			LOG_ERR("Missing data message");
			return -EIO;
		}
		msgs++;
		is_read = FIELD_GET(I2C_MSG_READ, msgs->flags) == 1;
		is_stop = FIELD_GET(I2C_MSG_STOP, msgs->flags) == 1;
	}
	if (is_read) {
		/* Read data */
		if (regn + msgs->len > NUM_REGS) {
			return -EIO;
		}
		for (int i = 0; i < msgs->len; ++i) {
			msgs->buf[i] = data->reg[regn + i];
			if (regn + i >= BH1730_REG_DATA0LOW && regn + i <= BH1730_REG_DATA1HIGH) {
				data->reg[BH1730_REG_CONTROL] &= ~BH1730_CONTROL_ADC_DATA_UPDATED;
			}
		}
	} else {
		/* Write data */
		if (msgs->len < 2) {
			return -EIO;
		}
		int rc = bh1730_emul_handle_write(target, regn, msgs->buf[1]);

		if (rc != 0) {
			return rc;
		}
	}

	return 0;
}

static int bh1730_emul_init(const struct emul *target, const struct device *parent)
{
	ARG_UNUSED(parent);
	bh1730_emul_reset(target);

	return 0;
}

static int bh1730_emul_backend_set_channel(const struct emul *target, struct sensor_chan_spec ch,
					   const q31_t *value, int8_t shift)
{
	if (!target || !target->data) {
		return -EINVAL;
	}

	struct bh1730_emul_data *data = target->data;
	uint8_t reg;

	switch (ch.chan_type) {
	case SENSOR_CHAN_AMBIENT_LIGHT:
		reg = BH1730_REG_DATA0LOW;
		break;
	case SENSOR_CHAN_IR:
		reg = BH1730_REG_DATA1LOW;
		break;
	default:
		return -ENOTSUP;
	}

	/* Mark conversion complete */
	data->reg[BH1730_REG_CONTROL] |= BH1730_CONTROL_ADC_DATA_UPDATED;

	/* Convert q31 values to raw ADC counts */
	int64_t counts = (shift < 0 ? (int64_t)*value >> -shift : (int64_t)*value << shift) >> 31;
	uint16_t reg_val = CLAMP(counts, 0, UINT16_MAX);

	/* Insert reading into registers */
	data->reg[reg] = reg_val & 0xFF;
	data->reg[reg + 1] = (reg_val >> 8) & 0xFF;

	return 0;
}

static int bh1730_emul_backend_get_sample_range(const struct emul *target,
						struct sensor_chan_spec ch, q31_t *lower,
						q31_t *upper, q31_t *epsilon, int8_t *shift)
{
	ARG_UNUSED(target);

	if (!lower || !upper || !epsilon || !shift) {
		return -EINVAL;
	}

	switch (ch.chan_type) {
	case SENSOR_CHAN_AMBIENT_LIGHT:
	case SENSOR_CHAN_IR:
		*shift = 16;
		*upper = (int64_t)UINT16_MAX << (31 - 16);
		*lower = 0;
		*epsilon = 1 << (31 - 16);
		break;
	default:
		return -ENOTSUP;
	}

	return 0;
}

static const struct i2c_emul_api bh1730_emul_api_i2c = {
	.transfer = bh1730_emul_transfer_i2c,
};

static const struct emul_sensor_driver_api bh1730_emul_sensor_driver_api = {
	.set_channel = bh1730_emul_backend_set_channel,
	.get_sample_range = bh1730_emul_backend_get_sample_range,
};

#define BH1730_EMUL(n)                                                                             \
	struct bh1730_emul_data bh1730_emul_data_##n;                                              \
	EMUL_DT_INST_DEFINE(n, bh1730_emul_init, &bh1730_emul_data_##n, NULL,                      \
			    &bh1730_emul_api_i2c, &bh1730_emul_sensor_driver_api)

DT_INST_FOREACH_STATUS_OKAY(BH1730_EMUL)

/*
 * Copyright (c) 2023 Google LLC
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT invensense_icm4268x

#include <zephyr/device.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/drivers/emul_sensor.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/i2c_emul.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/drivers/spi_emul.h>
#include <zephyr/logging/log.h>

#include <icm4268x_reg.h>

LOG_MODULE_DECLARE(ICM4268X, CONFIG_SENSOR_LOG_LEVEL);

#define NUM_REGS (UINT8_MAX >> 1)

struct icm4268x_emul_data {
	uint8_t reg[NUM_REGS];
};

struct icm4268x_emul_cfg {
	uint8_t who_am_i;
	/* Full-scale ranges selected by FS_SEL 0 */
	uint8_t accel_fs_max_g;
	uint32_t gyro_fs_max_mdps;
};

void icm4268x_emul_set_reg(const struct emul *target, uint8_t reg_addr, const uint8_t *val,
			   size_t count)
{
	struct icm4268x_emul_data *data = target->data;

	__ASSERT_NO_MSG(reg_addr + count < NUM_REGS);
	memcpy(data->reg + reg_addr, val, count);
}

void icm4268x_emul_get_reg(const struct emul *target, uint8_t reg_addr, uint8_t *val, size_t count)
{
	struct icm4268x_emul_data *data = target->data;

	__ASSERT_NO_MSG(reg_addr + count < NUM_REGS);
	memcpy(val, data->reg + reg_addr, count);
}

static void icm4268x_emul_handle_write(const struct emul *target, uint8_t regn, uint8_t value)
{
	const struct icm4268x_emul_cfg *cfg = target->cfg;
	struct icm4268x_emul_data *data = target->data;

	if (regn == REG_DEVICE_CONFIG && FIELD_GET(BIT_SOFT_RESET_CONFIG, value) == 1) {
		/* Perform a soft reset */
		memset(data->reg, 0, NUM_REGS);
		/* Initialized the who-am-i register */
		data->reg[REG_WHO_AM_I] = cfg->who_am_i;
		/* Set the bit for the reset being done */
		data->reg[REG_INT_STATUS] |= BIT_RESET_DONE_INT;
	}
}

static int icm4268x_emul_io_spi(const struct emul *target, const struct spi_config *config,
				const struct spi_buf_set *tx_bufs,
				const struct spi_buf_set *rx_bufs)
{
	struct icm4268x_emul_data *data = target->data;
	const struct spi_buf *tx, *rx;
	uint8_t regn;
	bool is_read;

	ARG_UNUSED(config);
	__ASSERT_NO_MSG(tx_bufs != NULL);

	tx = tx_bufs->buffers;
	__ASSERT_NO_MSG(tx != NULL);
	__ASSERT_NO_MSG(tx->len > 0);

	regn = *(uint8_t *)tx->buf;
	is_read = FIELD_GET(REG_SPI_READ_BIT, regn);
	regn &= GENMASK(6, 0);
	if (is_read) {
		__ASSERT_NO_MSG(rx_bufs != NULL);
		__ASSERT_NO_MSG(rx_bufs->count > 1);

		rx = &rx_bufs->buffers[1];
		__ASSERT_NO_MSG(rx->buf != NULL);
		__ASSERT_NO_MSG(rx->len > 0);
		for (uint16_t i = 0; i < rx->len; ++i) {
			((uint8_t *)rx->buf)[i] = data->reg[regn + i];
		}
	} else {
		/* Writing to regn */
		uint8_t value;

		__ASSERT_NO_MSG(tx_bufs->count > 1);
		tx = &tx_bufs->buffers[1];

		__ASSERT_NO_MSG(tx->len > 0);
		value = ((uint8_t *)tx->buf)[0];
		icm4268x_emul_handle_write(target, regn, value);
	}

	return 0;
}

static int icm4268x_emul_transfer_i2c(const struct emul *target, struct i2c_msg *msgs,
				      int num_msgs, int addr)
{
	struct icm4268x_emul_data *data = target->data;
	uint8_t regn;

	ARG_UNUSED(addr);
	__ASSERT_NO_MSG(num_msgs > 0);
	__ASSERT_NO_MSG((msgs[0].flags & I2C_MSG_READ) == 0);
	__ASSERT_NO_MSG(msgs[0].len > 0);

	regn = msgs[0].buf[0] & GENMASK(6, 0);

	if (num_msgs > 1) {
		/* Register address followed by a read */
		__ASSERT_NO_MSG((msgs[1].flags & I2C_MSG_READ) != 0);
		__ASSERT_NO_MSG(regn + msgs[1].len < NUM_REGS);
		memcpy(msgs[1].buf, data->reg + regn, msgs[1].len);
	} else if (msgs[0].len > 1) {
		/* Register address followed by the value */
		icm4268x_emul_handle_write(target, regn, msgs[0].buf[1]);
	}

	return 0;
}

static int icm4268x_emul_init(const struct emul *target, const struct device *parent)
{
	const struct icm4268x_emul_cfg *cfg = target->cfg;
	struct icm4268x_emul_data *data = target->data;

	/* Initialized the who-am-i register */
	data->reg[REG_WHO_AM_I] = cfg->who_am_i;

	return 0;
}

static const struct spi_emul_api icm4268x_emul_spi_api __maybe_unused = {
	.io = icm4268x_emul_io_spi,
};

static const struct i2c_emul_api icm4268x_emul_i2c_api __maybe_unused = {
	.transfer = icm4268x_emul_transfer_i2c,
};

#define Q31_SCALE ((int64_t)INT32_MAX + 1)

/**
 * @brief Get current full-scale range in g's based on register config, along with corresponding
 *        sensitivity and shift. See datasheet section 3.2, table 2.
 */
static void icm4268x_emul_get_accel_settings(const struct emul *target, int *fs_g, int *sensitivity,
					     int8_t *shift)
{
	const struct icm4268x_emul_cfg *cfg = target->cfg;
	uint8_t reg;

	int sensitivity_out, fs_g_out;
	int8_t shift_out;

	icm4268x_emul_get_reg(target, REG_ACCEL_CONFIG0, &reg, 1);

	fs_g_out = cfg->accel_fs_max_g >> FIELD_GET(MASK_ACCEL_UI_FS_SEL, reg);

	switch (fs_g_out) {
	case 32:
		sensitivity_out = 1024;
		shift_out = 9;
		break;
	case 16:
		sensitivity_out = 2048;
		/* shift is based on `fs_g * 9.8` since the final numbers will be in SI units of
		 * m/s^2, not g's
		 */
		shift_out = 8;
		break;
	case 8:
		sensitivity_out = 4096;
		shift_out = 7;
		break;
	case 4:
		sensitivity_out = 8192;
		shift_out = 6;
		break;
	case 2:
		sensitivity_out = 16384;
		shift_out = 5;
		break;
	default:
		__ASSERT_NO_MSG(false);
		CODE_UNREACHABLE;
	}

	if (fs_g) {
		*fs_g = fs_g_out;
	}
	if (sensitivity) {
		*sensitivity = sensitivity_out;
	}
	if (shift) {
		*shift = shift_out;
	}
}

/**
 * @brief Helper function for calculating accelerometer ranges. Considers the current full-scale
 *        register config (i.e. +/-2g, +/-4g, etc...)
 */
static void icm4268x_emul_get_accel_ranges(const struct emul *target, q31_t *lower, q31_t *upper,
					   q31_t *epsilon, int8_t *shift)
{
	int fs_g;
	int sensitivity;

	icm4268x_emul_get_accel_settings(target, &fs_g, &sensitivity, shift);

	/* Epsilon is equal to 1.5 bit-counts worth of error. */
	*epsilon = (3 * SENSOR_G * Q31_SCALE / sensitivity / 1000000LL / 2) >> *shift;
	*upper = (fs_g * SENSOR_G * Q31_SCALE / 1000000LL) >> *shift;
	*lower = -*upper;
}

/**
 * @brief Get current full-scale gyro range in milli-degrees per second based on register config,
 *        along with corresponding sensitivity and shift. See datasheet section 3.1, table 1.
 */
static void icm4268x_emul_get_gyro_settings(const struct emul *target, int *fs_mdps,
					    int *sensitivity, int8_t *shift)
{
	const struct icm4268x_emul_cfg *cfg = target->cfg;
	uint8_t reg;

	int sensitivity_out, fs_mdps_out;
	int8_t shift_out;

	icm4268x_emul_get_reg(target, REG_GYRO_CONFIG0, &reg, 1);

	/* Milli-degrees per second */
	fs_mdps_out = cfg->gyro_fs_max_mdps >> FIELD_GET(MASK_GYRO_UI_FS_SEL, reg);

	switch (fs_mdps_out) {
	case 4000000:
		sensitivity_out = 82;
		shift_out = 7; /* +/- 69.81317 */
		break;
	case 2000000:
		/* 10x LSBs/deg/s */
		sensitivity_out = 164;
		/* Shifts are based on rad/s: `(fs_mdps * pi / 180 / 1000)` */
		shift_out = 6; /* +/- 34.90659 */
		break;
	case 1000000:
		sensitivity_out = 328;
		shift_out = 5; /* +/- 17.44444 */
		break;
	case 500000:
		sensitivity_out = 655;
		shift_out = 4; /* +/- 8.72222 */
		break;
	case 250000:
		sensitivity_out = 1310;
		shift_out = 3; /* +/- 4.36111 */
		break;
	case 125000:
		sensitivity_out = 2620;
		shift_out = 2; /* +/- 2.18055 */
		break;
	case 62500:
		sensitivity_out = 5243;
		shift_out = 1; /* +/- 1.09027 */
		break;
	case 31250:
		sensitivity_out = 10486;
		shift_out = 0; /* +/- 0.54513 */
		break;
	case 15625:
		sensitivity_out = 20972;
		shift_out = -1; /* +/- 0.27256 */
		break;
	default:
		__ASSERT_NO_MSG(false);
		CODE_UNREACHABLE;
	}

	if (fs_mdps) {
		*fs_mdps = fs_mdps_out;
	}
	if (sensitivity) {
		*sensitivity = sensitivity_out;
	}
	if (shift) {
		*shift = shift_out;
	}
}

/**
 * @brief Helper function for calculating gyroscope ranges. Considers the current full-scale
 *        register config
 */
static void icm4268x_emul_get_gyro_ranges(const struct emul *target, q31_t *lower, q31_t *upper,
					  q31_t *epsilon, int8_t *shift)
{
	/* millidegrees/second */
	int fs_mdps;
	/* 10x LSBs per degrees/second*/
	int sensitivity;

	icm4268x_emul_get_gyro_settings(target, &fs_mdps, &sensitivity, shift);

	/* Reduce the actual range of gyroscope values. Some full-scale ranges actually exceed the
	 * size of an int16 by a small margin. For example, FS_SEL=0 has a +/-2000 deg/s range with
	 * 16.4 bits/deg/s sensitivity (Section 3.1, Table 1). This works out to register values of
	 * +/-2000 * 16.4 = +/-32800. This will cause the expected value to get clipped when
	 * setting the register and throw off the actual reading. Therefore, scale down the range
	 * to 99% to avoid the top and bottom edges.
	 */

	fs_mdps *= 0.99;

	/* Epsilon is equal to 1.5 bit-counts worth of error. */
	*epsilon = (3 * SENSOR_PI * Q31_SCALE * 10LL / 1000000LL / 180LL / sensitivity / 2LL) >>
		   *shift;
	*upper = (((fs_mdps * SENSOR_PI / 1000000LL) * Q31_SCALE) / 1000LL / 180LL) >> *shift;
	*lower = -*upper;
}

static int icm4268x_emul_backend_get_sample_range(const struct emul *target,
						  struct sensor_chan_spec ch, q31_t *lower,
						  q31_t *upper, q31_t *epsilon, int8_t *shift)
{
	if (!lower || !upper || !epsilon || !shift) {
		return -EINVAL;
	}

	switch (ch.chan_type) {
	case SENSOR_CHAN_DIE_TEMP:
		/* degrees C = ([16-bit signed temp_data register] / 132.48) + 25 */
		*shift = 9;
		*lower = (int64_t)(-222.342995169 * Q31_SCALE) >> *shift;
		*upper = (int64_t)(272.33544686 * Q31_SCALE) >> *shift;
		*epsilon = (int64_t)(0.0076 * Q31_SCALE) >> *shift;
		break;
	case SENSOR_CHAN_ACCEL_X:
	case SENSOR_CHAN_ACCEL_Y:
	case SENSOR_CHAN_ACCEL_Z:
		icm4268x_emul_get_accel_ranges(target, lower, upper, epsilon, shift);
		break;
	case SENSOR_CHAN_GYRO_X:
	case SENSOR_CHAN_GYRO_Y:
	case SENSOR_CHAN_GYRO_Z:
		icm4268x_emul_get_gyro_ranges(target, lower, upper, epsilon, shift);
		break;
	default:
		return -ENOTSUP;
	}

	return 0;
}

static int icm4268x_emul_backend_set_channel(const struct emul *target, struct sensor_chan_spec ch,
					     const q31_t *value, int8_t shift)
{
	if (!target || !target->data) {
		return -EINVAL;
	}

	struct icm4268x_emul_data *data = target->data;

	int sensitivity;
	uint8_t reg_addr;
	int32_t reg_val;
	int64_t value_unshifted =
		shift < 0 ? ((int64_t)*value >> -shift) : ((int64_t)*value << shift);

	switch (ch.chan_type) {
	case SENSOR_CHAN_DIE_TEMP:
		reg_addr = REG_TEMP_DATA1;
		reg_val = ((value_unshifted - (25 * Q31_SCALE)) * 13248) / (100 * Q31_SCALE);
		break;
	case SENSOR_CHAN_ACCEL_X:
	case SENSOR_CHAN_ACCEL_Y:
	case SENSOR_CHAN_ACCEL_Z:
		switch (ch.chan_type) {
		case SENSOR_CHAN_ACCEL_X:
			reg_addr = REG_ACCEL_DATA_X1;
			break;
		case SENSOR_CHAN_ACCEL_Y:
			reg_addr = REG_ACCEL_DATA_Y1;
			break;
		case SENSOR_CHAN_ACCEL_Z:
			reg_addr = REG_ACCEL_DATA_Z1;
			break;
		default:
			__ASSERT_NO_MSG(false);
			CODE_UNREACHABLE;
		}
		icm4268x_emul_get_accel_settings(target, NULL, &sensitivity, NULL);
		reg_val = ((value_unshifted * sensitivity / Q31_SCALE) * 1000000LL) / SENSOR_G;
		break;
	case SENSOR_CHAN_GYRO_X:
	case SENSOR_CHAN_GYRO_Y:
	case SENSOR_CHAN_GYRO_Z:
		switch (ch.chan_type) {
		case SENSOR_CHAN_GYRO_X:
			reg_addr = REG_GYRO_DATA_X1;
			break;
		case SENSOR_CHAN_GYRO_Y:
			reg_addr = REG_GYRO_DATA_Y1;
			break;
		case SENSOR_CHAN_GYRO_Z:
			reg_addr = REG_GYRO_DATA_Z1;
			break;
		default:
			__ASSERT_NO_MSG(false);
			CODE_UNREACHABLE;
		}
		icm4268x_emul_get_gyro_settings(target, NULL, &sensitivity, NULL);
		reg_val =
			CLAMP((((value_unshifted * sensitivity * 180LL) / Q31_SCALE) * 1000000LL) /
				      SENSOR_PI / 10LL,
			      INT16_MIN, INT16_MAX);
		break;
	default:
		return -ENOTSUP;
	}

	data->reg[reg_addr] = (reg_val >> 8) & 0xFF;
	data->reg[reg_addr + 1] = reg_val & 0xFF;

	/* Set data ready flag */
	data->reg[REG_INT_STATUS] |= BIT_DATA_RDY_INT;

	return 0;
}

static const struct emul_sensor_driver_api icm4268x_emul_sensor_driver_api = {
	.set_channel = icm4268x_emul_backend_set_channel,
	.get_sample_range = icm4268x_emul_backend_get_sample_range,
};

#define ICM4268X_EMUL_DEFINE(n, api)                                                               \
	EMUL_DT_INST_DEFINE(n, icm4268x_emul_init, &icm4268x_emul_data_##n,                        \
			    &icm4268x_emul_cfg_##n, &api, &icm4268x_emul_sensor_driver_api)

#define ICM4268X_EMUL_WHO_AM_I(n)                                                                  \
	COND_CODE_1(DT_INST_NODE_HAS_COMPAT(n, invensense_icm42686), (WHO_AM_I_ICM42686),         \
		    (COND_CODE_1(DT_INST_NODE_HAS_COMPAT(n, invensense_iim42653),                  \
				 (WHO_AM_I_IIM42653),                                              \
				 (COND_CODE_1(DT_INST_NODE_HAS_COMPAT(n, invensense_icm42602),     \
					      (WHO_AM_I_ICM42602), (WHO_AM_I_ICM42688))))))

/* The ICM-42688 and ICM-42602 select +-16 g and +-2000 dps with FS_SEL 0, the others double */
#define ICM4268X_EMUL_FS_SEL0_LOW(n)                                                               \
	(DT_INST_NODE_HAS_COMPAT(n, invensense_icm42688) ||                                        \
	 DT_INST_NODE_HAS_COMPAT(n, invensense_icm42602))

#define ICM4268X_EMUL(n)                                                                           \
	static struct icm4268x_emul_data icm4268x_emul_data_##n;                                   \
	static const struct icm4268x_emul_cfg icm4268x_emul_cfg_##n = {                            \
		.who_am_i = ICM4268X_EMUL_WHO_AM_I(n),                                             \
		.accel_fs_max_g = ICM4268X_EMUL_FS_SEL0_LOW(n) ? 16U : 32U,                        \
		.gyro_fs_max_mdps = ICM4268X_EMUL_FS_SEL0_LOW(n) ? 2000000U : 4000000U,            \
	};                                                                                         \
	ICM4268X_EMUL_DEFINE(n, COND_CODE_1(DT_INST_ON_BUS(n, i2c), (icm4268x_emul_i2c_api),     \
					    (icm4268x_emul_spi_api)))

DT_INST_FOREACH_STATUS_OKAY(ICM4268X_EMUL)

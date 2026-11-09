/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT infineon_tle493d_w2b6

#include "tle493d_w2b6.h"

#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/logging/log.h>

#include <string.h>

LOG_MODULE_REGISTER(tle493d_w2b6, CONFIG_SENSOR_LOG_LEVEL);

#define TLE493D_W2B6_ADDR_A0 0x35U
#define TLE493D_W2B6_ADDR_A1 0x22U
#define TLE493D_W2B6_ADDR_A2 0x78U
#define TLE493D_W2B6_ADDR_A3 0x44U

static uint8_t tle493d_w2b6_byte_parity(uint8_t data)
{
	data ^= data >> 4;
	data ^= data >> 2;
	data ^= data >> 1;
	return data & 1U;
}

static uint8_t tle493d_w2b6_calculate_p_parity(const uint8_t frame[static TLE493D_W2B6_REG_DIAG])
{
	uint8_t parity = 0;

	for (size_t i = TLE493D_W2B6_REG_BX; i < TLE493D_W2B6_REG_DIAG; i++) {
		parity ^= frame[i];
	}

	return tle493d_w2b6_byte_parity(parity) ^ 1U;
}

static uint8_t tle493d_w2b6_calculate_fp_parity(uint8_t mod1_reg, uint8_t mod2_reg)
{
	uint8_t parity = mod1_reg & ~TLE493D_W2B6_MOD1_FP_MASK;

	parity ^= mod2_reg & TLE493D_W2B6_MOD2_FP_PARITY_MASK;

	return tle493d_w2b6_byte_parity(parity) ^ 1U;
}

static uint8_t
tle493d_w2b6_calculate_cp_parity(uint8_t config_reg,
				 const uint8_t regs[static(TLE493D_W2B6_REG_PH + 1U)])
{
	uint8_t parity = config_reg & ~TLE493D_W2B6_CONFIG_CP_MASK;

	for (size_t i = TLE493D_W2B6_REG_XL; i <= TLE493D_W2B6_REG_ZH; i++) {
		parity ^= regs[i];
	}
	parity ^= regs[TLE493D_W2B6_REG_WU] & TLE493D_W2B6_WU_CP_PARITY_MASK;
	parity ^= regs[TLE493D_W2B6_REG_TST] & TLE493D_W2B6_TST_CP_PARITY_MASK;
	parity ^= regs[TLE493D_W2B6_REG_PH] & TLE493D_W2B6_PH_CP_PARITY_MASK;

	return tle493d_w2b6_byte_parity(parity) ^ 1U;
}

int tle493d_w2b6_check_frame(const uint8_t frame[static TLE493D_W2B6_FRAME_SIZE])
{
	uint8_t diag = frame[TLE493D_W2B6_REG_DIAG];

	if (tle493d_w2b6_calculate_p_parity(frame) != FIELD_GET(TLE493D_W2B6_DIAG_P_MASK, diag)) {
		LOG_ERR("data parity invalid");
		return -EIO;
	}

	if ((diag & (TLE493D_W2B6_DIAG_FF_MASK | TLE493D_W2B6_DIAG_CF_MASK)) !=
	    (TLE493D_W2B6_DIAG_FF_MASK | TLE493D_W2B6_DIAG_CF_MASK)) {
		LOG_ERR("mode/config parity invalid");
		return -EIO;
	}

	if ((diag & (TLE493D_W2B6_DIAG_PD0 | TLE493D_W2B6_DIAG_PD3)) !=
	    (TLE493D_W2B6_DIAG_PD0 | TLE493D_W2B6_DIAG_PD3)) {
		LOG_ERR("conversion incomplete");
		return -EIO;
	}

	if ((diag & TLE493D_W2B6_DIAG_T) != 0U) {
		LOG_ERR("test flag set");
		return -EIO;
	}

	return 0;
}

static int tle493d_w2b6_read_frame(const struct device *dev,
				   uint8_t frame[static TLE493D_W2B6_FRAME_SIZE])
{
	const struct tle493d_w2b6_config *config = dev->config;
	uint8_t trigger = TLE493D_W2B6_CMD_TRIGGER_WRITE;
	int ret;

	ret = i2c_write_dt(&config->i2c, &trigger, sizeof(trigger));
	if (ret < 0) {
		LOG_ERR("triggering measurement failed: %d", ret);
		return ret;
	}

	ret = i2c_read_dt(&config->i2c, frame, TLE493D_W2B6_FRAME_SIZE);
	if (ret < 0) {
		LOG_ERR("reading measurement failed: %d", ret);
		return ret;
	}

	return tle493d_w2b6_check_frame(frame);
}

static int tle493d_w2b6_sample_fetch(const struct device *dev, enum sensor_channel chan)
{
	struct tle493d_w2b6_data *data = dev->data;
	uint8_t channels = tle493d_w2b6_channel_mask(chan);
	uint8_t frame[TLE493D_W2B6_FRAME_SIZE];
	int ret;

	if (channels == 0U) {
		return -ENOTSUP;
	}

	(void)k_sem_take(&data->lock, K_FOREVER);

	data->channels = 0U;

	ret = tle493d_w2b6_read_frame(dev, frame);
	if (ret == 0) {
		memcpy(data->regs, frame, sizeof(data->regs));
		data->channels = channels;
	}

	k_sem_give(&data->lock);

	return ret;
}

static void tle493d_w2b6_milli_to_sensor_value(int32_t milli, struct sensor_value *val)
{
	val->val1 = milli / 1000;
	val->val2 = (milli % 1000) * 1000;
}

static void tle493d_w2b6_get_magn(const struct device *dev, enum sensor_channel chan,
				  struct sensor_value *val)
{
	const struct tle493d_w2b6_config *config = dev->config;
	const struct tle493d_w2b6_data *data = dev->data;
	int32_t raw = tle493d_w2b6_raw_from_frame(data->regs, chan);

	int32_t mgauss = raw * ((config->sensitivity_mult == 2U)
					? (TLE493D_W2B6_MAGN_MILLI_GAUSS_PER_LSB / 2)
					: TLE493D_W2B6_MAGN_MILLI_GAUSS_PER_LSB);

	tle493d_w2b6_milli_to_sensor_value(mgauss, val);
}

static void tle493d_w2b6_get_temp(const struct device *dev, struct sensor_value *val)
{
	const struct tle493d_w2b6_data *data = dev->data;
	int32_t raw = tle493d_w2b6_raw_from_frame(data->regs, SENSOR_CHAN_DIE_TEMP);

	int32_t mdegc = (raw - TLE493D_W2B6_TEMP_RAW_AT_25C) * TLE493D_W2B6_TEMP_MILLI_C_PER_LSB +
			TLE493D_W2B6_TEMP_25C * 1000;

	tle493d_w2b6_milli_to_sensor_value(mdegc, val);
}

static int tle493d_w2b6_channel_get(const struct device *dev, enum sensor_channel chan,
				    struct sensor_value *val)
{
	struct tle493d_w2b6_data *data = dev->data;
	int ret;

	(void)k_sem_take(&data->lock, K_FOREVER);

	ret = tle493d_w2b6_has_channel(data->channels, chan);
	if (ret < 0) {
		k_sem_give(&data->lock);
		return ret;
	}

	switch (chan) {
	case SENSOR_CHAN_MAGN_X:
	case SENSOR_CHAN_MAGN_Y:
	case SENSOR_CHAN_MAGN_Z:
		tle493d_w2b6_get_magn(dev, chan, val);
		break;
	case SENSOR_CHAN_MAGN_XYZ:
		tle493d_w2b6_get_magn(dev, SENSOR_CHAN_MAGN_X, &val[0]);
		tle493d_w2b6_get_magn(dev, SENSOR_CHAN_MAGN_Y, &val[1]);
		tle493d_w2b6_get_magn(dev, SENSOR_CHAN_MAGN_Z, &val[2]);
		break;
	case SENSOR_CHAN_DIE_TEMP:
		tle493d_w2b6_get_temp(dev, val);
		break;
	default:
		ret = -ENOTSUP;
		break;
	}

	k_sem_give(&data->lock);

	return ret;
}

static DEVICE_API(sensor, tle493d_w2b6_driver_api) = {
	.sample_fetch = tle493d_w2b6_sample_fetch,
	.channel_get = tle493d_w2b6_channel_get,
#ifdef CONFIG_SENSOR_ASYNC_API
	.submit = tle493d_w2b6_submit,
	.get_decoder = tle493d_w2b6_get_decoder,
#endif
};

static int tle493d_w2b6_dummy_read(const struct device *dev)
{
	const struct tle493d_w2b6_config *config = dev->config;
	uint8_t dummy = 0;

	return i2c_read_dt(&config->i2c, &dummy, sizeof(dummy));
}

/* Wait after the I2C reset sequence */
#define TLE493D_W2B6_RESET_DELAY_US 30U

static void tle493d_w2b6_reset(const struct device *dev)
{
	const struct tle493d_w2b6_config *config = dev->config;
	uint8_t buf = 0U;

	/* Reset by keeping SDA high then low.
	 * This is done by sending two 0xFF bytes ((0x7F << 1 | R) = 0xFF)
	 * followed by two 0x00 bytes ((0x00 << 1 | W) = 0x00).
	 */
	for (uint8_t i = 0U; i < 2U; i++) {
		(void)i2c_read(config->i2c.bus, &buf, sizeof(buf), 0x7FU);
	}
	for (uint8_t i = 0U; i < 2U; i++) {
		(void)i2c_write(config->i2c.bus, &buf, sizeof(buf), 0x00U);
	}

	k_busy_wait(TLE493D_W2B6_RESET_DELAY_US);
}

static int tle493d_w2b6_mod1_addr(uint16_t addr, uint8_t *mod1_addr)
{
	switch (addr) {
	case TLE493D_W2B6_ADDR_A0:
		*mod1_addr = TLE493D_W2B6_MOD1_ADDR_A0;
		return 0;
	case TLE493D_W2B6_ADDR_A1:
		*mod1_addr = TLE493D_W2B6_MOD1_ADDR_A1;
		return 0;
	case TLE493D_W2B6_ADDR_A2:
		*mod1_addr = TLE493D_W2B6_MOD1_ADDR_A2;
		return 0;
	case TLE493D_W2B6_ADDR_A3:
		*mod1_addr = TLE493D_W2B6_MOD1_ADDR_A3;
		return 0;
	default:
		return -EINVAL;
	}
}

static bool tle493d_w2b6_mod1_is_valid(const uint8_t regs[TLE493D_W2B6_REG_MOD2 + 1U],
				       uint8_t mod1_reg)
{
	return regs[TLE493D_W2B6_REG_MOD1] == mod1_reg &&
	       (regs[TLE493D_W2B6_REG_DIAG] & TLE493D_W2B6_DIAG_FF_MASK) != 0U;
}

static bool tle493d_w2b6_config_is_valid(const uint8_t regs[TLE493D_W2B6_REG_MOD2 + 1U],
					 uint8_t config_reg)
{
	return regs[TLE493D_W2B6_REG_CONFIG] == config_reg &&
	       (regs[TLE493D_W2B6_REG_DIAG] & TLE493D_W2B6_DIAG_CF_MASK) != 0U;
}

/* Sets the FP parity of mod1_reg for mod2_reg and writes MOD1 */
static int tle493d_w2b6_write_mod1(const struct device *dev, uint8_t *mod1_reg, uint8_t mod2_reg)
{
	const struct tle493d_w2b6_config *config = dev->config;
	int ret;

	*mod1_reg &= ~TLE493D_W2B6_MOD1_FP_MASK;
	if (tle493d_w2b6_calculate_fp_parity(*mod1_reg, mod2_reg) != 0U) {
		*mod1_reg |= TLE493D_W2B6_MOD1_FP_MASK;
	}

	ret = i2c_reg_write_byte_dt(&config->i2c, TLE493D_W2B6_REG_MOD1, *mod1_reg);
	if (ret < 0) {
		LOG_ERR("writing MOD1 failed: %d", ret);
	}

	return ret;
}

static int tle493d_w2b6_init(const struct device *dev)
{
	const struct tle493d_w2b6_config *config = dev->config;
	struct tle493d_w2b6_data *data = dev->data;
	uint8_t regs[TLE493D_W2B6_REG_MOD2 + 1U];
	uint8_t mod1_reg, config_reg;
	int ret;

	(void)k_sem_init(&data->lock, 1, 1);

	if (!i2c_is_ready_dt(&config->i2c)) {
		LOG_ERR_DEVICE_NOT_READY(config->i2c.bus);
		return -ENODEV;
	}

	if (tle493d_w2b6_dummy_read(dev) != 0) {
		LOG_WRN("dummy read failed. resetting device");
		tle493d_w2b6_reset(dev);

		ret = tle493d_w2b6_dummy_read(dev);
		if (ret < 0) {
			LOG_ERR("no response after reset: %d", ret);
			return -EIO;
		}
	}

	ret = tle493d_w2b6_mod1_addr(config->i2c.addr, &mod1_reg);
	if (ret < 0) {
		LOG_ERR("unsupported address 0x%02x", config->i2c.addr);
		return ret;
	}

	mod1_reg |= TLE493D_W2B6_MOD1_PR_1BYTE | TLE493D_W2B6_MOD1_INT_DISABLE |
		    TLE493D_W2B6_MOD1_MODE_MCM;

	ret = tle493d_w2b6_write_mod1(dev, &mod1_reg, 0U);
	if (ret < 0) {
		return ret;
	}

	ret = i2c_read_dt(&config->i2c, regs, ARRAY_SIZE(regs));
	if (ret < 0) {
		LOG_ERR("reading regs failed: %d", ret);
		return ret;
	}

	/* MOD2 keeps its value over an MCU reset, write MOD1 again if it changes the FP parity */
	if (regs[TLE493D_W2B6_REG_MOD2] != 0U) {
		ret = tle493d_w2b6_write_mod1(dev, &mod1_reg, regs[TLE493D_W2B6_REG_MOD2]);
		if (ret < 0) {
			return ret;
		}
	}

	config_reg = TLE493D_W2B6_CONFIG_TRIG_NONE;
	config_reg |= config->sensitivity_mult == 2U ? TLE493D_W2B6_CONFIG_X2_MASK : 0U;

	if (tle493d_w2b6_calculate_cp_parity(config_reg, regs) != 0U) {
		config_reg |= TLE493D_W2B6_CONFIG_CP_MASK;
	}

	ret = i2c_reg_write_byte_dt(&config->i2c, TLE493D_W2B6_REG_CONFIG, config_reg);
	if (ret < 0) {
		LOG_ERR("writing CONFIG failed: %d", ret);
		return ret;
	}

	ret = i2c_read_dt(&config->i2c, regs, ARRAY_SIZE(regs));
	if (ret < 0) {
		LOG_ERR("reading regs failed: %d", ret);
		return ret;
	}

	if (!tle493d_w2b6_mod1_is_valid(regs, mod1_reg)) {
		LOG_ERR("MOD1 invalid");
		return -EIO;
	}

	if (!tle493d_w2b6_config_is_valid(regs, config_reg)) {
		LOG_ERR("CONFIG invalid");
		return -EIO;
	}

	return 0;
}

#ifdef CONFIG_SENSOR_ASYNC_API
#define TLE493D_W2B6_RTIO_DEFINE(inst)                                                             \
	RTIO_DEFINE(tle493d_w2b6_rtio_ctx_##inst, 4, 4);                                           \
	I2C_DT_IODEV_DEFINE(tle493d_w2b6_rtio_iodev_##inst, DT_DRV_INST(inst))
#define TLE493D_W2B6_RTIO_CONFIG(inst)                                                             \
	.rtio_ctx = &tle493d_w2b6_rtio_ctx_##inst, .rtio_iodev = &tle493d_w2b6_rtio_iodev_##inst,
#else
#define TLE493D_W2B6_RTIO_DEFINE(inst)
#define TLE493D_W2B6_RTIO_CONFIG(inst)
#endif

#define TLE493D_W2B6_DEFINE(inst)                                                                  \
	TLE493D_W2B6_RTIO_DEFINE(inst);                                                            \
	static struct tle493d_w2b6_data tle493d_w2b6_data_##inst;                                  \
	static const struct tle493d_w2b6_config tle493d_w2b6_config_##inst = {                     \
		.i2c = I2C_DT_SPEC_INST_GET(inst),                                                 \
		.sensitivity_mult = DT_INST_PROP(inst, sensitivity_mult),                          \
		TLE493D_W2B6_RTIO_CONFIG(inst)};                                                   \
	SENSOR_DEVICE_DT_INST_DEFINE(inst, tle493d_w2b6_init, NULL, &tle493d_w2b6_data_##inst,     \
				     &tle493d_w2b6_config_##inst, POST_KERNEL,                     \
				     CONFIG_SENSOR_INIT_PRIORITY, &tle493d_w2b6_driver_api);

DT_INST_FOREACH_STATUS_OKAY(TLE493D_W2B6_DEFINE)

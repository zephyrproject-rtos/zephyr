/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Swarovski Optik AG & Co. KG
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ADS7142_TEST_COMMON_H_
#define ADS7142_TEST_COMMON_H_

#include <zephyr/device.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/ztest.h>

#include <zephyr/drivers/sensor/ads7142.h>

#ifdef CONFIG_EMUL_ADS7142
#include <zephyr/drivers/emul.h>
#include "ads7142_emul.h"
#endif

#define ADS7142_NODE    DT_NODELABEL(ads7142)
#define ADS7142_AVDD_UV ((int64_t)DT_PROP(ADS7142_NODE, avdd_microvolt))
#define ADS7142_DUAL    DT_PROP(ADS7142_NODE, dual_channel)

#define CHAN_CH0 ((enum sensor_channel)SENSOR_CHAN_ADS7142_VOLTAGE_CH0)
#define CHAN_CH1 ((enum sensor_channel)SENSOR_CHAN_ADS7142_VOLTAGE_CH1)

/* Smallest voltage that still maps to code 0xFFF (driver truncates) */
#define FULL_SCALE_UV (ADS7142_AVDD_UV * 4095 / 4096 + 1)

static const struct device *const ads = DEVICE_DT_GET(ADS7142_NODE);

static inline int set_attr_uv(enum sensor_channel chan, enum sensor_attribute attr, int64_t uv)
{
	struct sensor_value val;

	sensor_value_from_micro(&val, uv);
	return sensor_attr_set(ads, chan, attr, &val);
}

/* Read a register directly over I2C, bypassing the driver (works on emulator and chip) */
static inline uint8_t read_reg_raw(uint8_t reg)
{
	static const struct i2c_dt_spec i2c = I2C_DT_SPEC_GET(ADS7142_NODE);
	const uint8_t cmd[2] = {0x10 /* single register read */, reg};
	uint8_t val = 0;

	zassert_ok(i2c_write_read_dt(&i2c, cmd, sizeof(cmd), &val, 1));
	return val;
}

#ifdef CONFIG_EMUL_ADS7142
#define ads_emul EMUL_DT_GET(ADS7142_NODE)

/* Volts to code the way the chip quantises: code = V * 4096 / AVDD */
static inline uint16_t uv_to_code(int64_t uv)
{
	return (uint16_t)((uv * 4096) / ADS7142_AVDD_UV);
}

static inline void set_input_uv(uint8_t ch, int64_t uv)
{
	ads7142_emul_set_input(ads_emul, ch, uv_to_code(uv));
}

static inline uint8_t emul_reg(uint8_t reg)
{
	return ads7142_emul_reg(ads_emul, reg);
}
#endif /* CONFIG_EMUL_ADS7142 */

#endif /* ADS7142_TEST_COMMON_H_ */

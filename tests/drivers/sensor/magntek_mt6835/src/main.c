/*
 * Copyright (c) 2026 Enbo Fan
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/ztest.h>

#include "mt6835.h"
#include "mt6835_emul.h"

#define MT6835_NODE  DT_NODELABEL(mt6835_dev)
#define MT6826S_NODE DT_NODELABEL(mt6826s_dev)

static const struct device *const mt6835_dev = DEVICE_DT_GET(MT6835_NODE);
static const struct device *const mt6826s_dev = DEVICE_DT_GET(MT6826S_NODE);
static const struct emul *const mt6835_emul = EMUL_DT_GET(MT6835_NODE);
static const struct emul *const mt6826s_emul = EMUL_DT_GET(MT6826S_NODE);

static void reset_emul_runtime_state(void)
{
	mt6835_emul_set_angle(mt6835_emul, 0U);
	mt6835_emul_set_status(mt6835_emul, 0U);
	mt6835_emul_set_crc_corrupt(mt6835_emul, 0U);

	mt6835_emul_set_angle(mt6826s_emul, 0U);
	mt6835_emul_set_status(mt6826s_emul, 0U);
	mt6835_emul_set_crc_corrupt(mt6826s_emul, 0U);
}

static void before_test(void *fixture)
{
	ARG_UNUSED(fixture);

	zassert_true(device_is_ready(mt6835_dev), "MT6835 device not ready");
	zassert_true(device_is_ready(mt6826s_dev), "MT6826S device not ready");
	reset_emul_runtime_state();
}

ZTEST(magntek_mt6835, test_init_register_configuration)
{
	/*
	 * MT6835 DTS specifies rotation-direction="cw" (BIT(3)), hysteresis=4, bandwidth=7.
	 * Reserved upper bits (0xA0 in 0x00D, 0x80 in 0x011) must be preserved via RMW.
	 */
	zassert_equal(mt6835_emul_get_reg(mt6835_emul, MT6835_REG_ROT_HYST), 0xA0U | BIT(3) | 4U,
		      "MT6835 reg 0x00D mismatch");
	zassert_equal(mt6835_emul_get_reg(mt6835_emul, MT6835_REG_BW), 0x80U | 7U,
		      "MT6835 reg 0x011 mismatch");

	/* MT6826S omits optional DTS props: power-on defaults must remain untouched */
	zassert_equal(mt6835_emul_get_reg(mt6826s_emul, MT6835_REG_ROT_HYST), 0xA0U | 0x01U,
		      "MT6826S reg 0x00D modified unexpectedly");
	zassert_equal(mt6835_emul_get_reg(mt6826s_emul, MT6835_REG_BW), 0x80U | 0x05U,
		      "MT6826S reg 0x011 modified unexpectedly");
}

ZTEST(magntek_mt6835, test_mt6835_angle_conversion)
{
	struct sensor_value val;
	const struct {
		uint32_t raw;
		int32_t exp_val1;
		int32_t exp_val2;
	} cases[] = {
		{0U, 0, 0},
		{1U, 0, 171},
		{BIT(20), 180, 0},
		{BIT(21) - 1U, 359, 999828},
	};

	for (size_t i = 0; i < ARRAY_SIZE(cases); i++) {
		mt6835_emul_set_angle(mt6835_emul, cases[i].raw);
		zassert_ok(sensor_sample_fetch(mt6835_dev));
		zassert_ok(sensor_channel_get(mt6835_dev, SENSOR_CHAN_ROTATION, &val));
		zassert_equal(val.val1, cases[i].exp_val1, "case %zu val1 mismatch", i);
		zassert_equal(val.val2, cases[i].exp_val2, "case %zu val2 mismatch", i);
	}
}

ZTEST(magntek_mt6835, test_mt6826s_angle_conversion)
{
	struct sensor_value val;
	const struct {
		uint32_t raw;
		int32_t exp_val1;
		int32_t exp_val2;
	} cases[] = {
		{0U, 0, 0},
		{1U, 0, 10986},
		{BIT(14), 180, 0},
		{BIT(15) - 1U, 359, 989013},
	};

	for (size_t i = 0; i < ARRAY_SIZE(cases); i++) {
		mt6835_emul_set_angle(mt6826s_emul, cases[i].raw);
		zassert_ok(sensor_sample_fetch_chan(mt6826s_dev, SENSOR_CHAN_ROTATION));
		zassert_ok(sensor_channel_get(mt6826s_dev, SENSOR_CHAN_ROTATION, &val));
		zassert_equal(val.val1, cases[i].exp_val1, "case %zu val1 mismatch", i);
		zassert_equal(val.val2, cases[i].exp_val2, "case %zu val2 mismatch", i);
	}
}

ZTEST(magntek_mt6835, test_crc_error_preserves_last_sample)
{
	struct sensor_value val;

	/* First fetch a valid 180.0 deg reading */
	mt6835_emul_set_angle(mt6835_emul, BIT(20));
	zassert_ok(sensor_sample_fetch(mt6835_dev));

	/* Corrupt CRC on next reading with different angle */
	mt6835_emul_set_angle(mt6835_emul, BIT(19));
	mt6835_emul_set_crc_corrupt(mt6835_emul, 0x01U);
	zassert_equal(sensor_sample_fetch(mt6835_dev), -EIO);

	/* Cached sample must remain the last valid reading */
	zassert_ok(sensor_channel_get(mt6835_dev, SENSOR_CHAN_ROTATION, &val));
	zassert_equal(val.val1, 180);
	zassert_equal(val.val2, 0);
}

ZTEST(magntek_mt6835, test_status_warnings)
{
	struct sensor_value val;

	mt6835_emul_set_angle(mt6835_emul, BIT(19));

	/* Under-voltage warning must fail fetch with -EIO */
	mt6835_emul_set_status(mt6835_emul, MT6835_STATUS_UNDERVOLTAGE);
	zassert_equal(sensor_sample_fetch(mt6835_dev), -EIO);

	/* Weak magnetic field warning must fail fetch with -EIO */
	mt6835_emul_set_status(mt6835_emul, MT6835_STATUS_WEAK_MAG);
	zassert_equal(sensor_sample_fetch(mt6835_dev), -EIO);

	/* Overspeed warning logs a warning but still updates the reading */
	mt6835_emul_set_status(mt6835_emul, MT6835_STATUS_OVERSPEED);
	zassert_ok(sensor_sample_fetch(mt6835_dev));
	zassert_ok(sensor_channel_get(mt6835_dev, SENSOR_CHAN_ROTATION, &val));
	zassert_equal(val.val1, 90);
	zassert_equal(val.val2, 0);
}

ZTEST(magntek_mt6835, test_zero_offset_attribute)
{
	struct sensor_value set_val;
	struct sensor_value get_val;

	/* Set 90.0 deg offset -> 12-bit code 1024 (0x400) */
	set_val.val1 = 90;
	set_val.val2 = 0;
	zassert_ok(sensor_attr_set(mt6835_dev, SENSOR_CHAN_ROTATION, SENSOR_ATTR_OFFSET, &set_val));
	zassert_equal(mt6835_emul_get_reg(mt6835_emul, MT6835_REG_ZERO_POS_MSB), 0x40U);
	/* Lower 4 bits (0x05) of register 0x00A must be preserved */
	zassert_equal(mt6835_emul_get_reg(mt6835_emul, MT6835_REG_ZERO_POS_LSB), 0x05U);

	zassert_ok(sensor_attr_get(mt6835_dev, SENSOR_CHAN_ROTATION, SENSOR_ATTR_OFFSET, &get_val));
	zassert_equal(get_val.val1, 90);
	zassert_equal(get_val.val2, 0);

	/* Invalid out-of-range offsets must fail with -EINVAL */
	set_val.val1 = 360;
	set_val.val2 = 0;
	zassert_equal(
		sensor_attr_set(mt6835_dev, SENSOR_CHAN_ROTATION, SENSOR_ATTR_OFFSET, &set_val),
		-EINVAL);

	set_val.val1 = -1;
	set_val.val2 = 0;
	zassert_equal(
		sensor_attr_set(mt6835_dev, SENSOR_CHAN_ROTATION, SENSOR_ATTR_OFFSET, &set_val),
		-EINVAL);
}

ZTEST(magntek_mt6835, test_unsupported_channels_and_attributes)
{
	struct sensor_value val = {0, 0};

	zassert_equal(sensor_sample_fetch_chan(mt6835_dev, SENSOR_CHAN_AMBIENT_TEMP), -ENOTSUP);
	zassert_equal(sensor_channel_get(mt6835_dev, SENSOR_CHAN_AMBIENT_TEMP, &val), -ENOTSUP);
	zassert_equal(
		sensor_attr_set(mt6835_dev, SENSOR_CHAN_AMBIENT_TEMP, SENSOR_ATTR_OFFSET, &val),
		-ENOTSUP);
	zassert_equal(
		sensor_attr_set(mt6835_dev, SENSOR_CHAN_ROTATION, SENSOR_ATTR_FULL_SCALE, &val),
		-ENOTSUP);
	zassert_equal(
		sensor_attr_get(mt6835_dev, SENSOR_CHAN_ROTATION, SENSOR_ATTR_FULL_SCALE, &val),
		-ENOTSUP);
}

ZTEST_SUITE(magntek_mt6835, NULL, NULL, before_test, NULL, NULL);

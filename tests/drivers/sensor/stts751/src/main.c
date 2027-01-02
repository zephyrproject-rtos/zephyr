/*
 * Copyright (c) 2026 Aurik Disler
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT st_stts751

#include <zephyr/device.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/i2c_emul.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/ztest.h>

#define REG_TEMP_HIGH       0x00
#define REG_TEMP_LOW        0x02
#define REG_MANUFACTURER_ID 0xfe
#define MANUFACTURER_ID_ST  0x53

static const struct device *const dev = DEVICE_DT_GET(DT_NODELABEL(stts751));

static uint8_t regs[UINT8_MAX + 1] = {
	[REG_MANUFACTURER_ID] = MANUFACTURER_ID_ST,
};

static int stts751_emul_transfer(const struct emul *target, struct i2c_msg *msgs, int num_msgs,
				 int addr)
{
	ARG_UNUSED(target);
	ARG_UNUSED(addr);

	/* The driver only reads and writes single registers */
	if (num_msgs != 2 || msgs[0].len != 1 || msgs[1].len != 1) {
		return -EIO;
	}

	if ((msgs[1].flags & I2C_MSG_READ) != 0) {
		msgs[1].buf[0] = regs[msgs[0].buf[0]];
	} else {
		regs[msgs[0].buf[0]] = msgs[1].buf[0];
	}

	return 0;
}

static const struct i2c_emul_api stts751_emul_api = {
	.transfer = stts751_emul_transfer,
};

static int stts751_emul_init(const struct emul *target, const struct device *parent)
{
	ARG_UNUSED(target);
	ARG_UNUSED(parent);

	return 0;
}

EMUL_DT_INST_DEFINE(0, stts751_emul_init, NULL, NULL, &stts751_emul_api, NULL);

/* High byte: signed degrees C. Low byte: fraction, bit 7 is 1/2 and bit 5 is 1/8 degree C. */
static void check_temp(uint8_t high, uint8_t low, int32_t val1, int32_t val2)
{
	struct sensor_value val;

	regs[REG_TEMP_HIGH] = high;
	regs[REG_TEMP_LOW] = low;

	zassert_ok(sensor_sample_fetch(dev));
	zassert_ok(sensor_channel_get(dev, SENSOR_CHAN_AMBIENT_TEMP, &val));
	zexpect_equal(val.val1, val1, "0x%02x%02x: val1 is %d, expected %d", high, low, val.val1,
		      val1);
	zexpect_equal(val.val2, val2, "0x%02x%02x: val2 is %d, expected %d", high, low, val.val2,
		      val2);
}

ZTEST(stts751, test_whole_degrees)
{
	check_temp(0x00, 0x00, 0, 0);
	check_temp(0x19, 0x00, 25, 0);
	check_temp(0x7d, 0x00, 125, 0);
	check_temp(0xff, 0x00, -1, 0);
	check_temp(0xd8, 0x00, -40, 0);
}

ZTEST(stts751, test_fractions)
{
	check_temp(0x19, 0x20, 25, 125000);
	check_temp(0x19, 0x40, 25, 250000);
	check_temp(0x19, 0x80, 25, 500000);
	check_temp(0x19, 0xe0, 25, 875000);
	check_temp(0xff, 0x80, 0, -500000);
	check_temp(0xfe, 0xe0, -1, -125000);
}

static void *stts751_setup(void)
{
	zassert_true(device_is_ready(dev));

	return NULL;
}

ZTEST_SUITE(stts751, NULL, stts751_setup, NULL, NULL, NULL);

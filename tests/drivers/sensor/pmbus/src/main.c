/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Linumiz
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/pmbus.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/init.h>
#include <zephyr/ztest.h>

#include "fake_pmbus_dev.h"

/* Pages 0 and 1 of a device with two pages, and a device with a single page */
static const struct device *const sensor0 = DEVICE_DT_GET(DT_NODELABEL(sensor0));
static const struct device *const sensor1 = DEVICE_DT_GET(DT_NODELABEL(sensor1));
static const struct device *const sensor2 = DEVICE_DT_GET(DT_NODELABEL(sensor2));

static struct fake_pmbus_dev fake1;
static struct fake_pmbus_dev fake2;

static int boot_clear_faults;
static int boot_page_writes;

static int64_t get_milli(const struct device *sensor, enum sensor_channel chan)
{
	struct sensor_value val;

	zassert_ok(sensor_channel_get(sensor, chan, &val));

	return sensor_value_to_milli(&val);
}

ZTEST(pmbus_sensor, test_init)
{
	zassert_true(device_is_ready(sensor0));
	zassert_true(device_is_ready(sensor1));
	zassert_true(device_is_ready(sensor2));
	zassert_equal(boot_clear_faults, 0);

	/* The device with a single page is accessed without PAGE */
	zassert_equal(boot_page_writes, 0);
}

ZTEST(pmbus_sensor, test_fetch_all)
{
	struct sensor_value val;

	fake1.regs[0][PMBUS_READ_VOUT] = 0x0D9A;
	fake1.regs[0][PMBUS_READ_IOUT] = 0xE0C8;
	fake1.regs[0][PMBUS_READ_POUT] = 0x0828;
	fake1.regs[0][PMBUS_READ_TEMPERATURE_1] = 0xF84B;

	zassert_ok(sensor_sample_fetch(sensor0));

	zassert_ok(sensor_channel_get(sensor0, SENSOR_CHAN_VOLTAGE, &val));
	zassert_equal(val.val1, 6);
	zassert_equal(val.val2, 801000);

	zassert_equal(get_milli(sensor0, SENSOR_CHAN_CURRENT), 12500);
	zassert_equal(get_milli(sensor0, SENSOR_CHAN_POWER), 80000);
	zassert_equal(get_milli(sensor0, SENSOR_CHAN_AMBIENT_TEMP), 37500);

	zassert_equal(fake1.clear_faults, 0);
	zassert_equal(fake1.cml, 0);
}

ZTEST(pmbus_sensor, test_pages)
{
	fake1.regs[0][PMBUS_READ_IOUT] = 0xE0C8;
	fake1.regs[1][PMBUS_READ_IOUT] = 0x007D;

	zassert_ok(sensor_sample_fetch(sensor0));
	zassert_ok(sensor_sample_fetch(sensor1));

	zassert_equal(get_milli(sensor0, SENSOR_CHAN_CURRENT), 12500);
	zassert_equal(get_milli(sensor1, SENSOR_CHAN_CURRENT), 125000);
	zassert_not_equal(fake1.page_writes, 0);
}

ZTEST(pmbus_sensor, test_single_page)
{
	fake2.regs[0][PMBUS_READ_VOUT] = 0x0D9A;

	zassert_ok(sensor_sample_fetch(sensor2));
	zassert_equal(get_milli(sensor2, SENSOR_CHAN_VOLTAGE), 6801);
	zassert_equal(fake2.page_writes, 0);
}

ZTEST(pmbus_sensor, test_fetch_channel)
{
	fake1.regs[0][PMBUS_READ_VOUT] = 0x0D9A;
	fake1.regs[0][PMBUS_READ_IOUT] = 0xE0C8;
	zassert_ok(sensor_sample_fetch(sensor0));

	fake1.regs[0][PMBUS_READ_VOUT] = 0x0000;
	fake1.regs[0][PMBUS_READ_IOUT] = 0x0000;
	zassert_ok(sensor_sample_fetch_chan(sensor0, SENSOR_CHAN_CURRENT));

	zassert_equal(get_milli(sensor0, SENSOR_CHAN_CURRENT), 0);
	zassert_equal(get_milli(sensor0, SENSOR_CHAN_VOLTAGE), 6801);
}

ZTEST(pmbus_sensor, test_fetch_error)
{
	struct sensor_value val;

	zassert_equal(sensor_sample_fetch_chan(sensor0, SENSOR_CHAN_DIE_TEMP), -ENOTSUP);
	zassert_equal(sensor_channel_get(sensor0, SENSOR_CHAN_DIE_TEMP, &val), -ENOTSUP);

	atomic_set_bit(fake1.nack, PMBUS_READ_IOUT);
	zassert_equal(sensor_sample_fetch(sensor0), -EIO);
	zassert_equal(sensor_sample_fetch_chan(sensor0, SENSOR_CHAN_CURRENT), -EIO);
	zassert_ok(sensor_sample_fetch_chan(sensor0, SENSOR_CHAN_VOLTAGE));

	fake1.absent = true;
	zassert_equal(sensor_sample_fetch_chan(sensor0, SENSOR_CHAN_VOLTAGE), -EIO);
}

static void before(void *fixture)
{
	ARG_UNUSED(fixture);

	fake_pmbus_dev_reset(&fake1);
	fake_pmbus_dev_reset(&fake2);
}

static void *setup(void)
{
	boot_clear_faults = fake1.clear_faults + fake2.clear_faults;
	boot_page_writes = fake2.page_writes;

	return NULL;
}

/* The sensors probe the fakes in their init, so register them before */
static int register_fakes(void)
{
	int ret;

	ret = fake_pmbus_dev_register(&fake1, DEVICE_DT_GET(DT_NODELABEL(i2c_fake1)),
				      DT_REG_ADDR(DT_NODELABEL(pmbus1)), 2, 0x17);
	if (ret < 0) {
		return ret;
	}

	return fake_pmbus_dev_register(&fake2, DEVICE_DT_GET(DT_NODELABEL(i2c_fake2)),
				       DT_REG_ADDR(DT_NODELABEL(pmbus2)), 1, 0x17);
}

BUILD_ASSERT(CONFIG_I2C_INIT_PRIORITY < 60 && CONFIG_SENSOR_INIT_PRIORITY > 60);
SYS_INIT(register_fakes, POST_KERNEL, 60);

ZTEST_SUITE(pmbus_sensor, NULL, setup, before, NULL, NULL);

/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/emul.h>
#include <zephyr/drivers/i2c_emul.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/ztest.h>

#define NODE       DT_NODELABEL(monitor)
#define REG_CONFIG 0
#define REG_BUS    2
#define REG_CALIB  5
#define CNVR       BIT(1)
#define MAX_READS  100

static const struct device *const sensor = DEVICE_DT_GET(NODE);
static uint16_t regs[REG_CALIB + 1];
static unsigned int bus_reads;
static unsigned int ready_on_read;
static bool fail_retry;
static bool preempt;

static int transfer(const struct emul *target, struct i2c_msg *msgs, int count, int addr)
{
	uint8_t reg;

	if (count < 1 || !msgs[0].len || (msgs[0].flags & I2C_MSG_READ)) {
		return -EINVAL;
	}

	reg = msgs[0].buf[0];

	if (count == 1 && msgs[0].len == 3 && (reg == REG_CONFIG || reg == REG_CALIB)) {
		regs[reg] = sys_get_be16(&msgs[0].buf[1]);
		return 0;
	}

	if (count != 2 || msgs[0].len != 1 || !(msgs[1].flags & I2C_MSG_READ) || msgs[1].len != 2 ||
	    reg >= ARRAY_SIZE(regs)) {
		return -EINVAL;
	}

	if (reg == REG_BUS) {
		/* Bound polling even if the driver loses its timeout. */
		if (++bus_reads > MAX_READS) {
			return -ELOOP;
		}
		if (bus_reads == ready_on_read) {
			regs[REG_BUS] |= CNVR;
		}
		if (bus_reads == 2 && fail_retry) {
			return -EIO;
		}
	}
	sys_put_be16(regs[reg], msgs[1].buf);
	if (reg == REG_BUS && bus_reads == 1 && preempt) {
		/* The conversion ends while the thread is off the CPU. */
		regs[REG_BUS] |= CNVR;
		/* Cross the deadline even at 100 ticks per second. */
		k_sleep(K_MSEC(30));
	}
	return 0;
}

static int init_emul(const struct emul *target, const struct device *parent)
{
	return 0;
}

static struct i2c_emul_api api = {.transfer = transfer};
EMUL_DT_DEFINE(NODE, init_emul, NULL, NULL, &api, NULL);

/* A zero ready_on_read leaves CNVR clear for the entire conversion. */
static void before(void *fixture)
{
	zassert_true(device_is_ready(sensor));
	regs[REG_BUS] = 1000U << 3; /* 1000 counts at 4 mV per count */
	bus_reads = 0;
	ready_on_read = 0;
	fail_retry = false;
	preempt = false;
}

static void check_conversion(unsigned int ready_at)
{
	struct sensor_value voltage;

	ready_on_read = ready_at;
	zassert_ok(sensor_sample_fetch(sensor));
	zassert_true(bus_reads >= ready_at);
	zassert_ok(sensor_channel_get(sensor, SENSOR_CHAN_VOLTAGE, &voltage));
	zassert_equal(voltage.val1, 4);
	zassert_equal(voltage.val2, 0);
}

ZTEST(ina219, test_normal)
{
	check_conversion(1);
}

ZTEST(ina219, test_stuck_cnvr)
{
	zassert_equal(sensor_sample_fetch(sensor), -ETIMEDOUT);
	zassert_true(bus_reads > 1);
}

ZTEST(ina219, test_recovery)
{
	zassert_equal(sensor_sample_fetch(sensor), -ETIMEDOUT);
	bus_reads = 0;
	check_conversion(1);
}

ZTEST(ina219, test_retry_error)
{
	fail_retry = true;
	zassert_equal(sensor_sample_fetch(sensor), -EIO);
	zassert_equal(bus_reads, 2);
}

ZTEST(ina219, test_delayed_conversion)
{
	check_conversion(2);
}

ZTEST(ina219, test_ready_while_preempted)
{
	preempt = true;
	check_conversion(0);
	zassert_true(bus_reads > 1);
}

ZTEST_SUITE(ina219, NULL, NULL, before, NULL, NULL);

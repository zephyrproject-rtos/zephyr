/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/emul.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/i2c_emul.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/ztest.h>

#define INA3221_NODE DT_NODELABEL(ina3221)
#define REG_CONFIG   0x00U
#define REG_BUS_V1   0x02U
#define REG_MASK     0x0fU
#define REG_MANUF_ID 0xfeU
#define REG_CHIP_ID  0xffU

static const struct device *const dev = DEVICE_DT_GET(INA3221_NODE);
static struct {
	uint16_t config;
	uint8_t polls;
	uint8_t bus_reads;
	int poll_error;
} state;

static int emul_init(const struct emul *target, const struct device *parent)
{
	return 0;
}

static int transfer(const struct emul *target, struct i2c_msg *msgs, int count, int addr)
{
	uint16_t value;

	if ((count == 1) && (msgs[0].len == 3U) && (msgs[0].buf[0] == REG_CONFIG)) {
		state.config = sys_get_be16(&msgs[0].buf[1]);
		return 0;
	}

	if ((count != 2) || (msgs[0].len != 1U) || (msgs[1].len != 2U) ||
	    ((msgs[1].flags & I2C_MSG_READ) == 0U)) {
		return -EIO;
	}

	switch (msgs[0].buf[0]) {
	case REG_MANUF_ID:
		value = 0x5449U;
		break;
	case REG_CHIP_ID:
		value = 0x3220U;
		break;
	case REG_CONFIG:
		value = state.config;
		break;
	case REG_MASK:
		state.polls++;
		if (state.poll_error != 0) {
			return state.poll_error;
		}
		/* First conversion-ready read succeeds but reports busy. */
		value = (state.polls == 1U) ? 0U : BIT(0);
		break;
	case REG_BUS_V1:
		state.bus_reads++;
		value = 625U << 3; /* 625 counts at 8 mV per count */
		break;
	default:
		return -EIO;
	}

	sys_put_be16(value, msgs[1].buf);
	return 0;
}

static struct i2c_emul_api api = {
	.transfer = transfer,
};

EMUL_DT_DEFINE(INA3221_NODE, emul_init, NULL, NULL, &api, NULL);

static void before(void *fixture)
{
	zassert_true(device_is_ready(dev));
	state.polls = 0U;
	state.bus_reads = 0U;
	state.poll_error = 0;
}

ZTEST(ina3221, test_conversion_ready_read_error)
{
	int ret;

	state.poll_error = -EIO;
	ret = sensor_sample_fetch_chan(dev, SENSOR_CHAN_VOLTAGE);

	zassert_equal(ret, -EIO, "returned %d after %u polls", ret, state.polls);
	zassert_equal(state.polls, 1U);
	zassert_equal(state.bus_reads, 0U);
}

ZTEST(ina3221, test_busy_then_ready)
{
	struct sensor_value voltage;

	zassert_ok(sensor_sample_fetch_chan(dev, SENSOR_CHAN_VOLTAGE));
	zassert_equal(state.polls, 2U);
	zassert_equal(state.bus_reads, 1U);
	zassert_ok(sensor_channel_get(dev, SENSOR_CHAN_VOLTAGE, &voltage));
	zassert_equal(sensor_value_to_milli(&voltage), 5000);
}

ZTEST_SUITE(ina3221, NULL, NULL, before, NULL, NULL);

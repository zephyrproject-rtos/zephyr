/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#include <zephyr/drivers/emul.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/i2c_emul.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/ztest.h>

#define ENS160_NODE       DT_NODELABEL(ens160)
#define REG_PART_ID       0x00U
#define REG_DEVICE_STATUS 0x20U
#define REG_DATA_AQI      0x21U
#define REG_DATA_TVOC     0x22U
#define REG_DATA_ECO2     0x24U
#define REG_GPR_READ4     0x4cU
#define STATUS_NEWDAT     BIT(1)

static const struct device *const dev = DEVICE_DT_GET(ENS160_NODE);
static struct {
	uint8_t polls;
	uint8_t data_reads;
	int poll_error;
} state;

static int emul_init(const struct emul *target, const struct device *parent)
{
	return 0;
}

static int transfer(const struct emul *target, struct i2c_msg *msgs, int count, int addr)
{
	/* Register writes are accepted and ignored. */
	if ((count == 1) && ((msgs[0].flags & I2C_MSG_READ) == 0U)) {
		return 0;
	}

	if ((count != 2) || (msgs[0].len != 1U) || ((msgs[1].flags & I2C_MSG_READ) == 0U)) {
		return -EIO;
	}

	memset(msgs[1].buf, 0, msgs[1].len);

	switch (msgs[0].buf[0]) {
	case REG_PART_ID:
		sys_put_le16(0x160U, msgs[1].buf);
		break;
	case REG_GPR_READ4:
		break;
	case REG_DEVICE_STATUS:
		state.polls++;
		if (state.poll_error != 0) {
			return state.poll_error;
		}
		/* The first status read succeeds but reports no new data. */
		msgs[1].buf[0] = (state.polls == 1U) ? 0U : STATUS_NEWDAT;
		break;
	case REG_DATA_ECO2:
		state.data_reads++;
		sys_put_le16(400U, msgs[1].buf);
		break;
	case REG_DATA_TVOC:
		state.data_reads++;
		sys_put_le16(50U, msgs[1].buf);
		break;
	case REG_DATA_AQI:
		state.data_reads++;
		msgs[1].buf[0] = 1U;
		break;
	default:
		return -EIO;
	}

	return 0;
}

static struct i2c_emul_api api = {
	.transfer = transfer,
};

EMUL_DT_DEFINE(ENS160_NODE, emul_init, NULL, NULL, &api, NULL);

static void before(void *fixture)
{
	zassert_true(device_is_ready(dev));
	state.polls = 0U;
	state.data_reads = 0U;
	state.poll_error = 0;
}

ZTEST(ens160, test_status_read_error)
{
	int ret;

	state.poll_error = -EIO;
	ret = sensor_sample_fetch(dev);

	zassert_equal(ret, -EIO, "returned %d after %u data reads", ret, state.data_reads);
	zassert_equal(state.polls, 1U);
	zassert_equal(state.data_reads, 0U);
}

ZTEST(ens160, test_busy_then_ready)
{
	struct sensor_value val;

	zassert_ok(sensor_sample_fetch(dev));
	zassert_equal(state.polls, 2U);
	zassert_equal(state.data_reads, 3U);
	zassert_ok(sensor_channel_get(dev, SENSOR_CHAN_CO2, &val));
	zassert_equal(val.val1, 400);
	zassert_ok(sensor_channel_get(dev, SENSOR_CHAN_VOC, &val));
	zassert_equal(val.val1, 50);
}

ZTEST_SUITE(ens160, NULL, NULL, before, NULL, NULL);

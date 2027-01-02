/*
 * Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/drivers/i2c_emul.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#define NCT75_NODE            DT_NODELABEL(nct75)
#define NCT75_REG_TEMPERATURE 0x00

static const struct device *const nct75 = DEVICE_DT_GET(NCT75_NODE);
static uint16_t temperature_reg;

static int nct75_emul_transfer(const struct emul *target, struct i2c_msg *msgs, int num_msgs,
			       int addr)
{
	ARG_UNUSED(target);
	ARG_UNUSED(addr);

	/* Writes to the configuration and one-shot registers do not change the test data */
	if (num_msgs == 2) {
		zassert_equal(msgs[0].buf[0], NCT75_REG_TEMPERATURE);
		zassert_equal(msgs[1].len, sizeof(temperature_reg));
		sys_put_be16(temperature_reg, msgs[1].buf);
	}

	return 0;
}

static int nct75_emul_init(const struct emul *target, const struct device *parent)
{
	ARG_UNUSED(target);
	ARG_UNUSED(parent);

	return 0;
}

static const struct i2c_emul_api nct75_emul_api = {
	.transfer = nct75_emul_transfer,
};

EMUL_DT_DEFINE(NCT75_NODE, nct75_emul_init, NULL, NULL, &nct75_emul_api, NULL);

ZTEST(nct75, test_temperature)
{
	/* Table 6 of the NCT75 datasheet: 12-bit two's complement, left aligned */
	static const struct {
		uint16_t reg;
		int64_t micro_c;
	} vectors[] = {
		{0xC900, -55000000}, {0xE700, -25000000}, {0xFFF0, -62500},
		{0x0000, 0},         {0x0010, 62500},     {0x1900, 25000000},
		{0x4B40, 75250000},  {0x6400, 100000000}, {0x7D00, 125000000},
	};
	struct sensor_value val;

	zassert_true(device_is_ready(nct75));

	ARRAY_FOR_EACH_PTR(vectors, v) {
		temperature_reg = v->reg;

		zassert_ok(sensor_sample_fetch(nct75));
		zassert_ok(sensor_channel_get(nct75, SENSOR_CHAN_AMBIENT_TEMP, &val));
		zexpect_equal(sensor_value_to_micro(&val), v->micro_c, "0x%04x: got %d.%06d",
			      v->reg, val.val1, val.val2);
	}
}

ZTEST_SUITE(nct75, NULL, NULL, NULL, NULL, NULL);

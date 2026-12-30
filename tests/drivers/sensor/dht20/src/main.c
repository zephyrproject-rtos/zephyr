/* SPDX-License-Identifier: Apache-2.0 */

#include <errno.h>
#include <zephyr/device.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/i2c_emul.h>
#include <zephyr/ztest.h>
#include <zephyr/sys/util.h>

struct dht20_emul_data {
	uint8_t status;
	uint32_t status_read_count;
	uint32_t init_write_count;
	uint32_t unexpected_transfer_count;
	bool allow_register_reset;
	uint32_t reset_read_count;
	uint32_t reset_write_count;
};

static const uint8_t reset_regs[] = {0x1B, 0x1C, 0x1E};

static int dht20_emul_transfer(const struct emul *target, struct i2c_msg *msgs, int num_msgs,
			       int addr)
{
	struct dht20_emul_data *data = target->data;

	ARG_UNUSED(addr);

	/* Respond to status requests */
	if (num_msgs == 2 && !(msgs[0].flags & I2C_MSG_READ) && msgs[0].len == 1 &&
	    msgs[0].buf[0] == 0x71 && (msgs[1].flags & I2C_MSG_READ) && msgs[1].len == 1) {
		msgs[1].buf[0] = data->status;
		data->status_read_count++;
		return 0;
	}

	/* Handle AHT20 initialization command */
	if (num_msgs == 1 && !(msgs[0].flags & I2C_MSG_READ) && msgs[0].len == 3 &&
	    msgs[0].buf[0] == 0xBE && msgs[0].buf[1] == 0x08 && msgs[0].buf[2] == 0x00) {
		data->init_write_count++;
		return 0;
	}

	/* Handle register reset write-read operation */
	if (num_msgs == 2 && data->allow_register_reset && !(msgs[0].flags & I2C_MSG_READ) &&
	    msgs[0].len == 3 && data->reset_read_count < ARRAY_SIZE(reset_regs) &&
	    msgs[0].buf[0] == reset_regs[data->reset_read_count] &&
	    data->reset_read_count == data->reset_write_count && msgs[0].buf[1] == 0x00 &&
	    msgs[0].buf[2] == 0x00 && (msgs[1].flags & I2C_MSG_READ) && msgs[1].len == 3) {

		msgs[1].buf[0] = 0x00;
		msgs[1].buf[1] = 0x12;
		msgs[1].buf[2] = 0x34;

		data->reset_read_count++;
		return 0;
	}

	/* Handle register reset write-back operation */
	if (num_msgs == 1 && data->allow_register_reset && !(msgs[0].flags & I2C_MSG_READ) &&
	    msgs[0].len == 3 && data->reset_write_count < ARRAY_SIZE(reset_regs) &&
	    msgs[0].buf[0] == (0xB0 | reset_regs[data->reset_write_count]) &&
	    data->reset_read_count == data->reset_write_count + 1 && msgs[0].buf[1] == 0x12 &&
	    msgs[0].buf[2] == 0x34) {

		data->reset_write_count++;
		return 0;
	}

	data->unexpected_transfer_count++;
	return -EIO;
}

static int dht20_emul_init(const struct emul *target, const struct device *parent)
{
	ARG_UNUSED(target);
	ARG_UNUSED(parent);

	return 0;
}

static const struct i2c_emul_api dht20_emul_api = {
	.transfer = dht20_emul_transfer,
};

static struct dht20_emul_data calibrated_data = {
	.status = 0x08,
};

static struct dht20_emul_data uncalibrated_data = {
	.status = 0x00,
};

static struct dht20_emul_data dht20_reset_data = {
	.status = 0x08,
	.allow_register_reset = true,
};

static struct dht20_emul_data am2301b_reset_data = {
	.status = 0x08,
	.allow_register_reset = true,
};

EMUL_DT_DEFINE(DT_NODELABEL(aht20_calibrated), dht20_emul_init, &calibrated_data, NULL,
	       &dht20_emul_api, NULL);

EMUL_DT_DEFINE(DT_NODELABEL(aht20_uncalibrated), dht20_emul_init, &uncalibrated_data, NULL,
	       &dht20_emul_api, NULL);

EMUL_DT_DEFINE(DT_NODELABEL(dht20_reset), dht20_emul_init, &dht20_reset_data, NULL, &dht20_emul_api,
	       NULL);

EMUL_DT_DEFINE(DT_NODELABEL(am2301b_reset), dht20_emul_init, &am2301b_reset_data, NULL,
	       &dht20_emul_api, NULL);

ZTEST(dht20_init, test_aht20_calibrated)
{
	const struct device *dev = DEVICE_DT_GET(DT_NODELABEL(aht20_calibrated));

	zassert_ok(device_init(dev));
	zassert_equal(calibrated_data.status_read_count, 1);
	zassert_equal(calibrated_data.init_write_count, 0);
	zassert_equal(calibrated_data.unexpected_transfer_count, 0);
}

ZTEST(dht20_init, test_aht20_uncalibrated)
{
	const struct device *dev = DEVICE_DT_GET(DT_NODELABEL(aht20_uncalibrated));

	zassert_ok(device_init(dev));
	zassert_equal(uncalibrated_data.status_read_count, 1);
	zassert_equal(uncalibrated_data.init_write_count, 1);
	zassert_equal(uncalibrated_data.unexpected_transfer_count, 0);
}

ZTEST(dht20_init, test_dht20_reset)
{
	const struct device *dev = DEVICE_DT_GET(DT_NODELABEL(dht20_reset));

	zassert_ok(device_init(dev));
	zassert_equal(dht20_reset_data.status_read_count, 1);
	zassert_equal(dht20_reset_data.init_write_count, 0);
	zassert_equal(dht20_reset_data.reset_read_count, 3);
	zassert_equal(dht20_reset_data.reset_write_count, 3);
	zassert_equal(dht20_reset_data.unexpected_transfer_count, 0);
}

ZTEST(dht20_init, test_am2301b_reset)
{
	const struct device *dev = DEVICE_DT_GET(DT_NODELABEL(am2301b_reset));

	zassert_ok(device_init(dev));
	zassert_equal(am2301b_reset_data.status_read_count, 1);
	zassert_equal(am2301b_reset_data.init_write_count, 0);
	zassert_equal(am2301b_reset_data.reset_read_count, 3);
	zassert_equal(am2301b_reset_data.reset_write_count, 3);
	zassert_equal(am2301b_reset_data.unexpected_transfer_count, 0);
}

ZTEST_SUITE(dht20_init, NULL, NULL, NULL, NULL, NULL);

/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT vnd_i2c_mux_bus

#include <zephyr/device.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

#define TARGET_ADDR 0x10
#define MUX_ADDR    0x70

/* Values of the targets, which all have the same address */
#define ID_70     0xe1
#define ID_71     0xb4
#define ID_NESTED 0x5a

static int bus_configure(const struct device *dev, uint32_t dev_config)
{
	return 0;
}

static int bus_transfer(const struct device *dev, struct i2c_msg *msgs, uint8_t num_msgs,
			uint16_t addr)
{
	static uint8_t control[4];
	uint8_t *buf = msgs[0].buf;

	if (addr == TARGET_ADDR) {
		/* Open-drain bus: the result is the AND of all the connected targets */
		*buf = 0xff;
		if (control[0] != 0) {
			*buf &= ID_70;
		}
		if (control[1] != 0) {
			*buf &= ID_71;
		}
		if (control[2] != 0 && control[3] != 0) {
			*buf &= ID_NESTED;
		}
	} else {
		control[addr - MUX_ADDR] = *buf;
	}

	/* Let the other thread run after every transfer */
	k_msleep(1);

	return 0;
}

static DEVICE_API(i2c, bus_api) = {
	.configure = bus_configure,
	.transfer = bus_transfer,
};

I2C_DEVICE_DT_INST_DEFINE(0, NULL, NULL, NULL, NULL, POST_KERNEL, CONFIG_I2C_INIT_PRIORITY,
			  &bus_api);

static void read_target(void *channel, void *value, void *ret)
{
	*(int *)ret = i2c_read(channel, value, 1, TARGET_ADDR);
}

/* Read through two channels at the same time, each read must reach only its own target */
static void read_both(const struct device *ch_a, uint8_t id_a, const struct device *ch_b,
		      uint8_t id_b)
{
	static K_THREAD_STACK_DEFINE(stack, 1024 + CONFIG_TEST_EXTRA_STACK_SIZE);
	static struct k_thread thread;
	uint8_t value_a;
	uint8_t value_b;
	int ret_a;
	int ret_b;

	k_thread_create(&thread, stack, K_THREAD_STACK_SIZEOF(stack), read_target, (void *)ch_b,
			&value_b, &ret_b, K_PRIO_PREEMPT(0), 0, K_NO_WAIT);
	read_target((void *)ch_a, &value_a, &ret_a);
	zassert_ok(k_thread_join(&thread, K_FOREVER));

	zassert_ok(ret_a);
	zassert_ok(ret_b);
	zexpect_equal(value_a, id_a, "read 0x%02x, not 0x%02x", value_a, id_a);
	zexpect_equal(value_b, id_b, "read 0x%02x, not 0x%02x", value_b, id_b);
}

ZTEST(i2c_tca954x_shared_bus, test_same_bus)
{
	read_both(DEVICE_DT_GET(DT_NODELABEL(ch_70)), ID_70, DEVICE_DT_GET(DT_NODELABEL(ch_71)),
		  ID_71);
}

ZTEST(i2c_tca954x_shared_bus, test_nested)
{
	const struct device *const mux = DEVICE_DT_GET(DT_NODELABEL(mux_nested));
	const struct device *const channel = DEVICE_DT_GET(DT_NODELABEL(ch_nested));

	/* At boot the nested mux is initialized before the channel that it is on, and fails */
	if (!device_is_ready(channel)) {
		zassert_ok(device_init(mux));
		zassert_ok(device_init(channel));
	}

	read_both(channel, ID_NESTED, DEVICE_DT_GET(DT_NODELABEL(ch_70)), ID_70);
}

ZTEST_SUITE(i2c_tca954x_shared_bus, NULL, NULL, NULL, NULL, NULL);

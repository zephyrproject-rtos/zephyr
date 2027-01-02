/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT vnd_i2c_expander_bus

#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/gpio/gpio_emul.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

#define BASE_ADDR     0x20
#define NUM_EXPANDERS 2
#define REG_INPUT     0

/* More than the time the driver waits before it reads again */
#define SETTLE_MS 100

static const struct device *const int_gpio = DEVICE_DT_GET(DT_NODELABEL(int_gpio));
static const struct device *const expanders[NUM_EXPANDERS] = {
	DEVICE_DT_GET(DT_NODELABEL(expander0)),
	DEVICE_DT_GET(DT_NODELABEL(expander1)),
};

static uint8_t inputs[NUM_EXPANDERS] = {0xff, 0xff};
static uint8_t last_read[NUM_EXPANDERS] = {0xff, 0xff};
static gpio_port_pins_t reported[NUM_EXPANDERS];
static int fail_reads;
/* Change an input of the expander that is read first, during the read of the other one */
static bool change_during_read;
/* Change an input of expander 0 after each read, as an input that is not connected can do */
static int changes_after_read;
static bool int_high_after_boot;

/* The open-drain INT line is low while an input of an expander differs from the last read */
static void update_int(void)
{
	bool low = false;

	for (int i = 0; i < NUM_EXPANDERS; i++) {
		low = low || inputs[i] != last_read[i];
	}
	gpio_emul_input_set(int_gpio, 0, low ? 0 : 1);
}

static int bus_configure(const struct device *dev, uint32_t dev_config)
{
	return 0;
}

static int bus_transfer(const struct device *dev, struct i2c_msg *msgs, uint8_t num_msgs,
			uint16_t addr)
{
	static int first = -1;
	static bool booted;
	int i = addr - BASE_ADDR;

	if ((msgs[1].flags & I2C_MSG_READ) == 0) {
		return 0;
	}
	if (msgs[0].buf[0] != REG_INPUT) {
		msgs[1].buf[0] = 0xff;
		return 0;
	}
	if (fail_reads > 0) {
		fail_reads--;
		return -EIO;
	}
	if (change_during_read) {
		if (first < 0) {
			first = i;
		} else if (i != first) {
			inputs[first] &= ~BIT(1);
			change_during_read = false;
		} else {
			/* Still the first expander */
		}
	}
	msgs[1].buf[0] = inputs[i];
	last_read[i] = inputs[i];
	update_int();
	if (i == NUM_EXPANDERS - 1 && !booted) {
		/*
		 * INT is already low when the driver enables its interrupt. This has to be the
		 * last expander: gpio_emul calls the callbacks when a pin is configured.
		 */
		booted = true;
		inputs[i] ^= BIT(3);
		update_int();
	}
	if (i == 0 && changes_after_read > 0) {
		changes_after_read--;
		inputs[0] ^= BIT(2);
		update_int();
	}

	return 0;
}

static int bus_init(const struct device *dev)
{
	int ret = gpio_pin_configure(int_gpio, 0, GPIO_INPUT);

	if (ret == 0) {
		ret = gpio_emul_input_set(int_gpio, 0, 1);
	}

	return ret;
}

static DEVICE_API(i2c, bus_api) = {
	.configure = bus_configure,
	.transfer = bus_transfer,
};

I2C_DEVICE_DT_INST_DEFINE(0, bus_init, NULL, NULL, NULL, POST_KERNEL, CONFIG_I2C_INIT_PRIORITY,
			  &bus_api);

static void on_change(const struct device *port, struct gpio_callback *cb, gpio_port_pins_t pins)
{
	reported[port == expanders[0] ? 0 : 1] |= pins;
}

static void *setup(void)
{
	static struct gpio_callback callbacks[NUM_EXPANDERS];

	/* Before anything else reads the inputs */
	k_msleep(SETTLE_MS);
	int_high_after_boot = gpio_pin_get_raw(int_gpio, 0) == 1;

	for (int i = 0; i < NUM_EXPANDERS; i++) {
		zassert_true(device_is_ready(expanders[i]));
		gpio_init_callback(&callbacks[i], on_change, BIT(0) | BIT(1));
		zassert_ok(gpio_add_callback(expanders[i], &callbacks[i]));
		zassert_ok(gpio_pin_interrupt_configure(expanders[i], 0, GPIO_INT_EDGE_FALLING));
		zassert_ok(gpio_pin_interrupt_configure(expanders[i], 1, GPIO_INT_EDGE_FALLING));
	}

	return NULL;
}

static void before(void *fixture)
{
	gpio_port_value_t value;

	fail_reads = 0;
	changes_after_read = 0;
	for (int i = 0; i < NUM_EXPANDERS; i++) {
		inputs[i] = 0xff;
		/* Makes INT inactive even if the driver does not read the inputs any more */
		zassert_ok(gpio_port_get_raw(expanders[i], &value));
		reported[i] = 0;
	}
	/* Until the driver has stopped waiting for its next read */
	k_msleep(SETTLE_MS);
}

/* INT stays low after a failed read, so there is no other edge */
ZTEST(gpio_pca_series_interrupt, test_failed_read)
{
	/* Both expanders are read after an edge */
	fail_reads = NUM_EXPANDERS;
	inputs[0] &= ~BIT(0);
	update_int();
	k_msleep(SETTLE_MS);

	zexpect_equal(reported[0], BIT(0));
	zexpect_equal(reported[1], 0);

	inputs[0] &= ~BIT(1);
	update_int();
	k_msleep(SETTLE_MS);

	zexpect_equal(reported[0], BIT(0) | BIT(1));
	zexpect_equal(reported[1], 0);
}

/* INT does not go high between the changes of two expanders, so there is only one edge */
ZTEST(gpio_pca_series_interrupt, test_shared_line)
{
	change_during_read = true;
	inputs[0] &= ~BIT(0);
	inputs[1] &= ~BIT(0);
	update_int();
	k_msleep(SETTLE_MS);

	zassert_false(change_during_read);
	for (int i = 0; i < NUM_EXPANDERS; i++) {
		zexpect_equal(reported[i], 0xff & ~inputs[i], "expander %d: 0x%x, not 0x%x", i,
			      reported[i], 0xff & ~inputs[i]);
	}
}

/* After a read without a change the driver waits before the next one, but an edge ends the wait */
ZTEST(gpio_pca_series_interrupt, test_pulse_while_waiting)
{
	for (int i = 0; i < NUM_EXPANDERS; i++) {
		inputs[i] &= ~BIT(1);
		update_int();
		k_msleep(3);
		inputs[1 - i] &= ~BIT(0);
		update_int();
		k_msleep(3);
		inputs[1 - i] |= BIT(0);
		update_int();
		k_msleep(SETTLE_MS);

		zexpect_equal(reported[1 - i], BIT(0), "expander %d: 0x%x", 1 - i, reported[1 - i]);
		before(NULL);
	}
}

/* There is no edge if INT is low before the driver enables its interrupt */
ZTEST(gpio_pca_series_interrupt, test_low_at_boot)
{
	zexpect_true(int_high_after_boot);
}

/* The driver must leave time for other threads, and must report a change of another input */
ZTEST(gpio_pca_series_interrupt, test_input_keeps_changing)
{
	/* More changes than milliseconds in this test: some are left only if the driver waits */
	changes_after_read = SETTLE_MS + 20;
	inputs[0] &= ~BIT(2);
	update_int();
	k_msleep(SETTLE_MS / 2);
	inputs[0] &= ~BIT(0);
	update_int();
	k_msleep(SETTLE_MS / 2);

	zexpect_true(changes_after_read > 0);
	zexpect_equal(reported[0], BIT(0));
}

ZTEST_SUITE(gpio_pca_series_interrupt, NULL, setup, before, NULL, NULL);

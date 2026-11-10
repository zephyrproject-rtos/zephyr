/*
 * Copyright (c) 2017 BayLibre, SAS
 * Copyright (c) 2020 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <stdio.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/i2c/target/eeprom.h>
#include <zephyr/drivers/gpio.h>

#include <zephyr/ztest.h>

#define NODE_EP0 DT_NODELABEL(eeprom0)
#define NODE_EP1 DT_NODELABEL(eeprom1)

#define TEST_DATA_SIZE	MIN(CONFIG_I2C_TEST_DATA_MAX_SIZE, \
			    MIN(DT_PROP(NODE_EP0, size), DT_PROP(NODE_EP1, size)))

#if CONFIG_I2C_TRANSFER_TIMEOUT_SUPPORTED
#define TRANSFER_TIMEOUT_THRESHOLD_MS CONFIG_I2C_TEST_TRANSFER_TIMEOUT_THRESHOLD_MS
#define TRANSFER_TIMEOUT_MS CONFIG_I2C_TRANSFER_TIMEOUT_MS
BUILD_ASSERT(TRANSFER_TIMEOUT_THRESHOLD_MS < TRANSFER_TIMEOUT_MS);
#endif /* CONFIG_I2C_TRANSFER_TIMEOUT_SUPPORTED */

static uint8_t eeprom_0_data[TEST_DATA_SIZE];
static uint8_t eeprom_1_data[TEST_DATA_SIZE];
static uint8_t i2c_buffer[TEST_DATA_SIZE];

/*
 * We need 5x(buffer size) + 1 to print a comma-separated list of each
 * byte in hex, plus a null.
 */
uint8_t buffer_print_eeprom[TEST_DATA_SIZE * 5 + 1];
uint8_t buffer_print_i2c[TEST_DATA_SIZE * 5 + 1];

static void init_eeprom_test_data(void)
{
	size_t n;

	/*
	 * Initialize EEPROM data with printable ASCII value (range [32 126]).
	 * Make sure content differs between eeprom_0_data[] and eeprom_1_data[].
	 */
	for (n = 0; n < sizeof(eeprom_0_data); n++) {
		eeprom_0_data[n] = 32 + (n % (126 - 32));
	}

	for (n = 0; n < sizeof(eeprom_1_data); n++) {
		eeprom_1_data[n] = 32 + (((n + 10) * 3) % (126 - 32));
	}
}

static void to_display_format(const uint8_t *src, size_t size, char *dst)
{
	size_t i;

	for (i = 0; i < size; i++) {
		sprintf(dst + 5 * i, "0x%02x,", src[i]);
	}
}

static int run_full_read(const struct device *i2c, uint8_t addr,
			 uint8_t addr_width, const uint8_t *comp_buffer)
{
	int ret;
	uint8_t start_addr[2];

	TC_PRINT("Testing full read: Master: %s, address: 0x%x\n",
		 i2c->name, addr);

	/* Read EEPROM from I2C Master requests, then compare */
	memset(start_addr, 0, sizeof(start_addr));
	ret = i2c_write_read(i2c, addr, start_addr, (addr_width >> 3), i2c_buffer, TEST_DATA_SIZE);
	zassert_equal(ret, 0, "Failed to read EEPROM");

	if (memcmp(i2c_buffer, comp_buffer, TEST_DATA_SIZE)) {
		to_display_format(i2c_buffer, TEST_DATA_SIZE,
				  buffer_print_i2c);
		to_display_format(comp_buffer, TEST_DATA_SIZE,
				  buffer_print_eeprom);
		TC_PRINT("Error: Buffer contents are different: %s\n",
			 buffer_print_i2c);
		TC_PRINT("                         vs expected: %s\n",
			 buffer_print_eeprom);
		return -EIO;
	}

	return 0;
}

static int run_partial_read(const struct device *i2c, uint8_t addr,
			    uint8_t addr_width, const uint8_t *comp_buffer, unsigned int offset)
{
	int ret;
	uint8_t start_addr[2];

	TC_PRINT("Testing partial read. Master: %s, address: 0x%x, off=%d\n",
		 i2c->name, addr, offset);

	switch (addr_width) {
	case 8:
		start_addr[0] = (uint8_t) (offset & 0xFF);
	break;
	case 16:
		sys_put_be16((uint16_t)(offset & 0xFFFF), start_addr);
	break;
	default:
		return -EINVAL;
	}

	ret = i2c_write_read(i2c, addr,
			     start_addr, (addr_width >> 3), i2c_buffer, TEST_DATA_SIZE-offset);
	zassert_equal(ret, 0, "Failed to read EEPROM");

	if (memcmp(i2c_buffer, &comp_buffer[offset], TEST_DATA_SIZE-offset)) {
		to_display_format(i2c_buffer, TEST_DATA_SIZE-offset,
				  buffer_print_i2c);
		to_display_format(&comp_buffer[offset], TEST_DATA_SIZE-offset,
				  buffer_print_eeprom);
		TC_PRINT("Error: Buffer contents are different: %s\n",
			 buffer_print_i2c);
		TC_PRINT("                         vs expected: %s\n",
			 buffer_print_eeprom);
		return -EIO;
	}

	return 0;
}

static int run_program_read(const struct device *i2c, uint8_t addr,
			    uint8_t addr_width, unsigned int offset)
{
	int ret, i;
	uint8_t buf[TEST_DATA_SIZE + 2];
	uint8_t addr_size;

	TC_PRINT("Testing program. Master: %s, address: 0x%x, off=%d\n",
		i2c->name, addr, offset);

	switch (addr_width) {
	case 8:
		buf[0] = (uint8_t) (offset & 0xFF);
		addr_size = 1;
	break;
	case 16:
		sys_put_be16((uint16_t)(offset & 0xFFFF), buf);
		addr_size = 2;
	break;
	default:
		return -EINVAL;
	}

	for (i = 0; i < TEST_DATA_SIZE - offset; ++i) {
		buf[i + addr_size] = i & 0xFF;
	}

	ret = i2c_write(i2c, &buf[0], TEST_DATA_SIZE - offset + addr_size, addr);
	zassert_equal(ret, 0, "Failed to write EEPROM");

	/* Read back EEPROM from I2C Master requests, then compare */
	ret = i2c_write_read(i2c, addr, buf, addr_size, i2c_buffer, TEST_DATA_SIZE - offset);
	zassert_equal(ret, 0, "Failed to read EEPROM");

	for (i = 0 ; i < TEST_DATA_SIZE-offset ; ++i) {
		if (i2c_buffer[i] != (i & 0xFF)) {
			to_display_format(i2c_buffer, TEST_DATA_SIZE-offset,
					  buffer_print_i2c);
			TC_PRINT("Error: Unexpected %u (%02x) buffer content: %s\n",
				 i, i2c_buffer[i], buffer_print_i2c);
			return -EIO;
		}
	}

	return 0;
}

ZTEST(i2c_eeprom_target, test_deinit)
{
	const struct device *const i2c_0 = DEVICE_DT_GET(DT_BUS(NODE_EP0));
	const struct device *const i2c_1 = DEVICE_DT_GET(DT_BUS(NODE_EP1));
	const struct gpio_dt_spec sda_pin_0 =
		GPIO_DT_SPEC_GET_OR(DT_PATH(zephyr_user), sda0_gpios, {});
	const struct gpio_dt_spec scl_pin_0 =
		GPIO_DT_SPEC_GET_OR(DT_PATH(zephyr_user), scl0_gpios, {});
	const struct gpio_dt_spec sda_pin_1 =
		GPIO_DT_SPEC_GET_OR(DT_PATH(zephyr_user), sda1_gpios, {});
	const struct gpio_dt_spec scl_pin_1 =
		GPIO_DT_SPEC_GET_OR(DT_PATH(zephyr_user), scl1_gpios, {});
	int ret;

	if (i2c_0 == i2c_1) {
		TC_PRINT("  gpio loopback required for test\n");
		ztest_test_skip();
	}

	if (scl_pin_0.port == NULL || sda_pin_0.port == NULL ||
	    scl_pin_1.port == NULL || sda_pin_1.port == NULL) {
		TC_PRINT("  bus gpios not specified in zephyr,path\n");
		ztest_test_skip();
	}

	ret = device_deinit(i2c_0);
	if (ret == -ENOTSUP) {
		TC_PRINT("  device deinit not supported\n");
		ztest_test_skip();
	}

	zassert_ok(ret);

	ret = device_deinit(i2c_1);
	if (ret == -ENOTSUP) {
		TC_PRINT("  device deinit not supported\n");
		zassert_ok(device_init(i2c_0));
		ztest_test_skip();
	}

	zassert_ok(gpio_pin_configure_dt(&sda_pin_0, GPIO_INPUT));
	zassert_ok(gpio_pin_configure_dt(&sda_pin_1, GPIO_OUTPUT_INACTIVE));
	zassert_ok(gpio_pin_configure_dt(&scl_pin_0, GPIO_INPUT));
	zassert_ok(gpio_pin_configure_dt(&scl_pin_1, GPIO_OUTPUT_INACTIVE));
	zassert_equal(gpio_pin_get_dt(&sda_pin_0), 0);
	zassert_equal(gpio_pin_get_dt(&scl_pin_0), 0);
	zassert_ok(gpio_pin_set_dt(&sda_pin_1, 1));
	zassert_ok(gpio_pin_set_dt(&scl_pin_1, 1));
	zassert_equal(gpio_pin_get_dt(&sda_pin_0), 1);
	zassert_equal(gpio_pin_get_dt(&scl_pin_0), 1);
	zassert_ok(gpio_pin_configure_dt(&sda_pin_1, GPIO_INPUT));
	zassert_ok(gpio_pin_configure_dt(&scl_pin_1, GPIO_INPUT));
	zassert_ok(device_init(i2c_0));
	zassert_ok(device_init(i2c_1));
}

#if CONFIG_I2C_TRANSFER_TIMEOUT_SUPPORTED
ZTEST(i2c_eeprom_target, test_timeout)
{
	const struct device *const i2c_0 = DEVICE_DT_GET(DT_BUS(NODE_EP0));
	const struct device *const i2c_1 = DEVICE_DT_GET(DT_BUS(NODE_EP1));
	const struct gpio_dt_spec sda_pin_0 =
		GPIO_DT_SPEC_GET_OR(DT_PATH(zephyr_user), sda0_gpios, {});
	const struct gpio_dt_spec scl_pin_0 =
		GPIO_DT_SPEC_GET_OR(DT_PATH(zephyr_user), scl0_gpios, {});
	int ret;
	uint8_t buf[4] = {0};
	int64_t uptime_start_ms;
	int64_t transfer_duration_ms;
	gpio_flags_t line_gpio_flags;

	if (i2c_0 == i2c_1) {
		TC_PRINT("  GPIO loopback required\n");
		ztest_test_skip();
	}

	if (scl_pin_0.port == NULL || sda_pin_0.port == NULL) {
		TC_PRINT("  EP0 bus SCL or SDA gpios not specified in zephyr,user\n");
		ztest_test_skip();
	}

	ret = device_deinit(i2c_0);
	if (ret == -ENOTSUP) {
		TC_PRINT("  EP0 bus device deinit not supported\n");
		ztest_test_skip();
	}

	zassert_ok(ret);

	line_gpio_flags = GPIO_OPEN_DRAIN | GPIO_OUTPUT_HIGH | GPIO_PULL_UP;
	zassert_ok(gpio_pin_configure_dt(&scl_pin_0, line_gpio_flags));
	zassert_ok(gpio_pin_configure_dt(&sda_pin_0, line_gpio_flags));
	k_msleep(1);

	/* Simulate "stuck" bus by generating start condition and holding SDA */
	zassert_ok(gpio_pin_set_dt(&sda_pin_0, 0));
	k_msleep(1);

	uptime_start_ms = k_uptime_get();
	ret = i2c_write(i2c_1, &buf[0], sizeof(buf), 10);
	transfer_duration_ms = k_uptime_get() - uptime_start_ms;
	zassert_equal(ret, -ETIMEDOUT, "I2C write should have failed due to \"stuck\" SDA line");
	zassert_within(transfer_duration_ms, TRANSFER_TIMEOUT_MS, TRANSFER_TIMEOUT_THRESHOLD_MS);

	/* Release "stuck" bus by generating stop condition */
	zassert_ok(gpio_pin_set_dt(&sda_pin_0, 1));
	k_msleep(1);

	/* Reset hardware */
	zassert_ok(gpio_pin_configure_dt(&scl_pin_0, GPIO_INPUT));
	zassert_ok(gpio_pin_configure_dt(&sda_pin_0, GPIO_INPUT));
	zassert_ok(device_init(i2c_0));
}
#endif /* CONFIG_I2C_TRANSFER_TIMEOUT_SUPPORTED */

ZTEST(i2c_eeprom_target, test_eeprom_target)
{
	const struct device *const eeprom_0 = DEVICE_DT_GET(NODE_EP0);
	const struct device *const i2c_0 = DEVICE_DT_GET(DT_BUS(NODE_EP0));
	int addr_0 = DT_REG_ADDR(NODE_EP0);
	uint8_t addr_0_width = DT_PROP_OR(NODE_EP0, address_width, 8);
	const struct device *const eeprom_1 = DEVICE_DT_GET(NODE_EP1);
	const struct device *const i2c_1 = DEVICE_DT_GET(DT_BUS(NODE_EP1));
	int addr_1 = DT_REG_ADDR(NODE_EP1);
	uint8_t addr_1_width = DT_PROP_OR(NODE_EP1, address_width, 8);
	int ret, offset;

	init_eeprom_test_data();

	zassert_not_null(i2c_0, "EEPROM 0 - I2C bus not found");
	zassert_not_null(eeprom_0, "EEPROM 0 device not found");

	zassert_true(device_is_ready(i2c_0), "EEPROM 0 - I2C bus not ready");

	TC_PRINT("Found EEPROM 0 on I2C bus device %s at addr %02x\n",
		 i2c_0->name, addr_0);

	zassert_not_null(i2c_1, "EEPROM 1 - I2C device not found");
	zassert_not_null(eeprom_1, "EEPROM 1 device not found");

	zassert_true(device_is_ready(i2c_1), "EEPROM 1 - I2C bus not ready");

	TC_PRINT("Found EEPROM 1 on I2C bus device %s at addr %02x\n",
		 i2c_1->name, addr_1);

	if (IS_ENABLED(CONFIG_APP_DUAL_ROLE_I2C)) {
		TC_PRINT("Testing dual-role\n");
	} else {
		TC_PRINT("Testing single-role\n");
	}

	/* Program differentiable data into the two devices through a back door
	 * that doesn't use I2C.
	 */
	ret = eeprom_target_write_data(eeprom_0, 0, eeprom_0_data, TEST_DATA_SIZE);
	zassert_equal(ret, 0, "Failed to program EEPROM 0");
	if (IS_ENABLED(CONFIG_APP_DUAL_ROLE_I2C)) {
		ret = eeprom_target_write_data(eeprom_1, 0, eeprom_1_data,
					       TEST_DATA_SIZE);
		zassert_equal(ret, 0, "Failed to program EEPROM 1");
	}

	/* Attach each EEPROM to its owning bus as a target device. */
	ret = i2c_target_driver_register(eeprom_0);
	zassert_equal(ret, 0, "Failed to register EEPROM 0");

	if (IS_ENABLED(CONFIG_APP_DUAL_ROLE_I2C)) {
		ret = i2c_target_driver_register(eeprom_1);
		zassert_equal(ret, 0, "Failed to register EEPROM 1");
	}

	/* The simulated EP0 is configured to be accessed as a target device
	 * at addr_0 on i2c_0 and should expose eeprom_0_data.  The validation
	 * uses i2c_1 as a bus master to access this device, which works because
	 * i2c_0 and i2_c have their SDA (SCL) pins shorted (they are on the
	 * same physical bus).  Thus in these calls i2c_1 is a master device
	 * operating on the target address addr_0.
	 *
	 * Similarly validation of EP1 uses i2c_0 as a master with addr_1 and
	 * eeprom_1_data for validation.
	 */
	ret = run_full_read(i2c_1, addr_0, addr_0_width, eeprom_0_data);
	zassert_equal(ret, 0,
		     "Full I2C read from EP0 failed");
	if (IS_ENABLED(CONFIG_APP_DUAL_ROLE_I2C)) {
		ret = run_full_read(i2c_0, addr_1, addr_1_width, eeprom_1_data);
		zassert_equal(ret, 0,
			      "Full I2C read from EP1 failed");
	}

	for (offset = 0 ; offset < TEST_DATA_SIZE-1 ; ++offset) {
		zassert_equal(0, run_partial_read(i2c_1, addr_0,
			      addr_0_width, eeprom_0_data, offset),
			      "Partial I2C read EP0 failed");
		if (IS_ENABLED(CONFIG_APP_DUAL_ROLE_I2C)) {
			zassert_equal(0, run_partial_read(i2c_0, addr_1,
							  addr_1_width,
							  eeprom_1_data,
							  offset),
				      "Partial I2C read EP1 failed");
		}
	}

	for (offset = 0 ; offset < TEST_DATA_SIZE-1 ; ++offset) {
		zassert_equal(0, run_program_read(i2c_1, addr_0,
							  addr_0_width, offset),
			      "Program I2C read EP0 failed");
		if (IS_ENABLED(CONFIG_APP_DUAL_ROLE_I2C)) {
			zassert_equal(0, run_program_read(i2c_0, addr_1,
							  addr_1_width, offset),
				      "Program I2C read EP1 failed");
		}
	}

	/* Detach EEPROM */
	ret = i2c_target_driver_unregister(eeprom_0);
	zassert_equal(ret, 0, "Failed to unregister EEPROM 0");

	if (IS_ENABLED(CONFIG_APP_DUAL_ROLE_I2C)) {
		ret = i2c_target_driver_unregister(eeprom_1);
		zassert_equal(ret, 0, "Failed to unregister EEPROM 1");
	}
}

ZTEST_SUITE(i2c_eeprom_target, NULL, NULL, NULL, NULL, NULL);

/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <hal/gpio_ll.h>
#include <hal/rtc_io_hal.h>

#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/pinctrl/pinctrl_esp32_common.h>
#include <zephyr/ztest.h>

#define TEST_PIN 4U
#define TEST_NODE DT_NODELABEL(test_pinctrl)

PINCTRL_DT_DEFINE(TEST_NODE);

static void set_drive(gpio_drive_cap_t cap)
{
#if defined(CONFIG_SOC_SERIES_ESP32)
	rtcio_hal_set_drive_capability(rtc_io_num_map[TEST_PIN], cap);
#else
	gpio_ll_set_drive_capability(&GPIO, TEST_PIN, cap);
#endif
}

static gpio_drive_cap_t get_drive(void)
{
#if defined(CONFIG_SOC_SERIES_ESP32)
	return (gpio_drive_cap_t)rtcio_hal_get_drive_capability(rtc_io_num_map[TEST_PIN]);
#else
	gpio_drive_cap_t cap;

	gpio_ll_get_drive_capability(&GPIO, TEST_PIN, &cap);
	return cap;
#endif
}

ZTEST(pinctrl_esp32, test_drive_strength)
{
	const struct pinctrl_dev_config *config = PINCTRL_DT_DEV_CONFIG_GET(TEST_NODE);
	const struct pinctrl_state *state = &config->states[0];
	const gpio_drive_cap_t expected[] = {
		GPIO_DRIVE_CAP_0, GPIO_DRIVE_CAP_1, GPIO_DRIVE_CAP_2, GPIO_DRIVE_CAP_3,
	};

	zassert_equal(state->pin_cnt, 8U);
	zassert_equal(ESP32_PIN_OUT_INV(state->pins[2].pincfg), 1U);
	zassert_equal(ESP32_PIN_DRIVE_STRENGTH(state->pins[2].pincfg), 2U);
	set_drive(GPIO_DRIVE_CAP_1);
	zassert_ok(pinctrl_configure_pins(&state->pins[0], 1, PINCTRL_REG_NONE));
	zassert_equal(get_drive(), GPIO_DRIVE_CAP_1);

	for (size_t i = 0; i < ARRAY_SIZE(expected); i++) {
		zassert_ok(pinctrl_configure_pins(&state->pins[i + 1], 1, PINCTRL_REG_NONE));
		zassert_equal(get_drive(), expected[i], "drive setting %zu", i);
	}

	zassert_ok(pinctrl_configure_pins(&state->pins[5], 1, PINCTRL_REG_NONE));
	zassert_equal(get_drive(), GPIO_DRIVE_CAP_3);
}

#if defined(CONFIG_SOC_SERIES_ESP32)
ZTEST(pinctrl_esp32, test_non_rtc_drive_strength)
{
	const struct pinctrl_dev_config *config = PINCTRL_DT_DEV_CONFIG_GET(TEST_NODE);
	const struct pinctrl_state *state = &config->states[0];
	const uint32_t pin = 18U;
	gpio_drive_cap_t cap;

	zassert_true(rtc_io_num_map[pin] < 0);
	gpio_ll_set_drive_capability(&GPIO, pin, GPIO_DRIVE_CAP_2);

	zassert_ok(pinctrl_configure_pins(&state->pins[6], 1, PINCTRL_REG_NONE));
	gpio_ll_get_drive_capability(&GPIO, pin, &cap);
	zassert_equal(cap, GPIO_DRIVE_CAP_0);

	zassert_ok(pinctrl_configure_pins(&state->pins[7], 1, PINCTRL_REG_NONE));
	gpio_ll_get_drive_capability(&GPIO, pin, &cap);
	zassert_equal(cap, GPIO_DRIVE_CAP_3);
}
#endif

ZTEST_SUITE(pinctrl_esp32, NULL, NULL, NULL, NULL, NULL);

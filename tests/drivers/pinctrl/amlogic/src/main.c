/*
 * Copyright (c) 2026 Amlogic, Inc. All rights reserved.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/drivers/pinctrl.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#define TEST_CONSUMER DT_NODELABEL(test_consumer)

PINCTRL_DT_DEFINE(TEST_CONSUMER);

ZTEST(amlogic_pinctrl, test_state_encoding)
{
	const struct pinctrl_dev_config *config = PINCTRL_DT_DEV_CONFIG_GET(TEST_CONSUMER);
	pinctrl_soc_pin_t pin = config->states[0].pins[0];

	zassert_equal(config->state_cnt, 1U);
	zassert_equal(config->states[0].pin_cnt, 1U);
	zassert_equal(FIELD_GET(AMLOGIC_PIN_CFG_PIN_MASK, pin), AMLOGIC_PIN(AMLOGIC_GPIO_A, 0));
	zassert_equal(FIELD_GET(AMLOGIC_PIN_CFG_FUNC_MASK, pin), 1U);
	zassert_equal(FIELD_GET(AMLOGIC_PIN_CFG_BIAS_MASK, pin),
		      FIELD_GET(AMLOGIC_PIN_CFG_BIAS_MASK, AMLOGIC_PIN_CFG_BIAS_PULL_UP));
	zassert_equal(FIELD_GET(AMLOGIC_PIN_CFG_DRV_MASK, pin), 4U);
	zassert_equal(AML_PINMUX(0xff, 0xff, 0xf), 0x000fffffU);

	zassert_equal(AMLOGIC_DRV_LEVEL_FROM_UA(0U), 0U);
	zassert_equal(AMLOGIC_DRV_LEVEL_FROM_UA(500U), 0U);
	zassert_equal(AMLOGIC_DRV_LEVEL_FROM_UA(501U), 1U);
	zassert_equal(AMLOGIC_DRV_LEVEL_FROM_UA(2500U), 1U);
	zassert_equal(AMLOGIC_DRV_LEVEL_FROM_UA(2501U), 2U);
	zassert_equal(AMLOGIC_DRV_LEVEL_FROM_UA(3000U), 2U);
	zassert_equal(AMLOGIC_DRV_LEVEL_FROM_UA(3001U), 3U);
	zassert_equal(AMLOGIC_DRV_LEVEL_FROM_UA(4000U), 3U);
	zassert_equal(AMLOGIC_DRV_LEVEL_FROM_UA(4001U), 3U);
}

ZTEST(amlogic_pinctrl, test_invalid_config)
{
	pinctrl_soc_pin_t pin;

	zassert_equal(AML_PINMUX(0x100, 0, 0), AMLOGIC_PIN_CFG_INVALID);
	zassert_equal(AML_PINMUX(AMLOGIC_GPIO_A, 0x100, 0), AMLOGIC_PIN_CFG_INVALID);
	zassert_equal(AML_PINMUX(AMLOGIC_GPIO_A, 0, 0x10), AMLOGIC_PIN_CFG_INVALID);

	pin = AML_PINMUX(AMLOGIC_GPIO_B, 0x100, 0);
	zassert_equal(pinctrl_configure_pins(&pin, 1U, 0U), -EINVAL);

	/* bias-disable and bias-pull-up are mutually exclusive. */
	pin = AML_PINMUX(AMLOGIC_GPIO_A, 0, 1) | AMLOGIC_PIN_CFG_BIAS_DISABLE |
	      AMLOGIC_PIN_CFG_BIAS_PULL_UP;
	zassert_equal(pinctrl_configure_pins(&pin, 1U, 0U), -EINVAL);

	/* Reserved bits above the defined fields are rejected. */
	pin = AML_PINMUX(AMLOGIC_GPIO_A, 0, 1) | BIT(26);
	zassert_equal(pinctrl_configure_pins(&pin, 1U, 0U), -EINVAL);

	/* Encoded drive-strength values 5..7 are rejected. */
	pin = AML_PINMUX(AMLOGIC_GPIO_A, 0, 1) | FIELD_PREP(AMLOGIC_PIN_CFG_DRV_MASK, 5U);
	zassert_equal(pinctrl_configure_pins(&pin, 1U, 0U), -EINVAL);
	pin = AML_PINMUX(AMLOGIC_GPIO_A, 0, 1) | FIELD_PREP(AMLOGIC_PIN_CFG_DRV_MASK, 7U);
	zassert_equal(pinctrl_configure_pins(&pin, 1U, 0U), -EINVAL);

	zassert_equal(pinctrl_configure_pins(NULL, 1U, 0U), -EINVAL);
}

ZTEST(amlogic_pinctrl, test_unrepresentable_pin)
{
	pinctrl_soc_pin_t pin;

	/* A pin not described by any devicetree bank or pinmux group has
	 * no mux or pad registers: the configuration is rejected.
	 */
	pin = AML_PINMUX(AMLOGIC_GPIO_C, 0, 1) | AMLOGIC_PIN_CFG_BIAS_PULL_UP;
	zassert_equal(pinctrl_configure_pins(&pin, 1U, 0U), -EINVAL);
}

ZTEST_SUITE(amlogic_pinctrl, NULL, NULL, NULL, NULL, NULL);

/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#include <zephyr/drivers/pinctrl.h>
#include <zephyr/dt-bindings/pinctrl/rockchip-rk3568.h>
#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

int rk3568_pinctrl_configure_pin(const pinctrl_soc_pin_t *pin, uintptr_t pmu_base,
				 uintptr_t sys_base);

#define TEST_GRF_SIZE 0x10000U
#define TEST_CONSUMER DT_NODELABEL(test_consumer)

PINCTRL_DT_DEFINE(TEST_CONSUMER);

static uint32_t fake_pmu[TEST_GRF_SIZE / sizeof(uint32_t)];
static uint32_t fake_sys[TEST_GRF_SIZE / sizeof(uint32_t)];

static uint32_t pmu_read(uint16_t offset)
{
	return fake_pmu[offset / sizeof(uint32_t)];
}

static uint32_t sys_read(uint16_t offset)
{
	return fake_sys[offset / sizeof(uint32_t)];
}

static void grf_clear(void)
{
	(void)memset(fake_pmu, 0, sizeof(fake_pmu));
	(void)memset(fake_sys, 0, sizeof(fake_sys));
}

static bool grf_is_clear(void)
{
	for (size_t i = 0; i < ARRAY_SIZE(fake_pmu); i++) {
		if (fake_pmu[i] != 0U || fake_sys[i] != 0U) {
			return false;
		}
	}

	return true;
}

static void configure_and_assert(const struct rk3568_pinctrl_soc_pin *pin, int expected_ret)
{
	zassert_equal(rk3568_pinctrl_configure_pin(pin, (uintptr_t)fake_pmu, (uintptr_t)fake_sys),
		      expected_ret);
}

ZTEST(rk3568_pinctrl, test_pin_encoding)
{
	zassert_equal(RK3568_PINMUX(0, 24, 1), 0x181U);
	zassert_equal(RK3568_PINMUX(2, 11, 1), 0x4b1U);
	zassert_equal(RK3568_DT_PIN(RK3568_PINMUX(0, 24, 1)), 24U);
	zassert_equal(RK3568_DT_PIN(RK3568_PINMUX(2, 11, 1)), 75U);
	zassert_equal(RK3568_PINMUX_BANK(RK3568_PINMUX(2, 11, 1)), 2U);
	zassert_equal(RK3568_PINMUX_PIN(RK3568_PINMUX(2, 11, 1)), 11U);
	zassert_equal(RK3568_PINMUX_FUNCTION(RK3568_PINMUX(2, 11, 1)), 1U);
}

ZTEST(rk3568_pinctrl, test_dt_state_expansion)
{
	const struct pinctrl_dev_config *config = PINCTRL_DT_DEV_CONFIG_GET(TEST_CONSUMER);
	const struct pinctrl_state *state;

	zassert_equal(config->state_cnt, 1U);
	state = &config->states[0];
	zassert_equal(state->id, PINCTRL_STATE_DEFAULT);
	zassert_equal(state->pin_cnt, 5U);

	zassert_equal(state->pins[0].pin, 0U);
	zassert_equal(state->pins[1].pin, 1U);
	zassert_equal(state->pins[2].pin, 2U);

	/* test_state_c group1: pinmux + pull-up + drive level 2. */
	zassert_equal(state->pins[3].pin, 24U);
	zassert_equal(state->pins[3].function, 1U);
	zassert_equal(state->pins[3].bias, RK3568_PINCTRL_BIAS_PULL_UP);
	zassert_equal(state->pins[3].drive_strength_level, 2U);
	zassert_equal(state->pins[3].flags, RK3568_PINCTRL_DRIVE_ENABLE);

	/* test_state_c group2: pinmux + input schmitt enable, no drive level. */
	zassert_equal(state->pins[4].pin, 25U);
	zassert_equal(state->pins[4].function, 1U);
	zassert_equal(state->pins[4].bias, RK3568_PINCTRL_BIAS_NONE);
	zassert_equal(state->pins[4].flags, RK3568_PINCTRL_SCHMITT_ENABLE);
}

ZTEST(rk3568_pinctrl, test_pull_bias)
{
	const struct rk3568_pinctrl_soc_pin bank0_up = {
		.pin = 24,
		.function = 0,
		.bias = RK3568_PINCTRL_BIAS_PULL_UP,
	};
	const struct rk3568_pinctrl_soc_pin bank0_down = {
		.pin = 10,
		.function = 0,
		.bias = RK3568_PINCTRL_BIAS_PULL_DOWN,
	};
	const struct rk3568_pinctrl_soc_pin bank1_up = {
		.pin = 40,
		.function = 0,
		.bias = RK3568_PINCTRL_BIAS_PULL_UP,
	};
	const struct rk3568_pinctrl_soc_pin gpio0_d3_up = {
		.pin = 27,
		.function = 0,
		.bias = RK3568_PINCTRL_BIAS_PULL_UP,
	};
	const struct rk3568_pinctrl_soc_pin gpio0_d6_down = {
		.pin = 30,
		.function = 0,
		.bias = RK3568_PINCTRL_BIAS_PULL_DOWN,
	};

	grf_clear();
	configure_and_assert(&bank0_up, 0);
	zassert_equal(pmu_read(0x2c), 0x00030001U);
	zassert_equal(sys_read(0x0), 0U);

	grf_clear();
	configure_and_assert(&bank0_down, 0);
	zassert_equal(pmu_read(0x24), 0x00300020U);

	grf_clear();
	configure_and_assert(&bank1_up, 0);
	zassert_equal(sys_read(0x84), 0x00030001U);

	grf_clear();
	configure_and_assert(&gpio0_d3_up, 0);
	zassert_equal(pmu_read(0x2c), 0x00c000c0U);

	grf_clear();
	configure_and_assert(&gpio0_d6_down, 0);
	zassert_equal(pmu_read(0x2c), 0x30002000U);
}

ZTEST(rk3568_pinctrl, test_drive_strength)
{
	const struct rk3568_pinctrl_soc_pin bank0_l2 = {
		.pin = 11,
		.function = 0,
		.drive_strength_level = 2,
		.flags = RK3568_PINCTRL_DRIVE_ENABLE,
	};
	const struct rk3568_pinctrl_soc_pin bank1_l1 = {
		.pin = 42,
		.function = 0,
		.drive_strength_level = 1,
		.flags = RK3568_PINCTRL_DRIVE_ENABLE,
	};
	const struct rk3568_pinctrl_soc_pin bank1_l0 = {
		.pin = 43,
		.function = 0,
		.drive_strength_level = 0,
		.flags = RK3568_PINCTRL_DRIVE_ENABLE,
	};
	const struct rk3568_pinctrl_soc_pin no_drive = {
		.pin = 11,
		.function = 0,
		.drive_strength_level = 2,
	};

	grf_clear();
	configure_and_assert(&bank0_l2, 0);
	zassert_equal(pmu_read(0x84), 0xff000700U);
	zassert_equal(sys_read(0x214), 0U);

	grf_clear();
	configure_and_assert(&bank1_l1, 0);
	zassert_equal(sys_read(0x214), 0x00ff0003U);

	grf_clear();
	configure_and_assert(&bank1_l0, 0);
	zassert_equal(sys_read(0x214), 0xff000100U);

	/* Without DRIVE_ENABLE the drive registers stay untouched. */
	grf_clear();
	configure_and_assert(&no_drive, 0);
	zassert_equal(pmu_read(0x84), 0U);
}

ZTEST(rk3568_pinctrl, test_schmitt)
{
	const struct rk3568_pinctrl_soc_pin bank0_enable = {
		.pin = 9,
		.function = 0,
		.flags = RK3568_PINCTRL_SCHMITT_ENABLE,
	};
	const struct rk3568_pinctrl_soc_pin bank0_disable = {
		.pin = 10,
		.function = 0,
		.flags = RK3568_PINCTRL_SCHMITT_DISABLE,
	};
	const struct rk3568_pinctrl_soc_pin bank1_enable = {
		.pin = 33,
		.function = 0,
		.flags = RK3568_PINCTRL_SCHMITT_ENABLE,
	};

	grf_clear();
	configure_and_assert(&bank0_enable, 0);
	zassert_equal(pmu_read(0x34), 0x000c0008U);

	grf_clear();
	configure_and_assert(&bank0_disable, 0);
	zassert_equal(pmu_read(0x34), 0x00300010U);

	grf_clear();
	configure_and_assert(&bank1_enable, 0);
	zassert_equal(sys_read(0xc0), 0x000c0008U);
}

ZTEST(rk3568_pinctrl, test_mux_and_route)
{
	/* UART2_TX_M0: GPIO0_D1, function 1, routed in SYS_GRF 0x030c. */
	const struct rk3568_pinctrl_soc_pin uart2_tx_m0 = {
		.pin = 25,
		.function = 1,
	};
	/* UART2_TX_M1: GPIO1_D5, function 2, routed in SYS_GRF 0x030c. */
	const struct rk3568_pinctrl_soc_pin uart2_tx_m1 = {
		.pin = 61,
		.function = 2,
	};
	/* PWM0_M0: GPIO0_B7, function 1, routed in PMU_GRF 0x0110. */
	const struct rk3568_pinctrl_soc_pin pwm0_m0 = {
		.pin = 15,
		.function = 1,
	};
	/* GMAC0_MIIM: GPIO2_C3, function 2, no route entry. */
	const struct rk3568_pinctrl_soc_pin gmac0_miim = {
		.pin = 83,
		.function = 2,
	};

	grf_clear();
	configure_and_assert(&uart2_tx_m0, 0);
	zassert_equal(pmu_read(0x18), 0x00f00010U);
	zassert_equal(sys_read(0x30c), 0x04000000U);
	zassert_equal(pmu_read(0x110), 0U);

	grf_clear();
	configure_and_assert(&uart2_tx_m1, 0);
	zassert_equal(sys_read(0x1c), 0x00f00020U);
	zassert_equal(sys_read(0x30c), 0x04000400U);

	grf_clear();
	configure_and_assert(&pwm0_m0, 0);
	zassert_equal(pmu_read(0x0c), 0xf0001000U);
	zassert_equal(pmu_read(0x110), 0x00030000U);

	grf_clear();
	configure_and_assert(&gmac0_miim, 0);
	zassert_equal(sys_read(0x30), 0xf0002000U);
	zassert_equal(sys_read(0x30c), 0U);
}

ZTEST(rk3568_pinctrl, test_invalid_requests)
{
	const struct rk3568_pinctrl_soc_pin bad_pin = {
		.pin = 160,
		.function = 0,
		.bias = RK3568_PINCTRL_BIAS_PULL_UP,
	};
	const struct rk3568_pinctrl_soc_pin bad_function = {
		.pin = 0,
		.function = 16,
	};
	const struct rk3568_pinctrl_soc_pin bad_drive = {
		.pin = 0,
		.function = 0,
		.drive_strength_level = 8,
		.flags = RK3568_PINCTRL_DRIVE_ENABLE,
	};
	const struct rk3568_pinctrl_soc_pin bad_schmitt = {
		.pin = 0,
		.function = 0,
		.flags = RK3568_PINCTRL_SCHMITT_ENABLE | RK3568_PINCTRL_SCHMITT_DISABLE,
	};
	const struct rk3568_pinctrl_soc_pin bad_bias = {
		.pin = 0,
		.function = 0,
		.bias = (rk3568_pinctrl_bias_t)4,
	};

	grf_clear();
	configure_and_assert(&bad_pin, -EINVAL);
	configure_and_assert(&bad_function, -EINVAL);
	configure_and_assert(&bad_drive, -EINVAL);
	configure_and_assert(&bad_schmitt, -EINVAL);
	configure_and_assert(&bad_bias, -EINVAL);
	zassert_true(grf_is_clear());

	/* The last valid pin still works. */
	grf_clear();
	{
		const struct rk3568_pinctrl_soc_pin last = {
			.pin = 159,
			.function = 0,
		};

		configure_and_assert(&last, 0);
		zassert_equal(sys_read(0x7c), 0xf0000000U);
	}
}

ZTEST_SUITE(rk3568_pinctrl, NULL, NULL, NULL, NULL, NULL);

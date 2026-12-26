/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>

#define __I  volatile const
#define __O  volatile
#define __IO volatile

#define _UINT8_(x)  ((uint8_t)(x))
#define _UINT16_(x) ((uint16_t)(x))
#define _UINT32_(x) ((uint32_t)(x))

#include "component/tcc.h"

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#include "pwm_mchp_tcc_g1.c"
#pragma GCC diagnostic pop

#include <zephyr/ztest.h>

#define TEST_CHANNEL   0U
#define TEST_PERIOD    100U
#define TEST_BIT_WIDTH 24U
#define TEST_TOP       (BIT(TEST_BIT_WIDTH) - 1U)
#define TEST_POISON    0xAAAAU

static tcc_registers_t fake_tcc;
static pwm_mchp_data_t fake_data;

static const pwm_mchp_config_t fake_cfg = {
	.regs = &fake_tcc,
	.max_bit_width = TEST_BIT_WIDTH,
	.channels = 2U,
	.prescaler = 1U,
};

static const struct device fake_dev = {
	.name = "fake_tcc",
	.config = &fake_cfg,
	.data = &fake_data,
	.api = &pwm_mchp_api,
};

static uint32_t set_cycles(uint32_t period, uint32_t pulse)
{
	int ret = pwm_set_cycles(&fake_dev, TEST_CHANNEL, period, pulse, 0U);

	zassert_equal(ret, 0, "pwm_set_cycles(%u, %u) returned %d", period, pulse, ret);
	zexpect_equal(fake_tcc.TCC_PERBUF, period, "PERBUF is %u", fake_tcc.TCC_PERBUF);

	return fake_tcc.TCC_CCBUF[TEST_CHANNEL];
}

ZTEST(pwm_mchp_tcc_g1, test_zero_period_zero_pulse)
{
	zassert_equal(set_cycles(0U, 0U), 0U);
}

ZTEST(pwm_mchp_tcc_g1, test_zero_pulse)
{
	zassert_equal(set_cycles(TEST_PERIOD, 0U), 0U);
}

ZTEST(pwm_mchp_tcc_g1, test_pulse_below_period)
{
	zassert_equal(set_cycles(TEST_PERIOD, TEST_PERIOD / 2U), TEST_PERIOD / 2U);
}

ZTEST(pwm_mchp_tcc_g1, test_pulse_equal_period)
{
	zassert_equal(set_cycles(TEST_PERIOD, TEST_PERIOD), TEST_PERIOD + 1U);
}

ZTEST(pwm_mchp_tcc_g1, test_period_at_top)
{
	zassert_equal(set_cycles(TEST_TOP, TEST_TOP - 1U), TEST_TOP - 1U);
}

ZTEST(pwm_mchp_tcc_g1, test_full_duty_at_top_rejected)
{
	zassert_equal(pwm_set_cycles(&fake_dev, TEST_CHANNEL, TEST_TOP, TEST_TOP, 0U), -EINVAL);
	zassert_equal(fake_tcc.TCC_CCBUF[TEST_CHANNEL], TEST_POISON, "CCBUF written");
	zassert_equal(fake_tcc.TCC_PERBUF, TEST_POISON, "PERBUF written");
}

ZTEST(pwm_mchp_tcc_g1, test_polarity_inverted_then_normal)
{
	uint32_t inven = BIT(TCC_DRVCTRL_INVEN0_Pos + TEST_CHANNEL);

	zassert_ok(pwm_set_cycles(&fake_dev, TEST_CHANNEL, TEST_PERIOD, TEST_PERIOD / 2U,
				  PWM_POLARITY_INVERTED));
	zassert_not_equal(fake_tcc.TCC_DRVCTRL & inven, 0U, "INVEN not set");

	zassert_ok(pwm_set_cycles(&fake_dev, TEST_CHANNEL, TEST_PERIOD, TEST_PERIOD / 2U,
				  PWM_POLARITY_NORMAL));
	zassert_equal(fake_tcc.TCC_DRVCTRL & inven, 0U, "INVEN still set");
}

static void before(void *fixture)
{
	ARG_UNUSED(fixture);

	(void)memset(&fake_tcc, 0, sizeof(fake_tcc));
	fake_tcc.TCC_CCBUF[TEST_CHANNEL] = TEST_POISON;
	fake_tcc.TCC_PERBUF = TEST_POISON;
	zassert_ok(k_mutex_init(&fake_data.lock));
}

ZTEST_SUITE(pwm_mchp_tcc_g1, NULL, NULL, before, NULL, NULL);

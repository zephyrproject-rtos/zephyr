/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <soc.h>
#include <zephyr/device.h>
#include <zephyr/precision_timing/precision_clock_output.h>
#include <zephyr/precision_timing/precision_clock_ptp.h>
#include <zephyr/ztest.h>

#include "eth_dwmac_ptp_regs.h"

#ifdef CONFIG_SOC_SERIES_STM32H5X
BUILD_ASSERT(DWMAC_PTP_MACSTSR == offsetof(ETH_TypeDef, MACSTSR));
BUILD_ASSERT(DWMAC_PTP_MACSTNR == offsetof(ETH_TypeDef, MACSTNR));
BUILD_ASSERT(DWMAC_PTP_MACPPSCR == offsetof(ETH_TypeDef, MACPPSCR));
BUILD_ASSERT(DWMAC_PTP_MACPPSTTSR == offsetof(ETH_TypeDef, MACPPSTTSR));
BUILD_ASSERT(DWMAC_PTP_MACPPSTTNR == offsetof(ETH_TypeDef, MACPPSTTNR));
BUILD_ASSERT(DWMAC_PTP_MACPPSIR == offsetof(ETH_TypeDef, MACPPSIR));
BUILD_ASSERT(DWMAC_PTP_MACPPSWR == offsetof(ETH_TypeDef, MACPPSWR));
BUILD_ASSERT(MAC_HW_FEATURE2_PPSOUTNUM == ETH_MACHWF2R_PPSOUTNUM_Msk);
#endif

static void check_dwmac_rates(const struct precision_clock *clk)
{
	const int64_t limit = 100000 * PRECISION_CLOCK_SCALED_PPM_ONE;
	uint32_t reference_hz;
	uint32_t ssinc;
	uint32_t nominal;
	uint32_t addend;

	/* Derive the expected pair from the board clocks, not the programmed registers. */
	if (IS_ENABLED(CONFIG_SOC_STM32H563XX)) {
		reference_hz = 120000000U; /* PLL1Q */
		ssinc = IS_ENABLED(EXPECT_FIXED_PPS) ? 17U : 20U;
	} else if (IS_ENABLED(CONFIG_SOC_STM32H5F5XX)) {
		reference_hz = 250000000U; /* PLL1Q */
		ssinc = 10U;
	} else {
		reference_hz = 240000000U; /* Nucleo H743ZI: AHB1 */
		ssinc = 9U;
	}
	nominal = BIT64(32) * (NSEC_PER_SEC / ssinc) / reference_hz;
	zassert_equal(FIELD_GET(ETH_MACMACSSIR_SSINC_Msk, ETH->MACSSIR), ssinc);
	zassert_equal(ETH->MACTSAR, nominal);

	if (IS_ENABLED(CONFIG_ETH_DWMAC_FLEXPPS_REARM) && !IS_ENABLED(EXPECT_FIXED_PPS)) {
		zassert_ok(precision_clock_adjust_rate(clk, limit));
		addend = ETH->MACTSAR;
		zassert_true(addend > nominal);
		zassert_equal(precision_clock_adjust_rate(clk, limit + 1), -EINVAL);
		zassert_equal(ETH->MACTSAR, addend);

		zassert_ok(precision_clock_adjust_rate(clk, -limit));
		addend = ETH->MACTSAR;
		zassert_true(addend < nominal);
		zassert_equal(precision_clock_adjust_rate(clk, -limit - 1), -EINVAL);
		zassert_equal(ETH->MACTSAR, addend);
		zassert_equal(
			precision_clock_adjust_rate(clk, -1000000 * PRECISION_CLOCK_SCALED_PPM_ONE),
			-EINVAL);
		zassert_equal(ETH->MACTSAR, addend);
	} else {
		/* Native trains and clocks without a published channel keep the full range. */
		zassert_ok(
			precision_clock_adjust_rate(clk, 200000 * PRECISION_CLOCK_SCALED_PPM_ONE));
		zassert_true(ETH->MACTSAR > nominal);
	}
	zassert_ok(precision_clock_adjust_rate(clk, 0));
	zassert_equal(ETH->MACTSAR, nominal);
}

static void check_waveform(const struct precision_clock *clk, precision_time_t resolution_ns)
{
	struct precision_clock_output_config request = {
		.kind = PRECISION_CLOCK_OUTPUT_KIND_WAVEFORM,
		.waveform.period_ns = NSEC_PER_SEC,
		.waveform.width_policy = PRECISION_CLOCK_OUTPUT_WIDTH_EXACT,
		.waveform.pulse_width_ns = 200 * NSEC_PER_MSEC,
	};
	struct precision_clock_output_status status;
	precision_time_t now;

	for (int arm = 0; arm < 2; arm++) {
		zassert_ok(precision_clock_read(clk, &now));
		zassert_ok(precision_clock_output_next_start_time(
			now, NSEC_PER_SEC, NSEC_PER_SEC, &request.waveform.first_rising_time));
		zassert_ok(precision_clock_output_start(clk, 0, &request));
		zassert_equal(ETH->MACPPSIR, request.waveform.period_ns / resolution_ns - 1);
		zassert_equal(ETH->MACPPSWR, request.waveform.pulse_width_ns / resolution_ns - 1);
		zassert_ok(precision_clock_output_get_status(clk, 0, &status));
		zassert_true(status.configured);
		zassert_false(status.hardware_active_valid);
		zassert_equal(status.config.kind, request.kind);
		zassert_equal(status.config.waveform.first_rising_time,
			      request.waveform.first_rising_time);
		zassert_equal(status.config.waveform.period_ns, request.waveform.period_ns);
		zassert_equal(status.config.waveform.width_policy, request.waveform.width_policy);
		zassert_equal(status.config.waveform.pulse_width_ns,
			      request.waveform.pulse_width_ns);
		zassert_equal(precision_clock_output_start(clk, 0, &request), -EBUSY);
		zassert_ok(precision_clock_output_stop(clk, 0));
		zassert_ok(precision_clock_output_stop(clk, 0));
		zassert_ok(precision_clock_output_get_status(clk, 0, &status));
		zassert_false(status.configured);
	}
}

ZTEST(stm32_ptp_output, test_channel_limits)
{
	const struct device *dev = DEVICE_DT_GET(DT_NODELABEL(ptp_clock));
	struct precision_clock_ptp_adapter adapter;
	const struct precision_clock *precision_clk;
	struct precision_clock_output_caps caps;
	struct precision_clock_output_config request = {
		.kind = PRECISION_CLOCK_OUTPUT_KIND_WAVEFORM,
		.waveform.width_policy = PRECISION_CLOCK_OUTPUT_WIDTH_EXACT,
	};
	const struct precision_clock_output_channel_caps *channel;
	precision_time_t now;

	zassert_true(device_is_ready(dev));
	precision_clock_ptp_init(&adapter, dev);
	precision_clk = precision_clock_ptp_get(&adapter);
	if (IS_ENABLED(CONFIG_PTP_CLOCK_DWC_MAC)) {
		check_dwmac_rates(precision_clk);
	}
	zassert_ok(precision_clock_read(precision_clk, &now));

	if (IS_ENABLED(EXPECT_FIXED_PPS)) {
		zassert_equal(precision_clock_output_get_caps(precision_clk, &caps), -ENOTSUP);
		zassert_equal(ETH->MACPPSCR & DWMAC_PTP_PPSCR_PPSEN0, 0U);
		if (IS_ENABLED(CONFIG_PTP_CLOCK_DWC_MAC)) {
			zassert_equal(FIELD_GET(DWMAC_PTP_PPSCR_PPSCTRL, ETH->MACPPSCR), 1U);
		}
		return;
	}

	zassert_ok(precision_clock_output_get_caps(precision_clk, &caps));
	zassert_equal(caps.channel_count, 1U);
	channel = &caps.channels[0];
	zassert_equal(FIELD_GET(ETH_MACMACSSIR_SSINC_Msk, ETH->MACSSIR), channel->resolution_ns);
	request.waveform.period_ns = channel->max_period_ns;
	request.waveform.pulse_width_ns = channel->max_pulse_width_ns;
	if (IS_ENABLED(CONFIG_SOC_STM32H563XX)) {
		/* A permissive adjustment limit must not rule out an ordinary 200 ms PPS. */
		zassert_equal(request.waveform.period_ns, NSEC_PER_SEC);
		zassert_true(request.waveform.pulse_width_ns >= 200 * NSEC_PER_MSEC);
	} else {
		/* The widest native pulse leaves one timer increment for the low interval. */
		zassert_equal(request.waveform.period_ns - request.waveform.pulse_width_ns,
			      channel->resolution_ns);
	}

	zassert_ok(precision_clock_output_next_start_time(now, NSEC_PER_SEC, NSEC_PER_SEC,
							  &request.waveform.first_rising_time));
	zassert_ok(precision_clock_output_start(precision_clk, 0, &request));
	zassert_equal(ETH->MACPPSWR, request.waveform.pulse_width_ns / channel->resolution_ns - 1);
	zassert_ok(precision_clock_output_stop(precision_clk, 0));
	check_waveform(precision_clk, channel->resolution_ns);
}

ZTEST_SUITE(stm32_ptp_output, NULL, NULL, NULL, NULL, NULL);

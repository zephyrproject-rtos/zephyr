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
	zassert_ok(precision_clock_read(precision_clk, &now));

	if (IS_ENABLED(EXPECT_FIXED_PPS)) {
		zassert_equal(precision_clock_output_get_caps(precision_clk, &caps), -ENOTSUP);
		zassert_equal(ETH->MACPPSCR & ETH_MACPPSCR_PPSEN0, 0U);
		return;
	}

	zassert_ok(precision_clock_output_get_caps(precision_clk, &caps));
	zassert_true(caps.channel_count > 0);
	channel = &caps.channels[0];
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
}

ZTEST_SUITE(stm32_ptp_output, NULL, NULL, NULL, NULL, NULL);

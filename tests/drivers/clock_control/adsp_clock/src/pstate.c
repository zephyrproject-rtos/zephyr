/*
 * Copyright (c) 2026 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>

#include <zephyr/cpu_freq/cpu_freq.h>
#include <zephyr/drivers/clock_control/clock_control_adsp.h>
#include <zephyr/ztest.h>

ZTEST(adsp_clock_pstate, test_adsp_clock_pstate_set)
{
	size_t count;
	const struct pstate *const *states = adsp_clock_pstates_get(&count);
	const struct pstate *initial = adsp_clock_pstate_current();

	zassert_true(count > 0, "no performance state");
	zassert_not_null(initial, "boot clock matches no performance state");

	for (size_t i = 0; i < count; i++) {
		zassert_true(adsp_clock_pstate_frequency(states[i]) > 0, "state %zu", i);
		zassert_ok(cpu_freq_pstate_set(states[i]), "state %zu", i);
		zassert_equal_ptr(adsp_clock_pstate_current(), states[i], "state %zu", i);
	}

	zassert_ok(cpu_freq_pstate_set(initial));
	zassert_equal_ptr(adsp_clock_pstate_current(), initial);
}

ZTEST(adsp_clock_pstate, test_adsp_clock_pstate_invalid)
{
	const struct pstate *current = adsp_clock_pstate_current();
	static const struct pstate unknown;

	zassert_equal(cpu_freq_pstate_set(NULL), -EINVAL);
	zassert_equal(cpu_freq_pstate_set(&unknown), -EINVAL);
	zassert_equal_ptr(adsp_clock_pstate_current(), current);
}

ZTEST_SUITE(adsp_clock_pstate, NULL, NULL, NULL, NULL, NULL);

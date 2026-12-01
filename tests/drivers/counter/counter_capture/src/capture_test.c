/*
 * Copyright (c) 2025 Meta Platforms
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/drivers/counter.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include "trigger_src.h"

#define NUM_OF_CONTINUOUS_CAPTURES CONFIG_NUM_OF_CONTINUOUS_CAPTURES
#define CAPTURE_TOLERANCE_US       CONFIG_COUNTER_CAPTURE_TOLERANCE_US
#define EDGE_RISING                1
#define EDGE_FALLING               0
#define CAPTURE_COUNT \
	DT_PROP_LEN(DT_NODELABEL(counter_loopback_0), test_counter_captures)

/* clang-format off */
const struct counter_capture_dt_spec capture_dt_specs[] = {
	DT_FOREACH_PROP_ELEM_SEP(
		DT_NODELABEL(counter_loopback_0),
		test_counter_captures,
		COUNTER_CAPTURE_DT_SPEC_GET_BY_IDX, (,))
};
/* clang-format on */

K_SEM_DEFINE(capture_sem, 0, 1);

static struct {
	uint32_t expected_ticks;
	bool timing_ok;
} capture_ctx;

void capture_cb(const struct device *dev, uint8_t chan, counter_capture_flags_t flags,
		uint32_t ticks, void *user_data)
{
	uint32_t tolerance_ticks = counter_us_to_ticks(dev, CAPTURE_TOLERANCE_US);
	uint32_t diff = (ticks >= capture_ctx.expected_ticks)
				? (ticks - capture_ctx.expected_ticks)
				: (capture_ctx.expected_ticks - ticks);

	capture_ctx.timing_ok = (diff <= tolerance_ticks);

	TC_PRINT("Capture callback: channel %d, flags %d, ticks %u (%lluus), "
		 "expected ~%u, diff %u ticks (%lluus) [%s]\n",
		 chan, flags, ticks, counter_ticks_to_us(dev, ticks),
		 capture_ctx.expected_ticks, diff, counter_ticks_to_us(dev, diff),
		 capture_ctx.timing_ok ? "PASS" : "FAIL");

	k_sem_give(&capture_sem);
}

static int counter_capture_test_edge(size_t idx, int trigger_level)
{
	int ret;

	if (trigger_src_get(idx) == trigger_level) {
		ret = trigger_src_set(idx, !trigger_level);
		zassert_ok(ret, "idx %zu: failed to set trigger source to settle state", idx);
		k_msleep(2);
	}

	ret = counter_get_value(capture_dt_specs[idx].dev, &capture_ctx.expected_ticks);
	zassert_ok(ret, "idx %zu: failed to get counter value", idx);

	ret = trigger_src_set(idx, trigger_level);
	zassert_ok(ret, "idx %zu: failed to drive trigger source", idx);

	ret = k_sem_take(&capture_sem, K_MSEC(100));
	if (ret != 0) {
		return ret;
	}

	zassert_true(capture_ctx.timing_ok,
		     "idx %zu: capture timestamp outside tolerance (%d us)",
		     idx, CAPTURE_TOLERANCE_US);

	ret = trigger_src_get(idx);
	zassert_equal(ret, trigger_level,
		      "idx %zu: trigger source state does not match expected value of %d: %d",
		      idx, trigger_level, ret);

	return 0;
}

/***************************************************************
 * Per-channel test runners
 ***************************************************************/

#ifdef CONFIG_COUNTER_CAPTURE_MULTIPLE
#define CAPTURE_MULTIPLE_SAMPLES_PER_HALF 16U

/* DMA reports this two-half buffer one completed half at a time. */
static uint32_t capture_multiple_ticks[2U * CAPTURE_MULTIPLE_SAMPLES_PER_HALF] __aligned(32);

struct capture_multiple_result {
	const uint32_t *expected_half;
	uint32_t samples[CAPTURE_MULTIPLE_SAMPLES_PER_HALF];
	bool correct_half;
	size_t count;
	uint8_t channel;
	int status;
};

static void capture_multiple_cb(const struct device *dev, uint8_t chan_id, const uint32_t *ticks,
				size_t count, int status, void *user_data)
{
	struct capture_multiple_result *result = user_data;

	ARG_UNUSED(dev);
	result->correct_half = (ticks == result->expected_half);
	result->count = count;
	result->channel = chan_id;
	result->status = status;
	/* Copy the completed half before waking the test thread to inspect it. */
	if (status == 0 && result->correct_half && count == ARRAY_SIZE(result->samples)) {
		memcpy(result->samples, ticks, sizeof(result->samples));
	}
	k_sem_give(&capture_sem);
}

static void run_capture_multiple(size_t idx)
{
	static struct capture_multiple_result result;
	const struct counter_capture_dt_spec *spec = &capture_dt_specs[idx];
	const struct counter_capture_multiple capture_cfg = {
		.chan_id = spec->chan_id,
		.flags = COUNTER_CAPTURE_RISING_EDGE | COUNTER_CAPTURE_CONTINUOUS,
		.ticks = capture_multiple_ticks,
		.count = ARRAY_SIZE(capture_multiple_ticks),
		.callback = capture_multiple_cb,
		.user_data = &result,
	};

	zassert_ok(trigger_src_set(idx, EDGE_FALLING));
	zassert_ok(counter_capture_multiple_configure(spec->dev, &capture_cfg));
	zassert_ok(counter_enable_capture(spec->dev, spec->chan_id));

	for (size_t offset = 0U; offset < ARRAY_SIZE(capture_multiple_ticks);
	     offset += CAPTURE_MULTIPLE_SAMPLES_PER_HALF) {
		result.expected_half = &capture_multiple_ticks[offset];
		for (size_t sample = 0U; sample < CAPTURE_MULTIPLE_SAMPLES_PER_HALF; sample++) {
			/* Drive low before each rising edge and allow time between transitions. */
			zassert_ok(trigger_src_set(idx, EDGE_FALLING));
			k_msleep(1);
			zassert_ok(trigger_src_set(idx, EDGE_RISING));
			k_msleep(1);
		}

		/* Wait for this DMA half, then verify its callback metadata and timestamps. */
		zassert_ok(k_sem_take(&capture_sem, K_MSEC(100)),
			   "no callback at offset %zu", offset);
		zassert_ok(result.status, "DMA capture failed (%d)", result.status);
		zassert_equal(result.channel, spec->chan_id, "wrong capture channel");
		zassert_equal(result.count, CAPTURE_MULTIPLE_SAMPLES_PER_HALF,
			      "wrong sample count");
		zassert_true(result.correct_half, "wrong buffer half at offset %zu", offset);
		TC_PRINT("Multiple capture: channel %u, offset %zu, %zu samples, "
			 "ticks %u..%u\n",
			 spec->chan_id, offset, result.count, result.samples[0],
			 result.samples[CAPTURE_MULTIPLE_SAMPLES_PER_HALF - 1U]);
	}
	zassert_ok(counter_disable_capture(spec->dev, spec->chan_id));
}

ZTEST(counter_capture, test_capture_multiple)
{
	for (size_t idx = 0U; idx < ARRAY_SIZE(capture_dt_specs); idx++) {
		run_capture_multiple(idx);
	}
}

ZTEST(counter_capture, test_capture_multiple_invalid_config)
{
	const struct counter_capture_dt_spec *spec = &capture_dt_specs[0];
	struct counter_capture_multiple capture_cfg = {
		.chan_id = spec->chan_id,
		.flags = COUNTER_CAPTURE_RISING_EDGE | COUNTER_CAPTURE_CONTINUOUS,
		.ticks = capture_multiple_ticks,
		.count = ARRAY_SIZE(capture_multiple_ticks),
	};

	zassert_equal(counter_capture_multiple_configure(spec->dev, NULL), -EINVAL,
		      "missing configuration accepted");
	zassert_equal(counter_capture_multiple_configure(spec->dev, &capture_cfg), -EINVAL,
		      "missing callback accepted");
	capture_cfg.callback = capture_multiple_cb;
	capture_cfg.ticks = NULL;
	zassert_equal(counter_capture_multiple_configure(spec->dev, &capture_cfg), -EINVAL,
		      "missing timestamp buffer accepted");
}
#endif /* CONFIG_COUNTER_CAPTURE_MULTIPLE */

static void run_rising_edge_continuous(size_t idx)
{
	const struct counter_capture_dt_spec *spec = &capture_dt_specs[idx];
	int ret;

	ret = counter_capture_configure(spec->dev, spec->chan_id,
					COUNTER_CAPTURE_RISING_EDGE | COUNTER_CAPTURE_CONTINUOUS,
					capture_cb, NULL);
	if (ret == -ENOTSUP) {
		ztest_test_skip();
	}
	zassert_ok(ret, "idx %zu channel %u: failed to configure capture", idx, spec->chan_id);

	zassert_ok(counter_enable_capture(spec->dev, spec->chan_id),
		   "idx %zu channel %u: failed to enable capture", idx, spec->chan_id);

	for (uint8_t i = 0; i < NUM_OF_CONTINUOUS_CAPTURES; i++) {
		ret = counter_capture_test_edge(idx, EDGE_RISING);
		zassert_ok(ret, "idx %zu channel %u: rising edge capture test failed", idx,
			   spec->chan_id);
	}

	zassert_ok(counter_disable_capture(spec->dev, spec->chan_id),
		   "idx %zu channel %u: failed to disable capture", idx, spec->chan_id);
}

static void run_rising_edge_single(size_t idx)
{
	const struct counter_capture_dt_spec *spec = &capture_dt_specs[idx];
	int ret;

	ret = counter_capture_configure(spec->dev, spec->chan_id,
					COUNTER_CAPTURE_RISING_EDGE | COUNTER_CAPTURE_SINGLE_SHOT,
					capture_cb, NULL);
	if (ret == -ENOTSUP) {
		ztest_test_skip();
	}
	zassert_ok(ret, "idx %zu channel %u: failed to configure capture", idx, spec->chan_id);

	zassert_ok(counter_enable_capture(spec->dev, spec->chan_id),
		   "idx %zu channel %u: failed to enable capture", idx, spec->chan_id);

	ret = counter_capture_test_edge(idx, EDGE_RISING);
	zassert_ok(ret, "idx %zu channel %u: rising edge capture test failed", idx, spec->chan_id);

	ret = counter_capture_test_edge(idx, EDGE_RISING);
	zassert_equal(ret, -EAGAIN,
		      "idx %zu channel %u: capture callback should not be called after "
		      "single shot capture",
		      idx, spec->chan_id);

	zassert_ok(counter_disable_capture(spec->dev, spec->chan_id),
		   "idx %zu channel %u: failed to disable capture", idx, spec->chan_id);
}

static void run_falling_edge_continuous(size_t idx)
{
	const struct counter_capture_dt_spec *spec = &capture_dt_specs[idx];
	int ret;

	ret = counter_capture_configure(spec->dev, spec->chan_id,
					COUNTER_CAPTURE_FALLING_EDGE | COUNTER_CAPTURE_CONTINUOUS,
					capture_cb, NULL);
	if (ret == -ENOTSUP) {
		ztest_test_skip();
	}
	zassert_ok(ret, "idx %zu channel %u: failed to configure capture", idx, spec->chan_id);

	zassert_ok(counter_enable_capture(spec->dev, spec->chan_id),
		   "idx %zu channel %u: failed to enable capture", idx, spec->chan_id);

	for (uint8_t i = 0; i < NUM_OF_CONTINUOUS_CAPTURES; i++) {
		ret = counter_capture_test_edge(idx, EDGE_FALLING);
		zassert_ok(ret, "idx %zu channel %u: falling edge capture test failed", idx,
			   spec->chan_id);
	}

	zassert_ok(counter_disable_capture(spec->dev, spec->chan_id),
		   "idx %zu channel %u: failed to disable capture", idx, spec->chan_id);
}

static void run_falling_edge_single(size_t idx)
{
	const struct counter_capture_dt_spec *spec = &capture_dt_specs[idx];
	int ret;

	ret = counter_capture_configure(spec->dev, spec->chan_id,
					COUNTER_CAPTURE_FALLING_EDGE | COUNTER_CAPTURE_SINGLE_SHOT,
					capture_cb, NULL);
	if (ret == -ENOTSUP) {
		ztest_test_skip();
	}
	zassert_ok(ret, "idx %zu channel %u: failed to configure capture", idx, spec->chan_id);

	zassert_ok(counter_enable_capture(spec->dev, spec->chan_id),
		   "idx %zu channel %u: failed to enable capture", idx, spec->chan_id);

	ret = counter_capture_test_edge(idx, EDGE_FALLING);
	zassert_ok(ret, "idx %zu channel %u: falling edge capture test failed", idx,
		   spec->chan_id);

	ret = counter_capture_test_edge(idx, EDGE_FALLING);
	zassert_equal(ret, -EAGAIN,
		      "idx %zu channel %u: capture callback should not be called after "
		      "single shot capture",
		      idx, spec->chan_id);

	zassert_ok(counter_disable_capture(spec->dev, spec->chan_id),
		   "idx %zu channel %u: failed to disable capture", idx, spec->chan_id);
}

static void run_both_edges_continuous(size_t idx)
{
	const struct counter_capture_dt_spec *spec = &capture_dt_specs[idx];
	int ret;

	ret = counter_capture_configure(spec->dev, spec->chan_id,
					COUNTER_CAPTURE_BOTH_EDGES | COUNTER_CAPTURE_CONTINUOUS,
					capture_cb, NULL);
	if (ret == -ENOTSUP) {
		ztest_test_skip();
	}
	zassert_ok(ret, "idx %zu channel %u: failed to configure capture", idx, spec->chan_id);

	zassert_ok(counter_enable_capture(spec->dev, spec->chan_id),
		   "idx %zu channel %u: failed to enable capture", idx, spec->chan_id);

	int first_edge = (trigger_src_get(idx) == EDGE_FALLING)
				 ? EDGE_RISING
				 : EDGE_FALLING;

	for (uint8_t i = 0; i < NUM_OF_CONTINUOUS_CAPTURES; i++) {
		ret = counter_capture_test_edge(idx, first_edge);
		zassert_ok(ret, "idx %zu channel %u: edge capture test failed", idx,
			   spec->chan_id);

		ret = counter_capture_test_edge(
			idx, first_edge == EDGE_RISING ? EDGE_FALLING : EDGE_RISING);
		zassert_ok(ret, "idx %zu channel %u: edge capture test failed", idx,
			   spec->chan_id);
	}

	zassert_ok(counter_disable_capture(spec->dev, spec->chan_id),
		   "idx %zu channel %u: failed to disable capture", idx, spec->chan_id);
}

static void run_both_edges_single(size_t idx)
{
	const struct counter_capture_dt_spec *spec = &capture_dt_specs[idx];
	int ret;

	ret = counter_capture_configure(spec->dev, spec->chan_id,
					COUNTER_CAPTURE_BOTH_EDGES | COUNTER_CAPTURE_SINGLE_SHOT,
					capture_cb, NULL);
	if (ret == -ENOTSUP) {
		ztest_test_skip();
	}
	zassert_ok(ret, "idx %zu channel %u: failed to configure capture", idx, spec->chan_id);

	zassert_ok(counter_enable_capture(spec->dev, spec->chan_id),
		   "idx %zu channel %u: failed to enable capture", idx, spec->chan_id);

	int first_edge = (trigger_src_get(idx) == EDGE_FALLING)
				 ? EDGE_RISING
				 : EDGE_FALLING;

	ret = counter_capture_test_edge(idx, first_edge);
	zassert_ok(ret, "idx %zu channel %u: edge capture test failed", idx, spec->chan_id);

	ret = counter_capture_test_edge(
		idx, first_edge == EDGE_RISING ? EDGE_FALLING : EDGE_RISING);
	zassert_equal(ret, -EAGAIN,
		      "idx %zu channel %u: capture callback should not be called after "
		      "single shot capture",
		      idx, spec->chan_id);

	zassert_ok(counter_disable_capture(spec->dev, spec->chan_id),
		   "idx %zu channel %u: failed to disable capture", idx, spec->chan_id);
}

/***************************************************************
 * Generated per-channel ZTESTs
 ***************************************************************/

#define _DEFINE_RISING_CONTINUOUS(n, _) \
	ZTEST(counter_capture, test_rising_edge_continuous_capture_##n) \
	{ run_rising_edge_continuous(n); }

#define _DEFINE_RISING_SINGLE(n, _) \
	ZTEST(counter_capture, test_rising_edge_single_capture_##n) \
	{ run_rising_edge_single(n); }

#define _DEFINE_FALLING_CONTINUOUS(n, _) \
	ZTEST(counter_capture, test_falling_edge_continuous_capture_##n) \
	{ run_falling_edge_continuous(n); }

#define _DEFINE_FALLING_SINGLE(n, _) \
	ZTEST(counter_capture, test_falling_edge_single_capture_##n) \
	{ run_falling_edge_single(n); }

#define _DEFINE_BOTH_CONTINUOUS(n, _) \
	ZTEST(counter_capture, test_both_edges_continuous_capture_##n) \
	{ run_both_edges_continuous(n); }

#define _DEFINE_BOTH_SINGLE(n, _) \
	ZTEST(counter_capture, test_both_edges_single_capture_##n) \
	{ run_both_edges_single(n); }

LISTIFY(CAPTURE_COUNT, _DEFINE_RISING_CONTINUOUS, ())
LISTIFY(CAPTURE_COUNT, _DEFINE_RISING_SINGLE, ())
LISTIFY(CAPTURE_COUNT, _DEFINE_FALLING_CONTINUOUS, ())
LISTIFY(CAPTURE_COUNT, _DEFINE_FALLING_SINGLE, ())
LISTIFY(CAPTURE_COUNT, _DEFINE_BOTH_CONTINUOUS, ())
LISTIFY(CAPTURE_COUNT, _DEFINE_BOTH_SINGLE, ())

/***************************************************************
 * Suite fixtures
 ***************************************************************/

static void counter_before(void *f)
{
	int ret;

	ARG_UNUSED(f);

	k_sem_reset(&capture_sem);
	memset(&capture_ctx, 0, sizeof(capture_ctx));

	for (size_t idx = 0; idx < ARRAY_SIZE(capture_dt_specs); idx++) {
		const struct counter_capture_dt_spec *spec = &capture_dt_specs[idx];

		ret = counter_reset(spec->dev);
		zassert_ok(ret, "idx %zu channel %u: failed to reset counter", idx, spec->chan_id);

		ret = counter_start(spec->dev);
		zassert_ok(ret, "idx %zu channel %u: failed to start counter", idx, spec->chan_id);
	}
}

static void counter_after(void *f)
{
	int ret;

	ARG_UNUSED(f);

	for (size_t idx = 0; idx < ARRAY_SIZE(capture_dt_specs); idx++) {
		const struct counter_capture_dt_spec *spec = &capture_dt_specs[idx];

		ret = counter_stop(spec->dev);
		zassert_ok(ret, "idx %zu channel %u: failed to stop counter", idx, spec->chan_id);
	}
}

static void *counter_setup(void)
{
	int ret;

	for (size_t idx = 0; idx < ARRAY_SIZE(capture_dt_specs); idx++) {
		const struct counter_capture_dt_spec *spec = &capture_dt_specs[idx];

		zassert_true(device_is_ready(spec->dev),
			     "idx %zu channel %u: counter device is not ready", idx, spec->chan_id);

		ret = trigger_src_setup(idx);
		zassert_ok(ret, "idx %zu channel %u: failed to set up trigger source", idx,
			   spec->chan_id);
	}

	return NULL;
}

ZTEST_SUITE(counter_capture, NULL, counter_setup, counter_before, counter_after, NULL);

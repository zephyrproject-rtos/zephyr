/*
 * Copyright (c) 2020-2021 Vestas Wind Systems A/S
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/drivers/pwm.h>
#include <zephyr/ztest.h>
#include <string.h>

#include "test_pwm_loopback.h"

enum test_pwm_unit {
	TEST_PWM_UNIT_NSEC,
	TEST_PWM_UNIT_USEC,
};

void get_test_pwms(struct test_pwm *out, struct test_pwm *in)
{
	/* PWM generator device */
	out->dev = DEVICE_DT_GET(PWM_LOOPBACK_OUT_CTLR);
	out->pwm = PWM_LOOPBACK_OUT_CHANNEL;
	out->flags = PWM_LOOPBACK_OUT_FLAGS;
	zassert_true(device_is_ready(out->dev), "pwm loopback output device is not ready");

	/* PWM capture device */
	in->dev = DEVICE_DT_GET(PWM_LOOPBACK_IN_CTLR);
	in->pwm = PWM_LOOPBACK_IN_CHANNEL;
	in->flags = PWM_LOOPBACK_IN_FLAGS;
	zassert_true(device_is_ready(in->dev), "pwm loopback input device is not ready");
}

static void test_capture(uint32_t period, uint32_t pulse, enum test_pwm_unit unit,
		  pwm_flags_t flags)
{
	struct test_pwm in;
	struct test_pwm out;
	uint64_t period_capture = 0;
	uint64_t pulse_capture = 0;
	k_timeout_t timeout;
	int err = 0;

	get_test_pwms(&out, &in);

	switch (unit) {
	case TEST_PWM_UNIT_NSEC:
		TC_PRINT("Testing PWM capture @ %u/%u nsec\n",
			 pulse, period);
		timeout = K_NSEC(period);
		err = pwm_set(out.dev, out.pwm, period, pulse, out.flags ^=
			      (flags & PWM_POLARITY_MASK));
		break;

	case TEST_PWM_UNIT_USEC:
		TC_PRINT("Testing PWM capture @ %u/%u usec\n",
			 pulse, period);
		timeout = K_USEC(period);
		err = pwm_set(out.dev, out.pwm, PWM_USEC(period),
			      PWM_USEC(pulse), out.flags ^=
			      (flags & PWM_POLARITY_MASK));
		break;

	default:
		TC_PRINT("Unsupported test unit");
		ztest_test_fail();
	}

	zassert_equal(err, 0, "failed to set pwm output (err %d)", err);

	/* Wait for the next period to ensure the new period has taken effect before capturing it.
	 * Some PWM IPs only apply the new period after the current one completes.
	 */
	k_sleep(timeout);

	switch (unit) {
	case TEST_PWM_UNIT_NSEC:
		err = pwm_capture_nsec(in.dev, in.pwm, flags, &period_capture,
				       &pulse_capture, K_NSEC(period * 10));
		break;

	case TEST_PWM_UNIT_USEC:
		err = pwm_capture_usec(in.dev, in.pwm, flags, &period_capture,
				       &pulse_capture, K_USEC(period * 10));
		break;

	default:
		TC_PRINT("Unsupported test unit");
		ztest_test_fail();
	}

	pwm_disable_capture(in.dev, in.pwm);

	if (err == -ENOTSUP) {
		TC_PRINT("capture type not supported\n");
		ztest_test_skip();
	}

	zassert_equal(err, 0, "failed to capture pwm (err %d)", err);

	if (flags & PWM_CAPTURE_TYPE_PERIOD) {
		zassert_within(period_capture, period, period / 100,
			       "period capture off by more than 1%%");
	}

	if (flags & PWM_CAPTURE_TYPE_PULSE) {
		zassert_within(pulse_capture, pulse, pulse / 100,
			       "pulse capture off by more than 1%%");
	}
}

ZTEST_USER(pwm_loopback, test_pulse_capture)
{
	test_capture(CONFIG_TEST_PWM_PERIOD_NSEC, CONFIG_TEST_PWM_PULSE_NSEC,
		     TEST_PWM_UNIT_NSEC,
		     PWM_CAPTURE_TYPE_PULSE | PWM_POLARITY_NORMAL);
	test_capture(CONFIG_TEST_PWM_PERIOD_USEC, CONFIG_TEST_PWM_PULSE_USEC,
		     TEST_PWM_UNIT_USEC,
		     PWM_CAPTURE_TYPE_PULSE | PWM_POLARITY_NORMAL);
}

ZTEST_USER(pwm_loopback, test_pulse_capture_inverted)
{
	test_capture(CONFIG_TEST_PWM_PERIOD_NSEC, CONFIG_TEST_PWM_PULSE_NSEC,
		     TEST_PWM_UNIT_NSEC,
		     PWM_CAPTURE_TYPE_PULSE | PWM_POLARITY_INVERTED);
	test_capture(CONFIG_TEST_PWM_PERIOD_USEC, CONFIG_TEST_PWM_PULSE_USEC,
		     TEST_PWM_UNIT_USEC,
		     PWM_CAPTURE_TYPE_PULSE | PWM_POLARITY_INVERTED);
}

ZTEST_USER(pwm_loopback, test_period_capture)
{
	test_capture(CONFIG_TEST_PWM_PERIOD_NSEC, CONFIG_TEST_PWM_PULSE_NSEC,
		     TEST_PWM_UNIT_NSEC,
		     PWM_CAPTURE_TYPE_PERIOD | PWM_POLARITY_NORMAL);
	test_capture(CONFIG_TEST_PWM_PERIOD_USEC, CONFIG_TEST_PWM_PULSE_USEC,
		     TEST_PWM_UNIT_USEC,
		     PWM_CAPTURE_TYPE_PERIOD | PWM_POLARITY_NORMAL);
}

ZTEST_USER(pwm_loopback, test_period_capture_inverted)
{
	test_capture(CONFIG_TEST_PWM_PERIOD_NSEC, CONFIG_TEST_PWM_PULSE_NSEC,
		     TEST_PWM_UNIT_NSEC,
		     PWM_CAPTURE_TYPE_PERIOD | PWM_POLARITY_INVERTED);
	test_capture(CONFIG_TEST_PWM_PERIOD_USEC, CONFIG_TEST_PWM_PULSE_USEC,
		     TEST_PWM_UNIT_USEC,
		     PWM_CAPTURE_TYPE_PERIOD | PWM_POLARITY_INVERTED);
}

ZTEST_USER(pwm_loopback, test_pulse_and_period_capture)
{
	test_capture(CONFIG_TEST_PWM_PERIOD_NSEC, CONFIG_TEST_PWM_PULSE_NSEC,
		     TEST_PWM_UNIT_NSEC,
		     PWM_CAPTURE_TYPE_BOTH | PWM_POLARITY_NORMAL);
	test_capture(CONFIG_TEST_PWM_PERIOD_USEC, CONFIG_TEST_PWM_PULSE_USEC,
		     TEST_PWM_UNIT_USEC,
		     PWM_CAPTURE_TYPE_BOTH | PWM_POLARITY_NORMAL);
}

#if defined(CONFIG_PWM_CAPTURE_WITH_DMA)
#define CAPTURE_MULTIPLE_COUNT 32U
#define CAPTURE_MULTIPLE_SAMPLES_PER_HALF (CAPTURE_MULTIPLE_COUNT / 2U)

static uint32_t capture_multiple_period_buffer[CAPTURE_MULTIPLE_COUNT] __aligned(32);
static uint32_t capture_multiple_pulse_buffer[CAPTURE_MULTIPLE_COUNT] __aligned(32);

struct pwm_capture_multiple_test_result {
	uint32_t periods[2][CAPTURE_MULTIPLE_SAMPLES_PER_HALF];
	uint32_t pulses[2][CAPTURE_MULTIPLE_SAMPLES_PER_HALF];
	size_t halves_copied;
	pwm_flags_t flags;
	int status;
	struct k_sem done;
};

static struct pwm_capture_multiple_test_result capture_multiple_result;

static void capture_multiple_callback(const struct device *dev, uint32_t channel,
				   const uint32_t *period_cycles, const uint32_t *pulse_cycles,
				   size_t count, int status, void *user_data)
{
	struct pwm_capture_multiple_test_result *result = user_data;
	size_t offset = result->halves_copied * CAPTURE_MULTIPLE_SAMPLES_PER_HALF;

	ARG_UNUSED(dev);
	ARG_UNUSED(channel);

	/* Continuous capture can deliver more callbacks after the test has both halves. */
	if (result->halves_copied >= ARRAY_SIZE(result->periods)) {
		return;
	}

	/* Expect the first half of each buffer, then the second. */
	if (status == 0) {
		if (count != CAPTURE_MULTIPLE_SAMPLES_PER_HALF) {

			result->status = -EIO;
			k_sem_give(&result->done);
			return;
		} else if (period_cycles != &capture_multiple_period_buffer[offset] ||
			   pulse_cycles != &capture_multiple_pulse_buffer[offset]) {

			result->status = -EIO;
			k_sem_give(&result->done);
			return;
		}
	}

	/* Copy only the requested measurements before DMA reuses this half. */
	if ((result->flags & PWM_CAPTURE_TYPE_PERIOD) != 0U) {
		memcpy(result->periods[result->halves_copied], period_cycles,
		       count * sizeof(*period_cycles));
	}
	if ((result->flags & PWM_CAPTURE_TYPE_PULSE) != 0U) {
		memcpy(result->pulses[result->halves_copied], pulse_cycles,
		       count * sizeof(*pulse_cycles));
	}

	/* Wake the test once both halves have been copied and are ready to check. */
	result->halves_copied++;
	if (result->halves_copied == ARRAY_SIZE(result->periods)) {
		k_sem_give(&result->done);
	}
}

static void test_capture_multiple(pwm_flags_t type)
{
	struct test_pwm in;
	struct test_pwm out;
	struct pwm_capture_multiple config = {
		.flags = type | PWM_CAPTURE_MODE_CONTINUOUS,
		.period_buf = capture_multiple_period_buffer,
		.pulse_buf = capture_multiple_pulse_buffer,
		.count = CAPTURE_MULTIPLE_COUNT,
		.callback = capture_multiple_callback,
		.user_data = &capture_multiple_result,
	};
	uint64_t nsec;
	int err;

	get_test_pwms(&out, &in);
	config.channel = in.pwm;
	config.flags |= in.flags;

	TC_PRINT("capture multi samples: type=%s, period=%u ns, pulse=%u ns, buffer=%u samples\n",
		 type == PWM_CAPTURE_TYPE_PERIOD ? "period" :
		 type == PWM_CAPTURE_TYPE_PULSE ? "pulse" : "period and pulse",
		 CONFIG_TEST_PWM_PERIOD_NSEC, CONFIG_TEST_PWM_PULSE_NSEC,
		 CAPTURE_MULTIPLE_COUNT);

	memset(&capture_multiple_result, 0, sizeof(capture_multiple_result));
	capture_multiple_result.flags = type;
	k_sem_init(&capture_multiple_result.done, 0, 1);

	err = pwm_set(out.dev, out.pwm, CONFIG_TEST_PWM_PERIOD_NSEC,
		      CONFIG_TEST_PWM_PULSE_NSEC, out.flags);
	zassert_equal(err, 0, "failed to set PWM output (%d)", err);

	err = pwm_configure_capture_multiple(in.dev, &config);
	zassert_equal(err, 0, "failed to configure capture of multiple samples (%d)", err);

	err = pwm_enable_capture(in.dev, in.pwm);
	zassert_equal(err, 0, "failed to enable capture of multiple samples (%d)", err);

	err = k_sem_take(&capture_multiple_result.done, K_SECONDS(5));
	int stop_err = pwm_disable_capture(in.dev, in.pwm);

	TC_PRINT("capture multiple samples: halves copied=%zu, samples per half=%u, status=%d\n",
		 capture_multiple_result.halves_copied, CAPTURE_MULTIPLE_SAMPLES_PER_HALF,
		 capture_multiple_result.status);
	zassert_equal(stop_err, 0, "failed to disable capture (%d)", stop_err);
	zassert_equal(err, 0, "capture of multiple samples timed out (%d)", err);
	zassert_equal(capture_multiple_result.status, 0,
		      "capture callback failed for type 0x%x after %zu buffer halves (%d)",
		      type, capture_multiple_result.halves_copied, capture_multiple_result.status);
	zassert_equal(capture_multiple_result.halves_copied, 2U, "expected both buffer halves");

	for (size_t sample = 0; sample < CAPTURE_MULTIPLE_SAMPLES_PER_HALF; sample++) {
		if ((type & PWM_CAPTURE_TYPE_PERIOD) != 0U) {
			err = pwm_cycles_to_nsec(in.dev, in.pwm,
						 capture_multiple_result.periods[1][sample], &nsec);
			zassert_equal(err, 0, "period conversion failed (%d)", err);
			zassert_within(nsec, CONFIG_TEST_PWM_PERIOD_NSEC,
				       CONFIG_TEST_PWM_PERIOD_NSEC / 100U,
				       "unexpected period in sample %zu", sample);
		}
		if ((type & PWM_CAPTURE_TYPE_PULSE) != 0U) {
			err = pwm_cycles_to_nsec(in.dev, in.pwm,
						 capture_multiple_result.pulses[1][sample], &nsec);
			zassert_equal(err, 0, "pulse conversion failed (%d)", err);
			zassert_within(nsec, CONFIG_TEST_PWM_PULSE_NSEC,
				       CONFIG_TEST_PWM_PULSE_NSEC / 100U,
				       "unexpected pulse in sample %zu", sample);
		}
	}
}

ZTEST(pwm_loopback, test_capture_multiple)
{
	test_capture_multiple(PWM_CAPTURE_TYPE_PERIOD);
	test_capture_multiple(PWM_CAPTURE_TYPE_PULSE);
	test_capture_multiple(PWM_CAPTURE_TYPE_BOTH);
}

ZTEST(pwm_loopback, test_capture_multiple_invalid_config)
{
	struct test_pwm in;
	struct test_pwm out;
	struct pwm_capture_multiple config = {
		.flags = PWM_CAPTURE_TYPE_BOTH | PWM_CAPTURE_MODE_CONTINUOUS,
		.period_buf = capture_multiple_period_buffer,
		.pulse_buf = capture_multiple_pulse_buffer,
		.count = CAPTURE_MULTIPLE_COUNT,
		.callback = capture_multiple_callback,
		.user_data = &capture_multiple_result,
	};

	get_test_pwms(&out, &in);
	config.channel = in.pwm;

	/* A configuration must be supplied. */
	zassert_equal(pwm_configure_capture_multiple(in.dev, NULL), -EINVAL);

	/* A callback is required to report captured samples. */
	config.callback = NULL;
	zassert_equal(pwm_configure_capture_multiple(in.dev, &config), -EINVAL);
	config.callback = capture_multiple_callback;

	/* Capturing both period and pulse requires a pulse buffer. */
	config.pulse_buf = NULL;
	zassert_equal(pwm_configure_capture_multiple(in.dev, &config), -EINVAL);
	config.pulse_buf = capture_multiple_pulse_buffer;
}
#endif

ZTEST_USER(pwm_loopback, test_period_shrink_while_running)
{
	struct test_pwm in;
	struct test_pwm out;
	uint32_t long_period = CONFIG_TEST_PWM_PERIOD_USEC;
	/* Floor of 2 keeps short_period / 2 (the pulse width below) from rounding to 0. */
	uint32_t short_period = MAX(long_period / 10, 2);
	uint64_t period_capture = 0;
	uint64_t pulse_capture = 0;
	int err;

	get_test_pwms(&out, &in);

	TC_PRINT("Testing period shrink %u -> %u usec while running\n", long_period, short_period);

	err = pwm_set(out.dev, out.pwm, PWM_USEC(long_period), PWM_USEC(long_period / 2),
		      out.flags);
	zassert_equal(err, 0, "failed to set long pwm period (err %d)", err);

	/*
	 * Let the counter advance well past the shorter period's match value
	 * before shrinking the period. A driver that reprograms the period
	 * without realigning its counter leaves the counter above the new match
	 * value, so the match never fires again and the output stops.
	 */
	k_sleep(K_USEC(long_period * 3 / 4));

	err = pwm_set(out.dev, out.pwm, PWM_USEC(short_period), PWM_USEC(short_period / 2),
		      out.flags);
	zassert_equal(err, 0, "failed to shrink pwm period (err %d)", err);

	/* Allow drivers that only apply a new period at the next period boundary to catch up. */
	k_sleep(K_USEC(long_period));

	err = pwm_capture_usec(in.dev, in.pwm, in.flags | PWM_CAPTURE_TYPE_PERIOD, &period_capture,
			       &pulse_capture, K_USEC(short_period * 10));
	pwm_disable_capture(in.dev, in.pwm);

	if (err == -ENOTSUP) {
		TC_PRINT("period capture not supported\n");
		ztest_test_skip();
	}

	zassert_equal(err, 0, "no pwm output after shrinking the period (err %d)", err);
	zassert_within(period_capture, short_period, MAX(short_period / 100, 1),
		       "period capture off by more than 1%%");
}

ZTEST_USER(pwm_loopback, test_capture_timeout)
{
	struct test_pwm in;
	struct test_pwm out;
	uint32_t period;
	uint32_t pulse;
	int err;

	get_test_pwms(&out, &in);

	err = pwm_set_cycles(out.dev, out.pwm, 100, 0, out.flags);
	zassert_equal(err, 0, "failed to set pwm output (err %d)", err);

	err = pwm_capture_cycles(in.dev, in.pwm, PWM_CAPTURE_TYPE_PULSE,
				 &period, &pulse, K_MSEC(1000));
	if (err == -ENOTSUP) {
		TC_PRINT("Pulse capture not supported, "
			 "trying period capture\n");
		err = pwm_capture_cycles(in.dev, in.pwm,
					 PWM_CAPTURE_TYPE_PERIOD, &period,
					 &pulse, K_MSEC(1000));
		if (err == -ENOTSUP) {
			TC_PRINT("capture type not supported\n");
			ztest_test_skip();
		}
	}

	zassert_equal(err, -EAGAIN, "pwm capture did not timeout (err %d)",
		      err);
}

static void continuous_capture_callback(const struct device *dev,
					uint32_t pwm,
					uint32_t period_cycles,
					uint32_t pulse_cycles,
					int status,
					void *user_data)
{
	struct test_pwm_callback_data *data = user_data;

	if (data->count > data->buffer_len) {
		/* Safe guard in case capture is not disabled */
		return;
	}

	if (status != 0) {
		/* Error occurred */
		data->status = status;
		k_sem_give(&data->sem);
	}

	if (data->pulse_capture) {
		data->buffer[data->count++] = pulse_cycles;
	} else {
		data->buffer[data->count++] = period_cycles;
	}

	if (data->count > data->buffer_len) {
		data->status = 0;
		k_sem_give(&data->sem);
	}
}

ZTEST(pwm_loopback, test_continuous_capture)
{
	struct test_pwm in;
	struct test_pwm out;
	uint32_t buffer[10];
	struct test_pwm_callback_data data = {
		.buffer = buffer,
		.buffer_len = ARRAY_SIZE(buffer),
		.count = 0,
		.pulse_capture = true,
	};
	uint64_t usec = 0;
	int err;
	int i;

	get_test_pwms(&out, &in);

	memset(buffer, 0, sizeof(buffer));
	k_sem_init(&data.sem, 0, 1);

	err = pwm_set(out.dev, out.pwm, PWM_USEC(CONFIG_TEST_PWM_PERIOD_USEC),
		      PWM_USEC(CONFIG_TEST_PWM_PULSE_USEC), out.flags);
	zassert_equal(err, 0, "failed to set pwm output (err %d)", err);

	err = pwm_configure_capture(in.dev, in.pwm,
				    in.flags |
				    PWM_CAPTURE_MODE_CONTINUOUS |
				    PWM_CAPTURE_TYPE_PULSE,
				    continuous_capture_callback, &data);
	if (err == -ENOTSUP) {
		TC_PRINT("Pulse capture not supported, "
			 "trying period capture\n");
		err = pwm_configure_capture(in.dev, in.pwm,
					    in.flags |
					    PWM_CAPTURE_MODE_CONTINUOUS |
					    PWM_CAPTURE_TYPE_PERIOD,
					    continuous_capture_callback, &data);
		if (err == -ENOTSUP) {
			TC_PRINT("capture type not supported\n");
			ztest_test_skip();
		} else {
			zassert_equal(err, 0, "failed to configure pwm input (err %d)",
					err);
			data.pulse_capture = false;
		}
	}

	err = pwm_enable_capture(in.dev, in.pwm);
	zassert_equal(err, 0, "failed to enable pwm capture (err %d)", err);

	err = k_sem_take(&data.sem, K_USEC(CONFIG_TEST_PWM_PERIOD_USEC * data.buffer_len * 10));
	zassert_equal(err, 0, "pwm capture timed out (err %d)", err);
	zassert_equal(data.status, 0, "pwm capture failed (err %d)", err);

	err = pwm_disable_capture(in.dev, in.pwm);
	zassert_equal(err, 0, "failed to disable pwm capture (err %d)", err);

	for (i = 0; i < data.buffer_len; i++) {
		err = pwm_cycles_to_usec(in.dev, in.pwm, buffer[i], &usec);
		zassert_equal(err, 0, "failed to calculate usec (err %d)", err);

		if (data.pulse_capture) {
			zassert_within(usec, CONFIG_TEST_PWM_PULSE_USEC,
						CONFIG_TEST_PWM_PULSE_USEC / 100,
				       "pulse capture off by more than 1%%");
		} else {
			zassert_within(usec, CONFIG_TEST_PWM_PERIOD_USEC,
						CONFIG_TEST_PWM_PERIOD_USEC / 100,
				       "period capture off by more than 1%%");
		}
	}
}

ZTEST(pwm_loopback, test_capture_busy)
{
	struct test_pwm in;
	struct test_pwm out;
	uint32_t buffer[10];
	struct test_pwm_callback_data data = {
		.buffer = buffer,
		.buffer_len = ARRAY_SIZE(buffer),
		.count = 0,
		.pulse_capture = true,
	};
	pwm_flags_t flags = PWM_CAPTURE_MODE_SINGLE |
		PWM_CAPTURE_TYPE_PULSE;
	int err;

	get_test_pwms(&out, &in);

	memset(buffer, 0, sizeof(buffer));
	k_sem_init(&data.sem, 0, 1);

	err = pwm_set_cycles(out.dev, out.pwm, 100, 0, out.flags);
	zassert_equal(err, 0, "failed to set pwm output (err %d)", err);

	err = pwm_configure_capture(in.dev, in.pwm, in.flags | flags,
				    continuous_capture_callback, &data);
	if (err == -ENOTSUP) {
		TC_PRINT("Pulse capture not supported, "
			 "trying period capture\n");
		flags = PWM_CAPTURE_MODE_SINGLE | PWM_CAPTURE_TYPE_PERIOD;
		err = pwm_configure_capture(in.dev, in.pwm, in.flags | flags,
					    continuous_capture_callback, &data);
		if (err == -ENOTSUP) {
			TC_PRINT("capture type not supported\n");
			ztest_test_skip();
		} else {
			zassert_equal(err, 0, "failed to configure pwm input (err %d)",
					err);
			data.pulse_capture = false;
		}
	}

	err = pwm_enable_capture(in.dev, in.pwm);
	zassert_equal(err, 0, "failed to enable pwm capture (err %d)", err);

	err = pwm_configure_capture(in.dev, in.pwm, in.flags | flags,
				    continuous_capture_callback, &data);
	zassert_equal(err, -EBUSY, "pwm capture not busy (err %d)", err);

	err = pwm_enable_capture(in.dev, in.pwm);
	zassert_equal(err, -EBUSY, "pwm capture not busy (err %d)", err);

	err = pwm_disable_capture(in.dev, in.pwm);
	zassert_equal(err, 0, "failed to disable pwm capture (err %d)", err);
}

#if DT_NODE_HAS_PROP(DT_PATH(zephyr_user), pwms)
/*
 * Generate and capture on the same instance. Each captured period then holds
 * exactly one counter rollover, so a wrong rollover length shows up as an exact
 * error instead of hiding inside the 1% tolerance.
 */
ZTEST(pwm_loopback, test_period_capture_same_instance)
{
	const struct pwm_dt_spec out = PWM_DT_SPEC_GET_BY_IDX(DT_PATH(zephyr_user), 0);
	const struct pwm_dt_spec in = PWM_DT_SPEC_GET_BY_IDX(DT_PATH(zephyr_user), 1);
	const uint32_t period = 1000U;
	uint32_t period_capture = 0;
	uint32_t pulse_capture = 0;
	uint64_t period_usec;
	int err;

	zassert_true(pwm_is_ready_dt(&out), "same-instance output device is not ready");
	zassert_true(pwm_is_ready_dt(&in), "same-instance input device is not ready");

	err = pwm_cycles_to_usec(out.dev, out.channel, period, &period_usec);
	zassert_equal(err, 0, "failed to calculate usec (err %d)", err);

	err = pwm_set_cycles(out.dev, out.channel, period, period / 4U, out.flags);
	zassert_equal(err, 0, "failed to set pwm output (err %d)", err);

	k_sleep(K_USEC(period_usec));

	err = pwm_capture_cycles(in.dev, in.channel,
				 in.flags | PWM_CAPTURE_TYPE_PERIOD | PWM_POLARITY_INVERTED,
				 &period_capture, &pulse_capture, K_USEC(period_usec * 10));

	/* Leave the line at a constant inactive level for the tests that follow. */
	(void)pwm_set_cycles(out.dev, out.channel, period, 0, out.flags);

	if (err == -ENOTSUP) {
		TC_PRINT("period capture not supported\n");
		ztest_test_skip();
	}

	zassert_equal(err, 0, "failed to capture pwm (err %d)", err);
	zassert_equal(period_capture, period, "period capture %u cycles, expected %u",
		      period_capture, period);
}
#endif /* DT_NODE_HAS_PROP(DT_PATH(zephyr_user), pwms) */

/*
 * SPDX-FileCopyrightText: Copyright 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <limits.h>

#include <zephyr/drivers/counter.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

#define RTC_WAKE_NODE    DT_COMPAT_GET_ANY_STATUS_OKAY(nxp_lpc_rtc_highres)
#define RTC_SECONDS_NODE DT_PARENT(RTC_WAKE_NODE)

BUILD_ASSERT(DT_NODE_HAS_COMPAT_STATUS(RTC_SECONDS_NODE, nxp_lpc_rtc, okay),
	     "The high-resolution counter must have an enabled 1 Hz RTC parent");

K_SEM_DEFINE(top_cnt_sem, 0, UINT_MAX);
K_SEM_DEFINE(alarm_cnt_sem, 0, UINT_MAX);

static volatile uint32_t top_cnt;
static volatile uint32_t alarm_cnt;
static uint8_t top_user_data;

static void top_handler(const struct device *dev, void *user_data)
{
	zassert_true(user_data == &top_user_data, "%s: Unexpected callback", dev->name);

	if (IS_ENABLED(CONFIG_ZERO_LATENCY_IRQS)) {
		top_cnt++;
		return;
	}

	k_sem_give(&top_cnt_sem);
}

static uint32_t get_top_handler_count(void)
{
	return IS_ENABLED(CONFIG_ZERO_LATENCY_IRQS) ? top_cnt : k_sem_count_get(&top_cnt_sem);
}

static void alarm_handler(const struct device *dev, uint8_t chan_id, uint32_t counter,
			  void *user_data)
{
	const uint32_t processing_limit_us = 1000U;
	uint32_t now;
	uint32_t top;
	uint32_t diff;

	ARG_UNUSED(chan_id);
	ARG_UNUSED(user_data);

	zassert_ok(counter_get_value(dev, &now), "%s: Counter read failed", dev->name);

	top = counter_get_top_value(dev);
	if (counter_is_counting_up(dev)) {
		diff = (now < counter) ? (now + top - counter) : (now - counter);
	} else {
		diff = (now > counter) ? (counter + top - now) : (counter - now);
	}

	zassert_true(diff <= counter_us_to_ticks(dev, processing_limit_us),
		     "%s: Alarm callback processing limit exceeded", dev->name);

	if (IS_ENABLED(CONFIG_ZERO_LATENCY_IRQS)) {
		alarm_cnt++;
		return;
	}

	zassert_true(k_is_in_isr(), "%s: Expected interrupt context", dev->name);
	k_sem_give(&alarm_cnt_sem);
}

static void alarm_capable_handler(const struct device *dev, uint8_t chan_id, uint32_t counter,
				  void *user_data)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(chan_id);
	ARG_UNUSED(counter);
	ARG_UNUSED(user_data);
}

static uint32_t get_alarm_handler_count(void)
{
	return IS_ENABLED(CONFIG_ZERO_LATENCY_IRQS) ? alarm_cnt : k_sem_count_get(&alarm_cnt_sem);
}

ZTEST(counter_mcux_lpc_rtc, test_wake_stop_discards_pending_top)
{
	const struct device *const wake = DEVICE_DT_GET(RTC_WAKE_NODE);
	const struct counter_top_cfg top_cfg = {
		.ticks = counter_us_to_ticks(wake, 10U * USEC_PER_MSEC),
		.callback = top_handler,
		.user_data = &top_user_data,
	};
	const struct counter_top_cfg reset_cfg = {
		.ticks = counter_get_max_top_value(wake),
	};
	uint32_t pending;
	uint32_t pending_after_stop;
	uint32_t callbacks;
	unsigned int key;
	int start_err;
	int stop_err;

	k_sem_reset(&top_cnt_sem);
	top_cnt = 0U;
	zassert_ok(counter_set_top_value(wake, &top_cfg));

	/* Defer the interrupt until the stop path has handled the pending timeout. */
	key = irq_lock();
	start_err = counter_start(wake);
	k_busy_wait(40U * USEC_PER_MSEC);
	pending = counter_get_pending_int(wake);
	stop_err = counter_stop(wake);
	pending_after_stop = counter_get_pending_int(wake);
	irq_unlock(key);

	callbacks = get_top_handler_count();
	zassert_ok(counter_set_top_value(wake, &reset_cfg));
	zassert_ok(start_err);
	zassert_ok(stop_err);
	zassert_not_equal(pending, 0U, "Wake counter did not reach its top");
	zassert_equal(pending_after_stop, 0U, "Wake timeout still pending after stop");
	zassert_equal(callbacks, 0U, "Wake callback fired after stop");
}

ZTEST(counter_mcux_lpc_rtc, test_wake_stop_keeps_seconds_running)
{
	const struct device *const wake = DEVICE_DT_GET(RTC_WAKE_NODE);
	const struct device *const seconds = DEVICE_DT_GET(RTC_SECONDS_NODE);
	uint32_t before;
	uint32_t after;
	int stop_err;

	zassert_ok(counter_stop(seconds));
	zassert_ok(counter_start(wake));
	zassert_ok(counter_start(seconds));
	stop_err = counter_stop(seconds);
	zassert_ok(counter_stop(wake));

	zassert_ok(counter_get_value(seconds, &before));
	k_busy_wait(2U * USEC_PER_SEC);
	zassert_ok(counter_get_value(seconds, &after));
	zassert_ok(counter_stop(seconds));
	zassert_equal(stop_err, -EBUSY, "Stopping the seconds counter would stop the wake counter");
	zassert_not_equal(after, before, "Stopping the wake counter stopped the seconds counter");
}

ZTEST(counter_mcux_lpc_rtc, test_wake_start_rejects_stopped_seconds_alarm)
{
	const struct device *const wake = DEVICE_DT_GET(RTC_WAKE_NODE);
	const struct device *const seconds = DEVICE_DT_GET(RTC_SECONDS_NODE);
	const struct counter_alarm_cfg alarm_cfg = {
		.ticks = 2U,
		.callback = alarm_handler,
	};
	uint32_t callbacks;
	bool expired;
	int wake_err;

	k_sem_reset(&alarm_cnt_sem);
	alarm_cnt = 0U;
	zassert_ok(counter_start(seconds));
	zassert_ok(counter_set_channel_alarm(seconds, 0, &alarm_cfg));
	zassert_ok(counter_stop(seconds));

	wake_err = counter_start(wake);
	k_busy_wait(3U * USEC_PER_SEC);
	if (wake_err == 0) {
		zassert_ok(counter_stop(wake));
	}
	zexpect_equal(wake_err, -EBUSY, "Wake counter accepted a stopped 1 Hz alarm");
	callbacks = get_alarm_handler_count();
	zexpect_equal(callbacks, 0U, "1 Hz alarm fired while stopped");

	zassert_ok(counter_start(seconds));
	expired = WAIT_FOR(get_alarm_handler_count() > callbacks, 8U * USEC_PER_SEC, k_msleep(10));
	if (!expired) {
		zexpect_ok(counter_cancel_channel_alarm(seconds, 0));
	}
	zassert_ok(counter_stop(seconds));
	zassert_true(expired, "1 Hz alarm did not fire after restarting");
}

ZTEST(counter_mcux_lpc_rtc, test_seconds_alarm_rejected_while_wake_owns_rtc)
{
	const struct device *const wake = DEVICE_DT_GET(RTC_WAKE_NODE);
	const struct device *const seconds = DEVICE_DT_GET(RTC_SECONDS_NODE);
	const struct counter_alarm_cfg alarm_cfg = {
		.ticks = 2U,
		.callback = alarm_capable_handler,
	};
	int alarm_err;

	zassert_ok(counter_stop(seconds));
	zassert_ok(counter_start(wake));
	alarm_err = counter_set_channel_alarm(seconds, 0, &alarm_cfg);
	if (alarm_err == 0) {
		zassert_ok(counter_cancel_channel_alarm(seconds, 0));
	}
	zexpect_equal(alarm_err, -EBUSY, "1 Hz alarm accepted without starting the 1 Hz counter");

	zexpect_ok(counter_start(seconds));
	alarm_err = counter_set_channel_alarm(seconds, 0, &alarm_cfg);
	if (alarm_err == 0) {
		zexpect_ok(counter_cancel_channel_alarm(seconds, 0));
	}
	zassert_ok(counter_stop(wake));
	zassert_ok(counter_stop(seconds));
	zassert_ok(alarm_err, "1 Hz alarm rejected after starting the 1 Hz counter");
}

ZTEST(counter_mcux_lpc_rtc, test_wake_start_ignores_cancelled_seconds_alarm)
{
	const struct device *const wake = DEVICE_DT_GET(RTC_WAKE_NODE);
	const struct device *const seconds = DEVICE_DT_GET(RTC_SECONDS_NODE);
	const unsigned int irq = DT_IRQN(RTC_SECONDS_NODE);
	const struct counter_alarm_cfg alarm_cfg = {
		.ticks = 2U,
		.callback = alarm_capable_handler,
	};
	uint32_t stopped_ticks;
	uint32_t ticks;
	uint32_t pending = 0U;
	bool elapsed = false;
	int start_err;
	int read_err = 0;
	int stop_err = 0;

	zassert_ok(counter_start(seconds));
	zassert_ok(counter_set_channel_alarm(seconds, 0, &alarm_cfg));
	zassert_ok(counter_stop(seconds));
	zassert_ok(counter_cancel_channel_alarm(seconds, 0));
	zassert_ok(counter_get_value(seconds, &stopped_ticks));

	/* Keep the shared ISR from clearing a stale seconds match before we check it. */
	irq_disable(irq);
	start_err = counter_start(wake);
	if (start_err == 0) {
		/* Wait past the old match to allow the alarm flag to latch. */
		elapsed = WAIT_FOR((read_err = counter_get_value(seconds, &ticks)) != 0 ||
				   ticks - stopped_ticks > alarm_cfg.ticks,
				   8U * USEC_PER_SEC, k_busy_wait(USEC_PER_MSEC));
		pending = counter_get_pending_int(seconds);
		stop_err = counter_stop(wake);
	}
	irq_enable(irq);

	zassert_ok(start_err);
	zassert_ok(read_err);
	zassert_ok(stop_err);
	zassert_true(elapsed, "1 Hz hardware counter did not reach the old alarm");
	zassert_equal(pending, 0U, "Cancelled 1 Hz alarm raised an interrupt in wake-only mode");
}

static void *setup(void)
{
	const struct device *const wake = DEVICE_DT_GET(RTC_WAKE_NODE);
	const struct device *const seconds = DEVICE_DT_GET(RTC_SECONDS_NODE);

	k_busy_wait(300U * USEC_PER_MSEC);
	zassert_true(device_is_ready(wake), "Wake counter is not ready");
	zassert_true(device_is_ready(seconds), "Seconds counter is not ready");

	return NULL;
}

ZTEST_SUITE(counter_mcux_lpc_rtc, NULL, setup, NULL, NULL, NULL);

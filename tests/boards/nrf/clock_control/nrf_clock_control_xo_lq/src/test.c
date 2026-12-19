/*
 * Copyright (c) 2024 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/devicetree.h>
#include <zephyr/devicetree/clocks.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/clock_control/nrf_clock_control.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/ztest.h>
#include <zephyr/ztress.h>
#include <zephyr/logging/log.h>
#include <zephyr/random/random.h>

LOG_MODULE_REGISTER(test);

#if DT_HAS_COMPAT_STATUS_OKAY(nordic_nrf_clock_xo)
#define XO_CLK_DEV DEVICE_DT_GET_ONE(nordic_nrf_clock_xo)
#else
#error "nordic,nrf-clock-xo node is required for this test"
#endif

static const struct nrf_clock_spec xo_spec_hi = {
	.frequency = 0,
	.accuracy = 0,
	.precision = NRF_CLOCK_CONTROL_PRECISION_HIGH,
};

static const struct nrf_clock_spec xo_spec_lo = {
	.frequency = 0,
	.accuracy = 0,
	.precision = NRF_CLOCK_CONTROL_PRECISION_DEFAULT,
};

static bool xo_clock_is_off(const struct device *dev)
{
	return (clock_control_get_status(dev, NULL) == CLOCK_CONTROL_STATUS_OFF);
}

static int xo_request_complete(const struct device *dev, const struct nrf_clock_spec *spec)
{
	struct onoff_client cli;
	int ret;
	int res;

	sys_notify_init_spinwait(&cli.notify);
	ret = nrf_clock_control_request(dev, spec, &cli);
	zassert_between_inclusive(ret, 0, 2, "request observed state: %d", ret);
	do {
		ret = sys_notify_fetch_result(&cli.notify, &res);
		k_yield();
	} while (ret == -EAGAIN);
	zassert_ok(ret, "notify fetch failed");
	return res;
}

static void test_xo_request_and_release(const struct device *dev,
					const struct nrf_clock_spec *spec)
{
	int ret;

	ret = xo_request_complete(dev, spec);
	zassert_ok(ret, "request for precision %u failed", spec->precision);

	ret = nrf_clock_control_release(dev, spec);
	zassert_true(ret >= 0, "release failed: %d", ret);
	k_busy_wait(5000);
	zassert_true(xo_clock_is_off(dev), "clock still on after release");
}

static void test_xo_cancel_or_release(const struct device *dev,
				      const struct nrf_clock_spec *spec)
{
	struct onoff_client cli;
	int ret;

	sys_notify_init_spinwait(&cli.notify);
	ret = nrf_clock_control_request(dev, spec, &cli);
	zassert_true(ret == ONOFF_STATE_OFF, "onoff state machine not off");

	ret = nrf_clock_control_cancel_or_release(dev, spec, &cli);
	zassert_true((ret == ONOFF_STATE_TO_ON) || (ret == ONOFF_STATE_ON),
		     "onoff state machine not on or to on");
	k_busy_wait(5000);
	zassert_true(xo_clock_is_off(dev), "clock still on after cancel_or_release");
}

ZTEST(nrf_clock_control_xo_lq, test_low_quality_xo_basic)
{
	const struct device *dev = XO_CLK_DEV;
	int ret;

	zassert_true(device_is_ready(dev), "%s is not ready", dev->name);

	/* Onoff API: request / release with high and low precision. */
	test_xo_request_and_release(dev, &xo_spec_hi);
	test_xo_request_and_release(dev, &xo_spec_lo);
	test_xo_request_and_release(dev, NULL);

	/* Onoff API: cancel_or_release with high and low precision. */
	test_xo_cancel_or_release(dev, &xo_spec_hi);
	test_xo_cancel_or_release(dev, &xo_spec_lo);
	test_xo_cancel_or_release(dev, NULL);

	struct onoff_client cli_high_quality;
	struct onoff_client cli_low_quality;
	int res;

	sys_notify_init_spinwait(&cli_high_quality.notify);
	sys_notify_init_spinwait(&cli_low_quality.notify);

	ret = nrf_clock_control_request(dev, &xo_spec_hi, &cli_high_quality);
	zassert_true(ret == ONOFF_STATE_OFF, "nrf_clock_control_request high quality failed");
	ret = nrf_clock_control_request(dev, &xo_spec_lo, &cli_low_quality);
	zassert_true(ret == ONOFF_STATE_TO_ON, "nrf_clock_control_request low quality failed");

	do {
		ret = sys_notify_fetch_result(&cli_low_quality.notify, &res);
		k_yield();
	} while (ret == -EAGAIN);
	zassert_ok(ret, "notify fetch failed");
	zassert_ok(res, "low quality request failed");

	ret = nrf_clock_control_release(dev, &xo_spec_lo);
	zassert_true(ret == ONOFF_STATE_ON, "release low quality failed: %d", ret);

	ret = nrf_clock_control_release(dev, &xo_spec_hi);
	zassert_true(ret == -ENOTSUP, "release high quality success or wrong error code: %d", ret);

	do {
		ret = sys_notify_fetch_result(&cli_high_quality.notify, &res);
		k_yield();
	} while (ret == -EAGAIN);
	zassert_ok(ret, "notify fetch failed");
	zassert_ok(res, "high quality request failed");

	ret = nrf_clock_control_release(dev, &xo_spec_hi);
	zassert_true(ret == ONOFF_STATE_ON, "release high quality failed: %d", ret);
}

#define XO_STRESS_ITERATIONS 10000

static atomic_t cb_received = 1;
static struct nrf_clock_spec async_spec;
struct onoff_client async_cli;


static void xo_stress_request_cb(void)
{
	int ret;
	const struct device *dev = XO_CLK_DEV;

	ret = nrf_clock_control_release(dev, &async_spec);

	zassert_true(ret >= 0, "ret: %i", ret);

	atomic_set(&cb_received, 1);
}

static void xo_stress_request_release_async(const struct device *dev)
{
	int ret;

	sys_notify_init_callback(&async_cli.notify, &xo_stress_request_cb);
	ret = nrf_clock_control_request(dev, &async_spec, &async_cli);

	zassert_true(ret >= 0, "ret: %i", ret);
}

#define XO_STRESS_CANCEL_RELEASE_DELAY_MIN_US 100
#define XO_STRESS_CANCEL_RELEASE_DELAY_MAX_US 2000

static void xo_stress_cancel_or_release_timer_cb(struct k_timer *timer);

K_TIMER_DEFINE(xo_stress_cancel_release_timer, xo_stress_cancel_or_release_timer_cb, NULL);

static void xo_stress_cancel_or_release_timer_cb(struct k_timer *timer)
{
	const struct device *dev = XO_CLK_DEV;
	int ret;

	ARG_UNUSED(timer);

	ret = nrf_clock_control_cancel_or_release(dev, &async_spec, &async_cli);
	zassert_true(ret == ONOFF_STATE_TO_ON || ret == ONOFF_STATE_ON, "Invalid clock state: %i",
		     ret);

	k_timer_stop(timer);

	atomic_set(&cb_received, 1);
}

static void xo_stress_request_cancel_or_release_async(const struct device *dev)
{
	int ret;
	uint32_t delay_us;

	sys_notify_init_spinwait(&async_cli.notify);
	ret = nrf_clock_control_request(dev, &async_spec, &async_cli);

	zassert_true(ret >= 0, "ret: %i", ret);

	delay_us = XO_STRESS_CANCEL_RELEASE_DELAY_MIN_US +
		   (sys_rand32_get() % (XO_STRESS_CANCEL_RELEASE_DELAY_MAX_US -
					XO_STRESS_CANCEL_RELEASE_DELAY_MIN_US + 1));
	k_timer_start(&xo_stress_cancel_release_timer, K_USEC(delay_us), K_NO_WAIT);
}

static bool xo_stress_thread_fn_async(void *user_data, uint32_t cnt, bool last, int prio)
{
	const struct device *dev = XO_CLK_DEV;
	const struct nrf_clock_spec *specs[] = { &xo_spec_hi, &xo_spec_lo, NULL };

	if (atomic_get(&cb_received) == 0) {
		return true;
	}

	atomic_set(&cb_received, 0);
	async_spec = *specs[sys_rand32_get() % ARRAY_SIZE(specs)];

	if ((sys_rand32_get() % 2) == 0) {
		xo_stress_request_cancel_or_release_async(dev);
	} else {
		xo_stress_request_release_async(dev);
	}

	return true;
}

static void xo_stress_request_release(const struct device *dev,
					const struct nrf_clock_spec *spec)
{
	struct onoff_client cli;
	int ret;
	int res;

	sys_notify_init_spinwait(&cli.notify);
	ret = nrf_clock_control_request(dev, spec, &cli);
	zassert_true(ret >= 0, "ret: %i", ret);

	do {
		ret = sys_notify_fetch_result(&cli.notify, &res);
	} while (ret == -EAGAIN);

	zassert_ok(ret);
	zassert_ok(res);

	ret = nrf_clock_control_release(dev, spec);
	zassert_true(ret >= 0, "ret: %i", ret);
}

static void xo_stress_request_cancel_or_release(const struct device *dev,
						const struct nrf_clock_spec *spec)
{
	struct onoff_client cli;
	int ret;

	sys_notify_init_spinwait(&cli.notify);
	ret = nrf_clock_control_request(dev, spec, &cli);
	zassert_true(ret >= 0, "ret: %i", ret);

	ret = nrf_clock_control_cancel_or_release(dev, spec, &cli);
	zassert_true(ret == ONOFF_STATE_TO_ON || ret == ONOFF_STATE_ON, "Invaid clock state: %i",
		     ret);
}

static bool xo_stress_thread_fn(void *user_data, uint32_t cnt, bool last, int prio)
{
	const struct device *dev = XO_CLK_DEV;
	const struct nrf_clock_spec *specs[] = { &xo_spec_hi, &xo_spec_lo, NULL };

	const struct nrf_clock_spec *spec = specs[sys_rand32_get() % ARRAY_SIZE(specs)];

	if ((sys_rand32_get() % 2) == 0) {
		xo_stress_request_cancel_or_release(dev, spec);
	} else {
		xo_stress_request_release(dev, spec);
	}

	return true;
}

ZTEST(nrf_clock_control_xo_lq, test_low_quality_xo_stress_test)
{
	int64_t d;
	k_timeout_t t = Z_TIMEOUT_TICKS(20);
	const struct device *dev = XO_CLK_DEV;
	int err;
	int timeout = 100000;

	zassert_true(device_is_ready(dev), "%s is not ready", dev->name);

	ztress_set_timeout(K_MSEC(timeout));

	/* Set of two threads and timer. Test is setup manually, without helper macro. */
	struct ztress_context_data timer_data = ZTRESS_CONTEXT_INITIALIZER(
		xo_stress_thread_fn_async, NULL, XO_STRESS_ITERATIONS, 0, t);
	struct ztress_context_data thread_data[] = {
		ZTRESS_CONTEXT_INITIALIZER(xo_stress_thread_fn, NULL, XO_STRESS_ITERATIONS, 1000,
					   t),
		ZTRESS_CONTEXT_INITIALIZER(xo_stress_thread_fn, NULL, XO_STRESS_ITERATIONS, 1000,
					   t)};

	d = k_uptime_get();
	err = ztress_execute(&timer_data, thread_data, ARRAY_SIZE(thread_data));
	zassert_equal(err, 0, "ztress_execute failed (err: %d)", err);
	d = k_uptime_get() - d;
	zassert_within(d, timeout + 500, 500);

	ztress_set_timeout(K_NO_WAIT);

	k_busy_wait(500000);
	zassert_true(xo_clock_is_off(dev), "clock still on after stress test");
}


static void *setup(void)
{
	return NULL;
}

ZTEST_SUITE(nrf_clock_control_xo_lq, NULL, setup, NULL, NULL, NULL);

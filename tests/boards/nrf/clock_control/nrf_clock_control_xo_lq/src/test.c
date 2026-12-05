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

#define XO_STRESS_ITERATIONS 100
#define XO_STRESS_STACK_SIZE 1024

static atomic_t xo_stress_errors;

static void xo_stress_record_error(void)
{
	atomic_inc(&xo_stress_errors);
}

static void xo_stress_request_release(const struct device *dev,
					const struct nrf_clock_spec *spec)
{
	struct onoff_client cli;
	int ret;
	int res;

	sys_notify_init_spinwait(&cli.notify);
	ret = nrf_clock_control_request(dev, spec, &cli);
	if (ret < 0) {
		xo_stress_record_error();
		return;
	}

	do {
		ret = sys_notify_fetch_result(&cli.notify, &res);
		k_yield();
	} while (ret == -EAGAIN);

	k_usleep((uint32_t)(sys_rand32_get() % 5000));

	if (ret != 0 || res != 0) {
		xo_stress_record_error();
		return;
	}

	ret = nrf_clock_control_release(dev, spec);
	if (ret < 0 && ret != -ENOTSUP) {
		xo_stress_record_error();
	}
}

static void xo_stress_request_cancel_or_release(const struct device *dev,
						const struct nrf_clock_spec *spec)
{
	struct onoff_client cli;
	int ret;

	sys_notify_init_spinwait(&cli.notify);
	ret = nrf_clock_control_request(dev, spec, &cli);
	if (ret < 0) {
		xo_stress_record_error();
		return;
	}

	k_usleep((uint32_t)(sys_rand32_get() % 5000));

	ret = nrf_clock_control_cancel_or_release(dev, spec, &cli);
	if (ret != ONOFF_STATE_TO_ON && ret != ONOFF_STATE_ON) {
		xo_stress_record_error();
	}
}

static void xo_stress_thread_fn(void *p1, void *p2, void *p3)
{
	const struct device *dev = XO_CLK_DEV;
	uintptr_t id = (uintptr_t)p1;
	const struct nrf_clock_spec *specs[] = { &xo_spec_hi, &xo_spec_lo, NULL };
	uint32_t spice[10];

	sys_rand_get(spice, sizeof(spice));

	for (int i = 0; i < XO_STRESS_ITERATIONS; i++) {
		uint32_t index = i + spice[i % ARRAY_SIZE(spice)];
		const struct nrf_clock_spec *spec = specs[index % ARRAY_SIZE(specs)];

		if ((index % 2) == 0) {
			xo_stress_request_cancel_or_release(dev, spec);
		} else {
			xo_stress_request_release(dev, spec);
		}

		k_yield();
	}
}

K_THREAD_STACK_DEFINE(xo_stress_stack0, XO_STRESS_STACK_SIZE);
K_THREAD_STACK_DEFINE(xo_stress_stack1, XO_STRESS_STACK_SIZE);
K_THREAD_STACK_DEFINE(xo_stress_stack2, XO_STRESS_STACK_SIZE);
static struct k_thread xo_stress_thread0;
static struct k_thread xo_stress_thread1;
static struct k_thread xo_stress_thread2;

ZTEST(nrf_clock_control_xo_lq, test_low_quality_xo_stress_test)
{
	const struct device *dev = XO_CLK_DEV;
	k_tid_t tid0;
	k_tid_t tid1;
	k_tid_t tid2;

	zassert_true(device_is_ready(dev), "%s is not ready", dev->name);
	atomic_clear(&xo_stress_errors);

	tid0 = k_thread_create(&xo_stress_thread0, xo_stress_stack0,
			       K_THREAD_STACK_SIZEOF(xo_stress_stack0),
			       xo_stress_thread_fn, (void *)0, NULL, NULL,
			       K_PRIO_PREEMPT(5), 0, K_NO_WAIT);
	tid1 = k_thread_create(&xo_stress_thread1, xo_stress_stack1,
			       K_THREAD_STACK_SIZEOF(xo_stress_stack1),
			       xo_stress_thread_fn, (void *)1, NULL, NULL,
			       K_PRIO_PREEMPT(6), 0, K_NO_WAIT);
	tid2 = k_thread_create(&xo_stress_thread2, xo_stress_stack2,
				K_THREAD_STACK_SIZEOF(xo_stress_stack2),
				xo_stress_thread_fn, (void *)2, NULL, NULL,
				K_PRIO_PREEMPT(6), 0, K_NO_WAIT);

	zassert_not_null(tid0, "stress thread 0 failed");
	zassert_not_null(tid1, "stress thread 1 failed");
	zassert_not_null(tid2, "stress thread 2 failed");

	k_thread_join(tid0, K_FOREVER);
	k_thread_join(tid1, K_FOREVER);
	k_thread_join(tid2, K_FOREVER);

	zassert_equal(atomic_get(&xo_stress_errors), 0,
		      "stress API errors: %ld", (long)atomic_get(&xo_stress_errors));

	k_busy_wait(5000);
	zassert_true(xo_clock_is_off(dev), "clock still on after stress test");
}


static void *setup(void)
{
#if defined(CONFIG_TEST_DVFS_INIT)
	const struct device *clk_dev = DEVICE_DT_GET(DT_NODELABEL(cpuapp_hsfll));
	const struct nrf_clock_spec clk_spec = {
		.frequency = MHZ(64),
	};
	struct onoff_client cli;
	uint32_t start_uptime;
	const uint32_t timeout_ms = 3000;

	zassert_true(device_is_ready(clk_dev),
		     "%s is not ready", clk_dev->name);

	/* Constantly make requests to DVFS until one is successful (what also
	 * means that the service has finished its initialization). This loop
	 * also verifies that the clock control driver is able to recover after
	 * an unsuccessful attempt to start a clock (at least one initial request
	 * is expected to fail here due to DFVS not being initialized yet).
	 */
	TC_PRINT("Polling DVFS until it is ready\n");
	start_uptime = k_uptime_get_32();
	while (1) {
		int status;
		int ret;

		sys_notify_init_spinwait(&cli.notify);
		ret = nrf_clock_control_request(clk_dev, &clk_spec, &cli);
		/* The on-off manager for this clock controller is expected to
		 * always be in the off state when a request is done (its error
		 * state is expected to be cleared by the clock control driver).
		 */
		zassert_equal(ret, ONOFF_STATE_OFF, "request result: %d", ret);
		do {
			ret = sys_notify_fetch_result(&cli.notify, &status);
			k_yield();
		} while (ret == -EAGAIN);

		if (status == 0) {
			TC_PRINT("DVFS is ready\n");
			break;
		} else if ((k_uptime_get_32() - start_uptime) >= timeout_ms) {
			TC_PRINT("DVFS is not ready after %u ms\n", timeout_ms);
			ztest_test_fail();
			break;
		}
	}
#endif

	return NULL;
}

ZTEST_SUITE(nrf_clock_control_xo_lq, NULL, setup, NULL, NULL, NULL);

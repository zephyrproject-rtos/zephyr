/*
 * Copyright (c) 2019, Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>

#include <zephyr/ztest.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(test);

#if DT_HAS_COMPAT_STATUS_OKAY(nordic_nrf_clock)
#include "nrf_device_subsys.h"
#elif DT_HAS_COMPAT_STATUS_OKAY(espressif_esp32_clock)
#include "esp32_device_subsys.h"
#elif DT_HAS_COMPAT_STATUS_OKAY(silabs_series_clock)
#include "silabs_device_subsys.h"
#elif DT_HAS_COMPAT_STATUS_OKAY(microchip_sam_d5x_e5x_clock) ||                                    \
	DT_HAS_COMPAT_STATUS_OKAY(microchip_pic32cm_jh_clock) ||                                   \
	DT_HAS_COMPAT_STATUS_OKAY(microchip_pic32cz_ca_clock) ||                                   \
	DT_HAS_COMPAT_STATUS_OKAY(microchip_pic32cm_pl_clock) ||                                   \
	DT_HAS_COMPAT_STATUS_OKAY(microchip_pic32ck_sg_gc_clock) ||                                \
	DT_HAS_COMPAT_STATUS_OKAY(microchip_pic32cm_sg_gc_clock)
#include "mchp_device_subsys.h"
#elif DT_HAS_COMPAT_STATUS_OKAY(microchip_pic32cz_ca70_mc70_pmc)
#include "mchp_pic32cz_ca70_mc70_device_subsys.h"
#else
#error "Unsupported board"
#endif

typedef void (*test_func_t)(const struct device *dev, clock_control_subsys_t subsys,
			    uint32_t startup_us);

typedef bool (*test_capability_check_t)(const struct device *dev, clock_control_subsys_t subsys);

static void setup_instance(const struct device *dev, clock_control_subsys_t subsys)
{
	int err;
	k_busy_wait(1000);
	do {
		err = clock_control_off(dev, subsys);
#if defined(CONFIG_CLOCK_CONTROL_NRF)
#if DT_HAS_COMPAT_STATUS_OKAY(nordic_nrf_clock)
		if (err == -EPERM) {
			struct onoff_manager *mgr = z_nrf_clock_control_get_onoff(subsys);

			err = onoff_release(mgr);
			if (err >= 0) {
				break;
			}
		}
#endif
#else
#if DT_HAS_COMPAT_STATUS_OKAY(nordic_nrf_clock)
		if (err == -EPERM) {
			err = nrf_clock_control_release(dev, NULL);
			if (err >= 0) {
				break;
			}
		}
#endif
#endif
	} while (clock_control_get_status(dev, subsys) != CLOCK_CONTROL_STATUS_OFF);

	LOG_INF("setup done: %s", dev->name);
}

static void tear_down_instance(const struct device *dev, clock_control_subsys_t subsys)
{
#if defined(CONFIG_CLOCK_CONTROL_NRF)
#if DT_HAS_COMPAT_STATUS_OKAY(nordic_nrf_clock)
	/* Turn on LF clock using onoff service if it is disabled. */
	const struct device *const clk = DEVICE_DT_GET_ONE(nordic_nrf_clock);
	struct onoff_client cli;
	struct onoff_manager *mgr = z_nrf_clock_control_get_onoff(CLOCK_CONTROL_NRF_SUBSYS_LF);
	int err;

	zassert_true(device_is_ready(clk), "Clock dev is not ready");

	if (clock_control_get_status(clk, CLOCK_CONTROL_NRF_SUBSYS_LF) !=
	    CLOCK_CONTROL_STATUS_OFF) {
		return;
	}

	sys_notify_init_spinwait(&cli.notify);
	err = onoff_request(mgr, &cli);
	zassert_true(err >= 0, "");

	while (sys_notify_fetch_result(&cli.notify, &err) < 0) {
		/*empty*/
	}
	zassert_true(err >= 0, "");
#endif
#else
#if DT_HAS_COMPAT_STATUS_OKAY(nordic_nrf_clock_lfclk)
	/* Turn on LF clock using onoff service if it is disabled. */
	const struct device *const clk = DEVICE_DT_GET_ONE(nordic_nrf_clock_lfclk);
	struct onoff_client cli;
	int err;

	zassert_true(device_is_ready(clk), "Clock dev is not ready");

	if (clock_control_get_status(clk, NULL) != CLOCK_CONTROL_STATUS_OFF) {
		return;
	}

	sys_notify_init_spinwait(&cli.notify);
	err = nrf_clock_control_request(clk, NULL, &cli);
	zassert_true(err >= 0, "");

	while (sys_notify_fetch_result(&cli.notify, &err) < 0) {
		/*empty*/
	}
	zassert_true(err >= 0, "");
#endif
#endif /* defined(CONFIG_CLOCK_CONTROL_NRF) */
}

static void test_with_single_instance(const struct device *dev, clock_control_subsys_t subsys,
				      uint32_t startup_time, test_func_t func,
				      test_capability_check_t capability_check)
{
	setup_instance(dev, subsys);

	if ((capability_check == NULL) || capability_check(dev, subsys)) {
		func(dev, subsys, startup_time);
	} else {
		PRINT("test skipped for subsys:%d\n", (int)subsys);
	}

	tear_down_instance(dev, subsys);
	/* Allow logs to be printed. */
	k_sleep(K_MSEC(100));
}
static void test_all_instances(test_func_t func, test_capability_check_t capability_check)
{
	for (size_t i = 0; i < ARRAY_SIZE(devices); i++) {
		for (size_t j = 0; j < devices[i].subsys_cnt; j++) {
			zassert_true(device_is_ready(devices[i].dev), "Device %s is not ready",
				     devices[i].dev->name);
			test_with_single_instance(devices[i].dev, devices[i].subsys_data[j].subsys,
						  devices[i].subsys_data[j].startup_us, func,
						  capability_check);
		}
	}
}

/*
 * Basic test for checking correctness of getting clock status.
 */
static void test_on_off_status_instance(const struct device *dev, clock_control_subsys_t subsys,
					uint32_t startup_us)
{
	enum clock_control_status status;
	int err;

	status = clock_control_get_status(dev, subsys);
	zassert_equal(CLOCK_CONTROL_STATUS_OFF, status, "%s: Unexpected status (%d)", dev->name,
		      status);

	err = clock_control_on(dev, subsys);
	zassert_equal(0, err, "%s: Unexpected err (%d)", dev->name, err);

	status = clock_control_get_status(dev, subsys);
	zassert_equal(status, CLOCK_CONTROL_STATUS_ON, "%s: Unexpected status (%d)", dev->name,
		      status);

	err = clock_control_off(dev, subsys);
	zassert_equal(0, err, "%s: Unexpected err (%d)", dev->name, err);

	status = clock_control_get_status(dev, subsys);
	zassert_equal(CLOCK_CONTROL_STATUS_OFF, status, "%s: Unexpected status (%d)", dev->name,
		      status);
}

ZTEST(clock_control, test_on_off_status)
{
	test_all_instances(test_on_off_status_instance, NULL);
}

static void async_capable_callback(const struct device *dev, clock_control_subsys_t subsys,
				   void *user_data)
{
	/* empty */
}

/* Function checks if clock supports asynchronous starting. */
static bool async_capable(const struct device *dev, clock_control_subsys_t subsys)
{
	int err;

	err = clock_control_async_on(dev, subsys, async_capable_callback, NULL);
	if (err == -ENOSYS) {
		ztest_test_skip();
	} else if (err < 0) {
		printk("failed %d", err);
		return false;
	}

	while (clock_control_get_status(dev, subsys) != CLOCK_CONTROL_STATUS_ON) {
		/* pend util clock is started */
	}

	err = clock_control_off(dev, subsys);
	if (err < 0) {
		printk("clock_control_off failed %d", err);
		return false;
	}

	return true;
}

/*
 * Test checks that callbacks are called after clock is started.
 */
static void clock_on_callback(const struct device *dev, clock_control_subsys_t subsys,
			      void *user_data)
{
	bool *executed = (bool *)user_data;

	*executed = true;
}

static void test_async_on_instance(const struct device *dev, clock_control_subsys_t subsys,
				   uint32_t startup_us)
{
	enum clock_control_status status;
	int err;
	bool executed = false;

	status = clock_control_get_status(dev, subsys);
	zassert_equal(CLOCK_CONTROL_STATUS_OFF, status, "%s: Unexpected status (%d)", dev->name,
		      status);

	err = clock_control_async_on(dev, subsys, clock_on_callback, &executed);
	zassert_equal(0, err, "%s: Unexpected err (%d)", dev->name, err);

	/* wait for clock started. */
	k_busy_wait(startup_us);

	zassert_true(executed, "%s: Expected flag to be true", dev->name);
	zassert_equal(CLOCK_CONTROL_STATUS_ON, clock_control_get_status(dev, subsys),
		      "Unexpected clock status");
}

ZTEST(clock_control, test_async_on)
{
	test_all_instances(test_async_on_instance, async_capable);
}

/*
 * Test checks that when asynchronous clock enabling is scheduled but clock
 * is disabled before being started then callback is never called and error
 * is reported.
 */
static void test_async_on_stopped_on_instance(const struct device *dev,
					      clock_control_subsys_t subsys, uint32_t startup_us)
{
	enum clock_control_status status;
	int err;
	unsigned int key;
	bool executed = false;

	status = clock_control_get_status(dev, subsys);
	zassert_equal(CLOCK_CONTROL_STATUS_OFF, status, "%s: Unexpected status (%d)", dev->name,
		      status);

	/* lock to prevent clock interrupt for fast starting clocks.*/
	key = irq_lock();
	err = clock_control_async_on(dev, subsys, clock_on_callback, &executed);
	zassert_equal(0, err, "%s: Unexpected err (%d)", dev->name, err);

	/* Attempt to stop clock while it is being started. */
	err = clock_control_off(dev, subsys);
	zassert_equal(0, err, "%s: Unexpected err (%d)", dev->name, err);

	irq_unlock(key);

	k_busy_wait(10000);

	zassert_false(executed, "%s: Expected flag to be false", dev->name);
}

ZTEST(clock_control, test_async_on_stopped)
{
	test_all_instances(test_async_on_stopped_on_instance, async_capable);
}

/*
 * Second clock_control_on may return success or -EALREADY; clock must stay on.
 */
static void test_double_start_on_instance(const struct device *dev, clock_control_subsys_t subsys,
					  uint32_t startup_us)
{
	enum clock_control_status status;
	int err;

	status = clock_control_get_status(dev, subsys);
	zassert_equal(CLOCK_CONTROL_STATUS_OFF, status, "%s: Unexpected status (%d)", dev->name,
		      status);

	err = clock_control_on(dev, subsys);
	zassert_equal(0, err, "%s: Unexpected err (%d)", dev->name, err);

	err = clock_control_on(dev, subsys);
	zassert_true(err == 0 || err == -EALREADY, "%s: Unexpected return value:%d", dev->name,
		     err);

	status = clock_control_get_status(dev, subsys);
	zassert_equal(CLOCK_CONTROL_STATUS_ON, status, "%s: Clock should still be on (%d)",
		      dev->name, status);
}

ZTEST(clock_control, test_double_start)
{
	test_all_instances(test_double_start_on_instance, NULL);
}

/*
 * Test checks that the second stop returns 0.
 * Test precondition: clock is stopped.
 */
static void test_double_stop_on_instance(const struct device *dev, clock_control_subsys_t subsys,
					 uint32_t startup_us)
{
	enum clock_control_status status;
	int err;

	status = clock_control_get_status(dev, subsys);
	zassert_equal(CLOCK_CONTROL_STATUS_OFF, status, "%s: Unexpected status (%d)", dev->name,
		      status);

	err = clock_control_off(dev, subsys);
	zassert_equal(0, err, "%s: Unexpected err (%d)", dev->name, err);
}

ZTEST(clock_control, test_double_stop)
{
	test_all_instances(test_double_stop_on_instance, NULL);
}

ZTEST_SUITE(clock_control, NULL, NULL, NULL, NULL, NULL);

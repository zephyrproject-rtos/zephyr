/*
 * Copyright (c) 2018 Nordic Semiconductor.
 * Copyright 2025 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * @addtogroup t_wdt_basic
 * @{
 * @defgroup t_wdt_timeout test_wdt_timeout_capabilities
 * @brief TestPurpose: verify Watchdog Timer install/setup/feed can work,
 *        and reset can be triggered when timeout
 * @details
 * There are multiple tests, conditional on Kconfig and devicetree.
 * Each test provides watchdog installation, setup and wait for reset.
 * Four variables are placed in noinit section to prevent
 * clearing them during board reset.These variables save number of the current
 * test case, current test state, callback value, and a magic number to detect
 * uninitialized noinit section on first boot.
 *
 * - Test Steps - test_wdt_no_callback
 *   -# Get device.
 *   -# Check if the state was changed and test should be finished.
 *   -# Set callback to NULL value.
 *   -# Install watchdog with current configuration.
 *   -# Setup watchdog with no additions options.
 *   -# Wait for reset.
 * - Expected Results
 *   -# If reset comes, the same testcase should be executed but state should
 *      be set to finish value and test should return with success.
 *
 * - Test Steps - test_wdt_callback_1
 *   -# Get device.
 *   -# Check if the state was changed. If so check testvalue if interrupt
 *      occurred.
 *   -# Set callback as pointer to wdt_int_cb0.
 *   -# Install watchdog with current configuration.
 *   -# Setup watchdog with no additions options.
 *   -# Wait for reset.
 * - Expected Results
 *   -# If reset comes, the same testcase should be executed but state should be
 *      set to finish value and test checks if m_testvalue was set in interrupt
 *      right before reset.
 *
 * - Test Steps - test_wdt_callback_2
 *   -# Get device.
 *   -# Check if the state was changed. If so check testvalue if interrupt
 *      occurred.
 *   -# Install two watchdogs: set pointer to wdt_int_cb0 as callback for first
 *      watchdog and wdt_int_cb1 for second one.
 *   -# Install watchdog with current configuration.
 *   -# Setup watchdog with no additions options.
 *   -# Wait for reset and feed first watchdog.
 * - Expected Results
 *   -# If reset comes, the same testcase should be executed but state should be
 *      set to finish value and test checks if m_testvalue was set in callback
 *      of second watchdog right before reset.
 *
 * - Test Steps - test_wdt_window_min_early_feed
 *   -# Install watchdog with window.min set to half of window.max.
 *   -# Setup watchdog with no additional options.
 *   -# Feed every millisecond, before window.min, for longer than window.max.
 * - Expected Results
 *   -# The first feed resets the MCU.
 *
 * - Test Steps - test_wdt_window_min_feed
 *   -# Install watchdog with window.min set to half of window.max.
 *   -# Setup watchdog with no additional options.
 *   -# Feed several times between window.min and window.max, then stop.
 * - Expected Results
 *   -# No feed resets the MCU and the reset comes from the timeout.
 *
 * @}
 */

#include <zephyr/cache.h>
#include <zephyr/drivers/watchdog.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/ztest.h>

/*
 * To use this test, either the devicetree's /aliases must have a
 * 'watchdog0' property, or one of the following watchdog compatibles
 * must have an enabled node.
 */
#if DT_NODE_HAS_STATUS_OKAY(DT_ALIAS(watchdog0))
#define WDT_NODE DT_ALIAS(watchdog0)
#elif DT_HAS_COMPAT_STATUS_OKAY(nordic_nrf_wdt)
#define WDT_NODE DT_INST(0, nordic_nrf_wdt)
#define TIMEOUTS 2
#elif DT_HAS_COMPAT_STATUS_OKAY(espressif_esp32_watchdog)
#define WDT_NODE DT_INST(0, espressif_esp32_watchdog)
#elif DT_HAS_COMPAT_STATUS_OKAY(silabs_gecko_wdog)
#define WDT_NODE DT_INST(0, silabs_gecko_wdog)
#elif DT_HAS_COMPAT_STATUS_OKAY(nxp_wdog32)
#define WDT_NODE DT_INST(0, nxp_wdog32)
#elif DT_HAS_COMPAT_STATUS_OKAY(microchip_xec_watchdog)
#define WDT_NODE DT_INST(0, microchip_xec_watchdog)
#elif DT_HAS_COMPAT_STATUS_OKAY(nuvoton_npcx_watchdog)
#define WDT_NODE DT_INST(0, nuvoton_npcx_watchdog)
#elif DT_HAS_COMPAT_STATUS_OKAY(ti_cc32xx_watchdog)
#define WDT_NODE DT_INST(0, ti_cc32xx_watchdog)
#elif DT_HAS_COMPAT_STATUS_OKAY(nxp_imx_wdog)
#define WDT_NODE DT_INST(0, nxp_imx_wdog)
#elif DT_HAS_COMPAT_STATUS_OKAY(gd_gd32_wwdgt)
#define WDT_NODE DT_INST(0, gd_gd32_wwdgt)
#elif DT_HAS_COMPAT_STATUS_OKAY(gd_gd32_fwdgt)
#define WDT_NODE DT_INST(0, gd_gd32_fwdgt)
#elif DT_HAS_COMPAT_STATUS_OKAY(realtek_bee_core_wdt)
#define WDT_NODE DT_INST(0, realtek_bee_core_wdt)
#define TIMEOUTS 0
#define WDT_TEST_MAX_WINDOW 5000U
#elif DT_HAS_COMPAT_STATUS_OKAY(zephyr_counter_watchdog)
#define WDT_NODE DT_COMPAT_GET_ANY_STATUS_OKAY(zephyr_counter_watchdog)
#elif DT_HAS_COMPAT_STATUS_OKAY(silabs_siwx91x_wdt)
#define WDT_NODE DT_INST(0, silabs_siwx91x_wdt)
#elif DT_HAS_COMPAT_STATUS_OKAY(nuvoton_numaker_wwdt)
#define WDT_NODE DT_INST(0, nuvoton_numaker_wwdt)
#define TIMEOUTS 1
#elif DT_HAS_COMPAT_STATUS_OKAY(nuvoton_numaker_wdt)
#define WDT_NODE DT_INST(0, nuvoton_numaker_wdt)
#define TIMEOUTS 1
#endif
#if DT_HAS_COMPAT_STATUS_OKAY(raspberrypi_pico_watchdog)
#define WDT_TEST_MAX_WINDOW 8000U
#define TIMEOUTS            0
#endif
#if DT_HAS_COMPAT_STATUS_OKAY(intel_tco_wdt)
#define TIMEOUTS            0
#define WDT_TEST_MAX_WINDOW 3000U
#endif
#if DT_HAS_COMPAT_STATUS_OKAY(nxp_wdog32)
#define WDT_TEST_MAX_WINDOW 1000U
#endif
#if DT_HAS_COMPAT_STATUS_OKAY(nxp_cop)
#define WDT_TEST_BAD_MAX_WINDOW 0
#define WDT_TEST_FINAL_DISABLE  1
#endif
#if DT_HAS_COMPAT_STATUS_OKAY(bflb_wdt)
#define WDT_TEST_MAX_WINDOW 1999U
#endif
#if DT_HAS_COMPAT_STATUS_OKAY(andestech_atcwdt200)
#define TIMEOUTS            0
#define WDT_TEST_MAX_WINDOW 200U
#endif
#if DT_HAS_COMPAT_STATUS_OKAY(st_stm32_window_watchdog)
#define TIMEOUTS            0
#define WDT_TEST_WINDOW_MIN 1
#if defined(CONFIG_SOC_SERIES_STM32F7X)
#define WDT_TEST_MAX_WINDOW 170
#else
#define WDT_TEST_MAX_WINDOW 200
#endif
#endif
#if DT_HAS_COMPAT_STATUS_OKAY(nordic_nrf_gswdt) && !defined(CONFIG_NRFS_GSWDT_SERVICE_ENABLED)
#define WDT_TEST_MAX_WINDOW 6000U
#endif
#if DT_HAS_COMPAT_STATUS_OKAY(xen_watchdog)
#define TIMEOUTS DT_PROP(WDT_NODE, num_channels)
#define WDT_TEST_MAX_WINDOW 3000U
#define WDT_OPT_PAUSE_IN_SLEEP_SUPPORTED 0
#endif

#define WDT_TEST_STATE_IDLE        0
#define WDT_TEST_STATE_CHECK_RESET 1

#define WDT_TEST_CB0_TEST_VALUE 0x0CB0
#define WDT_TEST_CB1_TEST_VALUE 0x0CB1

/* Magic number to detect first boot vs reset */
#define WDT_TEST_MAGIC_NUMBER ((DATATYPE)0xDEADBEEF)

#ifndef WDT_TEST_MAX_WINDOW
#define WDT_TEST_MAX_WINDOW 2000U
#endif

#ifndef TIMEOUTS
#define TIMEOUTS 1
#endif

#if !(defined(CONFIG_HAS_WDT_NO_CALLBACKS) && CONFIG_HAS_WDT_NO_CALLBACKS)
#define TEST_WDT_CALLBACK_1 (TIMEOUTS > 0)
#define TEST_WDT_CALLBACK_2 (TIMEOUTS > 1)
#define TEST_WDT_NO_CALLBACK_2 0
#else
#define TEST_WDT_CALLBACK_1 0
#define TEST_WDT_CALLBACK_2 0
#define TEST_WDT_NO_CALLBACK_2 (TIMEOUTS > 1)
#endif

#ifndef WDT_OPT_PAUSE_IN_SLEEP_SUPPORTED
#define WDT_OPT_PAUSE_IN_SLEEP_SUPPORTED 1
#endif

#if CONFIG_PM && WDT_OPT_PAUSE_IN_SLEEP_SUPPORTED
#define TEST_WDT_WAIT_MODE 1
#endif

#ifndef WDT_TEST_BAD_MAX_WINDOW
#define WDT_TEST_BAD_MAX_WINDOW 1
#endif

#ifndef WDT_TEST_WINDOW_MIN
#define WDT_TEST_WINDOW_MIN 0
#endif

#define WDT_TEST_WINDOW_MIN_FEEDS 3U

static struct wdt_timeout_cfg m_cfg_wdt0;
#if TEST_WDT_CALLBACK_2 || TEST_WDT_NO_CALLBACK_2
static struct wdt_timeout_cfg m_cfg_wdt1;
#endif

#if defined(CONFIG_SOC_SERIES_STM32F7X) || defined(CONFIG_SOC_SERIES_STM32H7X)
/* STM32H7 and STM32F7 guarantee last write RAM retention over reset,
 * only for 64bits
 * See details in Application Note AN5342
 */
#define DATATYPE uint64_t
#else
#define DATATYPE uint32_t
#endif

/* Set NOINIT_SECTION based on Kconfig settings.
 * Defaults are '.noinit.test_wdt' and '.dtcm_noinit.test_wdt', based on
 * configuration.
 */
#define NOINIT_SECTION CONFIG_TEST_WDT_NOINIT_SECTION

/* m_state indicates state of particular test. Used to check whether testcase
 * should go to reset state or check other values after reset.
 */
volatile DATATYPE m_state __attribute__((section(NOINIT_SECTION)));

/* m_testcase_index is incremented after each test to make test possible
 * switch to next testcase.
 */
volatile DATATYPE m_testcase_index __attribute__((section(NOINIT_SECTION)));

/* m_testvalue contains value set in interrupt callback to point whether
 * first or second interrupt was fired.
 */
volatile DATATYPE m_testvalue __attribute__((section(NOINIT_SECTION)));

/* m_magic is used to detect first boot (random value) vs reset (magic retained) */
volatile DATATYPE m_magic __attribute__((section(NOINIT_SECTION)));

/* Commit the noinit state to memory: a watchdog reset discards dirty
 * write-back cache lines
 */
static void commit_noinit_state(void)
{
	sys_cache_data_flush_range((void *)(uintptr_t)&m_state, sizeof(m_state));
	sys_cache_data_flush_range((void *)(uintptr_t)&m_testcase_index, sizeof(m_testcase_index));
	sys_cache_data_flush_range((void *)(uintptr_t)&m_testvalue, sizeof(m_testvalue));
	sys_cache_data_flush_range((void *)(uintptr_t)&m_magic, sizeof(m_magic));
	/* Ensure writes reach memory before an immediate watchdog reset (e.g. CONFIG_DCACHE=n) */
	barrier_dsync_fence_full();
	(void)m_state;
}

#if TEST_WDT_CALLBACK_1
static void wdt_int_cb0(const struct device *wdt_dev, int channel_id)
{
	ARG_UNUSED(wdt_dev);
	ARG_UNUSED(channel_id);
	m_testvalue += WDT_TEST_CB0_TEST_VALUE;
	commit_noinit_state();
}
#endif

#if TEST_WDT_CALLBACK_2
static void wdt_int_cb1(const struct device *wdt_dev, int channel_id)
{
	ARG_UNUSED(wdt_dev);
	ARG_UNUSED(channel_id);
	m_testvalue += WDT_TEST_CB1_TEST_VALUE;
	commit_noinit_state();
}
#endif

static int test_wdt_no_callback(void)
{
	int err;
	const struct device *const wdt = DEVICE_DT_GET(WDT_NODE);

	TC_PRINT("Testcase: %s\n", __func__);

	if (!device_is_ready(wdt)) {
		TC_PRINT("WDT device is not ready\n");
		return TC_FAIL;
	}

	if (m_state == WDT_TEST_STATE_CHECK_RESET) {
		m_state = WDT_TEST_STATE_IDLE;
		m_testcase_index = 1U;
		TC_PRINT("Testcase passed\n");
		return TC_PASS;
	}

	m_cfg_wdt0.callback = NULL;
	m_cfg_wdt0.flags = WDT_FLAG_RESET_SOC;
	m_cfg_wdt0.window.max = WDT_TEST_MAX_WINDOW;
	err = wdt_install_timeout(wdt, &m_cfg_wdt0);
	if (err < 0) {
		TC_PRINT("Watchdog install error\n");
		return TC_FAIL;
	}

	err = wdt_setup(wdt, WDT_OPT_PAUSE_HALTED_BY_DBG);
	if (err == -ENOTSUP) {
		TC_PRINT("- pausing watchdog by debugger is not supported\n");
		err = wdt_setup(wdt, 0);
	}
	if (err < 0) {
		TC_PRINT("Watchdog setup error\n");
		return TC_FAIL;
	}

	TC_PRINT("Waiting to restart MCU\n");
	m_testvalue = 0U;
	m_state = WDT_TEST_STATE_CHECK_RESET;
	commit_noinit_state();
	while (1) {
		k_yield();
	}
}

#if TEST_WDT_CALLBACK_1
static int test_wdt_callback_1(void)
{
	int err;
	const struct device *const wdt = DEVICE_DT_GET(WDT_NODE);

	TC_PRINT("Testcase: %s\n", __func__);

	if (!device_is_ready(wdt)) {
		TC_PRINT("WDT device is not ready\n");
		return TC_FAIL;
	}

	if (m_state == WDT_TEST_STATE_CHECK_RESET) {
		m_state = WDT_TEST_STATE_IDLE;
		m_testcase_index++;
		if (m_testvalue == WDT_TEST_CB0_TEST_VALUE) {
			TC_PRINT("Testcase passed\n");
			return TC_PASS;
		} else {
			return TC_FAIL;
		}
	}

	err = wdt_disable(wdt);
	if (err < 0 && err != -EPERM && err != -EFAULT) {
		TC_PRINT("Watchdog disable error\n");
		return TC_FAIL;
	}

	m_testvalue = 0U;
	m_cfg_wdt0.flags = WDT_FLAG_RESET_SOC;
	m_cfg_wdt0.callback = wdt_int_cb0;
	m_cfg_wdt0.window.max = WDT_TEST_MAX_WINDOW;
	err = wdt_install_timeout(wdt, &m_cfg_wdt0);
	if (err < 0) {
		if (err == -ENOTSUP) {
			TC_PRINT("CB1 not supported on platform\n");
			m_testcase_index++;
			return TC_PASS;
		}
		TC_PRINT("Watchdog install error\n");
		return TC_FAIL;
	}

	err = wdt_setup(wdt, WDT_OPT_PAUSE_HALTED_BY_DBG);
	if (err == -ENOTSUP) {
		TC_PRINT("- pausing watchdog by debugger is not supported\n");
		err = wdt_setup(wdt, 0);
	}
	if (err < 0) {
		TC_PRINT("Watchdog setup error\n");
		return TC_FAIL;
	}

	TC_PRINT("Waiting to restart MCU\n");
	m_testvalue = 0U;
	m_state = WDT_TEST_STATE_CHECK_RESET;
	commit_noinit_state();
	while (1) {
		k_yield();
	}
}
#endif

#if TEST_WDT_CALLBACK_2
static int test_wdt_callback_2(void)
{
	int err;
	const struct device *const wdt = DEVICE_DT_GET(WDT_NODE);

	TC_PRINT("Testcase: %s\n", __func__);

	if (!device_is_ready(wdt)) {
		TC_PRINT("WDT device is not ready\n");
		return TC_FAIL;
	}

	if (m_state == WDT_TEST_STATE_CHECK_RESET) {
		m_state = WDT_TEST_STATE_IDLE;
		m_testcase_index++;
		if (m_testvalue == WDT_TEST_CB1_TEST_VALUE) {
			TC_PRINT("Testcase passed\n");
			return TC_PASS;
		} else {
			return TC_FAIL;
		}
	}

	err = wdt_disable(wdt);
	if (err < 0 && err != -EPERM && err != -EFAULT) {
		TC_PRINT("Watchdog disable error\n");
		return TC_FAIL;
	}

	m_testvalue = 0U;
	m_cfg_wdt0.callback = wdt_int_cb0;
	m_cfg_wdt0.flags = WDT_FLAG_RESET_SOC;
	m_cfg_wdt0.window.max = WDT_TEST_MAX_WINDOW;
	err = wdt_install_timeout(wdt, &m_cfg_wdt0);

	if (err < 0) {
		TC_PRINT("Watchdog install error\n");
		return TC_FAIL;
	}

	m_cfg_wdt1.callback = wdt_int_cb1;
	m_cfg_wdt1.flags = WDT_FLAG_RESET_SOC;
	m_cfg_wdt1.window.max = WDT_TEST_MAX_WINDOW;
	err = wdt_install_timeout(wdt, &m_cfg_wdt1);
	if (err < 0) {
		TC_PRINT("Watchdog install error\n");
		return TC_FAIL;
	}

	err = wdt_setup(wdt, WDT_OPT_PAUSE_HALTED_BY_DBG);
	if (err == -ENOTSUP) {
		TC_PRINT("- pausing watchdog by debugger is not supported\n");
		err = wdt_setup(wdt, 0);
	}
	if (err < 0) {
		TC_PRINT("Watchdog setup error\n");
		return TC_FAIL;
	}

	TC_PRINT("Waiting to restart MCU\n");
	m_testvalue = 0U;
	m_state = WDT_TEST_STATE_CHECK_RESET;
	commit_noinit_state();

	while (1) {
		wdt_feed(wdt, 0);
		k_sleep(K_MSEC(100));
	}
}
#endif

#if TEST_WDT_NO_CALLBACK_2
static int test_wdt_no_callback_2(void)
{
	int err;
	int channel_id;
	const struct device *const wdt = DEVICE_DT_GET(WDT_NODE);

	TC_PRINT("Testcase: %s\n", __func__);

	if (!device_is_ready(wdt)) {
		TC_PRINT("WDT device is not ready\n");
		return TC_FAIL;
	}

	if (m_state == WDT_TEST_STATE_CHECK_RESET) {
		m_state = WDT_TEST_STATE_IDLE;
		m_testcase_index++;
		TC_PRINT("Testcase passed\n");
		return TC_PASS;
	}

	err = wdt_disable(wdt);
	if (err < 0 && err != -EPERM && err != -EFAULT) {
		TC_PRINT("Watchdog disable error\n");
		return TC_FAIL;
	}

	m_cfg_wdt0.callback = NULL;
	m_cfg_wdt0.flags = WDT_FLAG_RESET_SOC;
	m_cfg_wdt0.window.max = WDT_TEST_MAX_WINDOW;
	channel_id = wdt_install_timeout(wdt, &m_cfg_wdt0);
	if (channel_id < 0) {
		TC_PRINT("Watchdog install error\n");
		return TC_FAIL;
	}

	m_cfg_wdt1.callback = NULL;
	m_cfg_wdt1.flags = WDT_FLAG_RESET_SOC;
	m_cfg_wdt1.window.max = WDT_TEST_MAX_WINDOW;
	err = wdt_install_timeout(wdt, &m_cfg_wdt1);
	if (err < 0) {
		TC_PRINT("Watchdog install error\n");
		return TC_FAIL;
	}

	err = wdt_setup(wdt, WDT_OPT_PAUSE_HALTED_BY_DBG);
	if (err == -ENOTSUP) {
		TC_PRINT("- pausing watchdog by debugger is not supported\n");
		err = wdt_setup(wdt, 0);
	}
	if (err < 0) {
		TC_PRINT("Watchdog setup error\n");
		return TC_FAIL;
	}

	TC_PRINT("Waiting to restart MCU\n");
	m_testvalue = 0U;
	m_state = WDT_TEST_STATE_CHECK_RESET;
	commit_noinit_state();

	while (1) {
		wdt_feed(wdt, channel_id);
		k_sleep(K_MSEC(100));
	}
}
#endif

#if WDT_TEST_BAD_MAX_WINDOW
static int test_wdt_bad_window_max(void)
{
	int err;
	const struct device *const wdt = DEVICE_DT_GET(WDT_NODE);

	TC_PRINT("Testcase: %s\n", __func__);

	if (!device_is_ready(wdt)) {
		TC_PRINT("WDT device is not ready\n");
		return TC_FAIL;
	}

	err = wdt_disable(wdt);
	if (err < 0 && err != -EPERM && err != -EFAULT) {
		TC_PRINT("Watchdog disable error\n");
		return TC_FAIL;
	}

	m_cfg_wdt0.callback = NULL;
	m_cfg_wdt0.flags = WDT_FLAG_RESET_SOC;
	m_cfg_wdt0.window.max = 0U;
	err = wdt_install_timeout(wdt, &m_cfg_wdt0);
	if (err == -EINVAL) {
		return TC_PASS;
	}

	return TC_FAIL;
}
#endif

#if WDT_TEST_WINDOW_MIN
static int test_wdt_window_min_bad_config(void)
{
	int err;
	const struct device *const wdt = DEVICE_DT_GET(WDT_NODE);

	TC_PRINT("Testcase: %s\n", __func__);

	if (!device_is_ready(wdt)) {
		TC_PRINT("WDT device is not ready\n");
		return TC_FAIL;
	}

	m_cfg_wdt0.callback = NULL;
	m_cfg_wdt0.flags = WDT_FLAG_RESET_SOC;
	m_cfg_wdt0.window.min = WDT_TEST_MAX_WINDOW + 1U;
	m_cfg_wdt0.window.max = WDT_TEST_MAX_WINDOW;
	err = wdt_install_timeout(wdt, &m_cfg_wdt0);
	if (err != -EINVAL) {
		TC_PRINT("min > max not rejected: %d\n", err);
		return TC_FAIL;
	}

	m_cfg_wdt0.window.min = WDT_TEST_MAX_WINDOW;
	m_cfg_wdt0.window.max = WDT_TEST_MAX_WINDOW;
	err = wdt_install_timeout(wdt, &m_cfg_wdt0);
	if (err != -EINVAL) {
		TC_PRINT("min == max not rejected: %d\n", err);
		return TC_FAIL;
	}

	/* Converted to microseconds in 32 bits, these wrap into valid ranges */
	m_cfg_wdt0.window.min = 0U;
	m_cfg_wdt0.window.max = (UINT32_MAX / USEC_PER_MSEC) + WDT_TEST_MAX_WINDOW;
	err = wdt_install_timeout(wdt, &m_cfg_wdt0);
	if (err != -EINVAL) {
		TC_PRINT("max overflowing in microseconds not rejected: %d\n", err);
		return TC_FAIL;
	}

	m_cfg_wdt0.window.min = (UINT32_MAX / USEC_PER_MSEC) + 1U;
	m_cfg_wdt0.window.max = WDT_TEST_MAX_WINDOW;
	err = wdt_install_timeout(wdt, &m_cfg_wdt0);
	if (err != -EINVAL) {
		TC_PRINT("min overflowing in microseconds not rejected: %d\n", err);
		return TC_FAIL;
	}

	return TC_PASS;
}

static int test_wdt_window_min_install(const struct device *wdt)
{
	int err;

	m_cfg_wdt0.callback = NULL;
	m_cfg_wdt0.flags = WDT_FLAG_RESET_SOC;
	m_cfg_wdt0.window.min = WDT_TEST_MAX_WINDOW / 2U;
	m_cfg_wdt0.window.max = WDT_TEST_MAX_WINDOW;
	err = wdt_install_timeout(wdt, &m_cfg_wdt0);
	if (err < 0) {
		TC_PRINT("Watchdog install error\n");
		return TC_FAIL;
	}

	err = wdt_setup(wdt, WDT_OPT_PAUSE_HALTED_BY_DBG);
	if (err == -ENOTSUP) {
		TC_PRINT("- pausing watchdog by debugger is not supported\n");
		err = wdt_setup(wdt, 0);
	}
	if (err < 0) {
		TC_PRINT("Watchdog setup error\n");
		return TC_FAIL;
	}

	return TC_PASS;
}

static int test_wdt_window_min_early_feed(void)
{
	const struct device *const wdt = DEVICE_DT_GET(WDT_NODE);

	TC_PRINT("Testcase: %s\n", __func__);

	if (!device_is_ready(wdt)) {
		TC_PRINT("WDT device is not ready\n");
		return TC_FAIL;
	}

	if (m_state == WDT_TEST_STATE_CHECK_RESET) {
		m_state = WDT_TEST_STATE_IDLE;
		m_testcase_index++;
		if (m_testvalue == 1U) {
			TC_PRINT("Testcase passed\n");
			return TC_PASS;
		}
		TC_PRINT("Reset after %u early feeds, expected 1\n", (uint32_t)m_testvalue);
		return TC_FAIL;
	}

	if (test_wdt_window_min_install(wdt) != TC_PASS) {
		return TC_FAIL;
	}

	TC_PRINT("Feeding before window.min, waiting to restart MCU\n");
	m_testvalue = 0U;
	m_state = WDT_TEST_STATE_CHECK_RESET;
	commit_noinit_state();

	/* Let buffered console output drain while remaining well below window.min */
	k_busy_wait(USEC_PER_MSEC);

	/* Feeding every millisecond keeps the watchdog alive past window.max,
	 * so only a feed rejected by the window can reset the MCU.
	 */
	for (uint32_t i = 0U; i < (3U * WDT_TEST_MAX_WINDOW); i++) {
		m_testvalue++;
		commit_noinit_state();
		wdt_feed(wdt, 0);
		k_busy_wait(USEC_PER_MSEC);
	}

	m_state = WDT_TEST_STATE_IDLE;
	m_testcase_index++;
	TC_PRINT("Feeding before window.min did not restart MCU\n");
	return TC_FAIL;
}

static int test_wdt_window_min_feed(void)
{
	const struct device *const wdt = DEVICE_DT_GET(WDT_NODE);
	int err;

	TC_PRINT("Testcase: %s\n", __func__);

	if (!device_is_ready(wdt)) {
		TC_PRINT("WDT device is not ready\n");
		return TC_FAIL;
	}

	if (m_state == WDT_TEST_STATE_CHECK_RESET) {
		m_state = WDT_TEST_STATE_IDLE;
		m_testcase_index++;
		if (m_testvalue == WDT_TEST_WINDOW_MIN_FEEDS) {
			TC_PRINT("Testcase passed\n");
			return TC_PASS;
		}
		TC_PRINT("Reset after %u feeds, expected %u\n", (uint32_t)m_testvalue,
			 WDT_TEST_WINDOW_MIN_FEEDS);
		return TC_FAIL;
	}

	if (test_wdt_window_min_install(wdt) != TC_PASS) {
		return TC_FAIL;
	}

	err = wdt_install_timeout(wdt, &m_cfg_wdt0);
	if (err != -EBUSY) {
		TC_PRINT("install after setup not rejected: %d\n", err);
		return TC_FAIL;
	}

	m_testvalue = 0U;
	m_state = WDT_TEST_STATE_CHECK_RESET;
	commit_noinit_state();

	/* Feed halfway between window.min and window.max */
	for (uint32_t i = 0U; i < WDT_TEST_WINDOW_MIN_FEEDS; i++) {
		k_sleep(K_MSEC(WDT_TEST_MAX_WINDOW * 3U / 4U));
		wdt_feed(wdt, 0);
		m_testvalue++;
		commit_noinit_state();
	}

	TC_PRINT("Waiting to restart MCU\n");
	while (1) {
		k_yield();
	}
}
#endif

#if TEST_WDT_WAIT_MODE
static int test_wdt_enable_wait_mode(void)
{
	int err;
	int wdt_channel_id;
	const struct device *const wdt = DEVICE_DT_GET(WDT_NODE);

	TC_PRINT("Testcase: %s\n", __func__);

	if (!device_is_ready(wdt)) {
		TC_PRINT("WDT device is not ready\n");
		return TC_FAIL;
	}

	if (m_state == WDT_TEST_STATE_CHECK_RESET) {
		m_state = WDT_TEST_STATE_IDLE;
		m_testcase_index++;
		TC_PRINT("Testcase passed\n");
		return TC_PASS;
	}

	struct wdt_timeout_cfg wdt_config = {
		/* Reset SoC when watchdog timer expires. */
		.flags = WDT_FLAG_RESET_SOC,

		/* Expire watchdog after max window */
		.window.min = 0U,
		.window.max = 1000U,
	};

	wdt_channel_id = wdt_install_timeout(wdt, &wdt_config);
	if (wdt_channel_id < 0) {
		printk("Watchdog install error\n");
		return TC_FAIL;
	}

	err = wdt_setup(wdt, (WDT_OPT_PAUSE_HALTED_BY_DBG | WDT_OPT_PAUSE_IN_SLEEP));
	if (err == -ENOTSUP) {
		TC_PRINT("- pausing watchdog by debugger is not supported\n");
		err = wdt_setup(wdt, WDT_OPT_PAUSE_IN_SLEEP);
	}
	if (err == -ENOTSUP) {
		TC_PRINT("- pausing watchdog in sleep mode is not supported\n");
		err = wdt_setup(wdt, 0);
	}
	if (err < 0) {
		printk("Watchdog setup error\n");
		return TC_FAIL;
	}

	for (int i = 0; i < 20; ++i) {
		printk("Feeding watchdog... %d\n", i);
		wdt_feed(wdt, 0);
		k_sleep(K_MSEC(2000));
	}

	TC_PRINT("Waiting to restart MCU\n");
	m_testvalue = 0U;
	m_state = WDT_TEST_STATE_CHECK_RESET;
	commit_noinit_state();
	while (1) {
		k_yield();
	}

	return TC_PASS;
}
#endif

ZTEST(wdt_basic_test_suite, test_wdt)
{
	/* Initialize noinit variables on first boot (cold reset) */
	if (m_magic != WDT_TEST_MAGIC_NUMBER) {
		m_state = WDT_TEST_STATE_IDLE;
		m_testcase_index = 0;
		m_testvalue = 0;
		m_magic = WDT_TEST_MAGIC_NUMBER;
	}
	if (m_testcase_index == 0U) {
		zassert_true(test_wdt_no_callback() == TC_PASS);
	}
	if (m_testcase_index == 1U) {
#if TEST_WDT_CALLBACK_1
		zassert_true(test_wdt_callback_1() == TC_PASS);
#else
		m_testcase_index++;
#endif
	}
	if (m_testcase_index == 2U) {
#if TEST_WDT_CALLBACK_2
		zassert_true(test_wdt_callback_2() == TC_PASS);
#else
		m_testcase_index++;
#endif
	}
	if (m_testcase_index == 3U) {
#if TEST_WDT_NO_CALLBACK_2
		zassert_true(test_wdt_no_callback_2() == TC_PASS);
#else
		m_testcase_index++;
#endif
	}
	if (m_testcase_index == 4U) {
#if TEST_WDT_WAIT_MODE
		zassert_true(test_wdt_enable_wait_mode() == TC_PASS);
#else
		m_testcase_index++;
#endif
	}
	if (m_testcase_index == 5U) {
#if WDT_TEST_BAD_MAX_WINDOW
		zassert_true(test_wdt_bad_window_max() == TC_PASS);
#endif
		m_testcase_index++;
	}
	if (m_testcase_index == 6U) {
#if WDT_TEST_WINDOW_MIN
		zassert_true(test_wdt_window_min_bad_config() == TC_PASS);
#endif
		m_testcase_index++;
	}
	if (m_testcase_index == 7U) {
#if WDT_TEST_WINDOW_MIN
		zassert_true(test_wdt_window_min_early_feed() == TC_PASS);
#else
		m_testcase_index++;
#endif
	}
	if (m_testcase_index == 8U) {
#if WDT_TEST_WINDOW_MIN
		zassert_true(test_wdt_window_min_feed() == TC_PASS);
#else
		m_testcase_index++;
#endif
	}
	if (m_testcase_index > 8) {
		m_state = WDT_TEST_STATE_IDLE;
		m_magic = 0;
		m_testcase_index = 0;
		m_testvalue = 0;
#if WDT_TEST_FINAL_DISABLE
		const struct device *const wdt = DEVICE_DT_GET(WDT_NODE);

		wdt_disable(wdt);
#endif
	}
}

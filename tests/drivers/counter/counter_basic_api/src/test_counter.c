/*
 * Copyright (c) 2018, Nordic Semiconductor ASA
 * Copyright 2024-2026 NXP
 * Copyright (c) 2025 Microchip Technology Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/counter.h>
#include <zephyr/irq.h>
#include <zephyr/ztest.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/pm/device_runtime.h>
#include <zephyr/pm/policy.h>

#if defined(CONFIG_SOC_SERIES_RW6XX) && defined(CONFIG_TEST_DRIVER_COUNTER_MCUX_LPC_RTC_HIGHRES)
#include <soc.h>
#endif

LOG_MODULE_REGISTER(test);

static struct k_sem top_cnt_sem;
static volatile uint32_t top_cnt;
static struct k_sem alarm_cnt_sem;
static volatile uint32_t alarm_cnt;

static void top_handler(const struct device *dev, void *user_data);

void *exp_user_data = (void *)199;

struct counter_alarm_cfg cntr_alarm_cfg;
struct counter_alarm_cfg cntr_alarm_cfg2;

/* clang-format off */

#define DEVICE_DT_GET_AND_COMMA_IF_NOT_SYSTEM_TIMER(node_id) \
	COND_CODE_1(DT_HAS_CHOSEN(zephyr_system_timer), \
		(COND_CODE_1(DT_SAME_NODE(node_id, DT_CHOSEN(zephyr_system_timer)), \
			(), (DEVICE_DT_GET(node_id),))), \
		(DEVICE_DT_GET(node_id),))
/* Generate a list of devices for all instances of the "compat" */
#define DEVS_FOR_DT_COMPAT(compat) \
	DT_FOREACH_STATUS_OKAY(compat, DEVICE_DT_GET_COMMA)

static const struct device *const devices[] = {
#ifdef CONFIG_COUNTER_NRF_TIMER
	DEVS_FOR_DT_COMPAT(nordic_nrf_timer)
#endif
#ifdef CONFIG_COUNTER_NRF_RTC
	DEVS_FOR_DT_COMPAT(nordic_nrf_rtc)
#endif
#ifdef CONFIG_COUNTER_TIMER_MAX32
#define ADI_MAX32_COUNTER_DEV(idx) \
	DEVICE_DT_GET(DT_INST(idx, adi_max32_counter)),
#define DT_DRV_COMPAT adi_max32_counter
	DT_INST_FOREACH_STATUS_OKAY(ADI_MAX32_COUNTER_DEV)
#undef DT_DRV_COMPAT
#undef ADI_MAX32_COUNTER_DEV
#endif
#ifdef CONFIG_COUNTER_TIMER_STM32
#define STM32_COUNTER_DEV(idx) \
	DEVICE_DT_GET(DT_INST(idx, st_stm32_counter)),
#define DT_DRV_COMPAT st_stm32_counter
	DT_INST_FOREACH_STATUS_OKAY(STM32_COUNTER_DEV)
#undef DT_DRV_COMPAT
#undef STM32_COUNTER_DEV
#endif
#ifdef CONFIG_COUNTER_NATIVE_SIM
	DEVICE_DT_GET(DT_NODELABEL(counter0)),
#endif
#ifdef CONFIG_COUNTER_INFINEON_CAT1
	DEVICE_DT_GET(DT_NODELABEL(counter0_0)),
#endif
	/* NOTE: there is no trailing comma, as the DEVS_FOR_DT_COMPAT
	 * handles it.
	 */
	DEVS_FOR_DT_COMPAT(arm_cmsdk_timer)
	DEVS_FOR_DT_COMPAT(arm_cmsdk_dtimer)
	DEVS_FOR_DT_COMPAT(microchip_tc_g2_counter)
	DEVS_FOR_DT_COMPAT(microchip_xec_timer)
	DEVS_FOR_DT_COMPAT(nxp_imx_epit)
	DEVS_FOR_DT_COMPAT(nxp_imx_gpt)
#ifdef CONFIG_COUNTER_MCUX_TPM
	DEVS_FOR_DT_COMPAT(nxp_tpm_timer)
#endif
	DEVS_FOR_DT_COMPAT(renesas_smartbond_timer)
#ifdef CONFIG_COUNTER_MCUX_SYSCTR
	DEVS_FOR_DT_COMPAT(nxp_sysctr)
#endif
#ifdef CONFIG_COUNTER_MCUX_TSTMR
	DEVS_FOR_DT_COMPAT(nxp_tstmr)
#endif
#ifdef CONFIG_COUNTER_MCUX_CTIMER
	DEVS_FOR_DT_COMPAT(nxp_lpc_ctimer)
#endif
#ifdef CONFIG_COUNTER_MCUX_RTC
	DEVS_FOR_DT_COMPAT(nxp_rtc)
#endif
#ifdef CONFIG_COUNTER_MCUX_RTC_JDP
	DEVS_FOR_DT_COMPAT(nxp_rtc_jdp)
#endif
#ifdef CONFIG_COUNTER_MCUX_QTMR
	DEVS_FOR_DT_COMPAT(nxp_imx_tmr)
#endif
#ifdef CONFIG_COUNTER_NXP_MRT
	DEVS_FOR_DT_COMPAT(nxp_mrt_channel)
#endif
#ifdef CONFIG_COUNTER_MCUX_LPC_RTC_1HZ
	DEVS_FOR_DT_COMPAT(nxp_lpc_rtc)
#endif
#ifdef CONFIG_COUNTER_NXP_IRTC
	DEVS_FOR_DT_COMPAT(nxp_irtc_wake_timer)
#endif
#ifdef CONFIG_TEST_DRIVER_COUNTER_MCUX_LPC_RTC_HIGHRES
	DEVS_FOR_DT_COMPAT(nxp_lpc_rtc_highres)
#endif
#ifdef CONFIG_COUNTER_GECKO_RTCC
	DEVS_FOR_DT_COMPAT(silabs_gecko_rtcc)
#endif
#ifdef CONFIG_COUNTER_RTC_STM32
	DEVS_FOR_DT_COMPAT(st_stm32_rtc)
#endif
#ifdef CONFIG_COUNTER_GECKO_STIMER
	DEVICE_DT_GET(DT_CHOSEN(silabs_sleeptimer)),
#endif
#ifdef CONFIG_COUNTER_SILABS_BURTC
	DEVS_FOR_DT_COMPAT(silabs_burtc_counter)
#endif
#ifdef CONFIG_COUNTER_SILABS_PROTIMER
	DEVS_FOR_DT_COMPAT(silabs_protimer)
#endif
#ifdef CONFIG_COUNTER_SILABS_TIMER
	DEVS_FOR_DT_COMPAT(silabs_timer_counter)
#endif
#ifdef CONFIG_COUNTER_NXP_PIT
	DEVS_FOR_DT_COMPAT(nxp_pit_channel)
#endif
#ifdef CONFIG_COUNTER_XLNX_AXI_TIMER
	DEVS_FOR_DT_COMPAT(xlnx_xps_timer_1_00_a)
#endif
#ifdef CONFIG_COUNTER_TMR_ESP32
	DEVS_FOR_DT_COMPAT(espressif_esp32_counter)
#endif
#ifdef CONFIG_COUNTER_TMR_AMEBA
	DEVS_FOR_DT_COMPAT(realtek_ameba_counter)
#endif
#ifdef CONFIG_COUNTER_RTC_ESP32
	DEVS_FOR_DT_COMPAT(espressif_esp32_rtc_timer)
#endif
#ifdef CONFIG_COUNTER_NXP_S32_SYS_TIMER
	DEVS_FOR_DT_COMPAT(nxp_s32_sys_timer)
#endif
#ifdef CONFIG_COUNTER_TIMER_GD32
	DEVS_FOR_DT_COMPAT(gd_gd32_timer)
#endif
#ifdef CONFIG_COUNTER_TIMER_RPI_PICO
	DEVS_FOR_DT_COMPAT(raspberrypi_pico_timer)
#endif
#ifdef CONFIG_COUNTER_RPI_PICO_PIT
	DEVS_FOR_DT_COMPAT(raspberrypi_pico_pit_channel)
#endif
#ifdef CONFIG_COUNTER_RTC_MAX32
	DEVS_FOR_DT_COMPAT(adi_max32_rtc_counter)
#endif
#ifdef CONFIG_COUNTER_AMBIQ
	DEVS_FOR_DT_COMPAT(ambiq_counter)
#endif
#ifdef CONFIG_COUNTER_MCUX_LPTMR
	DT_FOREACH_STATUS_OKAY(nxp_lptmr, DEVICE_DT_GET_AND_COMMA_IF_NOT_SYSTEM_TIMER)
#endif
#ifdef CONFIG_COUNTER_MCUX_WAKE_TIMER
	DEVS_FOR_DT_COMPAT(nxp_wake_timer)
#endif
#ifdef CONFIG_COUNTER_MCUX_LPIT
	DEVS_FOR_DT_COMPAT(nxp_lpit_channel)
#endif
#ifdef CONFIG_COUNTER_MCUX_FTM
	DEVS_FOR_DT_COMPAT(nxp_ftm)
#endif
#ifdef CONFIG_COUNTER_MCUX_STM
	DEVS_FOR_DT_COMPAT(nxp_stm)
#endif
#ifdef CONFIG_COUNTER_RENESAS_RZ_GTM
	DEVS_FOR_DT_COMPAT(renesas_rz_gtm_counter)
#endif
#ifdef CONFIG_COUNTER_ITE_IT51XXX
	DEVS_FOR_DT_COMPAT(ite_it51xxx_counter)
#endif
#ifdef CONFIG_COUNTER_ITE_IT8XXX2
	DEVS_FOR_DT_COMPAT(ite_it8xxx2_counter)
#endif
#ifdef CONFIG_COUNTER_NPCM_ITIM32
	DEVS_FOR_DT_COMPAT(nuvoton_npcm_itim32)
#endif
#ifdef CONFIG_COUNTER_NEORV32_GPTMR
	DEVS_FOR_DT_COMPAT(neorv32_gptmr)
#endif
#ifdef CONFIG_COUNTER_RA_AGT
	DEVS_FOR_DT_COMPAT(renesas_ra_agt_counter)
#endif
#ifdef CONFIG_COUNTER_RENESAS_RA_ULPT
	DEVS_FOR_DT_COMPAT(renesas_ra_ulpt_counter)
#endif
#ifdef CONFIG_COUNTER_RENESAS_RZ_CMTW
	DEVS_FOR_DT_COMPAT(renesas_rz_cmtw_counter)
#endif
#ifdef CONFIG_COUNTER_INFINEON_TCPWM
	DEVS_FOR_DT_COMPAT(infineon_tcpwm_counter)
#endif
#ifdef CONFIG_COUNTER_MCHP_G1_TCC
	DEVS_FOR_DT_COMPAT(microchip_tcc_g1_counter)
#endif
#ifdef CONFIG_COUNTER_MCHP_TC_G1
	DEVS_FOR_DT_COMPAT(microchip_tc_g1_counter)
#endif
#ifdef CONFIG_COUNTER_MCHP_RTC_G1
	DEVS_FOR_DT_COMPAT(microchip_rtc_g1_counter)
#endif
#ifdef CONFIG_COUNTER_RENESAS_RZA2M_OSTM
	DEVS_FOR_DT_COMPAT(renesas_rza2m_ostm_counter)
#endif
#ifdef CONFIG_COUNTER_BFLB_TIMER
	DEVS_FOR_DT_COMPAT(bflb_timer_channel)
#endif
#ifdef CONFIG_COUNTER_BEE_TIMER
	DEVS_FOR_DT_COMPAT(realtek_bee_counter_timer)
#endif
#ifdef CONFIG_COUNTER_BEE_RTC
	DEVS_FOR_DT_COMPAT(realtek_bee_counter_rtc)
#endif
#ifdef CONFIG_COUNTER_WUT_MAX32
	DEVS_FOR_DT_COMPAT(adi_max32_wut)
#endif
#ifdef CONFIG_COUNTER_XLNX_TTC
	DEVS_FOR_DT_COMPAT(xlnx_ttc_counter)
#endif
#ifdef CONFIG_COUNTER_MSPM0_TIMER
	DEVS_FOR_DT_COMPAT(ti_mspm0_timer_counter)
#endif
#ifdef CONFIG_COUNTER_CRSAS_MA2
	DEVS_FOR_DT_COMPAT(arm_crsas_ma2_counter)
#endif
#ifdef CONFIG_COUNTER_CRSAS_MA2_TIMER
	DEVS_FOR_DT_COMPAT(arm_crsas_ma2_timer)
#endif
};

static const struct device *const period_devs[] = {
#ifdef CONFIG_COUNTER_MCUX_RTC
	DEVS_FOR_DT_COMPAT(nxp_rtc)
#endif
#ifdef CONFIG_COUNTER_MCUX_RTC_JDP
	DEVS_FOR_DT_COMPAT(nxp_rtc_jdp)
#endif
#ifdef CONFIG_COUNTER_MCUX_LPC_RTC_1HZ
	DEVS_FOR_DT_COMPAT(nxp_lpc_rtc)
#endif
#ifdef CONFIG_COUNTER_RTC_STM32
	DEVS_FOR_DT_COMPAT(st_stm32_rtc)
#endif
#ifdef CONFIG_COUNTER_RTC_MAX32
	DEVS_FOR_DT_COMPAT(adi_max32_rtc_counter)
#endif
};

#define GUARD_PERIOD_US CONFIG_TEST_GUARD_PERIOD_US
#define PROCESSING_LIMIT_US CONFIG_TEST_PROCESSING_LIMIT_US

#ifdef CONFIG_TEST_DRIVER_COUNTER_MCUX_LPC_RTC_HIGHRES
#define LPC_RTC_WAKE_NODE DT_COMPAT_GET_ANY_STATUS_OKAY(nxp_lpc_rtc_highres)
#define LPC_RTC_SECONDS_NODE DT_PARENT(LPC_RTC_WAKE_NODE)
#endif

/* clang-format on */

typedef void (*counter_test_func_t)(const struct device *dev);
typedef bool (*counter_capability_func_t)(const struct device *dev);

static inline uint32_t get_counter_period_us(const struct device *dev)
{
	for (int i = 0; i < ARRAY_SIZE(period_devs); i++) {
		if (period_devs[i] == dev) {
			return (USEC_PER_SEC * 2U);
		}
	}

	/* if more counter drivers exist other than RTC,
	 * the test value set to 20000 by default
	 */
	return 20000;
}

static void counter_setup_instance(const struct device *dev)
{
	k_sem_reset(&alarm_cnt_sem);
	if (!k_is_user_context()) {
		compiler_barrier();
		alarm_cnt = 0;
		pm_policy_state_lock_get(PM_STATE_SUSPEND_TO_RAM, PM_ALL_SUBSTATES);
		zassert_ok(pm_device_runtime_get(dev));
	}
}

static void counter_tear_down_instance(const struct device *dev)
{
	int err;
	struct counter_top_cfg top_cfg = {
		.callback = NULL,
		.user_data = NULL,
		.flags = 0
	};

	top_cfg.ticks = counter_get_max_top_value(dev);
	err = counter_set_top_value(dev, &top_cfg);
	if (err == -ENOTSUP) {
		/* If resetting is not support, attempt without reset. */
		top_cfg.flags = COUNTER_TOP_CFG_DONT_RESET;
		err = counter_set_top_value(dev, &top_cfg);

	}
	zassert_true((err == 0) || (err == -ENOTSUP),
			"%s: Setting top value to default failed", dev->name);

	err = counter_stop(dev);
	zassert_true((err == 0) || (err == -ENOTSUP),
			"%s: Counter failed to stop (err: %d)", dev->name, err);

	if (!k_is_user_context()) {
		zassert_ok(pm_device_runtime_put(dev));
		pm_policy_state_lock_put(PM_STATE_SUSPEND_TO_RAM, PM_ALL_SUBSTATES);
	}
}

static void test_all_instances(counter_test_func_t func,
				counter_capability_func_t capability_check)
{
	int devices_skipped = 0;

	zassert_true(ARRAY_SIZE(devices) > 0, "No device found");
	for (int i = 0; i < ARRAY_SIZE(devices); i++) {
		counter_setup_instance(devices[i]);
		if ((capability_check == NULL) ||
		     capability_check(devices[i])) {
			TC_PRINT("Testing %s\n", devices[i]->name);
			func(devices[i]);
		} else {
			TC_PRINT("Skipped for %s\n", devices[i]->name);
			devices_skipped++;
		}
		counter_tear_down_instance(devices[i]);
		/* Allow logs to be printed. */
		k_sleep(K_MSEC(100));
	}
	if (devices_skipped == ARRAY_SIZE(devices)) {
		ztest_test_skip();
	}
}

static bool set_top_value_capable(const struct device *dev)
{
	struct counter_top_cfg cfg = {
		.ticks = counter_get_top_value(dev) - 1
	};
	int err;

	err = counter_set_top_value(dev, &cfg);
	if (err == -ENOTSUP) {
		return false;
	}

	cfg.ticks++;
	err = counter_set_top_value(dev, &cfg);
	if (err == -ENOTSUP) {
		return false;
	}

	return true;
}

static void top_handler(const struct device *dev, void *user_data)
{
	zassert_true(user_data == exp_user_data,
			"%s: Unexpected callback", dev->name);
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

static bool counter_needs_relaxed_timing_checks(const struct device *dev)
{
#if defined(CONFIG_SOC_SERIES_RW6XX) && defined(CONFIG_TEST_DRIVER_COUNTER_MCUX_LPC_RTC_HIGHRES)
	/* The RW6xx internal RC32K has no specified frequency tolerance. */
	return dev == DEVICE_DT_GET(LPC_RTC_WAKE_NODE) &&
	       (PMU->CLK_AON & PMU_CLK_AON_CLK_32K_AON_MASK) == PMU_CLK_AON_CLK_32K_AON(0U);
#else
	ARG_UNUSED(dev);
	return false;
#endif
}

static void test_set_top_value_with_alarm_instance(const struct device *dev)
{
	int err;
	uint32_t cnt;
	uint32_t top_value;
	uint32_t counter_period_us;
	uint32_t top_handler_cnt;
	struct counter_top_cfg top_cfg = {
		.callback = top_handler,
		.user_data = exp_user_data,
		.flags = 0
	};

	k_sem_reset(&top_cnt_sem);
	top_cnt = 0;

	counter_period_us = get_counter_period_us(dev);
	top_cfg.ticks = counter_us_to_ticks(dev, counter_period_us);
	err = counter_start(dev);
	zassert_equal(0, err, "%s: Counter failed to start", dev->name);

	k_busy_wait(5000);

	err = counter_get_value(dev, &cnt);
	zassert_true(err == 0, "%s: Counter read failed (err: %d)", dev->name,
		     err);
	if (counter_is_counting_up(dev)) {
		err = (cnt > 0) ? 0 : 1;
	} else {
		top_value = counter_get_top_value(dev);
		err = (cnt < top_value) ? 0 : 1;
	}
	zassert_true(err == 0, "%s: Counter should progress", dev->name);

	err = counter_set_top_value(dev, &top_cfg);
	zassert_equal(0, err, "%s: Counter failed to set top value (err: %d)",
			dev->name, err);

	if (counter_needs_relaxed_timing_checks(dev)) {
		zassert_true(WAIT_FOR(get_top_handler_count() >= 5U, 10U * counter_period_us,
				      (void)0),
			     "%s: Fewer than five top callbacks", dev->name);
		return;
	}

	k_busy_wait(5.2*counter_period_us);

	top_handler_cnt = get_top_handler_count();
	zassert_true(top_handler_cnt == 5U,
			"%s: Unexpected number of turnarounds (%d).",
			dev->name, top_handler_cnt);
}

ZTEST(counter_basic, test_set_top_value_with_alarm)
{
	test_all_instances(test_set_top_value_with_alarm_instance,
			   set_top_value_capable);
}

static void test_set_top_value_without_alarm_instance(const struct device *dev)
{
	int err;
	uint32_t cnt;
	uint32_t top_value;
	uint32_t counter_period_us;
	struct counter_top_cfg top_cfg = {
		.callback = NULL,
		.user_data = NULL,
		.flags = 0
	};

	counter_period_us = get_counter_period_us(dev);
	top_cfg.ticks = counter_us_to_ticks(dev, counter_period_us);
	err = counter_start(dev);
	zassert_equal(0, err, "%s: Counter failed to start", dev->name);

	k_busy_wait(5000);

	err = counter_get_value(dev, &cnt);
	zassert_true(err == 0, "%s: Counter read failed (err: %d)", dev->name,
		     err);
	if (counter_is_counting_up(dev)) {
		err = (cnt > 0) ? 0 : 1;
	} else {
		top_value = counter_get_top_value(dev);
		err = (cnt < top_value) ? 0 : 1;
	}
	zassert_true(err == 0, "%s: Counter should progress", dev->name);

	err = counter_set_top_value(dev, &top_cfg);
	zassert_equal(0, err, "%s: Counter failed to set top value (err: %d)",
			dev->name, err);

	zassert_true(counter_get_top_value(dev) == top_cfg.ticks,
			"%s: new top value not in use.",
			dev->name);
}

ZTEST_USER(counter_no_callback, test_set_top_value_without_alarm)
{
	test_all_instances(test_set_top_value_without_alarm_instance,
			   set_top_value_capable);
}

static void alarm_handler(const struct device *dev, uint8_t chan_id,
			  uint32_t counter,
			  void *user_data)
{
	/* Arbitrary limit for alarm processing - time between hw expiration
	 * and read-out from counter in the handler.
	 */
	static const uint64_t processing_limit_us = PROCESSING_LIMIT_US;
	uint32_t now;
	int err;
	uint32_t top;
	uint32_t diff;

	err = counter_get_value(dev, &now);
	zassert_true(err == 0, "%s: Counter read failed (err: %d)",
		     dev->name, err);

	top = counter_get_top_value(dev);
	if (counter_is_counting_up(dev)) {
		diff =  (now < counter) ?
			(now + top - counter) : (now - counter);
	} else {
		diff = (now > counter) ?
			(counter + top - now) : (counter - now);
	}

	zassert_true(diff <= counter_us_to_ticks(dev, processing_limit_us),
			"Unexpected distance between reported alarm value(%u) "
			"and actual counter value (%u), top:%d (processing "
			"time limit (%d us) might be exceeded?",
			counter, now, top, (int)processing_limit_us);

	if (user_data) {
		zassert_true(&cntr_alarm_cfg == user_data,
			"%s: Unexpected callback", dev->name);
	}

	if (IS_ENABLED(CONFIG_ZERO_LATENCY_IRQS)) {
		alarm_cnt++;
		return;
	}
	zassert_true(k_is_in_isr(), "%s: Expected interrupt context",
			dev->name);
	k_sem_give(&alarm_cnt_sem);
}

static void alarm_capable_handler(const struct device *dev, uint8_t chan_id,
				    uint32_t counter,
				    void *user_data)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(chan_id);
	ARG_UNUSED(counter);
	ARG_UNUSED(user_data);

	/* Intentionally empty - capability probe only */
}

/* Any non-zero error (including -ENOTSUP) is treated as "not supported",
 * and only returns true when there are no errors throughout the entire process.
 */
static bool alarm_capable(const struct device *dev)
{
	struct counter_alarm_cfg cfg = {
		.flags = 0U,
		.ticks = counter_us_to_ticks(dev, 1000U),
		.callback = alarm_capable_handler,
		.user_data = NULL,
	};

	/* Avoid zero-tick requests on very low-frequency counters */
	if (cfg.ticks == 0U) {
		cfg.ticks = 1U;
	}

	int err;

	if (counter_get_num_of_channels(dev) < 1U) {
		return false;
	}

	err = counter_start(dev);
	if (err != 0) {
		return false;
	}

	err = counter_set_channel_alarm(dev, 0, &cfg);
	if (err != 0) {
		goto out_stop;
	}

	err = counter_cancel_channel_alarm(dev, 0);
	if (err != 0) {
		goto out_stop;
	}

out_stop:
	(void)counter_stop(dev);

	return err == 0;
}

/* The cancel test below configures absolute alarms. Some counters (for example
 * the NXP wake timer) only support relative alarms and return -ENOTSUP for
 * COUNTER_ALARM_CFG_ABSOLUTE. Probe whether a device accepts an absolute alarm
 * so such devices can be skipped instead of hard-failing the test.
 */
static bool absolute_alarm_capable(const struct device *dev)
{
	struct counter_alarm_cfg cfg = {
		.flags = COUNTER_ALARM_CFG_ABSOLUTE,
		.callback = alarm_capable_handler,
		.user_data = NULL,
	};
	uint32_t ticks;
	int err;

	if (counter_get_num_of_channels(dev) < 1U) {
		return false;
	}

	err = counter_start(dev);
	if (err != 0) {
		return false;
	}

	err = counter_get_value(dev, &ticks);
	if (err != 0) {
		goto out_stop;
	}

	/* Aim ahead of the current value so the alarm is not seen as late. */
	cfg.ticks = counter_us_to_ticks(dev, 1000U);
	if (cfg.ticks == 0U) {
		cfg.ticks = 1U;
	}
	cfg.ticks += ticks;
	cfg.ticks %= counter_get_top_value(dev);

	err = counter_set_channel_alarm(dev, 0, &cfg);
	if (err != 0) {
		goto out_stop;
	}

	err = counter_cancel_channel_alarm(dev, 0);

out_stop:
	(void)counter_stop(dev);

	return err == 0;
}

static void test_single_shot_alarm_instance(const struct device *dev, bool set_top)
{
	int err;
	uint32_t ticks;
	uint32_t cnt;
	uint32_t counter_period_us;
	struct counter_top_cfg top_cfg = {
		.callback = top_handler,
		.user_data = exp_user_data,
		.flags = 0
	};

	counter_period_us = get_counter_period_us(dev);
	ticks = counter_us_to_ticks(dev, counter_period_us);
	top_cfg.ticks = ticks;

	cntr_alarm_cfg.flags = 0;
	cntr_alarm_cfg.callback = alarm_handler;
	cntr_alarm_cfg.user_data = &cntr_alarm_cfg;

	k_sem_reset(&alarm_cnt_sem);
	alarm_cnt = 0;

	if (counter_get_num_of_channels(dev) < 1U) {
		/* Counter does not support any alarm */
		return;
	}

	err = counter_start(dev);
	zassert_equal(0, err, "%s: Counter failed to start", dev->name);

	if (set_top) {
		err = counter_set_top_value(dev, &top_cfg);

		zassert_equal(0, err,
			     "%s: Counter failed to set top value", dev->name);

		cntr_alarm_cfg.ticks = ticks + 1;
		err = counter_set_channel_alarm(dev, 0, &cntr_alarm_cfg);
		zassert_equal(-EINVAL, err,
			      "%s: Counter should return error because ticks"
			      " exceeded the limit set alarm", dev->name);
	}

	cntr_alarm_cfg.ticks = ticks;
	err = counter_set_channel_alarm(dev, 0, &cntr_alarm_cfg);
	zassert_equal(0, err, "%s: Counter set alarm failed (err: %d)",
			dev->name, err);

	k_busy_wait(2*(uint32_t)counter_ticks_to_us(dev, ticks));

	cnt = IS_ENABLED(CONFIG_ZERO_LATENCY_IRQS) ?
		alarm_cnt : k_sem_count_get(&alarm_cnt_sem);
	zassert_equal(1, cnt, "%s: Expecting alarm callback", dev->name);

	k_busy_wait(1.5*counter_ticks_to_us(dev, ticks));
	cnt = IS_ENABLED(CONFIG_ZERO_LATENCY_IRQS) ?
		alarm_cnt : k_sem_count_get(&alarm_cnt_sem);
	zassert_equal(1, cnt, "%s: Expecting alarm callback", dev->name);

	err = counter_cancel_channel_alarm(dev, 0);
	zassert_equal(0, err, "%s: Counter disabling alarm failed", dev->name);

	top_cfg.ticks = counter_get_max_top_value(dev);
	top_cfg.callback = NULL;
	top_cfg.user_data = NULL;
	err = counter_set_top_value(dev, &top_cfg);
	if (err == -ENOTSUP) {
		/* If resetting is not support, attempt without reset. */
		top_cfg.flags = COUNTER_TOP_CFG_DONT_RESET;
		err = counter_set_top_value(dev, &top_cfg);

	}
	zassert_true((err == 0) || (err == -ENOTSUP),
			"%s: Setting top value to default failed", dev->name);

	err = counter_stop(dev);
	zassert_true((err == 0) || (err == -ENOTSUP),
			"%s: Counter failed to stop (err: %d)", dev->name, err);
}

void test_single_shot_alarm_notop_instance(const struct device *dev)
{
	test_single_shot_alarm_instance(dev, false);
}

void test_single_shot_alarm_top_instance(const struct device *dev)
{
	test_single_shot_alarm_instance(dev, true);
}

static bool single_channel_alarm_capable(const struct device *dev)
{
	return alarm_capable(dev);
}

static bool single_channel_alarm_and_custom_top_capable(const struct device *dev)
{
	return alarm_capable(dev) && set_top_value_capable(dev);
}

ZTEST(counter_basic, test_single_shot_alarm_notop)
{
	test_all_instances(test_single_shot_alarm_notop_instance,
			   single_channel_alarm_capable);
}

ZTEST(counter_basic, test_single_shot_alarm_top)
{
	test_all_instances(test_single_shot_alarm_top_instance,
			   single_channel_alarm_and_custom_top_capable);
}

static void *clbk_data[10];

static void alarm_handler2(const struct device *dev, uint8_t chan_id,
			   uint32_t counter,
			   void *user_data)
{
	if (IS_ENABLED(CONFIG_ZERO_LATENCY_IRQS)) {
		clbk_data[alarm_cnt] = user_data;
		alarm_cnt++;

		return;
	}

	clbk_data[k_sem_count_get(&alarm_cnt_sem)] = user_data;
	k_sem_give(&alarm_cnt_sem);
}

/*
 * Two alarms set. First alarm is absolute, second relative. Because
 * setting of both alarms is delayed it is expected that second alarm
 * will expire first (relative to the time called) while first alarm
 * will expire after next wrap around.
 */
static void test_multiple_alarms_instance(const struct device *dev)
{
	int err;
	uint32_t ticks;
	uint32_t cnt;
	uint32_t counter_period_us;
	struct counter_top_cfg top_cfg = {
		.callback = top_handler,
		.user_data = exp_user_data,
		.flags = 0
	};

	counter_period_us = get_counter_period_us(dev);
	ticks = counter_us_to_ticks(dev, counter_period_us);

	err = counter_get_value(dev, &(top_cfg.ticks));
	zassert_equal(0, err, "%s: Counter get value failed", dev->name);
	top_cfg.ticks += ticks;

	cntr_alarm_cfg.flags = COUNTER_ALARM_CFG_ABSOLUTE;
	cntr_alarm_cfg.ticks = counter_us_to_ticks(dev, 2000);
	cntr_alarm_cfg.callback = alarm_handler2;
	cntr_alarm_cfg.user_data = &cntr_alarm_cfg;

	cntr_alarm_cfg2.flags = 0;
	cntr_alarm_cfg2.ticks = counter_us_to_ticks(dev, 2000);
	cntr_alarm_cfg2.callback = alarm_handler2;
	cntr_alarm_cfg2.user_data = &cntr_alarm_cfg2;

	k_sem_reset(&alarm_cnt_sem);
	alarm_cnt = 0;

	if (counter_get_num_of_channels(dev) < 2U) {
		/* Counter does not support two alarms */
		return;
	}

	err = counter_start(dev);
	zassert_equal(0, err, "%s: Counter failed to start", dev->name);

	if (set_top_value_capable(dev)) {
		err = counter_set_top_value(dev, &top_cfg);
		zassert_equal(0, err, "%s: Counter failed to set top value", dev->name);
	} else {
		/* Counter does not support top value, do not run this test
		 * as it might take a long time to wrap and trigger the alarm
		 * resulting in test failures.
		 */
		return;
	}

	k_busy_wait(3*(uint32_t)counter_ticks_to_us(dev, cntr_alarm_cfg.ticks));

	err = counter_set_channel_alarm(dev, 0, &cntr_alarm_cfg);
	zassert_equal(0, err, "%s: Counter set alarm failed", dev->name);

	err = counter_set_channel_alarm(dev, 1, &cntr_alarm_cfg2);
	zassert_equal(0, err, "%s: Counter set alarm failed", dev->name);

	k_busy_wait(1.2 * counter_ticks_to_us(dev, ticks * 2U));

	cnt = IS_ENABLED(CONFIG_ZERO_LATENCY_IRQS) ?
		alarm_cnt : k_sem_count_get(&alarm_cnt_sem);
	zassert_equal(2, cnt,
			"%s: Invalid number of callbacks %d (expected: %d)",
			dev->name, cnt, 2);

	zassert_equal(&cntr_alarm_cfg2, clbk_data[0],
			"%s: Expected different order or callbacks",
			dev->name);
	zassert_equal(&cntr_alarm_cfg, clbk_data[1],
			"%s: Expected different order or callbacks",
			dev->name);

	/* tear down */
	err = counter_cancel_channel_alarm(dev, 0);
	zassert_equal(0, err, "%s: Counter disabling alarm failed", dev->name);

	err = counter_cancel_channel_alarm(dev, 1);
	zassert_equal(0, err, "%s: Counter disabling alarm failed", dev->name);
}

static bool multiple_channel_alarm_capable(const struct device *dev)
{
	return alarm_capable(dev) && (counter_get_num_of_channels(dev) > 1);
}

ZTEST(counter_basic, test_multiple_alarms)
{
	test_all_instances(test_multiple_alarms_instance,
			   multiple_channel_alarm_capable);
}

static void test_all_channels_instance(const struct device *dev)
{
	int err;
	const int n = 10;
	int nchan = 0;
	bool limit_reached = false;
	struct counter_alarm_cfg alarm_cfgs;
	uint32_t ticks;
	uint32_t cnt;
	uint32_t counter_period_us;

	counter_period_us = get_counter_period_us(dev);
	ticks = counter_us_to_ticks(dev, counter_period_us);

	alarm_cfgs.flags = 0;
	alarm_cfgs.ticks = ticks;
	alarm_cfgs.callback = alarm_handler2;
	alarm_cfgs.user_data = NULL;

	err = counter_start(dev);
	zassert_equal(0, err, "%s: Counter failed to start", dev->name);

	for (int i = 0; i < n; i++) {
		err = counter_set_channel_alarm(dev, i, &alarm_cfgs);
		if ((err == 0) && !limit_reached) {
			nchan++;
		} else if (err == -ENOTSUP) {
			limit_reached = true;
		} else {
			zassert_equal(0, 1,
			   "%s: Unexpected error on setting alarm", dev->name);
		}
	}

	k_busy_wait(1.5*counter_ticks_to_us(dev, ticks));
	cnt = IS_ENABLED(CONFIG_ZERO_LATENCY_IRQS) ?
		alarm_cnt : k_sem_count_get(&alarm_cnt_sem);
	zassert_equal(nchan, cnt,
			"%s: Expecting alarm callback", dev->name);

	for (int i = 0; i < nchan; i++) {
		err = counter_cancel_channel_alarm(dev, i);
		zassert_equal(0, err,
			"%s: Unexpected error on disabling alarm", dev->name);
	}

	for (int i = nchan; i < n; i++) {
		err = counter_cancel_channel_alarm(dev, i);
		zassert_equal(-ENOTSUP, err,
			"%s: Unexpected error on disabling alarm", dev->name);
	}
}

ZTEST(counter_basic, test_all_channels)
{
	test_all_instances(test_all_channels_instance,
			   single_channel_alarm_capable);
}

static void test_valid_function_without_alarm(const struct device *dev)
{
	int err;
	int start_read_err;
	int stop_err;
	uint32_t ticks;
	uint32_t ticks_expected;
	uint32_t tick_current;
	uint32_t ticks_tol;
	uint32_t wait_for_us;
	uint32_t freq = counter_get_frequency(dev);
	bool counts_up = counter_is_counting_up(dev);

	/* For timers which cannot count to at least 2 ms before overflow
	 * the test is skipped by test_all_instances function because sufficient
	 * accuracy of the test cannot be achieved.
	 */

	zassert_true(freq != 0, "%s: counter could not get frequency", dev->name);

	/* Set time of counting based on counter frequency to
	 * ensure convenient run time and accuracy of the test.
	 */
	if (freq < 1000) {
		/* Ensure to have 1 tick for 1 sec clock */
		wait_for_us = 1100000;
		ticks_expected = counter_us_to_ticks(dev, wait_for_us);
	} else if (freq < 1000000) {
		/* Calculate wait time for convenient ticks count */
		ticks_expected = 1000;
		wait_for_us = (ticks_expected * 1000000) / freq;
	} else {
		/* Wait long enough for high frequency clocks to minimize
		 * impact of latencies and k_busy_wait function accuracy.
		 */
		wait_for_us = 1000;
		ticks_expected = counter_us_to_ticks(dev, wait_for_us);
	}

	err = counter_start(dev);
	zassert_equal(0, err, "%s: counter failed to start", dev->name);

	/* counter might not start from 0, use current value as offset */
	start_read_err = counter_get_value(dev, &tick_current);
	k_busy_wait(wait_for_us);
	err = counter_get_value(dev, &ticks);
	stop_err = counter_stop(dev);

	zassert_ok(start_read_err, "%s: could not get initial counter value", dev->name);
	zassert_ok(err, "%s: could not get counter value", dev->name);
	zassert_true((stop_err == 0) || (stop_err == -ENOTSUP),
		     "%s: counter failed to stop (err: %d)", dev->name, stop_err);
	zassert_true(ticks > 0, "%s: counter did not count", dev->name);

	if (counter_needs_relaxed_timing_checks(dev)) {
		zassert_true(counts_up ? ticks > tick_current : ticks < tick_current,
			     "%s: counter did not progress", dev->name);
		TC_PRINT("%s: checked count direction, not absolute rate\n", dev->name);
		return;
	}

	/* Set percentage or 2 ticks tolerance, whichever is greater */
	ticks_tol = (ticks_expected * CONFIG_TEST_DRIVER_COUNTER_TOLERANCE) / 100;
	ticks_tol = ticks_tol < 2 ? 2 : ticks_tol;

	if (counts_up) {
		ticks_expected += tick_current;
	} else {
		ticks_expected = tick_current - ticks_expected;
	}

	zassert_between_inclusive(
		ticks, ticks_expected > ticks_tol ? ticks_expected - ticks_tol : 0,
		ticks_expected + ticks_tol, "%s: counter ticks not in tolerance", dev->name);
}

static bool ms_period_capable(const struct device *dev)
{
	uint32_t freq_khz;
	uint32_t max_time_ms;

	freq_khz = counter_get_frequency(dev);

	if (freq_khz == 0) {
		return false;
	}

	/* Assume 2 ms counter period can be set for frequency below 1 kHz*/
	if (freq_khz < 1000) {
		return true;
	}

	freq_khz = counter_get_frequency(dev) / 1000;
	max_time_ms = counter_get_top_value(dev) / freq_khz;

	if (max_time_ms >= 2) {
		return true;
	}

	return false;
}

ZTEST(counter_basic, test_valid_function_without_alarm)
{
	test_all_instances(test_valid_function_without_alarm, ms_period_capable);
}

#ifdef CONFIG_TEST_DRIVER_COUNTER_MCUX_LPC_RTC_HIGHRES
ZTEST(counter_basic, test_lpc_rtc_wake_stop_discards_pending_top)
{
	const struct device *const wake = DEVICE_DT_GET(LPC_RTC_WAKE_NODE);
	const struct counter_top_cfg top_cfg = {
		.ticks = counter_us_to_ticks(wake, 10U * USEC_PER_MSEC),
		.callback = top_handler,
		.user_data = exp_user_data,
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

#if defined(CONFIG_COUNTER_MCUX_LPC_RTC_1HZ) && \
	DT_NODE_HAS_COMPAT_STATUS(LPC_RTC_SECONDS_NODE, nxp_lpc_rtc, okay)
ZTEST(counter_basic, test_lpc_rtc_wake_stop_keeps_seconds_running)
{
	const struct device *const wake = DEVICE_DT_GET(LPC_RTC_WAKE_NODE);
	const struct device *const seconds = DEVICE_DT_GET(LPC_RTC_SECONDS_NODE);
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

ZTEST(counter_basic, test_lpc_rtc_wake_start_rejects_stopped_seconds_alarm)
{
	const struct device *const wake = DEVICE_DT_GET(LPC_RTC_WAKE_NODE);
	const struct device *const seconds = DEVICE_DT_GET(LPC_RTC_SECONDS_NODE);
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
	callbacks = IS_ENABLED(CONFIG_ZERO_LATENCY_IRQS) ? alarm_cnt :
		    k_sem_count_get(&alarm_cnt_sem);
	zexpect_equal(callbacks, 0U, "1 Hz alarm fired while stopped");

	zassert_ok(counter_start(seconds));
	expired = WAIT_FOR((IS_ENABLED(CONFIG_ZERO_LATENCY_IRQS) ? alarm_cnt :
			    k_sem_count_get(&alarm_cnt_sem)) > callbacks,
			   8U * USEC_PER_SEC, k_msleep(10));
	if (!expired) {
		zexpect_ok(counter_cancel_channel_alarm(seconds, 0));
	}
	zassert_ok(counter_stop(seconds));
	zassert_true(expired, "1 Hz alarm did not fire after restarting");
}

ZTEST(counter_basic, test_lpc_rtc_seconds_alarm_rejected_while_wake_owns_rtc)
{
	const struct device *const wake = DEVICE_DT_GET(LPC_RTC_WAKE_NODE);
	const struct device *const seconds = DEVICE_DT_GET(LPC_RTC_SECONDS_NODE);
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

ZTEST(counter_basic, test_lpc_rtc_wake_start_ignores_cancelled_seconds_alarm)
{
	const struct device *const wake = DEVICE_DT_GET(LPC_RTC_WAKE_NODE);
	const struct device *const seconds = DEVICE_DT_GET(LPC_RTC_SECONDS_NODE);
	const unsigned int irq = DT_IRQN(LPC_RTC_SECONDS_NODE);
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
#endif
#endif

/**
 * Test validates if alarm set too late (current tick or current tick + 1)
 * results in callback being called.
 */
static void test_late_alarm_instance(const struct device *dev)
{
	int err;
	uint32_t cnt;
	uint32_t tick_us = (uint32_t)counter_ticks_to_us(dev, 1);
	uint32_t guard = counter_us_to_ticks(dev, GUARD_PERIOD_US);
	struct counter_alarm_cfg alarm_cfg = {
		.callback = alarm_handler,
		.flags = COUNTER_ALARM_CFG_ABSOLUTE |
			 COUNTER_ALARM_CFG_EXPIRE_WHEN_LATE,
		.user_data = NULL
	};

	/* for timers with very short ticks, counter_ticks_to_us() returns 0 */
	tick_us = MAX(tick_us, 1);

	err = counter_set_guard_period(dev, guard,
					COUNTER_GUARD_PERIOD_LATE_TO_SET);
	zassert_equal(0, err, "%s: Unexpected error", dev->name);

	err = counter_start(dev);
	zassert_equal(0, err, "%s: Unexpected error", dev->name);

	k_busy_wait(2*tick_us);

	alarm_cfg.ticks = counter_is_counting_up(dev) ? 0 : counter_get_top_value(dev);
	err = counter_set_channel_alarm(dev, 0, &alarm_cfg);
	zassert_equal(-ETIME, err, "%s: Unexpected error (%d)", dev->name, err);

	/* wait couple of ticks */
	k_busy_wait(5*tick_us);

	cnt = IS_ENABLED(CONFIG_ZERO_LATENCY_IRQS) ?
		alarm_cnt : k_sem_count_get(&alarm_cnt_sem);
	zassert_equal(1, cnt,
			"%s: Expected %d callbacks, got %d\n",
			dev->name, 1, cnt);

	err = counter_get_value(dev, &(alarm_cfg.ticks));
	zassert_true(err == 0, "%s: Counter read failed (err: %d)", dev->name,
		     err);

	err = counter_set_channel_alarm(dev, 0, &alarm_cfg);
	zassert_equal(-ETIME, err, "%s: Failed to set an alarm (err: %d)",
			dev->name, err);

	/* wait to ensure that tick+1 timeout will expire. */
	k_busy_wait(3*tick_us);

	cnt = IS_ENABLED(CONFIG_ZERO_LATENCY_IRQS) ?
		alarm_cnt : k_sem_count_get(&alarm_cnt_sem);
	zassert_equal(2, cnt,
			"%s: Expected %d callbacks, got %d\n",
			dev->name, 2, cnt);
}

static void test_late_alarm_error_instance(const struct device *dev)
{
	int err;
	uint32_t tick_us = (uint32_t)counter_ticks_to_us(dev, 1);
	uint32_t guard = counter_us_to_ticks(dev, GUARD_PERIOD_US);
	struct counter_alarm_cfg alarm_cfg = {
		.callback = alarm_handler,
		.flags = COUNTER_ALARM_CFG_ABSOLUTE,
		.user_data = NULL
	};

	/* for timers with very short ticks, counter_ticks_to_us() returns 0 */
	tick_us = MAX(tick_us, 1);

	err = counter_set_guard_period(dev, guard,
					COUNTER_GUARD_PERIOD_LATE_TO_SET);
	zassert_equal(0, err, "%s: Unexpected error", dev->name);

	err = counter_start(dev);
	zassert_equal(0, err, "%s: Unexpected error", dev->name);

	k_busy_wait(2*tick_us);

	alarm_cfg.ticks = counter_is_counting_up(dev) ? 0 : counter_get_top_value(dev);
	err = counter_set_channel_alarm(dev, 0, &alarm_cfg);
	zassert_equal(-ETIME, err,
			"%s: Failed to detect late setting (err: %d)",
			dev->name, err);

	err = counter_get_value(dev, &(alarm_cfg.ticks));
	zassert_true(err == 0, "%s: Counter read failed (err: %d)", dev->name,
		     err);

	err = counter_set_channel_alarm(dev, 0, &alarm_cfg);
	zassert_equal(-ETIME, err,
			"%s: Counter failed to detect late setting (err: %d)",
			dev->name, err);
}

static bool late_detection_capable(const struct device *dev)
{
	uint32_t guard = counter_get_guard_period(dev,
					COUNTER_GUARD_PERIOD_LATE_TO_SET);
	int err = counter_set_guard_period(dev, guard,
					COUNTER_GUARD_PERIOD_LATE_TO_SET);

	if (err == -ENOSYS) {
		return false;
	}

	if (single_channel_alarm_capable(dev) == false) {
		return false;
	}

	return true;
}

ZTEST(counter_basic, test_late_alarm)
{
	test_all_instances(test_late_alarm_instance, late_detection_capable);
}

ZTEST(counter_basic, test_late_alarm_error)
{
	test_all_instances(test_late_alarm_error_instance,
			   late_detection_capable);
}

static void test_short_relative_alarm_instance(const struct device *dev)
{
	int err;
	uint32_t cnt;
	uint32_t tick_us = (uint32_t)counter_ticks_to_us(dev, 1);
	struct counter_alarm_cfg alarm_cfg = {
		.callback = alarm_handler,
		.flags = 0,
		.user_data = NULL
	};

	/* for timers with very short ticks, counter_ticks_to_us() returns 0 */
	tick_us = tick_us == 0 ? 1 : tick_us;

	err = counter_start(dev);
	zassert_equal(0, err, "%s: Unexpected error", dev->name);

	if (IS_ENABLED(CONFIG_COUNTER_NRF_RTC)) {
		k_busy_wait(1000);
	}

	alarm_cfg.ticks = 1;

	/* Slow counters busy-wait several ticks per iteration (~3 s on a 1 Hz
	 * RTC), so cap their iteration count; fast counters keep the full
	 * count to preserve coverage.
	 */
	int iterations = (counter_get_frequency(dev) < 1000) ?
		CONFIG_TEST_COUNTER_SHORT_RELATIVE_ALARM_ITERATIONS : 100;

	for (int i = 0; i < iterations; ++i) {
		err = counter_set_channel_alarm(dev, 0, &alarm_cfg);
		zassert_equal(0, err,
				"%s: Failed to set an alarm (err: %d)",
				dev->name, err);

		/* wait to ensure that tick+1 timeout will expire. */
		k_busy_wait(3*tick_us);

		cnt = IS_ENABLED(CONFIG_ZERO_LATENCY_IRQS) ?
			alarm_cnt : k_sem_count_get(&alarm_cnt_sem);
		zassert_equal(i + 1, cnt,
				"%s: Expected %d callbacks, got %d\n",
				dev->name, i + 1, cnt);
	}
}

/* Function checks if relative alarm set for 1 tick will expire. If handler is
 * not called within near future it indicates that driver do not support it and
 * more extensive testing is skipped.
 */
static bool short_relative_capable(const struct device *dev)
{
	struct counter_alarm_cfg alarm_cfg = {
		.callback = alarm_handler,
		.flags = 0,
		.user_data = NULL,
		.ticks = 1
	};
	int err;
	uint32_t cnt;
	bool ret;

	if (single_channel_alarm_capable(dev) == false) {
		return false;
	}

	err = counter_start(dev);
	if (err != 0) {
		ret = false;
		goto end;
	}

	k_sem_reset(&alarm_cnt_sem);
	alarm_cnt = 0;
	err = counter_set_channel_alarm(dev, 0, &alarm_cfg);
	if (err != 0) {
		ret = false;
		goto end;
	}

	k_busy_wait(counter_ticks_to_us(dev, 10));
	cnt = IS_ENABLED(CONFIG_ZERO_LATENCY_IRQS) ?
			alarm_cnt : k_sem_count_get(&alarm_cnt_sem);
	if (cnt == 1) {
		ret = true;
	} else {
		ret = false;
		(void)counter_cancel_channel_alarm(dev, 0);
	}

end:
	k_sem_reset(&alarm_cnt_sem);
	alarm_cnt = 0;
	counter_stop(dev);
	k_busy_wait(1000);

	return ret;
}

ZTEST(counter_basic, test_short_relative_alarm)
{
	test_all_instances(test_short_relative_alarm_instance,
			short_relative_capable);
}

/* Test checks if cancelled alarm does not get triggered when new alarm is
 * configured at the point where previous alarm was about to expire.
 */
static void test_cancelled_alarm_does_not_expire_instance(const struct device *dev)
{
	int err;
	uint32_t cnt;
	uint32_t us = 1000;
	uint32_t ticks = counter_us_to_ticks(dev, us);
	uint32_t top = counter_get_top_value(dev);

	us = (uint32_t)counter_ticks_to_us(dev, ticks);

	struct counter_alarm_cfg alarm_cfg = {
		.callback = alarm_handler,
		.flags = COUNTER_ALARM_CFG_ABSOLUTE,
		.user_data = NULL
	};

	err = counter_start(dev);
	zassert_equal(0, err, "%s: Unexpected error", dev->name);


	for (int i = 0; i < us/2; ++i) {
		err = counter_get_value(dev, &(alarm_cfg.ticks));
		zassert_true(err == 0, "%s: Counter read failed (err: %d)",
			     dev->name, err);

		alarm_cfg.ticks	+= ticks;
		alarm_cfg.ticks = alarm_cfg.ticks % top;
		err = counter_set_channel_alarm(dev, 0, &alarm_cfg);
		zassert_equal(0, err, "%s: Failed to set an alarm (err: %d)",
				dev->name, err);

		err = counter_cancel_channel_alarm(dev, 0);
		zassert_equal(0, err, "%s: Failed to cancel an alarm (err: %d)",
				dev->name, err);

		k_busy_wait(us/2 + i);

		alarm_cfg.ticks = alarm_cfg.ticks + 2*ticks;
		alarm_cfg.ticks = alarm_cfg.ticks % top;
		err = counter_set_channel_alarm(dev, 0, &alarm_cfg);
		zassert_equal(0, err, "%s: Failed to set an alarm (err: %d)",
				dev->name, err);

		/* wait to ensure that tick+1 timeout will expire. */
		k_busy_wait(us);

		err = counter_cancel_channel_alarm(dev, 0);
		zassert_equal(0, err, "%s: Failed to cancel an alarm (err: %d)",
					dev->name, err);

		cnt = IS_ENABLED(CONFIG_ZERO_LATENCY_IRQS) ?
			alarm_cnt : k_sem_count_get(&alarm_cnt_sem);
		zassert_equal(0, cnt,
				"%s: Expected %d callbacks, got %d (i:%d)\n",
				dev->name, 0, cnt, i);
	}
}

static bool reliable_cancel_capable(const struct device *dev)
{
	/* This test configures absolute alarms; skip devices whose driver does
	 * not support them (returns -ENOTSUP) instead of reporting a failure.
	 */
	if (!absolute_alarm_capable(dev)) {
		return false;
	}

	/* Test performed only for NRF_RTC instances. Other probably will fail.
	 */
#if defined(CONFIG_COUNTER_NRF_RTC) || defined(CONFIG_COUNTER_NRF_TIMER)
	return true;
#endif
#ifdef CONFIG_COUNTER_TIMER_STM32
	if (single_channel_alarm_capable(dev)) {
		return true;
	}
#endif
#ifdef CONFIG_COUNTER_TIMER_MAX32
	if (single_channel_alarm_capable(dev)) {
		return true;
	}
#endif
#ifdef CONFIG_COUNTER_TIMER_GD32
	if (single_channel_alarm_capable(dev)) {
		return true;
	}
#endif
#ifdef CONFIG_COUNTER_NATIVE_SIM
	if (dev == DEVICE_DT_GET(DT_NODELABEL(counter0))) {
		return true;
	}
#endif
#ifdef CONFIG_COUNTER_AMBIQ
	if (single_channel_alarm_capable(dev)) {
		return true;
	}
#endif
#ifdef CONFIG_COUNTER_NXP_S32_SYS_TIMER
	if (single_channel_alarm_capable(dev)) {
		return true;
	}
#endif
#ifdef CONFIG_COUNTER_MCUX_RTC
	if (single_channel_alarm_capable(dev)) {
		return true;
	}
#endif
#ifdef CONFIG_COUNTER_RENESAS_RZ_GTM
	if (single_channel_alarm_capable(dev)) {
		return true;
	}
#endif
#ifdef CONFIG_COUNTER_TMR_ESP32
	if (single_channel_alarm_capable(dev)) {
		return true;
	}
#endif
#ifdef CONFIG_COUNTER_RENESAS_RZ_CMTW
	if (single_channel_alarm_capable(dev)) {
		return true;
	}
#endif
#ifdef CONFIG_COUNTER_RENESAS_RZA2M_OSTM
	if (single_channel_alarm_capable(dev)) {
		return true;
	}
#endif
#ifdef CONFIG_COUNTER_XLNX_TTC
	return true;
#endif
#ifdef CONFIG_COUNTER_MSPM0_TIMER
	if (single_channel_alarm_capable(dev)) {
		return true;
	}
#endif
	return false;
}

ZTEST(counter_basic, test_cancelled_alarm_does_not_expire)
{
	test_all_instances(test_cancelled_alarm_does_not_expire_instance,
			reliable_cancel_capable);
}

#ifdef CONFIG_COUNTER_CALIBRATION
#define COUNTER_TEST_CAL_RANGE_LIMIT (200000)
#define COUNTER_TEST_CAL_RANGE_STEP  (10000)

static int set_get_calibration(const struct device *dev, int32_t calibrate_set)
{
	int32_t calibrate_get;
	int ret;

	ret = counter_set_calibration(dev, calibrate_set);

	/* Check if calibration is within limits of hardware */
	if (ret == -EINVAL) {
		/* skip */
		return -EINVAL;
	}

	zassert_ok(ret, "%s: Failed to set calibration", dev->name);

	ret = counter_get_calibration(dev, &calibrate_get);
	zassert_ok(ret, "%s: Failed to get calibration", dev->name);

	TC_PRINT("%s: Calibrate (set,get): %i, %i\n", dev->name, calibrate_set, calibrate_get);

	return 0;
}

static void test_set_get_calibration_instance(const struct device *dev)
{
	int32_t calibrate_get;
	int ret;

	ret = counter_set_calibration(dev, 0);
	if (ret == -ENOSYS || ret == -ENOTSUP) {
		TC_PRINT("%s: Calibration not supported\n", dev->name);
		return;
	}

	zassert_ok(ret, "%s: Failed to set calibration", dev->name);

	ret = counter_get_calibration(dev, &calibrate_get);
	zassert_ok(ret, "%s: Failed to get calibration", dev->name);

	/* Validate edge values (0 already tested) */
	set_get_calibration(dev, 1);
	set_get_calibration(dev, -1);

	/* Validate over negative range */
	for (int32_t set = COUNTER_TEST_CAL_RANGE_STEP; set <= COUNTER_TEST_CAL_RANGE_LIMIT;
	     set += COUNTER_TEST_CAL_RANGE_STEP) {
		if (set_get_calibration(dev, -set) < 0) {
			/* Limit of hardware capabilities reached */
			break;
		}
	}

	/* Validate over positive range */
	for (int32_t set = COUNTER_TEST_CAL_RANGE_STEP; set <= COUNTER_TEST_CAL_RANGE_LIMIT;
	     set += COUNTER_TEST_CAL_RANGE_STEP) {
		if (set_get_calibration(dev, set) < 0) {
			/* Limit of hardware capabilities reached */
			break;
		}
	}

	/* Leave the counter uncalibrated */
	zassert_ok(counter_set_calibration(dev, 0), "%s: Failed to reset calibration", dev->name);
}

ZTEST(counter_basic, test_set_get_calibration)
{
	test_all_instances(test_set_get_calibration_instance, NULL);
}
#endif /* CONFIG_COUNTER_CALIBRATION */

static void *counter_setup(void)
{
	int i;

	/* Give required clocks some time to stabilize. In particular, nRF SoCs
	 * need such delay for the Xtal LF clock source to start and for this
	 * test to use the correct timing.
	 */
	k_busy_wait(USEC_PER_MSEC * 300);

	k_sem_init(&top_cnt_sem, 0, UINT_MAX);
	k_object_access_grant(&top_cnt_sem, k_current_get());

	k_sem_init(&alarm_cnt_sem, 0, UINT_MAX);
	k_object_access_grant(&alarm_cnt_sem, k_current_get());

	for (i = 0; i < ARRAY_SIZE(devices); i++) {
		zassert_true(device_is_ready(devices[i]),
			     "Device %s is not ready", devices[i]->name);
		k_object_access_grant(devices[i], k_current_get());
	}

	return NULL;
}

#if DT_NODE_HAS_PROP(DT_PATH(zephyr_user), counter_alarms)
struct alarm_dt_spec_ctx {
	struct k_sem sem;
	const struct device *dev;
	uint8_t chan_id;
};

static void alarm_dt_spec_handler(const struct device *dev, uint8_t chan_id, uint32_t ticks,
				  void *user_data)
{
	struct alarm_dt_spec_ctx *ctx = user_data;

	ARG_UNUSED(ticks);

	ctx->dev = dev;
	ctx->chan_id = chan_id;
	k_sem_give(&ctx->sem);
}

ZTEST(counter_basic, test_alarm_dt_spec)
{
	static const struct counter_alarm_dt_spec specs[] = {
		DT_FOREACH_PROP_ELEM_SEP(DT_PATH(zephyr_user), counter_alarms,
					 COUNTER_ALARM_DT_SPEC_GET_BY_IDX, (,))
	};
	struct alarm_dt_spec_ctx ctx;
	struct counter_alarm_cfg cfg = {
		.callback = alarm_dt_spec_handler,
		.user_data = &ctx,
	};

	k_sem_init(&ctx.sem, 0, 1);

	ARRAY_FOR_EACH_PTR(specs, spec) {
		uint32_t period_us = get_counter_period_us(spec->dev);

		zassert_true(device_is_ready(spec->dev), "%s: not ready", spec->dev->name);
		zassert_ok(counter_start(spec->dev), "%s: failed to start", spec->dev->name);

		cfg.ticks = counter_us_to_ticks(spec->dev, period_us);

		ctx.dev = NULL;
		ctx.chan_id = UINT8_MAX;
		zassert_ok(counter_set_channel_alarm_dt(spec, &cfg));
		zassert_ok(k_sem_take(&ctx.sem, K_USEC(2 * period_us)), "%s: alarm %u not fired",
			   spec->dev->name, spec->chan_id);
		zexpect_equal_ptr(ctx.dev, spec->dev);
		zexpect_equal(ctx.chan_id, spec->chan_id);

		zassert_ok(counter_set_channel_alarm_dt(spec, &cfg));
		zassert_ok(counter_cancel_channel_alarm_dt(spec));
		zexpect_equal(k_sem_take(&ctx.sem, K_USEC(2 * period_us)), -EAGAIN,
			      "%s: cancelled alarm %u fired", spec->dev->name, spec->chan_id);

		zassert_ok(counter_stop(spec->dev), "%s: failed to stop", spec->dev->name);
	}
}
#endif /* DT_NODE_HAS_PROP(DT_PATH(zephyr_user), counter_alarms) */

/* Uses callbacks, run in supervisor mode */
ZTEST_SUITE(counter_basic, NULL, counter_setup, NULL, NULL, NULL);

/* No callbacks, run in usermode */
ZTEST_SUITE(counter_no_callback, NULL, counter_setup, NULL, NULL, NULL);

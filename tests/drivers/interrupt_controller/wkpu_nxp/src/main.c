/*
 * SPDX-FileCopyrightText: Copyright 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Functional test for the NXP WKPU (Wake-up Unit) interrupt controller driver
 * on MCXE31x, exercised through an *internal* wake-up source so that no
 * external pin stimulus / loopback jumper is required.
 *
 * Per the MCXE31x Reference Manual (section "WKPU wake-up source connectivity"),
 * the RTC timeout event is hard-wired to WKPU wake-up source 1. The RTC counter
 * alarm channel 0 (RTCVAL) generates that timeout. So the test:
 *   1. arms WKPU source 1 for a rising-edge interrupt,
 *   2. programs an RTC counter alarm a few seconds out, and
 *   3. asserts that the WKPU interrupt (IRQ 83) fires and runs the WKPU
 *      driver callback.
 *
 * The WKPU callback firing is the proof: the RTC's own NVIC interrupt path is
 * separate and does not pass through WKPU.
 */

#include <zephyr/ztest.h>
#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/drivers/counter.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/interrupt_controller/intc_wkpu_nxp_s32.h>
#include <zephyr/drivers/wuc.h>
#include <zephyr/dt-bindings/wuc/wuc_nxp_s32_wkpu.h>
#include <zephyr/irq.h>
#include <zephyr/pm/device.h>
#include <fsl_rtc.h>

/* RM: WKPU wake-up source 1 == RTC timeout. */
#define WKPU_RTC_TIMEOUT_SOURCE 1U
/* counter_mcux_rtc_jdp: channel 0 == RTCVAL (the RTC timeout compare). */
#define RTC_ALARM_CHANNEL       0U

static const struct device *const wkpu = DEVICE_DT_GET(DT_NODELABEL(wkpu));
static const struct device *const rtc = DEVICE_DT_GET(DT_NODELABEL(rtc));

static K_SEM_DEFINE(wkpu_sem, 0, 1);
static K_SEM_DEFINE(rtc_sem, 0, 1);
static volatile uint8_t fired_source = 0xFFU;

static void wkpu_callback(uint8_t source, void *arg)
{
	ARG_UNUSED(arg);
	fired_source = source;
	k_sem_give(&wkpu_sem);
}

/* Required by the counter API; the RTC NVIC path is not the proof here. */
static void rtc_alarm_callback(const struct device *dev, uint8_t chan_id,
			       uint32_t ticks, void *user_data)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(chan_id);
	ARG_UNUSED(ticks);
	ARG_UNUSED(user_data);
	k_sem_give(&rtc_sem);
}

ZTEST(wkpu_nxp, test_rtc_timeout_triggers_wkpu)
{
	uint32_t freq;
	int err;

	zassert_true(device_is_ready(wkpu), "WKPU device not ready");
	zassert_true(device_is_ready(rtc), "RTC counter device not ready");

	/* Arm WKPU source 1 (RTC timeout). The source index is passed as the
	 * driver's "pin" argument so the callback can report which line fired.
	 */
	err = wkpu_nxp_s32_set_callback(wkpu, WKPU_RTC_TIMEOUT_SOURCE,
					WKPU_RTC_TIMEOUT_SOURCE, wkpu_callback, NULL);
	zassert_ok(err, "wkpu_nxp_s32_set_callback() failed: %d", err);

	wkpu_nxp_s32_enable_interrupt(wkpu, WKPU_RTC_TIMEOUT_SOURCE,
				      WKPU_NXP_S32_RISING_EDGE);

	/* Program an RTC compare a few seconds out on the RTCVAL channel. The
	 * counter is free-running from driver init.
	 */
	freq = counter_get_frequency(rtc);
	zassert_true(freq > 0U, "invalid RTC counter frequency");

	struct counter_alarm_cfg alarm_cfg = {
		.callback = rtc_alarm_callback,
		.ticks = counter_us_to_ticks(rtc, 3000000U), /* ~3 s */
		.flags = 0U,
	};

	err = counter_set_channel_alarm(rtc, RTC_ALARM_CHANNEL, &alarm_cfg);
	zassert_ok(err, "counter_set_channel_alarm() failed: %d", err);

	/* The RTC timeout must drive WKPU source 1 -> WKPU ISR -> wkpu_callback. */
	err = k_sem_take(&wkpu_sem, K_SECONDS(10));

	wkpu_nxp_s32_disable_interrupt(wkpu, WKPU_RTC_TIMEOUT_SOURCE);
	(void)counter_cancel_channel_alarm(rtc, RTC_ALARM_CHANNEL);

	zassert_ok(err, "WKPU interrupt from RTC timeout did not fire within 10 s");
	zassert_equal(fired_source, WKPU_RTC_TIMEOUT_SOURCE,
		      "WKPU fired on unexpected source %u (expected %u)",
		      fired_source, WKPU_RTC_TIMEOUT_SOURCE);
}

#if defined(CONFIG_WUC_NXP_S32_WKPU)
static const struct wuc_dt_spec rtc_wuc = {
	.dev = DEVICE_DT_GET(DT_NODELABEL(wkpu_wuc)),
	.id = NXP_S32_WKPU_SOURCE(WKPU_RTC_TIMEOUT_SOURCE, NXP_S32_WKPU_EDGE_RISING),
};
static const struct wuc_dt_spec api_wuc = {
	.dev = DEVICE_DT_GET(DT_NODELABEL(wkpu_wuc)),
	.id = NXP_S32_WKPU_SOURCE(0U, NXP_S32_WKPU_EDGE_RISING),
};
static const struct gpio_dt_spec wake = GPIO_DT_SPEC_GET(DT_PATH(zephyr_user), wake_gpios);

#define TEST_WKPU_BASE DT_REG_ADDR(DT_NODELABEL(wkpu))
#define WKPU_IRER_ADDRESS (TEST_WKPU_BASE + 0x18U)
#define WKPU_WRER_ADDRESS (TEST_WKPU_BASE + 0x1cU)
#define WAKE_MSCR_ADDRESS (DT_REG_ADDR_BY_NAME(DT_GPIO_CTLR(DT_PATH(zephyr_user), wake_gpios), \
					     mscr) + sizeof(uint32_t) * wake.pin)

static void arm_rtc_alarm(void)
{
	struct counter_alarm_cfg alarm = {
		.callback = rtc_alarm_callback,
		.ticks = counter_us_to_ticks(rtc, 3000000U),
	};

	zassert_ok(counter_set_channel_alarm(rtc, RTC_ALARM_CHANNEL, &alarm));
}

ZTEST(wkpu_nxp, test_wuc_retains_status_after_irq)
{
	zassert_true(device_is_ready(rtc_wuc.dev));
	zassert_ok(wkpu_nxp_s32_set_callback(wkpu, WKPU_RTC_TIMEOUT_SOURCE,
					   WKPU_RTC_TIMEOUT_SOURCE, wkpu_callback, NULL));
	zassert_ok(wuc_enable_wakeup_source_dt(&rtc_wuc));
	wkpu_nxp_s32_enable_interrupt(wkpu, WKPU_RTC_TIMEOUT_SOURCE,
				      WKPU_NXP_S32_RISING_EDGE);
	arm_rtc_alarm();
	zassert_ok(k_sem_take(&wkpu_sem, K_SECONDS(10)));
	zassert_equal(fired_source, WKPU_RTC_TIMEOUT_SOURCE);
	zassert_equal(wuc_check_wakeup_source_triggered_dt(&rtc_wuc), 1);
	zassert_ok(wuc_clear_wakeup_source_triggered_dt(&rtc_wuc));
	zassert_equal(wuc_check_wakeup_source_triggered_dt(&rtc_wuc), 0);
}

ZTEST(wkpu_nxp, test_wuc_without_active_irq)
{
	bool triggered;

	zassert_true(device_is_ready(rtc_wuc.dev));
	zassert_ok(wuc_enable_wakeup_source_dt(&rtc_wuc));
	arm_rtc_alarm();
	/* Keep the originating peripheral's status until WUC has sampled it. */
	irq_disable(DT_IRQN(DT_NODELABEL(rtc)));
	triggered = WAIT_FOR(wuc_check_wakeup_source_triggered_dt(&rtc_wuc) == 1,
			     5000000U, k_usleep(1000));
	irq_enable(DT_IRQN(DT_NODELABEL(rtc)));

	zassert_true(triggered, "RTC event was not visible with the WKPU IRQ disabled");
	zassert_equal(wkpu_nxp_s32_get_pending(wkpu), 0U);
	zassert_equal(wuc_check_wakeup_source_triggered_dt(&rtc_wuc), 1);
	zassert_ok(wuc_clear_wakeup_source_triggered_dt(&rtc_wuc));
	zassert_equal(wuc_check_wakeup_source_triggered_dt(&rtc_wuc), 0);
}

ZTEST(wkpu_nxp, test_counter_wakeup_lifecycle)
{
	if (IS_ENABLED(CONFIG_PM_DEVICE)) {
		zassert_true(pm_device_wakeup_enable(rtc, false));
		arm_rtc_alarm();
		zexpect_equal(sys_read32(WKPU_WRER_ADDRESS) & BIT(1), 0U,
			      "Disabled wake-up policy armed the RTC route");
		zassert_ok(counter_cancel_channel_alarm(rtc, RTC_ALARM_CHANNEL));
		zassert_true(pm_device_wakeup_enable(rtc, true));
	}

	arm_rtc_alarm();
	zexpect_equal(sys_read32(WKPU_WRER_ADDRESS) & BIT(1), BIT(1));
	zexpect_equal(sys_read32(WKPU_IRER_ADDRESS) & BIT(1), 0U,
		      "Counter wake-up must not enable an ordinary WKPU IRQ");
	zassert_ok(counter_stop(rtc));
	zexpect_equal(sys_read32(WKPU_WRER_ADDRESS) & BIT(1), 0U);
	zassert_ok(counter_start(rtc));
	zexpect_equal(sys_read32(WKPU_WRER_ADDRESS) & BIT(1), BIT(1));
	zassert_ok(counter_cancel_channel_alarm(rtc, RTC_ALARM_CHANNEL));
	zexpect_equal(sys_read32(WKPU_WRER_ADDRESS) & BIT(1), 0U);

	struct counter_alarm_cfg alarm = {
		.callback = rtc_alarm_callback,
		.ticks = counter_us_to_ticks(rtc, 3000000U),
	};

	zassert_ok(counter_set_channel_alarm(rtc, 1U, &alarm));
	zexpect_equal(sys_read32(WKPU_WRER_ADDRESS) & (BIT(0) | BIT(1)), BIT(0),
		      "API timeout must use source 0, not RTC timeout source 1");
	zassert_ok(counter_cancel_channel_alarm(rtc, 1U));
	zexpect_equal(sys_read32(WKPU_WRER_ADDRESS) & (BIT(0) | BIT(1)), 0U);

	k_sem_reset(&rtc_sem);
	arm_rtc_alarm();
	zassert_ok(k_sem_take(&rtc_sem, K_SECONDS(10)));
	zexpect_equal(sys_read32(WKPU_WRER_ADDRESS) & BIT(1), 0U,
		      "One-shot expiry left the wake route armed");
	zexpect_equal(wuc_check_wakeup_source_triggered_dt(&rtc_wuc), 1,
		      "RTC ISR lost wake status before clearing the peripheral flag");
}

ZTEST(wkpu_nxp, test_api_alarm_after_restart)
{
	struct counter_alarm_cfg alarm = {
		.callback = rtc_alarm_callback,
		.ticks = counter_us_to_ticks(rtc, 3000000U),
	};

	if (IS_ENABLED(CONFIG_PM_DEVICE)) {
		zassert_true(pm_device_wakeup_enable(rtc, true));
	}
	zassert_ok(counter_stop(rtc));
	zassert_ok(counter_start(rtc));
	zassert_ok(counter_set_channel_alarm(rtc, 1U, &alarm));
	zassert_ok(counter_stop(rtc));
	zexpect_equal(sys_read32(WKPU_WRER_ADDRESS) & BIT(0), 0U);
	zassert_ok(counter_start(rtc));
	zexpect_equal(sys_read32(WKPU_WRER_ADDRESS) & BIT(0), BIT(0));
	zassert_ok(k_sem_take(&rtc_sem, K_SECONDS(5)),
		   "API alarm did not fire after counter restart");
	zexpect_equal(sys_read32(WKPU_WRER_ADDRESS) & BIT(0), 0U);
	zexpect_equal(wuc_check_wakeup_source_triggered_dt(&api_wuc), 1);
}

static void check_alarm_after_synchronized_restart(uint8_t channel)
{
	RTC_Type *base = (RTC_Type *)DT_REG_ADDR(DT_NODELABEL(rtc));
	struct counter_alarm_cfg alarm = {
		.callback = rtc_alarm_callback,
		.ticks = counter_us_to_ticks(rtc, 8000000U),
	};
	const struct wuc_dt_spec *source = channel == RTC_ALARM_CHANNEL ? &rtc_wuc : &api_wuc;
	uint32_t wake_bit = channel == RTC_ALARM_CHANNEL ? BIT(1) : BIT(0);
	uint32_t invalid = channel == RTC_ALARM_CHANNEL ? kRTC_InvalidRTCFlag : kRTC_InvalidAPIFlag;
	bool synchronized;

	if (IS_ENABLED(CONFIG_PM_DEVICE)) {
		zassert_true(pm_device_wakeup_enable(rtc, true));
	}
	zassert_ok(counter_stop(rtc));
	zassert_ok(counter_start(rtc));
	zassert_ok(counter_set_channel_alarm(rtc, channel, &alarm));
	synchronized = WAIT_FOR((RTC_GetStatusFlags(base) & invalid) == 0U &&
				 RTC_GetCountValue(base) >= 2U, 5000000U, k_usleep(1000));
	zassert_true(synchronized, "Alarm compare did not synchronize");
	zassert_equal(k_sem_take(&rtc_sem, K_NO_WAIT), -EBUSY);
	zassert_ok(counter_start(rtc));
	zexpect_equal(RTC_GetStatusFlags(base) & invalid, 0U,
		      "Repeated start rewrote a running compare");
	zassert_ok(counter_stop(rtc));
	zexpect_equal(sys_read32(WKPU_WRER_ADDRESS) & wake_bit, 0U);
	k_sleep(K_SECONDS(2));
	zassert_ok(counter_start(rtc));
	zexpect_equal(sys_read32(WKPU_WRER_ADDRESS) & wake_bit, wake_bit);
	zassert_ok(k_sem_take(&rtc_sem, K_SECONDS(12)),
		   "Synchronized channel %u alarm did not fire after restart", channel);
	zexpect_equal(sys_read32(WKPU_WRER_ADDRESS) & wake_bit, 0U);
	zexpect_equal(wuc_check_wakeup_source_triggered_dt(source), 1);
}

ZTEST(wkpu_nxp, test_api_alarm_after_synchronized_restart)
{
	check_alarm_after_synchronized_restart(1U);
}

ZTEST(wkpu_nxp, test_rtc_alarm_after_synchronized_restart)
{
	check_alarm_after_synchronized_restart(RTC_ALARM_CHANNEL);
}

ZTEST(wkpu_nxp, test_start_preserves_software_pending_alarm)
{
	RTC_Type *base = (RTC_Type *)DT_REG_ADDR(DT_NODELABEL(rtc));
	struct counter_alarm_cfg alarm = {
		.callback = rtc_alarm_callback,
		.ticks = 1U,
	};

	if (IS_ENABLED(CONFIG_PM_DEVICE)) {
		zassert_true(pm_device_wakeup_enable(rtc, true));
	}
	zassert_ok(counter_stop(rtc));
	unsigned int key = irq_lock();
	int alarm_result = counter_set_channel_alarm(rtc, 1U, &alarm);
	int start_result = counter_start(rtc);
	uint32_t control = base->RTCC;
	uint32_t wake_enable = sys_read32(WKPU_WRER_ADDRESS);

	irq_unlock(key);
	zassert_ok(alarm_result);
	zassert_ok(start_result);
	zexpect_equal(control & RTC_RTCC_APIEN_MASK, 0U,
		      "Software-pending alarm enabled the hardware API");
	zexpect_equal(wake_enable & BIT(0), 0U,
		      "Software-pending alarm armed the hardware wake route");
	zassert_ok(k_sem_take(&rtc_sem, K_SECONDS(1)));
}

struct rtc_rearm_context {
	struct counter_alarm_cfg alarm;
	struct k_sem done;
	int cancel_result;
	int rearm_result;
};

static void rtc_rearm_callback(const struct device *dev, uint8_t chan_id,
			      uint32_t ticks, void *user_data)
{
	struct rtc_rearm_context *context = user_data;

	ARG_UNUSED(chan_id);
	ARG_UNUSED(ticks);
	context->cancel_result = counter_cancel_channel_alarm(dev, 1U);
	context->rearm_result = counter_set_channel_alarm(dev, 1U, &context->alarm);
	k_sem_give(&context->done);
}

ZTEST(wkpu_nxp, test_callback_rearms_other_pending_channel)
{
	RTC_Type *base = (RTC_Type *)DT_REG_ADDR(DT_NODELABEL(rtc));
	struct rtc_rearm_context context = {
		.alarm = {
			.callback = rtc_alarm_callback,
			.ticks = counter_us_to_ticks(rtc, 3000000U),
		},
	};
	struct counter_alarm_cfg alarm = {
		.callback = rtc_rearm_callback,
		.user_data = &context,
		.flags = COUNTER_ALARM_CFG_ABSOLUTE,
	};
	uint32_t flags = kRTC_RTCInterruptFlag | kRTC_APIInterruptFlag;
	bool matched;

	if (IS_ENABLED(CONFIG_PM_DEVICE)) {
		zassert_true(pm_device_wakeup_enable(rtc, true));
	}
	zassert_ok(k_sem_init(&context.done, 0, 1));
	zassert_ok(counter_get_value(rtc, &alarm.ticks));
	alarm.ticks += counter_us_to_ticks(rtc, 3000000U);
	zassert_ok(counter_set_channel_alarm(rtc, RTC_ALARM_CHANNEL, &alarm));
	alarm.callback = rtc_alarm_callback;
	alarm.user_data = NULL;
	zassert_ok(counter_set_channel_alarm(rtc, 1U, &alarm));
	irq_disable(DT_IRQN(DT_NODELABEL(rtc)));
	/* Accumulate both matches before the first callback cancels and re-arms channel 1. */
	matched = WAIT_FOR((RTC_GetInterruptFlags(base) & flags) == flags,
			   10000000U, k_usleep(1000));
	irq_enable(DT_IRQN(DT_NODELABEL(rtc)));
	zassert_true(matched, "Both alarm flags were not pending");
	zassert_ok(k_sem_take(&context.done, K_SECONDS(1)));
	zassert_ok(context.cancel_result);
	zassert_ok(context.rearm_result);
	zexpect_equal(sys_read32(WKPU_WRER_ADDRESS) & BIT(0), BIT(0),
		      "Stale channel 1 status disarmed the new alarm's wake route");
	zexpect_equal(k_sem_take(&rtc_sem, K_MSEC(100)), -EAGAIN,
		      "The new channel 1 alarm expired before its compare");
	zassert_ok(k_sem_take(&rtc_sem, K_SECONDS(15)),
		   "The new channel 1 alarm did not fire at its compare");
	zexpect_equal(sys_read32(WKPU_WRER_ADDRESS) & BIT(0), 0U);
}

ZTEST(wkpu_nxp, test_eirq_disable_with_dt_wakeup_flag)
{
	const struct gpio_dt_spec eirq_wake =
		GPIO_DT_SPEC_GET(DT_PATH(zephyr_user), eirq_gpios);
	uintptr_t direr = DT_REG_ADDR(DT_NODELABEL(eirq0)) + 0x8U;
	uint32_t enabled;
	int ret;

	zassert_true(gpio_is_ready_dt(&eirq_wake));
	zassert_ok(gpio_pin_configure_dt(&eirq_wake, GPIO_INPUT));
	zassert_equal(gpio_pin_interrupt_configure_dt(&eirq_wake, GPIO_INT_EDGE_TO_ACTIVE),
		      -ENOTSUP);
	zassert_ok(gpio_pin_interrupt_configure(eirq_wake.port, eirq_wake.pin,
					      GPIO_INT_EDGE_TO_ACTIVE));
	zexpect_equal(sys_read32(direr) & BIT(13), BIT(13));
	ret = gpio_pin_interrupt_configure_dt(&eirq_wake, GPIO_INT_DISABLE);
	enabled = sys_read32(direr) & BIT(13);
	zassert_ok(gpio_pin_interrupt_configure(eirq_wake.port, eirq_wake.pin,
					      GPIO_INT_DISABLE));
	zexpect_ok(ret, "DT wake-up flag blocked EIRQ disable");
	zexpect_equal(enabled, 0U, "EIRQ remained enabled");
	zexpect_ok(gpio_pin_interrupt_configure_dt(&eirq_wake, GPIO_INT_DISABLE));
}

ZTEST(wkpu_nxp, test_gpio_wakeup_pad_keeping)
{
	uint32_t saved = sys_read32(WAKE_MSCR_ADDRESS);

	zassert_true(gpio_is_ready_dt(&wake));
	for (uint32_t pke = 0U; pke <= SIUL2_MSCR_PKE_MASK; pke += SIUL2_MSCR_PKE_MASK) {
		sys_write32((saved & ~SIUL2_MSCR_PKE_MASK) | pke, WAKE_MSCR_ADDRESS);
		zexpect_ok(gpio_pin_configure_dt(&wake, GPIO_INPUT));
		for (uint8_t repeat = 0U; repeat < 2U; repeat++) {
			zexpect_ok(gpio_pin_interrupt_configure_dt(
				&wake, GPIO_INT_EDGE_TO_ACTIVE | GPIO_INT_WAKEUP));
			zexpect_equal(sys_read32(WAKE_MSCR_ADDRESS) & SIUL2_MSCR_PKE_MASK, 0U);
			zexpect_equal(sys_read32(WKPU_WRER_ADDRESS) & BIT(30), BIT(30));
		}
		zexpect_ok(gpio_pin_interrupt_configure_dt(&wake, GPIO_INT_EDGE_TO_ACTIVE));
		zexpect_equal(sys_read32(WAKE_MSCR_ADDRESS) & SIUL2_MSCR_PKE_MASK, pke);
		zexpect_equal(sys_read32(WKPU_WRER_ADDRESS) & BIT(30), 0U);

		zexpect_ok(gpio_pin_interrupt_configure_dt(
			&wake, GPIO_INT_EDGE_TO_ACTIVE | GPIO_INT_WAKEUP));
		zexpect_ok(gpio_pin_interrupt_configure_dt(
			&wake, GPIO_INT_EDGE_TO_INACTIVE | GPIO_INT_WAKEUP));
		zexpect_ok(gpio_pin_interrupt_configure_dt(&wake, GPIO_INT_DISABLE));
		zexpect_equal(sys_read32(WAKE_MSCR_ADDRESS) & SIUL2_MSCR_PKE_MASK, pke);
		zexpect_equal(sys_read32(WKPU_WRER_ADDRESS) & BIT(30), 0U);
	}
	sys_write32(saved, WAKE_MSCR_ADDRESS);
}

ZTEST(wkpu_nxp, test_gpio_reconfigure_disarms_wakeup)
{
	uint32_t saved = sys_read32(WAKE_MSCR_ADDRESS);

	zassert_true(gpio_is_ready_dt(&wake));
	sys_write32(saved | SIUL2_MSCR_PKE_MASK, WAKE_MSCR_ADDRESS);
	zexpect_ok(gpio_pin_configure_dt(&wake, GPIO_INPUT));
	zexpect_ok(gpio_pin_interrupt_configure_dt(
		&wake, GPIO_INT_EDGE_TO_ACTIVE | GPIO_INT_WAKEUP));
	zexpect_ok(gpio_pin_configure(wake.port, wake.pin, GPIO_INPUT | GPIO_PULL_UP));
	zexpect_equal(sys_read32(WAKE_MSCR_ADDRESS) & SIUL2_MSCR_PKE_MASK,
		      SIUL2_MSCR_PKE_MASK);
	zexpect_equal(sys_read32(WKPU_WRER_ADDRESS) & BIT(30), 0U);
	zexpect_ok(gpio_pin_configure_dt(&wake, GPIO_INPUT));
	zexpect_ok(gpio_pin_interrupt_configure_dt(&wake, GPIO_INT_DISABLE));
	sys_write32(saved, WAKE_MSCR_ADDRESS);
}

ZTEST(wkpu_nxp, test_gpio_wuc_conflict_preserves_configuration)
{
	const struct wuc_dt_spec rising = {
		.dev = DEVICE_DT_GET(DT_NODELABEL(wkpu_wuc)),
		.id = NXP_S32_WKPU_SOURCE(30U, NXP_S32_WKPU_EDGE_RISING),
	};
	uint32_t saved = sys_read32(WAKE_MSCR_ADDRESS);

	zassert_ok(gpio_pin_configure_dt(&wake, GPIO_INPUT));
	sys_write32(saved | SIUL2_MSCR_PKE_MASK, WAKE_MSCR_ADDRESS);
	zassert_ok(wuc_enable_wakeup_source_dt(&rising));
	zexpect_equal(gpio_pin_interrupt_configure_dt(
		&wake, GPIO_INT_EDGE_TO_ACTIVE | GPIO_INT_WAKEUP), -EBUSY);
	zexpect_equal(sys_read32(WAKE_MSCR_ADDRESS) & SIUL2_MSCR_PKE_MASK,
		      SIUL2_MSCR_PKE_MASK);
	zexpect_equal(sys_read32(WKPU_WRER_ADDRESS) & BIT(30), BIT(30));
	zexpect_equal(sys_read32(WKPU_IRER_ADDRESS) & BIT(30), 0U);
	zassert_ok(wuc_disable_wakeup_source_dt(&rising));
	zexpect_ok(gpio_pin_interrupt_configure_dt(
		&wake, GPIO_INT_EDGE_TO_ACTIVE | GPIO_INT_WAKEUP));
	zexpect_ok(gpio_pin_interrupt_configure_dt(&wake, GPIO_INT_DISABLE));
	sys_write32(saved, WAKE_MSCR_ADDRESS);
}
#endif

static void before(void *fixture)
{
	ARG_UNUSED(fixture);
	zassert_true(device_is_ready(wkpu));
	zassert_true(device_is_ready(rtc));
	k_sem_reset(&wkpu_sem);
	k_sem_reset(&rtc_sem);
	fired_source = 0xffU;
}

static void after(void *fixture)
{
	ARG_UNUSED(fixture);
	irq_enable(DT_IRQN(DT_NODELABEL(rtc)));
	wkpu_nxp_s32_disable_interrupt(wkpu, WKPU_RTC_TIMEOUT_SOURCE);
	wkpu_nxp_s32_unset_callback(wkpu, WKPU_RTC_TIMEOUT_SOURCE);
	zassert_ok(counter_cancel_channel_alarm(rtc, RTC_ALARM_CHANNEL));
	zassert_ok(counter_cancel_channel_alarm(rtc, 1U));
#if defined(CONFIG_WUC_NXP_S32_WKPU)
	zassert_ok(gpio_pin_interrupt_configure_dt(&wake, GPIO_INT_DISABLE));
	zassert_ok(wuc_disable_wakeup_source_dt(&rtc_wuc));
	zassert_ok(wuc_clear_wakeup_source_triggered_dt(&rtc_wuc));
	zassert_ok(wuc_disable_wakeup_source_dt(&api_wuc));
	zassert_ok(wuc_clear_wakeup_source_triggered_dt(&api_wuc));
	if (IS_ENABLED(CONFIG_PM_DEVICE)) {
		zassert_true(pm_device_wakeup_enable(rtc, false));
	}
#endif
	zassert_ok(counter_stop(rtc));
	zassert_ok(counter_start(rtc));
}

ZTEST_SUITE(wkpu_nxp, NULL, NULL, before, after, NULL);

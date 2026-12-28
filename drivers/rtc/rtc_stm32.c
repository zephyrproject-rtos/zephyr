/*
 * Copyright (c) 2023 Prevas A/S
 * Copyright (c) 2023 Syslinbit
 * Copyright (c) 2024 STMicroelectronics
 * Copyright (c) 2025 Alexander Kozhinov <ak.alexander.kozhinov@gmail.com>
 * Copyright (c) 2026 Anders Frandsen <anfran@anfran.dk>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 */

#define DT_DRV_COMPAT st_stm32_rtc

#include <errno.h>
#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/init.h>
#include <zephyr/devicetree.h>
#include <zephyr/spinlock.h>
#include <zephyr/drivers/rtc.h>
#include <zephyr/drivers/clock_control/stm32_clock_control.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/sys/util.h>
#include <soc.h>
#include <stm32_bitops.h>
#include <stm32_ll_cortex.h>
#include <stm32_ll_pwr.h>
#include <stm32_ll_rcc.h>
#include <stm32_ll_rtc.h>
#ifdef CONFIG_RTC_ALARM
#include <zephyr/drivers/interrupt_controller/intc_exti_stm32.h>
#endif /* CONFIG_RTC_ALARM */

#include <zephyr/logging/log.h>
#ifdef CONFIG_RTC_ALARM
#include <zephyr/irq.h>
#endif /* CONFIG_RTC_ALARM */

#include <stm32_backup_domain.h>
#include <stm32_hsem.h>

#include <stdbool.h>
#include "rtc_utils.h"

#include "rtc_stm32.h"

LOG_MODULE_REGISTER(rtc_stm32, CONFIG_RTC_LOG_LEVEL);

#if (defined(CONFIG_SOC_SERIES_STM32L1X) && !defined(RTC_SUBSECOND_SUPPORT)) \
	|| defined(CONFIG_SOC_SERIES_STM32F2X)
/* subsecond counting is not supported by some STM32L1x MCUs (Cat.1) & by STM32F2x SoC series */
#define HW_SUBSECOND_SUPPORT 0
#else
#define HW_SUBSECOND_SUPPORT 1
#endif

#ifdef CONFIG_STM32_HAL2
#define STM32_RTC_LL_HOURFORMAT_24H		LL_RTC_HOUR_FORMAT_24HOUR
#define STM32_RTC_LL_HOURFORMAT_AMPM		LL_RTC_HOUR_FORMAT_AMPM
#define STM32_RTC_LL_RTC_TIME_FORMAT_AM_OR_24	LL_RTC_TIME_FORMAT_AM_24H
#define STM32_RTC_LL_GET_WEEKDAY		LL_RTC_GET_WEEKDAY
#define STM32_RTC_LL_GET_MINUTE			LL_RTC_GET_MINUTE
#define STM32_RTC_LL_GET_SECOND			LL_RTC_GET_SECOND
#define STM32_RTC_LL_GET_MONTH			LL_RTC_GET_MONTH
#define STM32_RTC_LL_GET_YEAR			LL_RTC_GET_YEAR
#define STM32_RTC_LL_GET_HOUR			LL_RTC_GET_HOUR
#define STM32_RTC_LL_GET_DAY			LL_RTC_GET_DAY
#define STM32_RTC_EnableBypassShadowReg		LL_RTC_EnableBypassShadowReg
#define STM32_RTC_DisableBypassShadowReg	LL_RTC_DisableBypassShadowReg

/* On HAL2 this macro skips the RTC instance as the first argument,
 * only the potential following arguments are passed.
 */
#define STM32_ARG(dev, ...)	__VA_ARGS__
#else /* CONFIG_STM32_HAL2 */
#define STM32_RTC_LL_HOURFORMAT_24H		LL_RTC_HOURFORMAT_24HOUR
#define STM32_RTC_LL_HOURFORMAT_AMPM		LL_RTC_HOURFORMAT_AMPM
#define STM32_RTC_LL_RTC_TIME_FORMAT_AM_OR_24	LL_RTC_TIME_FORMAT_AM_OR_24
#define STM32_RTC_LL_GET_WEEKDAY		__LL_RTC_GET_WEEKDAY
#define STM32_RTC_LL_GET_MINUTE			__LL_RTC_GET_MINUTE
#define STM32_RTC_LL_GET_SECOND			__LL_RTC_GET_SECOND
#define STM32_RTC_LL_GET_MONTH			__LL_RTC_GET_MONTH
#define STM32_RTC_LL_GET_YEAR			__LL_RTC_GET_YEAR
#define STM32_RTC_LL_GET_HOUR			__LL_RTC_GET_HOUR
#define STM32_RTC_LL_GET_DAY			__LL_RTC_GET_DAY
#define STM32_RTC_EnableBypassShadowReg		LL_RTC_EnableShadowRegBypass
#define STM32_RTC_DisableBypassShadowReg	LL_RTC_DisableShadowRegBypass

/* On HAL1 this macro adds the RTC instance as the first argument,
 * with or without a comma depending on number of arguments.
 */
#define STM32_ARG(dev, ...)	COND_CODE_1(IS_EMPTY(__VA_ARGS__), (dev), (dev, __VA_ARGS__))
#endif /* CONFIG_STM32_HAL2 */

/* RTC start time: 1st, Jan, 2000 */
#define RTC_YEAR_REF 2000
/* struct tm start time:   1st, Jan, 1900 */
#define TM_YEAR_REF 1900

/* Convert part per billion calibration value to a number of clock pulses added or removed each
 * 2^20 clock cycles so it is suitable for the CALR register fields
 *
 * nb_pulses = ppb * 2^20 / 10^9 = ppb * 2^11 / 5^9 = ppb * 2048 / 1953125
 */
#define PPB_TO_NB_PULSES(ppb) DIV_ROUND_CLOSEST((ppb) * 2048, 1953125)

/* Convert CALR register value (number of clock pulses added or removed each 2^20 clock cycles)
 * to part ber billion calibration value
 *
 * ppb = nb_pulses * 10^9 / 2^20 = nb_pulses * 5^9 / 2^11 = nb_pulses * 1953125 / 2048
 */
#define NB_PULSES_TO_PPB(pulses) DIV_ROUND_CLOSEST((pulses) * 1953125, 2048)

/* CALP field can only be 512 or 0 as in reality CALP is a single bit field representing 512 pulses
 * added every 2^20 clock cycles
 */
#define MAX_CALP (512)
#define MAX_CALM (511)

#define MAX_PPB NB_PULSES_TO_PPB(MAX_CALP)
#define MIN_PPB -NB_PULSES_TO_PPB(MAX_CALM)

/* Timeout in microseconds used to wait for flags */
#define RTC_TIMEOUT 1000

#ifdef CONFIG_SOC_SERIES_STM32WL3X
/*
 * Timeout in microseconds used to wait for the calendar to resynchronize.
 * The calendar resynchronizes in one to two RTCCLK cycles, but the first
 * synchronization after reset also waits out the slow clock settling,
 * measured at 35 to 40 ms on the NUCLEO-WL33CC1 with its 32.768 kHz LSE.
 */
#define RTC_SYNC_TIMEOUT 100000
#endif /* CONFIG_SOC_SERIES_STM32WL3X */

#ifdef STM32_RTC_ALARM_ENABLED
#define RTC_STM32_ALARMS_COUNT	DT_INST_PROP(0, alarms_count)

#define RTC_STM32_ALRM_A	0U
#define RTC_STM32_ALRM_B	1U

/* Zephyr mask supported by RTC device, values from RTC_ALARM_TIME_MASK */
#define RTC_STM32_SUPPORTED_ALARM_FIELDS				\
	(RTC_ALARM_TIME_MASK_SECOND | RTC_ALARM_TIME_MASK_MINUTE	\
	| RTC_ALARM_TIME_MASK_HOUR | RTC_ALARM_TIME_MASK_WEEKDAY	\
	| RTC_ALARM_TIME_MASK_MONTHDAY)

#define RTC_STM32_EXTI_LINE_NUM	DT_INST_PROP_OR(0, alrm_exti_line, 0)

#endif /* STM32_RTC_ALARM_ENABLED */

struct rtc_stm32_config {
	uint32_t async_prescaler;
	uint32_t sync_prescaler;
	const struct stm32_pclken *pclken;
#if DT_INST_NODE_HAS_PROP(0, calib_out_freq)
	uint32_t cal_out_freq;
#endif
#if DT_INST_CLOCKS_CELL_BY_IDX(0, 1, bus) == STM32_SRC_HSE
	uint32_t hse_prescaler;
#endif
};

#ifdef STM32_RTC_ALARM_ENABLED
struct rtc_stm32_alrm {
	rtc_alarm_callback user_callback;
	void *user_data;
	bool is_pending;
};
#endif /* STM32_RTC_ALARM_ENABLED */

struct rtc_stm32_data {
	struct k_spinlock lock;
#ifdef STM32_RTC_ALARM_ENABLED
	struct rtc_stm32_alrm rtc_alrm_a;
	struct rtc_stm32_alrm rtc_alrm_b;
#endif /* STM32_RTC_ALARM_ENABLED */
};

#ifdef STM32_RTC_ALARM_ENABLED

static inline void exti_enable_rtc_alarm_it(uint32_t line_num)
{
#if defined(CONFIG_SOC_SERIES_STM32U3X) || defined(CONFIG_SOC_SERIES_STM32U5X) || \
	defined(CONFIG_SOC_SERIES_STM32WBAX) || defined(CONFIG_SOC_SERIES_STM32WL3X)
	/* in STM32U3, STM32U5 & STM32WBAX series, RTC Alarm event is not routed to EXTI.
	 * The STM32WL3 series has no EXTI, and its SYSCFG external interrupt
	 * controller has no RTC alarm input.
	 */
#else
	int ret;

	ret = stm32_exti_enable(line_num, STM32_EXTI_TRIG_RISING, STM32_EXTI_MODE_IT);
	if (ret != 0) {
		LOG_ERR("Failed to enable EXTI line number %d (error %d)", line_num, ret);
	}
#endif
}

static inline void exti_clear_rtc_alarm_flag(uint32_t line_num)
{
#if defined(CONFIG_SOC_SERIES_STM32U3X) || defined(CONFIG_SOC_SERIES_STM32U5X) || \
	defined(CONFIG_SOC_SERIES_STM32WBAX) || defined(CONFIG_SOC_SERIES_STM32WL3X)
	/* in STM32U3, STM32U5 & STM32WBAX series, RTC Alarm (EXTI event) is not routed to EXTI.
	 * The STM32WL3 series has no EXTI, and its SYSCFG external interrupt
	 * controller has no RTC alarm input.
	 */
#else
	if (stm32_exti_is_pending(line_num)) {
		stm32_exti_clear_pending(line_num);
	}
#endif
}

#endif /* STM32_RTC_ALARM_ENABLED */

#ifdef CONFIG_SOC_SERIES_STM32WL3X
/*
 * Clear BYPSHAD and wait for RSF to rise to avoid the silicon errata
 * ES0612 Rev 8 2.9.2:
 * "Calendar initialization may fail in case of consecutive INIT mode entry"
 *
 * The prescribed workaround is to "clear the BYPSHAD bit (if set) then wait
 * for RSF to rise, before entering the initialization mode again". It is done
 * here on entry rather than on exit so that it also covers calendar register
 * writes made between two initialization mode entries. BYPSHAD is restored in
 * rtc_stm32_exit_init_mode().
 */
static void rtc_stm32wl3_sync_shadow_regs(void)
{
	STM32_RTC_DisableBypassShadowReg(STM32_ARG(RTC));
	LL_RTC_ClearFlag_RS(STM32_ARG(RTC));

	if (!WAIT_FOR(LL_RTC_IsActiveFlag_RS(STM32_ARG(RTC)), RTC_SYNC_TIMEOUT, NULL)) {
		LOG_WRN("calendar resynchronization timed out");
	}
}
#endif /* CONFIG_SOC_SERIES_STM32WL3X */

static int rtc_stm32_enter_init_mode(void)
{
	int status = 0;

	/* Check if the Initialization mode is set */
	if (LL_RTC_IsActiveFlag_INIT(STM32_ARG(RTC)) == 0U) {
#ifdef CONFIG_SOC_SERIES_STM32WL3X
		rtc_stm32wl3_sync_shadow_regs();
#endif /* CONFIG_SOC_SERIES_STM32WL3X */
		/* Set the Initialization mode */
		LL_RTC_EnableInitMode(STM32_ARG(RTC));
		if (!WAIT_FOR(LL_RTC_IsActiveFlag_INIT(STM32_ARG(RTC)), RTC_TIMEOUT, NULL)) {
			status = -ETIMEDOUT;
		}
	}
	return status;
}

static void rtc_stm32_exit_init_mode(void)
{
	LL_RTC_DisableInitMode(STM32_ARG(RTC));

#ifdef CONFIG_SOC_SERIES_STM32WL3X
	STM32_RTC_EnableBypassShadowReg(STM32_ARG(RTC));
#endif /* CONFIG_SOC_SERIES_STM32WL3X */
}

static int rtc_stm32_configure(const struct device *dev)
{
	const struct rtc_stm32_config *cfg = dev->config;

	int err = 0;

	uint32_t hour_format     = LL_RTC_GetHourFormat(STM32_ARG(RTC));
	uint32_t sync_prescaler  = LL_RTC_GetSynchPrescaler(STM32_ARG(RTC));
	uint32_t async_prescaler = LL_RTC_GetAsynchPrescaler(STM32_ARG(RTC));

	LL_RTC_DisableWriteProtection(STM32_ARG(RTC));

	/* configuration process requires to stop the RTC counter so do it
	 * only if needed to avoid inducing time drift at each reset
	 */
	if ((hour_format != STM32_RTC_LL_HOURFORMAT_24H) ||
	    (sync_prescaler != cfg->sync_prescaler) ||
	    (async_prescaler != cfg->async_prescaler)) {
		err = rtc_stm32_enter_init_mode();

		if (err == 0) {
			LL_RTC_SetHourFormat(STM32_ARG(RTC, STM32_RTC_LL_HOURFORMAT_24H));
			LL_RTC_SetSynchPrescaler(STM32_ARG(RTC, cfg->sync_prescaler));
			LL_RTC_SetAsynchPrescaler(STM32_ARG(RTC, cfg->async_prescaler));
		}

		rtc_stm32_exit_init_mode();
	}

#if DT_INST_NODE_HAS_PROP(0, calib_out_freq)
	LL_RTC_CAL_SetOutputFreq(STM32_ARG(RTC, cfg->cal_out_freq));
#else
	LL_RTC_CAL_SetOutputFreq(STM32_ARG(RTC, LL_RTC_CALIB_OUTPUT_NONE));
#endif

#ifdef RTC_CR_BYPSHAD
	STM32_RTC_EnableBypassShadowReg(STM32_ARG(RTC));
#endif /* RTC_CR_BYPSHAD */

	LL_RTC_EnableWriteProtection(STM32_ARG(RTC));

	return err;
}

#ifdef STM32_RTC_ALARM_ENABLED
static void rtc_stm32_init_alarm(const struct rtc_time *timeptr, uint16_t id, uint16_t mask)
{
	uint32_t seconds = 0;
	uint32_t minutes = 0;
	uint32_t hours = 0;
	uint32_t day_weekday = LL_RTC_WEEKDAY_SUNDAY;
	uint32_t day_weekday_sel = RTC_STM32_ALRM_DATEWEEKDAYSEL_DATE;
	uint32_t ll_mask = RTC_STM32_ALRM_MASK_ALL;

	/*
	 * STM32 RTC Alarm LL mask should be set for all fields beyond the broadest one
	 * that's being matched with RTC calendar to trigger alarm periodically,
	 * the opposite of Zephyr RTC Alarm mask which is set for active fields.
	 */
	if (mask & RTC_ALARM_TIME_MASK_SECOND) {
		ll_mask &= ~RTC_STM32_ALRM_MASK_SECONDS;
		seconds = bin2bcd(timeptr->tm_sec);
	}

	if (mask & RTC_ALARM_TIME_MASK_MINUTE) {
		ll_mask &= ~RTC_STM32_ALRM_MASK_MINUTES;
		minutes = bin2bcd(timeptr->tm_min);
	}

	if (mask & RTC_ALARM_TIME_MASK_HOUR) {
		ll_mask &= ~RTC_STM32_ALRM_MASK_HOURS;
		hours = bin2bcd(timeptr->tm_hour);
	}

	if (mask & RTC_ALARM_TIME_MASK_WEEKDAY) {
		/* the Alarm Mask field compares with the day of the week */
		ll_mask &= ~RTC_STM32_ALRM_MASK_DATEWEEKDAY;
		day_weekday_sel = RTC_STM32_ALRM_DATEWEEKDAYSEL_WEEKDAY;

		if (timeptr->tm_wday == 0) {
			/* sunday (tm_wday = 0) is not represented by the same value in hardware */
			day_weekday = LL_RTC_WEEKDAY_SUNDAY;
		} else {
			/* all the other values are consistent with what is expected by hardware */
			day_weekday = bin2bcd(timeptr->tm_wday);
		}

	} else if (mask & RTC_ALARM_TIME_MASK_MONTHDAY) {
		/* the Alarm compares with the day number & ignores the day of the week */
		ll_mask &= ~RTC_STM32_ALRM_MASK_DATEWEEKDAY;
		day_weekday_sel = RTC_STM32_ALRM_DATEWEEKDAYSEL_DATE;
		day_weekday = bin2bcd(timeptr->tm_mday);
	}

	/* Disable the write protection for RTC registers */
	LL_RTC_DisableWriteProtection(STM32_ARG(RTC));

	if (id == RTC_STM32_ALRM_A) {
		if (day_weekday_sel == RTC_STM32_ALRM_DATEWEEKDAYSEL_DATE) {
			/* Set the date for ALARM */
			LL_RTC_ALMA_DisableWeekday(STM32_ARG(RTC));
			LL_RTC_ALMA_SetDay(STM32_ARG(RTC, day_weekday));
		} else {
			/* Set the week day for ALARM */
			LL_RTC_ALMA_EnableWeekday(STM32_ARG(RTC));
			LL_RTC_ALMA_SetWeekDay(STM32_ARG(RTC, day_weekday));
		}

		/* Configure the Alarm register */
		LL_RTC_ALMA_ConfigTime(STM32_ARG(RTC, STM32_RTC_LL_RTC_TIME_FORMAT_AM_OR_24,
						 hours, minutes, seconds));

		/* Set ALARM mask */
		LL_RTC_ALMA_SetMask(STM32_ARG(RTC, ll_mask));
#if HW_SUBSECOND_SUPPORT
		LL_RTC_ALMA_SetSubSecondMask(STM32_ARG(RTC, 0));
#endif
	}
#if RTC_STM32_ALARMS_COUNT > 1
	if (id == RTC_STM32_ALRM_B) {
		if (day_weekday_sel == RTC_STM32_ALRM_DATEWEEKDAYSEL_DATE) {
			/* Set the date for ALARM */
			LL_RTC_ALMB_DisableWeekday(STM32_ARG(RTC));
			LL_RTC_ALMB_SetDay(STM32_ARG(RTC, day_weekday));
		} else {
			/* Set the week day for ALARM */
			LL_RTC_ALMB_EnableWeekday(STM32_ARG(RTC));
			LL_RTC_ALMB_SetWeekDay(STM32_ARG(RTC, day_weekday));
		}

		/* Configure the Alarm register */
		LL_RTC_ALMB_ConfigTime(STM32_ARG(RTC, STM32_RTC_LL_RTC_TIME_FORMAT_AM_OR_24,
						 hours, minutes, seconds));

		/* Set ALARM mask */
		LL_RTC_ALMB_SetMask(STM32_ARG(RTC, ll_mask));
#if HW_SUBSECOND_SUPPORT
		LL_RTC_ALMB_SetSubSecondMask(STM32_ARG(RTC, 0));
#endif
	}
#endif /* RTC_STM32_ALARMS_COUNT > 1 */

	/* Enable the write protection for RTC registers */
	LL_RTC_EnableWriteProtection(STM32_ARG(RTC));
}

static inline void rtc_stm32_clear_alarm_flag(uint16_t id)
{
	if (id == RTC_STM32_ALRM_A) {
		LL_RTC_ClearFlag_ALRA(STM32_ARG(RTC));
		return;
	}
#if RTC_STM32_ALARMS_COUNT > 1
	if (id == RTC_STM32_ALRM_B) {
		LL_RTC_ClearFlag_ALRB(STM32_ARG(RTC));
	}
#endif /* RTC_STM32_ALARMS_COUNT > 1 */
}

static inline uint32_t rtc_stm32_is_active_alarm(uint16_t id)
{
	if (id == RTC_STM32_ALRM_A) {
		return LL_RTC_IsActiveFlag_ALRA(STM32_ARG(RTC));
	}
#if RTC_STM32_ALARMS_COUNT > 1
	if (id == RTC_STM32_ALRM_B) {
		return LL_RTC_IsActiveFlag_ALRB(STM32_ARG(RTC));
	}
#endif /* RTC_STM32_ALARMS_COUNT > 1 */

	return 0;
}

static inline void rtc_stm32_enable_interrupt_alarm(uint16_t id)
{
	if (id == RTC_STM32_ALRM_A) {
		LL_RTC_EnableIT_ALRA(STM32_ARG(RTC));
		return;
	}
#if RTC_STM32_ALARMS_COUNT > 1
	if (id == RTC_STM32_ALRM_B) {
		LL_RTC_EnableIT_ALRB(STM32_ARG(RTC));
	}
#endif /* RTC_STM32_ALARMS_COUNT > 1 */
}

static inline void rtc_stm32_disable_interrupt_alarm(uint16_t id)
{
	if (id == RTC_STM32_ALRM_A) {
		LL_RTC_DisableIT_ALRA(STM32_ARG(RTC));
		return;
	}
#if RTC_STM32_ALARMS_COUNT > 1
	if (id == RTC_STM32_ALRM_B) {
		LL_RTC_DisableIT_ALRB(STM32_ARG(RTC));
	}
#endif /* RTC_STM32_ALARMS_COUNT > 1 */
}

static inline void rtc_stm32_enable_alarm(uint16_t id)
{
	if (id == RTC_STM32_ALRM_A) {
		LL_RTC_ALMA_Enable(STM32_ARG(RTC));
		return;
	}
#if RTC_STM32_ALARMS_COUNT > 1
	if (id == RTC_STM32_ALRM_B) {
		LL_RTC_ALMB_Enable(STM32_ARG(RTC));
	}
#endif /* RTC_STM32_ALARMS_COUNT > 1 */
}

static inline void rtc_stm32_disable_alarm(uint16_t id)
{
	if (id == RTC_STM32_ALRM_A) {
		LL_RTC_ALMA_Disable(STM32_ARG(RTC));
		return;
	}
#if RTC_STM32_ALARMS_COUNT > 1
	if (id == RTC_STM32_ALRM_B) {
		LL_RTC_ALMB_Disable(STM32_ARG(RTC));
	}
#endif /* RTC_STM32_ALARMS_COUNT > 1 */
}

static void rtc_stm32_isr(const struct device *dev)
{
	struct rtc_stm32_data *data = dev->data;
	struct rtc_stm32_alrm *p_rtc_alrm;
	int id = 0;

	for (id = 0; id < RTC_STM32_ALARMS_COUNT; id++) {
		if (rtc_stm32_is_active_alarm((uint16_t)id) != 0) {
			stm32_backup_domain_enable_access();
			LL_RTC_DisableWriteProtection(STM32_ARG(RTC));
			rtc_stm32_clear_alarm_flag((uint16_t)id);
			LL_RTC_EnableWriteProtection(STM32_ARG(RTC));
			stm32_backup_domain_disable_access();

			if (id == RTC_STM32_ALRM_A) {
				p_rtc_alrm = &(data->rtc_alrm_a);
			} else {
				p_rtc_alrm = &(data->rtc_alrm_b);
			}

			p_rtc_alrm->is_pending = true;

			if (p_rtc_alrm->user_callback != NULL) {
				p_rtc_alrm->user_callback(dev, (uint16_t)id, p_rtc_alrm->user_data);
			}
		}
	}

	exti_clear_rtc_alarm_flag(RTC_STM32_EXTI_LINE_NUM);
}

static void rtc_stm32_irq_config(const struct device *dev)
{
	IRQ_CONNECT(DT_INST_IRQN(0),
		    DT_INST_IRQ(0, priority),
		    rtc_stm32_isr, DEVICE_DT_INST_GET(0), 0);
	irq_enable(DT_INST_IRQN(0));
}
#endif /* STM32_RTC_ALARM_ENABLED */

static int rtc_stm32_init(const struct device *dev)
{
	const struct device *const clk = DEVICE_DT_GET(STM32_CLOCK_CONTROL_NODE);
	const struct rtc_stm32_config *cfg = dev->config;
	__maybe_unused struct rtc_stm32_data *data = dev->data;

	int err = 0;

	stm32_backup_domain_enable_access();

	/* Enable RTC bus clock */
	if (clock_control_on(clk, (clock_control_subsys_t)&cfg->pclken[0]) != 0) {
		stm32_backup_domain_disable_access();
		LOG_ERR("clock op failed\n");
		return -EIO;
	}

#if defined(CONFIG_SOC_SERIES_STM32WB0X) || defined(CONFIG_SOC_SERIES_STM32WL3X)
	/**
	 * The STM32WB0 and STM32WL3 series have no bit for clock gating of
	 * RTC's APB interface. On the other hand, the RTCEN bit that would control
	 * whether the RTC IP is clock gated or not exists, and has been
	 * placed in APB0ENR. The call to clock_control_on() that just
	 * completed should have set this bit to 1.
	 *
	 * However, according to RefMan, the software must wait two slow
	 * clock cycles before the IP is actually usable, due to clock
	 * resynchronization delays. Sadly, there is no hardware register
	 * we can poll to wait until RTC is ready...
	 *
	 * In worst case scenario of 24 kHz LSI, we have to wait for:
	 *		tREADY = (2 cycles / 24'000 Hz) ≅ 84µs
	 *
	 * Spin until that much time has elapsed, and RTC should be up.
	 *
	 * N.B.: we can't use k_busy_wait because it uses the SysTick
	 * as time base, but SysTick is initialized after the RTC...
	 */
	const uint32_t cycles_to_waste =
		84 * (STM32_HCLK_FREQUENCY / USEC_PER_SEC);
	volatile uint32_t i = cycles_to_waste;

	while (--i > 0) {
		/* Do nothing - loop itself burns enough cycles */
	}
#endif /* CONFIG_SOC_SERIES_STM32WB0X || CONFIG_SOC_SERIES_STM32WL3X */

#if DT_INST_CLOCKS_CELL_BY_IDX(0, 1, bus) == STM32_SRC_HSE
	/* Must be configured before selecting the RTC clock source */
	LL_RCC_SetRTC_HSEPrescaler(cfg->hse_prescaler);
#endif
	/* Enable RTC clock source */
	if (cfg->pclken[1].enr != NO_SEL) {
		err = clock_control_configure(clk, (clock_control_subsys_t)&cfg->pclken[1], NULL);

		if (err < 0) {
			stm32_backup_domain_disable_access();
			LOG_ERR("clock configure failed\n");
			return -EIO;
		}
	}

/*
 * On certain series, there is no bit in BCDR register to enable RTC;
 * a single bit in RCC controls both the RTC and bus interface. On
 * such series, the LL_RCC_EnableRTC function is usually not provided
 * by the STM32Cube package, but it's fine to skip calling it since
 * the RTC is already accessible thanks to clock_control_on() above.
 */
#if !defined(CONFIG_SOC_SERIES_STM32WBAX)
	z_stm32_hsem_lock(CFG_HW_RCC_SEMID, HSEM_LOCK_DEFAULT_RETRY);

	LL_RCC_EnableRTC();

	z_stm32_hsem_unlock(CFG_HW_RCC_SEMID);
#endif /* !CONFIG_SOC_SERIES_STM32WBAX */

	err = rtc_stm32_configure(dev);

	stm32_backup_domain_disable_access();

#ifdef STM32_RTC_ALARM_ENABLED
	rtc_stm32_irq_config(dev);

	exti_enable_rtc_alarm_it(RTC_STM32_EXTI_LINE_NUM);

	K_SPINLOCK(&data->lock) {
		memset(&(data->rtc_alrm_a), 0, sizeof(struct rtc_stm32_alrm));
		memset(&(data->rtc_alrm_b), 0, sizeof(struct rtc_stm32_alrm));
	}
#endif /* CONFIG_RTC_ALARM */

	return err;
}

static int rtc_stm32_set_time(const struct device *dev, const struct rtc_time *timeptr)
{
	struct rtc_stm32_data *data = dev->data;
	uint32_t real_year = timeptr->tm_year + TM_YEAR_REF;
	int err;

	if (real_year < RTC_YEAR_REF) {
		/* RTC does not support years before 2000 */
		return -EINVAL;
	}

	if (timeptr->tm_wday == -1) {
		/* day of the week is expected */
		return -EINVAL;
	}

	/* Enter Init mode inside the LL_RTC_Time and Date Init functions */
	uint32_t hours = bin2bcd(timeptr->tm_hour);
	uint32_t minutes = bin2bcd(timeptr->tm_min);
	uint32_t seconds = bin2bcd(timeptr->tm_sec);

	/* Set Date after Time to be sure the DR is correctly updated on stm32F2 series. */
	uint32_t year = bin2bcd((real_year - RTC_YEAR_REF));
	uint32_t month = bin2bcd((timeptr->tm_mon + 1));
	uint32_t day = bin2bcd(timeptr->tm_mday);
	uint32_t weekDay = ((timeptr->tm_wday == 0) ? (LL_RTC_WEEKDAY_SUNDAY) : (timeptr->tm_wday));
	/* WeekDay sunday (tm_wday = 0) is not represented by the same value in hardware,
	 * all the other values are consistent with what is expected by hardware.
	 */

	LOG_DBG("Setting clock");

	k_spinlock_key_t key = k_spin_lock(&data->lock);

	stm32_backup_domain_enable_access();

	/* Disable the write protection for RTC registers */
	LL_RTC_DisableWriteProtection(STM32_ARG(RTC));

	/* Set Initialization mode */
	err = rtc_stm32_enter_init_mode();

	if (err == 0) {
		/* Set time and date */
		LL_RTC_TIME_Config(STM32_ARG(RTC, STM32_RTC_LL_RTC_TIME_FORMAT_AM_OR_24,
					     hours, minutes, seconds));
		LL_RTC_DATE_Config(STM32_ARG(RTC, weekDay, day, month, year));
	}

	/* Exit Initialization mode */
	rtc_stm32_exit_init_mode();

	/* Enable the write protection for RTC registers */
	LL_RTC_EnableWriteProtection(STM32_ARG(RTC));

	stm32_backup_domain_disable_access();

#ifdef CONFIG_SOC_SERIES_STM32F2X
	/*
	 * Because stm32F2 series has no shadow registers,
	 * wait until TR and DR registers are synchronised : flag RS
	 */
	while (LL_RTC_IsActiveFlag_RS(STM32_ARG(RTC)) != 1) {
		;
	}
#endif /* CONFIG_SOC_SERIES_STM32F2X */

	LOG_DBG("Calendar set : %d/%d/%d - %dh%dm%ds",
			LL_RTC_DATE_GetDay(STM32_ARG(RTC)),
			LL_RTC_DATE_GetMonth(STM32_ARG(RTC)),
			LL_RTC_DATE_GetYear(STM32_ARG(RTC)),
			LL_RTC_TIME_GetHour(STM32_ARG(RTC)),
			LL_RTC_TIME_GetMinute(STM32_ARG(RTC)),
			LL_RTC_TIME_GetSecond(STM32_ARG(RTC))
	);

	k_spin_unlock(&data->lock, key);

	return err;
}

static int rtc_stm32_get_time(const struct device *dev, struct rtc_time *timeptr)
{
	struct rtc_stm32_data *data = dev->data;

	uint32_t rtc_date, rtc_time;

#if HW_SUBSECOND_SUPPORT
	const struct rtc_stm32_config *cfg = dev->config;
	uint32_t rtc_subsecond;
#endif /* HW_SUBSECOND_SUPPORT */

	if (timeptr == NULL) {
		LOG_ERR("NULL rtc_time pointer");
		return -EINVAL;
	}

	k_spinlock_key_t key = k_spin_lock(&data->lock);

	if (!LL_RTC_IsActiveFlag_INITS(STM32_ARG(RTC))) {
		/* INITS flag is set when the calendar has been initialized. This flag is
		 * reset only on backup domain reset, so it can be read after a system
		 * reset to check if the calendar has been initialized.
		 */
		k_spin_unlock(&data->lock, key);
		return -ENODATA;
	}

	do {
		/* read date, time and subseconds and relaunch if a day increment occurred
		 * while doing so as it will result in an erroneous result otherwise
		 */
		rtc_date = LL_RTC_DATE_Get(STM32_ARG(RTC));
		do {
			/* read time and subseconds and relaunch if a second increment occurred
			 * while doing so as it will result in an erroneous result otherwise
			 */
			rtc_time = LL_RTC_TIME_Get(STM32_ARG(RTC));
#if HW_SUBSECOND_SUPPORT
			do {
				/* read subseconds and relaunch if a second increment occurred
				 * while doing so as it will result in an erroneous result otherwise
				 */
				rtc_subsecond = LL_RTC_TIME_GetSubSecond(STM32_ARG(RTC));
			} while (rtc_subsecond != LL_RTC_TIME_GetSubSecond(STM32_ARG(RTC)));
#endif /* HW_SUBSECOND_SUPPORT */
		} while (rtc_time != LL_RTC_TIME_Get(STM32_ARG(RTC)));
	} while (rtc_date != LL_RTC_DATE_Get(STM32_ARG(RTC)));

	k_spin_unlock(&data->lock, key);

	/* tm_year is the value since 1900 and Rtc year is from 2000 */
	timeptr->tm_year = bcd2bin(STM32_RTC_LL_GET_YEAR(rtc_date)) + (RTC_YEAR_REF - TM_YEAR_REF);
	/* tm_mon allowed values are 0-11 */
	timeptr->tm_mon = bcd2bin(STM32_RTC_LL_GET_MONTH(rtc_date)) - 1;
	timeptr->tm_mday = bcd2bin(STM32_RTC_LL_GET_DAY(rtc_date));

	int hw_wday = STM32_RTC_LL_GET_WEEKDAY(rtc_date);

	if (hw_wday == LL_RTC_WEEKDAY_SUNDAY) {
		/* LL_RTC_WEEKDAY_SUNDAY = 7 but a 0 is expected in tm_wday for sunday */
		timeptr->tm_wday = 0;
	} else {
		/* all other values are consistent between hardware and rtc_time structure */
		timeptr->tm_wday = hw_wday;
	}

	timeptr->tm_hour = bcd2bin(STM32_RTC_LL_GET_HOUR(rtc_time));
	timeptr->tm_min = bcd2bin(STM32_RTC_LL_GET_MINUTE(rtc_time));
	timeptr->tm_sec = bcd2bin(STM32_RTC_LL_GET_SECOND(rtc_time));

#if HW_SUBSECOND_SUPPORT
	uint64_t temp = ((uint64_t)(cfg->sync_prescaler - rtc_subsecond)) * 1000000000L;

	timeptr->tm_nsec = temp / (cfg->sync_prescaler + 1);
#else
	timeptr->tm_nsec = 0;
#endif
	/* unknown values */
	timeptr->tm_yday  = -1;
	timeptr->tm_isdst = -1;

	/* __LL_RTC_GET_YEAR(rtc_date)is the real year (from 2000) */
	LOG_DBG("Calendar get : %d/%d/%d - %dh%dm%ds",
		timeptr->tm_mday,
		timeptr->tm_mon,
		STM32_RTC_LL_GET_YEAR(rtc_date),
		timeptr->tm_hour,
		timeptr->tm_min,
		timeptr->tm_sec);

	return 0;
}

#ifdef STM32_RTC_ALARM_ENABLED
/*
 * The WDSEL bit tells whether the alarm day field holds a day of the week or a day of the
 * month. The day field itself can't tell: a day of the week is in its units digit (DU).
 * The register is read directly as the LL library only provides a WDSEL getter on HAL2.
 */
static inline bool rtc_stm32_alarm_is_weekday_sel(uint16_t id)
{
#if RTC_STM32_ALARMS_COUNT > 1
	if (id == RTC_STM32_ALRM_B) {
		return stm32_reg_read_bits(&RTC->ALRMBR, RTC_ALRMBR_WDSEL) != 0U;
	}
#endif /* RTC_STM32_ALARMS_COUNT > 1 */

	return stm32_reg_read_bits(&RTC->ALRMAR, RTC_ALRMAR_WDSEL) != 0U;
}

static void rtc_stm32_alarm_get_alrm_time(uint16_t id, struct rtc_time *timeptr)
{
	bool weekday_sel = rtc_stm32_alarm_is_weekday_sel(id);
	uint32_t day = 0;

	if (id == RTC_STM32_ALRM_A) {
		timeptr->tm_sec = bcd2bin(LL_RTC_ALMA_GetSecond(STM32_ARG(RTC)));
		timeptr->tm_min = bcd2bin(LL_RTC_ALMA_GetMinute(STM32_ARG(RTC)));
		timeptr->tm_hour = bcd2bin(LL_RTC_ALMA_GetHour(STM32_ARG(RTC)));
		day = weekday_sel ? LL_RTC_ALMA_GetWeekDay(STM32_ARG(RTC))
				  : LL_RTC_ALMA_GetDay(STM32_ARG(RTC));
	}
#if RTC_STM32_ALARMS_COUNT > 1
	if (id == RTC_STM32_ALRM_B) {
		timeptr->tm_sec = bcd2bin(LL_RTC_ALMB_GetSecond(STM32_ARG(RTC)));
		timeptr->tm_min = bcd2bin(LL_RTC_ALMB_GetMinute(STM32_ARG(RTC)));
		timeptr->tm_hour = bcd2bin(LL_RTC_ALMB_GetHour(STM32_ARG(RTC)));
		day = weekday_sel ? LL_RTC_ALMB_GetWeekDay(STM32_ARG(RTC))
				  : LL_RTC_ALMB_GetDay(STM32_ARG(RTC));
	}
#endif /* RTC_STM32_ALARMS_COUNT > 1 */

	if (weekday_sel) {
		/* LL_RTC_WEEKDAY_SUNDAY = 7 but a 0 is expected in tm_wday for sunday */
		timeptr->tm_wday = (day == LL_RTC_WEEKDAY_SUNDAY) ? 0 : (int)day;
	} else {
		timeptr->tm_mday = bcd2bin(day);
	}
}

static inline uint16_t rtc_stm32_alarm_get_alrm_mask(uint16_t id)
{
	uint32_t ll_alarm_mask = 0;
	uint16_t zephyr_alarm_mask = 0;

	/*
	 * STM32 RTC Alarm LL mask is set for all fields beyond the broadest one
	 * that's being matched with RTC calendar to trigger alarm periodically,
	 * the opposite of Zephyr RTC Alarm mask which is set for active fields.
	 */

	if (id == RTC_STM32_ALRM_A) {
		ll_alarm_mask = LL_RTC_ALMA_GetMask(STM32_ARG(RTC));
	}

#if RTC_STM32_ALARMS_COUNT > 1
	if (id == RTC_STM32_ALRM_B) {
		ll_alarm_mask = LL_RTC_ALMB_GetMask(STM32_ARG(RTC));
	}
#endif /* RTC_STM32_ALARMS_COUNT > 1 */

	if ((ll_alarm_mask & RTC_STM32_ALRM_MASK_SECONDS) == 0x0) {
		zephyr_alarm_mask = RTC_ALARM_TIME_MASK_SECOND;
	}
	if ((ll_alarm_mask & RTC_STM32_ALRM_MASK_MINUTES) == 0x0) {
		zephyr_alarm_mask |= RTC_ALARM_TIME_MASK_MINUTE;
	}
	if ((ll_alarm_mask & RTC_STM32_ALRM_MASK_HOURS) == 0x0) {
		zephyr_alarm_mask |= RTC_ALARM_TIME_MASK_HOUR;
	}
	if ((ll_alarm_mask & RTC_STM32_ALRM_MASK_DATEWEEKDAY) == 0x0) {
		if (rtc_stm32_alarm_is_weekday_sel(id)) {
			zephyr_alarm_mask |= RTC_ALARM_TIME_MASK_WEEKDAY;
		} else {
			zephyr_alarm_mask |= RTC_ALARM_TIME_MASK_MONTHDAY;
		}
	}

	return zephyr_alarm_mask;
}

static int rtc_stm32_alarm_get_supported_fields(const struct device *dev, uint16_t id,
					uint16_t *mask)
{
	if (mask == NULL) {
		LOG_ERR("NULL mask pointer");
		return -EINVAL;
	}

	if ((id != RTC_STM32_ALRM_A) && (id != RTC_STM32_ALRM_B)) {
		LOG_ERR("invalid alarm ID %d", id);
		return -EINVAL;
	}

	*mask = (uint16_t)RTC_STM32_SUPPORTED_ALARM_FIELDS;

	return 0;
}

static int rtc_stm32_alarm_get_time(const struct device *dev, uint16_t id, uint16_t *mask,
			struct rtc_time *timeptr)
{
	struct rtc_stm32_data *data = dev->data;
	int err = 0;

	if ((mask == NULL) || (timeptr == NULL)) {
		LOG_ERR("NULL pointer");
		return -EINVAL;
	}

	k_spinlock_key_t key = k_spin_lock(&data->lock);

	if ((id != RTC_STM32_ALRM_A) &&
	    ((RTC_STM32_ALARMS_COUNT == 1) || (id != RTC_STM32_ALRM_B))) {
		LOG_ERR("invalid alarm ID %d", id);
		err = -EINVAL;
		goto unlock;
	}

	memset(timeptr, -1, sizeof(struct rtc_time));

	if (IS_ENABLED(CONFIG_HAS_STM32_RTC_READ_GATED_BY_BKP_DOMAIN)) {
		stm32_backup_domain_enable_access();
	}

	rtc_stm32_alarm_get_alrm_time(id, timeptr);
	*mask = rtc_stm32_alarm_get_alrm_mask(id);

	if (IS_ENABLED(CONFIG_HAS_STM32_RTC_READ_GATED_BY_BKP_DOMAIN)) {
		stm32_backup_domain_disable_access();
	}

	LOG_DBG("get alarm: mday = %d, wday = %d, hour = %d, min = %d, sec = %d, "
		"mask = 0x%04x", timeptr->tm_mday, timeptr->tm_wday, timeptr->tm_hour,
		timeptr->tm_min, timeptr->tm_sec, *mask);

unlock:
	k_spin_unlock(&data->lock, key);

	return err;
}

static int rtc_stm32_alarm_set_time(const struct device *dev, uint16_t id, uint16_t mask,
			const struct rtc_time *timeptr)
{
	struct rtc_stm32_data *data = dev->data;
	struct rtc_stm32_alrm *p_rtc_alrm;
	int err = 0;

	k_spinlock_key_t key = k_spin_lock(&data->lock);

	if (id == RTC_STM32_ALRM_A) {
		p_rtc_alrm = &(data->rtc_alrm_a);
	} else if (id == RTC_STM32_ALRM_B) {
		p_rtc_alrm = &(data->rtc_alrm_b);
	} else {
		LOG_ERR("invalid alarm ID %d", id);
		err = -EINVAL;
		goto unlock;
	}

	if ((mask == 0) && (timeptr == NULL)) {
		p_rtc_alrm->user_callback = NULL;
		p_rtc_alrm->user_data = NULL;
		p_rtc_alrm->is_pending = false;

		stm32_backup_domain_enable_access();

		LL_RTC_DisableWriteProtection(STM32_ARG(RTC));
		rtc_stm32_disable_alarm(id);
		rtc_stm32_disable_interrupt_alarm(id);
		LL_RTC_EnableWriteProtection(STM32_ARG(RTC));

		LOG_DBG("Alarm %d has been disabled", id);
		goto disable_bkup_access;
	}

	if ((mask & ~RTC_STM32_SUPPORTED_ALARM_FIELDS) != 0) {
		LOG_ERR("unsupported alarm %d field mask 0x%04x", id, mask);
		err = -EINVAL;
		goto unlock;
	}

	if ((mask & RTC_ALARM_TIME_MASK_WEEKDAY) && (mask & RTC_ALARM_TIME_MASK_MONTHDAY)) {
		/* STM32 RTC can match weekday OR monthday but not both at the same time */
		LOG_ERR("alarm %d cannot match weekday and monthday simultaneously", id);
		err = -EINVAL;
		goto unlock;
	}

	if (timeptr == NULL) {
		LOG_ERR("timeptr is invalid");
		err = -EINVAL;
		goto unlock;
	}

	if (!rtc_utils_validate_rtc_time(timeptr, mask)) {
		LOG_DBG("One or multiple time values are invalid");
		err = -EINVAL;
		goto unlock;
	}

	LOG_DBG("set alarm %d : second = %d, min = %d, hour = %d,"
			" wday = %d, mday = %d, mask = 0x%04x",
			id, timeptr->tm_sec, timeptr->tm_min, timeptr->tm_hour,
			timeptr->tm_wday, timeptr->tm_mday, mask);

	stm32_backup_domain_enable_access();

	/* Disable the write protection for RTC registers */
	LL_RTC_DisableWriteProtection(STM32_ARG(RTC));

	/* Disable ALARM so that the RTC_ISR_ALRAWF/RTC_ISR_ALRBWF is 0 */
	rtc_stm32_disable_alarm(id);
	rtc_stm32_disable_interrupt_alarm(id);

#ifdef RTC_ISR_ALRAWF
	if (id == RTC_STM32_ALRM_A) {
		/* Wait till RTC ALRAWF flag is set before writing to RTC registers */
		while (!LL_RTC_IsActiveFlag_ALRAW(STM32_ARG(RTC))) {
			;
		}
	}
#endif /* RTC_ISR_ALRAWF */

#ifdef RTC_ISR_ALRBWF
	if (id == RTC_STM32_ALRM_B) {
		/* Wait till RTC ALRBWF flag is set before writing to RTC registers */
		while (!LL_RTC_IsActiveFlag_ALRBW(STM32_ARG(RTC))) {
			;
		}
	}
#endif /* RTC_ISR_ALRBWF */

	/* init Alarm */
	rtc_stm32_init_alarm(timeptr, id, mask);

	/* Disable the write protection for RTC registers */
	LL_RTC_DisableWriteProtection(STM32_ARG(RTC));

	/* Enable Alarm */
	rtc_stm32_enable_alarm(id);
	/* Clear Alarm flag */
	rtc_stm32_clear_alarm_flag(id);
	/* Enable Alarm IT */
	rtc_stm32_enable_interrupt_alarm(id);

	exti_enable_rtc_alarm_it(RTC_STM32_EXTI_LINE_NUM);

	/* Enable the write protection for RTC registers */
	LL_RTC_EnableWriteProtection(STM32_ARG(RTC));

disable_bkup_access:
	stm32_backup_domain_disable_access();

unlock:
	k_spin_unlock(&data->lock, key);

	if (id == RTC_STM32_ALRM_A) {
		LOG_DBG("Alarm A : %dh%dm%ds   mask = 0x%x",
			LL_RTC_ALMA_GetHour(STM32_ARG(RTC)),
			LL_RTC_ALMA_GetMinute(STM32_ARG(RTC)),
			LL_RTC_ALMA_GetSecond(STM32_ARG(RTC)),
			LL_RTC_ALMA_GetMask(STM32_ARG(RTC)));
	}
#ifdef RTC_ALARM_B
	if (id == RTC_STM32_ALRM_B) {
		LOG_DBG("Alarm B : %dh%dm%ds   mask = 0x%x",
			LL_RTC_ALMB_GetHour(STM32_ARG(RTC)),
			LL_RTC_ALMB_GetMinute(STM32_ARG(RTC)),
			LL_RTC_ALMB_GetSecond(STM32_ARG(RTC)),
			LL_RTC_ALMB_GetMask(STM32_ARG(RTC)));
	}
#endif /* #ifdef RTC_ALARM_B */
	return err;
}

static int rtc_stm32_alarm_set_callback(const struct device *dev, uint16_t id,
			rtc_alarm_callback callback, void *user_data)
{
	struct rtc_stm32_data *data = dev->data;
	struct rtc_stm32_alrm *p_rtc_alrm;
	int err = 0;

	k_spinlock_key_t key = k_spin_lock(&data->lock);

	if (id == RTC_STM32_ALRM_A) {
		p_rtc_alrm = &(data->rtc_alrm_a);
	} else if (id == RTC_STM32_ALRM_B) {
		p_rtc_alrm = &(data->rtc_alrm_b);
	} else {
		LOG_ERR("invalid alarm ID %d", id);
		err = -EINVAL;
		goto unlock;
	}

	/* Passing the callback function and userdata filled by the user */
	p_rtc_alrm->user_callback = callback;
	p_rtc_alrm->user_data = user_data;

unlock:
	k_spin_unlock(&data->lock, key);

	return err;
}

static int rtc_stm32_alarm_is_pending(const struct device *dev, uint16_t id)
{
	struct rtc_stm32_data *data = dev->data;
	struct rtc_stm32_alrm *p_rtc_alrm;
	int ret = 0;

	k_spinlock_key_t key = k_spin_lock(&data->lock);

	if (id == RTC_STM32_ALRM_A) {
		p_rtc_alrm = &(data->rtc_alrm_a);
	} else if (id == RTC_STM32_ALRM_B) {
		p_rtc_alrm = &(data->rtc_alrm_b);
	} else {
		LOG_ERR("invalid alarm ID %d", id);
		ret = -EINVAL;
		goto unlock;
	}

	__disable_irq();
	ret = p_rtc_alrm->is_pending ? 1 : 0;
	p_rtc_alrm->is_pending = false;
	__enable_irq();

unlock:
	k_spin_unlock(&data->lock, key);
	return ret;
}
#endif /* STM32_RTC_ALARM_ENABLED */

#ifdef CONFIG_RTC_CALIBRATION
#if !defined(CONFIG_SOC_SERIES_STM32F2X) && \
	!(defined(CONFIG_SOC_SERIES_STM32L1X) && !defined(RTC_SMOOTHCALIB_SUPPORT))
static int rtc_stm32_set_calibration(const struct device *dev, int32_t calibration)
{
	ARG_UNUSED(dev);

	/* Note : calibration is considered here to be ppb value to apply
	 *        on clock period (not frequency) but with an opposite sign
	 */

	if ((calibration > MAX_PPB) || (calibration < MIN_PPB)) {
		/* out of supported range */
		return -EINVAL;
	}

	int32_t nb_pulses = PPB_TO_NB_PULSES(calibration);

	/* we tested calibration against supported range
	 * so theoretically nb_pulses is also within range
	 */
	__ASSERT_NO_MSG(nb_pulses <= MAX_CALP);
	__ASSERT_NO_MSG(nb_pulses >= -MAX_CALM);

	uint32_t calp, calm;

	if (nb_pulses > 0) {
		calp = LL_RTC_CALIB_INSERTPULSE_SET;
		calm = MAX_CALP - nb_pulses;
	} else {
		calp = LL_RTC_CALIB_INSERTPULSE_NONE;
		calm = -nb_pulses;
	}

	/* wait for recalibration to be ok if a previous recalibration occurred */
	if (!WAIT_FOR(LL_RTC_IsActiveFlag_RECALP(STM32_ARG(RTC)) == 0, 100000, k_msleep(1))) {
		return -EIO;
	}

	stm32_backup_domain_enable_access();

	LL_RTC_DisableWriteProtection(STM32_ARG(RTC));

	stm32_reg_modify_bits(&RTC->CALR, RTC_CALR_CALP | RTC_CALR_CALM, calp | calm);

	LL_RTC_EnableWriteProtection(STM32_ARG(RTC));

	stm32_backup_domain_disable_access();

	return 0;
}

static int rtc_stm32_get_calibration(const struct device *dev, int32_t *calibration)
{
	ARG_UNUSED(dev);

	uint32_t calr = stm32_reg_read(&RTC->CALR);

	bool calp_enabled = stm32_reg_read_bits(&calr, RTC_CALR_CALP) == RTC_CALR_CALP;
	uint32_t calm = stm32_reg_read_bits(&calr, RTC_CALR_CALM);

	int32_t nb_pulses = -((int32_t) calm);

	if (calp_enabled) {
		nb_pulses += MAX_CALP;
	}

	*calibration = NB_PULSES_TO_PPB(nb_pulses);

	return 0;
}
#endif
#endif /* CONFIG_RTC_CALIBRATION */

static DEVICE_API(rtc, rtc_stm32_driver_api) = {
	.set_time = rtc_stm32_set_time,
	.get_time = rtc_stm32_get_time,
#ifdef STM32_RTC_ALARM_ENABLED
	.alarm_get_supported_fields = rtc_stm32_alarm_get_supported_fields,
	.alarm_set_time = rtc_stm32_alarm_set_time,
	.alarm_get_time = rtc_stm32_alarm_get_time,
	.alarm_set_callback = rtc_stm32_alarm_set_callback,
	.alarm_is_pending = rtc_stm32_alarm_is_pending,
#endif /* STM32_RTC_ALARM_ENABLED */
#ifdef CONFIG_RTC_CALIBRATION
#if !defined(CONFIG_SOC_SERIES_STM32F2X) && \
	!(defined(CONFIG_SOC_SERIES_STM32L1X) && !defined(RTC_SMOOTHCALIB_SUPPORT))
	.set_calibration = rtc_stm32_set_calibration,
	.get_calibration = rtc_stm32_get_calibration,
#else
#error RTC calibration for devices without smooth calibration feature is not supported yet
#endif
#endif /* CONFIG_RTC_CALIBRATION */
};

static const struct stm32_pclken rtc_clk[] = STM32_DT_INST_CLOCKS(0);

BUILD_ASSERT(DT_INST_CLOCKS_HAS_IDX(0, 1), "RTC source clock not defined in the device tree");

#if DT_INST_CLOCKS_CELL_BY_IDX(0, 1, bus) == STM32_SRC_HSE
#if STM32_HSE_FREQ % MHZ(1) != 0
#error RTC clock source HSE frequency should be whole MHz
#elif STM32_HSE_FREQ < MHZ(16) && defined(LL_RCC_RTC_HSE_DIV_16)
#define RTC_HSE_PRESCALER LL_RCC_RTC_HSE_DIV_16
#define RTC_HSE_FREQUENCY (STM32_HSE_FREQ / 16)
#elif STM32_HSE_FREQ < MHZ(32) && defined(LL_RCC_RTC_HSE_DIV_32)
#define RTC_HSE_PRESCALER LL_RCC_RTC_HSE_DIV_32
#define RTC_HSE_FREQUENCY (STM32_HSE_FREQ / 32)
#elif STM32_HSE_FREQ < MHZ(64) && defined(LL_RCC_RTC_HSE_DIV_64)
#define RTC_HSE_PRESCALER LL_RCC_RTC_HSE_DIV_64
#define RTC_HSE_FREQUENCY (STM32_HSE_FREQ / 64)
#else
#error RTC does not support HSE frequency
#endif
#define RTC_HSE_ASYNC_PRESCALER 125
#define RTC_HSE_SYNC_PRESCALER  (RTC_HSE_FREQUENCY / RTC_HSE_ASYNC_PRESCALER)
#endif /* DT_INST_CLOCKS_CELL_BY_IDX(0, 1, bus) == STM32_SRC_HSE */

static const struct rtc_stm32_config rtc_config = {
#if DT_INST_CLOCKS_CELL_BY_IDX(0, 1, bus) == STM32_SRC_LSI
	/* prescaler values for LSI @ 32 KHz */
	.async_prescaler = DT_INST_PROP_OR(0, async_prescaler, 0x7F),
	.sync_prescaler = DT_INST_PROP_OR(0, sync_prescaler, 0x00F9),
#elif DT_INST_CLOCKS_CELL_BY_IDX(0, 1, bus) == STM32_SRC_LSE
	/* prescaler values for LSE @ 32768 Hz */
	.async_prescaler = DT_INST_PROP_OR(0, async_prescaler, 0x7F),
	.sync_prescaler = DT_INST_PROP_OR(0, sync_prescaler, 0x00FF),
#elif DT_INST_CLOCKS_CELL_BY_IDX(0, 1, bus) == STM32_SRC_HSE
	/* prescaler values for HSE */
	.async_prescaler = DT_INST_PROP_OR(0, async_prescaler, RTC_HSE_ASYNC_PRESCALER - 1),
	.sync_prescaler = DT_INST_PROP_OR(0, sync_prescaler, RTC_HSE_SYNC_PRESCALER - 1),
	.hse_prescaler = DT_INST_PROP_OR(0, hse_prescaler, RTC_HSE_PRESCALER),
#else
#error Invalid RTC SRC
#endif
	.pclken = rtc_clk,
#if DT_INST_NODE_HAS_PROP(0, calib_out_freq)
	.cal_out_freq = _CONCAT(_CONCAT(LL_RTC_CALIB_OUTPUT_, DT_INST_PROP(0, calib_out_freq)), HZ),
#endif
};

static struct rtc_stm32_data rtc_data;

DEVICE_DT_INST_DEFINE(0, &rtc_stm32_init, NULL, &rtc_data, &rtc_config, PRE_KERNEL_1,
		      CONFIG_RTC_INIT_PRIORITY, &rtc_stm32_driver_api);

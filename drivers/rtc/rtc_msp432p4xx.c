/* SPDX-License-Identifier: Apache-2.0 */

/*
 * Copyright (c) 2026 Gail Rojas
 *
 * RTC_C calendar-mode driver for TI MSP432P4XX.
 *
 * Clock source: BCLK. Its reset default is LFXT, but the LFXT pins
 * stay in GPIO mode unless software selects the crystal, so BCLK
 * falls back to REFO at about 32.768 kHz.
 * Binary (non-BCD) mode is used throughout.
 */

/* Fields stored by the calendar registers; all must be valid to set. */
#define RTC_MSP432P4XX_TIME_MASK                                                                   \
	(RTC_ALARM_TIME_MASK_SECOND | RTC_ALARM_TIME_MASK_MINUTE | RTC_ALARM_TIME_MASK_HOUR |      \
	 RTC_ALARM_TIME_MASK_WEEKDAY | RTC_ALARM_TIME_MASK_MONTHDAY | RTC_ALARM_TIME_MASK_MONTH |  \
	 RTC_ALARM_TIME_MASK_YEAR)

#define DT_DRV_COMPAT ti_msp432p4xx_rtc

#include <errno.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/rtc.h>
#include <zephyr/kernel.h>
#include <soc.h>
#include "rtc_utils.h"

struct rtc_msp432p4xx_config {
	RTC_C_Type *base;
};

struct rtc_msp432p4xx_data {
	struct k_spinlock lock;
};

static int rtc_msp432p4xx_set_time(const struct device *dev, const struct rtc_time *timeptr)
{
	const struct rtc_msp432p4xx_config *cfg = dev->config;
	struct rtc_msp432p4xx_data *data = dev->data;
	RTC_C_Type *rtc = cfg->base;
	k_spinlock_key_t key;
	uint16_t tim0, tim1, date;
	int year, mon;

	if (timeptr == NULL || !rtc_utils_validate_rtc_time(timeptr, RTC_MSP432P4XX_TIME_MASK)) {
		return -EINVAL;
	}

	year = timeptr->tm_year + 1900;
	mon = timeptr->tm_mon + 1;

	tim0 = (uint16_t)timeptr->tm_sec | ((uint16_t)timeptr->tm_min << RTC_C_TIM0_MIN_OFS);
	tim1 = (uint16_t)timeptr->tm_hour | ((uint16_t)timeptr->tm_wday << RTC_C_TIM1_DOW_OFS);
	date = (uint16_t)timeptr->tm_mday | ((uint16_t)mon << RTC_C_DATE_MON_OFS);

	key = k_spin_lock(&data->lock);

	/*
	 * Unlock the RTC_C write-protect key.  CTL0[15:8] holds the key;
	 * CTL0[7:0] holds interrupt-enable and flag bits.  A plain
	 * assignment would zero the low byte and silently clear any alarm
	 * or ready interrupts the caller configured.  Use read-modify-write
	 * to preserve those bits.
	 *
	 * Assert HOLD to freeze the calendar counters, write all six time
	 * registers, then clear HOLD and re-lock.  SLAU356 section 20.2.2
	 * requires HOLD to be set while any calendar register is written.
	 */
	rtc->CTL0 = (rtc->CTL0 & 0x00FFU) | RTC_C_KEY_VAL;
	rtc->CTL13 |= RTC_C_CTL13_HOLD;
	rtc->TIM0 = tim0;
	rtc->TIM1 = tim1;
	rtc->DATE = date;
	rtc->YEAR = (uint16_t)year;
	rtc->CTL13 &= ~(uint16_t)RTC_C_CTL13_HOLD;
	rtc->CTL0 = rtc->CTL0 & 0x00FFU;

	/*
	 * A supply loss sets the PSS reset flags.  SYSRESETREQ and RSTn
	 * resets leave them set (measured on MSP-EXP432P401R), so they mark
	 * a supply loss since the last set_time.  Clear them now that the
	 * calendar holds a valid time; init checks them after a reset.
	 * This also clears the power on reset cause seen by the application.
	 */
	RSTCTL->PSSRESET_CLR = RSTCTL_PSSRESET_CLR_CLR;

	k_spin_unlock(&data->lock, key);
	return 0;
}

static void rtc_msp432p4xx_decode(uint16_t tim0, uint16_t tim1, uint16_t date, uint16_t year,
				  struct rtc_time *timeptr)
{
	timeptr->tm_sec = (int)(tim0 & RTC_C_TIM0_SEC_MASK);
	timeptr->tm_min = (int)((tim0 & RTC_C_TIM0_MIN_MASK) >> RTC_C_TIM0_MIN_OFS);
	timeptr->tm_hour = (int)(tim1 & RTC_C_TIM1_HOUR_MASK);
	timeptr->tm_wday = (int)((tim1 & RTC_C_TIM1_DOW_MASK) >> RTC_C_TIM1_DOW_OFS);
	timeptr->tm_mday = (int)(date & RTC_C_DATE_DAY_MASK);
	timeptr->tm_mon = (int)((date & RTC_C_DATE_MON_MASK) >> RTC_C_DATE_MON_OFS) - 1;
	timeptr->tm_year = (int)year - 1900;
	timeptr->tm_yday = -1;
	timeptr->tm_nsec = 0;
	timeptr->tm_isdst = -1;
}

static int rtc_msp432p4xx_get_time(const struct device *dev, struct rtc_time *timeptr)
{
	const struct rtc_msp432p4xx_config *cfg = dev->config;
	struct rtc_msp432p4xx_data *data = dev->data;
	RTC_C_Type *rtc = cfg->base;
	k_spinlock_key_t key;
	uint16_t tim0, tim1, date, year;
	uint8_t attempts = 3U;
	bool ok = false;

	if (timeptr == NULL) {
		return -EINVAL;
	}

	key = k_spin_lock(&data->lock);

	/*
	 * Hard resets and power on resets set HOLD (SLAU356 Table 20-4),
	 * and only set_time or init clears it, so a held calendar has no
	 * valid time.
	 */
	if ((rtc->CTL13 & RTC_C_CTL13_HOLD) != 0U) {
		k_spin_unlock(&data->lock, key);
		return -ENODATA;
	}

	/*
	 * Read all four calendar registers twice and accept the result only
	 * when both reads agree, with up to three attempts.  SLAU356 section
	 * 20.2.5 allows reading the counters multiple times and taking a
	 * majority vote instead of polling RDY, which is low for about 4 ms
	 * around each one second update.  No wait is needed after set_time.
	 */
	do {
		tim0 = rtc->TIM0;
		tim1 = rtc->TIM1;
		date = rtc->DATE;
		year = rtc->YEAR;
		if (rtc->TIM0 == tim0 && rtc->TIM1 == tim1 && rtc->DATE == date &&
		    rtc->YEAR == year) {
			ok = true;
			break;
		}
	} while (--attempts > 0U);

	k_spin_unlock(&data->lock, key);

	if (!ok) {
		return -EIO;
	}

	rtc_msp432p4xx_decode(tim0, tim1, date, year, timeptr);

	return 0;
}

static int rtc_msp432p4xx_init(const struct device *dev)
{
	const struct rtc_msp432p4xx_config *cfg = dev->config;
	RTC_C_Type *rtc = cfg->base;
	struct rtc_time t;

	/*
	 * Hard resets and power on resets set HOLD and clear BCD (SLAU356
	 * Table 20-4), so the calendar is stopped here in binary mode.  A
	 * wake from LPM3.5 is the exception, but Zephyr does not use LPM3.5
	 * on this SoC.  The calendar registers have no reset value.  After a
	 * SYSRESETREQ or RSTn reset they were measured to keep the time from
	 * before the reset; after a supply loss they hold random data, and
	 * some fields can still be in range.
	 *
	 * Restart the calendar only when the PSS reset flags show no supply
	 * loss since the last set_time and the registers decode to a valid
	 * time.  Otherwise keep HOLD set so get_time returns -ENODATA until
	 * set_time is called.  Either way, the time spent in reset and boot
	 * before this point is lost.
	 */
	if (RSTCTL->PSSRESET_STAT != 0U) {
		return 0;
	}

	rtc_msp432p4xx_decode(rtc->TIM0, rtc->TIM1, rtc->DATE, rtc->YEAR, &t);
	if (!rtc_utils_validate_rtc_time(&t, RTC_MSP432P4XX_TIME_MASK)) {
		return 0;
	}

	rtc->CTL0 = (rtc->CTL0 & 0x00FFU) | RTC_C_KEY_VAL;
	rtc->CTL13 &= ~(uint16_t)RTC_C_CTL13_HOLD;
	rtc->CTL0 = rtc->CTL0 & 0x00FFU;

	return 0;
}

static DEVICE_API(rtc, rtc_msp432p4xx_driver_api) = {
	.set_time = rtc_msp432p4xx_set_time,
	.get_time = rtc_msp432p4xx_get_time,
};

#define RTC_MSP432P4XX_DEVICE_INIT(n)                                                              \
	static struct rtc_msp432p4xx_data rtc_data_##n;                                            \
                                                                                                   \
	static const struct rtc_msp432p4xx_config rtc_config_##n = {                               \
		.base = (RTC_C_Type *)DT_INST_REG_ADDR(n),                                         \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(n, &rtc_msp432p4xx_init, NULL, &rtc_data_##n, &rtc_config_##n,       \
			      PRE_KERNEL_1, CONFIG_RTC_INIT_PRIORITY, &rtc_msp432p4xx_driver_api);

DT_INST_FOREACH_STATUS_OKAY(RTC_MSP432P4XX_DEVICE_INIT)

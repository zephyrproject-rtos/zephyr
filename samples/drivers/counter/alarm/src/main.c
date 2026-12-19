/*
 * Copyright (c) 2019 Linaro Limited
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>

#include <zephyr/device.h>
#include <zephyr/drivers/counter.h>
#include <zephyr/sys/printk.h>

#define DELAY 2000000
#define ALARM_CHANNEL_ID 0
#define ALARM_FLAGS 0

struct counter_alarm_cfg alarm_cfg;

#if defined(CONFIG_BOARD_SAMD20_XPRO)
#define SAMPLE_TIMER DT_NODELABEL(tc4)
#elif defined(CONFIG_SOC_FAMILY_ATMEL_SAM)
#define SAMPLE_TIMER DT_NODELABEL(tc0)
#elif defined(CONFIG_COUNTER_MICROCHIP_MCP7940N)
#define SAMPLE_TIMER DT_NODELABEL(extrtc0)
#elif defined(CONFIG_COUNTER_NRF_RTC)
#define SAMPLE_TIMER DT_NODELABEL(rtc0)
#elif defined(CONFIG_COUNTER_NRF_TIMER)
#define SAMPLE_TIMER DT_CHOSEN(counter)
#elif defined(CONFIG_COUNTER_TIMER_STM32)
#define SAMPLE_TIMER DT_INST(0, st_stm32_counter)
#elif defined(CONFIG_COUNTER_RTC_STM32)
#define SAMPLE_TIMER DT_INST(0, st_stm32_rtc)
#elif defined(CONFIG_COUNTER_SMARTBOND_TIMER)
#define SAMPLE_TIMER DT_NODELABEL(timer3)
#elif defined(CONFIG_COUNTER_NATIVE_SIM)
#define SAMPLE_TIMER DT_NODELABEL(counter0)
#elif defined(CONFIG_COUNTER_XLNX_AXI_TIMER)
#define SAMPLE_TIMER DT_INST(0, xlnx_xps_timer_1_00_a)
#elif defined(CONFIG_COUNTER_TMR_ESP32)
#define SAMPLE_TIMER DT_INST(0, espressif_esp32_counter)
#elif defined(CONFIG_COUNTER_MCUX_SYSCTR)
#define SAMPLE_TIMER DT_NODELABEL(sys_ctr)
#elif defined(CONFIG_COUNTER_MCUX_CTIMER)
#define SAMPLE_TIMER DT_NODELABEL(ctimer0)
#elif defined(CONFIG_COUNTER_MSPM0_TIMER)
#define SAMPLE_TIMER DT_ALIAS(counter)
#elif defined(CONFIG_COUNTER_NXP_S32_SYS_TIMER)
#define SAMPLE_TIMER DT_NODELABEL(stm0)
#elif defined(CONFIG_COUNTER_TIMER_GD32)
#define SAMPLE_TIMER DT_NODELABEL(timer0)
#elif defined(CONFIG_COUNTER_GECKO_RTCC)
#define SAMPLE_TIMER DT_NODELABEL(rtcc0)
#elif defined(CONFIG_COUNTER_SILABS_BURTC)
#define SAMPLE_TIMER DT_NODELABEL(burtc0)
#elif defined(CONFIG_COUNTER_GECKO_STIMER)
#define SAMPLE_TIMER DT_CHOSEN(silabs_sleeptimer)
#elif defined(CONFIG_COUNTER_INFINEON_CAT1) || defined(CONFIG_COUNTER_INFINEON_TCPWM)
#define SAMPLE_TIMER DT_NODELABEL(counter0_1)
#elif defined(CONFIG_COUNTER_AMBIQ)
#define SAMPLE_TIMER DT_NODELABEL(counter0)
#elif defined(CONFIG_COUNTER_ARM_TIMER_MEM)
/* Any enabled memory-mapped timer frame. The sample uses one alarm. */
#define SAMPLE_TIMER DT_COMPAT_GET_ANY_STATUS_OKAY(arm_armv7_timer_mem_frame)
#elif defined(CONFIG_COUNTER_SNPS_DW)
#define SAMPLE_TIMER DT_NODELABEL(timer0)
#elif defined(CONFIG_COUNTER_TIMER_RPI_PICO)
#ifdef CONFIG_SOC_SERIES_RP2040
#define SAMPLE_TIMER DT_NODELABEL(timer)
#elif CONFIG_SOC_SERIES_RP2350
#define SAMPLE_TIMER DT_NODELABEL(timer0)
#endif
#elif defined(CONFIG_COUNTER_TIMER_MAX32)
#define SAMPLE_TIMER DT_NODELABEL(counter0)
#elif defined(CONFIG_COUNTER_WUT_MAX32)
#define SAMPLE_TIMER DT_NODELABEL(counter_wut1)
#elif defined(CONFIG_COUNTER_RA_AGT)
#define SAMPLE_TIMER DT_NODELABEL(counter0)
#elif defined(CONFIG_COUNTER_RENESAS_RZ_GTM)
#define SAMPLE_TIMER DT_INST(0, renesas_rz_gtm_counter)
#elif defined(CONFIG_COUNTER_CC23X0_RTC)
#define SAMPLE_TIMER DT_NODELABEL(rtc0)
#elif defined(CONFIG_COUNTER_RENESAS_RZ_CMTW)
#define SAMPLE_TIMER DT_INST(0, renesas_rz_cmtw_counter)
#elif defined(CONFIG_COUNTER_MCHP_SAM_PIT64B)
#define SAMPLE_TIMER DT_NODELABEL(pit64b1)
#undef ALARM_FLAGS
#define ALARM_FLAGS COUNTER_ALARM_CFG_ABSOLUTE
#elif defined(CONFIG_COUNTER_MCHP_TC_G2)
#define SAMPLE_TIMER DT_NODELABEL(tc0_ch0)
#elif defined(CONFIG_COUNTER_MCUX_RTC_JDP)
#define SAMPLE_TIMER DT_NODELABEL(rtc)
#elif defined(CONFIG_COUNTER_MCUX_RTC)
#define SAMPLE_TIMER DT_NODELABEL(rtc)
#elif defined(CONFIG_COUNTER_RENESAS_RZA2M_OSTM)
#define SAMPLE_TIMER DT_INST(0, renesas_rza2m_ostm_counter)
#elif defined(CONFIG_SOC_FAMILY_MICROCHIP_PIC32CX_SG)
#define SAMPLE_TIMER DT_ALIAS(counter)
#elif defined(CONFIG_SOC_FAMILY_MICROCHIP_PIC32CM_JH)
#define SAMPLE_TIMER DT_ALIAS(counter)
#elif defined(CONFIG_COUNTER_ITE_IT51XXX)
#define SAMPLE_TIMER DT_NODELABEL(counter0)
#elif defined(CONFIG_SOC_SERIES_MEC15XX)
#define SAMPLE_TIMER DT_NODELABEL(timer4)
#elif defined(CONFIG_SOC_SERIES_MEC172X)
#define SAMPLE_TIMER DT_NODELABEL(timer4)
#elif defined(CONFIG_SOC_MEC1753_QSZ)
#define SAMPLE_TIMER DT_NODELABEL(timer4)
#else
#error Unable to find a counter device node in devicetree
#endif

static void test_counter_interrupt_fn(const struct device *counter_dev,
				      uint8_t chan_id, uint32_t ticks,
				      void *user_data)
{
	struct counter_alarm_cfg *config = user_data;
	uint32_t now_ticks;
	uint64_t now_usec;
	int now_sec;
	int err;

	err = counter_get_value(counter_dev, &now_ticks);
	if (!counter_is_counting_up(counter_dev)) {
		now_ticks = counter_get_top_value(counter_dev) - now_ticks;
	}

	if (err) {
		printk("Failed to read counter value (err %d)", err);
		return;
	}

	now_usec = counter_ticks_to_us(counter_dev, now_ticks);
	now_sec = (int)(now_usec / USEC_PER_SEC);

	printk("!!! Alarm !!!\n");
	printk("Now: %u\n", now_sec);

	/*
	 * Double the period. Past half the counter top value the next
	 * double would not fit, so start again from the original delay.
	 */
	if (config->ticks > (counter_get_top_value(counter_dev) / 2U)) {
		config->ticks = counter_us_to_ticks(counter_dev, DELAY);
	} else {
		config->ticks = config->ticks * 2U;
	}

	printk("Set alarm in %u sec (%u ticks)\n",
	       (uint32_t)(counter_ticks_to_us(counter_dev,
					   config->ticks) / USEC_PER_SEC),
	       config->ticks);

	err = counter_set_channel_alarm(counter_dev, ALARM_CHANNEL_ID,
					user_data);
	if (err != 0) {
		printk("Alarm could not be set\n");
	}
}

int main(void)
{
	const struct device *const counter_dev = DEVICE_DT_GET(SAMPLE_TIMER);
	int err;

	printk("Counter alarm sample\n\n");

	if (!device_is_ready(counter_dev)) {
		printk("device not ready.\n");
		return 0;
	}

	counter_start(counter_dev);

	alarm_cfg.flags = ALARM_FLAGS;
	alarm_cfg.ticks = counter_us_to_ticks(counter_dev, DELAY);
	alarm_cfg.callback = test_counter_interrupt_fn;
	alarm_cfg.user_data = &alarm_cfg;

	err = counter_set_channel_alarm(counter_dev, ALARM_CHANNEL_ID,
					&alarm_cfg);
	printk("Set alarm in %u sec (%u ticks)\n",
	       (uint32_t)(counter_ticks_to_us(counter_dev,
					   alarm_cfg.ticks) / USEC_PER_SEC),
	       alarm_cfg.ticks);

	if (-EINVAL == err) {
		printk("Alarm settings invalid\n");
	} else if (-ENOTSUP == err) {
		printk("Alarm setting request not supported\n");
	} else if (err != 0) {
		printk("Error\n");
	}

	while (1) {
		k_sleep(K_FOREVER);
	}
	return 0;
}

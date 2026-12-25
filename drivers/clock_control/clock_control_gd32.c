/*
 * Copyright (c) 2022 Teslabs Engineering S.L.
 * Copyright (c) 2026 GigaDevice Semiconductor Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT gd_gd32_cctl

#include <stdint.h>

#include <zephyr/arch/cpu.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/clock_control/gd32.h>

#include <gd32_regs.h>

/** RCU offset (from id cell) */
#define GD32_CLOCK_ID_OFFSET(id) (((id) >> 6U) & 0xFFU)
/** RCU configuration bit (from id cell) */
#define GD32_CLOCK_ID_BIT(id)	 ((id)&0x1FU)

/* Series with a DTS-configured clock tree describe HCLK on the rcu node */
#if DT_NODE_HAS_PROP(DT_NODELABEL(rcu), clock_frequency)
#define CPU_FREQ         DT_PROP(DT_NODELABEL(rcu), clock_frequency)
/* GD32H7 core runs on CK_SYS, so its rcu clock-frequency is not HCLK */
#if !defined(CONFIG_SOC_SERIES_GD32H73X_75X)
#define CPU_FREQ_IS_HCLK 1
#endif
#else
#define CPU_FREQ DT_PROP(DT_PATH(cpus, cpu_0), clock_frequency)
#endif

/* GD32H7 CPU_FREQ is CK_SYS, APB and timer clocks derive from CK_AHB */
#if defined(CONFIG_SOC_SERIES_GD32H73X_75X)
#define APB_BASE_FREQ ahb_freq
#else
#define APB_BASE_FREQ CPU_FREQ
#endif

#if !defined(CPU_FREQ_IS_HCLK)
/** AHB prescaler exponents */
static const uint8_t ahb_exp[16] = {
	0U, 0U, 0U, 0U, 0U, 0U, 0U, 0U, 1U, 2U, 3U, 4U, 6U, 7U, 8U, 9U,
};
#endif

/** APB1 prescaler exponents */
static const uint8_t apb1_exp[8] = {
	0U, 0U, 0U, 0U, 1U, 2U, 3U, 4U,
};

#if !defined(CONFIG_SOC_SERIES_GD32C2X1)
/** APB2 prescaler exponents */
static const uint8_t apb2_exp[8] = {
	0U, 0U, 0U, 0U, 1U, 2U, 3U, 4U,
};
#endif

#if defined(CONFIG_SOC_SERIES_GD32H73X_75X)
/** APB3 prescaler exponents */
static const uint8_t apb3_exp[8] = {0U, 0U, 0U, 0U, 1U, 2U, 3U, 4U};
/** APB4 prescaler exponents */
static const uint8_t apb4_exp[8] = {0U, 0U, 0U, 0U, 1U, 2U, 3U, 4U};
#endif

struct clock_control_gd32_config {
	uint32_t base;
};

#if DT_HAS_COMPAT_STATUS_OKAY(gd_gd32_timer)
/* timer identifiers */
#define TIMER_ID_OR_NONE(nodelabel)                                            \
	COND_CODE_1(DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(nodelabel)),          \
		    (DT_CLOCKS_CELL(DT_NODELABEL(nodelabel), id),), ())

static const uint16_t timer_ids[] = {
	TIMER_ID_OR_NONE(timer0)  /* */
	TIMER_ID_OR_NONE(timer1)  /* */
	TIMER_ID_OR_NONE(timer2)  /* */
	TIMER_ID_OR_NONE(timer3)  /* */
	TIMER_ID_OR_NONE(timer4)  /* */
	TIMER_ID_OR_NONE(timer5)  /* */
	TIMER_ID_OR_NONE(timer6)  /* */
	TIMER_ID_OR_NONE(timer7)  /* */
	TIMER_ID_OR_NONE(timer8)  /* */
	TIMER_ID_OR_NONE(timer9)  /* */
	TIMER_ID_OR_NONE(timer10) /* */
	TIMER_ID_OR_NONE(timer11) /* */
	TIMER_ID_OR_NONE(timer12) /* */
	TIMER_ID_OR_NONE(timer13) /* */
	TIMER_ID_OR_NONE(timer14) /* */
	TIMER_ID_OR_NONE(timer15) /* */
	TIMER_ID_OR_NONE(timer16) /* */
#if defined(CONFIG_SOC_SERIES_GD32H73X_75X)
	TIMER_ID_OR_NONE(timer22) /* */
	TIMER_ID_OR_NONE(timer23) /* */
	TIMER_ID_OR_NONE(timer30) /* */
	TIMER_ID_OR_NONE(timer31) /* */
	TIMER_ID_OR_NONE(timer40) /* */
	TIMER_ID_OR_NONE(timer41) /* */
	TIMER_ID_OR_NONE(timer42) /* */
	TIMER_ID_OR_NONE(timer43) /* */
	TIMER_ID_OR_NONE(timer44) /* */
	TIMER_ID_OR_NONE(timer50) /* */
	TIMER_ID_OR_NONE(timer51) /* */
#endif
};
#endif /* DT_HAS_COMPAT_STATUS_OKAY(gd_gd32_timer) */

static int clock_control_gd32_on(const struct device *dev,
				 clock_control_subsys_t sys)
{
	const struct clock_control_gd32_config *config = dev->config;
	uint16_t id = *(uint16_t *)sys;

	sys_set_bit(config->base + GD32_CLOCK_ID_OFFSET(id),
		    GD32_CLOCK_ID_BIT(id));

	return 0;
}

static int clock_control_gd32_off(const struct device *dev,
				  clock_control_subsys_t sys)
{
	const struct clock_control_gd32_config *config = dev->config;
	uint16_t id = *(uint16_t *)sys;

	sys_clear_bit(config->base + GD32_CLOCK_ID_OFFSET(id),
		      GD32_CLOCK_ID_BIT(id));

	return 0;
}

static int clock_control_gd32_get_rate(const struct device *dev,
				       clock_control_subsys_t sys,
				       uint32_t *rate)
{
	const struct clock_control_gd32_config *config = dev->config;
	uint16_t id = *(uint16_t *)sys;
	uint32_t cfg;
	uint32_t ahb_freq;
	uint8_t psc = 0U;

	cfg = sys_read32(config->base + RCU_CFG0_OFFSET);
#if defined(CPU_FREQ_IS_HCLK)
	/* CPU_FREQ already is HCLK, so the AHB prescaler must not be applied again */
	ahb_freq = CPU_FREQ;
#else
	psc = (cfg & RCU_CFG0_AHBPSC_MSK) >> RCU_CFG0_AHBPSC_POS;
	ahb_freq = CPU_FREQ >> ahb_exp[psc];
#endif

	switch (GD32_CLOCK_ID_OFFSET(id)) {
#if defined(CONFIG_SOC_SERIES_GD32F4XX) || defined(CONFIG_SOC_SERIES_GD32C2X1) ||                  \
	defined(CONFIG_SOC_SERIES_GD32F527) || defined(CONFIG_SOC_SERIES_GD32H73X_75X)
	case RCU_AHB1EN_OFFSET:
	case RCU_AHB2EN_OFFSET:
#if defined(CONFIG_SOC_SERIES_GD32F4XX) || defined(CONFIG_SOC_SERIES_GD32H73X_75X)
	case RCU_AHB3EN_OFFSET:
#endif
#if defined(CONFIG_SOC_SERIES_GD32H73X_75X)
	case RCU_AHB4EN_OFFSET:
#endif
#else
	case RCU_AHBEN_OFFSET:
#endif
		*rate = ahb_freq;
		break;
	case RCU_APB1EN_OFFSET:
#if !defined(CONFIG_SOC_SERIES_GD32VF103) && !defined(CONFIG_SOC_SERIES_GD32A50X) &&               \
	!defined(CONFIG_SOC_SERIES_GD32L23X) && !defined(CONFIG_SOC_SERIES_GD32C2X1) &&            \
	!defined(CONFIG_SOC_SERIES_GD32H73X_75X)
	case RCU_ADDAPB1EN_OFFSET:
#endif
		psc = (cfg & RCU_CFG0_APB1PSC_MSK) >> RCU_CFG0_APB1PSC_POS;
		*rate = APB_BASE_FREQ >> apb1_exp[psc];
		break;
#if !defined(CONFIG_SOC_SERIES_GD32C2X1)
	case RCU_APB2EN_OFFSET:
		psc = (cfg & RCU_CFG0_APB2PSC_MSK) >> RCU_CFG0_APB2PSC_POS;
		*rate = APB_BASE_FREQ >> apb2_exp[psc];
		break;
#endif
#if defined(CONFIG_SOC_SERIES_GD32H73X_75X)
	case RCU_APB3EN_OFFSET:
		psc = (cfg & RCU_CFG0_APB3PSC_MSK) >> RCU_CFG0_APB3PSC_POS;
		*rate = APB_BASE_FREQ >> apb3_exp[psc];
		break;
	case RCU_APB4EN_OFFSET:
		psc = (cfg & RCU_CFG0_APB4PSC_MSK) >> RCU_CFG0_APB4PSC_POS;
		*rate = APB_BASE_FREQ >> apb4_exp[psc];
		break;
#endif
	default:
		return -ENOTSUP;
	}

#if DT_HAS_COMPAT_STATUS_OKAY(gd_gd32_timer)
	/* handle timer clocks */
	for (size_t i = 0U; i < ARRAY_SIZE(timer_ids); i++) {
		if (id != timer_ids[i]) {
			continue;
		}

#if defined(CONFIG_SOC_SERIES_GD32F4XX) || defined(CONFIG_SOC_SERIES_GD32F527) ||                  \
	defined(CONFIG_SOC_SERIES_GD32H73X_75X)
		uint32_t cfg1 = sys_read32(config->base + RCU_CFG1_OFFSET);

		/*
		 * The TIMERSEL bit in RCU_CFG1 controls the clock frequency of
		 * all the timers connected to the APB1 and APB2 domains.
		 *
		 * Up to a certain threshold value of APB{1,2} prescaler, timer
		 * clock equals to CK_AHB. This threshold value depends on
		 * TIMERSEL setting (2 if TIMERSEL=0, 4 if TIMERSEL=1). Above
		 * threshold, timer clock is set to a multiple of the APB
		 * domain clock CK_APB{1,2} (2 if TIMERSEL=0, 4 if TIMERSEL=1).
		 */

		/* TIMERSEL = 0 */
		if ((cfg1 & RCU_CFG1_TIMERSEL_MSK) == 0U) {
			if (psc <= 2U) {
				*rate = APB_BASE_FREQ;
			} else {
				*rate *= 2U;
			}
		/* TIMERSEL = 1 */
		} else {
			if (psc <= 4U) {
				*rate = APB_BASE_FREQ;
			} else {
				*rate *= 4U;
			}
		}
#else
		/*
		 * psc is the raw APB prescaler encoding in RCU_CFG0:
		 * 0..3 select CK_AHB (divide by 1), 4..7 select a divided
		 * clock. Timer clocks run at the APB domain frequency only
		 * when the APB bus is not divided, otherwise at twice that
		 * frequency.
		 */
		if (psc >= 4U) {
			*rate *= 2U;
		}
#endif /* CONFIG_SOC_SERIES_GD32F4XX || CONFIG_SOC_SERIES_GD32F527 */
	}
#endif /* DT_HAS_COMPAT_STATUS_OKAY(gd_gd32_timer) */

	return 0;
}

static enum clock_control_status
clock_control_gd32_get_status(const struct device *dev,
			      clock_control_subsys_t sys)
{
	const struct clock_control_gd32_config *config = dev->config;
	uint16_t id = *(uint16_t *)sys;

	if (sys_test_bit(config->base + GD32_CLOCK_ID_OFFSET(id),
			 GD32_CLOCK_ID_BIT(id)) != 0) {
		return CLOCK_CONTROL_STATUS_ON;
	}

	return CLOCK_CONTROL_STATUS_OFF;
}

static DEVICE_API(clock_control, clock_control_gd32_api) = {
	.on = clock_control_gd32_on,
	.off = clock_control_gd32_off,
	.get_rate = clock_control_gd32_get_rate,
	.get_status = clock_control_gd32_get_status,
};

static const struct clock_control_gd32_config config = {
	.base = DT_REG_ADDR(DT_INST_PARENT(0)),
};

DEVICE_DT_INST_DEFINE(0, NULL, NULL, NULL, &config, PRE_KERNEL_1,
		      CONFIG_CLOCK_CONTROL_INIT_PRIORITY,
		      &clock_control_gd32_api);

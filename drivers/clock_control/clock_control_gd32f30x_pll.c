/*
 * Copyright (c) 2026 Zhanfei Wang <hkdwzfy@gmail.com>
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>

#include <gd32_pmu.h>
#include <gd32_rcu.h>

#define GD32_RCU_NODE   DT_NODELABEL(rcu)
#define GD32_PLL_NODE   DT_NODELABEL(pll)
#define GD32_HXTAL_NODE DT_NODELABEL(hxtal)
#define GD32_IRC8M_NODE DT_NODELABEL(irc8m)

#define GD32_HXTAL_FREQ DT_PROP_OR(GD32_HXTAL_NODE, clock_frequency, 0)
#define GD32_IRC8M_FREQ DT_PROP_OR(GD32_IRC8M_NODE, clock_frequency, IRC8M_VALUE)

/* System clock source from the rcu clocks phandle, IRC8M when absent */
#if DT_NODE_HAS_PROP(GD32_RCU_NODE, clocks)
#if DT_NODE_HAS_COMPAT(DT_CLOCKS_CTLR(GD32_RCU_NODE), gd_gd32f30x_pll_clock)
#define GD32_CKSYS_IS_PLL 1
#elif DT_NODE_HAS_COMPAT(DT_CLOCKS_CTLR(GD32_RCU_NODE), gd_gd32_hxtal_clock)
#define GD32_CKSYS_IS_HXTAL 1
#define GD32_USES_HXTAL     1
#elif DT_SAME_NODE(DT_CLOCKS_CTLR(GD32_RCU_NODE), GD32_IRC8M_NODE)
#define GD32_USES_IRC8M 1
#else
#error "rcu clocks must reference pll, hxtal or irc8m"
#endif
#endif

/* PLL input source from the pll clocks phandle */
#if defined(GD32_CKSYS_IS_PLL)
#if DT_NODE_HAS_COMPAT(DT_CLOCKS_CTLR(GD32_PLL_NODE), gd_gd32_hxtal_clock)
#define GD32_PLL_SRC     RCU_PLLSRC_HXTAL_IRC48M
#define GD32_PLL_IN_FREQ GD32_HXTAL_FREQ
#define GD32_USES_HXTAL  1
#define GD32_PLL_PREDV0  DT_PROP(GD32_PLL_NODE, pll_predv0)
#elif DT_SAME_NODE(DT_CLOCKS_CTLR(GD32_PLL_NODE), GD32_IRC8M_NODE)
#define GD32_PLL_SRC     RCU_PLLSRC_IRC8M_DIV2
#define GD32_PLL_IN_FREQ GD32_IRC8M_FREQ
#define GD32_USES_IRC8M  1
#else
#error "pll clocks must reference hxtal or irc8m"
#endif
#endif

/* SYSCLK as programmed below, f(CK_PLL) = f(in) / 2 * pll-mul for IRC8M,
 * or f(in) / pll-predv0 * pll-mul for HXTAL.
 */
#if defined(GD32_CKSYS_IS_PLL)
#if defined(GD32_USES_HXTAL)
#define GD32_PLL_DIV GD32_PLL_PREDV0
#else
#define GD32_PLL_DIV 2
#endif
#define GD32_CKSYS_FREQ ((GD32_PLL_IN_FREQ / GD32_PLL_DIV) * DT_PROP(GD32_PLL_NODE, pll_mul))
#elif defined(GD32_CKSYS_IS_HXTAL)
#define GD32_CKSYS_FREQ GD32_HXTAL_FREQ
#else
#define GD32_CKSYS_FREQ GD32_IRC8M_FREQ
#endif

#if defined(GD32_CKSYS_IS_PLL)
BUILD_ASSERT(DT_NODE_HAS_STATUS_OKAY(GD32_PLL_NODE),
	     "pll node must be enabled when it drives the system clock");
BUILD_ASSERT(IN_RANGE(DT_PROP(GD32_PLL_NODE, pll_mul), 2, 32),
	     "PLL multiplication factor must be within 2..32");
#endif

#if defined(GD32_USES_HXTAL)
BUILD_ASSERT(DT_NODE_HAS_STATUS_OKAY(GD32_HXTAL_NODE),
	     "hxtal node must be enabled when it feeds the clock tree");
#endif

#if defined(GD32_USES_IRC8M)
BUILD_ASSERT(DT_NODE_HAS_STATUS_OKAY(GD32_IRC8M_NODE),
	     "irc8m node must be enabled when it feeds the clock tree");
#endif

BUILD_ASSERT(GD32_CKSYS_FREQ <= MHZ(120), "system clock exceeds 120 MHz");

/* The kernel and clock_control_gd32 use the rcu clock-frequency as HCLK */
BUILD_ASSERT(GD32_CKSYS_FREQ / DT_PROP(GD32_RCU_NODE, ahb_prescaler) ==
		     DT_PROP(GD32_RCU_NODE, clock_frequency),
	     "rcu clock-frequency does not match the configured clock tree");

/* Bus limits from the GD32F303 datasheet */
BUILD_ASSERT(DT_PROP(GD32_RCU_NODE, clock_frequency) / DT_PROP(GD32_RCU_NODE, apb1_prescaler) <=
		     MHZ(60),
	     "APB1 clock exceeds 60 MHz");
BUILD_ASSERT(DT_PROP(GD32_RCU_NODE, clock_frequency) / DT_PROP(GD32_RCU_NODE, apb2_prescaler) <=
		     MHZ(120),
	     "APB2 clock exceeds 120 MHz");

struct gd32_pll_config {
#if defined(GD32_CKSYS_IS_PLL)
	uint32_t pll_src;
	uint32_t pll_mul;
	uint32_t pll_predv0;
#endif
	uint16_t ahb_psc;
	uint16_t apb1_psc;
	uint16_t apb2_psc;
};

/* Map the PLL multiplication factor to the HAL RCU_PLL_MUL* encoding. */
static uint32_t gd32f30x_pll_mul_to_reg(uint32_t mul)
{
	if (mul <= 16U) {
		return CFG0_PLLMF(mul - 2U);
	}
	return PLLMF_4 | CFG0_PLLMF(mul - 17U);
}

/* Map divider value to HAL AHB prescaler encoding. */
static uint32_t gd32_ahb_psc_to_reg(uint16_t psc)
{
	switch (psc) {
	case 1U:
		return RCU_AHB_CKSYS_DIV1;
	case 2U:
		return RCU_AHB_CKSYS_DIV2;
	case 4U:
		return RCU_AHB_CKSYS_DIV4;
	case 8U:
		return RCU_AHB_CKSYS_DIV8;
	case 16U:
		return RCU_AHB_CKSYS_DIV16;
	case 64U:
		return RCU_AHB_CKSYS_DIV64;
	case 128U:
		return RCU_AHB_CKSYS_DIV128;
	case 256U:
		return RCU_AHB_CKSYS_DIV256;
	case 512U:
		return RCU_AHB_CKSYS_DIV512;
	default:
		return UINT32_MAX;
	}
}

/* Map divider value to HAL APB1 prescaler encoding. */
static uint32_t gd32_apb1_psc_to_reg(uint16_t psc)
{
	switch (psc) {
	case 1U:
		return RCU_APB1_CKAHB_DIV1;
	case 2U:
		return RCU_APB1_CKAHB_DIV2;
	case 4U:
		return RCU_APB1_CKAHB_DIV4;
	case 8U:
		return RCU_APB1_CKAHB_DIV8;
	case 16U:
		return RCU_APB1_CKAHB_DIV16;
	default:
		return UINT32_MAX;
	}
}

/* Map divider value to HAL APB2 prescaler encoding. */
static uint32_t gd32_apb2_psc_to_reg(uint16_t psc)
{
	switch (psc) {
	case 1U:
		return RCU_APB2_CKAHB_DIV1;
	case 2U:
		return RCU_APB2_CKAHB_DIV2;
	case 4U:
		return RCU_APB2_CKAHB_DIV4;
	case 8U:
		return RCU_APB2_CKAHB_DIV8;
	case 16U:
		return RCU_APB2_CKAHB_DIV16;
	default:
		return UINT32_MAX;
	}
}

static uint32_t gd32f30x_cksys_src(void)
{
#if defined(GD32_CKSYS_IS_PLL)
	return RCU_CKSYSSRC_PLL;
#elif defined(GD32_CKSYS_IS_HXTAL)
	return RCU_CKSYSSRC_HXTAL;
#else
	return RCU_CKSYSSRC_IRC8M;
#endif
}

static uint32_t gd32f30x_cksys_scss(void)
{
#if defined(GD32_CKSYS_IS_PLL)
	return RCU_SCSS_PLL;
#elif defined(GD32_CKSYS_IS_HXTAL)
	return RCU_SCSS_HXTAL;
#else
	return RCU_SCSS_IRC8M;
#endif
}

static int gd32_pll_init(const struct device *dev)
{
	const struct gd32_pll_config *config = dev->config;
	const uint32_t ahb_psc = gd32_ahb_psc_to_reg(config->ahb_psc);
	const uint32_t apb1_psc = gd32_apb1_psc_to_reg(config->apb1_psc);
	const uint32_t apb2_psc = gd32_apb2_psc_to_reg(config->apb2_psc);

	if ((ahb_psc == UINT32_MAX) || (apb1_psc == UINT32_MAX) || (apb2_psc == UINT32_MAX)) {
		return -EINVAL;
	}

	/* No timeout: failures cannot be reported this early, so hang for debug */
#if defined(GD32_USES_HXTAL)
	if (DT_PROP(GD32_HXTAL_NODE, hxtal_bypass)) {
		RCU_CTL |= RCU_CTL_HXTALBPS;
	}

	RCU_CTL |= RCU_CTL_HXTALEN;
	while ((RCU_CTL & RCU_CTL_HXTALSTB) == 0U) {
	}
#endif

	/* Enable the PMU clock and configure the LDO output voltage. */
	rcu_periph_clock_enable(RCU_PMU);
	PMU_CTL |= PMU_CTL_LDOVS;

	/* Configure AHB, APB1 and APB2 prescalers. */
	rcu_ahb_clock_config(ahb_psc);
	rcu_apb1_clock_config(apb1_psc);
	rcu_apb2_clock_config(apb2_psc);

#if defined(GD32_CKSYS_IS_PLL)
#if defined(GD32_USES_HXTAL)
	rcu_predv0_config(config->pll_predv0 == 2U ? RCU_PREDV0_DIV2 : RCU_PREDV0_DIV1);
#endif
	rcu_pll_config(config->pll_src, gd32f30x_pll_mul_to_reg(config->pll_mul));

	RCU_CTL |= RCU_CTL_PLLEN;
	while ((RCU_CTL & RCU_CTL_PLLSTB) == 0U) {
	}

	/* High-driver mode is needed for SYSCLK up to 120 MHz */
	PMU_CTL |= PMU_CTL_HDEN;
	while ((PMU_CS & PMU_CS_HDRF) == 0U) {
	}

	PMU_CTL |= PMU_CTL_HDS;
	while ((PMU_CS & PMU_CS_HDSRF) == 0U) {
	}
#endif

	rcu_system_clock_source_config(gd32f30x_cksys_src());
	while (gd32f30x_cksys_scss() != (RCU_CFG0 & RCU_CFG0_SCSS)) {
	}

	/* Update SystemCoreClock from the actual SYSCLK/AHB configuration. */
	SystemCoreClockUpdate();

	return 0;
}

static const struct gd32_pll_config gd32_pll_cfg = {
#if defined(GD32_CKSYS_IS_PLL)
	.pll_src = GD32_PLL_SRC,
	.pll_mul = DT_PROP(GD32_PLL_NODE, pll_mul),
#if defined(GD32_USES_HXTAL)
	.pll_predv0 = GD32_PLL_PREDV0,
#endif
#endif
	.ahb_psc = DT_PROP(GD32_RCU_NODE, ahb_prescaler),
	.apb1_psc = DT_PROP(GD32_RCU_NODE, apb1_prescaler),
	.apb2_psc = DT_PROP(GD32_RCU_NODE, apb2_prescaler),
};

DEVICE_DT_DEFINE(DT_NODELABEL(rcu), gd32_pll_init, NULL, NULL, &gd32_pll_cfg, PRE_KERNEL_1,
		 CONFIG_CLOCK_CONTROL_INIT_PRIORITY, NULL);

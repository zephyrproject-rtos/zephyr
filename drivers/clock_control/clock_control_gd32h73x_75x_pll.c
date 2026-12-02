/*
 * Copyright (c) 2026 GigaDevice Semiconductor Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>

#include <gd32_pmu.h>
#include <gd32_rcu.h>
#include <gd32_syscfg.h>

#define GD32_RCU_NODE    DT_NODELABEL(rcu)
#define GD32_PLL0_NODE   DT_NODELABEL(pll0)
#define GD32_HXTAL_NODE  DT_NODELABEL(hxtal)
#define GD32_IRC64M_NODE DT_NODELABEL(irc64m)

#define GD32_HXTAL_FREQ DT_PROP_OR(GD32_HXTAL_NODE, clock_frequency, 0)

/* System clock source from the rcu clocks phandle, IRC64MDIV when absent */
#if DT_NODE_HAS_PROP(GD32_RCU_NODE, clocks)
#if DT_SAME_NODE(DT_CLOCKS_CTLR(GD32_RCU_NODE), GD32_PLL0_NODE)
#define GD32_CKSYS_IS_PLL0 1
#elif DT_SAME_NODE(DT_CLOCKS_CTLR(GD32_RCU_NODE), GD32_HXTAL_NODE)
#define GD32_CKSYS_IS_HXTAL 1
#define GD32_USES_HXTAL     1
#elif DT_SAME_NODE(DT_CLOCKS_CTLR(GD32_RCU_NODE), GD32_IRC64M_NODE)
#define GD32_USES_IRC64M 1
#else
#error "rcu clocks must reference pll0, hxtal or irc64m"
#endif
#endif

#if defined(GD32_CKSYS_IS_PLL0)
#define GD32_CKSYS_SRC  RCU_CKSYSSRC_PLL0P
#define GD32_CKSYS_SCSS RCU_SCSS_PLL0P
#elif defined(GD32_CKSYS_IS_HXTAL)
#define GD32_CKSYS_SRC  RCU_CKSYSSRC_HXTAL
#define GD32_CKSYS_SCSS RCU_SCSS_HXTAL
#else
#define GD32_CKSYS_SRC  RCU_CKSYSSRC_IRC64MDIV
#define GD32_CKSYS_SCSS RCU_SCSS_IRC64MDIV
#endif

/* PLL input source from the pll0 clocks phandle, IRC64MDIV stays at /1 */
#if defined(GD32_CKSYS_IS_PLL0)
#if DT_SAME_NODE(DT_CLOCKS_CTLR(GD32_PLL0_NODE), GD32_HXTAL_NODE)
#define GD32_PLL_SRC     RCU_PLLSRC_HXTAL
#define GD32_PLL_IN_FREQ GD32_HXTAL_FREQ
#define GD32_USES_HXTAL  1
#elif DT_SAME_NODE(DT_CLOCKS_CTLR(GD32_PLL0_NODE), GD32_IRC64M_NODE)
#define GD32_PLL_SRC     RCU_PLLSRC_IRC64MDIV
#define GD32_PLL_IN_FREQ IRC64M_VALUE
#define GD32_USES_IRC64M 1
#else
#error "pll0 clocks must reference hxtal or irc64m"
#endif
#endif

/* CK_SYS as programmed below, f(PLL0P) = f(in) / PSC * N / P */
#if defined(GD32_CKSYS_IS_PLL0)
#define GD32_PLL0_REF_FREQ (GD32_PLL_IN_FREQ / DT_PROP(GD32_PLL0_NODE, pll_psc))
/* Multiply before dividing so a non-integer VCO input does not lose precision */
#define GD32_PLL0_VCO_FREQ                                                                         \
	((uint64_t)GD32_PLL_IN_FREQ * DT_PROP(GD32_PLL0_NODE, pll_n) /                             \
	 DT_PROP(GD32_PLL0_NODE, pll_psc))
#define GD32_CKSYS_FREQ (GD32_PLL0_VCO_FREQ / DT_PROP(GD32_PLL0_NODE, pll_p))

#define GD32_PLL0_RNG                                                                              \
	((GD32_PLL0_REF_FREQ < MHZ(2))   ? RCU_PLL0RNG_1M_2M                                       \
	 : (GD32_PLL0_REF_FREQ < MHZ(4)) ? RCU_PLL0RNG_2M_4M                                       \
	 : (GD32_PLL0_REF_FREQ < MHZ(8)) ? RCU_PLL0RNG_4M_8M                                       \
					 : RCU_PLL0RNG_8M_16M)
/* Prefer the wide VCO (192-836 MHz) as the HAL does, the narrow one is 150-420 MHz */
#define GD32_PLL0_VCO_SEL                                                                          \
	((GD32_PLL0_VCO_FREQ >= MHZ(192)) ? RCU_PLL0VCO_192M_836M : RCU_PLL0VCO_150M_420M)
#elif defined(GD32_CKSYS_IS_HXTAL)
#define GD32_CKSYS_FREQ GD32_HXTAL_FREQ
#else
#define GD32_CKSYS_FREQ IRC64M_VALUE
#endif

#define GD32_AHB_FREQ (GD32_CKSYS_FREQ / DT_PROP(GD32_RCU_NODE, ahb_prescaler))

#if defined(GD32_CKSYS_IS_PLL0)
BUILD_ASSERT(DT_NODE_HAS_STATUS_OKAY(GD32_PLL0_NODE),
	     "pll0 node must be enabled when it drives the system clock");
/* PLL operating ranges from the GD32H73x/75x HAL (RCU_PLLALL) */
BUILD_ASSERT(IN_RANGE(GD32_PLL_IN_FREQ, MHZ(1) * DT_PROP(GD32_PLL0_NODE, pll_psc),
		      MHZ(16) * DT_PROP(GD32_PLL0_NODE, pll_psc)),
	     "PLL0 VCO input must be within 1-16 MHz");
BUILD_ASSERT(IN_RANGE(GD32_PLL0_VCO_FREQ, MHZ(150), MHZ(836)),
	     "PLL0 VCO output must be within 150-836 MHz");
#endif

#if defined(GD32_USES_HXTAL)
BUILD_ASSERT(DT_NODE_HAS_STATUS_OKAY(GD32_HXTAL_NODE),
	     "hxtal node must be enabled when it feeds the clock tree");
#endif

#if defined(GD32_USES_IRC64M)
BUILD_ASSERT(DT_NODE_HAS_STATUS_OKAY(GD32_IRC64M_NODE),
	     "irc64m node must be enabled when it feeds the clock tree");
#endif

BUILD_ASSERT(GD32_CKSYS_FREQ <= MHZ(600), "system clock exceeds 600 MHz");

/* The kernel and clock_control_gd32 use the rcu clock-frequency as CK_SYS */
BUILD_ASSERT(GD32_CKSYS_FREQ == DT_PROP(GD32_RCU_NODE, clock_frequency),
	     "rcu clock-frequency does not match the configured clock tree");

/* Bus limits of the GD32H73x/75x */
BUILD_ASSERT(GD32_AHB_FREQ <= MHZ(300), "AHB clock exceeds 300 MHz");
BUILD_ASSERT(GD32_AHB_FREQ / DT_PROP(GD32_RCU_NODE, apb1_prescaler) <= MHZ(150),
	     "APB1 clock exceeds 150 MHz");
BUILD_ASSERT(GD32_AHB_FREQ / DT_PROP(GD32_RCU_NODE, apb2_prescaler) <= MHZ(300),
	     "APB2 clock exceeds 300 MHz");
BUILD_ASSERT(GD32_AHB_FREQ / DT_PROP(GD32_RCU_NODE, apb3_prescaler) <= MHZ(150),
	     "APB3 clock exceeds 150 MHz");
BUILD_ASSERT(GD32_AHB_FREQ / DT_PROP(GD32_RCU_NODE, apb4_prescaler) <= MHZ(150),
	     "APB4 clock exceeds 150 MHz");

/* Optional power setup, absent properties keep the reset state like the HAL */
#define GD32_PMU_SUPPLY_LDO         PMU_LDO_SUPPLY
#define GD32_PMU_SUPPLY_DIRECT_SMPS PMU_DIRECT_SMPS_SUPPLY
#define GD32_PMU_SUPPLY_BYPASS      PMU_BYPASS

#define GD32_PMU_SUPPLY UTIL_CAT(GD32_PMU_SUPPLY_, DT_STRING_UPPER_TOKEN(GD32_RCU_NODE, pmu_supply))
#define GD32_PMU_LDOVS  UTIL_CAT(PMU_LDOVS_, DT_PROP(GD32_RCU_NODE, pmu_ldovs))

#if DT_NODE_HAS_PROP(GD32_RCU_NODE, pmu_supply) || DT_NODE_HAS_PROP(GD32_RCU_NODE, pmu_ldovs)
#define GD32_PMU_CONFIGURED 1
#endif

/* TCM needs a wait state when CK_SYS is above this frequency */
#define GD32_TCM_WAITSTATE_FREQ MHZ(300)

/* Prescaler encodings come from the HAL, binding enums keep the names valid */
#define GD32_AHB_PSC  UTIL_CAT(RCU_AHB_CKSYS_DIV, DT_PROP(GD32_RCU_NODE, ahb_prescaler))
#define GD32_APB1_PSC UTIL_CAT(RCU_APB1_CKAHB_DIV, DT_PROP(GD32_RCU_NODE, apb1_prescaler))
#define GD32_APB2_PSC UTIL_CAT(RCU_APB2_CKAHB_DIV, DT_PROP(GD32_RCU_NODE, apb2_prescaler))
#define GD32_APB3_PSC UTIL_CAT(RCU_APB3_CKAHB_DIV, DT_PROP(GD32_RCU_NODE, apb3_prescaler))
#define GD32_APB4_PSC UTIL_CAT(RCU_APB4_CKAHB_DIV, DT_PROP(GD32_RCU_NODE, apb4_prescaler))

struct gd32h73x_75x_pll_config {
#if defined(GD32_CKSYS_IS_PLL0)
	uint32_t pll_psc;
	uint32_t pll_n;
	uint32_t pll_p;
	uint32_t pll_q;
	uint32_t pll_r;
#endif
	uint32_t ahb_psc;
	uint32_t apb1_psc;
	uint32_t apb2_psc;
	uint32_t apb3_psc;
	uint32_t apb4_psc;
};

static int gd32h73x_75x_pll_init(const struct device *dev)
{
	const struct gd32h73x_75x_pll_config *config = dev->config;

#if defined(GD32_PMU_CONFIGURED)
	RCU_APB4EN |= RCU_APB4EN_PMUEN;
#endif

#if DT_NODE_HAS_PROP(GD32_RCU_NODE, pmu_supply)
	if (pmu_smps_ldo_supply_config(GD32_PMU_SUPPLY) != SUCCESS) {
		return -EIO;
	}
#endif

#if DT_NODE_HAS_PROP(GD32_RCU_NODE, pmu_ldovs)
	pmu_ldo_output_select(GD32_PMU_LDOVS);
	while ((PMU_CTL3 & PMU_CTL3_VOVRF) == 0U) {
	}
#endif

	/* No timeout: failures cannot be reported this early, so hang for debug */
#if defined(GD32_USES_HXTAL)
	/* An external clock on the HXTAL pin needs bypass before enabling */
	if (DT_PROP(GD32_HXTAL_NODE, hxtal_bypass)) {
		RCU_CTL |= RCU_CTL_HXTALBPS;
	}

	RCU_CTL |= RCU_CTL_HXTALEN;
	while ((RCU_CTL & RCU_CTL_HXTALSTB) == 0U) {
	}
#endif

	/* Insert the TCM wait state before CK_SYS is raised */
	if (GD32_CKSYS_FREQ > GD32_TCM_WAITSTATE_FREQ) {
		RCU_APB4EN |= RCU_APB4EN_SYSCFGEN;
		SYSCFG_SRAMCFG1 |= SYSCFG_SRAMCFG1_TCM_WAITSTATE;
	}

	/* Configure AHB and APB1-4 prescalers. */
	rcu_ahb_clock_config(config->ahb_psc);
	rcu_apb1_clock_config(config->apb1_psc);
	rcu_apb2_clock_config(config->apb2_psc);
	rcu_apb3_clock_config(config->apb3_psc);
	rcu_apb4_clock_config(config->apb4_psc);

#if defined(GD32_CKSYS_IS_PLL0)
	/* Configure PLL0 source, input/VCO range and dividers. */
	rcu_pll_source_config(GD32_PLL_SRC);
	rcu_pll_input_output_clock_range_config(IDX_PLL0, GD32_PLL0_RNG, GD32_PLL0_VCO_SEL);
	if (rcu_pll0_config(config->pll_psc, config->pll_n, config->pll_p, config->pll_q,
			    config->pll_r) != SUCCESS) {
		return -EINVAL;
	}

	rcu_pll_clock_output_enable(RCU_PLL0P | RCU_PLL0Q | RCU_PLL0R);

	RCU_CTL |= RCU_CTL_PLL0EN;
	while ((RCU_CTL & RCU_CTL_PLL0STB) == 0U) {
	}
#endif

	rcu_system_clock_source_config(GD32_CKSYS_SRC);
	while (GD32_CKSYS_SCSS != (RCU_CFG0 & RCU_CFG0_SCSS)) {
	}

	/* Update SystemCoreClock from the actual CK_SYS configuration. */
	SystemCoreClockUpdate();

	return 0;
}

static const struct gd32h73x_75x_pll_config gd32h73x_75x_pll_config = {
#if defined(GD32_CKSYS_IS_PLL0)
	.pll_psc = DT_PROP(GD32_PLL0_NODE, pll_psc),
	.pll_n = DT_PROP(GD32_PLL0_NODE, pll_n),
	.pll_p = DT_PROP(GD32_PLL0_NODE, pll_p),
	.pll_q = DT_PROP(GD32_PLL0_NODE, pll_q),
	.pll_r = DT_PROP(GD32_PLL0_NODE, pll_r),
#endif
	.ahb_psc = GD32_AHB_PSC,
	.apb1_psc = GD32_APB1_PSC,
	.apb2_psc = GD32_APB2_PSC,
	.apb3_psc = GD32_APB3_PSC,
	.apb4_psc = GD32_APB4_PSC,
};

DEVICE_DT_DEFINE(DT_NODELABEL(rcu), gd32h73x_75x_pll_init, NULL, NULL, &gd32h73x_75x_pll_config,
		 PRE_KERNEL_1, CONFIG_CLOCK_CONTROL_INIT_PRIORITY, NULL);

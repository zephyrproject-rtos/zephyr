/*
 * Copyright (c) 2026 Zhanfei Wang <hkdwzfy@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/init.h>
#include <soc.h>

#if defined(CONFIG_CLOCK_CONTROL_GD32F30X_PLL)

/*
 * Software delay copied from the HAL SystemInit to guard Vcore
 * during the AHB prescaler walk-down.
 */
static void gd32f30x_soft_delay(uint32_t delay)
{
	for (volatile uint32_t i = 0U; i < (delay * 10U); i++) {
	}
}

/*
 * Walk the AHB prescaler down to 1/16 before switching off PLL, so
 * the core is not running at full speed while Vcore settles.
 */
static void gd32f30x_ahb_walk_down(void)
{
	uint32_t reg;

	reg = RCU_CFG0;
	reg = (reg & ~RCU_CFG0_AHBPSC) | RCU_AHB_CKSYS_DIV2;
	RCU_CFG0 = reg;
	gd32f30x_soft_delay(20U);

	reg = RCU_CFG0;
	reg = (reg & ~RCU_CFG0_AHBPSC) | RCU_AHB_CKSYS_DIV4;
	RCU_CFG0 = reg;
	gd32f30x_soft_delay(20U);

	reg = RCU_CFG0;
	reg = (reg & ~RCU_CFG0_AHBPSC) | RCU_AHB_CKSYS_DIV8;
	RCU_CFG0 = reg;
	gd32f30x_soft_delay(20U);

	reg = RCU_CFG0;
	reg = (reg & ~RCU_CFG0_AHBPSC) | RCU_AHB_CKSYS_DIV16;
	RCU_CFG0 = reg;
	gd32f30x_soft_delay(20U);
}

/*
 * Reset the RCU to the default reset state (IRC8M as system clock),
 * mirroring the clock reset part of SystemInit. The PLL driver then
 * brings up the target clock tree from this state.
 */
static void gd32f30x_rcu_reset(void)
{
	/* Grant full access to CP10 and CP11 so the FPU is usable */
#if (__FPU_PRESENT == 1) && (__FPU_USED == 1U)
	SCB->CPACR |= (3UL << 10 * 2) | (3UL << 11 * 2);
#endif

	/* No timeout: failures cannot be reported this early, so hang for debug */
	RCU_CTL |= RCU_CTL_IRC8MEN;
	while ((RCU_CTL & RCU_CTL_IRC8MSTB) == 0U) {
	}

	/* Walk AHB down if the system clock currently runs on PLL. */
	if ((RCU_CFG0 & RCU_CFG0_SCSS) == RCU_SCSS_PLL) {
		gd32f30x_ahb_walk_down();
	}

	RCU_CFG0 &= ~RCU_CFG0_SCS;
	gd32f30x_soft_delay(200U);

	/* Disable PLL, clock monitor and HXTAL. */
	RCU_CTL &= ~(RCU_CTL_PLLEN | RCU_CTL_CKMEN | RCU_CTL_HXTALEN);
	RCU_CTL &= ~RCU_CTL_HXTALBPS;

	/* Reset CFG0 and CFG1 registers to their default values. */
	RCU_CFG0 = 0x00000000U;
	RCU_CFG1 = 0x00000000U;

	/* Wait until IRC8M is selected as the system clock. */
	while ((RCU_CFG0 & RCU_CFG0_SCSS) != RCU_SCSS_IRC8M) {
	}

	/* Disable all clock interrupts. */
	RCU_INT = 0x009f0000U;
}

#else

/* HAL SystemInit() always sets up a 120 MHz HCLK, so DTS must match */
BUILD_ASSERT(DT_PROP(DT_NODELABEL(rcu), clock_frequency) == MHZ(120),
	     "rcu clock-frequency must be 120 MHz when SystemInit() sets the clocks");

/* SystemInit() PLL settings assume the HAL default HXTAL_VALUE */
#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(hxtal))
BUILD_ASSERT(DT_PROP(DT_NODELABEL(hxtal), clock_frequency) == HXTAL_VALUE,
	     "hxtal clock-frequency must match HXTAL_VALUE when SystemInit() sets the clocks");
#endif

#endif /* CONFIG_CLOCK_CONTROL_GD32F30X_PLL */

void soc_early_init_hook(void)
{
#if defined(CONFIG_CLOCK_CONTROL_GD32F30X_PLL)
	/*
	 * Reset the clock tree to its default state; the PLL driver performs
	 * the actual system clock configuration from the devicetree.
	 */
	gd32f30x_rcu_reset();

	/* IRC8M is the system clock until the PLL driver reconfigures it */
	SystemCoreClock = IRC8M_VALUE;
#else
	/* Without the PLL driver the HAL default clock setup is used */
	SystemInit();
#endif
}

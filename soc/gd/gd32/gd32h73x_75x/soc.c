/*
 * Copyright (c) 2026 GigaDevice Semiconductor Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/init.h>
#include <zephyr/irq.h>
#include <zephyr/cache.h>
#include <soc.h>

#if defined(CONFIG_XIP)

/* Regions are cleared with word stores, so they must be 4-byte aligned */
#define GD32_ECC_REGION_CHECK(node)						\
	BUILD_ASSERT(((DT_REG_ADDR(node) | DT_REG_SIZE(node)) & 3U) == 0U,	\
		     "ECC region should be 4-byte aligned")

GD32_ECC_REGION_CHECK(DT_CHOSEN(zephyr_sram));
GD32_ECC_REGION_CHECK(DT_CHOSEN(zephyr_dtcm));
GD32_ECC_REGION_CHECK(DT_NODELABEL(sram1));
GD32_ECC_REGION_CHECK(DT_NODELABEL(sram2));

/* Zero one region with word stores, r2 must hold 0 */
#define GD32_ECC_CLEAR_REGION(node)						\
	"ldr r0, =" STRINGIFY(DT_REG_ADDR(node)) "\n"				\
	"ldr r1, =" STRINGIFY(DT_REG_SIZE(node)) "\n"				\
	"add r1, r0, r1\n"							\
	"1:\n"									\
	"str r2, [r0], #4\n"							\
	"cmp r0, r1\n"								\
	"bcc 1b\n"

/*
 * Clear all SRAM so the ECC check bits are initialized. This runs before
 * any stack is set up and the stack lives in the cleared region, so the
 * function is naked and only uses r0-r2. It is limited to XIP images,
 * a RAM image would erase itself.
 */
__attribute__((naked)) void soc_early_reset_hook(void)
{
	__asm__ volatile(
		"movs r2, #0\n"
		GD32_ECC_CLEAR_REGION(DT_CHOSEN(zephyr_sram))
		GD32_ECC_CLEAR_REGION(DT_CHOSEN(zephyr_dtcm))
		/* nodelabels sram1/sram2 are the hardware SRAM0/SRAM1 */
		GD32_ECC_CLEAR_REGION(DT_NODELABEL(sram1))
		GD32_ECC_CLEAR_REGION(DT_NODELABEL(sram2))
		"dsb\n"
		"bx lr\n");
}

#endif /* CONFIG_XIP */

#if defined(CONFIG_CLOCK_CONTROL_GD32_H73X_75X_PLL)

/*
 * Reset the RCU to its default state (IRC64M as CK_SYS), mirroring the
 * clock reset part of SystemInit. The PLL driver then brings up the target
 * clock tree from this state.
 */
static void gd32h73x_75x_rcu_reset(void)
{
	/* Grant full access to CP10 and CP11 so the FPU is usable */
#if (__FPU_PRESENT == 1) && (__FPU_USED == 1U)
	SCB->CPACR |= (3UL << 10 * 2) | (3UL << 11 * 2);
#endif

	/* Same as SystemInit: leaves the D-cache invalidated and disabled */
	SCB_EnableDCache();
	SCB_DisableDCache();

	/* No timeout: failures cannot be reported this early, so hang for debug */
	RCU_CTL |= RCU_CTL_IRC64MEN;
	while ((RCU_CTL & RCU_CTL_IRC64MSTB) == 0U) {
	}

	/*
	 * Unlike SystemInit, switch to IRC64M before dropping the TCM wait state,
	 * since a bootloader may have left CK_SYS above 300 MHz.
	 */
	RCU_CFG0 &= ~RCU_CFG0_SCS;
	while ((RCU_CFG0 & RCU_CFG0_SCSS) != RCU_SCSS_IRC64MDIV) {
	}

	RCU_APB4EN |= RCU_APB4EN_SYSCFGEN;
	SYSCFG_SRAMCFG1 &= ~SYSCFG_SRAMCFG1_TCM_WAITSTATE;

	/* Disable HXTAL, clock monitor, all PLLs and LPIRC4M */
	RCU_CTL &= ~(RCU_CTL_HXTALEN | RCU_CTL_CKMEN | RCU_CTL_PLL0EN | RCU_CTL_PLL1EN |
		     RCU_CTL_PLL2EN | RCU_CTL_HXTALBPS);
	RCU_ADDCTL1 &= ~(RCU_ADDCTL1_PLLUSBHS0EN | RCU_ADDCTL1_PLLUSBHS1EN | RCU_ADDCTL1_LPIRC4MEN);

	/* The PLL driver assumes IRC64M undivided, a bootloader may have changed it */
	RCU_ADDCTL1 &= ~RCU_ADDCTL1_IRC64MDIV;

	/* Reset bus prescalers and clock source selections */
	RCU_CFG0 &= ~(RCU_CFG0_APB1PSC | RCU_CFG0_APB2PSC | RCU_CFG0_APB3PSC | RCU_CFG0_APB4PSC |
		      RCU_CFG0_AHBPSC | RCU_CFG0_I2C0SEL | RCU_CFG0_SCS | RCU_CFG0_RTCDIV);
	RCU_CFG1 &=
		~(RCU_CFG1_HPDFSEL | RCU_CFG1_TIMERSEL | RCU_CFG1_PERSEL | RCU_CFG1_USART0SEL |
		  RCU_CFG1_USART1SEL | RCU_CFG1_USART2SEL | RCU_CFG1_USART5SEL | RCU_CFG1_PLL2RDIV);
	RCU_CFG2 &= ~(RCU_CFG2_CKOUT0SEL | RCU_CFG2_CKOUT1SEL | RCU_CFG2_CKOUT0DIV |
		      RCU_CFG2_CKOUT1DIV);
	RCU_CFG3 &= ~(RCU_CFG3_ADC01SEL | RCU_CFG3_ADC2SEL | RCU_CFG3_I2C3SEL | RCU_CFG3_I2C2SEL |
		      RCU_CFG3_I2C1SEL);
	RCU_CFG4 &= ~RCU_CFG4_EXMCSEL;

	/* H75E has no RSPDIF, SAI and SDIO */
#ifndef GD32H75E
	RCU_CFG1 &= ~RCU_CFG1_RSPDIFSEL;
	RCU_CFG2 &=
		~(RCU_CFG2_SAI2B1SEL | RCU_CFG2_SAI2B0SEL | RCU_CFG2_SAI1SEL | RCU_CFG2_SAI0SEL);
	RCU_CFG3 &= ~RCU_CFG3_SDIO1SEL;
	RCU_CFG4 &= ~RCU_CFG4_SDIO0SEL;
#endif
	RCU_CFG5 &= ~(RCU_CFG5_SPI0SEL | RCU_CFG5_SPI1SEL | RCU_CFG5_SPI2SEL | RCU_CFG5_SPI3SEL |
		      RCU_CFG5_SPI4SEL | RCU_CFG5_SPI5SEL);

	/* Disable all clock interrupts */
	RCU_INT = 0x14ff0000U;
	RCU_ADDINT = 0x00700000U;

	/* Restore the PLL register reset values */
	RCU_PLL0 = 0x01002020U;
	RCU_PLL1 = 0x01012020U;
	RCU_PLL2 = 0x01012020U;
	RCU_PLLALL = 0x00000000U;
	RCU_PLLADDCTL = 0x00010101U;
	RCU_PLLUSBCFG = 0x00000000U;
	RCU_PLL0FRA = 0x00000000U;
	RCU_PLL1FRA = 0x00000000U;
	RCU_PLL2FRA = 0x00000000U;
}

#else

/* HAL SystemInit() always sets up a 600 MHz CK_SYS, so DTS must match */
BUILD_ASSERT(DT_PROP(DT_NODELABEL(rcu), clock_frequency) == MHZ(600),
	     "rcu clock-frequency must be 600 MHz when SystemInit() sets the clocks");

/* SystemInit() PLL settings assume the HAL default HXTAL_VALUE */
#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(hxtal))
BUILD_ASSERT(DT_PROP(DT_NODELABEL(hxtal), clock_frequency) == HXTAL_VALUE,
	     "hxtal clock-frequency must match HXTAL_VALUE when SystemInit() sets the clocks");
#endif

#endif /* CONFIG_CLOCK_CONTROL_GD32_H73X_75X_PLL */

void soc_early_init_hook(void)
{
#if defined(CONFIG_CLOCK_CONTROL_GD32_H73X_75X_PLL)
	/*
	 * Reset the clock tree to its default state; the PLL driver performs
	 * the actual system clock configuration from the devicetree.
	 */
	gd32h73x_75x_rcu_reset();

	/* IRC64M is the system clock until the PLL driver reconfigures it */
	SystemCoreClock = IRC64M_VALUE;
#else
	/* Without the PLL driver the HAL default clock setup is used */
	SystemInit();
#endif

	sys_cache_instr_enable();
#if defined(CONFIG_CACHE_MANAGEMENT) && defined(CONFIG_DCACHE)
	sys_cache_data_enable();
#endif
}

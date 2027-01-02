/*
 * Copyright (c) 2021 Cypress Semiconductor Corporation (an Infineon company) or
 * an affiliate of Cypress Semiconductor Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @brief Infineon PSOC 6 SOC.
 */

#include <zephyr/device.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <cy_sysint.h>

cy_en_sysint_status_t Cy_SysInt_Init(const cy_stc_sysint_t *config, cy_israddress userIsr)
{
	CY_ASSERT_L3(CY_SYSINT_IS_PRIORITY_VALID(config->intrPriority));
	cy_en_sysint_status_t status = CY_SYSINT_SUCCESS;

	/* The interrupt vector will be relocated only if the vector table was
	 * moved to SRAM (CONFIG_DYNAMIC_INTERRUPTS and CONFIG_GEN_ISR_TABLES
	 * must be enabled). Otherwise it is ignored.
	 */

#if (CY_CPU_CORTEX_M0P)
	#error Cy_SysInt_Init does not support CM0p core.
#endif /* (CY_CPU_CORTEX_M0P) */

#if defined(CONFIG_DYNAMIC_INTERRUPTS) && defined(CONFIG_GEN_ISR_TABLES)
	if (config != NULL) {
		uint32_t priority;

		/* NOTE:
		 * PendSV IRQ (which is used in Cortex-M variants to implement thread
		 * context-switching) is assigned the lowest IRQ priority level.
		 * If priority is same as PendSV, we will catch assertion in
		 * z_arm_irq_priority_set function. To avoid this, change priority
		 * to IRQ_PRIO_LOWEST, if it > IRQ_PRIO_LOWEST. Macro IRQ_PRIO_LOWEST
		 * takes in to account PendSV specific.
		 */
		priority = (config->intrPriority > IRQ_PRIO_LOWEST) ?
			   IRQ_PRIO_LOWEST : config->intrPriority;

		/* Configure a dynamic interrupt */
		(void) irq_connect_dynamic(config->intrSrc, priority,
					   (void *) userIsr, NULL, 0);
	} else {
		status = CY_SYSINT_BAD_PARAM;
	}
#endif /* defined(CONFIG_DYNAMIC_INTERRUPTS) && defined(CONFIG_GEN_ISR_TABLES) */

	return status;
}

void soc_early_init_hook(void)
{
	/* Initializes the system */
	SystemInit();
}

#if defined(CONFIG_SOC_FAMILY_PSOC6) && defined(CONFIG_CPU_CORTEX_M4) &&                           \
	defined(CONFIG_CORTEX_M_SYSTICK) &&                                                        \
	!DT_PROP(DT_NODELABEL(systick), external_clock_source) &&                                  \
	DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(clk_hf0)) &&                                          \
	DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(clk_fast)) &&                                         \
	DT_NODE_HAS_PROP(DT_CLOCKS_CTLR(DT_NODELABEL(clk_hf0)), clock_frequency)

#define CLK_FAST_HZ                                                                                \
	(DT_PROP(DT_CLOCKS_CTLR(DT_NODELABEL(clk_hf0)), clock_frequency) /                         \
	 DT_PROP(DT_NODELABEL(clk_hf0), clock_div) / DT_PROP(DT_NODELABEL(clk_fast), clock_div))

BUILD_ASSERT(CLK_FAST_HZ == CONFIG_SYS_CLOCK_HW_CYCLES_PER_SEC,
	     "CPU clock from devicetree (clk_hf0 source / clk_hf0 clock-div / "
	     "clk_fast clock-div) does not match CONFIG_SYS_CLOCK_HW_CYCLES_PER_SEC; "
	     "update timebase-frequency in the /cpus node to match the clock tree");

#endif /* CONFIG_SOC_FAMILY_PSOC6 && CONFIG_CPU_CORTEX_M4 && CONFIG_CORTEX_M_SYSTICK && ... */

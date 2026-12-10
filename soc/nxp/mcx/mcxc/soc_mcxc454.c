/*
 * SPDX-FileCopyrightText: Copyright 2026 NXP
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/devicetree.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <fsl_clock.h>
#include <fsl_device_registers.h>

#define SCG_NODE DT_NODELABEL(scg)

#if DT_NODE_HAS_STATUS_OKAY(SCG_NODE)
#define SIRC_NODE     DT_NODELABEL(sirc)
#define FIRC_NODE     DT_NODELABEL(firc)
#define MAIN_IS_FIRC  DT_ENUM_HAS_VALUE(SCG_NODE, main_clock_source, firc)
#define MAIN_CLK_NODE COND_CODE_1(MAIN_IS_FIRC, (FIRC_NODE), (SIRC_NODE))
#define CORE_CLOCK_HZ DT_PROP(DT_NODELABEL(cpu0), clock_frequency)

BUILD_ASSERT(MAIN_IS_FIRC || DT_ENUM_HAS_VALUE(SCG_NODE, main_clock_source, sirc),
	     "MCXC454 MAIN_CLK supports only SIRC and FIRC");
BUILD_ASSERT(DT_NODE_HAS_STATUS_OKAY(MAIN_CLK_NODE), "MAIN_CLK source must be enabled");
BUILD_ASSERT(CORE_CLOCK_HZ == DT_PROP(MAIN_CLK_NODE, clock_frequency),
	     "CPU frequency must match MAIN_CLK with the AHB divider set to 1");
BUILD_ASSERT(CORE_CLOCK_HZ <= 72000000U, "Core clock exceeds standard drive mode limit");
BUILD_ASSERT(DT_PROP(SIRC_NODE, clock_frequency) == 12000000U, "SIRC is fixed at 12 MHz");

#if DT_NODE_HAS_STATUS_OKAY(FIRC_NODE)
#define FIRC_HZ DT_PROP(FIRC_NODE, clock_frequency)
BUILD_ASSERT(FIRC_HZ == 36000000U || FIRC_HZ == 48000000U || FIRC_HZ == 72000000U ||
		     FIRC_HZ == 144000000U,
	     "Unsupported FIRC frequency");
#endif

static void init_firc(void)
{
#if DT_NODE_HAS_STATUS_OKAY(FIRC_NODE)
	CLOCK_SetClockDiv(kCLOCK_DivFRO_HF, 1U);
	if (CLOCK_SetupFROHFClocking(FIRC_HZ) != kStatus_Success) {
		k_panic();
	}
#endif
}
#endif

void soc_reset_hook(void)
{
	SystemInit();
}

void soc_early_init_hook(void)
{
#if DT_NODE_HAS_STATUS_OKAY(SCG_NODE)
	uint32_t old_rate = CLOCK_GetCoreSysClkFreq();

	/* Raise flash wait states before increasing the system clock. */
	if (old_rate <= CORE_CLOCK_HZ &&
	    CLOCK_SetFLASHAccessCyclesForFreq(CORE_CLOCK_HZ, kSD_Mode) != kStatus_Success) {
		k_panic();
	}

	if (DT_NODE_HAS_STATUS_OKAY(SIRC_NODE)) {
		CLOCK_SetClockDiv(kCLOCK_DivFRO_LF, 1U);
		if (CLOCK_SetupFRO12MClocking() != kStatus_Success) {
			k_panic();
		}
	}

	if (MAIN_IS_FIRC) {
		init_firc();
		CLOCK_SetClockDiv(kCLOCK_DivAHBCLK, 1U);
		CLOCK_AttachClk(kFRO_HF_to_MAIN_CLK);
	} else {
		CLOCK_AttachClk(kFRO12M_to_MAIN_CLK);
		CLOCK_SetClockDiv(kCLOCK_DivAHBCLK, 1U);
		init_firc();
	}

	if (old_rate > CORE_CLOCK_HZ &&
	    CLOCK_SetFLASHAccessCyclesForFreq(CORE_CLOCK_HZ, kSD_Mode) != kStatus_Success) {
		k_panic();
	}

	SystemCoreClock = CORE_CLOCK_HZ;
#endif
}

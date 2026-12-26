/*
 * SPDX-FileCopyrightText: Copyright 2026 NXP
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/devicetree.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <fsl_clock.h>

#define CORE_CLOCK_HZ DT_PROP(DT_NODELABEL(cpu0), clock_frequency)

void board_early_init_hook(void)
{
	uint32_t old_rate = CLOCK_GetCoreSysClkFreq();

	/* Raise flash wait states before increasing the system clock. */
	if (old_rate <= CORE_CLOCK_HZ &&
	    CLOCK_SetFLASHAccessCyclesForFreq(CORE_CLOCK_HZ, kSD_Mode) != kStatus_Success) {
		k_panic();
	}

	CLOCK_SetClockDiv(kCLOCK_DivFRO_LF, 1U);
	if (CLOCK_SetupFRO12MClocking() != kStatus_Success) {
		k_panic();
	}

	CLOCK_SetClockDiv(kCLOCK_DivFRO_HF, 1U);
	if (CLOCK_SetupFROHFClocking(CORE_CLOCK_HZ) != kStatus_Success) {
		k_panic();
	}

	CLOCK_SetClockDiv(kCLOCK_DivAHBCLK, 1U);
	CLOCK_AttachClk(kFRO_HF_to_MAIN_CLK);

	if (old_rate > CORE_CLOCK_HZ &&
	    CLOCK_SetFLASHAccessCyclesForFreq(CORE_CLOCK_HZ, kSD_Mode) != kStatus_Success) {
		k_panic();
	}
	SystemCoreClock = CORE_CLOCK_HZ;
}

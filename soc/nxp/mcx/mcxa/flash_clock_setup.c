/*
 * Copyright 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "flash_clock_setup.h"

void flexspi_select_clock(clock_attach_id_t source)
{
	const uint32_t clock_lock = SYSCON->CLKUNLOCK;

	SYSCON->CLKUNLOCK = clock_lock & ~SYSCON_CLKUNLOCK_UNLOCK_MASK;
	MRCC0->MRCC_FLEXSPI0_CLKSEL = CLK_ATTACH_CLK_SEL(source);
	SYSCON->CLKUNLOCK = clock_lock;
	__DSB();
	__ISB();
}

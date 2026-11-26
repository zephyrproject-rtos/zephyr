/*
 * Copyright (c) 2025 Renesas Electronics Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/init.h>
#include <zephyr/arch/cpu.h>
#include <zephyr/cache.h>
#include <zephyr/kernel.h>
#include <zephyr/devicetree.h>
#include <zephyr/platform/hooks.h>
#include <zephyr/sys/barrier.h>

extern char _vector_start[];

void soc_reset_hook(void)
{
	/*
	 * Follow ARM Cortex-A Series (Armv7-A) Programmer’s Guide v4.0: Boot Code
	 */

	/* Disable MMU */
	MMU_Disable();

	/* Disable L1 Caches */
	L1C_DisableCaches();
	L1C_DisableBTAC();

	/* Invalidate L1 Caches */
	L1C_InvalidateICacheAll();
	L1C_InvalidateDCacheAll();

	/* Branch Prediction Enable */
	L1C_InvalidateBTAC();
	L1C_EnableBTAC();

	/* Enable D-side Prefetch */
	__set_ACTLR(__get_ACTLR() | ACTLR_L1PE_Msk);

	/* Signals if the Cortex-A9 processor is taking part in coherency or not.
	 * In uniprocessor configurations, if this bit is set, then Inner Cacheable Shared
	 * is treated as Cacheable. The reset value is zero.
	 */
	__set_ACTLR(__get_ACTLR() | ACTLR_SMP_Msk);

	/* DSB causes completion of all cache maintenance operations appearing in program
	 * order before the DSB instruction
	 * An ISB instruction causes the effect of all branch predictor maintenance
	 * operations before the ISB instruction to be visible to all instructions
	 * after the ISB instruction.
	 */
	barrier_dsync_fence_full();
	barrier_isync_fence_full();

	/* L1 caches will be enabled with MMU in arch/arm/core/mmu/arm_mmu.c: z_arm_mmu_init,
	 * so leave them disabled until that time.
	 */
}

void relocate_vector_table(void)
{
#if defined(CONFIG_XIP) && (CONFIG_FLASH_BASE_ADDRESS != 0) ||                                     \
	!defined(CONFIG_XIP) && (DT_CHOSEN_SRAM_ADDR != 0)
	write_sctlr(read_sctlr() & ~HIVECS);
#elif defined(CONFIG_SW_VECTOR_RELAY) || defined(CONFIG_SW_VECTOR_RELAY_CLIENT)
	_vector_table_pointer = _vector_start;
#endif
	__set_VBAR(POINTER_TO_UINT(_vector_start));
}

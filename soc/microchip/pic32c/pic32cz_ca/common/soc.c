/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Microchip Technology Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file soc.c
 * @brief Microchip PIC32CZ CA family initialization code
 */

#include <zephyr/cache.h>
#include <cmsis_core.h>

/**
 * @brief Enable the Cortex-M7 instruction and data caches.
 *
 * INIT_ARCH_HW_AT_BOOT disables both caches during reset handling
 * (z_arm_init_arch_hw_at_boot()), which runs after soc_reset_hook().
 * Enable them here instead, once that reset handling is done.
 *
 * sys_cache_instr_enable() and sys_cache_data_enable() are no-ops unless
 * CONFIG_CACHE_MANAGEMENT and CONFIG_ICACHE / CONFIG_DCACHE are enabled.
 */
void soc_early_init_hook(void)
{
	/*
	 * DTCM is enabled by default at reset, therefore we have to disable
	 * it first to get the caches into a state where then the
	 * sys_cache*-functions can enable them, if requested by the
	 * configuration.
	 */
	SCB_InvalidateDCache();
	SCB_DisableDCache();

	sys_cache_instr_enable();
	sys_cache_data_enable();
}

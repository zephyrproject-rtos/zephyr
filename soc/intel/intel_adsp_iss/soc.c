/*
 * Copyright (c) 2026 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/arch/xtensa/arch.h>
#include <zephyr/devicetree.h>
#include <zephyr/platform/hooks.h>
#include <xtensa/config/core-isa.h>
#include <xtensa/config/tie.h>

BUILD_ASSERT(!IS_ENABLED(CONFIG_SMP), "The core ISS runtime is single-core");
BUILD_ASSERT(!IS_ENABLED(CONFIG_XTENSA_MMU), "The core ISS runtime requires flat memory");
BUILD_ASSERT(!XCHAL_HAVE_PTP_MMU || XCHAL_HAVE_SPANNING_WAY,
	     "The flat ISS runtime requires an MMU spanning way");
BUILD_ASSERT(IS_ENABLED(CONFIG_CPU_HAS_MMU) == !!XCHAL_HAVE_PTP_MMU,
	     "ISS profile does not match the core MMU capability");
BUILD_ASSERT(IS_ENABLED(CONFIG_XTENSA_CPU_HAS_HIFI4) == !!XCHAL_HAVE_HIFI4,
	     "ISS profile does not match the core HiFi4 capability");
BUILD_ASSERT(IS_ENABLED(CONFIG_XTENSA_CPU_HAS_HIFI5) == !!XCHAL_HAVE_HIFI5,
	     "ISS profile does not match the core HiFi5 capability");
BUILD_ASSERT(XCHAL_CP_ID_AUDIOENGINELX == 1, "The ISS runtime requires HiFi on CP1");
BUILD_ASSERT(DT_PROP(DT_PATH(cpus, cpu_0), d_cache_line_size) == XCHAL_DCACHE_LINESIZE &&
		     DT_PROP(DT_PATH(cpus, cpu_0), i_cache_line_size) == XCHAL_ICACHE_LINESIZE,
	     "ISS profile does not match the core cache geometry");

/**
 * @brief Initialize HiFi access before starting the simulator kernel.
 */
void soc_prep_hook(void)
{
	uint32_t cpenable;

	__asm__ volatile("rsr.cpenable %0" : "=a"(cpenable));
	if (IS_ENABLED(CONFIG_XTENSA_LAZY_HIFI_SHARING)) {
		cpenable &= ~BIT(XCHAL_CP_ID_AUDIOENGINELX);
	} else {
		cpenable |= BIT(XCHAL_CP_ID_AUDIOENGINELX);
	}

	__asm__ volatile("wsr.cpenable %0\n\trsync" ::"a"(cpenable) : "memory");
}

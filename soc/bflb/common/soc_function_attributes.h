/*
 * Copyright (c) 2026 MASSDRIVER EI (massdriver.space)
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * Bouffalo Lab SoC specific attributes for memory relocation
 */

#ifndef ZEPHYR_SOC_RISCV_BFLB_COMMON_SOC_MEMORY_ATTRIBUTES_H_
#define ZEPHYR_SOC_RISCV_BFLB_COMMON_SOC_MEMORY_ATTRIBUTES_H_

#include <zephyr/linker/sections.h>

/** Enforce relocation of critical code into TCM coupled to CPU directly */
#if defined(CONFIG_SOC_SERIES_BL61X) || defined(CONFIG_SOC_SERIES_BL808) \
	|| defined(CONFIG_SOC_SERIES_BL616CL)
/* All RAM is tightly coupled on BL61x, and it generally is on BL808 */
#define __bflb_critfunc __ramfunc
#else
/* Only TCMs are tightly coupled on E24 platforms */
#define __bflb_critfunc __GENERIC_SECTION(.itcm)
#endif

#endif /* ZEPHYR_SOC_RISCV_BFLB_COMMON_SOC_MEMORY_ATTRIBUTES_H_ */

/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_ARCH_XTENSA_INCLUDE_XTENSA_S2RAM_H_
#define ZEPHYR_ARCH_XTENSA_INCLUDE_XTENSA_S2RAM_H_

#include <xtensa/config/tie.h>

#if defined(XCHAL_TOTAL_SA_ALIGN) && (XCHAL_TOTAL_SA_ALIGN > 16)
#define XTENSA_S2RAM_ALIGN XCHAL_TOTAL_SA_ALIGN
#else
#define XTENSA_S2RAM_ALIGN 16
#endif

#define XTENSA_S2RAM_MAGIC 0x53425341

/* The reset vector and the power-off trampoline use these offsets */
#define XTENSA_S2RAM_MAGIC_OFFSET      0
#define XTENSA_S2RAM_SYSTEM_OFF_OFFSET 4
#define XTENSA_S2RAM_CORE_STATE_OFFSET XTENSA_S2RAM_ALIGN

#ifndef _ASMLANGUAGE

#include <stddef.h>
#include <stdint.h>
#include <xtensa/hal-core-state.h>
#include <zephyr/toolchain.h>

struct xtensa_s2ram_save_area {
	uint32_t magic;
	uintptr_t system_off;

	XthalCoreState core_state __aligned(XTENSA_S2RAM_ALIGN);
} __aligned(XTENSA_S2RAM_ALIGN);

BUILD_ASSERT(offsetof(struct xtensa_s2ram_save_area, magic) == XTENSA_S2RAM_MAGIC_OFFSET);
BUILD_ASSERT(offsetof(struct xtensa_s2ram_save_area, system_off) == XTENSA_S2RAM_SYSTEM_OFF_OFFSET);
BUILD_ASSERT(offsetof(struct xtensa_s2ram_save_area, core_state) == XTENSA_S2RAM_CORE_STATE_OFFSET);

#endif /* _ASMLANGUAGE */

#endif /* ZEPHYR_ARCH_XTENSA_INCLUDE_XTENSA_S2RAM_H_ */

/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>

#include <zephyr/arch/common/pm_s2ram.h>
#include <zephyr/arch/cpu.h>
#include <zephyr/cache.h>
#include <zephyr/devicetree.h>
#include <zephyr/toolchain.h>

#include <xtensa_internal.h>
#include <xtensa_s2ram.h>

BUILD_ASSERT(!IS_ENABLED(CONFIG_HAS_PM_S2RAM_CUSTOM_MARKING),
	     "The reset vector reads the S2RAM marker before any C code runs");
BUILD_ASSERT(!IS_ENABLED(CONFIG_USERSPACE), "Xtensa S2RAM does not support userspace");

/*
 * The SoC linker script must place zephyr,memory-region sections. Such a
 * region is not loaded with the image, so whatever loads a new image while
 * the region keeps power must clear the marker.
 */
#if DT_NODE_EXISTS(DT_NODELABEL(pm_s2ram)) &&                                                      \
	DT_NODE_HAS_COMPAT(DT_NODELABEL(pm_s2ram), zephyr_memory_region)
#define PM_S2RAM_SECTION DT_PROP(DT_NODELABEL(pm_s2ram), zephyr_memory_region)
#else
/* Not .bss or .noinit: loading an image must clear a marker an earlier image left */
#define PM_S2RAM_SECTION ".data"
#endif

__attribute__((section(PM_S2RAM_SECTION))) struct xtensa_s2ram_save_area xtensa_s2ram_area;

extern char xtensa_s2ram_entry[];

void pm_s2ram_mark_set(void)
{
	xtensa_s2ram_area.magic = XTENSA_S2RAM_MAGIC;
}

bool pm_s2ram_mark_check_and_clear(void)
{
	if (xtensa_s2ram_area.magic == XTENSA_S2RAM_MAGIC) {
		xtensa_s2ram_area.magic = 0U;
		/* The reset vector reads the marker with the cache disabled */
		sys_cache_data_flush_range(&xtensa_s2ram_area.magic,
					   sizeof(xtensa_s2ram_area.magic));
		return true;
	}

	return false;
}

int arch_pm_s2ram_suspend(pm_s2ram_system_off_fn_t system_off)
{
	unsigned int key = arch_irq_lock();
	int32_t ret;
	uint32_t ps;
#if XCHAL_HAVE_THREADPTR
	uint32_t threadptr;

	__asm__ volatile("rur.threadptr %0" : "=a"(threadptr));
#endif

#ifdef CONFIG_XTENSA_LAZY_CP_SHARING
	xtensa_cp_owners_flush();
#endif

	xtensa_s2ram_area.system_off = (uintptr_t)system_off;

	ret = xthal_core_save(0, &xtensa_s2ram_area.core_state, xtensa_s2ram_entry);

	(void)pm_s2ram_mark_check_and_clear();

	if (ret != 0) {
		/* xthal_core_save() enabled all coprocessors and stopped prefetching */
#if XCHAL_HAVE_CP
		__asm__ volatile("wsr.cpenable %0" : : "a"(xtensa_s2ram_area.core_state.cpenable));
#endif
#if XCHAL_HAVE_PREFETCH
		__asm__ volatile("wsr.prefctl %0" : : "a"(xtensa_s2ram_area.core_state.prefctl));
#endif
		__asm__ volatile("rsync" : : : "memory");
		arch_irq_unlock(key);
		return -EBUSY;
	}

	/* xthal_core_restore_nw() restores neither PS nor THREADPTR */
	ps = xtensa_s2ram_area.core_state.ps;
	__asm__ volatile("wsr.ps %0; rsync" : : "a"(ps) : "memory");
#if XCHAL_HAVE_THREADPTR
	__asm__ volatile("wur.threadptr %0" : : "a"(threadptr));
#endif

	arch_irq_unlock(key);
	return 0;
}

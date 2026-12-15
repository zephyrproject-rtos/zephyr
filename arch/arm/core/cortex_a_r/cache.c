/*
 * Copyright 2023 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Cortex-A/R AArch32 L1-cache maintenance operations.
 *
 * This module implement the cache API for Cortex-A/R AArch32 cores using CMSIS.
 * Only L1-cache maintenance operations is supported.
 */

#include <zephyr/kernel.h>
#include <zephyr/arch/cache.h>
#include <cmsis_core.h>
#include <zephyr/sys/barrier.h>

#include <cortex_a_r/outer_cache.h>

/* Cache Type Register */
#define	CTR_DMINLINE_SHIFT	16
#define	CTR_DMINLINE_MASK	BIT_MASK(4)

#ifdef CONFIG_DCACHE

static size_t dcache_line_size;

/**
 * @brief Get the smallest D-cache line size.
 *
 * Get the smallest D-cache line size of all the data and unified caches that
 * the processor controls.
 */
size_t arch_dcache_line_size_get(void)
{
	uint32_t val;
	uint32_t dminline;

	if (!dcache_line_size) {
		val = read_sysreg(ctr);
		dminline = (val >> CTR_DMINLINE_SHIFT) & CTR_DMINLINE_MASK;
		/* Log2 of the number of words */
		dcache_line_size = 4 << dminline;
	}

	return dcache_line_size;
}

void arch_dcache_enable(void)
{
	uint32_t val;

	val = __get_SCTLR();

	/* Check if cache is already enabled */
	if (val & SCTLR_C_Msk) {
		/* Cache already enabled - clean and invalidate to ensure coherency */
		arch_dcache_flush_and_invd_all();
		return;
	}

	/* Local L1 only: the shared L2 may hold another CPU's dirty lines */
	L1C_InvalidateDCacheAll();

	val |= SCTLR_C_Msk;
	barrier_dsync_fence_full();
	__set_SCTLR(val);
	barrier_isync_fence_full();

	/* After C is set: never L2 on with C clear */
	if (IS_ENABLED(CONFIG_OUTER_CACHE)) {
		z_arm_outer_cache_enable();
	}
}

void arch_dcache_disable(void)
{
	uint32_t val;

	if (IS_ENABLED(CONFIG_OUTER_CACHE)) {
		z_arm_outer_cache_dcache_disable();
		return;
	}

	L1C_CleanInvalidateDCacheAll();

	val = __get_SCTLR();
	val &= ~SCTLR_C_Msk;
	barrier_dsync_fence_full();
	__set_SCTLR(val);
	barrier_isync_fence_full();
}

int arch_dcache_flush_all(void)
{
	L1C_CleanDCacheAll();

	if (IS_ENABLED(CONFIG_OUTER_CACHE)) {
		barrier_dsync_fence_full();
		z_arm_outer_cache_flush_all();
	}

	return 0;
}

int arch_dcache_invd_all(void)
{
	/* Cannot discard L1/L2 without losing the caller's own dirty lines */
	if (IS_ENABLED(CONFIG_OUTER_CACHE)) {
		return -ENOTSUP;
	}

	L1C_InvalidateDCacheAll();

	return 0;
}

int arch_dcache_flush_and_invd_all(void)
{
	/* L2C-310 TRM sequence: L1 may refill from L2 while L2 is maintained */
	if (IS_ENABLED(CONFIG_OUTER_CACHE)) {
		L1C_CleanDCacheAll();
		barrier_dsync_fence_full();
		z_arm_outer_cache_flush_and_invd_all();
	}

	L1C_CleanInvalidateDCacheAll();
	barrier_dsync_fence_full();

	return 0;
}

int arch_dcache_flush_range(void *start_addr, size_t size)
{
	size_t line_size;
	uintptr_t addr = (uintptr_t)start_addr;
	uintptr_t end_addr = addr + size;

	/* Align address to line size */
	line_size = arch_dcache_line_size_get();
	addr &= ~(line_size - 1);

	while (addr < end_addr) {
		L1C_CleanDCacheMVA((void *)addr);
		addr += line_size;
	}

	if (IS_ENABLED(CONFIG_OUTER_CACHE)) {
		barrier_dsync_fence_full();
		z_arm_outer_cache_flush_range(start_addr, size);
	}

	return 0;
}

int arch_dcache_invd_range(void *start_addr, size_t size)
{
	size_t line_size = arch_dcache_line_size_get();
	uintptr_t addr = (uintptr_t)start_addr;
	uintptr_t end_addr = addr + size;
	uintptr_t aligned_start = addr & ~(line_size - 1);
	uintptr_t aligned_end = end_addr & ~(line_size - 1);
	bool head = (addr & (line_size - 1)) != 0U;
	bool tail = (end_addr & (line_size - 1)) != 0U;

	/* L2C-310 TRM sequence: clean L1 edges, L2 op, then L1 */
	if (IS_ENABLED(CONFIG_OUTER_CACHE)) {
		if (head) {
			L1C_CleanDCacheMVA((void *)aligned_start);
		}
		if (tail) {
			L1C_CleanDCacheMVA((void *)aligned_end);
		}
		barrier_dsync_fence_full();
		z_arm_outer_cache_invd_range(start_addr, size);
	}

	/* Partial edge lines are cleaned too, so neighbouring data survives */
	if (tail) {
		L1C_CleanInvalidateDCacheMVA((void *)aligned_end);
	}

	if (head) {
		if (aligned_start != aligned_end || !tail) {
			L1C_CleanInvalidateDCacheMVA((void *)aligned_start);
		}
		addr = aligned_start + line_size;
	}

	while (addr < aligned_end) {
		L1C_InvalidateDCacheMVA((void *)addr);
		addr += line_size;
	}

	barrier_dsync_fence_full();

	return 0;
}

int arch_dcache_flush_and_invd_range(void *start_addr, size_t size)
{
	size_t line_size;
	uintptr_t addr = (uintptr_t)start_addr;
	uintptr_t end_addr = addr + size;

	/* Align address to line size */
	line_size = arch_dcache_line_size_get();
	addr &= ~(line_size - 1);

	/* L2C-310 TRM sequence, as in arch_dcache_flush_and_invd_all() */
	if (IS_ENABLED(CONFIG_OUTER_CACHE)) {
		for (uintptr_t a = addr; a < end_addr; a += line_size) {
			L1C_CleanDCacheMVA((void *)a);
		}

		barrier_dsync_fence_full();
		z_arm_outer_cache_flush_and_invd_range(start_addr, size);
	}

	while (addr < end_addr) {
		L1C_CleanInvalidateDCacheMVA((void *)addr);
		addr += line_size;
	}

	barrier_dsync_fence_full();

	return 0;
}

#endif

#ifdef CONFIG_ICACHE

void arch_icache_enable(void)
{
	uint32_t val;

	val = __get_SCTLR();

	/* Check if cache is already enabled */
	if (val & SCTLR_I_Msk) {
		/* I-cache already enabled - invalidate to ensure coherency */
		L1C_InvalidateICacheAll();
		return;
	}

	/* Cache not enabled - invalidate before enabling */
	arch_icache_invd_all();
	__set_SCTLR(val | SCTLR_I_Msk);
	barrier_isync_fence_full();
}

void arch_icache_disable(void)
{
	__set_SCTLR(__get_SCTLR() & ~SCTLR_I_Msk);
	barrier_isync_fence_full();
}

int arch_icache_flush_all(void)
{
	return -ENOTSUP;
}

int arch_icache_invd_all(void)
{
	L1C_InvalidateICacheAll();

	return 0;
}

int arch_icache_flush_and_invd_all(void)
{
	return -ENOTSUP;
}

int arch_icache_flush_range(void *start_addr, size_t size)
{
	ARG_UNUSED(start_addr);
	ARG_UNUSED(size);

	return -ENOTSUP;
}

int arch_icache_invd_range(void *start_addr, size_t size)
{
	ARG_UNUSED(start_addr);
	ARG_UNUSED(size);
	/* Cortex A/R do have the ICIMVAU operation to selectively invalidate
	 * the instruction cache, but not currently supported by CMSIS.
	 * For now, invalidate the entire cache.
	 */
	L1C_InvalidateICacheAll();

	return 0;
}

int arch_icache_flush_and_invd_range(void *start_addr, size_t size)
{
	ARG_UNUSED(start_addr);
	ARG_UNUSED(size);

	return -ENOTSUP;
}

#endif

void arch_cache_init(void)
{
	if (IS_ENABLED(CONFIG_OUTER_CACHE)) {
		z_arm_outer_cache_init();
	}
}

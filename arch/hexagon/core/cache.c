/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Hexagon L1 cache maintenance.
 *
 * Range operations use the unprivileged per-line instructions. Whole-cache
 * operations need privileged instructions and go through the HVM vmcache
 * hypercall. The caches are owned by the HVM and cannot be enabled or
 * disabled by the guest.
 */

#include <errno.h>
#include <zephyr/kernel.h>
#include <zephyr/cache.h>
#include <zephyr/sys/util.h>
#include <hexagon_vm.h>

enum line_op {
	DC_CLEAN,
	DC_INV,
	DC_CLEAN_INV,
	IC_INV,
};

static ALWAYS_INLINE void cache_line_op(enum line_op op, uintptr_t line)
{
	switch (op) {
	case DC_CLEAN:
		__asm__ volatile("dccleana(%0)" : : "r"(line) : "memory");
		break;
	case DC_INV:
		__asm__ volatile("dcinva(%0)" : : "r"(line) : "memory");
		break;
	case DC_CLEAN_INV:
		__asm__ volatile("dccleaninva(%0)" : : "r"(line) : "memory");
		break;
	case IC_INV:
		__asm__ volatile("icinva(%0)" : : "r"(line) : "memory");
		break;
	default:
		CODE_UNREACHABLE;
	}
}

static ALWAYS_INLINE void cache_range_op(enum line_op op, void *addr, size_t size,
					 size_t line_size)
{
	uintptr_t end = (uintptr_t)addr + size;

	for (uintptr_t line = ROUND_DOWN((uintptr_t)addr, line_size); line < end;
	     line += line_size) {
		cache_line_op(op, line);
	}
}

static ALWAYS_INLINE void dcache_sync(void)
{
	__asm__ volatile("syncht" ::: "memory");
}

static ALWAYS_INLINE void icache_sync(void)
{
	__asm__ volatile("isync" ::: "memory");
}

static int vm_cache_op(enum VM_CACHE_OPS op)
{
	return (hexagon_vm_cache(op, 0U, 0U) == 0) ? 0 : -EIO;
}

void arch_dcache_enable(void)
{
}

void arch_dcache_disable(void)
{
}

int arch_dcache_flush_all(void)
{
	return vm_cache_op(hvmc_dccleaninva);
}

int arch_dcache_invd_all(void)
{
	return vm_cache_op(hvmc_dckill);
}

int arch_dcache_flush_and_invd_all(void)
{
	return vm_cache_op(hvmc_dccleaninva);
}

int arch_dcache_flush_range(void *addr, size_t size)
{
	cache_range_op(DC_CLEAN, addr, size, CONFIG_DCACHE_LINE_SIZE);
	dcache_sync();

	return 0;
}

int arch_dcache_invd_range(void *addr, size_t size)
{
	cache_range_op(DC_INV, addr, size, CONFIG_DCACHE_LINE_SIZE);
	dcache_sync();

	return 0;
}

int arch_dcache_flush_and_invd_range(void *addr, size_t size)
{
	cache_range_op(DC_CLEAN_INV, addr, size, CONFIG_DCACHE_LINE_SIZE);
	dcache_sync();

	return 0;
}

void arch_icache_enable(void)
{
}

void arch_icache_disable(void)
{
}

int arch_icache_flush_all(void)
{
	return -ENOTSUP;
}

int arch_icache_invd_all(void)
{
	int ret = vm_cache_op(hvmc_ickill);

	icache_sync();

	return ret;
}

int arch_icache_flush_and_invd_all(void)
{
	return arch_icache_invd_all();
}

int arch_icache_flush_range(void *addr, size_t size)
{
	ARG_UNUSED(addr);
	ARG_UNUSED(size);

	return -ENOTSUP;
}

int arch_icache_invd_range(void *addr, size_t size)
{
	cache_range_op(IC_INV, addr, size, CONFIG_ICACHE_LINE_SIZE);
	icache_sync();

	return 0;
}

int arch_icache_flush_and_invd_range(void *addr, size_t size)
{
	return arch_icache_invd_range(addr, size);
}

/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Silicon Laboratories Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/drivers/cache.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/sys_io.h>

#include <sl_wiseconnect_config.h>
#include "rsi_pll.h"

/*
 * The SiWx91x has an external AHB instruction cache for the QSPI flash. It
 * has no data cache. While the cache is disabled, instruction fetches bypass
 * it. There is no dedicated invalidate command: disabling and re-enabling the
 * cache clears all cached lines.
 */
#define ICACHE_CTRL_REG    0x20280014UL
#define ICACHE_CTRL_ENABLE BIT(0)

static struct k_spinlock lock;

static bool icache_is_enabled(void)
{
	return (sys_read32(ICACHE_CTRL_REG) & ICACHE_CTRL_ENABLE) != 0U;
}

/* Instruction cache */

void cache_instr_enable(void)
{
	K_SPINLOCK(&lock) {
		sys_set_bits(ICACHE_CTRL_REG, ICACHE_CTRL_ENABLE);
	}
	barrier_isync_fence_full();
}

void cache_instr_disable(void)
{
	K_SPINLOCK(&lock) {
		sys_clear_bits(ICACHE_CTRL_REG, ICACHE_CTRL_ENABLE);
	}
	barrier_isync_fence_full();
}

int cache_instr_flush_all(void)
{
	/* Instruction cache is read-only: no dirty lines to write back */
	return -ENOTSUP;
}

int cache_instr_invd_all(void)
{
	int ret = 0;

	K_SPINLOCK(&lock) {
		if (icache_is_enabled()) {
			sys_clear_bits(ICACHE_CTRL_REG, ICACHE_CTRL_ENABLE);
			sys_set_bits(ICACHE_CTRL_REG, ICACHE_CTRL_ENABLE);
		} else {
			ret = -EAGAIN;
		}
	}
	barrier_isync_fence_full();

	return ret;
}

int cache_instr_flush_and_invd_all(void)
{
	/* Instruction cache is read-only, so flush is a no-op before invalidate */
	return cache_instr_invd_all();
}

int cache_instr_flush_range(void *addr, size_t size)
{
	return -ENOTSUP;
}

int cache_instr_invd_range(void *addr, size_t size)
{
	/* No per-line control available: fall back to full invalidation */
	return cache_instr_invd_all();
}

int cache_instr_flush_and_invd_range(void *addr, size_t size)
{
	return cache_instr_invd_range(addr, size);
}

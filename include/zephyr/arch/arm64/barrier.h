/**
 * Copyright (c) 2023 Carlo Caione <ccaione@baylibre.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef ZEPHYR_INCLUDE_ARCH_ARM64_BARRIER_H_
#define ZEPHYR_INCLUDE_ARCH_ARM64_BARRIER_H_

#ifndef ZEPHYR_INCLUDE_SYS_BARRIER_H_
#error Please include <zephyr/sys/barrier.h>
#endif

#include <zephyr/toolchain.h>

#ifdef __cplusplus
extern "C" {
#endif

static ALWAYS_INLINE void z_barrier_sync_synchronize(void)
{
	__sync_synchronize();
}

/* Order all memory accesses before the barrier against all those after it. */
static ALWAYS_INLINE void z_barrier_dmem_fence_full(void)
{
	__asm__ volatile ("dmb sy" ::: "memory");
}

/* Wait for the completion of all memory accesses before the barrier. */
static ALWAYS_INLINE void z_barrier_dsync_fence_full(void)
{
	__asm__ volatile ("dsb sy" ::: "memory");
}

/* Flush the pipeline: later instructions see all earlier context changes. */
static ALWAYS_INLINE void z_barrier_isync_fence_full(void)
{
	__asm__ volatile ("isb" ::: "memory");
}

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_ARCH_ARM64_BARRIER_H_ */

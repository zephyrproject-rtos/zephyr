/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef ZEPHYR_INCLUDE_ARCH_HEXAGON_BARRIER_H_
#define ZEPHYR_INCLUDE_ARCH_HEXAGON_BARRIER_H_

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

static ALWAYS_INLINE void z_barrier_dmem_fence_full(void)
{
	__asm__ volatile ("barrier" ::: "memory");
}

/* syncht also waits for uncached and device stores to complete */
static ALWAYS_INLINE void z_barrier_dsync_fence_full(void)
{
	__asm__ volatile ("syncht" ::: "memory");
}

static ALWAYS_INLINE void z_barrier_isync_fence_full(void)
{
	__asm__ volatile ("isync" ::: "memory");
}

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_ARCH_HEXAGON_BARRIER_H_ */

/*
 * Copyright (c) 2026 Analog Devices, Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Cortex-A/R outer (L2) cache maintenance hooks (arch-internal).
 *
 * These declarations are deliberately NOT part of the public cache API. The
 * arch d-cache operations in cortex_a_r/cache.c pair every L1 maintenance op
 * with the matching outer-cache op through the z_arm_outer_cache_* hooks.
 * They are strongly defined by whichever outer-cache driver selects
 * CONFIG_OUTER_CACHE (e.g. cortex_a_r/pl310.c) - there is no weak fallback,
 * so any driver selecting CONFIG_OUTER_CACHE must provide all of them.
 */

#ifndef ZEPHYR_ARCH_ARM_INCLUDE_CORTEX_A_R_OUTER_CACHE_H_
#define ZEPHYR_ARCH_ARM_INCLUDE_CORTEX_A_R_OUTER_CACHE_H_

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Flush an address range in the outer cache.
 *
 * Paired with the L1 flush by the arch d-cache range operations. Provided by
 * the outer-cache driver.
 */
void z_arm_outer_cache_flush_range(void *addr, size_t size);

/**
 * @brief Invalidate an address range in the outer cache.
 *
 * Paired with the L1 invalidate by the arch d-cache range operations. Provided
 * by the outer-cache driver.
 */
void z_arm_outer_cache_invd_range(void *addr, size_t size);

/**
 * @brief Flush and invalidate an address range in the outer cache.
 *
 * Paired with the L1 flush-and-invalidate by the arch d-cache range
 * operations. Provided by the outer-cache driver.
 */
void z_arm_outer_cache_flush_and_invd_range(void *addr, size_t size);

/**
 * @brief Flush the entire outer cache.
 *
 * Paired with the L1 flush-all by the arch d-cache operations. Provided by
 * the outer-cache driver.
 */
void z_arm_outer_cache_flush_all(void);

/**
 * @brief Flush and invalidate the entire outer cache.
 *
 * Paired with the L1 flush-and-invalidate-all by the arch d-cache operations.
 * Provided by the outer-cache driver.
 */
void z_arm_outer_cache_flush_and_invd_all(void);

/**
 * @brief Disable this CPU's D-cache and the outer cache.
 *
 * Clears SCTLR.C, leaves no dirty line of this CPU in L1 or the outer cache
 * and turns the outer cache off. Called by arch_dcache_disable(). Provided by
 * the outer-cache driver.
 */
void z_arm_outer_cache_dcache_disable(void);

/**
 * @brief Turn the outer cache back on after z_arm_outer_cache_dcache_disable().
 *
 * Called by arch_dcache_enable() after SCTLR.C is set. Does nothing if the
 * controller is already enabled. Provided by the outer-cache driver.
 */
void z_arm_outer_cache_enable(void);

/**
 * @brief Enable the outer cache.
 *
 * Called from arch_cache_init() on the boot CPU, before the MMU and L1 are
 * enabled. Does nothing if the controller is already enabled.
 */
void z_arm_outer_cache_init(void);

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_ARCH_ARM_INCLUDE_CORTEX_A_R_OUTER_CACHE_H_ */

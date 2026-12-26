/*
 * Copyright (c) 2026 Yuzuki Tsuru
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Access to registers that are restricted to M-mode
 *
 * With CONFIG_PMP_KERNEL_MODE_DYNAMIC the kernel runs with mstatus.MPRV set and
 * MPP = U, so that PMP applies to it. Its loads and stores then have U-mode
 * privilege, and register blocks that are restricted to M-mode may ignore them.
 *
 * Use these helpers only around accesses to such register blocks: memory
 * protection based on MPRV, such as the PMP stack guard, is inactive between
 * the two calls.
 */

#ifndef ZEPHYR_INCLUDE_ARCH_RISCV_MMODE_ACCESS_H_
#define ZEPHYR_INCLUDE_ARCH_RISCV_MMODE_ACCESS_H_

#include <zephyr/arch/riscv/csr.h>
#include <zephyr/sys/util_macro.h>
#include <zephyr/toolchain.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Give loads and stores M-mode privilege
 *
 * @return Key to pass to z_riscv_mmode_access_end()
 */
static ALWAYS_INLINE unsigned long z_riscv_mmode_access_begin(void)
{
	if (IS_ENABLED(CONFIG_PMP_KERNEL_MODE_DYNAMIC)) {
		return csr_read_clear(mstatus, MSTATUS_MPRV) & MSTATUS_MPRV;
	}

	return 0;
}

/**
 * @brief Restore the privilege of loads and stores
 *
 * @param key Return value of the matching z_riscv_mmode_access_begin()
 */
static ALWAYS_INLINE void z_riscv_mmode_access_end(unsigned long key)
{
	if (IS_ENABLED(CONFIG_PMP_KERNEL_MODE_DYNAMIC)) {
		csr_set(mstatus, key);
	}
}

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_ARCH_RISCV_MMODE_ACCESS_H_ */

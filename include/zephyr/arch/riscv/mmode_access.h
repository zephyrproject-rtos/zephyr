/*
 * Copyright (c) 2026 Yuzuki Tsuru
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Access to memory-mapped registers that are restricted to M-mode
 *
 * With CONFIG_PMP_KERNEL_MODE_DYNAMIC the kernel runs with mstatus.MPRV set and
 * MPP = U, so that PMP applies to it. Its loads and stores then have U-mode
 * privilege, and register blocks that are restricted to M-mode may ignore them.
 *
 * These functions clear MPRV for the register access only. Use them only for
 * such register blocks: PMP does not protect the kernel from a wrong address
 * passed to them.
 */

#ifndef ZEPHYR_INCLUDE_ARCH_RISCV_MMODE_ACCESS_H_
#define ZEPHYR_INCLUDE_ARCH_RISCV_MMODE_ACCESS_H_

#include <zephyr/arch/riscv/csr.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util_macro.h>
#include <zephyr/toolchain.h>
#include <zephyr/types.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @cond INTERNAL_HIDDEN */

/* Only for the functions below, which keep the time with MPRV clear short */
static ALWAYS_INLINE unsigned long z_riscv_mprv_clear(void)
{
	if (IS_ENABLED(CONFIG_PMP_KERNEL_MODE_DYNAMIC)) {
		return csr_read_clear(mstatus, MSTATUS_MPRV) & MSTATUS_MPRV;
	}

	return 0;
}

static ALWAYS_INLINE void z_riscv_mprv_restore(unsigned long mprv)
{
	if (IS_ENABLED(CONFIG_PMP_KERNEL_MODE_DYNAMIC)) {
		csr_set(mstatus, mprv);
	}
}

/** @endcond */

/**
 * @brief Read a 32-bit register with M-mode privilege
 *
 * @param addr Address of the register
 *
 * @return Value of the register
 */
static ALWAYS_INLINE uint32_t z_riscv_mmode_read32(mem_addr_t addr)
{
	unsigned long mprv = z_riscv_mprv_clear();
	uint32_t value = sys_read32(addr);

	z_riscv_mprv_restore(mprv);

	return value;
}

/**
 * @brief Write a 32-bit register with M-mode privilege
 *
 * @param value Value to write
 * @param addr Address of the register
 */
static ALWAYS_INLINE void z_riscv_mmode_write32(uint32_t value, mem_addr_t addr)
{
	unsigned long mprv = z_riscv_mprv_clear();

	sys_write32(value, addr);
	z_riscv_mprv_restore(mprv);
}

/**
 * @brief Read a 64-bit counter with M-mode privilege
 *
 * RV32 reads the two halves separately, and repeats this until the high half
 * does not change in between. MPRV is cleared once for the whole sequence.
 *
 * @param addr Address of the counter
 *
 * @return Value of the counter
 */
static ALWAYS_INLINE uint64_t z_riscv_mmode_read_counter64(mem_addr_t addr)
{
	unsigned long mprv = z_riscv_mprv_clear();
	uint64_t value;

#ifdef CONFIG_64BIT
	value = sys_read64(addr);
#else
	uint32_t lo, hi;

	do {
		hi = sys_read32(addr + 4U);
		lo = sys_read32(addr);
	} while (sys_read32(addr + 4U) != hi);

	value = ((uint64_t)hi << 32) | lo;
#endif

	z_riscv_mprv_restore(mprv);

	return value;
}

#if defined(CONFIG_64BIT) || defined(__DOXYGEN__)
/**
 * @brief Write a 64-bit register with M-mode privilege
 *
 * Only available on RV64, where this is a single store.
 *
 * @param value Value to write
 * @param addr Address of the register
 */
static ALWAYS_INLINE void z_riscv_mmode_write64(uint64_t value, mem_addr_t addr)
{
	unsigned long mprv = z_riscv_mprv_clear();

	sys_write64(value, addr);
	z_riscv_mprv_restore(mprv);
}
#endif

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_ARCH_RISCV_MMODE_ACCESS_H_ */

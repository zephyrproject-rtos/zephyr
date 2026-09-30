/*
 * Copyright (c) 2020 Antony Pavlov <antonynpavlov@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Full C support initialization
 */

#include <zephyr/irq.h>
#include <zephyr/platform/hooks.h>
#include <zephyr/arch/cache.h>
#include <zephyr/arch/common/xip.h>
#include <zephyr/arch/common/init.h>

#include <mips/mipsregs.h>

#define EXC_VECTOR_OFFSET 0x180U
#define EXC_VECTOR_SIZE   0x80U

/* Line size from a CP0 Config1 field: 0 means no cache, otherwise 2 << n bytes */
static size_t cache_line_size(uint32_t field)
{
	return (field == 0U) ? 0U : ((size_t)2U << field);
}

static void dcache_flush_range(uintptr_t start, uintptr_t end)
{
	uint32_t config1 = read_c0_config1();
	size_t line = cache_line_size((config1 & CONF1_DL_MASK) >> CONF1_DL_SHIFT);

	if (line == 0U) {
		return;
	}

	for (uintptr_t addr = ROUND_DOWN(start, line); addr < end; addr += line) {
		mips_cache_op(CACHE_HIT_WRITEBACK_INV_D, addr);
	}

	mips_sync();
}

static void icache_invalidate_range(uintptr_t start, uintptr_t end)
{
	uint32_t config1 = read_c0_config1();
	size_t line = cache_line_size((config1 & CONF1_IL_MASK) >> CONF1_IL_SHIFT);

	if (line == 0U) {
		return;
	}

	for (uintptr_t addr = ROUND_DOWN(start, line); addr < end; addr += line) {
		mips_cache_op(CACHE_HIT_INVALIDATE_I, addr);
	}

	mips_sync();
}

static void interrupt_init(void)
{
	extern char __isr_vec[];
	extern uint32_t mips_cp0_status_int_mask;
	uintptr_t vector;

	irq_lock();

	mips_cp0_status_int_mask = 0;

	vector = 0x80000000U + EXC_VECTOR_OFFSET;

	memcpy((void *)vector, __isr_vec, EXC_VECTOR_SIZE);

	/*
	 * The vector was written through the data cache but is fetched
	 * through the instruction cache.
	 */
	dcache_flush_range(vector, vector + EXC_VECTOR_SIZE);
	icache_invalidate_range(vector, vector + EXC_VECTOR_SIZE);

	/*
	 * Disable boot exception vector in BOOTROM,
	 * use exception vector in RAM.
	 */
	write_c0_status(read_c0_status() & ~(ST0_BEV));
}

/**
 *
 * @brief Prepare to and run C code
 *
 * This routine prepares for the execution of and runs C code.
 *
 * @return N/A
 */

FUNC_NORETURN void z_prep_c(void)
{
	soc_prep_hook();

	arch_bss_zero();

	interrupt_init();
#if CONFIG_ARCH_CACHE
	arch_cache_init();
#endif

	z_cstart();
	CODE_UNREACHABLE;
}

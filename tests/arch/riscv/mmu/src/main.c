/*
 * Copyright (C) 2026 Jisheng Zhang <jszhang@kernel.org>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/arch/riscv/csr.h>
#include <zephyr/kernel/mm.h>
#include <zephyr/ztest.h>

ZTEST(riscv_mmu, test_kernel_identity_mappings)
{
	static uint32_t writable_page[1024] __aligned(4096);
	uintptr_t phys;
	uintptr_t satp = csr_read(satp);
	uintptr_t va = (uintptr_t)writable_page;
	uintptr_t *table;
	uintptr_t pte;
	unsigned int levels;
	unsigned int index_bits;

#if defined(CONFIG_RISCV_MMU_SV32)
	zassert_equal(satp >> 31, SATP_MODE_SV32);
	table = (uintptr_t *)((satp & SATP32_PPN) << 12);
	levels = 2;
	index_bits = 10;
#else
	table = (uintptr_t *)((satp & SATP64_PPN) << 12);
	index_bits = 9;
#if defined(CONFIG_RISCV_MMU_SV39)
	zassert_equal(satp >> 60, SATP_MODE_SV39);
	levels = 3;
#else
	zassert_equal(satp >> 60, SATP_MODE_SV48);
	levels = 4;
#endif
#endif
	for (unsigned int level = 0; level < levels; level++) {
		unsigned int shift = 12 + index_bits * (levels - 1 - level);

		pte = table[(va >> shift) & ((1U << index_bits) - 1)];
		if (level != levels - 1) {
			zassert_equal(pte & 0xf, 0x1); /* Non-leaf PTE */
			table = (uintptr_t *)((pte >> 10) << 12);
		}
	}
	zassert_equal(pte & 0xf, 0x7); /* Valid, read, write */
	zassert_equal((pte >> 10) << 12, va);
	zassert_equal(arch_page_phys_get(writable_page, &phys), 0);
	zassert_equal(phys, (uintptr_t)writable_page);

	writable_page[0] = 0x12345678;
	zassert_equal(writable_page[0], 0x12345678);
}

ZTEST_SUITE(riscv_mmu, NULL, NULL, NULL, NULL, NULL);

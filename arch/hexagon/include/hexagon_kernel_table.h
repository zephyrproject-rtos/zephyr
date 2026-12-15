/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_ARCH_HEXAGON_INCLUDE_HEXAGON_KERNEL_TABLE_H_
#define ZEPHYR_ARCH_HEXAGON_INCLUDE_HEXAGON_KERNEL_TABLE_H_

/* Kernel page table, built by mmu.c and copied into memory domain tables */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <zephyr/kernel.h>
#include <zephyr/arch/hexagon/mmu.h>
#include <hexagon_page_table.h>

extern uint32_t hexagon_kernel_l1[HEXAGON_MMU_L1_ENTRIES];

extern hexagon_kernel_vm_l2_t hexagon_kernel_vm_l2;

extern struct hexagon_mmu_table_stats hexagon_stats;

static inline uint32_t hexagon_kernel_pte_get(uintptr_t va)
{
	return hexagon_table_pte_get(hexagon_kernel_l1, va);
}

/* va must be in KERNEL_VM */
static inline uint32_t *hexagon_kernel_ptep(uintptr_t va)
{
	return hexagon_kernel_vm_pte(hexagon_kernel_vm_l2, va);
}

/* first_pte 0 clears the range, else the PPN advances per page */
void hexagon_kernel_ptes_write(uintptr_t va, size_t size, uint32_t first_pte);

/* Memory domain tables hold copies of the kernel PTEs */
void hexagon_kernel_ptes_changed(uintptr_t start, size_t size, bool flush);

/* Provided with USERSPACE, declared for IS_ENABLED() callers */

/* Copy kernel PTE changes in [start, start + size) into the domain tables */
void hexagon_mem_domain_kernel_ptes_changed(uintptr_t start, size_t size, bool flush);

/* PTE of va in the table installed on this CPU */
uint32_t hexagon_mem_domain_installed_pte_get(uintptr_t va);

#endif /* ZEPHYR_ARCH_HEXAGON_INCLUDE_HEXAGON_KERNEL_TABLE_H_ */

/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Kernel page table accesses of the GDB stub */

#include <zephyr/kernel.h>
#include <zephyr/debug/gdbstub.h>
#include <hexagon_kernel_table.h>
#include "gdbstub_internal.h"

void hexagon_gdb_text_perm_set(bool writable)
{
	uintptr_t start = ROUND_DOWN((uintptr_t)__text_region_start, CONFIG_MMU_PAGE_SIZE);
	uintptr_t end = ROUND_UP((uintptr_t)__text_region_end, CONFIG_MMU_PAGE_SIZE);

	/* Not hexagon_pte_perms_set(), which never adds W with DEMAND_PAGING */
	for (uintptr_t va = start; va < end; va += CONFIG_MMU_PAGE_SIZE) {
		uint32_t *pte = hexagon_kernel_ptep(va);

		if ((*pte & __HVM_PTE_X) != 0U) {
			*pte = writable ? (*pte | __HVM_PTE_W) : (*pte & ~__HVM_PTE_W);
		}
	}

	hexagon_kernel_ptes_changed(start, end - start, true);
}

/* A fault in the stub is fatal, so every page must allow the access */
static bool mem_pages_allow(uintptr_t addr, size_t len, uint32_t perm)
{
	uintptr_t page = ROUND_DOWN(addr, CONFIG_MMU_PAGE_SIZE);
	size_t pages;

	if (len == 0U) {
		return true;
	}

	/* The region check bounds addr + len */
	pages = ((addr - page) + (len - 1U)) / CONFIG_MMU_PAGE_SIZE + 1U;
	for (size_t i = 0; i < pages; i++) {
		uintptr_t va = page + (i * CONFIG_MMU_PAGE_SIZE);
		uint32_t pte = IS_ENABLED(CONFIG_USERSPACE)
				       ? hexagon_mem_domain_installed_pte_get(va)
				       : hexagon_kernel_pte_get(va);

		if ((pte & perm) == 0U) {
			return false;
		}
	}

	return true;
}

bool arch_gdb_mem_can_read(uintptr_t addr, size_t len)
{
	return mem_pages_allow(addr, len, __HVM_PTE_R);
}

bool arch_gdb_mem_can_write(uintptr_t addr, size_t len)
{
	return mem_pages_allow(addr, len, __HVM_PTE_W);
}

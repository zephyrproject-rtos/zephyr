/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Kernel page table accesses of the GDB stub */

#include <zephyr/kernel.h>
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

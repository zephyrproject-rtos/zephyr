/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Hexagon demand paging on HVM page tables
 */

#include <zephyr/kernel.h>
#include <zephyr/kernel/mm.h>
#include <zephyr/kernel/mm/demand_paging.h>
#include <zephyr/arch/hexagon/mmu.h>
#include <kernel_internal.h>
#include <mmu.h>
#include <hexagon_vm.h>
#include <hexagon_mmu.h>
#include <hexagon_page_table.h>
#include <hexagon_kernel_table.h>

void arch_mem_page_out(void *addr, uintptr_t location)
{
	uint32_t pte = hexagon_pte_full(*hexagon_kernel_ptep((uintptr_t)addr));

	hexagon_kernel_ptes_write((uintptr_t)addr, CONFIG_MMU_PAGE_SIZE,
				  hexagon_pte_paged_out(pte, location));
}

void arch_mem_page_in(void *addr, uintptr_t phys)
{
	uint32_t pte = hexagon_pte_full(*hexagon_kernel_ptep((uintptr_t)addr));

	pte = ((uint32_t)phys & HEXAGON_PTE_ADDR_MASK) | (pte & ~HEXAGON_PTE_ADDR_MASK);
	if ((pte & __HVM_PTE_W) != 0U) {
		pte = (pte & ~__HVM_PTE_W) | HEXAGON_PTE_SW_CLEAN;
	}
	hexagon_kernel_ptes_write((uintptr_t)addr, CONFIG_MMU_PAGE_SIZE, pte);
}

void arch_mem_scratch(uintptr_t phys)
{
	hexagon_kernel_ptes_write((uintptr_t)K_MEM_SCRATCH_PAGE, CONFIG_MMU_PAGE_SIZE,
				  hexagon_pte_encode(phys, __HVM_PTE_R | __HVM_PTE_W,
						     __HEXAGON_C_WB_L2));
}

enum arch_page_location arch_page_location_get(void *addr, uintptr_t *location)
{
	uint32_t pte;

	if (!hexagon_in_kernel_vm((uintptr_t)addr)) {
		return ARCH_PAGE_LOCATION_BAD;
	}
	pte = *hexagon_kernel_ptep((uintptr_t)addr);
	if (pte == 0U) {
		return ARCH_PAGE_LOCATION_BAD;
	}

	*location = pte & HEXAGON_PTE_ADDR_MASK;

	return hexagon_pte_is_paged_out(pte) ? ARCH_PAGE_LOCATION_PAGED_OUT
					     : ARCH_PAGE_LOCATION_PAGED_IN;
}

/* HVM has no accessed bit, every resident page counts as accessed */
uintptr_t arch_page_info_get(void *addr, uintptr_t *phys, bool clear_accessed)
{
	uint32_t *ptep;
	uint32_t pte;

	ARG_UNUSED(clear_accessed);

	if (!hexagon_in_kernel_vm((uintptr_t)addr)) {
		return ARCH_DATA_PAGE_NOT_MAPPED;
	}
	ptep = hexagon_kernel_ptep((uintptr_t)addr);
	pte = *ptep;
	if (pte == 0U) {
		return ARCH_DATA_PAGE_NOT_MAPPED;
	}
	if (phys != NULL) {
		*phys = pte & HEXAGON_PTE_ADDR_MASK;
	}
	if (hexagon_pte_is_paged_out(pte)) {
		return 0U;
	}

	return ARCH_DATA_PAGE_LOADED | ARCH_DATA_PAGE_ACCESSED |
	       (((pte & __HVM_PTE_W) != 0U) ? ARCH_DATA_PAGE_DIRTY : 0U);
}

static uint32_t hexagon_installed_pte_get(uintptr_t va)
{
	if (IS_ENABLED(CONFIG_USERSPACE)) {
		return hexagon_mem_domain_installed_pte_get(va);
	}

	return hexagon_kernel_pte_get(va);
}

static bool hexagon_page_in_fault(uintptr_t va, bool irqs_enabled)
{
	bool ok;
#ifdef CONFIG_USERSPACE
	uint8_t trap0_active = _current->arch.trap0_active;

	/* An interrupt taken meanwhile must not resync user mode */
	_current->arch.trap0_active = 1U;
#endif

	if (IS_ENABLED(CONFIG_DEMAND_PAGING_ALLOW_IRQ) && irqs_enabled) {
		(void)hexagon_vm_setie(VM_INT_ENABLE);
	}
	ok = k_mem_page_fault((void *)va);
	(void)hexagon_vm_setie(VM_INT_DISABLE);

#ifdef CONFIG_USERSPACE
	_current->arch.trap0_active = trap0_active;
#endif

	return ok;
}

/* Mark a clean page dirty */
static void hexagon_page_dirty(uintptr_t va)
{
	K_SPINLOCK(&z_mm_lock) {
		uint32_t pte = *hexagon_kernel_ptep(va);

		/* Unless evicted meanwhile */
		if (!hexagon_pte_is_paged_out(pte) && ((pte & HEXAGON_PTE_SW_CLEAN) != 0U)) {
			hexagon_kernel_ptes_write(va, CONFIG_MMU_PAGE_SIZE,
						  (pte | __HVM_PTE_W) & ~HEXAGON_PTE_SW_CLEAN);
		}
	}
}

bool hexagon_mmu_page_fault(uintptr_t va, uint32_t cause, bool user, bool irqs_enabled)
{
	uintptr_t page = ROUND_DOWN(va, CONFIG_MMU_PAGE_SIZE);
	uint32_t pte;
	uint32_t full;

	if (!hexagon_in_kernel_vm(va) || ((cause != (uint32_t)HEXAGON_CAUSE_PAGE_FAULT) &&
					  (cause != (uint32_t)HEXAGON_CAUSE_NO_WRITE))) {
		return false;
	}

	pte = hexagon_installed_pte_get(va);
	full = hexagon_pte_full(pte);
	if ((pte == 0U) || (user && ((full & __HVM_PTE_U) == 0U))) {
		return false;
	}

	if (cause == (uint32_t)HEXAGON_CAUSE_PAGE_FAULT) {
		if ((full & HEXAGON_PTE_RWX) == 0U) {
			return false;
		}
		pte = *hexagon_kernel_ptep(page);
		/* Paged in by another CPU, a domain copy can lag behind */
		if (!hexagon_pte_is_paged_out(pte)) {
			return true;
		}
		return hexagon_page_in_fault(page, irqs_enabled);
	}

	if (cause == (uint32_t)HEXAGON_CAUSE_NO_WRITE) {
		if ((full & __HVM_PTE_W) == 0U) {
			return false;
		}
		/* W already set means another CPU dirtied it */
		if ((pte & __HVM_PTE_W) == 0U) {
			hexagon_page_dirty(page);
		}
		return true;
	}

	return false;
}

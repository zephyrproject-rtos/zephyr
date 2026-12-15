/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_ARCH_HEXAGON_INCLUDE_HEXAGON_PAGE_TABLE_H_
#define ZEPHYR_ARCH_HEXAGON_INCLUDE_HEXAGON_PAGE_TABLE_H_

/*
 * HVM VM_TRANS_TYPE_TABLE format. Each L1 entry maps a 4MB block or points to
 * an L2 table. An L2 table of size code s (4KB to 1MB) holds 4^(5 - s) pages of
 * 4KB << 2s and is aligned to its size. HVM ignores the size field of L2
 * entries. KERNEL_VM uses 4KB pages.
 */

#include <zephyr/devicetree.h>
#include <zephyr/sys/util.h>
#include <hexagon_vm.h>

#define HEXAGON_MMU_PAGE_SHIFT 12U
#define HEXAGON_MMU_L1_SHIFT   22U
#define HEXAGON_MMU_L1_SIZE    BIT(HEXAGON_MMU_L1_SHIFT)
#define HEXAGON_MMU_L1_ENTRIES BIT(32U - HEXAGON_MMU_L1_SHIFT)
#define HEXAGON_MMU_L2_ENTRIES BIT(HEXAGON_MMU_L1_SHIFT - HEXAGON_MMU_PAGE_SHIFT)
#define HEXAGON_MMU_PDE_SIZE   4U

#define HEXAGON_BLOCK_PDE(base, perms, cache_attr)                                                 \
	((base) | (perms) | ((cache_attr) << HVM_PTE_C_SHIFT) | __HVM_PDE_S_4MB)

#define HEXAGON_CONSOLE_BLOCK_PERMS (__HVM_PTE_R | __HVM_PTE_W | __HVM_PTE_SHARED)
#define HEXAGON_HVM_BLOCK_PERMS     (__HVM_PTE_R | __HVM_PTE_W | __HVM_PTE_X)

#if DT_HAS_CHOSEN(zephyr_console)
#define HEXAGON_CONSOLE_BLOCK_BASE (HVM_CONSOLE_BASE & ~(HEXAGON_MMU_L1_SIZE - 1U))
#define HEXAGON_CONSOLE_PDE_OFFSET                                                                 \
	((HVM_CONSOLE_BASE >> HEXAGON_MMU_L1_SHIFT) * HEXAGON_MMU_PDE_SIZE)
#endif

#ifndef _ASMLANGUAGE

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/sys/barrier.h>

#define HEXAGON_MMU_L1_TABLE_SIZE (HEXAGON_MMU_L1_ENTRIES * sizeof(uint32_t))
#define HEXAGON_MMU_L2_TABLE_SIZE (HEXAGON_MMU_L2_ENTRIES * sizeof(uint32_t))

#define HEXAGON_KERNEL_VM_L1_FIRST  (CONFIG_KERNEL_VM_BASE >> HEXAGON_MMU_L1_SHIFT)
#define HEXAGON_KERNEL_VM_L2_TABLES (CONFIG_KERNEL_VM_SIZE >> HEXAGON_MMU_L1_SHIFT)

/* KERNEL_VM ends below 4GB, see mmu.c */
#define HEXAGON_KERNEL_VM_START ((uintptr_t)CONFIG_KERNEL_VM_BASE)
#define HEXAGON_KERNEL_VM_SIZE  ((size_t)CONFIG_KERNEL_VM_SIZE)
#define HEXAGON_KERNEL_VM_END   (HEXAGON_KERNEL_VM_START + HEXAGON_KERNEL_VM_SIZE)

#define HEXAGON_PTE_ADDR_MASK GENMASK(31U, HEXAGON_MMU_PAGE_SHIFT)
#define HEXAGON_PTE_PERM_MASK (__HVM_PTE_R | __HVM_PTE_W | __HVM_PTE_X | __HVM_PTE_U)

/*
 * With DEMAND_PAGING a nonzero PTE with R/W/X clear is paged out. Its PPN holds
 * the backing store location and bits 0-2, which HVM ignores, hold R/W/X. A
 * resident page not written since page-in has W clear and SW_CLEAN set, so its
 * first write faults and marks it dirty.
 *
 * With HEXAGON_MMU_ACCESSED, clearing the accessed state makes a resident page
 * old. R/W/X move to bits 0-2 as when paged out, SW_OLD (the T bit, which HVM
 * ignores) is set, the PPN stays and SW_OLD_CLEAN saves SW_CLEAN. The next
 * access faults and makes the page young again.
 */
#define HEXAGON_PTE_RWX          (__HVM_PTE_R | __HVM_PTE_W | __HVM_PTE_X)
#define HEXAGON_PTE_RWX_SHIFT    9U
#define HEXAGON_PTE_SW_MASK      (HEXAGON_PTE_RWX >> HEXAGON_PTE_RWX_SHIFT)
#define HEXAGON_PTE_SW_CLEAN     (__HVM_PTE_W >> HEXAGON_PTE_RWX_SHIFT)
#define HEXAGON_PTE_SW_OLD       BIT(4)
#define HEXAGON_PTE_SW_OLD_CLEAN __HVM_PTE_SHARED

typedef uint32_t hexagon_kernel_vm_l2_t[HEXAGON_KERNEL_VM_L2_TABLES][HEXAGON_MMU_L2_ENTRIES];

/* Domain page table, a copy of the kernel L1 */
struct hexagon_domain_table {
	uint32_t l1[HEXAGON_MMU_L1_ENTRIES];
};

static inline uint32_t hexagon_pte_encode(uintptr_t pa, uint32_t perms, uint32_t cache_attr)
{
	return ((uint32_t)pa & HEXAGON_PTE_ADDR_MASK) | perms |
	       ((cache_attr & HVM_PTE_C_MASK) << HVM_PTE_C_SHIFT);
}

static inline bool hexagon_pte_is_old(uint32_t pte)
{
	return IS_ENABLED(CONFIG_HEXAGON_MMU_ACCESSED) && ((pte & HEXAGON_PTE_RWX) == 0U) &&
	       ((pte & HEXAGON_PTE_SW_OLD) != 0U);
}

static inline bool hexagon_pte_is_paged_out(uint32_t pte)
{
	return IS_ENABLED(CONFIG_DEMAND_PAGING) && (pte != 0U) && ((pte & HEXAGON_PTE_RWX) == 0U) &&
	       !hexagon_pte_is_old(pte);
}

static inline uint32_t hexagon_pte_paged_out(uint32_t pte, uintptr_t location)
{
	return ((uint32_t)location & HEXAGON_PTE_ADDR_MASK) |
	       (pte & ~(HEXAGON_PTE_ADDR_MASK | HEXAGON_PTE_RWX | HEXAGON_PTE_SW_MASK)) |
	       ((pte & HEXAGON_PTE_RWX) >> HEXAGON_PTE_RWX_SHIFT);
}

/* pte resident and dirty */
static inline uint32_t hexagon_pte_full(uint32_t pte)
{
	uint32_t rwx = 0U;

	if (hexagon_pte_is_old(pte)) {
		rwx = (pte & HEXAGON_PTE_SW_MASK) << HEXAGON_PTE_RWX_SHIFT;
		pte &= ~(HEXAGON_PTE_SW_OLD | HEXAGON_PTE_SW_OLD_CLEAN);
	} else if (hexagon_pte_is_paged_out(pte)) {
		rwx = (pte & HEXAGON_PTE_SW_MASK) << HEXAGON_PTE_RWX_SHIFT;
	} else if (IS_ENABLED(CONFIG_DEMAND_PAGING) && ((pte & HEXAGON_PTE_SW_CLEAN) != 0U)) {
		rwx = __HVM_PTE_W;
	} else {
		/* Resident and dirty, or no demand paging */
	}

	return (pte | rwx) & ~HEXAGON_PTE_SW_MASK;
}

/*
 * Keeps pte paged out, old or clean. With DEMAND_PAGING it never adds W the
 * kernel PTE lacks, a write the kernel PTE can't see would not dirty the page.
 */
static inline uint32_t hexagon_pte_perms_set(uint32_t pte, uint32_t perms)
{
	uint32_t base = pte & ~(HEXAGON_PTE_PERM_MASK | HEXAGON_PTE_SW_MASK);

	if (IS_ENABLED(CONFIG_DEMAND_PAGING) && ((hexagon_pte_full(pte) & __HVM_PTE_W) == 0U)) {
		perms &= ~__HVM_PTE_W;
	}
	if (hexagon_pte_is_paged_out(pte) || hexagon_pte_is_old(pte)) {
		return hexagon_pte_paged_out(base | perms, pte);
	}
	if (IS_ENABLED(CONFIG_DEMAND_PAGING) && ((pte & HEXAGON_PTE_SW_CLEAN) != 0U) &&
	    ((perms & __HVM_PTE_W) != 0U)) {
		return base | (perms & ~__HVM_PTE_W) | HEXAGON_PTE_SW_CLEAN;
	}

	return base | perms;
}

static inline uint32_t hexagon_pte_old(uint32_t pte)
{
	uint32_t clean = ((pte & HEXAGON_PTE_SW_CLEAN) != 0U) ? HEXAGON_PTE_SW_OLD_CLEAN : 0U;

	return hexagon_pte_paged_out(hexagon_pte_full(pte), pte) | HEXAGON_PTE_SW_OLD | clean;
}

/* Keeps the page clean */
static inline uint32_t hexagon_pte_young(uint32_t pte)
{
	uint32_t full = hexagon_pte_full(pte);

	if (((pte & HEXAGON_PTE_SW_OLD_CLEAN) != 0U) && ((full & __HVM_PTE_W) != 0U)) {
		return (full & ~__HVM_PTE_W) | HEXAGON_PTE_SW_CLEAN;
	}

	return full;
}

static inline bool hexagon_in_kernel_vm(uintptr_t va)
{
	return IN_RANGE(va, HEXAGON_KERNEL_VM_START, HEXAGON_KERNEL_VM_END - 1U);
}

static inline uint32_t hexagon_l1_index(uintptr_t va)
{
	return (uint32_t)(va >> HEXAGON_MMU_L1_SHIFT);
}

static inline uint32_t hexagon_l2_index(uintptr_t va)
{
	return (uint32_t)FIELD_GET(GENMASK(HEXAGON_MMU_L1_SHIFT - 1U, HEXAGON_MMU_PAGE_SHIFT), va);
}

/* va must be in KERNEL_VM */
static inline uint32_t *hexagon_kernel_vm_pte(hexagon_kernel_vm_l2_t l2, uintptr_t va)
{
	return &l2[(va - HEXAGON_KERNEL_VM_START) >> HEXAGON_MMU_L1_SHIFT][hexagon_l2_index(va)];
}

#define HEXAGON_PDE_L2_FLAGS_MASK 0xFU

#define HEXAGON_L2_PAGE_SHIFT(s) (HEXAGON_MMU_PAGE_SHIFT + (2U * (s)))

#define HEXAGON_L2_ENTRIES(s) BIT(HEXAGON_MMU_L1_SHIFT - HEXAGON_L2_PAGE_SHIFT(s))

static inline bool hexagon_pde_is_table(uint32_t pde)
{
	return (pde & HVM_PDE_S_MASK) <= __HVM_PDE_S_1MB;
}

/* NULL for a block or an invalid entry */
static inline uint32_t *hexagon_pde_to_l2(uint32_t pde)
{
	if (!hexagon_pde_is_table(pde)) {
		return NULL;
	}

	return (uint32_t *)(uintptr_t)(pde & ~HEXAGON_PDE_L2_FLAGS_MASK);
}

/* pde must be valid */
static inline uint32_t hexagon_pde_page_size(uint32_t pde)
{
	return hexagon_pde_is_table(pde) ? BIT(HEXAGON_L2_PAGE_SHIFT(pde & HVM_PDE_S_MASK))
					 : HEXAGON_MMU_L1_SIZE;
}

static inline uint32_t hexagon_pde_l2_index(uint32_t pde, uintptr_t va)
{
	uint32_t size = pde & HVM_PDE_S_MASK;

	return (uint32_t)(va >> HEXAGON_L2_PAGE_SHIFT(size)) & (HEXAGON_L2_ENTRIES(size) - 1U);
}

static inline uint32_t hexagon_l2_to_pde_sized(const uint32_t *l2, uint32_t size)
{
	return (uint32_t)(uintptr_t)l2 | size;
}

static inline uint32_t hexagon_l2_to_pde(const uint32_t *l2)
{
	return hexagon_l2_to_pde_sized(l2, __HVM_PDE_S_4KB);
}

static inline void hexagon_kernel_vm_link(uint32_t *l1, hexagon_kernel_vm_l2_t l2)
{
	for (uint32_t i = 0U; i < HEXAGON_KERNEL_VM_L2_TABLES; i++) {
		l1[HEXAGON_KERNEL_VM_L1_FIRST + i] = hexagon_l2_to_pde(l2[i]);
	}
}

static inline int32_t hexagon_page_table_newmap(uint32_t *l1, uint32_t tlb_flush_flag)
{
	return hexagon_vm_newmap(l1, VM_TRANS_TYPE_TABLE, tlb_flush_flag);
}

/* HVM only rejects a malformed table */
static inline void hexagon_page_table_install(uint32_t *l1, uint32_t tlb_flush_flag)
{
	if (hexagon_page_table_newmap(l1, tlb_flush_flag) != 0) {
		k_panic();
	}
}

static inline void hexagon_tlb_flush(uintptr_t va, size_t size)
{
	int32_t ret;

	/* Table writes complete before HVM walks the table again */
	barrier_dmem_fence_full();
	ret = hexagon_vm_clrmap((void *)va, size);

	__ASSERT(ret == 0, "vmclrmap failed: %d", ret);
	ARG_UNUSED(ret);
}

/* Returns a PTE, a block L1 entry, or 0 if va is unmapped */
static inline uint32_t hexagon_table_pte_get(const uint32_t *l1, uintptr_t va)
{
	uint32_t pde = l1[hexagon_l1_index(va)];
	const uint32_t *l2 = hexagon_pde_to_l2(pde);

	if (l2 != NULL) {
		return l2[hexagon_pde_l2_index(pde, va)];
	}

	return ((pde & HVM_PDE_S_MASK) == HVM_PDE_S_INVALID) ? 0U : pde;
}

#endif /* _ASMLANGUAGE */

#endif /* ZEPHYR_ARCH_HEXAGON_INCLUDE_HEXAGON_PAGE_TABLE_H_ */

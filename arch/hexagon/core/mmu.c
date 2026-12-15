/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Hexagon kernel page table on HVM
 *
 * Replaces the RWX boot table so no part of the image is both writable and
 * executable. Text is R+X and rodata R, both with U set. Image RAM is R+W
 * for the kernel only. These use 4KB pages, RAM up to the next 4MB
 * boundary. The console and the HVM kernel image keep 4MB blocks.
 */

#include <zephyr/kernel.h>
#include <zephyr/devicetree.h>
#include <zephyr/init.h>
#include <zephyr/linker/linker-defs.h>
#include <kernel_internal.h>
#include <mmu.h>
#include <hexagon_vm.h>
#include <hexagon_mmu.h>
#include <hexagon_page_table.h>
#include <hexagon_kernel_table.h>

#define HEXAGON_HVM_BASE ((uintptr_t)CONFIG_HEXAGON_H2_KERNEL_BASE)
#define HEXAGON_HVM_SIZE ((size_t)CONFIG_HEXAGON_H2_KERNEL_SIZE)

#define HEXAGON_OUTSIDE_KERNEL_VM(base, size)                                                      \
	(((uint64_t)(base) + (size) <= CONFIG_KERNEL_VM_BASE) ||                                   \
	 ((uint64_t)(base) >= (uint64_t)CONFIG_KERNEL_VM_BASE + CONFIG_KERNEL_VM_SIZE))

BUILD_ASSERT(BIT(HEXAGON_MMU_PAGE_SHIFT) == CONFIG_MMU_PAGE_SIZE, "HVM page tables use 4KB pages");
BUILD_ASSERT(K_MEM_VM_OFFSET == 0, "the kernel image is identity mapped");
BUILD_ASSERT(IS_ALIGNED(CONFIG_KERNEL_VM_BASE, HEXAGON_MMU_L1_SIZE) &&
	     IS_ALIGNED(CONFIG_KERNEL_VM_SIZE, HEXAGON_MMU_L1_SIZE),
	     "KERNEL_VM must be 4MB-aligned");
BUILD_ASSERT((uint64_t)CONFIG_KERNEL_VM_BASE + CONFIG_KERNEL_VM_SIZE < BIT64(32),
	     "KERNEL_VM must end below 4GB");
BUILD_ASSERT(IS_ALIGNED(CONFIG_HEXAGON_H2_KERNEL_BASE, HEXAGON_MMU_L1_SIZE) &&
	     IS_ALIGNED(CONFIG_HEXAGON_H2_KERNEL_SIZE, HEXAGON_MMU_L1_SIZE),
	     "HVM kernel window must be 4MB-aligned");
BUILD_ASSERT((uint64_t)CONFIG_HEXAGON_H2_KERNEL_BASE + CONFIG_HEXAGON_H2_KERNEL_SIZE <= BIT64(32),
	     "HVM kernel window must end within the 32-bit address space");
BUILD_ASSERT(HEXAGON_OUTSIDE_KERNEL_VM(CONFIG_HEXAGON_H2_KERNEL_BASE,
				       CONFIG_HEXAGON_H2_KERNEL_SIZE),
	     "HVM kernel window overlaps KERNEL_VM");
#if DT_NODE_EXISTS(DT_NODELABEL(hvm_kernel))
/* The boot table maps the devicetree node and this table the Kconfig window */
BUILD_ASSERT((CONFIG_HEXAGON_H2_KERNEL_BASE == DT_REG_ADDR(DT_NODELABEL(hvm_kernel))) &&
	     (CONFIG_HEXAGON_H2_KERNEL_SIZE == DT_REG_SIZE(DT_NODELABEL(hvm_kernel))),
	     "HEXAGON_H2_KERNEL_BASE/SIZE differ from the hvm_kernel devicetree node");
#endif
#if DT_HAS_CHOSEN(zephyr_console)
BUILD_ASSERT(HEXAGON_OUTSIDE_KERNEL_VM(HEXAGON_CONSOLE_BLOCK_BASE, HEXAGON_MMU_L1_SIZE),
	     "console 4MB block overlaps KERNEL_VM");
#endif

extern char __llext_heap_region_start[];
extern char __llext_heap_region_end[];

uint32_t hexagon_kernel_l1[HEXAGON_MMU_L1_ENTRIES] __aligned(HEXAGON_MMU_L1_TABLE_SIZE);

hexagon_kernel_vm_l2_t hexagon_kernel_vm_l2 __aligned(HEXAGON_MMU_L2_TABLE_SIZE);

/* Identity map [start, end), keeping pages already mapped by an earlier region */
static void hexagon_kernel_map_pages(uintptr_t start, uintptr_t end, uint32_t perms)
{
	for (uintptr_t va = ROUND_DOWN(start, CONFIG_MMU_PAGE_SIZE); va < end;
	     va += CONFIG_MMU_PAGE_SIZE) {
		uint32_t *pte = hexagon_kernel_ptep(va);

		if (*pte == 0U) {
			*pte = hexagon_pte_encode(va, perms, __HEXAGON_C_WB_L2);
		}
	}
}

/* EARLY because memory domains copy this table from PRE_KERNEL_1 on */
static int hexagon_kernel_map_init(void)
{
	ARRAY_FOR_EACH(hexagon_kernel_l1, i) {
		hexagon_kernel_l1[i] = HVM_PDE_S_INVALID;
	}
	hexagon_kernel_vm_link(hexagon_kernel_l1, hexagon_kernel_vm_l2);

	hexagon_kernel_map_pages((uintptr_t)__rom_region_start, (uintptr_t)__text_region_end,
				 __HVM_PTE_R | __HVM_PTE_X | __HVM_PTE_U);
	hexagon_kernel_map_pages((uintptr_t)__rodata_region_start, (uintptr_t)__rodata_region_end,
				 __HVM_PTE_R | __HVM_PTE_U);
	hexagon_kernel_map_pages((uintptr_t)_image_ram_start,
				 MIN(ROUND_UP((uintptr_t)_image_ram_end, HEXAGON_MMU_L1_SIZE),
				     HEXAGON_KERNEL_VM_END),
				 __HVM_PTE_R | __HVM_PTE_W);

#if DT_HAS_CHOSEN(zephyr_console)
	hexagon_kernel_l1[hexagon_l1_index(HEXAGON_CONSOLE_BLOCK_BASE)] = HEXAGON_BLOCK_PDE(
		HEXAGON_CONSOLE_BLOCK_BASE, HEXAGON_CONSOLE_BLOCK_PERMS, __HEXAGON_C_DEV);
#endif

	for (uint32_t i = 0U; i < (HEXAGON_HVM_SIZE >> HEXAGON_MMU_L1_SHIFT); i++) {
		uintptr_t base = HEXAGON_HVM_BASE + (i * HEXAGON_MMU_L1_SIZE);

		hexagon_kernel_l1[hexagon_l1_index(base)] =
			HEXAGON_BLOCK_PDE(base, HEXAGON_HVM_BLOCK_PERMS, __HEXAGON_C_WB_L2);
	}

	hexagon_page_table_install(hexagon_kernel_l1, VM_TLB_INVALIDATE_TRUE);

	return 0;
}

SYS_INIT(hexagon_kernel_map_init, EARLY, 0);

/* Memory domain tables hold copies of the kernel PTEs */
static void hexagon_kernel_ptes_changed(uintptr_t start, size_t size)
{
	if (IS_ENABLED(CONFIG_USERSPACE)) {
		hexagon_mem_domain_kernel_ptes_changed(start, size);
	} else {
		hexagon_tlb_flush(start, size);
	}
}

/* The linker places the llext heap unless LLEXT_CUSTOM_HEAP_PLACEMENT */
static bool hexagon_in_llext_heap(uintptr_t addr, size_t size)
{
	return IS_ENABLED(CONFIG_LLEXT) && !IS_ENABLED(CONFIG_LLEXT_CUSTOM_HEAP_PLACEMENT) &&
	       hexagon_range_within(addr, size, (uintptr_t)__llext_heap_region_start,
				    (uintptr_t)__llext_heap_region_end -
					    (uintptr_t)__llext_heap_region_start);
}

/* Only the llext heaps can change permissions, other RAM stays R|W */
static int hexagon_mmu_set_perms(uintptr_t addr, size_t size, uint32_t flags)
{
	uint32_t perms = __HVM_PTE_R;

	if (!hexagon_in_llext_heap(addr, size)) {
		return ((flags & K_MEM_PERM_EXEC) != 0U) ? -ENOTSUP : 0;
	}

	__ASSERT(IS_ALIGNED(addr, CONFIG_MMU_PAGE_SIZE) && IS_ALIGNED(size, CONFIG_MMU_PAGE_SIZE),
		 "unaligned range %#lx+%#zx", addr, size);

	if ((flags & K_MEM_PERM_RW) != 0U) {
		perms |= __HVM_PTE_W;
	}
	if ((flags & K_MEM_PERM_EXEC) != 0U) {
		perms |= __HVM_PTE_X;
	}

	for (size_t offset = 0U; offset < size; offset += CONFIG_MMU_PAGE_SIZE) {
		uint32_t *pte = hexagon_kernel_ptep(addr + offset);

		*pte = (*pte & ~HEXAGON_PTE_PERM_MASK) | perms;
	}

	hexagon_kernel_ptes_changed(addr, size);

	return 0;
}

/* The kernel is identity mapped, see CONFIG_KERNEL_DIRECT_MAP */
int hexagon_kernel_map(uintptr_t va, uintptr_t pa, size_t size, uint32_t flags)
{
	__ASSERT(va == pa, "hexagon requires CONFIG_KERNEL_DIRECT_MAP (virt %#lx != phys %#lx)",
		 va, pa);

	if (va != pa) {
		return -EINVAL;
	}

	return hexagon_mmu_set_perms(pa, size, flags);
}

int hexagon_kernel_unmap(uintptr_t va, size_t size)
{
	ARG_UNUSED(va);
	ARG_UNUSED(size);

	return 0;
}

int hexagon_kernel_phys_get(uintptr_t va, uintptr_t *pa)
{
	if (pa != NULL) {
		*pa = va;
	}

	return 0;
}

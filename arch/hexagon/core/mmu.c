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
 * for the kernel only. These use 4KB pages. The console and the HVM kernel
 * image keep 4MB blocks. hexagon_kernel_map() maps the rest of KERNEL_VM,
 * and with HEXAGON_MMU_DEVICE_MAP_DIRECT devices outside it.
 */

#include <zephyr/kernel.h>
#include <zephyr/devicetree.h>
#include <zephyr/init.h>
#include <zephyr/kernel/mm.h>
#include <zephyr/linker/linker-defs.h>
#include <zephyr/logging/log.h>
#include <zephyr/arch/hexagon/mmu.h>
#include <kernel_internal.h>
#include <mmu.h>
#include <hexagon_vm.h>
#include <hexagon_mmu.h>
#include <hexagon_page_table.h>
#include <hexagon_kernel_table.h>

LOG_MODULE_DECLARE(os, CONFIG_KERNEL_LOG_LEVEL);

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

uint32_t hexagon_kernel_l1[HEXAGON_MMU_L1_ENTRIES] __aligned(HEXAGON_MMU_L1_TABLE_SIZE);

hexagon_kernel_vm_l2_t hexagon_kernel_vm_l2 __aligned(HEXAGON_MMU_L2_TABLE_SIZE);

/* Updated under the pool locks */
struct hexagon_mmu_table_stats hexagon_stats;

#ifdef CONFIG_HEXAGON_MMU_TABLE_STATS
void hexagon_mmu_table_stats_get(struct hexagon_mmu_table_stats *stats)
{
	*stats = hexagon_stats;
}
#endif

/* Pages an earlier region already mapped are kept */
static void hexagon_kernel_map_pages(uintptr_t start, uintptr_t end, uint32_t perms,
				     uint32_t cache_attr)
{
	for (uintptr_t va = ROUND_DOWN(start, CONFIG_MMU_PAGE_SIZE); va < end;
	     va += CONFIG_MMU_PAGE_SIZE) {
		uint32_t *pte = hexagon_kernel_ptep(va);

		if (*pte == 0U) {
			*pte = hexagon_pte_encode(va, perms, cache_attr);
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
				 __HVM_PTE_R | __HVM_PTE_X | __HVM_PTE_U, __HEXAGON_C_WB_L2);
	hexagon_kernel_map_pages((uintptr_t)__rodata_region_start, (uintptr_t)__rodata_region_end,
				 __HVM_PTE_R | __HVM_PTE_U, __HEXAGON_C_WB_L2);
#ifdef CONFIG_NOCACHE_MEMORY
	hexagon_kernel_map_pages((uintptr_t)_nocache_ram_start, (uintptr_t)_nocache_ram_end,
				 __HVM_PTE_R | __HVM_PTE_W, __HEXAGON_C_UNC);
#endif
	hexagon_kernel_map_pages((uintptr_t)_image_ram_start, (uintptr_t)_image_ram_end,
				 __HVM_PTE_R | __HVM_PTE_W, __HEXAGON_C_WB_L2);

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

#ifdef CONFIG_NOCACHE_MEMORY
	/* Not in .bss, so the reset handler skips it */
	(void)memset(_nocache_noload_ram_start, 0, (size_t)_nocache_noload_ram_size);
#endif

	return 0;
}

SYS_INIT(hexagon_kernel_map_init, EARLY, 0);

/* Only frames inside zephyr,sram are tracked */
static void hexagon_frames_reserve(uint64_t start, uint64_t size)
{
	uint64_t end = MIN(start + size, (uint64_t)K_MEM_PHYS_RAM_END);

	for (uint64_t pa = ROUND_DOWN(MAX(start, (uint64_t)K_MEM_PHYS_RAM_START),
				      CONFIG_MMU_PAGE_SIZE);
	     pa < end; pa += CONFIG_MMU_PAGE_SIZE) {
		k_mem_page_frame_set(k_mem_phys_to_page_frame((uintptr_t)pa),
				     K_MEM_PAGE_FRAME_RESERVED);
	}
}

#define HEXAGON_FRAMES_RESERVE(node)                                                               \
	COND_CODE_1(DT_NODE_HAS_PROP(node, reg),                                                   \
		    (hexagon_frames_reserve(DT_REG_ADDR(node), DT_REG_SIZE(node));), ())

void arch_reserved_pages_update(void)
{
#if DT_NODE_EXISTS(DT_PATH(reserved_memory))
	DT_FOREACH_CHILD_STATUS_OKAY(DT_PATH(reserved_memory), HEXAGON_FRAMES_RESERVE)
#endif
}

/* Memory domain tables hold copies of the kernel PTEs */
static void hexagon_kernel_ptes_changed(uintptr_t start, size_t size, bool flush)
{
	if (IS_ENABLED(CONFIG_USERSPACE)) {
		hexagon_mem_domain_kernel_ptes_changed(start, size, flush);
	} else if (flush) {
		hexagon_tlb_flush(start, size);
	}
}

void hexagon_kernel_ptes_write(uintptr_t va, size_t size, uint32_t first_pte)
{
	bool changed = false;

	__ASSERT(IS_ALIGNED(va, CONFIG_MMU_PAGE_SIZE) && IS_ALIGNED(size, CONFIG_MMU_PAGE_SIZE),
		 "unaligned range %#lx+%#zx", va, size);
	__ASSERT(hexagon_range_within(va, size, HEXAGON_KERNEL_VM_START, HEXAGON_KERNEL_VM_SIZE),
		 "range %#lx+%#zx leaves KERNEL_VM", va, size);

	for (size_t offset = 0U; offset < size; offset += CONFIG_MMU_PAGE_SIZE) {
		uint32_t *pte = hexagon_kernel_ptep(va + offset);

		changed = changed || ((*pte & HEXAGON_PTE_RWX) != 0U);
		*pte = (first_pte == 0U) ? 0U : (first_pte + (uint32_t)offset);
	}

	/* HVM caches no misses, but private domain L2 tables need new PTEs */
	hexagon_kernel_ptes_changed(va, size, changed);
}

static uint32_t hexagon_pte_perms_from_flags(uint32_t flags)
{
	uint32_t perms = __HVM_PTE_R;

	if ((flags & K_MEM_PERM_RW) != 0U) {
		perms |= __HVM_PTE_W;
	}
	if ((flags & K_MEM_PERM_EXEC) != 0U) {
		perms |= __HVM_PTE_X;
	}
	if ((flags & K_MEM_PERM_USER) != 0U) {
		perms |= __HVM_PTE_U;
	}

	return perms;
}

static uint32_t hexagon_cache_attr_from_flags(uint32_t flags)
{
	uint32_t cache_attr;

	switch (flags & K_MEM_CACHE_MASK) {
	case K_MEM_CACHE_NONE:
		cache_attr = __HEXAGON_C_DEV;
		break;
	case K_MEM_CACHE_WT:
		cache_attr = __HEXAGON_C_WT_L2;
		break;
	default:
		cache_attr = __HEXAGON_C_WB_L2;
		break;
	}

	return cache_attr;
}

#ifdef CONFIG_HEXAGON_MMU_DEVICE_MAP_DIRECT

#define HEXAGON_PTE_ATTR_MASK (HEXAGON_PTE_PERM_MASK | (HVM_PTE_C_MASK << HVM_PTE_C_SHIFT))

#define HEXAGON_DEVICE_PAGE_SIZE     BIT(CONFIG_HEXAGON_MMU_DEVICE_PAGE_SHIFT)
#define HEXAGON_DEVICE_PDE_S                                                                       \
	((CONFIG_HEXAGON_MMU_DEVICE_PAGE_SHIFT - HEXAGON_MMU_PAGE_SHIFT) / 2U)
#define HEXAGON_DEVICE_L2_ENTRIES    HEXAGON_L2_ENTRIES(HEXAGON_DEVICE_PDE_S)
#define HEXAGON_DEVICE_L2_TABLE_SIZE (HEXAGON_DEVICE_L2_ENTRIES * sizeof(uint32_t))

BUILD_ASSERT(HEXAGON_L2_PAGE_SHIFT(HEXAGON_DEVICE_PDE_S) == CONFIG_HEXAGON_MMU_DEVICE_PAGE_SHIFT,
	     "device page size has no L2 size code");

#if CONFIG_HEXAGON_MMU_DEVICE_L2_TABLES > 0
static uint32_t hexagon_device_l2[CONFIG_HEXAGON_MMU_DEVICE_L2_TABLES][HEXAGON_DEVICE_L2_ENTRIES]
	__aligned(HEXAGON_DEVICE_L2_TABLE_SIZE);
#endif
static uint32_t hexagon_device_l2_used;

static uint32_t *hexagon_device_l2_alloc(void)
{
#if CONFIG_HEXAGON_MMU_DEVICE_L2_TABLES > 0
	if (hexagon_device_l2_used < CONFIG_HEXAGON_MMU_DEVICE_L2_TABLES) {
		hexagon_device_l2_used++;
		if (IS_ENABLED(CONFIG_HEXAGON_MMU_TABLE_STATS)) {
			hexagon_stats.device_l2_tables = hexagon_device_l2_used;
		}
		return hexagon_device_l2[hexagon_device_l2_used - 1U];
	}
#endif
	return NULL;
}

/* A mapped page with other attributes may belong to another device */
static bool hexagon_device_pages_conflict(const uint32_t *l2, uint32_t pde, uint64_t start,
					  uint64_t end, uint32_t attrs)
{
	for (uint64_t page = ROUND_DOWN(start, HEXAGON_DEVICE_PAGE_SIZE); page < end;
	     page += HEXAGON_DEVICE_PAGE_SIZE) {
		uint32_t pte = l2[hexagon_pde_l2_index(pde, (uintptr_t)page)];

		if ((pte != 0U) && ((pte & HEXAGON_PTE_ATTR_MASK) != attrs)) {
			return true;
		}
	}

	return false;
}

/*
 * Runs before anything is mapped, so a failing call maps nothing. Without
 * HEXAGON_MMU_DEVICE_BLOCK_FALLBACK a partly covered free slot needs an L2 table.
 */
static int hexagon_device_map_check(uintptr_t va, uint64_t end, uint32_t attrs)
{
	uint32_t needed = 0U;

	for (uint64_t slot = ROUND_DOWN(va, HEXAGON_MMU_L1_SIZE); slot < end;
	     slot += HEXAGON_MMU_L1_SIZE) {
		uint32_t pde = hexagon_kernel_l1[hexagon_l1_index((uintptr_t)slot)];
		const uint32_t *l2 = hexagon_pde_to_l2(pde);
		uint64_t slot_end = MIN(slot + HEXAGON_MMU_L1_SIZE, end);

		if (pde == HVM_PDE_S_INVALID) {
			if ((slot < va) || ((slot + HEXAGON_MMU_L1_SIZE) > end)) {
				needed++;
			}
		} else if (l2 == NULL) {
			if ((pde & HEXAGON_PTE_ATTR_MASK) != attrs) {
				return -ENOTSUP;
			}
		} else if (hexagon_device_pages_conflict(l2, pde, MAX(slot, va), slot_end, attrs)) {
			return -ENOTSUP;
		}
	}

	if (!IS_ENABLED(CONFIG_HEXAGON_MMU_DEVICE_BLOCK_FALLBACK) &&
	    (needed > (CONFIG_HEXAGON_MMU_DEVICE_L2_TABLES - hexagon_device_l2_used))) {
		LOG_ERR("device map: out of L2 tables, raise CONFIG_HEXAGON_MMU_DEVICE_L2_TABLES");
		return -ENOMEM;
	}

	return 0;
}

/*
 * Fully covered free slots get a 4MB block, the rest a device L2 table, or
 * a block once none is left.
 */
static int hexagon_device_map(uintptr_t va, size_t size, uint32_t perms, uint32_t cache_attr)
{
	uint64_t end = (uint64_t)va + size;
	int ret;

	if (end > BIT64(32)) {
		return -EINVAL;
	}
	ret = hexagon_device_map_check(va, end, hexagon_pte_encode(0U, perms, cache_attr));
	if (ret != 0) {
		return ret;
	}

	for (uint64_t slot = ROUND_DOWN(va, HEXAGON_MMU_L1_SIZE); slot < end;
	     slot += HEXAGON_MMU_L1_SIZE) {
		uint32_t *pde = &hexagon_kernel_l1[hexagon_l1_index((uintptr_t)slot)];
		uint32_t *l2 = hexagon_pde_to_l2(*pde);
		uint64_t page = MAX(slot, (uint64_t)va);
		uint64_t slot_end = MIN(slot + HEXAGON_MMU_L1_SIZE, end);

		if (*pde == HVM_PDE_S_INVALID) {
			bool whole = (page == slot) && (slot_end == (slot + HEXAGON_MMU_L1_SIZE));

			l2 = whole ? NULL : hexagon_device_l2_alloc();
			if (!whole && (l2 == NULL) && IS_ENABLED(CONFIG_HEXAGON_MMU_TABLE_STATS)) {
				hexagon_stats.device_fallback_blocks++;
			}
			*pde = (l2 == NULL) ? HEXAGON_BLOCK_PDE((uint32_t)slot, perms, cache_attr)
					    : hexagon_l2_to_pde_sized(l2, HEXAGON_DEVICE_PDE_S);
		}
		for (page = ROUND_DOWN(page, HEXAGON_DEVICE_PAGE_SIZE);
		     (l2 != NULL) && (page < slot_end); page += HEXAGON_DEVICE_PAGE_SIZE) {
			l2[hexagon_pde_l2_index(*pde, (uintptr_t)page)] =
				hexagon_pte_encode((uintptr_t)page, perms, cache_attr);
		}
	}

	hexagon_kernel_ptes_changed(va, size, true);

	return 0;
}

/* Only clears device pages fully inside the range, 4MB blocks stay */
static int hexagon_device_unmap(uintptr_t va, size_t size)
{
	uint64_t end = (uint64_t)va + size;

	if (end > BIT64(32)) {
		return -EINVAL;
	}
	for (uint64_t slot = ROUND_DOWN(va, HEXAGON_MMU_L1_SIZE); slot < end;
	     slot += HEXAGON_MMU_L1_SIZE) {
		if (hexagon_kernel_l1[hexagon_l1_index((uintptr_t)slot)] == HVM_PDE_S_INVALID) {
			return -EINVAL;
		}
	}

	for (uint64_t page = ROUND_UP(va, HEXAGON_DEVICE_PAGE_SIZE);
	     (page + HEXAGON_DEVICE_PAGE_SIZE) <= end; page += HEXAGON_DEVICE_PAGE_SIZE) {
		uint32_t pde = hexagon_kernel_l1[hexagon_l1_index((uintptr_t)page)];
		uint32_t *l2 = hexagon_pde_to_l2(pde);

		if (l2 != NULL) {
			l2[hexagon_pde_l2_index(pde, (uintptr_t)page)] = 0U;
		}
	}

	hexagon_kernel_ptes_changed(va, size, true);

	return 0;
}

#endif /* CONFIG_HEXAGON_MMU_DEVICE_MAP_DIRECT */

/*
 * KERNEL_VM takes any frame. Outside it only identity device mappings work,
 * with HEXAGON_MMU_DEVICE_MAP_DIRECT. Alignment is only asserted.
 */
int hexagon_kernel_map(uintptr_t va, uintptr_t pa, size_t size, uint32_t flags)
{
	uint32_t perms = hexagon_pte_perms_from_flags(flags);
	uint32_t cache_attr = hexagon_cache_attr_from_flags(flags);

	__ASSERT(IS_ALIGNED(pa, CONFIG_MMU_PAGE_SIZE), "unaligned physical address %#lx", pa);

	if (!hexagon_range_within(va, size, HEXAGON_KERNEL_VM_START, HEXAGON_KERNEL_VM_SIZE)) {
#ifdef CONFIG_HEXAGON_MMU_DEVICE_MAP_DIRECT
		if ((va == pa) && HEXAGON_OUTSIDE_KERNEL_VM(va, size)) {
			return hexagon_device_map(va, size, perms, cache_attr);
		}
#endif
		return -EINVAL;
	}

	if (IS_ENABLED(CONFIG_DEMAND_PAGING) && ((flags & K_MEM_MAP_UNPAGED) != 0U)) {
		/* pa is a backing store location */
		uint32_t pte = hexagon_pte_encode(0U, perms, cache_attr);

		hexagon_kernel_ptes_write(va, size, hexagon_pte_paged_out(pte, pa));
		return 0;
	}

	hexagon_kernel_ptes_write(va, size, hexagon_pte_encode(pa, perms, cache_attr));

	return 0;
}

int hexagon_kernel_unmap(uintptr_t va, size_t size)
{
	if (!hexagon_range_within(va, size, HEXAGON_KERNEL_VM_START, HEXAGON_KERNEL_VM_SIZE)) {
#ifdef CONFIG_HEXAGON_MMU_DEVICE_MAP_DIRECT
		if (HEXAGON_OUTSIDE_KERNEL_VM(va, size)) {
			return hexagon_device_unmap(va, size);
		}
#endif
		return -EINVAL;
	}

	hexagon_kernel_ptes_write(va, size, 0U);

	return 0;
}

int hexagon_kernel_phys_get(uintptr_t va, uintptr_t *pa)
{
	uint32_t pde = hexagon_kernel_l1[hexagon_l1_index(va)];
	uint32_t pte = hexagon_kernel_pte_get(va);
	uintptr_t offset_mask = hexagon_pde_page_size(pde) - 1U;

	if ((pte == 0U) || hexagon_pte_is_paged_out(pte)) {
		return -EFAULT;
	}

	if (pa != NULL) {
		*pa = ((uintptr_t)pte & ~offset_mask) | (va & offset_mask);
	}

	return 0;
}

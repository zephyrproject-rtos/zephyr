/*
 * Copyright (c) 2026 Alexios Lyrakis <alexios.lyrakis@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#include <zephyr/arch/riscv/csr.h>
#include <zephyr/cache.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/kernel/mm/demand_paging.h>
#include <zephyr/linker/linker-defs.h>
#include <zephyr/logging/log.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/util.h>

#include <kernel_arch_func.h>
#include <kernel_arch_interface.h>
#include <kernel_internal.h>
#include <mmu.h>

#include "mmu.h"

LOG_MODULE_DECLARE(os, CONFIG_KERNEL_LOG_LEVEL);

/* Page table storage and management */
static uint64_t xlat_tables[CONFIG_MAX_XLAT_TABLES * RISCV_PGTABLE_ENTRIES] __aligned(PAGE_SIZE);
static int32_t xlat_use_count[CONFIG_MAX_XLAT_TABLES];
static struct k_spinlock xlat_lock;

/*
 * Pointer to the kernel root page table.  Allocated once during
 * arch_mem_init() and kept here so that mapping functions can access it
 * before the MMU is enabled (i.e. before SATP is written).
 */
static uint64_t *kernel_root_table;

#ifdef CONFIG_USERSPACE
/*
 * Cached kernel SATP value.  Written once by arch_mem_init() and read
 * by isr.S on every trap entry from user mode to restore the kernel
 * address space before executing any kernel code beyond the trap page.
 */
uintptr_t z_riscv_kernel_satp_val;
#endif /* CONFIG_USERSPACE */

/* ASID management */
#define ASID_INVALID    0 /* Invalid ASID (reserved) */
#define KERNEL_ASID     1 /* Kernel always uses ASID 1 */
#define ASID_FIRST_USER 2U
/*
 * ASIDLEN (the number of ASID bits actually implemented) is SoC-defined;
 * unimplemented bits are read-only zero in hardware, so handing out ASID
 * values outside the implemented range would alias distinct address
 * spaces onto the same hardware ASID. CONFIG_RISCV_MMU_ASID_BITS lets a
 * SoC declare its real ASIDLEN; it defaults to the architectural max.
 */
#define ASID_MAX BIT(CONFIG_RISCV_MMU_ASID_BITS)

#ifdef CONFIG_USERSPACE
static atomic_t next_asid = ASID_FIRST_USER;

/*
 * List of all active memory domains.  Protected by xlat_lock.
 * Used by sync_domains() to propagate new kernel mappings to all
 * domain private page tables.
 */
static sys_slist_t domain_list;

/* Forward declarations */
static int domain_privatize_kernel_text(uint64_t *domain_root);
static void release_root(uint64_t *ptables);
static void sync_domains(uintptr_t va, size_t size);
static void sync_domain_leaves(uintptr_t va, size_t size);

/*
 * Allocate a unique ASID for a new memory domain.  ASIDs allow the TLB to
 * cache entries for multiple address spaces simultaneously, avoiding a full
 * TLB flush on every domain switch.
 */
static uint16_t alloc_asid(void)
{
	atomic_val_t asid;

	do {
		asid = atomic_get(&next_asid);

		/*
		 * TODO: implement ASID recycling with global TLB flush when
		 * the space is exhausted. For now just panic.
		 */
		if (asid >= ASID_MAX) {
			LOG_ERR("unable to claim ASID beyond %ld", asid);
			k_panic();
		}
	} while (!atomic_cas(&next_asid, asid, asid + 1));

	return (uint16_t)asid;
}
#endif /* CONFIG_USERSPACE */

/* Usage count tracking */
#define XLAT_PTE_COUNT_MASK GENMASK(15, 0)
#define XLAT_REF_COUNT_UNIT (1 << 16)

/*
 * Allocate a free page table from the static xlat_tables pool and return a
 * pointer to it, zeroed and ready for use.  The use count is left at 0 -
 * the caller must call inc_table_ref() (or rely on set_pte() to do so) before
 * installing the table into a parent PTE.  Must be called with xlat_lock held.
 */
static uint64_t *new_table(void)
{
	uint64_t *table;
	unsigned int i;

	/* Look for a free table. */
	for (i = 0U; i < CONFIG_MAX_XLAT_TABLES; i++) {
		if (xlat_use_count[i] != 0) {
			continue;
		}

		table = &xlat_tables[i * RISCV_PGTABLE_ENTRIES];
		/*
		 * Leave the initial use count at 0.  The caller is
		 * responsible for incrementing the reference count via
		 * inc_table_ref() before the table becomes reachable
		 * from any parent PTE (done automatically by set_pte()
		 * for non-root tables, or explicitly for root tables).
		 * This prevents the double-count bug where new_table()
		 * set XLAT_REF_COUNT_UNIT and set_pte() added another
		 * XLAT_REF_COUNT_UNIT, making dec_table_ref() unable
		 * to reach 0.
		 */
		LOG_DBG("allocating table [%d]%p", i, table);

		/* Clear the new table */
		memset(table, 0, PAGE_SIZE);
		return table;
	}

	LOG_ERR("CONFIG_MAX_XLAT_TABLES (%d) is too small", CONFIG_MAX_XLAT_TABLES);
	return NULL;
}

/*
 * Return the index of a page table in the xlat_tables pool.
 */
static inline unsigned int table_index(uint64_t *pte)
{
	unsigned int i = (pte - xlat_tables) / RISCV_PGTABLE_ENTRIES;

	__ASSERT(i < CONFIG_MAX_XLAT_TABLES, "table %p out of range", pte);
	return i;
}

/*
 * Adjust the combined use count of a page table and return the new value.
 * The 32-bit counter encodes two fields:
 *   bits [31:16] - reference count: number of parent PTEs pointing to this table
 *   bits [15:0]  - PTE count: number of valid entries within this table
 * XLAT_REF_COUNT_UNIT (1 << 16) adjusts the reference count field.
 * A plain ±1 adjustment modifies the PTE count field.
 * Must be called with xlat_lock held.
 */
static int32_t adjust_table_usage(uint64_t *table, int32_t adjustment)
{
	unsigned int i = table_index(table);
	int32_t prev_count = xlat_use_count[i];
	int32_t new_count = prev_count + adjustment;

	LOG_DBG("table [%d]%p: usage %#x -> %#x", i, table, prev_count, new_count);

	__ASSERT(new_count >= 0, "table use count underflow");
	__ASSERT(new_count == 0 || new_count >= XLAT_REF_COUNT_UNIT,
		 "table in use with no reference to it");
	__ASSERT((new_count & XLAT_PTE_COUNT_MASK) <= RISCV_PGTABLE_ENTRIES,
		 "table PTE count overflow");

	xlat_use_count[i] = new_count;
	return new_count;
}

/* Increment the reference count of a table (one more parent PTE points to it). */
static inline void inc_table_ref(uint64_t *table)
{
	adjust_table_usage(table, XLAT_REF_COUNT_UNIT);
}

/* Decrement the reference count of a table (one parent PTE removed). */
static inline void dec_table_ref(uint64_t *table)
{
	adjust_table_usage(table, -XLAT_REF_COUNT_UNIT);
}

/* Increment the count of valid PTEs within a table. */
static inline void inc_pte_count(uint64_t *table)
{
	adjust_table_usage(table, 1);
}

/* Decrement the count of valid PTEs within a table. */
static inline void dec_pte_count(uint64_t *table)
{
	adjust_table_usage(table, -1);
}

/*
 * Write a PTE into a page table at the given index, maintaining reference and
 * PTE counts.  Installing a table PTE increments the child table's reference
 * count; removing one decrements it.  A PTE value of 0 clears the entry.
 * Must be called with xlat_lock held.
 */
static void set_pte(uint64_t *table, unsigned int index, pte_t pte)
{
	__ASSERT(index < RISCV_PGTABLE_ENTRIES, "PTE index %u out of range", index);

	pte_t old_pte = table[index];

	table[index] = pte;

	/* Update reference counts */
	if (!pte_is_valid(old_pte) && pte_is_valid(pte)) {
		/* Adding new PTE */
		inc_pte_count(table);
		if (pte_is_table(pte)) {
			/* new PTE points to another table - increment its reference */
			uint64_t *child_table = (uint64_t *)pte_to_phys(pte);

			inc_table_ref(child_table);
		}
	} else if (pte_is_valid(old_pte) && !pte_is_valid(pte)) {
		/* Removing PTE */
		if (pte_is_table(old_pte)) {
			/* Old PTE pointed to another table - decrement its reference */
			uint64_t *child_table = (uint64_t *)pte_to_phys(old_pte);

			dec_table_ref(child_table);
		}
		dec_pte_count(table);
	} else if (pte_is_valid(old_pte) && pte_is_valid(pte)) {
		/* Updating existing PTE */
		if (pte_is_table(old_pte) && pte_is_table(pte)) {
			/* Both are table PTEs - update references */
			uint64_t *old_table = (uint64_t *)pte_to_phys(old_pte);
			uint64_t *new_table = (uint64_t *)pte_to_phys(pte);

			if (old_table != new_table) {
				dec_table_ref(old_table);
				inc_table_ref(new_table);
			}
		}
		/* Note: Leaf PTE updates don't affect reference counts */
	}

	LOG_DBG("%s: table[%u] = %#llx (was %#llx)", __func__, index, pte, old_pte);
}

/*
 * Convert Zephyr generic memory permission flags (K_MEM_PERM_*) to the
 * corresponding RISC-V leaf PTE permission bits (PTE_READ/WRITE/EXEC/USER).
 */
static pte_t flags_to_pte(uint32_t flags)
{
	pte_t pte_flags = PTE_VALID | PTE_ACCESSED | PTE_READ;

	/* Permission flags */
	if (flags & K_MEM_PERM_RW) {
		pte_flags |= PTE_WRITE | PTE_DIRTY;
	}

	if (flags & K_MEM_PERM_EXEC) {
		pte_flags |= PTE_EXEC;
	}

	if (flags & K_MEM_PERM_USER) {
		pte_flags |= PTE_USER;
	}

	return pte_flags;
}

/*
 * Return a pointer to the kernel root page table.
 */
static inline uint64_t *get_root_page_table(void)
{
	return kernel_root_table;
}

uintptr_t z_riscv_kernel_satp(void)
{
	return ((uintptr_t)SATP_MODE << SATP_MODE_SHIFT) |
	       ((uintptr_t)KERNEL_ASID << SATP_ASID_SHIFT) |
	       ((uintptr_t)kernel_root_table >> PAGE_SIZE_SHIFT);
}

/*
 * After unmapping a page at @va, walk the page table hierarchy from the root
 * and free any intermediate tables that have become empty (PTE count == 0).
 * Operates bottom-up: checks the deepest table first, then its parent.
 * Must be called with xlat_lock held.
 */
static void cleanup_unused_tables(uintptr_t va)
{
	uint64_t *table = get_root_page_table();
	uint64_t *tables[PGTABLE_LEVELS];
	unsigned int indices[PGTABLE_LEVELS];
	int level;

#ifdef CONFIG_USERSPACE
	/*
	 * Domain roots and kernel views copy the kernel's root entries without a
	 * reference of their own (sync_root() only adds): a kernel table freed here
	 * would stay reachable from them and be handed out again. Kernel ranges that
	 * come and go, such as the fork's copy window, keep their tables.
	 */
	if (!sys_slist_is_empty(&domain_list)) {
		return;
	}
#endif /* CONFIG_USERSPACE */
	for (level = 0; level < PGTABLE_LEVELS - 1; level++) {
		unsigned int index = VPN(va, level);
		pte_t pte = table[index];

		tables[level] = table;
		indices[level] = index;

		if (!pte_is_valid(pte) || pte_is_leaf(pte)) {
			return;
		}

		table = (uint64_t *)pte_to_phys(pte);
	}

	for (level = PGTABLE_LEVELS - 2; level >= 0; level--) {
		unsigned int index = indices[level];
		uint64_t *current_table = (uint64_t *)pte_to_phys(tables[level][index]);
		unsigned int table_idx = table_index(current_table);

		if ((xlat_use_count[table_idx] & XLAT_PTE_COUNT_MASK) == 0) {
			set_pte(tables[level], index, 0);
			LOG_DBG("freed empty table [%d]%p at level %d", table_idx,
				  current_table, level + 1);
		} else {
			break;
		}
	}
}

static void unmap_pages_from(uint64_t *root, uintptr_t va, size_t size);
/*
 * After arch_mem_domain_partition_remove() zeros domain leaf PTEs via
 * unmap_pages_from(), the kernel (running S-mode with the domain SATP and
 * SUM=1) can no longer access the revoked partition's backing memory.
 * Restore the kernel's original PTEs into the domain's page tables so that
 * S-mode access is preserved while U-mode access is removed.
 *
 * Must be called with xlat_lock held.
 */
static void restore_kernel_ptes(uint64_t *domain_root, uintptr_t va, size_t size)
{
	uintptr_t end = va + size;

	for (; va < end; va += PAGE_SIZE) {
		uint64_t *k_tbl = kernel_root_table;
		uint64_t *d_tbl = domain_root;
		int lv;

		for (lv = 0; lv < PGTABLE_LEVELS - 1; lv++) {
			unsigned int idx = VPN(va, lv);
			pte_t kp = k_tbl[idx];
			pte_t dp = d_tbl[idx];

			if (!pte_is_valid(kp) || !pte_is_table(kp)) {
				goto next_page;
			}
			if (!pte_is_valid(dp) || !pte_is_table(dp)) {
				goto next_page;
			}
			k_tbl = (uint64_t *)pte_to_phys(kp);
			d_tbl = (uint64_t *)pte_to_phys(dp);
		}

		{
			unsigned int li = VPN(va, PGTABLE_LEVELS - 1);
			pte_t kp = k_tbl[li];

			if (pte_is_valid(kp) && !pte_is_valid(d_tbl[li])) {
				set_pte(d_tbl, li, kp);
			}
		}
next_page:;
	}
}


/*
 * Map a contiguous physical range [@phys, @phys+@size) to virtual address @va
 * in the page table rooted at @root, using leaf PTE flags @pte_flags.
 * Intermediate tables are allocated from the pool as needed; when the pool
 * runs out, the pages mapped so far revert to the kernel's mappings and
 * -ENOMEM is returned.
 * @size and addresses must be PAGE_SIZE-aligned.
 * Must be called with xlat_lock held.
 */
static int map_pages_into(uint64_t *root, uintptr_t va, uintptr_t phys, size_t size,
			  pte_t pte_flags)
{
	const uintptr_t start = va;
	size_t mapped = 0;

	while (mapped < size) {
		uint64_t *table = root;
		int level;

		for (level = 0; level < PGTABLE_LEVELS - 1; level++) {
			unsigned int index = VPN(va, level);
			pte_t pte = table[index];

			if (!pte_is_valid(pte)) {
				uint64_t *new_child_table = new_table();

				if (new_child_table == NULL) {
					unmap_pages_from(root, start, mapped);
					restore_kernel_ptes(root, start, mapped);
					return -ENOMEM;
				}
				pte = pte_create((uintptr_t)new_child_table, PTE_TYPE_TABLE);
				set_pte(table, index, pte);
			}

			__ASSERT(pte_is_table(pte), "Expected table PTE at level %d", level);
			table = (uint64_t *)pte_to_phys(pte);
		}

		unsigned int leaf_index = VPN(va, PGTABLE_LEVELS - 1);
		pte_t leaf_pte = pte_create(phys, pte_flags);

		set_pte(table, leaf_index, leaf_pte);
		SFENCE_VMA_ADDR((void *)va);

		va += PAGE_SIZE;
		phys += PAGE_SIZE;
		mapped += PAGE_SIZE;
	}

	return 0;
}

/*
 * Unmap the virtual range [@va, @va+@size) from the page table rooted at
 * @root by zeroing the corresponding leaf PTEs and issuing sfence.vma for
 * each unmapped page.  Empty intermediate tables are freed via
 * cleanup_unused_tables().  @size and @va must be PAGE_SIZE-aligned.
 * Must be called with xlat_lock held.
 */
static void unmap_pages_from(uint64_t *root, uintptr_t va, size_t size)
{
	size_t unmapped = 0;

	while (unmapped < size) {
		uint64_t *table = root;
		int level;

		for (level = 0; level < PGTABLE_LEVELS - 1; level++) {
			unsigned int index = VPN(va, level);
			pte_t pte = table[index];

			if (!pte_is_valid(pte)) {
				LOG_DBG("No mapping at level %d for VA:%p", level, (void *)va);
				goto next_page;
			}

			if (pte_is_leaf(pte)) {
				LOG_DBG("Hugepage found at level %d - skipping", level);
				goto next_page;
			}

			table = (uint64_t *)pte_to_phys(pte);
		}

		{
			unsigned int leaf_index = VPN(va, PGTABLE_LEVELS - 1);
			pte_t leaf_pte = table[leaf_index];

			if (pte_is_valid(leaf_pte)) {
				set_pte(table, leaf_index, 0);
				LOG_DBG("unmapped VA:%p -> PA:%p", (void *)va,
					  (void *)pte_to_phys(leaf_pte));
				SFENCE_VMA_ADDR((void *)va);
				cleanup_unused_tables(va);
			}
		}

next_page:
		va += PAGE_SIZE;
		unmapped += PAGE_SIZE;
	}
}

#ifdef CONFIG_USERSPACE
/*
 * The frame the kernel page tables hold for @a va, or false if the kernel
 * has no leaf mapping there.  Must be called with xlat_lock held.
 */
static bool kernel_page_phys(uintptr_t va, uintptr_t *phys)
{
	uint64_t *table = kernel_root_table;
	int level;

	for (level = 0; level < PGTABLE_LEVELS; level++) {
		pte_t pte = table[VPN(va, level)];

		if (!pte_is_valid(pte)) {
			return false;
		}
		if (pte_is_leaf(pte)) {
			*phys = pte_to_phys(pte) + (va & (BIT(RISCV_PGLEVEL_SHIFT(level)) - 1));
			return true;
		}
		table = (uint64_t *)pte_to_phys(pte);
	}

	return false;
}

/* the leaf-level entry @a root holds for @a va, when the walk reaches the leaf table */
static pte_t *table_leaf(uint64_t *root, uintptr_t va)
{
	uint64_t *table = root;

	for (int level = 0; level < PGTABLE_LEVELS - 1; level++) {
		pte_t pte = table[VPN(va, level)];

		if (!pte_is_valid(pte) || !pte_is_table(pte)) {
			return NULL;
		}
		table = (uint64_t *)pte_to_phys(pte);
	}

	return &table[VPN(va, PGTABLE_LEVELS - 1)];
}

#ifdef CONFIG_MEM_WRITE_FAULT_HOOK
/*
 * The frame @a root maps @a va to: the domain's own leaf when it has one (a
 * remapped page keeps its frame), else the kernel's, else the identity
 * mapping.
 */
static uintptr_t table_page_phys(uint64_t *root, uintptr_t va)
{
	pte_t *leaf = table_leaf(root, va);
	uintptr_t phys;

	if ((leaf != NULL) && pte_is_valid(*leaf) && pte_is_leaf(*leaf)) {
		return pte_to_phys(*leaf);
	}
	if (kernel_page_phys(va, &phys)) {
		return phys;
	}

	return va;
}
#endif /* CONFIG_MEM_WRITE_FAULT_HOOK */

/*
 * Map [va, va+size) into @a root for user access at the frames the kernel
 * maps there, page by page: memory-mapped ranges such as a k_mem_map()
 * thread stack are not identity mapped, so the user view must follow the
 * kernel's leaves rather than assume virt == phys.  A page the kernel does
 * not map keeps the identity mapping (device memory in a partition).  When
 * the table pool runs out, the range reverts to the kernel's mappings and
 * -ENOMEM is returned.
 *
 * Must be called with xlat_lock held.
 */
static int map_user_range(uint64_t *root, uintptr_t va, size_t size, pte_t pte_flags)
{
	const uintptr_t start = va;
	uintptr_t end = va + size;
	int ret;

	for (; va < end; va += PAGE_SIZE) {
		uintptr_t phys;

		if (!kernel_page_phys(va, &phys)) {
			phys = va;
		}
		ret = map_pages_into(root, va, phys, PAGE_SIZE, pte_flags);
		if (ret != 0) {
			unmap_pages_from(root, start, va - start);
			restore_kernel_ptes(root, start, va - start);
			return ret;
		}
	}

	return 0;
}
#endif /* CONFIG_USERSPACE */

/**
 * Map physical pages into virtual address space
 *
 * @param virt Page-aligned virtual address
 * @param phys Page-aligned physical address
 * @param size Size in bytes (page-aligned)
 * @param flags Permission and caching flags
 */
int arch_mem_map(void *virt, uintptr_t phys, size_t size, uint32_t flags)
{
	k_spinlock_key_t key;
	int ret;

	__ASSERT(IS_ALIGNED((uintptr_t)virt, PAGE_SIZE), "Virtual address not page aligned");
	__ASSERT(IS_ALIGNED(phys, PAGE_SIZE), "Physical address not page aligned");
	__ASSERT(IS_ALIGNED(size, PAGE_SIZE), "Size not page aligned");

	key = k_spin_lock(&xlat_lock);

	LOG_DBG("mapping VA:%p -> PA:%p size:%zu flags:%#x", virt, (void *)phys, size, flags);

	ret = map_pages_into(kernel_root_table, (uintptr_t)virt, phys, size, flags_to_pte(flags));

#ifdef CONFIG_USERSPACE
	/*
	 * Propagate any new kernel L0/L1 entries to all active domain
	 * page tables that carry a private copy of the relevant L1, then
	 * the new leaves to the domains holding private leaf tables.
	 */
	if (ret == 0) {
		sync_domains((uintptr_t)virt, size);
		sync_domain_leaves((uintptr_t)virt, size);
	}
#endif

	k_spin_unlock(&xlat_lock, key);

	/*
	 * TODO: SMP TLB shootdown - broadcast an IPI to all other CPUs so
	 * they flush their local TLBs for the affected address range.
	 * sfence.vma only flushes the local TLB.
	 */

	return ret;
}

/**
 * Remove mappings for a provided virtual address range
 *
 * @param addr Virtual address to unmap
 * @param size Size in bytes to unmap
 */
int arch_mem_unmap(void *addr, size_t size)
{
	k_spinlock_key_t key;

	__ASSERT(IS_ALIGNED((uintptr_t)addr, PAGE_SIZE), "Virtual address not page aligned");
	__ASSERT(IS_ALIGNED(size, PAGE_SIZE), "Size not page aligned");

	key = k_spin_lock(&xlat_lock);

	LOG_DBG("unmapping VA:%p size:%zu", addr, size);

	unmap_pages_from(kernel_root_table, (uintptr_t)addr, size);

#ifdef CONFIG_USERSPACE
	sync_domain_leaves((uintptr_t)addr, size);
#endif

	k_spin_unlock(&xlat_lock, key);

	/*
	 * TODO: SMP TLB shootdown - broadcast an IPI to all other CPUs so
	 * they flush their local TLBs for the affected address range.
	 * sfence.vma only flushes the local TLB.
	 */

	return 0;
}

/**
 * Get the mapped physical memory address from virtual address.
 *
 * The function only needs to query the current set of page tables as
 * the information it reports must be common to all of them if multiple
 * page tables are in use. If multiple page tables are active it is unnecessary
 * to iterate over all of them.
 *
 * Unless otherwise specified, virtual pages have the same mappings
 * across all page tables. Calling this function on data pages that are
 * exceptions to this rule (such as the scratch page) is undefined behavior.
 * Just check the currently installed page tables and return the information
 * in that.
 *
 * @param virt Page-aligned virtual address
 * @param[out] phys Mapped physical address (can be NULL if only checking
 *                  if virtual address is mapped)
 *
 * @retval 0 if mapping is found and valid
 * @retval -EFAULT if virtual address is not mapped
 */
int arch_page_phys_get(void *virt, uintptr_t *phys)
{
	uintptr_t va = (uintptr_t)virt;
	uint64_t *table;
	k_spinlock_key_t key;
	uintptr_t result;
	int level;

	/* Don't need page alignment - can lookup any address */

	key = k_spin_lock(&xlat_lock);

	table = get_root_page_table();
	if (!table) {
		LOG_DBG("No root page table for VA:%p", virt);
		result = -EFAULT;
		goto unlock_and_return;
	}

	/* Walk page table hierarchy */
	for (level = 0; level < PGTABLE_LEVELS; level++) {
		unsigned int index = VPN(va, level);
		pte_t pte = table[index];

		if (!pte_is_valid(pte)) {
			/* No mapping exists */
			LOG_DBG("No mapping at level %d for VA:%p", level, virt);
			result = -EFAULT;
			goto unlock_and_return;
		}

		if (pte_is_leaf(pte)) {
			/* Found the page - extract physical address */
			uintptr_t page_phys = pte_to_phys(pte);
			unsigned int page_offset_bits = RISCV_PGLEVEL_SHIFT(level);
			uintptr_t page_offset = va & ((1UL << page_offset_bits) - 1);
			uintptr_t final_phys = page_phys + page_offset;

			/* Store result if caller provided output pointer */
			if (phys != NULL) {
				*phys = final_phys;
			}

			LOG_DBG("VA:%p -> PA:%p (level %d page)", virt, (void *)final_phys,
				  level);
			result = 0; /* SUCCESS */
			goto unlock_and_return;
		}

		/* Continue to next level */
		table = (uint64_t *)pte_to_phys(pte);
	}

	/* Should never reach here if page table levels are correct */
	LOG_DBG("Page table walk completed without finding leaf for VA:%p", virt);
	result = -EFAULT;

unlock_and_return:
	k_spin_unlock(&xlat_lock, key);
	return result;
}

/**
 * Create platform-specific memory mappings
 *
 * This function provides a hook for platform-specific code to add
 * device register mappings that the kernel needs access to.
 * Platform code can override this function to add their mappings.
 *
 * @return 0 on success, negative error code on failure
 */
__weak int create_platform_mappings(void)
{
#if DT_HAS_CHOSEN(zephyr_console)
	/*
	 * Map the console UART so that printk works after the MMU is
	 * enabled.  Platforms that need additional device mappings should
	 * override this weak function.
	 */
	uintptr_t uart_base = DT_REG_ADDR(DT_CHOSEN(zephyr_console));
	size_t uart_size = ROUND_UP(DT_REG_SIZE(DT_CHOSEN(zephyr_console)), PAGE_SIZE);

	LOG_DBG("Mapping console UART: %p size:%zu", (void *)uart_base, uart_size);
	arch_mem_map((void *)uart_base, uart_base, uart_size, K_MEM_PERM_RW);
#endif
#if DT_HAS_COMPAT_STATUS_OKAY(sifive_plic_1_0_0)
	/*
	 * The PLIC driver addresses its registers by physical address. Its
	 * region spans 64 MiB, so map only the windows it touches: priorities,
	 * pending bits and enables at the base, and the per-context threshold
	 * and claim registers 2 MiB above it.
	 */
	uintptr_t plic_base = DT_REG_ADDR(DT_INST(0, sifive_plic_1_0_0));
	size_t plic_ctx = 2U * CONFIG_MP_MAX_NUM_CPUS * PAGE_SIZE;

	arch_mem_map((void *)plic_base, plic_base, 4U * PAGE_SIZE, K_MEM_PERM_RW);
	arch_mem_map((void *)(plic_base + 0x200000U), plic_base + 0x200000U, plic_ctx,
		     K_MEM_PERM_RW);
#endif
	return 0;
}

/**
 * Create essential kernel memory mappings
 *
 * Sets up identity mappings for kernel code, data, and other essential regions
 * that must be accessible when the MMU is enabled.
 */
static void create_kernel_mappings(void)
{
	/*
	 * Map the ROM region (exception vectors + text + rodata) as RX.
	 * For non-XIP builds this is a range within RAM; the MMU enforces
	 * the read-only + executable permission on top of the physical RAM.
	 */
	uintptr_t rom_start = ROUND_DOWN((uintptr_t)__rom_region_start, PAGE_SIZE);
	uintptr_t rom_end = ROUND_UP((uintptr_t)__rom_region_end, PAGE_SIZE);
	size_t rom_size = rom_end - rom_start;

	/*
	 * Map the ROM region (exception vectors + text + rodata) as RX
	 * for supervisor mode.  Domain page tables add PTE_USER to this
	 * region (except the ISR trap-entry page) so that user threads can
	 * execute kernel text (z_thread_entry, syscall wrappers, etc.).
	 */
	arch_mem_map((void *)rom_start, rom_start, rom_size, K_MEM_PERM_EXEC | K_MEM_CACHE_WB);

	/*
	 * Map the RAM region (app_smem partitions + data + BSS + noinit,
	 * including the page table pool) as RW.  With CONFIG_USERSPACE the
	 * app_smem section immediately follows the ROM region and precedes
	 * __kernel_ram_start, so use _app_smem_start (== rom_end) as the
	 * actual RAM region start to avoid leaving an unmapped gap.
	 */
#ifdef CONFIG_USERSPACE
	extern char _app_smem_start[];
	uintptr_t ram_start = ROUND_DOWN((uintptr_t)_app_smem_start, PAGE_SIZE);
#else
	uintptr_t ram_start = ROUND_DOWN((uintptr_t)__kernel_ram_start, PAGE_SIZE);
#endif
	uintptr_t ram_end = ROUND_UP((uintptr_t)__kernel_ram_end, PAGE_SIZE);
	size_t ram_size = ram_end - ram_start;

	arch_mem_map((void *)ram_start, ram_start, ram_size, K_MEM_PERM_RW | K_MEM_CACHE_WB);

	(void)create_platform_mappings();
}

/**
 * Initialize the RISC-V MMU subsystem
 *
 * This function sets up the initial memory mappings required for the kernel
 * to operate with the MMU enabled. It creates identity mappings for essential
 * kernel sections and initializes the page table management structures.
 *
 * @retval 0 Always; SYS_INIT() requires an int return.
 */
static int arch_mem_init(void)
{
	uint64_t satp_val;
	uint64_t mode;
	uint64_t new_satp;

	/*
	 * Do NOT reinitialise xlat_tables or xlat_use_count here.
	 * arch_mem_domain_init() for k_mem_domain_default runs at the same
	 * PRE_KERNEL_1 priority and may execute first, pre-allocating a slot
	 * in the table pool (and setting its use count to XLAT_REF_COUNT_UNIT).
	 * Zeroing xlat_use_count would reset that count to 0, causing
	 * new_table() below to re-allocate the same slot for kernel_root_table,
	 * making kernel_root_table == domain->arch.ptables - a shared pointer
	 * that breaks domain isolation.
	 *
	 * Both arrays are in BSS (zero-initialised at C startup) and
	 * new_table() already zeroes each slot it allocates, so no
	 * explicit reset is needed here.
	 */

	/*
	 * If the MMU was already enabled by earlier boot stages (e.g. a
	 * bootloader or OpenSBI), recover the root table pointer from the
	 * current SATP value and leave the existing mappings in place.
	 */
	satp_val = csr_read(satp);
	mode = (satp_val >> SATP_MODE_SHIFT) & 0xF;

	if (mode != SATP_MODE_OFF) {
		kernel_root_table = (uint64_t *)((satp_val & SATP_PPN_MASK) << PAGE_SIZE_SHIFT);
#ifdef CONFIG_USERSPACE
		z_riscv_kernel_satp_val = satp_val;
#endif
		return 0;
	}

	/*
	 * Allocate the root page table first so that create_kernel_mappings()
	 * can populate it while the MMU is still disabled.  The MMU is only
	 * turned on once all mappings are ready.
	 *
	 * Root tables have no parent PTE so set_pte() will never call
	 * inc_table_ref() for them.  Increment manually to mark the table
	 * as alive; arch_mem_domain_destroy() undoes this with a direct
	 * zero-out for domain roots.
	 */
	kernel_root_table = new_table();
	inc_table_ref(kernel_root_table);

	create_kernel_mappings();

	/*
	 * Enable the MMU.  PPN = physical address of root table / PAGE_SIZE,
	 * stored in SATP bits 43:0 (Sv39/Sv48) or 21:0 (Sv32).
	 */
	new_satp = ((uint64_t)SATP_MODE << SATP_MODE_SHIFT) |
		   ((uint64_t)KERNEL_ASID << SATP_ASID_SHIFT) |
		   ((uintptr_t)kernel_root_table >> PAGE_SIZE_SHIFT);

	csr_write(satp, new_satp);
	SFENCE_VMA_ALL();

#ifdef CONFIG_USERSPACE
	z_riscv_kernel_satp_val = new_satp;
#endif

	/*
	 * Set sstatus.SUM so that S-mode code can access pages that have the
	 * U-bit set.  This is required because domain partitions are mapped
	 * with PTE_USER in shared intermediate tables, and kernel threads
	 * running in S-mode must still be able to read/write those pages.
	 */
	csr_set(sstatus, SSTATUS_SUM);

#ifdef CONFIG_ARCH_MEM_DOMAIN_DATA
	/*
	 * The default memory domain (k_mem_domain_default) is created by
	 * init_mem_domain_module() which runs at the same PRE_KERNEL_1 level
	 * as us.  If it happened to run first, arch_mem_domain_init() found
	 * kernel_root_table == NULL and left the domain's page table empty.
	 * Patch it now that kernel_root_table is set, then map the partitions
	 * it already holds: their arch_mem_domain_partition_add() was deferred.
	 */
	extern struct k_mem_domain k_mem_domain_default;

	if (k_mem_domain_default.arch.ptables != NULL) {
		memcpy(k_mem_domain_default.arch.ptables, kernel_root_table, PAGE_SIZE);
		domain_privatize_kernel_text(k_mem_domain_default.arch.ptables);
		for (uint32_t i = 0; i < CONFIG_MAX_DOMAIN_PARTITIONS; i++) {
			if (k_mem_domain_default.partitions[i].size != 0U) {
				(void)arch_mem_domain_partition_add(&k_mem_domain_default, i);
			}
		}
	}
#endif

	return 0;
}

#ifdef CONFIG_RISCV_MMU_STACK_GUARD
/*
 * Make the guard page at the bottom of a thread's stack object read-only in
 * the kernel page tables.  Any store to this page causes a page fault which
 * is then reported as a stack overflow.  The page stays mapped (V=1) so that
 * arch_page_phys_get() still resolves it: mem-mapped (dynamically allocated)
 * stack objects are torn down with k_mem_unmap_phys_guard(), which requires
 * every page of the object to be mapped in order to recover and free its
 * page frame.
 */
void z_riscv_mmu_map_guard_page(const struct k_thread *thread)
{
#if defined(CONFIG_USERSPACE)
	uintptr_t guard = (uintptr_t)thread->stack_obj;
#else
	uintptr_t guard = thread->stack_info.start - ARCH_KERNEL_STACK_RESERVED;
#endif
	k_spinlock_key_t key = k_spin_lock(&xlat_lock);
	uint64_t *table = kernel_root_table;
	int level;

	for (level = 0; level < PGTABLE_LEVELS - 1; level++) {
		pte_t pte = table[VPN(guard, level)];

		if (!pte_is_valid(pte) || pte_is_leaf(pte)) {
			table = NULL;
			break;
		}

		table = (uint64_t *)pte_to_phys(pte);
	}

	if (table != NULL) {
		unsigned int leaf_index = VPN(guard, PGTABLE_LEVELS - 1);
		pte_t leaf_pte = table[leaf_index];

		if (pte_is_valid(leaf_pte)) {
			leaf_pte &= ~((pte_t)(PTE_WRITE | PTE_EXEC | PTE_USER));
			set_pte(table, leaf_index, leaf_pte);
			SFENCE_VMA_ADDR((void *)guard);
		}
	}

	k_spin_unlock(&xlat_lock, key);
}
#endif /* CONFIG_RISCV_MMU_STACK_GUARD */

#ifdef CONFIG_USERSPACE

/*
 * Translate a k_mem_partition_attr_t (PMP-style bits) into PTE flags.
 * PMP_R=0x01, PMP_W=0x02, PMP_X=0x04 map directly to PTE_READ/WRITE/EXEC.
 * If the user bits are set, add PTE_USER so the page is accessible from
 * user mode.
 */
static pte_t partition_attr_to_pte(k_mem_partition_attr_t attr)
{
	pte_t pte = PTE_VALID | PTE_ACCESSED;

	if ((attr.pmp_attr & (PMP_R | PMP_W | PMP_X)) == 0U) {
		/* no user access: a supervisor leaf, as R=W=X=0 would name a next-level table */
		return pte | PTE_READ | PTE_WRITE | PTE_DIRTY;
	}

	if (attr.pmp_attr & PMP_R) {
		pte |= PTE_READ | PTE_USER;
	}
	if (attr.pmp_attr & PMP_W) {
		pte |= PTE_WRITE | PTE_DIRTY;
	}
	if (attr.pmp_attr & PMP_X) {
		pte |= PTE_EXEC;
	}

	return pte;
}

/* Each L1 table entry maps 2^RISCV_PGLEVEL_SHIFT(1) bytes */
#define L1_MAP_SIZE BIT(RISCV_PGLEVEL_SHIFT(1))

/*
 * Privatize the L1/L2 page tables that cover the kernel .text/.rodata
 * region for a domain page table, then add PTE_USER to pages in
 * [__text_region_start, __rom_region_end) so that user mode can execute
 * kernel text (z_thread_entry, syscall stubs, etc.).
 *
 * Pages below __text_region_start (reset + exception.entry sections) keep
 * PTE_USER=0 so that S-mode can fetch instructions from them while the
 * domain SATP is active - this is required during SATP switch at trap
 * exit / arch_user_mode_enter just before SRET.
 */
static int domain_privatize_kernel_text(uint64_t *domain_root)
{
	extern char __rom_region_start[];
	extern char __text_region_start[];
	extern char __rom_region_end[];

	const uintptr_t rom_start = ROUND_DOWN((uintptr_t)__rom_region_start, PAGE_SIZE);
	const uintptr_t text_start = (uintptr_t)__text_region_start;
	const uintptr_t rom_end = ROUND_UP((uintptr_t)__rom_region_end, PAGE_SIZE);
	const unsigned int l0_idx = VPN(rom_start, 0);
	uint64_t *private_l1;
	pte_t l0_pte;
	uintptr_t l1_base = 0;

	l0_pte = domain_root[l0_idx];
	if (!pte_is_valid(l0_pte) || pte_is_leaf(l0_pte)) {
		/* No intermediate table for kernel ROM - nothing to privatize. */
		return 0;
	}

	/*
	 * Create a private copy of the L1 table so modifications to domain
	 * leaf PTEs do not affect the kernel page tables (which share the
	 * same L1 via the root-table memcpy in arch_mem_domain_init).
	 */
	private_l1 = new_table();
	if (!private_l1) {
		return -ENOMEM;
	}
	inc_table_ref(private_l1);
	memcpy(private_l1, (void *)pte_to_phys(l0_pte), PAGE_SIZE);
	domain_root[l0_idx] = pte_create((uintptr_t)private_l1, PTE_TYPE_TABLE);

	/*
	 * Privatize the L2 tables that intersect [text_start, rom_end) and
	 * stamp PTE_USER on their leaf entries, so that user threads can
	 * execute kernel text (z_thread_entry, syscall stubs, etc.) while the
	 * domain SATP is active. Every other table stays the kernel's: a
	 * mapping the domain makes there privatizes it first
	 * (ensure_private_tables()), and a kernel mapping made later needs no
	 * mirroring into a table the domain shares.
	 */
	for (unsigned int l1_idx = 0; l1_idx < RISCV_PGTABLE_ENTRIES; l1_idx++) {
		pte_t l1_pte = private_l1[l1_idx];
		uint64_t *private_l2;
		unsigned int i;

		l1_base = ((uintptr_t)l0_idx << RISCV_PGLEVEL_SHIFT(0)) |
			  ((uintptr_t)l1_idx << RISCV_PGLEVEL_SHIFT(1));
		if (!pte_is_valid(l1_pte) || pte_is_leaf(l1_pte) || (l1_base >= rom_end) ||
		    (l1_base + L1_MAP_SIZE <= text_start)) {
			continue;
		}

		private_l2 = new_table();
		if (!private_l2) {
			return -ENOMEM;
		}
		inc_table_ref(private_l2);
		memcpy(private_l2, (void *)pte_to_phys(l1_pte), PAGE_SIZE);
		private_l1[l1_idx] = pte_create((uintptr_t)private_l2, PTE_TYPE_TABLE);

		/*
		 * Initialize the PTE count to match the entries we copied
		 * so that dec_pte_count() stays balanced when partitions
		 * are unmapped later.
		 */
		for (i = 0; i < RISCV_PGTABLE_ENTRIES; i++) {
			if (pte_is_valid(private_l2[i])) {
				adjust_table_usage(private_l2, 1);
			}
		}


#if PGTABLE_LEVELS == 4
		/*
		 * Sv48: L2 entries are still intermediate nodes (VPN[1]).
		 * Descend one more level: privatise each L2→L3 table and
		 * stamp PTE_USER on the L3 leaf PTEs that cover kernel text.
		 */
		for (i = 0; i < RISCV_PGTABLE_ENTRIES; i++) {
			pte_t l2_pte = private_l2[i];
			uint64_t *private_l3;
			unsigned int j;
			uintptr_t l2_base = l1_base | ((uintptr_t)i << RISCV_PGLEVEL_SHIFT(2));

			if (!pte_is_valid(l2_pte) || pte_is_leaf(l2_pte) || (l2_base >= rom_end) ||
			    (l2_base + BIT(RISCV_PGLEVEL_SHIFT(2)) <= text_start)) {
				continue;
			}

			private_l3 = new_table();
			if (!private_l3) {
				return -ENOMEM;
			}
			inc_table_ref(private_l3);
			memcpy(private_l3, (void *)pte_to_phys(l2_pte), PAGE_SIZE);
			private_l2[i] = pte_create((uintptr_t)private_l3, PTE_TYPE_TABLE);

			for (j = 0; j < RISCV_PGTABLE_ENTRIES; j++) {
				if (pte_is_valid(private_l3[j])) {
					adjust_table_usage(private_l3, 1);
				}
			}

			for (j = 0; j < RISCV_PGTABLE_ENTRIES; j++) {
				uintptr_t page_va =
					l2_base + ((uintptr_t)j << PAGE_SIZE_SHIFT);
				pte_t pte = private_l3[j];

				if (!pte_is_valid(pte) || !pte_is_leaf(pte)) {
					continue;
				}
				if (page_va >= text_start && page_va < rom_end) {
					private_l3[j] = pte | PTE_USER;
				}
			}
		}
#else
		/* Sv39: L2 entries are leaf PTEs - stamp PTE_USER directly. */
		for (i = 0; i < RISCV_PGTABLE_ENTRIES; i++) {
			uintptr_t page_va = l1_base + ((uintptr_t)i << PAGE_SIZE_SHIFT);
			pte_t pte = private_l2[i];

			if (!pte_is_valid(pte) || !pte_is_leaf(pte)) {
				continue;
			}
			if (page_va >= text_start && page_va < rom_end) {
				private_l2[i] = pte | PTE_USER;
			}
		}
#endif
	}

	return 0;
}

/*
 * Copy the kernel's table entries covering [va, end) that @a d_tbl lacks, down
 * to the last table level; the leaves themselves are sync_domain_leaves()'
 * business. A domain that privatised a table (domain_privatize_kernel_text())
 * misses every entry the kernel added to its own copy since.
 *
 * Must be called with xlat_lock held.
 */
static void sync_table_range(const uint64_t *k_tbl, uint64_t *d_tbl, int lv, uintptr_t va,
			     uintptr_t end)
{
	const uintptr_t span = 1UL << RISCV_PGLEVEL_SHIFT(lv);

	for (uintptr_t a = va; a < end;) {
		const uintptr_t next = (a & ~(span - 1)) + span;
		const unsigned int idx = VPN(a, lv);
		const pte_t k_pte = k_tbl[idx];
		const pte_t d_pte = d_tbl[idx];

		if (pte_is_valid(k_pte)) {
			if (!pte_is_valid(d_pte)) {
				d_tbl[idx] = k_pte;
			} else if ((lv < PGTABLE_LEVELS - 2) && pte_is_table(k_pte) &&
				   pte_is_table(d_pte) &&
				   (pte_to_phys(k_pte) != pte_to_phys(d_pte))) {
				sync_table_range((uint64_t *)pte_to_phys(k_pte),
						 (uint64_t *)pte_to_phys(d_pte), lv + 1, a,
						 MIN(end, next));
			}
		}
		if (next <= a) {
			break;
		}
		a = next;
	}
}

/*
 * Propagate the kernel table entries covering a new mapping to every active
 * domain's private tables (and kernel views).
 *
 * Must be called with xlat_lock held.
 */
static void sync_domains(uintptr_t va, size_t size)
{
	sys_snode_t *node;

	SYS_SLIST_FOR_EACH_NODE(&domain_list, node) {
		struct arch_mem_domain *arch_domain =
			CONTAINER_OF(node, struct arch_mem_domain, node);

		sync_table_range(kernel_root_table, arch_domain->ptables, 0, va, va + size);
#ifdef CONFIG_RISCV_MMU_KERNEL_VIEW
		if (arch_domain->kptables != NULL) {
			sync_table_range(kernel_root_table, arch_domain->kptables, 0, va,
					 va + size);
		}
#endif /* CONFIG_RISCV_MMU_KERNEL_VIEW */
	}
}

/*
 * Mirror the kernel's leaves of [va, end) into the leaf tables a domain holds
 * privately; a table still shared with the kernel already sees the kernel's
 * entries and is skipped whole. Leaves carrying PTE_USER belong to the domain
 * (partitions, user stacks) and are left alone. This keeps late kernel
 * mappings, such as dynamically allocated thread stacks, reachable while the
 * table is the active address space. True when a leaf changed.
 *
 * Must be called with xlat_lock held.
 */
static bool sync_leaves_range(const uint64_t *k_tbl, uint64_t *d_tbl, int lv, uintptr_t va,
			      uintptr_t end)
{
	const uintptr_t span = 1UL << RISCV_PGLEVEL_SHIFT(lv);
	bool changed = false;

	for (uintptr_t a = va; a < end;) {
		const uintptr_t next = (a & ~(span - 1)) + span;
		const unsigned int idx = VPN(a, lv);
		const pte_t dp = d_tbl[idx];
		const pte_t kp = (k_tbl != NULL) ? k_tbl[idx] : 0;

		if (lv == PGTABLE_LEVELS - 1) {
			if (!(pte_is_valid(dp) && ((dp & PTE_USER) != 0)) && (dp != kp)) {
				set_pte(d_tbl, idx, kp);
				changed = true;
			}
		} else if (pte_is_valid(dp) && pte_is_table(dp)) {
			const uint64_t *k_next = (pte_is_valid(kp) && pte_is_table(kp))
						 ? (const uint64_t *)pte_to_phys(kp) : NULL;
			uint64_t *d_next = (uint64_t *)pte_to_phys(dp);

			if (k_next != d_next) {
				changed |= sync_leaves_range(k_next, d_next, lv + 1, a,
							     MIN(end, next));
			}
		}
		if (next <= a) {
			break;
		}
		a = next;
	}

	return changed;
}

static void sync_root_leaves(uint64_t *root, uint16_t asid, uintptr_t va, size_t size)
{
	if (sync_leaves_range(kernel_root_table, root, 0, va, va + size)) {
		SFENCE_VMA_ASID(asid);
	}
}

/*
 * Propagate a kernel leaf-level mapping change to every active domain.
 * Must be called with xlat_lock held.
 */
static void sync_domain_leaves(uintptr_t va, size_t size)
{
	sys_snode_t *node;

	SYS_SLIST_FOR_EACH_NODE(&domain_list, node) {
		struct arch_mem_domain *arch_domain =
			CONTAINER_OF(node, struct arch_mem_domain, node);

		sync_root_leaves(arch_domain->ptables, arch_domain->asid, va, size);
#ifdef CONFIG_RISCV_MMU_KERNEL_VIEW
		if (arch_domain->kptables != NULL) {
			sync_root_leaves(arch_domain->kptables, arch_domain->kasid, va, size);
		}
#endif /* CONFIG_RISCV_MMU_KERNEL_VIEW */
	}
}

int arch_mem_domain_max_partitions_get(void)
{
	return CONFIG_MAX_DOMAIN_PARTITIONS;
}

int arch_mem_domain_init(struct k_mem_domain *domain)
{
	k_spinlock_key_t key;

	key = k_spin_lock(&xlat_lock);

	domain->arch.ptables = new_table();
	if (!domain->arch.ptables) {
		k_spin_unlock(&xlat_lock, key);
		return -ENOMEM;
	}
	/* Root table: no parent PTE, so add the initial reference manually. */
	inc_table_ref(domain->arch.ptables);

	/*
	 * Copy kernel root table entries so the domain shares all
	 * current kernel mappings. Partitions are mapped on top of
	 * this snapshot when added.
	 *
	 * kernel_root_table is NULL if arch_mem_init() has not yet run.
	 * Guard defensively; arch_mem_init() will patch the table afterwards.
	 */
	if (kernel_root_table != NULL) {
		int ret;

		memcpy(domain->arch.ptables, kernel_root_table, PAGE_SIZE);

		/*
		 * Create private copies of the L1/L2 tables for the kernel
		 * ROM region and add PTE_USER to .text/.rodata pages.
		 * This lets user threads execute kernel text (z_thread_entry,
		 * syscall stubs) while the domain SATP is active, without
		 * affecting the kernel SATP (PTE_USER=0 everywhere).
		 */
		ret = domain_privatize_kernel_text(domain->arch.ptables);
		if (ret != 0) {
			release_root(domain->arch.ptables);
			domain->arch.ptables = NULL;
			k_spin_unlock(&xlat_lock, key);
			return ret;
		}
	}

	domain->arch.asid = alloc_asid();
#ifdef CONFIG_RISCV_MMU_KERNEL_VIEW
	domain->arch.kptables = NULL;
#endif /* CONFIG_RISCV_MMU_KERNEL_VIEW */

	sys_slist_append(&domain_list, &domain->arch.node);

	k_spin_unlock(&xlat_lock, key);

	return 0;
}

/*
 * For each leaf-adjacent-level slot (always 2MB, regardless of
 * PGTABLE_LEVELS) covering [va, va+size), walk every intermediate table
 * level from the root down to (but not including) the leaf level and
 * ensure each one is a private copy (not shared with the kernel).  Shared
 * tables would cause partition map/unmap operations to silently modify
 * kernel mappings as a side-effect.
 *
 * Must be called with xlat_lock held.
 */
static int ensure_private_tables(uint64_t *domain_root, uintptr_t va, size_t size)
{
	/* The table one level above the leaf always covers 2MB: the shift is
	 * PAGE_SIZE_SHIFT + RISCV_PGLEVEL_BITS * 1, independent of how many
	 * levels exist above it.
	 */
	const uintptr_t step_size = BIT(RISCV_PGLEVEL_SHIFT(PGTABLE_LEVELS - 2));
	uintptr_t cur = ROUND_DOWN(va, step_size);
	uintptr_t end = va + size;

	for (; cur < end; cur += step_size) {
		uint64_t *d_tbl = domain_root;
		uint64_t *k_tbl = kernel_root_table;
		int lv;

		for (lv = 0; lv < PGTABLE_LEVELS - 1; lv++) {
			unsigned int idx = VPN(cur, lv);
			pte_t d_pte = d_tbl[idx];
			uint64_t *d_next, *k_next = NULL;
			unsigned int i;

			if (!pte_is_valid(d_pte) || !pte_is_table(d_pte)) {
				break;
			}
			d_next = (uint64_t *)pte_to_phys(d_pte);

			if (k_tbl != NULL) {
				pte_t k_pte = k_tbl[idx];

				if (pte_is_valid(k_pte) && pte_is_table(k_pte)) {
					k_next = (uint64_t *)pte_to_phys(k_pte);
				}
			}

			/* If domain shares this table with the kernel, privatize it. */
			if (k_next != NULL && d_next == k_next) {
				uint64_t *priv = new_table();

				if (!priv) {
					return -ENOMEM;
				}
				inc_table_ref(priv);
				memcpy(priv, k_next, PAGE_SIZE);
				for (i = 0; i < RISCV_PGTABLE_ENTRIES; i++) {
					if (pte_is_valid(priv[i])) {
						adjust_table_usage(priv, 1);
					}
				}
				/* Raw write: intermediate domain tables are
				 * not set_pte()-tracked.
				 */
				d_tbl[idx] = pte_create((uintptr_t)priv, PTE_TYPE_TABLE);
				d_next = priv;
			}

			d_tbl = d_next;
			k_tbl = k_next;
		}
	}
	return 0;
}

#ifdef CONFIG_RISCV_MMU_KERNEL_VIEW
/* A private copy of a page table, PTE count included. Must hold xlat_lock. */
static uint64_t *copy_table(const uint64_t *src)
{
	uint64_t *table = new_table();
	unsigned int i;

	if (table == NULL) {
		return NULL;
	}
	inc_table_ref(table);
	memcpy(table, src, PAGE_SIZE);
	for (i = 0; i < RISCV_PGTABLE_ENTRIES; i++) {
		if (pte_is_valid(table[i])) {
			adjust_table_usage(table, 1);
		}
	}

	return table;
}

/* Clear PTE_USER on the leaves of @table in [text_start, rom_end). */
static void clear_user_text(uint64_t *table, uintptr_t base, uintptr_t text_start,
			    uintptr_t rom_end)
{
	unsigned int i;

	for (i = 0; i < RISCV_PGTABLE_ENTRIES; i++) {
		uintptr_t page_va = base + ((uintptr_t)i << PAGE_SIZE_SHIFT);
		pte_t pte = table[i];

		if (pte_is_valid(pte) && pte_is_leaf(pte) && (page_va >= text_start) &&
		    (page_va < rom_end)) {
			table[i] = pte & ~((pte_t)PTE_USER);
		}
	}
}

/*
 * Build the kernel's view of a domain whose memory diverges from the
 * kernel's own (a forking child): the domain's own tables, except that the
 * leaf tables covering kernel text are copied so PTE_USER can stay clear
 * there (S-mode cannot execute a user page).  Everything else is shared
 * with the user view, so the diverged leaves z_mem_domain_clone_remap()
 * installs are seen by both.  Threads of the domain trap into this view
 * instead of the kernel's global tables (see _isr_wrapper), so their
 * system calls read and write the process's copies.
 *
 * Must be called with xlat_lock held.
 */
static int kernel_view_init(struct k_mem_domain *domain)
{
	extern char __rom_region_start[];
	extern char __text_region_start[];
	extern char __rom_region_end[];

	const uintptr_t rom_start = ROUND_DOWN((uintptr_t)__rom_region_start, PAGE_SIZE);
	const uintptr_t text_start = (uintptr_t)__text_region_start;
	const uintptr_t rom_end = ROUND_UP((uintptr_t)__rom_region_end, PAGE_SIZE);
	const unsigned int l0_idx = VPN(rom_start, 0);
	uint64_t *root;
	uint64_t *l1;
	pte_t l0_pte;
	unsigned int l1_idx;

	root = new_table();
	if (root == NULL) {
		return -ENOMEM;
	}
	inc_table_ref(root);
	memcpy(root, domain->arch.ptables, PAGE_SIZE);

	l0_pte = root[l0_idx];
	if (!pte_is_valid(l0_pte) || !pte_is_table(l0_pte)) {
		goto done;
	}

	l1 = copy_table((uint64_t *)pte_to_phys(l0_pte));
	if (l1 == NULL) {
		return -ENOMEM;
	}
	root[l0_idx] = pte_create((uintptr_t)l1, PTE_TYPE_TABLE);

	for (l1_idx = 0; l1_idx < RISCV_PGTABLE_ENTRIES; l1_idx++) {
		pte_t l1_pte = l1[l1_idx];
		uintptr_t l1_base = ((uintptr_t)l0_idx << RISCV_PGLEVEL_SHIFT(0)) |
				    ((uintptr_t)l1_idx << RISCV_PGLEVEL_SHIFT(1));
		uint64_t *l2;

		if (!pte_is_valid(l1_pte) || pte_is_leaf(l1_pte) || (l1_base >= rom_end) ||
		    (l1_base + L1_MAP_SIZE <= text_start)) {
			continue;
		}

		l2 = copy_table((uint64_t *)pte_to_phys(l1_pte));
		if (l2 == NULL) {
			return -ENOMEM;
		}
		l1[l1_idx] = pte_create((uintptr_t)l2, PTE_TYPE_TABLE);

#if PGTABLE_LEVELS == 4
		for (unsigned int i = 0; i < RISCV_PGTABLE_ENTRIES; i++) {
			pte_t l2_pte = l2[i];
			uintptr_t l2_base = l1_base | ((uintptr_t)i << RISCV_PGLEVEL_SHIFT(2));
			uint64_t *l3;

			if (!pte_is_valid(l2_pte) || pte_is_leaf(l2_pte) || (l2_base >= rom_end) ||
			    (l2_base + BIT(RISCV_PGLEVEL_SHIFT(2)) <= text_start)) {
				continue;
			}

			l3 = copy_table((uint64_t *)pte_to_phys(l2_pte));
			if (l3 == NULL) {
				return -ENOMEM;
			}
			l2[i] = pte_create((uintptr_t)l3, PTE_TYPE_TABLE);
			clear_user_text(l3, l2_base, text_start, rom_end);
		}
#else
		clear_user_text(l2, l1_base, text_start, rom_end);
#endif
	}

done:
	domain->arch.kptables = root;
	domain->arch.kasid = alloc_asid();

	return 0;
}

/* the SATP a thread of @a domain traps into: the kernel view when there is one */
static uintptr_t kernel_view_satp(const struct k_mem_domain *domain)
{
	if (domain->arch.kptables == NULL) {
		return z_riscv_kernel_satp();
	}

	return ((uintptr_t)SATP_MODE << SATP_MODE_SHIFT) |
	       ((uintptr_t)domain->arch.kasid << SATP_ASID_SHIFT) |
	       ((uintptr_t)domain->arch.kptables >> PAGE_SIZE_SHIFT);
}

#endif /* CONFIG_RISCV_MMU_KERNEL_VIEW */

#ifdef CONFIG_PROCESS_VM
/*
 * Repoint the mappings of [virt, virt+size) in @a domain at fresh physical
 * memory starting at @a phys, as writable user memory, in the user and the
 * kernel view alike (S-mode reaches user pages through SUM).  The domain is
 * not live on any CPU when this runs (a forking child before its first
 * start).
 */
int z_mem_domain_clone_remap(struct k_mem_domain *domain, void *virt, size_t size, uintptr_t phys)
{
	uintptr_t va = (uintptr_t)virt;
	k_spinlock_key_t key;
	int ret = 0;

	if (((va | size | phys) % CONFIG_MMU_PAGE_SIZE) != 0U) {
		return -EINVAL;
	}

	key = k_spin_lock(&xlat_lock);

	if (domain->arch.kptables == NULL) {
		ret = kernel_view_init(domain);
	}
	if (ret == 0) {
		ret = ensure_private_tables(domain->arch.ptables, va, size);
	}
	if (ret == 0) {
		ret = ensure_private_tables(domain->arch.kptables, va, size);
	}
	if (ret == 0) {
		ret = map_pages_into(domain->arch.ptables, va, phys, size, PTE_PAGE_RW | PTE_USER);
	}
	if (ret == 0) {
		ret = map_pages_into(domain->arch.kptables, va, phys, size, PTE_PAGE_RW | PTE_USER);
	}
	if (ret == 0) {
		SFENCE_VMA_ASID(domain->arch.asid);
		SFENCE_VMA_ASID(domain->arch.kasid);
	}

	k_spin_unlock(&xlat_lock, key);

	return ret;
}
#endif /* CONFIG_PROCESS_VM */

int arch_mem_domain_partition_add(struct k_mem_domain *domain, uint32_t partition_id)
{
	struct k_mem_partition *part = &domain->partitions[partition_id];
	pte_t pte_flags = partition_attr_to_pte(part->attr);
	k_spinlock_key_t key;
	int ret;

	if (kernel_root_table == NULL) {
		/* arch_mem_init() replays the domain's partitions once the kernel tables exist */
		return 0;
	}

	key = k_spin_lock(&xlat_lock);

	/*
	 * Privatize any L1/L2 tables shared with the kernel that cover
	 * this partition's range.  Without private copies, map_pages_into()
	 * would modify the shared intermediate tables, corrupting kernel
	 * mappings as a side-effect, and restore_kernel_ptes() in
	 * partition_remove() would be unable to recover them.
	 */
	ret = ensure_private_tables(domain->arch.ptables, part->start, part->size);
	if (ret != 0) {
		k_spin_unlock(&xlat_lock, key);
		return ret;
	}

	ret = map_user_range(domain->arch.ptables, part->start, part->size, pte_flags);

	SFENCE_VMA_ASID(domain->arch.asid);

	k_spin_unlock(&xlat_lock, key);

	return ret;
}

/*
 * Drop a domain's leaves for [@va, @va+@size) from the tables it holds
 * privately. A leaf table still shared with the kernel is the kernel's
 * mapping of that range: nothing there belongs to the domain. Must be called
 * with xlat_lock held.
 */
static void unmap_private_pages(uint64_t *domain_root, uintptr_t va, size_t size)
{
	uintptr_t end = va + size;

	for (; va < end; va += PAGE_SIZE) {
		uint64_t *k_tbl = kernel_root_table;
		uint64_t *d_tbl = domain_root;
		int lv;

		for (lv = 0; lv < PGTABLE_LEVELS - 1; lv++) {
			unsigned int idx = VPN(va, lv);
			pte_t dp = d_tbl[idx];

			if (!pte_is_valid(dp) || !pte_is_table(dp)) {
				goto next_page;
			}
			d_tbl = (uint64_t *)pte_to_phys(dp);
			if (k_tbl != NULL) {
				pte_t kp = k_tbl[idx];

				k_tbl = (pte_is_valid(kp) && pte_is_table(kp))
						? (uint64_t *)pte_to_phys(kp) : NULL;
			}
			if (k_tbl == d_tbl) {
				goto next_page;
			}
		}

		{
			unsigned int li = VPN(va, PGTABLE_LEVELS - 1);

			if (pte_is_valid(d_tbl[li])) {
				set_pte(d_tbl, li, 0);
				SFENCE_VMA_ADDR((void *)va);
			}
		}
next_page:;
	}
}

int arch_mem_domain_partition_remove(struct k_mem_domain *domain, uint32_t partition_id)
{
	struct k_mem_partition *part = &domain->partitions[partition_id];
	k_spinlock_key_t key;

	if (kernel_root_table == NULL) {
		/* arch_mem_init() replays the domain's partitions once the kernel tables exist */
		return 0;
	}

	key = k_spin_lock(&xlat_lock);

	unmap_private_pages(domain->arch.ptables, part->start, part->size);

	/*
	 * Restore kernel RW mappings into the domain's page tables for the
	 * revoked range.  unmap_private_pages() zeroed all PTEs, including the
	 * kernel entries that S-mode needs when running with the domain SATP.
	 */
	restore_kernel_ptes(domain->arch.ptables, part->start, part->size);

	SFENCE_VMA_ASID(domain->arch.asid);
#ifdef CONFIG_RISCV_MMU_KERNEL_VIEW
	/* the diverged pages are in the kernel view as user pages */
	if (domain->arch.kptables != NULL) {
		unmap_private_pages(domain->arch.kptables, part->start, part->size);
		restore_kernel_ptes(domain->arch.kptables, part->start, part->size);
		SFENCE_VMA_ASID(domain->arch.kasid);
	}
#endif /* CONFIG_RISCV_MMU_KERNEL_VIEW */

	k_spin_unlock(&xlat_lock, key);

	return 0;
}

#ifdef CONFIG_MEM_WRITE_FAULT_HOOK
/* give the pages of [va, va+size) in @a root new flags, each on the frame it has */
static int reattr_range(uint64_t *root, uintptr_t va, size_t size, pte_t pte_flags)
{
	const uintptr_t end = va + size;
	int ret;

	ret = ensure_private_tables(root, va, size);
	for (; (ret == 0) && (va < end); va += PAGE_SIZE) {
		ret = map_pages_into(root, va, table_page_phys(root, va), PAGE_SIZE, pte_flags);
	}

	return ret;
}

int arch_mem_domain_page_attr_set(struct k_mem_domain *domain, void *virt, size_t size,
				  k_mem_partition_attr_t attr)
{
	pte_t pte_flags = partition_attr_to_pte(attr);
	k_spinlock_key_t key;
	int ret;

	key = k_spin_lock(&xlat_lock);

	ret = reattr_range(domain->arch.ptables, (uintptr_t)virt, size, pte_flags);
	SFENCE_VMA_ASID(domain->arch.asid);
#ifdef CONFIG_RISCV_MMU_KERNEL_VIEW
	if ((ret == 0) && (domain->arch.kptables != NULL)) {
		ret = reattr_range(domain->arch.kptables, (uintptr_t)virt, size, pte_flags);
		SFENCE_VMA_ASID(domain->arch.kasid);
	}
#endif /* CONFIG_RISCV_MMU_KERNEL_VIEW */

	k_spin_unlock(&xlat_lock, key);

	return ret;
}
#endif /* CONFIG_MEM_WRITE_FAULT_HOOK */

#ifdef CONFIG_MEM_PAGE_REMAP
/* the domain's threads trap into its kernel view from now on */
static void kernel_view_apply(struct k_mem_domain *domain)
{
	uintptr_t ksatp = kernel_view_satp(domain);
	struct k_thread *thread;

	SYS_DLIST_FOR_EACH_CONTAINER(&domain->thread_mem_domain_list, thread,
				     mem_domain_info.thread_mem_domain_node) {
		thread->arch.ksatp = ksatp;
	}
}

int arch_mem_domain_page_remap(struct k_mem_domain *domain, void *virt, uintptr_t phys,
			       k_mem_partition_attr_t attr)
{
	uintptr_t va = (uintptr_t)virt;
	pte_t pte_flags = partition_attr_to_pte(attr);
	k_spinlock_key_t dkey;
	k_spinlock_key_t key;
	int ret = 0;

	if (((va | phys) % PAGE_SIZE) != 0U) {
		return -EINVAL;
	}

	/* the thread list is the kernel's: its lock first, then the tables' */
	dkey = k_spin_lock(&z_mem_domain_lock);
	key = k_spin_lock(&xlat_lock);

	/* system calls of the domain's threads must see the frame too: a kernel view */
	if (domain->arch.kptables == NULL) {
		ret = kernel_view_init(domain);
		if (ret == 0) {
			kernel_view_apply(domain);
		}
	}
	if (ret == 0) {
		ret = ensure_private_tables(domain->arch.ptables, va, PAGE_SIZE);
	}
	if (ret == 0) {
		ret = ensure_private_tables(domain->arch.kptables, va, PAGE_SIZE);
	}
	if (ret == 0) {
		ret = map_pages_into(domain->arch.ptables, va, phys, PAGE_SIZE, pte_flags);
	}
	if (ret == 0) {
		ret = map_pages_into(domain->arch.kptables, va, phys, PAGE_SIZE, pte_flags);
	}
	/* map_pages_into() fenced the page on this hart; others: see arch_mem_map() */

	k_spin_unlock(&xlat_lock, key);
	k_spin_unlock(&z_mem_domain_lock, dkey);

	return ret;
}
#endif /* CONFIG_MEM_PAGE_REMAP */

int arch_mem_domain_thread_add(struct k_thread *thread)
{
	struct k_mem_domain *domain = thread->mem_domain_info.mem_domain;

	thread->arch.satp = ((uintptr_t)SATP_MODE << SATP_MODE_SHIFT) |
			    ((uintptr_t)domain->arch.asid << SATP_ASID_SHIFT) |
			    ((uintptr_t)domain->arch.ptables >> PAGE_SIZE_SHIFT);
#ifdef CONFIG_RISCV_MMU_KERNEL_VIEW
	/* system calls run on the kernel's view of a diverged address space */
	thread->arch.ksatp = kernel_view_satp(domain);
#endif /* CONFIG_RISCV_MMU_KERNEL_VIEW */

	/*
	 * Ensure the thread's user stack is mapped with PTE_USER in the
	 * new domain's page tables.  This handles migration: if a user thread
	 * is moved to a different domain after already entering user mode,
	 * the new domain must have the stack accessible.  The call is
	 * idempotent if the stack is already mapped.
	 */
	if (k_thread_is_user_thread(thread) && thread->stack_info.start != 0) {
		return z_riscv_mmu_map_user_stack(thread);
	}

	return 0;
}

int arch_mem_domain_thread_remove(struct k_thread *thread)
{
	struct k_mem_domain *domain = thread->mem_domain_info.mem_domain;

	/*
	 * The user stack was mapped into the domain with PTE_USER on the way in;
	 * left there, it would shadow whatever the kernel maps at that address
	 * next (sync_domain_leaves() keeps user entries) for every other thread
	 * of the domain, a pooled domain's next owner included.
	 */
	if ((domain != NULL) && (domain->arch.ptables != NULL) &&
	    ((thread->base.user_options & K_USER) != 0U) && (thread->stack_info.start != 0U)) {
		uintptr_t start = ROUND_DOWN(thread->stack_info.start, PAGE_SIZE);
		size_t size = ROUND_UP(thread->stack_info.start + thread->stack_info.size,
				       PAGE_SIZE) - start;
		k_spinlock_key_t key = k_spin_lock(&xlat_lock);

		unmap_private_pages(domain->arch.ptables, start, size);
		restore_kernel_ptes(domain->arch.ptables, start, size);
		SFENCE_VMA_ASID(domain->arch.asid);
		k_spin_unlock(&xlat_lock, key);
	}

	/* Revert to kernel page tables */
	thread->arch.satp = z_riscv_kernel_satp();
#ifdef CONFIG_RISCV_MMU_KERNEL_VIEW
	thread->arch.ksatp = thread->arch.satp;
#endif /* CONFIG_RISCV_MMU_KERNEL_VIEW */

	return 0;
}

/*
 * Release intermediate tables that are exclusively owned by a root table
 * (ref_count == XLAT_REF_COUNT_UNIT means only that root points to them),
 * then the root itself.  Tables shared with the kernel page table have a
 * higher ref count and must not be freed.
 *
 * TODO: recurse into deeper levels for partitions that required
 * multi-level exclusive sub-tables.
 *
 * Must be called with xlat_lock held.
 */
static void release_root(uint64_t *ptables)
{
	int i;

	for (i = 0; i < RISCV_PGTABLE_ENTRIES; i++) {
		pte_t pte = ptables[i];

		if (pte_is_valid(pte) && pte_is_table(pte)) {
			uint64_t *child = (uint64_t *)pte_to_phys(pte);
			unsigned int idx = table_index(child);

			if (xlat_use_count[idx] == XLAT_REF_COUNT_UNIT) {
				xlat_use_count[idx] = 0;
			}
		}
	}

	xlat_use_count[table_index(ptables)] = 0;
}

int arch_mem_domain_destroy(struct k_mem_domain *domain)
{
	k_spinlock_key_t key;
	uint64_t *ptables = domain->arch.ptables;

	if (!ptables) {
		return 0;
	}

	key = k_spin_lock(&xlat_lock);

	sys_slist_find_and_remove(&domain_list, &domain->arch.node);

#ifdef CONFIG_RISCV_MMU_KERNEL_VIEW
	if (domain->arch.kptables != NULL) {
		release_root(domain->arch.kptables);
		domain->arch.kptables = NULL;
	}
#endif /* CONFIG_RISCV_MMU_KERNEL_VIEW */
	release_root(ptables);
	domain->arch.ptables = NULL;

	k_spin_unlock(&xlat_lock, key);

	return 0;
}

int z_riscv_mmu_map_user_stack(struct k_thread *thread)
{
	struct k_mem_domain *domain = thread->mem_domain_info.mem_domain;
	k_spinlock_key_t key;
	int ret;

	if (!domain || !domain->arch.ptables) {
		return 0;
	}

	uintptr_t stack_start = thread->stack_info.start;
	size_t stack_size = ROUND_UP(thread->stack_info.size, PAGE_SIZE);

	if (stack_start == 0 || stack_size == 0) {
		return 0;
	}

	key = k_spin_lock(&xlat_lock);
	/*
	 * Privatize shared intermediate tables before installing PTE_USER
	 * entries.  Without this, map_pages_into() would modify a shared L2,
	 * which also changes the kernel's mapping for the same pages.
	 */
	ret = ensure_private_tables(domain->arch.ptables, stack_start, stack_size);
	if (ret == 0) {
		ret = map_user_range(domain->arch.ptables, stack_start, stack_size,
				     PTE_VALID | PTE_READ | PTE_WRITE | PTE_USER |
				     PTE_ACCESSED | PTE_DIRTY);
	}
	SFENCE_VMA_ASID(domain->arch.asid);
	k_spin_unlock(&xlat_lock, key);

	return ret;
}

#ifdef CONFIG_MEM_DOMAIN_ISOLATED_STACKS
/*
 * Called at every context switch when MEM_DOMAIN_ISOLATED_STACKS is active.
 * Clears PTE_USER from the outgoing thread's stack pages in its domain page
 * tables and sets PTE_USER on the incoming thread's stack pages in its domain
 * page tables.  This ensures that within a shared domain, each thread can only
 * access its own stack from U-mode.
 *
 * This relies on PTE_USER toggling which only affects U-mode accesses, so it
 * requires CONFIG_USERSPACE to have any effect.
 */
void z_riscv_mmu_switch_stack_perms(struct k_thread *old_thread,
				    struct k_thread *new_thread)
{
	struct k_mem_domain *old_domain = old_thread->mem_domain_info.mem_domain;
	struct k_mem_domain *new_domain = new_thread->mem_domain_info.mem_domain;
	k_spinlock_key_t key;

	key = k_spin_lock(&xlat_lock);

	/* Remove PTE_USER from the outgoing thread's stack */
	if (k_thread_is_user_thread(old_thread) &&
	    old_thread->stack_info.start != 0 &&
	    old_domain && old_domain->arch.ptables) {
		uintptr_t start = old_thread->stack_info.start;
		size_t size = ROUND_UP(old_thread->stack_info.size, PAGE_SIZE);

		map_user_range(old_domain->arch.ptables, start, size,
			       PTE_VALID | PTE_READ | PTE_WRITE |
			       PTE_ACCESSED | PTE_DIRTY);
		SFENCE_VMA_ASID(old_domain->arch.asid);
	}

	/* Grant PTE_USER on the incoming thread's stack */
	if (k_thread_is_user_thread(new_thread) &&
	    new_thread->stack_info.start != 0 &&
	    new_domain && new_domain->arch.ptables) {
		uintptr_t start = new_thread->stack_info.start;
		size_t size = ROUND_UP(new_thread->stack_info.size, PAGE_SIZE);

		map_user_range(new_domain->arch.ptables, start, size,
			       PTE_VALID | PTE_READ | PTE_WRITE | PTE_USER |
			       PTE_ACCESSED | PTE_DIRTY);
		SFENCE_VMA_ASID(new_domain->arch.asid);
	}

	k_spin_unlock(&xlat_lock, key);
}
#endif /* CONFIG_MEM_DOMAIN_ISOLATED_STACKS */

#endif /* CONFIG_USERSPACE */

#ifdef CONFIG_USERSPACE

#define IS_WITHIN(inner_start, inner_size, outer_start, outer_size) \
	((inner_start) >= (outer_start) && (inner_size) <= (outer_size) && \
	 ((inner_start) - (outer_start)) <= ((outer_size) - (inner_size)))

int arch_buffer_validate(const void *addr, size_t size, int write)
{
	uintptr_t start = (uintptr_t)addr;
	struct k_mem_domain *domain = _current->mem_domain_info.mem_domain;
	uintptr_t end;
	k_spinlock_key_t key;
	int ret = 0;

	if (IS_WITHIN(start, size,
		      _current->stack_info.start, _current->stack_info.size)) {
		return 0;
	}

	if (!write) {
		uintptr_t ro_start = (uintptr_t)__rom_region_start;
		size_t ro_size = (size_t)__rom_region_size;

		if (IS_WITHIN(start, size, ro_start, ro_size)) {
			return 0;
		}
	}
	if (size == 0U) {
		/* a zero-length buffer names no memory */
		return 0;
	}
	if ((start + size < start) || (domain == NULL)) {
		return -1;
	}

	/*
	 * The domain's own page tables are the truth: a page of a partition may
	 * have been pointed elsewhere, or made read-only until it is copied.
	 */
	end = ROUND_UP(start + size, PAGE_SIZE);
	key = k_spin_lock(&xlat_lock);
	for (uintptr_t va = ROUND_DOWN(start, PAGE_SIZE); va < end; va += PAGE_SIZE) {
		pte_t *leaf = table_leaf(domain->arch.ptables, va);
		pte_t pte = (leaf != NULL) ? *leaf : 0;

		if (!pte_is_valid(pte) || !pte_is_leaf(pte) || ((pte & PTE_USER) == 0) ||
		    ((pte & (write ? PTE_WRITE : PTE_READ)) == 0)) {
			ret = -1;
			break;
		}
	}
	k_spin_unlock(&xlat_lock, key);

	return ret;
}

#endif /* CONFIG_USERSPACE (arch_buffer_validate) */

void arch_reserved_pages_update(void)
{
	/*
	 * xlat_tables is a static array in BSS - it is already within the
	 * kernel image range [z_mapped_start, z_mapped_end] and will be
	 * automatically pinned by z_mem_manage_init().  No additional pages
	 * need to be marked reserved on this platform.
	 */
}

SYS_INIT(arch_mem_init, PRE_KERNEL_1, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT);

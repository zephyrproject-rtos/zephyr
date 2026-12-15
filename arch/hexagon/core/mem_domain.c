/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Hexagon memory domains on HVM page tables
 *
 * Each memory domain gets a copy of the kernel table with private L2 tables
 * for KERNEL_VM, where its partitions and the user stack of its running
 * member thread are written over the kernel's PTEs.
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <kernel_internal.h>
#include <hexagon_vm.h>
#include <hexagon_mmu.h>
#include <hexagon_page_table.h>
#include <hexagon_kernel_table.h>

LOG_MODULE_DECLARE(os, CONFIG_KERNEL_LOG_LEVEL);

int arch_mem_domain_max_partitions_get(void)
{
	return CONFIG_MAX_DOMAIN_PARTITIONS;
}

/* Only KERNEL_VM has per-domain L2 tables */
static bool hexagon_mmu_region_supported(uintptr_t start, size_t size)
{
	return hexagon_range_within(start, size, HEXAGON_KERNEL_VM_START, HEXAGON_KERNEL_VM_SIZE);
}

/*
 * A partition is never rounded out to whole pages, as that would give user
 * access to whatever shares its first and last pages. An unaligned one is
 * rejected.
 */
static bool hexagon_partition_is_aligned(const struct k_mem_partition *part)
{
	return ((part->start | part->size) & (CONFIG_MMU_PAGE_SIZE - 1U)) == 0U;
}

#define HEXAGON_PARTITION_IS_PRIV_WRITABLE(attr) ((attr) & 0x08U) /* bit 3 */
#define HEXAGON_PARTITION_IS_PRIV_READABLE(attr) ((attr) & 0x18U) /* bits 3-4 */

/*
 * User partition permissions bind the kernel too, so reject one giving
 * the kernel write access the user lacks.
 */
static bool hexagon_partition_attr_is_supported(k_mem_partition_attr_t attr)
{
	if (!K_MEM_PARTITION_IS_READABLE(attr) && !K_MEM_PARTITION_IS_WRITABLE(attr)) {
		return true;
	}

	return !HEXAGON_PARTITION_IS_PRIV_WRITABLE(attr) || K_MEM_PARTITION_IS_WRITABLE(attr);
}

/* Whether part passed arch_mem_domain_partition_add() */
static bool hexagon_partition_is_mappable(const struct k_mem_partition *part)
{
	return hexagon_partition_is_aligned(part) &&
	       hexagon_mmu_region_supported(part->start, part->size) &&
	       hexagon_partition_attr_is_supported(part->attr);
}

/*
 * HVM has one R/W/X set per page plus U. Guest mode ignores U but checks R/W/X,
 * also on kernel-mode TLB misses, so ISRs and syscalls obey the same
 * permissions. A user-accessible partition sets U and takes R/W from the user
 * permissions. Any other partition clears U and takes the privileged ones. X
 * always follows the partition.
 */
static uint32_t hexagon_partition_perms(k_mem_partition_attr_t attr)
{
	uint32_t perms = 0U;

	if (K_MEM_PARTITION_IS_READABLE(attr) || K_MEM_PARTITION_IS_WRITABLE(attr)) {
		perms |= HEXAGON_MMU_PERM_U;
		if (K_MEM_PARTITION_IS_READABLE(attr)) {
			perms |= HEXAGON_MMU_PERM_R;
		}
		if (K_MEM_PARTITION_IS_WRITABLE(attr)) {
			perms |= HEXAGON_MMU_PERM_W;
		}
	} else {
		if (HEXAGON_PARTITION_IS_PRIV_READABLE(attr)) {
			perms |= HEXAGON_MMU_PERM_R;
		}
		if (HEXAGON_PARTITION_IS_PRIV_WRITABLE(attr)) {
			perms |= HEXAGON_MMU_PERM_W;
		}
	}
	if (K_MEM_PARTITION_IS_EXECUTABLE(attr)) {
		perms |= HEXAGON_MMU_PERM_X;
	}

	return perms;
}

BUILD_ASSERT(!IS_ENABLED(CONFIG_SMP),
	     "Hexagon maps one user stack per domain table: SMP is not supported");

/*
 * Installed table, per CPU. SMP userspace would need a domain table per
 * CPU and cross-CPU flushes, as vmclrmap() only drops the caller's ASID.
 */
struct hexagon_mmu_cpu {
	/* NULL while hexagon_kernel_l1 is installed */
	struct k_mem_domain *installed;
	/* hexagon_kernel_l1 lost translations while not installed */
	bool kernel_l1_stale;
};

static struct hexagon_mmu_cpu hexagon_mmu_cpus[CONFIG_MP_MAX_NUM_CPUS];

/*
 * Each owner entry below names the domain using that table, NULL when free.
 * A domain claims its L1 table in arch_mem_domain_init() and frees it in
 * arch_mem_domain_deinit(). Owners and stale flags change under
 * z_mem_domain_lock. A table changed while no CPU has it installed is marked
 * stale and flushes its ASID on its next install.
 */
static struct hexagon_domain_table hexagon_domain_tables[CONFIG_HEXAGON_MAX_MEM_DOMAINS]
	__aligned(HEXAGON_MMU_L1_TABLE_SIZE);

static struct k_mem_domain *hexagon_domain_table_owner[CONFIG_HEXAGON_MAX_MEM_DOMAINS];

#define HEXAGON_NO_PARTITION ((uint32_t)CONFIG_MAX_DOMAIN_PARTITIONS)

/* Called with interrupts locked */
static struct hexagon_mmu_cpu *hexagon_mmu_cpu_get(void)
{
	return &hexagon_mmu_cpus[arch_curr_cpu()->id];
}

/* A table that lost translations while not installed flushes its ASID on install */
static void hexagon_table_install(uint32_t *l1, bool *stale)
{
	uint32_t flag = *stale ? VM_TLB_INVALIDATE_TRUE : VM_TLB_INVALIDATE_FALSE;

	hexagon_page_table_install(l1, flag);
	*stale = false;
}

/* Called with interrupts locked */
static void hexagon_kernel_table_install(void)
{
	struct hexagon_mmu_cpu *cpu = hexagon_mmu_cpu_get();

	if (cpu->installed != NULL) {
		hexagon_table_install(hexagon_kernel_l1, &cpu->kernel_l1_stale);
		cpu->installed = NULL;
	}
}

/*
 * Drop translations of [va, va + size) from the table of domain, or of
 * hexagon_kernel_l1 if domain is NULL. A table that is not installed is flushed
 * on its next install instead.
 */
static void hexagon_table_invalidate(const struct k_mem_domain *domain, bool *stale, uintptr_t va,
				     size_t size)
{
	if (hexagon_mmu_cpu_get()->installed == domain) {
		hexagon_tlb_flush(va, size);
	} else {
		*stale = true;
	}
}

static bool hexagon_stack_overlaps(const struct k_thread *thread, uintptr_t start, uintptr_t end)
{
	return (ROUND_DOWN(thread->stack_info.start, CONFIG_MMU_PAGE_SIZE) < end) &&
	       (ROUND_UP(thread->stack_info.start + thread->stack_info.size,
			 CONFIG_MMU_PAGE_SIZE) > start);
}

/*
 * PTE of va while owner runs in user mode. Its stack comes first, then a
 * partition other than skip_id, then the kernel PTE. Frame and cache bits
 * always come from the kernel PTE.
 */
static uint32_t hexagon_domain_pte_build(const struct k_mem_domain *domain,
					 const struct k_thread *owner, uintptr_t va,
					 uint32_t skip_id)
{
	uint32_t pte = hexagon_kernel_pte_get(va);
	uint32_t frame = pte & ~HEXAGON_PTE_PERM_MASK;
	uint32_t remaining = (uint32_t)domain->num_partitions;

	if ((pte == 0U) || !hexagon_in_kernel_vm(va)) {
		return pte;
	}

	if ((owner != NULL) && hexagon_stack_overlaps(owner, va, va + CONFIG_MMU_PAGE_SIZE)) {
		return frame | __HVM_PTE_R | __HVM_PTE_W | __HVM_PTE_U;
	}

	for (uint32_t i = 0U; (remaining > 0U) && (i < CONFIG_MAX_DOMAIN_PARTITIONS); i++) {
		const struct k_mem_partition *part = &domain->partitions[i];

		if (part->size == 0U) {
			continue;
		}
		remaining--;
		if ((i != skip_id) && hexagon_partition_is_mappable(part) && (va >= part->start) &&
		    ((va - part->start) < part->size)) {
			return frame | hexagon_partition_perms(part->attr);
		}
	}

	return pte;
}

/* Whether a partition or owner's stack overrides a kernel PTE in [start, end) */
static bool hexagon_domain_overlaps(const struct k_mem_domain *domain, const struct k_thread *owner,
				    uintptr_t start, uintptr_t end)
{
	if ((owner != NULL) && hexagon_stack_overlaps(owner, start, end)) {
		return true;
	}

	ARRAY_FOR_EACH(domain->partitions, i) {
		const struct k_mem_partition *part = &domain->partitions[i];

		if ((part->size != 0U) && (part->start < end) &&
		    ((part->start + part->size) > start)) {
			return true;
		}
	}

	return false;
}

/* Recompute domain's PTEs over the KERNEL_VM part of [start, start + size) */
static void hexagon_domain_refresh(struct k_mem_domain *domain, uintptr_t start, size_t size,
				   uint32_t skip_id)
{
	const struct k_thread *owner = domain->arch.stack_owner;
	uintptr_t va = MAX(ROUND_DOWN(start, CONFIG_MMU_PAGE_SIZE), HEXAGON_KERNEL_VM_START);
	uintptr_t end = MIN(ROUND_UP(start + size, CONFIG_MMU_PAGE_SIZE), HEXAGON_KERNEL_VM_END);
	bool overlaps = hexagon_domain_overlaps(domain, owner, va, end);
	uintptr_t flush_start = end;
	uintptr_t flush_end = 0U;

	for (; va < end; va += CONFIG_MMU_PAGE_SIZE) {
		uint32_t *pte = hexagon_kernel_vm_pte(domain->arch.table->l2, va);
		uint32_t old = *pte;

		*pte = overlaps ? hexagon_domain_pte_build(domain, owner, va, skip_id)
				: hexagon_kernel_pte_get(va);
		if ((old != 0U) && (old != *pte)) {
			flush_start = MIN(flush_start, va);
			flush_end = va + CONFIG_MMU_PAGE_SIZE;
		}
	}

	if (flush_start < flush_end) {
		hexagon_table_invalidate(domain, &domain->arch.stale, flush_start,
					 flush_end - flush_start);
	}
}

static void hexagon_domain_refresh_stack(struct k_mem_domain *domain, const struct k_thread *thread)
{
	hexagon_domain_refresh(domain, thread->stack_info.start, thread->stack_info.size,
			       HEXAGON_NO_PARTITION);
}

/* The range is either inside KERNEL_VM or fully outside it */
void hexagon_mem_domain_kernel_ptes_changed(uintptr_t start, size_t size, bool flush)
{
	uint32_t first = hexagon_l1_index(start);
	uint32_t last = hexagon_l1_index(start + size - 1U);

	K_SPINLOCK(&z_mem_domain_lock) {
		if (flush) {
			hexagon_table_invalidate(NULL, &hexagon_mmu_cpu_get()->kernel_l1_stale,
						 start, size);
		}

		ARRAY_FOR_EACH_PTR(hexagon_domain_table_owner, owner) {
			struct k_mem_domain *domain = *owner;

			if (domain == NULL) {
				continue;
			}
			if (hexagon_in_kernel_vm(start)) {
				hexagon_domain_refresh(domain, start, size, HEXAGON_NO_PARTITION);
				continue;
			}
			for (uint32_t j = first; j <= last; j++) {
				domain->arch.table->l1[j] = hexagon_kernel_l1[j];
			}
			if (flush) {
				hexagon_table_invalidate(domain, &domain->arch.stale, start, size);
			}
		}
	}
}

/* Reuses the table domain already owns */
static struct hexagon_domain_table *hexagon_domain_table_claim(struct k_mem_domain *domain)
{
	size_t slot = ARRAY_SIZE(hexagon_domain_table_owner);

	ARRAY_FOR_EACH(hexagon_domain_table_owner, i) {
		const struct k_mem_domain *owner = hexagon_domain_table_owner[i];

		if (owner == domain) {
			return &hexagon_domain_tables[i];
		}
		if ((owner == NULL) && (slot == ARRAY_SIZE(hexagon_domain_table_owner))) {
			slot = i;
		}
	}

	if (slot == ARRAY_SIZE(hexagon_domain_table_owner)) {
		return NULL;
	}
	hexagon_domain_table_owner[slot] = domain;

	return &hexagon_domain_tables[slot];
}

int arch_mem_domain_init(struct k_mem_domain *domain)
{
	struct arch_mem_domain *arch = &domain->arch;
	struct hexagon_domain_table *table;

	if (hexagon_mmu_cpu_get()->installed == domain) {
		hexagon_kernel_table_install();
	}

	table = hexagon_domain_table_claim(domain);
	if (table == NULL) {
		LOG_ERR("mem domain: out of tables, raise CONFIG_HEXAGON_MAX_MEM_DOMAINS");
		return -ENOMEM;
	}

	(void)memcpy(table->l1, hexagon_kernel_l1, sizeof(table->l1));
	(void)memcpy(table->l2, hexagon_kernel_vm_l2, sizeof(table->l2));
	hexagon_kernel_vm_link(table->l1, table->l2);
	arch->table = table;
	arch->stack_owner = NULL;
	/* HVM keys ASIDs on the table address, which may have been used before */
	arch->stale = true;

	return 0;
}

int arch_mem_domain_deinit(struct k_mem_domain *domain)
{
	if (hexagon_mmu_cpu_get()->installed == domain) {
		hexagon_kernel_table_install();
	}
	ARRAY_FOR_EACH_PTR(hexagon_domain_table_owner, owner) {
		if (*owner == domain) {
			*owner = NULL;
		}
	}

	return 0;
}

int arch_mem_domain_partition_add(struct k_mem_domain *domain, uint32_t partition_id)
{
	const struct k_mem_partition *part = &domain->partitions[partition_id];

	/* On failure the core still keeps the partition, unmapped */
	if (!hexagon_partition_is_aligned(part)) {
		LOG_ERR("mem domain: partition %#lx/%#zx is not page-aligned",
			(unsigned long)part->start, part->size);
		__ASSERT(false, "partition is not page-aligned");
		return -EINVAL;
	}

	if (!hexagon_mmu_region_supported(part->start, part->size)) {
		LOG_ERR("mem domain: partition %#lx/%#zx is outside the translated range",
			(unsigned long)part->start, part->size);
		__ASSERT(false, "partition is outside the translated range");
		return -EINVAL;
	}

	if (!hexagon_partition_attr_is_supported(part->attr)) {
		LOG_ERR("mem domain: partition %#lx/%#zx attr %#x gives priv more than user",
			(unsigned long)part->start, part->size, part->attr);
		__ASSERT(false, "partition attr is not supported");
		return -EINVAL;
	}

	hexagon_domain_refresh(domain, part->start, part->size, HEXAGON_NO_PARTITION);

	return 0;
}

/* Called before the core clears partitions[partition_id] */
int arch_mem_domain_partition_remove(struct k_mem_domain *domain, uint32_t partition_id)
{
	const struct k_mem_partition *part = &domain->partitions[partition_id];

	if (hexagon_partition_is_mappable(part)) {
		hexagon_domain_refresh(domain, part->start, part->size, partition_id);
	}

	return 0;
}

/* hexagon_mmu_switch() maps the stack once the thread runs */
void hexagon_mmu_thread_add(struct k_thread *thread)
{
	ARG_UNUSED(thread);
}

/* A supervisor thread gets its translation in arch_user_mode_enter() */
int arch_mem_domain_thread_add(struct k_thread *thread)
{
	if (thread->arch.priv_level != 0) {
		hexagon_mmu_thread_add(thread);
	}
	return 0;
}

int arch_mem_domain_thread_remove(struct k_thread *thread)
{
	struct k_mem_domain *domain = thread->mem_domain_info.mem_domain;

	if ((domain != NULL) && (domain->arch.stack_owner == thread)) {
		domain->arch.stack_owner = NULL;
		hexagon_domain_refresh_stack(domain, thread);
	}

	return 0;
}

/*
 * Threads of one domain share its table. Only the stack of the one in
 * user mode is mapped U=1, so switching between them moves that mapping.
 */
void hexagon_mmu_switch(struct k_thread *thread)
{
	struct hexagon_mmu_cpu *cpu = hexagon_mmu_cpu_get();
	struct k_mem_domain *domain;
	struct k_thread *old_owner;

	if (thread == NULL) {
		hexagon_kernel_table_install();
		return;
	}

	domain = thread->mem_domain_info.mem_domain;
	if ((cpu->installed == domain) && (domain->arch.stack_owner == thread)) {
		return;
	}

	__ASSERT(domain->arch.table != NULL, "domain has no page table");
	K_SPINLOCK(&z_mem_domain_lock) {
		if (cpu->installed != domain) {
			hexagon_table_install(domain->arch.table->l1, &domain->arch.stale);
			cpu->installed = domain;
		}

		old_owner = domain->arch.stack_owner;
		if (old_owner != thread) {
			domain->arch.stack_owner = thread;
			if (old_owner != NULL) {
				hexagon_domain_refresh_stack(domain, old_owner);
			}
			hexagon_domain_refresh_stack(domain, thread);
		}
	}
}

/*
 * Once the stack is mapped the domain table is exact. Before that, build
 * what the table will hold when thread runs.
 */
uint32_t hexagon_mmu_user_perms(const struct k_thread *thread, uintptr_t va, uintptr_t *end)
{
	const struct k_mem_domain *domain = thread->mem_domain_info.mem_domain;
	uint32_t pte;

	*end = ROUND_DOWN(va, CONFIG_MMU_PAGE_SIZE) + CONFIG_MMU_PAGE_SIZE;

	if (domain->arch.stack_owner == thread) {
		pte = hexagon_table_pte_get(domain->arch.table->l1, va);
	} else {
		pte = hexagon_domain_pte_build(domain, thread, va, HEXAGON_NO_PARTITION);
	}

	return (pte == 0U) ? 0U : (pte & HEXAGON_PTE_PERM_MASK);
}

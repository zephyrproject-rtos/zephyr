/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Hexagon memory domains on HVM page tables
 *
 * Each memory domain gets a copy of the kernel L1 table. Its KERNEL_VM slots
 * share the kernel's L2 tables until a partition or user stack needs a
 * private copy.
 *
 * With MEM_DOMAIN_ISOLATED_STACKS a domain table maps only the stack of
 * the thread last switched in, otherwise the stacks of all its user
 * threads. HVM keys ASIDs on the table, so vmclrmap() on any CPU drops a
 * table's translations on all of them.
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

static void hexagon_stat_claim(uint32_t *used, uint32_t *peak)
{
	if (IS_ENABLED(CONFIG_HEXAGON_MMU_TABLE_STATS)) {
		(*used)++;
		*peak = MAX(*peak, *used);
	}
}

static void hexagon_stat_release(uint32_t *used)
{
	if (IS_ENABLED(CONFIG_HEXAGON_MMU_TABLE_STATS)) {
		__ASSERT_NO_MSG(*used > 0U);
		(*used)--;
	}
}

BUILD_ASSERT(!IS_ENABLED(CONFIG_SMP) || !IS_ENABLED(CONFIG_MEM_DOMAIN_ISOLATED_STACKS),
	     "one stack per domain table cannot serve threads on several CPUs");

struct hexagon_mmu_cpu {
	/* NULL while hexagon_kernel_l1 is installed */
	struct k_mem_domain *installed;
};

static struct hexagon_mmu_cpu hexagon_mmu_cpus[CONFIG_MP_MAX_NUM_CPUS];

/* hexagon_kernel_l1 lost translations while not installed anywhere */
static bool hexagon_kernel_l1_stale;

/* CPUs that must leave a domain table being released */
static atomic_t hexagon_evict_req;

/*
 * Each owner entry below names the domain using that table, NULL when free.
 * A domain claims its L1 table in arch_mem_domain_init() and private L2
 * tables as its mappings need them, and frees all of them in
 * arch_mem_domain_deinit(). Owners and stale flags change under
 * z_mem_domain_lock. A table changed while no CPU has it installed is marked
 * stale and flushes its ASID on its next install. Before freeing a table,
 * the lock holder moves CPUs still running on it to hexagon_kernel_l1
 * through hexagon_evict_req.
 */
static struct hexagon_domain_table hexagon_domain_tables[CONFIG_HEXAGON_MAX_MEM_DOMAINS]
	__aligned(HEXAGON_MMU_L1_TABLE_SIZE);

static struct k_mem_domain *hexagon_domain_table_owner[CONFIG_HEXAGON_MAX_MEM_DOMAINS];

/* Private KERNEL_VM L2 tables, freed on domain deinit */
static uint32_t hexagon_domain_l2[CONFIG_HEXAGON_MMU_DOMAIN_L2_TABLES][HEXAGON_MMU_L2_ENTRIES]
	__aligned(HEXAGON_MMU_L2_TABLE_SIZE);

static struct k_mem_domain *hexagon_domain_l2_owner[CONFIG_HEXAGON_MMU_DOMAIN_L2_TABLES];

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
		hexagon_table_install(hexagon_kernel_l1, &hexagon_kernel_l1_stale);
		cpu->installed = NULL;
	}
}

static uint32_t *hexagon_domain_l1(const struct k_mem_domain *domain)
{
	return (domain == NULL) ? hexagon_kernel_l1 : domain->arch.table->l1;
}

static uint32_t hexagon_installed_elsewhere(const struct k_mem_domain *domain)
{
	uint32_t self = arch_curr_cpu()->id;
	uint32_t mask = 0U;

	for (uint32_t i = 0U; i < arch_num_cpus(); i++) {
		if ((i != self) && (hexagon_mmu_cpus[i].installed == domain)) {
			mask |= BIT(i);
		}
	}

	return mask;
}

/*
 * NULL domain means hexagon_kernel_l1. A table not installed anywhere is
 * flushed on its next install instead.
 */
static void hexagon_table_invalidate(const struct k_mem_domain *domain, bool *stale, uintptr_t va,
				     size_t size)
{
	struct hexagon_mmu_cpu *cpu = hexagon_mmu_cpu_get();

	if (cpu->installed == domain) {
		hexagon_tlb_flush(va, size);
	} else if (IS_ENABLED(CONFIG_SMP) && (hexagon_installed_elsewhere(domain) != 0U)) {
		/* Borrow the table's ASID to flush it */
		hexagon_page_table_install(hexagon_domain_l1(domain), VM_TLB_INVALIDATE_FALSE);
		hexagon_tlb_flush(va, size);
		hexagon_page_table_install(hexagon_domain_l1(cpu->installed),
					   VM_TLB_INVALIDATE_FALSE);
	} else {
		*stale = true;
	}
}

void hexagon_mmu_evict_poll(void)
{
	int self = (int)arch_curr_cpu()->id;

	if (atomic_test_bit(&hexagon_evict_req, self)) {
		hexagon_kernel_table_install();
		atomic_clear_bit(&hexagon_evict_req, self);
	}
}

static void hexagon_domain_evict(const struct k_mem_domain *domain)
{
#ifdef CONFIG_SMP
	atomic_val_t mask = (atomic_val_t)hexagon_installed_elsewhere(domain);

	if (mask == 0) {
		return;
	}

	/* Other CPUs poll it in the IPI and while spinning on z_mem_domain_lock */
	(void)atomic_or(&hexagon_evict_req, mask);
	arch_sched_directed_ipi((uint32_t)mask);
	while ((atomic_get(&hexagon_evict_req) & mask) != 0) {
		arch_spin_relax();
	}
#else
	ARG_UNUSED(domain);
#endif
}

static bool hexagon_stack_overlaps(const struct k_thread *thread, uintptr_t start, uintptr_t end)
{
	return (ROUND_DOWN(thread->stack_info.start, CONFIG_MMU_PAGE_SIZE) < end) &&
	       (ROUND_UP(thread->stack_info.start + thread->stack_info.size,
			 CONFIG_MMU_PAGE_SIZE) > start);
}

static bool hexagon_domain_stack_overlaps(struct k_mem_domain *domain,
					  const struct k_thread *owner, uintptr_t start,
					  uintptr_t end)
{
	struct k_thread *thread;

	if (IS_ENABLED(CONFIG_MEM_DOMAIN_ISOLATED_STACKS)) {
		return (owner != NULL) && (owner->arch.stack_domain == domain) &&
		       hexagon_stack_overlaps(owner, start, end);
	}

	SYS_DLIST_FOR_EACH_CONTAINER(&domain->thread_mem_domain_list, thread,
				     mem_domain_info.thread_mem_domain_node) {
		if ((thread->arch.stack_domain == domain) &&
		    hexagon_stack_overlaps(thread, start, end)) {
			return true;
		}
	}

	return false;
}

static bool hexagon_domain_slot_is_private(const struct k_mem_domain *domain, uintptr_t va)
{
	uint32_t i = hexagon_l1_index(va);

	return hexagon_in_kernel_vm(va) && (domain->arch.table->l1[i] != hexagon_kernel_l1[i]);
}

/* NULL if va's slot still shares the kernel L2 table */
static uint32_t *hexagon_domain_l2_get(const struct k_mem_domain *domain, uintptr_t va)
{
	if (!hexagon_domain_slot_is_private(domain, va)) {
		return NULL;
	}

	return hexagon_pde_to_l2(domain->arch.table->l1[hexagon_l1_index(va)]);
}

/*
 * Gives each shared KERNEL_VM slot of the range a private copy of the
 * kernel L2 table. Nothing changes on -ENOMEM.
 */
static int hexagon_domain_l2_reserve(struct k_mem_domain *domain, uintptr_t start, size_t size)
{
	uintptr_t first = MAX(ROUND_DOWN(start, HEXAGON_MMU_L1_SIZE), HEXAGON_KERNEL_VM_START);
	uintptr_t end = MIN(start + size, HEXAGON_KERNEL_VM_END);
	uint32_t needed = 0U;
	uint32_t j = 0U;

	for (uintptr_t va = first; va < end; va += HEXAGON_MMU_L1_SIZE) {
		if (!hexagon_domain_slot_is_private(domain, va)) {
			needed++;
		}
	}
	ARRAY_FOR_EACH(hexagon_domain_l2_owner, k) {
		if ((needed > 0U) && (hexagon_domain_l2_owner[k] == NULL)) {
			needed--;
		}
	}
	if (needed > 0U) {
		LOG_ERR("mem domain: out of L2 tables, raise CONFIG_HEXAGON_MMU_DOMAIN_L2_TABLES");
		return -ENOMEM;
	}

	for (uintptr_t va = first; va < end; va += HEXAGON_MMU_L1_SIZE) {
		uint32_t i = hexagon_l1_index(va);

		if (hexagon_domain_slot_is_private(domain, va)) {
			continue;
		}
		while (hexagon_domain_l2_owner[j] != NULL) {
			j++;
			__ASSERT_NO_MSG(j < ARRAY_SIZE(hexagon_domain_l2_owner));
		}
		hexagon_domain_l2_owner[j] = domain;
		hexagon_stat_claim(&hexagon_stats.domain_l2_tables,
				   &hexagon_stats.domain_l2_tables_peak);
		(void)memcpy(hexagon_domain_l2[j], hexagon_pde_to_l2(hexagon_kernel_l1[i]),
			     HEXAGON_MMU_L2_TABLE_SIZE);
		/* Copy must be visible before HVM walks it */
		barrier_dmem_fence_full();
		domain->arch.table->l1[i] = hexagon_l2_to_pde(hexagon_domain_l2[j]);
	}

	return 0;
}

static bool hexagon_domain_part_mapped(const struct k_mem_domain *domain, uint32_t i)
{
	const struct k_mem_partition *part = &domain->partitions[i];

	return (part->size != 0U) &&
	       (sys_bitfield_test_bit((mem_addr_t)domain->arch.unmapped, i) == 0) &&
	       hexagon_partition_is_mappable(part);
}

/*
 * The owner's stack comes first, then a partition other than skip_id, then the
 * kernel PTE. Frame and cache bits always come from the kernel PTE.
 */
static uint32_t hexagon_domain_pte_build(struct k_mem_domain *domain,
					 const struct k_thread *owner, uintptr_t va,
					 uint32_t skip_id)
{
	uint32_t pte = hexagon_kernel_pte_get(va);
	uint32_t remaining = (uint32_t)domain->num_partitions;

	if ((pte == 0U) || !hexagon_domain_slot_is_private(domain, va)) {
		return pte;
	}

	if (hexagon_domain_stack_overlaps(domain, owner, va, va + CONFIG_MMU_PAGE_SIZE)) {
		return hexagon_pte_perms_set(pte, __HVM_PTE_R | __HVM_PTE_W | __HVM_PTE_U);
	}

	for (uint32_t i = 0U; (remaining > 0U) && (i < CONFIG_MAX_DOMAIN_PARTITIONS); i++) {
		const struct k_mem_partition *part = &domain->partitions[i];

		if (part->size == 0U) {
			continue;
		}
		remaining--;
		if ((i != skip_id) && hexagon_domain_part_mapped(domain, i) &&
		    (va >= part->start) && ((va - part->start) < part->size)) {
			return hexagon_pte_perms_set(pte, hexagon_partition_perms(part->attr));
		}
	}

	return pte;
}

static bool hexagon_domain_overlaps(struct k_mem_domain *domain, const struct k_thread *owner,
				    uintptr_t start, uintptr_t end, uint32_t skip_id)
{
	if (hexagon_domain_stack_overlaps(domain, owner, start, end)) {
		return true;
	}

	ARRAY_FOR_EACH(domain->partitions, i) {
		const struct k_mem_partition *part = &domain->partitions[i];

		if ((i != skip_id) && hexagon_domain_part_mapped(domain, i) &&
		    (part->start < end) && ((part->start + part->size) > start)) {
			return true;
		}
	}

	return false;
}

/* Never allocates, anything overlapping a slot already reserved its L2 table */
static void hexagon_domain_refresh(struct k_mem_domain *domain, uintptr_t start, size_t size,
				  uint32_t skip_id, bool kernel_flush)
{
	const struct k_thread *owner = domain->arch.stack_owner;
	uintptr_t va = MAX(ROUND_DOWN(start, CONFIG_MMU_PAGE_SIZE), HEXAGON_KERNEL_VM_START);
	uintptr_t end = MIN(ROUND_UP(start + size, CONFIG_MMU_PAGE_SIZE), HEXAGON_KERNEL_VM_END);
	uintptr_t flush_start = end;
	uintptr_t flush_end = 0U;

	while (va < end) {
		uintptr_t slot_end =
			MIN(ROUND_DOWN(va, HEXAGON_MMU_L1_SIZE) + HEXAGON_MMU_L1_SIZE, end);
		bool overlaps = hexagon_domain_overlaps(domain, owner, va, slot_end, skip_id);
		uint32_t *l2 = hexagon_domain_l2_get(domain, va);

		if (l2 == NULL) {
			/* Should not happen, the slot then keeps the kernel PTEs */
			__ASSERT(!overlaps, "no L2 table reserved at %#lx", va);
			if (kernel_flush) {
				flush_start = MIN(flush_start, va);
				flush_end = slot_end;
			}
			va = slot_end;
			continue;
		}

		for (; va < slot_end; va += CONFIG_MMU_PAGE_SIZE) {
			uint32_t *pte = &l2[hexagon_l2_index(va)];
			uint32_t old = *pte;

			*pte = overlaps ? hexagon_domain_pte_build(domain, owner, va, skip_id)
					: hexagon_kernel_pte_get(va);
			/* A copy taken after the kernel PTE changed already matches it */
			if (kernel_flush || (((old & HEXAGON_PTE_RWX) != 0U) && (old != *pte))) {
				flush_start = MIN(flush_start, va);
				flush_end = va + CONFIG_MMU_PAGE_SIZE;
			}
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
				     HEXAGON_NO_PARTITION, false);
}

/* The range is either inside KERNEL_VM or fully outside it */
void hexagon_mem_domain_kernel_ptes_changed(uintptr_t start, size_t size, bool flush)
{
	uint32_t first = hexagon_l1_index(start);
	uint32_t last = hexagon_l1_index(start + size - 1U);

	K_SPINLOCK(&z_mem_domain_lock) {
		if (flush) {
			hexagon_table_invalidate(NULL, &hexagon_kernel_l1_stale, start, size);
		}

		ARRAY_FOR_EACH_PTR(hexagon_domain_table_owner, owner) {
			struct k_mem_domain *domain = *owner;

			if (domain == NULL) {
				continue;
			}
			if (hexagon_in_kernel_vm(start)) {
				hexagon_domain_refresh(domain, start, size, HEXAGON_NO_PARTITION,
						       flush);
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
	hexagon_stat_claim(&hexagon_stats.domain_tables, &hexagon_stats.domain_tables_peak);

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
	arch->table = table;
	arch->stack_owner = NULL;
	(void)memset(arch->unmapped, 0, sizeof(arch->unmapped));
	/* HVM keys ASIDs on the table address, which may have been used before */
	arch->stale = true;

	return 0;
}

int arch_mem_domain_deinit(struct k_mem_domain *domain)
{
	if (hexagon_mmu_cpu_get()->installed == domain) {
		hexagon_kernel_table_install();
	}
	hexagon_domain_evict(domain);
	ARRAY_FOR_EACH_PTR(hexagon_domain_table_owner, owner) {
		if (*owner == domain) {
			*owner = NULL;
			hexagon_stat_release(&hexagon_stats.domain_tables);
		}
	}
	ARRAY_FOR_EACH_PTR(hexagon_domain_l2_owner, owner) {
		if (*owner == domain) {
			*owner = NULL;
			hexagon_stat_release(&hexagon_stats.domain_l2_tables);
		}
	}

	return 0;
}

int arch_mem_domain_partition_add(struct k_mem_domain *domain, uint32_t partition_id)
{
	const struct k_mem_partition *part = &domain->partitions[partition_id];
	int ret;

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

	ret = hexagon_domain_l2_reserve(domain, part->start, part->size);
	if (ret != 0) {
		sys_bitfield_set_bit((mem_addr_t)domain->arch.unmapped, partition_id);
		return ret;
	}

	hexagon_domain_refresh(domain, part->start, part->size, HEXAGON_NO_PARTITION, false);

	return 0;
}

/* Called before the core clears partitions[partition_id] */
int arch_mem_domain_partition_remove(struct k_mem_domain *domain, uint32_t partition_id)
{
	const struct k_mem_partition *part = &domain->partitions[partition_id];
	bool mapped = hexagon_domain_part_mapped(domain, partition_id);

	sys_bitfield_clear_bit((mem_addr_t)domain->arch.unmapped, partition_id);
	if (mapped) {
		hexagon_domain_refresh(domain, part->start, part->size, partition_id, false);
	}

	return 0;
}

static void hexagon_domain_stack_unmap(struct k_thread *thread)
{
	struct k_mem_domain *domain = thread->arch.stack_domain;
	bool mapped = true;

	if (domain == NULL) {
		return;
	}

	thread->arch.stack_domain = NULL;
	if (IS_ENABLED(CONFIG_MEM_DOMAIN_ISOLATED_STACKS)) {
		mapped = (domain->arch.stack_owner == thread);
		if (mapped) {
			domain->arch.stack_owner = NULL;
		}
	}
	if (mapped) {
		hexagon_domain_refresh_stack(domain, thread);
	}

#ifdef CONFIG_SMP
	for (uint32_t i = 0U; i < arch_num_cpus(); i++) {
		if ((i != arch_curr_cpu()->id) && (_kernel.cpus[i].current == thread)) {
			arch_sched_directed_ipi(BIT(i));
		}
	}
#endif
}

/*
 * Reserve the stack's L2 tables now so hexagon_mmu_switch() never allocates.
 * The old domain keeps the stack until the new one maps it.
 */
int hexagon_mmu_thread_add(struct k_thread *thread)
{
	struct k_mem_domain *domain = thread->mem_domain_info.mem_domain;
	int ret = hexagon_domain_l2_reserve(domain, thread->stack_info.start,
					    thread->stack_info.size);

	if (ret != 0) {
		return ret;
	}

	hexagon_domain_stack_unmap(thread);
	thread->arch.stack_domain = domain;
	if (!IS_ENABLED(CONFIG_MEM_DOMAIN_ISOLATED_STACKS)) {
		hexagon_domain_refresh_stack(domain, thread);
	}

	return 0;
}

/* A supervisor thread gets its translation in arch_user_mode_enter() */
int arch_mem_domain_thread_add(struct k_thread *thread)
{
	if (thread->arch.priv_level != 0) {
		return hexagon_mmu_thread_add(thread);
	}
	return 0;
}

/* A thread moving to another domain keeps its stack until thread_add() */
int arch_mem_domain_thread_remove(struct k_thread *thread)
{
	if ((thread->base.thread_state & _THREAD_DEAD) != 0U) {
		hexagon_domain_stack_unmap(thread);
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
		if (cpu->installed != NULL) {
			K_SPINLOCK(&z_mem_domain_lock) {
				hexagon_kernel_table_install();
			}
		}
		return;
	}

	domain = thread->mem_domain_info.mem_domain;
	if ((cpu->installed == domain) && (!IS_ENABLED(CONFIG_MEM_DOMAIN_ISOLATED_STACKS) ||
					   (domain->arch.stack_owner == thread))) {
		return;
	}

	__ASSERT(domain->arch.table != NULL, "domain has no page table");
	K_SPINLOCK(&z_mem_domain_lock) {
		if (cpu->installed != domain) {
			hexagon_table_install(domain->arch.table->l1, &domain->arch.stale);
			cpu->installed = domain;
		}

		old_owner = domain->arch.stack_owner;
		if (IS_ENABLED(CONFIG_MEM_DOMAIN_ISOLATED_STACKS) && (old_owner != thread)) {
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
	struct k_mem_domain *domain = thread->mem_domain_info.mem_domain;
	uint32_t pte;

	*end = ROUND_DOWN(va, CONFIG_MMU_PAGE_SIZE) + CONFIG_MMU_PAGE_SIZE;

	if (!IS_ENABLED(CONFIG_MEM_DOMAIN_ISOLATED_STACKS) ||
	    (domain->arch.stack_owner == thread)) {
		pte = hexagon_table_pte_get(domain->arch.table->l1, va);
	} else {
		pte = hexagon_domain_pte_build(domain, thread, va, HEXAGON_NO_PARTITION);
	}

	return (pte == 0U) ? 0U : (hexagon_pte_full(pte) & HEXAGON_PTE_PERM_MASK);
}

bool hexagon_mmu_fault_is_stale(void)
{
	bool stale = false;

	K_SPINLOCK(&z_mem_domain_lock) {
		stale = hexagon_mmu_cpu_get()->installed != _current->mem_domain_info.mem_domain;
	}

	return stale;
}

/* PTE of va in the table installed on this CPU */
uint32_t hexagon_mem_domain_installed_pte_get(uintptr_t va)
{
	uint32_t pte = 0U;

	K_SPINLOCK(&z_mem_domain_lock) {
		uint32_t *l1 = hexagon_domain_l1(hexagon_mmu_cpu_get()->installed);

		pte = hexagon_table_pte_get(l1, va);
	}

	return pte;
}

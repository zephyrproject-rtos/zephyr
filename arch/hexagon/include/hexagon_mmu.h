/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_ARCH_HEXAGON_INCLUDE_HEXAGON_MMU_H_
#define ZEPHYR_ARCH_HEXAGON_INCLUDE_HEXAGON_MMU_H_

/*
 * Translation backend interface for mem_manage.c and userspace.c,
 * implemented with HVM page tables.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <zephyr/kernel.h>
#include <hexagon_vm.h>

/* Access rights returned by hexagon_mmu_user_perms(), as HVM PTE bits */
#define HEXAGON_MMU_PERM_R __HVM_PTE_R
#define HEXAGON_MMU_PERM_W __HVM_PTE_W
#define HEXAGON_MMU_PERM_X __HVM_PTE_X
/* Accessible in user mode. Guest mode ignores it. */
#define HEXAGON_MMU_PERM_U __HVM_PTE_U

/* [start, start + size) inside [base, base + len), without overflowing */
static inline bool hexagon_range_within(uintptr_t start, size_t size, uintptr_t base, size_t len)
{
	return (start >= base) && (size <= len) && ((start - base) <= (len - size));
}

/**
 * @brief Map page-aligned memory for the kernel.
 *
 * @param va Virtual address.
 * @param pa Physical address.
 * @param size Size in bytes.
 * @param flags K_MEM_PERM_* and K_MEM_CACHE_* flags.
 *
 * @retval 0 Mapped.
 * @retval -EINVAL The backend cannot map va to pa.
 * @retval -ENOTSUP The backend cannot give the range these permissions.
 * @retval -ENOMEM No translation resources left.
 */
int hexagon_kernel_map(uintptr_t va, uintptr_t pa, size_t size, uint32_t flags);

/**
 * @brief Unmap page-aligned memory mapped by hexagon_kernel_map().
 *
 * @param va Virtual address.
 * @param size Size in bytes.
 *
 * @retval 0 Unmapped, or left mapped as at boot.
 * @retval -EINVAL The backend cannot unmap the range.
 */
int hexagon_kernel_unmap(uintptr_t va, size_t size);

/**
 * @brief Look up the physical address of a kernel virtual address.
 *
 * @param va Virtual address.
 * @param pa Physical address of va, unless NULL.
 *
 * @retval 0 va is mapped.
 * @retval -EFAULT va is not mapped.
 */
int hexagon_kernel_phys_get(uintptr_t va, uintptr_t *pa);

#ifdef CONFIG_USERSPACE

/*
 * Provided by mem_domain.c. Called with z_mem_domain_lock held, except
 * hexagon_mmu_switch().
 */

/**
 * @brief Called when a user thread joins its domain or drops to user mode.
 *
 * @retval 0 Done.
 * @retval -ENOMEM No L2 table left.
 */
int hexagon_mmu_thread_add(struct k_thread *thread);

/**
 * @brief Install the translation of a user thread, or the kernel's if NULL.
 *
 * Called with interrupts locked.
 */
void hexagon_mmu_switch(struct k_thread *thread);

/**
 * @brief Get the HEXAGON_MMU_PERM_* of va for thread in user mode.
 *
 * *end is set to the end of the page holding va, 0 for the top page.
 *
 * @return Permissions, 0 if va is unmapped.
 */
uint32_t hexagon_mmu_user_perms(const struct k_thread *thread, uintptr_t va, uintptr_t *end);

#endif /* CONFIG_USERSPACE */

/* Provided with USERSPACE, declared for IS_ENABLED() callers */

/** @brief Whether a fault from user mode came before a pending domain switch. */
bool hexagon_mmu_fault_is_stale(void);

/**
 * @brief Leave a domain table another CPU is releasing.
 *
 * Called with interrupts locked.
 */
void hexagon_mmu_evict_poll(void);

/* Provided with DEMAND_PAGING, declared for IS_ENABLED() callers */

/**
 * @brief Resolve a page fault at va.
 *
 * @retval true The faulting packet can run again.
 * @retval false Not resolved, the fault is fatal.
 */
bool hexagon_mmu_page_fault(uintptr_t va, uint32_t cause, bool user, bool irqs_enabled);

#endif /* ZEPHYR_ARCH_HEXAGON_INCLUDE_HEXAGON_MMU_H_ */

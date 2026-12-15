/*
 * Copyright (c) 2017 Linaro Limited
 * Copyright (c) 2018-2020 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_APP_MEMORY_MEM_DOMAIN_H_
#define ZEPHYR_INCLUDE_APP_MEMORY_MEM_DOMAIN_H_

#include <stdint.h>
#include <stddef.h>
#include <zephyr/sys/dlist.h>
#include <zephyr/toolchain.h>
#include <zephyr/kernel/thread.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup mem_domain_apis Memory domain APIs
 * @ingroup kernel_apis
 * @{
 */

#ifdef CONFIG_USERSPACE
/**
 * @def K_MEM_PARTITION_DEFINE_UNCHECKED
 *
 * @brief Statically declare a memory partition, without checking argument alignment
 */
#define K_MEM_PARTITION_DEFINE_UNCHECKED(name, start, size, attr) \
	struct k_mem_partition name =\
		{ (uintptr_t)start, size, attr}

/**
 * @def K_MEM_PARTITION_DEFINE
 *
 * @brief Statically declare a memory partition
 */
#ifdef _ARCH_MEM_PARTITION_ALIGN_CHECK
#define K_MEM_PARTITION_DEFINE(name, start, size, attr) \
	_ARCH_MEM_PARTITION_ALIGN_CHECK(start, size); \
	K_MEM_PARTITION_DEFINE_UNCHECKED(name, start, size, attr)
#else
#define K_MEM_PARTITION_DEFINE(name, start, size, attr) \
	K_MEM_PARTITION_DEFINE_UNCHECKED(name, start, size, attr)
#endif /* _ARCH_MEM_PARTITION_ALIGN_CHECK */

/**
 * @brief Memory Partition
 *
 * A memory partition is a region of memory in the linear address space
 * with a specific access policy.
 *
 * The alignment of the starting address, and the alignment of the size
 * value may have varying requirements based on the capabilities of the
 * underlying memory management hardware; arbitrary values are unlikely
 * to work.
 */
struct k_mem_partition {
	/** start address of memory partition */
	uintptr_t start;
	/** size of memory partition */
	size_t size;
	/** attribute of memory partition */
	k_mem_partition_attr_t attr;
};

/**
 * @brief Memory Domain
 *
 * A memory domain is a collection of memory partitions, used to represent
 * a user thread's access policy for the linear address space. A thread
 * may be a member of only one memory domain, but any memory domain may
 * have multiple threads that are members.
 *
 * Supervisor threads may also be a member of a memory domain; this has
 * no implications on their memory access but can be useful as any child
 * threads inherit the memory domain membership of the parent.
 *
 * A user thread belonging to a memory domain with no active partitions
 * will have guaranteed access to its own stack buffer, program text,
 * and read-only data.
 */
struct k_mem_domain {
#ifdef CONFIG_ARCH_MEM_DOMAIN_DATA
	struct arch_mem_domain arch;
#endif /* CONFIG_ARCH_MEM_DOMAIN_DATA */
	/** partitions in the domain */
	struct k_mem_partition partitions[CONFIG_MAX_DOMAIN_PARTITIONS];
	/** Doubly linked list of member threads,
	 * pointer to the thread_mem_domain_node inside
	 * each thread's memory domain info struct.
	 */
	sys_dlist_t thread_mem_domain_list;
	/** number of active partitions in the domain */
	uint8_t num_partitions;
};

typedef struct k_mem_domain k_mem_domain_t;

/**
 * Default memory domain
 *
 * All threads are a member of some memory domain, even if running in
 * supervisor mode. Threads belong to this default memory domain if they
 * haven't been added to or inherited membership from some other domain.
 *
 * This memory domain has the z_libc_partition partition for the C library
 * added to it if exists.
 */
extern struct k_mem_domain k_mem_domain_default;
#else
/* To support use of IS_ENABLED for the APIs below */
struct k_mem_domain;
struct k_mem_partition;
#endif /* CONFIG_USERSPACE */

/**
 * @brief Initialize a memory domain.
 *
 * Initialize a memory domain with given name and memory partitions.
 *
 * See documentation for k_mem_domain_add_partition() for details about
 * partition constraints.
 *
 * Do not call k_mem_domain_init() on the same memory domain more than once,
 * doing so is undefined behavior.
 *
 * @param domain The memory domain to be initialized.
 * @param num_parts The number of array items of "parts" parameter.
 * @param parts An array of pointers to the memory partitions. Can be NULL
 *              if num_parts is zero.
 *
 * @retval 0 if successful
 * @retval -EINVAL if invalid parameters supplied
 * @retval -ENOMEM if insufficient memory
 */
int k_mem_domain_init(struct k_mem_domain *domain, uint8_t num_parts,
			     struct k_mem_partition *parts[]);

/**
 * @brief De-initialize a memory domain.
 *
 * Release a memory domain that has no member threads left. The domain's
 * partition table is cleared and any architecture-specific data is
 * released. The domain may be initialized again with k_mem_domain_init().
 *
 * The default memory domain cannot be de-initialized.
 *
 * @param domain The memory domain to be de-initialized.
 *
 * @retval 0 if successful
 * @retval -EBUSY if there are still threads associated with this memory domain.
 * @retval -EINVAL if invalid parameter supplied
 * @retval -ENOTSUP if the architecture keeps per-domain data it cannot release
 * @retval -ENOMEM if the architecture failed to release its per-domain data
 */
int k_mem_domain_deinit(struct k_mem_domain *domain);

/**
 * @brief Add a memory partition into a memory domain.
 *
 * Add a memory partition into a memory domain. Partitions must conform to
 * the following constraints:
 *
 * - Partitions in the same memory domain may not overlap each other.
 * - Partitions must not be defined which expose private kernel
 *   data structures or kernel objects.
 * - The starting address alignment, and the partition size must conform to
 *   the constraints of the underlying memory management hardware, which
 *   varies per architecture.
 * - Memory domain partitions are only intended to control access to memory
 *   from user mode threads.
 * - If CONFIG_EXECUTE_XOR_WRITE is enabled, the partition must not allow
 *   both writes and execution.
 *
 * Violating these constraints may lead to CPU exceptions or undefined
 * behavior.
 *
 * @param domain The memory domain to be added a memory partition.
 * @param part The memory partition to be added
 *
 * @retval 0 if successful
 * @retval -EINVAL if invalid parameters supplied
 * @retval -ENOSPC if no free partition slots available
 */
int k_mem_domain_add_partition(struct k_mem_domain *domain,
				      struct k_mem_partition *part);

/**
 * @brief Remove a memory partition from a memory domain.
 *
 * Remove a memory partition from a memory domain.
 *
 * @param domain The memory domain to be removed a memory partition.
 * @param part The memory partition to be removed
 *
 * @retval 0 if successful
 * @retval -EINVAL if invalid parameters supplied
 * @retval -ENOENT if no matching partition found
 */
int k_mem_domain_remove_partition(struct k_mem_domain *domain,
					 struct k_mem_partition *part);

/**
 * @brief Add a thread into a memory domain.
 *
 * Add a thread into a memory domain. It will be removed from whatever
 * memory domain it previously belonged to. A thread that has exited is a
 * member of no domain and cannot be added to one.
 *
 * @param domain The memory domain that the thread is going to be added into.
 * @param thread ID of thread going to be added into the memory domain.
 *
 * @retval 0 if successful
 * @retval -EINVAL if the thread has exited
 * @return a negative error code from the architecture layer otherwise.
 */
int k_mem_domain_add_thread(struct k_mem_domain *domain,
				   k_tid_t thread);

/**
 * @brief Remove a thread from its memory domain.
 *
 * Move the thread back to the default memory domain. Every thread is a
 * member of exactly one memory domain, so this is the counterpart of
 * k_mem_domain_add_thread() for a thread that no longer needs the access
 * its current domain grants. A thread that is already a member of the
 * default domain is left unchanged. A thread that has exited has already
 * left its domain and is refused.
 *
 * @param thread ID of the thread to be moved to the default memory domain.
 *
 * @retval 0 if successful
 * @retval -EINVAL if the thread is NULL or has exited
 * @return a negative error code from the architecture layer otherwise.
 */
int k_mem_domain_remove_thread(k_tid_t thread);

/**
 * @brief Remove every thread from a memory domain.
 *
 * Move all member threads of @p domain to the default memory domain in one
 * step. No thread can join the domain by inheritance while this runs, so the
 * domain has no members when the call returns successfully and
 * k_mem_domain_deinit() will not find it busy, unless a thread is added to
 * it again with k_mem_domain_add_thread().
 *
 * The moved threads keep running. A user thread among them loses access to
 * the domain's partitions and faults the next time it touches one; abort
 * the threads that must not outlive the domain before calling this.
 *
 * Interrupts are locked while the members are moved, for a time
 * proportional to their number.
 *
 * @param domain The memory domain to be emptied.
 *
 * @retval 0 if successful
 * @retval -EINVAL if @p domain is NULL or the default memory domain
 * @return a negative error code from the architecture layer otherwise, in
 *         which case the thread that could not be moved and the ones after
 *         it are still members of the domain.
 */
int k_mem_domain_remove_all_threads(struct k_mem_domain *domain);

/**
 * @brief Inherit memory partitions from a thread's memory domain.
 *
 * Copies a thread's memory domain's partitions to memory domain.
 *
 * Similar to calling k_mem_domain_add_partition() on the memory domain for each of the thread's
 * memory domain's partitions, except that the memory domain is left unchanged if the call fails.
 *
 * @param domain The memory domain which shall inherit the thread's memory domain's partitions.
 * @param thread Thread which memory domain's partitions will be inherited.
 *
 * @retval 0 if successful.
 * @retval -EINVAL if invalid parameters supplied or if a partition overlaps
 *         one the memory domain already has.
 * @retval -ENOSPC if there are not enough free partition slots available.
 * @retval <0 Error code of the architecture layer if it fails to add a partition.
 */
int k_mem_domain_inherit_thread_partitions(struct k_mem_domain *domain, k_tid_t thread);

#ifdef __cplusplus
}
#endif

/** @} */
#endif /* ZEPHYR_INCLUDE_APP_MEMORY_MEM_DOMAIN_H_ */

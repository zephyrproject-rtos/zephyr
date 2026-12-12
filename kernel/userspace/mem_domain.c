/*
 * Copyright (c) 2017 Linaro Limited
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <kernel_internal.h>
#include <zephyr/sys/__assert.h>
#include <stdbool.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/check.h>
#include <zephyr/sys/libc-hooks.h>
#include <zephyr/logging/log.h>
LOG_MODULE_DECLARE(os, CONFIG_KERNEL_LOG_LEVEL);

struct k_spinlock z_mem_domain_lock;
static uint8_t max_partitions;

struct k_mem_domain k_mem_domain_default;

static bool check_add_partition(struct k_mem_domain *domain,
				struct k_mem_partition *part)
{

	int i;
	uintptr_t pstart, pend, dstart, dend;

	if (part == NULL) {
		LOG_ERR("NULL k_mem_partition provided");
		return false;
	}

#ifdef CONFIG_EXECUTE_XOR_WRITE
	/* Arches where execution cannot be disabled should always return
	 * false to this check
	 */
	if (K_MEM_PARTITION_IS_EXECUTABLE(part->attr) &&
	    K_MEM_PARTITION_IS_WRITABLE(part->attr)) {
		LOG_ERR("partition is writable and executable <start %lx>",
			part->start);
		return false;
	}
#endif /* CONFIG_EXECUTE_XOR_WRITE */

	if (part->size == 0U) {
		LOG_ERR("zero sized partition at %p with base 0x%lx",
			part, part->start);
		return false;
	}

	pstart = part->start;
	pend = part->start + part->size;

	if (pend <= pstart) {
		LOG_ERR("invalid partition %p, wraparound detected. base 0x%lx size %zu",
			part, part->start, part->size);
		return false;
	}

	/* Check that this partition doesn't overlap any existing ones already
	 * in the domain. Removing a partition leaves an unused slot, so used
	 * slots may be located beyond num_partitions and all slots must be
	 * checked.
	 */
	for (i = 0; i < max_partitions; i++) {
		struct k_mem_partition *dpart = &domain->partitions[i];

		if (dpart->size == 0U) {
			/* Unused slot */
			continue;
		}

		dstart = dpart->start;
		dend = dstart + dpart->size;

		if (pend > dstart && dend > pstart) {
			LOG_ERR("partition %p base %lx (size %zu) overlaps existing base %lx (size %zu)",
				part, part->start, part->size,
				dpart->start, dpart->size);
			return false;
		}
	}

	return true;
}

int k_mem_domain_init(struct k_mem_domain *domain, uint8_t num_parts,
		      struct k_mem_partition *parts[])
{
	k_spinlock_key_t key;
	int ret = 0;

	CHECKIF(domain == NULL) {
		ret = -EINVAL;
		goto out;
	}

	CHECKIF(!(num_parts == 0U || parts != NULL)) {
		LOG_ERR("parts array is NULL and num_parts is nonzero");
		ret = -EINVAL;
		goto out;
	}

	CHECKIF(!(num_parts <= max_partitions)) {
		LOG_ERR("num_parts of %d exceeds maximum allowable partitions (%d)",
			num_parts, max_partitions);
		ret = -EINVAL;
		goto out;
	}

	key = k_spin_lock(&z_mem_domain_lock);

	domain->num_partitions = 0U;
	(void)memset(domain->partitions, 0, sizeof(domain->partitions));
	sys_dlist_init(&domain->thread_mem_domain_list);

	/* Check the partitions before arch_mem_domain_init(), which may
	 * allocate page tables and link the domain into an architecture
	 * list that an error return here would leave behind.
	 */
	for (uint32_t i = 0U; i < num_parts; i++) {
		CHECKIF(!check_add_partition(domain, parts[i])) {
			LOG_ERR("invalid partition index %d (%p)",
				i, parts[i]);
			ret = -EINVAL;
			goto unlock_out;
		}

		domain->partitions[i] = *parts[i];
		domain->num_partitions++;
	}

#ifdef CONFIG_ARCH_MEM_DOMAIN_DATA
	ret = arch_mem_domain_init(domain);

	if (ret != 0) {
		LOG_ERR("architecture-specific initialization failed for domain %p with %d",
			domain, ret);
		ret = -ENOMEM;
		goto unlock_out;
	}
#endif /* CONFIG_ARCH_MEM_DOMAIN_DATA */

#ifdef CONFIG_ARCH_MEM_DOMAIN_SYNCHRONOUS_API
	for (uint32_t i = 0U; i < num_parts; i++) {
		int ret2 = arch_mem_domain_partition_add(domain, i);

		ARG_UNUSED(ret2);
		CHECKIF(ret2 != 0) {
			ret = ret2;
		}
	}
#endif /* CONFIG_ARCH_MEM_DOMAIN_SYNCHRONOUS_API */

unlock_out:
	k_spin_unlock(&z_mem_domain_lock, key);

out:
	return ret;
}

int k_mem_domain_deinit(struct k_mem_domain *domain)
{
	k_spinlock_key_t key;
	int ret = 0;

	CHECKIF(domain == NULL) {
		ret = -EINVAL;
		goto out;
	}

	if (domain == &k_mem_domain_default) {
		/* Default memory domain must be there forever. */
		ret = -EINVAL;
		goto out;
	}

	if (IS_ENABLED(CONFIG_ARCH_MEM_DOMAIN_DATA) &&
	    !IS_ENABLED(CONFIG_ARCH_MEM_DOMAIN_SUPPORTS_DEINIT)) {
		/* The architecture keeps per-domain data (such as page
		 * tables) that it has no way to release.
		 */
		ret = -ENOTSUP;
		goto out;
	}

	key = k_spin_lock(&z_mem_domain_lock);

	/* Must make sure there are no threads associated with this memory
	 * domain anymore. Or else these threads will run with an invalid
	 * memory domain.
	 */
	if (!sys_dlist_is_empty(&domain->thread_mem_domain_list)) {
		ret = -EBUSY;
		goto unlock_out;
	}

#ifdef CONFIG_ARCH_MEM_DOMAIN_SUPPORTS_DEINIT
	ret = arch_mem_domain_deinit(domain);
	if (ret != 0) {
		LOG_ERR("architecture-specific de-initialization failed for domain %p with %d",
			domain, ret);
		ret = -ENOMEM;
		goto unlock_out;
	}
#endif /* CONFIG_ARCH_MEM_DOMAIN_SUPPORTS_DEINIT */

	/* The domain has no member threads and the architecture no longer
	 * references it, so its partition table can be dropped.
	 */
	domain->num_partitions = 0U;
	(void)memset(domain->partitions, 0, sizeof(domain->partitions));

unlock_out:
	k_spin_unlock(&z_mem_domain_lock, key);

out:
	return ret;
}

static int add_partition_locked(struct k_mem_domain *domain, struct k_mem_partition *part)
{
	int p_idx;

	for (p_idx = 0; p_idx < max_partitions; p_idx++) {
		/* A zero-sized partition denotes it's a free partition */
		if (domain->partitions[p_idx].size == 0U) {
			break;
		}
	}

	CHECKIF(!(p_idx < max_partitions)) {
		LOG_ERR("no free partition slots available");
		return -ENOSPC;
	}

	LOG_DBG("add partition base %lx size %zu to domain %p",
		part->start, part->size, domain);

	domain->partitions[p_idx].start = part->start;
	domain->partitions[p_idx].size = part->size;
	domain->partitions[p_idx].attr = part->attr;

	domain->num_partitions++;

#ifdef CONFIG_ARCH_MEM_DOMAIN_SYNCHRONOUS_API
	return arch_mem_domain_partition_add(domain, p_idx);
#else
	return 0;
#endif /* CONFIG_ARCH_MEM_DOMAIN_SYNCHRONOUS_API */
}

int k_mem_domain_add_partition(struct k_mem_domain *domain,
			       struct k_mem_partition *part)
{
	k_spinlock_key_t key;
	int ret;

	CHECKIF(domain == NULL) {
		return -EINVAL;
	}

	CHECKIF(!check_add_partition(domain, part)) {
		LOG_ERR("invalid partition %p", part);
		return -EINVAL;
	}

	key = k_spin_lock(&z_mem_domain_lock);
	ret = add_partition_locked(domain, part);
	k_spin_unlock(&z_mem_domain_lock, key);
	return ret;
}

static int remove_partition_locked(struct k_mem_domain *domain, struct k_mem_partition *part)
{
	int p_idx;
	int ret = 0;

	/* find a partition that matches the given start and size */
	for (p_idx = 0; p_idx < max_partitions; p_idx++) {
		if ((domain->partitions[p_idx].start == part->start) &&
		    (domain->partitions[p_idx].size == part->size)) {
			break;
		}
	}

	CHECKIF(!(p_idx < max_partitions)) {
		LOG_ERR("no matching partition found");
		return -ENOENT;
	}

	LOG_DBG("remove partition base %lx size %zu from domain %p",
		part->start, part->size, domain);

#ifdef CONFIG_ARCH_MEM_DOMAIN_SYNCHRONOUS_API
	ret = arch_mem_domain_partition_remove(domain, p_idx);
#endif /* CONFIG_ARCH_MEM_DOMAIN_SYNCHRONOUS_API */

	/* A zero-sized partition denotes it's a free partition */
	domain->partitions[p_idx].size = 0U;

	domain->num_partitions--;

	return ret;
}

static int copy_domain_partitions(struct k_mem_domain *dst, struct k_mem_domain *src)
{
	size_t p_idx;
	int ret = 0;

	/* Check everything before changing dst, so that it is left as it
	 * was when the partitions do not all fit or one of them overlaps a
	 * partition dst already has.
	 */
	if (src->num_partitions > (max_partitions - dst->num_partitions)) {
		LOG_ERR("no free partition slots available");
		return -ENOSPC;
	}

	for (p_idx = 0; p_idx < max_partitions; p_idx++) {
		if (src->partitions[p_idx].size == 0U) {
			continue;
		}

		if (!check_add_partition(dst, &src->partitions[p_idx])) {
			return -EINVAL;
		}
	}

	for (p_idx = 0; p_idx < max_partitions; p_idx++) {
		if (src->partitions[p_idx].size == 0U) {
			continue;
		}

		ret = add_partition_locked(dst, &src->partitions[p_idx]);
		if (ret != 0) {
			break;
		}
	}

	if (ret == 0) {
		return 0;
	}

	/* The architecture failed to add a partition. Remove it and the ones
	 * added before it: none of them overlaps a partition dst had, so a
	 * match on start and size is one of the partitions added above.
	 */
	for (size_t i = 0; i <= p_idx; i++) {
		if (src->partitions[i].size == 0U) {
			continue;
		}

		(void)remove_partition_locked(dst, &src->partitions[i]);
	}

	return ret;
}

int k_mem_domain_inherit_thread_partitions(struct k_mem_domain *domain, k_tid_t thread)
{
	struct k_mem_domain *thread_domain;
	k_spinlock_key_t key;
	int ret;

	CHECKIF((domain == NULL) || (thread == NULL)) {
		return -EINVAL;
	}

	key = k_spin_lock(&z_mem_domain_lock);
	thread_domain = thread->mem_domain_info.mem_domain;
	ret = copy_domain_partitions(domain, thread_domain);
	k_spin_unlock(&z_mem_domain_lock, key);
	return ret;
}

int k_mem_domain_remove_partition(struct k_mem_domain *domain,
				  struct k_mem_partition *part)
{
	k_spinlock_key_t key;
	int ret;

	CHECKIF((domain == NULL) || (part == NULL)) {
		return -EINVAL;
	}

	key = k_spin_lock(&z_mem_domain_lock);
	ret = remove_partition_locked(domain, part);
	k_spin_unlock(&z_mem_domain_lock, key);
	return ret;
}

static int add_thread_locked(struct k_mem_domain *domain,
			     k_tid_t thread)
{
	int ret = 0;

	__ASSERT_NO_MSG(domain != NULL);
	__ASSERT_NO_MSG(thread != NULL);

	LOG_DBG("add thread %p to domain %p", thread, domain);

	sys_dlist_append(&domain->thread_mem_domain_list,
			 &thread->mem_domain_info.thread_mem_domain_node);
	thread->mem_domain_info.mem_domain = domain;

#ifdef CONFIG_ARCH_MEM_DOMAIN_SYNCHRONOUS_API
	ret = arch_mem_domain_thread_add(thread);
#endif /* CONFIG_ARCH_MEM_DOMAIN_SYNCHRONOUS_API */

	return ret;
}

static int remove_thread_locked(struct k_thread *thread)
{
	int ret = 0;

	__ASSERT_NO_MSG(thread != NULL);
	LOG_DBG("remove thread %p from memory domain %p",
		thread, thread->mem_domain_info.mem_domain);

	sys_dlist_remove(&thread->mem_domain_info.thread_mem_domain_node);

#ifdef CONFIG_ARCH_MEM_DOMAIN_SYNCHRONOUS_API
	ret = arch_mem_domain_thread_remove(thread);
#endif /* CONFIG_ARCH_MEM_DOMAIN_SYNCHRONOUS_API */

	return ret;
}

/* Called from thread object initialization */
void z_mem_domain_init_thread(struct k_thread *thread, struct k_thread *parent)
{
	int ret;
	k_spinlock_key_t key = k_spin_lock(&z_mem_domain_lock);

	/* New threads inherit memory domain configuration from parent. The
	 * parent's domain is read with the lock held: read any earlier, the
	 * parent could be moved to another domain and the one it was in
	 * de-initialized before the new thread is added to it.
	 */
	ret = add_thread_locked(parent->mem_domain_info.mem_domain, thread);
	__ASSERT_NO_MSG(ret == 0);
	ARG_UNUSED(ret);

	k_spin_unlock(&z_mem_domain_lock, key);
}

/* Called when thread aborts during teardown tasks. The scheduler's spinlock is held */
void z_mem_domain_exit_thread(struct k_thread *thread)
{
	int ret;

	k_spinlock_key_t key = k_spin_lock(&z_mem_domain_lock);

	ret = remove_thread_locked(thread);
	__ASSERT_NO_MSG(ret == 0);
	ARG_UNUSED(ret);

	k_spin_unlock(&z_mem_domain_lock, key);
}

/* Move a thread that is linked into a domain to another one */
static int move_thread_locked(struct k_mem_domain *domain, struct k_thread *thread)
{
	struct k_mem_domain *old_domain = thread->mem_domain_info.mem_domain;
	int ret;

	ret = remove_thread_locked(thread);

	if (ret == 0) {
		ret = add_thread_locked(domain, thread);
	}

	if (ret != 0) {
		/*
		 * The architecture leaves a thread it could not move
		 * configured for its old domain: keep it a member there.
		 */
		sys_dnode_t *node = &thread->mem_domain_info.thread_mem_domain_node;

		if (sys_dnode_is_linked(node)) {
			sys_dlist_remove(node);
		}
		sys_dlist_append(&old_domain->thread_mem_domain_list, node);
		thread->mem_domain_info.mem_domain = old_domain;
	}

	return ret;
}

int k_mem_domain_add_thread(struct k_mem_domain *domain, k_tid_t thread)
{
	int ret = 0;
	k_spinlock_key_t key;

	key = k_spin_lock(&z_mem_domain_lock);
	if (!sys_dnode_is_linked(&thread->mem_domain_info.thread_mem_domain_node)) {
		/* The thread has exited and left its domain */
		ret = -EINVAL;
	} else if (thread->mem_domain_info.mem_domain != domain) {
		ret = move_thread_locked(domain, thread);
	}
	k_spin_unlock(&z_mem_domain_lock, key);

	return ret;
}

int k_mem_domain_remove_thread(k_tid_t thread)
{
	CHECKIF(thread == NULL) {
		return -EINVAL;
	}

	return k_mem_domain_add_thread(&k_mem_domain_default, thread);
}

int k_mem_domain_remove_all_threads(struct k_mem_domain *domain)
{
	struct k_thread *thread;
	struct k_thread *next;
	k_spinlock_key_t key;
	int ret = 0;

	CHECKIF(domain == NULL) {
		return -EINVAL;
	}

	if (domain == &k_mem_domain_default) {
		/* There is no other domain to move its members to. */
		return -EINVAL;
	}

	/* A thread being created takes this lock to join its parent's
	 * domain, so the domain is empty for good once the walk is done:
	 * a former member can only hand the default domain to a child.
	 */
	key = k_spin_lock(&z_mem_domain_lock);

	SYS_DLIST_FOR_EACH_CONTAINER_SAFE(&domain->thread_mem_domain_list, thread, next,
					  mem_domain_info.thread_mem_domain_node) {
		ret = move_thread_locked(&k_mem_domain_default, thread);
		if (ret != 0) {
			break;
		}
	}

	k_spin_unlock(&z_mem_domain_lock, key);

	return ret;
}

static void init_mem_domain_module(void)
{
	int ret;

	ARG_UNUSED(ret);

	max_partitions = arch_mem_domain_max_partitions_get();
	/*
	 * max_partitions must be less than or equal to
	 * CONFIG_MAX_DOMAIN_PARTITIONS, or would encounter array index
	 * out of bounds error.
	 */
	__ASSERT(max_partitions <= CONFIG_MAX_DOMAIN_PARTITIONS, "");

	ret = k_mem_domain_init(&k_mem_domain_default, 0, NULL);
	__ASSERT(ret == 0, "failed to init default mem domain");

#ifdef Z_LIBC_PARTITION_EXISTS
	ret = k_mem_domain_add_partition(&k_mem_domain_default,
					 &z_libc_partition);
	__ASSERT(ret == 0, "failed to add default libc mem partition");
#endif /* Z_LIBC_PARTITION_EXISTS */
}

K_KERNEL_INIT_PRE(init_mem_domain_module);

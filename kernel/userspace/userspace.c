/*
 * Copyright (c) 2017 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */


#include <zephyr/kernel.h>
#include <string.h>
#include <zephyr/sys/math_extras.h>
#include <zephyr/sys/rb.h>
#include <zephyr/sys/sys_io.h>
#include <ksched.h>
#include <zephyr/syscall.h>
#include <zephyr/internal/syscall_handler.h>
#include <zephyr/device.h>
#include <stdbool.h>
#include <zephyr/app_memory/app_memdomain.h>
#include <zephyr/sys/libc-hooks.h>
#include <zephyr/sys/mutex.h>
#include <zephyr/sys/util.h>
#include <inttypes.h>
#include <zephyr/linker/linker-defs.h>
#include <zephyr/cache.h>
#include <kernel_internal.h>

#ifdef Z_LIBC_PARTITION_EXISTS
K_APPMEM_PARTITION_DEFINE(z_libc_partition);
#endif /* Z_LIBC_PARTITION_EXISTS */

/* TODO: Find a better place to put this. Since we pull the entire
 * lib..__modules__crypto__mbedtls.a  globals into app shared memory
 * section, we can't put this in zephyr_init.c of the mbedtls module.
 */
#ifdef CONFIG_MBEDTLS
K_APPMEM_PARTITION_DEFINE(k_mbedtls_partition);
#endif /* CONFIG_MBEDTLS */

#include <zephyr/logging/log.h>
LOG_MODULE_DECLARE(os, CONFIG_KERNEL_LOG_LEVEL);

/* The originally synchronization strategy made heavy use of recursive
 * irq_locking, which ports poorly to spinlocks which are
 * non-recursive.  Rather than try to redesign as part of
 * spinlockification, this uses multiple locks to preserve the
 * original semantics exactly.  The locks are named for the data they
 * protect where possible, or just for the code that uses them where
 * not.
 */
#ifdef CONFIG_DYNAMIC_OBJECTS
static struct k_spinlock lists_lock;       /* kobj dlist */

#ifdef CONFIG_GEN_PRIV_STACKS
/* On ARM & ARC MPU & RISC-V PMP we may have two different alignment requirement
 * when dynamically allocating thread stacks, one for the privileged
 * stack and other for the user stack, so we need to account the
 * worst alignment scenario and reserve space for that.
 */
#if defined(CONFIG_ARM_MPU) || defined(CONFIG_ARC_MPU) || defined(CONFIG_RISCV_PMP)
#define STACK_ELEMENT_DATA_SIZE(size) \
	(sizeof(struct z_stack_data) + CONFIG_PRIVILEGED_STACK_SIZE + \
	Z_THREAD_STACK_OBJ_ALIGN(size) + K_THREAD_STACK_LEN(size))
#else
#define STACK_ELEMENT_DATA_SIZE(size) (sizeof(struct z_stack_data) + \
	K_THREAD_STACK_LEN(size))
#endif /* CONFIG_ARM_MPU || CONFIG_ARC_MPU || CONFIG_RISCV_PMP */
#else
#define STACK_ELEMENT_DATA_SIZE(size) K_THREAD_STACK_LEN(size)
#endif /* CONFIG_GEN_PRIV_STACKS */

#endif /* CONFIG_DYNAMIC_OBJECTS */
static struct k_spinlock obj_lock;         /* kobj struct data */

#define MAX_THREAD_BITS (CONFIG_MAX_THREAD_BYTES * BITS_PER_BYTE)

#ifdef CONFIG_DYNAMIC_OBJECTS
extern uint8_t _thread_idx_map[CONFIG_MAX_THREAD_BYTES];
#endif /* CONFIG_DYNAMIC_OBJECTS */
static void clear_perms_cb_locked(struct k_object *ko, void *ctx_ptr);

static void unref_check(struct k_object *ko, uintptr_t index, bool locked);

const char *otype_to_str(enum k_objects otype)
{
	const char *ret;
	/* -fdata-sections doesn't work right except in very recent
	 * GCC and these literal strings would appear in the binary even if
	 * otype_to_str was omitted by the linker
	 */
#ifdef CONFIG_LOG
	switch (otype) {
	/* otype-to-str.h is generated automatically during build by
	 * gen_kobject_list.py
	 */
	case K_OBJ_ANY:
		ret = "generic";
		break;
	case K_OBJ_DRIVER_ANY:
		ret = "generic driver";
		break;
#include <zephyr/otype-to-str.h>
	default:
		ret = "?";
		break;
	}
#else
	ARG_UNUSED(otype);
	ret = NULL;
#endif /* CONFIG_LOG */
	return ret;
}

/*
 * A permission index names one principal in the perms[] bitmap of every
 * kernel object. Every principal is a thread today, and a thread's index is
 * its slot in _thread_idx_map[], but the perms_*_index() primitives below
 * only deal in indexes; thread_index_get() is the one place that turns a
 * thread into one.
 */
#define PERM_INDEX_NONE (-1)

struct perm_ctx {
	int parent_id;
	int child_id;
	const void *skip;
};

#ifdef CONFIG_GEN_PRIV_STACKS
/* See write_gperf_table() in scripts/build/gen_kobject_list.py. The privilege
 * mode stacks are allocated as an array. The base of the array is
 * aligned to Z_PRIVILEGE_STACK_ALIGN, and all members must be as well.
 */
uint8_t *z_priv_stack_find(k_thread_stack_t *stack)
{
	struct k_object *obj = k_object_find(stack);

	__ASSERT(obj != NULL, "stack object not found");
	__ASSERT(obj->type == K_OBJ_THREAD_STACK_ELEMENT,
		 "bad stack object");

	return obj->data.stack_data->priv;
}
#endif /* CONFIG_GEN_PRIV_STACKS */

#ifdef CONFIG_DYNAMIC_OBJECTS

/*
 * Note that dyn_obj->data is where the kernel object resides
 * so it is the one that actually needs to be aligned.
 * Due to the need to get the fields inside struct dyn_obj
 * from kernel object pointers (i.e. from data[]), the offset
 * from data[] needs to be fixed at build time. Therefore,
 * data[] is declared with __aligned(), such that when dyn_obj
 * is allocated with alignment, data[] is also aligned.
 * Due to this requirement, data[] needs to be aligned with
 * the maximum alignment needed for all kernel objects
 * (hence the following DYN_OBJ_DATA_ALIGN).
 */
#ifdef ARCH_DYNAMIC_OBJ_K_THREAD_ALIGNMENT
#define DYN_OBJ_DATA_ALIGN_K_THREAD	(ARCH_DYNAMIC_OBJ_K_THREAD_ALIGNMENT)
#else
#define DYN_OBJ_DATA_ALIGN_K_THREAD	(sizeof(void *))
#endif /* ARCH_DYNAMIC_OBJ_K_THREAD_ALIGNMENT */

#ifdef CONFIG_SYS_THREAD_STACK_SIZE
#if defined(CONFIG_MPU_STACK_GUARD) || defined(CONFIG_PMP_STACK_GUARD)
#define DYN_OBJ_DATA_ALIGN_K_THREAD_STACK Z_THREAD_STACK_OBJ_ALIGN(CONFIG_SYS_THREAD_STACK_SIZE)
#else
#define DYN_OBJ_DATA_ALIGN_K_THREAD_STACK \
	Z_THREAD_STACK_OBJ_ALIGN(CONFIG_PRIVILEGED_STACK_SIZE)
#endif /* CONFIG_MPU_STACK_GUARD || CONFIG_PMP_STACK_GUARD */
#else
#define DYN_OBJ_DATA_ALIGN_K_THREAD_STACK \
	Z_THREAD_STACK_OBJ_ALIGN(ARCH_STACK_PTR_ALIGN)
#endif /* CONFIG_SYS_THREAD_STACK_SIZE */

#define DYN_OBJ_DATA_ALIGN		\
	MAX(DYN_OBJ_DATA_ALIGN_K_THREAD, (sizeof(void *)))

struct dyn_obj {
	struct k_object kobj;
	sys_dnode_t dobj_list;

	/* The object itself */
	void *data;
};

/* a thread or stack object is live from k_object_init() at creation until
 * halt_thread() has finished with it (K_OBJ_FLAG_HALTING): never disposed before
 */
static inline bool kobj_live(const struct k_object *ko)
{
	return ((ko->type == K_OBJ_THREAD) || (ko->type == K_OBJ_THREAD_STACK_ELEMENT)) &&
	       ((ko->flags & (K_OBJ_FLAG_INITIALIZED | K_OBJ_FLAG_HALTING)) != 0U);
}

static void kobj_free_data(struct dyn_obj *dyn);

static inline bool kobj_referenced(const struct k_object *ko)
{
	for (int i = 0; i < K_OBJ_PERM_BYTES; i++) {
		if (ko->perms[i] != 0U) {
			return true;
		}
	}

	return false;
}

extern struct k_object *z_object_gperf_find(const void *obj);
extern void z_object_gperf_wordlist_foreach(_wordlist_cb_func_t func,
					     void *context);

/*
 * Linked list of allocated kernel objects, for iteration over all allocated
 * objects (and potentially deleting them during iteration).
 */
static sys_dlist_t obj_list = SYS_DLIST_STATIC_INIT(&obj_list);

/*
 * TODO: Write some hash table code that will replace obj_list.
 */

static size_t obj_size_get(enum k_objects otype)
{
	size_t ret;

	switch (otype) {
#include <zephyr/otype-to-size.h>
	default:
		ret = sizeof(const struct device);
		break;
	}

	return ret;
}

static size_t obj_align_get(enum k_objects otype)
{
	size_t ret;

	switch (otype) {
	case K_OBJ_THREAD:
#ifdef ARCH_DYNAMIC_OBJ_K_THREAD_ALIGNMENT
		ret = ARCH_DYNAMIC_OBJ_K_THREAD_ALIGNMENT;
#else
		ret = __alignof(struct dyn_obj);
#endif /* ARCH_DYNAMIC_OBJ_K_THREAD_ALIGNMENT */
		break;
	default:
		ret = __alignof(struct dyn_obj);
		break;
	}

	return ret;
}

static struct dyn_obj *dyn_object_find_locked(const void *obj)
{
	struct dyn_obj *node;

	/* For any dynamically allocated kernel object, the object
	 * pointer is just a member of the containing struct dyn_obj,
	 * so just a little arithmetic is necessary to locate the
	 * corresponding struct rbnode
	 */
	SYS_DLIST_FOR_EACH_CONTAINER(&obj_list, node, dobj_list) {
		if (node->kobj.name == obj) {
			return node;
		}
	}

	return NULL;
}

static struct dyn_obj *dyn_object_find(const void *obj)
{
	struct dyn_obj *node;
	k_spinlock_key_t key;

	key = k_spin_lock(&lists_lock);
	node = dyn_object_find_locked(obj);
	k_spin_unlock(&lists_lock, key);

	return node;
}

#ifndef CONFIG_PROCESS
static void clear_perms_cb(struct k_object *ko, void *ctx_ptr)
{
	uintptr_t id = (uintptr_t)ctx_ptr;

	unref_check(ko, id, false);
}
#endif /* CONFIG_PROCESS */

/**
 * @internal
 *
 * @brief Allocate a new thread index for a new thread.
 *
 * This finds an unused thread index that can be assigned to a new
 * thread. If too many threads have been allocated, the kernel will
 * run out of indexes and this function will fail.
 *
 * Note that if an unused index is found, that index will be marked as
 * used after return of this function.
 *
 * @param tidx The new thread index if successful
 *
 * @return true if successful, false if failed
 **/
static bool thread_idx_alloc(uintptr_t *tidx)
{
	int i;
	int idx;
	int base;
	bool ret = false;
	k_spinlock_key_t key;

	base = 0;
	key = k_spin_lock(&lists_lock);
	for (i = 0; i < CONFIG_MAX_THREAD_BYTES; i++) {
		idx = find_lsb_set(_thread_idx_map[i]);

		if (idx != 0) {
#ifndef CONFIG_PROCESS
			struct dyn_obj *obj, *next;
#endif /* CONFIG_PROCESS */

			*tidx = base + (idx - 1);

			/* Clear the bit. We already know the array index,
			 * and the bit to be cleared.
			 */
			_thread_idx_map[i] &= ~(BIT(idx - 1));

#ifndef CONFIG_PROCESS
			/* Clear permission from all objects */

			z_object_gperf_wordlist_foreach(clear_perms_cb, (void *)*tidx);

			SYS_DLIST_FOR_EACH_CONTAINER_SAFE(&obj_list, obj, next, dobj_list) {
				clear_perms_cb(&obj->kobj, (void *)*tidx);
			}
#endif /* CONFIG_PROCESS */

			ret = true;
			break;
		}

		base += 8;
	}

	k_spin_unlock(&lists_lock, key);
	return ret;
}

/* Caller must hold lists_lock so two concurrent frees of thread indices within
 * the same byte cannot lose a bit in the non-atomic |=.
 */
static void thread_idx_map_set(uintptr_t tidx)
{
	int base = tidx / NUM_BITS(_thread_idx_map[0]);
	int offset = tidx % NUM_BITS(_thread_idx_map[0]);

	_thread_idx_map[base] |= BIT(offset);
}

/**
 * @internal
 *
 * @brief Free a thread index.
 *
 * This frees a thread index so it can be used by another
 * thread.
 *
 * @param tidx The thread index to be freed
 **/
static void thread_idx_free(uintptr_t tidx)
{
#ifndef CONFIG_PROCESS
	struct dyn_obj *obj, *next;
#endif /* CONFIG_PROCESS */

	k_spinlock_key_t key = k_spin_lock(&lists_lock);

#ifndef CONFIG_PROCESS
	z_object_gperf_wordlist_foreach(clear_perms_cb, (void *)tidx);

	SYS_DLIST_FOR_EACH_CONTAINER_SAFE(&obj_list, obj, next, dobj_list) {
		clear_perms_cb(&obj->kobj, (void *)tidx);
	}
#endif /* CONFIG_PROCESS */

	thread_idx_map_set(tidx);

	k_spin_unlock(&lists_lock, key);
}

static struct k_object *dynamic_object_create(enum k_objects otype, size_t align,
					      size_t size)
{
	struct dyn_obj *dyn;

	dyn = z_thread_aligned_alloc(align, sizeof(struct dyn_obj));
	if (dyn == NULL) {
		return NULL;
	}

	if (otype == K_OBJ_THREAD_STACK_ELEMENT) {
		size_t adjusted_size;

		if (size == 0) {
			k_free(dyn);
			return NULL;
		}

		adjusted_size = STACK_ELEMENT_DATA_SIZE(size);
		if (adjusted_size < size) {
			/* The size adjustment above overflowed, which would
			 * hand out an allocation smaller than requested.
			 */
			k_free(dyn);
			return NULL;
		}

		/* a power-of-two MPU needs the user stack aligned to its own size */
		dyn->data = z_thread_aligned_alloc(
			MAX(DYN_OBJ_DATA_ALIGN_K_THREAD_STACK, Z_THREAD_STACK_OBJ_ALIGN(size)),
			adjusted_size);
		if (dyn->data == NULL) {
			k_free(dyn);
			return NULL;
		}

#ifdef CONFIG_DYNAMIC_OBJECTS_FORCE_STACK_CACHED
		/* With kernel coherence enabled, it is possible that the stack
		 * has been allocated on uncached area. This has an implications on
		 * performance as memory access is not cached.
		 * This simply nudges the indicated stack pointer to be inside
		 * cached area such that the thread object will have its stack
		 * inside cached area.
		 */
		if (sys_cache_is_ptr_uncached(dyn->data)) {
			dyn->data = sys_cache_cached_ptr_get(dyn->data);
		}
#endif /* CONFIG_DYNAMIC_OBJECTS_FORCE_STACK_CACHED */

#ifdef CONFIG_GEN_PRIV_STACKS
		struct z_stack_data *stack_data = (struct z_stack_data *)
			((uint8_t *)dyn->data + adjusted_size - sizeof(*stack_data));
#if defined(CONFIG_ARM_MPU) || defined(CONFIG_ARC_MPU) || defined(CONFIG_RISCV_PMP)
		/* The privileged stack goes after the stack object, so that
		 * it is outside the region that user mode threads may use.
		 */
		stack_data->priv = (void *)ROUND_UP(((uint8_t *)dyn->data +
						     K_THREAD_STACK_LEN(size)),
						    Z_THREAD_STACK_OBJ_ALIGN(size));
#else
		stack_data->priv = (uint8_t *)dyn->data;
#endif /* CONFIG_ARM_MPU || CONFIG_ARC_MPU || CONFIG_RISCV_PMP */
		/* Like for static stacks, this is the size of the stack object
		 * that user mode threads may use, not of the whole allocation,
		 * which also holds the privileged stack and stack_data.
		 */
		stack_data->size = K_THREAD_STACK_LEN(size);
		dyn->kobj.data.stack_data = stack_data;
		dyn->kobj.name = dyn->data;
#else
		dyn->kobj.name = dyn->data;
		dyn->kobj.data.stack_size = adjusted_size;
#endif /* CONFIG_GEN_PRIV_STACKS */
	} else {
		size_t total_size = obj_size_get(otype) + size;

		if (total_size < size) {
			k_free(dyn);
			return NULL;
		}

		dyn->data = z_thread_aligned_alloc(align, total_size);
		if (dyn->data == NULL) {
			k_free(dyn);
			return NULL;
		}
#ifdef CONFIG_MUTEX_VALIDATE
		/* Zero-initialize so mutex->magic starts at 0.
		 * Without this, heap garbage could equal K_MUTEX_MAGIC and cause
		 * the sentinel check in k_mutex_lock/unlock to silently miss an
		 * uninitialized mutex.
		 */
		(void)memset(dyn->data, 0, obj_size_get(otype) + size);
#endif /* CONFIG_MUTEX_VALIDATE */
		dyn->kobj.name = dyn->data;
	}

	dyn->kobj.type = otype;
	dyn->kobj.flags = 0;
	(void)memset(dyn->kobj.perms, 0, K_OBJ_PERM_BYTES);

	k_spinlock_key_t key = k_spin_lock(&lists_lock);

	sys_dlist_append(&obj_list, &dyn->dobj_list);
	k_spin_unlock(&lists_lock, key);

	return &dyn->kobj;
}

struct k_object *k_object_create_dynamic_aligned(size_t align, size_t size)
{
	struct k_object *obj = dynamic_object_create(K_OBJ_ANY, align, size);

	if (obj == NULL) {
		LOG_ERR("could not allocate kernel object, out of memory");
	}

	return obj;
}

static void *z_object_alloc(enum k_objects otype, size_t size)
{
	struct k_object *zo;
	uintptr_t tidx = 0;

	if ((otype <= K_OBJ_ANY) || (otype >= K_OBJ_LAST)) {
		LOG_ERR("bad object type %d requested", otype);
		return NULL;
	}

	/* Driver objects are always static devices created at build time */
	if ((otype == K_OBJ_DRIVER_ANY) ||
	    ((otype >= K_OBJ_DRIVER_FIRST) && (otype <= K_OBJ_DRIVER_LAST))) {
		LOG_ERR("forbidden object type '%s' requested",
			otype_to_str(otype));
		return NULL;
	}

	if ((otype == K_OBJ_THREAD) || (otype == K_OBJ_THREAD_STACK_ELEMENT)) {
		/* deferred disposals of dead threads come back first */
		z_thread_graveyard_flush();
	}
	z_kobj_graveyard_flush();

	switch (otype) {
	case K_OBJ_THREAD:
		if (!thread_idx_alloc(&tidx)) {
			LOG_ERR("out of free thread indexes");
			return NULL;
		}
		break;
	/* The following are currently not allowed at all */
	case K_OBJ_NET_SOCKET:			/* Indeterminate size */
#if defined(CONFIG_ZVFS_FDTABLE)
	case K_OBJ_FILE:			/* Static fdtable slots only */
#endif
		LOG_ERR("forbidden object type '%s' requested",
			otype_to_str(otype));
		return NULL;
	default:
		/* Remainder within bounds are permitted */
		break;
	}

	zo = dynamic_object_create(otype, obj_align_get(otype), size);
	if (zo == NULL) {
		if (otype == K_OBJ_THREAD) {
			thread_idx_free(tidx);
		}
		return NULL;
	}

	if (otype == K_OBJ_THREAD) {
		zo->data.thread_id = tidx;
	}

	/* The allocating thread implicitly gets permission on kernel objects
	 * that it allocates
	 */
	k_thread_perms_set(zo, _current);

	/* Activates reference counting logic for automatic disposal when
	 * all permissions have been revoked
	 */
	zo->flags |= K_OBJ_FLAG_ALLOC;

	return zo->name;
}

void *z_impl_k_object_alloc(enum k_objects otype)
{
	return z_object_alloc(otype, 0);
}

void *z_impl_k_object_alloc_size(enum k_objects otype, size_t size)
{
	return z_object_alloc(otype, size);
}

void k_object_free(void *obj)
{
	struct dyn_obj *dyn = NULL;
	bool free_thread_idx = false;
	bool release = false;
	uintptr_t thread_idx = 0;

	/* This function is intentionally not exposed to user mode.
	 * There's currently no robust way to track that an object isn't
	 * being used by some other thread
	 */

	/* Hold lists_lock so a concurrent k_object_wordlist_foreach() on
	 * another CPU cannot save a pointer to a node that we are
	 * about to unlink and free.
	 */
	k_spinlock_key_t key = k_spin_lock(&lists_lock);

	dyn = dyn_object_find_locked(obj);

	if (dyn != NULL) {
#ifdef CONFIG_PROCESS
		if ((dyn->kobj.type == K_OBJ_PROCESS) &&
		    (((struct k_process *)obj)->state != K_PROCESS_UNUSED)) {
			/* a live or unreaped process record must not be freed;
			 * its memory is reclaimed at reap
			 */
			k_spin_unlock(&lists_lock, key);
			return;
		}
#endif /* CONFIG_PROCESS */
		k_spinlock_key_t okey = k_spin_lock(&obj_lock);
		bool live = kobj_live(&dyn->kobj);

		k_spin_unlock(&obj_lock, okey);
		if (live) {
			/* a thread may still run on it: its halt collects it */
			k_spin_unlock(&lists_lock, key);
			return;
		}
		sys_dlist_remove(&dyn->dobj_list);

		if (dyn->kobj.type == K_OBJ_THREAD) {
			free_thread_idx = true;
			thread_idx = dyn->kobj.data.thread_id;
		}
		release = (dyn->kobj.flags & K_OBJ_FLAG_OWNED) != 0U;
	}
	k_spin_unlock(&lists_lock, key);

	/* thread_idx_free() acquires lists_lock itself to serialize the
	 * non-atomic bitmap update against concurrent frees, so it must
	 * run with the lock dropped here.
	 */
	if (free_thread_idx) {
		thread_idx_free(thread_idx);
	}

	if (dyn != NULL) {
		if (release) {
			z_kobj_owner_release(&dyn->kobj, false);
		}
		kobj_free_data(dyn);
	}
	z_kobj_graveyard_flush();
}

__weak FUNC_NORETURN void arch_user_mode_restart(k_thread_entry_t user_entry, void *p1, void *p2,
						 void *p3)
{
	arch_user_mode_enter(user_entry, p1, p2, p3);
}

struct k_object *k_object_find(const void *obj)
{
	struct k_object *ret;

	ret = z_object_gperf_find(obj);

	if (ret == NULL) {
		struct dyn_obj *dyn;

		/* The cast to pointer-to-non-const violates MISRA
		 * 11.8 but is justified since we know dynamic objects
		 * were not declared with a const qualifier.
		 */
		dyn = dyn_object_find(obj);
		if (dyn != NULL) {
			ret = &dyn->kobj;
		}
	}

	return ret;
}

void k_object_wordlist_foreach(_wordlist_cb_func_t func, void *context)
{
	struct dyn_obj *obj, *next;

	z_object_gperf_wordlist_foreach(func, context);

	k_spinlock_key_t key = k_spin_lock(&lists_lock);

	SYS_DLIST_FOR_EACH_CONTAINER_SAFE(&obj_list, obj, next, dobj_list) {
		func(&obj->kobj, context);
	}
	k_spin_unlock(&lists_lock, key);
}

#ifdef CONFIG_MMU
void *z_impl_k_object_map_size(enum k_objects otype, size_t size)
{
	switch (otype) {
	case K_OBJ_THREAD_STACK_ELEMENT:
		z_thread_graveyard_flush();
		break;
	default:
		LOG_WRN_ONCE("%s() does not support object type '%s'",
			     __func__, otype_to_str(otype));
		return NULL;
	}

	struct dyn_obj *dyn;

	dyn = z_thread_aligned_alloc(obj_align_get(otype), sizeof(struct dyn_obj));
	if (dyn == NULL) {
		return NULL;
	}

	size_t adjusted_size;

	adjusted_size = ROUND_UP(STACK_ELEMENT_DATA_SIZE(size), CONFIG_MMU_PAGE_SIZE);
	/* stacks must be pinned: a demand-paging fault on a thread stack is unrecoverable */
	dyn->data = k_mem_map(adjusted_size, K_MEM_PERM_RW | K_MEM_MAP_LOCK);
	if (dyn->data == NULL) {
		k_free(dyn);
		return NULL;
	}

#ifdef CONFIG_GEN_PRIV_STACKS
	struct z_stack_data *stack_data =
		(struct z_stack_data *)((uint8_t *)dyn->data + adjusted_size - sizeof(*stack_data));
	stack_data->priv = (uint8_t *)dyn->data;
	stack_data->size = adjusted_size;
	dyn->kobj.data.stack_data = stack_data;
#if defined(CONFIG_ARM_MPU) || defined(CONFIG_ARC_MPU) || defined(CONFIG_RISCV_PMP)
	dyn->kobj.name = (void *)ROUND_UP(((uint8_t *)dyn->data + CONFIG_PRIVILEGED_STACK_SIZE),
					  Z_THREAD_STACK_OBJ_ALIGN(size));
#else
	dyn->kobj.name = dyn->data;
#endif /* CONFIG_ARM_MPU || CONFIG_ARC_MPU || CONFIG_RISCV_PMP */
#else
	dyn->kobj.name = dyn->data;
	dyn->kobj.data.stack_size = adjusted_size;
#endif /* CONFIG_GEN_PRIV_STACKS */

	dyn->kobj.type = otype;
	dyn->kobj.flags = K_OBJ_FLAG_MAP;
	(void)memset(dyn->kobj.perms, 0, K_OBJ_PERM_BYTES);

	K_SPINLOCK(&lists_lock) {
		sys_dlist_append(&obj_list, &dyn->dobj_list);
	}

	/* The creator's reference first, as in z_object_alloc(): once K_OBJ_FLAG_ALLOC
	 * is on, a permission sweep on another CPU collects an unreferenced object.
	 */
	k_thread_perms_set(&dyn->kobj, _current);
	dyn->kobj.flags |= K_OBJ_FLAG_ALLOC;

	return dyn->kobj.name;
}
#endif /* CONFIG_MMU */
#endif /* CONFIG_DYNAMIC_OBJECTS */

/* In the earlier linker-passes before we have the real generated
 * implementation of the lookup functions, we need some weak dummies.
 * Being __weak, they will be replaced by the generated implementations in
 * the later linker passes.
 */
#ifdef CONFIG_DYNAMIC_OBJECTS
Z_GENERIC_SECTION(.kobject_data.text.dummies)
__weak struct k_object *z_object_gperf_find(const void *obj)
{
	ARG_UNUSED(obj);
	return NULL;
}
Z_GENERIC_SECTION(.kobject_data.text.dummies)
__weak void z_object_gperf_wordlist_foreach(_wordlist_cb_func_t func, void *context)
{
	ARG_UNUSED(func);
	ARG_UNUSED(context);
}
#else
Z_GENERIC_SECTION(.kobject_data.text.dummies)
__weak struct k_object *k_object_find(const void *obj)
{
	return NULL;
}
Z_GENERIC_SECTION(.kobject_data.text.dummies)
__weak void k_object_wordlist_foreach(_wordlist_cb_func_t func, void *context)
{
}
#endif

/* Permission index of a thread, or PERM_INDEX_NONE for a thread that is not
 * a kernel object (declared on a stack or in supervisor-only memory).
 */
static int thread_index_get(struct k_thread *thread)
{
#ifdef CONFIG_PROCESS
	struct k_process *proc = thread->process;

	if ((proc == NULL) || (proc->perm_index < 0)) {
		return PERM_INDEX_NONE;
	}

	return proc->perm_index;
#else
	struct k_object *ko;

	ko = k_object_find(thread);

	if (ko == NULL) {
		return PERM_INDEX_NONE;
	}

	return ko->data.thread_id;
#endif /* CONFIG_PROCESS */
}

#ifdef CONFIG_PROCESS
static uint8_t process_idx_map[CONFIG_MAX_PROCESS_BYTES];

int16_t z_process_perm_index_alloc(void)
{
	for (int i = 0; i < CONFIG_MAX_PROCESS_BYTES; i++) {
		int bit = find_lsb_set((uint8_t)~process_idx_map[i]);

		if (bit != 0) {
			process_idx_map[i] |= BIT(bit - 1);
			return (int16_t)((i * BITS_PER_BYTE) + (bit - 1));
		}
	}

	return -1;
}

void z_process_perm_index_free(int16_t index)
{
	if (index >= 0) {
		process_idx_map[index / BITS_PER_BYTE] &=
			(uint8_t)~BIT((unsigned int)index % BITS_PER_BYTE);
	}
}

static void perms_all_clear_index(int index);

void z_process_perms_all_clear(struct k_process *proc)
{
	perms_all_clear_index(proc->perm_index);
}

struct perm_inherit_ctx {
	int parent_index;
	int child_index;
};

static void perm_inherit_cb(struct k_object *ko, void *ctx_ptr)
{
	struct perm_inherit_ctx *ctx = ctx_ptr;

	if (sys_bitfield_test_bit((mem_addr_t)&ko->perms, ctx->parent_index)) {
		sys_bitfield_set_bit((mem_addr_t)&ko->perms, ctx->child_index);
	}
}

void z_process_perms_inherit(struct k_process *parent, struct k_process *child)
{
	struct perm_inherit_ctx ctx = {
		.parent_index = parent->perm_index,
		.child_index = child->perm_index,
	};

	if ((ctx.parent_index >= 0) && (ctx.child_index >= 0)) {
		k_object_wordlist_foreach(perm_inherit_cb, &ctx);
	}
}
#endif /* CONFIG_PROCESS */

/* the pool that drew an OWNED object releases its bookkeeping before the object goes */
__weak void z_kobj_owner_release(struct k_object *ko, bool sched_locked)
{
	ARG_UNUSED(ko);
	ARG_UNUSED(sched_locked);
}

#ifdef CONFIG_DYNAMIC_OBJECTS
/* free what the allocator created, by origin: heap block or anonymous mapping */
static void kobj_free_data(struct dyn_obj *dyn)
{
#ifdef CONFIG_OBJ_CORE
	if (dyn->kobj.type != K_OBJ_THREAD_STACK_ELEMENT) {
		k_obj_core_evict_range(dyn->kobj.name, obj_size_get(dyn->kobj.type));
	}
#endif /* CONFIG_OBJ_CORE */
#ifdef CONFIG_DYNAMIC_OBJECTS_FORCE_STACK_CACHED
	/* We may have nudged the pointer to point to the cached area
	 * in dynamic_object_create() when we first created the thread
	 * stack object. So we need to restore the uncached one before
	 * freeing it.
	 */
	if (dyn->kobj.type == K_OBJ_THREAD_STACK_ELEMENT) {
		uint8_t *stack;

		if (sys_cache_is_ptr_cached(dyn->data)) {
			stack = sys_cache_uncached_ptr_get(dyn->data);
		} else {
			stack = dyn->data;
		}

		k_free(stack);
		k_free(dyn);
		return;
	}
#endif /* CONFIG_DYNAMIC_OBJECTS_FORCE_STACK_CACHED */
#ifdef CONFIG_MMU
	if ((dyn->kobj.flags & K_OBJ_FLAG_MAP) != 0) {
		/* the data is a k_object_map_size() anonymous mapping, not heap */
		size_t unmap_size;

#ifdef CONFIG_GEN_PRIV_STACKS
		unmap_size = dyn->kobj.data.stack_data->size;
#else
		unmap_size = dyn->kobj.data.stack_size;
#endif /* CONFIG_GEN_PRIV_STACKS */
		k_mem_unmap(dyn->data, unmap_size);
		k_free(dyn);
		return;
	}
#endif /* CONFIG_MMU */
	k_free(dyn->data);
	k_free(dyn);
}

/* Caller holds obj_lock (and lists_lock when ko may be dynamic). An object that is
 * not live and has no references is collected: its type cleanup runs here, a
 * dynamic one is unlinked and its record returned for the caller to free once the
 * locks are dropped, and *release says whether its pool must be told first.
 */
static struct dyn_obj *kobj_collect_locked(struct k_object *ko, bool sched_locked,
					   bool *release)
{
	*release = false;

	if (kobj_live(ko) || kobj_referenced(ko)) {
		return NULL;
	}

	*release = (ko->flags & K_OBJ_FLAG_OWNED) != 0U;

	if ((ko->flags & K_OBJ_FLAG_ALLOC) == 0U) {
		/* static: nothing to free, the owner (if any) takes the slot back unbound */
		if ((ko->flags & K_OBJ_FLAG_BOUND) != 0U) {
			ko->flags &= ~K_OBJ_FLAG_BOUND;
		}
		return NULL;
	}

	/* This object has no more references. Some objects may have
	 * dynamically allocated resources, require cleanup, or need to be
	 * marked as uninitialized when all references are gone. What
	 * specifically needs to happen depends on the object type.
	 */
	switch (ko->type) {
	case K_OBJ_MSGQ:
		/* Objects from k_object_alloc() are not zeroed: a queue that
		 * was never initialized would have stale heap contents taken
		 * for its flags and buffer, so only clean up initialized ones.
		 */
		if ((ko->flags & K_OBJ_FLAG_INITIALIZED) != 0U) {
			(void)z_msgq_cleanup((struct k_msgq *)ko->name, sched_locked);
		}
		break;
	case K_OBJ_STACK:
		/* Same as K_OBJ_MSGQ */
		if ((ko->flags & K_OBJ_FLAG_INITIALIZED) != 0U) {
			(void)z_stack_cleanup((struct k_stack *)ko->name, sched_locked);
		}
		break;
	case K_OBJ_THREAD:
		/* thread_idx_free() cannot be used here: it takes lists_lock,
		 * which the caller already holds, and its perm clearing would
		 * re-enter this function. Only the bitmap update is needed;
		 * thread_idx_alloc() clears the perms of the index it hands
		 * out.
		 */
		thread_idx_map_set(ko->data.thread_id);
		break;
	case K_OBJ_TIMER:
		/* k_timer_cleanup() does not check whether the timer has
		 * been initialized; calling it on an uninitialized timer
		 * would read garbage from an uninitialized dnode. Guard
		 * explicitly here.
		 */
		if ((ko->flags & K_OBJ_FLAG_INITIALIZED) != 0U) {
			(void)z_timer_cleanup((struct k_timer *)ko->name, sched_locked);
		}
		break;
	default:
		/* Nothing to do */
		break;
	}

	void *vko = ko;
	struct dyn_obj *dyn = CONTAINER_OF(vko, struct dyn_obj, kobj);

	__ASSERT(IS_PTR_ALIGNED(dyn, struct dyn_obj), "unaligned z_object");

	sys_dlist_remove(&dyn->dobj_list);

	return dyn;
}
#endif /* CONFIG_DYNAMIC_OBJECTS */

#define KOBJ_UNREF_ALL  (-1)
#define KOBJ_UNREF_NONE (-2)

#ifdef CONFIG_DYNAMIC_OBJECTS
/*
 * Collected dynamic objects wait here for a lock-free context: the pool hook
 * and the heap reach the scheduler lock, which may already be held, or held by
 * another CPU that in turn waits for lists_lock (halt_thread() takes it).
 * Protected by obj_lock; the record reuses its obj_list node.
 */
static sys_dlist_t kobj_graveyard = SYS_DLIST_STATIC_INIT(&kobj_graveyard);
#endif /* CONFIG_DYNAMIC_OBJECTS */

/* Drop one reference (index), every reference (KOBJ_UNREF_ALL) or none
 * (KOBJ_UNREF_NONE: a collection pass), and collect the object when that leaves
 * it unreferenced and not live. Caller holds lists_lock whenever ko may be a
 * dynamic object. Nothing is freed here.
 */
static void kobj_unref(struct k_object *ko, int index, bool sched_locked)
{
	k_spinlock_key_t key = k_spin_lock(&obj_lock);

	if (index == KOBJ_UNREF_ALL) {
		(void)memset(ko->perms, 0, K_OBJ_PERM_BYTES);
	} else if (index >= 0) {
		sys_bitfield_clear_bit((mem_addr_t)&ko->perms, index);
	}

#ifdef CONFIG_DYNAMIC_OBJECTS
	bool release;
	struct dyn_obj *dyn = kobj_collect_locked(ko, sched_locked, &release);

	if (dyn != NULL) {
		sys_dlist_append(&kobj_graveyard, &dyn->dobj_list);
	}
	k_spin_unlock(&obj_lock, key);

	if (release && (dyn == NULL)) {
		/* a static pool entry: its owner only flips a bitmap bit */
		z_kobj_owner_release(ko, sched_locked);
	}
#else
	k_spin_unlock(&obj_lock, key);
#endif /* CONFIG_DYNAMIC_OBJECTS */
}

/* release and free every collected dynamic object; no lock may be held */
void z_kobj_graveyard_flush(void)
{
#ifdef CONFIG_DYNAMIC_OBJECTS
	while (true) {
		struct dyn_obj *dyn = NULL;
		k_spinlock_key_t key = k_spin_lock(&obj_lock);
		sys_dnode_t *node = sys_dlist_get(&kobj_graveyard);

		if (node != NULL) {
			dyn = CONTAINER_OF(node, struct dyn_obj, dobj_list);
		}
		k_spin_unlock(&obj_lock, key);
		if (dyn == NULL) {
			break;
		}
		if ((dyn->kobj.flags & K_OBJ_FLAG_OWNED) != 0U) {
			z_kobj_owner_release(&dyn->kobj, false);
		}
		kobj_free_data(dyn);
	}
#endif /* CONFIG_DYNAMIC_OBJECTS */
}

static void unref_check(struct k_object *ko, uintptr_t index, bool sched_locked)
{
	kobj_unref(ko, (int)index, sched_locked);
}

static struct k_object *kobj_find_for_thread(const void *obj)
{
	return (obj != NULL) ? k_object_find(obj) : NULL;
}

void z_kobj_halt_begin(const void *obj)
{
	struct k_object *ko = kobj_find_for_thread(obj);

	if (ko == NULL) {
		return;
	}

	k_spinlock_key_t key = k_spin_lock(&obj_lock);

	ko->flags = (ko->flags & ~K_OBJ_FLAG_INITIALIZED) | K_OBJ_FLAG_HALTING;
	k_spin_unlock(&obj_lock, key);
}

/* the thread no longer runs on the object; nothing is collected here */
void z_kobj_halt_clear(const void *obj)
{
	struct k_object *ko = kobj_find_for_thread(obj);

	if (ko == NULL) {
		return;
	}

	k_spinlock_key_t key = k_spin_lock(&obj_lock);

	ko->flags &= ~K_OBJ_FLAG_HALTING;
	k_spin_unlock(&obj_lock, key);
}

/* the dynamic-object list lock, when there is a dynamic-object list */
static inline k_spinlock_key_t kobj_lists_lock(void)
{
#ifdef CONFIG_DYNAMIC_OBJECTS
	return k_spin_lock(&lists_lock);
#else
	return (k_spinlock_key_t){0};
#endif /* CONFIG_DYNAMIC_OBJECTS */
}

static inline void kobj_lists_unlock(k_spinlock_key_t key)
{
#ifdef CONFIG_DYNAMIC_OBJECTS
	k_spin_unlock(&lists_lock, key);
#else
	ARG_UNUSED(key);
#endif /* CONFIG_DYNAMIC_OBJECTS */
}

/* collect the object if nothing references it and it is no longer live */
void z_kobj_collect(const void *obj, bool sched_locked)
{
	struct k_object *ko = kobj_find_for_thread(obj);

	if (ko == NULL) {
		return;
	}

	k_spinlock_key_t key = kobj_lists_lock();

	kobj_unref(ko, KOBJ_UNREF_NONE, sched_locked);
	kobj_lists_unlock(key);
	if (!sched_locked) {
		z_kobj_graveyard_flush();
	}
}

/* the thread no longer runs on the object: collect it if nothing references it */
void z_kobj_halt_end(const void *obj, bool sched_locked)
{
	z_kobj_halt_clear(obj);
	z_kobj_collect(obj, sched_locked);
}

void z_kobj_bind_stack(const void *stack)
{
	struct k_object *ko = kobj_find_for_thread(stack);

	if (ko == NULL) {
		return;
	}

	k_spinlock_key_t key = k_spin_lock(&obj_lock);

	ko->flags |= K_OBJ_FLAG_BOUND;
	k_spin_unlock(&obj_lock, key);
}

/* an object whose lifetime the collector owns: dynamic, or drawn from a pool */
static inline bool kobj_collectable(const struct k_object *ko)
{
	return (ko->flags & (K_OBJ_FLAG_ALLOC | K_OBJ_FLAG_OWNED)) != 0U;
}

/* A reap (join, detached death, process reap) ends every reference to the thread
 * object, and to its stack when the stack is bound to it. An application's static
 * object keeps its grants: it outlives the thread and is reused.
 */
void z_kobj_reap(struct k_thread *thread, bool sched_locked)
{
	struct k_object *sko = kobj_find_for_thread(thread->stack_obj);
	struct k_object *ko = kobj_find_for_thread(thread);
	k_spinlock_key_t key = kobj_lists_lock();

	if ((sko != NULL) && ((sko->flags & K_OBJ_FLAG_BOUND) != 0U) && kobj_collectable(sko)) {
		kobj_unref(sko, KOBJ_UNREF_ALL, sched_locked);
	}
	if ((ko != NULL) && kobj_collectable(ko)) {
		kobj_unref(ko, KOBJ_UNREF_ALL, sched_locked);
	}
	kobj_lists_unlock(key);
	if (!sched_locked) {
		z_kobj_graveyard_flush();
	}
}

static void wordlist_cb(struct k_object *ko, void *ctx_ptr)
{
	struct perm_ctx *ctx = (struct perm_ctx *)ctx_ptr;

	if (sys_bitfield_test_bit((mem_addr_t)&ko->perms, ctx->parent_id) &&
	    (ko->name != ctx->skip)) {
		sys_bitfield_set_bit((mem_addr_t)&ko->perms, ctx->child_id);
	}
}

/* Give child_id every permission parent_id holds, except on the object at
 * skip (a thread must not hand out access to itself).
 */
static void perms_inherit_index(int parent_id, int child_id, const void *skip)
{
	struct perm_ctx ctx = {
		.parent_id = parent_id,
		.child_id = child_id,
		.skip = skip,
	};

	if ((parent_id != PERM_INDEX_NONE) && (child_id != PERM_INDEX_NONE)) {
		k_object_wordlist_foreach(wordlist_cb, &ctx);
	}
}

static void perms_set_index(struct k_object *ko, int index)
{
	if (index != PERM_INDEX_NONE) {
		sys_bitfield_set_bit((mem_addr_t)&ko->perms, index);
	}
}

static void perms_clear_index(struct k_object *ko, int index)
{
	if (index != PERM_INDEX_NONE) {
		sys_bitfield_clear_bit((mem_addr_t)&ko->perms, index);
		/* unref_check() requires lists_lock so its dlist remove is
		 * SMP-safe.
		 */
#ifdef CONFIG_DYNAMIC_OBJECTS
		k_spinlock_key_t key = k_spin_lock(&lists_lock);

		unref_check(ko, index, false);
		k_spin_unlock(&lists_lock, key);
		z_kobj_graveyard_flush();
#else
		unref_check(ko, index, false);
#endif /* CONFIG_DYNAMIC_OBJECTS */
	}
}

static void clear_perms_cb_locked(struct k_object *ko, void *ctx_ptr)
{
	uintptr_t id = (uintptr_t)ctx_ptr;

	unref_check(ko, id, true);
}

/* Drop index from every object's bitmap. Only used while the scheduler's
 * spinlock is held, which the lower layers must know so that they do not
 * try to reacquire it (leading to deadlock).
 */
static void perms_all_clear_index(int index)
{
	if (index != PERM_INDEX_NONE) {
		k_object_wordlist_foreach(clear_perms_cb_locked, (void *)(uintptr_t)index);
	}
}

static int perms_test_index(struct k_object *ko, int index)
{
	if ((ko->flags & K_OBJ_FLAG_PUBLIC) != 0U) {
		return 1;
	}

	if (index != PERM_INDEX_NONE) {
		return sys_bitfield_test_bit((mem_addr_t)&ko->perms, index);
	}
	return 0;
}

void k_thread_perms_inherit(struct k_thread *parent, struct k_thread *child)
{
	perms_inherit_index(thread_index_get(parent), thread_index_get(child), parent);
}

void k_thread_perms_set(struct k_object *ko, struct k_thread *thread)
{
	perms_set_index(ko, thread_index_get(thread));
}

void k_thread_perms_clear(struct k_object *ko, struct k_thread *thread)
{
	perms_clear_index(ko, thread_index_get(thread));
}

/*
 * The only place where this routine is presently used in the Zephyr tree
 * is in halt_thread() when a thread is being aborted and the scheduler's
 * spinlock is held.
 */
void k_thread_perms_all_clear(struct k_thread *thread)
{
#ifdef CONFIG_PROCESS
	/* permissions belong to the process and are swept at reap */
	ARG_UNUSED(thread);
#else
	perms_all_clear_index(thread_index_get(thread));
#endif /* CONFIG_PROCESS */
}

static int thread_perms_test(struct k_object *ko)
{
	return perms_test_index(ko, thread_index_get(_current));
}

static void dump_permission_error(struct k_object *ko)
{
	int index = thread_index_get(_current);
	LOG_ERR("thread %p (%d) does not have permission on %s %p",
		_current, index,
		otype_to_str(ko->type), ko->name);
	LOG_HEXDUMP_ERR(ko->perms, sizeof(ko->perms), "permission bitmap");
}

void k_object_dump_error(int retval, const void *obj, struct k_object *ko,
			enum k_objects otype)
{
	switch (retval) {
	case -EBADF:
		LOG_ERR("%p is not a valid %s", obj, otype_to_str(otype));
		if (ko == NULL) {
			LOG_ERR("address is not a known kernel object");
		} else {
			LOG_ERR("address is actually a %s",
				otype_to_str(ko->type));
		}
		break;
	case -EPERM:
		dump_permission_error(ko);
		break;
	case -EINVAL:
		LOG_ERR("%p used before initialization", obj);
		break;
	case -EADDRINUSE:
		LOG_ERR("%p %s in use", obj, otype_to_str(otype));
		break;
	default:
		/* Not handled error */
		break;
	}
}

void z_impl_k_object_access_grant(const void *object, struct k_thread *thread)
{
	struct k_object *ko = k_object_find(object);

	if (ko != NULL) {
		k_thread_perms_set(ko, thread);
	}
}

void k_object_access_revoke(const void *object, struct k_thread *thread)
{
	struct k_object *ko = k_object_find(object);

	if (ko != NULL) {
		k_thread_perms_clear(ko, thread);
	}
}

void k_object_access_revoke_others(const void *object)
{
	struct k_object *ko = k_object_find(object);

	if (ko != NULL) {
		(void)memset(ko->perms, 0, sizeof(ko->perms));
		k_thread_perms_set(ko, _current);
		ko->flags &= ~K_OBJ_FLAG_PUBLIC;
	}
}

void z_impl_k_object_release(const void *object)
{
	k_object_access_revoke(object, _current);
}

void k_object_access_all_grant(const void *object)
{
	struct k_object *ko = k_object_find(object);

	if (ko != NULL) {
		ko->flags |= K_OBJ_FLAG_PUBLIC;
	}
}

int k_object_validate(struct k_object *ko, enum k_objects otype,
		       enum _obj_init_check init)
{
	if (unlikely(ko == NULL)) {
		return -EBADF;
	}

	if (unlikely((otype != K_OBJ_ANY) && (otype != ko->type))) {
		if ((otype != K_OBJ_DRIVER_ANY) ||
		    (ko->type < K_OBJ_DRIVER_FIRST) ||
		    (ko->type > K_OBJ_DRIVER_LAST)) {
			return -EBADF;
		}
	}

	/* Manipulation of any kernel objects by a user thread requires that
	 * thread be granted access first, even for uninitialized objects
	 */
	if (unlikely(thread_perms_test(ko) == 0)) {
		return -EPERM;
	}

	/* Initialization state checks. _OBJ_INIT_ANY, we don't care */
	if (likely(init == _OBJ_INIT_TRUE)) {
		/* Object MUST be initialized */
		if (unlikely((ko->flags & K_OBJ_FLAG_INITIALIZED) == 0U)) {
			return -EINVAL;
		}
	} else if (init == _OBJ_INIT_FALSE) { /* _OBJ_INIT_FALSE case */
		/* Object MUST NOT be initialized */
		if (unlikely((ko->flags & K_OBJ_FLAG_INITIALIZED) != 0U)) {
			return -EADDRINUSE;
		}
	} else {
		/* _OBJ_INIT_ANY */
	}

	return 0;
}

int z_impl_k_object_access_check(const void *object)
{
	return k_object_validate(k_object_find(object), K_OBJ_ANY, _OBJ_INIT_ANY);
}

void k_object_init(const void *obj)
{
	struct k_object *ko;

	/* By the time we get here, if the caller was from userspace, all the
	 * necessary checks have been done in k_object_validate(), which takes
	 * place before the object is initialized.
	 *
	 * This function runs after the object has been initialized and
	 * finalizes it
	 */

	ko = k_object_find(obj);
	if (ko == NULL) {
		/* Supervisor threads can ignore rules about kernel objects
		 * and may declare them on stacks, etc. Such objects will never
		 * be usable from userspace, but we shouldn't explode.
		 */
		return;
	}

	/* Allows non-initialization system calls to be made on this object */
	ko->flags |= K_OBJ_FLAG_INITIALIZED;
}

void k_object_recycle(const void *obj)
{
	struct k_object *ko = k_object_find(obj);

	if (ko != NULL) {
		(void)memset(ko->perms, 0, sizeof(ko->perms));
		k_thread_perms_set(ko, _current);
		ko->flags |= K_OBJ_FLAG_INITIALIZED;
	}
}

void k_object_uninit(const void *obj)
{
	struct k_object *ko;

	/* See comments in k_object_init() */
	ko = k_object_find(obj);
	if (ko == NULL) {
		return;
	}

	ko->flags &= ~K_OBJ_FLAG_INITIALIZED;
}

/*
 * Copy to/from helper functions used in syscall handlers
 */
void *k_usermode_alloc_from_copy(const void *src, size_t size)
{
	void *dst = NULL;

	/* Does the caller in user mode have access to read this memory? */
	if (K_SYSCALL_MEMORY_READ(src, size)) {
		goto out_err;
	}

	dst = z_thread_malloc(size);
	if (dst == NULL) {
		LOG_ERR("out of thread resource pool memory (%zu)", size);
		goto out_err;
	}

	(void)memcpy(dst, src, size);
out_err:
	return dst;
}

static int user_copy(void *dst, const void *src, size_t size, bool to_user)
{
	int ret = EFAULT;

	/* Does the caller in user mode have access to this memory? */
	if (to_user ? K_SYSCALL_MEMORY_WRITE(dst, size) :
			K_SYSCALL_MEMORY_READ(src, size)) {
		goto out_err;
	}

	(void)memcpy(dst, src, size);
	ret = 0;
out_err:
	return ret;
}

int k_usermode_from_copy(void *dst, const void *src, size_t size)
{
	return user_copy(dst, src, size, false);
}

int k_usermode_to_copy(void *dst, const void *src, size_t size)
{
	return user_copy(dst, src, size, true);
}

char *k_usermode_string_alloc_copy(const char *src, size_t maxlen)
{
	size_t actual_len;
	int err;
	char *ret = NULL;

	actual_len = k_usermode_string_nlen(src, maxlen, &err);
	if (err != 0) {
		goto out;
	}
	if (actual_len == maxlen) {
		/* Not NULL terminated */
		LOG_ERR("string too long %p (%zu)", src, actual_len);
		goto out;
	}
	if (size_add_overflow(actual_len, 1, &actual_len)) {
		LOG_ERR("overflow");
		goto out;
	}

	ret = k_usermode_alloc_from_copy(src, actual_len);

	/* Someone may have modified the source string during the above
	 * checks. Ensure what we actually copied is still terminated
	 * properly.
	 */
	if (ret != NULL) {
		ret[actual_len - 1U] = '\0';
	}
out:
	return ret;
}

int k_usermode_string_copy(char *dst, const char *src, size_t maxlen)
{
	size_t actual_len;
	int ret, err;

	actual_len = k_usermode_string_nlen(src, maxlen, &err);
	if (err != 0) {
		ret = EFAULT;
		goto out;
	}
	if (actual_len == maxlen) {
		/* Not NULL terminated */
		LOG_ERR("string too long %p (%zu)", src, actual_len);
		ret = EINVAL;
		goto out;
	}
	if (size_add_overflow(actual_len, 1, &actual_len)) {
		LOG_ERR("overflow");
		ret = EINVAL;
		goto out;
	}

	ret = k_usermode_from_copy(dst, src, actual_len);

	/* See comment above in k_usermode_string_alloc_copy() */
	dst[actual_len - 1] = '\0';
out:
	return ret;
}

/*
 * Application memory region initialization
 */

extern char __app_shmem_regions_start[];
extern char __app_shmem_regions_end[];

static void app_shmem_bss_zero(void)
{
	struct z_app_region *region, *end;


	end = (struct z_app_region *)&__app_shmem_regions_end[0];
	region = (struct z_app_region *)&__app_shmem_regions_start[0];

	for ( ; region < end; region++) {
		(void)memset(region->bss_start, 0, region->bss_size);
	}
}

K_KERNEL_INIT_PRE(app_shmem_bss_zero);

/*
 * Default handlers if otherwise unimplemented
 */

static uintptr_t handler_bad_syscall(uintptr_t bad_id, uintptr_t arg2,
				     uintptr_t arg3, uintptr_t arg4,
				     uintptr_t arg5, uintptr_t arg6,
				     void *ssf)
{
	ARG_UNUSED(arg2);
	ARG_UNUSED(arg3);
	ARG_UNUSED(arg4);
	ARG_UNUSED(arg5);
	ARG_UNUSED(arg6);

	LOG_ERR("Bad system call id %" PRIuPTR " invoked", bad_id);
	arch_syscall_oops(ssf);
	CODE_UNREACHABLE; /* LCOV_EXCL_LINE */
}

static uintptr_t handler_no_syscall(uintptr_t arg1, uintptr_t arg2,
				    uintptr_t arg3, uintptr_t arg4,
				    uintptr_t arg5, uintptr_t arg6, void *ssf)
{
	ARG_UNUSED(arg1);
	ARG_UNUSED(arg2);
	ARG_UNUSED(arg3);
	ARG_UNUSED(arg4);
	ARG_UNUSED(arg5);
	ARG_UNUSED(arg6);

	LOG_ERR("Unimplemented system call");
	arch_syscall_oops(ssf);
	CODE_UNREACHABLE; /* LCOV_EXCL_LINE */
}

#include <zephyr/syscall_dispatch.c>

/*
 * Copyright (c) 2010-2014 Wind River Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Kernel thread support
 *
 * This module provides general purpose thread support.
 */

#include <zephyr/kernel.h>
#include <zephyr/sys/thread.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/math_extras.h>
#include <zephyr/sys/clock.h>
#include <ksched.h>
#include <kthread.h>
#include <wait_q.h>
#include <timeout_q.h>
#include <zephyr/internal/syscall_handler.h>
#include <kernel_internal.h>
#include <ksmp.h>
#include <kuser.h>
#include <kswap.h>
#include <zephyr/init.h>
#include <zephyr/tracing/tracing.h>
#include <string.h>
#include <stdbool.h>
#include <zephyr/sys/check.h>
#include <zephyr/random/random.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/logging/log.h>
#include <zephyr/llext/symbol.h>
#include <zephyr/sys/iterable_sections.h>
#include <zephyr/sys/minmax.h>

#include <usage.h>

LOG_MODULE_DECLARE(os, CONFIG_KERNEL_LOG_LEVEL);

#ifdef CONFIG_OBJ_CORE_THREAD
#ifdef CONFIG_OBJ_CORE_STATS_THREAD
static struct k_obj_core_stats_desc  thread_stats_desc = {
	.raw_size = sizeof(struct k_cycle_stats),
	.query_size = sizeof(struct k_thread_runtime_stats),
	.raw   = z_thread_stats_raw,
	.query = z_thread_stats_query,
	.reset = z_thread_stats_reset,
	.disable = z_thread_stats_disable,
	.enable  = z_thread_stats_enable,
};
#endif /* CONFIG_OBJ_CORE_STATS_THREAD */

/* Threads have no statically defined instances to walk; each thread links its
 * own object core as it is created (see z_setup_new_thread()). Register the
 * type only.
 */
#ifdef CONFIG_OBJ_CORE_STATS_THREAD
K_OBJ_TYPE_DEFINE_TYPE_ONLY(obj_type_thread, k_thread, K_OBJ_TYPE_THREAD_ID,
			    &thread_stats_desc);
#else
K_OBJ_TYPE_DEFINE_TYPE_ONLY(obj_type_thread, k_thread, K_OBJ_TYPE_THREAD_ID,
			    NULL);
#endif /* CONFIG_OBJ_CORE_STATS_THREAD */
#endif /* CONFIG_OBJ_CORE_THREAD */


#define _FOREACH_STATIC_THREAD(thread_data)              \
	STRUCT_SECTION_FOREACH(_static_thread_data, thread_data)

bool k_is_in_isr(void)
{
	return arch_is_in_isr();
}
EXPORT_SYMBOL(k_is_in_isr);

#ifdef CONFIG_THREAD_CUSTOM_DATA
void z_impl_k_thread_custom_data_set(void *value)
{
	_current->custom_data = value;
}

#ifdef CONFIG_USERSPACE
static inline void z_vrfy_k_thread_custom_data_set(void *data)
{
	z_impl_k_thread_custom_data_set(data);
}
#include <zephyr/syscalls/k_thread_custom_data_set_mrsh.c>
#endif /* CONFIG_USERSPACE */

void *z_impl_k_thread_custom_data_get(void)
{
	return _current->custom_data;
}

#ifdef CONFIG_USERSPACE
static inline void *z_vrfy_k_thread_custom_data_get(void)
{
	return z_impl_k_thread_custom_data_get();
}
#include <zephyr/syscalls/k_thread_custom_data_get_mrsh.c>

#endif /* CONFIG_USERSPACE */
#endif /* CONFIG_THREAD_CUSTOM_DATA */

int z_impl_k_is_preempt_thread(void)
{
	return !arch_is_in_isr() && thread_is_preemptible(_current);
}

#ifdef CONFIG_USERSPACE
static inline int z_vrfy_k_is_preempt_thread(void)
{
	return z_impl_k_is_preempt_thread();
}
#include <zephyr/syscalls/k_is_preempt_thread_mrsh.c>
#endif /* CONFIG_USERSPACE */

int z_impl_k_thread_priority_get(k_tid_t thread)
{
	return thread->base.prio;
}

#ifdef CONFIG_USERSPACE
static inline int z_vrfy_k_thread_priority_get(k_tid_t thread)
{
	K_OOPS(K_SYSCALL_OBJ(thread, K_OBJ_THREAD));
	return z_impl_k_thread_priority_get(thread);
}
#include <zephyr/syscalls/k_thread_priority_get_mrsh.c>
#endif /* CONFIG_USERSPACE */

#ifdef CONFIG_THREAD_NAME
static void set_thread_name(struct k_thread *thread, const char *str)
{
	if (str != NULL) {
		strncpy(thread->name, str, CONFIG_THREAD_MAX_NAME_LEN - 1);
		/* Ensure NULL termination, truncate if longer */
		thread->name[CONFIG_THREAD_MAX_NAME_LEN - 1] = '\0';
#ifdef CONFIG_ARCH_HAS_THREAD_NAME_HOOK
		arch_thread_name_set(thread, str);
#endif /* CONFIG_ARCH_HAS_THREAD_NAME_HOOK */
	} else {
		thread->name[0] = '\0';
	}
}
#endif /* CONFIG_THREAD_NAME */

int z_impl_k_thread_name_set(k_tid_t thread, const char *str)
{
#ifdef CONFIG_THREAD_NAME
	if (thread == NULL) {
		thread = _current;
	}

	set_thread_name(thread, str);

	SYS_PORT_TRACING_OBJ_FUNC(k_thread, name_set, thread, 0);

	return 0;
#else
	ARG_UNUSED(thread);
	ARG_UNUSED(str);

	SYS_PORT_TRACING_OBJ_FUNC(k_thread, name_set, thread, -ENOSYS);

	return -ENOSYS;
#endif /* CONFIG_THREAD_NAME */
}

#ifdef CONFIG_USERSPACE
static inline int z_vrfy_k_thread_name_set(k_tid_t thread, const char *str)
{
#ifdef CONFIG_THREAD_NAME
	char name[CONFIG_THREAD_MAX_NAME_LEN];

	if (thread != NULL) {
		if (K_SYSCALL_OBJ(thread, K_OBJ_THREAD) != 0) {
			return -EINVAL;
		}
	}

	/* In theory we could copy directly into thread->name, but
	 * the current z_vrfy / z_impl split does not provide a
	 * means of doing so.
	 */
	if (k_usermode_string_copy(name, str, sizeof(name)) != 0) {
		return -EFAULT;
	}

	return z_impl_k_thread_name_set(thread, name);
#else
	return -ENOSYS;
#endif /* CONFIG_THREAD_NAME */
}
#include <zephyr/syscalls/k_thread_name_set_mrsh.c>
#endif /* CONFIG_USERSPACE */

const char *k_thread_name_get(k_tid_t thread)
{
#ifdef CONFIG_THREAD_NAME
	return (const char *)thread->name;
#else
	ARG_UNUSED(thread);
	return NULL;
#endif /* CONFIG_THREAD_NAME */
}

int z_impl_k_thread_name_copy(k_tid_t thread, char *buf, size_t size)
{
#ifdef CONFIG_THREAD_NAME
	strncpy(buf, thread->name, size);
	return 0;
#else
	ARG_UNUSED(thread);
	ARG_UNUSED(buf);
	ARG_UNUSED(size);
	return -ENOSYS;
#endif /* CONFIG_THREAD_NAME */
}

static size_t copy_bytes(char *dest, size_t dest_size, const char *src, size_t src_size)
{
	size_t  bytes_to_copy;

	bytes_to_copy = min(dest_size, src_size);
	memcpy(dest, src, bytes_to_copy);

	return bytes_to_copy;
}

const char *k_thread_state_str(k_tid_t thread_id, char *buf, size_t buf_size)
{
	size_t      off = 0;
	uint8_t     bit;
	uint8_t     thread_state = thread_id->base.thread_state;
#define SS_ENT(s) { Z_STATE_STR_##s, _THREAD_##s, sizeof(Z_STATE_STR_##s) - 1 }
	static const struct {
		const char *str;
		uint16_t    bit;
		uint16_t    len;
	} state_string[] = {
		SS_ENT(DUMMY),
		SS_ENT(PENDING),
		SS_ENT(SLEEPING),
		SS_ENT(DEAD),
		SS_ENT(SUSPENDED),
		SS_ENT(ABORTING),
		SS_ENT(SUSPENDING),
		SS_ENT(QUEUED),
	};
#undef SS_ENT

	if ((buf == NULL) || (buf_size == 0)) {
		return "";
	}

	buf_size--;   /* Reserve 1 byte for end-of-string character */

	/*
	 * Loop through each bit in the thread_state. Stop once all have
	 * been processed. If more than one thread_state bit is set, then
	 * separate the descriptive strings with a '+'.
	 */


	for (unsigned int index = 0; thread_state != 0; index++) {
		bit = state_string[index].bit;
		if ((thread_state & bit) == 0) {
			continue;
		}

		off += copy_bytes(buf + off, buf_size - off,
				  state_string[index].str,
				  state_string[index].len);

		thread_state &= ~bit;

		if (thread_state != 0) {
			off += copy_bytes(buf + off, buf_size - off, "+", 1);
		}
	}

	buf[off] = '\0';

	return (const char *)buf;
}

#ifdef CONFIG_USERSPACE
static inline int z_vrfy_k_thread_name_copy(k_tid_t thread,
					    char *buf, size_t size)
{
#ifdef CONFIG_THREAD_NAME
	size_t len;
	struct k_object *ko = k_object_find(thread);

	/* Special case: we allow reading the names of initialized threads
	 * even if we don't have permission on them
	 */
	if ((ko == NULL) || (ko->type != K_OBJ_THREAD) ||
		((ko->flags & K_OBJ_FLAG_INITIALIZED) == 0)) {
		return -EINVAL;
	}
	if (K_SYSCALL_MEMORY_WRITE(buf, size) != 0) {
		return -EFAULT;
	}
	len = strlen(thread->name);
	if ((len + 1) > size) {
		return -ENOSPC;
	}

	return k_usermode_to_copy((void *)buf, thread->name, len + 1);
#else
	ARG_UNUSED(thread);
	ARG_UNUSED(buf);
	ARG_UNUSED(size);
	return -ENOSYS;
#endif /* CONFIG_THREAD_NAME */
}
#include <zephyr/syscalls/k_thread_name_copy_mrsh.c>
#endif /* CONFIG_USERSPACE */

#ifdef CONFIG_STACK_SENTINEL
/* Check that the stack sentinel is still present
 *
 * The stack sentinel feature writes a magic value to the lowest 4 bytes of
 * the thread's stack when the thread is initialized. This value gets checked
 * in a few places:
 *
 * 1) In k_yield() if the current thread is not swapped out
 * 2) After servicing a non-nested interrupt
 * 3) In z_swap(), check the sentinel in the outgoing thread
 *
 * Item 2 requires support in arch/ code.
 *
 * If the check fails, the thread will be terminated appropriately through
 * the system fatal error handler.
 */
void z_check_stack_sentinel(void)
{
	uint32_t *stack;

	if ((_current->base.thread_state & _THREAD_DUMMY) != 0) {
		return;
	}

	stack = (uint32_t *)_current->stack_info.start;
	if (*stack != STACK_SENTINEL) {
		/* Restore it so further checks don't trigger this same error */
		*stack = STACK_SENTINEL;
		z_except_reason(K_ERR_STACK_CHK_FAIL);
	}
}
#endif /* CONFIG_STACK_SENTINEL */

#if defined(CONFIG_STACK_POINTER_RANDOM) && (CONFIG_STACK_POINTER_RANDOM != 0)
int z_stack_adjust_initialized;

static size_t random_offset(size_t stack_size)
{
	size_t random_val;

	if (!z_stack_adjust_initialized) {
		z_early_rand_get((uint8_t *)&random_val, sizeof(random_val));
	} else {
		sys_rand_get((uint8_t *)&random_val, sizeof(random_val));
	}

	/* Don't need to worry about alignment of the size here,
	 * arch_new_thread() is required to do it.
	 *
	 * FIXME: Not the best way to get a random number in a range.
	 * See #6493
	 */
	const size_t fuzz = random_val % CONFIG_STACK_POINTER_RANDOM;

	if (unlikely(fuzz * 2 > stack_size)) {
		return 0;
	}

	return fuzz;
}
#if defined(CONFIG_STACK_GROWS_UP)
	/* This is so rare not bothering for now */
#error "Stack pointer randomization not implemented for upward growing stacks"
#endif /* CONFIG_STACK_GROWS_UP */
#endif /* CONFIG_STACK_POINTER_RANDOM */

/*
 * Geometry of a thread's stack object, computed once and threaded through the
 * setup_thread_stack() helpers below.
 */
struct stack_geometry {
	size_t obj_size;	/* size of the whole stack object */
	char *buf_start;	/* start of the usable stack buffer */
	size_t buf_size;	/* size of the usable stack buffer */
};

/*
 * Derive the stack object geometry from the caller-supplied stack and size.
 * User-capable stacks and kernel-only stacks reserve different amounts.
 */
static struct stack_geometry compute_stack_geometry(k_thread_stack_t *stack,
						    size_t stack_size)
{
	struct stack_geometry geo;

	if (z_stack_is_user_capable(stack)) {
		geo.obj_size = K_THREAD_STACK_LEN(stack_size);
		geo.buf_start = K_THREAD_STACK_BUFFER(stack);
		geo.buf_size = geo.obj_size - K_THREAD_STACK_RESERVED;
	} else {
		/* Object cannot host a user mode thread */
		geo.obj_size = K_KERNEL_STACK_LEN(stack_size);
		geo.buf_start = K_KERNEL_STACK_BUFFER(stack);
		geo.buf_size = geo.obj_size - K_KERNEL_STACK_RESERVED;

#if defined(ARCH_KERNEL_STACK_RESERVED)
		/* Zephyr treats stack overflow as an app bug.  But
		 * this particular overflow can be seen by static
		 * analysis so needs to be handled somehow.
		 */
		if (K_KERNEL_STACK_RESERVED > geo.obj_size) {
			k_panic();
		}
#endif
	}

	return geo;
}

/*
 * Return the initial (high end) stack pointer. When stacks are memory mapped
 * this maps the object into virtual memory, records the mapping so it can be
 * torn down at thread exit, and rebases buf_start onto the mapped address.
 */
static char *map_thread_stack(struct k_thread *new_thread,
			      k_thread_stack_t *stack,
			      struct stack_geometry *geo)
{
	char *stack_ptr;

#ifdef CONFIG_THREAD_STACK_MEM_MAPPED
	/* Map the stack into virtual memory and use that as the base to
	 * calculate the initial stack pointer at the high end of the stack
	 * object. The stack pointer may be reduced later by TLS or random
	 * offset.
	 *
	 * K_MEM_MAP_UNINIT is used to mimic the behavior of non-mapped
	 * stack. If CONFIG_INIT_STACKS is enabled, the stack will be
	 * cleared later.
	 */
	void *stack_mapped = k_mem_map_phys_guard((uintptr_t)stack, geo->obj_size,
				K_MEM_PERM_RW | K_MEM_CACHE_WB | K_MEM_MAP_UNINIT,
				false);

	__ASSERT_NO_MSG((uintptr_t)stack_mapped != 0);

	if (z_stack_is_user_capable(stack)) {
		geo->buf_start = K_THREAD_STACK_BUFFER(stack_mapped);
	} else {
		geo->buf_start = K_KERNEL_STACK_BUFFER(stack_mapped);
	}

	stack_ptr = (char *)stack_mapped + geo->obj_size;

	/* Need to store the info on mapped stack so we can remove the mappings
	 * when the thread ends.
	 */
	new_thread->stack_info.mapped.addr = stack_mapped;
	new_thread->stack_info.mapped.sz = geo->obj_size;
#else /* CONFIG_THREAD_STACK_MEM_MAPPED */
	ARG_UNUSED(new_thread);

	/* Initial stack pointer at the high end of the stack object, may
	 * be reduced later by TLS or random offset
	 */
	stack_ptr = (char *)stack + geo->obj_size;
#endif /* CONFIG_THREAD_STACK_MEM_MAPPED */

	return stack_ptr;
}

/* Pre-fill the stack buffer with a known pattern for usage measurement. */
static inline void fill_init_stack(char *buf_start, size_t buf_size)
{
#ifdef CONFIG_INIT_STACKS
	memset(buf_start, 0xaa, buf_size);
#else
	ARG_UNUSED(buf_start);
	ARG_UNUSED(buf_size);
#endif /* CONFIG_INIT_STACKS */
}

/* Place the overflow-detection sentinel at the low end of the stack buffer. */
static inline void set_stack_sentinel(char *buf_start)
{
#ifdef CONFIG_STACK_SENTINEL
	/* Put the stack sentinel at the lowest 4 bytes of the stack area.
	 * We periodically check that it's still present and kill the thread
	 * if it isn't.
	 */
	*((uint32_t *)buf_start) = STACK_SENTINEL;
#else
	ARG_UNUSED(buf_start);
#endif /* CONFIG_STACK_SENTINEL */
}

#ifdef CONFIG_THREAD_LOCAL_STORAGE
/*
 * The thread-local copy of the current thread that k_current_get() reads. z_thread_entry()
 * sets it when the thread first runs; a thread whose storage is initialized (or initialized
 * again, on entering user mode or restarting) and that runs kernel code before, or instead
 * of, its entry - one created paused and discarded, say - has it set here. Static TLS puts a
 * variable at the same offset from the thread pointer in every thread.
 */
void z_thread_tls_current_set(struct k_thread *thread)
{
#ifdef CONFIG_CURRENT_THREAD_USE_TLS
	extern Z_THREAD_LOCAL k_tid_t z_tls_current;

	if (k_is_pre_kernel()) {
		/*
		 * no thread pointer to measure from yet; the threads made here run their entry
		 * first
		 */
		return;
	}

	*(k_tid_t *)(thread->tls + ((uintptr_t)&z_tls_current - _current->tls)) = thread;
#else
	ARG_UNUSED(thread);
#endif /* CONFIG_CURRENT_THREAD_USE_TLS */
}
#endif /* CONFIG_THREAD_LOCAL_STORAGE */

/*
 * Compute how much to reserve at the top of the stack buffer for TLS,
 * userspace-local data and stack-pointer randomization, and return the
 * aligned amount the initial stack pointer must be lowered by.
 */
static size_t reserve_stack_headroom(struct k_thread *new_thread,
				     char *stack_ptr, size_t buf_size)
{
	size_t delta = 0;

	ARG_UNUSED(new_thread);
	ARG_UNUSED(stack_ptr);
	ARG_UNUSED(buf_size);

#ifdef CONFIG_THREAD_LOCAL_STORAGE
	/* TLS is always last within the stack buffer */
	delta += arch_tls_stack_setup(new_thread, stack_ptr);
	z_thread_tls_current_set(new_thread);
#endif /* CONFIG_THREAD_LOCAL_STORAGE */
#ifdef CONFIG_THREAD_USERSPACE_LOCAL_DATA
	size_t tls_size = sizeof(struct _thread_userspace_local_data);

	/* reserve space on highest memory of stack buffer for local data */
	delta += tls_size;
	new_thread->userspace_local_data =
		(struct _thread_userspace_local_data *)(stack_ptr - delta);
#endif /* CONFIG_THREAD_USERSPACE_LOCAL_DATA */
#if defined(CONFIG_STACK_POINTER_RANDOM) && (CONFIG_STACK_POINTER_RANDOM != 0)
	delta += random_offset(buf_size);
#endif /* CONFIG_STACK_POINTER_RANDOM */

	return ROUND_UP(delta, ARCH_STACK_PTR_ALIGN);
}

/* Record the thread-accessible stack bounds (and runtime-safety threshold). */
static inline void set_stack_info(struct k_thread *new_thread, char *buf_start,
				  size_t buf_size, size_t delta)
{
#ifdef CONFIG_THREAD_STACK_INFO
	/* Initial values. Arches which implement MPU guards that "borrow"
	 * memory from the stack buffer (not tracked in K_THREAD_STACK_RESERVED)
	 * will need to appropriately update this.
	 *
	 * The bounds tracked here correspond to the area of the stack object
	 * that the thread can access, which includes TLS.
	 */
	new_thread->stack_info.start = (uintptr_t)buf_start;
	new_thread->stack_info.size = buf_size;
	new_thread->stack_info.delta = delta;

#ifdef CONFIG_THREAD_RUNTIME_STACK_SAFETY
	new_thread->stack_info.usage.unused_threshold =
		(CONFIG_THREAD_RUNTIME_STACK_SAFETY_DEFAULT_UNUSED_THRESHOLD_PCT *
		 buf_size) / 100;
#endif
#else
	ARG_UNUSED(new_thread);
	ARG_UNUSED(buf_start);
	ARG_UNUSED(buf_size);
	ARG_UNUSED(delta);
#endif /* CONFIG_THREAD_STACK_INFO */
}

static char *setup_thread_stack(struct k_thread *new_thread,
				k_thread_stack_t *stack, size_t stack_size)
{
	struct stack_geometry geo = compute_stack_geometry(stack, stack_size);
	char *stack_ptr = map_thread_stack(new_thread, stack, &geo);
	size_t delta;

	LOG_DBG("stack %p for thread %p: obj_size=%zu buf_start=%p "
		" buf_size %zu stack_ptr=%p",
		stack, new_thread, geo.obj_size, (void *)geo.buf_start,
		geo.buf_size, (void *)stack_ptr);

	fill_init_stack(geo.buf_start, geo.buf_size);
	set_stack_sentinel(geo.buf_start);
	delta = reserve_stack_headroom(new_thread, stack_ptr, geo.buf_size);
	set_stack_info(new_thread, geo.buf_start, geo.buf_size, delta);

	return stack_ptr - delta;
}

#ifdef CONFIG_HW_SHADOW_STACK
static void setup_shadow_stack(struct k_thread *new_thread,
			 k_thread_stack_t *stack)
{
	int ret = -ENOENT;

	STRUCT_SECTION_FOREACH(_stack_to_hw_shadow_stack, stk_to_hw_shstk) {
		if (stk_to_hw_shstk->stack == stack) {
			ret = k_thread_hw_shadow_stack_attach(new_thread,
							      stk_to_hw_shstk->shstk_addr,
							      stk_to_hw_shstk->size);
			if (ret != 0) {
				LOG_ERR("Could not set thread %p shadow stack %p, got error %d",
					new_thread, stk_to_hw_shstk->shstk_addr, ret);
				k_panic();
			}
			break;
		}
	}

	/* Check if the stack isn't in a stack array, and use the corresponding
	 * shadow stack.
	 */
	if (ret != -ENOENT) {
		return;
	}

	STRUCT_SECTION_FOREACH(_stack_to_hw_shadow_stack_arr, stk_to_hw_shstk) {
		if ((uintptr_t)stack >= stk_to_hw_shstk->stack_addr &&
		    (uintptr_t)stack < stk_to_hw_shstk->stack_addr +
		    stk_to_hw_shstk->stack_size * stk_to_hw_shstk->nmemb) {
			/* Now we have to guess which index of the stack array is being used */
			uintptr_t stack_offset = (uintptr_t)stack - stk_to_hw_shstk->stack_addr;
			uintptr_t stack_index = stack_offset / stk_to_hw_shstk->stack_size;
			uintptr_t addr;

			if (stack_index >= stk_to_hw_shstk->nmemb) {
				LOG_ERR("Could not find shadow stack for thread %p, stack %p",
					new_thread, stack);
				k_panic();
			}

			addr = stk_to_hw_shstk->shstk_addr +
				stk_to_hw_shstk->shstk_size * stack_index;
			ret = k_thread_hw_shadow_stack_attach(new_thread,
							      (arch_thread_hw_shadow_stack_t *)addr,
							      stk_to_hw_shstk->shstk_size);
			if (ret != 0) {
				LOG_ERR("Could not set thread %p shadow stack 0x%lx, got error %d",
					new_thread, stk_to_hw_shstk->shstk_addr, ret);
				k_panic();
			}
			break;
		}
	}

	if (ret == -ENOENT) {
		LOG_ERR("Could not find shadow stack for thread %p, stack %p",
			new_thread, stack);
		k_panic();
	}
}
#else
/* No-op stub used when hardware shadow stacks are not configured. */
static inline void setup_shadow_stack(struct k_thread *new_thread,
				      k_thread_stack_t *stack)
{
	ARG_UNUSED(new_thread);
	ARG_UNUSED(stack);
}
#endif

/*
 * The following init_thread_*()/assert_*() helpers each own one optional
 * kernel feature. Building z_setup_new_thread() out of these calls keeps its
 * body a readable, linear narrative instead of a wall of #ifdefs. Every helper
 * is static inline and collapses to nothing when its feature is disabled, so
 * this is purely a readability change with no runtime cost.
 */

/* Reset per-thread cleanup bookkeeping before a k_thread object is reused. */
static inline void thread_abort_cleanup_check_reuse(struct k_thread *thread)
{
#ifdef CONFIG_THREAD_ABORT_NEED_CLEANUP
	k_thread_abort_cleanup_check_reuse(thread);
#else
	ARG_UNUSED(thread);
#endif /* CONFIG_THREAD_ABORT_NEED_CLEANUP */
}

/* Register the thread with the object-core framework and its usage stats. */
static inline void init_thread_obj_core(struct k_thread *thread)
{
#ifdef CONFIG_OBJ_CORE_THREAD
	k_obj_core_init_and_link(K_OBJ_CORE(thread), &obj_type_thread);
#ifdef CONFIG_OBJ_CORE_STATS_THREAD
	k_obj_core_stats_register(K_OBJ_CORE(thread), &thread->base.usage,
				  sizeof(thread->base.usage));
#endif /* CONFIG_OBJ_CORE_STATS_THREAD */
#else
	ARG_UNUSED(thread);
#endif /* CONFIG_OBJ_CORE_THREAD */
}

/* Assert the thread object is cache-coherent while its stack stays cached. */
static inline void assert_thread_coherence(struct k_thread *thread,
					   k_thread_stack_t *stack)
{
#ifdef CONFIG_KERNEL_COHERENCE
	/* Check that the thread object is safe, but that the stack is
	 * still cached!
	 */
	__ASSERT_NO_MSG(sys_cache_is_mem_coherent(thread));

	/* When dynamic thread stack is available, the stack may come from
	 * uncached area.
	 */
#ifndef CONFIG_SYS_THREAD
	__ASSERT_NO_MSG(!sys_cache_is_mem_coherent(stack));
#endif /* CONFIG_SYS_THREAD */
#endif /* CONFIG_KERNEL_COHERENCE */
	ARG_UNUSED(thread);
	ARG_UNUSED(stack);
}

/* Assert the arch layer populated switch_handle on USE_SWITCH builds. */
static inline void assert_switch_handle(struct k_thread *thread)
{
#ifdef CONFIG_USE_SWITCH
	/* switch_handle must be non-null except when inside z_swap()
	 * for synchronization reasons.  Historically some notional
	 * USE_SWITCH architectures have actually ignored the field
	 */
	__ASSERT(thread->switch_handle != NULL,
		 "arch layer failed to initialize switch_handle");
#endif /* CONFIG_USE_SWITCH */
	ARG_UNUSED(thread);
}

/* Clear the opaque, kernel-managed per-thread custom data pointer. */
static inline void init_thread_custom_data(struct k_thread *thread)
{
#ifdef CONFIG_THREAD_CUSTOM_DATA
	/* Initialize custom data field (value is opaque to kernel) */
	thread->custom_data = NULL;
#else
	ARG_UNUSED(thread);
#endif /* CONFIG_THREAD_CUSTOM_DATA */
}

/*
 * Record the entry point and parameters, then link the thread into the
 * global thread-monitor list under the monitor spinlock.
 */
static inline void add_thread_to_monitor(struct k_thread *thread,
					 k_thread_entry_t entry,
					 void *p1, void *p2, void *p3)
{
#ifdef CONFIG_THREAD_MONITOR
	thread->entry.pEntry = entry;
	thread->entry.parameter1 = p1;
	thread->entry.parameter2 = p2;
	thread->entry.parameter3 = p3;

	k_spinlock_key_t key = k_spin_lock(&z_thread_monitor_lock);

	thread->next_thread = _kernel.threads;
	_kernel.threads = thread;
	k_spin_unlock(&z_thread_monitor_lock, key);
#else
	ARG_UNUSED(thread);
	ARG_UNUSED(entry);
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);
#endif /* CONFIG_THREAD_MONITOR */
}

/* Set the thread's name from the caller-supplied string (may be NULL). */
static inline void init_thread_name(struct k_thread *thread, const char *name)
{
#ifdef CONFIG_THREAD_NAME
	set_thread_name(thread, name);
#else
	ARG_UNUSED(thread);
	ARG_UNUSED(name);
#endif /* CONFIG_THREAD_NAME */
}

/* Set the thread's initial SMP CPU affinity mask. */
static inline void init_thread_cpu_mask(struct k_thread *thread, k_thread_entry_t entry)
{
#ifdef CONFIG_SCHED_CPU_MASK
	if (IS_ENABLED(CONFIG_SCHED_CPU_MASK_PIN_ONLY)) {
		thread->base.cpu_mask = 1; /* must specify only one cpu */
	} else if (IS_ENABLED(CONFIG_SCHED_CPU_MASK_DEFAULT_SINGLE_CPU) &&
		   !z_is_idle_thread_entry(entry)) {
		thread->base.cpu_mask = BIT(0); /* default to logical cpu 0 */
	} else {
		thread->base.cpu_mask = -1; /* allow all cpus */
	}
#else
	ARG_UNUSED(thread);
	ARG_UNUSED(entry);
#endif /* CONFIG_SCHED_CPU_MASK */
}

/*
 * Give the new thread everything it inherits from the thread creating it:
 * the resource pool, the memory domain and, with K_INHERIT_PERMS, the
 * kernel object permissions. This is the only place where a thread's
 * attributes are derived from another thread's. A NULL parent (main thread
 * creation on architectures without a dummy thread) inherits nothing.
 */
static inline void init_thread_from_parent(struct k_thread *thread, struct k_thread *parent,
					   uint32_t options)
{
	if (parent == NULL) {
		thread->resource_pool = NULL;
		return;
	}

	thread->resource_pool = parent->resource_pool;
	z_thread_user_perms_init(thread, parent, options);
}

/* Clear the EDF scheduling deadline. */
static inline void init_thread_deadline(struct k_thread *thread)
{
#ifdef CONFIG_SCHED_DEADLINE
	thread->base.prio_deadline = 0;
#else
	ARG_UNUSED(thread);
#endif /* CONFIG_SCHED_DEADLINE */
}

/* Initialize runtime CPU-usage tracking for the thread. */
static inline void init_thread_usage(struct k_thread *thread)
{
#ifdef CONFIG_SCHED_THREAD_USAGE
	thread->base.usage = (struct k_cycle_stats) {};
	thread->base.usage.track_usage = CONFIG_SCHED_THREAD_USAGE_AUTO_ENABLE;
#else
	ARG_UNUSED(thread);
#endif /* CONFIG_SCHED_THREAD_USAGE */
}

/* Assert the thread wasn't already linked into the monitor list. */
static inline void assert_thread_not_reused(struct k_thread *new_thread)
{
#ifdef CONFIG_THREAD_MONITOR
#ifdef CONFIG_ASSERT
	k_spinlock_key_t key = k_spin_lock(&z_thread_monitor_lock);
	bool reused = false;

	/* Check if the thread is already in the list */
	for (struct k_thread *t = _kernel.threads; t; t = t->next_thread) {
		if (t == new_thread) {
			reused = true;
			break;
		}
	}

	k_spin_unlock(&z_thread_monitor_lock, key);

	__ASSERT(!reused, "thread %p is already in the running list", new_thread);
#endif /* CONFIG_ASSERT */
#endif /* CONFIG_THREAD_MONITOR */
	ARG_UNUSED(new_thread);
}

/*
 * The provided stack_size value is presumed to be either the result of
 * K_THREAD_STACK_SIZEOF(stack), or the size value passed to the instance
 * of K_THREAD_STACK_DEFINE() which defined 'stack'.
 */
char *z_setup_new_thread(struct k_thread *new_thread,
			 k_thread_stack_t *stack, size_t stack_size,
			 k_thread_entry_t entry,
			 void *p1, void *p2, void *p3,
			 int prio, uint32_t options, const char *name)
{
	char *stack_ptr;

	Z_ASSERT_VALID_PRIO(prio, entry);

	assert_thread_not_reused(new_thread);

	thread_abort_cleanup_check_reuse(new_thread);
	init_thread_obj_core(new_thread);
#if defined(CONFIG_USERSPACE) || defined(CONFIG_SYS_THREAD)
	new_thread->stack_obj = stack;
#endif /* CONFIG_USERSPACE || CONFIG_SYS_THREAD */
	z_thread_user_init(new_thread, stack, options);

	z_waitq_init(&new_thread->join_queue);

	/* Initialize various struct k_thread members */
	z_init_thread_base(&new_thread->base, prio, _THREAD_SLEEPING, options);
	stack_ptr = setup_thread_stack(new_thread, stack, stack_size);

#if Z_MUTEX_PI_ENABLED
	sys_slist_init(&new_thread->held_mutexes);
	new_thread->mutex_pended_on = NULL;
	new_thread->orig_prio = new_thread->base.prio;
#endif /* Z_MUTEX_PI_ENABLED */

	setup_shadow_stack(new_thread, stack);
	assert_thread_coherence(new_thread, stack);

	arch_new_thread(new_thread, stack, stack_ptr, entry, p1, p2, p3);

	/* static threads overwrite it afterwards with real value */
	new_thread->init_data = NULL;

	assert_switch_handle(new_thread);
	init_thread_custom_data(new_thread);
	add_thread_to_monitor(new_thread, entry, p1, p2, p3);
	init_thread_name(new_thread, name);
	init_thread_cpu_mask(new_thread, entry);
	init_thread_from_parent(new_thread, _current, options);

	/* _current may be NULL if the dummy thread is not used */
	if (IS_ENABLED(CONFIG_ARCH_HAS_CUSTOM_SWAP_TO_MAIN) &&
	    (_current == NULL)) {
		return stack_ptr;
	}

	init_thread_deadline(new_thread);
	z_smp_halt_queue_init(new_thread);
	init_thread_usage(new_thread);

#ifdef CONFIG_PROCESS
	z_process_init_thread(new_thread);
#if defined(CONFIG_USERSPACE)
	/* grants resolve through the thread's process, assigned just now */
	k_object_access_grant(new_thread, new_thread);
	if ((options & K_INHERIT_PERMS) != 0U) {
		k_thread_perms_inherit(_current, new_thread);
	}
#endif /* CONFIG_USERSPACE */
#endif /* CONFIG_PROCESS */

#ifdef CONFIG_SIGNAL_TARGET
	sys_dlist_init(&new_thread->base.sig.targets);
#endif /* CONFIG_SIGNAL_TARGET */
#ifdef CONFIG_SIGNAL
	atomic_clear(&new_thread->base.sig.pins);
	/*
	 * a reused thread object: signals its previous occupant never claimed are not this thread's
	 */
	z_sig_thread_drop(new_thread);
	new_thread->base.sig.wait_sig = NULL;
	new_thread->base.sig.pend_interruptible = false;
	new_thread->base.sig.pend_interrupted = false;
	/* a reused object: no mask set aside by a wait of its previous occupant */
	new_thread->base.sig.has_saved = false;
#ifdef CONFIG_USERSPACE
	if ((options & K_USER) == 0U) {
		/*
		 * Kernel threads mask all signals, whoever creates them: a worker
		 * started on a user thread's behalf, inside its system call, must
		 * not become a delivery target for the process's signals.
		 */
		k_sig_fillset(&new_thread->base.sig.mask);
	} else if (k_is_in_user_syscall()) {
		/* Child user threads inherit the parent signal mask when the parent is
		 * also a user thread.
		 */
		new_thread->base.sig.mask = _current->base.sig.mask;
	} else {
		/* User threads created by the kernel have an empty signal mask by
		 * default.
		 */
		k_sig_emptyset(&new_thread->base.sig.mask);
	}
#else
	/* Kernel threads mask all signals by default. */
	k_sig_fillset(&new_thread->base.sig.mask);
#endif
#endif

#ifdef CONFIG_THREAD_CANCEL
	/*
	 * Cancellation follows the signal-mask convention: a kernel thread starts with it
	 * disabled, a user thread created by the kernel enabled, a user child inherits
	 * its parent's state.
	 */
	bool cancel_disabled = true;

#ifdef CONFIG_USERSPACE
	if ((options & K_USER) != 0U) {
		cancel_disabled = k_is_in_user_syscall() && !z_thread_cancel_is_enabled(_current);
	}
#endif /* CONFIG_USERSPACE */
	if (cancel_disabled) {
		new_thread->base.user_options |= K_CANCEL_DISABLED;
	}
#endif /* CONFIG_THREAD_CANCEL */

#ifdef CONFIG_THREAD_RESULT
	new_thread->base.result = (atomic_t)NULL;
#endif

#ifdef CONFIG_THREAD_CLEANUP
	sys_slist_init(&new_thread->base.cleanup);
#endif


#ifdef CONFIG_THREAD_SPECIFIC_STORAGE
	sys_dlist_init(&new_thread->base.key_list);
#endif

	SYS_PORT_TRACING_OBJ_FUNC(k_thread, create, new_thread);

	return stack_ptr;
}

/*
 * The exit_thread_*() helpers below mirror the init_thread_*() ones: each
 * undoes one optional feature's registration and collapses to nothing when
 * the feature is disabled.
 */

/* Run the architecture's abort hook. */
static inline void exit_thread_abort_hook(struct k_thread *thread)
{
#ifdef CONFIG_THREAD_ABORT_HOOK
	thread_abort_hook(thread);
#else
	ARG_UNUSED(thread);
#endif /* CONFIG_THREAD_ABORT_HOOK */
}

/* Unregister the thread from the object-core framework and its usage stats. */
static inline void exit_thread_obj_core(struct k_thread *thread)
{
#ifdef CONFIG_OBJ_CORE_THREAD
#ifdef CONFIG_OBJ_CORE_STATS_THREAD
	k_obj_core_stats_deregister(K_OBJ_CORE(thread));
#endif /* CONFIG_OBJ_CORE_STATS_THREAD */
	k_obj_core_unlink(K_OBJ_CORE(thread));
#else
	ARG_UNUSED(thread);
#endif /* CONFIG_OBJ_CORE_THREAD */
}

/*
 * Leave the memory domain, drop every kernel object permission the thread
 * held and retire the thread and stack kernel objects.
 */
static inline void exit_thread_userspace(struct k_thread *thread)
{
	z_thread_user_exit(thread);
}

/*
 * Release everything a thread registered with the kernel while it was
 * alive. This is the counterpart of z_setup_new_thread() and the only place
 * where a dead thread's bookkeeping is undone. Called from the scheduler
 * with its spinlock held, once the thread is known not to run anywhere and
 * _current is still the aborting thread if it aborted itself.
 */
void z_thread_release(struct k_thread *thread)
{
	z_thread_monitor_exit(thread);
#if defined(CONFIG_ZVFS_MMAP) && !defined(CONFIG_PROCESS)
	z_zvfs_mmap_thread_exit(thread);
#endif /* CONFIG_ZVFS_MMAP && !CONFIG_PROCESS */
	exit_thread_abort_hook(thread);
#ifdef CONFIG_SIGNAL
	z_sig_thread_exit(thread);
#endif /* CONFIG_SIGNAL */
	exit_thread_obj_core(thread);
	exit_thread_userspace(thread);
}

#ifdef CONFIG_THREAD_RUNTIME_STACK_SAFETY
int z_impl_k_thread_runtime_stack_unused_threshold_pct_set(struct k_thread *thread,
							   uint32_t pct)
{
	size_t unused_threshold;

	if (pct > 99) {
		return -EINVAL;   /* 100% unused stack and up is invalid */
	}

	unused_threshold = (thread->stack_info.size * pct) / 100;

	thread->stack_info.usage.unused_threshold = unused_threshold;

	return 0;
}

int z_impl_k_thread_runtime_stack_unused_threshold_set(struct k_thread *thread,
						       size_t threshold)
{
	if (threshold > thread->stack_info.size) {
		return -EINVAL;
	}

	thread->stack_info.usage.unused_threshold = threshold;

	return 0;
}

size_t z_impl_k_thread_runtime_stack_unused_threshold_get(struct k_thread *thread)
{
	return thread->stack_info.usage.unused_threshold;
}

#ifdef CONFIG_USERSPACE
int z_vrfy_k_thread_runtime_stack_unused_threshold_pct_set(struct k_thread *thread,
							   uint32_t pct)
{
	K_OOPS(K_SYSCALL_OBJ(thread, K_OBJ_THREAD));

	return z_impl_k_thread_runtime_stack_unused_threshold_pct_set(thread, pct);
}
#include <zephyr/syscalls/k_thread_runtime_stack_unused_threshold_pct_set_mrsh.c>

int z_vrfy_k_thread_runtime_stack_unused_threshold_set(struct k_thread *thread,
						       size_t threshold)
{
	K_OOPS(K_SYSCALL_OBJ(thread, K_OBJ_THREAD));

	return z_impl_k_thread_runtime_stack_unused_threshold_set(thread, threshold);
}
#include <zephyr/syscalls/k_thread_runtime_stack_unused_threshold_set_mrsh.c>

size_t z_vrfy_k_thread_runtime_stack_unused_threshold_get(struct k_thread *thread)
{
	K_OOPS(K_SYSCALL_OBJ(thread, K_OBJ_THREAD));

	return z_impl_k_thread_runtime_stack_unused_threshold_get(thread);
}
#include <zephyr/syscalls/k_thread_runtime_stack_unused_threshold_get_mrsh.c>
#endif /* CONFIG_USERSPACE */
#endif /* CONFIG_THREAD_RUNTIME_STACK_SAFETY */

k_tid_t z_impl_k_thread_create(struct k_thread *new_thread,
			      k_thread_stack_t *stack,
			      size_t stack_size, k_thread_entry_t entry,
			      void *p1, void *p2, void *p3,
			      int prio, uint32_t options, k_timeout_t delay)
{
	__ASSERT(!arch_is_in_isr(), "Threads may not be created in ISRs");

	(void)z_setup_new_thread(new_thread, stack, stack_size, entry, p1, p2, p3, prio, options,
				 NULL);

	thread_schedule_new(new_thread, delay);

	return new_thread;
}

#ifdef CONFIG_USERSPACE
k_tid_t z_vrfy_k_thread_create(struct k_thread *new_thread,
			       k_thread_stack_t *stack,
			       size_t stack_size, k_thread_entry_t entry,
			       void *p1, void *p2, void *p3,
			       int prio, uint32_t options, k_timeout_t delay)
{
	size_t total_size, stack_obj_size;
	struct k_object *stack_object;

	/* The thread and stack objects *must* be in an uninitialized state */
	K_OOPS(K_SYSCALL_OBJ_NEVER_INIT(new_thread, K_OBJ_THREAD));

	/* No need to check z_stack_is_user_capable(), it won't be in the
	 * object table if it isn't
	 */
	stack_object = k_object_find(stack);
	K_OOPS(K_SYSCALL_VERIFY_MSG(k_object_validation_check(stack_object, stack,
						K_OBJ_THREAD_STACK_ELEMENT,
						_OBJ_INIT_FALSE) == 0,
				    "bad stack object"));

	/* Verify that the stack size passed in is OK by computing the total
	 * size and comparing it with the size value in the object metadata
	 */
	K_OOPS(K_SYSCALL_VERIFY_MSG(!size_add_overflow(K_THREAD_STACK_RESERVED,
						       stack_size, &total_size),
				    "stack size overflow (%zu+%zu)",
				    stack_size,
				    K_THREAD_STACK_RESERVED));

	/* Testing less-than-or-equal since additional room may have been
	 * allocated for alignment constraints
	 */
#ifdef CONFIG_GEN_PRIV_STACKS
	stack_obj_size = stack_object->data.stack_data->size;
#else
	stack_obj_size = stack_object->data.stack_size;
#endif /* CONFIG_GEN_PRIV_STACKS */
	K_OOPS(K_SYSCALL_VERIFY_MSG(total_size <= stack_obj_size,
				    "stack size %zu is too big, max is %zu",
				    total_size, stack_obj_size));

	/* User threads may only create other user threads and they can't
	 * be marked as essential
	 */
	K_OOPS(K_SYSCALL_VERIFY(options & K_USER));
	K_OOPS(K_SYSCALL_VERIFY(!(options & K_ESSENTIAL)));

	/* Check validity of prio argument; must be the same or worse priority
	 * than the caller
	 */
	K_OOPS(K_SYSCALL_VERIFY(_is_valid_prio(prio, NULL)));
	K_OOPS(K_SYSCALL_VERIFY(z_is_prio_lower_or_equal(prio,
							_current->base.prio)));

	z_setup_new_thread(new_thread, stack, stack_size,
			   entry, p1, p2, p3, prio, options, NULL);

	thread_schedule_new(new_thread, delay);

	return new_thread;
}
#include <zephyr/syscalls/k_thread_create_mrsh.c>
#endif /* CONFIG_USERSPACE */

void z_init_thread_base(struct _thread_base *thread_base, int priority,
		       uint32_t initial_state, unsigned int options)
{
	/* k_q_node is initialized upon first insertion in a list */
	thread_base->pended_on = NULL;
	thread_base->user_options = (uint16_t)options;
#ifdef CONFIG_THREAD_DETACH
	thread_base->detached = (options & K_DETACHED) != 0U;
#endif /* CONFIG_THREAD_DETACH */
	thread_base->thread_state = (uint8_t)initial_state;

	thread_base->prio = priority;

	thread_base->sched_locked = 0U;

#ifdef CONFIG_SYSCALL_RETURN_HOOK
	thread_base->sig.handling = false;
#endif
#ifdef CONFIG_SIGNAL_FAULT
	thread_base->sig.fault = K_SIG_FAULT_NONE;
#endif

	z_smp_thread_base_init(thread_base);

#ifdef CONFIG_TIMESLICE_PER_THREAD
	thread_base->slice_ticks = 0;
	thread_base->slice_expired = NULL;
#endif /* CONFIG_TIMESLICE_PER_THREAD */

#ifdef CONFIG_SPIN_VALIDATE
	thread_base->swap_data = NULL;
	/* otherwise swap_data does not need to be initialized */
#endif

	z_init_thread_timeout(thread_base);

#ifdef CONFIG_THREAD_CANCEL
	atomic_set(&thread_base->cancel_pending, 0);
	atomic_set(&thread_base->cancel_armed, 0);
#endif
}

FUNC_NORETURN void k_thread_user_mode_enter(k_thread_entry_t entry,
					    void *p1, void *p2, void *p3)
{
	SYS_PORT_TRACING_FUNC(k_thread, user_mode_enter);

#ifdef CONFIG_SIGNAL
	/* a kernel thread dropping to user mode takes the user default: unmasked */
	if ((_current->base.user_options & K_USER) == 0U) {
		k_sig_emptyset(&_current->base.sig.mask);
	}
#endif /* CONFIG_SIGNAL */
#ifdef CONFIG_THREAD_CANCEL
	/* likewise cancellable */
	_current->base.user_options &= ~K_CANCEL_DISABLED;
#endif /* CONFIG_THREAD_CANCEL */
#ifdef CONFIG_PROCESS
	z_process_user_mode_enter(_current);
#endif /* CONFIG_PROCESS */
	_current->base.user_options |= K_USER;
	z_thread_essential_clear(_current);
#ifdef CONFIG_THREAD_MONITOR
	_current->entry.pEntry = entry;
	_current->entry.parameter1 = p1;
	_current->entry.parameter2 = p2;
	_current->entry.parameter3 = p3;
#endif /* CONFIG_THREAD_MONITOR */
	z_thread_user_mode_enter(entry, p1, p2, p3);
}

#ifdef CONFIG_USERSPACE
FUNC_NORETURN void z_thread_user_mode_restart(k_thread_entry_t entry, void *p1, void *p2, void *p3)
{
	__ASSERT((_current->base.user_options & K_USER) != 0U, "not a user thread");
#ifdef CONFIG_THREAD_MONITOR
	_current->entry.pEntry = entry;
	_current->entry.parameter1 = p1;
	_current->entry.parameter2 = p2;
	_current->entry.parameter3 = p3;
#endif /* CONFIG_THREAD_MONITOR */
#ifdef CONFIG_THREAD_USERSPACE_LOCAL_DATA
	memset(_current->userspace_local_data, 0, sizeof(struct _thread_userspace_local_data));
#endif /* CONFIG_THREAD_USERSPACE_LOCAL_DATA */
#ifdef CONFIG_THREAD_LOCAL_STORAGE
	arch_tls_stack_setup(_current,
			     (char *)(_current->stack_info.start + _current->stack_info.size));
	z_thread_tls_current_set(_current);
#endif /* CONFIG_THREAD_LOCAL_STORAGE */
	arch_user_mode_restart(entry, p1, p2, p3);
}
#endif /* CONFIG_USERSPACE */

#if defined(CONFIG_INIT_STACKS) && defined(CONFIG_THREAD_STACK_INFO)
#ifdef CONFIG_STACK_GROWS_UP
#error "Unsupported configuration for stack analysis"
#endif /* CONFIG_STACK_GROWS_UP */

int z_stack_space_get(const uint8_t *stack_start, size_t size, size_t *unused_ptr)
{
	size_t unused = 0;
	const uint8_t *checked_stack = stack_start;
	/* Take the address of any local variable as a shallow bound for the
	 * stack pointer.  Addresses above it are guaranteed to be
	 * accessible.
	 */
	const uint8_t *stack_pointer = (const uint8_t *)&stack_start;

	/* If we are currently running on the stack being analyzed, some
	 * memory management hardware will generate an exception if we
	 * read unused stack memory.
	 *
	 * This never happens when invoked from user mode, as user mode
	 * will always run this function on the privilege elevation stack.
	 */
	if ((stack_pointer > stack_start) && (stack_pointer <= (stack_start + size)) &&
	    IS_ENABLED(CONFIG_NO_UNUSED_STACK_INSPECTION)) {
		/* TODO: We could add an arch_ API call to temporarily
		 * disable the stack checking in the CPU, but this would
		 * need to be properly managed wrt context switches/interrupts
		 */
		return -ENOTSUP;
	}

	if (IS_ENABLED(CONFIG_STACK_SENTINEL)) {
		/* First 4 bytes of the stack buffer reserved for the
		 * sentinel value, it won't be 0xAAAAAAAA for thread
		 * stacks.
		 *
		 * FIXME: thread->stack_info.start ought to reflect
		 * this!
		 */
		checked_stack += 4;
		size -= 4;
	}

	for (size_t i = 0; i < size; i++) {
		if ((checked_stack[i]) == 0xaaU) {
			unused++;
		} else {
			break;
		}
	}

	*unused_ptr = unused;

	return 0;
}

#ifdef CONFIG_THREAD_RUNTIME_STACK_SAFETY
int k_thread_runtime_stack_safety_full_check(const struct k_thread *thread,
					     size_t *unused_ptr,
					     k_thread_stack_safety_handler_t handler,
					     void *arg)
{
	int    rv;
	size_t unused_space;

	__ASSERT_NO_MSG(thread != NULL);

	rv = z_stack_space_get((const uint8_t *)thread->stack_info.start,
			       thread->stack_info.size, &unused_space);

	if (rv != 0) {
		return rv;
	}

	if (unused_ptr != NULL) {
		*unused_ptr = unused_space;
	}

	if ((unused_space < thread->stack_info.usage.unused_threshold) &&
	    (handler != NULL)) {
		handler(thread, unused_space, arg);
	}

	return 0;
}

int k_thread_runtime_stack_safety_threshold_check(const struct k_thread *thread,
						  size_t *unused_ptr,
						  k_thread_stack_safety_handler_t handler,
						  void *arg)
{
	int    rv;
	size_t unused_space;
	size_t threshold;
	size_t scan_size;

	__ASSERT_NO_MSG(thread != NULL);

	threshold = thread->stack_info.usage.unused_threshold;
	scan_size = threshold;

	/* z_stack_space_get() reserves the first bytes of the stack buffer for
	 * the stack sentinel and shrinks its scan window by that amount. Grow
	 * the requested window by the same reservation so that up to
	 * 'threshold' bytes of the usable stack are actually examined;
	 * otherwise a fully unused window would report fewer than 'threshold'
	 * unused bytes and spuriously trip the threshold.
	 */
	if (IS_ENABLED(CONFIG_STACK_SENTINEL) && (threshold != 0U)) {
		scan_size += sizeof(uint32_t);
	}

	rv = z_stack_space_get((const uint8_t *)thread->stack_info.start,
			       scan_size, &unused_space);

	if (rv != 0) {
		return rv;
	}

	if (unused_ptr != NULL) {
		*unused_ptr = unused_space;
	}

	if ((unused_space < threshold) && (handler != NULL)) {
		handler(thread, unused_space, arg);
	}

	return 0;
}
#endif /* CONFIG_THREAD_RUNTIME_STACK_SAFETY */

int z_impl_k_thread_stack_space_get(const struct k_thread *thread,
				    size_t *unused_ptr)
{
#ifdef CONFIG_THREAD_STACK_MEM_MAPPED
	if (thread->stack_info.mapped.addr == NULL) {
		return -EINVAL;
	}
#endif /* CONFIG_THREAD_STACK_MEM_MAPPED */

	return z_stack_space_get((const uint8_t *)thread->stack_info.start,
				 thread->stack_info.size, unused_ptr);
}

#ifdef CONFIG_USERSPACE
int z_vrfy_k_thread_stack_space_get(const struct k_thread *thread,
				    size_t *unused_ptr)
{
	size_t unused;
	int ret;

	K_OOPS(K_SYSCALL_OBJ(thread, K_OBJ_THREAD));

	ret = z_impl_k_thread_stack_space_get(thread, &unused);
	CHECKIF(ret != 0) {
		return ret;
	}

	ret = k_usermode_to_copy(unused_ptr, &unused, sizeof(size_t));
	CHECKIF(ret != 0) {
		return ret;
	}

	return 0;
}
#include <zephyr/syscalls/k_thread_stack_space_get_mrsh.c>
#endif /* CONFIG_USERSPACE */
#endif /* CONFIG_INIT_STACKS && CONFIG_THREAD_STACK_INFO */

#if defined(CONFIG_USERSPACE) && defined(CONFIG_SYS_CLOCK_EXISTS)
static inline k_ticks_t z_vrfy_k_thread_timeout_remaining_ticks(
						    const struct k_thread *thread)
{
	K_OOPS(K_SYSCALL_OBJ(thread, K_OBJ_THREAD));
	return z_impl_k_thread_timeout_remaining_ticks(thread);
}
#include <zephyr/syscalls/k_thread_timeout_remaining_ticks_mrsh.c>

static inline k_ticks_t z_vrfy_k_thread_timeout_expires_ticks(
						  const struct k_thread *thread)
{
	K_OOPS(K_SYSCALL_OBJ(thread, K_OBJ_THREAD));
	return z_impl_k_thread_timeout_expires_ticks(thread);
}
#include <zephyr/syscalls/k_thread_timeout_expires_ticks_mrsh.c>
#endif /* CONFIG_USERSPACE && CONFIG_SYS_CLOCK_EXISTS */

#ifdef CONFIG_INSTRUMENT_THREAD_SWITCHING
void z_thread_mark_switched_in(void)
{
#if defined(CONFIG_SCHED_THREAD_USAGE) && !defined(CONFIG_USE_SWITCH)
	z_sched_usage_start(_current);
#endif /* CONFIG_SCHED_THREAD_USAGE && !CONFIG_USE_SWITCH */

#ifdef CONFIG_TRACING
	SYS_PORT_TRACING_FUNC(k_thread, switched_in);
#endif /* CONFIG_TRACING */
}

void z_thread_mark_switched_out(void)
{
#if defined(CONFIG_SCHED_THREAD_USAGE) && !defined(CONFIG_USE_SWITCH)
	z_sched_usage_stop();
#endif /*CONFIG_SCHED_THREAD_USAGE && !CONFIG_USE_SWITCH */

#ifdef CONFIG_TRACING
#ifdef CONFIG_THREAD_LOCAL_STORAGE
	/* Dummy thread won't have TLS set up to run arbitrary code */
	if (!_current ||
	    (_current->base.thread_state & _THREAD_DUMMY) != 0) {
		return;
	}
#endif /* CONFIG_THREAD_LOCAL_STORAGE */
	SYS_PORT_TRACING_FUNC(k_thread, switched_out);
#endif /* CONFIG_TRACING */
}
#endif /* CONFIG_INSTRUMENT_THREAD_SWITCHING */

int k_thread_runtime_stats_get(k_tid_t thread,
			       k_thread_runtime_stats_t *stats)
{
	if ((thread == NULL) || (stats == NULL)) {
		return -EINVAL;
	}

#ifdef CONFIG_SCHED_THREAD_USAGE
	z_sched_thread_usage(thread, stats);
#else
	*stats = (k_thread_runtime_stats_t) {};
#endif /* CONFIG_SCHED_THREAD_USAGE */

	return 0;
}

int k_thread_runtime_stats_all_get(k_thread_runtime_stats_t *stats)
{
#ifdef CONFIG_SCHED_THREAD_USAGE_ALL
	k_thread_runtime_stats_t  tmp_stats;
#endif /* CONFIG_SCHED_THREAD_USAGE_ALL */

	if (stats == NULL) {
		return -EINVAL;
	}

	*stats = (k_thread_runtime_stats_t) {};

#ifdef CONFIG_SCHED_THREAD_USAGE_ALL
	/* Retrieve the usage stats for each core and amalgamate them. */

	unsigned int num_cpus = arch_num_cpus();

	for (unsigned int i = 0; i < num_cpus; i++) {
		z_sched_cpu_usage(i, &tmp_stats);

		stats->execution_cycles += tmp_stats.execution_cycles;
		stats->total_cycles     += tmp_stats.total_cycles;
#ifdef CONFIG_SCHED_THREAD_USAGE_ANALYSIS
		stats->current_cycles   += tmp_stats.current_cycles;
		stats->peak_cycles      += tmp_stats.peak_cycles;
		stats->average_cycles   += tmp_stats.average_cycles;
#endif /* CONFIG_SCHED_THREAD_USAGE_ANALYSIS */
		stats->idle_cycles      += tmp_stats.idle_cycles;
	}
#endif /* CONFIG_SCHED_THREAD_USAGE_ALL */

	return 0;
}

int k_thread_runtime_stats_cpu_get(int cpu, k_thread_runtime_stats_t *stats)
{
	if (stats == NULL) {
		return -EINVAL;
	}

	*stats = (k_thread_runtime_stats_t) {};

#ifdef CONFIG_SCHED_THREAD_USAGE_ALL
	CHECKIF((cpu < 0) || ((unsigned int)cpu >= arch_num_cpus())) {
		return -EINVAL;
	}

	z_sched_cpu_usage(cpu, stats);
#else
	ARG_UNUSED(cpu);
#endif

	return 0;
}

__weak int z_sys_thread_reclaim(struct k_thread *thread, bool sched_locked)
{
	ARG_UNUSED(thread);
	ARG_UNUSED(sched_locked);

	return -EINVAL;
}

__weak bool z_sys_thread_owned(const struct k_thread *thread)
{
	ARG_UNUSED(thread);

	return false;
}

#ifdef CONFIG_THREAD_ABORT_NEED_CLEANUP
/*
 * The graveyard: a halted thread whose k_thread the kernel owns (a pool entry
 * or a dynamic object) is parked here, because halt_thread() runs under the
 * scheduler lock, possibly on the dying thread's own stack, and nothing is
 * freed under that lock. Entries are disposed once their thread has switched
 * out, from the drains: a thread or stack allocation, a reap (join, detach of a
 * dead thread, process reap) and reuse of the k_thread.
 *
 * An application-owned k_thread is never parked: once its abort returns, the
 * kernel does not touch that memory again (it may be reused at once).
 */
static sys_dlist_t graveyard = SYS_DLIST_STATIC_INIT(&graveyard);
static struct k_spinlock thread_cleanup_lock;

#ifdef CONFIG_THREAD_STACK_MEM_MAPPED
/* the mapped stack of a thread that is not parked and halted on it */
static void *thread_cleanup_stack_addr;
static size_t thread_cleanup_stack_sz;

static void stack_unmap(void *addr, size_t sz)
{
	if (addr != NULL) {
		k_mem_unmap_phys_guard(addr, sz, false);
	}
}

static void stash_unmap_locked(void)
{
	stack_unmap(thread_cleanup_stack_addr, thread_cleanup_stack_sz);
	thread_cleanup_stack_addr = NULL;
}
#endif /* CONFIG_THREAD_STACK_MEM_MAPPED */

/*
 * Only a k_thread that an owner can take back is ever parked, and an owner sets
 * pool_hint on everything it hands out, so a clear hint rules the thread out
 * without a lookup. Dynamic kernel objects and mapped stacks have no hint.
 */
static bool thread_maybe_owned(const struct k_thread *thread)
{
	return IS_ENABLED(CONFIG_USERSPACE) || IS_ENABLED(CONFIG_THREAD_STACK_MEM_MAPPED) ||
	       thread->base.pool_hint;
}

static bool thread_owned(struct k_thread *thread)
{
#ifdef CONFIG_USERSPACE
	struct k_object *ko = k_object_find(thread);

	if ((ko != NULL) && ((ko->flags & (K_OBJ_FLAG_ALLOC | K_OBJ_FLAG_OWNED)) != 0U)) {
		return true;
	}
#endif /* CONFIG_USERSPACE */
	return z_sys_thread_owned(thread);
}

/*
 * Dispose of threads taken off the graveyard, with no lock held: the thread may
 * still be switching out on another CPU, and the disposal may reach the
 * scheduler lock (k_free wakes heap waiters), which halt_thread() holds while it
 * parks.
 */
static void graves_dispose(sys_dlist_t *list, bool now)
{
	struct k_thread *thread, *next;
	unsigned int key;

	SYS_DLIST_FOR_EACH_CONTAINER_SAFE(list, thread, next, base.graveyard_node) {
		bool reap = thread->base.graveyard_reap;
		bool reclaim = thread->base.graveyard_reclaim;

		sys_dlist_remove(&thread->base.graveyard_node);
		if (!now && z_sig_pinned(thread)) {
			/* a signal operation in flight may hold it: the next drain */
			K_SPINLOCK(&thread_cleanup_lock) {
				sys_dlist_append(&graveyard, &thread->base.graveyard_node);
			}
			continue;
		}
		key = arch_irq_lock();
		z_sched_switch_spin(thread);
		arch_irq_unlock(key);
#ifdef CONFIG_THREAD_STACK_MEM_MAPPED
		stack_unmap(thread->stack_info.mapped.addr, thread->stack_info.mapped.sz);
		thread->stack_info.mapped.addr = NULL;
		thread->stack_info.mapped.sz = 0;
#endif /* CONFIG_THREAD_STACK_MEM_MAPPED */
#ifdef CONFIG_USERSPACE
		/* The k_thread may be freed by its own collection: flags first, the
		 * explicit pool follow-up while the struct is valid, the thread
		 * object last, and nothing read from it afterwards.
		 */
		ARG_UNUSED(reclaim);
		z_kobj_halt_clear(thread->stack_obj);
		z_kobj_halt_clear(thread);
		/* a pool stack that is not a kernel object follows the thread */
		(void)z_sys_thread_reclaim(thread, false);
		if (reap) {
			z_kobj_reap(thread, false);
		} else {
			z_kobj_collect(thread->stack_obj, false);
			z_kobj_collect(thread, false);
		}
#else
		if (reap || reclaim) {
			(void)z_sys_thread_reclaim(thread, false);
		}
#endif /* CONFIG_USERSPACE */
	}
}

/* lock held: move every entry, or the one thread, onto a private list */
static void graves_take_locked(sys_dlist_t *list, struct k_thread *only)
{
	struct k_thread *thread, *next;

	SYS_DLIST_FOR_EACH_CONTAINER_SAFE(&graveyard, thread, next, base.graveyard_node) {
		if ((only != NULL) && (thread != only)) {
			continue;
		}
		if (thread == _current) {
			continue;
		}
		sys_dlist_remove(&thread->base.graveyard_node);
		sys_dlist_append(list, &thread->base.graveyard_node);
	}
}

static bool grave_find_locked(struct k_thread *thread)
{
	struct k_thread *t;

	SYS_DLIST_FOR_EACH_CONTAINER(&graveyard, t, base.graveyard_node) {
		if (t == thread) {
			return true;
		}
	}

	return false;
}

static void grave_add_locked(struct k_thread *thread, bool reap, bool reclaim)
{
	thread->base.graveyard_reap = reap;
	thread->base.graveyard_reclaim = reclaim;
	sys_dlist_append(&graveyard, &thread->base.graveyard_node);
}

void z_thread_retire(struct k_thread *thread, bool self, bool reap)
{
	if (!thread_maybe_owned(thread)) {
		return;
	}

	K_SPINLOCK(&thread_cleanup_lock) {
		/* parked by its own process reap on the way out: that entry stands */
		if (grave_find_locked(thread)) {
			thread->base.graveyard_reap = thread->base.graveyard_reap || reap;
			K_SPINLOCK_BREAK;
		}
		if (thread_owned(thread)) {
			grave_add_locked(thread, reap, reap);
			K_SPINLOCK_BREAK;
		}

		/* application-owned: nothing of it is freed, nor touched again */
#ifdef CONFIG_USERSPACE
		if (reap) {
			z_kobj_reap(thread, true);
		}
		z_kobj_halt_clear(thread->stack_obj);
		z_kobj_halt_clear(thread);
#endif /* CONFIG_USERSPACE */
#ifdef CONFIG_THREAD_STACK_MEM_MAPPED
		/* Finish the pending one first. The current thread's stack
		 * cannot be unmapped from its own context: it goes to the next
		 * retire or drain.
		 */
		stash_unmap_locked();
		if (self) {
			thread_cleanup_stack_addr = thread->stack_info.mapped.addr;
			thread_cleanup_stack_sz = thread->stack_info.mapped.sz;
		} else {
			stack_unmap(thread->stack_info.mapped.addr, thread->stack_info.mapped.sz);
		}
		thread->stack_info.mapped.addr = NULL;
		thread->stack_info.mapped.sz = 0;
#endif /* CONFIG_THREAD_STACK_MEM_MAPPED */
	}
}

void z_thread_reap(struct k_thread *thread, bool sched_locked)
{
	sys_dlist_t taken = SYS_DLIST_STATIC_INIT(&taken);
	bool parked = false;

	if (!thread_maybe_owned(thread)) {
		if (!sched_locked) {
			/* a pool stack may still follow the thread */
			(void)z_sys_thread_reclaim(thread, false);
		}
		return;
	}

	K_SPINLOCK(&thread_cleanup_lock) {
		parked = grave_find_locked(thread);
		if (sched_locked) {
			/* nothing is freed here: the next drain reaps it */
			if (parked) {
				thread->base.graveyard_reap = true;
			} else if (thread_owned(thread)) {
				grave_add_locked(thread, true, true);
				parked = true;
			}
			K_SPINLOCK_BREAK;
		}
		if (parked) {
			thread->base.graveyard_reap = true;
			graves_take_locked(&taken, thread);
		}
	}

	if (sched_locked) {
		return;
	}
	if (parked) {
		graves_dispose(&taken, false);
		return;
	}
	if (z_sig_pinned(thread) && thread_owned(thread)) {
		/* a signal operation in flight may hold it: the next drain reaps it */
		K_SPINLOCK(&thread_cleanup_lock) {
			grave_add_locked(thread, true, true);
		}
		return;
	}
	/* the explicit follow-up first: the reap may free the k_thread */
	(void)z_sys_thread_reclaim(thread, false);
#ifdef CONFIG_USERSPACE
	z_kobj_reap(thread, false);
#endif /* CONFIG_USERSPACE */
}

void z_thread_graveyard_flush(void)
{
	sys_dlist_t taken = SYS_DLIST_STATIC_INIT(&taken);

	K_SPINLOCK(&thread_cleanup_lock) {
#ifdef CONFIG_THREAD_STACK_MEM_MAPPED
		stash_unmap_locked();
#endif /* CONFIG_THREAD_STACK_MEM_MAPPED */
		graves_take_locked(&taken, NULL);
	}
	graves_dispose(&taken, false);
	z_kobj_graveyard_flush();
}

void k_thread_abort_cleanup_check_reuse(struct k_thread *thread)
{
	sys_dlist_t taken = SYS_DLIST_STATIC_INIT(&taken);

	if (!thread_maybe_owned(thread)) {
		return;
	}

	K_SPINLOCK(&thread_cleanup_lock) {
#ifdef CONFIG_THREAD_STACK_MEM_MAPPED
		/* a new thread maps its stack where a self-halted one's still sits */
		stash_unmap_locked();
#endif /* CONFIG_THREAD_STACK_MEM_MAPPED */
		/* This is to guard reuse of the same thread object and make sure
		 * any pending cleanups of it needs to be finished before the thread
		 * object can be reused.
		 */
		graves_take_locked(&taken, thread);
	}
	/* the object is about to be another thread: its cleanup cannot wait */
	graves_dispose(&taken, true);
}

#endif /* CONFIG_THREAD_ABORT_NEED_CLEANUP */

void z_dummy_thread_init(struct k_thread *dummy_thread)
{
	dummy_thread->base.thread_state = _THREAD_DUMMY;
#ifdef CONFIG_SCHED_CPU_MASK
	dummy_thread->base.cpu_mask = -1;
#endif /* CONFIG_SCHED_CPU_MASK */
	dummy_thread->base.user_options = K_ESSENTIAL;
#if Z_MUTEX_PI_ENABLED
	sys_slist_init(&dummy_thread->held_mutexes);
	dummy_thread->mutex_pended_on = NULL;
	dummy_thread->orig_prio = dummy_thread->base.prio;
#endif /* Z_MUTEX_PI_ENABLED */
#ifdef CONFIG_THREAD_STACK_INFO
	dummy_thread->stack_info.start = 0U;
	dummy_thread->stack_info.size = 0U;
#endif /* CONFIG_THREAD_STACK_INFO */
	z_thread_user_dummy_init(dummy_thread);
#ifdef CONFIG_PROCESS
	dummy_thread->process = NULL;
#endif /* CONFIG_PROCESS */
#if (K_HEAP_MEM_POOL_SIZE > 0)
	k_thread_system_pool_assign(dummy_thread);
#else
	dummy_thread->resource_pool = NULL;
#endif /* K_HEAP_MEM_POOL_SIZE */

#ifdef CONFIG_USE_SWITCH
	dummy_thread->switch_handle = NULL;
#endif /* CONFIG_USE_SWITCH */

#ifdef CONFIG_TIMESLICE_PER_THREAD
	dummy_thread->base.slice_ticks = 0;
#endif /* CONFIG_TIMESLICE_PER_THREAD */

	z_current_thread_set(dummy_thread);
}

/*
 * Thread lifecycle APIs: suspend, resume, priority, wakeup, abort, join.
 *
 * These APIs operate on thread objects and belong here in thread.c.  They
 * depend on a small set of scheduler internals (z_thread_halt,
 * z_sched_ready_locked, z_sched_add_to_waitq_locked) exposed via ksched.h.
 */

void z_impl_k_thread_priority_set(k_tid_t thread, int prio)
{
	/*
	 * Use NULL, since we cannot know what the entry point is (we do not
	 * keep track of it) and idle cannot change its priority.
	 */
	Z_ASSERT_VALID_PRIO(prio, NULL);

	bool need_sched = z_thread_prio_set((struct k_thread *)thread, prio);

	if ((need_sched) && (IS_ENABLED(CONFIG_SMP) ||
			     (_current->base.sched_locked == 0U))) {
		z_reschedule_unlocked();
	}
}

#ifdef CONFIG_USERSPACE
static inline void z_vrfy_k_thread_priority_set(k_tid_t thread, int prio)
{
	K_OOPS(K_SYSCALL_OBJ(thread, K_OBJ_THREAD));
	K_OOPS(K_SYSCALL_VERIFY_MSG(_is_valid_prio(prio, NULL),
				    "invalid thread priority %d", prio));
#ifndef CONFIG_USERSPACE_THREAD_MAY_RAISE_PRIORITY
	K_OOPS(K_SYSCALL_VERIFY_MSG((int8_t)prio >= thread->base.prio,
				    "thread priority may only be downgraded (%d < %d)",
				    prio, thread->base.prio));
#endif /* CONFIG_USERSPACE_THREAD_MAY_RAISE_PRIORITY */
	z_impl_k_thread_priority_set(thread, prio);
}
#include <zephyr/syscalls/k_thread_priority_set_mrsh.c>
#endif /* CONFIG_USERSPACE */

void z_impl_k_thread_suspend(k_tid_t thread)
{
	SYS_PORT_TRACING_OBJ_FUNC_ENTER(k_thread, suspend, thread);

	/* Special case "suspend the current thread" as it doesn't
	 * need the async complexity below.
	 */
	if (!IS_ENABLED(CONFIG_SMP) &&
	    likely((thread == _current) && !arch_is_in_isr())) {
		z_thread_suspend_current(thread);
		return;
	}

	k_spinlock_key_t key = z_sched_spinlock_lock();

	if (unlikely(z_is_thread_suspended(thread))) {

		/* The target thread is already suspended. Nothing to do. */

		z_sched_spinlock_unlock(key);
		return;
	}

	z_thread_halt(thread, key, false);

	SYS_PORT_TRACING_OBJ_FUNC_EXIT(k_thread, suspend, thread);
}

#ifdef CONFIG_USERSPACE
static inline void z_vrfy_k_thread_suspend(k_tid_t thread)
{
	K_OOPS(K_SYSCALL_OBJ(thread, K_OBJ_THREAD));
	z_impl_k_thread_suspend(thread);
}
#include <zephyr/syscalls/k_thread_suspend_mrsh.c>
#endif /* CONFIG_USERSPACE */

void z_impl_k_thread_resume(k_tid_t thread)
{
	SYS_PORT_TRACING_OBJ_FUNC_ENTER(k_thread, resume, thread);

	k_spinlock_key_t key = z_sched_spinlock_lock();

	/* Do not try to resume a thread that was not suspended */
	if (unlikely(!z_is_thread_suspended(thread))) {
		z_sched_spinlock_unlock(key);
		return;
	}

	z_mark_thread_as_not_suspended(thread);

	/* A thread suspended by the interrupt handler that interrupted it
	 * is still the current thread of its CPU until the handler returns.
	 * That CPU selects it again when it leaves the handler: it must not
	 * be put in the run queue.
	 */
	if (z_smp_thread_active_elsewhere(thread) == NULL) {
		z_sched_ready_locked(thread);
	}

	z_reschedule_locked(key);

	SYS_PORT_TRACING_OBJ_FUNC_EXIT(k_thread, resume, thread);
}

#ifdef CONFIG_USERSPACE
static inline void z_vrfy_k_thread_resume(k_tid_t thread)
{
	K_OOPS(K_SYSCALL_OBJ(thread, K_OBJ_THREAD));
	z_impl_k_thread_resume(thread);
}
#include <zephyr/syscalls/k_thread_resume_mrsh.c>
#endif /* CONFIG_USERSPACE */

void z_impl_k_wakeup(k_tid_t thread)
{
	SYS_PORT_TRACING_OBJ_FUNC(k_thread, wakeup, thread);

	k_spinlock_key_t key = z_sched_spinlock_lock();

	if (z_is_thread_sleeping(thread)) {
		(void)z_try_abort_thread_timeout(thread);
		z_mark_thread_as_not_sleeping(thread);
		z_sched_ready_locked(thread);
		z_reschedule_locked(key);
	} else {
		z_sched_spinlock_unlock(key);
	}
}

#ifdef CONFIG_USERSPACE
static inline void z_vrfy_k_wakeup(k_tid_t thread)
{
	K_OOPS(K_SYSCALL_OBJ(thread, K_OBJ_THREAD));
	z_impl_k_wakeup(thread);
}
#include <zephyr/syscalls/k_wakeup_mrsh.c>
#endif /* CONFIG_USERSPACE */

void z_thread_abort(struct k_thread *thread)
{
	bool essential = z_is_thread_essential(thread);
	k_spinlock_key_t key = z_sched_spinlock_lock();

	if (z_is_thread_dead(thread)) {
		z_sched_spinlock_unlock(key);
		return;
	}

	z_thread_halt(thread, key, true);

	if (essential) {
		__ASSERT(!essential, "aborted essential thread %p", thread);
		k_panic();
	}
}

#if !defined(CONFIG_ARCH_HAS_THREAD_ABORT)
void z_impl_k_thread_abort(k_tid_t thread)
{
	SYS_PORT_TRACING_OBJ_FUNC_ENTER(k_thread, abort, thread);

	z_thread_abort(thread);

	__ASSERT_NO_MSG(z_is_thread_dead(thread));

	SYS_PORT_TRACING_OBJ_FUNC_EXIT(k_thread, abort, thread);
}
#endif /* !CONFIG_ARCH_HAS_THREAD_ABORT */

static int z_thread_epilogue(struct k_thread *thread, void **result)
{
	ARG_UNUSED(thread);
	ARG_UNUSED(result);

#ifdef CONFIG_THREAD_RESULT
	if (result != NULL) {
		*result = (void *)atomic_get(&thread->base.result);
	}
#endif
	/* the joiner may let go of the thread's memory: no signal operation holds it by then */
	while (z_sig_pinned(thread)) {
		k_sleep(K_TICKS(1));
	}
	/* the join is the thread's reap, unless its process still needs it */
	if (!z_process_leader_pinned(thread)) {
		z_thread_reap(thread, false);
	}

	return 0;
}

int z_impl_k_thread_rejoin(struct k_thread *thread, void **result, k_timeout_t timeout)
{
	if (thread == NULL) {
		return -EINVAL;
	}

	k_spinlock_key_t key = z_sched_spinlock_lock();
	int ret;
	bool do_epilogue = false;

	SYS_PORT_TRACING_OBJ_FUNC_ENTER(k_thread, join, thread, timeout);

#ifdef CONFIG_THREAD_DETACH
	if (k_thread_is_detached(thread)) {
		ret = -EINVAL;
	} else
#endif
	if (z_is_thread_dead(thread) && !z_is_thread_halting(thread)) {
		z_sched_switch_spin(thread);
		ret = 0;
	} else if (K_TIMEOUT_EQ(timeout, K_NO_WAIT)) {
		ret = -EBUSY;
	} else if ((thread == _current) ||
		   (thread->base.pended_on == &_current->join_queue)) {
		ret = -EDEADLK;
	} else {
		__ASSERT(!arch_is_in_isr(), "cannot join in ISR");
		z_sched_add_to_waitq_locked(_current, &thread->join_queue);
		(void)z_add_thread_timeout(_current, z_thread_timeout, timeout);

		SYS_PORT_TRACING_OBJ_FUNC_BLOCKING(k_thread, join, thread, timeout);
		ret = z_swap_locked(key);
		if (ret == 0) {
			ret = z_thread_epilogue(thread, result);
		}
		SYS_PORT_TRACING_OBJ_FUNC_EXIT(k_thread, join, thread, timeout, ret);

		return ret;
	}

	do_epilogue = (ret == 0);
	SYS_PORT_TRACING_OBJ_FUNC_EXIT(k_thread, join, thread, timeout, ret);

	z_sched_spinlock_unlock(key);

	if (do_epilogue) {
		ret = z_thread_epilogue(thread, result);
	}

	return ret;
}

int z_impl_k_thread_join(struct k_thread *thread, k_timeout_t timeout)
{
	return z_impl_k_thread_rejoin(thread, NULL, timeout);
}

#ifdef CONFIG_USERSPACE
/* Special case: don't oops if the thread is uninitialized.  This is because
 * the initialization bit does double-duty for thread objects; if false, means
 * the thread object is truly uninitialized, or the thread ran and exited for
 * some reason.
 *
 * Return true in this case indicating we should just do nothing and return
 * success to the caller.
 */
static bool thread_obj_validate(struct k_thread *thread)
{
	struct k_object *ko = k_object_find(thread);
	int ret = k_object_validate(ko, K_OBJ_THREAD, _OBJ_INIT_TRUE);

	switch (ret) {
	case 0:
		return false;
	case -EINVAL:
		/* a halting thread is not done until the scheduler has parked it */
		return (ko->flags & K_OBJ_FLAG_HALTING) == 0U;
	default:
#ifdef CONFIG_LOG
		k_object_dump_error(ret, thread, ko, K_OBJ_THREAD);
#endif /* CONFIG_LOG */
		/* ret is a non-zero error code here (the 0 and -EINVAL cases
		 * are handled above), so this branch must always oops. Passing
		 * ret as the "verify" expression would treat the failure code as
		 * success and fall through to CODE_UNREACHABLE; verify ret == 0
		 * so the oops is actually raised.
		 */
		K_OOPS(K_SYSCALL_VERIFY_MSG(ret == 0, "access denied"));
	}
	CODE_UNREACHABLE; /* LCOV_EXCL_LINE */
}

static inline int z_vrfy_k_thread_join(struct k_thread *thread,
				       k_timeout_t timeout)
{
	if (thread_obj_validate(thread)) {
#ifdef CONFIG_THREAD_DETACH
		if (thread->base.detached) {
			return -EINVAL;
		}
#endif
		return z_thread_epilogue(thread, NULL);
	}

	return z_impl_k_thread_join(thread, timeout);
}
#include <zephyr/syscalls/k_thread_join_mrsh.c>

static inline int z_vrfy_k_thread_rejoin(struct k_thread *thread, void **result,
					 k_timeout_t timeout)
{
	if (result != NULL) {
		K_OOPS(K_SYSCALL_MEMORY_WRITE(result, sizeof(*result)));
	}

	if (thread_obj_validate(thread)) {
#ifdef CONFIG_THREAD_DETACH
		if (thread->base.detached) {
			return -EINVAL;
		}
#endif
		return z_thread_epilogue(thread, result);
	}

	return z_impl_k_thread_rejoin(thread, result, timeout);
}
#include <zephyr/syscalls/k_thread_rejoin_mrsh.c>

static inline void z_vrfy_k_thread_abort(k_tid_t thread)
{
	if (thread_obj_validate(thread)) {
		return;
	}

	K_OOPS(K_SYSCALL_VERIFY_MSG(!z_is_thread_essential(thread),
				    "aborting essential thread %p", thread));

	z_impl_k_thread_abort((struct k_thread *)thread);
}
#include <zephyr/syscalls/k_thread_abort_mrsh.c>
#endif /* CONFIG_USERSPACE */

bool k_can_yield(void)
{
	return !(k_is_pre_kernel() || k_is_in_isr() || !arch_cpu_irqs_are_enabled() ||
		 z_is_idle_thread_object(_current));
}

void z_impl_k_yield(void)
{
	__ASSERT(!arch_is_in_isr(), "");

	SYS_PORT_TRACING_FUNC(k_thread, yield);

	z_sched_yield();
}

#ifdef CONFIG_USERSPACE
static inline void z_vrfy_k_yield(void)
{
	z_impl_k_yield();
}
#include <zephyr/syscalls/k_yield_mrsh.c>
#endif /* CONFIG_USERSPACE */


#if defined(CONFIG_USERSPACE) && defined(CONFIG_THREAD_RESULT)
void z_vrfy_k_thread_result_set(void *result)
{
	return z_impl_k_thread_result_set(result);
}
#include <zephyr/syscalls/k_thread_result_set_mrsh.c>

void *z_vrfy_k_thread_result_get(void)
{
	return z_impl_k_thread_result_get();
}
#include <zephyr/syscalls/k_thread_result_get_mrsh.c>
#endif

#ifdef CONFIG_THREAD_CANCEL
static void z_thread_cancel_deliver_pending(k_tid_t tid)
{
	if (atomic_get(&tid->base.cancel_pending) == 0) {
		return;
	}

	if (!z_thread_cancel_is_enabled(tid)) {
		return;
	}

	if (z_thread_cancel_is_async(tid)) {
		z_thread_cancel_arm(tid);
	} else if (tid == _current) {
		(void)z_thread_cancel_try_actuate();
	}
}

#ifdef CONFIG_THREAD_CANCEL_TLS
Z_THREAD_LOCAL atomic_t z_tls_cancel_pending;

/*
 * Static TLS places a variable at the same offset from the thread pointer in every
 * thread, and thread->tls is that thread's thread pointer value.
 */
static void thread_cancel_tls_set(k_tid_t tid)
{
	static ptrdiff_t offset;
	static bool offset_valid;

	if (!offset_valid) {
		offset = (intptr_t)&z_tls_cancel_pending - (intptr_t)_current->tls;
		offset_valid = true;
	}

	if (tid->tls != 0) {
		*(volatile atomic_t *)((intptr_t)tid->tls + offset) = 1;
	}
}
#else
#define thread_cancel_tls_set(tid) do { } while (false)
#endif /* CONFIG_THREAD_CANCEL_TLS */

int z_impl_k_thread_cancel(k_tid_t tid)
{
	if (tid == NULL) {
		return -ESRCH;
	}

	const uint32_t invalid_states = _THREAD_DUMMY | _THREAD_DEAD | _THREAD_ABORTING;

	k_spinlock_key_t key = k_spin_lock(&_sched_spinlock);

	if ((tid->base.thread_state & invalid_states) != 0) {
		k_spin_unlock(&_sched_spinlock, key);
		return -ESRCH;
	}

	/* the result becomes K_THREAD_CANCELLED when the request actuates, not when it is made */
	const bool first = atomic_cas(&tid->base.cancel_pending, 0, 1);

	if (first) {
		atomic_inc(&z_syscall_work_pending);
		thread_cancel_tls_set(tid);
	}

	const bool deliver_async = first && z_thread_cancel_is_async(tid) &&
				   z_thread_cancel_is_enabled(tid);

	k_spin_unlock(&_sched_spinlock, key);

	if (deliver_async) {
		/* actuated when the target next returns from a system call */
		z_thread_cancel_arm(tid);
	}

	return 0;
}

#ifdef CONFIG_USERSPACE
int z_vrfy_k_thread_cancel(k_tid_t tid)
{
	struct k_object *const ko = k_object_find(tid);
	const int oret = k_object_validate(ko, K_OBJ_THREAD, _OBJ_INIT_TRUE);

	if (oret == -EINVAL) {
		return -ESRCH;
	}

	K_OOPS(K_SYSCALL_VERIFY_MSG(oret == 0, "access denied"));

	return z_impl_k_thread_cancel(tid);
}
#include <zephyr/syscalls/k_thread_cancel_mrsh.c>
#endif

void z_impl_k_thread_cancel_qstate(bool *new_state, bool *old_state)
{
	bool enabled = z_thread_cancel_is_enabled(_current);

	if (new_state != NULL) {
		if (*new_state) {
			_current->base.user_options &= ~K_CANCEL_DISABLED;
			z_thread_cancel_deliver_pending(_current);
		} else {
			_current->base.user_options |= K_CANCEL_DISABLED;
		}
	}

	if (old_state != NULL) {
		*old_state = enabled;
	}
}

#ifdef CONFIG_USERSPACE
void z_vrfy_k_thread_cancel_qstate(bool *new_state, bool *old_state)
{
	if (new_state != NULL) {
		K_OOPS(K_SYSCALL_MEMORY_READ(new_state, sizeof(*new_state)));
	}
	if (old_state != NULL) {
		K_OOPS(K_SYSCALL_MEMORY_WRITE(old_state, sizeof(*old_state)));
	}

	z_impl_k_thread_cancel_qstate(new_state, old_state);
}
#include <zephyr/syscalls/k_thread_cancel_qstate_mrsh.c>
#endif

void z_impl_k_thread_cancel_qtype(bool *new_type, bool *old_type)
{
	const bool async = (_current->base.user_options & K_CANCEL_ASYNC) != 0;

	if (new_type != NULL) {
		if (*new_type) {
			_current->base.user_options |= K_CANCEL_ASYNC;
			z_thread_cancel_deliver_pending(_current);
		} else {
			_current->base.user_options &= ~K_CANCEL_ASYNC;
		}
	}

	if (old_type != NULL) {
		*old_type = async;
	}
}

#ifdef CONFIG_USERSPACE
void z_vrfy_k_thread_cancel_qtype(bool *new_type, bool *old_type)
{
	if (new_type != NULL) {
		K_OOPS(K_SYSCALL_MEMORY_READ(new_type, sizeof(*new_type)));
	}
	if (old_type != NULL) {
		K_OOPS(K_SYSCALL_MEMORY_WRITE(old_type, sizeof(*old_type)));
	}

	z_impl_k_thread_cancel_qtype(new_type, old_type);
}
#include <zephyr/syscalls/k_thread_cancel_qtype_mrsh.c>
#endif

void z_impl_k_thread_testcancel(void)
{
	z_syscall_cancel_check();
}

#ifdef CONFIG_USERSPACE
void z_vrfy_k_thread_testcancel(void)
{
	z_impl_k_thread_testcancel();
}
#include <zephyr/syscalls/k_thread_testcancel_mrsh.c>
#endif

#endif /* CONFIG_THREAD_CANCEL */

#ifdef CONFIG_THREAD_DETACH
int z_impl_k_thread_detach(struct k_thread *th)
{
	int ret = 0;
	__maybe_unused bool destroy = false;

	if (th == NULL) {
		return -EINVAL;
	}

	K_SPINLOCK(&_sched_spinlock) {
		if (th->base.detached) {
			ret = -EINVAL;
			K_SPINLOCK_BREAK;
		}

		th->base.detached = true;

		/* a thread that is already dead is reaped by its detach */
		destroy = z_is_thread_dead(th);
	}

	if (destroy && !z_process_leader_pinned(th)) {
		z_thread_reap(th, false);
	}

	return ret;
}

#ifdef CONFIG_USERSPACE
int z_vrfy_k_thread_detach(struct k_thread *th)
{
	if (thread_obj_validate(th)) {
#ifdef CONFIG_SYS_THREAD
		return sys_thread_destroy(th);
#else
		return -EINVAL;
#endif
	}

	return z_impl_k_thread_detach(th);
}
#include <zephyr/syscalls/k_thread_detach_mrsh.c>
#endif /* CONFIG_USERSPACE */

bool z_impl_k_thread_is_detached(struct k_thread *thread)
{
	if (thread == NULL) {
		return false;
	}

	return thread->base.detached;
}

#ifdef CONFIG_USERSPACE
bool z_vrfy_k_thread_is_detached(struct k_thread *thread)
{
	K_OOPS(K_SYSCALL_OBJ(thread, K_OBJ_THREAD));
	return z_impl_k_thread_is_detached(thread);
}
#include <zephyr/syscalls/k_thread_is_detached_mrsh.c>
#endif /* CONFIG_USERSPACE */

#endif /* CONFIG_THREAD_DETACH */

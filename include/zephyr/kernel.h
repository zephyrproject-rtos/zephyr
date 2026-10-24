/*
 * Copyright (c) 2016, Wind River Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 *
 * @brief Public kernel APIs.
 */

#ifndef ZEPHYR_INCLUDE_KERNEL_H_
#define ZEPHYR_INCLUDE_KERNEL_H_

#if !defined(_ASMLANGUAGE)
#include <zephyr/kernel_includes.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <zephyr/toolchain.h>
#include <zephyr/tracing/tracing_macros.h>
#include <zephyr/sleep.h>
#include <zephyr/sys/mem_stats.h>
#include <zephyr/sys/iterable_sections.h>
#include <zephyr/sys/ring_buffer.h>
#include <zephyr/sys/thread.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Zephyr currently assumes the size of a couple standard types to simplify
 * print string formats. Let's make sure this doesn't change without notice.
 */
BUILD_ASSERT(sizeof(int32_t) == sizeof(int));
BUILD_ASSERT(sizeof(int64_t) == sizeof(long long));
BUILD_ASSERT(sizeof(intptr_t) == sizeof(long));

/**
 * @brief Kernel APIs
 * @defgroup kernel_apis Kernel APIs
 * @since 1.0
 * @version 1.0.0
 * @{
 * @}
 */

/**
 * @brief Wildcard used to match any thread.
 *
 * Can be used wherever a thread identifier is expected but any thread is
 * acceptable, such as the source or target thread of a mailbox message.
 *
 * @ingroup kernel_apis
 */
#define K_ANY NULL

#if (CONFIG_NUM_COOP_PRIORITIES + CONFIG_NUM_PREEMPT_PRIORITIES) == 0
#error Zero available thread priorities defined!
#endif

/**
 * @addtogroup thread_apis
 * @{
 */

/**
 * @brief Compute a cooperative thread priority.
 *
 * Cooperative priorities are negative thread priority values; the lower the
 * value, the higher the priority.
 *
 * @param x Priority level within the cooperative range, from 0 (highest) to
 *          @kconfig{CONFIG_NUM_COOP_PRIORITIES} - 1 (lowest).
 * @return Thread priority value usable with thread creation APIs.
 */
#define K_PRIO_COOP(x) (-(CONFIG_NUM_COOP_PRIORITIES - (x)))

/**
 * @brief Compute a preemptible thread priority.
 *
 * Preemptible priorities are non-negative thread priority values; the lower
 * the value, the higher the priority.
 *
 * @param x Priority level within the preemptible range, from 0 (highest) to
 *          @kconfig{CONFIG_NUM_PREEMPT_PRIORITIES} - 1 (lowest).
 * @return Thread priority value usable with thread creation APIs.
 */
#define K_PRIO_PREEMPT(x) (x)

/** Highest (most urgent) thread priority value. */
#define K_HIGHEST_THREAD_PRIO (-CONFIG_NUM_COOP_PRIORITIES)
/** Lowest (least urgent) thread priority value, used by the idle thread. */
#define K_LOWEST_THREAD_PRIO CONFIG_NUM_PREEMPT_PRIORITIES
/** Priority of the idle thread. */
#define K_IDLE_PRIO K_LOWEST_THREAD_PRIO
/** Highest priority usable by application threads. */
#define K_HIGHEST_APPLICATION_THREAD_PRIO (K_HIGHEST_THREAD_PRIO)
/** Lowest priority usable by application threads. */
#define K_LOWEST_APPLICATION_THREAD_PRIO (K_LOWEST_THREAD_PRIO - 1)

/** @} */

#ifdef CONFIG_POLL
#define Z_POLL_EVENT_OBJ_INIT(obj) \
	.poll_events = SYS_DLIST_STATIC_INIT(&obj.poll_events),
#define Z_DECL_POLL_EVENT sys_dlist_t poll_events;
#else
#define Z_POLL_EVENT_OBJ_INIT(obj)
#define Z_DECL_POLL_EVENT
#endif

struct k_thread;
struct k_mutex;
struct k_sem;
struct k_msgq;
struct k_mbox;
struct k_pipe;
struct k_queue;
struct k_fifo;
struct k_lifo;
struct k_stack;
struct k_mem_slab;
struct k_timer;
struct k_poll_event;
struct k_poll_signal;
struct k_mem_domain;
struct k_mem_partition;
struct k_futex;
struct k_event;

/**
 * @brief Types of execution contexts.
 *
 * @ingroup kernel_apis
 */
enum execution_context_types {
	K_ISR = 0,        /**< Executing in an interrupt service routine. */
	K_COOP_THREAD,    /**< Executing in a cooperative thread. */
	K_PREEMPT_THREAD, /**< Executing in a preemptible thread. */
};

/* private, used by k_poll and k_work_poll */
struct k_work_poll;
typedef int (*_poller_cb_t)(struct k_poll_event *event, uint32_t state);

/**
 * @addtogroup thread_apis
 * @{
 */

/**
 * @brief Resets thread longest frame usage data for specified thread
 *
 * This routine resets the longest frame value statistic
 * after printing to zero, enabling observation of the
 * longest frame from the most recent interval rather than
 * the longest frame since startup.
 *
 * @param thread Pointer to the thread to reset counter.
 *
 * @note @kconfig{CONFIG_THREAD_ANALYZER_LONG_FRAME_PER_INTERVAL} must
 * be set for this function to be effective.
 */
static inline void
	k_thread_runtime_stats_longest_frame_reset(__maybe_unused struct k_thread *thread)
{
#ifdef CONFIG_SCHED_THREAD_USAGE_ANALYSIS
	thread->base.usage.longest = 0ULL;
#endif
}

/**
 * @brief Callback type used by thread iteration functions.
 *
 * @param thread Thread currently being visited by the iteration.
 * @param user_data User data passed to the iteration function.
 */
typedef void (*k_thread_user_cb_t)(const struct k_thread *thread,
				   void *user_data);

/**
 * @brief Iterate over all the threads in the system.
 *
 * This routine iterates over all the threads in the system and
 * calls the user_cb function for each thread.
 *
 * @param user_cb Pointer to the user callback function.
 * @param user_data Pointer to user data.
 *
 * @note @kconfig{CONFIG_THREAD_MONITOR} must be set for this function
 * to be effective.
 * @note This API uses @ref k_spin_lock to protect the _kernel.threads
 * list which means creation of new threads and terminations of existing
 * threads are blocked until this API returns.
 */
void k_thread_foreach(k_thread_user_cb_t user_cb, void *user_data);

/**
 * @brief Iterate over all the threads in running on specified cpu.
 *
 * This function is does otherwise the same thing as k_thread_foreach(),
 * but it only loops through the threads running on specified cpu only.
 * If CONFIG_SMP is not defined the implementation this is the same as
 * k_thread_foreach(), with an assert cpu == 0.
 *
 * @param cpu The filtered cpu number
 * @param user_cb Pointer to the user callback function.
 * @param user_data Pointer to user data.
 *
 * @note @kconfig{CONFIG_THREAD_MONITOR} must be set for this function
 * to be effective.
 * @note This API uses @ref k_spin_lock to protect the _kernel.threads
 * list which means creation of new threads and terminations of existing
 * threads are blocked until this API returns.
 */
#ifdef CONFIG_SMP
void k_thread_foreach_filter_by_cpu(unsigned int cpu,
				    k_thread_user_cb_t user_cb, void *user_data);
#else
static inline
void k_thread_foreach_filter_by_cpu(unsigned int cpu,
				    k_thread_user_cb_t user_cb, void *user_data)
{
	__ASSERT(cpu == 0, "cpu filter out of bounds");
	ARG_UNUSED(cpu);
	k_thread_foreach(user_cb, user_data);
}
#endif

/**
 * @brief Iterate over all the threads in the system without locking.
 *
 * This routine works exactly the same like @ref k_thread_foreach
 * but unlocks interrupts when user_cb is executed.
 *
 * @param user_cb Pointer to the user callback function.
 * @param user_data Pointer to user data.
 *
 * @note @kconfig{CONFIG_THREAD_MONITOR} must be set for this function
 * to be effective.
 * @note This API uses @ref k_spin_lock only when accessing the _kernel.threads
 * queue elements. It unlocks it during user callback function processing.
 * If a new task is created when this @c foreach function is in progress,
 * the added new task would not be included in the enumeration.
 * If a task is aborted during this enumeration, there would be a race here
 * and there is a possibility that this aborted task would be included in the
 * enumeration.
 * @note If the task is aborted and the memory occupied by its @c k_thread
 * structure is reused when this @c k_thread_foreach_unlocked is in progress
 * it might even lead to the system behave unstable.
 * This function may never return, as it would follow some @c next task
 * pointers treating given pointer as a pointer to the k_thread structure
 * while it is something different right now.
 * Do not reuse the memory that was occupied by k_thread structure of aborted
 * task if it was aborted after this function was called in any context.
 */
void k_thread_foreach_unlocked(
	k_thread_user_cb_t user_cb, void *user_data);

/**
 * @brief Iterate over the threads in running on current cpu without locking.
 *
 * This function does otherwise the same thing as
 * k_thread_foreach_unlocked(), but it only loops through the threads
 * running on specified cpu. If CONFIG_SMP is not defined the
 * implementation this is the same as k_thread_foreach_unlocked(), with an
 * assert requiring cpu == 0.
 *
 * @param cpu The filtered cpu number
 * @param user_cb Pointer to the user callback function.
 * @param user_data Pointer to user data.
 *
 * @note @kconfig{CONFIG_THREAD_MONITOR} must be set for this function
 * to be effective.
 * @note This API uses @ref k_spin_lock only when accessing the _kernel.threads
 * queue elements. It unlocks it during user callback function processing.
 * If a new task is created when this @c foreach function is in progress,
 * the added new task would not be included in the enumeration.
 * If a task is aborted during this enumeration, there would be a race here
 * and there is a possibility that this aborted task would be included in the
 * enumeration.
 * @note If the task is aborted and the memory occupied by its @c k_thread
 * structure is reused when this @c k_thread_foreach_unlocked is in progress
 * it might even lead to the system behave unstable.
 * This function may never return, as it would follow some @c next task
 * pointers treating given pointer as a pointer to the k_thread structure
 * while it is something different right now.
 * Do not reuse the memory that was occupied by k_thread structure of aborted
 * task if it was aborted after this function was called in any context.
 */
#ifdef CONFIG_SMP
void k_thread_foreach_unlocked_filter_by_cpu(unsigned int cpu,
					     k_thread_user_cb_t user_cb, void *user_data);
#else
static inline
void k_thread_foreach_unlocked_filter_by_cpu(unsigned int cpu,
					     k_thread_user_cb_t user_cb, void *user_data)
{
	__ASSERT(cpu == 0, "cpu filter out of bounds");
	ARG_UNUSED(cpu);
	k_thread_foreach_unlocked(user_cb, user_data);
}
#endif

/** @} */

/**
 * @defgroup thread_apis Thread APIs
 * @ingroup kernel_apis
 * @{
 */

#endif /* !_ASMLANGUAGE */


/*
 * Thread user options. May be needed by assembly code. Common part uses low
 * bits, arch-specific use high bits.
 */

/**
 * @brief system thread that must not abort
 * */
#define K_ESSENTIAL (BIT(0))

/**
 * @cond INTERNAL_HIDDEN
 */
#define K_FP_IDX 1
/**
 * INTERNAL_HIDDEN @endcond
 */
/**
 * @brief FPU registers are managed by context switch
 *
 * @details
 * This option indicates that the thread uses the CPU's floating point
 * registers. This instructs the kernel to take additional steps to save
 * and restore the contents of these registers when scheduling the thread.
 * No effect if @kconfig{CONFIG_FPU_SHARING} is not enabled.
 */
#define K_FP_REGS (BIT(K_FP_IDX))

/**
 * @brief user mode thread
 *
 * This thread has dropped from supervisor mode to user mode and consequently
 * has additional restrictions
 */
#define K_USER (BIT(2))

/**
 * @brief Inherit Permissions
 *
 * @details
 * Indicates that the thread being created should inherit all kernel object
 * permissions from the thread that created it. No effect if
 * @kconfig{CONFIG_USERSPACE} is not enabled.
 */
#define K_INHERIT_PERMS (BIT(3))

/**
 * @brief Callback item state
 *
 * @details
 * This is a single bit of state reserved for "callback manager"
 * utilities (p4wq initially) who need to track operations invoked
 * from within a user-provided callback they have been invoked.
 * Effectively it serves as a tiny bit of zero-overhead TLS data.
 */
#define K_CALLBACK_STATE (BIT(4))

/**
 * @cond INTERNAL_HIDDEN
 */
#define K_DSP_IDX 13
/**
 * INTERNAL_HIDDEN @endcond
 */
/**
 * @brief DSP registers are managed by context switch
 *
 * @details
 * This option indicates that the thread uses the CPU's DSP registers.
 * This instructs the kernel to take additional steps to save and
 * restore the contents of these registers when scheduling the thread.
 * No effect if @kconfig{CONFIG_DSP_SHARING} is not enabled.
 */
#define K_DSP_REGS (BIT(K_DSP_IDX))

/**
 * @cond INTERNAL_HIDDEN
 */
#define K_AGU_IDX 14
/**
 * INTERNAL_HIDDEN @endcond
 */
/**
 * @brief AGU registers are managed by context switch
 *
 * @details
 * This option indicates that the thread uses the ARC processor's XY
 * memory and DSP feature. Often used with @kconfig{CONFIG_ARC_AGU_SHARING}.
 * No effect if @kconfig{CONFIG_ARC_AGU_SHARING} is not enabled.
 */
#define K_AGU_REGS (BIT(K_AGU_IDX))

/**
 * @brief FP and SSE registers are managed by context switch on x86
 *
 * @details
 * This option indicates that the thread uses the x86 CPU's floating point
 * and SSE registers. This instructs the kernel to take additional steps to
 * save and restore the contents of these registers when scheduling
 * the thread. No effect if @kconfig{CONFIG_X86_SSE} is not enabled.
 */
#define K_SSE_REGS (BIT(15))

/**
 * @brief Asynchronous cancellation for thread
 *
 * This option indicates that the thread may be cancelled asynchronously.
 *
 * @note Asynchronous cancellation is not yet implemented. All thread cancellation is deferred.
 */
#define K_CANCEL_ASYNC (BIT(9))

/**
 * @brief Cancellation disabled for thread
 *
 * This option indicates that cancellation requests stay pending until the thread enables
 * cancellation again with @ref k_thread_cancel_setstate.
 */
#define K_CANCEL_DISABLED (BIT(10))

/**
 * @brief Detached thread
 *
 * This option indicates that the thread is detached. Detached threads
 * are not joinable. This option has no effect if @kconfig{CONFIG_THREAD_DETACH}
 * is not enabled.
 */
#define K_DETACHED (BIT(8))

/* end - thread options */

#if !defined(_ASMLANGUAGE)
/**
 * @brief Dynamically allocate a thread stack.
 *
 * Dynamically allocate a thread stack either from the system pool of thread stacks of
 * size @kconfig{CONFIG_SYS_THREAD_STACK_SIZE}.
 *
 * @note When no longer required, thread stacks allocated with
 * `k_thread_stack_alloc()` must be freed with @ref k_thread_stack_free to
 * avoid leaking memory.
 *
 * @param size Stack size in bytes.
 * @param flags Stack creation flags, or 0.
 *
 * @retval non-NULL the allocated thread stack on success
 * @retval NULL on failure.
 *
 * Relevant stack creation flags include:
 * - @ref K_USER allocate a userspace thread (requires @kconfig{CONFIG_USERSPACE})
 *
 * @deprecated Use @ref sys_thread_stack_alloc instead.
 * @see @kconfig{CONFIG_SYS_THREAD}
 */
static inline k_thread_stack_t *k_thread_stack_alloc(size_t size, uint32_t flags)
{
#ifdef CONFIG_SYS_THREAD
	k_thread_stack_t *stack;
	uint32_t stack_size = size;

	if (sys_thread_stack_alloc(&stack, &stack_size, 0, flags) < 0) {
		return NULL;
	}

	return stack;
#else
	ARG_UNUSED(size);
	ARG_UNUSED(flags);
	return NULL;
#endif
}

/**
 * @brief Free a dynamically allocated thread stack.
 *
 * @param stack Pointer to the thread stack.
 *
 * @retval 0 on success.
 * @retval -EBUSY if the thread stack is in use.
 * @retval -EINVAL if @p stack is invalid.
 * @retval -ENOSYS if dynamic thread stack allocation is disabled
 *
 * @deprecated Use @ref sys_thread_stack_destroy instead.
 * @see @kconfig{CONFIG_SYS_THREAD}
 */
static inline int k_thread_stack_free(k_thread_stack_t *stack)
{
#ifdef CONFIG_SYS_THREAD
	return sys_thread_stack_destroy(stack);
#else
	return (stack == NULL) ? -EINVAL : -ENOTSUP;
#endif
}

/**
 * @brief Create a thread.
 *
 * This routine initializes a thread, then schedules it for execution.
 *
 * The new thread may be scheduled for immediate execution or a delayed start.
 * If the newly spawned thread does not have a delayed start the kernel
 * scheduler may preempt the current thread to allow the new thread to
 * execute.
 *
 * Thread options are architecture-specific, and can include K_ESSENTIAL,
 * K_FP_REGS, and K_SSE_REGS. Multiple options may be specified by separating
 * them using "|" (the logical OR operator).
 *
 * Stack objects passed to this function may be statically allocated with
 * either of these macros in order to be portable:
 *
 * - K_THREAD_STACK_DEFINE() - For stacks that may support either user or
 *   supervisor threads.
 * - K_KERNEL_STACK_DEFINE() - For stacks that may support supervisor
 *   threads only. These stacks use less memory if CONFIG_USERSPACE is
 *   enabled.
 *
 * Alternatively, the stack may be dynamically allocated using
 * @ref k_thread_stack_alloc.
 *
 * The stack_size parameter has constraints. It must either be:
 *
 * - The original size value passed to K_THREAD_STACK_DEFINE() or
 *   K_KERNEL_STACK_DEFINE()
 * - The return value of K_THREAD_STACK_SIZEOF(stack) if the stack was
 *   defined with K_THREAD_STACK_DEFINE()
 * - The return value of K_KERNEL_STACK_SIZEOF(stack) if the stack was
 *   defined with K_KERNEL_STACK_DEFINE().
 *
 * Using other values, or sizeof(stack) may produce undefined behavior.
 *
 * @param new_thread Pointer to uninitialized struct k_thread
 * @param stack Pointer to the stack space.
 * @param stack_size Stack size in bytes.
 * @param entry Thread entry function.
 * @param p1 1st entry point parameter.
 * @param p2 2nd entry point parameter.
 * @param p3 3rd entry point parameter.
 * @param prio Thread priority.
 * @param options Thread options.
 * @param delay Scheduling delay, or K_NO_WAIT (for no delay).
 *
 * @return ID of new thread.
 *
 */
__syscall k_tid_t k_thread_create(struct k_thread *new_thread,
				  k_thread_stack_t *stack,
				  size_t stack_size,
				  k_thread_entry_t entry,
				  void *p1, void *p2, void *p3,
				  int prio, uint32_t options, k_timeout_t delay);

#if defined(CONFIG_THREAD_RESULT) || defined(__DOXYGEN__)
/**
 * @brief Set the result of the currently running thread.
 *
 * Zephyr threads do not natively support a result ("return value") since the
 * @ref k_thread_entry_t is a void function. Until that function signature is changed, this API
 * allows a thread to manually set the result of the currently running thread to @p result.
 *
 * The result can then be retrieved by other threads using @ref k_thread_rejoin.
 *
 * @param[in] result Pointer value to set as the thread's result.
 *
 * @see @kconfig{CONFIG_THREAD_RESULT}
 */
__syscall void k_thread_result_set(void *result);

static inline void z_impl_k_thread_result_set(void *result)
{
	atomic_set(&_current->base.result, (atomic_val_t)result);
}

/**
 * @cond INTERNAL_HIDDEN
 */
/*
 * This function should not be used directly. It is only temporarily required until
 * `k_thread_entry_t` can be updated to return `void *` so that
 * `k_thread_exit(entry(p1, p2, p3))` can be used for graceful thread termination in
 * thread_entry.c. Production code should use always `k_thread_rejoin()` to obtain
 * the result of a thread.
 */
__syscall void *k_thread_result_get(void);

static inline void *z_impl_k_thread_result_get(void)
{
	return (void *)atomic_get(&_current->base.result);
}
/**
 * INTERNAL_HIDDEN @endcond
 */
#endif

/**
 * @brief Drop a thread's privileges permanently to user mode
 *
 * This allows a supervisor thread to be re-used as a user thread.
 * This function does not return, but control will transfer to the provided
 * entry point as if this was a new user thread.
 *
 * The implementation ensures that the stack buffer contents are erased.
 * Any thread-local storage will be reverted to a pristine state.
 *
 * Memory domain membership, resource pool assignment, kernel object
 * permissions, priority, and thread options are preserved.
 *
 * A common use of this function is to re-use the main thread as a user thread
 * once all supervisor mode-only tasks have been completed.
 *
 * @param entry Function to start executing from
 * @param p1 1st entry point parameter
 * @param p2 2nd entry point parameter
 * @param p3 3rd entry point parameter
 */
FUNC_NORETURN void k_thread_user_mode_enter(k_thread_entry_t entry,
						   void *p1, void *p2,
						   void *p3);

/**
 * @brief Grant a thread access to a set of kernel objects
 *
 * This is a convenience function. For the provided thread, grant access to
 * the remaining arguments, which must be pointers to kernel objects.
 *
 * The thread object must be initialized (i.e. running). The objects don't
 * need to be.
 * Note that NULL shouldn't be passed as an argument.
 *
 * @param thread Thread to grant access to objects
 * @param ... list of kernel object pointers
 */
#define k_thread_access_grant(thread, ...) \
	FOR_EACH_FIXED_ARG(k_object_access_grant, (;), (thread), __VA_ARGS__)

/**
 * @brief Assign a resource memory pool to a thread
 *
 * By default, threads have no resource pool assigned unless their parent
 * thread has a resource pool, in which case it is inherited. Multiple
 * threads may be assigned to the same memory pool.
 *
 * Changing a thread's resource pool will not migrate allocations from the
 * previous pool.
 *
 * @param thread Target thread to assign a memory pool for resource requests.
 * @param heap Heap object to use for resources,
 *             or NULL if the thread should no longer have a memory pool.
 */
static inline void k_thread_heap_assign(struct k_thread *thread,
					struct k_heap *heap)
{
	thread->resource_pool = heap;
}

#if defined(CONFIG_INIT_STACKS) && defined(CONFIG_THREAD_STACK_INFO)
/**
 * @brief Obtain stack usage information for the specified thread
 *
 * User threads will need to have permission on the target thread object.
 *
 * Some hardware may prevent inspection of a stack buffer currently in use.
 * If this API is called from supervisor mode, on the currently running thread,
 * on a platform which selects @kconfig{CONFIG_NO_UNUSED_STACK_INSPECTION}, an
 * error will be generated.
 *
 * @param thread Thread to inspect stack information
 * @param unused_ptr Output parameter, filled in with the unused stack space
 *	of the target thread in bytes.
 * @return 0 on success
 * @return -EBADF Bad thread object (user mode only)
 * @return -EPERM No permissions on thread object (user mode only)
 * @return -ENOTSUP Forbidden by hardware policy
 * @return -EINVAL Thread is uninitialized or exited (user mode only), or the
 *	stack is not mapped when @kconfig{CONFIG_THREAD_STACK_MEM_MAPPED} is set
 * @return -EFAULT Bad memory address for unused_ptr (user mode only)
 */
__syscall int k_thread_stack_space_get(const struct k_thread *thread,
				       size_t *unused_ptr);

/**
 * @brief Set the unused stack threshold for a thread as a percentage
 *
 * This function sets the unused stack safety usage threshold for a thread as a
 * percentage of the specified thread's total stack size. When performing a
 * runtime stack safety usage check, if the thread's unused stack is detected
 * to be below this threshold, then a runtime stack safety usage hook will be
 * invoked. Setting this threshold to 0% disables the hook.
 *
 * @param thread Thread on which to set the threshold
 * @param pct Percentage of total stack size to use as threshold
 *
 * @retval 0 on success
 * @retval -EINVAL if @p pct exceeds 99%
 */
__syscall int k_thread_runtime_stack_unused_threshold_pct_set(struct k_thread *thread,
							      uint32_t pct);

/**
 * @brief Set the unused stack threshold for a thread as a number of bytes
 *
 * This function sets the unused stack safety usage threshold for a thread as a
 * number of bytes. When performing a runtime stack safety usage check, if the
 * thread's unused stack is detected to be below this threshold, then a runtime
 * stack safety usage hook will be invoked. Setting this threshold to 0 bytes
 * disables the hook.
 *
 * @param thread Thread on which to set the threshold
 * @param threshold Number of bytes to use as threshold
 *
 * @retval 0 on success
 * @retval -EINVAL if @p threshold exceeds stack size
 */
__syscall int k_thread_runtime_stack_unused_threshold_set(struct k_thread *thread,
							  size_t threshold);

/**
 * @brief Get the unused stack usage threshold (in bytes)
 *
 * This function retrieves the unused stack usage threshold for a thread as a
 * number of bytes. A value of 0 bytes indicates thread does not have an
 * unused stack usage threshold and that the runtime stack safety usage hook is
 * disabled for this thread.
 *
 * @param thread Thread from which to retrieve the threshold
 *
 * @return Unused stack threshold (in bytes)
 */
__syscall size_t k_thread_runtime_stack_unused_threshold_get(struct k_thread *thread);

/**
 * @brief Thread stack safety handler type
 *
 * This type defines the prototype for a custom thread stack safety handler.
 * The handler is invoked when a thread's unused stack space is detected to
 * have crossed below its configured threshold.
 *
 * @param thread Thread whose stack has crossed the safety threshold
 * @param unused_space Amount of unused stack space remaining
 * @param arg Pointer to user defined argument passed to the handler
 */
typedef void (*k_thread_stack_safety_handler_t)(const struct k_thread *thread,
						size_t unused_space, void *arg);

/**
 * @brief Run the full stack safety check on a thread
 *
 * This function scans the specified thread's stack to determine how much of it
 * remains unused. If the unused stack space is found to be less than the
 * thread's configured threshold then the specified handler is executed.
 *
 * @param thread Thread whose stack to check
 * @param unused_ptr Amount of unused stack space remaining
 * @param handler Custom handler to invoke if threshold crossed
 * @param arg Argument to pass to handler
 *
 * @return 0 on success, -ENOTSUP if forbidden by hardware policy
 */
int k_thread_runtime_stack_safety_full_check(const struct k_thread *thread,
					     size_t *unused_ptr,
					     k_thread_stack_safety_handler_t handler,
					     void *arg);

/**
 * @brief Run the an abbreviated stack safety check on a thread
 *
 * This function scans the specified thread's stack for evidence that it has
 * crossed its configured threshold of unused stack space. If this evidence is
 * found, the specified handler is executed.
 *
 * @param thread Thread whose stack to check
 * @param unused_ptr Amount of unused stack space remaining
 * @param handler Custom handler to invoke if threshold crossed
 * @param arg Argument to pass to handler
 *
 * @return 0 on success, -ENOTSUP if forbidden by hardware policy
 */
int k_thread_runtime_stack_safety_threshold_check(const struct k_thread *thread,
						  size_t *unused_ptr,
						  k_thread_stack_safety_handler_t handler,
						  void *arg);
#endif

#if (K_HEAP_MEM_POOL_SIZE > 0)
/**
 * @brief Assign the system heap as a thread's resource pool
 *
 * Similar to k_thread_heap_assign(), but the thread will use
 * the kernel heap to draw memory.
 *
 * Use with caution, as a malicious thread could perform DoS attacks on the
 * kernel heap.
 *
 * @param thread Target thread to assign the system heap for resource requests
 *
 */
void k_thread_system_pool_assign(struct k_thread *thread);
#endif /* (K_HEAP_MEM_POOL_SIZE > 0) */

/**
 * @brief Sleep until a thread exits
 *
 * The caller will be put to sleep until the target thread exits, either due
 * to being aborted, self-exiting, or taking a fatal error. This API returns
 * immediately if the thread isn't running.
 *
 * This API may only be called from ISRs with a K_NO_WAIT timeout,
 * where it can be useful as a predicate to detect when a thread has
 * aborted.
 *
 * @param thread Thread to wait to exit
 * @param timeout upper bound time to wait for the thread to exit.
 * @retval 0 success, target thread has exited or wasn't running
 * @retval -EBUSY returned without waiting
 * @retval -EAGAIN waiting period timed out
 * @retval -EDEADLK target thread is joining on the caller, or target thread
 *                  is the caller
 */
__syscall int k_thread_join(struct k_thread *thread, k_timeout_t timeout);

/**
 * @brief Sleep until a thread exits, saving the thread's result
 *
 * The caller will be put to sleep until the target thread exits, either due
 * to being aborted, self-exiting, or taking a fatal error. This API returns
 * immediately if the thread isn't running.
 *
 * This API may only be called from ISRs with a K_NO_WAIT timeout,
 * where it can be useful as a predicate to detect when a thread has
 * aborted.
 *
 * This API is slightly different than @ref k_thread_join in that it also
 * saves the target thread's result (return value) in @p result if
 * @kconfig{CONFIG_THREAD_RESULT} is enabled.
 *
 * @note If @kconfig{CONFIG_THREAD_RESULT} is not enabled, the @p result
 * parameter is ignored, and this function behaves identically to
 * @ref k_thread_join.
 *
 * @param thread Thread to wait to exit
 * @param result Pointer to location to store the thread's result.
 * @param timeout upper bound time to wait for the thread to exit.
 * @retval 0 success, target thread has exited or wasn't running
 * @retval -EBUSY returned without waiting
 * @retval -EAGAIN waiting period timed out
 * @retval -EDEADLK target thread is joining on the caller, or target thread
 *                  is the caller
 */
__syscall int k_thread_rejoin(struct k_thread *thread, void **result, k_timeout_t timeout);

#if defined(CONFIG_THREAD_DETACH) || defined(__DOXYGEN__)
/**
 * @brief Detach a thread.
 *
 * A detached thread cannot be joined.
 *
 * @param thread Thread to detach.
 * @retval 0 success
 * @retval -EINVAL thread is already detached
 */
__syscall int k_thread_detach(struct k_thread *thread);

/**
 * @brief Check whether a thread is detached.
 *
 * @param thread Thread to check.
 * @retval true thread is detached
 * @retval false thread is joinable
 */
__syscall bool k_thread_is_detached(struct k_thread *thread);
#endif /* defined(CONFIG_THREAD_DETACH) || defined(__DOXYGEN__) */



/**
 * @brief Cause the current thread to busy wait.
 *
 * This routine causes the current thread to execute a "do nothing" loop for
 * @a usec_to_wait microseconds.
 *
 * @note The clock used for the microsecond-resolution delay here may
 * be skewed relative to the clock used for system timeouts like
 * k_sleep().  For example k_busy_wait(1000) may take slightly more or
 * less time than k_sleep(K_MSEC(1)), with the offset dependent on
 * clock tolerances.
 *
 * @note In case when @kconfig{CONFIG_SYSTEM_CLOCK_SLOPPY_IDLE} and
 * @kconfig{CONFIG_PM} options are enabled, this function may not work.
 * The timer/clock used for delay processing may be disabled/inactive.
 */
__syscall void k_busy_wait(uint32_t usec_to_wait);

/**
 * @brief Check whether it is possible to yield in the current context.
 *
 * This routine checks whether the kernel is in a state where it is possible to
 * yield or call blocking API's. It should be used by code that needs to yield
 * to perform correctly, but can feasibly be called from contexts where that
 * is not possible. For example in the PRE_KERNEL initialization step, or when
 * being run from the idle thread.
 *
 * @return True if it is possible to yield in the current context, false otherwise.
 */
bool k_can_yield(void);

/**
 * @brief Yield the current thread.
 *
 * This routine causes the current thread to yield execution to another
 * thread of the same or higher priority. If there are no other ready threads
 * of the same or higher priority, the routine returns immediately.
 */
__syscall void k_yield(void);

/**
 * @brief Wake up a sleeping thread.
 *
 * This routine prematurely wakes up @a thread from sleeping.
 *
 * If @a thread is not currently sleeping, the routine has no effect.
 *
 * @param thread ID of thread to wake.
 */
__syscall void k_wakeup(k_tid_t thread);

/**
 * @brief Query thread ID of the current thread.
 *
 * This unconditionally queries the kernel via a system call.
 *
 * @note Use k_current_get() unless absolutely sure this is necessary.
 *       This should only be used directly where the thread local
 *       variable cannot be used or may contain invalid values
 *       if thread local storage (TLS) is enabled. If TLS is not
 *       enabled, this is the same as k_current_get().
 *
 * @return ID of current thread.
 */
__attribute_const__
__syscall k_tid_t k_sched_current_thread_query(void);

/**
 * @brief Test whether startup is in the before-main-task phase.
 *
 * This routine allows the caller to customize its actions, depending on
 * whether it being invoked before the kernel is fully active.
 *
 * @isr_ok
 *
 * @return true if invoked before post-kernel initialization
 * @return false if invoked during/after post-kernel initialization
 */
static inline bool k_is_pre_kernel(void)
{
	extern bool z_sys_post_kernel; /* in init.c */

	/*
	 * If called from userspace, it must be post kernel.
	 * This guard is necessary because z_sys_post_kernel memory
	 * is not accessible to user threads.
	 */
	if (k_is_user_context()) {
		return false;
	}

	/*
	 * Some compilers might optimize by pre-reading
	 * z_sys_post_kernel. This is absolutely not desirable.
	 * We are trying to avoid reading it if we are in user
	 * context as reading z_sys_post_kernel in user context
	 * will result in access fault. So add a compiler barrier
	 * here to stop that kind of optimizations.
	 */
	compiler_barrier();

	return !z_sys_post_kernel;
}

/**
 * @brief Get thread ID of the current thread.
 *
 * @return ID of current thread.
 *
 */
__attribute_const__
static inline k_tid_t k_current_get(void)
{
	__ASSERT(!k_is_pre_kernel(), "k_current_get called pre-kernel");

#ifdef CONFIG_CURRENT_THREAD_USE_TLS

	/* Thread-local cache of current thread ID, set in z_thread_entry() */
	extern Z_THREAD_LOCAL k_tid_t z_tls_current;

	return z_tls_current;
#else
	return k_sched_current_thread_query();
#endif
}

/**
 * @brief Test whether provided thread is user thread.
 *
 * @isr_ok
 *
 * @param thread Thread to test.
 *
 * @retval true if provided thread is user thread
 * @retval false if provided thread is not user thread
 */
static inline bool k_thread_is_user_thread(const struct k_thread *thread)
{
	return (thread->base.user_options & K_USER) != 0U;
}

/**
 * @brief Abort a thread.
 *
 * This routine permanently stops execution of @a thread. The thread is taken
 * off all kernel queues it is part of (i.e. the ready queue, the timeout
 * queue, or a kernel object wait queue). However, any kernel resources the
 * thread might currently own (such as mutexes or memory blocks) are not
 * released. If priority inheritance is enabled, the thread's held mutex
 * list will also be left in an inconsistent state. It is the responsibility
 * of the caller of this routine to ensure all necessary cleanup is performed.
 *
 * After k_thread_abort() returns, the thread is guaranteed not to be
 * running or to become runnable anywhere on the system.  Normally
 * this is done via blocking the caller (in the same manner as
 * k_thread_join()), but in interrupt context on SMP systems the
 * implementation is required to spin for threads that are running on
 * other CPUs.
 *
 * @param thread ID of thread to abort.
 */
__syscall void k_thread_abort(k_tid_t thread);

k_ticks_t z_timeout_expires(const struct _timeout *timeout);
k_ticks_t z_timeout_remaining(const struct _timeout *timeout);

#ifdef CONFIG_SYS_CLOCK_EXISTS

/**
 * @brief Get time when a thread wakes up, in system ticks
 *
 * This routine computes the system uptime when a waiting thread next
 * executes, in units of system ticks.  If the thread is not waiting,
 * it returns current system time.
 */
__syscall k_ticks_t k_thread_timeout_expires_ticks(const struct k_thread *thread);

static inline k_ticks_t z_impl_k_thread_timeout_expires_ticks(
						const struct k_thread *thread)
{
	return z_timeout_expires(&thread->base.timeout);
}

/**
 * @brief Get time remaining before a thread wakes up, in system ticks
 *
 * This routine computes the time remaining before a waiting thread
 * next executes, in units of system ticks.  If the thread is not
 * waiting, it returns zero.
 */
__syscall k_ticks_t k_thread_timeout_remaining_ticks(const struct k_thread *thread);

static inline k_ticks_t z_impl_k_thread_timeout_remaining_ticks(
						const struct k_thread *thread)
{
	return z_timeout_remaining(&thread->base.timeout);
}

#endif /* CONFIG_SYS_CLOCK_EXISTS */

/**
 * @cond INTERNAL_HIDDEN
 */
struct _static_thread_data {
	struct k_thread *init_thread;
	k_thread_stack_t *init_stack;
	unsigned int init_stack_size;
	k_thread_entry_t init_entry;
	void *init_p1;
	void *init_p2;
	void *init_p3;
	int init_prio;
	uint32_t init_options;
	const char *init_name;
#ifdef CONFIG_TIMER_READS_ITS_FREQUENCY_AT_RUNTIME
	int32_t init_delay_ms;
#else
	k_timeout_t init_delay;
#endif
};

#ifdef CONFIG_TIMER_READS_ITS_FREQUENCY_AT_RUNTIME
#define Z_THREAD_INIT_DELAY_INITIALIZER(ms) .init_delay_ms = (ms)
#define Z_THREAD_INIT_DELAY(thread) SYS_TIMEOUT_MS((thread)->init_delay_ms)
#else
#define Z_THREAD_INIT_DELAY_INITIALIZER(ms) .init_delay = SYS_TIMEOUT_MS(ms)
#define Z_THREAD_INIT_DELAY(thread) (thread)->init_delay
#endif

#define Z_THREAD_INITIALIZER(thread, stack, stack_size,           \
			    entry, p1, p2, p3,                   \
			    prio, options, delay, tname)         \
	{                                                        \
	.init_thread = (thread),				 \
	.init_stack = (stack),					 \
	.init_stack_size = (stack_size),                         \
	.init_entry = (k_thread_entry_t)entry,			 \
	.init_p1 = (void *)p1,                                   \
	.init_p2 = (void *)p2,                                   \
	.init_p3 = (void *)p3,                                   \
	.init_prio = (prio),                                     \
	.init_options = (options),                               \
	.init_name = STRINGIFY(tname),                           \
	Z_THREAD_INIT_DELAY_INITIALIZER(delay)			 \
	}

/*
 * Refer to K_THREAD_DEFINE() and K_KERNEL_THREAD_DEFINE() for
 * information on arguments.
 */
#define Z_THREAD_COMMON_DEFINE(name, stack_size,			\
			       entry, p1, p2, p3,			\
			       prio, options, delay)			\
	struct k_thread _k_thread_obj_##name;				\
	const STRUCT_SECTION_ITERABLE(_static_thread_data,		\
				_k_thread_data_##name) =		\
		Z_THREAD_INITIALIZER(&_k_thread_obj_##name,		\
				     _k_thread_stack_##name, stack_size,\
				     entry, p1, p2, p3, prio, options,	\
				     delay, name);			\
	__maybe_unused const k_tid_t name = (k_tid_t)&_k_thread_obj_##name
/**
 * INTERNAL_HIDDEN @endcond
 */

/**
 * @brief Statically define and initialize a thread.
 *
 * The thread may be scheduled for immediate execution or a delayed start.
 *
 * Thread options are architecture-specific, and can include K_ESSENTIAL,
 * K_FP_REGS, and K_SSE_REGS. Multiple options may be specified by separating
 * them using "|" (the logical OR operator).
 *
 * The ID of the thread can be accessed using:
 *
 * @code extern const k_tid_t <name>; @endcode
 *
 * @param name Name of the thread.
 * @param stack_size Stack size in bytes.
 * @param entry Thread entry function, see @ref k_thread_entry_t.
 * @param p1 1st entry point parameter.
 * @param p2 2nd entry point parameter.
 * @param p3 3rd entry point parameter.
 * @param prio Thread priority.
 * @param options Thread options.
 * @param delay Scheduling delay (in milliseconds), zero for no delay.
 *
 * @note Static threads with zero delay should not normally have
 * MetaIRQ priority levels.  This can preempt the system
 * initialization handling (depending on the priority of the main
 * thread) and cause surprising ordering side effects.  It will not
 * affect anything in the OS per se, but consider it bad practice.
 * Use a SYS_INIT() callback if you need to run code before entrance
 * to the application main().
 */
#define K_THREAD_DEFINE(name, stack_size,                                \
			entry, p1, p2, p3,                               \
			prio, options, delay)                            \
	K_THREAD_STACK_DEFINE(_k_thread_stack_##name, stack_size);	 \
	Z_THREAD_COMMON_DEFINE(name, stack_size, entry, p1, p2, p3,	 \
			       prio, options, delay)

/**
 * @brief Statically define and initialize a thread intended to run only in kernel mode.
 *
 * The thread may be scheduled for immediate execution or a delayed start.
 *
 * Thread options are architecture-specific, and can include K_ESSENTIAL,
 * K_FP_REGS, and K_SSE_REGS. Multiple options may be specified by separating
 * them using "|" (the logical OR operator).
 *
 * The ID of the thread can be accessed using:
 *
 * @code extern const k_tid_t <name>; @endcode
 *
 * @note Threads defined by this can only run in kernel mode, and cannot be
 *       transformed into user thread via k_thread_user_mode_enter().
 *
 * @warning Depending on the architecture, the stack size (@p stack_size)
 *          may need to be multiples of CONFIG_MMU_PAGE_SIZE (if MMU)
 *          or in power-of-two size (if MPU).
 *
 * @param name Name of the thread.
 * @param stack_size Stack size in bytes.
 * @param entry Thread entry function, see @ref k_thread_entry_t.
 * @param p1 1st entry point parameter.
 * @param p2 2nd entry point parameter.
 * @param p3 3rd entry point parameter.
 * @param prio Thread priority.
 * @param options Thread options.
 * @param delay Scheduling delay (in milliseconds), zero for no delay.
 */
#define K_KERNEL_THREAD_DEFINE(name, stack_size,			\
			       entry, p1, p2, p3,			\
			       prio, options, delay)			\
	K_KERNEL_STACK_DEFINE(_k_thread_stack_##name, stack_size);	\
	Z_THREAD_COMMON_DEFINE(name, stack_size, entry, p1, p2, p3,	\
			       prio, options, delay)

/**
 * @brief Get a thread's priority.
 *
 * This routine gets the priority of @a thread.
 *
 * @param thread ID of thread whose priority is needed.
 *
 * @return Priority of @a thread.
 */
__syscall int k_thread_priority_get(k_tid_t thread);

/**
 * @brief Set a thread's priority.
 *
 * This routine immediately changes the priority of @a thread.
 *
 * Rescheduling can occur immediately depending on the priority @a thread is
 * set to:
 *
 * - If its priority is raised above the priority of a currently scheduled
 * preemptible thread, @a thread will be scheduled in.
 *
 * - If the caller lowers the priority of a currently scheduled preemptible
 * thread below that of other threads in the system, the thread of the highest
 * priority will be scheduled in.
 *
 * Priority can be assigned in the range of -CONFIG_NUM_COOP_PRIORITIES to
 * CONFIG_NUM_PREEMPT_PRIORITIES-1, where -CONFIG_NUM_COOP_PRIORITIES is the
 * highest priority.
 *
 * @param thread ID of thread whose priority is to be set.
 * @param prio New priority.
 *
 * @warning Changing the priority of a thread currently involved in mutex
 * priority inheritance may result in undefined behavior.
 */
__syscall void k_thread_priority_set(k_tid_t thread, int prio);


#ifdef CONFIG_SCHED_DEADLINE
/**
 * @brief Set relative deadline expiration time for scheduler
 *
 * This sets the "deadline" expiration as a time delta from the
 * current time, in the same units used by k_cycle_get_32().  The
 * scheduler (when deadline scheduling is enabled) will choose the
 * next expiring thread when selecting between threads at the same
 * static priority.  Threads at different priorities will be scheduled
 * according to their static priority.
 *
 * @note Deadlines are stored internally using 32 bit unsigned
 * integers.  The number of cycles between the "first" deadline in the
 * scheduler queue and the "last" deadline must be less than 2^31 (i.e
 * a signed non-negative quantity).  Failure to adhere to this rule
 * may result in scheduled threads running in an incorrect deadline
 * order.
 *
 * @note Despite the API naming, the scheduler makes no guarantees
 * the thread WILL be scheduled within that deadline, nor does it take
 * extra metadata (like e.g. the "runtime" and "period" parameters in
 * Linux sched_setattr()) that allows the kernel to validate the
 * scheduling for achievability.  Such features could be implemented
 * above this call, which is simply input to the priority selection
 * logic.
 *
 * @note The relative deadline is silently clamped to the range
 * [0, INT32_MAX / 2] (2^30 cycles) to preserve the scheduler's modular
 * comparison invariants; negative values are clamped up to 0.
 *
 * @kconfig_dep{CONFIG_SCHED_DEADLINE}
 *
 * @param thread A thread on which to set the deadline
 * @param deadline A time delta, in cycle units
 *
 */
__syscall void k_thread_deadline_set(k_tid_t thread, int deadline);

/**
 * @brief Set absolute deadline expiration time for scheduler
 *
 * This sets the "deadline" expiration as a timestamp in the same
 * units used by k_cycle_get_32(). The scheduler (when deadline scheduling
 * is enabled) will choose the next expiring thread when selecting between
 * threads at the same static priority.  Threads at different priorities
 * will be scheduled according to their static priority.
 *
 * Unlike @ref k_thread_deadline_set which sets a relative timestamp to a
 * "now" implicitly determined during its call, this routine sets an
 * absolute timestamp that is computed from a timestamp relative to
 * an explicit "now" that was determined before this routine is called.
 * This allows the caller to specify deadlines for multiple threads
 * using a common "now".
 *
 * @note Deadlines are stored internally using 32 bit unsigned
 * integers.  The number of cycles between the "first" deadline in the
 * scheduler queue and the "last" deadline must be less than 2^31 (i.e
 * a signed non-negative quantity).  Failure to adhere to this rule
 * may result in scheduled threads running in an incorrect deadline
 * order.
 *
 * @note Even if a provided timestamp is in the past, the kernel will
 * still schedule threads with deadlines in order from the earliest to
 * the latest.
 *
 * @note Despite the API naming, the scheduler makes no guarantees
 * the thread WILL be scheduled within that deadline, nor does it take
 * extra metadata (like e.g. the "runtime" and "period" parameters in
 * Linux sched_setattr()) that allows the kernel to validate the
 * scheduling for achievability.  Such features could be implemented
 * above this call, which is simply input to the priority selection
 * logic.
 *
 * @kconfig_dep{CONFIG_SCHED_DEADLINE}
 *
 * @param thread A thread on which to set the deadline
 * @param deadline A timestamp, in cycle units
 */
__syscall void k_thread_absolute_deadline_set(k_tid_t thread, int deadline);
#endif

/**
 * @brief Invoke the scheduler
 *
 * This routine invokes the scheduler to force a schedule point on the current
 * CPU. If invoked from within a thread, the scheduler will be invoked
 * immediately (provided interrupts were not locked when invoked). If invoked
 * from within an ISR, the scheduler will be invoked upon exiting the ISR.
 *
 * Invoking the scheduler allows the kernel to make an immediate determination
 * as to what the next thread to execute should be. Unlike yielding, this
 * routine is not guaranteed to switch to a thread of equal or higher priority
 * if any are available. For example, if the current thread is cooperative and
 * there is a still higher priority cooperative thread that is ready, then
 * yielding will switch to that higher priority thread whereas this routine
 * will not.
 *
 * Most applications will never use this routine.
 */
__syscall void k_reschedule(void);

#ifdef CONFIG_SCHED_CPU_MASK
/**
 * @brief Sets all CPU enable masks to zero
 *
 * After this returns, the thread will no longer be schedulable on any
 * CPUs.  The thread must not be currently runnable.
 *
 * @note You should enable @kconfig{CONFIG_SCHED_CPU_MASK} in your project
 * configuration.
 *
 * @note Not permitted when @kconfig{CONFIG_SCHED_CPU_MASK_PIN_ONLY} is
 * enabled.  PIN_ONLY requires every thread to carry exactly one CPU bit;
 * clearing all bits violates that invariant and will trigger an assertion.
 *
 * @param thread Thread to operate upon
 * @return Zero on success, otherwise error code
 */
int k_thread_cpu_mask_clear(k_tid_t thread);

/**
 * @brief Sets all CPU enable masks to one
 *
 * After this returns, the thread will be schedulable on any CPU.  The
 * thread must not be currently runnable.
 *
 * @note You should enable @kconfig{CONFIG_SCHED_CPU_MASK} in your project
 * configuration.
 *
 * @note Not permitted when @kconfig{CONFIG_SCHED_CPU_MASK_PIN_ONLY} is
 * enabled.  PIN_ONLY requires every thread to carry exactly one CPU bit;
 * setting all bits violates that invariant and will trigger an assertion.
 * Use :c:func:`k_thread_cpu_pin` instead.
 *
 * @param thread Thread to operate upon
 * @return Zero on success, otherwise error code
 */
int k_thread_cpu_mask_enable_all(k_tid_t thread);

/**
 * @brief Enable thread to run on specified CPU
 *
 * The thread must not be currently runnable.
 *
 * @note You should enable @kconfig{CONFIG_SCHED_CPU_MASK} in your project
 * configuration.
 * @note If @kconfig{CONFIG_SCHED_CPU_MASK_PIN_ONLY} is enabled the mask must
 * contain exactly one CPU, so enabling a second CPU is not supported.
 *
 * @param thread Thread to operate upon
 * @param cpu CPU index
 * @retval 0 Success
 * @retval -EINVAL @p cpu is out of range, or the thread is currently runnable
 */
int k_thread_cpu_mask_enable(k_tid_t thread, int cpu);

/**
 * @brief Prevent thread to run on specified CPU
 *
 * The thread must not be currently runnable.
 *
 * @note You should enable @kconfig{CONFIG_SCHED_CPU_MASK} in your project
 * configuration.
 *
 * @note Not permitted when @kconfig{CONFIG_SCHED_CPU_MASK_PIN_ONLY} is
 * enabled.  PIN_ONLY requires exactly one CPU bit to remain set; removing
 * that bit would leave an empty mask and will trigger an assertion.
 * Use :c:func:`k_thread_cpu_pin` to move a thread to a different CPU.
 *
 * @param thread Thread to operate upon
 * @param cpu CPU index
 * @retval 0 Success
 * @retval -EINVAL @p cpu is out of range, or the thread is currently runnable
 */
int k_thread_cpu_mask_disable(k_tid_t thread, int cpu);

/**
 * @brief Pin a thread to a CPU
 *
 * Pin a thread to a CPU by first clearing the cpu mask and then enabling the
 * thread on the selected CPU.
 *
 * @param thread Thread to operate upon
 * @param cpu CPU index
 * @retval 0 Success
 * @retval -EINVAL @p cpu is out of range, or the thread is currently runnable
 */
int k_thread_cpu_pin(k_tid_t thread, int cpu);
#endif

/**
 * @brief Suspend a thread.
 *
 * This routine prevents the kernel scheduler from making @a thread
 * the current thread. All other internal operations on @a thread are
 * still performed; for example, kernel objects it is waiting on are
 * still handed to it. Thread suspension does not impact any timeout
 * upon which the thread may be waiting (such as a timeout from a call
 * to k_sem_take() or k_sleep()). Thus if the timeout expires while the
 * thread is suspended, it is still suspended until k_thread_resume()
 * is called.
 *
 * When the target thread is active on another CPU, the caller will block until
 * the target thread is halted (suspended or aborted).  But if the caller is in
 * an interrupt context, it will spin waiting for that target thread active on
 * another CPU to halt.
 *
 * If @a thread is already suspended, the routine has no effect.
 *
 * @param thread ID of thread to suspend.
 */
__syscall void k_thread_suspend(k_tid_t thread);

/**
 * @brief Resume a suspended thread.
 *
 * This routine reverses the thread suspension from k_thread_suspend()
 * and allows the kernel scheduler to make @a thread the current thread
 * when it is next eligible for that role.
 *
 * If @a thread is not currently suspended, the routine has no effect.
 *
 * @param thread ID of thread to resume.
 */
__syscall void k_thread_resume(k_tid_t thread);

/**
 * @brief Start an inactive thread
 *
 * If a thread was created with K_FOREVER in the delay parameter, it will
 * not be added to the scheduling queue until this function is called
 * on it.
 *
 * @note This is a legacy API for compatibility.  Modern Zephyr
 * threads are initialized in the "sleeping" state and do not need
 * special handling for "start".
 *
 * @param thread thread to start
 */
static inline void k_thread_start(k_tid_t thread)
{
	k_wakeup(thread);
}

/**
 * @brief Set time-slicing period and scope.
 *
 * This routine specifies how the scheduler will perform time slicing of
 * preemptible threads.
 *
 * To enable time slicing, @a slice must be non-zero. The scheduler
 * ensures that no thread runs for more than the specified time limit
 * before other threads of that priority are given a chance to execute.
 * Any thread whose priority is higher than @a prio is exempted, and may
 * execute as long as desired without being preempted due to time slicing.
 *
 * Time slicing only limits the maximum amount of time a thread may continuously
 * execute. Once the scheduler selects a thread for execution, there is no
 * minimum guaranteed time the thread will execute before threads of greater or
 * equal priority are scheduled.
 *
 * When the current thread is the only one of that priority eligible
 * for execution, this routine has no effect; the thread is immediately
 * rescheduled after the slice period expires.
 *
 * To disable timeslicing, set both @a slice and @a prio to zero.
 *
 * @param slice Maximum time slice length (in milliseconds).
 * @param prio Highest thread priority level eligible for time slicing.
 */
void k_sched_time_slice_set(int32_t slice, int prio);

/**
 * @brief Set thread time slice
 *
 * As for k_sched_time_slice_set, but (when
 * CONFIG_TIMESLICE_PER_THREAD=y) sets the timeslice for a specific
 * thread.  When non-zero, this timeslice will take precedence over
 * the global value.
 *
 * When such a thread's timeslice expires, the configured callback
 * will be called before the thread is removed/re-added to the run
 * queue.  This callback will occur in interrupt context, and the
 * specified thread is guaranteed to have been preempted by the
 * currently-executing ISR.  Such a callback is free to, for example,
 * modify the thread priority or slice time for future execution,
 * suspend the thread, etc...
 *
 * @note Unlike the older API, the time slice parameter here is
 * specified in ticks, not milliseconds.  Ticks have always been the
 * internal unit, and not all platforms have integer conversions
 * between the two.
 *
 * @note Threads with a non-zero slice time set will be timesliced
 * always, even if they are higher priority than the maximum timeslice
 * priority set via k_sched_time_slice_set().
 *
 * @note The callback notification for slice expiration happens, as it
 * must, while the thread is still "current", and thus it happens
 * before any registered timeouts at this tick.  This has the somewhat
 * confusing side effect that the tick time (c.f. k_uptime_get()) does
 * not yet reflect the expired ticks.  Applications wishing to make
 * fine-grained timing decisions within this callback should use the
 * cycle API, or derived facilities like k_thread_runtime_stats_get().
 *
 * @param th A valid, initialized thread
 * @param slice_ticks Maximum timeslice, in ticks
 * @param expired Callback function called on slice expiration
 * @param data Parameter for the expiration handler
 */
void k_thread_time_slice_set(struct k_thread *th, int32_t slice_ticks,
			     k_thread_timeslice_fn_t expired, void *data);

/** @} */

/**
 * @addtogroup isr_apis
 * @{
 */

/**
 * @brief Determine if code is running at interrupt level.
 *
 * This routine allows the caller to customize its actions, depending on
 * whether it is a thread or an ISR.
 *
 * @isr_ok
 *
 * @return false if invoked by a thread.
 * @return true if invoked by an ISR.
 */
bool k_is_in_isr(void);

/**
 * @brief Determine if code is running in a preemptible thread.
 *
 * This routine allows the caller to customize its actions, depending on
 * whether it can be preempted by another thread. The routine returns a 'true'
 * value if all of the following conditions are met:
 *
 * - The code is running in a thread, not at ISR.
 * - The thread's priority is in the preemptible range.
 * - The thread has not locked the scheduler.
 *
 * @isr_ok
 *
 * @return 0 if invoked by an ISR or by a cooperative thread.
 * @return Non-zero if invoked by a preemptible thread.
 */
__syscall int k_is_preempt_thread(void);

/**
 * @}
 */

/**
 * @addtogroup thread_apis
 * @{
 */

/**
 * @brief Lock the scheduler.
 *
 * This routine prevents the current thread from being preempted by another
 * thread by instructing the scheduler to treat it as a cooperative thread.
 * If the thread subsequently performs an operation that makes it unready,
 * it will be context switched out in the normal manner. When the thread
 * again becomes the current thread, its non-preemptible status is maintained.
 *
 * This routine can be called recursively.
 *
 * Owing to clever implementation details, scheduler locks are
 * extremely fast for non-userspace threads (just one byte
 * inc/decrement in the thread struct).
 *
 * @note This works by elevating the thread priority temporarily to a
 * cooperative priority, allowing cheap synchronization vs. other
 * preemptible or cooperative threads running on the current CPU.  It
 * does not prevent preemption or asynchrony of other types.  It does
 * not prevent threads from running on other CPUs when CONFIG_SMP=y.
 * It does not prevent interrupts from happening, nor does it prevent
 * threads with MetaIRQ priorities from preempting the current thread.
 * In general this is a historical API not well-suited to modern
 * applications, use with care.
 */
void k_sched_lock(void);

/**
 * @brief Unlock the scheduler.
 *
 * This routine reverses the effect of a previous call to k_sched_lock().
 * A thread must call the routine once for each time it called k_sched_lock()
 * before the thread becomes preemptible.
 */
void k_sched_unlock(void);

/**
 * @brief Set current thread's custom data.
 *
 * This routine sets the custom data for the current thread to @ value.
 *
 * Custom data is not used by the kernel itself, and is freely available
 * for a thread to use as it sees fit. It can be used as a framework
 * upon which to build thread-local storage.
 *
 * @param value New custom data value.
 *
 */
__syscall void k_thread_custom_data_set(void *value);

/**
 * @brief Get current thread's custom data.
 *
 * This routine returns the custom data for the current thread.
 *
 * @return Current custom data value.
 */
__syscall void *k_thread_custom_data_get(void);

/**
 * @brief Set current thread name
 *
 * Set the name of the thread to be used when @kconfig{CONFIG_THREAD_NAME}
 * is enabled for tracing and debugging.
 *
 * @param thread Thread to set name, or NULL to set the current thread
 * @param str Name string
 * @note A name longer than CONFIG_THREAD_MAX_NAME_LEN is silently truncated,
 * this is not reported as an error.
 *
 * @retval 0 on success
 * @retval -EFAULT Memory access error with supplied string
 * @retval -ENOSYS Thread name configuration option not enabled
 * @retval -EINVAL Invalid thread object (user mode only)
 */
__syscall int k_thread_name_set(k_tid_t thread, const char *str);

/**
 * @brief Get thread name
 *
 * Get the name of a thread
 *
 * @param thread Thread ID
 * @return Thread name, or NULL if @kconfig{CONFIG_THREAD_NAME} not enabled
 */
const char *k_thread_name_get(k_tid_t thread);

/**
 * @brief Copy the thread name into a supplied buffer
 *
 * @param thread Thread to obtain name information
 * @param buf Destination buffer
 * @param size Destination buffer size
 * @retval 0 Success
 * @retval -ENOSYS Thread name feature not enabled
 * @retval -EINVAL Invalid thread object (user mode only)
 * @retval -ENOSPC Destination buffer too small (user mode only)
 * @retval -EFAULT Memory access error (user mode only)
 */
__syscall int k_thread_name_copy(k_tid_t thread, char *buf,
				 size_t size);

/**
 * @brief Get thread state string
 *
 * This routine generates a human friendly string containing the thread's
 * state, and copies as much of it as possible into @a buf.
 *
 * @param thread_id Thread ID
 * @param buf Buffer into which to copy state strings
 * @param buf_size Size of the buffer
 *
 * @return Pointer to @a buf if data was copied, else a pointer to "".
 */
const char *k_thread_state_str(k_tid_t thread_id, char *buf, size_t buf_size);

/**
 * @}
 */

/**
 * @addtogroup clock_apis
 * @{
 */

/**
 * @brief Generate null timeout delay.
 *
 * This macro generates a timeout delay that instructs a kernel API
 * not to wait if the requested operation cannot be performed immediately.
 *
 * @return Timeout delay value.
 */
#define K_NO_WAIT Z_TIMEOUT_NO_WAIT

/**
 * @brief Generate timeout delay from nanoseconds.
 *
 * This macro generates a timeout delay that instructs a kernel API to
 * wait up to @a t nanoseconds to perform the requested operation.
 * Note that timer precision is limited to the tick rate, not the
 * requested value.
 *
 * @param t Duration in nanoseconds.
 *
 * @return Timeout delay value.
 */
#define K_NSEC(t)     Z_TIMEOUT_NS(t)

/**
 * @brief Generate timeout delay from microseconds.
 *
 * This macro generates a timeout delay that instructs a kernel API
 * to wait up to @a t microseconds to perform the requested operation.
 * Note that timer precision is limited to the tick rate, not the
 * requested value.
 *
 * @param t Duration in microseconds.
 *
 * @return Timeout delay value.
 */
#define K_USEC(t)     Z_TIMEOUT_US(t)

/**
 * @brief Generate timeout delay from cycles.
 *
 * This macro generates a timeout delay that instructs a kernel API
 * to wait up to @a t cycles to perform the requested operation.
 *
 * @param t Duration in cycles.
 *
 * @return Timeout delay value.
 */
#define K_CYC(t)     Z_TIMEOUT_CYC(t)

/**
 * @brief Generate timeout delay from system ticks.
 *
 * This macro generates a timeout delay that instructs a kernel API
 * to wait up to @a t ticks to perform the requested operation.
 *
 * @param t Duration in system ticks.
 *
 * @return Timeout delay value.
 */
#define K_TICKS(t)     Z_TIMEOUT_TICKS(t)

/**
 * @brief Generate timeout delay from milliseconds.
 *
 * This macro generates a timeout delay that instructs a kernel API
 * to wait up to @a ms milliseconds to perform the requested operation.
 *
 * @param ms Duration in milliseconds.
 *
 * @return Timeout delay value.
 */
#define K_MSEC(ms)     Z_TIMEOUT_MS(ms)

/**
 * @brief Generate timeout delay from seconds.
 *
 * This macro generates a timeout delay that instructs a kernel API
 * to wait up to @a s seconds to perform the requested operation.
 *
 * @param s Duration in seconds.
 *
 * @return Timeout delay value.
 */
#define K_SECONDS(s)   K_MSEC((s) * MSEC_PER_SEC)

/**
 * @brief Generate timeout delay from minutes.

 * This macro generates a timeout delay that instructs a kernel API
 * to wait up to @a m minutes to perform the requested operation.
 *
 * @param m Duration in minutes.
 *
 * @return Timeout delay value.
 */
#define K_MINUTES(m)   K_SECONDS((m) * 60)

/**
 * @brief Generate timeout delay from hours.
 *
 * This macro generates a timeout delay that instructs a kernel API
 * to wait up to @a h hours to perform the requested operation.
 *
 * @param h Duration in hours.
 *
 * @return Timeout delay value.
 */
#define K_HOURS(h)     K_MINUTES((h) * 60)

/**
 * @brief Generate infinite timeout delay.
 *
 * This macro generates a timeout delay that instructs a kernel API
 * to wait as long as necessary to perform the requested operation.
 *
 * @return Timeout delay value.
 */
#define K_FOREVER Z_FOREVER

/**
 * @brief Add two k_timeout_t values together
 *
 * This macro adds two k_timeout_t values together. If only one value is an
 * absolute timeout, the result will be an absolute timeout. If both are
 * relative timeouts, the result will be a relative timeout. If the calculation
 * overflows, underflows or if both values are absolute timeouts, K_FOREVER
 * is returned.
 *
 * @param timeout1 First k_timeout_t value
 * @param timeout2 Second k_timeout_t value
 *
 * @return Sum of the two timeout values, or K_FOREVER if incalculable
 */
#define K_TIMEOUT_SUM(timeout1, timeout2)  K_TICKS(z_timeout_sum(timeout1, timeout2))

#ifdef CONFIG_TIMEOUT_64BIT

/**
 * @brief Generates an absolute/uptime timeout value from system ticks
 *
 * This macro generates a timeout delay that represents an expiration
 * at the absolute uptime value specified, in system ticks.  That is, the
 * timeout will expire immediately after the system uptime reaches the
 * specified tick count. Value is clamped to the range 0 to INT64_MAX-1.
 *
 * @param t Tick uptime value
 * @return Timeout delay value
 */
#define K_TIMEOUT_ABS_TICKS(t) \
	Z_TIMEOUT_TICKS(Z_TICK_ABS((k_ticks_t)CLAMP(t, 0, (INT64_MAX - 1))))

/**
 * @brief Generates an absolute/uptime timeout value from seconds
 *
 * This macro generates a timeout delay that represents an expiration
 * at the absolute uptime value specified, in seconds.  That is, the
 * timeout will expire immediately after the system uptime reaches the
 * specified tick count.
 *
 * @param t Second uptime value
 * @return Timeout delay value
 */
#define K_TIMEOUT_ABS_SEC(t) K_TIMEOUT_ABS_TICKS(k_sec_to_ticks_ceil64(t))

/**
 * @brief Generates an absolute/uptime timeout value from milliseconds
 *
 * This macro generates a timeout delay that represents an expiration
 * at the absolute uptime value specified, in milliseconds.  That is,
 * the timeout will expire immediately after the system uptime reaches
 * the specified tick count.
 *
 * @param t Millisecond uptime value
 * @return Timeout delay value
 */
#define K_TIMEOUT_ABS_MS(t) K_TIMEOUT_ABS_TICKS(k_ms_to_ticks_ceil64(t))

/**
 * @brief Generates an absolute/uptime timeout value from microseconds
 *
 * This macro generates a timeout delay that represents an expiration
 * at the absolute uptime value specified, in microseconds.  That is,
 * the timeout will expire immediately after the system uptime reaches
 * the specified time.  Note that timer precision is limited by the
 * system tick rate and not the requested timeout value.
 *
 * @param t Microsecond uptime value
 * @return Timeout delay value
 */
#define K_TIMEOUT_ABS_US(t) K_TIMEOUT_ABS_TICKS(k_us_to_ticks_ceil64(t))

/**
 * @brief Generates an absolute/uptime timeout value from nanoseconds
 *
 * This macro generates a timeout delay that represents an expiration
 * at the absolute uptime value specified, in nanoseconds.  That is,
 * the timeout will expire immediately after the system uptime reaches
 * the specified time.  Note that timer precision is limited by the
 * system tick rate and not the requested timeout value.
 *
 * @param t Nanosecond uptime value
 * @return Timeout delay value
 */
#define K_TIMEOUT_ABS_NS(t) K_TIMEOUT_ABS_TICKS(k_ns_to_ticks_ceil64(t))

/**
 * @brief Generates an absolute/uptime timeout value from system cycles
 *
 * This macro generates a timeout delay that represents an expiration
 * at the absolute uptime value specified, in cycles.  That is, the
 * timeout will expire immediately after the system uptime reaches the
 * specified time.  Note that timer precision is limited by the system
 * tick rate and not the requested timeout value.
 *
 * @param t Cycle uptime value
 * @return Timeout delay value
 */
#define K_TIMEOUT_ABS_CYC(t) K_TIMEOUT_ABS_TICKS(k_cyc_to_ticks_ceil64(t))
#endif

/**
 * @}
 */

/**
 * @brief Kernel timer structure
 *
 * This structure is used to represent a kernel timer.
 * All the members are internal and should not be accessed directly.
 */
struct k_timer {
/**
 * @cond INTERNAL_HIDDEN
 */
	/*
	 * _timeout structure must be first here if we want to use
	 * dynamic timer allocation. timeout.node is used in the double-linked
	 * list of free timers
	 */
	struct _timeout timeout;

	/* wait queue for the (single) thread waiting on this timer */
	_wait_q_t wait_q;

	/* runs in ISR context */
	void (*expiry_fn)(struct k_timer *timer);

	/* runs in the context of the thread that calls k_timer_stop() */
	void (*stop_fn)(struct k_timer *timer);

	/* timer period */
	k_timeout_t period;

	/* timer status */
	uint32_t status;

	/* user-specific data, also used to support legacy features */
	void *user_data;

#ifdef CONFIG_OBJ_CORE_TIMER
	struct k_obj_core  obj_core;
#endif

#ifdef CONFIG_TIMER_CLOCK
	/* clock the timer is bound to (SYS_CLOCK_MONOTONIC or SYS_CLOCK_REALTIME) */
	uint8_t clock_id;

	/* Z_TIMER_FLAG_* */
	uint8_t flags;

	/* absolute scheduled-expiry uptime (ticks); the periodic re-arm grid base */
	uint64_t expiry_ticks;

	/* period of an exact-mode timer, in ticks (0 for one-shot) */
	k_ticks_t period_ticks;
#endif /* CONFIG_TIMER_CLOCK */

#ifdef CONFIG_TIMER_REALTIME
	/* node in the registry of armed absolute-realtime timers */
	sys_snode_t rt_node;

	/* original absolute SYS_CLOCK_REALTIME deadline (timespec fields) */
	int64_t rt_sec;
	long rt_nsec;
#endif /* CONFIG_TIMER_REALTIME */

#ifdef CONFIG_TIMER_SIGNAL
	/* signal delivery target; none when no notification is attached */
	struct k_sig_target sig_target;

	/* signal number queued on expiry */
	int32_t sig_signo;

	/* value accompanying the queued signal */
	union k_sig_val sig_value;

	/* function notification: dispatcher spawns a thread running sig_fn(sig_value) */
	void (*sig_fn)(union k_sig_val value);

	/* stack size for notification threads; 0 selects CONFIG_SYS_THREAD_STACK_SIZE */
	size_t sig_fn_stack_size;

	/* thread priority for notification threads */
	int sig_fn_prio;

#ifdef CONFIG_USERSPACE
	/* user-mode notification: creator's memory domain, or NULL for kernel threads */
	struct k_mem_domain *sig_fn_domain;

	/* object permissions source for notification threads: the creating thread */
	struct k_sig_target sig_fn_perms_src;
#endif /* CONFIG_USERSPACE */

	/* one-pending-per-timer latch (POSIX): set at generation, cleared at delivery */
	atomic_t sig_pending;

	/* overrun count of the most recently delivered signal (latched at delivery) */
	atomic_t sig_overrun;

	/* scheduled-expiry stamp (uptime ticks) of the pending signal's generation */
	uint64_t sig_gen_ticks;

	/* period (ticks) at generation, for overrun computation */
	k_ticks_t sig_gen_period;

	/* uptime at disarm-while-pending; stops post-disarm time inflating the overrun */
	uint64_t sig_freeze_ticks;

	/* expiries whose signal could not be queued (queue full); diagnostics */
	uint32_t sig_missed;
#endif /* CONFIG_TIMER_SIGNAL */
/**
 * INTERNAL_HIDDEN @endcond
 */
};

#ifdef CONFIG_TIMER_OBSERVER
struct k_timer_observer {
	/* Invoked upon completion of k_timer initialization */
	void (*on_init)(struct k_timer *timer);

	/* Invoked after the timer transitions to the running state  */
	void (*on_start)(struct k_timer *timer, k_timeout_t duration,
			 k_timeout_t period);

	/* Invoked when the active timer is explicitly stopped */
	void (*on_stop)(struct k_timer *timer);

	/* Executes in ISR context, keep minimal and non-blocking */
	void (*on_expiry)(struct k_timer *timer);
};
#endif /* CONFIG_TIMER_OBSERVER */

/**
 * @cond INTERNAL_HIDDEN
 */
#ifdef CONFIG_TIMER_CLOCK
/* exact-mode arming state, armed via k_timer_settime() */
#define Z_TIMER_FLAG_EXACT    BIT(0)
/* absolute SYS_CLOCK_REALTIME deadline, registered for re-targeting */
#define Z_TIMER_FLAG_REALTIME BIT(1)

#define Z_TIMER_CLOCK_INITIALIZER(clock) \
	.clock_id = (clock), \
	.flags = 0, \
	.expiry_ticks = 0, \
	.period_ticks = 0,
#else
#define Z_TIMER_CLOCK_INITIALIZER(clock)
#endif /* CONFIG_TIMER_CLOCK */

#define Z_TIMER_INITIALIZER_EXT(obj, expiry, stop, clock) \
	{ \
	.timeout = { \
		.fn = z_timer_expiration_handler, \
	}, \
	.wait_q = Z_WAIT_Q_INIT(&obj.wait_q), \
	.expiry_fn = expiry, \
	.stop_fn = stop, \
	.period = {}, \
	.status = 0, \
	.user_data = 0, \
	Z_TIMER_CLOCK_INITIALIZER(clock) \
	}

#define Z_TIMER_INITIALIZER(obj, expiry, stop) \
	Z_TIMER_INITIALIZER_EXT(obj, expiry, stop, SYS_CLOCK_MONOTONIC)
/**
 * INTERNAL_HIDDEN @endcond
 */

/**
 * @defgroup timer_apis Timer APIs
 * @ingroup kernel_apis
 * @{
 */

/**
 * @typedef k_timer_expiry_t
 * @brief Timer expiry function type.
 *
 * A timer's expiry function is executed by the system clock interrupt handler
 * each time the timer expires. The expiry function is optional, and is only
 * invoked if the timer has been initialized with one.
 *
 * @param timer     Address of timer.
 */
typedef void (*k_timer_expiry_t)(struct k_timer *timer);

/**
 * @typedef k_timer_stop_t
 * @brief Timer stop function type.
 *
 * A timer's stop function is executed if the timer is stopped prematurely.
 * The function runs in the context of call that stops the timer.  As
 * k_timer_stop() can be invoked from an ISR, the stop function must be
 * callable from interrupt context (isr-ok).
 *
 * The stop function is optional, and is only invoked if the timer has been
 * initialized with one.
 *
 * @param timer     Address of timer.
 */
typedef void (*k_timer_stop_t)(struct k_timer *timer);

/**
 * @brief Statically define and initialize a timer.
 *
 * The timer can be accessed outside the module where it is defined using:
 *
 * @code extern struct k_timer <name>; @endcode
 *
 * @param name Name of the timer variable.
 * @param expiry_fn Function to invoke each time the timer expires.
 * @param stop_fn   Function to invoke if the timer is stopped while running.
 */
#define K_TIMER_DEFINE(name, expiry_fn, stop_fn) \
	STRUCT_SECTION_ITERABLE(k_timer, name) = \
		Z_TIMER_INITIALIZER(name, expiry_fn, stop_fn)

/**
 * @brief Statically define and initialize a timer with extended initialization data.
 *
 * Behaves like @ref K_TIMER_DEFINE, additionally binding the timer to a clock for use with
 * @ref k_timer_settime and @ref k_timer_gettime.
 *
 * @param name Name of the timer variable.
 * @param expiry_fn Function to invoke each time the timer expires.
 * @param stop_fn   Function to invoke if the timer is stopped while running.
 * @param clock     Clock the timer measures against (@c SYS_CLOCK_MONOTONIC or
 *                  @c SYS_CLOCK_REALTIME).
 *
 * @kconfig_dep{CONFIG_TIMER_CLOCK}
 */
#define K_TIMER_DEFINE_EXT(name, expiry_fn, stop_fn, clock) \
	STRUCT_SECTION_ITERABLE(k_timer, name) = \
		Z_TIMER_INITIALIZER_EXT(name, expiry_fn, stop_fn, clock)

#if defined(CONFIG_TIMER_CLOCK) || defined(__DOXYGEN__)

/**
 * @brief Arm or disarm a timer with tick-exact, clock-based semantics
 *
 * Arms @a timer to expire when the clock it is bound to (see @ref K_TIMER_DEFINE_EXT and
 * sys_timer_create()) reaches @a value (when @a flags contains @c SYS_TIMER_ABSTIME), or after
 * at least the duration @a value (otherwise). If @a interval is non-NULL and non-zero, the timer
 * then expires periodically on the exact tick grid anchored at the initial expiry - the grid
 * does not drift, even across late or coalesced (tickless) wakeups.
 *
 * A zero @a value disarms the timer. An absolute @a value already in the past expires
 * immediately. Absolute @c SYS_CLOCK_REALTIME timers are re-targeted when sys_clock_settime()
 * moves the realtime clock; the re-targeting applies to the initial expiry only - once a
 * periodic timer has expired for the first time, its interval continues on the monotonic grid.
 *
 * Unlike k_timer_start(), this function performs a single coherent conversion and always arms
 * with an absolute timeout; it is not subject to the historical one-tick-early behavior of
 * k_timer_start() relative durations.
 *
 * @param timer     Address of timer.
 * @param flags     0 or @c SYS_TIMER_ABSTIME.
 * @param value     Initial expiration (absolute deadline or relative duration); zero disarms.
 * @param interval  Optional period for subsequent expirations (NULL or zero for one-shot).
 * @param ovalue    Optional output: time remaining before this call took effect.
 * @param ointerval Optional output: previous period.
 *
 * @retval 0 on success
 * @retval -EINVAL if @a value or @a interval is not a valid timespec, or @a flags is invalid
 * @retval -ENOTSUP if the timer is bound to @c SYS_CLOCK_REALTIME with @c SYS_TIMER_ABSTIME but
 *         @kconfig{CONFIG_TIMER_REALTIME} is not enabled
 *
 * @kconfig_dep{CONFIG_TIMER_CLOCK}
 */
__syscall int k_timer_settime(struct k_timer *timer, uint32_t flags,
			      const struct timespec *value, const struct timespec *interval,
			      struct timespec *ovalue, struct timespec *ointerval);

/**
 * @brief Query a timer's remaining time and period
 *
 * Writes the time remaining until the next expiry to @a value and the current period to
 * @a interval (zero for a one-shot or disarmed timer). A disarmed timer - including an expired
 * one-shot - reports a zero @a value.
 *
 * @param timer    Address of timer.
 * @param value    Optional output: time remaining until the next expiry.
 * @param interval Optional output: current period.
 *
 * @retval 1 if the timer is armed
 * @retval 0 if the timer is disarmed
 *
 * @kconfig_dep{CONFIG_TIMER_CLOCK}
 */
__syscall int k_timer_gettime(const struct k_timer *timer, struct timespec *value,
			      struct timespec *interval);

#endif /* defined(CONFIG_TIMER_CLOCK) || defined(__DOXYGEN__) */

#if defined(CONFIG_TIMER_SIGNAL) || defined(__DOXYGEN__)

/**
 * @brief Read a timer's expiration overrun count
 *
 * Returns the overrun count latched when the timer's most recent expiry signal was delivered
 * (or accepted via `k_sig_timedwait()`): the number of additional expirations that occurred
 * between that signal's generation and its delivery. The count is computed from the exact
 * scheduled-expiry grid, so expirations coalesced by late or tickless wakeups are included.
 *
 * Reading the count does not modify it - repeated reads return the same value until the next
 * delivery latches a new one.
 *
 * @param timer Address of timer.
 *
 * @return the overrun count of the most recently delivered expiry signal, saturated at
 *         @c INT_MAX; 0 when no signal has been delivered
 *
 * @kconfig_dep{CONFIG_TIMER_SIGNAL}
 */
__syscall int k_timer_overrun(const struct k_timer *timer);

#endif /* defined(CONFIG_TIMER_SIGNAL) || defined(__DOXYGEN__) */


#ifdef CONFIG_TIMER_OBSERVER

/**
 * @cond INTERNAL_HIDDEN
 */
#define Z_TIMER_OBSERVER_INITIALIZER(name, init, start, stop, expiry) \
	{ \
	.on_init = init, \
	.on_start = start, \
	.on_stop = stop, \
	.on_expiry = expiry \
	}
/**
 * INTERNAL_HIDDEN @endcond
 */

/**
 * @brief Statically define and initialize a timer observer.
 *
 * Iterable-section based observer interface for k_timer lifecycle
 * events (init/start/stop/expiry). External modules can register
 * additional functionality without modifying kernel internals.
 *
 * @param name Name of the k_timer_observer variable.
 * @param init Pointer to initialization callback (or NULL).
 * @param start Pointer to start callback (or NULL).
 * @param stop Pointer to stop callback (or NULL).
 * @param expiry Pointer to expiry callback (or NULL).
 */
#define K_TIMER_OBSERVER_DEFINE(name, init, start, stop, expiry) \
	static const STRUCT_SECTION_ITERABLE(k_timer_observer, name) = \
		Z_TIMER_OBSERVER_INITIALIZER(name, init, start, stop, expiry)

#endif /* CONFIG_TIMER_OBSERVER */

/**
 * @brief Initialize a timer.
 *
 * This routine initializes a timer, prior to its first use.
 *
 * @param timer     Address of timer.
 * @param expiry_fn Function to invoke each time the timer expires.
 * @param stop_fn   Function to invoke if the timer is stopped while running.
 */
void k_timer_init(struct k_timer *timer,
			 k_timer_expiry_t expiry_fn,
			 k_timer_stop_t stop_fn);

/**
 * @brief Start a timer.
 *
 * This routine starts a timer, and resets its status to zero. The timer
 * begins counting down using the specified duration and period values.
 *
 * Attempting to start a timer that is already running is permitted.
 * The timer's status is reset to zero and the timer begins counting down
 * using the new duration and period values.
 *
 * This routine neither updates nor has any other effect on the specified
 * timer if @a duration is K_FOREVER.
 *
 * @param timer     Address of timer.
 * @param duration  Initial timer duration.
 * @param period    Timer period.
 */
__syscall void k_timer_start(struct k_timer *timer,
			     k_timeout_t duration, k_timeout_t period);

/**
 * @brief Stop a timer.
 *
 * This routine stops a running timer prematurely. The timer's stop function,
 * if one exists, is invoked by the caller.
 *
 * Attempting to stop a timer that is not running is permitted, but has no
 * effect on the timer.
 *
 * @note The stop handler has to be callable from ISRs if @a k_timer_stop is to
 * be called from ISRs.
 *
 * @isr_ok
 *
 * @param timer     Address of timer.
 */
__syscall void k_timer_stop(struct k_timer *timer);

/**
 * @brief Read timer status.
 *
 * This routine reads the timer's status, which indicates the number of times
 * it has expired since its status was last read.
 *
 * Calling this routine resets the timer's status to zero.
 *
 * @param timer     Address of timer.
 *
 * @return Timer status.
 */
__syscall uint32_t k_timer_status_get(struct k_timer *timer);

/**
 * @brief Synchronize thread to timer expiration.
 *
 * This routine blocks the calling thread until the timer's status is non-zero
 * (indicating that it has expired at least once since it was last examined)
 * or the timer is stopped. If the timer status is already non-zero,
 * or the timer is already stopped, the caller continues without waiting.
 *
 * Calling this routine resets the timer's status to zero.
 *
 * This routine must not be used by interrupt handlers, since they are not
 * allowed to block.
 *
 * @param timer     Address of timer.
 *
 * @return Timer status.
 */
__syscall uint32_t k_timer_status_sync(struct k_timer *timer);

#ifdef CONFIG_SYS_CLOCK_EXISTS

/**
 * @brief Get next expiration time of a timer, in system ticks
 *
 * This routine returns the future system uptime reached at the next
 * time of expiration of the timer, in units of system ticks.  If the
 * timer is not running, the last announced tick count is returned (which
 * may lag the true current uptime by the elapsed sub-tick amount).
 *
 * @param timer The timer object
 * @return Uptime of expiration, in ticks
 */
__syscall k_ticks_t k_timer_expires_ticks(const struct k_timer *timer);

static inline k_ticks_t z_impl_k_timer_expires_ticks(
				       const struct k_timer *timer)
{
	return z_timeout_expires(&timer->timeout);
}

/**
 * @brief Get time remaining before a timer next expires, in system ticks
 *
 * This routine computes the time remaining before a running timer
 * next expires, in units of system ticks.  If the timer is not
 * running, it returns zero.
 *
 * @param timer The timer object
 * @return Remaining time until expiration, in ticks
 */
__syscall k_ticks_t k_timer_remaining_ticks(const struct k_timer *timer);

static inline k_ticks_t z_impl_k_timer_remaining_ticks(
				       const struct k_timer *timer)
{
	return z_timeout_remaining(&timer->timeout);
}

/**
 * @brief Get time remaining before a timer next expires.
 *
 * This routine computes the (approximate) time remaining before a running
 * timer next expires. If the timer is not running, it returns zero.
 *
 * @param timer     Address of timer.
 *
 * @return Remaining time (in milliseconds).
 */
static inline uint32_t k_timer_remaining_get(struct k_timer *timer)
{
	return k_ticks_to_ms_ceil32(k_timer_remaining_ticks(timer));
}

#endif /* CONFIG_SYS_CLOCK_EXISTS */

/**
 * @brief Associate user-specific data with a timer.
 *
 * This routine records the @a user_data with the @a timer, to be retrieved
 * later.
 *
 * It can be used e.g. in a timer handler shared across multiple subsystems to
 * retrieve data specific to the subsystem this timer is associated with.
 *
 * @param timer     Address of timer.
 * @param user_data User data to associate with the timer.
 */
__syscall void k_timer_user_data_set(struct k_timer *timer, void *user_data);

/**
 * @internal
 */
static inline void z_impl_k_timer_user_data_set(struct k_timer *timer,
					       void *user_data)
{
	timer->user_data = user_data;
}

/**
 * @brief Retrieve the user-specific data from a timer.
 *
 * @param timer     Address of timer.
 *
 * @return The user data.
 */
__syscall void *k_timer_user_data_get(const struct k_timer *timer);

static inline void *z_impl_k_timer_user_data_get(const struct k_timer *timer)
{
	return timer->user_data;
}

/**
 * @brief Clean up a dynamically allocated timer before freeing it.
 *
 * If a k_timer object is dynamically allocated, its timeout must be
 * cancelled and any in-flight expiration handler must complete before
 * the storage may be freed -- otherwise the handler dereferences freed
 * memory. This function performs both: it removes the timer from the
 * timeout queue and waits for any in-flight handler on another CPU to
 * finish.
 *
 * Unlike k_timer_stop(), this function does not invoke the user
 * stop_fn callback and does not touch the wait queue: if the
 * function returns 0 the caller assumes responsibility for the
 * storage and there is no other consumer of the timer left.
 *
 * @param timer Address of the timer.
 * @retval 0 on success.
 * @retval -EAGAIN when threads are still pending on the timer's
 *         wait queue (e.g. via k_timer_status_sync()).
 */
int k_timer_cleanup(struct k_timer *timer);

/** @} */

/**
 * @addtogroup clock_apis
 * @ingroup kernel_apis
 * @{
 */

/**
 * @brief Get system uptime, in system ticks.
 *
 * This routine returns the elapsed time since the system booted, in
 * ticks (c.f. @kconfig{CONFIG_SYS_CLOCK_TICKS_PER_SEC}), which is the
 * fundamental unit of resolution of kernel timekeeping.
 *
 * @return Current uptime in ticks.
 */
__syscall int64_t k_uptime_ticks(void);

#ifndef CONFIG_SYS_CLOCK_EXISTS
/* The syscall and its wrapper are declared unconditionally; report zero
 * uptime when the kernel keeps no clock.
 */
static inline int64_t z_impl_k_uptime_ticks(void)
{
	return 0;
}
#endif /* CONFIG_SYS_CLOCK_EXISTS */

/**
 * @brief Get system uptime.
 *
 * This routine returns the elapsed time since the system booted,
 * in milliseconds.
 *
 * @note
 *    While this function returns time in milliseconds, it does
 *    not mean it has millisecond resolution. The actual resolution depends on
 *    @kconfig{CONFIG_SYS_CLOCK_TICKS_PER_SEC} config option.
 *
 * @return Current uptime in milliseconds.
 */
static inline int64_t k_uptime_get(void)
{
	return k_ticks_to_ms_floor64(k_uptime_ticks());
}

/**
 * @brief Get system uptime (32-bit version).
 *
 * This routine returns the lower 32 bits of the system uptime in
 * milliseconds.
 *
 * Because correct conversion requires full precision of the system
 * clock there is no benefit to using this over k_uptime_get() unless
 * you know the application will never run long enough for the system
 * clock to approach 2^32 ticks.  Calls to this function may involve
 * interrupt blocking and 64-bit math.
 *
 * @note
 *    While this function returns time in milliseconds, it does
 *    not mean it has millisecond resolution. The actual resolution depends on
 *    @kconfig{CONFIG_SYS_CLOCK_TICKS_PER_SEC} config option
 *
 * @return The low 32 bits of the current uptime, in milliseconds.
 */
static inline uint32_t k_uptime_get_32(void)
{
	return (uint32_t)k_uptime_get();
}

/**
 * @brief Get system uptime in seconds.
 *
 * This routine returns the elapsed time since the system booted,
 * in seconds.
 *
 * @return Current uptime in seconds.
 */
static inline uint32_t k_uptime_seconds(void)
{
	return k_ticks_to_sec_floor32(k_uptime_ticks());
}

/**
 * @brief Get elapsed time, and update the referenced time.
 *
 * This routine computes the elapsed time between the current system uptime
 * and an earlier reference time, in milliseconds.
 *
 * @param reftime Pointer to a reference time, which is updated to the current
 *                uptime upon return.
 *
 * @return Elapsed time, in milliseconds.
 */
static inline int64_t k_uptime_delta(int64_t *reftime)
{
	int64_t uptime, delta;

	uptime = k_uptime_get();
	delta = uptime - *reftime;
	*reftime = uptime;

	return delta;
}

/**
 * @brief Read the hardware clock.
 *
 * This routine returns the current time, as measured by the system's hardware
 * clock.
 *
 * @return Current hardware clock up-counter (in cycles).
 */
static inline uint32_t k_cycle_get_32(void)
{
	return arch_k_cycle_get_32();
}

/**
 * @brief Read the 64-bit hardware clock.
 *
 * This routine returns the current time in 64-bits, as measured by the
 * system's hardware clock, if available.
 *
 * @note Requires @kconfig{CONFIG_TIMER_HAS_64BIT_CYCLE_COUNTER}. When that
 * option is not enabled this routine asserts and returns 0.
 *
 * @see CONFIG_TIMER_HAS_64BIT_CYCLE_COUNTER
 *
 * @return Current hardware clock up-counter (in cycles).
 */
static inline uint64_t k_cycle_get_64(void)
{
	if (!IS_ENABLED(CONFIG_TIMER_HAS_64BIT_CYCLE_COUNTER)) {
		__ASSERT(0, "64-bit cycle counter not enabled on this platform. "
			    "See CONFIG_TIMER_HAS_64BIT_CYCLE_COUNTER");
		return 0;
	}

	return arch_k_cycle_get_64();
}

/**
 * @}
 */

/**
 * @brief Kernel queue structure
 *
 * This structure is used to represent a kernel queue.
 * All the members are internal and should not be accessed directly.
 */
struct k_queue {
/**
 * @cond INTERNAL_HIDDEN
 */
	sys_sflist_t data_q;
	struct k_spinlock lock;
	_wait_q_t wait_q;

	Z_DECL_POLL_EVENT

#ifdef CONFIG_OBJ_CORE_QUEUE
	struct k_obj_core  obj_core;
#endif
/**
 * INTERNAL_HIDDEN @endcond
 */
};

/**
 * @cond INTERNAL_HIDDEN
 */
#define Z_QUEUE_INITIALIZER(obj) \
	{ \
	.data_q = SYS_SFLIST_STATIC_INIT(&obj.data_q), \
	.lock = { }, \
	.wait_q = Z_WAIT_Q_INIT(&obj.wait_q),	\
	Z_POLL_EVENT_OBJ_INIT(obj)		\
	}
/**
 * INTERNAL_HIDDEN @endcond
 */

/**
 * @defgroup queue_apis Queue APIs
 * @ingroup kernel_apis
 * @{
 *
 * A queue is a kernel object, so a user thread reaches one only after the
 * object has been granted to that thread with k_object_access_grant().
 *
 * Only the entry points declared as system calls may be called from a user
 * thread: k_queue_init(), k_queue_cancel_wait(), k_queue_alloc_append(),
 * k_queue_alloc_prepend(), k_queue_get(), k_queue_is_empty(),
 * k_queue_peek_head() and k_queue_peek_tail(). k_queue_append() and the other
 * list, removal and duplicate-check entry points execute in supervisor mode
 * only and are not available across the boundary.
 *
 * The data pointer crosses the system call boundary unchecked in both
 * directions. The allocating variants store it in a kernel-allocated link node
 * without dereferencing it, and k_queue_get() and the peek variants hand back
 * the stored pointer unchanged. Nothing checks that the receiving thread can
 * reach the memory the item lives in, so an item queued by one user thread can
 * be retrieved by another that cannot use it; keeping the two consistent is the
 * application's responsibility, not the queue's.
 */

/**
 * @brief Initialize a queue.
 *
 * This routine initializes a queue object, prior to its first use. The queue
 * is left empty, with no thread waiting on it.
 *
 * @note @a queue must be initialized before any other queue API is called on
 *       it, and must not be initialized again while it is in use.
 *
 * @param queue Address of the queue.
 */
__syscall void k_queue_init(struct k_queue *queue);

/**
 * @brief Cancel waiting on a queue.
 *
 * This routine causes the first thread pending on @a queue, if any, to return
 * from k_queue_get() with a null value, as if its timeout had expired.
 *
 * Every k_poll() call waiting on @a queue is woken with -EINTR and the
 * K_POLL_STATE_CANCELLED state, and every k_work_poll item waiting on it is
 * submitted. As described above a subsequent call to k_queue_get() returns a
 * null value.
 *
 * @note Does nothing when no thread or k_work_poll item is waiting on @a queue.
 *
 * @isr_ok
 *
 * @param queue Address of the queue.
 */
__syscall void k_queue_cancel_wait(struct k_queue *queue);

/**
 * @brief Append an element to the end of a queue.
 *
 * This routine appends @a data to the end of @a queue.
 *
 * The item is not copied. The queue keeps its link in the first
 * pointer-sized field of @a data, which is why that field is reserved for the
 * kernel and why @a data must be aligned as required for a pointer. The item
 * must stay valid until it has been retrieved with k_queue_get() or removed
 * with k_queue_remove(), and the reserved field must not be written to while
 * the item is queued. The rest of the item stays available to the caller and
 * may be updated in place.
 *
 * If a thread is already waiting in k_queue_get() on @a queue, @a data is
 * handed to that thread directly and never enters the queue. The thread is
 * made ready and consumes @a data as soon as it runs.
 *
 * @isr_ok
 *
 * @param queue Address of the queue.
 * @param data Address of the data item.
 */
void k_queue_append(struct k_queue *queue, void *data);

/**
 * @brief Append an element to the end of a queue, allocating the link.
 *
 * This routine appends @a data to the end of @a queue, like k_queue_append(),
 * except that the queue link is taken from a pool instead of from @a data
 * itself. The link is released automatically once the item has been retrieved
 * or removed, and the first pointer-sized field of @a data stays available to
 * the caller. The data is not copied.
 *
 * The link is allocated from the resource pool of the calling thread, or from
 * the system heap when called from ISR context. A thread inherits the resource
 * pool of the thread that creates it, and the main thread starts on the system
 * heap when CONFIG_HEAP_MEM_POOL_SIZE is set, so threads have a pool by
 * default; see k_thread_heap_assign() and k_thread_system_pool_assign(). Only
 * a thread left without a pool fails here, with -ENOMEM, and it does so
 * whether or not CONFIG_HEAP_MEM_POOL_SIZE is set.
 *
 * If a thread is already waiting in k_queue_get() on @a queue, @a data is
 * handed to that thread directly, no link is allocated, and this routine
 * cannot fail.
 *
 * @note The link is allocated with the queue lock held, so the allocator's
 *       lock nests inside the queue lock and the cost of the allocation is
 *       part of the critical section.
 *
 * @isr_ok
 *
 * @param queue Address of the queue.
 * @param data Address of the data item.
 *
 * @retval 0 on success
 * @retval -ENOMEM The resource pool of the calling thread has insufficient RAM
 */
__syscall int32_t k_queue_alloc_append(struct k_queue *queue, void *data);

/**
 * @brief Prepend an element to a queue.
 *
 * This routine prepends @a data to @a queue.
 *
 * The item is not copied. The queue keeps its link in the first
 * pointer-sized field of @a data, which is why that field is reserved for the
 * kernel and why @a data must be aligned as required for a pointer. The item
 * must stay valid until it has been retrieved with k_queue_get() or removed
 * with k_queue_remove(), and the reserved field must not be written to while
 * the item is queued. The rest of the item stays available to the caller and
 * may be updated in place.
 *
 * If a thread is already waiting in k_queue_get() on @a queue, @a data is
 * handed to that thread directly and never enters the queue. The thread is
 * made ready and consumes @a data as soon as it runs.
 *
 * @isr_ok
 *
 * @param queue Address of the queue.
 * @param data Address of the data item.
 */
void k_queue_prepend(struct k_queue *queue, void *data);

/**
 * @brief Prepend an element to a queue, allocating the link.
 *
 * This routine prepends @a data to @a queue, like k_queue_prepend(), except
 * that the queue link is taken from a pool instead of from @a data itself.
 * The link is released automatically once the item has been retrieved or
 * removed, and the first pointer-sized field of @a data stays available to the
 * caller. The data is not copied.
 *
 * The link is allocated from the resource pool of the calling thread, or from
 * the system heap when called from ISR context. A thread inherits the resource
 * pool of the thread that creates it, and the main thread starts on the system
 * heap when CONFIG_HEAP_MEM_POOL_SIZE is set, so threads have a pool by
 * default; see k_thread_heap_assign() and k_thread_system_pool_assign(). Only
 * a thread left without a pool fails here, with -ENOMEM, and it does so
 * whether or not CONFIG_HEAP_MEM_POOL_SIZE is set.
 *
 * If a thread is already waiting in k_queue_get() on @a queue, @a data is
 * handed to that thread directly, no link is allocated, and this routine
 * cannot fail.
 *
 * @note The link is allocated with the queue lock held, so the allocator's
 *       lock nests inside the queue lock and the cost of the allocation is
 *       part of the critical section.
 *
 * @isr_ok
 *
 * @param queue Address of the queue.
 * @param data Address of the data item.
 *
 * @retval 0 on success
 * @retval -ENOMEM The resource pool of the calling thread has insufficient RAM
 */
__syscall int32_t k_queue_alloc_prepend(struct k_queue *queue, void *data);

/**
 * @brief Insert an element into a queue.
 *
 * This routine inserts @a data into @a queue directly after @a prev. When
 * @a prev is a null pointer, @a data is inserted at the head of the queue.
 *
 * @a prev must itself be queued without an allocated link, that is through
 * k_queue_append(), k_queue_prepend() or k_queue_insert(). The queue stores
 * its links in the items themselves, whereas an item queued by
 * k_queue_alloc_append() or k_queue_alloc_prepend() is represented by a link
 * allocated on its behalf; passing such a data pointer here makes the queue
 * treat the item as that link and corrupts the list.
 *
 * The item is not copied. The queue keeps its link in the first
 * pointer-sized field of @a data, which is why that field is reserved for the
 * kernel and why @a data must be aligned as required for a pointer. The item
 * must stay valid until it has been retrieved with k_queue_get() or removed
 * with k_queue_remove(), and the reserved field must not be written to while
 * the item is queued. The rest of the item stays available to the caller and
 * may be updated in place.
 *
 * If a thread is already waiting in k_queue_get() on @a queue, @a data is
 * handed to that thread directly and never enters the queue; @a prev plays no
 * part in that case.
 *
 * @isr_ok
 *
 * @param queue Address of the queue.
 * @param prev Address of the item to insert @a data after, or a null pointer
 *             to insert at the head of the queue. The item must have been
 *             queued without an allocated link.
 * @param data Address of the data item.
 */
void k_queue_insert(struct k_queue *queue, void *prev, void *data);

/**
 * @brief Atomically append a list of elements to a queue.
 *
 * This routine adds a list of data items to @a queue in one operation.
 * The data items must be in a singly-linked list, with the first pointer-sized
 * field in each data item pointing to the next data item; the list must be
 * NULL-terminated.
 *
 * Waiting threads are served first, one item each, until either the list is
 * exhausted or no thread is left waiting. Only what remains is appended to the
 * queue, and the whole operation is done under a single acquisition of the
 * queue lock.
 *
 * @isr_ok
 *
 * @param queue Address of the queue.
 * @param head Pointer to first node in singly-linked list.
 * @param tail Pointer to last node in singly-linked list.
 *
 * @retval 0 on success
 * @retval -EINVAL @a head or @a tail is a null pointer
 *
 */
int k_queue_append_list(struct k_queue *queue, void *head, void *tail);

/**
 * @brief Atomically add a list of elements to a queue.
 *
 * This routine adds a list of data items to @a queue in one operation.
 * The data items must be in a singly-linked list implemented using a
 * sys_slist_t object. Upon completion, the original list is empty.
 * The caller is responsible for ensuring that @a list is not concurrently
 * accessed by other threads or ISRs.
 *
 * As with k_queue_append_list(), waiting threads are served first, one item
 * each, and only the remainder reaches the queue.
 *
 * @isr_ok
 *
 * @param queue Address of the queue.
 * @param list Pointer to sys_slist_t object.
 *
 * @retval 0 on success
 * @retval -EINVAL @a list is empty
 */
int k_queue_merge_slist(struct k_queue *queue, sys_slist_t *list);

/**
 * @brief Get an element from a queue.
 *
 * This routine removes and returns the first data item of @a queue.
 *
 * When the item was queued by k_queue_alloc_append() or
 * k_queue_alloc_prepend(), the link allocated on its behalf is released here
 * and the caller receives the original data pointer. The queue lock is
 * released before the call returns.
 *
 * @note @a timeout must be set to K_NO_WAIT if called from ISR.
 *
 * @note A timeout and a k_queue_cancel_wait() are both reported as a null
 *       return; the two cannot be told apart from the return value alone.
 *
 * @isr_ok
 *
 * @param queue Address of the queue.
 * @param timeout Waiting period to obtain a data item, or one of the special
 *                values K_NO_WAIT and K_FOREVER.
 *
 * @retval non-NULL Address of the data item that was removed.
 * @retval NULL The queue was empty and @a timeout was K_NO_WAIT, the waiting
 *              period expired, or the wait was cancelled by
 *              k_queue_cancel_wait().
 */
__syscall void *k_queue_get(struct k_queue *queue, k_timeout_t timeout);

/**
 * @brief Remove an element from a queue.
 *
 * This routine removes @a data from @a queue, wherever it sits in the queue,
 * and releases the link allocated for it if it was queued by
 * k_queue_alloc_append() or k_queue_alloc_prepend().
 *
 * Queued items are compared by their data pointer, so items queued through the
 * allocating variants are found as well. The queue is walked once, so the cost
 * grows with the number of queued items.
 *
 * @note Removing an item does not wake a thread waiting in k_queue_get().
 *
 * @isr_ok
 *
 * @param queue Address of the queue.
 * @param data Address of the data item.
 *
 * @retval true @a data was found and removed.
 * @retval false @a data was not queued.
 */
bool k_queue_remove(struct k_queue *queue, void *data);

/**
 * @brief Append an element to a queue only if it's not present already.
 *
 * This routine appends @a data to @a queue unless an item carrying the same
 * data pointer is already queued. The membership test walks the queue, so the
 * cost grows with the number of queued items.
 *
 * The item is not copied, and its first pointer-sized field is used by the
 * queue as it is with k_queue_append().
 *
 * Items are compared by their data pointer, so items queued through
 * k_queue_alloc_append() or k_queue_alloc_prepend() are reported as present
 * as well, even though the queue holds a link allocated on their behalf
 * rather than the item itself.
 *
 * @note Returns true when a waiting thread takes @a data at once, in which
 *       case nothing is left in the queue.
 *
 * @isr_ok
 *
 * @param queue Address of the queue.
 * @param data Address of the data item.
 *
 * @retval true @a data was added, or handed directly to a waiting thread.
 * @retval false An item carrying the same data pointer was already queued.
 */
bool k_queue_unique_append(struct k_queue *queue, void *data);

/**
 * @brief Query a queue to see if it has data available.
 *
 * Note that the data might be already gone by the time this function returns
 * if other threads are also trying to read from the queue.
 *
 * @isr_ok
 *
 * @param queue Address of the queue.
 *
 * @retval 1 @a queue is empty.
 * @retval 0 @a queue holds at least one item.
 */
__syscall int k_queue_is_empty(struct k_queue *queue);

static inline int z_impl_k_queue_is_empty(struct k_queue *queue)
{
	return sys_sflist_is_empty(&queue->data_q) ? 1 : 0;
}

/**
 * @brief Peek element at the head of queue.
 *
 * Return element from the head of queue without removing it.
 *
 * @isr_ok
 *
 * @param queue Address of the queue.
 *
 * @retval non-NULL Address of the head element.
 * @retval NULL @a queue is empty.
 */
__syscall void *k_queue_peek_head(struct k_queue *queue);

/**
 * @brief Peek element at the tail of queue.
 *
 * Return element from the tail of queue without removing it.
 *
 * @isr_ok
 *
 * @param queue Address of the queue.
 *
 * @retval non-NULL Address of the tail element.
 * @retval NULL @a queue is empty.
 */
__syscall void *k_queue_peek_tail(struct k_queue *queue);

/**
 * @brief Statically define and initialize a queue.
 *
 * The queue can be accessed outside the module where it is defined using:
 *
 * @code extern struct k_queue <name>; @endcode
 *
 * @param name Name of the queue.
 */
#define K_QUEUE_DEFINE(name) \
	STRUCT_SECTION_ITERABLE(k_queue, name) = \
		Z_QUEUE_INITIALIZER(name)

/** @} */

/**
 * @brief futex structure
 *
 * A k_futex is a lightweight mutual exclusion primitive designed
 * to minimize kernel involvement. Uncontended operation relies
 * only on atomic access to shared memory. k_futex live in user
 * memory so that any address can be used as long as the thread
 * has access to the underlying memory. Futexes do not require
 * @kconfig{CONFIG_USERSPACE}.
 */
struct k_futex {
	/**
	 * Futex value. User mode threads operate on this value directly
	 * using atomic operations, and pass its expected content to
	 * k_futex_wait().
	 */
	atomic_t val;
	/**
	 * Threads currently blocked on the futex: incremented before a thread
	 * blocks and decremented by whoever unblocks it (a waker, or the thread
	 * itself on timeout), so a woken thread never touches the futex again.
	 * Callers zero-initialize it and may read it as a hint, e.g. to skip a
	 * wake-up when nobody is waiting.
	 */
	atomic_t waiters;
};

/**
 * @defgroup futex_apis FUTEX APIs
 * @ingroup kernel_apis
 * @{
 */

/**
 * @brief Pend the current thread on a futex
 *
 * Tests that the supplied futex contains the expected value, and if so,
 * goes to sleep until some other thread calls k_futex_wake() on it.
 *
 * @param futex Address of the futex.
 * @param expected Expected value of the futex, if it is different the caller
 *		   will not wait on it.
 * @param timeout Waiting period on the futex, or one of the special values
 *                K_NO_WAIT or K_FOREVER.
 * @retval -EACCES Caller does not have write access to futex address.
 * @retval -EAGAIN If the futex value did not match the expected parameter.
 * @retval -ETIMEDOUT Thread woke up due to timeout and not a futex wakeup.
 * @retval 0 if the caller went to sleep and was woken up. The caller
 *	     should check the futex's value on wakeup to determine if it needs
 *	     to block again.
 */
__syscall int k_futex_wait(struct k_futex *futex, atomic_val_t expected, k_timeout_t timeout);

/**
 * @brief Pend the current thread on a futex, unless a signal ends the wait
 *
 * As k_futex_wait(), except that a signal queued to the calling thread while it waits, which
 * the thread does not block, ends the wait with -EINTR. With @a restart, the wait goes on to
 * its original deadline once the handler of a signal installed with @ref K_SIG_SA_RESTART has
 * run.
 *
 * @param futex Address of the futex.
 * @param expected Expected value of the futex, if it is different the caller
 *		   will not wait on it.
 * @param timeout Waiting period on the futex, or one of the special values
 *                K_NO_WAIT or K_FOREVER.
 * @param restart Whether the wait goes on after a handler installed with @ref K_SIG_SA_RESTART.
 * @retval -EACCES Caller does not have write access to futex address.
 * @retval -EAGAIN If the futex value did not match the expected parameter.
 * @retval -ETIMEDOUT Thread woke up due to timeout and not a futex wakeup.
 * @retval -EINTR A signal ended the wait.
 * @retval 0 if the caller went to sleep and was woken up. The caller
 *	     should check the futex's value on wakeup to determine if it needs
 *	     to block again.
 */
__syscall int k_futex_wait_interruptible(struct k_futex *futex, atomic_t expected,
					 k_timeout_t timeout, bool restart);

/**
 * @brief Wake one/all threads pending on a futex
 *
 * Wake up the highest priority thread pending on the supplied futex, or
 * wakeup all the threads pending on the supplied futex, and the behavior
 * depends on wake_all.
 *
 * @param futex Futex to wake up pending threads.
 * @param wake_all If true, wake up all pending threads; If false,
 *                 wakeup the highest priority thread.
 * @retval -EACCES Caller does not have access to the futex address.
 * @retval >=0 Number of threads that were woken up.
 */
__syscall int k_futex_wake(struct k_futex *futex, bool wake_all);

/** @} */

/**
 * @defgroup event_apis Event APIs
 * @ingroup kernel_apis
 * @{
 */

/**
 * Event Structure
 * @ingroup event_apis
 */

/**
 * @brief Kernel Event structure
 *
 * This structure is used to represent kernel events. All the members
 * are internal and should not be accessed directly.
 */

struct k_event {
/**
 * @cond INTERNAL_HIDDEN
 */
	_wait_q_t         wait_q;
	uint32_t          events;
	struct k_spinlock lock;

#ifdef CONFIG_OBJ_CORE_EVENT
	struct k_obj_core obj_core;
#endif
/**
 * INTERNAL_HIDDEN @endcond
 */
};

/**
 * @cond INTERNAL_HIDDEN
 */
#define Z_EVENT_INITIALIZER(obj) \
	{ \
	.wait_q = Z_WAIT_Q_INIT(&obj.wait_q), \
	.events = 0, \
	.lock = {}, \
	}
/**
 * INTERNAL_HIDDEN @endcond
 */

/**
 * @brief Initialize an event object
 *
 * This routine initializes an event object, prior to its first use.
 *
 * @param event Address of the event object.
 */
__syscall void k_event_init(struct k_event *event);

/**
 * @brief Post one or more events to an event object
 *
 * This routine posts one or more events to an event object. All tasks waiting
 * on the event object @a event whose waiting conditions become met by this
 * posting immediately unpend.
 *
 * Posting differs from setting in that posted events are merged together with
 * the current set of events tracked by the event object.
 *
 * @isr_ok
 *
 * @param event Address of the event object
 * @param events Set of events to post to @a event
 *
 * @return Previous value of the events that are being posted, i.e. the bits
 *         of @a events that were already set in @a event before this call
 */
__syscall uint32_t k_event_post(struct k_event *event, uint32_t events);

/**
 * @brief Set the events in an event object
 *
 * This routine sets the events stored in event object to the specified value.
 * All tasks waiting on the event object @a event whose waiting conditions
 * become met by this immediately unpend.
 *
 * Setting differs from posting in that set events replace the current set of
 * events tracked by the event object.
 *
 * @isr_ok
 *
 * @param event Address of the event object
 * @param events Set of events to set in @a event
 *
 * @return Previous value of the events in @a event
 */
__syscall uint32_t k_event_set(struct k_event *event, uint32_t events);

/**
 * @brief Set or clear the events in an event object
 *
 * This routine sets the events stored in event object to the specified value.
 * All tasks waiting on the event object @a event whose waiting conditions
 * become met by this immediately unpend. Unlike @ref k_event_set, this routine
 * allows specific event bits to be set and cleared as determined by the mask.
 *
 * @isr_ok
 *
 * @param event Address of the event object
 * @param events Set of events to set/clear in @a event
 * @param events_mask Mask to be applied to @a events
 *
 * @return Previous value of the events in @a events_mask
 */
__syscall uint32_t k_event_set_masked(struct k_event *event, uint32_t events,
				  uint32_t events_mask);

/**
 * @brief Clear the events in an event object
 *
 * This routine clears (resets) the specified events stored in an event object.
 *
 * @isr_ok
 *
 * @param event Address of the event object
 * @param events Set of events to clear in @a event
 *
 * @return Previous state of the events specified by @a events (any events
 *         not selected by @a events are not reported)
 */
__syscall uint32_t k_event_clear(struct k_event *event, uint32_t events);

/**
 * @brief Wait for any of the specified events
 *
 * This routine waits on event object @a event until any of the specified
 * events have been delivered to the event object, or the maximum wait time
 * @a timeout has expired. A thread may wait on up to 32 distinctly numbered
 * events that are expressed as bits in a single 32-bit word.
 *
 * @note The caller must be careful when resetting if there are multiple threads
 * waiting for the event object @a event.
 *
 * @note This function may be called from ISR context only when @a timeout is
 * set to K_NO_WAIT.
 *
 * @param event Address of the event object
 * @param events Set of desired events on which to wait
 * @param reset If true, clear the set of events tracked by the event object
 *              before waiting. If false, do not clear the events.
 * @param timeout Waiting period for the desired set of events or one of the
 *                special values K_NO_WAIT and K_FOREVER.
 *
 * @note If @p events is zero, this function returns 0 immediately. If @p reset is true,
 *       the events currently tracked by the event object are reset before returning.
 *
 * @retval non-zero set of matching events upon success
 * @retval 0 if matching events were not received within the specified time
 */
__syscall uint32_t k_event_wait(struct k_event *event, uint32_t events,
				bool reset, k_timeout_t timeout);

/**
 * @brief Wait for all of the specified events
 *
 * This routine waits on event object @a event until all of the specified
 * events have been delivered to the event object, or the maximum wait time
 * @a timeout has expired. A thread may wait on up to 32 distinctly numbered
 * events that are expressed as bits in a single 32-bit word.
 *
 * @note The caller must be careful when resetting if there are multiple threads
 * waiting for the event object @a event.
 *
 * @note This function may be called from ISR context only when @a timeout is
 * set to K_NO_WAIT.
 *
 * @param event Address of the event object
 * @param events Set of desired events on which to wait
 * @param reset If true, clear the set of events tracked by the event object
 *              before waiting. If false, do not clear the events.
 * @param timeout Waiting period for the desired set of events or one of the
 *                special values K_NO_WAIT and K_FOREVER.
 *
 * @note If @p events is zero, this function returns 0 immediately. If @p reset is true,
 *       the events currently tracked by the event object are reset before returning.
 *
 * @retval non-zero set of matching events upon success
 * @retval 0 if matching events were not received within the specified time
 */
__syscall uint32_t k_event_wait_all(struct k_event *event, uint32_t events,
				    bool reset, k_timeout_t timeout);

/**
 * @brief Wait for any of the specified events (safe version)
 *
 * This call is nearly identical to @ref k_event_wait with the main difference
 * being that the safe version atomically clears received events from the
 * event object. This mitigates the need for calling @ref k_event_clear, or
 * passing a "reset" argument, since doing so may result in lost event
 * information.
 *
 * @param event Address of the event object
 * @param events Set of desired events on which to wait
 * @param reset If true, clear the set of events tracked by the event object
 *              before waiting. If false, do not clear the events.
 * @param timeout Waiting period for the desired set of events or one of the
 *                special values K_NO_WAIT and K_FOREVER.
 *
 * @note If @p events is zero, this function returns 0 immediately. If @p reset is true,
 *       the events currently tracked by the event object are reset before returning.
 *
 * @retval non-zero set of matching events upon success
 * @retval 0 if no matching event was received within the specified time
 */
__syscall uint32_t k_event_wait_safe(struct k_event *event, uint32_t events,
				     bool reset, k_timeout_t timeout);

/**
 * @brief Wait for all of the specified events (safe version)
 *
 * This call is nearly identical to @ref k_event_wait_all with the main
 * difference being that the safe version atomically clears received events
 * from the event object. This mitigates the need for calling
 * @ref k_event_clear, or passing a "reset" argument, since doing so may
 * result in lost event information.
 *
 * @param event Address of the event object
 * @param events Set of desired events on which to wait
 * @param reset If true, clear the set of events tracked by the event object
 *              before waiting. If false, do not clear the events.
 * @param timeout Waiting period for the desired set of events or one of the
 *                special values K_NO_WAIT and K_FOREVER.
 *
 * @note If @p events is zero, this function returns 0 immediately. If @p reset is true,
 *       the events currently tracked by the event object are reset before returning.
 *
 * @retval non-zero set of matching events upon success
 * @retval 0 if all matching events were not received within the specified time
 */
__syscall uint32_t k_event_wait_all_safe(struct k_event *event, uint32_t events,
					 bool reset, k_timeout_t timeout);

/**
 * @brief Test the events currently tracked in the event object
 *
 * @isr_ok
 *
 * @param event Address of the event object
 * @param events_mask Set of desired events to test
 *
 * @return Current value of events in @a events_mask
 */
static inline uint32_t k_event_test(struct k_event *event, uint32_t events_mask)
{
	return k_event_wait(event, events_mask, false, K_NO_WAIT);
}

/**
 * @brief Statically define and initialize an event object
 *
 * The event can be accessed outside the module where it is defined using:
 *
 * @code extern struct k_event <name>; @endcode
 *
 * @param name Name of the event object.
 */
#define K_EVENT_DEFINE(name)                                   \
	STRUCT_SECTION_ITERABLE(k_event, name) =               \
		Z_EVENT_INITIALIZER(name);

/** @} */

/**
 * @brief Kernel FIFO structure
 *
 * All the members are internal and should not be accessed directly.
 */
struct k_fifo {
/**
 * @cond INTERNAL_HIDDEN
 */
	struct k_queue _queue;
#ifdef CONFIG_OBJ_CORE_FIFO
	struct k_obj_core  obj_core;
#endif
/**
 * INTERNAL_HIDDEN @endcond
 */
};

/**
 * @cond INTERNAL_HIDDEN
 */
#define Z_FIFO_INITIALIZER(obj) \
	{ \
	._queue = Z_QUEUE_INITIALIZER(obj._queue) \
	}
/**
 * INTERNAL_HIDDEN @endcond
 */

/**
 * @defgroup fifo_apis FIFO APIs
 * @ingroup kernel_apis
 * @{
 *
 * A FIFO is a typed view of a queue, so for user threads the object to grant
 * with k_object_access_grant() is the underlying @ref k_queue, not the wrapper.
 * The macros that expand to a system call are callable from a user thread:
 * k_fifo_init(), k_fifo_cancel_wait(), k_fifo_alloc_put(), k_fifo_get(),
 * k_fifo_is_empty(), k_fifo_peek_head() and k_fifo_peek_tail(). k_fifo_put(),
 * k_fifo_put_list() and k_fifo_put_slist() expand to k_queue_append(),
 * k_queue_append_list() and k_queue_merge_slist(), none of which is a system
 * call, so those three stay in supervisor mode.
 */

/**
 * @brief Initialize a FIFO queue.
 *
 * This routine initializes a FIFO queue, prior to its first use. The FIFO is
 * left empty, with no thread waiting on it.
 *
 * @note @a fifo must be initialized before any other FIFO API is called on it,
 *       and must not be initialized again while it is in use.
 *
 * @param fifo Address of the FIFO queue.
 */
#define k_fifo_init(fifo)                                    \
	({                                                   \
	SYS_PORT_TRACING_OBJ_FUNC_ENTER(k_fifo, init, fifo); \
	k_queue_init(&(fifo)->_queue);                       \
	K_OBJ_CORE_INIT(K_OBJ_CORE(fifo), _obj_type_fifo);   \
	K_OBJ_CORE_LINK(K_OBJ_CORE(fifo));                   \
	SYS_PORT_TRACING_OBJ_FUNC_EXIT(k_fifo, init, fifo);  \
	})

/**
 * @brief Cancel waiting on a FIFO queue.
 *
 * This routine causes the first thread pending on @a fifo, if any, to return
 * from k_fifo_get() with a null value, as if its timeout had expired. Every
 * k_poll() call waiting on @a fifo is woken with -EINTR and the
 * K_POLL_STATE_CANCELLED state, and every k_work_poll item waiting on it is
 * submitted.
 *
 * @note Does nothing when no thread or k_work_poll item is waiting on @a fifo.
 *
 * @isr_ok
 *
 * @param fifo Address of the FIFO queue.
 */
#define k_fifo_cancel_wait(fifo) \
	({ \
	SYS_PORT_TRACING_OBJ_FUNC_ENTER(k_fifo, cancel_wait, fifo); \
	k_queue_cancel_wait(&(fifo)->_queue); \
	SYS_PORT_TRACING_OBJ_FUNC_EXIT(k_fifo, cancel_wait, fifo); \
	})

/**
 * @brief Add an element to a FIFO queue.
 *
 * This routine adds @a data to the end of @a fifo.
 *
 * The item is not copied. The FIFO keeps its link in the first pointer-sized
 * field of @a data, which is why that field is reserved for the kernel and why
 * @a data must be aligned as required for a pointer. The item must stay valid
 * until it has been retrieved with k_fifo_get(), and the reserved field must
 * not be written to while it is queued. The rest of the item stays available
 * to the caller and may be updated in place; k_fifo_peek_head() and
 * k_fifo_peek_tail() rely on exactly that.
 *
 * If a thread is already waiting in k_fifo_get() on @a fifo, @a data is handed
 * to that thread directly and never enters the FIFO.
 *
 * @isr_ok
 *
 * @param fifo Address of the FIFO.
 * @param data Address of the data item.
 */
#define k_fifo_put(fifo, data) \
	({ \
	void *_data = data; \
	SYS_PORT_TRACING_OBJ_FUNC_ENTER(k_fifo, put, fifo, _data); \
	k_queue_append(&(fifo)->_queue, _data); \
	SYS_PORT_TRACING_OBJ_FUNC_EXIT(k_fifo, put, fifo, _data); \
	})

/**
 * @brief Add an element to a FIFO queue.
 *
 * This routine adds @a data to the end of @a fifo, like k_fifo_put(), except
 * that the queue link is taken from a pool instead of from @a data itself. The
 * link is released automatically once the item has been retrieved, and the
 * first pointer-sized field of @a data stays available to the caller. The data
 * is not copied.
 *
 * The link is allocated from the resource pool of the calling thread, or from
 * the system heap when called from ISR context. A thread inherits the resource
 * pool of the thread that creates it, and the main thread starts on the system
 * heap when CONFIG_HEAP_MEM_POOL_SIZE is set, so threads have a pool by
 * default; see k_thread_heap_assign() and k_thread_system_pool_assign(). Only
 * a thread left without a pool fails here, with -ENOMEM, and it does so
 * whether or not CONFIG_HEAP_MEM_POOL_SIZE is set.
 *
 * If a thread is already waiting in k_fifo_get() on @a fifo, @a data is handed
 * to that thread directly, no link is allocated, and this routine cannot fail.
 *
 * @note The link is allocated with the queue lock held, so the allocator's
 *       lock nests inside the queue lock and the cost of the allocation is
 *       part of the critical section.
 *
 * @isr_ok
 *
 * @param fifo Address of the FIFO.
 * @param data Address of the data item.
 *
 * @retval 0 on success
 * @retval -ENOMEM The resource pool of the calling thread has insufficient RAM
 */
#define k_fifo_alloc_put(fifo, data) \
	({ \
	void *_data = data; \
	SYS_PORT_TRACING_OBJ_FUNC_ENTER(k_fifo, alloc_put, fifo, _data); \
	int fap_ret = k_queue_alloc_append(&(fifo)->_queue, _data); \
	SYS_PORT_TRACING_OBJ_FUNC_EXIT(k_fifo, alloc_put, fifo, _data, fap_ret); \
	fap_ret; \
	})

/**
 * @brief Atomically add a list of elements to a FIFO.
 *
 * This routine adds a list of data items to @a fifo in one operation.
 * The data items must be in a singly-linked list, with the first pointer-sized
 * field in each data item pointing to the next data item; the list must be
 * NULL-terminated.
 *
 * Waiting threads are served first, one item each, until either the list is
 * exhausted or no thread is left waiting. Only what remains is added to the
 * FIFO, and the whole operation is done under a single acquisition of the
 * queue lock.
 *
 * @isr_ok
 *
 * @param fifo Address of the FIFO queue.
 * @param head Pointer to first node in singly-linked list.
 * @param tail Pointer to last node in singly-linked list.
 *
 * @retval 0 on success
 * @retval -EINVAL @a head or @a tail is a null pointer
 */
#define k_fifo_put_list(fifo, head, tail) \
	({ \
	SYS_PORT_TRACING_OBJ_FUNC_ENTER(k_fifo, put_list, fifo, head, tail); \
	k_queue_append_list(&(fifo)->_queue, head, tail); \
	SYS_PORT_TRACING_OBJ_FUNC_EXIT(k_fifo, put_list, fifo, head, tail); \
	})

/**
 * @brief Atomically add a list of elements to a FIFO queue.
 *
 * This routine adds a list of data items to @a fifo in one operation.
 * The data items must be in a singly-linked list implemented using a
 * sys_slist_t object. Upon completion, the original list is empty.
 * The caller is responsible for ensuring that @a list is not concurrently
 * accessed by other threads or ISRs.
 *
 * As with k_fifo_put_list(), waiting threads are served first, one item each,
 * and only the remainder reaches the FIFO.
 *
 * @isr_ok
 *
 * @param fifo Address of the FIFO queue.
 * @param list Pointer to sys_slist_t object.
 *
 * @retval 0 on success
 * @retval -EINVAL @a list is empty
 */
#define k_fifo_put_slist(fifo, list) \
	({ \
	SYS_PORT_TRACING_OBJ_FUNC_ENTER(k_fifo, put_slist, fifo, list); \
	k_queue_merge_slist(&(fifo)->_queue, list); \
	SYS_PORT_TRACING_OBJ_FUNC_EXIT(k_fifo, put_slist, fifo, list); \
	})

/**
 * @brief Get an element from a FIFO queue.
 *
 * This routine removes and returns the first data item of @a fifo, that is the
 * one that was added first.
 *
 * When the item was added by k_fifo_alloc_put(), the link allocated on its
 * behalf is released here and the caller receives the original data pointer.
 * The queue lock is released before the call returns.
 *
 * @note @a timeout must be set to K_NO_WAIT if called from ISR.
 *
 * @note A timeout and a k_fifo_cancel_wait() are both reported as a null
 *       return; the two cannot be told apart from the return value alone.
 *
 * @isr_ok
 *
 * @param fifo Address of the FIFO queue.
 * @param timeout Waiting period to obtain a data item,
 *                or one of the special values K_NO_WAIT and K_FOREVER.
 *
 * @retval non-NULL Address of the data item that was removed.
 * @retval NULL The FIFO was empty and @a timeout was K_NO_WAIT, the waiting
 *              period expired, or the wait was cancelled by
 *              k_fifo_cancel_wait().
 */
#define k_fifo_get(fifo, timeout) \
	({ \
	SYS_PORT_TRACING_OBJ_FUNC_ENTER(k_fifo, get, fifo, timeout); \
	void *fg_ret = k_queue_get(&(fifo)->_queue, timeout); \
	SYS_PORT_TRACING_OBJ_FUNC_EXIT(k_fifo, get, fifo, timeout, fg_ret); \
	fg_ret; \
	})

/**
 * @brief Query a FIFO queue to see if it has data available.
 *
 * Note that the data might be already gone by the time this function returns
 * if other threads are also trying to read from the FIFO.
 *
 * @isr_ok
 *
 * @param fifo Address of the FIFO queue.
 *
 * @retval 1 @a fifo is empty.
 * @retval 0 @a fifo holds at least one item.
 */
#define k_fifo_is_empty(fifo) \
	k_queue_is_empty(&(fifo)->_queue)

/**
 * @brief Peek element at the head of a FIFO queue.
 *
 * Return element from the head of FIFO queue without removing it. A usecase
 * for this is if elements of the FIFO object are themselves containers. Then
 * on each iteration of processing, a head container will be peeked,
 * and some data processed out of it, and only if the container is empty,
 * it will be completely remove from the FIFO queue.
 *
 * @isr_ok
 *
 * @param fifo Address of the FIFO queue.
 *
 * @retval non-NULL Address of the head element.
 * @retval NULL @a fifo is empty.
 */
#define k_fifo_peek_head(fifo) \
	({ \
	SYS_PORT_TRACING_OBJ_FUNC_ENTER(k_fifo, peek_head, fifo); \
	void *fph_ret = k_queue_peek_head(&(fifo)->_queue); \
	SYS_PORT_TRACING_OBJ_FUNC_EXIT(k_fifo, peek_head, fifo, fph_ret); \
	fph_ret; \
	})

/**
 * @brief Peek element at the tail of FIFO queue.
 *
 * Return element from the tail of FIFO queue (without removing it). A usecase
 * for this is if elements of the FIFO queue are themselves containers. Then
 * it may be useful to add more data to the last container in a FIFO queue.
 *
 * @isr_ok
 *
 * @param fifo Address of the FIFO queue.
 *
 * @retval non-NULL Address of the tail element.
 * @retval NULL @a fifo is empty.
 */
#define k_fifo_peek_tail(fifo) \
	({ \
	SYS_PORT_TRACING_OBJ_FUNC_ENTER(k_fifo, peek_tail, fifo); \
	void *fpt_ret = k_queue_peek_tail(&(fifo)->_queue); \
	SYS_PORT_TRACING_OBJ_FUNC_EXIT(k_fifo, peek_tail, fifo, fpt_ret); \
	fpt_ret; \
	})

/**
 * @brief Statically define and initialize a FIFO queue.
 *
 * The FIFO queue can be accessed outside the module where it is defined using:
 *
 * @code extern struct k_fifo <name>; @endcode
 *
 * @param name Name of the FIFO queue.
 */
#define K_FIFO_DEFINE(name) \
	STRUCT_SECTION_ITERABLE(k_fifo, name) = \
		Z_FIFO_INITIALIZER(name)

/** @} */

/**
 * @brief Kernel LIFO structure
 *
 * All the members are internal and should not be accessed directly.
 */
struct k_lifo {
/**
 * @cond INTERNAL_HIDDEN
 */
	struct k_queue _queue;
#ifdef CONFIG_OBJ_CORE_LIFO
	struct k_obj_core  obj_core;
#endif
/**
 * INTERNAL_HIDDEN @endcond
 */
};

/**
 * @cond INTERNAL_HIDDEN
 */
#define Z_LIFO_INITIALIZER(obj) \
	{ \
	._queue = Z_QUEUE_INITIALIZER(obj._queue) \
	}
/**
 * INTERNAL_HIDDEN @endcond
 */

/**
 * @defgroup lifo_apis LIFO APIs
 * @ingroup kernel_apis
 * @{
 *
 * A LIFO is a typed view of a queue, so the same rule applies as for the FIFO:
 * a user thread needs the underlying @ref k_queue granted to it. k_lifo_init(),
 * k_lifo_alloc_put() and k_lifo_get() expand to system calls and are callable
 * from a user thread, while k_lifo_put() expands to k_queue_prepend(), which is
 * supervisor mode only.
 */

/**
 * @brief Initialize a LIFO queue.
 *
 * This routine initializes a LIFO queue object, prior to its first use. The
 * LIFO is left empty, with no thread waiting on it.
 *
 * @note @a lifo must be initialized before any other LIFO API is called on it,
 *       and must not be initialized again while it is in use.
 *
 * @param lifo Address of the LIFO queue.
 */
#define k_lifo_init(lifo)                                    \
	({                                                   \
	SYS_PORT_TRACING_OBJ_FUNC_ENTER(k_lifo, init, lifo); \
	k_queue_init(&(lifo)->_queue);                       \
	K_OBJ_CORE_INIT(K_OBJ_CORE(lifo), _obj_type_lifo);   \
	K_OBJ_CORE_LINK(K_OBJ_CORE(lifo));                   \
	SYS_PORT_TRACING_OBJ_FUNC_EXIT(k_lifo, init, lifo);  \
	})

/**
 * @brief Add an element to a LIFO queue.
 *
 * This routine adds @a data to the head of @a lifo, so that it is the next
 * item k_lifo_get() returns.
 *
 * The item is not copied. The LIFO keeps its link in the first pointer-sized
 * field of @a data, which is why that field is reserved for the kernel and why
 * @a data must be aligned as required for a pointer. The item must stay valid
 * until it has been retrieved with k_lifo_get(), and the reserved field must
 * not be written to while it is queued. The rest of the item stays available
 * to the caller and may be updated in place.
 *
 * If a thread is already waiting in k_lifo_get() on @a lifo, @a data is handed
 * to that thread directly and never enters the LIFO.
 *
 * @isr_ok
 *
 * @param lifo Address of the LIFO queue.
 * @param data Address of the data item.
 */
#define k_lifo_put(lifo, data) \
	({ \
	void *_data = data; \
	SYS_PORT_TRACING_OBJ_FUNC_ENTER(k_lifo, put, lifo, _data); \
	k_queue_prepend(&(lifo)->_queue, _data); \
	SYS_PORT_TRACING_OBJ_FUNC_EXIT(k_lifo, put, lifo, _data); \
	})

/**
 * @brief Add an element to a LIFO queue.
 *
 * This routine adds @a data to the head of @a lifo, like k_lifo_put(), except
 * that the queue link is taken from a pool instead of from @a data itself. The
 * link is released automatically once the item has been retrieved, and the
 * first pointer-sized field of @a data stays available to the caller. The data
 * is not copied.
 *
 * The link is allocated from the resource pool of the calling thread, or from
 * the system heap when called from ISR context. A thread inherits the resource
 * pool of the thread that creates it, and the main thread starts on the system
 * heap when CONFIG_HEAP_MEM_POOL_SIZE is set, so threads have a pool by
 * default; see k_thread_heap_assign() and k_thread_system_pool_assign(). Only
 * a thread left without a pool fails here, with -ENOMEM, and it does so
 * whether or not CONFIG_HEAP_MEM_POOL_SIZE is set.
 *
 * If a thread is already waiting in k_lifo_get() on @a lifo, @a data is handed
 * to that thread directly, no link is allocated, and this routine cannot fail.
 *
 * @note The link is allocated with the queue lock held, so the allocator's
 *       lock nests inside the queue lock and the cost of the allocation is
 *       part of the critical section.
 *
 * @isr_ok
 *
 * @param lifo Address of the LIFO.
 * @param data Address of the data item.
 *
 * @retval 0 on success
 * @retval -ENOMEM The resource pool of the calling thread has insufficient RAM
 */
#define k_lifo_alloc_put(lifo, data) \
	({ \
	void *_data = data; \
	SYS_PORT_TRACING_OBJ_FUNC_ENTER(k_lifo, alloc_put, lifo, _data); \
	int lap_ret = k_queue_alloc_prepend(&(lifo)->_queue, _data); \
	SYS_PORT_TRACING_OBJ_FUNC_EXIT(k_lifo, alloc_put, lifo, _data, lap_ret); \
	lap_ret; \
	})

/** Mask to isolate mutex type from other mutex flags */
#define K_MUTEX_TYPE_MASK BIT_MASK(3)

/** Extract mutex type from @p opts */
#define K_MUTEX_TYPE(opts) ((opts) & K_MUTEX_TYPE_MASK)

/** Mutex option for recursive locking */
#define K_MUTEX_RECURSIVE 0

/** Mutex option for normal (non-recursive) locking */
#define K_MUTEX_NORMAL 1

/** Mutex option for error checking */
#define K_MUTEX_ERRORCHECK 2

/**
 * Mutex option for priority inheritance: always in effect for a k_mutex, selects the
 * kernel-backed implementation of a sys_mutex.
 */
#define K_MUTEX_PRIO_INHERIT BIT(3)

/**
 * @brief Get an element from a LIFO queue.
 *
 * This routine removes and returns the most recently added data item of
 * @a lifo.
 *
 * When the item was added by k_lifo_alloc_put(), the link allocated on its
 * behalf is released here and the caller receives the original data pointer.
 * The queue lock is released before the call returns.
 *
 * @note @a timeout must be set to K_NO_WAIT if called from ISR.
 *
 * @note A timeout is reported as a null return. No cancel operation exists for
 *       a LIFO, so a null return from a waiting call is a timeout and nothing
 *       else.
 *
 * @isr_ok
 *
 * @param lifo Address of the LIFO queue.
 * @param timeout Waiting period to obtain a data item,
 *                or one of the special values K_NO_WAIT and K_FOREVER.
 *
 * @retval non-NULL Address of the data item that was removed.
 * @retval NULL The LIFO was empty and @a timeout was K_NO_WAIT, or the waiting
 *              period expired.
 */
#define k_lifo_get(lifo, timeout) \
	({ \
	SYS_PORT_TRACING_OBJ_FUNC_ENTER(k_lifo, get, lifo, timeout); \
	void *lg_ret = k_queue_get(&(lifo)->_queue, timeout); \
	SYS_PORT_TRACING_OBJ_FUNC_EXIT(k_lifo, get, lifo, timeout, lg_ret); \
	lg_ret; \
	})

/**
 * @brief Statically define and initialize a LIFO queue.
 *
 * The LIFO queue can be accessed outside the module where it is defined using:
 *
 * @code extern struct k_lifo <name>; @endcode
 *
 * @param name Name of the fifo.
 */
#define K_LIFO_DEFINE(name) \
	STRUCT_SECTION_ITERABLE(k_lifo, name) = \
		Z_LIFO_INITIALIZER(name)

/** @} */

/**
 * @cond INTERNAL_HIDDEN
 */
#define K_STACK_FLAG_ALLOC	((uint8_t)1)	/* Buffer was allocated */

typedef uintptr_t stack_data_t;

struct k_stack {
	_wait_q_t wait_q;
	struct k_spinlock lock;
	stack_data_t *base, *next, *top;

	uint8_t flags;

#ifdef CONFIG_OBJ_CORE_STACK
	struct k_obj_core  obj_core;
#endif
};

#define Z_STACK_INITIALIZER(obj, stack_buffer, stack_num_entries) \
	{ \
	.wait_q = Z_WAIT_Q_INIT(&(obj).wait_q),	\
	.base = (stack_buffer), \
	.next = (stack_buffer), \
	.top = (stack_buffer) + (stack_num_entries), \
	}
/**
 * INTERNAL_HIDDEN @endcond
 */

/**
 * @defgroup stack_apis Stack APIs
 * @ingroup kernel_apis
 * @{
 */

/**
 * @brief Initialize a stack.
 *
 * This routine initializes a stack object, prior to its first use.
 *
 * @param stack Address of the stack.
 * @param buffer Address of array used to hold stacked values.
 * @param num_entries Maximum number of values that can be stacked.
 */
void k_stack_init(struct k_stack *stack,
		  stack_data_t *buffer, uint32_t num_entries);


/**
 * @brief Initialize a stack.
 *
 * This routine initializes a stack object, prior to its first use. Internal
 * buffers will be allocated from the calling thread's resource pool.
 * This memory will be released if k_stack_cleanup() is called, or
 * userspace is enabled and the stack object loses all references to it.
 *
 * @param stack Address of the stack.
 * @param num_entries Maximum number of values that can be stacked.
 *
 * @retval 0 on success
 * @retval -ENOMEM if memory couldn't be allocated
 */

__syscall int32_t k_stack_alloc_init(struct k_stack *stack,
				   uint32_t num_entries);

/**
 * @brief Release a stack's allocated buffer
 *
 * If a stack object was given a dynamically allocated buffer via
 * k_stack_alloc_init(), this will free it. This function does nothing
 * if the buffer wasn't dynamically allocated.
 *
 * @param stack Address of the stack.
 * @retval 0 on success
 * @retval -EAGAIN when object is still in use
 */
int k_stack_cleanup(struct k_stack *stack);

/**
 * @brief Push an element onto a stack.
 *
 * This routine adds a stack_data_t value @a data to @a stack.
 *
 * @isr_ok
 *
 * @param stack Address of the stack.
 * @param data Value to push onto the stack.
 *
 * @retval 0 on success
 * @retval -ENOMEM if stack is full
 */
__syscall int k_stack_push(struct k_stack *stack, stack_data_t data);

/**
 * @brief Pop an element from a stack.
 *
 * This routine removes a stack_data_t value from @a stack in a "last in,
 * first out" manner and stores the value in @a data.
 *
 * @note @a timeout must be set to K_NO_WAIT if called from ISR.
 *
 * @isr_ok
 *
 * @param stack Address of the stack.
 * @param data Address of area to hold the value popped from the stack.
 * @param timeout Waiting period to obtain a value,
 *                or one of the special values K_NO_WAIT and
 *                K_FOREVER.
 *
 * @retval 0 Element popped from stack.
 * @retval -EBUSY Returned without waiting.
 * @retval -EAGAIN Waiting period timed out.
 */
__syscall int k_stack_pop(struct k_stack *stack, stack_data_t *data,
			  k_timeout_t timeout);

/**
 * @brief Statically define and initialize a stack
 *
 * The stack can be accessed outside the module where it is defined using:
 *
 * @code extern struct k_stack <name>; @endcode
 *
 * @param name Name of the stack.
 * @param stack_num_entries Maximum number of values that can be stacked.
 */
#define K_STACK_DEFINE(name, stack_num_entries)                \
	stack_data_t __noinit                                  \
		_k_stack_buf_##name[(stack_num_entries)];      \
	STRUCT_SECTION_ITERABLE(k_stack, name) =               \
		Z_STACK_INITIALIZER(name, _k_stack_buf_##name, \
				    stack_num_entries)

/** @} */

/**
 * @cond INTERNAL_HIDDEN
 */
struct k_work;
struct k_work_q;
struct k_work_queue_config;
extern struct k_work_q k_sys_work_q;
/**
 * INTERNAL_HIDDEN @endcond
 */

/**
 * @defgroup mutex_apis Mutex APIs
 * @ingroup kernel_apis
 * @{
 */

/**
 * @brief Kernel mutex structure
 *
 * All the members are internal and should not be accessed directly.
 */
struct k_mutex {
/**
 * @cond INTERNAL_HIDDEN
 */
	/** Mutex wait queue */
	_wait_q_t wait_q;
	/** Mutex owner */
	struct k_thread *owner;

	/** Current lock count */
	uint32_t lock_count;

#if defined(CONFIG_MUTEX_OPTIONS) || defined(__DOXYGEN__)
	/** Mutex options */
	uint32_t options;
#endif

#if Z_MUTEX_PI_ENABLED
	/** Node for linking this mutex into the owner thread's held_mutexes list */
	sys_snode_t held_node;
#endif /* Z_MUTEX_PI_ENABLED */

#ifdef CONFIG_OBJ_CORE_MUTEX
	struct k_obj_core obj_core;
#endif
#ifdef CONFIG_MUTEX_VALIDATE
	/** Sentinel written to K_MUTEX_MAGIC by k_mutex_init() and Z_MUTEX_INITIALIZER. */
	uintptr_t magic;
#endif
/**
 * INTERNAL_HIDDEN @endcond
 */
};

/**
 * @cond INTERNAL_HIDDEN
 */
#if Z_MUTEX_PI_ENABLED
#define Z_MUTEX_HELD_NODE_INIT	.held_node = {NULL},
#else
#define Z_MUTEX_HELD_NODE_INIT
#endif

#ifdef CONFIG_MUTEX_VALIDATE
/** Magic sentinel for k_mutex, equal to K_OBJ_TYPE_MUTEX_ID ("MUTX"). */
#define K_MUTEX_MAGIC K_OBJ_TYPE_MUTEX_ID
#define Z_MUTEX_MAGIC_INIT .magic = K_MUTEX_MAGIC,
#else
#define Z_MUTEX_MAGIC_INIT
#endif

#define Z_MUTEX_INITIALIZER_EXT(obj, opts) \
	{ \
	.wait_q = Z_WAIT_Q_INIT(&(obj).wait_q), \
	.owner = NULL, \
	.lock_count = 0, \
	COND_CODE_1(CONFIG_MUTEX_OPTIONS, (.options = (opts),), ()) \
	Z_MUTEX_HELD_NODE_INIT \
	Z_MUTEX_MAGIC_INIT \
	}

#define Z_MUTEX_INITIALIZER(obj) Z_MUTEX_INITIALIZER_EXT(obj, K_MUTEX_RECURSIVE)
/**
 * INTERNAL_HIDDEN @endcond
 */

/**
 * @brief Statically define and initialize a mutex.
 *
 * The mutex can be accessed outside the module where it is defined using:
 *
 * @code extern struct k_mutex <name>; @endcode
 *
 * @param name Name of the mutex.
 */
#define K_MUTEX_DEFINE(name) \
	STRUCT_SECTION_ITERABLE(k_mutex, name) = \
		Z_MUTEX_INITIALIZER(name)

#if defined(CONFIG_MUTEX_OPTIONS) || defined(__DOXYGEN__)
/**
 * @brief Statically define and initialize a mutex, with options.
 *
 * The mutex can be accessed outside the module where it is defined using:
 *
 * @code extern struct k_mutex <name>; @endcode
 *
 * @param name Name of the mutex.
 * @param opts Options for mutex initialization.
 */
#define K_MUTEX_DEFINE_EXT(name, opts)                                                             \
	STRUCT_SECTION_ITERABLE(k_mutex, name) = Z_MUTEX_INITIALIZER_EXT(name, opts);              \
	BUILD_ASSERT((K_MUTEX_TYPE(opts) != K_MUTEX_NORMAL) ||                                     \
		     IS_ENABLED(CONFIG_MUTEX_NONRECURSIVE));                                       \
	BUILD_ASSERT((K_MUTEX_TYPE(opts) != K_MUTEX_ERRORCHECK) ||                                 \
		     IS_ENABLED(CONFIG_MUTEX_ERRORCHECK));                                         \
	BUILD_ASSERT((K_MUTEX_TYPE(opts) == K_MUTEX_RECURSIVE) ||                                  \
		     (K_MUTEX_TYPE(opts) == K_MUTEX_NORMAL) ||                                     \
		     K_MUTEX_TYPE(opts) == K_MUTEX_ERRORCHECK)
#endif

/**
 * @brief Initialize a mutex.
 *
 * This routine initializes a mutex object, prior to its first use.
 *
 * Upon completion, the mutex is available and does not have an owner.
 *
 * A mutex must not be re-initialized while it is locked. When
 * @kconfig{CONFIG_MUTEX_VALIDATE} is enabled, k_mutex_init() asserts if it is.
 *
 * @note When the mutex must be accessible from user mode, use
 *       k_object_alloc(K_OBJ_MUTEX) followed by k_mutex_init(). Memory
 *       allocated with k_malloc() is not registered in the kernel object
 *       table.
 *
 * @param mutex Address of the mutex.
 *
 * @retval 0 Mutex object created
 *
 */
__syscall int k_mutex_init(struct k_mutex *mutex);

#ifdef CONFIG_MUTEX_OPTIONS
/**
 * @brief Initialize a mutex with options.
 *
 * This routine initializes a mutex object, prior to its first use.
 *
 * The main difference between this and @ref k_mutex_init is that this routine
 * allows the caller to specify options for the mutex, such as
 * @ref K_MUTEX_RECURSIVE.
 *
 * Upon completion, the mutex is available and does not have an owner.
 *
 * @param mutex Address of the mutex.
 * @param options Options for mutex initialization.
 *
 * @retval 0 Mutex object created
 */
__syscall int k_mutex_init_ext(struct k_mutex *mutex, uint32_t options);
#endif /* CONFIG_MUTEX_OPTIONS */

/**
 * @brief Lock a mutex.
 *
 * This routine locks @a mutex. If the mutex is locked by another thread,
 * the calling thread waits until the mutex becomes available or until
 * a timeout occurs.
 *
 * A thread is permitted to lock a mutex it has already locked. The operation
 * completes immediately and the lock count is increased by 1.
 *
 * Mutexes may not be locked in ISRs.
 *
 * A mutex must not be freed, or have its memory reused, while it is locked
 * or while threads are waiting on it. A mutex embedded in a dynamically
 * allocated object must be unlocked before that object is released;
 * otherwise the owning thread is left tracking a mutex in memory that no
 * longer belongs to it.
 *
 * @param mutex Address of the mutex.
 * @param timeout Waiting period to lock the mutex,
 *                or one of the special values K_NO_WAIT and
 *                K_FOREVER.
 *
 * @retval 0 Mutex locked.
 * @retval -EBUSY Returned without waiting.
 * @retval -EAGAIN Waiting period timed out.
 */
__syscall int k_mutex_lock(struct k_mutex *mutex, k_timeout_t timeout);

/**
 * @brief Unlock a mutex.
 *
 * This routine unlocks @a mutex. The mutex must already be locked by the
 * calling thread.
 *
 * The mutex cannot be claimed by another thread until it has been unlocked by
 * the calling thread as many times as it was previously locked by that
 * thread.
 *
 * Mutexes may not be unlocked in ISRs, as mutexes must only be manipulated
 * in thread context due to ownership and priority inheritance semantics.
 *
 * @param mutex Address of the mutex.
 *
 * @retval 0 Mutex unlocked.
 * @retval -EPERM The current thread does not own the mutex.
 * @retval -EINVAL The mutex is not locked.
 *
 */
__syscall int k_mutex_unlock(struct k_mutex *mutex);

/**
 * @}
 */

/**
 * @brief Kernel condition variable structure
 *
 * All the members are internal and should not be accessed directly.
 */
struct k_condvar {
/**
 * @cond INTERNAL_HIDDEN
 */
	_wait_q_t wait_q;

#ifdef CONFIG_OBJ_CORE_CONDVAR
	struct k_obj_core  obj_core;
#endif
#ifdef CONFIG_CONDVAR_OPTIONS
	uint32_t options;
#endif
/**
 * INTERNAL_HIDDEN @endcond
 */
};

/**
 * @cond INTERNAL_HIDDEN
 */
#define Z_CONDVAR_INITIALIZER(obj)                                             \
	{                                                                      \
		.wait_q = Z_WAIT_Q_INIT(&obj.wait_q),                          \
	}
/**
 * INTERNAL_HIDDEN @endcond
 */

/**
 * @defgroup condvar_apis Condition Variables APIs
 * @ingroup kernel_apis
 * @{
 */

/**
 * @brief Initialize a condition variable
 *
 * @param condvar pointer to a @p k_condvar structure
 * @retval 0 Condition variable created successfully
 */
__syscall int k_condvar_init(struct k_condvar *condvar);

#ifdef CONFIG_CONDVAR_OPTIONS
/**
 * @brief Initialize a condition variable with options.
 *
 * This routine initializes a condition variable object, prior to its first use.
 *
 * @param condvar Address of the condition variable.
 * @param options Options for condition variable initialization.
 *
 * Currently, valid options include:
 * - @ref SYS_CLOCK_REALTIME
 * - @ref SYS_CLOCK_MONOTONIC
 *
 * @retval 0 Condition variable object created
 * @retval -EINVAL Invalid options
 */
__syscall int k_condvar_init_ext(struct k_condvar *condvar, uint32_t options);

/**
 * @brief Waits on the condition variable releasing the mutex lock until an absolute time.
 *
 * Atomically releases the currently owned mutex, blocks the current thread
 * waiting on the condition variable specified by @a condvar,
 * and finally acquires the mutex again.
 *
 * The waiting thread unblocks only after another thread calls
 * @ref k_condvar_signal, or @ref k_condvar_broadcast with the same condition variable.
 *
 * This call measures @a abstime against the clock specified via the `options` parameter in
 * @ref k_condvar_init_ext.
 *
 * @param condvar pointer to a @ref k_condvar structure
 * @param mutex Address of the mutex.
 * @param abstime Absolute timepoint to wait until
 *
 * @retval 0 On success
 * @retval -ETIMEDOUT The absolute timepoint has passed.
 */
__syscall int k_condvar_timedwait(struct k_condvar *condvar, struct k_mutex *mutex,
	const struct timespec *abstime);

/**
 * @brief Waits on the condition variable releasing the mutex lock until an absolute time.
 *
 * Atomically releases the currently owned mutex, blocks the current thread
 * waiting on the condition variable specified by @a condvar,
 * and finally acquires the mutex again.
 *
 * The waiting thread unblocks only after another thread calls
 * @ref k_condvar_signal, or @ref k_condvar_broadcast with the same condition variable.
 *
 * This call measures @a abstime against the clock specified via the @a clock_id parameter.
 *
 * @param condvar pointer to a @ref k_condvar structure
 * @param mutex Address of the mutex.
 * @param clock_id Clock to wait on.
 * @param abstime Absolute timepoint to wait until on the specified clock.
 *
 * @retval 0 On success
 * @retval -ETIMEDOUT The absolute timepoint has passed.
 */
__syscall int k_condvar_clockwait(struct k_condvar *condvar, struct k_mutex *mutex,
	uint32_t clock_id, const struct timespec *abstime);
#endif /* CONFIG_CONDVAR_OPTIONS */

/**
 * @brief Signals one thread that is pending on the condition variable
 *
 * @param condvar pointer to a @p k_condvar structure
 * @retval 0 On success
 */
__syscall int k_condvar_signal(struct k_condvar *condvar);

/**
 * @brief Unblock all threads that are pending on the condition
 * variable
 *
 * @param condvar pointer to a @p k_condvar structure
 * @return An integer with number of woken threads on success
 */
__syscall int k_condvar_broadcast(struct k_condvar *condvar);

/**
 * @brief Waits on the condition variable releasing the mutex lock
 *
 * Atomically releases the currently owned mutex, blocks the current thread
 * waiting on the condition variable specified by @a condvar,
 * and finally acquires the mutex again.
 *
 * The waiting thread unblocks only after another thread calls
 * k_condvar_signal, or k_condvar_broadcast with the same condition variable.
 *
 * @param condvar pointer to a @p k_condvar structure
 * @param mutex Address of the mutex.
 * @param timeout Waiting period for the condition variable
 *                or one of the special values K_NO_WAIT and K_FOREVER.
 * @retval 0 On success
 * @retval -EAGAIN Waiting period timed out.
 */
__syscall int k_condvar_wait(struct k_condvar *condvar, struct k_mutex *mutex,
			     k_timeout_t timeout);

/**
 * @brief Statically define and initialize a condition variable.
 *
 * The condition variable can be accessed outside the module where it is
 * defined using:
 *
 * @code extern struct k_condvar <name>; @endcode
 *
 * @param name Name of the condition variable.
 */
#define K_CONDVAR_DEFINE(name)                                                 \
	STRUCT_SECTION_ITERABLE(k_condvar, name) =                             \
		Z_CONDVAR_INITIALIZER(name)

#if defined(CONFIG_CONDVAR_OPTIONS) || defined(__DOXYGEN__)
/**
 * @brief Statically define and initialize a condition variable, with options.
 *
 * The condition variable can be accessed outside the module where it is defined using:
 *
 * @code extern struct k_condvar <name>; @endcode
 *
 * @param name Name of the mutex.
 * @param opts Options for condition variable initialization.
 */
#define K_CONDVAR_DEFINE_EXT(name, opts)                                                   \
	STRUCT_SECTION_ITERABLE(k_condvar, name) = Z_CONDVAR_INITIALIZER_EXT(name, opts);  \
	BUILD_ASSERT(((opts) == SYS_CLOCK_REALTIME) || ((opts) == SYS_CLOCK_MONOTONIC))
#endif

/**
 * @}
 */

/**
 * @defgroup semaphore_apis Semaphore APIs
 * @ingroup kernel_apis
 * @{
 */

/**
 * @brief Semaphore structure
 *
 * This structure is used to represent a semaphore.
 * All the members are internal and should not be accessed directly.
 */
struct k_sem {
/**
 * @cond INTERNAL_HIDDEN
 */
	_wait_q_t wait_q;
	unsigned int count;
	unsigned int limit;

	Z_DECL_POLL_EVENT

#ifdef CONFIG_OBJ_CORE_SEM
	struct k_obj_core  obj_core;
#endif
/**
 * INTERNAL_HIDDEN @endcond
 */
};

/**
 * @cond INTERNAL_HIDDEN
 */
#define Z_SEM_INITIALIZER(obj, initial_count, count_limit) \
	{ \
	.wait_q = Z_WAIT_Q_INIT(&(obj).wait_q), \
	.count = (initial_count), \
	.limit = (count_limit), \
	Z_POLL_EVENT_OBJ_INIT(obj) \
	}
/**
 * INTERNAL_HIDDEN @endcond
 */

/**
 * @brief Maximum limit value allowed for a semaphore.
 *
 * This is intended for use when a semaphore does not have
 * an explicit maximum limit, and instead is just used for
 * counting purposes.
 *
 */
#define K_SEM_MAX_LIMIT UINT_MAX

/**
 * @brief Initialize a semaphore.
 *
 * This routine initializes a semaphore object, prior to its first use.
 *
 * @param sem Address of the semaphore.
 * @param initial_count Initial semaphore count.
 * @param limit Maximum permitted semaphore count.
 *
 * @see K_SEM_MAX_LIMIT
 *
 * @retval 0 Semaphore created successfully
 * @retval -EINVAL Invalid values
 *
 */
__syscall int k_sem_init(struct k_sem *sem, unsigned int initial_count,
			  unsigned int limit);

/**
 * @brief Take a semaphore.
 *
 * This routine takes @a sem.
 *
 * @note @a timeout must be set to K_NO_WAIT if called from ISR.
 *
 * @isr_ok
 *
 * @param sem Address of the semaphore.
 * @param timeout Waiting period to take the semaphore,
 *                or one of the special values K_NO_WAIT and K_FOREVER.
 *
 * @retval 0 Semaphore taken.
 * @retval -EBUSY Returned without waiting.
 * @retval -EAGAIN Waiting period timed out,
 *			or the semaphore was reset during the waiting period.
 */
__syscall int k_sem_take(struct k_sem *sem, k_timeout_t timeout);

/**
 * @brief Give a semaphore.
 *
 * This routine gives @a sem, unless the semaphore is already at its maximum
 * permitted count.
 *
 * @isr_ok
 *
 * @param sem Address of the semaphore.
 */
__syscall void k_sem_give(struct k_sem *sem);

/**
 * @brief Resets a semaphore's count to zero.
 *
 * This routine sets the count of @a sem to zero.
 * Any outstanding semaphore takes will be aborted
 * with -EAGAIN.
 *
 * @note A reset does not wake semaphore poll waiters. They remain pending until the semaphore
 *       becomes available or the poll operation times out.
 *
 * @param sem Address of the semaphore.
 */
__syscall void k_sem_reset(struct k_sem *sem);

/**
 * @brief Get a semaphore's count.
 *
 * This routine returns the current count of @a sem.
 *
 * @param sem Address of the semaphore.
 *
 * @return Current semaphore count.
 */
__syscall unsigned int k_sem_count_get(struct k_sem *sem);

/**
 * @internal
 */
static inline unsigned int z_impl_k_sem_count_get(struct k_sem *sem)
{
	return sem->count;
}

/**
 * @brief Statically define and initialize a semaphore.
 *
 * The semaphore can be accessed outside the module where it is defined using:
 *
 * @code extern struct k_sem <name>; @endcode
 *
 * @param name Name of the semaphore.
 * @param initial_count Initial semaphore count.
 * @param count_limit Maximum permitted semaphore count.
 */
#define K_SEM_DEFINE(name, initial_count, count_limit)                                             \
	STRUCT_SECTION_ITERABLE(k_sem, name) =                                                     \
		Z_SEM_INITIALIZER(name, initial_count, count_limit);                               \
	BUILD_ASSERT(((count_limit) != 0) &&                                                       \
		     (((initial_count) < (count_limit)) || ((initial_count) == (count_limit))) &&  \
		     ((count_limit) <= K_SEM_MAX_LIMIT));

/** @} */

#if defined(CONFIG_SCHED_IPI_SUPPORTED) || defined(__DOXYGEN__)
struct k_ipi_work;


/**
 * @brief IPI work item handler function type.
 *
 * Invoked at ISR level on each CPU targeted by k_ipi_work_add().
 *
 * @param work IPI work item being processed.
 */
typedef void (*k_ipi_func_t)(struct k_ipi_work *work);

/**
 * @brief IPI work item structure
 *
 * This structure is used to represent an IPI work item.
 * All the members are internal and should not be accessed directly.
 */
struct k_ipi_work {
/**
 * @cond INTERNAL_HIDDEN
 */
	sys_dnode_t    node[CONFIG_MP_MAX_NUM_CPUS];   /* Node in IPI work queue */
	k_ipi_func_t   func;     /* Function to execute on target CPU */
	struct k_event event;    /* Event to signal when processed */
	uint32_t       bitmask;  /* Bitmask of targeted CPUs */
/**
 * INTERNAL_HIDDEN @endcond
 */
};


/**
 * @brief Initialize the specified IPI work item
 *
 * @kconfig_dep{CONFIG_SCHED_IPI_SUPPORTED}
 *
 * @param work Pointer to the IPI work item to be initialized
 */
static inline void k_ipi_work_init(struct k_ipi_work *work)
{
	k_event_init(&work->event);
	for (unsigned int i = 0; i < CONFIG_MP_MAX_NUM_CPUS; i++) {
		sys_dnode_init(&work->node[i]);
	}
	work->bitmask = 0;
}

/**
 * @brief Add an IPI work item to the IPI work queue
 *
 * Adds the specified IPI work item to the IPI work queues of each CPU
 * identified by @a cpu_bitmask. The specified IPI work item will subsequently
 * execute at ISR level as those CPUs process their received IPIs. Do not
 * re-use the specified IPI work item until it has been processed by all of
 * the identified CPUs.
 *
 * @kconfig_dep{CONFIG_SCHED_IPI_SUPPORTED}
 *
 * @param work Pointer to the IPI work item
 * @param cpu_bitmask Set of CPUs to which the IPI work item will be sent
 * @param func Function to execute on the targeted CPU(s)
 *
 * @retval 0 on success
 * @retval -EBUSY if the specified IPI work item is still being processed
 */
int k_ipi_work_add(struct k_ipi_work *work, uint32_t cpu_bitmask,
		   k_ipi_func_t func);

/**
 * @brief Wait until the IPI work item has been processed by all targeted CPUs
 *
 * This routine waits until the IPI work item has been processed by all CPUs
 * to which it was sent. If called from an ISR, then @a timeout must be set to
 * K_NO_WAIT. To prevent deadlocks the caller must not have IRQs locked when
 * calling this function.
 *
 * @note It is not in general possible to poll safely for completion of this
 * function in ISR or locked contexts where the calling CPU cannot service IPIs
 * (because the targeted CPUs may themselves be waiting on the calling CPU).
 * Application code must be prepared for failure or to poll from a thread
 * context.
 *
 * @kconfig_dep{CONFIG_SCHED_IPI_SUPPORTED}
 *
 * @param work Pointer to the IPI work item
 * @param timeout Maximum time to wait for IPI work to be processed
 *
 * @retval -EAGAIN Waiting period timed out.
 * @retval 0 if processed by all targeted CPUs
 */
int k_ipi_work_wait(struct k_ipi_work *work, k_timeout_t timeout);

/**
 * @brief Signal that there is one or more IPI work items to process
 *
 * This routine sends an IPI to the set of CPUs identified by calls to
 * k_ipi_work_add() since this CPU sent its last set of IPIs.
 *
 * @kconfig_dep{CONFIG_SCHED_IPI_SUPPORTED}
 */
void k_ipi_work_signal(void);

#endif /* CONFIG_SCHED_IPI_SUPPORTED */

/**
 * @cond INTERNAL_HIDDEN
 */
struct k_work_delayable;
struct k_work_sync;
/**
 * INTERNAL_HIDDEN @endcond
 */

/**
 * @defgroup workqueue_apis Work Queue APIs
 * @ingroup kernel_apis
 * @{
 */

/** @brief The signature for a work item handler function.
 *
 * The function will be invoked by the thread animating a work queue.
 *
 * @param work the work item that provided the handler.
 */
typedef void (*k_work_handler_t)(struct k_work *work);

/** @brief Initialize a (non-delayable) work structure.
 *
 * This must be invoked before submitting a work structure for the first time.
 * It need not be invoked again on the same work structure.  It can be
 * re-invoked to change the associated handler, but this must be done when the
 * work item is idle.
 *
 * @isr_ok
 *
 * @param work the work structure to be initialized.
 *
 * @param handler the handler to be invoked by the work item.
 */
void k_work_init(struct k_work *work,
		  k_work_handler_t handler);

/** @brief Busy state flags from the work item.
 *
 * A zero return value indicates the work item appears to be idle.
 *
 * @note This is a live snapshot of state, which may change before the result
 * is checked.  Use locks where appropriate.
 *
 * @isr_ok
 *
 * @param work pointer to the work item.
 *
 * @return a mask of flags K_WORK_DELAYED, K_WORK_QUEUED,
 * K_WORK_RUNNING, K_WORK_CANCELING, and K_WORK_FLUSHING.
 */
int k_work_busy_get(const struct k_work *work);

/** @brief Test whether a work item is currently pending.
 *
 * Wrapper to determine whether a work item is in a non-idle state.
 *
 * @note This is a live snapshot of state, which may change before the result
 * is checked.  Use locks where appropriate.
 *
 * @isr_ok
 *
 * @param work pointer to the work item.
 *
 * @return true if and only if k_work_busy_get() returns a non-zero value.
 */
static inline bool k_work_is_pending(const struct k_work *work);

/** @brief Submit a work item to a queue.
 *
 * @param queue pointer to the work queue on which the item should run.  If
 * NULL the queue from the most recent submission will be used.
 *
 * @isr_ok
 *
 * @param work pointer to the work item.
 *
 * @retval 0 if work was already submitted to a queue
 * @retval 1 if work was not submitted and has been queued to @p queue
 * @retval 2 if work was running and has been queued to the queue that was
 * running it
 * @retval -EBUSY
 * * if work submission was rejected because the work item is cancelling; or
 * * @p queue is draining; or
 * * @p queue is plugged.
 * @retval -EINVAL if @p queue is null and the work item has never been run.
 * @retval -ENODEV if @p queue has not been started.
 */
int k_work_submit_to_queue(struct k_work_q *queue,
			   struct k_work *work);

/** @brief Submit a work item to the system queue.
 *
 * @isr_ok
 *
 * @param work pointer to the work item.
 *
 * @return as with k_work_submit_to_queue().
 */
int k_work_submit(struct k_work *work);

/** @brief Wait for last-submitted instance to complete.
 *
 * Resubmissions may occur while waiting, including chained submissions (from
 * within the handler).
 *
 * @note Be careful of caller and work queue thread relative priority.  If
 * this function sleeps it will not return until the work queue thread
 * completes the tasks that allow this thread to resume.
 *
 * @note Behavior is undefined if this function is invoked on @p work from a
 * work queue running @p work.
 *
 * @param work pointer to the work item.
 *
 * @param sync pointer to an opaque item containing state related to the
 * pending cancellation.  The object must persist until the call returns, and
 * be accessible from both the caller thread and the work queue thread.  The
 * object must not be used for any other flush or cancel operation until this
 * one completes.  On architectures with CONFIG_KERNEL_COHERENCE the object
 * must be allocated in coherent memory.
 *
 * @retval true if call had to wait for completion
 * @retval false if work was already idle
 */
bool k_work_flush(struct k_work *work,
		  struct k_work_sync *sync);

/** @brief Cancel a work item.
 *
 * This attempts to prevent a pending (non-delayable) work item from being
 * processed by removing it from the work queue.  If the item is being
 * processed, the work item will continue to be processed, but resubmissions
 * are rejected until cancellation completes.
 *
 * If this returns zero cancellation is complete, otherwise something
 * (probably a work queue thread) is still referencing the item.
 *
 * See also k_work_cancel_sync().
 *
 * @isr_ok
 *
 * @param work pointer to the work item.
 *
 * @return the k_work_busy_get() status indicating the state of the item after all
 * cancellation steps performed by this call are completed.
 */
int k_work_cancel(struct k_work *work);

/** @brief Cancel a work item and wait for it to complete.
 *
 * Same as k_work_cancel() but does not return until cancellation is complete.
 * This can be invoked by a thread after k_work_cancel() to synchronize with a
 * previous cancellation.
 *
 * On return the work structure will be idle unless something submits it after
 * the cancellation was complete.
 *
 * @note Be careful of caller and work queue thread relative priority.  If
 * this function sleeps it will not return until the work queue thread
 * completes the tasks that allow this thread to resume.
 *
 * @note Behavior is undefined if this function is invoked on @p work from a
 * work queue running @p work.
 *
 * @param work pointer to the work item.
 *
 * @param sync pointer to an opaque item containing state related to the
 * pending cancellation.  The object must persist until the call returns, and
 * be accessible from both the caller thread and the work queue thread.  The
 * object must not be used for any other flush or cancel operation until this
 * one completes.  On architectures with CONFIG_KERNEL_COHERENCE the object
 * must be allocated in coherent memory.
 *
 * @retval true if work was pending (call had to wait for cancellation of a
 * running handler to complete, or scheduled or submitted operations were
 * cancelled);
 * @retval false otherwise
 */
bool k_work_cancel_sync(struct k_work *work, struct k_work_sync *sync);

/** @brief Initialize a work queue structure.
 *
 * This must be invoked before starting a work queue structure for the first time.
 * It need not be invoked again on the same work queue structure.
 *
 * @isr_ok
 *
 * @param queue the queue structure to be initialized.
 */
void k_work_queue_init(struct k_work_q *queue);

/** @brief Initialize a work queue.
 *
 * This configures the work queue thread and starts it running.  The function
 * should not be re-invoked on a queue.
 *
 * @param queue pointer to the queue structure. It must be initialized
 *        in zeroed/bss memory or with @ref k_work_queue_init before
 *        use.
 *
 * @param stack pointer to the work thread stack area.
 *
 * @param stack_size size of the work thread stack area, in bytes.
 *
 * @param prio initial thread priority
 *
 * @param cfg optional additional configuration parameters.  Pass @c
 * NULL if not required, to use the defaults documented in
 * k_work_queue_config.
 */
void k_work_queue_start(struct k_work_q *queue,
			k_thread_stack_t *stack, size_t stack_size,
			int prio, const struct k_work_queue_config *cfg);

/** @brief Run work queue using calling thread
 *
 * This will run the work queue forever unless stopped by @ref k_work_queue_stop.
 *
 * @param queue the queue to run
 *
 * @param cfg optional additional configuration parameters.  Pass @c
 * NULL if not required, to use the defaults documented in
 * k_work_queue_config.
 */
void k_work_queue_run(struct k_work_q *queue, const struct k_work_queue_config *cfg);

/** @brief Access the thread that animates a work queue.
 *
 * This is necessary to grant a work queue thread access to things the work
 * items it will process are expected to use.
 *
 * @param queue pointer to the queue structure.
 *
 * @return the thread associated with the work queue.
 */
static inline k_tid_t k_work_queue_thread_get(struct k_work_q *queue);

/** @brief Wait until the work queue has drained, optionally plugging it.
 *
 * This blocks submission to the work queue except when coming from queue
 * thread, and blocks the caller until no more work items are available in the
 * queue.
 *
 * If @p plug is true then submission will continue to be blocked after the
 * drain operation completes until k_work_queue_unplug() is invoked.
 *
 * Note that work items that are delayed are not yet associated with their
 * work queue.  They must be cancelled externally if a goal is to ensure the
 * work queue remains empty.  The @p plug feature can be used to prevent
 * delayed items from being submitted after the drain completes.
 *
 * @param queue pointer to the queue structure.
 *
 * @param plug if true the work queue will continue to block new submissions
 * after all items have drained.
 *
 * @retval 1 if call had to wait for the drain to complete
 * @retval 0 if call did not have to wait
 * @retval negative if wait was interrupted or failed
 */
int k_work_queue_drain(struct k_work_q *queue, bool plug);

/** @brief Release a work queue to accept new submissions.
 *
 * This releases the block on new submissions placed when k_work_queue_drain()
 * is invoked with the @p plug option enabled.  If this is invoked before the
 * drain completes new items may be submitted as soon as the drain completes.
 *
 * @isr_ok
 *
 * @param queue pointer to the queue structure.
 *
 * @retval 0 if successfully unplugged
 * @retval -EALREADY if the work queue was not plugged.
 */
int k_work_queue_unplug(struct k_work_q *queue);

/** @brief Stop a work queue.
 *
 * Stops the work queue thread and ensures that no further work will be processed.
 * This call is blocking and guarantees that the work queue thread has terminated
 * cleanly if successful, no work will be processed past this point.
 *
 * The queue must have been drained and plugged first (for example via
 * k_work_queue_drain() with the @p plug option enabled); otherwise the call
 * returns -EBUSY.
 *
 * @param queue Pointer to the queue structure.
 * @param timeout Maximum time to wait for the work queue to stop.
 *
 * @retval 0 if the work queue was stopped
 * @retval -EALREADY if the work queue was not started (or already stopped)
 * @retval -EBUSY if the work queue has not been plugged
 * @retval -ETIMEDOUT if the work queue did not stop within the stipulated timeout
 * @retval -ENOTSUP if the work queue is essential
 */
int k_work_queue_stop(struct k_work_q *queue, k_timeout_t timeout);

/** @brief Initialize a delayable work structure.
 *
 * This must be invoked before scheduling a delayable work structure for the
 * first time.  It need not be invoked again on the same work structure.  It
 * can be re-invoked to change the associated handler, but this must be done
 * when the work item is idle.
 *
 * @isr_ok
 *
 * @param dwork the delayable work structure to be initialized.
 *
 * @param handler the handler to be invoked by the work item.
 */
void k_work_init_delayable(struct k_work_delayable *dwork,
			   k_work_handler_t handler);

/**
 * @brief Get the parent delayable work structure from a work pointer.
 *
 * This function is necessary when a @c k_work_handler_t function is passed to
 * k_work_schedule_for_queue() and the handler needs to access data from the
 * container of the containing `k_work_delayable`.
 *
 * @param work Address passed to the work handler
 *
 * @return Address of the containing @c k_work_delayable structure.
 */
static inline struct k_work_delayable *
k_work_delayable_from_work(struct k_work *work);

/** @brief Busy state flags from the delayable work item.
 *
 * @isr_ok
 *
 * @note This is a live snapshot of state, which may change before the result
 * can be inspected.  Use locks where appropriate.
 *
 * @param dwork pointer to the delayable work item.
 *
 * @return a mask of flags K_WORK_DELAYED, K_WORK_QUEUED, K_WORK_RUNNING,
 * K_WORK_CANCELING, and K_WORK_FLUSHING.  A zero return value indicates the
 * work item appears to be idle.
 */
int k_work_delayable_busy_get(const struct k_work_delayable *dwork);

/** @brief Test whether a delayed work item is currently pending.
 *
 * Wrapper to determine whether a delayed work item is in a non-idle state.
 *
 * @note This is a live snapshot of state, which may change before the result
 * can be inspected.  Use locks where appropriate.
 *
 * @isr_ok
 *
 * @param dwork pointer to the delayable work item.
 *
 * @return true if and only if k_work_delayable_busy_get() returns a non-zero
 * value.
 */
static inline bool k_work_delayable_is_pending(
	const struct k_work_delayable *dwork);

/** @brief Get the absolute tick count at which a scheduled delayable work
 * will be submitted.
 *
 * @note This is a live snapshot of state, which may change before the result
 * can be inspected.  Use locks where appropriate.
 *
 * @isr_ok
 *
 * @param dwork pointer to the delayable work item.
 *
 * @return the tick count when the timer that will schedule the work item will
 * expire, or the current tick count if the work is not scheduled.
 */
static inline k_ticks_t k_work_delayable_expires_get(
	const struct k_work_delayable *dwork);

/** @brief Get the number of ticks until a scheduled delayable work will be
 * submitted.
 *
 * @note This is a live snapshot of state, which may change before the result
 * can be inspected.  Use locks where appropriate.
 *
 * @isr_ok
 *
 * @param dwork pointer to the delayable work item.
 *
 * @return the number of ticks until the timer that will schedule the work
 * item will expire, or zero if the item is not scheduled.
 */
static inline k_ticks_t k_work_delayable_remaining_get(
	const struct k_work_delayable *dwork);

/** @brief Submit an idle work item to a queue after a delay.
 *
 * Unlike k_work_reschedule_for_queue() this is a no-op if the work item is
 * already scheduled or submitted, even if @p delay is @c K_NO_WAIT.
 *
 * @isr_ok
 *
 * @param queue the queue on which the work item should be submitted after the
 * delay.
 *
 * @param dwork pointer to the delayable work item.
 *
 * @param delay the time to wait before submitting the work item.  If @c
 * K_NO_WAIT and the work is not pending this is equivalent to
 * k_work_submit_to_queue().
 *
 * @retval 0 if work was already scheduled or submitted.
 * @retval 1 if work has been scheduled.
 * @retval 2 if @p delay is @c K_NO_WAIT and work
 *         was running and has been queued to the queue that was running it.
 * @retval -EBUSY if @p delay is @c K_NO_WAIT and
 *         k_work_submit_to_queue() fails with this code.
 * @retval -EINVAL if @p delay is @c K_NO_WAIT and
 *         k_work_submit_to_queue() fails with this code.
 * @retval -ENODEV if @p delay is @c K_NO_WAIT and
 *         k_work_submit_to_queue() fails with this code.
 */
int k_work_schedule_for_queue(struct k_work_q *queue,
			       struct k_work_delayable *dwork,
			       k_timeout_t delay);

/** @brief Submit an idle work item to the system work queue after a
 * delay.
 *
 * This is a thin wrapper around k_work_schedule_for_queue(), with all the API
 * characteristics of that function.
 *
 * @param dwork pointer to the delayable work item.
 *
 * @param delay the time to wait before submitting the work item.  If @c
 * K_NO_WAIT this is equivalent to k_work_submit_to_queue().
 *
 * @return as with k_work_schedule_for_queue().
 */
int k_work_schedule(struct k_work_delayable *dwork,
				   k_timeout_t delay);

/** @brief Reschedule a work item to a queue after a delay.
 *
 * Unlike k_work_schedule_for_queue() this function can change the deadline of
 * a scheduled work item, and will schedule a work item that is in any state
 * (e.g. is idle, submitted, or running).  This function does not affect
 * ("unsubmit") a work item that has been submitted to a queue.
 *
 * @isr_ok
 *
 * @param queue the queue on which the work item should be submitted after the
 * delay.
 *
 * @param dwork pointer to the delayable work item.
 *
 * @param delay the time to wait before submitting the work item.  If @c
 * K_NO_WAIT this is equivalent to k_work_submit_to_queue() after canceling
 * any previous scheduled submission.
 *
 * @note If delay is @c K_NO_WAIT ("no delay") the return values are as with
 * k_work_submit_to_queue().
 *
 * @retval 0 if delay is @c K_NO_WAIT and work was already on a queue
 * @retval 1 if
 * * delay is @c K_NO_WAIT and work was not submitted but has now been queued
 *   to @p queue; or
 * * delay not @c K_NO_WAIT and work has been scheduled
 * @retval 2 if delay is @c K_NO_WAIT and work was running and has been queued
 * to the queue that was running it
 * @retval -EBUSY if @p delay is @c K_NO_WAIT and
 *         k_work_submit_to_queue() fails with this code.
 * @retval -EINVAL if @p delay is @c K_NO_WAIT and
 *         k_work_submit_to_queue() fails with this code.
 * @retval -ENODEV if @p delay is @c K_NO_WAIT and
 *         k_work_submit_to_queue() fails with this code.
 */
int k_work_reschedule_for_queue(struct k_work_q *queue,
				 struct k_work_delayable *dwork,
				 k_timeout_t delay);

/** @brief Reschedule a work item to the system work queue after a
 * delay.
 *
 * This is a thin wrapper around k_work_reschedule_for_queue(), with all the
 * API characteristics of that function.
 *
 * @param dwork pointer to the delayable work item.
 *
 * @param delay the time to wait before submitting the work item.
 *
 * @return as with k_work_reschedule_for_queue().
 */
int k_work_reschedule(struct k_work_delayable *dwork,
				     k_timeout_t delay);

/** @brief Flush delayable work.
 *
 * If the work is scheduled, it is immediately submitted.  Then the caller
 * blocks until the work completes, as with k_work_flush().
 *
 * @note Be careful of caller and work queue thread relative priority.  If
 * this function sleeps it will not return until the work queue thread
 * completes the tasks that allow this thread to resume.
 *
 * @note Behavior is undefined if this function is invoked on @p dwork from a
 * work queue running @p dwork.
 *
 * @param dwork pointer to the delayable work item.
 *
 * @param sync pointer to an opaque item containing state related to the
 * pending cancellation.  The object must persist until the call returns, and
 * be accessible from both the caller thread and the work queue thread.  The
 * object must not be used for any other flush or cancel operation until this
 * one completes.  On architectures with CONFIG_KERNEL_COHERENCE the object
 * must be allocated in coherent memory.
 *
 * @retval true if call had to wait for completion
 * @retval false if work was already idle
 */
bool k_work_flush_delayable(struct k_work_delayable *dwork,
			    struct k_work_sync *sync);

/** @brief Cancel delayable work.
 *
 * Similar to k_work_cancel() but for delayable work.  If the work is
 * scheduled or submitted it is canceled.  This function does not wait for the
 * cancellation to complete.
 *
 * @note The work may still be running when this returns.  Use
 * k_work_flush_delayable() or k_work_cancel_delayable_sync() to ensure it is
 * not running.
 *
 * @note Canceling delayable work does not prevent rescheduling it.  It does
 * prevent submitting it until the cancellation completes.
 *
 * @isr_ok
 *
 * @param dwork pointer to the delayable work item.
 *
 * @return the k_work_delayable_busy_get() status indicating the state of the
 * item after all cancellation steps performed by this call are completed.
 */
int k_work_cancel_delayable(struct k_work_delayable *dwork);

/** @brief Cancel delayable work and wait.
 *
 * Like k_work_cancel_delayable() but waits until the work becomes idle.
 *
 * @note Canceling delayable work does not prevent rescheduling it.  It does
 * prevent submitting it until the cancellation completes.
 *
 * @note Be careful of caller and work queue thread relative priority.  If
 * this function sleeps it will not return until the work queue thread
 * completes the tasks that allow this thread to resume.
 *
 * @note Behavior is undefined if this function is invoked on @p dwork from a
 * work queue running @p dwork.
 *
 * @param dwork pointer to the delayable work item.
 *
 * @param sync pointer to an opaque item containing state related to the
 * pending cancellation.  The object must persist until the call returns, and
 * be accessible from both the caller thread and the work queue thread.  The
 * object must not be used for any other flush or cancel operation until this
 * one completes.  On architectures with CONFIG_KERNEL_COHERENCE the object
 * must be allocated in coherent memory.
 *
 * @retval true if work was not idle (call had to wait for cancellation of a
 * running handler to complete, or scheduled or submitted operations were
 * cancelled);
 * @retval false otherwise
 */
bool k_work_cancel_delayable_sync(struct k_work_delayable *dwork,
				  struct k_work_sync *sync);

/** @brief Work item and work queue state flag values. */
enum {
/**
 * @cond INTERNAL_HIDDEN
 */
	/* The atomic API is used for all work and queue flags fields to
	 * enforce sequential consistency in SMP environments.
	 */

	/* Bits that represent the work item states.  At least nine of the
	 * combinations are distinct valid stable states.
	 */
	K_WORK_RUNNING_BIT = 0,
	K_WORK_CANCELING_BIT = 1,
	K_WORK_QUEUED_BIT = 2,
	K_WORK_DELAYED_BIT = 3,
	K_WORK_FLUSHING_BIT = 4,

	K_WORK_MASK = BIT(K_WORK_DELAYED_BIT) | BIT(K_WORK_QUEUED_BIT)
		| BIT(K_WORK_RUNNING_BIT) | BIT(K_WORK_CANCELING_BIT) | BIT(K_WORK_FLUSHING_BIT),

	/* Static work flags */
	K_WORK_DELAYABLE_BIT = 8,
	K_WORK_DELAYABLE = BIT(K_WORK_DELAYABLE_BIT),

	/* Dynamic work queue flags */
	K_WORK_QUEUE_STARTED_BIT = 0,
	K_WORK_QUEUE_STARTED = BIT(K_WORK_QUEUE_STARTED_BIT),
	K_WORK_QUEUE_BUSY_BIT = 1,
	K_WORK_QUEUE_BUSY = BIT(K_WORK_QUEUE_BUSY_BIT),
	K_WORK_QUEUE_DRAIN_BIT = 2,
	K_WORK_QUEUE_DRAIN = BIT(K_WORK_QUEUE_DRAIN_BIT),
	K_WORK_QUEUE_PLUGGED_BIT = 3,
	K_WORK_QUEUE_PLUGGED = BIT(K_WORK_QUEUE_PLUGGED_BIT),
	K_WORK_QUEUE_STOP_BIT = 4,
	K_WORK_QUEUE_STOP = BIT(K_WORK_QUEUE_STOP_BIT),

	/* Static work queue flags */
	K_WORK_QUEUE_NO_YIELD_BIT = 8,
	K_WORK_QUEUE_NO_YIELD = BIT(K_WORK_QUEUE_NO_YIELD_BIT),
/**
 * INTERNAL_HIDDEN @endcond
 */
	/* Transient work flags */

	/** @brief Flag indicating a work item that is running under a work
	 * queue thread.
	 *
	 * Accessed via k_work_busy_get().  May co-occur with other flags.
	 */
	K_WORK_RUNNING = BIT(K_WORK_RUNNING_BIT),

	/** @brief Flag indicating a work item that is being canceled.
	 *
	 * Accessed via k_work_busy_get().  May co-occur with other flags.
	 */
	K_WORK_CANCELING = BIT(K_WORK_CANCELING_BIT),

	/** @brief Flag indicating a work item that has been submitted to a
	 * queue but has not started running.
	 *
	 * Accessed via k_work_busy_get().  May co-occur with other flags.
	 */
	K_WORK_QUEUED = BIT(K_WORK_QUEUED_BIT),

	/** @brief Flag indicating a delayed work item that is scheduled for
	 * submission to a queue.
	 *
	 * Accessed via k_work_busy_get().  May co-occur with other flags.
	 */
	K_WORK_DELAYED = BIT(K_WORK_DELAYED_BIT),

	/** @brief Flag indicating a synced work item that is being flushed.
	 *
	 * Accessed via k_work_busy_get().  May co-occur with other flags.
	 */
	K_WORK_FLUSHING = BIT(K_WORK_FLUSHING_BIT),
};

/**
 * @brief A structure used to submit work.
 *
 * All the members are internal and should not be accessed directly.
 */
struct k_work {
/**
 * @cond INTERNAL_HIDDEN
 */
	/* All fields are protected by the work module spinlock. */

	/* Node to link into k_work_q pending list. */
	sys_snode_t node;

	/* The function to be invoked by the work queue thread. */
	k_work_handler_t handler;

	/* The queue on which the work item was last submitted. */
	struct k_work_q *queue;

	/* State of the work item.
	 *
	 * The item can be DELAYED, QUEUED, and RUNNING simultaneously.
	 *
	 * It can be RUNNING and CANCELING simultaneously.
	 */
	uint32_t flags;
/**
 * INTERNAL_HIDDEN @endcond
 */
};

/**
 * @cond INTERNAL_HIDDEN
 */
#define Z_WORK_INITIALIZER(work_handler) { \
	.handler = (work_handler), \
}
/**
 * INTERNAL_HIDDEN @endcond
 */

/**
 * @brief A structure used to submit work after a delay.
 *
 * All the members are internal and should not be accessed directly.
 */
struct k_work_delayable {
/**
 * @cond INTERNAL_HIDDEN
 */
	/* The work item. */
	struct k_work work;

	/* Timeout used to submit work after a delay. */
	struct _timeout timeout;

	/* The queue to which the work should be submitted. */
	struct k_work_q *queue;
/**
 * INTERNAL_HIDDEN @endcond
 */
};

/**
 * @cond INTERNAL_HIDDEN
 */
#define Z_WORK_DELAYABLE_INITIALIZER(work_handler) { \
	.work = { \
		.handler = (work_handler), \
		.flags = K_WORK_DELAYABLE, \
	}, \
}
/**
 * INTERNAL_HIDDEN @endcond
 */

/**
 * @brief Initialize a statically-defined delayable work item.
 *
 * This macro can be used to initialize a statically-defined delayable
 * work item, prior to its first use. For example,
 *
 * @code static K_WORK_DELAYABLE_DEFINE(<dwork>, <work_handler>); @endcode
 *
 * Note that if the runtime dependencies support initialization with
 * k_work_init_delayable() using that will eliminate the initialized
 * object in ROM that is produced by this macro and copied in at
 * system startup.
 *
 * @param work Symbol name for delayable work item object
 * @param work_handler Function to invoke each time work item is processed.
 */
#define K_WORK_DELAYABLE_DEFINE(work, work_handler) \
	struct k_work_delayable work \
	  = Z_WORK_DELAYABLE_INITIALIZER(work_handler)

/**
 * @cond INTERNAL_HIDDEN
 */
/* Record used to wait for work to flush.
 *
 * The work item is inserted into the queue that will process (or is
 * processing) the item, and will be processed as soon as the item
 * completes.  When the flusher is processed the semaphore will be
 * signaled, releasing the thread waiting for the flush.
 */
struct z_work_flusher {
	struct k_work work;
	struct k_sem sem;
};

/* Record used to wait for work to complete a cancellation.
 *
 * The work item is inserted into a global queue of pending cancels.
 * When a cancelling work item goes idle any matching waiters are
 * removed from pending_cancels and are woken.
 */
struct z_work_canceller {
	sys_snode_t node;
	struct k_work *work;
	struct k_sem sem;
};
/**
 * INTERNAL_HIDDEN @endcond
 */

/** @brief A structure holding internal state for a pending synchronous
 * operation on a work item or queue.
 *
 * Instances of this type are provided by the caller for invocation of
 * k_work_flush(), k_work_cancel_sync() and sibling flush and cancel APIs.  A
 * referenced object must persist until the call returns, and be accessible
 * from both the caller thread and the work queue thread.
 *
 * @note If CONFIG_KERNEL_COHERENCE is enabled the object must be allocated in
 * coherent memory; see sys_cache_is_mem_coherent().  The stack on these
 * architectures is generally not coherent.  be stack-allocated.  Violations are
 * detected by runtime assertion.
 *
 * All the members are internal and should not be accessed directly.
 */
struct k_work_sync {
/**
 * @cond INTERNAL_HIDDEN
 */
	union {
		struct z_work_flusher flusher;
		struct z_work_canceller canceller;
	};
/**
 * INTERNAL_HIDDEN @endcond
 */
};

/** @brief A structure holding optional configuration items for a work
 * queue.
 *
 * This structure, and values it references, are not retained by
 * k_work_queue_start().
 */
struct k_work_queue_config {
	/** The name to be given to the work queue thread.
	 *
	 * If left null the thread will not have a name.
	 */
	const char *name;

	/** Control whether the work queue thread should yield between
	 * items.
	 *
	 * Yielding between items helps guarantee the work queue
	 * thread does not starve other threads, including cooperative
	 * ones released by a work item.  This is the default behavior.
	 *
	 * Set this to @c true to prevent the work queue thread from
	 * yielding between items.  This may be appropriate when a
	 * sequence of items should complete without yielding
	 * control.
	 */
	bool no_yield;

	/** Control whether the work queue thread should be marked as
	 * essential thread.
	 */
	bool essential;

	/** Controls whether work queue monitors work timeouts.
	 *
	 * If non-zero, and CONFIG_WORKQUEUE_WORK_TIMEOUT is enabled,
	 * the work queue will monitor the duration of each work item.
	 * If the work item handler takes longer than the specified
	 * time to execute, the work queue thread will be aborted, and
	 * an error will be logged if CONFIG_LOG is enabled.
	 */
	uint32_t work_timeout_ms;
};

/**
 * @brief Kernel workqueue structure
 *
 * All the members are internal and should not be accessed directly.
 */
struct k_work_q {
/**
 * @cond INTERNAL_HIDDEN
 */
	/* The thread that animates the work. */
	__deprecated struct k_thread thread;

	/* The thread ID that animates the work. This may be an external thread
	 * if k_work_queue_run() is used.
	 */
	k_tid_t thread_id;

	/* All the following fields must be accessed only while the
	 * work module spinlock is held.
	 */

	/* List of k_work items to be worked. */
	sys_slist_t pending;

	/* Wait queue for idle work thread. */
	_wait_q_t notifyq;

	/* Wait queue for threads waiting for the queue to drain. */
	_wait_q_t drainq;

	/* Flags describing queue state. */
	uint32_t flags;

#if defined(CONFIG_WORKQUEUE_WORK_TIMEOUT)
	struct _timeout work_timeout_record;
	struct k_work *work;
	k_timeout_t work_timeout;
	bool finished;
#endif /* defined(CONFIG_WORKQUEUE_WORK_TIMEOUT) */
/**
 * INTERNAL_HIDDEN @endcond
 */
};

/* Provide the implementation for inline functions declared above */

static inline bool k_work_is_pending(const struct k_work *work)
{
	return k_work_busy_get(work) != 0;
}

static inline struct k_work_delayable *
k_work_delayable_from_work(struct k_work *work)
{
	return CONTAINER_OF(work, struct k_work_delayable, work);
}

static inline bool k_work_delayable_is_pending(
	const struct k_work_delayable *dwork)
{
	return k_work_delayable_busy_get(dwork) != 0;
}

static inline k_ticks_t k_work_delayable_expires_get(
	const struct k_work_delayable *dwork)
{
	return z_timeout_expires(&dwork->timeout);
}

static inline k_ticks_t k_work_delayable_remaining_get(
	const struct k_work_delayable *dwork)
{
	return z_timeout_remaining(&dwork->timeout);
}

static inline k_tid_t k_work_queue_thread_get(struct k_work_q *queue)
{
	return queue->thread_id;
}

/** @} */

struct k_work_user;

/**
 * @addtogroup workqueue_apis
 * @{
 */

/**
 * @typedef k_work_user_handler_t
 * @brief Work item handler function type for user work queues.
 *
 * A work item's handler function is executed by a user workqueue's thread
 * when the work item is processed by the workqueue.
 *
 * @param work Address of the work item.
 */
typedef void (*k_work_user_handler_t)(struct k_work_user *work);

/**
 * @cond INTERNAL_HIDDEN
 */
struct k_work_user_q {
	struct k_queue queue;
	struct k_thread thread;
};

enum {
	K_WORK_USER_STATE_PENDING,	/* Work item pending state */
};

struct k_work_user {
	void *_reserved;		/* Used by k_queue implementation. */
	k_work_user_handler_t handler;
	atomic_t flags;
};

#if defined(__cplusplus) && ((__cplusplus - 0) < 202002L)
#define Z_WORK_USER_INITIALIZER(work_handler) { NULL, work_handler, 0 }
#else
#define Z_WORK_USER_INITIALIZER(work_handler) \
	{ \
	._reserved = NULL, \
	.handler = (work_handler), \
	.flags = 0 \
	}
#endif
/**
 * INTERNAL_HIDDEN @endcond
 */

/**
 * @brief Initialize a statically-defined user work item.
 *
 * This macro can be used to initialize a statically-defined user work
 * item, prior to its first use. For example,
 *
 * @code static K_WORK_USER_DEFINE(<work>, <work_handler>); @endcode
 *
 * @param work Symbol name for work item object
 * @param work_handler Function to invoke each time work item is processed.
 */
#define K_WORK_USER_DEFINE(work, work_handler) \
	struct k_work_user work = Z_WORK_USER_INITIALIZER(work_handler)

/**
 * @brief Initialize a userspace work item.
 *
 * This routine initializes a user workqueue work item, prior to its
 * first use.
 *
 * @param work Address of work item.
 * @param handler Function to invoke each time work item is processed.
 */
static inline void k_work_user_init(struct k_work_user *work,
				    k_work_user_handler_t handler)
{
	*work = (struct k_work_user)Z_WORK_USER_INITIALIZER(handler);
}

/**
 * @brief Check if a userspace work item is pending.
 *
 * This routine indicates if user work item @a work is pending in a workqueue's
 * queue.
 *
 * @note Checking if the work is pending gives no guarantee that the
 *       work will still be pending when this information is used. It is up to
 *       the caller to make sure that this information is used in a safe manner.
 *
 * @isr_ok
 *
 * @param work Address of work item.
 *
 * @return true if work item is pending, or false if it is not pending.
 */
static inline bool k_work_user_is_pending(struct k_work_user *work)
{
	return atomic_test_bit(&work->flags, K_WORK_USER_STATE_PENDING);
}

/**
 * @brief Submit a work item to a user mode workqueue
 *
 * Submits a work item to a workqueue that runs in user mode. A temporary
 * memory allocation is made from the caller's resource pool which is freed
 * once the worker thread consumes the k_work item. The workqueue
 * thread must have memory access to the k_work item being submitted. The caller
 * must have permission granted on the work_q parameter's queue object.
 *
 * @isr_ok
 *
 * @param work_q Address of workqueue.
 * @param work Address of work item.
 *
 * @retval -EBUSY if the work item was already in some workqueue
 * @retval -ENOMEM if no memory for thread resource pool allocation
 * @retval 0 Success
 */
static inline int k_work_user_submit_to_queue(struct k_work_user_q *work_q,
					      struct k_work_user *work)
{
	int ret = -EBUSY;

	if (!atomic_test_and_set_bit(&work->flags,
				     K_WORK_USER_STATE_PENDING)) {
		ret = k_queue_alloc_append(&work_q->queue, work);

		/* Couldn't insert into the queue. Clear the pending bit
		 * so the work item can be submitted again
		 */
		if (ret != 0) {
			atomic_clear_bit(&work->flags,
					 K_WORK_USER_STATE_PENDING);
		}
	}

	return ret;
}

/**
 * @brief Start a workqueue in user mode
 *
 * This works identically to k_work_queue_start() except it is callable from
 * user mode, and the worker thread created will run in user mode.  The caller
 * must have permissions granted on both the work_q parameter's thread and
 * queue objects, and the same restrictions on priority apply as
 * k_thread_create().
 *
 * @param work_q Address of workqueue.
 * @param stack Pointer to work queue thread's stack space, as defined by
 *		K_THREAD_STACK_DEFINE()
 * @param stack_size Size of the work queue thread's stack (in bytes), which
 *		should either be the same constant passed to
 *		K_THREAD_STACK_DEFINE() or the value of K_THREAD_STACK_SIZEOF().
 * @param prio Priority of the work queue's thread.
 * @param name optional thread name.  If not null a copy is made into the
 *		thread's name buffer.
 */
void k_work_user_queue_start(struct k_work_user_q *work_q,
				    k_thread_stack_t *stack,
				    size_t stack_size, int prio,
				    const char *name);

/**
 * @brief Access the user mode thread that animates a work queue.
 *
 * This is necessary to grant a user mode work queue thread access to things
 * the work items it will process are expected to use.
 *
 * @param work_q pointer to the user mode queue structure.
 *
 * @return the user mode thread associated with the work queue.
 */
static inline k_tid_t k_work_user_queue_thread_get(struct k_work_user_q *work_q)
{
	return &work_q->thread;
}

/** @} */

/**
 * @cond INTERNAL_HIDDEN
 */
struct k_work_poll {
	struct k_work work;
	struct k_work_q *workq;
	struct z_poller poller;
	struct k_poll_event *events;
	int num_events;
	k_work_handler_t real_handler;
	struct _timeout timeout;
	int poll_result;
};
/**
 * INTERNAL_HIDDEN @endcond
 */

/**
 * @addtogroup workqueue_apis
 * @{
 */

/**
 * @brief Initialize a statically-defined work item.
 *
 * This macro can be used to initialize a statically-defined workqueue work
 * item, prior to its first use. For example,
 *
 * @code static K_WORK_DEFINE(<work>, <work_handler>); @endcode
 *
 * @param work Symbol name for work item object
 * @param work_handler Function to invoke each time work item is processed.
 */
#define K_WORK_DEFINE(work, work_handler) \
	struct k_work work = Z_WORK_INITIALIZER(work_handler)

/**
 * @brief Initialize a triggered work item.
 *
 * This routine initializes a workqueue triggered work item, prior to
 * its first use.
 *
 * @param work Address of triggered work item.
 * @param handler Function to invoke each time work item is processed.
 */
void k_work_poll_init(struct k_work_poll *work,
			     k_work_handler_t handler);

/**
 * @brief Submit a triggered work item.
 *
 * This routine schedules work item @a work to be processed by workqueue
 * @a work_q when one of the given @a events is signaled. The routine
 * initiates internal poller for the work item and then returns to the caller.
 * Only when one of the watched events happen the work item is actually
 * submitted to the workqueue and becomes pending.
 *
 * Submitting a previously submitted triggered work item that is still
 * waiting for the event cancels the existing submission and reschedules it
 * the using the new event list. Note that this behavior is inherently subject
 * to race conditions with the pre-existing triggered work item and work queue,
 * so care must be taken to synchronize such resubmissions externally.
 *
 * @isr_ok
 *
 * @warning
 * Provided array of events as well as a triggered work item must be placed
 * in persistent memory (valid until work handler execution or work
 * cancellation) and cannot be modified after submission.
 *
 * @param work_q Address of workqueue.
 * @param work Address of delayed work item.
 * @param events An array of events which trigger the work.
 * @param num_events The number of events in the array.
 * @param timeout Timeout after which the work will be scheduled
 *		  for execution even if not triggered.
 *
 *
 * @retval 0 Work item started watching for events.
 * @retval -EINVAL Work item is being processed or has completed its work.
 * @retval -EADDRINUSE Work item is pending on a different workqueue.
 */
int k_work_poll_submit_to_queue(struct k_work_q *work_q,
				       struct k_work_poll *work,
				       struct k_poll_event *events,
				       int num_events,
				       k_timeout_t timeout);

/**
 * @brief Submit a triggered work item to the system workqueue.
 *
 * This routine schedules work item @a work to be processed by system
 * workqueue when one of the given @a events is signaled. The routine
 * initiates internal poller for the work item and then returns to the caller.
 * Only when one of the watched events happen the work item is actually
 * submitted to the workqueue and becomes pending.
 *
 * Submitting a previously submitted triggered work item that is still
 * waiting for the event cancels the existing submission and reschedules it
 * using the new event list. Note that this behavior is inherently subject
 * to race conditions with the pre-existing triggered work item and work queue,
 * so care must be taken to synchronize such resubmissions externally.
 *
 * @isr_ok
 *
 * @warning
 * The provided array of events as well as a triggered work item must not be
 * modified until the item has been processed by the workqueue.
 *
 * @param work Address of delayed work item.
 * @param events An array of events which trigger the work.
 * @param num_events The number of events in the array.
 * @param timeout Timeout after which the work will be scheduled
 *		  for execution even if not triggered.
 *
 * @retval 0 Work item started watching for events.
 * @retval -EINVAL Work item is being processed or has completed its work.
 * @retval -EADDRINUSE Work item is pending on a different workqueue.
 */
int k_work_poll_submit(struct k_work_poll *work,
				     struct k_poll_event *events,
				     int num_events,
				     k_timeout_t timeout);

/**
 * @brief Cancel a triggered work item.
 *
 * This routine cancels the submission of triggered work item @a work.
 * A triggered work item can only be canceled if no event triggered work
 * submission.
 *
 * @isr_ok
 *
 * @param work Address of delayed work item.
 *
 * @retval 0 Work item canceled.
 * @retval -EINVAL Work item is being processed or has completed its work.
 */
int k_work_poll_cancel(struct k_work_poll *work);

/** @} */

/**
 * @defgroup msgq_apis Message Queue APIs
 * @ingroup kernel_apis
 * @{
 */

/**
 * @brief Message Queue Structure
 *
 * All the members are internal and should not be accessed directly.
 */
struct k_msgq {
/**
 * @cond INTERNAL_HIDDEN
 */
	/** Message queue wait queue */
	_wait_q_t wait_q;
	/** Lock */
	struct k_spinlock lock;
	/** Message size */
	size_t msg_size;
	/** Maximal number of messages */
	uint32_t max_msgs;
	/** Start of message buffer */
	char *buffer_start;
	/** End of message buffer */
	char *buffer_end;
	/** Read pointer */
	char *read_ptr;
	/** Write pointer */
	char *write_ptr;
	/** Number of used messages */
	uint32_t used_msgs;

	Z_DECL_POLL_EVENT

	/** Message queue */
	uint8_t flags;

#ifdef CONFIG_OBJ_CORE_MSGQ
	struct k_obj_core  obj_core;
#endif
/**
 * INTERNAL_HIDDEN @endcond
 */
};

/**
 * @cond INTERNAL_HIDDEN
 */
#define Z_MSGQ_INITIALIZER(obj, q_buffer, q_msg_size, q_max_msgs) \
	{ \
	.wait_q = Z_WAIT_Q_INIT(&obj.wait_q), \
	.lock = {}, \
	.msg_size = q_msg_size, \
	.max_msgs = q_max_msgs, \
	.buffer_start = q_buffer, \
	.buffer_end = q_buffer + (q_max_msgs * q_msg_size), \
	.read_ptr = q_buffer, \
	.write_ptr = q_buffer, \
	.used_msgs = 0, \
	Z_POLL_EVENT_OBJ_INIT(obj) \
	.flags = 0, \
	}

#define K_MSGQ_FLAG_ALLOC	BIT(0)
/**
 * INTERNAL_HIDDEN @endcond
 */

/**
 * @brief Message Queue Attributes
 */
struct k_msgq_attrs {
	/** Message Size */
	size_t msg_size;
	/** Maximal number of messages */
	uint32_t max_msgs;
	/** Used messages */
	uint32_t used_msgs;
};


/**
 * @brief Statically define and initialize a message queue.
 *
 * The message queue's ring buffer contains space for @a q_max_msgs messages,
 * each of which is @a q_msg_size bytes long. Alignment of the message queue's
 * ring buffer is not necessary, setting @a q_align to 1 is sufficient.
 *
 * The message queue can be accessed outside the module where it is defined
 * using:
 *
 * @code extern struct k_msgq <name>; @endcode
 *
 * @note This macro cannot be used together with a static keyword.
 *       If such a use-case is desired, use @ref K_MSGQ_DEFINE_STATIC
 *       instead.
 *
 * @param q_name Name of the message queue.
 * @param q_msg_size Message size (in bytes). Must not be zero.
 * @param q_max_msgs Maximum number of messages that can be queued. Must not
 *                   be zero.
 * @param q_align Alignment of the message queue's ring buffer (power of 2).
 *
 */
#define K_MSGQ_DEFINE(q_name, q_msg_size, q_max_msgs, q_align)		\
	BUILD_ASSERT((q_msg_size) > 0, "q_msg_size must not be zero");	\
	BUILD_ASSERT((q_max_msgs) > 0, "q_max_msgs must not be zero");	\
	static char __noinit __aligned(q_align)				\
		_k_fifo_buf_##q_name[(q_max_msgs) * (q_msg_size)];	\
	STRUCT_SECTION_ITERABLE(k_msgq, q_name) =			\
	       Z_MSGQ_INITIALIZER(q_name, _k_fifo_buf_##q_name,	\
				  (q_msg_size), (q_max_msgs))

/**
 * @brief Statically define and initialize a message queue in a private (static) scope.
 *
 * The message queue's ring buffer contains space for @a q_max_msgs messages,
 * each of which is @a q_msg_size bytes long. Alignment of the message queue's
 * ring buffer is not necessary, setting @a q_align to 1 is sufficient.
 *
 * @param q_name Name of the message queue.
 * @param q_msg_size Message size (in bytes). Must not be zero.
 * @param q_max_msgs Maximum number of messages that can be queued. Must not
 *                   be zero.
 * @param q_align Alignment of the message queue's ring buffer (power of 2).
 *
 */
#define K_MSGQ_DEFINE_STATIC(q_name, q_msg_size, q_max_msgs, q_align)	\
	BUILD_ASSERT((q_msg_size) > 0, "q_msg_size must not be zero");	\
	BUILD_ASSERT((q_max_msgs) > 0, "q_max_msgs must not be zero");	\
	static char __noinit __aligned(q_align)				\
		_k_fifo_buf_##q_name[(q_max_msgs) * (q_msg_size)];	\
	static STRUCT_SECTION_ITERABLE(k_msgq, q_name) =		\
		Z_MSGQ_INITIALIZER(q_name, _k_fifo_buf_##q_name,	\
				  (q_msg_size), (q_max_msgs))

/**
 * @brief Statically define and initialize a message queue for messages of a given type.
 *
 * The message queue's ring buffer contains space for @a q_max_msgs messages,
 * each of which is the size of @a type.
 *
 * The message queue can be accessed outside the module where it is defined
 * using:
 *
 * @code extern struct k_msgq <name>; @endcode
 *
 * @note This macro cannot be used together with a static keyword.
 *       If such a use-case is desired, use @ref K_MSGQ_DEFINE_STATIC_TYPE
 *       instead.
 *
 * @param q_name Name of the message queue.
 * @param q_msg_type Type of each message.
 * @param q_max_msgs Maximum number of messages that can be queued. Must not
 *                   be zero.
 */
#define K_MSGQ_DEFINE_TYPE(q_name, q_msg_type, q_max_msgs) \
	K_MSGQ_DEFINE(q_name, sizeof(q_msg_type), q_max_msgs, __alignof(q_msg_type))

/**
 * @brief Statically define and initialize a message queue for messages of a given type in a
 * private (static) scope.
 *
 * The message queue's ring buffer contains space for @a q_max_msgs messages,
 * each of which is the size of @a type.
 *
 * @param q_name Name of the message queue.
 * @param q_msg_type Type of each message.
 * @param q_max_msgs Maximum number of messages that can be queued. Must not
 *                   be zero.
 */
#define K_MSGQ_DEFINE_STATIC_TYPE(q_name, q_msg_type, q_max_msgs) \
	K_MSGQ_DEFINE_STATIC(q_name, sizeof(q_msg_type), q_max_msgs, __alignof(q_msg_type))

/**
 * @brief Initialize a message queue.
 *
 * This routine initializes a message queue object, prior to its first use.
 *
 * The message queue's ring buffer must contain space for @a max_msgs messages,
 * each of which is @a msg_size bytes long. Alignment of the message queue's
 * ring buffer is not necessary.
 *
 * @param msgq Address of the message queue.
 * @param buffer Pointer to ring buffer that holds queued messages.
 * @param msg_size Message size (in bytes), must not be zero.
 * @param max_msgs Maximum number of messages that can be queued, must not be
 *	zero.
 */
void k_msgq_init(struct k_msgq *msgq, char *buffer, size_t msg_size,
		 uint32_t max_msgs);

/**
 * @brief Initialize a message queue.
 *
 * This routine initializes a message queue object, prior to its first use,
 * allocating its internal ring buffer from the calling thread's resource
 * pool.
 *
 * Memory allocated for the ring buffer can be released by calling
 * k_msgq_cleanup(), or if userspace is enabled and the msgq object loses
 * all of its references.
 *
 * @param msgq Address of the message queue.
 * @param msg_size Message size (in bytes).
 * @param max_msgs Maximum number of messages that can be queued.
 *
 * @return 0 on success, -ENOMEM if there was insufficient memory in the
 *	thread's resource pool, or -EINVAL if @p msg_size or @p max_msgs is
 *	zero or the size parameters cause an integer overflow.
 */
__syscall int k_msgq_alloc_init(struct k_msgq *msgq, size_t msg_size,
				uint32_t max_msgs);

/**
 * @brief Release allocated buffer for a queue
 *
 * Releases memory allocated for the ring buffer. The buffer is only
 * freed if it was allocated by k_msgq_alloc_init(); the call succeeds
 * but frees nothing for a caller-provided buffer. Any messages still
 * in the queue are discarded with the buffer.
 *
 * @param msgq message queue to cleanup
 *
 * @retval 0 on success
 * @retval -EBUSY Threads are waiting on the message queue
 */
int k_msgq_cleanup(struct k_msgq *msgq);

/**
 * @brief Send a message to the end of a message queue.
 *
 * This routine sends a message to message queue @a q.
 *
 * @note The message content is copied from @a data into @a msgq and the @a data
 * pointer is not retained, so the message content will not be modified
 * by this function.
 *
 * @isr_ok
 *
 * @param msgq Address of the message queue.
 * @param data Pointer to the message.
 * @param timeout Waiting period to add the message, or one of the special
 *                values K_NO_WAIT and K_FOREVER.
 *
 * @retval 0 Message sent.
 * @retval -ENOMSG Returned without waiting or queue purged.
 * @retval -EAGAIN Waiting period timed out.
 */
__syscall int k_msgq_put(struct k_msgq *msgq, const void *data, k_timeout_t timeout);

/**
 * @brief Send a message to the front of a message queue.
 *
 * This routine sends a message to the beginning (head) of message queue @a q.
 * Messages sent with this method will be retrieved before any pre-existing
 * messages in the queue.
 *
 * @note if there is no space in the message queue, this function will
 * behave the same as k_msgq_put.
 *
 * @note The message content is copied from @a data into @a msgq and the @a data
 * pointer is not retained, so the message content will not be modified
 * by this function.
 *
 * @note k_msgq_put_front() does not block.
 *
 * @isr_ok
 *
 * @param msgq Address of the message queue.
 * @param data Pointer to the message.
 *
 * @retval 0 Message sent.
 * @retval -ENOMSG Returned without waiting or queue purged.
 */
__syscall int k_msgq_put_front(struct k_msgq *msgq, const void *data);

/**
 * @brief Receive a message from a message queue.
 *
 * This routine receives a message from message queue @a q in a "first in,
 * first out" manner.
 *
 * @note @a timeout must be set to K_NO_WAIT if called from ISR.
 *
 * @isr_ok
 *
 * @param msgq Address of the message queue.
 * @param data Address of area to hold the received message.
 * @param timeout Waiting period to receive the message,
 *                or one of the special values K_NO_WAIT and
 *                K_FOREVER.
 *
 * @retval 0 Message received.
 * @retval -ENOMSG Returned without waiting or queue purged.
 * @retval -EAGAIN Waiting period timed out.
 */
__syscall int k_msgq_get(struct k_msgq *msgq, void *data, k_timeout_t timeout);

/**
 * @brief Peek/read a message from a message queue.
 *
 * This routine reads a message from message queue @a q in a "first in,
 * first out" manner and leaves the message in the queue.
 *
 * @isr_ok
 *
 * @param msgq Address of the message queue.
 * @param data Address of area to hold the message read from the queue.
 *
 * @retval 0 Message read.
 * @retval -ENOMSG Returned when the queue has no message.
 */
__syscall int k_msgq_peek(struct k_msgq *msgq, void *data);

/**
 * @brief Peek/read a message from a message queue at the specified index
 *
 * This routine reads a message from message queue at the specified index
 * and leaves the message in the queue.
 * k_msgq_peek_at(msgq, data, 0) is equivalent to k_msgq_peek(msgq, data)
 *
 * @isr_ok
 *
 * @param msgq Address of the message queue.
 * @param data Address of area to hold the message read from the queue.
 * @param idx Message queue index at which to peek
 *
 * @retval 0 Message read.
 * @retval -ENOMSG Returned when the queue has no message at index.
 */
__syscall int k_msgq_peek_at(struct k_msgq *msgq, void *data, uint32_t idx);

/**
 * @brief Purge a message queue.
 *
 * This routine discards all unreceived messages in a message queue's ring
 * buffer. Any threads that are blocked waiting to send a message to the
 * message queue are unblocked and see an -ENOMSG error code.
 *
 * @param msgq Address of the message queue.
 */
__syscall void k_msgq_purge(struct k_msgq *msgq);

/**
 * @brief Get the amount of free space in a message queue.
 *
 * This routine returns the number of unused entries in a message queue's
 * ring buffer.
 *
 * @param msgq Address of the message queue.
 *
 * @return Number of unused ring buffer entries.
 */
__syscall uint32_t k_msgq_num_free_get(struct k_msgq *msgq);

/**
 * @brief Get basic attributes of a message queue.
 *
 * This routine fetches basic attributes of message queue into attr argument.
 *
 * @param msgq Address of the message queue.
 * @param attrs pointer to message queue attribute structure.
 */
__syscall void  k_msgq_get_attrs(struct k_msgq *msgq,
				 struct k_msgq_attrs *attrs);


static inline uint32_t z_impl_k_msgq_num_free_get(struct k_msgq *msgq)
{
	return msgq->max_msgs - msgq->used_msgs;
}

/**
 * @brief Get the number of messages in a message queue.
 *
 * This routine returns the number of messages in a message queue's ring buffer.
 *
 * @param msgq Address of the message queue.
 *
 * @return Number of messages.
 */
__syscall uint32_t k_msgq_num_used_get(struct k_msgq *msgq);

static inline uint32_t z_impl_k_msgq_num_used_get(struct k_msgq *msgq)
{
	return msgq->used_msgs;
}

/** @} */

/**
 * @defgroup mailbox_apis Mailbox APIs
 * @ingroup kernel_apis
 * @{
 */

/**
 * @brief Mailbox Message Structure
 *
 */
struct k_mbox_msg {
	/** size of message (in bytes) */
	size_t size;
	/** application-defined information value */
	uint32_t info;
	/** sender's message data buffer */
	void *tx_data;
	/** source thread id */
	k_tid_t rx_source_thread;
	/** target thread id */
	k_tid_t tx_target_thread;
/**
 * @cond INTERNAL_HIDDEN
 */
	/** internal use only - thread waiting on send (may be a dummy) */
	k_tid_t _syncing_thread;
#if (CONFIG_NUM_MBOX_ASYNC_MSGS > 0)
	/** internal use only - semaphore used during asynchronous send */
	struct k_sem *_async_sem;
#endif
/**
 * INTERNAL_HIDDEN @endcond
 */
};
/**
 * @brief Mailbox Structure
 *
 * All the members are internal and should not be accessed directly.
 */
struct k_mbox {
/**
 * @cond INTERNAL_HIDDEN
 */
	/** Transmit messages queue */
	_wait_q_t tx_msg_queue;
	/** Receive message queue */
	_wait_q_t rx_msg_queue;
	struct k_spinlock lock;

#ifdef CONFIG_OBJ_CORE_MAILBOX
	struct k_obj_core  obj_core;
#endif
/**
 * INTERNAL_HIDDEN @endcond
 */
};

/**
 * @cond INTERNAL_HIDDEN
 */
#define Z_MBOX_INITIALIZER(obj) \
	{ \
	.tx_msg_queue = Z_WAIT_Q_INIT(&obj.tx_msg_queue), \
	.rx_msg_queue = Z_WAIT_Q_INIT(&obj.rx_msg_queue), \
	}
/**
 * INTERNAL_HIDDEN @endcond
 */

/**
 * @brief Statically define and initialize a mailbox.
 *
 * The mailbox is to be accessed outside the module where it is defined using:
 *
 * @code extern struct k_mbox <name>; @endcode
 *
 * @param name Name of the mailbox.
 */
#define K_MBOX_DEFINE(name) \
	STRUCT_SECTION_ITERABLE(k_mbox, name) = \
		Z_MBOX_INITIALIZER(name) \

/**
 * @brief Initialize a mailbox.
 *
 * This routine initializes a mailbox object, prior to its first use.
 *
 * @param mbox Address of the mailbox.
 */
void k_mbox_init(struct k_mbox *mbox);

/**
 * @brief Send a mailbox message in a synchronous manner.
 *
 * This routine sends a message to @a mbox and waits for a receiver to both
 * receive and process it. The message data may be in a buffer or non-existent
 * (i.e. an empty message).
 *
 * @param mbox Address of the mailbox.
 * @param tx_msg Address of the transmit message descriptor.
 * @param timeout Waiting period for the message to be received,
 *                or one of the special values K_NO_WAIT
 *                and K_FOREVER. Once the message has been received,
 *                this routine waits as long as necessary for the message
 *                to be completely processed.
 *
 * @retval 0 Message sent.
 * @retval -ENOMSG Returned without waiting.
 * @retval -EAGAIN Waiting period timed out.
 */
int k_mbox_put(struct k_mbox *mbox, struct k_mbox_msg *tx_msg,
		      k_timeout_t timeout);

/**
 * @brief Send a mailbox message in an asynchronous manner.
 *
 * This routine sends a message to @a mbox without waiting for a receiver
 * to process it. The message data may be in a buffer or non-existent
 * (i.e. an empty message). Optionally, the semaphore @a sem will be given
 * when the message has been both received and completely processed by
 * the receiver.
 *
 * @param mbox Address of the mailbox.
 * @param tx_msg Address of the transmit message descriptor.
 * @param sem Address of a semaphore, or NULL if none is needed.
 */
void k_mbox_async_put(struct k_mbox *mbox, struct k_mbox_msg *tx_msg,
			     struct k_sem *sem);

/**
 * @brief Receive a mailbox message.
 *
 * This routine receives a message from @a mbox, then optionally retrieves
 * its data and disposes of the message.
 *
 * @param mbox Address of the mailbox.
 * @param rx_msg Address of the receive message descriptor.
 * @param buffer Address of the buffer to receive data, or NULL to defer data
 *               retrieval and message disposal until later.
 * @param timeout Waiting period for a message to be received,
 *                or one of the special values K_NO_WAIT and K_FOREVER.
 *
 * @retval 0 Message received.
 * @retval -ENOMSG Returned without waiting.
 * @retval -EAGAIN Waiting period timed out.
 */
int k_mbox_get(struct k_mbox *mbox, struct k_mbox_msg *rx_msg,
		      void *buffer, k_timeout_t timeout);

/**
 * @brief Retrieve mailbox message data into a buffer.
 *
 * This routine completes the processing of a received message by retrieving
 * its data into a buffer, then disposing of the message.
 *
 * Alternatively, this routine can be used to dispose of a received message
 * without retrieving its data.
 *
 * @param rx_msg Address of the receive message descriptor.
 * @param buffer Address of the buffer to receive data, or NULL to discard
 *               the data.
 */
void k_mbox_data_get(struct k_mbox_msg *rx_msg, void *buffer);

/** @} */

/**
 * @defgroup pipe_apis Pipe APIs
 * @ingroup kernel_apis
 * @{
 */

/**
 * @brief initialize a pipe
 *
 * This routine initializes a pipe object, prior to its first use.
 *
 * @param pipe Address of the pipe.
 * @param buffer Address of the pipe's buffer, or NULL if no ring buffer is used.
 * @param buffer_size Size of the pipe's buffer, or zero if no ring buffer is used.
 */
__syscall void k_pipe_init(struct k_pipe *pipe, uint8_t *buffer, size_t buffer_size);

/**
 * @cond INTERNAL_HIDDEN
 */
enum pipe_flags {
	PIPE_FLAG_OPEN = BIT(0),
	PIPE_FLAG_RESET = BIT(1),
};
/**
 * INTERNAL_HIDDEN @endcond
 */

/**
 * @brief Kernel pipe structure
 *
 * All the members are internal and should not be accessed directly.
 */
struct k_pipe {
/**
 * @cond INTERNAL_HIDDEN
 */
	size_t waiting;
	struct ring_buf buf;
	struct k_spinlock lock;
	_wait_q_t data;
	_wait_q_t space;
	uint8_t flags;

	Z_DECL_POLL_EVENT
#ifdef CONFIG_OBJ_CORE_PIPE
	struct k_obj_core  obj_core;
#endif
/**
 * INTERNAL_HIDDEN @endcond
 */
};

/**
 * @cond INTERNAL_HIDDEN
 */
#define Z_PIPE_INITIALIZER(obj, pipe_buffer, pipe_buffer_size)	\
{								\
	.waiting = 0,						\
	.buf = RING_BUF_INIT(pipe_buffer, pipe_buffer_size),	\
	.data = Z_WAIT_Q_INIT(&obj.data),			\
	.space = Z_WAIT_Q_INIT(&obj.space),			\
	.flags = PIPE_FLAG_OPEN,				\
	Z_POLL_EVENT_OBJ_INIT(obj)				\
}
/**
 * INTERNAL_HIDDEN @endcond
 */

/**
 * @brief Statically define and initialize a pipe.
 *
 * The pipe can be accessed outside the module where it is defined using:
 *
 * @code extern struct k_pipe <name>; @endcode
 *
 * @param name Name of the pipe.
 * @param pipe_buffer_size Size of the pipe's ring buffer (in bytes)
 *                         or zero if no ring buffer is used.
 * @param pipe_align Alignment of the pipe's ring buffer (power of 2).
 *
 */
#define K_PIPE_DEFINE(name, pipe_buffer_size, pipe_align)		\
	static unsigned char __noinit __aligned(pipe_align)		\
		_k_pipe_buf_##name[pipe_buffer_size];			\
	STRUCT_SECTION_ITERABLE(k_pipe, name) =				\
		Z_PIPE_INITIALIZER(name, _k_pipe_buf_##name, pipe_buffer_size)


/**
 * @brief Write data to a pipe
 *
 * This routine writes up to @a len bytes of data to @a pipe.
 * If the pipe is full, the routine will block until the data can be written or the timeout expires.
 *
 * @param pipe Address of the pipe.
 * @param data Address of data to write.
 * @param len Size of data (in bytes).
 * @param timeout Waiting period to wait for the data to be written.
 *
 * @retval >=0 number of bytes written on success
 * @retval -EAGAIN if no data could be written before the timeout expired
 * @retval -ECANCELED if the write was interrupted by k_pipe_reset(..)
 * @retval -EPIPE if the pipe was closed
 * @retval -EOVERFLOW if @a len is greater than INT_MAX
 */
__syscall int k_pipe_write(struct k_pipe *pipe, const uint8_t *data, size_t len,
			   k_timeout_t timeout);

/**
 * @brief Read data from a pipe
 * This routine reads up to @a len bytes of data from @a pipe.
 * If the pipe is empty, the routine will block until the data can be read or the timeout expires.
 *
 * @param pipe Address of the pipe.
 * @param data Address to place the data read from pipe.
 * @param len Requested number of bytes to read.
 * @param timeout Waiting period to wait for the data to be read.
 *
 * @retval >=0 number of bytes read on success
 * @retval -EAGAIN if no data could be read before the timeout expired
 * @retval -ECANCELED if the read was interrupted by k_pipe_reset(..)
 * @retval -EPIPE if the pipe was closed
 * @retval -EOVERFLOW if @a len is greater than INT_MAX
 */
__syscall int k_pipe_read(struct k_pipe *pipe, uint8_t *data, size_t len,
			  k_timeout_t timeout);

/**
 * @brief Reset a pipe
 * This routine resets the pipe, discarding any unread data and unblocking any threads waiting to
 * write or read, causing the waiting threads to return with -ECANCELED. Calling k_pipe_read(..) or
 * k_pipe_write(..) when the pipe is resetting but not yet reset will return -ECANCELED.
 * The pipe is left open after a reset and can be used as normal.
 *
 * @param pipe Address of the pipe.
 */
__syscall void k_pipe_reset(struct k_pipe *pipe);

/**
 * @brief Close a pipe
 *
 * This routine closes a pipe. Threads blocked in k_pipe_read() or
 * k_pipe_write() are unblocked and receive an error. Threads waiting in
 * k_poll() for K_POLL_TYPE_PIPE_DATA_AVAILABLE are woken as well: a
 * closed pipe is treated as readable so k_pipe_read() can return -EPIPE.
 *
 * @param pipe Address of the pipe.
 */
__syscall void k_pipe_close(struct k_pipe *pipe);
/** @} */

/**
 * @cond INTERNAL_HIDDEN
 */
struct k_mem_slab_info {
	uint32_t num_blocks;
	size_t   block_size;
	uint32_t num_used;
#ifdef CONFIG_MEM_SLAB_TRACE_MAX_UTILIZATION
	uint32_t max_used;
#endif
};

struct k_mem_slab {
	_wait_q_t wait_q;
	struct k_spinlock lock;
	char *buffer;
	char *free_list;
	struct k_mem_slab_info info;

#ifdef CONFIG_OBJ_CORE_MEM_SLAB
	struct k_obj_core  obj_core;
#endif
};

#define Z_MEM_SLAB_INITIALIZER(_slab, _slab_buffer, _slab_block_size, \
			       _slab_num_blocks)                      \
	{                                                             \
	.wait_q = Z_WAIT_Q_INIT(&(_slab).wait_q),                     \
	.lock = {},                                                   \
	.buffer = _slab_buffer,                                       \
	.free_list = NULL,                                            \
	.info = {_slab_num_blocks, _slab_block_size, 0}               \
	}
/**
 * INTERNAL_HIDDEN @endcond
 */

/**
 * @defgroup mem_slab_apis Memory Slab APIs
 * @ingroup kernel_apis
 * @{
 */

/**
 * @brief Statically define and initialize a memory slab in a user-provided memory section with
 * public (non-static) scope.
 *
 * The memory slab's buffer contains @a slab_num_blocks memory blocks
 * that are @a slab_block_size bytes long. The buffer is aligned to a
 * @a slab_align -byte boundary. To ensure that each memory block is similarly
 * aligned to this boundary, @a slab_block_size must also be a multiple of
 * @a slab_align.
 *
 * The memory slab can be accessed outside the module where it is defined
 * using:
 *
 * @code extern struct k_mem_slab <name>; @endcode
 *
 * @note This macro cannot be used together with a static keyword.
 *       If such a use-case is desired, use @ref K_MEM_SLAB_DEFINE_IN_SECT_STATIC
 *       instead.
 *
 * @param name Name of the memory slab.
 * @param in_section Section attribute specifier such as Z_GENERIC_SECTION.
 * @param slab_block_size Size of each memory block (in bytes).
 * @param slab_num_blocks Number memory blocks.
 * @param slab_align Alignment of the memory slab's buffer (power of 2).
 */
#define K_MEM_SLAB_DEFINE_IN_SECT(name, in_section, slab_block_size, slab_num_blocks, slab_align)  \
	BUILD_ASSERT(((slab_block_size) % (slab_align)) == 0,                                      \
		     "slab_block_size must be a multiple of slab_align");                          \
	BUILD_ASSERT((((slab_align) & ((slab_align) - 1)) == 0),                                   \
		     "slab_align must be a power of 2");                                           \
	char in_section __aligned(WB_UP(                                                           \
		slab_align)) _k_mem_slab_buf_##name[(slab_num_blocks) * WB_UP(slab_block_size)];   \
	STRUCT_SECTION_ITERABLE(k_mem_slab, name) = Z_MEM_SLAB_INITIALIZER(                        \
		name, _k_mem_slab_buf_##name, WB_UP(slab_block_size), slab_num_blocks)

/**
 * @brief Statically define and initialize a memory slab in a public (non-static) scope.
 *
 * The memory slab's buffer contains @a slab_num_blocks memory blocks
 * that are @a slab_block_size bytes long. The buffer is aligned to a
 * @a slab_align -byte boundary. To ensure that each memory block is similarly
 * aligned to this boundary, @a slab_block_size must also be a multiple of
 * @a slab_align.
 *
 * The memory slab can be accessed outside the module where it is defined
 * using:
 *
 * @code extern struct k_mem_slab <name>; @endcode
 *
 * @note This macro cannot be used together with a static keyword.
 *       If such a use-case is desired, use @ref K_MEM_SLAB_DEFINE_STATIC
 *       instead.
 *
 * @param name Name of the memory slab.
 * @param slab_block_size Size of each memory block (in bytes).
 * @param slab_num_blocks Number memory blocks.
 * @param slab_align Alignment of the memory slab's buffer (power of 2).
 */
#define K_MEM_SLAB_DEFINE(name, slab_block_size, slab_num_blocks, slab_align)                      \
	K_MEM_SLAB_DEFINE_IN_SECT(name, __noinit_named(k_mem_slab_buf_##name), slab_block_size,    \
				  slab_num_blocks, slab_align)

/**
 * @brief Statically define and initialize a memory slab for blocks of a given type in a public
 * (non-static) scope.
 *
 * The memory slab's buffer contains @a slab_num_blocks memory blocks
 * that are the size of @a type. The buffer is aligned according to the
 * alignment requirement of @a type.
 *
 * The memory slab can be accessed outside the module where it is defined
 * using:
 *
 * @code extern struct k_mem_slab <name>; @endcode
 *
 * @note This macro cannot be used together with a static keyword.
 *       If such a use-case is desired, use @ref K_MEM_SLAB_DEFINE_STATIC_TYPE
 *       instead.
 *
 * @param name Name of the memory slab.
 * @param type Type of each memory block.
 * @param slab_num_blocks Number of memory blocks.
 */
#define K_MEM_SLAB_DEFINE_TYPE(name, type, slab_num_blocks)                                        \
	K_MEM_SLAB_DEFINE(name, sizeof(type), slab_num_blocks, __alignof(type))

/**
 * @brief Statically define and initialize a memory slab in a user-provided memory section with
 * private (static) scope.
 *
 * The memory slab's buffer contains @a slab_num_blocks memory blocks
 * that are @a slab_block_size bytes long. The buffer is aligned to a
 * @a slab_align -byte boundary. To ensure that each memory block is similarly
 * aligned to this boundary, @a slab_block_size must also be a multiple of
 * @a slab_align.
 *
 * @param name Name of the memory slab.
 * @param in_section Section attribute specifier such as Z_GENERIC_SECTION.
 * @param slab_block_size Size of each memory block (in bytes).
 * @param slab_num_blocks Number memory blocks.
 * @param slab_align Alignment of the memory slab's buffer (power of 2).
 */
#define K_MEM_SLAB_DEFINE_IN_SECT_STATIC(name, in_section, slab_block_size, slab_num_blocks,       \
					 slab_align)                                               \
	BUILD_ASSERT(((slab_block_size) % (slab_align)) == 0,                                      \
		     "slab_block_size must be a multiple of slab_align");                          \
	BUILD_ASSERT((((slab_align) & ((slab_align) - 1)) == 0),                                   \
		     "slab_align must be a power of 2");                                           \
	static char in_section __aligned(WB_UP(                                                    \
		slab_align)) _k_mem_slab_buf_##name[(slab_num_blocks) * WB_UP(slab_block_size)];   \
	static STRUCT_SECTION_ITERABLE(k_mem_slab, name) = Z_MEM_SLAB_INITIALIZER(                 \
		name, _k_mem_slab_buf_##name, WB_UP(slab_block_size), slab_num_blocks)

/**
 * @brief Statically define and initialize a memory slab in a private (static) scope.
 *
 * The memory slab's buffer contains @a slab_num_blocks memory blocks
 * that are @a slab_block_size bytes long. The buffer is aligned to a
 * @a slab_align -byte boundary. To ensure that each memory block is similarly
 * aligned to this boundary, @a slab_block_size must also be a multiple of
 * @a slab_align.
 *
 * @param name Name of the memory slab.
 * @param slab_block_size Size of each memory block (in bytes).
 * @param slab_num_blocks Number memory blocks.
 * @param slab_align Alignment of the memory slab's buffer (power of 2).
 */
#define K_MEM_SLAB_DEFINE_STATIC(name, slab_block_size, slab_num_blocks, slab_align)               \
	K_MEM_SLAB_DEFINE_IN_SECT_STATIC(name, __noinit_named(k_mem_slab_buf_##name),              \
					 slab_block_size, slab_num_blocks, slab_align)

/**
 * @brief Statically define and initialize a memory slab for blocks of a given type in a private
 * (static) scope.
 *
 * The memory slab's buffer contains @a slab_num_blocks memory blocks
 * that are the size of @a type. The buffer is aligned according to the
 * alignment requirement of @a type.
 *
 * @param name Name of the memory slab.
 * @param type Type of each memory block.
 * @param slab_num_blocks Number of memory blocks.
 */
#define K_MEM_SLAB_DEFINE_STATIC_TYPE(name, type, slab_num_blocks)                                 \
	K_MEM_SLAB_DEFINE_STATIC(name, sizeof(type), slab_num_blocks, __alignof(type))

/**
 * @brief Initialize a memory slab.
 *
 * Initializes a memory slab, prior to its first use.
 *
 * The memory slab's buffer contains @a slab_num_blocks memory blocks
 * that are @a slab_block_size bytes long. The buffer must be aligned to an
 * N-byte boundary matching a word boundary, where N is a power of 2
 * (i.e. 4 on 32-bit systems, 8, 16, ...).
 * To ensure that each memory block is similarly aligned to this boundary,
 * @a slab_block_size must also be a multiple of N.
 *
 * @param slab Address of the memory slab.
 * @param buffer Pointer to buffer used for the memory blocks.
 * @param block_size Size of each memory block (in bytes).
 * @param num_blocks Number of memory blocks.
 *
 * @retval 0 on success
 * @retval -EINVAL invalid data supplied
 *
 */
int k_mem_slab_init(struct k_mem_slab *slab, void *buffer,
			   size_t block_size, uint32_t num_blocks);

/**
 * @brief Allocate memory from a memory slab.
 *
 * This routine allocates a memory block from a memory slab.
 *
 * @note @a timeout must be set to K_NO_WAIT if called from ISR.
 * @note When CONFIG_MULTITHREADING=n any @a timeout is treated as K_NO_WAIT.
 *
 * @isr_ok
 *
 * @param slab Address of the memory slab.
 * @param mem Pointer to block address area.
 * @param timeout Waiting period to wait for operation to complete.
 *        Use K_NO_WAIT to return without waiting,
 *        or K_FOREVER to wait as long as necessary.
 *
 * @retval 0 Memory allocated. The block address area pointed at by @a mem
 *         is set to the starting address of the memory block.
 * @retval -ENOMEM Returned without waiting.
 * @retval -EAGAIN Waiting period timed out.
 */
int k_mem_slab_alloc(struct k_mem_slab *slab, void **mem,
			    k_timeout_t timeout);

/**
 * @brief Free memory allocated from a memory slab.
 *
 * This routine releases a previously allocated memory block back to its
 * associated memory slab.
 *
 * @isr_ok
 *
 * @param slab Address of the memory slab.
 * @param mem Pointer to the memory block (as returned by k_mem_slab_alloc()).
 */
void k_mem_slab_free(struct k_mem_slab *slab, void *mem);

/**
 * @brief Get the number of used blocks in a memory slab.
 *
 * This routine gets the number of memory blocks that are currently
 * allocated in @a slab.
 *
 * @isr_ok
 *
 * @param slab Address of the memory slab.
 *
 * @return Number of allocated memory blocks.
 */
static inline uint32_t k_mem_slab_num_used_get(struct k_mem_slab *slab)
{
	return slab->info.num_used;
}

/**
 * @brief Get the number of maximum used blocks so far in a memory slab.
 *
 * This routine gets the maximum number of memory blocks that were
 * allocated in @a slab.
 *
 * @isr_ok
 *
 * @param slab Address of the memory slab.
 *
 * @return Maximum number of allocated memory blocks.
 */
static inline uint32_t k_mem_slab_max_used_get(struct k_mem_slab *slab)
{
#ifdef CONFIG_MEM_SLAB_TRACE_MAX_UTILIZATION
	return slab->info.max_used;
#else
	ARG_UNUSED(slab);
	return 0;
#endif
}

/**
 * @brief Get the number of unused blocks in a memory slab.
 *
 * This routine gets the number of memory blocks that are currently
 * unallocated in @a slab.
 *
 * @isr_ok
 *
 * @param slab Address of the memory slab.
 *
 * @return Number of unallocated memory blocks.
 */
static inline uint32_t k_mem_slab_num_free_get(struct k_mem_slab *slab)
{
	return slab->info.num_blocks - slab->info.num_used;
}

/**
 * @brief Get the memory stats for a memory slab
 *
 * This routine gets the runtime memory usage stats for the slab @a slab.
 *
 * @isr_ok
 *
 * @param slab Address of the memory slab
 * @param stats Pointer to memory into which to copy memory usage statistics
 *
 * @retval 0 Success
 * @retval -EINVAL Any parameter points to NULL
 */

int k_mem_slab_runtime_stats_get(struct k_mem_slab *slab, struct sys_memory_stats *stats);

/**
 * @brief Reset the maximum memory usage for a slab
 *
 * This routine resets the maximum memory usage for the slab @a slab to its
 * current usage.
 *
 * @isr_ok
 *
 * @param slab Address of the memory slab
 *
 * @retval 0 Success
 * @retval -EINVAL Memory slab is NULL
 */
int k_mem_slab_runtime_stats_reset_max(struct k_mem_slab *slab);

/** @} */

/**
 * @addtogroup heap_apis
 * @{
 */

/**
 * @brief Kernel synchronized heap structure
 *
 * All the members are internal and should not be accessed directly.
 */
struct k_heap {
/**
 * @cond INTERNAL_HIDDEN
 */
	struct sys_heap heap;
	_wait_q_t wait_q;
	struct k_spinlock lock;
/**
 * INTERNAL_HIDDEN @endcond
 */
};

/**
 * @brief Initialize a k_heap
 *
 * This constructs a synchronized k_heap object over a memory region
 * specified by the user.  Note that while any alignment and size can
 * be passed as valid parameters, internal alignment restrictions
 * inside the inner sys_heap mean that not all bytes may be usable as
 * allocated memory.
 *
 * @param h Heap struct to initialize
 * @param mem Pointer to memory.
 * @param bytes Size of memory region, in bytes
 */
void k_heap_init(struct k_heap *h, void *mem,
		size_t bytes) __attribute_nonnull(1);

/**
 * @brief Allocate aligned memory from a k_heap
 *
 * Behaves in all ways like k_heap_alloc(), except that the returned
 * memory (if available) will have a starting address in memory which
 * is a multiple of the specified power-of-two alignment value in
 * bytes.  The resulting memory can be returned to the heap using
 * k_heap_free().
 *
 * @note @a timeout must be set to K_NO_WAIT if called from ISR.
 * @note When CONFIG_MULTITHREADING=n any @a timeout is treated as K_NO_WAIT.
 *
 * @isr_ok
 *
 * @param h Heap from which to allocate
 * @param align Alignment in bytes, must be a power of two
 * @param bytes Number of bytes requested
 * @param timeout How long to wait, or K_NO_WAIT
 * @return Pointer to memory the caller can now use, or NULL if the allocation
 *         could not be satisfied within the timeout
 */
void *k_heap_aligned_alloc(struct k_heap *h, size_t align, size_t bytes,
			k_timeout_t timeout) __attribute_nonnull(1);

/**
 * @brief Allocate memory from a k_heap
 *
 * Allocates and returns a memory buffer from the memory region owned
 * by the heap.  If no memory is available immediately, the call will
 * block for the specified timeout (constructed via the standard
 * timeout API, or K_NO_WAIT or K_FOREVER) waiting for memory to be
 * freed.  If the allocation cannot be performed by the expiration of
 * the timeout, NULL will be returned.
 * Allocated memory is aligned on a multiple of pointer sizes.
 *
 * @note @a timeout must be set to K_NO_WAIT if called from ISR.
 * @note When CONFIG_MULTITHREADING=n any @a timeout is treated as K_NO_WAIT.
 *
 * @isr_ok
 *
 * @param h Heap from which to allocate
 * @param bytes Desired size of block to allocate
 * @param timeout How long to wait, or K_NO_WAIT
 * @return A pointer to valid heap memory, or NULL
 */
void *k_heap_alloc(struct k_heap *h, size_t bytes,
		k_timeout_t timeout) __attribute_nonnull(1);

/**
 * @brief Allocate and initialize memory for an array of objects from a k_heap
 *
 * Allocates memory for an array of num objects of size and initializes all
 * bytes in the allocated storage to zero.  If no memory is available
 * immediately, the call will block for the specified timeout (constructed
 * via the standard timeout API, or K_NO_WAIT or K_FOREVER) waiting for memory
 * to be freed.  If the allocation cannot be performed by the expiration of
 * the timeout, NULL will be returned.
 * Allocated memory is aligned on a multiple of pointer sizes.
 *
 * @note @a timeout must be set to K_NO_WAIT if called from ISR.
 * @note When CONFIG_MULTITHREADING=n any @a timeout is treated as K_NO_WAIT.
 *
 * @isr_ok
 *
 * @param h Heap from which to allocate
 * @param num Number of objects to allocate
 * @param size Desired size of each object to allocate
 * @param timeout How long to wait, or K_NO_WAIT
 * @return A pointer to valid heap memory, or NULL
 */
void *k_heap_calloc(struct k_heap *h, size_t num, size_t size, k_timeout_t timeout)
	__attribute_nonnull(1);

/**
 * @brief Reallocate memory from a k_heap
 *
 * Reallocates and returns a memory buffer from the memory region owned
 * by the heap.  If no memory is available immediately, the call will
 * block for the specified timeout (constructed via the standard
 * timeout API, or K_NO_WAIT or K_FOREVER) waiting for memory to be
 * freed.  If the allocation cannot be performed by the expiration of
 * the timeout, NULL will be returned.
 * Reallocated memory is aligned on a multiple of pointer sizes.
 *
 * @note @a timeout must be set to K_NO_WAIT if called from ISR.
 * @note When CONFIG_MULTITHREADING=n any @a timeout is treated as K_NO_WAIT.
 *
 * @isr_ok
 *
 * @param h Heap from which to allocate
 * @param ptr Original pointer returned from a previous allocation
 * @param bytes Desired size of block to allocate
 * @param timeout How long to wait, or K_NO_WAIT
 *
 * @return Pointer to memory the caller can now use, or NULL
 */
void *k_heap_realloc(struct k_heap *h, void *ptr, size_t bytes, k_timeout_t timeout)
	__attribute_nonnull(1);

/**
 * @brief Free memory allocated by k_heap_alloc()
 *
 * Returns the specified memory block, which must have been returned
 * from k_heap_alloc(), to the heap for use by other callers.  Passing
 * a NULL block is legal, and has no effect.
 *
 * @param h Heap to which to return the memory
 * @param mem A valid memory block, or NULL
 */
void k_heap_free(struct k_heap *h, void *mem) __attribute_nonnull(1);

/*
 * Heap sizing constants computed at build time from actual struct layouts
 * in lib/heap/heap_constants.c via the gen_offset mechanism.
 */
#include <zephyr/heap_constants.h>

/* chunk0 size in bytes for nb buckets (includes trailer metadata) */
#define _Z_HEAP_C0(nb) \
	(ROUND_UP(___z_heap_struct_SIZEOF + \
		  (nb) * ___z_heap_bucket_SIZEOF, ___z_heap_chunk_unit_SIZEOF) + \
	 ___z_heap_trailer_SIZEOF)

/* Allocation chunk size in bytes (header + data rounded up, plus trailer) */
#define _Z_HEAP_AC(ab) \
	(ROUND_UP(___z_heap_hdr_SIZEOF + (ab), ___z_heap_chunk_unit_SIZEOF) + \
	 ___z_heap_trailer_SIZEOF)

/* Total heap size in chunk units */
#define _Z_HEAP_SZ(nb, ab) \
	((_Z_HEAP_C0(nb) + _Z_HEAP_AC(ab)) / ___z_heap_chunk_unit_SIZEOF)

/* Bucket count from heap size in chunk units (mirrors bucket_idx() + 1) */
#define _Z_HEAP_NB(sz) \
	(32 - __builtin_clz((unsigned int)((sz) - \
	 ___z_heap_min_chunk_SIZEOF + 1)))

/* 3-round convergent iteration starting from 1 bucket */
#define _Z_HEAP_NB1(ab) _Z_HEAP_NB(_Z_HEAP_SZ(1, ab))
#define _Z_HEAP_NB2(ab) _Z_HEAP_NB(_Z_HEAP_SZ(_Z_HEAP_NB1(ab), ab))
#define _Z_HEAP_NB3(ab) _Z_HEAP_NB(_Z_HEAP_SZ(_Z_HEAP_NB2(ab), ab))

/**
 * @brief Minimum heap size required for allocating a given size
 *
 * Heaps store metadata at the start of the provided array, resulting in a
 * heap declaration of N bytes having an actual allocation capacity of less
 * than N bytes.  This macro returns the exact heap buffer size needed to
 * satisfy a single allocation of @a alloc_bytes bytes.
 * A chunk aligned (8 byte) memory buffer is assumed.
 *
 * @param alloc_bytes Size of a desired allocation
 *
 * @return Size of the heap required to allocate @a alloc_bytes
 */
#define Z_HEAP_MIN_SIZE_FOR(alloc_bytes) \
	(_Z_HEAP_C0(_Z_HEAP_NB3(alloc_bytes)) + \
	 _Z_HEAP_AC(alloc_bytes) + ___z_heap_ftr_SIZEOF)

#define Z_HEAP_MIN_SIZE Z_HEAP_MIN_SIZE_FOR(1)

/**
 * @brief Define a static k_heap in the specified linker section
 *
 * This macro defines and initializes a static memory region and
 * k_heap of the requested size in the specified linker section.
 * After kernel start, &name can be used as if k_heap_init() had
 * been called.
 *
 * Note that this macro enforces a minimum size on the memory region
 * to accommodate metadata requirements.  Very small heaps will be
 * padded to fit.
 *
 * @param name Symbol name for the struct k_heap object
 * @param bytes Size of memory region, in bytes
 * @param in_section Section attribute specifier such as Z_GENERIC_SECTION.
 */
#define Z_HEAP_DEFINE_IN_SECT(name, bytes, in_section)		\
	char in_section						\
	     __aligned(8) /* CHUNK_UNIT */			\
	     kheap_##name[MAX(bytes, Z_HEAP_MIN_SIZE)];		\
	STRUCT_SECTION_ITERABLE(k_heap, name) = {		\
		.heap = {					\
			.init_mem = kheap_##name,		\
			.init_bytes = MAX(bytes, Z_HEAP_MIN_SIZE), \
		 },						\
	}

/**
 * @brief Define a static k_heap in the specified linker section in a private (static) scope.
 *
 * Same as Z_HEAP_DEFINE_IN_SECT(), but both the memory region and the k_heap object have
 * internal linkage.
 *
 * @param name Symbol name for the struct k_heap object
 * @param bytes Size of memory region, in bytes
 * @param in_section Section attribute specifier such as Z_GENERIC_SECTION.
 */
#define Z_HEAP_DEFINE_IN_SECT_STATIC(name, bytes, in_section)	\
	static char in_section					\
	     __aligned(8) /* CHUNK_UNIT */			\
	     kheap_##name[MAX(bytes, Z_HEAP_MIN_SIZE)];		\
	static STRUCT_SECTION_ITERABLE(k_heap, name) = {	\
		.heap = {					\
			.init_mem = kheap_##name,		\
			.init_bytes = MAX(bytes, Z_HEAP_MIN_SIZE), \
		 },						\
	}

/**
 * @brief Define a static k_heap
 *
 * This macro defines and initializes a static memory region and
 * k_heap of the requested size.  After kernel start, &name can be
 * used as if k_heap_init() had been called.
 *
 * Note that this macro enforces a minimum size on the memory region
 * to accommodate metadata requirements.  Very small heaps will be
 * padded to fit.
 *
 * @param name Symbol name for the struct k_heap object
 * @param bytes Size of memory region, in bytes
 */
#define K_HEAP_DEFINE(name, bytes)				\
	Z_HEAP_DEFINE_IN_SECT(name, bytes,			\
			      __noinit_named(kheap_buf_##name))

/**
 * @brief Define a static k_heap in a private (static) scope.
 *
 * This macro defines and initializes a static memory region and
 * k_heap of the requested size. Both have internal linkage, so the
 * heap is only visible in the translation unit that defines it.
 * After kernel start, &name can be used as if k_heap_init() had been
 * called.
 *
 * Note that this macro enforces a minimum size on the memory region
 * to accommodate metadata requirements.  Very small heaps will be
 * padded to fit.
 *
 * @param name Symbol name for the struct k_heap object
 * @param bytes Size of memory region, in bytes
 */
#define K_HEAP_DEFINE_STATIC(name, bytes)			\
	Z_HEAP_DEFINE_IN_SECT_STATIC(name, bytes,		\
				     __noinit_named(kheap_buf_##name))

/**
 * @brief Define a static k_heap in uncached memory
 *
 * This macro defines and initializes a static memory region and
 * k_heap of the requested size in uncached memory.  After kernel
 * start, &name can be used as if k_heap_init() had been called.
 *
 * Note that this macro enforces a minimum size on the memory region
 * to accommodate metadata requirements.  Very small heaps will be
 * padded to fit.
 *
 * @param name Symbol name for the struct k_heap object
 * @param bytes Size of memory region, in bytes
 */
#define K_HEAP_DEFINE_NOCACHE(name, bytes)			\
	Z_HEAP_DEFINE_IN_SECT(name, bytes, __nocache)

/** @brief Get the array of statically defined heaps
 *
 * Returns the pointer to the start of the static heap array.
 * Static heaps are those declared through one of the `K_HEAP_DEFINE`
 * macros.
 *
 * @param heap Pointer to location where heap array address is written
 * @return Number of static heaps
 */
int k_heap_array_get(struct k_heap **heap);

/**
 * @}
 */

/**
 * @defgroup heap_apis Heap APIs
 * @brief Memory allocation from the Heap
 * @ingroup kernel_apis
 * @{
 */

/**
 * @brief Allocate memory from the heap with a specified alignment.
 *
 * This routine provides semantics similar to aligned_alloc(); memory is
 * allocated from the heap with a specified alignment. However, one minor
 * difference is that k_aligned_alloc() accepts any non-zero @p size,
 * whereas aligned_alloc() only accepts a @p size that is an integral
 * multiple of @p align.
 *
 * Above, aligned_alloc() refers to:
 * C11 standard (ISO/IEC 9899:2011): 7.22.3.1
 * The aligned_alloc function (p: 347-348)
 *
 * @param align Alignment of memory requested (in bytes).
 * @param size Amount of memory requested (in bytes).
 *
 * @return Address of the allocated memory if successful; otherwise NULL.
 */
void *k_aligned_alloc(size_t align, size_t size);

/**
 * @brief Allocate memory from the heap.
 *
 * This routine provides traditional malloc() semantics. Memory is
 * allocated from the heap memory pool.
 * Allocated memory is aligned on a multiple of pointer sizes.
 *
 * @param size Amount of memory requested (in bytes).
 *
 * @return Address of the allocated memory if successful; otherwise NULL.
 */
void *k_malloc(size_t size);

/**
 * @brief Free memory allocated from heap.
 *
 * This routine provides traditional free() semantics. The memory being
 * returned must have been allocated from the heap memory pool.
 *
 * If @a ptr is NULL, no operation is performed.
 *
 * @param ptr Pointer to previously allocated memory.
 */
void k_free(void *ptr);

/**
 * @brief Allocate memory from heap, array style
 *
 * This routine provides traditional calloc() semantics. Memory is
 * allocated from the heap memory pool and zeroed.
 *
 * @param nmemb Number of elements in the requested array
 * @param size Size of each array element (in bytes).
 *
 * @return Address of the allocated memory if successful; otherwise NULL.
 */
void *k_calloc(size_t nmemb, size_t size);

/** @brief Expand the size of an existing allocation
 *
 * Returns a pointer to a new memory region with the same contents,
 * but a different allocated size.  If the new allocation can be
 * expanded in place, the pointer returned will be identical.
 * Otherwise the data will be copies to a new block and the old one
 * will be freed as per sys_heap_free().  If the specified size is
 * smaller than the original, the block will be truncated in place and
 * the remaining memory returned to the heap.  If the allocation of a
 * new block fails, then NULL will be returned and the old block will
 * not be freed or modified.
 *
 * @param ptr Original pointer returned from a previous allocation
 * @param size Amount of memory requested (in bytes).
 *
 * @return Pointer to memory the caller can now use, or NULL.
 */
void *k_realloc(void *ptr, size_t size);

/** @} */

/* polling API - PRIVATE */

#ifdef CONFIG_POLL
#define _INIT_OBJ_POLL_EVENT(obj) do { (obj)->poll_event = NULL; } while (false)
#else
#define _INIT_OBJ_POLL_EVENT(obj) do { } while (false)
#endif

/* private - types bit positions */
enum _poll_types_bits {
	/* can be used to ignore an event */
	_POLL_TYPE_IGNORE,

	/* to be signaled by k_poll_signal_raise() */
	_POLL_TYPE_SIGNAL,

	/* semaphore availability */
	_POLL_TYPE_SEM_AVAILABLE,

	/* queue/FIFO/LIFO data availability */
	_POLL_TYPE_DATA_AVAILABLE,

	/* msgq data availability */
	_POLL_TYPE_MSGQ_DATA_AVAILABLE,

	/* pipe data availability */
	_POLL_TYPE_PIPE_DATA_AVAILABLE,

	_POLL_NUM_TYPES
};

#define Z_POLL_TYPE_BIT(type) (1U << ((type) - 1U))

/* private - states bit positions */
enum _poll_states_bits {
	/* default state when creating event */
	_POLL_STATE_NOT_READY,

	/* signaled by k_poll_signal_raise() */
	_POLL_STATE_SIGNALED,

	/* semaphore is available */
	_POLL_STATE_SEM_AVAILABLE,

	/* data is available to read on queue/FIFO/LIFO */
	_POLL_STATE_DATA_AVAILABLE,

	/* queue/FIFO/LIFO wait was cancelled */
	_POLL_STATE_CANCELLED,

	/* data is available to read on a message queue */
	_POLL_STATE_MSGQ_DATA_AVAILABLE,

	/* data is available to read from a pipe */
	_POLL_STATE_PIPE_DATA_AVAILABLE,

	_POLL_NUM_STATES
};

#define Z_POLL_STATE_BIT(state) (1U << ((state) - 1U))

#define _POLL_EVENT_NUM_UNUSED_BITS \
	(32 - (0 \
	       + 8 /* tag */ \
	       + _POLL_NUM_TYPES \
	       + _POLL_NUM_STATES \
	       + 1 /* modes */ \
	      ))

/* end of polling API - PRIVATE */


/**
 * @defgroup poll_apis Async polling APIs
 * @brief An API to wait concurrently for any one of multiple conditions to be
 *        fulfilled
 * @ingroup kernel_apis
 * @{
 */

/* Public polling API */

/**
 * @name Poll event types
 * Values for the k_poll_event.type bitfield.
 * @{
 */

/** Event is ignored by k_poll(). */
#define K_POLL_TYPE_IGNORE 0
/** Poll for a raised poll signal. */
#define K_POLL_TYPE_SIGNAL Z_POLL_TYPE_BIT(_POLL_TYPE_SIGNAL)
/** Poll for a semaphore becoming available. */
#define K_POLL_TYPE_SEM_AVAILABLE Z_POLL_TYPE_BIT(_POLL_TYPE_SEM_AVAILABLE)
/** Poll for data becoming available in a queue. */
#define K_POLL_TYPE_DATA_AVAILABLE Z_POLL_TYPE_BIT(_POLL_TYPE_DATA_AVAILABLE)
/** Poll for data becoming available in a FIFO. */
#define K_POLL_TYPE_FIFO_DATA_AVAILABLE K_POLL_TYPE_DATA_AVAILABLE
/** Poll for data becoming available in a LIFO. */
#define K_POLL_TYPE_LIFO_DATA_AVAILABLE K_POLL_TYPE_DATA_AVAILABLE
/** Poll for data becoming available in a message queue. */
#define K_POLL_TYPE_MSGQ_DATA_AVAILABLE Z_POLL_TYPE_BIT(_POLL_TYPE_MSGQ_DATA_AVAILABLE)
/** Poll for data becoming available in a pipe. */
#define K_POLL_TYPE_PIPE_DATA_AVAILABLE Z_POLL_TYPE_BIT(_POLL_TYPE_PIPE_DATA_AVAILABLE)

/** @} */

/** @brief Modes of operation of a poll event. */
enum k_poll_modes {
	/** Polling thread is notified of object availability, but does not
	 * take ownership of the object.
	 */
	K_POLL_MODE_NOTIFY_ONLY = 0,

	K_POLL_NUM_MODES /**< Number of poll modes. */
};

/**
 * @name Poll event states
 * Values for the k_poll_event.state bitfield.
 * @{
 */

/** Condition being polled for has not occurred yet. */
#define K_POLL_STATE_NOT_READY 0
/** Poll signal was raised. */
#define K_POLL_STATE_SIGNALED Z_POLL_STATE_BIT(_POLL_STATE_SIGNALED)
/** Semaphore became available. */
#define K_POLL_STATE_SEM_AVAILABLE Z_POLL_STATE_BIT(_POLL_STATE_SEM_AVAILABLE)
/** Data became available in a queue. */
#define K_POLL_STATE_DATA_AVAILABLE Z_POLL_STATE_BIT(_POLL_STATE_DATA_AVAILABLE)
/** Data became available in a FIFO. */
#define K_POLL_STATE_FIFO_DATA_AVAILABLE K_POLL_STATE_DATA_AVAILABLE
/** Data became available in a LIFO. */
#define K_POLL_STATE_LIFO_DATA_AVAILABLE K_POLL_STATE_DATA_AVAILABLE
/** Data became available in a message queue. */
#define K_POLL_STATE_MSGQ_DATA_AVAILABLE Z_POLL_STATE_BIT(_POLL_STATE_MSGQ_DATA_AVAILABLE)
/** Data became available in a pipe. */
#define K_POLL_STATE_PIPE_DATA_AVAILABLE Z_POLL_STATE_BIT(_POLL_STATE_PIPE_DATA_AVAILABLE)
/** Wait on the polled object was cancelled, e.g. by k_queue_cancel_wait(). */
#define K_POLL_STATE_CANCELLED Z_POLL_STATE_BIT(_POLL_STATE_CANCELLED)

/** @} */

/**
 * @brief Poll signal object
 *
 * A poll signal is a kernel object that can be raised from threads or ISRs
 * with k_poll_signal_raise(), and polled on with k_poll() using
 * @ref K_POLL_TYPE_SIGNAL.
 */
struct k_poll_signal {
/**
 * @cond INTERNAL_HIDDEN
 */
	/** PRIVATE - DO NOT TOUCH */
	sys_dlist_t poll_events;
/**
 * INTERNAL_HIDDEN @endcond
 */

	/**
	 * 1 if the event has been signaled, 0 otherwise. Stays set to 1 until
	 * user resets it to 0.
	 */
	unsigned int signaled;

	/** custom result value passed to k_poll_signal_raise() if needed */
	int result;
};

/**
 * @brief Statically initialize a poll signal.
 *
 * @param obj Name of the struct k_poll_signal instance being initialized.
 */
#define K_POLL_SIGNAL_INITIALIZER(obj) \
	{ \
	.poll_events = SYS_DLIST_STATIC_INIT(&obj.poll_events), \
	.signaled = 0, \
	.result = 0, \
	}
/**
 * @brief Poll Event
 *
 */
struct k_poll_event {
/**
 * @cond INTERNAL_HIDDEN
 */
	/** PRIVATE - DO NOT TOUCH */
	sys_dnode_t _node;

	/** PRIVATE - DO NOT TOUCH */
	struct z_poller *poller;
/**
 * INTERNAL_HIDDEN @endcond
 */

	/** optional user-specified tag, opaque, untouched by the API */
	uint32_t tag:8;

	/** bitfield of event types (bitwise-ORed K_POLL_TYPE_xxx values) */
	uint32_t type:_POLL_NUM_TYPES;

	/** bitfield of event states (bitwise-ORed K_POLL_STATE_xxx values) */
	uint32_t state:_POLL_NUM_STATES;

	/** mode of operation, from enum k_poll_modes */
	uint32_t mode:1;

	/** unused bits in 32-bit word */
	uint32_t unused:_POLL_EVENT_NUM_UNUSED_BITS;

	/** per-type data */
	union {
		/* The _typed_* aliases below are used by the K_POLL_EVENT_*INITIALIZER() macros to
		 * ensure type safety of polled objects.
		 */
		/** Generic object pointer. */
		void *obj, *_typed_K_POLL_TYPE_IGNORE;
		/** Poll signal being polled. */
		struct k_poll_signal *signal, *_typed_K_POLL_TYPE_SIGNAL;
		/** Semaphore being polled. */
		struct k_sem *sem, *_typed_K_POLL_TYPE_SEM_AVAILABLE;
		/** FIFO being polled. */
		struct k_fifo *fifo, *_typed_K_POLL_TYPE_FIFO_DATA_AVAILABLE;
		/** LIFO being polled. */
		struct k_lifo *lifo, *_typed_K_POLL_TYPE_LIFO_DATA_AVAILABLE;
		/** Queue being polled. */
		struct k_queue *queue, *_typed_K_POLL_TYPE_DATA_AVAILABLE;
		/** Message queue being polled. */
		struct k_msgq *msgq, *_typed_K_POLL_TYPE_MSGQ_DATA_AVAILABLE;
		/** Pipe being polled. */
		struct k_pipe *pipe, *_typed_K_POLL_TYPE_PIPE_DATA_AVAILABLE;
	};
};

/**
 * @brief Statically initialize a poll event.
 *
 * @param _event_type Type of the event; one of the K_POLL_TYPE_xxx values.
 * @param _event_mode Mode of operation; one of the enum k_poll_modes values.
 * @param _event_obj Address of the kernel object or poll signal being polled,
 *                   matching the event type.
 */
#define K_POLL_EVENT_INITIALIZER(_event_type, _event_mode, _event_obj) \
	{ \
	.poller = NULL, \
	.type = _event_type, \
	.state = K_POLL_STATE_NOT_READY, \
	.mode = _event_mode, \
	.unused = 0, \
	{ \
		._typed_##_event_type = _event_obj, \
	}, \
	}

/**
 * @brief Statically initialize a poll event, with a user tag.
 *
 * @param _event_type Type of the event; one of the K_POLL_TYPE_xxx values.
 * @param _event_mode Mode of operation; one of the enum k_poll_modes values.
 * @param _event_obj Address of the kernel object or poll signal being polled,
 *                   matching the event type.
 * @param event_tag Opaque user-specified tag.
 */
#define K_POLL_EVENT_STATIC_INITIALIZER(_event_type, _event_mode, _event_obj, \
					event_tag) \
	{ \
	.tag = event_tag, \
	.type = _event_type, \
	.state = K_POLL_STATE_NOT_READY, \
	.mode = _event_mode, \
	.unused = 0, \
	{ \
		._typed_##_event_type = _event_obj, \
	}, \
	}

/**
 * @brief Initialize one struct k_poll_event instance
 *
 * After this routine is called on a poll event, the event it ready to be
 * placed in an event array to be passed to k_poll().
 *
 * @param event The event to initialize.
 * @param type A bitfield of the types of event, from the K_POLL_TYPE_xxx
 *             values. Only values that apply to the same object being polled
 *             can be used together. Choosing K_POLL_TYPE_IGNORE disables the
 *             event.
 * @param mode Future. Use K_POLL_MODE_NOTIFY_ONLY.
 * @param obj Kernel object or poll signal.
 */

void k_poll_event_init(struct k_poll_event *event, uint32_t type,
			      int mode, void *obj);

/**
 * @brief Wait for one or many of multiple poll events to occur
 *
 * This routine allows a thread to wait concurrently for one or many of
 * multiple poll events to have occurred. Such events can be a kernel object
 * being available, like a semaphore, or a poll signal event.
 *
 * When an event notifies that a kernel object is available, the kernel object
 * is not "given" to the thread calling k_poll(): it merely signals the fact
 * that the object was available when the k_poll() call was in effect. Also,
 * all threads trying to acquire an object the regular way, i.e. by pending on
 * the object, have precedence over the thread polling on the object. This
 * means that the polling thread will never get the poll event on an object
 * until the object becomes available and its pend queue is empty. For this
 * reason, the k_poll() call is more effective when the objects being polled
 * only have one thread, the polling thread, trying to acquire them.
 *
 * When k_poll() returns 0, the caller should loop on all the events that were
 * passed to k_poll() and check the state field for the values that were
 * expected and take the associated actions.
 *
 * Before being reused for another call to k_poll(), the user has to reset the
 * state field to K_POLL_STATE_NOT_READY.
 *
 * When called from user mode, a temporary memory allocation is required from
 * the caller's resource pool.
 *
 * @param events An array of events to be polled for.
 * @param num_events The number of events in the array.
 * @param timeout Waiting period for an event to be ready,
 *                or one of the special values K_NO_WAIT and K_FOREVER.
 *
 * @retval 0 One or more events are ready.
 * @retval -EAGAIN Waiting period timed out.
 * @retval -EINTR Polling has been interrupted, e.g. with
 *         k_queue_cancel_wait(). All output events are still set and valid,
 *         cancelled event(s) will be set to K_POLL_STATE_CANCELLED. In other
 *         words, -EINTR status means that at least one of output events is
 *         K_POLL_STATE_CANCELLED.
 * @retval -ENOMEM Thread resource pool insufficient memory (user mode only)
 * @retval -EINVAL Bad parameters (user mode only)
 */

__syscall int k_poll(struct k_poll_event *events, int num_events,
		     k_timeout_t timeout);

/**
 * @brief Initialize a poll signal object.
 *
 * Ready a poll signal object to be signaled via k_poll_signal_raise().
 *
 * @param sig A poll signal.
 */

__syscall void k_poll_signal_init(struct k_poll_signal *sig);

/**
 * @brief Reset a poll signal object's state to unsignaled.
 *
 * @param sig A poll signal object
 */
__syscall void k_poll_signal_reset(struct k_poll_signal *sig);

/**
 * @brief Fetch the signaled state and result value of a poll signal
 *
 * @param sig A poll signal object
 * @param signaled An integer buffer which will be written nonzero if the
 *		   object was signaled
 * @param result An integer destination buffer which will be written with the
 *		   result value if the object was signaled, or an undefined
 *		   value if it was not.
 */
__syscall void k_poll_signal_check(struct k_poll_signal *sig,
				   unsigned int *signaled, int *result);

/**
 * @brief Signal a poll signal object.
 *
 * This routine makes ready a poll signal, which is basically a poll event of
 * type K_POLL_TYPE_SIGNAL. If a thread was polling on that event, it will be
 * made ready to run. A @a result value can be specified.
 *
 * The poll signal contains a 'signaled' field that, when set by
 * k_poll_signal_raise(), stays set until the user sets it back to 0 with
 * k_poll_signal_reset(). It thus has to be reset by the user before being
 * passed again to k_poll() or k_poll() will consider it being signaled, and
 * will return immediately.
 *
 * @note The result is stored and the 'signaled' field is set even when the
 * polling thread's timeout is already expiring and the poll is therefore not
 * notified directly.  The next k_poll() will detect the missed raise.
 *
 * @param sig A poll signal.
 * @param result The value to store in the result field of the signal.
 *
 * @retval 0 The signal was delivered successfully.
 */

__syscall int k_poll_signal_raise(struct k_poll_signal *sig, int result);

/** @} */

/**
 * @defgroup cpu_idle_apis CPU Idling APIs
 * @ingroup kernel_apis
 * @{
 */
/**
 * @brief Make the CPU idle.
 *
 * This function makes the CPU idle until an event wakes it up.
 *
 * In a regular system, the idle thread should be the only thread responsible
 * for making the CPU idle and triggering any type of power management.
 * However, in some more constrained systems, such as a single-threaded system,
 * the only thread would be responsible for this if needed.
 *
 * @note In some architectures, before returning, the function unmasks interrupts
 * unconditionally.
 */
static inline void k_cpu_idle(void)
{
	arch_cpu_idle();
}

/**
 * @brief Make the CPU idle in an atomic fashion.
 *
 * Similar to k_cpu_idle(), but must be called with interrupts locked.
 *
 * Enabling interrupts and entering a low-power mode will be atomic,
 * i.e. there will be no period of time where interrupts are enabled before
 * the processor enters a low-power mode.
 *
 * After waking up from the low-power mode, the interrupt lockout state will
 * be restored as if by irq_unlock(key).
 *
 * @param key Interrupt locking key obtained from irq_lock().
 */
static inline void k_cpu_atomic_idle(unsigned int key)
{
	arch_cpu_atomic_idle(key);
}

/**
 * @}
 */

/**
 * @cond INTERNAL_HIDDEN
 * @internal
 */
#ifdef ARCH_EXCEPT
/* This architecture has direct support for triggering a CPU exception */
#define z_except_reason(reason)	ARCH_EXCEPT(reason)
#else

#if defined(CONFIG_PRINTK) && !defined(CONFIG_ASSERT_NO_FILE_INFO)
#define __EXCEPT_LOC() printk("@ %s:%d\n", __FILE__, __LINE__)
#else
#define __EXCEPT_LOC()
#endif /* CONFIG_PRINTK */

/* NOTE: This is the implementation for arches that do not implement
 * ARCH_EXCEPT() to generate a real CPU exception.
 *
 * We won't have a real exception frame to determine the PC value when
 * the oops occurred, so print file and line number before we jump into
 * the fatal error handler.
 */
#define z_except_reason(reason) do { \
		__EXCEPT_LOC();              \
		z_fatal_error(reason, NULL); \
	} while (false)

#endif /* _ARCH__EXCEPT */
/**
 * INTERNAL_HIDDEN @endcond
 */

/**
 * @brief Fatally terminate a thread
 *
 * This should be called when a thread has encountered an unrecoverable
 * runtime condition and needs to terminate. What this ultimately
 * means is determined by the _fatal_error_handler() implementation, which
 * will be called with reason code K_ERR_KERNEL_OOPS.
 *
 * If this is called from ISR context, the default system fatal error handler
 * will treat it as an unrecoverable system error, just like k_panic().
 */
#define k_oops()	z_except_reason(K_ERR_KERNEL_OOPS)

/**
 * @brief Fatally terminate the system
 *
 * This should be called when the Zephyr kernel has encountered an
 * unrecoverable runtime condition and needs to terminate. What this ultimately
 * means is determined by the _fatal_error_handler() implementation, which
 * will be called with reason code K_ERR_KERNEL_PANIC.
 */
#define k_panic()	z_except_reason(K_ERR_KERNEL_PANIC)

/**
 * @cond INTERNAL_HIDDEN
 */
/*
 * private APIs that are utilized by one or more public APIs
 */

/**
 * @internal
 */
void z_timer_expiration_handler(struct _timeout *timeout);
/**
 * INTERNAL_HIDDEN @endcond
 */

#ifdef CONFIG_PRINTK
/**
 * @brief Emit a character buffer to the console device
 *
 * @param c String of characters to print
 * @param n The length of the string
 *
 */
__syscall void k_str_out(char *c, size_t n);
#endif

/**
 * @defgroup float_apis Floating Point APIs
 * @ingroup kernel_apis
 * @{
 */

/**
 * @brief Disable preservation of floating point context information.
 *
 * This routine informs the kernel that the specified thread
 * will no longer be using the floating point registers.
 *
 * @warning
 * Some architectures apply restrictions on how the disabling of floating
 * point preservation may be requested, see arch_float_disable.
 *
 * @warning
 * This routine should only be used to disable floating point support for
 * a thread that currently has such support enabled.
 *
 * @param thread ID of thread.
 *
 * @retval 0        On success.
 * @retval -ENOTSUP If the floating point disabling is not implemented.
 * @retval -EINVAL  If the floating point disabling could not be performed.
 */
__syscall int k_float_disable(struct k_thread *thread);

/**
 * @brief Enable preservation of floating point context information.
 *
 * This routine informs the kernel that the specified thread
 * will use the floating point registers.

 * Invoking this routine initializes the thread's floating point context info
 * to that of an FPU that has been reset. The next time the thread is scheduled
 * by z_swap() it will either inherit an FPU that is guaranteed to be in a
 * "sane" state (if the most recent user of the FPU was cooperatively swapped
 * out) or the thread's own floating point context will be loaded (if the most
 * recent user of the FPU was preempted, or if this thread is the first user
 * of the FPU). Thereafter, the kernel will protect the thread's FP context
 * so that it is not altered during a preemptive context switch.
 *
 * The @a options parameter indicates which floating point register sets will
 * be used by the specified thread.
 *
 * For x86 options:
 *
 * - K_FP_REGS  indicates x87 FPU and MMX registers only
 * - K_SSE_REGS indicates SSE registers (and also x87 FPU and MMX registers)
 *
 * @warning
 * Some architectures apply restrictions on how the enabling of floating
 * point preservation may be requested, see arch_float_enable.
 *
 * @warning
 * This routine should only be used to enable floating point support for
 * a thread that does not currently have such support enabled.
 *
 * @param thread  ID of thread.
 * @param options architecture dependent options
 *
 * @retval 0        On success.
 * @retval -ENOTSUP If the floating point enabling is not implemented.
 * @retval -EINVAL  If the floating point enabling could not be performed.
 */
__syscall int k_float_enable(struct k_thread *thread, unsigned int options);

/**
 * @}
 */

/**
 * @brief Get the runtime statistics of a thread
 *
 * @param thread ID of thread.
 * @param stats Pointer to struct to copy statistics into.
 * @return -EINVAL if null pointers, otherwise 0
 */
int k_thread_runtime_stats_get(k_tid_t thread,
			       k_thread_runtime_stats_t *stats);

/**
 * @brief Get the runtime statistics of all threads
 *
 * @param stats Pointer to struct to copy statistics into.
 * @return -EINVAL if null pointers, otherwise 0
 */
int k_thread_runtime_stats_all_get(k_thread_runtime_stats_t *stats);

/**
 * @brief Get the runtime statistics of all threads on specified cpu
 *
 * @param cpu The cpu number
 * @param stats Pointer to struct to copy statistics into.
 * @return -EINVAL if null pointers or invalid cpu, otherwise 0
 */
int k_thread_runtime_stats_cpu_get(int cpu, k_thread_runtime_stats_t *stats);

/**
 * @brief Enable gathering of runtime statistics for specified thread
 *
 * This routine enables the gathering of runtime statistics for the specified
 * thread.
 *
 * @param thread ID of thread
 * @return -EINVAL if invalid thread ID, otherwise 0
 */
int k_thread_runtime_stats_enable(k_tid_t thread);

/**
 * @brief Disable gathering of runtime statistics for specified thread
 *
 * This routine disables the gathering of runtime statistics for the specified
 * thread.
 *
 * @param thread ID of thread
 * @return -EINVAL if invalid thread ID, otherwise 0
 */
int k_thread_runtime_stats_disable(k_tid_t thread);

/**
 * @brief Check if runtime statistics gathering is enabled for a thread
 *
 * This routine checks whether the specified thread has enabled runtime statistics.
 *
 * @param thread ID of thread
 * @return true if usage statistics are enabled for the given thread, otherwise false
 */
bool k_thread_runtime_stats_is_enabled(k_tid_t thread);

/**
 * @brief Enable gathering of system runtime statistics
 *
 * This routine enables the gathering of system runtime statistics. Note that
 * it does not affect the gathering of similar statistics for individual
 * threads.
 */
void k_sys_runtime_stats_enable(void);

/**
 * @brief Disable gathering of system runtime statistics
 *
 * This routine disables the gathering of system runtime statistics. Note that
 * it does not affect the gathering of similar statistics for individual
 * threads.
 */
void k_sys_runtime_stats_disable(void);

#if defined(CONFIG_SIGNAL) || defined(__DOXYGEN__)

/**
 * @addtogroup k_sig_apis
 * @{
 */

/**
 * @brief Examine or change the signal action for the calling thread.
 *
 * @param sig the signal for which the action should be examined or changed.
 * @param act the new action for the signal (may be NULL).
 * @param oact the old action for the signal (may be NULL).
 *
 * @retval 0 on success.
 * @return -EINVAL if @a sig is invalid.
 */
__syscall int k_sig_action(int sig, const struct k_sig_action *act, struct k_sig_action *oact);

/**
 * @brief Add the signal @a sig to the signal set @a set.
 *
 * @param set the set to which @a sig should be added.
 * @param sig the signal which should be added to @a set.
 *
 * @retval 0 on success.
 * @return -EINVAL if @a sig is invalid.
 */
int k_sig_addset(struct k_sig_set *set, int sig);

/**
 * @brief Remove the signal @a sig from signal set @a set.
 *
 * @param set the set from which @a sig should be removed.
 * @param sig the signal which should be removed from @a set.
 *
 * @retval 0 on success.
 * @return -EINVAL if @a sig is invalid.
 */
int k_sig_delset(struct k_sig_set *set, int sig);

/**
 * @brief Check if signal @a sig is part of signal set @a set.
 *
 * @param set the set to check.
 * @param sig the signal which should be checked.
 *
 * @retval 0 if @a sig is not part of @a set.
 * @retval 1 if @a sig is part of @a set.
 * @return -EINVAL if @a sig is invalid.
 */
int k_sig_ismember(const struct k_sig_set *set, int sig);

/**
 * @brief Initialize a signal set with the set of all signals.
 *
 * @param set signal set to initialize.
 *
 * @retval 0 on success.
 * @return -EINVAL if @a set is invalid.
 */
int k_sig_fillset(struct k_sig_set *set);

/**
 * @brief Initialize a signal set as empty.
 *
 * @param set signal set to initialize.
 *
 * @retval 0 on success.
 * @return -EINVAL if @a set is invalid.
 */
int k_sig_emptyset(struct k_sig_set *set);

/**
 * @brief Test if a signal set is empty.
 *
 * @param set signal set to test.
 *
 * @return true when @p set is empty, otherwise false. on success.
 */
static inline bool k_sig_setisempty(const struct k_sig_set *set)
{
	ARRAY_FOR_EACH(set->sig, i) {
		if (set->sig[i] == 0) {
			continue;
		}

		return false;
	}

	return true;
}

/**
 * @brief Manipulate the signal mask of the calling thread.
 *
 * The parameter @a how may be specified as @ref K_SIG_BLOCK, @ref K_SIG_UNBLOCK, or
 * @ref K_SIG_SETMASK. If @a how is @ref K_SIG_BLOCK, then the signals in @a set are added to the
 * signal mask of the calling thread. If @a how is @ref K_SIG_UNBLOCK, then the signals in @a set
 * are removed from the signal mask of the calling thread. If @a how is @ref K_SIG_SETMASK, then
 * the signals in @a set replace the current signal mask of the calling thread.
 *
 * @param how how to manipulate the set
 * @param set the set to manipulate
 * @param[out] oset the resulting set
 * @retval 0 on success
 * @retval -EINVAL for invalid values of @a how
 */
__syscall int k_sig_mask(int how, const struct k_sig_set *set, struct k_sig_set *oset);

/**
 * @brief Abandon the signal handler in progress
 *
 * Signal handlers run one at a time: the kernel keeps the interrupted context of the handler in
 * progress and delivers no further signal to the thread until that handler returns. A handler
 * that leaves by a non-local jump instead of returning calls this to end its delivery, so that
 * later signals are delivered. When @a mask is not NULL it also becomes the calling thread's
 * signal mask, as ``siglongjmp()`` requires; otherwise the mask is left as it is.
 *
 * @param mask the signal mask to install, or NULL to leave the mask alone
 * @retval 0 on success
 */
__syscall int k_sig_abandon(const struct k_sig_set *mask);

/**
 * @brief Get the set of pending signals for the calling thread.
 *
 * @param[out] set the set of pending signals for the calling thread.
 * @retval 0 on success
 * @retval -EINVAL for invalid values of @a set
 * @retval -EFAULT if called from ISR context
 */
__syscall int k_sig_pending(struct k_sig_set *set);

/**
 * @brief Get the number of signals delivered to the calling thread.
 *
 * The count includes every signal whose action was to invoke a handler in the calling thread,
 * over the lifetime of the thread. Signals that were ignored or discarded are not counted.
 *
 * Sampling the count before and after a blocking operation reveals whether a signal handler ran
 * in the interim, without any additional bookkeeping shared between the handler and the waiter.
 *
 * @return the number of signals delivered to the calling thread.
 */
__syscall unsigned long k_sig_delivered(void);

/**
 * @brief Arm or disarm the alarm signal.
 *
 * Arms a single system-wide alarm that queues @ref K_SIG_ALRM to the calling thread after
 * @a timeout has elapsed. A previously armed alarm is cancelled, whether it targeted the
 * calling thread or another. Passing @ref K_FOREVER disarms without re-arming.
 *
 * @param timeout time until the alarm signal is generated, or @ref K_FOREVER to disarm.
 * @return the number of ticks that remained on the previously armed alarm, or 0 if none.
 */
__syscall k_ticks_t k_sig_alarm(k_timeout_t timeout);

/**
 * @brief Wait for any signal in @a set for a maximum duration specified by @a timeout.
 *
 * Wait for any signal in @a set to be delivered to the calling thread.
 *
 * If the @a timeout parameter is specified as @ref K_NO_WAIT, this call does not block. If it is
 * specified as @ref K_FOREVER, this call blocks indefinitely. At this time, absolute
 * timeouts are not supported and are treated as invalid.
 *
 * If a signal is received and the @a info parameter is non-NULL, then it will be populated with
 * additional information about the received signal.
 *
 * @param set set of signals to wait for.
 * @param[out] info pointer to a location in which to store signal-related information. May be
 * `NULL`.
 * @param timeout maximum time to wait for a signal in @a set to be delivered.
 *
 * @retval >0 the number of the accepted signal.
 * @retval -EINVAL if an invalid argument was provided.
 * @retval -EAGAIN if no signal in @a set was received within the specified @a timeout.
 * @retval -EINTR if a caught signal outside @a set interrupted the wait. After a handler
 *         installed with @ref K_SIG_SA_RESTART the wait goes on to its original timeout instead,
 *         unless @kconfig{CONFIG_SIGNAL_TIMEDWAIT_RESTART} is disabled or @a set is empty.
 */
__syscall int k_sig_timedwait(const struct k_sig_set *set, struct k_sig_info *info,
			      k_timeout_t timeout);

/**
 * @}
 */

#endif /* CONFIG_SIGNAL */

#if defined(CONFIG_PROCESS) || defined(CONFIG_SIGNAL) || defined(__DOXYGEN__)
/**
 * @brief Queue a signal
 *
 * Queues kernel signal @a signo, carrying @a value, for the target that @a pid names at
 * @a scope.
 *
 * At @ref K_SIG_SCOPE_THREAD the signal is directed at the thread @a pid names and pends on
 * that thread while it has the signal blocked.
 *
 * At @ref K_SIG_SCOPE_PROCESS @a pid names a process (thread group) and the signal is
 * delivered to one member thread that has it unblocked, the caller first when it is one;
 * when every member blocks it, the signal pends at process scope for the first member to
 * unblock or wait for it. A process handle is resolved by identity: a zombie exists until it
 * is reaped, so a signal to one is discarded rather than refused. Numeric POSIX kill()
 * encodings (0, -1, negative group IDs) are decoded above the kernel.
 *
 * At @ref K_SIG_SCOPE_PGRP @a pid is the leader of a process group (NULL for the caller's)
 * and the signal is delivered to every member process as at @ref K_SIG_SCOPE_PROCESS, the
 * group walked in bounded batches with the wake-ups performed between them. At
 * @ref K_SIG_SCOPE_ALL it goes to every process except the caller's and the reserved
 * system processes, and @a pid is ignored. Without @kconfig{CONFIG_PROCESS} the group is
 * the single process and there are no others.
 *
 * Without @kconfig{CONFIG_PROCESS} the system is the single (figurative) process: at
 * @ref K_SIG_SCOPE_PROCESS @a pid may be NULL or any live thread handle, the caller takes
 * the signal when it has it unblocked, and the signal otherwise pends at system scope for
 * the first thread to unblock or wait for it.
 *
 * This function is safe to call in ISR context.
 *
 * @param pid thread, process or process-group leader handle; NULL names the calling
 *            process at @ref K_SIG_SCOPE_PROCESS and its group at @ref K_SIG_SCOPE_PGRP
 * @param signo kernel signal number, or 0 to check for existence only
 * @param value value delivered with the signal
 * @param scope what @a pid names
 *
 * @retval 0 on success
 * @retval -EAGAIN if there were insufficient resources available
 * @retval -EINVAL if @a signo or @a scope is invalid
 * @retval -EPERM if the calling thread lacks permission to signal the thread @a pid names
 * @retval -ESRCH if @a pid names no thread, process or process group, or no process is
 *         eligible at @ref K_SIG_SCOPE_ALL
 * @retval -EWOULDBLOCK if called from ISR context and the operation would block
 * @retval -ENOTSUP if @a signo is not 0 and @kconfig{CONFIG_SIGNAL} is disabled
 */
__syscall int k_sig_queue(k_pid_t pid, int signo, union k_sig_val value, enum k_sig_scope scope);

/**
 * @brief Send a signal to a process
 *
 * k_sig_queue() at @ref K_SIG_SCOPE_PROCESS without a value: the kernel's kill().
 *
 * @param pid process handle, or NULL for the calling process
 * @param signo kernel signal number, or 0 to check for existence only
 *
 * @return as k_sig_queue()
 */
static inline int k_kill(k_pid_t pid, int signo)
{
	return k_sig_queue(pid, signo, (union k_sig_val){0}, K_SIG_SCOPE_PROCESS);
}

/**
 * @brief Send a signal to every process in a process group
 *
 * k_sig_queue() at @ref K_SIG_SCOPE_PGRP without a value.
 *
 * @param pgid leader of the process group, or NULL for the calling process's group
 * @param signo kernel signal number, or 0 to check for existence only
 *
 * @return as k_sig_queue()
 */
static inline int k_kill_pgrp(k_pid_t pgid, int signo)
{
	return k_sig_queue(pgid, signo, (union k_sig_val){0}, K_SIG_SCOPE_PGRP);
}

/**
 * @brief Send a signal to every other process
 *
 * k_sig_queue() at @ref K_SIG_SCOPE_ALL without a value.
 *
 * @param signo kernel signal number, or 0 to check for existence only
 *
 * @return as k_sig_queue()
 */
static inline int k_kill_all(int signo)
{
	return k_sig_queue(NULL, signo, (union k_sig_val){0}, K_SIG_SCOPE_ALL);
}
#endif /* CONFIG_PROCESS || CONFIG_SIGNAL || __DOXYGEN__ */

#if defined(CONFIG_SYSCALL_RETURN_HOOK) && defined(CONFIG_USERSPACE)
/** @cond INTERNAL_HIDDEN */
/*
 * The signal handler trampoline's own, z_sig_trampoline(): the signal being handled, its action
 * and the context the handler is entered with. Not for application code.
 */
__syscall void k_sig_current(struct k_sig_info *info, struct k_sig_action *action,
			     struct k_sig_ucontext *uc);

/*
 * The signal handler trampoline's own: the handler returned, and the mask of the context it was
 * entered with, as the handler left it, is the thread's again. Not for application code.
 */
__syscall void k_sig_return(const struct k_sig_ucontext *uc);

#ifdef CONFIG_USERSPACE
/*
 * Used exclusively by z_sig_fault_entry(), where a user thread that faulted or was killed
 * resumes: delivers the signal the fault generated, or ends the process with it or the kill.
 */
__syscall void k_sig_fault(void);
#endif /* CONFIG_USERSPACE */
/** @endcond */
#endif
#if defined(CONFIG_THREAD_CANCEL) || defined(__DOXYGEN__)
/**
 * @defgroup k_thread_cancel_apis Thread Cancellation APIs
 * @ingroup thread_apis
 * @{
 */

/** The result of a cancelled thread */
#define K_THREAD_CANCELLED INT_TO_POINTER(-1)

/**
 * @brief Request cancellation of a thread.
 *
 * Request that target thread @p tid is cancelled. This function records a sticky
 * cancellation request and is not itself a cancellation point. If the target thread has
 * cancellation enabled, it is terminated at the next cancellation point (deferred
 * cancellation) or via the cancellation signal (asynchronous cancellation). If thread
 * cancellation is disabled for @p tid, then the cancellation request remains pending until
 * thread cancellation is re-enabled.
 *
 * Cancelling a thread is different than aborting a thread (@ref k_thread_abort). A cancelled
 * thread is a cooperative mechanism that allows a thread to be cancelled at a specific point in
 * its execution. A cancelled thread is expected to run any internal cleanup handlers, whereas
 * an aborted thread is terminated immediately without any cleanup.
 *
 * If @kconfig{CONFIG_THREAD_RESULT} is enabled, the result of a cancelled thread will be set to
 * @ref K_THREAD_CANCELLED.
 *
 * @param tid Thread ID of the thread to cancel.
 *
 * @retval 0 on success.
 * @retval -EPERM if the calling thread does not have permission to cancel @p tid.
 * @retval -ESRCH if @p tid does not represent a valid thread.
 */
__syscall int k_thread_cancel(k_tid_t tid);

/**
 * @cond INTERNAL_HIDDEN
 */
/** @brief underlying system call for @ref k_thread_cancel_getstate and @ref
 * k_thread_cancel_setstate
 */
__syscall void k_thread_cancel_qstate(bool *new_state, bool *old_state);

/** @brief underlying system call for @ref k_thread_cancel_gettype and @ref
 * k_thread_cancel_settype
 */
__syscall void k_thread_cancel_qtype(bool *new_type, bool *old_type);
/**
 * INTERNAL_HIDDEN @endcond
 */

/**
 * @brief Get the cancellation state of the current thread.
 *
 * @retval true if the thread has cancellation enabled.
 * @retval false if the thread has cancellation disabled.
 */
static inline bool k_thread_cancel_getstate(void)
{
	bool enabled = true;

	k_thread_cancel_qstate(NULL, &enabled);

	return enabled;
}

/**
 * @brief Set the cancellation state of the current thread.
 *
 * @param enabled true to enable cancellation, false to disable cancellation.
 *
 * @note If the current thread has a pending cancellation request and this call re-enables
 * cancellation, the thread does not return from this call.
 */
static inline void k_thread_cancel_setstate(bool enabled)
{
	k_thread_cancel_qstate(&enabled, NULL);
}

/**
 * @brief Get the cancellation type of the current thread.
 *
 * @retval true if the thread has asynchronous cancellation enabled.
 * @retval false if the thread has deferred cancellation enabled.
 *
 * @note Asynchronous cancellation is not yet implemented. All thread cancellation is deferred.
 */
static inline bool k_thread_cancel_gettype(void)
{
	bool async = true;

	k_thread_cancel_qtype(NULL, &async);

	return async;
}

/**
 * @brief Set the cancellation type of the current thread.
 *
 * @param async true to enable asynchronous cancellation, false to enable deferred cancellation.
 *
 * @note Asynchronous cancellation is not yet implemented. All thread cancellation is deferred.
 */
static inline void k_thread_cancel_settype(bool async)
{
	k_thread_cancel_qtype(&async, NULL);
}

/**
 * @brief Test for a pending cancellation request and act on it.
 *
 * This function is a cancellation point. It does not queue a cancellation request. If a
 * cancellation request is pending and cancellation is enabled for the current thread, then
 * this call does not return.
 */
__syscall void k_thread_testcancel(void);

#ifdef CONFIG_THREAD_CANCEL_TLS
extern Z_THREAD_LOCAL atomic_t z_tls_cancel_pending;
#endif

/**
 * @brief Test whether a cancellation request may be pending for the current thread.
 *
 * A cheap, possibly conservative test: when it returns false no cancellation request is
 * pending, so a cancellation point may skip @ref k_thread_testcancel. When it returns true a
 * request may be pending and the caller should invoke @ref k_thread_testcancel to act on it.
 * Without @kconfig{CONFIG_THREAD_CANCEL_TLS} it always returns true.
 *
 * @return false if no cancellation request is pending, true otherwise.
 */
static inline bool k_thread_cancel_may_be_pending(void)
{
#ifdef CONFIG_THREAD_CANCEL_TLS
	return *(volatile atomic_t *)&z_tls_cancel_pending != 0;
#else
	return true;
#endif
}


/**
 * @}
 */

#endif /* CONFIG_THREAD_CANCEL */

#if defined(CONFIG_THREAD_RESULT) || defined(__DOXYGEN__)
/**
 * @brief Terminate the current thread gracefully and set its result.
 *
 * Executing this function terminates the current thread gracefully, in the same way that a
 * cancelled thread is terminated: cancellation is disabled, the result is recorded, and the
 * thread's cleanup handlers and thread-specific storage destructors run in the calling
 * thread's own context and privilege level before it is aborted.
 *
 * This function does not return.
 *
 * @param result The result to set for the current thread.
 *
 * @note @kconfig{CONFIG_THREAD_RESULT} must be set for this function to be available.
 * Cancellation is disabled first only when @kconfig{CONFIG_THREAD_CANCEL} is enabled.
 */
FUNC_NORETURN void k_thread_exit(void *result);
#endif

#include <zephyr/kernel/process.h>

#if defined(CONFIG_PROCESS) || defined(__DOXYGEN__)
/**
 * @addtogroup k_process_apis
 * @{
 */

/**
 * @brief Obtain the process ID of the calling thread's process
 *
 * Every thread belongs to a process (thread group); this returns the handle
 * identifying that group: its thread group leader's handle.
 *
 * @return the calling thread's process handle
 */
__syscall k_pid_t k_getpid(void);

/**
 * @brief Obtain the parent of the calling thread's process
 *
 * @return the parent process handle; the idle process for init
 */
__syscall k_pid_t k_getppid(void);

/**
 * @brief Obtain the process group of a process
 *
 * A process group is identified by the handle of the process that leads it,
 * as a POSIX process-group ID is the leader's process ID; the identity
 * outlives the leader's exit and reap for as long as the group has members.
 *
 * @param pid process handle, or NULL for the calling thread's process
 * @return the group leader's handle, or NULL if @a pid is invalid
 */
__syscall k_pid_t k_getpgid(k_pid_t pid);

/**
 * @brief Obtain the session of a process
 *
 * A session is identified by the handle of the process that created it.
 *
 * @param pid process handle, or NULL for the calling thread's process
 * @return the session leader's handle, or NULL if @a pid is invalid
 */
__syscall k_pid_t k_getsid(k_pid_t pid);

/**
 * @brief Set the process group of a process
 *
 * Moves the process named by @a pid into the live process group led by
 * @a pgid. The target must be the calling process or one of its children in
 * the same session, and must not be a session leader. Creating a new group
 * takes caller-provided memory: see k_process_group_init().
 *
 * @param pid process to move, or NULL for the calling process
 * @param pgid leader of the process group to join
 *
 * @retval 0 on success
 * @retval -ESRCH if @a pid names no process
 * @retval -EPERM if the target is a session leader
 * @retval -EINVAL if @a pgid is NULL or leads no live group in the target's session
 */
__syscall int k_setpgid(k_pid_t pid, k_pid_t pgid);
#endif /* defined(CONFIG_PROCESS) || defined(__DOXYGEN__) */

#if defined(CONFIG_PROCESS) || defined(__DOXYGEN__)
/**
 * @brief Terminate the calling thread's process
 *
 * Terminates every thread in the calling thread's process (thread group) and
 * latches @a code as the process's exit status for collection via k_waitpid().
 * No user callbacks run; C library exit handling happens above this call.
 *
 * @param code exit code; the low 8 bits are preserved in the wait status
 *
 * @note Does not return. Not declared FUNC_NORETURN because system call
 *       stub generation cannot marshal a noreturn return type.
 */
__syscall void k_exit(int code);

/**
 * @brief Wait for a child process to terminate
 *
 * Waits for a state change in a child of the calling thread's process:
 * the child named by @a pid, or any child when @a pid is NULL.
 *
 * Reaping retires the child's handle: the leader thread object may be reused
 * as a new process leader only after this call returns it.
 *
 * @param pid child process handle, or NULL for any child
 * @param[out] reaped on success, the handle of the reaped child; may be NULL
 * @param[out] wstatus on success, the child's wait status (K_WSTATUS_*); may be NULL
 * @param options K_PROCESS_W* option flags
 * @param timeout maximum time to wait for a state change
 *
 * @retval 0 on success
 * @retval -ECHILD if the calling process has no matching children
 * @retval -EAGAIN if K_PROCESS_WNOHANG was given and no child has changed state,
 *         or the @a timeout expired
 * @retval -ENOTSUP if an unsupported option was given
 * @retval -EINTR if a caught signal interrupted the wait. After a handler installed with
 *         @ref K_SIG_SA_RESTART the wait goes on instead.
 */
__syscall int k_waitpid(k_pid_t pid, k_pid_t *reaped, int *wstatus, uint32_t options,
			k_timeout_t timeout);

/**
 * @brief Wait for a child process in a process group to terminate
 *
 * As k_waitpid(), with matching confined to children of the calling process
 * that are members of the group led by @a pgid (POSIX waitpid(-pgid): the
 * group a child belongs to, not a group it leads).
 *
 * @param pgid leader of the process group to match, or NULL for the calling process's group
 * @param[out] reaped on success, the handle of the reaped child; may be NULL
 * @param[out] wstatus on success, the child's wait status (K_WSTATUS_*); may be NULL
 * @param options K_PROCESS_W* option flags
 * @param timeout maximum time to wait for a state change
 *
 * @retval 0 on success
 * @retval -ECHILD if the calling process has no matching children
 * @retval -EAGAIN if K_PROCESS_WNOHANG was given and no child has changed state,
 *         or the @a timeout expired
 * @retval -ENOTSUP if an unsupported option was given
 * @retval -EINTR if a caught signal interrupted the wait. After a handler installed with
 *         @ref K_SIG_SA_RESTART the wait goes on instead.
 */
__syscall int k_waitpid_pgrp(k_pid_t pgid, k_pid_t *reaped, int *wstatus, uint32_t options,
			     k_timeout_t timeout);

/**
 * @brief Initialize a process from caller-provided memory
 *
 * Initializes the non-initialized process record @a proc (zeroed memory, or a
 * record already reaped via k_waitpid()) and adopts the listed threads as its
 * members; @a threads[0] becomes the thread group leader and its handle the
 * process handle. The threads must have been created but not yet started
 * (k_thread_create() with a delay of K_FOREVER). The new process is a child
 * of the calling thread's process and joins its process group.
 *
 * The kernel never allocates: callers provide the record, statically or
 * from memory they manage themselves, and may reuse it once reaped.
 *
 * From user mode, @a proc must be a process record the caller has been
 * granted access to - statically defined, or allocated with
 * k_object_alloc() - and the caller must hold permission on every listed
 * thread object.
 *
 * @retval 0 on success
 * @retval -EINVAL if an argument is invalid
 * @retval -EBUSY if @a proc is already initialized (in use, or an unreaped
 *         zombie) or a listed thread still leads an unreaped process
 */
__syscall int k_process_init(struct k_process *proc, const k_tid_t *threads,
			     size_t num_threads);

/**
 * @brief The kernel clone primitive: a new process, or a thread in this one
 *
 * Creates @a args->thread on @a args->stack, stopped. Without
 * @ref K_CLONE_THREAD the thread becomes the leader of a new process
 * initialized into the caller-provided record @a args->process, as
 * k_process_init(); with @ref K_CLONE_THREAD it joins the calling process
 * instead. An optional signal mask is seeded before the thread first runs,
 * and the thread is started unless @ref K_CLONE_PAUSED is given. The kernel
 * never allocates: every object is the caller's. sys_clone() layers pooled
 * resources and numbering over this primitive.
 *
 * @param args creation arguments
 * @param child filled with the new thread's handle (the process handle for a
 *              new process), or NULL
 *
 * @retval 0 on success
 * @retval -EINVAL if an argument is invalid
 * @retval -EBUSY if @a args->process is already initialized or @a
 *         args->thread still leads an unreaped process
 */
__syscall int k_clone(const struct k_clone_args *args, k_tid_t *child);

/**
 * @brief Reduce the calling process to the calling thread
 *
 * Aborts every other member thread of the calling process. The process, its
 * identity, and its group and session membership are unchanged; the calling
 * thread becomes the sole member.
 *
 * @retval 0 on success
 */
__syscall int k_process_prune(void);

/**
 * @brief Accumulated CPU cycles of a process and its reaped children
 *
 * @param pid      NULL for the calling process, else the handle of the calling
 *                 process or of one of its children; a child that has exited
 *                 keeps its cycles until it is reaped
 * @param self     filled with that process's cycles (live members plus exited
 *                 members), or NULL
 * @param children filled with the cycles of its reaped children (and their
 *                 reaped children), or NULL
 *
 * @retval 0 on success
 * @retval -ESRCH @a pid names no such process, or one that is neither the caller nor its child
 */
__syscall int k_process_cpu_stats(k_pid_t pid, uint64_t *self, uint64_t *children);

/**
 * @brief Initialize a process group from caller-provided memory
 *
 * Initializes the non-initialized group cell @a grp (zeroed, or retired) as a
 * new process group led by process @a pid (NULL for the calling process) in
 * that process's session, and moves the process into it.
 *
 * @retval 0 on success
 * @retval -ESRCH if @a pid names no process, or names one that is neither the
 *         caller nor a child of the caller
 * @retval -EPERM if the process is a session leader
 * @retval -EALREADY if the process already leads its own group (@a grp unused)
 * @retval -EBUSY if @a grp is already an active process group
 */
int k_process_group_init(struct k_process_group *grp, k_pid_t pid);

/**
 * @brief Initialize a session from caller-provided memory
 *
 * Initializes the non-initialized cells @a session and @a grp (zeroed, or
 * retired) as a new session containing a new process group, both led by the
 * calling process, and moves the calling process into them.
 *
 * @retval 0 on success
 * @retval -EINVAL if an argument is NULL
 * @retval -EPERM if the calling process is a process-group leader
 * @retval -EBUSY if @a session or @a grp is already active
 */
int k_session_init(struct k_session *session, struct k_process_group *grp);


/**
 * @}
 */
#endif /* defined(CONFIG_PROCESS) || defined(__DOXYGEN__) */

/**
 * @defgroup k_thread_cleanup_apis Thread Cleanup APIs
 * @ingroup thread_apis
 * @{
 */

/**
 * @brief Thread cleanup handler function type.
 *
 * @param arg Argument given to @ref k_thread_cleanup_push with the handler.
 */
typedef void (*k_thread_cleanup_handler_t)(void *arg);

#if defined(CONFIG_THREAD_CLEANUP) || defined(__DOXYGEN__)
/**
 * @brief Push a thread cleanup handler onto the calling thread's cleanup stack.
 *
 * Most callers will use this via the @ref K_THREAD_CLEANUP_PUSH macro. The @p cleanup parameter
 * must point to an array of `void *` that is at least 3 elements in size.
 *
 * @param cleanup Pointer to the cleanup handler structure.
 * @param routine Function pointer to the cleanup routine.
 * @param arg Argument to pass to the cleanup routine.
 */
__syscall void k_thread_cleanup_push(void **cleanup, k_thread_cleanup_handler_t routine, void *arg);

/**
 * @brief Pop a thread cleanup handler from the calling thread's cleanup stack without running it.
 *
 * @param[out] routine The popped cleanup routine.
 * @param[out] arg The argument registered with @p routine.
 *
 * @return true if a cleanup handler was popped, false if the cleanup stack was empty.
 */
__syscall bool k_thread_cleanup_pop_entry(k_thread_cleanup_handler_t *routine, void **arg);

/**
 * @brief Pop a thread cleanup handler from the calling thread's cleanup stack.
 *
 * The routine runs in the calling thread's own context and privilege level.
 *
 * @param execute If non-zero, the cleanup routine is executed.
 *
 * @return true if a cleanup handler was popped, false if the cleanup stack was empty.
 */
static inline bool k_thread_cleanup_pop(int execute)
{
	k_thread_cleanup_handler_t routine;
	void *arg;

	if (!k_thread_cleanup_pop_entry(&routine, &arg)) {
		return false;
	}

	if (execute != 0) {
		routine(arg);
	}

	return true;
}

/**
 * @brief Push a cleanup handler onto the calling thread's stack.
 *
 * Cleanup handlers have the signature below.
 *
 * @code{.c}
 * void cleanup_handler(void *arg);
 * void *arg = (void *)0x42;
 *
 * K_THREAD_CLEANUP_PUSH(cleanup_handler, arg);
 * .. additional code ..
 * K_THREAD_CLEANUP_POP(1);
 * @endcode
 *
 * @param routine Function pointer to the cleanup routine.
 * @param arg Argument to pass to the cleanup routine.
 *
 * @note This macro must be followed by a matching call to @ref K_THREAD_CLEANUP_POP in the same
 * lexical scope.
 */
#define K_THREAD_CLEANUP_PUSH(routine, arg)                                                        \
	do /* enforce '{'-like behaviour */ {                                                      \
		void *cleanup[3];                                                                  \
	k_thread_cleanup_push(cleanup, routine, arg)

/**
 * @brief Pop and optionally execute a cleanup handler from the calling thread's stack.
 *
 * @param execute If non-zero, the cleanup routine is executed.
 *
 * @note This macro must be preceded by a matching call to @ref K_THREAD_CLEANUP_PUSH in the same
 * lexical scope.
 */
#define K_THREAD_CLEANUP_POP(execute)                                                              \
	k_thread_cleanup_pop(execute);                                                             \
	} /* enforce '}'-like behaviour */                                                         \
	while (0)

#endif /* CONFIG_THREAD_CLEANUP */

/**
 * @}
 */

/**
 * @defgroup k_thread_specific_storage_apis Thread-Specific Storage APIs
 * @ingroup thread_apis
 * @{
 */

/**
 * @brief Destructor type for the thread-specific storage values associated with a given key.
 *
 * @param value Value to destroy.
 */
typedef void (*k_thread_key_destructor_t)(void *value);

#if defined(CONFIG_THREAD_SPECIFIC_STORAGE) || defined(__DOXYGEN__)
/**
 * @brief Wildcard key selector for thread-specific storage queries.
 *
 * Used with @ref k_thread_qspecific and @ref k_thread_key_delete to match any stored key.
 */
#define K_THREAD_KEY_ANY ((void *)(-1))

/**
 * @brief Create a thread-specific storage key.
 *
 * Create a thread-specific storage key and optionally associate a destructor with it.
 *
 * Destructors are only called during graceful thread termination (when the thread runs to
 * completion, when @ref k_thread_exit is called, or when a pending cancellation request is
 * delivered at a cancellation point). They are not called synchronously from
 * @ref k_thread_cancel. A destructor is only called for a non-NULL value. Each pass over the
 * values visits those stored when it started, so a destructor may store a value again, and
 * after @kconfig{CONFIG_THREAD_SPECIFIC_STORAGE_DESTRUCTOR_ITERATIONS} passes any value still
 * stored is dropped without its destructor.
 *
 * @param[out] key Pointer to location where the created key is stored.
 * @param dtor Optional destructor for values associated with this key.
 *
 * @retval 0 on success.
 * @retval -ENOMEM if no keys are available.
 */
__syscall int k_thread_key_create(void **key, k_thread_key_destructor_t dtor);

/**
 * @brief Delete a thread-specific storage key.
 *
 * Values still associated with @p key by any thread are dropped and their destructor is not
 * called, neither here nor when those threads exit.
 *
 * @param key Key to delete.
 *
 * @retval 0 on success.
 * @retval -EINVAL if @p key is invalid.
 * @retval -ENOENT if @p key is @ref K_THREAD_KEY_ANY and no thread-specific values are stored.
 */
__syscall int k_thread_key_delete(void *key);

/**
 * @brief Set a thread-specific value for the calling thread.
 *
 * @param key Key identifying the thread-specific value.
 * @param value Value to associate with @p key.
 *
 * @retval 0 on success.
 * @retval -EINVAL if @p key is invalid.
 * @retval -ENOMEM if memory for a new key/value association cannot be allocated.
 */
__syscall int k_thread_setspecific(void *key, void *value);

/**
 * @brief Query a thread-specific value from the calling thread.
 *
 * If @p key points to a valid key for which there is an associated thread-specific value, then
 * the value is written to the memory location pointed to by @p value. The key-value pair remains
 * associated for the calling thread.
 *
 * If @p key points to @ref K_THREAD_KEY_ANY, then any available entry is selected and the
 * associated key-value pair is removed from thread-specific storage for the calling thread.
 *
 * @param[in,out] key On input, Pointer to the key selector. On success, the key associated with @p
 * value.
 * @param[out] value Pointer to where the value associated with @p key is stored.
 * @param[out] dtor Pointer to where the destructor associated with the removed value is stored.
 *
 * @retval 0 on success.
 * @retval -EINVAL if @p key is invalid, or if @p *key has no association in the calling thread.
 * @retval -ENOENT if @p key is @ref K_THREAD_KEY_ANY and the calling thread has no stored values.
 */
__syscall int k_thread_qspecific(void **key, void **value, k_thread_key_destructor_t *dtor);

/**
 * @brief Remove and return any thread-specific value from the calling thread.
 *
 * Convenience wrapper for k_thread_qspecific() with @ref K_THREAD_KEY_ANY.
 *
 * @param[in,out] key Pointer to where the key associated with @p value is stored.
 * @param[out] value Pointer to where the value associated with @p key is stored.
 * @param[out] dtor Pointer to where the destructor associated with the removed value is stored.
 *
 * @retval 0 on success.
 * @retval -ENOENT if the calling thread has no stored values.
 */
static inline int k_thread_popspecific(void **key, void **value, k_thread_key_destructor_t *dtor)
{
	*key = K_THREAD_KEY_ANY;
	return k_thread_qspecific(key, value, dtor);
}

/**
 * @brief Count the thread-specific values stored by the calling thread.
 *
 * @return The number of key-value associations the calling thread holds.
 */
__syscall size_t k_thread_specific_count(void);

/**
 * @brief Get a thread-specific value for a specific key.
 *
 * @param key Key identifying the thread-specific value.
 * @param[out] value Pointer to where the value associated with @p key is stored.
 *
 * @retval 0 on success.
 * @retval -EINVAL if @p key is invalid, or if @p key has no association in the calling thread.
 */
static inline int k_thread_getspecific(void *key, void **value)
{
	__maybe_unused k_thread_key_destructor_t dtor;

	return k_thread_qspecific(&key, value, &dtor);
}

#endif /* CONFIG_THREAD_SPECIFIC_STORAGE */

/**
 * @}
 */

#ifdef __cplusplus
}
#endif

#include <zephyr/tracing/tracing.h>
#include <zephyr/syscalls/kernel.h>

#endif /* !_ASMLANGUAGE */

#endif /* ZEPHYR_INCLUDE_KERNEL_H_ */

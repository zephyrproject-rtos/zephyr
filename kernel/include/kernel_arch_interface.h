/*
 * Copyright (c) 2019 Intel Corporation.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Internal kernel APIs implemented at the architecture layer.
 *
 * Not all architecture-specific defines are here, APIs that are used
 * by public functions and macros are defined in include/zephyr/arch/arch_interface.h.
 *
 * For all inline functions prototyped here, the implementation is expected
 * to be provided by arch/ARCH/include/kernel_arch_func.h
 */
#ifndef ZEPHYR_KERNEL_INCLUDE_KERNEL_ARCH_INTERFACE_H_
#define ZEPHYR_KERNEL_INCLUDE_KERNEL_ARCH_INTERFACE_H_

#include <zephyr/kernel.h>
#include <zephyr/arch/arch_interface.h>

#ifndef _ASMLANGUAGE

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @addtogroup arch-timing
 * @{
 */
#ifdef CONFIG_ARCH_HAS_CUSTOM_BUSY_WAIT
/**
 * Architecture-specific implementation of busy-waiting
 *
 * @param usec_to_wait Wait period, in microseconds
 */
void arch_busy_wait(uint32_t usec_to_wait);
#endif /* CONFIG_ARCH_HAS_CUSTOM_BUSY_WAIT */

/** @} */

/**
 * @defgroup arch-threads Architecture thread APIs
 * @ingroup arch-interface
 * @{
 */

/** Handle arch-specific logic for setting up new threads
 *
 * The stack and arch-specific thread state variables must be set up
 * such that a later attempt to switch to this thread will succeed
 * and we will enter z_thread_entry with the requested thread and
 * arguments as its parameters.
 *
 * At some point in this function's implementation, z_setup_new_thread() must
 * be called with the true bounds of the available stack buffer within the
 * thread's stack object.
 *
 * The provided stack pointer is guaranteed to be properly aligned with respect
 * to the CPU and ABI requirements. There may be space reserved between the
 * stack pointer and the bounds of the stack buffer for initial stack pointer
 * randomization and thread-local storage.
 *
 * Fields in thread->base will be initialized when this is called.
 *
 * @param thread Pointer to uninitialized struct k_thread
 * @param stack Pointer to the stack object
 * @param stack_ptr Aligned initial stack pointer
 * @param entry Thread entry function
 * @param p1 1st entry point parameter
 * @param p2 2nd entry point parameter
 * @param p3 3rd entry point parameter
 */
void arch_new_thread(struct k_thread *thread, k_thread_stack_t *stack,
		     char *stack_ptr, k_thread_entry_t entry,
		     void *p1, void *p2, void *p3);

#ifdef CONFIG_USE_SWITCH
/** Cooperative context switch primitive
 *
 * The action of arch_switch() should be to switch to a new context
 * passed in the first argument, and save a pointer to the current
 * context into the address passed in the second argument.
 *
 * The actual type and interpretation of the switch handle is specified
 * by the architecture.  It is the same data structure stored in the
 * "switch_handle" field of a newly-created thread in arch_new_thread(),
 * and passed to the kernel as the "interrupted" argument to
 * z_get_next_switch_handle().
 *
 * Note that on SMP systems, the kernel uses the store through the
 * second pointer as a synchronization point to detect when a thread
 * context is completely saved (so another CPU can know when it is
 * safe to switch).  This store must be done AFTER all relevant state
 * is saved, and must include whatever memory barriers or cache
 * management code is required to be sure another CPU will see the
 * result correctly.
 *
 * The simplest implementation of arch_switch() is generally to push
 * state onto the thread stack and use the resulting stack pointer as the
 * switch handle.  Some architectures may instead decide to use a pointer
 * into the thread struct as the "switch handle" type.  These can legally
 * assume that the second argument to arch_switch() is the address of the
 * switch_handle field of struct thread_base and can use an offset on
 * this value to find other parts of the thread struct.  For example a (C
 * pseudocode) implementation of arch_switch() might look like:
 *
 *   void arch_switch(void *switch_to, void **switched_from)
 *   {
 *       struct k_thread *new = switch_to;
 *       struct k_thread *old = CONTAINER_OF(switched_from, struct k_thread,
 *                                           switch_handle);
 *
 *       // save old context...
 *       *switched_from = old;
 *       // restore new context...
 *   }
 *
 * Note that the kernel manages the switch_handle field for
 * synchronization as described above.  So it is not legal for
 * architecture code to assume that it has any particular value at any
 * other time.  In particular it is not legal to read the field from the
 * address passed in the second argument.
 *
 * @param switch_to Incoming thread's switch handle
 * @param switched_from Pointer to outgoing thread's switch handle storage
 *        location, which must be updated.
 */
static inline void arch_switch(void *switch_to, void **switched_from);
#endif /* CONFIG_USE_SWITCH */

#if !defined(CONFIG_USE_SWITCH) || defined(__DOXYGEN__)
#if defined(__DOXYGEN__)
/**
 * Cooperatively context switch
 *
 * Must be called with interrupts locked with the provided key.
 * This is the older-style context switching method, which is incompatible
 * with SMP. New arch ports, either SMP or UP, are encouraged to implement
 * arch_switch() instead.
 *
 * @param key Interrupt locking key
 * @return If woken from blocking on some kernel object, the result of that
 *         blocking operation.
 */
int arch_swap(unsigned int key);
#endif /* __DOXYGEN__ */

/**
 * Set the return value for the specified thread.
 *
 * It is assumed that the specified @a thread is pending.
 *
 * @param thread Pointer to thread object
 * @param value value to set as return value
 */
static ALWAYS_INLINE void
arch_thread_return_value_set(struct k_thread *thread, unsigned int value);
#endif /* !CONFIG_USE_SWITCH || __DOXYGEN__ */

#ifdef CONFIG_ARCH_HAS_CUSTOM_SWAP_TO_MAIN
/**
 * Custom logic for entering main thread context at early boot
 *
 * Used by architectures where the typical trick of setting up a dummy thread
 * in early boot context to "switch out" of isn't workable.
 *
 * @param main_thread main thread object
 * @param stack_ptr Initial stack pointer
 * @param _main Entry point for application main function.
 */
void arch_switch_to_main_thread(struct k_thread *main_thread, char *stack_ptr,
				k_thread_entry_t _main);
#endif /* CONFIG_ARCH_HAS_CUSTOM_SWAP_TO_MAIN */

/**
 * @brief Save coprocessor states on an IPI
 *
 * The function, invoked by the IPI handler, is used by cross-CPU lazy context
 * switches. It saves the relevant coprocessor context(s) before signalling the
 * waiting CPU that it has finished.
 */
void arch_ipi_lazy_coprocessors_save(void);

#if defined(CONFIG_FPU) && defined(CONFIG_FPU_SHARING)
/**
 * @brief Disable floating point context preservation
 *
 * The function is used to disable the preservation of floating
 * point context information for a particular thread.
 *
 * @note For ARM architecture, disabling floating point preservation may only
 * be requested for the current thread and cannot be requested in ISRs.
 *
 * @retval 0        On success.
 * @retval -EINVAL  If the floating point disabling could not be performed.
 * @retval -ENOTSUP If the operation is not supported
 */
int arch_float_disable(struct k_thread *thread);

/**
 * @brief Enable floating point context preservation
 *
 * The function is used to enable the preservation of floating
 * point context information for a particular thread.
 * This API depends on each architecture implementation. If the architecture
 * does not support enabling, this API will always be failed.
 *
 * The @a options parameter indicates which floating point register sets will
 * be used by the specified thread. Currently it is used by x86 only.
 *
 * @param thread  ID of thread.
 * @param options architecture dependent options
 *
 * @retval 0        On success.
 * @retval -EINVAL  If the floating point enabling could not be performed.
 * @retval -ENOTSUP If the operation is not supported
 */
int arch_float_enable(struct k_thread *thread, unsigned int options);
#endif /* CONFIG_FPU && CONFIG_FPU_SHARING */

/**
 * @brief Disable coprocessor context preservation
 *
 * This function serves as a catchall for disabling the preservation of
 * coprocessor context information when aborting a thread.
 */
int arch_coprocessors_disable(struct k_thread *thread);

#if defined(CONFIG_USERSPACE) && defined(CONFIG_ARCH_HAS_THREAD_PRIV_STACK_SPACE_GET)
/**
 * @brief Obtain privileged stack usage information for the specified thread
 *
 * Must be called under supervisor mode.
 *
 * Some hardware may prevent inspection of a stack buffer currently in use.
 * If this API is called from supervisor mode, on the currently running thread,
 * on a platform which selects @kconfig{CONFIG_NO_UNUSED_STACK_INSPECTION}, an
 * error will be generated.
 *
 * @param[in]  thread     Thread to inspect stack information
 * @param[out] stack_size Filled in with the size of the stack space of
 *                        the target thread in bytes.
 * @param[out] unused_ptr Filled in with the unused stack space of
 *                        the target thread in bytes.
 *
 * @return 0 on success
 * @return -EBADF Bad thread object
 * @return -EPERM No permissions on thread object
 * @return -ENOTSUP Forbidden by hardware policy
 * @return -EINVAL Thread is uninitialized or exited or not a user thread
 * @return -EFAULT Bad memory address for unused_ptr
 */
int arch_thread_priv_stack_space_get(const struct k_thread *thread, size_t *stack_size,
				     size_t *unused_ptr);
#endif /* CONFIG_USERSPACE && CONFIG_ARCH_HAS_THREAD_PRIV_STACK_SPACE_GET */

/** @} */

/**
 * @defgroup arch-pm Architecture-specific power management APIs
 * @ingroup arch-interface
 * @{
 */
/** Halt the system, optionally propagating a reason code */
FUNC_NORETURN void arch_system_halt(unsigned int reason);

/** @} */


/**
 * @defgroup arch-irq Architecture-specific IRQ APIs
 * @ingroup arch-interface
 * @{
 */

/**
 * Test if the current context is in interrupt context
 *
 * XXX: This is inconsistently handled among arches wrt exception context
 * See: #17656
 *
 * @return true if we are in interrupt context
 */
static inline bool arch_is_in_isr(void);

/** @} */

/**
 * @defgroup arch-mmu Architecture-specific memory-mapping APIs
 * @ingroup arch-interface
 * @{
 */

/**
 * Map physical memory into the virtual address space
 *
 * This is a low-level interface to mapping pages into the address space.
 * Behavior when providing unaligned addresses/sizes is undefined, these
 * are assumed to be aligned to CONFIG_MMU_PAGE_SIZE.
 *
 * The core kernel handles all management of the virtual address space;
 * by the time we invoke this function, we know exactly where this mapping
 * will be established. If the page tables already had mappings installed
 * for the virtual memory region, these will be overwritten.
 *
 * If the target architecture supports multiple page sizes, currently
 * only the smallest page size will be used.
 *
 * The memory range itself is never accessed by this operation.
 *
 * This API must be safe to call in ISRs or exception handlers. Calls
 * to this API are assumed to be serialized, and indeed all usage will
 * originate from kernel/mm.c which handles virtual memory management.
 *
 * Architectures are expected to pre-allocate page tables for the entire
 * address space, as defined by CONFIG_KERNEL_VM_BASE and
 * CONFIG_KERNEL_VM_SIZE. This operation should never require any kind of
 * allocation for paging structures.
 *
 * Validation of arguments should be done via assertions.
 *
 * This API is part of infrastructure still under development and may
 * change.
 *
 * @param virt Page-aligned Destination virtual address to map
 * @param phys Page-aligned Source physical address to map
 * @param size Page-aligned size of the mapped memory region in bytes
 * @param flags Caching, access and control flags, see K_MAP_* macros
 *
 * @retval 0 On success
 * @retval -EINVAL If invalid arguments are given
 * @retval -ENOTSUP If the requested cache/attribute combination in @a flags
 *                  is not supported by the target architecture
 * @retval -ENOMEM If the underlying page table could not be updated
 * @retval -errno Other negative error codes may be returned by
 *                architecture-specific implementations for other failure modes
 */
int arch_mem_map(void *virt, uintptr_t phys, size_t size, uint32_t flags);

/**
 * Remove mappings for a provided virtual address range
 *
 * This is a low-level interface for un-mapping pages from the address space.
 * When this completes, the relevant page table entries will be updated as
 * if no mapping was ever made for that memory range. No previous context
 * needs to be preserved. This function must update mappings in all active
 * page tables.
 *
 * Behavior when providing unaligned addresses/sizes is undefined, these
 * are assumed to be aligned to CONFIG_MMU_PAGE_SIZE.
 *
 * Behavior when providing an address range that is not already mapped is
 * undefined.
 *
 * This function should never require memory allocations for paging structures,
 * and it is not necessary to free any paging structures. Empty page tables
 * due to all contained entries being un-mapped may remain in place.
 *
 * Implementations must invalidate TLBs as necessary.
 *
 * This API is part of infrastructure still under development and may change.
 *
 * @param addr Page-aligned base virtual address to un-map
 * @param size Page-aligned region size
 *
 * @retval 0 On success
 * @retval -EINVAL If invalid arguments are given
 * @retval -errno Other negative error codes may be returned by
 *                architecture-specific implementations for other failure modes
 */
int arch_mem_unmap(void *addr, size_t size);

#ifdef CONFIG_ARCH_MEM_DOMAIN_APPLY_CURRENT
/**
 * Apply the calling thread's memory domain to the hardware now
 *
 * On architectures that program memory protection from the domain at context
 * switch, a partition added to or removed from the calling thread's domain
 * would otherwise only take effect once the thread is switched out and in
 * again. Called from thread context with the domain already updated.
 */
void arch_mem_domain_apply_current(void);
#endif /* CONFIG_ARCH_MEM_DOMAIN_APPLY_CURRENT */

#if defined(CONFIG_MEM_WRITE_FAULT_HOOK) && defined(CONFIG_USERSPACE)
/**
 * Change the access attributes of pages inside a memory domain's partition
 *
 * The range lies within a partition already added to the domain. Only the
 * domain's own view changes; the kernel's mapping of the pages is untouched.
 * The caller may be resolving a fault taken by a thread of the domain, so the
 * translation must take effect for that thread as soon as this returns.
 *
 * @param domain Memory domain
 * @param virt Page-aligned base virtual address
 * @param size Page-aligned size
 * @param attr Partition attributes to apply to the pages
 *
 * @retval 0 on success
 * @retval -errno on failure
 */
int arch_mem_domain_page_attr_set(struct k_mem_domain *domain, void *virt, size_t size,
				  k_mem_partition_attr_t attr);
#endif /* CONFIG_MEM_WRITE_FAULT_HOOK && CONFIG_USERSPACE */

#if defined(CONFIG_MEM_PAGE_REMAP) && defined(CONFIG_USERSPACE)
/**
 * Point one page of a memory domain at another page frame
 *
 * The page lies within a partition already added to the domain. Its leaf
 * page-table entry in the domain's tables is replaced by a mapping of
 * @a phys carrying @a attr; the kernel's own tables and other domains keep
 * their mapping of @a virt. A domain whose tables are the kernel's (the
 * default domain of an architecture that shares them) changes the kernel's
 * view as well. The domain may be live: the stale translation is invalidated
 * on every CPU the architecture can reach, so a thread of the domain that
 * faulted on the page can retry as soon as this returns.
 *
 * @param domain Memory domain
 * @param virt Page-aligned virtual address
 * @param phys Page-aligned physical address of the frame to map
 * @param attr Partition attributes of the new mapping
 *
 * @retval 0 on success
 * @retval -errno on failure
 */
int arch_mem_domain_page_remap(struct k_mem_domain *domain, void *virt, uintptr_t phys,
			       k_mem_partition_attr_t attr);
#endif /* CONFIG_MEM_PAGE_REMAP && CONFIG_USERSPACE */

/**
 * Update page frame database with reserved pages
 *
 * Some page frames within system RAM may not be available for use. A good
 * example of this is reserved regions in the first megabyte on PC-like systems.
 *
 * Implementations of this function should mark all relevant entries in
 * k_mem_page_frames with K_PAGE_FRAME_RESERVED. This function is called at
 * early system initialization with mm_lock held.
 */
void arch_reserved_pages_update(void);

/**
 * Update all page tables for a paged-out data page
 *
 * This function:
 * - Sets the data page virtual address to trigger a fault if accessed that
 *   can be distinguished from access violations or un-mapped pages.
 * - Saves the provided location value so that it can retrieved for that
 *   data page in the page fault handler.
 * - The location value semantics are undefined here but the value will be
 *   always be page-aligned. It could be 0.
 *
 * If multiple page tables are in use, this must update all page tables.
 * This function is called with interrupts locked.
 *
 * Calling this function on data pages which are already paged out is
 * undefined behavior.
 *
 * This API is part of infrastructure still under development and may change.
 */
void arch_mem_page_out(void *addr, uintptr_t location);

/**
 * Update all page tables for a paged-in data page
 *
 * This function:
 * - Maps the specified virtual data page address to the provided physical
 *   page frame address, such that future memory accesses will function as
 *   expected. Access and caching attributes are undisturbed.
 * - Clears any accounting for "accessed" and "dirty" states.
 *
 * If multiple page tables are in use, this must update all page tables.
 * This function is called with interrupts locked.
 *
 * Calling this function on data pages which are already paged in is
 * undefined behavior.
 *
 * This API is part of infrastructure still under development and may change.
 */
void arch_mem_page_in(void *addr, uintptr_t phys);

/**
 * Update current page tables for a temporary mapping
 *
 * Map a physical page frame address to a special virtual address
 * K_MEM_SCRATCH_PAGE, with read/write access to supervisor mode, such that
 * when this function returns, the calling context can read/write the page
 * frame's contents from the K_MEM_SCRATCH_PAGE address.
 *
 * This mapping only needs to be done on the current set of page tables,
 * as it is only used for a short period of time exclusively by the caller.
 * This function is called with interrupts locked.
 *
 * This API is part of infrastructure still under development and may change.
 */
void arch_mem_scratch(uintptr_t phys);

/**
 * Status of a particular page location.
 */
enum arch_page_location {
	/** The page has been evicted to the backing store. */
	ARCH_PAGE_LOCATION_PAGED_OUT,

	/** The page is resident in memory. */
	ARCH_PAGE_LOCATION_PAGED_IN,

	/** The page is not mapped. */
	ARCH_PAGE_LOCATION_BAD
};

/**
 * Fetch location information about a page at a particular address
 *
 * The function only needs to query the current set of page tables as
 * the information it reports must be common to all of them if multiple
 * page tables are in use. If multiple page tables are active it is unnecessary
 * to iterate over all of them. This may allow certain types of optimizations
 * (such as reverse page table mapping on x86).
 *
 * This function is called with interrupts locked, so that the reported
 * information can't become stale while decisions are being made based on it.
 *
 * Unless otherwise specified, virtual data pages have the same mappings
 * across all page tables. Calling this function on data pages that are
 * exceptions to this rule (such as the scratch page) is undefined behavior.
 * Just check the currently installed page tables and return the information
 * in that.
 *
 * @param addr Virtual data page address that took the page fault
 * @param [out] location In the case of ARCH_PAGE_LOCATION_PAGED_OUT, the backing
 *        store location value used to retrieve the data page. In the case of
 *        ARCH_PAGE_LOCATION_PAGED_IN, the physical address the page is mapped to.
 * @retval ARCH_PAGE_LOCATION_PAGED_OUT The page was evicted to the backing store.
 * @retval ARCH_PAGE_LOCATION_PAGED_IN The data page is resident in memory.
 * @retval ARCH_PAGE_LOCATION_BAD The page is un-mapped or otherwise has had
 *         invalid access
 */
enum arch_page_location arch_page_location_get(void *addr, uintptr_t *location);

/**
 * @def ARCH_DATA_PAGE_ACCESSED
 *
 * Bit indicating the data page was accessed since the value was last cleared.
 *
 * Used by marking eviction algorithms. Safe to set this if uncertain.
 *
 * This bit is undefined if ARCH_DATA_PAGE_LOADED is not set.
 */
#ifdef __DOXYGEN__
#define ARCH_DATA_PAGE_ACCESSED
#endif

 /**
  * @def ARCH_DATA_PAGE_DIRTY
  *
  * Bit indicating the data page, if evicted, will need to be paged out.
  *
  * Set if the data page was modified since it was last paged out, or if
  * it has never been paged out before. Safe to set this if uncertain.
  *
  * This bit is undefined if ARCH_DATA_PAGE_LOADED is not set.
  */
#ifdef __DOXYGEN__
#define ARCH_DATA_PAGE_DIRTY
#endif

 /**
  * @def ARCH_DATA_PAGE_LOADED
  *
  * Bit indicating that the data page is loaded into a physical page frame.
  *
  * If un-set, the data page is paged out or not mapped.
  */
#ifdef __DOXYGEN__
#define ARCH_DATA_PAGE_LOADED
#endif

/**
 * @def ARCH_DATA_PAGE_NOT_MAPPED
 *
 * If ARCH_DATA_PAGE_LOADED is un-set, this will indicate that the page
 * is not mapped at all. This bit is undefined if ARCH_DATA_PAGE_LOADED is set.
 */
#ifdef __DOXYGEN__
#define ARCH_DATA_PAGE_NOT_MAPPED
#endif

/**
 * Retrieve page characteristics from the page table(s)
 *
 * The architecture is responsible for maintaining "accessed" and "dirty"
 * states of data pages to support marking eviction algorithms. This can
 * either be directly supported by hardware or emulated by modifying
 * protection policy to generate faults on reads or writes. In all cases
 * the architecture must maintain this information in some way.
 *
 * For the provided virtual address, report the logical OR of the accessed
 * and dirty states for the relevant entries in all active page tables in
 * the system if the page is mapped and not paged out.
 *
 * If clear_accessed is true, the ARCH_DATA_PAGE_ACCESSED flag will be reset.
 * This function will report its prior state. If multiple page tables are in
 * use, this function clears accessed state in all of them.
 *
 * This function is called with interrupts locked, so that the reported
 * information can't become stale while decisions are being made based on it.
 *
 * The return value may have other bits set which the caller must ignore.
 *
 * Clearing accessed state for data pages that are not ARCH_DATA_PAGE_LOADED
 * is undefined behavior.
 *
 * ARCH_DATA_PAGE_DIRTY and ARCH_DATA_PAGE_ACCESSED bits in the return value
 * are only significant if ARCH_DATA_PAGE_LOADED is set, otherwise ignore
 * them.
 *
 * ARCH_DATA_PAGE_NOT_MAPPED bit in the return value is only significant
 * if ARCH_DATA_PAGE_LOADED is un-set, otherwise ignore it.
 *
 * Unless otherwise specified, virtual data pages have the same mappings
 * across all page tables. Calling this function on data pages that are
 * exceptions to this rule (such as the scratch page) is undefined behavior.
 *
 * This API is part of infrastructure still under development and may change.
 *
 * @param addr Virtual address to look up in page tables
 * @param [out] location If non-NULL, updated with either physical page frame
 *                   address or backing store location depending on
 *                   ARCH_DATA_PAGE_LOADED state. This is not touched if
 *                   ARCH_DATA_PAGE_NOT_MAPPED.
 * @param clear_accessed Whether to clear ARCH_DATA_PAGE_ACCESSED state
 * @retval Value with ARCH_DATA_PAGE_* bits set reflecting the data page
 *         configuration
 */
uintptr_t arch_page_info_get(void *addr, uintptr_t *location,
			     bool clear_accessed);

/** @} */

/**
 * @defgroup arch-misc Miscellaneous architecture APIs
 * @ingroup arch-interface
 * @{
 */

/**
 * Early boot console output hook
 *
 * Definition of this function is optional. If implemented, any invocation
 * of printk() (or logging calls with CONFIG_LOG_MODE_MINIMAL which are backed by
 * printk) will default to sending characters to this function. It is
 * useful for early boot debugging before main serial or console drivers
 * come up.
 *
 * This can be overridden at runtime with __printk_hook_install().
 *
 * The default __weak implementation of this does nothing.
 *
 * @param c Character to print
 * @return The character printed
 */
int arch_printk_char_out(int c);

#ifdef CONFIG_ARCH_HAS_THREAD_NAME_HOOK
/**
 * Set thread name hook
 *
 * If implemented, any invocation of a function setting a thread name
 * will invoke this function.
 *
 * @param thread    Pointer to thread object
 * @param str       The thread name
 *
 * @retval 0        On success.
 * @retval -EAGAIN  If the operation could not be performed.
 */
int arch_thread_name_set(struct k_thread *thread, const char *str);
#endif /* CONFIG_ARCH_HAS_THREAD_NAME_HOOK */

/**
 * Architecture-specific kernel initialization hook
 *
 * This function is invoked near the top of z_cstart, for additional
 * architecture-specific setup before the rest of the kernel is brought up.
 */
static inline void arch_kernel_init(void);

/** Do nothing and return. Yawn. */
static inline void arch_nop(void);

/** @} */

/**
 * @defgroup arch-coredump Architecture-specific core dump APIs
 * @ingroup arch-interface
 * @{
 */

/**
 * @brief Architecture-specific handling during coredump
 *
 * This dumps architecture-specific information during coredump.
 *
 * @param esf Exception Stack Frame (arch-specific)
 */
void arch_coredump_info_dump(const struct arch_esf *esf);

/**
 * @brief Get the target code specified by the architecture.
 */
uint16_t arch_coredump_tgt_code_get(void);

/**
 * @brief Get the stack pointer of the thread.
 */
uintptr_t arch_coredump_stack_ptr_get(const struct k_thread *thread);

#if defined(CONFIG_DEBUG_COREDUMP_SMP_FREEZE_CPUS) || defined(__DOXYGEN__)

/**
 * @brief Freeze every other online CPU and capture its live register state
 *
 * Sends an architecture-specific IPI to every CPU other than the caller and
 * waits (with a bounded timeout) for each to report a captured snapshot.
 * A CPU that doesn't respond in time (never booted, or busy with IRQs
 * masked) is simply skipped -- this must never block indefinitely.
 *
 * Must be paired with a later call to arch_coredump_thaw_other_cpus() so
 * frozen CPUs resume; must not be called from more than one CPU at a time.
 */
void arch_coredump_freeze_other_cpus(void);

/**
 * @brief Release every CPU frozen by arch_coredump_freeze_other_cpus()
 */
void arch_coredump_thaw_other_cpus(void);

/**
 * @brief Emit a live register snapshot captured for the given CPU index
 *
 * No-op if that CPU was never successfully frozen (self, never booted, or
 * timed out). Only valid to call between arch_coredump_freeze_other_cpus()
 * and arch_coredump_thaw_other_cpus().
 *
 * @param cpu CPU index (0..CONFIG_MP_MAX_NUM_CPUS-1)
 */
void arch_coredump_cpu_snapshot_dump(unsigned int cpu);

#endif /* CONFIG_DEBUG_COREDUMP_SMP_FREEZE_CPUS */

#if defined(CONFIG_USERSPACE) || defined(__DOXYGEN__)

/**
 * @brief Architecture-specific handling of dumping privileged stack
 *
 * This dumps the architecture-specific privileged stack during coredump.
 *
 * @param thread Pointer to thread object
 */
void arch_coredump_priv_stack_dump(struct k_thread *thread);

#endif /* CONFIG_USERSPACE || __DOXYGEN__ */

#ifdef CONFIG_DEBUG_COREDUMP_FATAL_UNLOCK_IRQS

/**
 * @brief Allow device IRQs while running coredump on the fatal path
 *
 * Called from z_fatal_error() with interrupts locked (@a key is the value
 * returned by arch_irq_lock()). The default implementation calls
 * arch_irq_unlock(key).
 *
 * Architectures where exception state keeps IRQs masked independently of the
 * kernel IRQ lock (e.g. ARM64 DAIF.I) must override to clear that mask and
 * may use @a cookie (non-NULL pointer to unsigned int) to save/restore
 * the prior DAIF value.
 *
 * @param key IRQ lock key from the enclosing z_fatal_error()
 * @param cookie Arch-specific storage (unsigned int); ignored on the weak default
 */
void arch_coredump_fatal_irq_unlock(unsigned int key, void *cookie);

/**
 * @brief Restore interrupt masking after coredump on the fatal path
 *
 * Pairs with arch_coredump_fatal_irq_unlock(). Returns a refreshed
 * arch_irq_lock() key for the remainder of z_fatal_error().
 *
 * @param cookie Same pointer passed to arch_coredump_fatal_irq_unlock()
 *
 * @return Fresh IRQ lock key from arch_irq_lock() after restoring masks
 */
unsigned int arch_coredump_fatal_irq_lock(void *cookie);

#endif /* CONFIG_DEBUG_COREDUMP_FATAL_UNLOCK_IRQS */

/** @} */

/**
 * @defgroup arch-tls Architecture-specific Thread Local Storage APIs
 * @ingroup arch-interface
 * @{
 */

/**
 * @brief Setup Architecture-specific TLS area in stack
 *
 * This sets up the stack area for thread local storage.
 * The structure inside TLS area is architecture specific.
 *
 * @param new_thread New thread object
 * @param stack_ptr Stack pointer
 * @return Number of bytes taken by the TLS area
 */
size_t arch_tls_stack_setup(struct k_thread *new_thread, char *stack_ptr);

/** @} */

/* Include arch-specific inline function implementation */
#include <kernel_arch_func.h>

#ifdef __cplusplus
}
#endif

#endif /* _ASMLANGUAGE */

#endif /* ZEPHYR_KERNEL_INCLUDE_KERNEL_ARCH_INTERFACE_H_ */

/*
 * Copyright (c) 2014 Wind River Systems, Inc.
 * Copyright (c) 2016 Cadence Design Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_ARCH_XTENSA_INCLUDE_XTENSA_INTERNAL_H_
#define ZEPHYR_ARCH_XTENSA_INCLUDE_XTENSA_INTERNAL_H_

#include <stdint.h>

#include <zephyr/arch/xtensa/exception.h>
#include <zephyr/arch/arch_interface.h>

/**
 * @ingroup xtensa_internal_apis
 * @{
 */

/**
 * @brief Dump and print out the stack frame content.
 *
 * This mainly prints out the registers stashed in the stack frame.
 *
 * @param stack Pointer to stack frame.
 */
void xtensa_dump_stack(const void *stack);

/**
 * @brief Get string description from an exception code.
 *
 * @param cause_code Exception code.
 *
 * @return String description.
 */
char *xtensa_exccause(unsigned int cause_code);

/**
 * @brief Called upon a fatal error.
 *
 * @param reason The reason for the fatal error
 * @param esf Exception context, with details and partial or full register
 *            state when the error occurred. May in some cases be NULL.
 */
void xtensa_fatal_error(unsigned int reason, const struct arch_esf *esf);

/**
 * @brief Perform a one-way transition from supervisor to user mode.
 *
 * @see arch_user_mode_enter
 */
void xtensa_userspace_enter(k_thread_entry_t user_entry,
			    void *p1, void *p2, void *p3,
			    uintptr_t stack_end,
			    uintptr_t stack_start);

/**
 * @brief Handle DTLB multihit exception.
 *
 * Handle DTLB multihit exception by invalidating auto-refilled DTLBs of
 * a particular memory page.
 *
 * @param[in] vaddr Virtual address of data TLB to be invalidated.
 */
void xtensa_exc_dtlb_multihit_handle(void *vaddr);

/**
 * @brief Handle ITLB multihit exception.
 *
 * Handle ITLB multihit exception by invalidating all auto-refilled ITLBs of
 * a particular memory page.
 *
 * @param[in] vaddr Virtual address of ITLB to be invalidated.
 */
void xtensa_exc_itlb_multihit_handle(void *vaddr);

/**
 * @brief Check if it is a true load/store ring exception.
 *
 * When a page can be accessed by both kernel and user threads, the autofill DTLB
 * may contain an entry for kernel thread. This will result in load/store ring
 * exception when it is accessed by user thread later. In this case, this will
 * invalidate all associated TLBs related to kernel access so hardware can reload
 * the page table the correct permission for user thread.
 *
 * @param bsa_p Pointer to BSA struct.
 *
 * @retval True This is a true access violation.
 * @retval False Access violation is due to incorrectly cached auto-refilled TLB.
 */
bool xtensa_exc_load_store_ring_error_check(void *bsa_p);

struct xtensa_irq_base_save_area;
struct xtensa_user_windows;

/**
 * @brief Get the user register windows saved along with a BSA.
 *
 * An entry from user mode that builds its frame at the top of the
 * privileged stack saves the interrupted user stack pointer and the
 * registers A4-A15 of the interrupted frame (in ar[0] to ar[11]) in
 * a struct xtensa_user_windows right above the BSA, instead of in the
 * stack frame.
 *
 * @param bsa Pointer to the BSA of a stack frame of the current thread.
 *
 * @return Pointer to the saved user register windows if @p bsa belongs
 *         to such an entry, NULL otherwise.
 */
struct xtensa_user_windows *xtensa_user_windows_get(const struct xtensa_irq_base_save_area *bsa);

#ifdef CONFIG_USERSPACE
/**
 * @brief Check if a memory region is readable in privileged (kernel) mode.
 *
 * Given a memory region, return whether the current memory management
 * hardware configuration would allow the kernel to read that region.
 * Unlike arch_buffer_validate(), this does not require the region to be
 * accessible from user mode. It is used by arch_user_string_nlen() to
 * make sure the string can be examined without causing memory access
 * faults, as user mode accessibility is verified separately by the
 * syscall marshalling layer.
 *
 * @param addr start address of the buffer
 * @param size the size of the buffer
 *
 * @retval true if the region is readable in kernel mode
 * @retval false otherwise
 */
bool xtensa_buffer_is_kernel_readable(const void *addr, size_t size);

/**
 * @brief Safely take the length of a potentially bad string
 *
 * This should be called by arch_user_string_nlen() after we have verified
 * that the memory page(s) with the string have correct permission for
 * kernel mode access. This is simply to avoid infinite data TLB misses.
 * After that, the string might still fault when we try to count
 * the number of characters, which this function provides.
 *
 * @see arch_user_string_nlen
 *
 * @param s String to measure
 * @param maxsize Max length of the string
 * @param err_arg Error value to write
 * @return Length of the string, not counting NULL byte, up to maxsize
 */
size_t xtensa_user_string_nlen(const char *s, size_t maxsize, int *err_arg);
#endif /* CONFIG_USERSPACE */

/**
 * @}
 */

#endif /* ZEPHYR_ARCH_XTENSA_INCLUDE_XTENSA_INTERNAL_H_ */

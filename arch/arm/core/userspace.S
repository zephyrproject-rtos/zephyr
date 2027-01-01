/*
 * Userspace and service handler hooks
 *
 * Copyright (c) 2017 Linaro Limited
 * Copyright 2025-2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 */

#include <zephyr/toolchain.h>
#include <zephyr/linker/sections.h>
#include <offsets_short.h>
#include <zephyr/syscall.h>

#include <zephyr/arch/arm/exception.h>

#if defined(CONFIG_CPU_AARCH32_CORTEX_R)
#include <zephyr/arch/cpu.h>
#endif

_ASM_FILE_PROLOGUE

GTEXT(z_arm_userspace_enter)
GTEXT(z_arm_do_syscall)
GTEXT(arch_user_string_nlen)
GTEXT(z_arm_user_string_nlen_fault_start)
GTEXT(z_arm_user_string_nlen_fault_end)
GTEXT(z_arm_user_string_nlen_fixup)
GTEXT(z_syscall_exit_race1)
GTEXT(z_syscall_exit_race2)
GDATA(_kernel)

/* Imports */
GDATA(_k_syscall_table)

#if defined(CONFIG_USE_SWITCH)
#if defined(CONFIG_ARMV7_M_ARMV8_M_MAINLINE)
# define LOCK(reg)   mov reg, #_EXC_IRQ_DEFAULT_PRIO ; msr BASEPRI, reg
# define UNLOCK(reg) mov reg, #0 ; msr BASEPRI, reg
#else
# define LOCK(unused)   cpsid i
# define UNLOCK(unused) cpsie i
#endif
#else
# define LOCK(unused)
# define UNLOCK(unused)
#endif

#if defined(CONFIG_SYSCALL_RETURN_HOOK)
GTEXT(z_sig_handle)
#endif

/**
 *
 * User space entry function
 *
 * This function is the entry point to user mode from privileged execution.
 * The conversion is one way, and threads which transition to user mode do
 * not transition back later, unless they are doing system calls.
 *
 * The function is invoked as:
 * z_arm_userspace_enter(user_entry, p1, p2, p3,
 *                        stack_info.start, stack_info.size,
 *                        sp_is_priv);
 */
SECTION_FUNC(TEXT,z_arm_userspace_enter)
    /* move user_entry to lr */
    mov lr, r0

    LOCK(r0)

    /* load arguments from stack:
     *   r4 = user stack start
     *   r5 = user stack size
     *   r6 = sp_is_priv (1 if already on privileged stack)
     */
    pop {r4, r5, r6}

    /* get current thread pointer */
    ldr r0, =_kernel
    ldr r0, [r0, #_kernel_offset_to_current]

#if defined(CONFIG_ARMV6_M_ARMV8_M_BASELINE)
    /* move p1 to ip */
    mov ip, r1
    ldr r1, =_thread_offset_to_priv_stack_end
    ldr r0, [r0, r1]
    /* Restore p1 from ip */
    mov r1, ip
#elif defined(CONFIG_ARMV7_M_ARMV8_M_MAINLINE) \
    || defined(CONFIG_CPU_AARCH32_CORTEX_R)
    ldr r0, [r0, #_thread_offset_to_priv_stack_end]    /* privileged stack ptr */
#endif

    /* check if current stack is privileged and switch to it if not */
    cmp r6, #1
    beq 1f

#if defined(CONFIG_CPU_AARCH32_CORTEX_R) || defined(CONFIG_CPU_AARCH32_CORTEX_A)
    mov sp, r0
#else
    /* set stack to privileged stack
     *
     * Note [applies only when CONFIG_BUILTIN_STACK_GUARD is enabled]:
     * modifying PSP via MSR instruction is not subject to stack limit
     * checking, so we do not need to clear PSPLIM before setting PSP.
     * The operation is safe since, by design, the privileged stack is
     * located in memory higher than the default (user) thread stack.
     */
    msr PSP, r0
#endif

1:
    /* push thread args and entrypoint to stack */
    push {r1,r2,r3,lr}

#if defined(CONFIG_BUILTIN_STACK_GUARD)
    /* At this point the privileged stack is not yet protected by PSPLIM.
     * Since we have switched to the top of the privileged stack, we
     * are safe, as long as the stack can accommodate the maximum exception
     * stack frame.
     */
    ldr r1, =CONFIG_PRIVILEGED_STACK_SIZE
    sub r0, r0, r1 /* Calculate start of privileged stack */
    /* set stack pointer limit to the start of the privileged stack */
    msr PSPLIM, r0
#endif


    /* Re-program dynamic memory map.
     *
     * Important note:
     * z_arm_configure_dynamic_mpu_regions() may re-program the MPU Stack Guard
     * to guard the privileged stack for overflows (if building with option
     * CONFIG_MPU_STACK_GUARD). There is a risk of actually overflowing the
     * stack while doing the re-programming. We minimize the risk by placing
     * this function immediately after we have switched to the privileged stack
     * so that the whole stack area is available for this critical operation.
     *
     * Note that the risk for overflow is higher if using the normal thread
     * stack, since we do not control how much stack is actually left, when
     * user invokes z_arm_userspace_enter().
     */
    ldr r0, =_kernel
    ldr r0, [r0, #_kernel_offset_to_current]
    bl z_arm_configure_dynamic_mpu_regions

    /* clear the user stack area to clean out privileged data */
    /* from right past the guard right up to the end */
    mov r0, r4
    mov r2, r5
#ifdef CONFIG_INIT_STACKS
    ldr r1,=0xaaaaaaaa
#else
    eors r1, r1
#endif
    bl memset

    /* At this point:
     * r4 contains user stack start
     * r5 contains user stack size
     * calculate top of user stack in r0 (start+size)
     */
#if defined(CONFIG_ARMV6_M_ARMV8_M_BASELINE)
    adds r0, r4, r5
#elif defined(CONFIG_ARMV7_M_ARMV8_M_MAINLINE) \
    || defined(CONFIG_CPU_AARCH32_CORTEX_R)
    add r0, r4, r5
#endif

    /* pop remaining arguments from stack before switching stacks */
#if defined(CONFIG_ARMV6_M_ARMV8_M_BASELINE)
    /* Use r4 to pop lr, then restore r4 */
    mov ip, r4
    pop {r1,r2,r3,r4}
    mov lr, r4
    mov r4, ip
#elif defined(CONFIG_ARMV7_M_ARMV8_M_MAINLINE) \
    || defined(CONFIG_CPU_AARCH32_CORTEX_R)
    pop {r1,r2,r3,lr}
#endif

#if defined(CONFIG_CPU_AARCH32_CORTEX_R) || defined(CONFIG_CPU_AARCH32_CORTEX_A)
    /*
     * set stack to user stack.  We are in SYSTEM state, so r13 and r14 are
     * shared with USER state.  Interrupts stay masked until the switch to
     * user mode below.
     */
    cpsid i
    mov sp, r0
#else
#if defined(CONFIG_BUILTIN_STACK_GUARD)
    /*
     * Guard the default (user) stack until thread drops privileges.
     *
     * Notes:
     * PSPLIM is configured *before* PSP switches to the default (user) stack.
     * This is safe, since the user stack is located, by design, in a lower
     * memory area compared to the privileged stack.
     *
     * However, we need to prevent a context-switch to occur, because that
     * would re-configure PSPLIM to guard the privileged stack; we enforce
     * a PendSV locking for this purporse.
     *
     * Between PSPLIM update and PSP switch, the privileged stack will be
     * left un-guarded; this is safe, as long as the privileged stack is
     * large enough to accommodate a maximum exception stack frame.
     */

#ifndef CONFIG_USE_SWITCH
    /* Temporarily store current IRQ locking status in ip */
    mrs ip, BASEPRI
#endif
    push {r0, ip}

#ifndef CONFIG_USE_SWITCH
    /* Lock PendSV while reprogramming PSP and PSPLIM */
    mov r0, #_EXC_PENDSV_PRIO_MASK
    msr BASEPRI_MAX, r0
    isb
#endif

    /* Set PSPLIM to guard the thread's user stack. */
    msr PSPLIM, r4

    pop {r0, ip}
#endif

    /* set stack to user stack */
    msr PSP, r0
#endif

    UNLOCK(r0)
#if !defined(CONFIG_USE_SWITCH) && defined(CONFIG_BUILTIN_STACK_GUARD)
    /* Restore interrupt lock status */
    msr BASEPRI, ip
    isb
#endif

    /* restore r0 */
    mov r0, lr

#if defined(CONFIG_CPU_AARCH32_CORTEX_R)
    /* change processor mode to unprivileged, with all interrupts enabled. */
    msr CPSR_c, #MODE_USR
#else
    /* change processor mode to unprivileged */
#if defined(CONFIG_ARMV6_M_ARMV8_M_BASELINE)
    push {r0, r1, r2, r3}
    ldr r0, =_kernel
    ldr r0, [r0, #_kernel_offset_to_current]
    ldr r1, =_thread_offset_to_mode
    ldr r1, [r0, r1]
    movs r2, #1
    orrs r1, r1, r2
    mrs r3, CONTROL
    orrs r3, r3, r2
    mov ip, r3
    /* Store (unprivileged) mode in thread's mode state variable */
    ldr r2, =_thread_offset_to_mode
    str r1, [r0, r2]
#elif defined(CONFIG_ARMV7_M_ARMV8_M_MAINLINE)
    push {r0, r1}
    ldr r0, =_kernel
    ldr r0, [r0, #_kernel_offset_to_current]
    ldr r1, [r0, #_thread_offset_to_mode]
    orrs r1, r1, #1
    mrs ip, CONTROL
    orrs ip, ip, #1
    /* Store (unprivileged) mode in thread's mode state variable */
    str r1, [r0, #_thread_offset_to_mode]

#ifdef CONFIG_ARM_PAC_PER_THREAD
    /* Read thread's dedicated PAC key and since we are in unprivileged mode write them in the
     * unprivileged PAC key registers.
     * This needs to be done before we switch to unprivileged mode.
     */
    add r1, r0, #_thread_offset_to_pac_keys
    ldmia r1!, {r3-r6}
    msr  PAC_KEY_U_0, r3
    msr  PAC_KEY_U_1, r4
    msr  PAC_KEY_U_2, r5
    msr  PAC_KEY_U_3, r6
    clrm {r3-r6}
#endif
#endif
    dsb
    msr CONTROL, ip
#endif /* CONFIG_CPU_AARCH32_CORTEX_R */

    /* ISB is not strictly necessary here (stack pointer is not being
     * touched), but it's recommended to avoid executing pre-fetched
     * instructions with the previous privilege.
     */
    isb
#if defined(CONFIG_ARMV6_M_ARMV8_M_BASELINE)
    pop {r0, r1, r2, r3}
#elif defined(CONFIG_ARMV7_M_ARMV8_M_MAINLINE)
    pop {r0, r1}
#endif

    /* jump to z_thread_entry entry */
#if defined(CONFIG_ARMV6_M_ARMV8_M_BASELINE)
    push {r0, r1}
    ldr r0, =z_thread_entry
    mov ip, r0
    pop {r0, r1}
#elif defined(CONFIG_ARMV7_M_ARMV8_M_MAINLINE) \
    || defined(CONFIG_CPU_AARCH32_CORTEX_R)
    ldr ip, =z_thread_entry
#endif
    bx ip

/**
 *
 * Userspace system call function
 *
 * This function is used to do system calls from unprivileged code.  This
 * function is responsible for the following:
 * 1) Fixing up bad syscalls
 * 2) Dispatching the system call
 * 3) Restoring stack and calling back to the caller of the SVC
 *
 */
SECTION_FUNC(TEXT, z_arm_do_syscall)

    /* Note [when using MPU-based stack guarding]:
     * The function is executing in privileged mode. This implies that we
     * shall not be allowed to use the thread's default unprivileged stack,
     * (i.e push to or pop from it), to avoid a possible stack corruption.
     *
     * Rationale: since we execute in PRIV mode and no MPU guard
     * is guarding the end of the default stack, we won't be able
     * to detect any stack overflows.
     *
     * Note [when using built-in stack limit checking on ARMv8-M]:
     * At this point PSPLIM is already configured to guard the default (user)
     * stack, so pushing to the default thread's stack is safe.
     */
#if defined(CONFIG_CPU_AARCH32_CORTEX_R)
    /*
     * The SVC handler has already switched to the privileged stack.
     * Store the user SP and LR at the beginning of the priv stack.
     */
    ldr ip, =_kernel
    ldr ip, [ip, #_kernel_offset_to_current]
    ldr ip, [ip, #_thread_offset_to_sp_usr]
    push {ip, lr}
#endif

    /* Note (applies when using stack limit checking):
     * We do not need to lock IRQs after switching PSP to the privileged stack;
     * PSPLIM is guarding the default (user) stack, which, by design, is
     * located at *lower* memory area. Since we switch to the top of the
     * privileged stack we are safe, as long as the stack can accommodate
     * the maximum exception stack frame.
     */

    UNLOCK(ip)

#if defined(CONFIG_SYSCALL_RETURN_HOOK) && defined(CONFIG_SIGNAL)
    /* the return value and the call's body overwrite r0-r3: kept for a restart */
    push {r6, r7}
    ldr r7, =_kernel
    ldr r7, [r7, #_kernel_offset_to_current]
    ldr r6, =__thread_sig_user_args_in_OFFSET
    adds r7, r7, r6
    stmia r7!, {r0-r3}
    pop {r6, r7}
.L_dispatch:
#endif

    /*
     * r0-r5 contain arguments
     * r6 contains call_id
     * r8 contains original LR
     */
#if defined(CONFIG_ARMV6_M_ARMV8_M_BASELINE)
    /* save  r0, r1 to ip, lr */
    mov ip, r0
    mov lr, r1
    ldr r0, =K_SYSCALL_BAD
    cmp r6, r0
    bne valid_syscall

    /* BAD SYSCALL path */
    /* fixup stack frame on the privileged stack, adding ssf */
    mov r1, sp
    /* ssf is present in r1 (sp) */
    push {r1,lr}
    push {r4,r5}
    /* restore r0, r1 */
    mov r0, ip
    mov r1, lr
    b dispatch_syscall
valid_syscall:
    /* push ssf to privileged stack */
    mov r1, sp
    push {r1}
    /* push args to complete stack frame */
    push {r4,r5}

dispatch_syscall:
    /* original r0 is saved in ip */
    ldr r0, =_k_syscall_table
    lsls r6, #2
    add r0, r6
    ldr r0, [r0]	/* load table address */
#ifdef CONFIG_SYSCALL_RETURN_HOOK
    lsr r6, #2          /* preserve syscall id */
#endif
    /* swap ip and r0, restore r1 from lr */
    mov r1, ip
    mov ip, r0
    mov r0, r1
    mov r1, lr
    /* execute function from dispatch table */
    blx ip

    /* restore LR
     * r0 holds the return value and needs to be preserved
     */
    mov ip, r0
    mov r0, sp
    ldr r0, [r0,#16]
    mov lr, r0
    /* Restore r0 */
    mov r0, ip

#elif defined(CONFIG_ARMV7_M_ARMV8_M_MAINLINE) \
    || defined(CONFIG_CPU_AARCH32_CORTEX_R)
    ldr ip, =K_SYSCALL_BAD
    cmp r6, ip
    bne valid_syscall

    /* BAD SYSCALL path */
    /* fixup stack frame on the privileged stack, adding ssf */
    mov ip, sp
    push {r4,r5,ip,lr}
    b dispatch_syscall

valid_syscall:
    /* push args to complete stack frame */
    mov ip, sp
    push {r4,r5,ip}

dispatch_syscall:
    ldr ip, =_k_syscall_table
    lsl r6, #2
    add ip, r6
    ldr ip, [ip]	/* load table address */
#ifdef CONFIG_SYSCALL_RETURN_HOOK
    lsr r6, #2          /* preserve syscall id */
#endif

    /* execute function from dispatch table */
    blx ip

    /* restore LR */
    ldr lr, [sp,#16]
#endif

#ifdef CONFIG_SYSCALL_RETURN_HOOK
    /* restore stack pointer to its original location */
    pop {r4,r5,ip}

    ldr ip, =K_SYSCALL_K_SIG_ACTION
    cmp ip, r6
    beq .L_skip_k_sig_handle
    ldr ip, =K_SYSCALL_K_SIG_CURRENT
    cmp ip, r6
    beq .L_skip_k_sig_handle
    ldr ip, =K_SYSCALL_K_SIG_RETURN
    cmp ip, r6
    beq .L_do_sig_return_restore

    /* nothing to do for this thread: the common case */
    ldr r1, =_kernel
    ldr r1, [r1, #_kernel_offset_to_current]
    ldr r2, =__thread_sig_work_OFFSET
    ldr r1, [r1, r2]
    cmp r1, #0
    beq .L_skip_k_sig_handle

    /* Store LR into privileged stack */
    str lr, [sp,#4]
    /* Store R0 (syscall return value) into privileged stack */
    str r0, [sp,#8]
    /* Store PC (return address) into privileged stack from R8 */
    str r8, [sp,#12]

    /* Pass privileged stack to z_sig_handle() */
    mov r0, sp
    ldr ip, =z_sig_handle
    blx ip
    cmp r0, #0
    beq .L_do_sig_restore

    /*
     * z_sig_handle() redirected the return path into the signal trampoline. The trampoline
     * chain clobbers the callee-saved registers per the ABI and k_sig_return() resumes the
     * interrupted context without unwinding, so capture them now: at this point they still
     * hold the interrupted context's values.
     */
    ldr r0, =_kernel
    ldr r0, [r0, #_kernel_offset_to_current]
    ldr r1, =__thread_sig_user_s_OFFSET
    add r0, r0, r1
#if defined(CONFIG_ARMV6_M_ARMV8_M_BASELINE)
    stmia r0!, {r4-r7}
    mov r1, r8
    mov r2, r9
    mov r3, r10
    stmia r0!, {r1-r3}
    mov r1, r11
    str r1, [r0]
#else
    stmia r0, {r4-r11}
#endif
    b .L_do_sig_restore

.L_do_sig_return_restore:
    /* restore the callee-saved registers captured when the trampoline was entered */
    ldr r0, =_kernel
    ldr r0, [r0, #_kernel_offset_to_current]
    ldr r1, =__thread_sig_user_s_OFFSET
    add r0, r0, r1
#if defined(CONFIG_ARMV6_M_ARMV8_M_BASELINE)
    ldmia r0!, {r4-r7}
    ldmia r0!, {r1-r3}
    mov r8, r1
    mov r9, r2
    mov r10, r3
    ldr r1, [r0]
    mov r11, r1
#else
    ldmia r0, {r4-r11}
#endif

.L_do_sig_restore:
    /* Retore LR from privileged stack */
    ldr lr, [sp,#4]
    /* Restore R0 (syscall return value) from privileged stack */
    ldr r0, [sp,#8]
    /* Restore PC (return address) from privileged stack into R8 */
    ldr r8, [sp,#12]

#ifdef CONFIG_SIGNAL
    /* a restart (arch_sig_restart()): dispatch the call again as it was entered */
    ldr r1, =_kernel
    ldr r1, [r1, #_kernel_offset_to_current]
    ldr r2, =__thread_sig_user_redispatch_OFFSET
    ldr r3, [r1, r2]
    cmp r3, #0
    beq .L_no_redispatch
    movs r3, #0
    str r3, [r1, r2]
    ldr r2, =__thread_sig_user_args_in_OFFSET
    adds r1, r1, r2
    ldmia r1, {r0-r3}
    b .L_dispatch
.L_no_redispatch:
#endif

.L_skip_k_sig_handle:
#endif

    LOCK(ip)

#if defined(CONFIG_BUILTIN_STACK_GUARD)
    /*
     * Guard the default (user) stack until thread drops privileges.
     *
     * Notes:
     * PSPLIM is configured *before* PSP switches to the default (user) stack.
     * This is safe, since the user stack is located, by design, in a lower
     * memory area compared to the privileged stack.
     *
     * However, we need to prevent a context-switch to occur, because that
     * would re-configure PSPLIM to guard the privileged stack; we enforce
     * a PendSV locking for this purporse.
     *
     * Between PSPLIM update and PSP switch, the privileged stack will be
     * left un-guarded; this is safe, as long as the privileged stack is
     * large enough to accommodate a maximum exception stack frame.
     */

#ifndef CONFIG_USE_SWITCH
    /* Temporarily store current IRQ locking status in r2 */
    mrs r2, BASEPRI

    /* Lock PendSV while reprogramming PSP and PSPLIM */
    mov r3, #_EXC_PENDSV_PRIO_MASK
    msr BASEPRI_MAX, r3
    isb
#endif

    /* Set PSPLIM to guard the thread's user stack. */
    ldr r3, =_kernel
    ldr r3, [r3, #_kernel_offset_to_current]
    ldr r3, [r3, #_thread_offset_to_stack_info_start]    /* stack_info.start */
    msr PSPLIM, r3
#endif

#if defined(CONFIG_ARMV6_M_ARMV8_M_BASELINE)
    /* set stack back to unprivileged stack */
    mov ip, r0
    mov r0, sp
#ifdef CONFIG_SYSCALL_RETURN_HOOK
    ldr r0, [r0]
#else
    ldr r0, [r0,#12]
#endif
    msr PSP, r0
    /* Restore r0 */
    mov r0, ip

#elif defined(CONFIG_ARMV7_M_ARMV8_M_MAINLINE)
    /* set stack back to unprivileged stack */
#ifdef CONFIG_SYSCALL_RETURN_HOOK
    ldr ip, [sp]
#else
    ldr ip, [sp,#12]
#endif
    msr PSP, ip
#endif

#if !defined(CONFIG_USE_SWITCH) && defined(CONFIG_BUILTIN_STACK_GUARD)
    /* Restore interrupt lock status */
    msr BASEPRI, r2
    isb
#endif

    push {r0, r1}
#if defined(CONFIG_ARMV6_M_ARMV8_M_BASELINE)
    push {r2, r3}
    ldr r0, =_kernel
    ldr r0, [r0, #_kernel_offset_to_current]
    ldr r2, =_thread_offset_to_mode
    ldr r1, [r0, r2]
    movs r3, #1
    orrs r1, r1, r3
    /* Store (unprivileged) mode in thread's mode state variable */
    str r1, [r0, r2]
    dsb
    /* drop privileges by setting bit 0 in CONTROL */
    mrs r2, CONTROL
    orrs r2, r2, r3

    msr CONTROL, r2
    pop {r2, r3}
#elif defined(CONFIG_ARMV7_M_ARMV8_M_MAINLINE) \
    || defined(CONFIG_CPU_AARCH32_CORTEX_R)
    ldr r0, =_kernel
    ldr r0, [r0, #_kernel_offset_to_current]
    ldr r1, [r0, #_thread_offset_to_mode]
    orrs r1, r1, #1
    /* Store (unprivileged) mode in thread's mode state variable */
    str r1, [r0, #_thread_offset_to_mode]
    dsb

#if defined(CONFIG_ARMV7_M_ARMV8_M_MAINLINE)
    /* drop privileges by setting bit 0 in CONTROL */
    mrs ip, CONTROL
    orrs ip, ip, #1

    /* drop lock immediately before setting CONTROL, see comments in arm-m-switch.c */
    UNLOCK(r0)
z_syscall_exit_race1:
    msr CONTROL, ip
z_syscall_exit_race2:
#else
    UNLOCK(r0)
#endif
#endif

    /* ISB is not strictly necessary here (stack pointer is not being
     * touched), but it's recommended to avoid executing pre-fetched
     * instructions with the previous privilege.
     */
    isb
    pop {r0, r1}

#if defined(CONFIG_ARMV6_M_ARMV8_M_BASELINE)
  /* Zero out volatile (caller-saved) registers so as to not leak state from
   * kernel mode. The C calling convention for the syscall handler will
   * restore the others to original values.
   */
   movs r2, #0
   movs r3, #0

   /*
    * return back to original function that called SVC, add 1 to force thumb
    * mode
    */

    /* Save return value temporarily to ip */
    mov ip, r0

    mov r0, r8
    movs r1, #1
    orrs r0, r0, r1

    /* swap ip, r0 */
    mov r1, ip
    mov ip, r0
    mov r0, r1
    movs r1, #0
#elif defined(CONFIG_ARMV7_M_ARMV8_M_MAINLINE)

    /* Zero out volatile (caller-saved) registers so as to not leak state from
     * kernel mode. The C calling convention for the syscall handler will
     * restore the others to original values.
     */
    mov r1, #0
    mov r2, #0
    mov r3, #0

    /*
     * return back to original function that called SVC, add 1 to force thumb
     * mode
     */
    mov ip, r8
    orrs ip, ip, #1
#elif defined(CONFIG_CPU_AARCH32_CORTEX_R)
    /*
     * Restore user stack pointer.  Interrupts stay masked until the switch
     * to user mode below.
     */
    cpsid i
    ldr ip, [sp,#12]
    mov sp, ip

    /* Zero out volatile (caller-saved) registers so as to not leak state from
     * kernel mode. The C calling convention for the syscall handler will
     * restore the others to original values.
     */
    mov r1, #0
    mov r2, #0
    mov r3, #0

    /*
     * return back to original function that called SVC, and re-enable IRQs
     */
    mov ip, r8
    cpsie i, #MODE_USR
#endif

    bx ip

#ifdef CONFIG_SIGNAL
/*
 * A thread killed in user mode resumes here, in user mode, and enters the kernel to end.
 */
GTEXT(z_sig_fault_entry)
SECTION_FUNC(TEXT, z_sig_fault_entry)
    ldr r6, =K_SYSCALL_K_SIG_FAULT
    svc #_SVC_CALL_SYSTEM_CALL
    b z_sig_fault_entry
#endif /* CONFIG_SIGNAL */

/*
 * size_t arch_user_string_nlen(const char *s, size_t maxsize, int *err_arg)
 */
SECTION_FUNC(TEXT, arch_user_string_nlen)
    push {r0, r1, r2, r4, r5, lr}

    /* sp+4 is error value, init to -1 */
#if defined(CONFIG_ARMV6_M_ARMV8_M_BASELINE) \
    || defined(CONFIG_CPU_AARCH32_CORTEX_R)
    ldr r3, =-1
#elif defined(CONFIG_ARMV7_M_ARMV8_M_MAINLINE)
    mov.w r3, #-1
#endif
    str	r3, [sp, #4]

    /* Perform string length calculation */
    movs r3, #0		/* r3 is the counter */

strlen_loop:
    cmp r3, r1
    beq strlen_done
z_arm_user_string_nlen_fault_start:
    /* r0 contains the string. r5 = *(r0 + r3]). This could fault. */
    ldrb r5, [r0, r3]

z_arm_user_string_nlen_fault_end:
#if defined(CONFIG_CPU_AARCH32_CORTEX_R)
    cmp r5, #0
    beq strlen_done

    adds r3, #1
    b strlen_loop
#else
#if defined(CONFIG_ARMV6_M_ARMV8_M_BASELINE)
    cmp r5, #0
    beq strlen_done
#elif defined(CONFIG_ARMV7_M_ARMV8_M_MAINLINE)
    cbz	r5, strlen_done
#endif
    adds r3, #1
    b.n	strlen_loop
#endif

strlen_done:
    /* Move length calculation from r3 to r0 (return value register) */
    mov	r0, r3

    /* Clear error value since we succeeded */
    movs r1, #0
    str	r1, [sp, #4]

z_arm_user_string_nlen_fixup:
    /* Write error value to err pointer parameter */
    ldr	r1, [sp, #4]
    str	r1, [r2, #0]

    add	sp, #12
    pop	{r4, r5, pc}

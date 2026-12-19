/*
 * Copyright (c) 2026 BayLibre SAS
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Context switch macros for PendSV and the SVC of arch_switch().
 *
 * A suspended thread is an exception frame with r4-r11 stored right
 * below it, and s16-s31 below those when the thread has an FP context.
 * PendSV saves a thread from the frame the hardware pushed on its stack.
 * arch_switch() saves a thread in thread mode, in the same format.  The
 * switch handle points to the lowest of these, with bit 0 set when the
 * thread needs an exception return to resume: a thread saved by PendSV,
 * or a new thread.
 */

/* Complement of the EXC_RETURN value for thread mode, PSP, basic frame:
 * 0xffffffbc in Non-secure firmware, 0xfffffffd otherwise
 */
#if defined(CONFIG_ARM_NONSECURE_FIRMWARE)
#define ARM_M_EXC_RETURN_THREAD_INV 0x43
#else
#define ARM_M_EXC_RETURN_THREAD_INV 0x2
#endif

#if defined(CONFIG_USERSPACE) || defined(CONFIG_MPU_STACK_GUARD) || \
	defined(CONFIG_THREAD_LOCAL_STORAGE) || defined(CONFIG_BUILTIN_STACK_GUARD) || \
	defined(CONFIG_INSTRUMENT_THREAD_SWITCHING)
#define ARM_M_SWITCH_HOOK
#endif

/*
 * switch_out: \sp = PSP, lr = EXC_RETURN of the outgoing thread, and
 * with CONFIG_ARM_STORE_EXC_RETURN, r2 = the outgoing thread.
 * Leaves the switch handle in \sp.
 */
.macro switch_out sp
    stmdb \sp!, {r4-r11}
#if defined(CONFIG_ARM_STORE_EXC_RETURN)
    strb lr, [r2, #_thread_offset_to_mode_exc_return]
#endif
#if defined(CONFIG_FPU_SHARING)
    tst lr, #_EXC_RETURN_FTYPE_Msk
    it eq
    vstmdbeq \sp!, {s16-s31} /* also stores the lazily stacked s0-s15 */
#endif
.endm

/*
 * switch_in: r0 = switch handle of _current, and with
 * ARM_M_SWITCH_HOOK, r3 = 1 to skip arm_m_switch_hook() when _current
 * did not change, 0 otherwise.
 * Without CONFIG_ARM_STORE_EXC_RETURN, every thread returns with the
 * EXC_RETURN value for thread mode, PSP and a basic frame, which lr
 * already holds if \lr_ok is 1.
 * Ends with the exception return.
 */
.macro switch_in lr_ok
    and r2, r0, #1 /* clear: saved by arch_switch() */
    bic r0, r0, #1
#if defined(CONFIG_ARM_STORE_EXC_RETURN)
    ldr r1, =_kernel
    ldr r1, [r1, #_kernel_offset_to_current]
    ldrsb lr, [r1, #_thread_offset_to_mode_exc_return]
#else
.if \lr_ok == 0
    mvn lr, #ARM_M_EXC_RETURN_THREAD_INV
.endif
#endif
#if defined(CONFIG_FPU_SHARING)
    tst lr, #_EXC_RETURN_FTYPE_Msk
    bne 1f
    vldmia r0!, {s16-s31}
    b 2f
1:
    /* No FP context: don't leak the previous FPSCR */
    mov r1, #0
    vmsr fpscr, r1
2:
#endif
    ldm r0!, {r4-r11}
#if defined(CONFIG_BUILTIN_STACK_GUARD)
    /* The new PSP may be below the old limit.  arm_m_switch_hook() sets
     * the limit of a new _current, and the same thread keeps its own.
     */
    cmp r3, #1
    beq 5f
    mov r1, #0
    msr PSPLIM, r1
5:
#endif
    msr PSP, r0
#if defined(ARM_M_SWITCH_HOOK)
    cmp r3, #1
    beq 3f
    push {r2, lr}
    bl arm_m_switch_hook
    pop {r2, lr}
3:
#endif
#if defined(CONFIG_ARM_PAC_PER_THREAD)
    /* After arm_m_switch_hook(), whose PAC used the previous key */
    ldr r12, =_kernel
    ldr r12, [r12, #_kernel_offset_to_current]
    add r12, r12, #_thread_offset_to_pac_keys
    ldm r12, {r0, r1, r3, r12}
    msr PAC_KEY_P_0, r0
    msr PAC_KEY_P_1, r1
    msr PAC_KEY_P_2, r3
    msr PAC_KEY_P_3, r12
#if defined(CONFIG_USERSPACE)
    msr PAC_KEY_U_0, r0
    msr PAC_KEY_U_1, r1
    msr PAC_KEY_U_2, r3
    msr PAC_KEY_U_3, r12
#endif
#endif
    /* arch_switch() returns with interrupts locked: keep the BASEPRI
     * PendSV set for a thread saved there
     */
    cbz r2, 4f
    movs r1, #0
    msr BASEPRI, r1
4:
    bx lr
.endm

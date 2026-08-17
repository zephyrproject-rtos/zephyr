/*
 * Copyright (c) 2010-2014 Wind River Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Kernel structure member offset definition file
 *
 * This module is responsible for the generation of the absolute symbols whose
 * value represents the member offsets for various IA-32 structures.
 *
 * All of the absolute symbols defined by this module will be present in the
 * final kernel ELF image (due to the linker's reference to the _OffsetAbsSyms
 * symbol).
 *
 * INTERNAL
 * It is NOT necessary to define the offset for every member of a structure.
 * Typically, only those members that are accessed by assembly language routines
 * are defined; however, it doesn't hurt to define all fields for the sake of
 * completeness.
 */

/* list of headers that define whose structure offsets will be generated */

#ifndef _X86_OFFSETS_INC_
#define _X86_OFFSETS_INC_

#include <zephyr/arch/x86/mmustructs.h>

#if defined(CONFIG_LAZY_FPU_SHARING)
GEN_OFFSET_SYM(_thread_arch_t, excNestCount);
#endif

#if defined(CONFIG_FPU_SHARING)
GEN_OFFSET_SYM(_kernel_t, cpus);
GEN_OFFSET_SYM(_cpu_t, arch);
GEN_OFFSET_SYM(_cpu_arch_t, fpu_owner);
#endif

#ifdef CONFIG_USERSPACE
GEN_OFFSET_SYM(_thread_arch_t, psp);
#ifdef CONFIG_PROCESS_VM
GEN_OFFSET_SYM(_thread_arch_t, fork_esi);
#endif
#ifdef CONFIG_SYSCALL_RETURN_HOOK
GEN_OFFSET_SYM(_thread_arch_t, sig_eax);

GEN_ABSOLUTE_SYM(__thread_sig_work_OFFSET,
		 offsetof(struct k_thread, base.sig.work));
GEN_ABSOLUTE_SYM(__thread_sig_user_s_OFFSET,
		 offsetof(struct k_thread, base.sig.user.s));
#ifdef CONFIG_SIGNAL
GEN_ABSOLUTE_SYM(__thread_sig_killed_OFFSET, offsetof(struct k_thread, base.sig.killed));
#endif /* CONFIG_SIGNAL */
#endif
#ifndef CONFIG_X86_COMMON_PAGE_TABLE
GEN_OFFSET_SYM(_thread_arch_t, ptables);
#endif
#endif

GEN_OFFSET_SYM(_thread_arch_t, preempFloatReg);

#ifdef CONFIG_HW_SHADOW_STACK
GEN_OFFSET_SYM(_thread_arch_t, shstk_addr);
GEN_OFFSET_SYM(_thread_arch_t, shstk_size);
GEN_OFFSET_SYM(_thread_arch_t, shstk_base);

GEN_OFFSET_SYM(_kernel_t, cpus);
GEN_OFFSET_SYM(_cpu_t, arch);
GEN_OFFSET_SYM(_cpu_arch_t, shstk_addr);
GEN_OFFSET_SYM(_cpu_arch_t, shstk_size);
GEN_OFFSET_SYM(_cpu_arch_t, shstk_base);
#endif

/**
 * size of the struct k_thread structure sans save area for floating
 * point regs
 */

GEN_ABSOLUTE_SYM(_K_THREAD_NO_FLOAT_SIZEOF,
		 sizeof(struct k_thread) - sizeof(tPreempFloatReg));

GEN_OFFSET_SYM(_callee_saved_t, esp);

/* struct arch_esf structure member offsets */
GEN_OFFSET_STRUCT(arch_esf, eflags);
#endif /* _X86_OFFSETS_INC_ */

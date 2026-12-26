/*
 * Copyright (c) 2017 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Per-arch thread definition
 *
 * This file contains definitions for
 *
 *  struct _thread_arch
 *  struct _callee_saved
 *
 * necessary to instantiate instances of struct k_thread.
 */

#ifndef ZEPHYR_INCLUDE_ARCH_RISCV_THREAD_H_
#define ZEPHYR_INCLUDE_ARCH_RISCV_THREAD_H_

#ifndef _ASMLANGUAGE
#include <stdbool.h>
#include <zephyr/types.h>

/*
 * The following structure defines the list of registers that need to be
 * saved/restored when a context switch occurs.
 */
struct _callee_saved {
	unsigned long sp;	/* Stack pointer, (x2 register) */
	unsigned long ra;	/* return address */

	unsigned long s0;	/* saved register/frame pointer */
	unsigned long s1;	/* saved register */
#if !defined(CONFIG_RISCV_ISA_RV32E)
	unsigned long s2;	/* saved register */
	unsigned long s3;	/* saved register */
	unsigned long s4;	/* saved register */
	unsigned long s5;	/* saved register */
	unsigned long s6;	/* saved register */
	unsigned long s7;	/* saved register */
	unsigned long s8;	/* saved register */
	unsigned long s9;	/* saved register */
	unsigned long s10;	/* saved register */
	unsigned long s11;	/* saved register */
#endif
};
typedef struct _callee_saved _callee_saved_t;

#if !defined(RV_FP_TYPE)
#ifdef CONFIG_CPU_HAS_FPU_DOUBLE_PRECISION
#define RV_FP_TYPE uint64_t
#else
#define RV_FP_TYPE uint32_t
#endif
#endif

struct z_riscv_fp_context {
	RV_FP_TYPE fa0, fa1, fa2, fa3, fa4, fa5, fa6, fa7;
	RV_FP_TYPE ft0, ft1, ft2, ft3, ft4, ft5, ft6, ft7, ft8, ft9, ft10, ft11;
	RV_FP_TYPE fs0, fs1, fs2, fs3, fs4, fs5, fs6, fs7, fs8, fs9, fs10, fs11;
	uint32_t fcsr;
};
typedef struct z_riscv_fp_context z_riscv_fp_context_t;

#ifdef CONFIG_RISCV_VECTOR
struct z_riscv_vector_context {
	unsigned long vstart;
	unsigned long vl;
	unsigned long vtype;
	unsigned long vcsr;
	uint8_t vregs[32 * (CONFIG_RISCV_VECTOR_VLEN_MAX / 8)];
};
typedef struct z_riscv_vector_context z_riscv_vector_context_t;

/* Value of _thread_arch.vector_cpu if the context is not live on any CPU */
#define Z_RISCV_VECTOR_CPU_NONE UINT8_MAX
#endif

#ifdef CONFIG_RISCV_HAS_CUSTOM_THREAD_CONTEXT
#include <custom_thread_context.h>
#ifdef RISCV_CUSTOM_THREAD_ALIGNMENT
#define ARCH_DYNAMIC_OBJ_K_THREAD_ALIGNMENT RISCV_CUSTOM_THREAD_ALIGNMENT
#endif
#endif

struct _thread_arch {
#ifdef CONFIG_FPU_SHARING
	struct z_riscv_fp_context saved_fp_context;
	bool fpu_recently_used;
	uint8_t exception_depth;
#endif
#ifdef CONFIG_RISCV_VECTOR
	uint8_t vector_cpu;
	struct z_riscv_vector_context saved_vector_context;
#endif
#ifdef CONFIG_RISCV_HAS_CUSTOM_THREAD_CONTEXT
	RISCV_CUSTOM_THREAD_MEMBERS;
#endif
#ifdef CONFIG_USERSPACE
	unsigned long priv_stack_start;
	unsigned long u_mode_pmpaddr_regs[CONFIG_PMP_SLOTS];
	unsigned long u_mode_pmpcfg_regs[CONFIG_PMP_SLOTS / (__riscv_xlen / 8)];
	unsigned int u_mode_pmp_domain_offset;
	unsigned int u_mode_pmp_end_index;
	unsigned int u_mode_pmp_update_nr;
#endif
#ifdef CONFIG_PMP_KERNEL_MODE_DYNAMIC
	unsigned int m_mode_pmp_end_index;
	unsigned long m_mode_pmpaddr_regs[CONFIG_PMP_SLOTS];
	unsigned long m_mode_pmpcfg_regs[CONFIG_PMP_SLOTS / (__riscv_xlen / 8)];
#endif
#ifdef CONFIG_RISCV_MMU
	uintptr_t satp; /* SATP value for this thread's address space */
#endif
#if defined(CONFIG_CPP) && !defined(CONFIG_FPU_SHARING) && !defined(CONFIG_USERSPACE) && \
	!defined(CONFIG_PMP_STACK_GUARD) && !defined(CONFIG_RISCV_MMU)
	/* Empty struct has size 0 in C, size 1 in C++. Force them to be the same. */
	uint8_t unused_cpp_size_compatibility;
#endif
};

#if defined(CONFIG_CPP)
BUILD_ASSERT(sizeof(struct _thread_arch) >= 1);
#endif

typedef struct _thread_arch _thread_arch_t;

#ifdef CONFIG_USERSPACE
/* Exported accessor for the per-thread user-mode flag, used by
 * arch_is_user_context() so loadable extensions can resolve it.
 */
#ifdef __cplusplus
extern "C" {
#endif

extern bool z_riscv_thread_is_user_mode(void);

#ifdef __cplusplus
}
#endif
#endif

#endif /* _ASMLANGUAGE */

#endif /* ZEPHYR_INCLUDE_ARCH_RISCV_THREAD_H_ */

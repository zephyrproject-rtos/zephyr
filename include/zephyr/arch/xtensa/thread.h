/*
 * Copyright (c) 2021 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_ARCH_XTENSA_THREAD_H_
#define ZEPHYR_INCLUDE_ARCH_XTENSA_THREAD_H_

#include <stdint.h>
#ifndef _ASMLANGUAGE

#ifdef CONFIG_XTENSA_MPU
#include <zephyr/arch/xtensa/mpu.h>
#endif

#ifdef CONFIG_XTENSA_LAZY_CP_SHARING
#include <zephyr/arch/xtensa/cp_sharing.h>
#endif

#ifdef CONFIG_XTENSA_LIBC
#include <sys/reent.h>
#endif

/* Xtensa doesn't use these structs, but Zephyr core requires they be
 * defined so they can be included in struct _thread_base.  Dummy
 * field exists for sizeof compatibility with C++.
 */

struct _callee_saved {
	char dummy;
};

typedef struct _callee_saved _callee_saved_t;

struct _thread_arch {
	uint32_t last_cpu;
#ifdef CONFIG_USERSPACE

#ifdef CONFIG_XTENSA_MMU
	uint32_t *ptables;
#endif

#ifdef CONFIG_XTENSA_MPU
	/* Pointer to the memory domain's MPU map. */
	struct xtensa_mpu_map *mpu_map;
#endif

	/* Initial privilege mode stack pointer when doing a system call.
	 * Un-set for surpervisor threads.
	 */
	uint8_t *psp;

	/* Stashed PS value used to restore PS when restoring from
	 * context switching or returning from non-nested interrupts.
	 */
	uint32_t return_ps;
#endif

#ifdef CONFIG_XTENSA_LAZY_CP_SHARING
	/* A non-BSA region is required for lazy save/restore */
#ifdef CONFIG_XTENSA_CP1_SHARING
	uint8_t cp1_regs[XCHAL_CP1_SA_SIZE] __aligned(XCHAL_CP1_SA_ALIGN);
#endif
#ifdef CONFIG_XTENSA_CP2_SHARING
	uint8_t cp2_regs[XCHAL_CP2_SA_SIZE] __aligned(XCHAL_CP2_SA_ALIGN);
#endif
#ifdef CONFIG_XTENSA_CP3_SHARING
	uint8_t cp3_regs[XCHAL_CP3_SA_SIZE] __aligned(XCHAL_CP3_SA_ALIGN);
#endif
#ifdef CONFIG_XTENSA_CP4_SHARING
	uint8_t cp4_regs[XCHAL_CP4_SA_SIZE] __aligned(XCHAL_CP4_SA_ALIGN);
#endif
#ifdef CONFIG_XTENSA_CP5_SHARING
	uint8_t cp5_regs[XCHAL_CP5_SA_SIZE] __aligned(XCHAL_CP5_SA_ALIGN);
#endif
#ifdef CONFIG_XTENSA_CP6_SHARING
	uint8_t cp6_regs[XCHAL_CP6_SA_SIZE] __aligned(XCHAL_CP6_SA_ALIGN);
#endif
#ifdef CONFIG_XTENSA_CP7_SHARING
	uint8_t cp7_regs[XCHAL_CP7_SA_SIZE] __aligned(XCHAL_CP7_SA_ALIGN);
#endif
#endif

#ifdef CONFIG_XTENSA_LIBC
	struct _reent reent;
#endif
};

typedef struct _thread_arch _thread_arch_t;

#endif /* _ASMLANGUAGE */

#endif /* ZEPHYR_INCLUDE_ARCH_XTENSA_THREAD_H_ */

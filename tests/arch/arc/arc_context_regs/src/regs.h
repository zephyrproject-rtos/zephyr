/*
 * Copyright (c) 2026 MIPS Holding Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ARC_CONTEXT_REGS_H_
#define ARC_CONTEXT_REGS_H_

/*
 * With TLS, GCC keeps the thread pointer in r26 on ARCv2 and in r30 on ARCv3. C code may
 * use it at any time, also in an interrupt, so the test does not change it. It only checks
 * that the thread pointer still points to the TLS area of the thread. MWDT has no thread
 * pointer register.
 */
#if defined(CONFIG_THREAD_LOCAL_STORAGE) && !defined(__CCAC__)
#ifdef CONFIG_ISA_ARCV3
#define REGS_R30_IS_TP 1
#else
#define REGS_R26_IS_TP 1
#endif
#endif

#ifndef _ASMLANGUAGE
#include <stdint.h>

/*
 * Put value in the registers, wait until regs_stop is set, then store the registers in regs.
 * With regs_yield set, a user thread calls k_yield() through a system call while it waits.
 */
void regs_spin(uintptr_t value, uintptr_t *regs);

/* Put value in the caller-saved registers, the ones that a called function may change */
void regs_fill_caller_saved(uintptr_t value);

extern volatile uint32_t regs_stop;
extern volatile uint32_t regs_yield;
#endif /* !_ASMLANGUAGE */

#endif /* ARC_CONTEXT_REGS_H_ */

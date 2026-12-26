/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Architecture specific access to the FP control/status state, and the values
 * used to dirty it. Supporting another architecture only requires a new block
 * here.
 *
 * The control state is exposed as a uint64_t (RISC-V: fcsr, ARM64: FPSR in the
 * upper half and FPCR in the lower half).
 */

#ifndef FPU_THREAD_REUSE_CTRL_H_
#define FPU_THREAD_REUSE_CTRL_H_

#include <stdint.h>

#include <zephyr/toolchain.h>

/* 1.0f / 3.0f rounded to nearest-even, the result with the default rounding mode */
#define ONE_THIRD_RNE	0x3eaaaaabU

#if defined(CONFIG_RISCV)

/* frm = RTZ (1) and fflags.NX set */
#define CTRL_DIRTY	UINT64_C(0x21)
#define CTRL_DEFAULT	UINT64_C(0)

static inline uint64_t ctrl_read(void)
{
	unsigned long v;

	__asm__ volatile("csrr %0, fcsr" : "=r"(v));
	return (uint64_t)v;
}

static inline void ctrl_write(uint64_t v)
{
	unsigned long r = (unsigned long)v;

	__asm__ volatile("csrw fcsr, %0" : : "r"(r));
}

#elif defined(CONFIG_ARM64)

/* FPCR.RMode = RZ and FPSR.IXC set */
#define CTRL_DIRTY	((UINT64_C(0x10) << 32) | UINT64_C(0xc00000))
#define CTRL_DEFAULT	UINT64_C(0)

static inline uint64_t ctrl_read(void)
{
	uint64_t fpsr, fpcr;

	__asm__ volatile("mrs %0, fpsr\n\tmrs %1, fpcr" : "=r"(fpsr), "=r"(fpcr));
	return (fpsr << 32) | fpcr;
}

static inline void ctrl_write(uint64_t v)
{
	__asm__ volatile("msr fpsr, %0\n\tmsr fpcr, %1" : : "r"(v >> 32), "r"(v & UINT32_MAX));
}

#else
#error "Architecture not supported for this test"
#endif

#endif /* FPU_THREAD_REUSE_CTRL_H_ */

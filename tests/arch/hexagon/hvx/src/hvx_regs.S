/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/toolchain.h>
#include <zephyr/linker/sections.h>
#include <zephyr/arch/hexagon/thread.h>

GTEXT(hvx_test_fill)
GTEXT(hvx_test_dump)

#define HVX_VREGS 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15, \
		  16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31

#ifdef HEXAGON_HVX_QFEXT
#define HVX_VLEN 128
#define NUM_QREGS 4
/* Bit 0 of each byte, rotated to bit n % 8 for Vn */
#define BYTE_BIT0 0x01010101

#define HVX_VREGS_BUT_V31 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15, \
			  16,17,18,19,20,21,22,23,24,25,26,27,28,29,30
#endif

/*
 * void hvx_test_fill(uint32_t seed);
 * Vn = splat(seed + n), Qj = vand(V0, 0x01010101 << j).
 * With qfext, each byte of Vn (n < 31) has its qfext bit set from bit
 * n % 8 of that byte, and V31 has the qfext bits of V30.
 */
SECTION_FUNC(TEXT, hvx_test_fill)
	.irp n, HVX_VREGS
	{
		v\n = vsplat(r0)
		r0 = add(r0, #1)
	}
	.endr
#ifdef HEXAGON_HVX_QFEXT
	r1 = ##BYTE_BIT0
	.irp n, HVX_VREGS_BUT_V31
	v31.x = vsetqfext(v\n, r1)
	v\n = vmerge(v31.x, v\n\().w)
	r1 = rol(r1, #1)
	.endr
	r0 = add(r0, #-1)
	v31 = vsplat(r0)
	v31 = vmerge(v30.x, v31.w)
#endif
	r1 = ##0x01010101
	{
		q0 = vand(v0, r1)
		r1 = ##0x02020202
	}
	{
		q1 = vand(v0, r1)
		r1 = ##0x04040404
	}
	{
		q2 = vand(v0, r1)
		r1 = ##0x08080808
	}
	q3 = vand(v0, r1)
	jumpr r31

/*
 * void hvx_test_dump(void *buf);
 * Store V0-V31, then Q0-Q3 expanded to 0x00/0xff bytes, 36 vectors in all.
 * With qfext, the qfext bits of V0-V31 follow, expanded the same way.
 */
SECTION_FUNC(TEXT, hvx_test_dump)
	.irp n, HVX_VREGS
	vmem(r0++#1) = v\n
	.endr
	r1 = #-1
#ifdef HEXAGON_HVX_QFEXT
	/* Before V0 is reused for Q0-Q3 */
	r2 = add(r0, #(NUM_QREGS * HVX_VLEN))
	.irp n, HVX_VREGS
	v0 = vgetqfext(v\n\().x, r1)
	vmem(r2++#1) = v0
	.endr
#endif
	v0 = vand(q0, r1)
	vmem(r0++#1) = v0
	v0 = vand(q1, r1)
	vmem(r0++#1) = v0
	v0 = vand(q2, r1)
	vmem(r0++#1) = v0
	v0 = vand(q3, r1)
	vmem(r0++#1) = v0
	jumpr r31

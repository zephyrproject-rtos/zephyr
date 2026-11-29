/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/toolchain.h>
#include <zephyr/linker/sections.h>

GTEXT(hvx_test_fill)
GTEXT(hvx_test_dump)

#define HVX_VREGS 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15, \
		  16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31

/*
 * void hvx_test_fill(uint32_t seed);
 * Vn = splat(seed + n), Qj = vand(V0, 0x01010101 << j).
 */
SECTION_FUNC(TEXT, hvx_test_fill)
	.irp n, HVX_VREGS
	{
		v\n = vsplat(r0)
		r0 = add(r0, #1)
	}
	.endr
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
 */
SECTION_FUNC(TEXT, hvx_test_dump)
	.irp n, HVX_VREGS
	vmem(r0++#1) = v\n
	.endr
	r1 = #-1
	v0 = vand(q0, r1)
	vmem(r0++#1) = v0
	v0 = vand(q1, r1)
	vmem(r0++#1) = v0
	v0 = vand(q2, r1)
	vmem(r0++#1) = v0
	v0 = vand(q3, r1)
	vmem(r0++#1) = v0
	jumpr r31

/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Save, restore and clear the HVX registers of the current context
 * (the one SSR.XA points at, with XE=1).
 *
 * The buffer is a struct _hvx_context: V0-V31, on v79+ four vectors of
 * qfloat extension bits, then one vector with Q0-Q3 packed into bits 0-3
 * of each byte, vector aligned.
 */

#include <zephyr/toolchain.h>
#include <zephyr/linker/sections.h>
#include <zephyr/arch/hexagon/thread.h>
#include <offsets_short.h>

GTEXT(z_hexagon_hvx_save)
GTEXT(z_hexagon_hvx_restore)
GTEXT(z_hexagon_hvx_zero)

#define HVX_VREGS 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15, \
		  16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31

/*
 * Q registers can't be loaded or stored, only converted to and from a V
 * register with vand. Q<n> goes to bit n of every byte, so all four fit
 * in one vector. QBIT(n) is that bit repeated in each byte of a word.
 */
#define QBIT(n) (0x01010101 << (n))

/* v0 |= Q<n> as bit n of each byte */
.macro q_to_v0 n
	r2 = ##QBIT(\n)
	v0 |= vand(q\n, r2)
.endm

/* Q<n> = bit n of each byte of v0 */
.macro v0_to_q n
	r2 = ##QBIT(\n)
	q\n = vand(v0, r2)
.endm

#ifdef HEXAGON_HVX_QFEXT
/*
 * Each V register has one qfloat extension bit per byte, which vmem
 * doesn't store. vgetqfext and vsetqfext move them to and from bit n of
 * each byte of another vector, so eight registers fit in one.
 */
#define QFEXT_REGS_PER_VEC 8
/* The HEXAGON_HVX_QFEXT_VECS vectors the bits are packed into */
#define QFEXT_VECS 0,1,2,3
/* vsetqfext mask taking every bit of each byte */
#define QFEXT_ALL_BITS (-1)
/* .tmp register for restore loads, QFEXT_TMP_ALT when restoring it */
#define QFEXT_TMP     v31
#define QFEXT_TMP_ALT v0

.macro qfext_or dst, n
	r2 = ##QBIT(\n % QFEXT_REGS_PER_VEC)
	v\dst |= vgetqfext(v\n\().x, r2)
.endm

.macro qfext_pack dst, a0, a1, a2, a3, a4, a5, a6, a7
	r2 = ##QBIT(\a0 % QFEXT_REGS_PER_VEC)
	v\dst = vgetqfext(v\a0\().x, r2)
	.irp n, \a1, \a2, \a3, \a4, \a5, \a6, \a7
	qfext_or \dst, \n
	.endr
.endm

.macro qfext_restore n, src, tmp
	r2 = ##QBIT(\n % QFEXT_REGS_PER_VEC)
	v\n\().x = vsetqfext(v\src, r2)
	{
		\tmp\().tmp = vmem(r1++#-1)
		v\n = vmerge(v\n\().x, \tmp\().w)
	}
.endm

.macro qfext_unpack src, a0, a1, a2, a3, a4, a5, a6, a7
	.irp n, \a7, \a6, \a5, \a4, \a3, \a2, \a1, \a0
	.ifc v\n, QFEXT_TMP
	qfext_restore \n, \src, QFEXT_TMP_ALT
	.else
	qfext_restore \n, \src, QFEXT_TMP
	.endif
	.endr
.endm
#endif

/* z_hexagon_hvx_save(buf), clobbers V0 */
SECTION_FUNC(TEXT, z_hexagon_hvx_save)
	r1 = add(r0, #_hvx_context_offset_to_v)
	.irp n, HVX_VREGS
	vmem(r1++#1) = v\n
	.endr

#ifdef HEXAGON_HVX_QFEXT
	qfext_pack 0, 0, 1, 2, 3, 4, 5, 6, 7
	qfext_pack 1, 8, 9, 10, 11, 12, 13, 14, 15
	qfext_pack 2, 16, 17, 18, 19, 20, 21, 22, 23
	qfext_pack 3, 24, 25, 26, 27, 28, 29, 30, 31
	r1 = add(r0, #_hvx_context_offset_to_qfext)
	.irp n, QFEXT_VECS
	vmem(r1++#1) = v\n
	.endr
#endif

	/* V0 is saved, reuse it to pack Q0-Q3 */
	v0 = vxor(v0, v0)
	.irp n, 0,1,2,3
	q_to_v0 \n
	.endr
	r1 = add(r0, #_hvx_context_offset_to_q)
	vmem(r1+#0) = v0
	jumpr r31

/* z_hexagon_hvx_restore(buf) */
SECTION_FUNC(TEXT, z_hexagon_hvx_restore)
	/* Q0-Q3 first, through V0, before V0 gets its own value back */
	r1 = add(r0, #_hvx_context_offset_to_q)
	v0 = vmem(r1+#0)
	.irp n, 0,1,2,3
	v0_to_q \n
	.endr

#ifdef HEXAGON_HVX_QFEXT
	r1 = add(r0, #_hvx_context_offset_to_qfext)
	.irp n, QFEXT_VECS
	v\n = vmem(r1++#1)
	.endr

	/*
	 * Highest first, so V0-V3 still hold the packed bits when they are
	 * read. The loaded value goes through a .tmp register, which can be
	 * any V register other than the one being restored.
	 */
	r1 = add(r0, #_hvx_context_offset_to_v31)
	qfext_unpack 3, 24, 25, 26, 27, 28, 29, 30, 31
	qfext_unpack 2, 16, 17, 18, 19, 20, 21, 22, 23
	qfext_unpack 1, 8, 9, 10, 11, 12, 13, 14, 15
	qfext_unpack 0, 0, 1, 2, 3, 4, 5, 6, 7
#else
	r1 = add(r0, #_hvx_context_offset_to_v)
	.irp n, HVX_VREGS
	v\n = vmem(r1++#1)
	.endr
#endif
	jumpr r31

/* z_hexagon_hvx_zero() */
SECTION_FUNC(TEXT, z_hexagon_hvx_zero)
	.irp n, HVX_VREGS
	v\n = vxor(v\n, v\n)
	.endr

#ifdef HEXAGON_HVX_QFEXT
	/*
	 * vxor leaves the qfext bits unspecified. V1 is zero, so V0 gets
	 * clear ones, then every register takes them from V0.
	 */
	r2 = #QFEXT_ALL_BITS
	v0.x = vsetqfext(v1, r2)
	v0 = vmerge(v0.x, v1.w)
	.irp n, HVX_VREGS
	v\n = vmerge(v0.x, v0.w)
	.endr
#endif

	/* V0 is zero now, so any mask gives an all-false Q */
	.irp n, 0,1,2,3
	v0_to_q \n
	.endr
	jumpr r31

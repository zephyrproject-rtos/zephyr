/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Espressif Systems (Shanghai) Co., Ltd.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/toolchain.h>
#include <zephyr/linker/sections.h>

/* Layout of struct pie_regs, see main.c:
 *   0: Q0 to Q7, 16 bytes each
 * 128: QACC_L_L, QACC_L_H, QACC_H_L, QACC_H_H, 16 bytes each
 * 192: UA_STATE, 16 bytes
 * 208: XACC, 5 bytes
 * 213: SAR_BYTES in bits 7:4, FFT_BIT_WIDTH in bits 3:0
 * 214: SAR
 *
 * The instruction words encode a0 as the address register and a1 as
 * the data register of the esp.movx.* instructions.
 */

GTEXT(pie_get)
SECTION_FUNC(TEXT, pie_get)
	.4byte 0x8311009f	/* esp.vst.128.ip q0, a0, 16 */
	.4byte 0x8311049f	/* esp.vst.128.ip q1, a0, 16 */
	.4byte 0x8311089f	/* esp.vst.128.ip q2, a0, 16 */
	.4byte 0x83110c9f	/* esp.vst.128.ip q3, a0, 16 */
	.4byte 0x8311109f	/* esp.vst.128.ip q4, a0, 16 */
	.4byte 0x8311149f	/* esp.vst.128.ip q5, a0, 16 */
	.4byte 0x8311189f	/* esp.vst.128.ip q6, a0, 16 */
	.4byte 0x83111c9f	/* esp.vst.128.ip q7, a0, 16 */
	.4byte 0x1011021f	/* esp.st.qacc.l.l.128.ip a0, 16 */
	.4byte 0x1001021f	/* esp.st.qacc.l.h.128.ip a0, 16 */
	.4byte 0x1811021f	/* esp.st.qacc.h.l.128.ip a0, 16 */
	.4byte 0x1801021f	/* esp.st.qacc.h.h.128.ip a0, 16 */
	.4byte 0x1011051f	/* esp.st.ua.state.ip a0, 16 */
	.4byte 0x0011019f	/* esp.st.u.xacc.ip a0, 0 */
	.4byte 0x88c0219b	/* esp.movx.r.sar.bytes a1 */
	slli a2, a1, 4
	.4byte 0x8480219b	/* esp.movx.r.fft.bit.width a1 */
	or a2, a2, a1
	sb a2, 5(a0)
	.4byte 0x80c0219b	/* esp.movx.r.sar a1 */
	sb a1, 6(a0)
	ret

GTEXT(pie_set)
SECTION_FUNC(TEXT, pie_set)
	.4byte 0x0311009f	/* esp.vld.128.ip q0, a0, 16 */
	.4byte 0x0311049f	/* esp.vld.128.ip q1, a0, 16 */
	.4byte 0x0311089f	/* esp.vld.128.ip q2, a0, 16 */
	.4byte 0x03110c9f	/* esp.vld.128.ip q3, a0, 16 */
	.4byte 0x0311109f	/* esp.vld.128.ip q4, a0, 16 */
	.4byte 0x0311149f	/* esp.vld.128.ip q5, a0, 16 */
	.4byte 0x0311189f	/* esp.vld.128.ip q6, a0, 16 */
	.4byte 0x03111c9f	/* esp.vld.128.ip q7, a0, 16 */
	.4byte 0x0011021f	/* esp.ld.qacc.l.l.128.ip a0, 16 */
	.4byte 0x0001021f	/* esp.ld.qacc.l.h.128.ip a0, 16 */
	.4byte 0x0811021f	/* esp.ld.qacc.h.l.128.ip a0, 16 */
	.4byte 0x0801021f	/* esp.ld.qacc.h.h.128.ip a0, 16 */
	.4byte 0x0011051f	/* esp.ld.ua.state.ip a0, 16 */
	.4byte 0x0011031f	/* esp.ld.xacc.ip a0, 0 */
	lbu a1, 5(a0)
	.4byte 0x9481a01b	/* esp.movx.w.fft.bit.width a1 */
	srli a1, a1, 4
	.4byte 0x98c1a01b	/* esp.movx.w.sar.bytes a1 */
	lbu a1, 6(a0)
	.4byte 0x90c1a01b	/* esp.movx.w.sar a1 */
	ret

/*
 * hwlp_run - Run a hardware loop of a0 iterations, return the iterations done
 */
GTEXT(hwlp_run)
SECTION_FUNC(TEXT, hwlp_run)
	.option push
	.option norvc
	mv a1, zero
	.4byte 0x0045402b	/* esp.lp.setup 0, a0, 1f */
	nop
1:	addi a1, a1, 1
	mv a0, a1
	ret
	.option pop

/* Target of the hardware loop registers in the test. Never executed. */
GTEXT(hwlp_unused)
SECTION_FUNC(TEXT, hwlp_unused)
	.rept 64
	nop
	.endr
	ret

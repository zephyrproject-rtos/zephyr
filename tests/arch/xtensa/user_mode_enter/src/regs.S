/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * void probe_quads(void *buf, void *depth, void *unused)
 *
 * Stores A4-A15 of DEPTH nested frames to BUF, each register before it
 * is written, which reads three quads of the register file per frame
 * as they were left by the code that ran before.  The first frame is
 * entered from the caller, the others with CALL12.
 */
.text
.global probe_quads
.type probe_quads, @function
.align 4
probe_quads:
	entry a1, 64
	s32i a4, a2, 0
	s32i a5, a2, 4
	s32i a6, a2, 8
	s32i a7, a2, 12
	s32i a8, a2, 16
	s32i a9, a2, 20
	s32i a10, a2, 24
	s32i a11, a2, 28
	s32i a12, a2, 32
	s32i a13, a2, 36
	s32i a14, a2, 40
	s32i a15, a2, 44
	addi a3, a3, -1
	beqz a3, 1f
	addi a14, a2, 48
	mov a15, a3
	call12 probe_quads
1:
	retw
.size probe_quads, . - probe_quads

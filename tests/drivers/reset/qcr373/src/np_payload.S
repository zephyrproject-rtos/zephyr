/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/* Position-independent NP test payload. Report one boot through uncached SRAM. */
.section .rodata.np_payload, "a", @progbits
.option push
.option norvc
.balign 4
.global np_image_start
.global np_image_end
np_image_start:
	li t0, 0x2106ff00
	li t1, 0x52534e50
	sw t1, 0(t0)
	fence iorw, iorw
1:
	wfi
	j 1b
np_image_end:
.option pop

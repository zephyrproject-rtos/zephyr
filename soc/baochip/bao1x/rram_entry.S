/*
 * Copyright (c) 2026 Baochip contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The start of an image in RRAM, right after its signature block. Older builds of
 * boot1 jump to the first word, newer ones to the word 0x100 bytes on.
 *
 * boot1 hands over in machine mode with its interrupts enabled and some of them
 * pending, and they are not for this image: none may be taken until the image has
 * enabled the ones that it handles.
 */

	.section .bao1x_rram_entry, "ax"
	.option push
	.option norvc
	j	bao1x_rram_entry
	.org	0x100
	j	bao1x_rram_entry
	.option pop

bao1x_rram_entry:
	/*
	 * The global enable, the standard interrupts, the masks of the interrupt array
	 * for machine and supervisor mode, and address translation
	 */
	csrci	mstatus, 0x8
	csrw	mie, zero
	csrw	0xbc0, zero
	csrw	0x9c0, zero
	csrw	satp, zero
	j	__start

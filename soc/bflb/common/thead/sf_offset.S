/*
 * Copyright (c) 2026 MASSDRIVER EI (massdriver.space)
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/devicetree.h>
#include <zephyr/linker/sections.h>

/* Bootload T-HEAD CPUs into the correct RAM remap and flash offset before anything else happens:
 * 1. Setup cache system for the operation  (ram_remap.S)
 * 2. Ensure RAM remap is correct (ram_remap.S)
 * 3. Relocate switch function to any RAM space as XIP will break for a few instructions
 * 4. Set offset from 0x2000 (typically) to flash child range
 * 5. Chain normal startup (__start)
 */

/* SF_CTRL_BASE + SF_CTRL_SF_ID0_OFFSET_OFFSET */
#define CORE_0_OFFSET	0x2000b0a0
/* SF_CTRL_BASE + SF_CTRL_SF_ID1_OFFSET_OFFSET */
#define CORE_1_OFFSET	0x2000b0a4

/* Caution: only appropriate when using XIP as program memory */
#define RAM_ADDR	(DT_REG_ADDR(DT_NODELABEL(all_ram)))

/* Fetch what offset to use from ranges */
#if DT_RANGES_HAS_IDX(DT_CHOSEN(zephyr_flash), 0)
#define ROM_ADDR	(DT_RANGES_CHILD_BUS_ADDRESS_BY_IDX(DT_CHOSEN(zephyr_flash), 0))
#else
#define ROM_ADDR	0x0
#endif

GTEXT(__start)
GTEXT(__bflb_reset.sf_offset)

SECTION_FUNC(vectors, __bflb_reset_ram)
.__bflb_reset_ram_start:
	.option push
	.option norelax
	.option norvc
	.balign 4
	li a4, ROM_ADDR
	/* Set Flash Offset on core 0 */
	li a5, CORE_0_OFFSET
	sw a4, 0(a5)
	/* Set Flash Offset on core 1 */
	li a5, CORE_1_OFFSET
	sw a4, 0(a5)
	/* Clear pipeline of bad instructions */
	th.icache.iall
	th.sync.i
	/* Get *absolute* address of __start and continue boot */
	lui a2, %hi(__start)
	addi a2, a2, %lo(__start)
	jr 0(a2)
	.option pop
.__bflb_reset_ram_end:

SECTION_FUNC(vectors, __bflb_reset.sf_offset)
	.option push
	.option norelax
	.option norvc
	.balign 4
	th.icache.iall
	th.sync.i
	li a2, RAM_ADDR
	la a3, .__bflb_reset_ram_start
	la a4, .__bflb_reset_ram_end
.copy_loop:
	lw a5, 0(a3)
	sw a5, 0(a2)
	addi a3, a3, 4
	addi a2, a2, 4
	bltu a3, a4, .copy_loop
	li a2, RAM_ADDR
	jr 0(a2)
	.option pop

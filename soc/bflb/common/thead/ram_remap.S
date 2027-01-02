/*
 * Copyright (c) 2026 MASSDRIVER EI (massdriver.space)
 *
 * SPDX-License-Identifier: Apache-2.0
 */

 #include <zephyr/devicetree.h>
#include <zephyr/linker/sections.h>

/* Ensure the appropriate bus remap is configured at boot,
 * before code that depends on it runs
 */

/* TZ1_BASE + TZC_SEC_TZC_ROM_TZSRG_CTRL_OFFSET */
#define CORE_0_REMAP	0x20005040
/* TZ2_BASE + TZC_SEC_TZC_ROM_TZSRG_CTRL_OFFSET */
#define CORE_1_REMAP	0x20006040

/* SF_CTRL_BASE + SF_CTRL_SF_ID0_OFFSET_OFFSET */
#define CORE_0_OFFSET	0x2000b0a0

/* Bouffalo Lab Core ID */
#define CORE_ID		0xF0000000

#ifdef CONFIG_SOC_SERIES_BL616CL
#define CORE_ID_0	0xE9070006
#else
#define CORE_ID_0	0xE9070000
#endif

#define REMAP_ENABLE	BIT(22)

#define THEAD_MEXSTATUS	0x7E1
#define THEAD_MHCR	0x7C1
#define THEAD_MXSTATUS	0x7C0

#define MXSTATUS_OR	((1U << 22) | (1U << 15))
#define MHCR_NOCACHE	(-32)

GTEXT(__start)

#ifdef CONFIG_XIP
GTEXT(__bflb_reset.sf_offset)
#endif

SECTION_FUNC(vectors, __bflb_reset.ram_remap)
	.option push
	.option norelax
	.option norvc
	/* Enable cache extension (and fences) */
	csrr a2, THEAD_MXSTATUS
	li a5, MXSTATUS_OR
	or a2, a2, a5
	csrw THEAD_MXSTATUS, a2
	fence
	fence.i
	/* Disable cache */
	csrr a2, THEAD_MHCR
	andi a2, a2, MHCR_NOCACHE
	csrw THEAD_MHCR, a2
	/* Clear cache */
	th.icache.iall
	th.dcache.ciall
	fence
	fence.i
	/* If XIP, set jump to configuring SF offset, otherwise go directly to __start */
#ifdef CONFIG_XIP
	lui a5, %hi(__bflb_reset.sf_offset)
	addi a5, a5, %lo(__bflb_reset.sf_offset)
	/* Apply current SF offset so we end up in the right place */
	li a3, CORE_0_OFFSET
	lw a4, 0(a3)
	sub a5, a5, a4
#else
	lui a5, %hi(__start)
	addi a5, a5, %lo(__start)
#endif
	/* Exit this path if we are on BL808 which has no remap */
#if defined(CONFIG_SOC_SERIES_BL808)
	jr 0(a5)
	/* On BL61x, it must be enabled */
#elif defined(CONFIG_SOC_SERIES_BL61X)
	li a4, REMAP_ENABLE
	li a3, CORE_1_REMAP
	lw a2, 0(a3)
	or a2, a2, a4
	sw a2, 0(a3)
	li a3, CORE_0_REMAP
	lw a2, 0(a3)
	or a2, a2, a4
	/* On BL616CL, it must be disabled */
#elif defined(CONFIG_SOC_SERIES_BL616CL)
	li a4, ~REMAP_ENABLE
	li a3, CORE_1_REMAP
	lw a2, 0(a3)
	and a2, a2, a4
	sw a2, 0(a3)
	li a3, CORE_0_REMAP
	lw a2, 0(a3)
	and a2, a2, a4
#endif
	.option pop
	# Single word, fetch-fail avoiding sw
	.option push
	.option rvc
	.balign 4
	c.sw a2, 0(a3)
	c.jr a5
	.option pop

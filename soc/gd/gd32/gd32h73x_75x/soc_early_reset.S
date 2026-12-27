/*
 * Copyright (c) 2026 GigaDevice Semiconductor Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/devicetree.h>
#include <zephyr/toolchain.h>
#include <zephyr/linker/sections.h>

_ASM_FILE_PROLOGUE

GTEXT(soc_early_reset_hook)

/* Zero one region with word stores, r2 must hold 0 */
.macro gd32_ecc_clear_region addr, size
	ldr	r0, =\addr
	ldr	r1, =\size
	add	r1, r0, r1
1:
	str	r2, [r0], #4
	cmp	r0, r1
	bcc	1b
.endm

#define GD32_ECC_CLEAR_REGION(node) \
	gd32_ecc_clear_region DT_REG_ADDR(node), DT_REG_SIZE(node)

/* RCU_RSTSCK flags that survive a warm reset: SWRSTF, FWDGTRSTF, WWDGTRSTF */
#define GD32_RCU_RSTSCK		(DT_REG_ADDR(DT_NODELABEL(rcu)) + 0x74)
#define GD32_RSTSCK_WARM_MASK	0x70000000

/*
 * Clear all SRAM so the ECC check bits are initialized. This runs before
 * any stack is set up and the stack lives in the cleared region, so only
 * r0-r2 are used. It is written in assembly so the compiler cannot add
 * stack or profiling code ahead of the clear. Limited to XIP images, a RAM
 * image would erase itself.
 */
SECTION_FUNC(TEXT, soc_early_reset_hook)
	/* RAM and its ECC bits stay valid on a software or watchdog reset */
	ldr	r0, =GD32_RCU_RSTSCK
	ldr	r0, [r0]
	tst	r0, #GD32_RSTSCK_WARM_MASK
	bne	2f

	movs	r2, #0
	GD32_ECC_CLEAR_REGION(DT_CHOSEN(zephyr_sram))
#if DT_HAS_CHOSEN(zephyr_dtcm)
	GD32_ECC_CLEAR_REGION(DT_CHOSEN(zephyr_dtcm))
#endif
	/* nodelabels sram1/sram2 are the hardware SRAM0/SRAM1 */
	GD32_ECC_CLEAR_REGION(DT_NODELABEL(sram1))
	GD32_ECC_CLEAR_REGION(DT_NODELABEL(sram2))
	dsb
2:
	bx	lr

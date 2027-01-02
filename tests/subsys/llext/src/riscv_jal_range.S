/*
 * Copyright (c) Qualcomm Technologies, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * A single "jal" carrying an R_RISCV_JAL relocation whose symbol is the
 * instruction itself, so the PC-relative offset S + A - P computed by the
 * loader is exactly RISCV_JAL_OFFSET, independent of the load address.
 * The instruction is never executed.
 */

	.option norelax
	.text
	.globl riscv_jal_site
riscv_jal_site:
	.reloc ., R_RISCV_JAL, riscv_jal_site + RISCV_JAL_OFFSET
	/* jal zero, 0 */
	.4byte 0x0000006f

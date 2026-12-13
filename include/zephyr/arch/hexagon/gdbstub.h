/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_ARCH_HEXAGON_GDBSTUB_H_
#define ZEPHYR_INCLUDE_ARCH_HEXAGON_GDBSTUB_H_

#ifndef _ASMLANGUAGE

#include <stdint.h>

/* r0-r31 and pc as in the coredump, then the saved control registers */
enum hexagon_gdb_reg {
	HEXAGON_GDB_R0 = 0,
	HEXAGON_GDB_R16 = 16,
	HEXAGON_GDB_R27 = 27,
	HEXAGON_GDB_R28 = 28,
	HEXAGON_GDB_SP = 29,
	HEXAGON_GDB_FP = 30,
	HEXAGON_GDB_LR = 31,
	HEXAGON_GDB_PC = 32,
	HEXAGON_GDB_P3_0,
	HEXAGON_GDB_SA0,
	HEXAGON_GDB_LC0,
	HEXAGON_GDB_SA1,
	HEXAGON_GDB_LC1,
	HEXAGON_GDB_M0,
	HEXAGON_GDB_M1,
	HEXAGON_GDB_USR,
	HEXAGON_GDB_UGP,
	HEXAGON_GDB_GP,
	HEXAGON_GDB_NUM_REGS
};

struct gdb_ctx {
	/** GDB signal number of the stop */
	unsigned int exception;
	/** Registers, indexed by enum hexagon_gdb_reg */
	uint32_t regs[HEXAGON_GDB_NUM_REGS];
};

#endif /* _ASMLANGUAGE */

#endif /* ZEPHYR_INCLUDE_ARCH_HEXAGON_GDBSTUB_H_ */

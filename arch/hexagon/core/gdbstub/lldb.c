/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* LLDB qRegisterInfo and qHostInfo replies */

#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/debug/gdbstub.h>
#include "gdbstub_internal.h"

size_t arch_gdb_reg_info(uint32_t regno, char *buf, size_t buflen)
{
	/* Registers after r31, with the DWARF numbers of the Hexagon toolchain */
	static const struct {
		const char *name;
		uint8_t dwarf;
	} regs[HEXAGON_GDB_NUM_REGS] = {
		[HEXAGON_GDB_PC] = {"pc", 76},
		[HEXAGON_GDB_P3_0] = {"p3_0", 71},
		[HEXAGON_GDB_SA0] = {"sa0", 67},
		[HEXAGON_GDB_LC0] = {"lc0", 68},
		[HEXAGON_GDB_SA1] = {"sa1", 69},
		[HEXAGON_GDB_LC1] = {"lc1", 70},
		[HEXAGON_GDB_M0] = {"m0", 73},
		[HEXAGON_GDB_M1] = {"m1", 74},
		[HEXAGON_GDB_USR] = {"usr", 75},
		[HEXAGON_GDB_UGP] = {"ugp", 77},
		[HEXAGON_GDB_GP] = {"gp", 78},
		[HEXAGON_GDB_CS0] = {"cs0", 79},
		[HEXAGON_GDB_CS1] = {"cs1", 80},
		[HEXAGON_GDB_UPCYCLELO] = {"upcyclelo", 81},
		[HEXAGON_GDB_UPCYCLEHI] = {"upcyclehi", 82},
		[HEXAGON_GDB_FRAMELIMIT] = {"framelimit", 83},
		[HEXAGON_GDB_FRAMEKEY] = {"framekey", 84},
		[HEXAGON_GDB_PKTCOUNTLO] = {"pktcountlo", 85},
		[HEXAGON_GDB_PKTCOUNTHI] = {"pktcounthi", 86},
		[HEXAGON_GDB_UTIMERLO] = {"utimerlo", 97},
		[HEXAGON_GDB_UTIMERHI] = {"utimerhi", 98},
		[HEXAGON_GDB_GELR] = {"gelr", 220},
		[HEXAGON_GDB_GSR] = {"gsr", 221},
		[HEXAGON_GDB_GOSP] = {"gosp", 222},
		[HEXAGON_GDB_BADVA] = {"gbadva", 223},
	};
	static const char *const roles[HEXAGON_GDB_NUM_REGS] = {
		[HEXAGON_GDB_SP] = "alt-name:sp;generic:sp;",
		[HEXAGON_GDB_FP] = "alt-name:fp;generic:fp;",
		[HEXAGON_GDB_LR] = "alt-name:lr;generic:ra;",
		[HEXAGON_GDB_PC] = "generic:pc;",
	};
	const size_t size = sizeof(uint32_t);
	char gpr[sizeof("r31")];
	const char *name = gpr;
	const char *set;
	uint32_t dwarf = regno;
	int len;

	if (regno >= HEXAGON_GDB_NUM_REGS) {
		return 0;
	}

	if (regno < HEXAGON_GDB_PC) {
		(void)snprintf(gpr, sizeof(gpr), "r%" PRIu32, regno);
	} else {
		name = regs[regno].name;
		dwarf = regs[regno].dwarf;
	}

	if (regno <= HEXAGON_GDB_PC) {
		set = "General Purpose Registers";
	} else if (regno < HEXAGON_GDB_GELR) {
		set = "Control Registers";
	} else {
		set = "Guest Registers";
	}

	len = snprintf(buf, buflen,
		       "name:%s;bitsize:%zu;offset:%zu;encoding:uint;format:hex;set:%s;"
		       "dwarf:%" PRIu32 ";%s",
		       name, size * BITS_PER_BYTE, regno * size, set, dwarf,
		       (roles[regno] != NULL) ? roles[regno] : "");

	return hexagon_gdb_fmt_len(len, buflen);
}

size_t arch_gdb_host_info(char *buf, size_t buflen)
{
	static const char triple[] = "hexagon-unknown-unknown-elf";
	static const char key[] = "triple:";
	size_t n = sizeof(key) - 1;
	size_t hex;
	int len;

	if (buflen <= n) {
		return 0;
	}

	memcpy(buf, key, n);
	hex = bin2hex((const uint8_t *)triple, sizeof(triple) - 1, buf + n, buflen - n);
	if (hex == 0) {
		return 0;
	}

	/* Watchpoints stop before the access */
	n += hex;
	len = snprintf(buf + n, buflen - n,
		       ";ptrsize:%zu;endian:little;watchpoint_exceptions_received:before;",
		       sizeof(void *));

	hex = hexagon_gdb_fmt_len(len, buflen - n);

	return (hex == 0U) ? 0U : (n + hex);
}

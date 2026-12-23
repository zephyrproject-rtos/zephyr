/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_ARCH_HEXAGON_CORE_GDBSTUB_GDBSTUB_INTERNAL_H_
#define ZEPHYR_ARCH_HEXAGON_CORE_GDBSTUB_GDBSTUB_INTERNAL_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <zephyr/linker/linker-defs.h>
#include <zephyr/sys/util.h>

#define HEXAGON_GDB_MAX_PACKET_WORDS 4U
/* Fall-through, two loop ends, three words and a duplex */
#define HEXAGON_GDB_MAX_STEP_TARGETS 8U
#define HEXAGON_GDB_MAX_WATCHPOINTS  4U

/* Breakpoint types of the Z and z packets */
enum hexagon_gdb_bp_type {
	HEXAGON_GDB_BP_SW = 0,
	HEXAGON_GDB_BP_HW = 1,
	HEXAGON_GDB_WP_WRITE = 2,
	HEXAGON_GDB_WP_READ = 3,
	HEXAGON_GDB_WP_ACCESS = 4,
};

/* arch_gdb_add_breakpoint() and arch_gdb_remove_breakpoint() results */
#define HEXAGON_GDB_BP_OK          0
#define HEXAGON_GDB_BP_ERROR       (-1)
#define HEXAGON_GDB_BP_UNSUPPORTED (-2)

/* A len of 0 is a free slot */
struct hexagon_gdb_wp {
	uint32_t addr;
	uint32_t len;
	uint8_t type;
};

static inline bool hexagon_gdb_is_text(uint32_t addr)
{
	return (addr >= (uintptr_t)__text_region_start) &&
	       (addr < (uintptr_t)__text_region_end) && IS_ALIGNED(addr, sizeof(uint32_t));
}

/* Packet decoder, packet.c */

/* trap0(#imm) as a single-instruction packet */
uint32_t hexagon_gdb_trap0_insn(uint8_t imm);

/* Start of the packet holding the text word at addr */
uint32_t hexagon_gdb_packet_start(uint32_t addr);

/* Read the packet at pc into words, up to its end or an unreadable word */
size_t hexagon_gdb_packet_read(uint32_t pc, uint32_t words[HEXAGON_GDB_MAX_PACKET_WORDS]);

/* Whether the packet may trap, e.g. to read or change IE. Incomplete ones may. */
bool hexagon_gdb_packet_traps(const uint32_t *words, size_t n);

/* Every address the packet at pc may continue to, whatever the conditions */
size_t hexagon_gdb_step_targets(const uint32_t *regs, uint32_t pc, const uint32_t *words,
				size_t n, uint32_t targets[HEXAGON_GDB_MAX_STEP_TARGETS]);

/* Kernel page table accesses, mmu.c with HEXAGON_MMU */

/* Add or remove W on kernel text */
void hexagon_gdb_text_perm_set(bool writable);

/* Watchpoints, watch.c with HEXAGON_GDBSTUB_WATCH */

int hexagon_gdb_watch_add(uint8_t type, uint32_t addr, uint32_t len);
int hexagon_gdb_watch_remove(uint8_t type, uint32_t addr, uint32_t len);
void hexagon_gdb_watch_forget(void);

/* Protect or restore the watched pages */
void hexagon_gdb_watch_arm(bool armed);

/* Whether a fault is on an armed watched page; hit is the watchpoint hit, if any */
bool hexagon_gdb_watch_fault(uint32_t cause, uint32_t badva, struct hexagon_gdb_wp *hit);

/* Whether [start, start + size) holds stub state used on events, gdbstub.c */
bool hexagon_gdb_state_overlaps(uintptr_t start, size_t size);

/* snprintf() result as a length, 0 if it failed or was truncated */
static inline size_t hexagon_gdb_fmt_len(int len, size_t buflen)
{
	return ((len < 0) || ((size_t)len >= buflen)) ? 0U : (size_t)len;
}

#endif /* ZEPHYR_ARCH_HEXAGON_CORE_GDBSTUB_GDBSTUB_INTERNAL_H_ */

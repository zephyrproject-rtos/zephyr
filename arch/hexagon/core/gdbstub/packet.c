/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Packet decoding for breakpoints and single-stepping */

#include <zephyr/kernel.h>
#include <zephyr/debug/gdbstub.h>
#include <zephyr/sys/util.h>
#include "gdbstub_internal.h"

/* Packet parse bits, 15:14 of each instruction word */
#define PARSE_MASK     GENMASK(15, 14)
#define PARSE_BITS(w)  FIELD_GET(PARSE_MASK, (w))
#define PARSE_DUPLEX   0x0U
#define PARSE_LOOP_END 0x2U
#define PARSE_PKT_END  0x3U
#define ICLASS(w)      FIELD_GET(GENMASK(31, 28), (w))
#define INSN_RS(w)     FIELD_GET(GENMASK(20, 16), (w))

#define ICLASS_EXTENDER 0x0U
#define ICLASS_CJ       0x1U
#define ICLASS_NCJ      0x2U
#define ICLASS_J        0x5U
#define ICLASS_CR       0x6U
#define ICLASS_LD       0x9U

/* Opcodes, under their masks */
#define OP_TRAP_MASK        GENMASK(31, 24)
#define OP_TRAP             0x54000000U /* trap0, trap1, pause */
#define OP_JUMP_MASK        GENMASK(31, 26)
#define OP_JUMP             0x58000000U /* jump, call */
#define OP_JUMPR            0x50000000U /* jumpr, callr */
#define OP_COND_JUMP_MASK   GENMASK(31, 25)
#define OP_COND_JUMP        0x5c000000U /* if (Pu) jump, call */
#define OP_CMP0_JUMP_MASK   GENMASK(31, 24)
#define OP_CMP0_JUMP        0x61000000U /* if (Rs cmp #0) jump */
#define OP_DEALLOC_RET_MASK GENMASK(31, 21)
#define OP_DEALLOC_RET      0x96000000U

/* Duplex sub-instructions jumpr r31 and dealloc_return, any condition */
#define DUPLEX_LO       GENMASK(12, 0)
#define DUPLEX_HI       GENMASK(28, 16)
#define SUB_RET_MASK    GENMASK(12, 3)
#define SUB_JUMPR_LR    0x1fc0U
#define SUB_DEALLOC_RET 0x1f40U

/* Constant extender, bits 31:6 of the next immediate */
#define EXT_LOW_MASK GENMASK(5, 0)

static bool insn_ends_packet(uint32_t w)
{
	return (PARSE_BITS(w) == PARSE_PKT_END) || (PARSE_BITS(w) == PARSE_DUPLEX);
}

static bool word_read(uint32_t addr, uint32_t *w)
{
	uint8_t align;

	if (!IS_ALIGNED(addr, sizeof(uint32_t)) ||
	    !gdb_mem_can_read(addr, sizeof(uint32_t), &align)) {
		return false;
	}

	*w = *(volatile uint32_t *)addr;

	return true;
}

uint32_t hexagon_gdb_trap0_insn(uint8_t imm)
{
	return OP_TRAP | FIELD_PREP(PARSE_MASK, PARSE_PKT_END) |
	       FIELD_PREP(GENMASK(12, 8), imm >> 3) | FIELD_PREP(GENMASK(4, 2), imm);
}

uint32_t hexagon_gdb_packet_start(uint32_t addr)
{
	uint32_t start = addr;

	for (size_t i = 1; i < HEXAGON_GDB_MAX_PACKET_WORDS; i++) {
		uint32_t prev = start - sizeof(uint32_t);

		/* The previous word ends a packet, or is part of this one. */
		if (!hexagon_gdb_is_text(prev) || insn_ends_packet(*(volatile uint32_t *)prev)) {
			break;
		}

		start = prev;
	}

	return start;
}

size_t hexagon_gdb_packet_read(uint32_t pc, uint32_t words[HEXAGON_GDB_MAX_PACKET_WORDS])
{
	size_t n = 0;

	while ((n < HEXAGON_GDB_MAX_PACKET_WORDS) &&
	       word_read(pc + (n * sizeof(uint32_t)), &words[n])) {
		n++;

		if (insn_ends_packet(words[n - 1U])) {
			break;
		}
	}

	return n;
}

bool hexagon_gdb_packet_traps(const uint32_t *words, size_t n)
{
	if ((n == 0U) || !insn_ends_packet(words[n - 1U])) {
		return true;
	}

	for (size_t i = 0; i < n; i++) {
		if ((words[i] & OP_TRAP_MASK) == OP_TRAP) {
			return true;
		}
	}

	return false;
}

/* PC-relative target, with bits 31:6 from a constant extender if any */
static uint32_t rel_target(uint32_t pc, uint32_t field, uint32_t bits, bool ext, uint32_t ext_val)
{
	if (ext) {
		return pc + (ext_val | (field & EXT_LOW_MASK));
	}

	return pc + (uint32_t)sign_extend(field << 2, (uint8_t)(bits - 1U));
}

/* dealloc_return loads the return address from Rs + 4, xor FRAMEKEY. */
static bool return_target(const uint32_t *regs, uint32_t rs, uint32_t *target)
{
	uint32_t w;

	if (!word_read(regs[rs] + sizeof(uint32_t), &w)) {
		return false;
	}

	*target = w ^ regs[HEXAGON_GDB_FRAMEKEY];

	return true;
}

/* Duplex sub-instructions jumpr r31 and dealloc_return, with conditions */
static size_t duplex_target(const uint32_t *regs, uint32_t sub, uint32_t *target)
{
	if ((sub & SUB_RET_MASK) == SUB_JUMPR_LR) {
		*target = regs[HEXAGON_GDB_LR];
		return 1;
	}

	if (((sub & SUB_RET_MASK) == SUB_DEALLOC_RET) &&
	    return_target(regs, HEXAGON_GDB_FP, target)) {
		return 1;
	}

	return 0;
}

/* Target of the branch w at pc, if it is one */
static bool insn_target(const uint32_t *regs, uint32_t pc, uint32_t w, bool ext, uint32_t ext_val,
			uint32_t *target)
{
	uint32_t field;

	switch (ICLASS(w)) {
	case ICLASS_CJ:
	case ICLASS_NCJ:
		/* Compare and jump */
		field = (FIELD_GET(GENMASK(21, 20), w) << 7) | FIELD_GET(GENMASK(7, 1), w);
		*target = rel_target(pc, field, 11U, ext, ext_val);
		return true;
	case ICLASS_J:
		if ((w & OP_JUMP_MASK) == OP_JUMPR) {
			*target = regs[INSN_RS(w)];
			return true;
		}

		if ((w & OP_JUMP_MASK) == OP_JUMP) {
			field = (FIELD_GET(GENMASK(24, 16), w) << 13) |
				FIELD_GET(GENMASK(13, 1), w);
			*target = rel_target(pc, field, 24U, ext, ext_val);
			return true;
		}

		if ((w & OP_COND_JUMP_MASK) == OP_COND_JUMP) {
			field = (FIELD_GET(GENMASK(23, 22), w) << 13) |
				(FIELD_GET(GENMASK(20, 16), w) << 8) |
				(FIELD_GET(BIT(13), w) << 7) | FIELD_GET(GENMASK(7, 1), w);
			*target = rel_target(pc, field, 17U, ext, ext_val);
			return true;
		}

		return false;
	case ICLASS_CR:
		if ((w & OP_CMP0_JUMP_MASK) != OP_CMP0_JUMP) {
			return false;
		}

		field = (FIELD_GET(BIT(21), w) << 12) | (FIELD_GET(BIT(13), w) << 11) |
			FIELD_GET(GENMASK(11, 1), w);
		*target = rel_target(pc, field, 15U, ext, ext_val);
		return true;
	case ICLASS_LD:
		return ((w & OP_DEALLOC_RET_MASK) == OP_DEALLOC_RET) &&
		       return_target(regs, INSN_RS(w), target);
	default:
		return false;
	}
}

size_t hexagon_gdb_step_targets(const uint32_t *regs, uint32_t pc, const uint32_t *words,
				size_t n, uint32_t targets[HEXAGON_GDB_MAX_STEP_TARGETS])
{
	uint32_t ext_val = 0U;
	bool ext = false;
	size_t count = 0;

	targets[count] = pc + (n * sizeof(uint32_t));
	count++;

	/* Loop end markers in the parse bits of the first two words */
	if ((n > 1U) && (PARSE_BITS(words[0]) == PARSE_LOOP_END)) {
		targets[count] = regs[HEXAGON_GDB_SA0];
		count++;
	}

	if ((n > 2U) && (PARSE_BITS(words[1]) == PARSE_LOOP_END)) {
		targets[count] = regs[HEXAGON_GDB_SA1];
		count++;
	}

	for (size_t i = 0; i < n; i++) {
		uint32_t w = words[i];

		if (PARSE_BITS(w) == PARSE_DUPLEX) {
			count += duplex_target(regs, FIELD_GET(DUPLEX_LO, w), &targets[count]);
			count += duplex_target(regs, FIELD_GET(DUPLEX_HI, w), &targets[count]);
			continue;
		}

		if (ICLASS(w) == ICLASS_EXTENDER) {
			/* Constant extender for the next instruction */
			ext = true;
			ext_val = (FIELD_GET(GENMASK(27, 16), w) << 20) |
				  (FIELD_GET(GENMASK(13, 0), w) << 6);
			continue;
		}

		if (insn_target(regs, pc, w, ext, ext_val, &targets[count])) {
			count++;
		}
		ext = false;
	}

	return count;
}

/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/debug/gdbstub.h>
#include <zephyr/sys/util.h>
#include <kernel_internal.h>
#include <hexagon_vm.h>
#include <hexagon_gdbstub.h>
#include <event_context.h>
#include "gdbstub_internal.h"

#define GSR_CAUSE GSR_CAUSE_MASK
#define GSR_IE    BIT(HEXAGON_VM_GSR_IE_BIT)
#define GSR_UM    BIT(HEXAGON_VM_GSR_UM_BIT)

/* trap0 immediate of lldb breakpoints */
#define BREAK_CAUSE 0xdbU

#define MAX_BREAKPOINTS 8U

struct hexagon_gdb_bp {
	/* 0 if free */
	uint32_t addr;
	uint32_t insn;
};

static struct {
	struct gdb_ctx ctx;
	struct hexagon_gdb_bp bps[MAX_BREAKPOINTS];
	struct hexagon_gdb_bp step_bps[HEXAGON_GDB_MAX_STEP_TARGETS];
	size_t step_bp_count;
	uint32_t step_saved_ie;
	bool step_pending;
	/* Stopped in user mode, with the SP in GOSP */
	bool stop_user;
	bool text_writable;
} stub;

const struct gdb_mem_region gdb_mem_region_array[] = {
	{
		.start = CONFIG_SRAM_BASE_ADDRESS,
		.end = CONFIG_SRAM_BASE_ADDRESS + KB(CONFIG_SRAM_SIZE) - 1U,
		.attributes = GDB_MEM_REGION_RW | GDB_MEM_REGION_EXEC,
		.alignment = 1,
	},
};

const size_t gdb_mem_num_regions = ARRAY_SIZE(gdb_mem_region_array);

/* r0-r15 are the start of the event context, r16-r27 are contiguous. */
BUILD_ASSERT(offsetof(struct event_context, r0_r1) == 0U);
BUILD_ASSERT(offsetof(struct event_context, pred_regs) == (HEXAGON_GDB_R16 * sizeof(uint32_t)));
BUILD_ASSERT(sizeof(((struct event_context *)0)->r16_r27) ==
	     ((HEXAGON_GDB_R28 - HEXAGON_GDB_R16) * sizeof(uint32_t)));

/* Registers up to CS1 are written back, except the user SP, kept in GOSP. */
static bool reg_writable(uint32_t regno)
{
	if ((regno == HEXAGON_GDB_SP) && stub.stop_user) {
		return false;
	}

	return (regno <= HEXAGON_GDB_CS1);
}

/* FP and LR as pushed by EVENT_ENTRY, and popped by EVENT_EXIT */
static uint32_t *event_frame(const struct event_context *ctx)
{
	return (uint32_t *)((uintptr_t)ctx + EVENT_CTX_SIZE);
}

/* Kernel text is read-only with the MMU */
static void text_set_writable(bool writable)
{
	if (IS_ENABLED(CONFIG_HEXAGON_MMU) && (writable != stub.text_writable)) {
		hexagon_gdb_text_perm_set(writable);
		stub.text_writable = writable;
	}
}

static bool insn_patch(uint32_t addr, uint32_t *orig)
{
	volatile uint32_t *p = (volatile uint32_t *)addr;
	uint8_t align;

	if (hexagon_gdb_is_text(addr)) {
		text_set_writable(true);
	} else if (!IS_ALIGNED(addr, sizeof(uint32_t)) ||
		   !gdb_mem_can_write(addr, sizeof(uint32_t), &align)) {
		return false;
	}

	*orig = *p;
	*p = hexagon_gdb_trap0_insn(BREAK_CAUSE);
	(void)hexagon_vm_cache_idsync(addr, sizeof(uint32_t));

	return true;
}

static void insn_restore(const struct hexagon_gdb_bp *bp)
{
	if (hexagon_gdb_is_text(bp->addr)) {
		text_set_writable(true);
	}

	*(volatile uint32_t *)bp->addr = bp->insn;
	(void)hexagon_vm_cache_idsync(bp->addr, sizeof(uint32_t));
}

/* The breakpoint requested at addr, or a free one for 0 */
static struct hexagon_gdb_bp *bp_find(uint32_t addr)
{
	for (size_t i = 0; i < ARRAY_SIZE(stub.bps); i++) {
		if (stub.bps[i].addr == addr) {
			return &stub.bps[i];
		}
	}

	return NULL;
}

/* A breakpoint of bps at addr */
static struct hexagon_gdb_bp *bp_at(struct hexagon_gdb_bp *bps, size_t count, uint32_t addr)
{
	for (size_t i = 0; i < count; i++) {
		if ((bps[i].addr != 0U) && (bps[i].addr == addr)) {
			return &bps[i];
		}
	}

	return NULL;
}

/* Returns true if every target that does not already trap was patched. */
static bool step_insert(uint32_t pc, const uint32_t *words, size_t n)
{
	uint32_t targets[HEXAGON_GDB_MAX_STEP_TARGETS];
	size_t count = hexagon_gdb_step_targets(stub.ctx.regs, pc, words, n, targets);
	bool all = true;

	for (size_t i = 0; i < count; i++) {
		uint32_t t = targets[i];
		struct hexagon_gdb_bp *bp = &stub.step_bps[stub.step_bp_count];

		if ((bp_at(stub.bps, ARRAY_SIZE(stub.bps), t) != NULL) ||
		    (bp_at(stub.step_bps, stub.step_bp_count, t) != NULL)) {
			continue;
		}

		/* A target at pc would trap before the packet runs. */
		if ((t == pc) || !hexagon_gdb_is_text(t) || !insn_patch(t, &bp->insn)) {
			all = false;
			continue;
		}

		bp->addr = t;
		stub.step_bp_count++;
	}

	return all;
}

static void step_remove(void)
{
	while (stub.step_bp_count > 0U) {
		stub.step_bp_count--;
		insn_restore(&stub.step_bps[stub.step_bp_count]);
		stub.step_bps[stub.step_bp_count].addr = 0U;
	}
}

static void step_arm(struct event_context *ctx, uint32_t pc)
{
	uint32_t words[HEXAGON_GDB_MAX_PACKET_WORDS];
	size_t n = hexagon_gdb_packet_read(pc, words);

	if (step_insert(pc, words, n) && !hexagon_gdb_packet_traps(words, n)) {
		stub.step_saved_ie = ctx->gsr & GSR_IE;
		ctx->gsr &= ~GSR_IE;
	}
}

static void step_disarm(struct event_context *ctx)
{
	step_remove();
	ctx->gsr |= stub.step_saved_ie;
	stub.step_saved_ie = 0U;
}

static void regs_from_ctx(const struct event_context *ctx, uint32_t pc)
{
	uint32_t *regs = stub.ctx.regs;
	const uint32_t *frame = event_frame(ctx);
	uint64_t ctrl[(HEXAGON_GDB_UTIMERHI + 1U - HEXAGON_GDB_UGP) / 2U];

	memcpy(regs, ctx, HEXAGON_GDB_R16 * sizeof(uint32_t));
	memcpy(&regs[HEXAGON_GDB_R16], ctx->r16_r27, sizeof(ctx->r16_r27));
	regs[HEXAGON_GDB_R28] = ctx->r28;

	stub.stop_user = (ctx->gsr & GSR_UM) != 0U;
	regs[HEXAGON_GDB_SP] = stub.stop_user ? ctx->gosp : ctx->sp;
	regs[HEXAGON_GDB_FP] = frame[0];
	regs[HEXAGON_GDB_LR] = frame[1];
	regs[HEXAGON_GDB_PC] = pc;
	regs[HEXAGON_GDB_P3_0] = ctx->pred_regs;
	regs[HEXAGON_GDB_SA0] = ctx->sa0;
	regs[HEXAGON_GDB_LC0] = ctx->lc0;
	regs[HEXAGON_GDB_SA1] = ctx->sa1;
	regs[HEXAGON_GDB_LC1] = ctx->lc1;
	regs[HEXAGON_GDB_M0] = ctx->m0;
	regs[HEXAGON_GDB_M1] = ctx->m1;
	regs[HEXAGON_GDB_USR] = ctx->usr;
	__asm__ volatile("%0 = c11:10\n\t"
			 "%1 = c13:12\n\t"
			 "%2 = c15:14\n\t"
			 "%3 = c17:16\n\t"
			 "%4 = c19:18\n\t"
			 "%5 = c31:30"
			 : "=r"(ctrl[0]), "=r"(ctrl[1]), "=r"(ctrl[2]), "=r"(ctrl[3]),
			   "=r"(ctrl[4]), "=r"(ctrl[5]));
	memcpy(&regs[HEXAGON_GDB_UGP], ctrl, sizeof(ctrl));
	regs[HEXAGON_GDB_GELR] = ctx->gelr;
	regs[HEXAGON_GDB_GSR] = ctx->gsr;
	regs[HEXAGON_GDB_GOSP] = ctx->gosp;
	regs[HEXAGON_GDB_BADVA] = ctx->badva;
}

static void regs_to_ctx(struct event_context *ctx)
{
	const uint32_t *regs = stub.ctx.regs;
	uint32_t *frame = event_frame(ctx);
	uint64_t ctrl[(HEXAGON_GDB_CS1 + 1U - HEXAGON_GDB_UGP) / 2U];

	memcpy(ctx, regs, HEXAGON_GDB_R16 * sizeof(uint32_t));
	memcpy(ctx->r16_r27, &regs[HEXAGON_GDB_R16], sizeof(ctx->r16_r27));
	ctx->r28 = regs[HEXAGON_GDB_R28];
	if (!stub.stop_user) {
		ctx->sp = regs[HEXAGON_GDB_SP];
	}
	frame[0] = regs[HEXAGON_GDB_FP];
	frame[1] = regs[HEXAGON_GDB_LR];
	ctx->gelr = regs[HEXAGON_GDB_PC];
	ctx->pred_regs = regs[HEXAGON_GDB_P3_0];
	ctx->sa0 = regs[HEXAGON_GDB_SA0];
	ctx->lc0 = regs[HEXAGON_GDB_LC0];
	ctx->sa1 = regs[HEXAGON_GDB_SA1];
	ctx->lc1 = regs[HEXAGON_GDB_LC1];
	ctx->m0 = regs[HEXAGON_GDB_M0];
	ctx->m1 = regs[HEXAGON_GDB_M1];
	ctx->usr = regs[HEXAGON_GDB_USR];
	memcpy(ctrl, &regs[HEXAGON_GDB_UGP], sizeof(ctrl));
	__asm__ volatile("c11:10 = %0\n\t"
			 "c13:12 = %1"
			 : : "r"(ctrl[0]), "r"(ctrl[1]));
}

/* Report a stop at pc and run the debugger loop */
static void gdb_enter(struct event_context *ctx, uint32_t pc)
{
	text_set_writable(true);
	step_disarm(ctx);
	regs_from_ctx(ctx, pc);

	stub.ctx.exception = GDB_EXCEPTION_BREAKPOINT;
	stub.step_pending = false;
	(void)z_gdb_main_loop(&stub.ctx);

	regs_to_ctx(ctx);
	pc = stub.ctx.regs[HEXAGON_GDB_PC];

	if (stub.step_pending) {
		step_arm(ctx, pc);
	}

	text_set_writable(false);
}

bool z_hexagon_gdb_trap(struct event_context *ctx)
{
	uint32_t pc = ctx->gelr;
	uint32_t trap_pc = pc - sizeof(uint32_t);

	if (FIELD_GET(GSR_CAUSE, ctx->gsr) != BREAK_CAUSE) {
		return false;
	}

	if ((bp_at(stub.bps, ARRAY_SIZE(stub.bps), trap_pc) != NULL) ||
	    (bp_at(stub.step_bps, stub.step_bp_count, trap_pc) != NULL)) {
		pc = trap_pc;
	}

	gdb_enter(ctx, pc);

	return true;
}

void arch_gdb_init(void)
{
	__asm__ volatile("trap0(#%0)" : : "i"(BREAK_CAUSE) : "memory");
}

void arch_gdb_continue(void)
{
	stub.step_pending = false;
}

void arch_gdb_step(void)
{
	stub.step_pending = true;
}

size_t arch_gdb_reg_readall(struct gdb_ctx *ctx, uint8_t *buf, size_t buflen)
{
	if (buflen < ((sizeof(ctx->regs) * 2U) + 1U)) {
		return 0;
	}

	return bin2hex((const uint8_t *)ctx->regs, sizeof(ctx->regs), buf, buflen);
}

size_t arch_gdb_reg_writeall(struct gdb_ctx *ctx, uint8_t *hex, size_t hexlen)
{
	uint32_t regs[HEXAGON_GDB_NUM_REGS];

	if (hexlen != (sizeof(regs) * 2U)) {
		return 0;
	}

	if (hex2bin(hex, hexlen, (uint8_t *)regs, sizeof(regs)) == 0U) {
		return 0;
	}

	for (uint32_t i = 0; i < HEXAGON_GDB_NUM_REGS; i++) {
		if (reg_writable(i)) {
			ctx->regs[i] = regs[i];
		}
	}

	return hexlen;
}

size_t arch_gdb_reg_readone(struct gdb_ctx *ctx, uint8_t *buf, size_t buflen, uint32_t regno)
{
	if ((regno >= HEXAGON_GDB_NUM_REGS) || (buflen < ((sizeof(uint32_t) * 2U) + 1U))) {
		return 0;
	}

	return bin2hex((const uint8_t *)&ctx->regs[regno], sizeof(uint32_t), buf, buflen);
}

size_t arch_gdb_reg_writeone(struct gdb_ctx *ctx, uint8_t *hex, size_t hexlen, uint32_t regno)
{
	if ((regno >= HEXAGON_GDB_NUM_REGS) || !reg_writable(regno) ||
	    (hexlen != (sizeof(uint32_t) * 2U))) {
		return 0;
	}

	return hex2bin(hex, hexlen, (uint8_t *)&ctx->regs[regno], sizeof(uint32_t));
}

static int bp_update(uint8_t type, uintptr_t addr, uint32_t kind, bool add)
{
	struct hexagon_gdb_bp *bp;

	ARG_UNUSED(kind);

	/* Software breakpoints only */
	if (type != HEXAGON_GDB_BP_SW) {
		return HEXAGON_GDB_BP_UNSUPPORTED;
	}

	if ((addr == 0U) || !IS_ALIGNED(addr, sizeof(uint32_t))) {
		return HEXAGON_GDB_BP_ERROR;
	}

	bp = bp_find(addr);
	if (!add) {
		if (bp == NULL) {
			return HEXAGON_GDB_BP_ERROR;
		}

		insn_restore(bp);
		bp->addr = 0U;
		return HEXAGON_GDB_BP_OK;
	}

	if (bp != NULL) {
		return HEXAGON_GDB_BP_OK;
	}

	bp = bp_find(0U);
	if ((bp == NULL) || !insn_patch(addr, &bp->insn)) {
		return HEXAGON_GDB_BP_ERROR;
	}

	bp->addr = addr;

	return HEXAGON_GDB_BP_OK;
}

int arch_gdb_add_breakpoint(struct gdb_ctx *ctx, uint8_t type, uintptr_t addr, uint32_t kind)
{
	ARG_UNUSED(ctx);

	return bp_update(type, addr, kind, true);
}

int arch_gdb_remove_breakpoint(struct gdb_ctx *ctx, uint8_t type, uintptr_t addr, uint32_t kind)
{
	ARG_UNUSED(ctx);

	return bp_update(type, addr, kind, false);
}

void arch_gdb_post_memory_write(uintptr_t addr, size_t len, uint8_t align)
{
	ARG_UNUSED(align);

	(void)hexagon_vm_cache_idsync(addr, len);
}

void arch_gdb_detach(void)
{
	for (size_t i = 0; i < ARRAY_SIZE(stub.bps); i++) {
		if (stub.bps[i].addr != 0U) {
			insn_restore(&stub.bps[i]);
			stub.bps[i].addr = 0U;
		}
	}
}

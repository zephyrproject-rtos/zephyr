/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <inttypes.h>
#include <stdio.h>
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
#define GSR_SS    BIT(29)
#define GSR_IE    BIT(HEXAGON_VM_GSR_IE_BIT)
#define GSR_UM    BIT(HEXAGON_VM_GSR_UM_BIT)

/* HVM general exception causes, GSR.CAUSE, besides those of hexagon_vm.h */
#define CAUSE_BUS_ERROR     0x01U
#define CAUSE_FETCH_NO_X    0x11U
#define CAUSE_FETCH_NO_UX   0x12U
#define CAUSE_PC_MISALIGNED 0x1eU
#define CAUSE_MISALIGNED_LD 0x20U
#define CAUSE_MISALIGNED_ST 0x21U
#define CAUSE_NO_UREAD      0x24U
#define CAUSE_NO_UWRITE     0x25U

/* trap0 immediates of lldb breakpoints and fatal error stops */
#define BREAK_CAUSE 0xdbU
#define ABORT_CAUSE 0xdcU
#define GDB_SIGABRT 6U

#define MAX_BREAKPOINTS 8U

struct hexagon_gdb_bp {
	/* Requested address, 0 if free */
	uint32_t addr;
	/* Start of the packet holding addr */
	uint32_t patch;
	uint32_t insn;
	bool inserted;
};

/* Excluded from watched pages as a whole, see hexagon_gdb_state_overlaps() */
static struct {
	struct gdb_ctx ctx;
	struct hexagon_gdb_bp bps[MAX_BREAKPOINTS];
	struct hexagon_gdb_bp step_bps[HEXAGON_GDB_MAX_STEP_TARGETS];
	size_t step_bp_count;
	uint32_t step_saved_ie;
	/* The watchpoint reported by the current stop */
	struct hexagon_gdb_wp stop_wp;
	/* Signal of the last resume packet */
	uint8_t resume_sig;
	bool step_pending;
	/* The step in progress uses GSR.SS */
	bool step_hw;
	/* The step only steps over a breakpoint */
	bool step_silent;
	/* Stopped in user mode, with the SP in GOSP */
	bool stop_user;
	/* arch_gdb_init() has run */
	bool ready;
	/* Faults in the stub are fatal */
	bool in_stub;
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

bool hexagon_gdb_state_overlaps(uintptr_t start, size_t size)
{
	return (start < ((uintptr_t)&stub + sizeof(stub))) && ((uintptr_t)&stub < (start + size));
}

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

static void watch_arm(bool armed)
{
	if (IS_ENABLED(CONFIG_HEXAGON_GDBSTUB_WATCH)) {
		hexagon_gdb_watch_arm(armed);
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
	if (hexagon_gdb_is_text(bp->patch)) {
		text_set_writable(true);
	}

	*(volatile uint32_t *)bp->patch = bp->insn;
	(void)hexagon_vm_cache_idsync(bp->patch, sizeof(uint32_t));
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

/* A breakpoint of bps patching addr, only an inserted one if inserted */
static struct hexagon_gdb_bp *bp_at(struct hexagon_gdb_bp *bps, size_t count, uint32_t addr,
				    bool inserted)
{
	for (size_t i = 0; i < count; i++) {
		if ((bps[i].addr != 0U) && (bps[i].patch == addr) &&
		    (bps[i].inserted || !inserted)) {
			return &bps[i];
		}
	}

	return NULL;
}

/* Insert all breakpoints but those at skip. Breakpoints may share a packet. */
static void bps_insert(uint32_t skip)
{
	for (size_t i = 0; i < ARRAY_SIZE(stub.bps); i++) {
		struct hexagon_gdb_bp *bp = &stub.bps[i];

		if ((bp->addr == 0U) || bp->inserted || (bp->patch == skip) ||
		    (bp_at(stub.bps, ARRAY_SIZE(stub.bps), bp->patch, true) != NULL)) {
			continue;
		}

		bp->inserted = insn_patch(bp->patch, &bp->insn);
	}
}

static void bps_remove(void)
{
	for (size_t i = 0; i < ARRAY_SIZE(stub.bps); i++) {
		if (stub.bps[i].inserted) {
			insn_restore(&stub.bps[i]);
			stub.bps[i].inserted = false;
		}
	}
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

		/* Breakpoints there trap anyway, but the one at pc. */
		if (((t != pc) && (bp_at(stub.bps, ARRAY_SIZE(stub.bps), t, false) != NULL)) ||
		    (bp_at(stub.step_bps, stub.step_bp_count, t, false) != NULL)) {
			continue;
		}

		/* A target at pc would trap before the packet runs. */
		if ((t == pc) || !hexagon_gdb_is_text(t) || !insn_patch(t, &bp->insn)) {
			all = false;
			continue;
		}

		bp->addr = t;
		bp->patch = t;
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

static bool step_arm(struct event_context *ctx, uint32_t pc)
{
	uint32_t words[HEXAGON_GDB_MAX_PACKET_WORDS];
	size_t n = hexagon_gdb_packet_read(pc, words);
	bool traps = hexagon_gdb_packet_traps(words, n);
	bool stops;

	if (IS_ENABLED(CONFIG_HEXAGON_GDBSTUB_HW_STEP) && !traps) {
		ctx->gsr |= GSR_SS;
		stub.step_hw = true;
		stops = true;
	} else {
		stops = step_insert(pc, words, n);
	}

	if (stops && !traps) {
		stub.step_saved_ie = ctx->gsr & GSR_IE;
		ctx->gsr &= ~GSR_IE;
	}

	return stub.step_hw || (stub.step_bp_count > 0U);
}

static void step_disarm(struct event_context *ctx)
{
	step_remove();
	ctx->gsr = (ctx->gsr & ~GSR_SS) | stub.step_saved_ie;
	stub.step_saved_ie = 0U;
	stub.step_hw = false;
	stub.step_silent = false;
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
static void gdb_enter(struct event_context *ctx, uint32_t pc, unsigned int sig)
{
	uint32_t stop_pc = pc;
	bool watch_defer;

	stub.in_stub = true;
	watch_arm(false);
	text_set_writable(true);
	step_disarm(ctx);
	bps_remove();
	regs_from_ctx(ctx, pc);

	stub.ctx.exception = sig;
	stub.step_pending = false;
	(void)z_gdb_main_loop(&stub.ctx);

	regs_to_ctx(ctx);
	pc = stub.ctx.regs[HEXAGON_GDB_PC];

	/* Resuming at a watchpoint hit steps over the access first. */
	watch_defer = (stub.stop_wp.len != 0U) && (pc == stop_pc);
	if (stub.step_pending || watch_defer ||
	    (bp_at(stub.bps, ARRAY_SIZE(stub.bps), pc, false) != NULL)) {
		stub.step_silent = step_arm(ctx, pc) && !stub.step_pending;
	}

	bps_insert(pc);
	text_set_writable(false);
	watch_arm(!watch_defer);
	stub.in_stub = false;
}

/* Put back the stepped-over breakpoint and resume at pc */
static void step_over_done(struct event_context *ctx, uint32_t pc)
{
	step_disarm(ctx);
	bps_insert(0U);
	text_set_writable(false);
	watch_arm(true);
	ctx->gelr = pc;
}

/* Step over an access to a watched page that hits no watchpoint */
static void watch_step_over(struct event_context *ctx)
{
	uint32_t pc = ctx->gelr;

	watch_arm(false);
	if (stub.step_hw) {
		ctx->gsr |= GSR_SS;
	} else if (stub.step_bp_count == 0U) {
		regs_from_ctx(ctx, pc);
		stub.step_silent = step_arm(ctx, pc);
	} else {
		/* The step breakpoints are still inserted */
	}
	text_set_writable(false);
}

bool z_hexagon_gdb_trap(struct event_context *ctx)
{
	uint32_t cause = FIELD_GET(GSR_CAUSE, ctx->gsr);
	uint32_t pc = ctx->gelr;
	uint32_t trap_pc = pc - sizeof(uint32_t);

	if (stub.in_stub) {
		return false;
	}

	/* Fatal errors trap from the kernel, see z_hexagon_gdb_abort() */
	if ((cause == ABORT_CAUSE) && ((ctx->gsr & GSR_UM) == 0U)) {
		gdb_enter(ctx, pc, GDB_SIGABRT);
		return true;
	}

	if (cause != BREAK_CAUSE) {
		return false;
	}

	if (bp_at(stub.bps, ARRAY_SIZE(stub.bps), trap_pc, true) != NULL) {
		pc = trap_pc;
	} else if (bp_at(stub.step_bps, stub.step_bp_count, trap_pc, false) != NULL) {
		if (stub.step_silent) {
			step_over_done(ctx, trap_pc);
			return true;
		}

		pc = trap_pc;
	} else {
		/* Not ours, e.g. arch_gdb_init() */
	}

	gdb_enter(ctx, pc, GDB_EXCEPTION_BREAKPOINT);

	return true;
}

static unsigned int fault_signal(unsigned int event_num, uint32_t cause)
{
	if (event_num == HEXAGON_EVENT_MACHINE_CHECK) {
		return GDB_EXCEPTION_MEMORY_FAULT;
	}

	if (event_num == HEXAGON_EVENT_DEBUG) {
		return GDB_EXCEPTION_BREAKPOINT;
	}

	switch (cause) {
	case CAUSE_BUS_ERROR:
	case CAUSE_PC_MISALIGNED:
	case CAUSE_MISALIGNED_LD:
	case CAUSE_MISALIGNED_ST:
		return GDB_EXCEPTION_MEMORY_FAULT;
	case CAUSE_FETCH_NO_X:
	case CAUSE_FETCH_NO_UX:
	case HEXAGON_CAUSE_PAGE_FAULT:
	case HEXAGON_CAUSE_NO_WRITE:
	case CAUSE_NO_UREAD:
	case CAUSE_NO_UWRITE:
	case HEXAGON_CAUSE_STACK_LIMIT:
		return GDB_EXCEPTION_INVALID_MEMORY;
	default:
		/* Invalid packet, privilege and unknown causes */
		return GDB_EXCEPTION_INVALID_INSTRUCTION;
	}
}

bool z_hexagon_gdb_fault(unsigned int event_num, struct event_context *ctx)
{
	uint32_t cause = FIELD_GET(GSR_CAUSE, ctx->gsr);
	unsigned int sig;

	if (!stub.ready || stub.in_stub) {
		return false;
	}

	/* GELR is the next packet */
	if ((event_num == HEXAGON_EVENT_DEBUG) && stub.step_hw && stub.step_silent) {
		step_over_done(ctx, ctx->gelr);
		return true;
	}

	sig = fault_signal(event_num, cause);
	if (IS_ENABLED(CONFIG_HEXAGON_GDBSTUB_WATCH) &&
	    (event_num == HEXAGON_EVENT_GENERAL_EXCEPTION) &&
	    hexagon_gdb_watch_fault(cause, ctx->badva, &stub.stop_wp)) {
		if (stub.stop_wp.len == 0U) {
			watch_step_over(ctx);
			return true;
		}

		sig = GDB_EXCEPTION_BREAKPOINT;
	}

	/* Resuming with a signal takes the fatal path */
	gdb_enter(ctx, ctx->gelr, sig);
	stub.stop_wp.len = 0U;

	return stub.resume_sig == 0U;
}

void z_hexagon_gdb_abort(unsigned int reason)
{
	register uint32_t r0 __asm__("r0") = reason;

	if (stub.ready && !stub.in_stub) {
		__asm__ volatile("trap0(#%1)" : : "r"(r0), "i"(ABORT_CAUSE) : "memory");
	}
}

void arch_gdb_resume_signal(struct gdb_ctx *ctx, uint8_t sig)
{
	ARG_UNUSED(ctx);

	stub.resume_sig = sig;
}

void arch_gdb_init(void)
{
	stub.ready = true;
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

/* Breakpoints are inserted on resume, and never while the stub runs. */
static int bp_update(uint8_t type, uintptr_t addr, uint32_t kind, bool add)
{
	struct hexagon_gdb_bp *bp;
	uint32_t patch;
	uint8_t align;

	if ((type >= HEXAGON_GDB_WP_WRITE) && (type <= HEXAGON_GDB_WP_ACCESS)) {
		if (!IS_ENABLED(CONFIG_HEXAGON_GDBSTUB_WATCH)) {
			return HEXAGON_GDB_BP_UNSUPPORTED;
		}

		return add ? hexagon_gdb_watch_add(type, addr, kind)
			   : hexagon_gdb_watch_remove(type, addr, kind);
	}

	/* HVM has no debug registers, so hardware breakpoints are software ones */
	if ((type != HEXAGON_GDB_BP_SW) && (type != HEXAGON_GDB_BP_HW)) {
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

		bp->addr = 0U;
		return HEXAGON_GDB_BP_OK;
	}

	if (bp != NULL) {
		return HEXAGON_GDB_BP_OK;
	}

	/* Packets outside text cannot be delimited. */
	bp = bp_find(0U);
	patch = hexagon_gdb_is_text(addr) ? hexagon_gdb_packet_start(addr) : addr;
	if ((bp == NULL) || (!hexagon_gdb_is_text(patch) &&
			     !gdb_mem_can_write(patch, sizeof(uint32_t), &align))) {
		return HEXAGON_GDB_BP_ERROR;
	}

	*bp = (struct hexagon_gdb_bp){.addr = addr, .patch = patch};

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

uint32_t arch_gdb_num_watchpoints(void)
{
	return IS_ENABLED(CONFIG_HEXAGON_GDBSTUB_WATCH) ? HEXAGON_GDB_MAX_WATCHPOINTS : 0U;
}

size_t arch_gdb_stop_info(struct gdb_ctx *ctx, char *buf, size_t buflen)
{
	static const char *const keys[] = {
		[HEXAGON_GDB_WP_WRITE] = "watch",
		[HEXAGON_GDB_WP_READ] = "rwatch",
		[HEXAGON_GDB_WP_ACCESS] = "awatch",
	};

	ARG_UNUSED(ctx);

	if (stub.stop_wp.len == 0U) {
		return 0;
	}

	return hexagon_gdb_fmt_len(snprintf(buf, buflen, "%s:%08" PRIx32 ";",
					    keys[stub.stop_wp.type], stub.stop_wp.addr),
				   buflen);
}

void arch_gdb_detach(void)
{
	memset(stub.bps, 0, sizeof(stub.bps));

	if (IS_ENABLED(CONFIG_HEXAGON_GDBSTUB_WATCH)) {
		hexagon_gdb_watch_forget();
	}
}

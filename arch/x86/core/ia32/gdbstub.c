/*
 * Copyright (c) 2020 Intel Corporation.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <kernel_internal.h>
#include <ia32/exception.h>
#include <inttypes.h>
#include <zephyr/debug/gdbstub.h>


static struct gdb_ctx debug_ctx;

#define GDB_NUM_SW_BREAKPOINTS 16
#define X86_INT3               0xccU

/* Z and z packet type of a software breakpoint */
#define GDB_SW_BREAKPOINT      0U

/* int3 is in memory only while the target runs */
static struct {
	uintptr_t addr;
	uint8_t insn;
} sw_breakpoints[GDB_NUM_SW_BREAKPOINTS];

static void sw_breakpoints_insert(void)
{
	ARRAY_FOR_EACH_PTR(sw_breakpoints, bp) {
		if (bp->addr != 0U) {
			bp->insn = *(uint8_t *)bp->addr;
			*(uint8_t *)bp->addr = X86_INT3;
		}
	}
}

static void sw_breakpoints_remove(void)
{
	ARRAY_FOR_EACH_PTR(sw_breakpoints, bp) {
		if (bp->addr != 0U) {
			*(uint8_t *)bp->addr = bp->insn;
		}
	}
}

/**
 * Currently we just handle vectors 1 and 3 but lets keep it generic
 * to be able to notify other exceptions in the future
 */
static unsigned int get_exception(unsigned int vector)
{
	unsigned int exception;

	switch (vector) {
	case IV_DIVIDE_ERROR:
		exception = GDB_EXCEPTION_DIVIDE_ERROR;
		break;
	case IV_DEBUG:
		exception = GDB_EXCEPTION_BREAKPOINT;
		break;
	case IV_BREAKPOINT:
		exception = GDB_EXCEPTION_BREAKPOINT;
		break;
	case IV_OVERFLOW:
		exception = GDB_EXCEPTION_OVERFLOW;
		break;
	case IV_BOUND_RANGE:
		exception = GDB_EXCEPTION_OVERFLOW;
		break;
	case IV_INVALID_OPCODE:
		exception = GDB_EXCEPTION_INVALID_INSTRUCTION;
		break;
	case IV_DEVICE_NOT_AVAILABLE:
		exception = GDB_EXCEPTION_DIVIDE_ERROR;
		break;
	case IV_DOUBLE_FAULT:
		exception = GDB_EXCEPTION_MEMORY_FAULT;
		break;
	case IV_COPROC_SEGMENT_OVERRUN:
		exception = GDB_EXCEPTION_INVALID_MEMORY;
		break;
	case IV_INVALID_TSS:
		exception = GDB_EXCEPTION_INVALID_MEMORY;
		break;
	case IV_SEGMENT_NOT_PRESENT:
		exception = GDB_EXCEPTION_INVALID_MEMORY;
		break;
	case IV_STACK_FAULT:
		exception = GDB_EXCEPTION_INVALID_MEMORY;
		break;
	case IV_GENERAL_PROTECTION:
		exception = GDB_EXCEPTION_INVALID_MEMORY;
		break;
	case IV_PAGE_FAULT:
		exception = GDB_EXCEPTION_INVALID_MEMORY;
		break;
	case IV_X87_FPU_FP_ERROR:
		exception = GDB_EXCEPTION_MEMORY_FAULT;
		break;
	default:
		exception = GDB_EXCEPTION_MEMORY_FAULT;
		break;
	}

	return exception;
}

/*
 * Debug exception handler.
 */
static void z_gdb_interrupt(unsigned int vector, struct arch_esf *esf)
{
	debug_ctx.exception = get_exception(vector);

	debug_ctx.registers[GDB_EAX] = esf->eax;
	debug_ctx.registers[GDB_ECX] = esf->ecx;
	debug_ctx.registers[GDB_EDX] = esf->edx;
	debug_ctx.registers[GDB_EBX] = esf->ebx;
	debug_ctx.registers[GDB_ESP] = esf->esp;
	debug_ctx.registers[GDB_EBP] = esf->ebp;
	debug_ctx.registers[GDB_ESI] = esf->esi;
	debug_ctx.registers[GDB_EDI] = esf->edi;
	debug_ctx.registers[GDB_PC] = esf->eip;
	debug_ctx.registers[GDB_CS] = esf->cs;
	debug_ctx.registers[GDB_EFLAGS]  = esf->eflags;
	debug_ctx.registers[GDB_SS] = esf->ss;
	debug_ctx.registers[GDB_DS] = esf->ds;
	debug_ctx.registers[GDB_ES] = esf->es;
	debug_ctx.registers[GDB_FS] = esf->fs;
	debug_ctx.registers[GDB_GS] = esf->gs;

	/* Report a hit at the breakpoint address, not after the int3 */
	if (vector == IV_BREAKPOINT) {
		ARRAY_FOR_EACH_PTR(sw_breakpoints, bp) {
			if (bp->addr == (esf->eip - sizeof(bp->insn))) {
				debug_ctx.registers[GDB_PC] = bp->addr;
				break;
			}
		}
	}

	sw_breakpoints_remove();
	z_gdb_main_loop(&debug_ctx);
	sw_breakpoints_insert();

	esf->eax = debug_ctx.registers[GDB_EAX];
	esf->ecx = debug_ctx.registers[GDB_ECX];
	esf->edx = debug_ctx.registers[GDB_EDX];
	esf->ebx = debug_ctx.registers[GDB_EBX];
	esf->esp = debug_ctx.registers[GDB_ESP];
	esf->ebp = debug_ctx.registers[GDB_EBP];
	esf->esi = debug_ctx.registers[GDB_ESI];
	esf->edi = debug_ctx.registers[GDB_EDI];
	esf->eip = debug_ctx.registers[GDB_PC];
	esf->cs = debug_ctx.registers[GDB_CS];
	esf->eflags = debug_ctx.registers[GDB_EFLAGS];
	esf->ss = debug_ctx.registers[GDB_SS];
	esf->ds = debug_ctx.registers[GDB_DS];
	esf->es = debug_ctx.registers[GDB_ES];
	esf->fs = debug_ctx.registers[GDB_FS];
	esf->gs = debug_ctx.registers[GDB_GS];
}

void arch_gdb_continue(void)
{
	/* Clear the TRAP FLAG bit */
	debug_ctx.registers[GDB_EFLAGS] &= ~BIT(8);
}

void arch_gdb_step(void)
{
	/* Set the TRAP FLAG bit */
	debug_ctx.registers[GDB_EFLAGS] |= BIT(8);
}

size_t arch_gdb_reg_readall(struct gdb_ctx *ctx, uint8_t *buf, size_t buflen)
{
	size_t ret;

	if (buflen < (sizeof(ctx->registers) * 2)) {
		ret = 0;
	} else {
		ret = bin2hex((const uint8_t *)&(ctx->registers),
			      sizeof(ctx->registers), buf, buflen);
	}

	return ret;
}

size_t arch_gdb_reg_writeall(struct gdb_ctx *ctx, uint8_t *hex, size_t hexlen)
{
	size_t ret;

	if (hexlen != (sizeof(ctx->registers) * 2)) {
		ret = 0;
	} else {
		ret = hex2bin(hex, hexlen,
			      (uint8_t *)&(ctx->registers),
			      sizeof(ctx->registers));
	}

	return ret;
}

size_t arch_gdb_reg_readone(struct gdb_ctx *ctx, uint8_t *buf, size_t buflen,
			    uint32_t regno)
{
	size_t ret;

	if (buflen < (sizeof(unsigned int) * 2)) {
		/* Make sure there is enough space to write hex string */
		ret = 0;
	} else if (regno >= GDB_STUB_NUM_REGISTERS) {
		/* Return hex string "xx" to tell GDB that this register
		 * is not available. So GDB will continue probing other
		 * registers instead of stopping in the middle of
		 * "info registers all".
		 */
		memcpy(buf, "xx", 2);
		ret = 2;
	} else {
		ret = bin2hex((const uint8_t *)&(ctx->registers[regno]),
			      sizeof(ctx->registers[regno]),
			      buf, buflen);
	}

	return ret;
}

size_t arch_gdb_reg_writeone(struct gdb_ctx *ctx, uint8_t *hex, size_t hexlen,
			     uint32_t regno)
{
	size_t ret;

	if (regno == GDB_ORIG_EAX) {
		/* GDB requires orig_eax that seems to be
		 * Linux specific. Unfortunately if we just
		 * return error, GDB will stop working.
		 * So just fake an OK response by saying
		 * that we have processed the hex string.
		 */
		ret = hexlen;
	} else if (regno >= GDB_STUB_NUM_REGISTERS) {
		ret = 0;
	} else if (hexlen != (sizeof(unsigned int) * 2)) {
		/* Make sure the input hex string matches register size */
		ret = 0;
	} else {
		ret = hex2bin(hex, hexlen,
			      (uint8_t *)&(ctx->registers[regno]),
			      sizeof(ctx->registers[regno]));
	}

	return ret;
}

/* i386 System V psABI DWARF register numbers */
enum x86_dwarf_reg {
	X86_DWARF_EAX = 0,
	X86_DWARF_ECX,
	X86_DWARF_EDX,
	X86_DWARF_EBX,
	X86_DWARF_ESP,
	X86_DWARF_EBP,
	X86_DWARF_ESI,
	X86_DWARF_EDI,
	X86_DWARF_EIP,
	X86_DWARF_EFLAGS,
	X86_DWARF_ES = 40,
	X86_DWARF_CS,
	X86_DWARF_SS,
	X86_DWARF_DS,
	X86_DWARF_FS,
	X86_DWARF_GS,
};

size_t arch_gdb_reg_info(uint32_t regno, char *buf, size_t buflen)
{
	static const struct {
		const char *name;
		const char *generic;
		enum x86_dwarf_reg dwarf;
	} regs[GDB_STUB_NUM_REGISTERS] = {
		[GDB_EAX] = {"eax", NULL, X86_DWARF_EAX},
		[GDB_ECX] = {"ecx", NULL, X86_DWARF_ECX},
		[GDB_EDX] = {"edx", NULL, X86_DWARF_EDX},
		[GDB_EBX] = {"ebx", NULL, X86_DWARF_EBX},
		[GDB_ESP] = {"esp", "sp", X86_DWARF_ESP},
		[GDB_EBP] = {"ebp", "fp", X86_DWARF_EBP},
		[GDB_ESI] = {"esi", NULL, X86_DWARF_ESI},
		[GDB_EDI] = {"edi", NULL, X86_DWARF_EDI},
		[GDB_PC] = {"eip", "pc", X86_DWARF_EIP},
		[GDB_EFLAGS] = {"eflags", "flags", X86_DWARF_EFLAGS},
		[GDB_CS] = {"cs", NULL, X86_DWARF_CS},
		[GDB_SS] = {"ss", NULL, X86_DWARF_SS},
		[GDB_DS] = {"ds", NULL, X86_DWARF_DS},
		[GDB_ES] = {"es", NULL, X86_DWARF_ES},
		[GDB_FS] = {"fs", NULL, X86_DWARF_FS},
		[GDB_GS] = {"gs", NULL, X86_DWARF_GS},
	};
	const size_t size = sizeof(debug_ctx.registers[0]);
	int len;

	if (regno >= GDB_STUB_NUM_REGISTERS) {
		return 0;
	}

	len = snprintf(buf, buflen,
		       "name:%s;bitsize:%zu;offset:%zu;encoding:uint;format:hex;"
		       "set:General Purpose Registers;dwarf:%d;ehframe:%d;%s%s%s",
		       regs[regno].name, size * BITS_PER_BYTE, regno * size, regs[regno].dwarf,
		       regs[regno].dwarf, (regs[regno].generic != NULL) ? "generic:" : "",
		       (regs[regno].generic != NULL) ? regs[regno].generic : "",
		       (regs[regno].generic != NULL) ? ";" : "");

	return ((len < 0) || ((size_t)len >= buflen)) ? 0 : (size_t)len;
}

size_t arch_gdb_host_info(char *buf, size_t buflen)
{
	static const char triple[] = "i386-unknown-unknown-elf";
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

	n += hex;
	len = snprintf(buf + n, buflen - n, ";ptrsize:%zu;endian:little;", sizeof(void *));

	return ((len < 0) || ((size_t)len >= (buflen - n))) ? 0 : (n + (size_t)len);
}

int arch_gdb_add_breakpoint(struct gdb_ctx *ctx, uint8_t type,
			    uintptr_t addr, uint32_t kind)
{
	uintptr_t *slot = NULL;

	ARG_UNUSED(ctx);
	ARG_UNUSED(kind);

	if ((type != GDB_SW_BREAKPOINT) || (addr == 0U)) {
		return -2;
	}

	ARRAY_FOR_EACH_PTR(sw_breakpoints, bp) {
		if (bp->addr == addr) {
			return 0;
		}

		if ((slot == NULL) && (bp->addr == 0U)) {
			slot = &bp->addr;
		}
	}

	if (slot == NULL) {
		return -1;
	}

	*slot = addr;
	return 0;
}

int arch_gdb_remove_breakpoint(struct gdb_ctx *ctx, uint8_t type,
			       uintptr_t addr, uint32_t kind)
{
	ARG_UNUSED(ctx);
	ARG_UNUSED(kind);

	if (type != GDB_SW_BREAKPOINT) {
		return -2;
	}

	ARRAY_FOR_EACH_PTR(sw_breakpoints, bp) {
		if (bp->addr == addr) {
			bp->addr = 0U;
			return 0;
		}
	}

	return -1;
}

void arch_gdb_detach(void)
{
	(void)memset(sw_breakpoints, 0, sizeof(sw_breakpoints));
}

static __used void z_gdb_debug_isr(struct arch_esf *esf)
{
#ifdef CONFIG_GDBSTUB_TRACE
	printk("gdbstub:enter %s (IV_DEBUG)\n", __func__);
#endif

	z_gdb_interrupt(IV_DEBUG, esf);

#ifdef CONFIG_GDBSTUB_TRACE
	printk("gdbstub:exit %s (IV_DEBUG)\n", __func__);
#endif
}

static __used void z_gdb_break_isr(struct arch_esf *esf)
{
#ifdef CONFIG_GDBSTUB_TRACE
	printk("gdbstub:enter %s (IV_BREAKPOINT)\n", __func__);
#endif

	z_gdb_interrupt(IV_BREAKPOINT, esf);

#ifdef CONFIG_GDBSTUB_TRACE
	printk("gdbstub:exit %s (IV_BREAKPOINT)\n", __func__);
#endif
}

void arch_gdb_init(void)
{
#ifdef CONFIG_GDBSTUB_TRACE
	printk("gdbstub:%s awaits GDB connection\n", __func__);
#endif

	__asm__ volatile ("int3");

#ifdef CONFIG_GDBSTUB_TRACE
	printk("gdbstub:%s GDB is connected\n", __func__);
#endif
}

/* Hook current IDT. */
_EXCEPTION_CONNECT_NOCODE(z_gdb_debug_isr, IV_DEBUG, 3);
_EXCEPTION_CONNECT_NOCODE(z_gdb_break_isr, IV_BREAKPOINT, 3);

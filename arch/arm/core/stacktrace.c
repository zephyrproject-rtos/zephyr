/*
 * Copyright (C) 2025 Synaptics Incorporated
 * Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 *
 * Author: Jisheng Zhang <jszhang@kernel.org>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/debug/symtab.h>
#include <zephyr/kernel.h>
#include <zephyr/arch/exception.h>
#include <zephyr/linker/linker-defs.h>
#include <kernel_internal.h>
#include <zephyr/logging/log.h>

LOG_MODULE_DECLARE(os, CONFIG_KERNEL_LOG_LEVEL);

#define EXIDX_CANTUNWIND	0x1
#define EHABI_ENTRY_MASK	0xff000000
#define EHABI_ENTRY_SU16	0x80000000
#define EHABI_ENTRY_LU16	0x81000000

struct unwind_control_block {
	uint32_t vrs[16];
	const struct k_thread *thread;
	const uint32_t *insn;
	int total;
	int byte;
};

struct unwind_index {
	uint32_t offset;
	uint32_t insn;
};

extern const struct unwind_index __exidx_start[];
extern const struct unwind_index __exidx_end[];

static ALWAYS_INLINE uint32_t prel31_to_addr(const uint32_t *prel31)
{
	int offset = (((int)(*prel31)) << 1) >> 1;

	return (uint32_t)prel31 + offset;
}

static const struct unwind_index *unwind_find_index(const struct unwind_index *start,
						    const struct unwind_index *end,
						    uint32_t pc)
{
	const struct unwind_index *mid;

	while (start < end - 1) {
		mid = start + ((end - start + 1) / 2);
		if (pc < prel31_to_addr(&mid->offset)) {
			end = mid;
		} else {
			start = mid;
		}
	}

	return start;
}

static bool in_range(uintptr_t addr, uintptr_t start, size_t size)
{
	return (addr >= start) && ((addr - start) < size);
}

static bool in_stack_bound(uintptr_t sp, const struct k_thread *thread)
{
	if (!IS_ALIGNED(sp, sizeof(uint32_t))) {
		return false;
	}

	for (int i = 0; i < CONFIG_MP_MAX_NUM_CPUS; i++) {
		if (in_range(sp, (uintptr_t)K_KERNEL_STACK_BUFFER(z_interrupt_stacks[i]),
			     CONFIG_ISR_STACK_SIZE)) {
			return true;
		}
	}

	if (thread == NULL) {
		return false;
	}

#if defined(CONFIG_USERSPACE)
	if ((thread->arch.priv_stack_start != 0U) &&
	    in_range(sp, thread->arch.priv_stack_start,
		     thread->arch.priv_stack_end - thread->arch.priv_stack_start)) {
		return true;
	}
#endif

#if defined(CONFIG_THREAD_STACK_INFO)
	return in_range(sp, thread->stack_info.start, thread->stack_info.size);
#else
	ARG_UNUSED(thread);

	return true;
#endif
}

/* Pop one word from the virtual SP, if it points into a stack */
static bool unwind_pop(const struct unwind_control_block *ucb, uint32_t **vsp, uint32_t *val)
{
	if (!in_stack_bound((uintptr_t)*vsp, ucb->thread)) {
		return false;
	}

	*val = **vsp;
	(*vsp)++;

	return true;
}

static uint8_t unwind_exec_get_next(struct unwind_control_block *ucb)
{
	uint8_t insn;

	insn = ((*ucb->insn) >> (ucb->byte * 8)) & 0xff;

	if (ucb->byte == 0) {
		++ucb->insn;
		ucb->byte = 3;
	} else {
		--ucb->byte;
	}
	--ucb->total;

	return insn;
}

typedef bool (*unwind_insn_fn)(struct unwind_control_block *ucb, uint8_t insn);
struct unwind_insn_entry {
	uint8_t insn_msk;
	uint8_t insn_val;
	unwind_insn_fn insn_fn;
};

/*
 * vsp = vsp + (xxxxxx << 2) + 4
 */
static bool insn_00xxxxxx(struct unwind_control_block *ucb, uint8_t insn)
{
	ucb->vrs[13] += ((insn & 0x3f) << 2) + 4;

	return true;
}

/*
 * vsp = vsp - (xxxxxx << 2) - 4
 */
static bool insn_01xxxxxx(struct unwind_control_block *ucb, uint8_t insn)
{
	ucb->vrs[13] -= ((insn & 0x3f) << 2) + 4;

	return true;
}

/*
 * 10000000_00000000: Refuse to unwind
 * 1000iiii_iiiiiiii(i not all 0): Pop {r15-r12}, {r11-r4}
 */
static bool insn_1000iiii_iiiiiiii(struct unwind_control_block *ucb, uint8_t insn)
{
	uint16_t mask = (insn & 0xf) << 8 | unwind_exec_get_next(ucb);
	uint32_t *vsp = (uint32_t *)ucb->vrs[13];
	bool pop_r13 = mask & (1 << (13 - 4));

	/* refuse to unwind */
	if (mask == 0) {
		return false;
	}

	for (uint8_t reg = 4; mask; mask >>= 1, ++reg) {
		if ((mask & 1) && !unwind_pop(ucb, &vsp, &ucb->vrs[reg])) {
			return false;
		}
	}

	if (!pop_r13) {
		ucb->vrs[13] = (uint32_t)vsp;
	}

	return true;
}

/*
 * Reserved for arm register to register moves
 */
static bool insn_10011101(struct unwind_control_block *ucb, uint8_t insn)
{
	return true;
}

/*
 * Reserved for iwmmx register to register moves
 */
static bool insn_10011111(struct unwind_control_block *ucb, uint8_t insn)
{
	return true;
}

/*
 * vsp = r[nnnn]
 */
static bool insn_1001nnnn(struct unwind_control_block *ucb, uint8_t insn)
{
	/* rely on compiler to do the right thing and not have nnnn as 13/15 */
	ucb->vrs[13] = ucb->vrs[insn & 0xf];

	return true;
}

/*
 * Pop r4-r[4+nnn]
 */
static bool insn_10100nnn(struct unwind_control_block *ucb, uint8_t insn)
{
	uint32_t *vsp = (uint32_t *)ucb->vrs[13];

	for (uint8_t reg = 4; reg <= (insn & 0x7) + 4; ++reg) {
		if (!unwind_pop(ucb, &vsp, &ucb->vrs[reg])) {
			return false;
		}
	}

	ucb->vrs[13] = (uint32_t)vsp;

	return true;
}

/*
 * Pop r4-r[4+nnn], r14
 */
static bool insn_10101nnn(struct unwind_control_block *ucb, uint8_t insn)
{
	uint32_t *vsp = (uint32_t *)ucb->vrs[13];

	for (uint8_t reg = 4; reg <= (insn & 0x7) + 4; ++reg) {
		if (!unwind_pop(ucb, &vsp, &ucb->vrs[reg])) {
			return false;
		}
	}
	if (!unwind_pop(ucb, &vsp, &ucb->vrs[14])) {
		return false;
	}

	ucb->vrs[13] = (uint32_t)vsp;

	return true;
}

/*
 * Finish
 */
static bool insn_10110000(struct unwind_control_block *ucb, uint8_t insn)
{
	ucb->total = 0;
	return true;
}

/*
 * Pop {r3, r2, r1, r0}
 */
static bool insn_10110001_0000iiii(struct unwind_control_block *ucb, uint8_t insn)
{
	uint32_t *vsp = (uint32_t *)ucb->vrs[13];
	uint8_t mask = unwind_exec_get_next(ucb);

	/* 10110001_00000000 or 10110001_xxxxyyyy, xxxx != 0000 */
	if (mask == 0 || (mask & 0xf0) != 0) {
		return false;
	}

	for (uint8_t reg = 0; mask; mask >>= 1, ++reg) {
		if ((mask & 1) && !unwind_pop(ucb, &vsp, &ucb->vrs[reg])) {
			return false;
		}
	}

	ucb->vrs[13] = (uint32_t)vsp;

	return true;
}

/*
 * vsp = vsp + 0x204 + (uleb128 << 2)
 */
static bool insn_10110010_uleb128(struct unwind_control_block *ucb, uint8_t insn)
{
	ucb->vrs[13] += 0x204 + (unwind_exec_get_next(ucb) << 2);

	return true;
}

/*
 * Pop VFP D[ssss]-D[ssss+cccc] saved by FSTMFDX
 */
static bool insn_10110011_sssscccc(struct unwind_control_block *ucb, uint8_t insn)
{
	uint32_t *vsp = (uint32_t *)ucb->vrs[13];

	/* VFP registers are ignored */
	vsp += 2 * ((unwind_exec_get_next(ucb) & 0xf) + 1) + 1;

	ucb->vrs[13] = (uint32_t)vsp;

	return true;
}

/*
 * Pop VFP D[8]-D[8+nnn] saved by FSTMFDX
 */
static bool insn_10111nnn(struct unwind_control_block *ucb, uint8_t insn)
{
	uint32_t *vsp = (uint32_t *)ucb->vrs[13];

	vsp += 2 * ((insn & 0x7) + 1) + 1;

	ucb->vrs[13] = (uint32_t)vsp;

	return true;
}

/*
 * Pop VFP D[16+ssss]-D[16+ssss+cccc] saved by VPUSH
 */
static bool insn_11001000_sssscccc(struct unwind_control_block *ucb, uint8_t insn)
{
	uint32_t *vsp = (uint32_t *)ucb->vrs[13];

	vsp += 2 * ((unwind_exec_get_next(ucb) & 0xf) + 1);

	ucb->vrs[13] = (uint32_t)vsp;

	return true;
}

/*
 * Pop VFP D[ssss]-D[ssss+cccc] saved by VPUSH
 */
static bool insn_11001001_sssscccc(struct unwind_control_block *ucb, uint8_t insn)
{
	uint32_t *vsp = (uint32_t *)ucb->vrs[13];

	vsp += 2 * ((unwind_exec_get_next(ucb) & 0xf) + 1);

	ucb->vrs[13] = (uint32_t)vsp;

	return true;
}

/*
 * Pop VFP D[8]-D[8+nnn] saved by VPUSH
 */
static bool insn_11010nnn(struct unwind_control_block *ucb, uint8_t insn)
{
	uint32_t *vsp = (uint32_t *)ucb->vrs[13];

	vsp += 2 * ((insn & 0x7) + 1);

	ucb->vrs[13] = (uint32_t)vsp;

	return true;
}

static const struct unwind_insn_entry unwind_insns[] = {
	{
		.insn_msk = 0xc0,
		.insn_val = 0x00,
		.insn_fn = insn_00xxxxxx,
	},
	{
		.insn_msk = 0xc0,
		.insn_val = 0x40,
		.insn_fn = insn_01xxxxxx,
	},
	{
		.insn_msk = 0xf0,
		.insn_val = 0x80,
		.insn_fn = insn_1000iiii_iiiiiiii,
	},
	{
		.insn_msk = 0xff,
		.insn_val = 0x9d,
		.insn_fn = insn_10011101,
	},
	{
		.insn_msk = 0xff,
		.insn_val = 0x9f,
		.insn_fn = insn_10011111,
	},
	{
		.insn_msk = 0xf0,
		.insn_val = 0x90,
		.insn_fn = insn_1001nnnn,
	},
	{
		.insn_msk = 0xf8,
		.insn_val = 0xa0,
		.insn_fn = insn_10100nnn,
	},
	{
		.insn_msk = 0xf8,
		.insn_val = 0xa8,
		.insn_fn = insn_10101nnn,
	},
	{
		.insn_msk = 0xff,
		.insn_val = 0xb0,
		.insn_fn = insn_10110000,
	},
	{
		.insn_msk = 0xff,
		.insn_val = 0xb1,
		.insn_fn = insn_10110001_0000iiii,
	},
	{
		.insn_msk = 0xff,
		.insn_val = 0xb2,
		.insn_fn = insn_10110010_uleb128,
	},
	{
		.insn_msk = 0xff,
		.insn_val = 0xb3,
		.insn_fn = insn_10110011_sssscccc,
	},
	{
		.insn_msk = 0xf8,
		.insn_val = 0xb8,
		.insn_fn = insn_10111nnn,
	},
	{
		.insn_msk = 0xff,
		.insn_val = 0xc8,
		.insn_fn = insn_11001000_sssscccc,
	},
	{
		.insn_msk = 0xff,
		.insn_val = 0xc9,
		.insn_fn = insn_11001001_sssscccc,
	},
	{
		.insn_msk = 0xf8,
		.insn_val = 0xd0,
		.insn_fn = insn_11010nnn,
	},
};

static bool unwind_exec_insn(struct unwind_control_block *ucb)
{
	int i;
	uint8_t insn = unwind_exec_get_next(ucb);

	for (i = 0; i < (sizeof(unwind_insns) / sizeof((unwind_insns)[0])); i++) {
		if ((insn & unwind_insns[i].insn_msk) == unwind_insns[i].insn_val) {
			if (!unwind_insns[i].insn_fn(ucb, insn)) {
				return false;
			}
			break;
		}
	}

	if (i == (sizeof(unwind_insns) / sizeof((unwind_insns)[0]))) {
		return false;
	}

	return true;
}

static bool in_text_region(uintptr_t pc)
{
	return pc >= (uintptr_t)__text_region_start && pc < (uintptr_t)__text_region_end;
}

static bool unwind_one_frame(struct unwind_control_block *ucb)
{
	const struct unwind_index *index;
	const uint32_t *insn;

	if (!in_text_region(ucb->vrs[15])) {
		return false;
	}

	index = unwind_find_index(__exidx_start, __exidx_end, ucb->vrs[15]);
	if (index->insn == EXIDX_CANTUNWIND) {
		return false;
	}

	/* PC before the first function in the table */
	if (ucb->vrs[15] < prel31_to_addr(&index->offset)) {
		return false;
	}

	if (IS_ENABLED(CONFIG_MULTITHREADING) &&
	    ((prel31_to_addr(&index->offset) & ~1U) == ((uintptr_t)z_thread_entry & ~1U))) {
		return false;
	}

	if (index->insn & (1 << 31)) {
		insn = &index->insn;
	} else {
		insn = (uint32_t *)prel31_to_addr(&index->insn);
	}

	ucb->insn = insn;

	if ((*insn & EHABI_ENTRY_MASK) == EHABI_ENTRY_SU16) {
		ucb->total = 3;
		ucb->byte = 2;
	} else if ((*insn & EHABI_ENTRY_MASK) == EHABI_ENTRY_LU16) {
		ucb->total = 4 * ((*insn >> 16) & 0xff) + 2;
		ucb->byte = 1;
	} else {
		return false;
	}

	ucb->vrs[15] = 0;
	while (ucb->total) {
		if (!unwind_exec_insn(ucb)) {
			return false;
		}
	}

	/* if unwind_exec_insn() didn't update PC, load LR */
	if (ucb->vrs[15] == 0) {
		ucb->vrs[15] = ucb->vrs[14];
	}

	if (!in_text_region(ucb->vrs[15])) {
		return false;
	}

	return true;
}

static uint32_t esf_stack_pointer(const struct arch_esf *esf)
{
#if defined(CONFIG_CPU_CORTEX_M)
	if ((esf->extra_info.exc_return & EXC_RETURN_SPSEL_Msk) == EXC_RETURN_SPSEL_MAIN) {
		return esf->extra_info.msp;
	}
#endif

	return esf->extra_info.callee->psp;
}

static bool seed_from_esf(struct unwind_control_block *ucb, const struct arch_esf *esf)
{
	if (esf == NULL || esf->extra_info.callee == NULL) {
		return false;
	}

	ucb->vrs[7] = esf->extra_info.callee->v4;
	ucb->vrs[13] = esf_stack_pointer(esf) + sizeof(esf->basic);

#if defined(CONFIG_CPU_CORTEX_M)
	if ((esf->basic.xpsr & XPSR_SPREALIGN_Msk) != 0) {
		ucb->vrs[13] += sizeof(uint32_t);
	}
#endif

#if defined(CONFIG_FPU) && defined(CONFIG_FPU_SHARING)
	if ((esf->extra_info.exc_return & EXC_RETURN_STACK_FRAME_TYPE_Msk) ==
	    EXC_RETURN_STACK_FRAME_TYPE_EXTENDED) {
		ucb->vrs[13] += sizeof(esf->fpu);
	}
#endif

	ucb->vrs[14] = esf->basic.lr;
	ucb->vrs[15] = esf->basic.pc;

	return true;
}

static bool __noinline seed_from_current(struct unwind_control_block *ucb)
{
	uint32_t fp;
	uint32_t sp;
	uint32_t lr;
	uint32_t pc;

	__asm__ volatile(
		"mov %0, r7\n"
		"mov %1, sp\n"
		"mov %2, lr\n"
		"mov %3, pc\n"
		: "=r" (fp), "=r" (sp), "=r" (lr), "=r" (pc)
		:
		: "memory");

	ucb->vrs[7] = fp;
	ucb->vrs[13] = sp;
	ucb->vrs[14] = lr;
	ucb->vrs[15] = pc;

	return true;
}

static bool seed_from_thread(struct unwind_control_block *ucb, const struct k_thread *thread)
{
	const _callee_saved_t *csf;
	const struct __basic_sf *basic;

	if (thread == NULL) {
		return false;
	}

	csf = &thread->callee_saved;
	if (csf->psp == 0U) {
		return false;
	}

	basic = (const struct __basic_sf *)csf->psp;

	ucb->vrs[4] = csf->v1;
	ucb->vrs[5] = csf->v2;
	ucb->vrs[6] = csf->v3;
	ucb->vrs[7] = csf->v4;
	ucb->vrs[8] = csf->v5;
	ucb->vrs[9] = csf->v6;
	ucb->vrs[10] = csf->v7;
	ucb->vrs[11] = csf->v8;
	ucb->vrs[13] = csf->psp + sizeof(*basic);

#if defined(CONFIG_FPU) && defined(CONFIG_FPU_SHARING) && defined(CONFIG_ARM_STORE_EXC_RETURN)
	if ((thread->arch.mode_exc_return & EXC_RETURN_STACK_FRAME_TYPE_Msk) ==
	    EXC_RETURN_STACK_FRAME_TYPE_EXTENDED) {
		ucb->vrs[13] += sizeof(struct __fpu_sf);
	}
 #endif

	/*
	 * The saved thread entry state starts from the hardware basic frame at
	 * csf->psp. Seed PC from that frame and leave LR empty: there is no
	 * independent saved LR in _callee_saved_t for this initial unwind state,
	 * and a zero LR makes the EHABI fallback stop instead of inventing a
	 * caller if the first unwind rule does not restore PC.
	 */
	ucb->vrs[14] = 0U;
	ucb->vrs[15] = (basic->lr != 0U) ? basic->lr : basic->pc;

	return true;
}

static void walk_stackframe(stack_trace_callback_fn cb, void *cookie,
			    const struct arch_esf *esf, const struct k_thread *thread)
{
	struct unwind_control_block ucb = {
		.thread = (thread != NULL) ? thread : _current,
	};
	int i;

	if ((uintptr_t)__exidx_start == (uintptr_t)__exidx_end) {
		return;
	}

	if (esf != NULL) {
		if (!seed_from_esf(&ucb, esf)) {
			return;
		}
	} else if (thread == _current) {
		if (!seed_from_current(&ucb)) {
			return;
		}
	} else if (!seed_from_thread(&ucb, thread)) {
		return;
	}

	for (i = 0; i < CONFIG_ARCH_STACKWALK_MAX_FRAMES; i++) {
		if (!cb(cookie, ucb.vrs[15])) {
			break;
		}
		if (!unwind_one_frame(&ucb)) {
			break;
		}
	}
}

void arch_stack_walk(stack_trace_callback_fn callback_fn, void *cookie,
		     const struct k_thread *thread, const struct arch_esf *esf)
{
	if (thread == NULL) {
		thread = _current;
	}

	walk_stackframe(callback_fn, cookie, esf, thread);
}

#ifdef CONFIG_EXCEPTION_STACK_TRACE
static bool print_trace_address(void *arg, unsigned long lr)
{
	int *i = arg;
#ifdef CONFIG_SYMTAB
	uint32_t offset = 0;
	const char *name = symtab_find_symbol_name(lr, &offset);

	EXCEPTION_DUMP("     %d: lr: 0x%08lx [%s+0x%x]",
			(*i)++, lr, name, offset);
#else
	EXCEPTION_DUMP("     %d: lr: 0x%08lx", (*i)++, lr);
#endif /* CONFIG_SYMTAB */

	return true;
}

void z_arm_unwind_stack(const struct arch_esf *esf)
{
	int i = 0;

	EXCEPTION_DUMP("call trace:");
	walk_stackframe(print_trace_address, &i, esf, NULL);
	EXCEPTION_DUMP("");
}
#endif /* CONFIG_EXCEPTION_STACK_TRACE */

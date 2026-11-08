/*
 * Copyright 2025 The ChromiumOS Authors
 * Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <zephyr/sys/util.h>
#include <string.h>
#include <ksched.h>
#include <cortex_m/exception.h>

/* The basic exception frame, popped by the hardware during return */
struct hw_frame_base {
	uint32_t r0, r1, r2, r3;
	uint32_t r12;
	uint32_t lr;
	uint32_t pc;
	uint32_t apsr;
};

/* The hardware frame pushed when entry is taken with FPU active */
struct hw_frame_fpu {
	struct hw_frame_base base;
	uint32_t s_regs[16];
	uint32_t fpscr;
	uint32_t vpr; /* reserved without MVE */
};

/* The hardware frame pushed when entry happens with a misaligned stack */
struct hw_frame_align {
	struct hw_frame_base base;
	uint32_t align_pad;
};

/* Both of the above */
struct hw_frame_align_fpu {
	struct hw_frame_fpu base;
	uint32_t align_pad;
};

/* Zephyr's synthesized frame used during context switch on interrupt
 * exit: a minimal hardware frame with storage for r4-r11.
 * This is the variant with no alignment word.
 */
struct synth_frame {
	uint32_t r7, r8, r9, r10, r11;
	uint32_t r4, r5, r6; /* these match switch format */
	struct hw_frame_base base;
};

/* Zephyr's synthesized frame used during context switch on interrupt
 * exit: variant used when alignment word is needed.
 */
struct synth_frame_align {
	uint32_t r7, r8, r9, r10, r11;
	uint32_t r4, r5, r6; /* these do NOT match switch format */
	struct hw_frame_align base;
};

/* Zephyr's synthesized frame used during context switch on interrupt
 * exit into a thread with FPU state.  The hardware restores s0-s15
 * and FPSCR from the extended frame and sets CONTROL.FPCA, which must
 * be set while the thread's FPU registers are live so that they are
 * saved again when it is next preempted.  s16-s31 and r4-r11 are
 * loaded by arm_m_exc_exit.
 */
struct synth_frame_fpu {
	uint32_t s_regs[16]; /* s16-s31 */
	uint32_t r7, r8, r9, r10, r11;
	uint32_t r4, r5, r6;
	struct hw_frame_fpu base;
};

/* As above, variant used when alignment word is needed */
struct synth_frame_align_fpu {
	uint32_t s_regs[16]; /* s16-s31 */
	uint32_t r7, r8, r9, r10, r11;
	uint32_t r4, r5, r6;
	struct hw_frame_align_fpu base;
};

/* Zephyr's custom frame used for suspended threads, not hw-compatible */
struct switch_frame {
#ifdef CONFIG_BUILTIN_STACK_GUARD
	uint32_t psplim;
#endif
	uint32_t apsr;
	uint32_t r0, r1, r2, r3, r4, r5, r6, r7, r8, r9, r10, r11, r12;
	uint32_t lr;
	uint32_t pc;
};

/* Union of synth and switch frame, used during context switch */
union u_frame {
	struct {
		char pad[sizeof(struct switch_frame) - sizeof(struct synth_frame)];
		struct synth_frame hw;
	};
	struct switch_frame sw;
};

/* u_frame with have_fpu flag prepended (zero value), no FPU state */
struct z_frame {
#ifdef CONFIG_FPU
	uint32_t have_fpu;
#endif
	union u_frame u;
};

/* u_frame + FPU data, with have_fpu (non-zero) */
struct z_frame_fpu {
	uint32_t have_fpu;
	uint32_t s_regs[32];
#ifdef CONFIG_ARMV8_1_M_MVEI
	uint32_t vpr;
#endif
	uint32_t fpscr;
	union u_frame u;
};

/* Union of all possible stack frame formats, aligned at the top (!).
 * Note that FRAMESZ is constructed to be larger than any of them to
 * avoid having a zero-length array.  The code doesn't ever use the
 * size of this struct, it just wants to be have compiler-visible
 * offsets for in-place copies.
 */
/* clang-format off */
#define FRAMESZ (4 + MAX(MAX(sizeof(struct z_frame_fpu), sizeof(struct hw_frame_align_fpu)), \
			 sizeof(struct synth_frame_align_fpu)))
#define PAD(T)  char pad_##T[FRAMESZ - sizeof(struct T)]
union frame {
	struct { PAD(hw_frame_base);      struct hw_frame_base hw;          };
	struct { PAD(hw_frame_fpu);       struct hw_frame_fpu hwfp;         };
	struct { PAD(hw_frame_align);     struct hw_frame_align hw_a;       };
	struct { PAD(hw_frame_align_fpu); struct hw_frame_align_fpu hwfp_a; };
	struct { PAD(z_frame);            struct z_frame z;                 };
	struct { PAD(z_frame_fpu);        struct z_frame_fpu zfp;           };
	struct { PAD(synth_frame_align);  struct synth_frame_align synth_a; };
	struct { PAD(synth_frame_fpu);    struct synth_frame_fpu synth_fp;  };
	struct { PAD(synth_frame_align_fpu); struct synth_frame_align_fpu synth_fp_a; };
};
/* clang-format on */

#ifdef __GNUC__
/* Validate the structs are correctly top-aligned */
#define FRAME_FIELD_END(F) ((void *)&(&(((union frame *)0)->F))[1])
BUILD_ASSERT(FRAME_FIELD_END(hw) == FRAME_FIELD_END(hwfp));
BUILD_ASSERT(FRAME_FIELD_END(hw) == FRAME_FIELD_END(hw_a));
BUILD_ASSERT(FRAME_FIELD_END(hw) == FRAME_FIELD_END(hwfp_a));
BUILD_ASSERT(FRAME_FIELD_END(hw) == FRAME_FIELD_END(z));
BUILD_ASSERT(FRAME_FIELD_END(hw) == FRAME_FIELD_END(zfp));
BUILD_ASSERT(FRAME_FIELD_END(hw) == FRAME_FIELD_END(synth_a));
BUILD_ASSERT(FRAME_FIELD_END(hw) == FRAME_FIELD_END(synth_fp));
BUILD_ASSERT(FRAME_FIELD_END(hw) == FRAME_FIELD_END(synth_fp_a));
#endif

/* Validate the move order in ZFP_TO_SYNTH(): s0-s15 land above
 * s0-s29, and s16-s31 move down
 */
BUILD_ASSERT(offsetof(union frame, zfp.s_regs[30]) <= offsetof(union frame, synth_fp.base.s_regs));
BUILD_ASSERT(offsetof(union frame, zfp.s_regs[30]) <=
	     offsetof(union frame, synth_fp_a.base.base.s_regs));
BUILD_ASSERT(offsetof(union frame, synth_fp.s_regs) <= offsetof(union frame, zfp.s_regs[16]));
BUILD_ASSERT(offsetof(union frame, synth_fp_a.s_regs) <= offsetof(union frame, zfp.s_regs[16]));

#ifdef CONFIG_FPU
/* Without CONFIG_BUILTIN_STACK_GUARD, the padded synthesized FPU
 * frame can be larger than the suspended frame it is built from.
 */
uint32_t arm_m_switch_stack_buffer =
	MAX(sizeof(struct z_frame_fpu), sizeof(struct synth_frame_align_fpu)) -
	sizeof(struct hw_frame_base);
#else
uint32_t arm_m_switch_stack_buffer = sizeof(struct z_frame) - sizeof(struct hw_frame_base);
#endif

struct arm_m_cs_ptrs arm_m_cs_ptrs;

#ifdef CONFIG_LTO
/* Toolchain workaround: when building with LTO, gcc seems unable to
 * notice the external references in the assembly for arm_m_exc_exit
 * below, and drops the symbols before the final link.  Use this
 * global to store pointers in arm_m_new_stack(), wasting a few bytes
 * of code & data.
 */
void *arm_m_lto_refs[2];
#endif

/* Bitmask of the ICI/IT state of an interrupted instruction in the XPSR */
#define XPSR_ICI_IT 0x0600fc00U

/* RETPSR.SFPA: exception return to Secure state loads CONTROL_S.SFPA
 * from this bit.  If it is clear, the first FP instruction afterwards
 * resets FPSCR from FPDSCR.
 */
#define XPSR_SFPA BIT(20)

#if defined(CONFIG_ARMV8_M_SE) && !defined(CONFIG_ARM_NONSECURE_FIRMWARE)
#define ZFP_SYNTH_APSR XPSR_SFPA
#else
#define ZFP_SYNTH_APSR 0
#endif

/* VPR (MVE predication) is part of a thread's FP context: it is
 * stacked in the extended frame's last word and kept in z_frame_fpu
 */
#ifdef CONFIG_ARMV8_1_M_MVEI
#define ZFP_VPR(f) ((f)->zfp.vpr)
#else
#define ZFP_VPR(f) 0
#endif

/* Unit test hook, unused in production */
void *arm_m_last_switch_handle;

/* Global holder for the location of the saved LR in the entry frame. */
uint32_t *arm_m_exc_lr_ptr;

/* Dummy used in arch_switch() when USERSPACE=y */
uint32_t arm_m_switch_control;

/* clang-format off */
/* Emits an in-place copy from a hw_frame_base to a switch_frame */
#define HW_TO_SWITCH(hw, sw) do {					\
	uint32_t r0 = hw.r0, r1 = hw.r1, r2 = hw.r2, r3 = hw.r3;        \
	uint32_t r12 = hw.r12, lr = hw.lr, pc = hw.pc, apsr = hw.apsr;  \
	pc |= 1; /* thumb bit! */                                       \
	sw.r0 = r0; sw.r1 = r1; sw.r2 = r2; sw.r3 = r3;                 \
	sw.r12 = r12; sw.lr = lr; sw.pc = pc; sw.apsr = apsr;           \
} while (false)

/* Emits an in-place copy from a switch_frame to a synth_frame
 * but is generic as to whether the frame has an alignment word so takes
 * a separate parameter for the struct hw_frame_base
 */
#define SWITCH_TO_SYNTH_INNER(sw, syntmp, syntmp_hw) do {               \
	syntmp.r4 = sw.r4, syntmp.r5 = sw.r5, syntmp.r6 = sw.r6,        \
	syntmp.r7 = sw.r7, syntmp.r8 = sw.r8, syntmp.r9 = sw.r9,        \
	syntmp.r10 = sw.r10, syntmp.r11 = sw.r11, syntmp_hw.r0 = sw.r0, \
	syntmp_hw.r1 = sw.r1, syntmp_hw.r2 = sw.r2,                     \
	syntmp_hw.r3 = sw.r3, syntmp_hw.r12 = sw.r12,                   \
	syntmp_hw.lr = sw.lr, syntmp_hw.pc = sw.pc,                     \
	syntmp_hw.apsr = sw.apsr;                                       \
} while (false)

/* Emits an in-place copy from a switch_frame to a synth_frame */
#define SWITCH_TO_SYNTH(sw, hw) do {                                    \
	struct synth_frame tmp = { 0 };                                 \
	SWITCH_TO_SYNTH_INNER(sw, tmp, tmp.base);                       \
	hw = tmp;                                                       \
} while (false)

/* Emits an in-place copy from a switch_frame to a synth_frame_align */
#define SWITCH_TO_SYNTH_ALIGN(sw, hw) do {                              \
	struct synth_frame_align tmp = { 0 };                           \
	SWITCH_TO_SYNTH_INNER(sw, tmp, tmp.base.base);                  \
	hw = tmp;                                                       \
} while (false)

/* Emits an in-place conversion from the z_frame_fpu to the
 * synth_frame_fpu or synth_frame_align_fpu (sfp) of union frame f,
 * whose extended hardware frame is at fphw.  Every field moves and
 * the two overlap, so the order matters: first save what the hardware
 * frame overwrites (the integer frame, FPSCR, and s30/s31 when it
 * covers them), then move s0-s15 up into it, then s16-s31 down to the
 * bottom (whose old contents are now copied out), then write r4-r11
 * and the integer hardware frame over the old s16-s31.  On cores
 * with MVE the hardware also restores VPR from the extended frame.  A frame
 * saved by arm_m_switch() has no SFPA bit in its APSR word, so set it
 * (in Secure state) to keep the FPSCR the hardware restores.
 */
#define ZFP_TO_SYNTH(f, sfp, fphw) do {                                 \
	struct switch_frame sw = f->zfp.u.sw;                           \
	uint32_t fpscr = f->zfp.fpscr;                                  \
	uint32_t vpr = ZFP_VPR(f);                                      \
	uint32_t s30 = f->zfp.s_regs[30], s31 = f->zfp.s_regs[31];      \
	for (int i = 0; i < 16; i++) {                                  \
		f->sfp.fphw.s_regs[i] = f->zfp.s_regs[i];               \
	}                                                               \
	for (int i = 0; i < 14; i++) {                                  \
		f->sfp.s_regs[i] = f->zfp.s_regs[16 + i];               \
	}                                                               \
	f->sfp.s_regs[14] = s30;                                        \
	f->sfp.s_regs[15] = s31;                                        \
	SWITCH_TO_SYNTH_INNER(sw, f->sfp, f->sfp.fphw.base);            \
	f->sfp.fphw.base.apsr |= ZFP_SYNTH_APSR;                        \
	f->sfp.fphw.fpscr = fpscr;                                      \
	f->sfp.fphw.vpr = vpr;                                          \
} while (false)

/* clang-format on */

/* The arch/cpu/toolchain are horrifyingly inconsistent with how the
 * thumb bit is treated in runtime addresses.  The PC target for a B
 * instruction must have it set.  The PC pushed from an exception has
 * is unset.  The linker puts functions at even addresses, obviously,
 * but the symbol address exposed at runtime has it set.  Exception
 * return ignores it.  Use this to avoid insanity.
 */
static bool pc_match(uint32_t pc, void *addr)
{
	return ((pc ^ (uint32_t) addr) & ~1) == 0;
}

/* Reports if the passed return address is a valid EXC_RETURN (high
 * four bits set) that will restore to the PSP running in thread mode
 * (low four bits == 0xd).  That is an interrupted Zephyr thread
 * context.  For everything else, we just return directly via the
 * hardware-pushed stack frame with no special handling. See ARMv7M
 * manual B1.5.8.
 */
static bool is_thread_return(uint32_t lr)
{
	return (lr & 0xf000000f) == 0xf000000d;
}

/* Returns true if the EXC_RETURN address indicates a FPU subframe was
 * pushed to the stack.  See ARMv7M manual B1.5.8.
 */
static bool fpu_state_pushed(uint32_t lr)
{
	return IS_ENABLED(CONFIG_CPU_HAS_FPU) ? !(lr & 0x10) : false;
}

/* ICI/IT instruction fault workarounds
 *
 * ARM Cortex M has what amounts to a design bug.  The architecture
 * inherits several unpipelined/microcoded "ICI/IT" instruction forms
 * that take many cycles to complete (LDM/STM and the Thumb "IT"
 * conditional frame are the big ones).  But out of a desire to
 * minimize interrupt latency, the CPU is allowed to halt and resume
 * these instructions mid-flight while they are partially completed.
 * The relevant bits of state are stored in the EPSR fields of the
 * xPSR register (see ARMv7-M manual B1.4.2).  But (and this is the
 * design bug) those bits CANNOT BE WRITTEN BY SOFTWARE.  They can
 * only be modified by exception return.
 *
 * This means that if a Zephyr thread takes an interrupt
 * mid-ICI/IT-instruction, then switches to another thread on exit,
 * and then that thread is resumed by a cooperative switch and not an
 * interrupt, the instruction will lose the state and restart from
 * scratch.  For LDM/STM that's generally idempotent for memory (but
 * not MMIO!), but for IT that means that the restart will re-execute
 * arbitrary instructions that may not be idempotent (e.g. "addeq r0,
 * r0, #1" can't be done twice, because you would add two to r0!)
 *
 * The fix is to check for this condition (which is very rare) on
 * interrupt exit when we are switching, and if we discover we've
 * interrupted such an instruction we swap the return address with a
 * trampoline that uses a UDF instruction to immediately trap to the
 * undefined instruction handler, which then recognizes the fixup
 * address as special and immediately returns back into the thread
 * with the correct EPSR value and resume PC (which have been stashed
 * in the thread struct).  The overhead for the normal case is just a
 * few cycles for the test.
 */
__attribute__((naked)) void arm_m_iciit_stub(void)
{
	__asm__("udf #0;");
}

/* Called out of interrupt entry to test for an interrupted instruction */
static void iciit_fixup(struct k_thread *th, struct hw_frame_base *hw, uint32_t xpsr)
{
#ifdef CONFIG_MULTITHREADING
	if ((xpsr & XPSR_ICI_IT) != 0) {
		/* Stash original return address, replace with hook */
		th->arch.iciit_pc = hw->pc;
		th->arch.iciit_apsr = hw->apsr;
		hw->pc = (uint32_t)arm_m_iciit_stub;
	}
#endif
}

/* Called out of fault handler from the UDF after an arch_switch() */
bool arm_m_iciit_check(uint32_t msp, uint32_t psp, uint32_t lr)
{
	struct hw_frame_base *f = (void *)psp;

	/* Look for undefined instruction faults from our stub */
	if (pc_match(f->pc, arm_m_iciit_stub)) {
		if (is_thread_return(lr)) {
			f->pc = _current->arch.iciit_pc;
			f->apsr = _current->arch.iciit_apsr;
			_current->arch.iciit_pc = 0;
			return true;
		}
	}
	return false;
}

#ifdef CONFIG_BUILTIN_STACK_GUARD
#define PSPLIM(f) ((f)->z.u.sw.psplim)
#else
#define PSPLIM(f) 0
#endif

/* Converts, in place, a pickled "switch" frame from a suspended
 * thread to a "synthesized" format that can be restored by the CPU
 * hardware on exception exit.
 */
static void *arm_m_switch_to_cpu(void *sp)
{
	union frame *f;
	uint32_t splim;
	bool padded;

#ifdef CONFIG_FPU
	/* When FPU switching is enabled, the suspended handle always
	 * points to the have_fpu word, which will be followed by FPU
	 * state if non-zero.
	 */
	bool have_fpu = (*(uint32_t *)sp) != 0;

	/* A thread with FPU state resumes through an extended
	 * hardware frame, which restores s0-s15 and FPSCR and sets
	 * CONTROL.FPCA.  s16-s31 are loaded by arm_m_exc_exit after
	 * all C code has run, as loading them here would let
	 * compiler-generated code clobber them before the exception
	 * return.
	 */
	if (have_fpu) {
		f = CONTAINER_OF(sp, union frame, zfp.have_fpu);
		splim = PSPLIM(f);
		padded = f->zfp.u.sw.apsr & XPSR_SPREALIGN_Msk;
		if (padded) {
			ZFP_TO_SYNTH(f, synth_fp_a, base.base);
		} else {
			ZFP_TO_SYNTH(f, synth_fp, base);
		}
	} else {
		f = CONTAINER_OF(sp, union frame, z.have_fpu);
		splim = PSPLIM(f);
		padded = f->z.u.sw.apsr & XPSR_SPREALIGN_Msk;
		if (padded) {
			SWITCH_TO_SYNTH_ALIGN(f->z.u.sw, f->synth_a);
		} else {
			SWITCH_TO_SYNTH(f->z.u.sw, f->z.u.hw);
		}
	}
#else
	f = CONTAINER_OF(sp, union frame, z.u.sw);
	padded = f->z.u.sw.apsr & XPSR_SPREALIGN_Msk;
	splim = PSPLIM(f);

	if (padded) {
		SWITCH_TO_SYNTH_ALIGN(f->z.u.sw, f->synth_a);
	} else {
		SWITCH_TO_SYNTH(f->z.u.sw, f->z.u.hw);
	}
#endif

#ifdef CONFIG_BUILTIN_STACK_GUARD
	__set_PSPLIM(splim);
#endif

	/* Mark the callee-saved pointer for the fixup assembly.  Note
	 * funny layout that puts r7 first!
	 */
#ifdef CONFIG_FPU
	if (have_fpu && padded) {
		arm_m_cs_ptrs.in = &f->synth_fp_a.r7;
		arm_m_cs_ptrs.fpu_in = &f->synth_fp_a.s_regs[0];
		return &f->synth_fp_a.base.base.base;
	} else if (have_fpu) {
		arm_m_cs_ptrs.in = &f->synth_fp.r7;
		arm_m_cs_ptrs.fpu_in = &f->synth_fp.s_regs[0];
		return &f->synth_fp.base.base;
	}
	arm_m_cs_ptrs.fpu_in = NULL;
#endif

	if (padded) {
		arm_m_cs_ptrs.in = &f->synth_a.r7;
	} else {
		arm_m_cs_ptrs.in = &f->z.u.hw.r7;
	}

	return padded ? &f->synth_a.base.base : &f->z.u.hw.base;
}

static void fpu_cs_copy(struct hw_frame_fpu *src, struct z_frame_fpu *dst)
{
	for (int i = 0; IS_ENABLED(CONFIG_FPU) && i < 16; i++) {
		dst->s_regs[i] = src->s_regs[i];
	}
}

/* The final pop {pc} of arm_m_switch_restore() */
extern char arm_m_switch_pop_pc[];

/* Takes r4-r11 from arm_m_exc_exit when the frame handed back has them */
static uint32_t cs_discard[8];

/* Reports if pc, as pushed by an exception, is in arm_m_switch_restore() */
static bool in_switch_restore(uint32_t pc)
{
	uint32_t start = (uint32_t)arm_m_switch_restore & ~1U;

	return (pc - start) <= ((uint32_t)arm_m_switch_pop_pc - start);
}

/* Reports if low to high is memory the interrupted thread can hold a switch
 * frame in.  User code can branch into arm_m_switch_restore() with any SP,
 * so for a thread in user mode the range has to lie in its own stack.
 */
static bool switch_frame_valid(const struct k_thread *th, const char *low, const char *high)
{
#ifdef CONFIG_USERSPACE
	const char *stack_start = (const char *)th->stack_info.start;
	const char *stack_end = stack_start + th->stack_info.size;
	bool user_mode = (th->arch.mode & CONTROL_nPRIV_Msk) != 0U;

	if (user_mode) {
		return (low >= stack_start) && (low < high) && (high <= stack_end);
	}
#else
	ARG_UNUSED(th);
	ARG_UNUSED(low);
	ARG_UNUSED(high);
#endif
	return true;
}

/* Converts, in-place, a CPU-spilled ("hardware") exception entry
 * frame to our ("zephyr") switch handle format such that the thread
 * can be suspended
 */
static void *arm_m_cpu_to_switch(struct k_thread *th, void *sp, bool fpu)
{
	union frame *f = NULL;
	struct hw_frame_base *base = sp;
	bool padded = (base->apsr & XPSR_SPREALIGN_Msk);
	size_t hw_sz = (IS_ENABLED(CONFIG_FPU) && fpu) ? sizeof(struct hw_frame_fpu)
						       : sizeof(struct hw_frame_base);
	uint32_t fpscr = 0;
	uint32_t vpr = 0;
	/* What is left of a frame being restored, above the exception frame */
	char *left = (char *)sp + hw_sz + (padded ? 4 : 0);
	char *frame_low;
	char *frame_high;
	char *pop_sp;
	bool pop_pc;

#ifdef CONFIG_FPU
	if (fpu) {
		/* Lazy FPU stacking is enabled, so before we touch
		 * the stack frame we have to tickle the FPU to force
		 * it to spill the caller-save registers.  Then clear
		 * CONTROL.FPCA which gets set again by that instruction.
		 *
		 * This must be a real VMRS: clang implements __get_FPSCR()
		 * as a builtin without side effects and deletes it when the
		 * result is unused.  The memory clobber keeps the frame
		 * reads below from moving above the spill.
		 */
		uint32_t dummy;

		__asm__ volatile("vmrs %0, fpscr" : "=r"(dummy) : : "memory");
		(void)dummy;
		CONTROL_Type control = {.w = __get_CONTROL()};

		control.b.FPCA = 0;
		__set_CONTROL(control.w);
	}
#endif

	if (unlikely(in_switch_restore(base->pc))) {
		pop_pc = pc_match(base->pc, arm_m_switch_pop_pc);

		if (pop_pc) {
			frame_low = left;
			frame_high = left + sizeof(uint32_t);
		} else {
			f = CONTAINER_OF((void *)left, union frame, z.u.sw);
			frame_low = (char *)&f->z;
			if (IS_ENABLED(CONFIG_FPU) && fpu) {
				frame_low = (char *)&f->zfp;
			}
			frame_high = left + sizeof(struct switch_frame);
		}

		if (!switch_frame_valid(th, frame_low, frame_high)) {
			/* Not a restore: saved as any other interrupted code */
			f = NULL;
		} else if (!pop_pc) {
			/* Interrupted in arm_m_switch_restore() with that
			 * frame still whole: hand it back instead of nesting
			 * a new one under it.  What the restore had loaded so
			 * far is in it too, so r4-r11 are dropped.  The FPU
			 * block of the frame lies below its base, where the
			 * exception frame was pushed, so it is stored again.
			 */
			if (IS_ENABLED(CONFIG_FPU) && fpu) {
				fpscr = ((struct hw_frame_fpu *)sp)->fpscr;
				vpr = ((struct hw_frame_fpu *)sp)->vpr;
				fpu_cs_copy(sp, &f->zfp);
			}
			arm_m_cs_ptrs.out = cs_discard;
			goto handle;
		} else {
			/* Interrupted on its final pop {pc}: only the PC is
			 * left.  Complete the pop, drop its ICI state and
			 * place the exception frame where the CPU would have
			 * pushed it after the pop, so that the frame built
			 * below takes the place of the old one.
			 */
			pop_sp = left + sizeof(uint32_t);
			padded = ((uintptr_t)pop_sp & 4U) != 0U;
			base->pc = *(uint32_t *)left;
			base->apsr &= ~(XPSR_SPREALIGN_Msk | XPSR_ICI_IT);
			if (padded) {
				base->apsr |= XPSR_SPREALIGN_Msk;
				pop_sp -= sizeof(uint32_t);
			}
			sp = memmove(pop_sp - hw_sz, sp, hw_sz);
			base = sp;
		}
	}

	/* Detects interrupted ICI/IT instructions and rigs up thread
	 * to trap the next time it runs
	 */
	iciit_fixup(th, base, base->apsr);

	if (IS_ENABLED(CONFIG_FPU) && fpu) {
		fpscr = CONTAINER_OF(sp, struct hw_frame_fpu, base)->fpscr;
		vpr = CONTAINER_OF(sp, struct hw_frame_fpu, base)->vpr;
	}

	/* There are four (!) different offsets from the interrupted
	 * stack at which the hardware frame might be found at
	 * runtime.  These expansions let the compiler generate
	 * optimized in-place copies for each.  In practice it does a
	 * pretty good job, much better than a double-copy via an
	 * intermediate buffer.  Note that when FPU state is spilled
	 * we must copy the 16 spilled registers first, to make room
	 * for the copy.
	 */
	if (!fpu && !padded) {
		f = CONTAINER_OF(sp, union frame, hw.r0);
		HW_TO_SWITCH(f->hw, f->z.u.sw);
	} else if (!fpu && padded) {
		f = CONTAINER_OF(sp, union frame, hw_a.base.r0);
		HW_TO_SWITCH(f->hw_a.base, f->z.u.sw);
	} else if (fpu && !padded) {
		f = CONTAINER_OF(sp, union frame, hwfp.base.r0);
		fpu_cs_copy(&f->hwfp, &f->zfp);
		HW_TO_SWITCH(f->hwfp.base, f->z.u.sw);
	} else if (fpu && padded) {
		f = CONTAINER_OF(sp, union frame, hwfp_a.base.base.r0);
		fpu_cs_copy(&f->hwfp_a.base, &f->zfp);
		HW_TO_SWITCH(f->hwfp_a.base.base, f->z.u.sw);
	}

#ifdef CONFIG_BUILTIN_STACK_GUARD
	f->z.u.sw.psplim = __get_PSPLIM();
#endif

	/* Mark the callee-saved pointer for the fixup assembly */
	arm_m_cs_ptrs.out = &f->z.u.sw.r4;

handle:
#ifdef CONFIG_FPU
	/* s16-s31 are stored by arm_m_exc_exit, see arm_m_switch_to_cpu() */
	if (fpu) {
		arm_m_cs_ptrs.fpu_out = &f->zfp.s_regs[16];
		f->zfp.fpscr = fpscr;
#ifdef CONFIG_ARMV8_1_M_MVEI
		f->zfp.vpr = vpr;
#else
		ARG_UNUSED(vpr);
#endif
		f->zfp.have_fpu = true;
		return &f->zfp.have_fpu;
	}
	arm_m_cs_ptrs.fpu_out = NULL;
	f->z.have_fpu = false;
	return &f->z.have_fpu;
#else
	return &f->z.u.sw;
#endif
}

void *arm_m_new_stack(char *base, uint32_t sz, void *entry, void *arg0, void *arg1, void *arg2,
		      void *arg3)
{
	struct switch_frame *sw;
	uint32_t baddr;

#ifdef CONFIG_LTO
	arm_m_lto_refs[0] = &arm_m_cs_ptrs;
	arm_m_lto_refs[1] = arm_m_must_switch;
#endif

#ifdef CONFIG_MULTITHREADING
	/* Kludgey global initialization, stash computed pointers to
	 * the LR frame location and fixup address into these
	 * variables for use by arm_m_exc_tail().  Should move to arch
	 * init somewhere once arch_switch is better integrated
	 */
	char *stack = (char *)K_KERNEL_STACK_BUFFER(z_interrupt_stacks[0]);
	uint32_t *s_top = (uint32_t *)(stack + K_KERNEL_STACK_SIZEOF(z_interrupt_stacks[0]));

	arm_m_exc_lr_ptr = &s_top[-1];
	arm_m_cs_ptrs.lr_fixup = (void *)(1 | (uint32_t)arm_m_exc_exit); /* thumb bit! */
#endif

	baddr = ((uint32_t)base + 7) & ~7;

	sz = ((uint32_t)(base + sz) - baddr) & ~7;

	if (sz < sizeof(struct switch_frame)) {
		return NULL;
	}

	/* Note: a useful trick here would be to initialize LR to
	 * point to cleanup code, avoiding the need for the
	 * z_thread_entry wrapper, saving a few words of stack frame
	 * and a few cycles on thread entry.
	 */
	sw = (void *)(baddr + sz - sizeof(*sw));
	*sw = (struct switch_frame){
		IF_ENABLED(CONFIG_BUILTIN_STACK_GUARD, (.psplim = baddr,)) .r0 = (uint32_t)arg0,
			   .r1 = (uint32_t)arg1, .r2 = (uint32_t)arg2, .r3 = (uint32_t)arg3,
			   .pc = ((uint32_t)entry) | 1, /* set thumb bit! */
			   .apsr = 0x1000000,           /* thumb bit here too! */
		};

#ifdef CONFIG_FPU
	struct z_frame *zf = CONTAINER_OF(sw, struct z_frame, u.sw);

	zf->have_fpu = false;
	return zf;
#else
	return sw;
#endif
}

bool arm_m_do_switch(struct k_thread *last_thread, void *next);

bool arm_m_must_switch(void)
{
	/* This lock is held until the end of the context switch, at
	 * which point it will be dropped unconditionally. Save a few
	 * cycles by skipping the needless bits of arch_irq_lock().
	 */
	uint32_t pri = _EXC_IRQ_DEFAULT_PRIO;

	__set_BASEPRI(pri);

	/* Secure mode transitions can push a non-thread frame to the
	 * stack.  If not enabled, we already know by construction
	 * that we're handling the bottom level of the interrupt stack
	 * and returning to thread mode.
	 */
	if ((IS_ENABLED(CONFIG_ARM_SECURE_FIRMWARE) || IS_ENABLED(CONFIG_ARM_NONSECURE_FIRMWARE)) &&
	    !is_thread_return((uint32_t)arm_m_cs_ptrs.lr_save)) {
		return false;
	}

	struct k_thread *last_thread = _current;
	void *next = z_sched_next_handle(last_thread);

	if (next == NULL) {
		return false;
	}

	arm_m_do_switch(last_thread, next);
	return true;
}

bool arm_m_do_switch(struct k_thread *last_thread, void *next)
{
	void *last;
	bool fpu = fpu_state_pushed((uint32_t)arm_m_cs_ptrs.lr_save);

	last = (void *)__get_PSP();

#ifdef CONFIG_USERSPACE
	/* Update CONTROL register's nPRIV bit to reflect user/syscall
	 * thread state of the incoming thread.
	 */
	extern char z_syscall_exit_race1, z_syscall_exit_race2;
	struct hw_frame_base *f = last;
	CONTROL_Type control;

	/* Note that the privilege state is stored in the CPU *AND* in
	 * the "mode" field of the thread struct.  This creates an
	 * unavoidable race because the syscall exit code can't
	 * atomically release the lock and set CONTROL.  We detect the
	 * case where a thread is interrupted at exactly that moment
	 * and manually skip over the MSR instruction (which would
	 * otherwise fault on resume because "mode" says that the
	 * thread is unprivileged!).  A future rework should just
	 * pickle the CPU state found in the exception to the frame
	 * and not mess with thread state from within the syscall.
	 */
	if (pc_match(f->pc, &z_syscall_exit_race1)) {
		f->pc = (uint32_t) &z_syscall_exit_race2;
	}

	control.w = __get_CONTROL();
	control.b.nPRIV = _current->arch.mode & 1;
	__set_CONTROL(control.w);
#endif

	last = arm_m_cpu_to_switch(last_thread, last, fpu);
	next = arm_m_switch_to_cpu(next);
	__set_PSP((uint32_t)next);

	/* Undo a UDF fixup applied at interrupt time, no need: we're
	 * restoring EPSR via interrupt.
	 */
	if (_current->arch.iciit_pc) {
		struct hw_frame_base *n = next;

		n->pc = _current->arch.iciit_pc;
		n->apsr = _current->arch.iciit_apsr;
		_current->arch.iciit_pc = 0;
	}

#if !defined(CONFIG_MULTITHREADING)
	arm_m_last_switch_handle = last;
#elif defined(CONFIG_USE_SWITCH)
	last_thread->switch_handle = last;
#endif

#if defined(CONFIG_USERSPACE) || defined(CONFIG_MPU_STACK_GUARD)
	z_arm_configure_dynamic_mpu_regions(_current);
#endif

#ifdef CONFIG_THREAD_LOCAL_STORAGE
	z_arm_tls_ptr = _current->tls;
#endif
	return true;
}

/* Tail of arm_m_switch(): SP and r4 are at the base of the incoming frame
 * and the outgoing handle is published.  The frame is only read, through
 * r4 and with SP left where it is, until all but the PC is loaded: a thread
 * interrupted before that still has its frame whole, and one interrupted on
 * the final pop has only the PC left on its stack.  arm_m_cpu_to_switch()
 * relies on both to save such a thread without nesting a frame under this
 * one.
 */
#ifdef CONFIG_BUILTIN_STACK_GUARD
BUILD_ASSERT(offsetof(struct switch_frame, psplim) == 0);
BUILD_ASSERT(offsetof(struct switch_frame, apsr) == 4);
BUILD_ASSERT(offsetof(struct switch_frame, r0) == 8);
BUILD_ASSERT(offsetof(struct switch_frame, pc) == 64);
#else
BUILD_ASSERT(offsetof(struct switch_frame, apsr) == 0);
BUILD_ASSERT(offsetof(struct switch_frame, r0) == 4);
BUILD_ASSERT(offsetof(struct switch_frame, pc) == 60);
#endif

__used __attribute__((naked)) void arm_m_switch_restore(void)
{
	__asm__("  msr basepri, r0;"
#ifdef CONFIG_USERSPACE
		"  msr control, r8;" /* Now we can drop privilege */
#endif
#ifdef CONFIG_BUILTIN_STACK_GUARD
		"  ldrd r1, r2, [r4], #8;"
		"  msr psplim, r1;"
#else
		"  ldr r2, [r4], #4;"
#endif
#ifdef _ARM_M_SWITCH_HAVE_DSP
		"  msr apsr_nzcvqg, r2;"
#else
		"  msr apsr_nzcvq, r2;"
#endif
		"  ldm r4, {r0-r12, lr};"
#ifdef CONFIG_BUILTIN_STACK_GUARD
		"  add sp, #64;"
#else
		"  add sp, #60;"
#endif
		".global arm_m_switch_pop_pc;"
		"arm_m_switch_pop_pc:;"
		"  pop {pc};");
}

/* This is handled an inline now for C code, but there are a few spots
 * that need to get to it from assembly (but which IMHO should really
 * be ported to C)
 */
void arm_m_legacy_exit(void)
{
	arm_m_exc_tail();
}

/* We arrive here on return to thread code from exception handlers.
 * We know that r4-r11 of the interrupted thread have been restored
 * (other registers will be forgotten and can be clobbered).  First
 * call arm_m_must_switch() (which handles the other context switch
 * duties), and spill/fill if necessary.  If no context switch is
 * needed, we just return via the original LR.  If we are switching,
 * we synthesize an EXC_RETURN: integer-only, or with FType=0 if the
 * incoming thread has FPU state.  In the latter case the hardware
 * restores s0-s15 and FPSCR from the synthesized extended frame and
 * sets CONTROL.FPCA, so that the thread's FPU state is saved again if
 * it is preempted before its next FP instruction.
 *
 * s16-s31 are switched here, after all C code has run, rather than
 * in arm_m_do_switch().  Like r4-r11, they are callee-saved, so they
 * still hold the outgoing thread's values on return from
 * arm_m_must_switch().  The caller-saved s0-s15 were spilled to the
 * exception frame and copied out in C.  Nothing between the loads
 * below and the exception return can then use the FPU registers,
 * whatever code the compiler generated for the C functions (clang
 * vectorizes the frame copies into MVE q0-q7, for example).
 */
#ifdef CONFIG_MULTITHREADING
BUILD_ASSERT(offsetof(struct arm_m_cs_ptrs, lr_save) == 8);
#ifdef CONFIG_FPU
BUILD_ASSERT(offsetof(struct arm_m_cs_ptrs, fpu_out) == 16);
BUILD_ASSERT(offsetof(struct arm_m_cs_ptrs, fpu_in) == 20);
#endif

__attribute__((naked)) void arm_m_exc_exit(void)
{
	__asm__("  bl arm_m_must_switch;"
		"  ldr r2, =arm_m_cs_ptrs;"
		"  mov r3, #0;"
		"  ldr lr, [r2, #8];" /* lr_save */
		"  cbz r0, 1f;"
		"  mov lr, #0xfffffffd;" /* integer-only LR */
		"  ldm r2, {r0, r1};"    /* fields: out, in */
		"  stm r0, {r4-r11};"    /* out is a switch_frame */
		"  ldm r1!, {r7-r11};"   /* in is a synth_frame */
		"  ldm r1, {r4-r6};"
#ifdef CONFIG_FPU
		"  ldr r0, [r2, #16];" /* fpu_out */
		"  cbz r0, 2f;"
		"  vstm r0, {s16-s31};"
		"2:\n"
		"  ldr r1, [r2, #20];" /* fpu_in */
		"  cbz r1, 1f;"
		"  vldm r1, {s16-s31};"
		"  bic lr, lr, #0x10;" /* FType=0: extended frame */
#endif
		"1:\n"
		"  msr basepri, r3;" /* release lock taken in must_switch */
		"  bx lr;");
}
#endif

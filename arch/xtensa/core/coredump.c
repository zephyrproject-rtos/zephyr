/*
 * Copyright (c) 2021 Intel Corporation.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/debug/coredump.h>
#include <xtensa_asm2_context.h>
#include <xtensa_internal.h>
#include <zephyr/offsets.h>

#define ARCH_HDR_VER			1
#define XTENSA_BLOCK_HDR_VER            4

#if defined(CONFIG_EXTRA_EXCEPTION_INFO)
/* Slot order matches EXTRA_REGISTERS in scripts/coredump/gdbstubs/arch/xtensa.py. */
enum xtensa_extra_register {
	XTENSA_EXTRA_WINDOWBASE,
	XTENSA_EXTRA_WINDOWSTART,
	XTENSA_EXTRA_THREADPTR,
	XTENSA_EXTRA_EPC1,
	XTENSA_EXTRA_EPC2,
	XTENSA_EXTRA_EPC3,
	XTENSA_EXTRA_EPC4,
	XTENSA_EXTRA_EPC5,
	XTENSA_EXTRA_EPC6,
	XTENSA_EXTRA_EPC7,
	XTENSA_EXTRA_DEPC,
	XTENSA_EXTRA_EPS2,
	XTENSA_EXTRA_EPS3,
	XTENSA_EXTRA_EPS4,
	XTENSA_EXTRA_EPS5,
	XTENSA_EXTRA_EPS6,
	XTENSA_EXTRA_EPS7,
	XTENSA_EXTRA_EXCSAVE1,
	XTENSA_EXTRA_INTERRUPT,
	XTENSA_EXTRA_INTENABLE,
	XTENSA_EXTRA_INTERRUPT1,
	XTENSA_EXTRA_INTENABLE1,
	XTENSA_EXTRA_INTERRUPT2,
	XTENSA_EXTRA_INTENABLE2,
	XTENSA_EXTRA_INTERRUPT3,
	XTENSA_EXTRA_INTENABLE3,
	XTENSA_EXTRA_REGISTER_COUNT,
};

#if XCHAL_HAVE_NMI
#define XTENSA_MAX_INTLEVEL XCHAL_NMILEVEL
#else
#define XTENSA_MAX_INTLEVEL XCHAL_NUM_INTLEVELS
#endif
#endif

/**
 * @brief SoC identifiers stored in the coredump architecture block.
 *
 * Used by the GDB stub to select the register layout of the SoC.
 */
enum xtensa_soc_code {
	XTENSA_SOC_UNKNOWN = 0,
	XTENSA_SOC_SAMPLE_CONTROLLER,
	XTENSA_SOC_ESP32,
	XTENSA_SOC_INTEL_ADSP,
	XTENSA_SOC_ESP32S2,
	XTENSA_SOC_ESP32S3,
	XTENSA_SOC_DC233C,
};

/**
 * @brief Xtensa architecture-specific coredump block.
 */
struct xtensa_arch_block {
	/* Each Xtensa SOC can omit registers (e.g. loop
	 * registers) or assign different index numbers
	 * in xtensa-config.c. GDB identifies registers
	 * based on these indices
	 *
	 * (This must be the first field or the GDB server
	 * won't be able to unpack the struct while parsing)
	 */
	uint8_t		soc;

	/* Future versions of Xtensa coredump may expand
	 * minimum set of registers
	 *
	 * (This should stay the second field for the same
	 * reason as the first once we have more versions)
	 */
	uint16_t	version;

	uint8_t		toolchain;

	/* Captured extra registers, packed in bit order after the base registers. */
	uint32_t	extra_valid;

	struct {
		/* Minimum set shown by GDB 'info registers',
		 * skipping user-defined register EXPSTATE
		 *
		 * WARNING: IF YOU CHANGE THE ORDER OF THE REGISTERS,
		 * YOU MUST UPDATE THE ORDER OF THE REGISTERS IN
		 * EACH OF THE XtensaSoc_ RegNum enums IN
		 * scripts/coredump/gdbstubs/arch/xtensa.py TO MATCH.
		 * See xtensa.py's map_register function for details
		 */
		uint32_t	pc;
		uint32_t	exccause;
		uint32_t	excvaddr;
		uint32_t	sar;
		uint32_t	ps;
#if XCHAL_HAVE_S32C1I
		uint32_t	scompare1;
#endif
		uint32_t	a0;
		uint32_t	a1;
		uint32_t	a2;
		uint32_t	a3;
		uint32_t	a4;
		uint32_t	a5;
		uint32_t	a6;
		uint32_t	a7;
		uint32_t	a8;
		uint32_t	a9;
		uint32_t	a10;
		uint32_t	a11;
		uint32_t	a12;
		uint32_t	a13;
		uint32_t	a14;
		uint32_t	a15;
#if XCHAL_HAVE_LOOPS
		uint32_t	lbeg;
		uint32_t	lend;
		uint32_t	lcount;
#endif
	} r;
#if defined(CONFIG_EXTRA_EXCEPTION_INFO)
	uint32_t extra[XTENSA_EXTRA_REGISTER_COUNT];
#endif
} __packed;

/**
 * @brief Register windows of user code, appended to the architecture block.
 *
 * Present (version 4) only when the fault is in a syscall frame, where the
 * frames of the callers of the user code stay in the register file instead
 * of being spilled to the user stack.
 */
struct xtensa_arch_windows {
	uint32_t windowbase;
	uint32_t windowstart;

	/* Physical address registers AR0 to AR<XCHAL_NUM_AREGS - 1> */
	uint32_t ar[XCHAL_NUM_AREGS];
} __packed;

/*
 * This might be too large for stack space if defined
 * inside function. So do it here.
 */
static struct xtensa_arch_block arch_blk;

#if defined(CONFIG_DEBUG_COREDUMP_THREAD_STACK_TOP)
static uint32_t xtensa_coredump_fault_sp;
#endif

void arch_coredump_info_dump(const struct arch_esf *esf)
{
	struct coredump_arch_hdr_t hdr = {
		.id = COREDUMP_ARCH_HDR_ID,
		.hdr_version = ARCH_HDR_VER,
		.num_bytes = sizeof(arch_blk),
	};

	/* Nothing to process */
	if (esf == NULL) {
		return;
	}

	(void)memset(&arch_blk, 0, sizeof(arch_blk));

	arch_blk.version = XTENSA_BLOCK_HDR_VER;

	#if CONFIG_SOC_XTENSA_SAMPLE_CONTROLLER
		arch_blk.soc = XTENSA_SOC_SAMPLE_CONTROLLER;
	#elif CONFIG_SOC_FAMILY_INTEL_ADSP
		arch_blk.soc = XTENSA_SOC_INTEL_ADSP;
	#elif CONFIG_SOC_SERIES_ESP32
		arch_blk.soc = XTENSA_SOC_ESP32;
	#elif CONFIG_SOC_SERIES_ESP32S2
		arch_blk.soc = XTENSA_SOC_ESP32S2;
	#elif CONFIG_SOC_SERIES_ESP32S3
		arch_blk.soc = XTENSA_SOC_ESP32S3;
	#elif CONFIG_SOC_XTENSA_DC233C
		arch_blk.soc = XTENSA_SOC_DC233C;
	#else
		arch_blk.soc = XTENSA_SOC_UNKNOWN;
	#endif

	/* Set in top-level CMakeLists.txt for use with Xtensa coredump */
	arch_blk.toolchain = XTENSA_TOOLCHAIN_VARIANT;
#if defined(CONFIG_DEBUG_COREDUMP_THREAD_STACK_TOP)
	xtensa_coredump_fault_sp = (uint32_t)esf;
#endif

	_xtensa_irq_stack_frame_raw_t *frame = (void *)esf;
	_xtensa_irq_bsa_t *bsa = frame->ptr_to_bsa;
	uintptr_t num_high_regs;
	int regs_blk_remaining;

	/* Calculate number of high registers. */
	num_high_regs = (uint8_t *)bsa - ((uint8_t *)frame + sizeof(void *));
	num_high_regs /= sizeof(uintptr_t);

	/* And high registers are always comes in 4 in a block. */
	regs_blk_remaining = (int)num_high_regs / 4;

	arch_blk.r.pc = bsa->pc;
	arch_blk.r.excvaddr = bsa->excvaddr;
	arch_blk.r.ps = bsa->ps;
#if XCHAL_HAVE_S32C1I
	arch_blk.r.scompare1 = bsa->scompare1;
#endif
	arch_blk.r.sar = bsa->sar;
	arch_blk.r.a0 = bsa->a0;
	arch_blk.r.a1 = (uint32_t)((char *)bsa) + sizeof(*bsa);
	arch_blk.r.a2 = bsa->a2;
	arch_blk.r.a3 = bsa->a3;
	arch_blk.r.exccause = bsa->exccause;
	if (regs_blk_remaining > 0) {
		regs_blk_remaining--;

		arch_blk.r.a4 = frame->blks[regs_blk_remaining].r0;
		arch_blk.r.a5 = frame->blks[regs_blk_remaining].r1;
		arch_blk.r.a6 = frame->blks[regs_blk_remaining].r2;
		arch_blk.r.a7 = frame->blks[regs_blk_remaining].r3;
	}
	if (regs_blk_remaining > 0) {
		regs_blk_remaining--;

		arch_blk.r.a8 = frame->blks[regs_blk_remaining].r0;
		arch_blk.r.a9 = frame->blks[regs_blk_remaining].r1;
		arch_blk.r.a10 = frame->blks[regs_blk_remaining].r2;
		arch_blk.r.a11 = frame->blks[regs_blk_remaining].r3;
	}
	if (regs_blk_remaining > 0) {
		regs_blk_remaining--;

		arch_blk.r.a12 = frame->blks[regs_blk_remaining].r0;
		arch_blk.r.a13 = frame->blks[regs_blk_remaining].r1;
		arch_blk.r.a14 = frame->blks[regs_blk_remaining].r2;
		arch_blk.r.a15 = frame->blks[regs_blk_remaining].r3;
	}

	_xtensa_user_windows_t *uwin = xtensa_user_windows_get(bsa);

	if (uwin != NULL) {
		/* Entry from user mode: the interrupted frame keeps its stack
		 * pointer and high registers with the user register windows.
		 */
		arch_blk.r.a1 = uwin->a1;
		arch_blk.r.a4 = uwin->ar[0];
		arch_blk.r.a5 = uwin->ar[1];
		arch_blk.r.a6 = uwin->ar[2];
		arch_blk.r.a7 = uwin->ar[3];
		arch_blk.r.a8 = uwin->ar[4];
		arch_blk.r.a9 = uwin->ar[5];
		arch_blk.r.a10 = uwin->ar[6];
		arch_blk.r.a11 = uwin->ar[7];
		arch_blk.r.a12 = uwin->ar[8];
		arch_blk.r.a13 = uwin->ar[9];
		arch_blk.r.a14 = uwin->ar[10];
		arch_blk.r.a15 = uwin->ar[11];
	}

#if XCHAL_HAVE_LOOPS
	arch_blk.r.lbeg = bsa->lbeg;
	arch_blk.r.lend = bsa->lend;
	arch_blk.r.lcount = bsa->lcount;
#endif

#if defined(CONFIG_EXTRA_EXCEPTION_INFO)
#define SAVE_EXTRA_REGISTER(reg) \
	do { \
		arch_blk.extra[XTENSA_EXTRA_##reg] = XTENSA_RSR(#reg); \
		arch_blk.extra_valid |= BIT(XTENSA_EXTRA_##reg); \
	} while (false)

#if XCHAL_HAVE_WINDOWED
	SAVE_EXTRA_REGISTER(WINDOWBASE);
	SAVE_EXTRA_REGISTER(WINDOWSTART);
#endif
#if XCHAL_HAVE_THREADPTR && (defined(CONFIG_USERSPACE) || defined(CONFIG_THREAD_LOCAL_STORAGE))
	arch_blk.extra[XTENSA_EXTRA_THREADPTR] = bsa->threadptr;
	arch_blk.extra_valid |= BIT(XTENSA_EXTRA_THREADPTR);
#endif
#if XCHAL_HAVE_EXCEPTIONS
	SAVE_EXTRA_REGISTER(EPC1);
	SAVE_EXTRA_REGISTER(EXCSAVE1);
#endif
#if XCHAL_HAVE_DEBUG
	SAVE_EXTRA_REGISTER(DEPC);
#endif
#if XTENSA_MAX_INTLEVEL >= 2
	SAVE_EXTRA_REGISTER(EPC2);
	SAVE_EXTRA_REGISTER(EPS2);
#endif
#if XTENSA_MAX_INTLEVEL >= 3
	SAVE_EXTRA_REGISTER(EPC3);
	SAVE_EXTRA_REGISTER(EPS3);
#endif
#if XTENSA_MAX_INTLEVEL >= 4
	SAVE_EXTRA_REGISTER(EPC4);
	SAVE_EXTRA_REGISTER(EPS4);
#endif
#if XTENSA_MAX_INTLEVEL >= 5
	SAVE_EXTRA_REGISTER(EPC5);
	SAVE_EXTRA_REGISTER(EPS5);
#endif
#if XTENSA_MAX_INTLEVEL >= 6
	SAVE_EXTRA_REGISTER(EPC6);
	SAVE_EXTRA_REGISTER(EPS6);
#endif
#if XTENSA_MAX_INTLEVEL >= 7
	SAVE_EXTRA_REGISTER(EPC7);
	SAVE_EXTRA_REGISTER(EPS7);
#endif
#if XCHAL_HAVE_INTERRUPTS
	SAVE_EXTRA_REGISTER(INTERRUPT);
	SAVE_EXTRA_REGISTER(INTENABLE);
#endif
#if XCHAL_NUM_INTERRUPTS > 32
	SAVE_EXTRA_REGISTER(INTERRUPT1);
	SAVE_EXTRA_REGISTER(INTENABLE1);
#endif
#if XCHAL_NUM_INTERRUPTS > 64
	SAVE_EXTRA_REGISTER(INTERRUPT2);
	SAVE_EXTRA_REGISTER(INTENABLE2);
#endif
#if XCHAL_NUM_INTERRUPTS > 96
	SAVE_EXTRA_REGISTER(INTERRUPT3);
	SAVE_EXTRA_REGISTER(INTENABLE3);
#endif

#undef SAVE_EXTRA_REGISTER

	size_t packed_count = 0;

	for (size_t index = 0; index < XTENSA_EXTRA_REGISTER_COUNT; index++) {
		if ((arch_blk.extra_valid & BIT(index)) != 0U) {
			arch_blk.extra[packed_count++] = arch_blk.extra[index];
		}
	}
	hdr.num_bytes = offsetof(struct xtensa_arch_block, extra) +
			packed_count * sizeof(arch_blk.extra[0]);
#endif /* CONFIG_EXTRA_EXCEPTION_INFO */

	static struct xtensa_arch_windows arch_win;
	size_t blk_bytes = hdr.num_bytes;
	bool with_windows = IS_ENABLED(CONFIG_USERSPACE) && (uwin != NULL);

	if (with_windows) {
		/* The callers of the user code are only in the register file */
		uint32_t base = uwin->windowbase * 4U;

		arch_win.windowbase = uwin->windowbase;
		arch_win.windowstart = uwin->windowstart;
		arch_win.ar[base % XCHAL_NUM_AREGS] = bsa->a0;
		arch_win.ar[(base + 1U) % XCHAL_NUM_AREGS] = uwin->a1;
		arch_win.ar[(base + 2U) % XCHAL_NUM_AREGS] = bsa->a2;
		arch_win.ar[(base + 3U) % XCHAL_NUM_AREGS] = bsa->a3;
		for (uint32_t i = 4U; i < XCHAL_NUM_AREGS; i++) {
			arch_win.ar[(base + i) % XCHAL_NUM_AREGS] = uwin->ar[i - 4U];
		}

		hdr.num_bytes += sizeof(arch_win);
	}

	/* Send for output */
	coredump_buffer_output((uint8_t *)&hdr, sizeof(hdr));
	coredump_buffer_output((uint8_t *)&arch_blk, blk_bytes);
	if (with_windows) {
		coredump_buffer_output((uint8_t *)&arch_win, sizeof(arch_win));
	}
}

uint16_t arch_coredump_tgt_code_get(void)
{
	return COREDUMP_TGT_XTENSA;
}

#if defined(CONFIG_DEBUG_COREDUMP_DUMP_THREAD_PRIV_STACK)
void arch_coredump_priv_stack_dump(struct k_thread *thread)
{
	struct xtensa_thread_stack_header *hdr_stack_obj;
	uintptr_t start_addr, end_addr;

	hdr_stack_obj = (struct xtensa_thread_stack_header *)thread->stack_obj;

	start_addr = (uintptr_t)&hdr_stack_obj->privilege_stack[0];
	end_addr = start_addr + sizeof(hdr_stack_obj->privilege_stack);

	coredump_memory_dump(start_addr, end_addr);
}
#endif /* CONFIG_DEBUG_COREDUMP_DUMP_THREAD_PRIV_STACK */

#if defined(CONFIG_DEBUG_COREDUMP_THREAD_STACK_TOP)
uintptr_t arch_coredump_stack_ptr_get(const struct k_thread *thread)
{
	return (thread == _current) ? xtensa_coredump_fault_sp : (uintptr_t)thread->switch_handle;
}
#endif /* CONFIG_DEBUG_COREDUMP_THREAD_STACK_TOP */

/*
 * Copyright (c) 2026 Microchip Technology Inc.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Very early startup for Microchip PolarFire SoC (MPFS).
 *
 * Used with CONFIG_INCLUDE_RESET_VECTOR=n. This file supplies __reset
 * (in the .reset section) and, when CONFIG_SOC_RESET_HOOK=y,
 * soc_reset_hook (in .text).
 *
 * Boot chain:
 *   POR -> __start (vector.S) -> soc_reset_hook -> __reset -> __initialize
 *
 * Modelled on the bare-metal mpfs_hal mss_entry.S.
 *
 */

#include <zephyr/toolchain.h>
#include <zephyr/linker/sections.h>
#include <zephyr/arch/riscv/csr.h>
#include <zephyr/sys/util_macro.h>

/* exports */
GTEXT(__reset)
#if defined(CONFIG_SOC_RESET_HOOK)
GTEXT(soc_reset_hook)
#endif

/* imports */
GTEXT(__initialize)
#if defined(CONFIG_USE_ISR_WRAPPER)
GTEXT(_isr_wrapper)
#endif

/*
 * PolarFire SoC hart numbering (see dts/riscv/microchip/mpfs.dtsi):
 *   mhartid 0      = E51 monitor core  (no S-mode, no FPU)
 *   mhartid 1 - 4  = U54 application cores
 *
 * Only the U54s implement S-mode, so mideleg/medeleg exist only there.
 */
#define MPFS_HART_E51		0

/*
 * mstatus.FS = Initial (1 << 13).  Defined locally to avoid pulling
 * in <zephyr/arch/cpu.h> and its devicetree/offsets dependencies.
 */
#define MSTATUS_FS_INITIAL	BIT(13)

/*
 * Point mtvec at early_trap_sink with a read-back verification loop.
 * Uses a4/a5.
 */
	.macro mpfs_install_trap_sink
	la a4, early_trap_sink
	csrw mtvec, a4
1:
	csrr a5, mtvec
	bne a4, a5, 1b
	.endm

/*
 * CSR sanitisation macro.  Runs on every hart.  Uses a0/a1/a2 only;
 * leaves ra untouched so soc_reset_hook can return.
 *
 * \@-suffixed local labels allow the macro to be expanded more than once.
 */
	.macro mpfs_sanitise_csrs
	/* Disable interrupts, then clear anything pending. */
	li a2, MSTATUS_MIE
	csrc mstatus, a2
	csrw mie, zero
	csrw mip, zero

	/* Clear delegation registers -- U54s only.
	 * The E51 has no S-mode; writing mideleg/medeleg would trap.
	 */
	csrr a0, mhartid
	li a1, MPFS_HART_E51
	beq a0, a1, skip_e51_deleg
	csrw mideleg, zero
	csrw medeleg, zero
skip_e51_deleg:

	/* scratch/cause/epc to a defined value. */
	csrw mscratch, zero
	csrw mcause, zero
	csrw mepc, zero

	/* Clear PMP enables.  Random at POR on all harts.
	 * RV64 has only even-numbered pmpcfg registers.
	 */
	csrw pmpcfg0, zero
	csrw pmpcfg2, zero
	.endm


/*
 * mpfs_install_kernel_vector -- install the kernel trap vector on this hart.
 *
 * Selects the same target as the boot-hart block in __reset:
 *   CONFIG_RISCV_VECTORED_MODE  -> _irq_vector_table, vectored (LSB set)
 *   CONFIG_USE_ISR_WRAPPER      -> _isr_wrapper
 *   otherwise                   -> early_trap_sink
 * and writes it to stvec under CONFIG_RISCV_S_MODE, mtvec otherwise.
 *
 * Used on the SMP secondary path before tail __initialize, so secondaries
 * do not keep the early sink that __reset installs on every hart. Uses t0
 * only; a0 must still hold mhartid for the wake handshake.
 */
	.macro mpfs_install_kernel_vector
#if defined(CONFIG_RISCV_VECTORED_MODE)
	la   t0, _irq_vector_table
	addi t0, t0, 0x01
#elif defined(CONFIG_USE_ISR_WRAPPER)
	la   t0, _isr_wrapper
#else
	la   t0, early_trap_sink
#endif
#if defined(CONFIG_RISCV_S_MODE)
	csrw stvec, t0
#else
	csrw mtvec, t0
#endif
	.endm

/* ------------------------------------------------------------------ */
/* soc_reset_hook                                                     */
/* ------------------------------------------------------------------ */

#if defined(CONFIG_SOC_RESET_HOOK)
/*
 * soc_reset_hook -- called from vector.S before mtvec is set.
 *
 * Installs early_trap_sink as the trap vector and sanitises CSRs
 * on every hart, closing the window in which a stale mip bit could
 * fire into an uninitialised _isr_wrapper.
 *
 * Runs on all five harts.  Must preserve ra.
 */
SECTION_FUNC(TEXT, soc_reset_hook)
	.option push
	.option norvc
	mpfs_install_trap_sink
	mpfs_sanitise_csrs
	.option pop
	ret

#endif /* CONFIG_SOC_RESET_HOOK */

/* ------------------------------------------------------------------ */
/* __reset                                                            */
/* ------------------------------------------------------------------ */

/*
 * __reset is reached via `tail __reset` from vector.S's __start.
 * It does NOT sit at the MSS reset vector -- __start does.  The
 * linker layout is:
 *
 *   rom_start (.vectors)  <- ROM_BASE (0x2022_0100 for eNVM)
 *   reset     (.reset.*)  <- __reset lives here
 *   exceptions
 *   text                  <- __initialize lives here
 *
 * CONFIG_INCLUDE_RESET_VECTOR=n prevents reset.S from defining
 * __reset, freeing the symbol for this file.
 */
#if !defined(CONFIG_INCLUDE_RESET_VECTOR)
SECTION_FUNC(reset, __reset)
	.option push
	.option norvc

	/*
	 * Step 0: clear the return address stack.
	 * The RAS comes up with random contents at POR.
	 * Uses ra and a5 only -- no stack exists yet.
	 */
	call clear_ras

	/*
	 * Step 1: re-install early_trap_sink as mtvec.
	 * vector.S already wrote _isr_wrapper into mtvec on every hart.
	 * Undo that so parked harts do not point at the kernel ISR path
	 * before the kernel is initialised.
	 */
	mpfs_install_trap_sink


#if !defined(CONFIG_SOC_RESET_HOOK)
	/* No soc_reset_hook -- sanitise CSRs here instead. */
	mpfs_sanitise_csrs
#endif

	/*
	 * Step 6: zero the integer register file.
	 * On the U54s the register file comes up with random parity/ECC
	 * state; reading an uninitialised register can raise an error.
	 * After x1 is cleared we can no longer `call` until a stack exists.
	 */
	li x1,  0
	li x2,  0
#if !defined(CONFIG_RISCV_GP)
	/* x3 is gp when CONFIG_RISCV_GP=y. vector.S has already set it. */
	li x3,  0
#endif
	li x4,  0
	li x5,  0
	li x6,  0
	li x7,  0
	li x8,  0
	li x9,  0
	li x10, 0
	li x11, 0
	li x12, 0
	li x13, 0
	li x14, 0
	li x15, 0
	li x16, 0
	li x17, 0
	li x18, 0
	li x19, 0
	li x20, 0
	li x21, 0
	li x22, 0
	li x23, 0
	li x24, 0
	li x25, 0
	li x26, 0
	li x27, 0
	li x28, 0
	li x29, 0
	li x30, 0
	li x31, 0

#if defined(CONFIG_FPU)
	/*
	 * Step 6b: zero the floating-point register file.
	 * Only reachable on a U54 boot hart (E51 has no FPU, CONFIG_FPU=n).
	 * mstatus.FS must leave Off before the f-registers are writable.
	 * Skip FP setup on harts without F/D (E51).
	 */

	csrr t0, misa
	li   t1,  BIT(5) | BIT(3)
	and  t0, t0, t1
	beqz t0, .Lskip_fpu_init

	li t0, MSTATUS_FS_INITIAL
	csrs mstatus, t0
	fscsr zero
#if defined(CONFIG_CPU_HAS_FPU_DOUBLE_PRECISION)
#define FMV_X(reg)	fmv.d.x reg, zero
#else
#define FMV_X(reg)	fmv.w.x reg, zero
#endif
	FMV_X(f0)
	FMV_X(f1)
	FMV_X(f2)
	FMV_X(f3)
	FMV_X(f4)
	FMV_X(f5)
	FMV_X(f6)
	FMV_X(f7)
	FMV_X(f8)
	FMV_X(f9)
	FMV_X(f10)
	FMV_X(f11)
	FMV_X(f12)
	FMV_X(f13)
	FMV_X(f14)
	FMV_X(f15)
	FMV_X(f16)
	FMV_X(f17)
	FMV_X(f18)
	FMV_X(f19)
	FMV_X(f20)
	FMV_X(f21)
	FMV_X(f22)
	FMV_X(f23)
	FMV_X(f24)
	FMV_X(f25)
	FMV_X(f26)
	FMV_X(f27)
	FMV_X(f28)
	FMV_X(f29)
	FMV_X(f30)
	FMV_X(f31)
.Lskip_fpu_init:
	li t0, 0
#endif /* CONFIG_FPU */

	/* Step 7: confirm XLEN matches what we were compiled for. */
xlen_check:
	csrr t0, misa
	bltz t0, xlen_ok
	j xlen_check
xlen_ok:

	/*
	 * Step 9: split boot hart from the rest.
	 * Everything above ran on all five harts.
	 */
	csrr a0, mhartid
	li t0, CONFIG_RV_BOOT_HART
	bne a0, t0, park_non_boot_hart

#if defined(CONFIG_SOC_EARLY_INIT_HOOK)
	/*
	 * Boot hart only: clear the LIM with 64-bit stores so
	 * L2 ECC is valid before the image is loaded. Skipped if this image
	 * overlaps the window, so a LIM-resident image is not overwritten.
	 * Uses t0-t3 only; no stack is needed.
	*/
	la   t0, 0x08000000
	la   t1, 0x08080000

	la   t2, __rom_region_start
	la   t3, __rom_region_end
	bgeu t2, t1, 1f
	bgeu t0, t3, 1f
	j    .Lskip_lim_clear
1: uuuu
	la   t2, _image_ram_start
	la   t3, _image_ram_end
	bgeu t2, t1, 2f
	bgeu t0, t3, 2f
	j    .Lskip_lim_clear
2:
	sd   zero, 0(t0)
	addi t0, t0, 8
	bltu t0, t1, 2b
	fence
.Lskip_lim_clear:
#endif

	/*
	 * Boot hart: swap the early sink for Zephyr's real trap vector
	 * before entering C.
	 */
	mpfs_install_kernel_vector

	/*
	 * Into Zephyr.  __initialize re-reads mhartid, sets up the
	 * interrupt stack and calls z_prep_c.
	 */
	call __initialize

	/* ---------------------------------------------------------- */
	/* Non-boot harts                                             */
	/* ---------------------------------------------------------- */
park_non_boot_hart:
#if CONFIG_MP_MAX_NUM_CPUS > 1
	/*
	 * SMP: let Zephyr's boot_secondary_core handle the wake
	 * handshake.  a0 already holds mhartid.
	 */
	mpfs_install_kernel_vector
	tail __initialize
#else
	/*
	 * Uniprocessor: park with interrupts disabled.
	 * fence.i + cache-line-aligned loop keeps parked harts off
	 * the eNVM bus before the boot hart reprograms ENVM_CR.
	 */
	fence.i
	/*
	 * Under .option norvc, GAS reserves (align - 4) bytes for a
	 * .balign, but the linker relaxes at 2-byte granularity and may
	 * need (align - 2).  Temporarily enabling rvc for the .balign
	 * makes GAS reserve enough; .option pop restores norvc for the
	 * loop body.
	 */
	.option push
	.option rvc
	.balign 16
	.option pop
park_loop:
	wfi
	j park_loop
#endif /* CONFIG_MP_MAX_NUM_CPUS > 1 */

	/* ---------------------------------------------------------- */
	/* Early trap sink                                            */
	/* ---------------------------------------------------------- */
	.option push
	.option rvc
	.balign CONFIG_RISCV_TRAP_HANDLER_ALIGNMENT
	.option pop
early_trap_sink:
	j early_trap_sink

	/* ---------------------------------------------------------- */
	/* RAS flush -- two-deep call pair, no stack needed.           */
	/* ---------------------------------------------------------- */
	/*
	 * clear the return address stack.
	 * The RAS comes up with random contents at POR.
	 * Uses ra and a5 only -- no stack exists yet.
	*/

clear_ras:
	mv a5, ra
	nop
	call clear_ras_2_deep
	nop
	nop
	nop
	nop
	nop
	nop
	mv ra, a5
	ret

clear_ras_2_deep:
	nop
	nop
	nop
	nop
	nop
	nop
	ret

#if !defined(CONFIG_INCLUDE_RESET_VECTOR)
	.option pop	/* matches .option push after SECTION_FUNC */
#endif
#endif

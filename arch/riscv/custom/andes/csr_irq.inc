/*
 * Copyright (c) 2025 Andes Technology Corporation
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/offsets.h>
#include <zephyr/toolchain.h>
#include <zephyr/arch/riscv/irq.h>
#include <andes_csr.h>

#include "../../core/asm_macros.inc"

#ifdef CONFIG_RISCV_SOC_CONTEXT_SAVE

	.macro __custom_csr_save_context __soc_esf_reg reg

#if defined(CONFIG_RISCV_CUSTOM_CSR_ANDES_PFT) || \
	(defined(CONFIG_CPU_ANDES_N22) && defined(CONFIG_RISCV_HAS_CLIC))
	csrr \reg, NDS_MXSTATUS
	sr \reg, __soc_esf_t_mxstatus_OFFSET(\__soc_esf_reg)
#endif

#ifdef CONFIG_RISCV_CUSTOM_CSR_ANDES_HWDSP
	csrr \reg, NDS_UCODE
	sr \reg, __soc_esf_t_ucode_OFFSET(\__soc_esf_reg)
#endif

	.endm

	.macro  __custom_csr_restore_context __soc_esf_reg reg0 reg1 reg2

#if defined(CONFIG_CPU_ANDES_N22) && defined(CONFIG_RISCV_HAS_CLIC)
	/*
	 * On the N22 with CLIC, mret reloads mil from mcause.mpil only for an
	 * interrupt cause, but the restored mcause may be an exception from
	 * ecall. Set its interrupt bit only when leaving an interrupt, to
	 * match mxstatus.TYP (trap type) of the current trap.
	 * Also save and restore mxstatus to keep its PTYP (previous trap
	 * type), which mret writes back to TYP, across nested interrupts.
	 */
	lr \reg0, (__struct_arch_esf_mcause_OFFSET - __struct_arch_esf_soc_context_OFFSET)(\__soc_esf_reg)
	csrr \reg1, NDS_MXSTATUS
	andi \reg1, \reg1, NDS_MXSTATUS_TYP
	li \reg2, NDS_MXSTATUS_TYP_INTERRUPT
	bne \reg1, \reg2, 1f
	/* An interrupt return must reload mil from the resumed frame's mpil. */
	li \reg2, RISCV_MCAUSE_IRQ_BIT
	or \reg0, \reg0, \reg2
	j 2f
1:
	/* Any other return must leave mil as it is. */
	li \reg2, RISCV_MCAUSE_IRQ_BIT
	not \reg2, \reg2
	and \reg0, \reg0, \reg2
2:
	sr \reg0, (__struct_arch_esf_mcause_OFFSET - __struct_arch_esf_soc_context_OFFSET)(\__soc_esf_reg)
#endif

#if defined(CONFIG_CPU_ANDES_N22) && defined(CONFIG_PMP_KERNEL_MODE_DYNAMIC)
	/*
	 * N22 EXCSLVL (Exception additional save levels for recoverable
	 * exception/NMI) saves mstatus.MPP to msavestatus.MPP1 and restores it
	 * on mret. Clear MPP1 so MPRV accesses keep the U-mode PMP checks.
	 */
	csrci NDS_MSAVESTATUS, MSAVESTATUS_MPP1_MASK
#endif

#if defined(CONFIG_RISCV_CUSTOM_CSR_ANDES_PFT) || \
	(defined(CONFIG_CPU_ANDES_N22) && defined(CONFIG_RISCV_HAS_CLIC))
	lr \reg0, __soc_esf_t_mxstatus_OFFSET(\__soc_esf_reg)
	csrw NDS_MXSTATUS, \reg0
#endif
#ifdef CONFIG_RISCV_CUSTOM_CSR_ANDES_HWDSP
	lr \reg0, __soc_esf_t_ucode_OFFSET(\__soc_esf_reg)
	csrw NDS_UCODE, \reg0
#endif

	.endm

#endif /* CONFIG_RISCV_SOC_CONTEXT_SAVE */

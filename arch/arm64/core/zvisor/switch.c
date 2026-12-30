/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stddef.h>

#include <zephyr/arch/cpu.h>
#include <zephyr/arch/arm64/lib_helpers.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/barrier.h>
#include <kernel_arch_func.h>

#include "zvisor_priv.h"

BUILD_ASSERT(offsetof(struct arm64_vcpu_context, sp_el0) == CTX_SP_EL0);
BUILD_ASSERT(offsetof(struct arm64_vcpu_context, pc) == CTX_PC);
BUILD_ASSERT(offsetof(struct arm64_vcpu_context, pstate) == CTX_PSTATE);
BUILD_ASSERT(offsetof(struct arm64_vcpu_context, tpidr_el0) == CTX_TPIDR_EL0);
BUILD_ASSERT(offsetof(struct arm64_vcpu_context, tpidrro_el0) == CTX_TPIDRRO_EL0);
BUILD_ASSERT(offsetof(struct arm64_vcpu_context, tpidr_el1) == CTX_TPIDR_EL1);
BUILD_ASSERT(offsetof(struct arm64_vcpu_context, esr) == CTX_ESR);
BUILD_ASSERT(offsetof(struct arm64_vcpu_context, far) == CTX_FAR);
BUILD_ASSERT(offsetof(struct arm64_vcpu_context, hpfar) == CTX_HPFAR);
BUILD_ASSERT(offsetof(struct arm64_vcpu_context, par_el1) == CTX_PAR_EL1);
BUILD_ASSERT(offsetof(struct arm64_vcpu_context, fp) == CTX_FP);

#define HCR_SWIO	BIT64(1)	/* set/way invalidation also cleans */
#define HCR_TID3	BIT64(18)	/* trap reads of feature ID registers */
#define HCR_TSC		BIT64(19)	/* trap SMC */
#define HCR_TIDCP	BIT64(20)	/* trap implementation defined registers */
#define HCR_TACR	BIT64(21)	/* trap ACTLR_EL1 */

#define GUEST_HCR                                                                                  \
	(HCR_VM_BIT | HCR_SWIO | HCR_FMO_BIT | HCR_IMO_BIT | HCR_AMO_BIT | HCR_TID3 | HCR_TSC |    \
	 HCR_TIDCP | HCR_TACR | HCR_RW_BIT)

/* TPMCR, TPM, TDA, TDOSA and TDRA: trap the PMU and the debug registers */
#define GUEST_MDCR	(BIT64(5) | BIT64(6) | BIT64(9) | BIT64(10) | BIT64(11))
#define MDCR_HPMN	GENMASK64(4, 0)

/* Trap SVE, trace, and activity monitors while letting switch.S toggle TFP */
#define CPTR_EL2_TAM_BIT	BIT(30)
#define GUEST_CPTR		(CPTR_EL2_RES1 | CPTR_EL2_TZ_BIT | CPTR_TTA_BIT | CPTR_EL2_TAM_BIT)

#define VMPIDR_RES1	BIT64(31)

struct host_el2_regs {
	uint64_t hcr_el2;
	uint64_t mdcr_el2;
	uint64_t cnthctl_el2;
	uint64_t cptr_el2;
};

static struct host_el2_regs host_regs[CONFIG_MP_MAX_NUM_CPUS];

void arm64_vcpu_host_save(unsigned int cpu)
{
	host_regs[cpu].hcr_el2 = read_hcr_el2();
	host_regs[cpu].mdcr_el2 = read_sysreg(mdcr_el2);
	host_regs[cpu].cnthctl_el2 = read_cnthctl_el2();
	host_regs[cpu].cptr_el2 = read_cptr_el2();
}

void arm64_vcpu_reset(struct arm64_vcpu_context *ctx, uint64_t mpidr, uint64_t entry, uint64_t arg)
{
	uint64_t mdcr = read_sysreg(mdcr_el2);
	uint64_t midr = read_sysreg(midr_el1);
	unsigned int key = arch_irq_lock();

	z_arm64_fpu_guest_discard(&ctx->fp);
	write_cptr_el2(GUEST_CPTR | (read_cptr_el2() & CPTR_TFP_BIT));
	barrier_isync_fence_full();
	arch_irq_unlock(key);

	*ctx = (struct arm64_vcpu_context){
		.x[0] = arg,
		.pc = entry,
		.pstate = SPSR_DAIF_MASK | SPSR_MODE_EL1H,
	};

	write_hcr_el2(GUEST_HCR);
	write_sysreg((mdcr & MDCR_HPMN) | GUEST_MDCR, mdcr_el2);
	write_cnthctl_el2(CNTHCTL_EL2_EL1PCTEN);
	zero_cntvoff_el2();
	write_vmpidr_el2(VMPIDR_RES1 | mpidr);
	write_sysreg(midr, vpidr_el2);

	write_sctlr_el1(SCTLR_EL1_RES1);
	zero_sysreg(actlr_el1);
	zero_sysreg(cpacr_el1);
	zero_sysreg(ttbr0_el1);
	zero_sysreg(ttbr1_el1);
	zero_sysreg(tcr_el1);
	zero_sysreg(mair_el1);
	zero_sysreg(amair_el1);
	zero_sysreg(contextidr_el1);
	zero_sysreg(vbar_el1);
	zero_sysreg(esr_el1);
	zero_sysreg(far_el1);
	zero_sysreg(afsr0_el1);
	zero_sysreg(afsr1_el1);
	zero_sysreg(elr_el1);
	zero_sysreg(spsr_el1);
	zero_sysreg(sp_el1);
	zero_sysreg(par_el1);
	zero_sysreg(csselr_el1);
	zero_sysreg(mdscr_el1);
	zero_sysreg(cntkctl_el1);
	zero_sysreg(cntp_ctl_el0);
	zero_sysreg(cntp_cval_el0);
}

void arm64_vcpu_cleanup(unsigned int cpu, struct arm64_vcpu_context *ctx)
{
	unsigned int key = arch_irq_lock();

	z_arm64_fpu_guest_discard(&ctx->fp);
	write_cptr_el2((host_regs[cpu].cptr_el2 & ~CPTR_TFP_BIT) |
		       (read_cptr_el2() & CPTR_TFP_BIT));
	write_hcr_el2(host_regs[cpu].hcr_el2);
	write_sysreg(host_regs[cpu].mdcr_el2, mdcr_el2);
	write_cnthctl_el2(host_regs[cpu].cnthctl_el2);
	zero_sysreg(vttbr_el2);
	barrier_isync_fence_full();
	arch_irq_unlock(key);
}

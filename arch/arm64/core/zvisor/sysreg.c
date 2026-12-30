/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

/* Trapped system registers */

#include <zephyr/arch/cpu.h>
#include <zephyr/arch/arm64/lib_helpers.h>
#include <zephyr/sys/util.h>

#include "zvisor_priv.h"

/* System register access syndrome */
#define SYS_REG(op0, op1, crn, crm, op2)                                                           \
	(((op0) << 20) | ((op2) << 17) | ((op1) << 14) | ((crn) << 10) | ((crm) << 1))
#define SYS_REG_MASK		(GENMASK64(21, 10) | GENMASK64(4, 1))
#define SYS_RT(esr)		(((esr) >> 5) & 0x1fU)
#define SYS_READ		BIT64(0)

/*
 * Feature registers hide what the hypervisor does not provide. Registers that
 * are not listed, and the PMU and debug registers, read as zero.
 */
static uint64_t read_reg(uint32_t reg)
{
	switch (reg) {
	case SYS_REG(3, 0, 0, 4, 0): /* AArch64-only EL0; no RAS, SVE, MPAM or activity monitors */
		return (read_id_aa64pfr0_el1() &
			~(GENMASK64(47, 40) | GENMASK64(35, 28) | GENMASK64(3, 0))) |
		       1ULL;
	case SYS_REG(3, 0, 0, 4, 1): /* Only BTI and SSBS */
		return read_id_aa64pfr1_el1() & GENMASK64(7, 0);
	case SYS_REG(3, 0, 0, 5, 0): /* Only the debug architecture version */
		return read_sysreg(id_aa64dfr0_el1) & GENMASK64(3, 0);
	case SYS_REG(3, 0, 0, 6, 0):
		return read_id_aa64isar0_el1();
	case SYS_REG(3, 0, 0, 6, 1): /* No XS, LS64 or pointer authentication */
		return read_id_aa64isar1_el1() &
		       ~(GENMASK64(63, 56) | GENMASK64(31, 24) | GENMASK64(11, 4));
	case SYS_REG(3, 0, 0, 6, 2): /* No QARMA3 pointer authentication */
		return read_id_aa64isar2_el1() & GENMASK64(7, 0);
	case SYS_REG(3, 0, 0, 7, 0):
		return read_id_aa64mmfr0_el1();
	case SYS_REG(3, 0, 0, 7, 1):
		return read_sysreg(id_aa64mmfr1_el1);
	case SYS_REG(3, 0, 0, 7, 2):
		return read_sysreg(S3_0_C0_C7_2);
	default:
		return 0;
	}
}

void arm64_sysreg_handle(struct zvisor_vcpu *vcpu)
{
	uint64_t *x = vcpu->arch->ctx.x;
	uint64_t esr = vcpu->arch->ctx.esr;
	uint32_t reg = esr & SYS_REG_MASK;
	unsigned int rt = SYS_RT(esr);

	if ((esr & SYS_READ) != 0U) {
		if (rt != 31U) {
			x[rt] = read_reg(reg);
		}
	} else if (reg == SYS_REG(3, 0, 12, 11, 5)) { /* ICC_SGI1R_EL1 */
		arm64_vgic3_send_sgi(arm64_vcpu_gic(vcpu), rt == 31U ? 0U : x[rt]);
	} else {
		/* Writes to other trapped registers are ignored */
	}
}

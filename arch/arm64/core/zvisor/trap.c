/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/arch/cpu.h>
#include <zephyr/sys/util.h>

#include "zvisor_priv.h"

#define EC_HVC64		0x16
#define EC_SMC64		0x17
#define EC_SYSREG		0x18
#define EC_INST_ABORT_LOWER	0x20
#define EC_DATA_ABORT_LOWER	0x24

/* Translation fault of any level, for which HPFAR_EL2 is valid */
#define ABORT_IS_TRANSLATION(esr)	(((esr) & 0x3cU) == 0x4U)
#define HPFAR_FIPA(hpfar)		((hpfar) & GENMASK64(43, 4))

/* Data abort syndrome */
#define DABT_ISV			BIT64(24)
#define DABT_SAS(esr)			(((esr) >> 22) & 0x3U)
#define DABT_SSE			BIT64(21)
#define DABT_SRT(esr)			(((esr) >> 16) & 0x1fU)
#define DABT_SF				BIT64(15)
#define DABT_WNR			BIT64(6)

static bool mmio_handle(struct zvisor_vcpu *vcpu, uint64_t gpa)
{
	struct arm64_vcpu_context *ctx = &vcpu->arch->ctx;
	uint64_t esr = ctx->esr;
	unsigned int rt = DABT_SRT(esr);
	struct zvisor_mmio_access access = {
		.gpa = gpa,
		.width = 1U << DABT_SAS(esr),
		.write = (esr & DABT_WNR) != 0U,
	};

	if (access.write && rt != 31U) {
		access.value = ctx->x[rt];
	}

	if ((esr & DABT_ISV) == 0U || !zvisor_mmio_dispatch(vcpu, &access)) {
		return false;
	}

	if (!access.write && rt != 31U) {
		uint64_t value = access.value;

		if ((esr & DABT_SSE) != 0U) {
			value = sign_extend_64(value, access.width * 8U - 1U);
		}
		ctx->x[rt] = (esr & DABT_SF) != 0U ? value : (uint32_t)value;
	}

	return true;
}

static void abort_handle(struct zvisor_vcpu *vcpu)
{
	struct arm64_vcpu_context *ctx = &vcpu->arch->ctx;
	uint64_t gpa = (HPFAR_FIPA(ctx->hpfar) << 8) | (ctx->far & 0xfffU);

	if (!ABORT_IS_TRANSLATION(ctx->esr)) {
		arm64_vcpu_fault(vcpu, ZVISOR_FAULT_TRAP, 0);
	} else if (GET_ESR_EC(ctx->esr) == EC_DATA_ABORT_LOWER && mmio_handle(vcpu, gpa)) {
		ctx->pc += 4;
	} else {
		arm64_vcpu_fault(vcpu, ZVISOR_FAULT_ADDRESS, gpa);
	}
}

bool arm64_trap_handle(struct zvisor_vcpu *vcpu)
{
	struct arm64_vcpu_context *ctx = &vcpu->arch->ctx;

	switch (GET_ESR_EC(ctx->esr)) {
	case EC_HVC64:
		return arm64_psci_handle(vcpu);
	case EC_SMC64:
		ctx->pc += 4;
		return arm64_psci_handle(vcpu);
	case EC_SYSREG:
		arm64_sysreg_handle(vcpu);
		ctx->pc += 4;
		break;
	case EC_INST_ABORT_LOWER:
	case EC_DATA_ABORT_LOWER:
		abort_handle(vcpu);
		break;
	default:
		arm64_vcpu_fault(vcpu, ZVISOR_FAULT_TRAP, 0);
		break;
	}

	return true;
}

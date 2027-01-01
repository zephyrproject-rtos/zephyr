/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

/* Power management interface of the guest, PSCI 1.0 */

#include <errno.h>

#include <zephyr/sys/util.h>

#include "zvisor_priv.h"

#define PSCI_VERSION		0x84000000U
#define PSCI_CPU_SUSPEND	0xc4000001U
#define PSCI_CPU_OFF		0x84000002U
#define PSCI_CPU_ON		0xc4000003U
#define PSCI_AFFINITY_INFO	0xc4000004U
#define PSCI_SYSTEM_OFF		0x84000008U
#define PSCI_SYSTEM_RESET	0x84000009U
#define PSCI_FEATURES		0x8400000aU

#define PSCI_VERSION_1_0	0x10000U

#define PSCI_SUCCESS		0
#define PSCI_NOT_SUPPORTED	-1
#define PSCI_INVALID_PARAMS	-2
#define PSCI_ALREADY_ON		-4
#define PSCI_ON_PENDING		-5
#define PSCI_INVALID_ADDRESS	-9

#define PSCI_SUSPEND_STATE_TYPE_PD	BIT(16)
#define PSCI_SUSPEND_POWER_LEVEL(s)	(((s) >> 24) & 0x3U)
#define PSCI_SUSPEND_RESERVED_MASK	(GENMASK(31, 26) | GENMASK(23, 17))

#define AFFINITY_ON		0
#define AFFINITY_OFF		1
#define AFFINITY_ON_PENDING	2

static bool entry_valid(const struct zvisor_vm *vm, uint64_t entry)
{
	if (!IS_ALIGNED(entry, 4U)) {
		return false;
	}

	for (unsigned int i = 0; i < vm->num_regions; i++) {
		const struct zvisor_region *r = &vm->regions[i];

		if (r->type == ZVISOR_REGION_RAM && entry >= r->gpa && entry - r->gpa < r->size) {
			return true;
		}
	}

	return false;
}

static bool cpu_on(const struct zvisor_vm *vm, uint64_t mpidr, uint64_t entry, uint64_t arg,
		   int64_t *res)
{
	struct zvisor_vcpu *target = zvisor_vcpu_get_by_id(vm, mpidr);

	if (target == NULL) {
		*res = PSCI_INVALID_PARAMS;
		return true;
	}
	if (!entry_valid(vm, entry)) {
		*res = PSCI_INVALID_ADDRESS;
		return true;
	}

	switch (zvisor_vcpu_power_on(target, entry, arg)) {
	case 0:
		*res = PSCI_SUCCESS;
		return true;
	case -EALREADY:
		*res = PSCI_ALREADY_ON;
		return true;
	case -EBUSY:
		*res = PSCI_ON_PENDING;
		return true;
	default:
		/* VM is stopping; end this vCPU run instead of returning a synthetic PSCI code */
		return false;
	}
}

static int64_t cpu_suspend(struct zvisor_vcpu *vcpu, uint32_t power_state, uint64_t entry)
{
	if ((power_state & PSCI_SUSPEND_RESERVED_MASK) != 0U ||
	    PSCI_SUSPEND_POWER_LEVEL(power_state) == 3U) {
		return PSCI_INVALID_PARAMS;
	}
	if ((power_state & PSCI_SUSPEND_STATE_TYPE_PD) != 0U && !entry_valid(vcpu->vm, entry)) {
		return PSCI_INVALID_ADDRESS;
	}

	/* A power down state wakes up like a retention state, which PSCI allows */
	arm64_vcpu_suspend(vcpu);

	return PSCI_SUCCESS;
}

static int64_t affinity_info(const struct zvisor_vm *vm, uint64_t mpidr, uint32_t level)
{
	struct zvisor_vcpu *target;

	if (level != 0U) {
		return PSCI_INVALID_PARAMS;
	}

	target = zvisor_vcpu_get_by_id(vm, mpidr);
	if (target == NULL) {
		return PSCI_INVALID_PARAMS;
	}

	switch (zvisor_vcpu_state_get(target)) {
	case ZVISOR_VCPU_RUNNING:
		return AFFINITY_ON;
	case ZVISOR_VCPU_STARTING:
		return AFFINITY_ON_PENDING;
	default:
		return AFFINITY_OFF;
	}
}

static int64_t features(uint32_t function)
{
	switch (function) {
	case PSCI_VERSION:
	case PSCI_CPU_SUSPEND:
	case PSCI_CPU_OFF:
	case PSCI_CPU_ON:
	case PSCI_AFFINITY_INFO:
	case PSCI_SYSTEM_OFF:
	case PSCI_SYSTEM_RESET:
	case PSCI_FEATURES:
		return PSCI_SUCCESS;
	default:
		return PSCI_NOT_SUPPORTED;
	}
}

bool arm64_psci_handle(struct zvisor_vcpu *vcpu)
{
	uint64_t *x = vcpu->arch->ctx.x;

	switch ((uint32_t)x[0]) {
	case PSCI_VERSION:
		x[0] = PSCI_VERSION_1_0;
		break;
	case PSCI_CPU_SUSPEND:
		x[0] = (uint64_t)cpu_suspend(vcpu, (uint32_t)x[1], x[2]);
		break;
	case PSCI_CPU_OFF:
		return false;
	case PSCI_CPU_ON: {
		int64_t res = PSCI_SUCCESS;

		if (!cpu_on(vcpu->vm, x[1], x[2], x[3], &res)) {
			return false;
		}
		x[0] = (uint64_t)res;
		break;
	}
	case PSCI_AFFINITY_INFO:
		x[0] = (uint64_t)affinity_info(vcpu->vm, x[1], (uint32_t)x[2]);
		break;
	case PSCI_SYSTEM_OFF:
		zvisor_vm_exit(vcpu->vm, ZVISOR_EXIT_STOP);
		break;
	case PSCI_SYSTEM_RESET:
		zvisor_vm_exit(vcpu->vm, ZVISOR_EXIT_RESET);
		break;
	case PSCI_FEATURES:
		x[0] = features(x[1]);
		break;
	default:
		x[0] = PSCI_NOT_SUPPORTED;
		break;
	}

	return true;
}

/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

/* Emulated MMIO dispatch */

#include "zvisor_priv.h"

bool zvisor_mmio_dispatch(struct zvisor_vcpu *vcpu, struct zvisor_mmio_access *access)
{
	const struct zvisor_vm *vm = vcpu->vm;

	for (unsigned int i = 0; i < vm->num_mmio_regions; i++) {
		const struct zvisor_mmio_region *r = &vm->mmio_regions[i];
		uint64_t offset;

		if (access->gpa < r->base) {
			return false;
		}
		if (access->width > r->size) {
			continue;
		}
		offset = access->gpa - r->base;
		if (offset > r->size - access->width) {
			continue;
		}
		r->access(r->dev_data, vcpu->id, offset, access->width, access->write,
			  &access->value);
		return true;
	}

	return false;
}

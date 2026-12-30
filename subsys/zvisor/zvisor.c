/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

/* Initialization, and discovery of the virtual machines */

#include <errno.h>
#include <inttypes.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/minmax.h>

#include "zvisor_priv.h"

LOG_MODULE_REGISTER(zvisor, CONFIG_ZVISOR_LOG_LEVEL);

enum zvisor_init_state {
	ZVISOR_INIT_UNINIT = 0,
	ZVISOR_INIT_IN_PROGRESS,
	ZVISOR_INIT_READY,
	ZVISOR_INIT_FAILED,
};

static atomic_t init_state = ATOMIC_INIT(ZVISOR_INIT_UNINIT);
static int init_err;
static uint32_t host_cpu_mask;

static int region_fits(uint64_t addr, size_t size, uint8_t bits)
{
	uint64_t limit = BIT64(bits);

	return size <= limit && addr <= limit - size ? 0 : -EINVAL;
}

/* The build checked that no two virtual CPUs have the same physical CPU */
static int cpus_assign(const struct zvisor_vm *vm, uint32_t *mask)
{
	uint8_t min_hpa_bits = 63U;

	for (unsigned int i = 0; i < vm->num_vcpus; i++) {
		struct zvisor_arch_caps caps;
		int cpu = zvisor_arch_cpu_get(vm->vcpus[i].pcpuid);
		int err;

		if (cpu < 0) {
			LOG_ERR("%s: CPU 0x%" PRIx64 " is not available", vm->name,
				vm->vcpus[i].pcpuid);
			return -EINVAL;
		}

		err = zvisor_arch_cpu_caps_get((unsigned int)cpu, &caps);
		if (err == 0 && (caps.features & ZVISOR_ARCH_CAPS_REQUIRED) !=
					ZVISOR_ARCH_CAPS_REQUIRED) {
			err = -ENOTSUP;
		}
		if (err != 0) {
			LOG_ERR("%s: CPU %d does not satisfy virtualization capabilities: %d",
				vm->name, cpu, err);
			return err;
		}

		min_hpa_bits = min(min_hpa_bits, caps.hpa_bits);
		vm->vcpus[i].cpu = cpu;
		*mask &= ~BIT(cpu);
	}

	for (unsigned int i = 0; i < vm->num_regions; i++) {
		const struct zvisor_region *r = &vm->regions[i];

		if (region_fits(r->hpa, r->size, min_hpa_bits) != 0) {
			LOG_ERR("%s: region HPA 0x%" PRIx64 " exceeds %u-bit physical width",
				vm->name, r->hpa, min_hpa_bits);
			return -EINVAL;
		}
	}

	return 0;
}

int zvisor_init(void)
{
	uint32_t mask;
	int err = 0;

	if (!atomic_cas(&init_state, ZVISOR_INIT_UNINIT, ZVISOR_INIT_IN_PROGRESS)) {
		switch (atomic_get(&init_state)) {
		case ZVISOR_INIT_READY:
			return -EALREADY;
		case ZVISOR_INIT_FAILED:
			return init_err;
		default:
			return -EINPROGRESS;
		}
	}

	mask = BIT_MASK(arch_num_cpus());

	/* Validate CPUs, capabilities and embedded images before touching HW */
	STRUCT_SECTION_FOREACH(zvisor_vm, vm) {
		err = cpus_assign(vm, &mask);
		if (err != 0) {
			goto fail;
		}
		if (vm->payload_start != NULL && vm->payload_end != NULL) {
			size_t size = (size_t)((uintptr_t)vm->payload_end -
					       (uintptr_t)vm->payload_start);

			if (size == 0U) {
				err = -EINVAL;
				goto fail;
			}
			if (size > vm->boot_size) {
				err = -EFBIG;
				goto fail;
			}
		}
	}

	STRUCT_SECTION_FOREACH(zvisor_vm, vm) {
		err = zvisor_vm_init(vm);
		if (err != 0) {
			goto fail;
		}
	}

	zvisor_arch_passthrough_init();
	host_cpu_mask = mask;
	(void)atomic_set(&init_state, ZVISOR_INIT_READY);

	return 0;

fail:
	init_err = err;
	(void)atomic_set(&init_state, ZVISOR_INIT_FAILED);

	return err;
}

uint32_t zvisor_host_cpu_mask_get(void)
{
	if (atomic_get(&init_state) != ZVISOR_INIT_READY) {
		return 0U;
	}

	return host_cpu_mask;
}

const struct zvisor_vm *zvisor_vm_get_by_id(uint32_t id)
{
	if (atomic_get(&init_state) != ZVISOR_INIT_READY) {
		return NULL;
	}

	STRUCT_SECTION_FOREACH(zvisor_vm, vm) {
		if (vm->id == id) {
			return vm;
		}
	}

	return NULL;
}

int zvisor_vm_foreach(zvisor_vm_foreach_cb_t cb, void *user_data)
{
	atomic_val_t state = atomic_get(&init_state);
	int ret = 0;

	if (state == ZVISOR_INIT_FAILED) {
		return init_err;
	}
	if (state != ZVISOR_INIT_READY) {
		return -EINPROGRESS;
	}

	STRUCT_SECTION_FOREACH(zvisor_vm, vm) {
		ret = cb(vm, user_data);
		if (ret != 0) {
			break;
		}
	}

	return ret;
}

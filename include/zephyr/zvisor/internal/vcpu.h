/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief ZVisor internal virtual CPU interface
 */

#ifndef ZEPHYR_INCLUDE_ZVISOR_INTERNAL_VCPU_H_
#define ZEPHYR_INCLUDE_ZVISOR_INTERNAL_VCPU_H_

#include <stdint.h>

#include <zephyr/kernel.h>
#include <zephyr/zvisor/internal/arch.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @cond INTERNAL_HIDDEN */

struct zvisor_vm;

enum zvisor_vcpu_state {
	ZVISOR_VCPU_OFFLINE,
	ZVISOR_VCPU_STARTING,	/* powered on, the thread has not run yet */
	ZVISOR_VCPU_RUNNING,
};

struct zvisor_vcpu {
	const struct zvisor_vm *vm;
	uint32_t id;			/* index in the VM */
	uint32_t cpu;			/* logical number of the physical CPU */
	uint32_t vcpuid;		/* reg of the CPU in the guest devicetree */
	uint64_t pcpuid;		/* reg of the CPU in the host devicetree */
	enum zvisor_vcpu_state state;	/* protected by the lock of the VM */
	uint64_t entry;
	uint64_t arg;
	struct k_sem start;
	struct k_thread thread;
	struct zvisor_vcpu_arch *arch;
};

/* Find a vCPU by its guest number, or get NULL */
struct zvisor_vcpu *zvisor_vcpu_get_by_id(const struct zvisor_vm *vm, uint64_t vcpuid);

/*
 * Start an offline vCPU from a running guest.
 *
 * @retval 0 The vCPU transitioned from OFFLINE to STARTING and was signaled
 * @retval -EALREADY The vCPU is already RUNNING
 * @retval -EBUSY The vCPU is already STARTING
 * @retval -ECANCELED The VM is stopping
 */
int zvisor_vcpu_power_on(struct zvisor_vcpu *vcpu, uint64_t entry, uint64_t arg);

/* Get the current state of a vCPU */
enum zvisor_vcpu_state zvisor_vcpu_state_get(const struct zvisor_vcpu *vcpu);

/** @endcond */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_ZVISOR_INTERNAL_VCPU_H_ */

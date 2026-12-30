/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief ZVisor internal architecture interface
 */

#ifndef ZEPHYR_INCLUDE_ZVISOR_INTERNAL_ARCH_H_
#define ZEPHYR_INCLUDE_ZVISOR_INTERNAL_ARCH_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * Architecture backends define opaque struct zvisor_vm_arch and struct
 * zvisor_vcpu_arch privately, instantiate the devicetree VM tables (including
 * zvisor_vms.inc with build-time validation macros), provide the guest timer
 * and power management interface, and bind emulated MMIO regions into each
 * VM's static table.
 */

#ifdef __cplusplus
extern "C" {
#endif

/** @cond INTERNAL_HIDDEN */

struct zvisor_vcpu;
struct zvisor_vcpu_arch;
struct zvisor_vm;
struct zvisor_vm_arch;

#define ZVISOR_ARCH_CAP_MMU		BIT(0)	/* 2nd-stage address translation */
#define ZVISOR_ARCH_CAP_TIMER		BIT(1)	/* hardware virtual timer */
#define ZVISOR_ARCH_CAP_IRQ		BIT(2)	/* hardware virtual interrupt interface */
#define ZVISOR_ARCH_CAP_SMP_POWER	BIT(3)	/* guest SMP and power control */

#define ZVISOR_ARCH_CAPS_REQUIRED                                                                  \
	(ZVISOR_ARCH_CAP_MMU | ZVISOR_ARCH_CAP_TIMER | ZVISOR_ARCH_CAP_IRQ |                       \
	 ZVISOR_ARCH_CAP_SMP_POWER)

/* Runtime-probed virtualization capabilities of a physical CPU */
struct zvisor_arch_caps {
	uint32_t features;	/* Verified ZVISOR_ARCH_CAP_* bitmask */
	uint8_t hpa_bits;	/* Supported host physical address width (< 64) */
};

/* Get the logical number of a CPU from its reg in the devicetree, or -1 */
int zvisor_arch_cpu_get(uint64_t pcpuid);

/* Query virtualization capabilities probed on a physical CPU */
int zvisor_arch_cpu_caps_get(unsigned int cpu, struct zvisor_arch_caps *caps);

/* Build the guest address space, which does not change afterwards */
int zvisor_arch_vm_init(const struct zvisor_vm *vm);

/* Take the interrupt state back from a VM that does not run */
void zvisor_arch_vm_reset(const struct zvisor_vm *vm);

/* Prepare the physical CPU of a vCPU, from the vCPU thread */
void zvisor_arch_vcpu_init(struct zvisor_vcpu *vcpu);

/* Run a vCPU from its entry point until it powers off or its VM stops */
void zvisor_arch_vcpu_run(struct zvisor_vcpu *vcpu);

/* Force a vCPU out of the guest */
void zvisor_arch_vcpu_kick(struct zvisor_vcpu *vcpu);

/* Connect the interrupts of the assigned devices */
void zvisor_arch_passthrough_init(void);

/* Interrupt of an assigned device; the argument is a struct zvisor_passthrough */
void zvisor_arch_passthrough_isr(const void *arg);

/** @endcond */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_ZVISOR_INTERNAL_ARCH_H_ */

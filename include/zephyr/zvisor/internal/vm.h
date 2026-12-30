/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief ZVisor internal virtual machine types and helpers
 */

#ifndef ZEPHYR_INCLUDE_ZVISOR_INTERNAL_VM_H_
#define ZEPHYR_INCLUDE_ZVISOR_INTERNAL_VM_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/zvisor/internal/arch.h>
#include <zephyr/zvisor/internal/mmio.h>
#include <zephyr/zvisor/internal/vcpu.h>
#include <zephyr/zvisor/zvisor.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @cond INTERNAL_HIDDEN */

/* Why a VM stops running. The highest pending value wins. */
enum zvisor_exit_reason {
	ZVISOR_EXIT_NONE = 0,
	ZVISOR_EXIT_RESET,
	ZVISOR_EXIT_STOP,
	ZVISOR_EXIT_FAULT,
};

enum zvisor_region_type {
	ZVISOR_REGION_RAM,
	ZVISOR_REGION_RAM_SHARED,
	ZVISOR_REGION_MMIO_PASSTHROUGH,
};

/* Part of the guest physical address space backed by host physical addresses */
struct zvisor_region {
	enum zvisor_region_type type;
	uint64_t gpa;
	uint64_t hpa;
	size_t size;
};

/* Interrupt of an assigned device */
struct zvisor_passthrough {
	const struct zvisor_vm *vm;
	uint16_t host_irq;
	uint16_t guest_irq;
};

struct zvisor_vm_data {
	atomic_t busy;			/* serializes host lifecycle calls (-EBUSY) */
	atomic_t exit_reason;		/* enum zvisor_exit_reason; non-zero stops vCPUs */
	struct k_spinlock lock;		/* protects state, event publication, fault and vCPUs */
	struct k_event state_event;
	enum zvisor_vm_state state;
	uint32_t num_online;		/* vCPUs that are not offline */
	struct zvisor_vm_fault fault;
	struct zvisor_image image;
	bool image_set;
	bool preloaded_pending;
	struct zvisor_vm_arch *arch;
};

/* Virtual machine, from the devicetree */
struct zvisor_vm {
	uint32_t id;
	const char *name;
	struct zvisor_vcpu *vcpus;
	struct zvisor_vcpu *boot_vcpu;
	const struct zvisor_region *regions;
	const struct zvisor_mmio_region *mmio_regions;
	const struct zvisor_passthrough *passthroughs;
	uint64_t boot_gpa;
	size_t boot_size;
	uint32_t num_vcpus;
	uint16_t num_regions;
	uint16_t num_mmio_regions;
	uint16_t num_passthroughs;
	const uint8_t *payload_start;
	const uint8_t *payload_end;
	k_thread_stack_t (*stacks)[K_KERNEL_STACK_LEN(CONFIG_ZVISOR_VCPU_STACK_SIZE)];
	struct zvisor_vm_data *data;
};

/* Make all vCPUs leave the guest. The last one completes the transition. */
void zvisor_vm_exit(const struct zvisor_vm *vm, enum zvisor_exit_reason reason);

/* Record a fault of the current vCPU, and make the VM exit */
void zvisor_vm_fault_report(struct zvisor_vcpu *vcpu, const struct zvisor_vm_fault *fault);

/** @endcond */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_ZVISOR_INTERNAL_VM_H_ */

/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SUBSYS_ZVISOR_ZVISOR_PRIV_H_
#define ZEPHYR_SUBSYS_ZVISOR_ZVISOR_PRIV_H_

#include <zephyr/zvisor/internal/vm.h>

/* Prepare a VM of the devicetree */
int zvisor_vm_init(const struct zvisor_vm *vm);

/* Complete the exit of a VM after its last vCPU goes offline (called unlocked) */
void zvisor_vm_exit_finish(const struct zvisor_vm *vm);

/* Load the image and clear the rest of the private RAM */
int zvisor_payload_load(const struct zvisor_vm *vm);

/* Create or terminate the vCPU threads of a VM that does not run */
int zvisor_vcpus_create(const struct zvisor_vm *vm);
void zvisor_vcpus_destroy(const struct zvisor_vm *vm);

#endif /* ZEPHYR_SUBSYS_ZVISOR_ZVISOR_PRIV_H_ */

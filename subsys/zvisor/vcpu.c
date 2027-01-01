/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

/* Virtual CPUs, each one a host thread pinned to its physical CPU */

#include <errno.h>
#include <stdio.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>

#include "zvisor_priv.h"

#define VCPU_PRIORITY                                                                              \
	K_PRIO_PREEMPT(MIN(CONFIG_ZVISOR_VCPU_THREAD_PRIORITY, CONFIG_NUM_PREEMPT_PRIORITIES - 1))

struct zvisor_vcpu *zvisor_vcpu_get_by_id(const struct zvisor_vm *vm, uint64_t vcpuid)
{
	for (unsigned int i = 0; i < vm->num_vcpus; i++) {
		if (vm->vcpus[i].vcpuid == vcpuid) {
			return &vm->vcpus[i];
		}
	}

	return NULL;
}

int zvisor_vcpu_power_on(struct zvisor_vcpu *vcpu, uint64_t entry, uint64_t arg)
{
	struct zvisor_vm_data *data = vcpu->vm->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	int err;

	if (atomic_get(&data->exit_reason) != ZVISOR_EXIT_NONE) {
		err = -ECANCELED;
	} else if (vcpu->state == ZVISOR_VCPU_RUNNING) {
		err = -EALREADY;
	} else if (vcpu->state == ZVISOR_VCPU_STARTING) {
		err = -EBUSY;
	} else {
		vcpu->state = ZVISOR_VCPU_STARTING;
		vcpu->entry = entry;
		vcpu->arg = arg;
		data->num_online++;
		err = 0;
	}

	k_spin_unlock(&data->lock, key);

	if (err == 0) {
		k_sem_give(&vcpu->start);
	}

	return err;
}

enum zvisor_vcpu_state zvisor_vcpu_state_get(const struct zvisor_vcpu *vcpu)
{
	struct zvisor_vm_data *data = vcpu->vm->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	enum zvisor_vcpu_state state = vcpu->state;

	k_spin_unlock(&data->lock, key);

	return state;
}

static void vcpu_online(struct zvisor_vcpu *vcpu)
{
	struct zvisor_vm_data *data = vcpu->vm->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	vcpu->state = ZVISOR_VCPU_RUNNING;
	k_spin_unlock(&data->lock, key);
}

static void vcpu_offline(struct zvisor_vcpu *vcpu)
{
	struct zvisor_vm_data *data = vcpu->vm->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	bool last;

	vcpu->state = ZVISOR_VCPU_OFFLINE;
	data->num_online--;
	last = data->num_online == 0U;
	k_spin_unlock(&data->lock, key);

	if (last) {
		zvisor_vm_exit_finish(vcpu->vm);
	}
}

static void vcpu_thread(void *p1, void *p2, void *p3)
{
	struct zvisor_vcpu *vcpu = p1;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	zvisor_arch_vcpu_init(vcpu);

	while (true) {
		/* Private semaphore is never reset; destruction aborts this thread */
		(void)k_sem_take(&vcpu->start, K_FOREVER);
		vcpu_online(vcpu);
		zvisor_arch_vcpu_run(vcpu);
		vcpu_offline(vcpu);
	}
}

int zvisor_vcpus_create(const struct zvisor_vm *vm)
{
	for (unsigned int i = 0; i < vm->num_vcpus; i++) {
		struct zvisor_vcpu *vcpu = &vm->vcpus[i];
		char name[sizeof("vm4294967295 cpu4294967295")];
		int err;

		vcpu->state = ZVISOR_VCPU_OFFLINE;
		(void)k_sem_init(&vcpu->start, 0, 1);
		(void)k_thread_create(&vcpu->thread, vm->stacks[i], CONFIG_ZVISOR_VCPU_STACK_SIZE,
				      vcpu_thread, vcpu, NULL, NULL, VCPU_PRIORITY, 0, K_FOREVER);
		(void)snprintf(name, sizeof(name), "%s cpu%u", vm->name, i);
		(void)k_thread_name_set(&vcpu->thread, name);
		err = k_thread_cpu_pin(&vcpu->thread, vcpu->cpu);
		if (err != 0) {
			for (unsigned int j = 0; j <= i; j++) {
				k_thread_abort(&vm->vcpus[j].thread);
			}
			return err;
		}
		k_thread_start(&vcpu->thread);
	}

	return 0;
}

void zvisor_vcpus_destroy(const struct zvisor_vm *vm)
{
	for (unsigned int i = 0; i < vm->num_vcpus; i++) {
		k_thread_abort(&vm->vcpus[i].thread);
		vm->vcpus[i].state = ZVISOR_VCPU_OFFLINE;
	}
}

/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

/* Virtual machine lifecycle */

#include <errno.h>
#include <inttypes.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>

#include "zvisor_priv.h"

LOG_MODULE_DECLARE(zvisor, CONFIG_ZVISOR_LOG_LEVEL);

enum zvisor_vm_state zvisor_vm_state_get(const struct zvisor_vm *vm)
{
	k_spinlock_key_t key = k_spin_lock(&vm->data->lock);
	enum zvisor_vm_state state = vm->data->state;

	k_spin_unlock(&vm->data->lock, key);

	return state;
}

void zvisor_vm_info_get(const struct zvisor_vm *vm, struct zvisor_vm_info *info)
{
	*info = (struct zvisor_vm_info){
		.id = vm->id,
		.vcpu_count = vm->num_vcpus,
		.name = vm->name,
	};
}

static void state_set_locked(const struct zvisor_vm *vm, enum zvisor_vm_state state)
{
	vm->data->state = state;
	(void)k_event_set(&vm->data->state_event, BIT(state));
}

static void fault_reload_locked(const struct zvisor_vm *vm)
{
	vm->data->fault = (struct zvisor_vm_fault){.reason = ZVISOR_FAULT_RELOAD};
	(void)atomic_set(&vm->data->exit_reason, ZVISOR_EXIT_FAULT);
	state_set_locked(vm, ZVISOR_VM_STATE_FAULTED);
}

static void boot_register_locked(const struct zvisor_vm *vm)
{
	struct zvisor_vcpu *vcpu = vm->boot_vcpu;

	(void)atomic_set(&vm->data->exit_reason, ZVISOR_EXIT_NONE);
	vm->data->preloaded_pending = false;
	vcpu->state = ZVISOR_VCPU_STARTING;
	vcpu->entry = vm->boot_gpa;
	vcpu->arg = 0U;
	vm->data->num_online = 1U;
	state_set_locked(vm, ZVISOR_VM_STATE_RUNNING);
}

static int vm_acquire(const struct zvisor_vm *vm)
{
	return atomic_cas(&vm->data->busy, 0, 1) ? 0 : -EBUSY;
}

static void kick_all(const struct zvisor_vm *vm)
{
	for (unsigned int i = 0; i < vm->num_vcpus; i++) {
		zvisor_arch_vcpu_kick(&vm->vcpus[i]);
	}
}

void zvisor_vm_exit(const struct zvisor_vm *vm, enum zvisor_exit_reason reason)
{
	struct zvisor_vm_data *data = vm->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	atomic_val_t old = atomic_get(&data->exit_reason);
	bool kick = old == ZVISOR_EXIT_NONE || reason == ZVISOR_EXIT_STOP;

	if ((atomic_val_t)reason > old) {
		(void)atomic_set(&data->exit_reason, (atomic_val_t)reason);
	}
	k_spin_unlock(&data->lock, key);

	if (kick) {
		kick_all(vm);
	}
}

void zvisor_vm_fault_report(struct zvisor_vcpu *vcpu, const struct zvisor_vm_fault *fault)
{
	const struct zvisor_vm *vm = vcpu->vm;
	struct zvisor_vm_data *data = vm->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	atomic_val_t old = atomic_get(&data->exit_reason);
	bool record = old != ZVISOR_EXIT_FAULT;
	bool kick = old == ZVISOR_EXIT_NONE;

	/* Keep the first fault of this run */
	if (record) {
		data->fault = *fault;
		data->fault.vcpu = vcpu->vcpuid;
		data->fault.pcpu = vcpu->pcpuid;
		(void)atomic_set(&data->exit_reason, ZVISOR_EXIT_FAULT);
	}
	k_spin_unlock(&data->lock, key);

	if (record) {
		LOG_ERR("%s: CPU %#x: fault %d at 0x%" PRIx64 " addr 0x%" PRIx64, vm->name,
			vcpu->vcpuid, fault->reason, fault->pc, fault->addr);
	}
	if (kick) {
		kick_all(vm);
	}
}

void zvisor_vm_exit_finish(const struct zvisor_vm *vm)
{
	struct zvisor_vm_data *data = vm->data;
	bool reload_failed = false;
	bool restart = false;
	int reload_err = 0;
	k_spinlock_key_t key;
	atomic_val_t reason;

	zvisor_arch_vm_reset(vm);

	if (atomic_get(&data->exit_reason) == ZVISOR_EXIT_RESET) {
		reload_err = zvisor_payload_load(vm);
	}

	key = k_spin_lock(&data->lock);
	reason = atomic_get(&data->exit_reason);
	if (reason == ZVISOR_EXIT_RESET) {
		if (reload_err == 0) {
			boot_register_locked(vm);
			restart = true;
		} else {
			fault_reload_locked(vm);
			reload_failed = true;
		}
	} else if (reason == ZVISOR_EXIT_FAULT) {
		state_set_locked(vm, ZVISOR_VM_STATE_FAULTED);
	} else {
		state_set_locked(vm, ZVISOR_VM_STATE_STOPPED);
	}
	k_spin_unlock(&data->lock, key);

	if (restart) {
		k_sem_give(&vm->boot_vcpu->start);
	} else if (reload_failed) {
		LOG_ERR("%s: cannot load the image again: %d", vm->name, reload_err);
	}
}

/* Wait for a running VM to stop, with busy held */
static int stop_busy(const struct zvisor_vm *vm)
{
	if (zvisor_vm_state_get(vm) != ZVISOR_VM_STATE_RUNNING) {
		return 0;
	}

	zvisor_vm_exit(vm, ZVISOR_EXIT_STOP);
	if (k_event_wait(&vm->data->state_event,
			 BIT(ZVISOR_VM_STATE_STOPPED) | BIT(ZVISOR_VM_STATE_FAULTED), false,
			 K_MSEC(CONFIG_ZVISOR_VCPU_STOP_TIMEOUT_MS)) == 0U &&
	    zvisor_vm_state_get(vm) == ZVISOR_VM_STATE_RUNNING) {
		return -ETIMEDOUT;
	}

	return 0;
}

int zvisor_vm_image_set(const struct zvisor_vm *vm, const struct zvisor_image *image)
{
	k_spinlock_key_t key;
	int err;

	if (image == NULL || image->size == 0U || (image->read == NULL && !image->preloaded)) {
		return -EINVAL;
	}
	if (image->size > vm->boot_size) {
		return -EFBIG;
	}

	err = vm_acquire(vm);
	if (err != 0) {
		return err;
	}

	key = k_spin_lock(&vm->data->lock);
	if (vm->data->state == ZVISOR_VM_STATE_RUNNING) {
		err = -EBUSY;
	} else {
		vm->data->image = *image;
		vm->data->image_set = true;
		vm->data->preloaded_pending = image->preloaded;
		if (vm->data->state == ZVISOR_VM_STATE_READY) {
			state_set_locked(vm, ZVISOR_VM_STATE_STOPPED);
		}
	}
	k_spin_unlock(&vm->data->lock, key);

	(void)atomic_clear(&vm->data->busy);

	return err;
}

int zvisor_vm_create(const struct zvisor_vm *vm)
{
	k_spinlock_key_t key;
	int err = vm_acquire(vm);

	if (err != 0) {
		return err;
	}

	if (zvisor_vm_state_get(vm) != ZVISOR_VM_STATE_DEFINED) {
		err = -EALREADY;
		goto out;
	}

	err = zvisor_payload_load(vm);
	if (err == 0) {
		err = zvisor_vcpus_create(vm);
	}
	if (err == 0) {
		key = k_spin_lock(&vm->data->lock);
		state_set_locked(vm, ZVISOR_VM_STATE_READY);
		k_spin_unlock(&vm->data->lock, key);
	}

out:
	(void)atomic_clear(&vm->data->busy);

	return err;
}

int zvisor_vm_start(const struct zvisor_vm *vm)
{
	k_spinlock_key_t key;
	int err = vm_acquire(vm);

	if (err != 0) {
		return err;
	}

	switch (zvisor_vm_state_get(vm)) {
	case ZVISOR_VM_STATE_DEFINED:
		err = -EPERM;
		break;
	case ZVISOR_VM_STATE_RUNNING:
		err = -EALREADY;
		break;
	case ZVISOR_VM_STATE_FAULTED:
		err = -EIO;
		break;
	case ZVISOR_VM_STATE_STOPPED:
		err = zvisor_payload_load(vm);
		break;
	default:
		break;
	}

	if (err == 0) {
		key = k_spin_lock(&vm->data->lock);
		boot_register_locked(vm);
		k_spin_unlock(&vm->data->lock, key);
		k_sem_give(&vm->boot_vcpu->start);
	}

	(void)atomic_clear(&vm->data->busy);

	return err;
}

int zvisor_vm_stop(const struct zvisor_vm *vm)
{
	int err = vm_acquire(vm);

	if (err != 0) {
		return err;
	}

	err = stop_busy(vm);
	if (zvisor_vm_state_get(vm) == ZVISOR_VM_STATE_FAULTED) {
		err = -EIO;
	}

	(void)atomic_clear(&vm->data->busy);

	return err;
}

int zvisor_vm_reset(const struct zvisor_vm *vm)
{
	k_spinlock_key_t key;
	int err = vm_acquire(vm);

	if (err != 0) {
		return err;
	}

	if (zvisor_vm_state_get(vm) == ZVISOR_VM_STATE_DEFINED) {
		err = -EPERM;
		goto out;
	}

	err = stop_busy(vm);
	if (err == 0) {
		err = zvisor_payload_load(vm);
		key = k_spin_lock(&vm->data->lock);
		state_set_locked(vm,
				 err == 0 ? ZVISOR_VM_STATE_READY : ZVISOR_VM_STATE_STOPPED);
		k_spin_unlock(&vm->data->lock, key);
	}

out:
	(void)atomic_clear(&vm->data->busy);

	return err;
}

int zvisor_vm_destroy(const struct zvisor_vm *vm)
{
	k_spinlock_key_t key;
	int err = vm_acquire(vm);

	if (err != 0) {
		return err;
	}

	err = stop_busy(vm);
	if (err == 0 && zvisor_vm_state_get(vm) != ZVISOR_VM_STATE_DEFINED) {
		zvisor_vcpus_destroy(vm);
		key = k_spin_lock(&vm->data->lock);
		state_set_locked(vm, ZVISOR_VM_STATE_DEFINED);
		k_spin_unlock(&vm->data->lock, key);
	}

	(void)atomic_clear(&vm->data->busy);

	return err;
}

static int fault_check(const struct zvisor_vm *vm, struct zvisor_vm_fault *fault)
{
	struct zvisor_vm_data *data = vm->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	enum zvisor_vm_state state = data->state;
	int err = -EAGAIN;

	if (state == ZVISOR_VM_STATE_FAULTED) {
		if (fault != NULL) {
			*fault = data->fault;
		}
		err = 0;
	} else if (state == ZVISOR_VM_STATE_DEFINED) {
		err = -ECANCELED;
	}

	k_spin_unlock(&data->lock, key);

	return err;
}

int zvisor_vm_fault_wait(const struct zvisor_vm *vm, struct zvisor_vm_fault *fault,
			 k_timeout_t timeout)
{
	k_timepoint_t end = sys_timepoint_calc(timeout);

	while (true) {
		int err = fault_check(vm, fault);

		if (err != -EAGAIN || K_TIMEOUT_EQ(timeout, K_NO_WAIT)) {
			return err;
		}

		if (k_event_wait(&vm->data->state_event,
				 BIT(ZVISOR_VM_STATE_FAULTED) | BIT(ZVISOR_VM_STATE_DEFINED),
				 false, sys_timepoint_timeout(end)) == 0U) {
			return fault_check(vm, fault);
		}
	}
}

int zvisor_vm_init(const struct zvisor_vm *vm)
{
	int err;

	k_event_init(&vm->data->state_event);
	(void)k_event_set(&vm->data->state_event, BIT(ZVISOR_VM_STATE_DEFINED));

	err = zvisor_arch_vm_init(vm);
	if (err == 0) {
		zvisor_arch_vm_reset(vm);
	}

	return err;
}

/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/printk.h>
#include <zephyr/zvisor/zvisor.h>

/* Memory shared with each guest, which counts the seconds there */
static mm_reg_t host_shm[2];

/* Memory shared between both guests and the host */
static atomic_t *vm_shm;

static int create_and_start(const struct zvisor_vm *vm, void *user_data)
{
	int err = zvisor_vm_create(vm);

	ARG_UNUSED(user_data);

	return err != 0 ? err : zvisor_vm_start(vm);
}

static int show(const struct zvisor_vm *vm, void *user_data)
{
	static const char *const states[] = {
		[ZVISOR_VM_STATE_DEFINED] = "defined", [ZVISOR_VM_STATE_READY] = "ready",
		[ZVISOR_VM_STATE_RUNNING] = "running", [ZVISOR_VM_STATE_STOPPED] = "stopped",
		[ZVISOR_VM_STATE_FAULTED] = "faulted",
	};
	enum zvisor_vm_state state = zvisor_vm_state_get(vm);
	struct zvisor_vm_info info;

	ARG_UNUSED(user_data);

	zvisor_vm_info_get(vm, &info);
	printk("  %s is %s", info.name, states[state]);
	if (state == ZVISOR_VM_STATE_RUNNING) {
		printk(", up %u s", sys_read32(host_shm[info.id]));
	}
	printk("\n");

	return 0;
}

static int step(const char *action, int err)
{
	if (err != 0) {
		printk("%s: error %d\n", action, err);
		return err;
	}

	k_msleep(1500);
	printk("%s:\n", action);
	err = zvisor_vm_foreach(show, NULL);
	if (err == 0) {
		printk("  shared counter: %u\n", (uint32_t)atomic_get(vm_shm));
	}

	return err;
}

int main(void)
{
	const struct zvisor_vm *vm0;
	mm_reg_t shared;
	int err;

	err = zvisor_init();
	if (err != 0) {
		printk("zvisor_init failed: %d\n", err);
		return err;
	}

	vm0 = zvisor_vm_get_by_id(0);
	device_map(&host_shm[0], DT_REG_ADDR(DT_NODELABEL(vm0_host_mem)), KB(4), K_MEM_CACHE_WB);
	device_map(&host_shm[1], DT_REG_ADDR(DT_NODELABEL(vm1_host_mem)), KB(4), K_MEM_CACHE_WB);
	device_map(&shared, DT_REG_ADDR(DT_NODELABEL(shared_mem)), KB(4), K_MEM_CACHE_WB);
	vm_shm = (atomic_t *)shared;
	atomic_clear(vm_shm);

	if (step("Create and start both", zvisor_vm_foreach(create_and_start, NULL)) == 0 &&
	    step("Stop vm0", zvisor_vm_stop(vm0)) == 0 &&
	    step("Reset vm0", zvisor_vm_reset(vm0)) == 0 &&
	    step("Start vm0", zvisor_vm_start(vm0)) == 0) {
		(void)step("Destroy vm0", zvisor_vm_destroy(vm0));
	}

	return 0;
}

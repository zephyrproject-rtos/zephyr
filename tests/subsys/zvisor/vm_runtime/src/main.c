/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Two virtual machines run a small Zephyr guest: VM 0 with two CPUs and VM 1
 * with one. The guests count ticks and run commands received through a mailbox.
 */

#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/zvisor/zvisor.h>
#include <zephyr/ztest.h>

#include "mailbox.h"

extern const uint8_t zvisor_vm1_payload_start[];
extern const uint8_t zvisor_vm1_payload_end[];

#define TIMEOUT		K_SECONDS(5)
#define TIMEOUT_US	(5 * USEC_PER_SEC)

#if DT_NODE_EXISTS(DT_NODELABEL(a55_cpu2))
#define FAULT_PCPU	DT_REG_ADDR(DT_NODELABEL(a55_cpu2))
#define ASSIGNED_CPUS	(BIT(1) | BIT(2) | BIT(4))
#else
#define FAULT_PCPU	2U
#define ASSIGNED_CPUS	(BIT(1) | BIT(2) | BIT(3))
#endif

#define MAILBOX_HPA(node)                                                                          \
	(DT_REG_ADDR_BY_IDX(node, UTIL_DEC(DT_NUM_REGS(node))) +                                   \
	 DT_REG_SIZE_BY_IDX(node, UTIL_DEC(DT_NUM_REGS(node))) - KB(4))

struct test_vm {
	const struct zvisor_vm *vm;
	uintptr_t mailbox_hpa;
	unsigned int num_cpus;
	struct guest_mailbox *mailbox;
};

static struct test_vm vm0 = {
	.mailbox_hpa = MAILBOX_HPA(DT_NODELABEL(vm0_mem)),
	.num_cpus = 2,
};

static struct test_vm vm1 = {
	.mailbox_hpa = MAILBOX_HPA(DT_NODELABEL(vm1_mem)),
	.num_cpus = 1,
};

static void create(struct test_vm *vm)
{
	zassert_ok(zvisor_vm_create(vm->vm));
	zassert_equal(zvisor_vm_state_get(vm->vm), ZVISOR_VM_STATE_READY);
}

/* The guest timer and scheduler work on every virtual CPU */
static void check_ticking(struct test_vm *vm)
{
	for (unsigned int i = 0; i < vm->num_cpus; i++) {
		atomic_val_t seen = atomic_get(&vm->mailbox->ticks[i]);

		zassert_true(WAIT_FOR(atomic_get(&vm->mailbox->ticks[i]) > seen + 5, TIMEOUT_US,
				      k_msleep(1)),
			     "CPU %u is stuck", i);
	}
	zassert_equal(zvisor_vm_state_get(vm->vm), ZVISOR_VM_STATE_RUNNING);
}

static void send(struct test_vm *vm, enum guest_command command)
{
	atomic_clear(&vm->mailbox->result);
	atomic_set(&vm->mailbox->command, command);
}

static void check_command(struct test_vm *vm, enum guest_command command)
{
	send(vm, command);
	zassert_true(WAIT_FOR(atomic_get(&vm->mailbox->result) != 0, TIMEOUT_US, k_msleep(1)));
	zassert_equal(atomic_get(&vm->mailbox->result), RESULT_PASS);
}

static void check_stopped(struct test_vm *vm)
{
	zassert_true(WAIT_FOR(zvisor_vm_state_get(vm->vm) == ZVISOR_VM_STATE_STOPPED, TIMEOUT_US,
			      k_msleep(1)));
}

ZTEST(zvisor, test_lifecycle)
{
	/* Stopped, which does not affect the other VM */
	zassert_ok(zvisor_vm_stop(vm0.vm));
	zassert_equal(zvisor_vm_state_get(vm0.vm), ZVISOR_VM_STATE_STOPPED);
	check_ticking(&vm1);
	atomic_set(&vm0.mailbox->ticks[0], INT32_MAX / 2);
	zassert_ok(zvisor_vm_start(vm0.vm));
	zassert_true(atomic_get(&vm0.mailbox->ticks[0]) < INT32_MAX / 2);
	check_ticking(&vm0);

	/* Ready */
	zassert_ok(zvisor_vm_reset(vm0.vm));
	zassert_equal(zvisor_vm_state_get(vm0.vm), ZVISOR_VM_STATE_READY);
	k_msleep(20);
	zassert_equal(atomic_get(&vm0.mailbox->ticks[0]), 0);
	zassert_ok(zvisor_vm_start(vm0.vm));
	check_ticking(&vm0);

	/* Defined */
	zassert_ok(zvisor_vm_destroy(vm0.vm));
	zassert_equal(zvisor_vm_state_get(vm0.vm), ZVISOR_VM_STATE_DEFINED);
	zassert_equal(zvisor_vm_fault_wait(vm0.vm, NULL, TIMEOUT), -ECANCELED);
	create(&vm0);
	zassert_ok(zvisor_vm_start(vm0.vm));
	check_ticking(&vm0);
}

ZTEST(zvisor, test_fault_recovery)
{
	struct zvisor_vm_fault fault = {.reason = ZVISOR_FAULT_RELOAD};

	zassert_equal(zvisor_vm_fault_wait(vm0.vm, &fault, K_NO_WAIT), -EAGAIN);
	zassert_equal(fault.reason, ZVISOR_FAULT_RELOAD);
	send(&vm0, CMD_FAULT);
	zassert_ok(zvisor_vm_fault_wait(vm0.vm, &fault, TIMEOUT));
	check_ticking(&vm1);

	zassert_equal(zvisor_vm_state_get(vm0.vm), ZVISOR_VM_STATE_FAULTED);
	zassert_equal(fault.reason, ZVISOR_FAULT_ADDRESS);
	zassert_equal(fault.addr, UNMAPPED_ADDR);
	zassert_equal(fault.vcpu, 1);
	zassert_equal(fault.pcpu, FAULT_PCPU);
	zassert_not_equal(fault.pc, 0U);

	zassert_equal(zvisor_vm_start(vm0.vm), -EIO);
	zassert_ok(zvisor_vm_reset(vm0.vm));
	zassert_ok(zvisor_vm_start(vm0.vm));
	check_ticking(&vm0);
}

ZTEST(zvisor, test_guest_power_control)
{
	/* Guest PSCI_SYSTEM_RESET reloads the image without disturbing vm1 */
	atomic_set(&vm0.mailbox->ticks[0], INT32_MAX / 2);
	send(&vm0, CMD_RESET);
	zassert_true(WAIT_FOR(atomic_get(&vm0.mailbox->ticks[0]) < INT32_MAX / 2, TIMEOUT_US,
			      k_msleep(1)));
	check_ticking(&vm0);
	check_ticking(&vm1);

	/* Host can stop a guest spinning with interrupts masked */
	check_command(&vm0, CMD_SPIN);
	zassert_ok(zvisor_vm_stop(vm0.vm));
	zassert_ok(zvisor_vm_start(vm0.vm));
	check_ticking(&vm0);

	/* Guest PSCI_SYSTEM_OFF from a secondary vCPU stops only that VM */
	send(&vm0, CMD_OFF);
	check_stopped(&vm0);
	check_ticking(&vm1);
}

ZTEST(zvisor, test_cpu_off_on)
{
	send(&vm0, CMD_HOTPLUG);
	check_stopped(&vm0);
}

ZTEST(zvisor, test_cpu_suspend)
{
	/* On the VM where no other CPU sends interrupts, which would end the suspend call */
	check_command(&vm1, CMD_SUSPEND);
	check_ticking(&vm1);
}

static void use_fp(void *corrupted, void *p2, void *p3)
{
	double value = 1.0;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	for (unsigned int i = 1; i <= 50; i++) {
		value += 1.0;
		k_msleep(1);
		if (value != 1.0 + i) {
			*(bool *)corrupted = true;
		}
	}
}

ZTEST(zvisor, test_fp_registers)
{
	static K_THREAD_STACK_DEFINE(stack, 4096);
	static struct k_thread thread;
	bool corrupted = false;

	/* Share the physical CPU of the guest with a host thread that uses FP */
	k_thread_create(&thread, stack, K_THREAD_STACK_SIZEOF(stack), use_fp, &corrupted, NULL,
			NULL, K_PRIO_PREEMPT(1), K_FP_REGS, K_FOREVER);
	zassert_ok(k_thread_cpu_pin(&thread, 2));
	k_thread_start(&thread);

	check_command(&vm0, CMD_FP);
	zassert_ok(k_thread_join(&thread, TIMEOUT));
	zassert_false(corrupted);
}

ZTEST(zvisor, test_irq_burst)
{
	check_command(&vm0, CMD_IRQ_BURST);
}

ZTEST(zvisor, test_vgic_route_and_wake)
{
	check_command(&vm0, CMD_ROUTE_WAKE);
	check_ticking(&vm0);
	check_ticking(&vm1);
}

ZTEST(zvisor, test_assigned_device)
{
	check_command(&vm0, CMD_RTC);

	/* Resetting while passthrough IRQs are active must quiesce cleanly without breaking SMP */
	send(&vm0, CMD_RTC);
	k_msleep(2);
	zassert_ok(zvisor_vm_reset(vm0.vm));
	zassert_ok(zvisor_vm_start(vm0.vm));
	check_ticking(&vm0);
	check_ticking(&vm1);
}

struct ext_image_ctx {
	const uint8_t *base;
	bool fail;
	atomic_t calls;
};

static int ext_image_read(size_t offset, void *buf, size_t len, void *user_data)
{
	struct ext_image_ctx *ctx = user_data;

	atomic_inc(&ctx->calls);
	if (ctx->fail) {
		return -EIO;
	}
	memcpy(buf, ctx->base + offset, len);

	return 0;
}

ZTEST(zvisor, test_external_image)
{
	static struct ext_image_ctx ctx;
	size_t img_size = (size_t)((uintptr_t)zvisor_vm1_payload_end -
				   (uintptr_t)zvisor_vm1_payload_start);
	struct zvisor_image img = {
		.size = img_size,
		.read = ext_image_read,
		.user_data = &ctx,
	};
	struct zvisor_image preloaded = {.size = img_size, .preloaded = true};
	struct zvisor_vm_fault fault;

	ctx.base = zvisor_vm1_payload_start;
	ctx.fail = true;

	/* Failing external reader keeps the VM STOPPED instead of running a partial image */
	zassert_ok(zvisor_vm_stop(vm1.vm));
	zassert_ok(zvisor_vm_image_set(vm1.vm, &img));
	zassert_equal(zvisor_vm_reset(vm1.vm), -EIO);
	zassert_equal(zvisor_vm_state_get(vm1.vm), ZVISOR_VM_STATE_STOPPED);

	/* Working external reader loads and runs vm1 */
	ctx.fail = false;
	atomic_clear(&ctx.calls);
	zassert_ok(zvisor_vm_image_set(vm1.vm, &img));
	zassert_ok(zvisor_vm_start(vm1.vm));
	zassert_true(atomic_get(&ctx.calls) > 0);
	check_ticking(&vm1);

	/* Async guest SYSTEM_RESET with failing reload moves to FAULTED with ZVISOR_FAULT_RELOAD */
	ctx.fail = true;
	send(&vm1, CMD_RESET);
	zassert_ok(zvisor_vm_fault_wait(vm1.vm, &fault, TIMEOUT));
	zassert_equal(zvisor_vm_state_get(vm1.vm), ZVISOR_VM_STATE_FAULTED);
	zassert_equal(fault.reason, ZVISOR_FAULT_RELOAD);

	/* Load guest RAM cleanly, then verify preloaded cold start and one-shot reset semantics */
	ctx.fail = false;
	zassert_ok(zvisor_vm_image_set(vm1.vm, &img));
	zassert_ok(zvisor_vm_reset(vm1.vm));
	zassert_ok(zvisor_vm_destroy(vm1.vm));

	zassert_ok(zvisor_vm_image_set(vm1.vm, &preloaded));
	create(&vm1);
	zassert_ok(zvisor_vm_start(vm1.vm));
	check_ticking(&vm1);
	zassert_equal(zvisor_vm_reset(vm1.vm), -ENOENT);

	/* Restore a reloadable image source for subsequent tests' before() hook */
	zassert_ok(zvisor_vm_image_set(vm1.vm, &img));
}

ZTEST(zvisor, test_shared_memory)
{
	mm_reg_t addr;
	atomic_t *shared;

	device_map(&addr, DT_REG_ADDR(DT_NODELABEL(shared_mem)), KB(4), K_MEM_CACHE_WB);
	shared = (atomic_t *)addr;

	atomic_clear(shared);
	check_command(&vm0, CMD_SHARED);
	check_command(&vm1, CMD_SHARED);
	zassert_equal(atomic_get(shared), 2);

	/* Only the private RAM is cleared */
	zassert_ok(zvisor_vm_reset(vm0.vm));
	zassert_equal(atomic_get(shared), 2);
	zassert_ok(zvisor_vm_start(vm0.vm));
	check_ticking(&vm0);

	/* Shared RAM is mapped non-executable at stage 2 */
	sys_write32(0xd65f03c0U, addr); /* ARM64 RET */
	send(&vm0, CMD_SHARED_EXEC);
	zassert_ok(zvisor_vm_fault_wait(vm0.vm, NULL, TIMEOUT));
	zassert_equal(zvisor_vm_state_get(vm0.vm), ZVISOR_VM_STATE_FAULTED);
	zassert_ok(zvisor_vm_reset(vm0.vm));
	zassert_ok(zvisor_vm_start(vm0.vm));
	check_ticking(&vm0);
}

static int count_vms_cb(const struct zvisor_vm *vm, void *user_data)
{
	unsigned int *count = user_data;

	ARG_UNUSED(vm);
	(*count)++;

	return 0;
}

/* Explicit initialization leaves all virtual machines in DEFINED */
static void *setup(void)
{
	struct test_vm *vms[] = {&vm0, &vm1};
	unsigned int count = 0U;

	zassert_ok(zvisor_init());
	zassert_equal(zvisor_host_cpu_mask_get(), BIT_MASK(arch_num_cpus()) & ~ASSIGNED_CPUS);
	zassert_ok(zvisor_vm_foreach(count_vms_cb, &count));
	zassert_equal(count, ARRAY_SIZE(vms));

	ARRAY_FOR_EACH(vms, i) {
		struct zvisor_vm_info info;
		mm_reg_t addr;

		device_map(&addr, vms[i]->mailbox_hpa, KB(4), K_MEM_CACHE_WB);
		vms[i]->mailbox = (struct guest_mailbox *)addr;
		vms[i]->vm = zvisor_vm_get_by_id(i);
		zassert_not_null(vms[i]->vm);
		zvisor_vm_info_get(vms[i]->vm, &info);
		zassert_equal(info.id, i);
		zassert_equal(info.vcpu_count, vms[i]->num_cpus);
		zassert_not_null(info.name);
		zassert_equal(zvisor_vm_state_get(vms[i]->vm), ZVISOR_VM_STATE_DEFINED);
	}

	return NULL;
}

static void before(void *fixture)
{
	ARG_UNUSED(fixture);

	create(&vm0);
	create(&vm1);
	zassert_ok(zvisor_vm_start(vm0.vm));
	zassert_ok(zvisor_vm_start(vm1.vm));
	check_ticking(&vm0);
	check_ticking(&vm1);
}

static void after(void *fixture)
{
	ARG_UNUSED(fixture);

	(void)zvisor_vm_destroy(vm0.vm);
	(void)zvisor_vm_destroy(vm1.vm);
}

ZTEST_SUITE(zvisor, NULL, setup, before, after, NULL);

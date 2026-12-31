/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Xiaomi Corporation
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/irq.h>
#include <zephyr/ztest.h>

#include "host.h"

#define TEST_IRQ        30U
#define TEST_NESTED_IRQ 31U

K_KERNEL_STACK_ARRAY_DECLARE(z_interrupt_stacks, CONFIG_MP_MAX_NUM_CPUS, CONFIG_ISR_STACK_SIZE);
static K_SEM_DEFINE(irq_ready, 0, 1);
static bool nested_ran;

static bool in_guest_stack(uintptr_t address)
{
	const struct k_thread *thread = k_current_get();

	return address >= thread->stack_info.start &&
	       address - thread->stack_info.start < thread->stack_info.size;
}

static void check_stacks(void)
{
	uintptr_t host_address;
	size_t unused;

	zassert_true(in_guest_stack((uintptr_t)&host_address), "guest local outside Zephyr stack");
	zassert_true(probe_pthread_stack(&host_address), "host local outside pthread stack");
	zassert_false(in_guest_stack(host_address), "host local inside Zephyr stack");
	zassert_ok(k_thread_stack_space_get(k_current_get(), &unused),
		   "unable to read guest stack watermark");
}

static bool in_irq_stack(uintptr_t address)
{
	uintptr_t base = (uintptr_t)K_KERNEL_STACK_BUFFER(z_interrupt_stacks[0]);

	return address >= base && address - base < K_KERNEL_STACK_SIZEOF(z_interrupt_stacks[0]);
}

static void check_isr_stack(void)
{
	uintptr_t host_address;
	uintptr_t isr_address = (uintptr_t)&host_address;

	zassert_true(k_is_in_isr(), "missing interrupt context");
	zassert_true(in_irq_stack(isr_address), "ISR local outside the interrupt stack");
	zassert_true(probe_pthread_stack(&host_address), "ISR host call outside the pthread stack");
	zassert_false(in_irq_stack(host_address), "host call uses the interrupt stack");
}

static void nested_irq(const void *arg)
{
	ARG_UNUSED(arg);

	check_isr_stack();
	nested_ran = true;
}

static void outer_irq(const void *arg)
{
	volatile uint32_t marker = 0x12345678U;

	ARG_UNUSED(arg);
	check_isr_stack();
	nested_ran = false;
	posix_sw_set_pending_IRQ(TEST_NESTED_IRQ);
	zassert_true(nested_ran, "higher-priority IRQ did not run inside the outer IRQ");
	zassert_equal(marker, 0x12345678U, "nested IRQ overwrote the outer IRQ frame");
	k_sem_give(&irq_ready);
}

static void irq_worker(void *ran, void *unused1, void *unused2)
{
	ARG_UNUSED(unused1);
	ARG_UNUSED(unused2);

	zassert_ok(k_sem_take(&irq_ready, K_SECONDS(1)), "IRQ did not wake the worker");
	zassert_false(k_is_in_isr(), "worker entered in interrupt context");
	check_stacks();
	posix_sw_set_pending_IRQ(TEST_NESTED_IRQ);
	*(bool *)ran = true;
}

ZTEST(dual_stack, test_irq_dispatch)
{
	static K_THREAD_STACK_DEFINE(stack, 8192);
	static struct k_thread thread;
	bool worker_ran = false;

	IRQ_CONNECT(TEST_IRQ, 2, outer_irq, NULL, 0);
	IRQ_CONNECT(TEST_NESTED_IRQ, 1, nested_irq, NULL, 0);
	irq_enable(TEST_IRQ);
	irq_enable(TEST_NESTED_IRQ);
	k_thread_create(&thread, stack, K_THREAD_STACK_SIZEOF(stack), irq_worker, &worker_ran,
			NULL, NULL, K_PRIO_COOP(0), 0U, K_NO_WAIT);

	posix_sw_set_pending_IRQ(TEST_IRQ);
	zassert_true(worker_ran, "worker did not run on interrupt exit");
	zassert_ok(k_thread_join(&thread, K_SECONDS(1)), "IRQ worker did not exit");
	check_stacks();
	irq_disable(TEST_NESTED_IRQ);
	irq_disable(TEST_IRQ);
}

static void worker(void *unused1, void *unused2, void *unused3)
{
	ARG_UNUSED(unused1);
	ARG_UNUSED(unused2);
	ARG_UNUSED(unused3);

	check_stacks();
	k_sleep(K_MSEC(10));
	check_stacks();
}

ZTEST(dual_stack, test_thread_stacks)
{
	static K_THREAD_STACK_DEFINE(worker_stack, 8192);
	static struct k_thread worker_thread;

	check_stacks();
	k_thread_create(&worker_thread, worker_stack, K_THREAD_STACK_SIZEOF(worker_stack),
			worker, NULL, NULL, NULL, K_PRIO_PREEMPT(1), 0U, K_NO_WAIT);
	zassert_ok(k_thread_join(&worker_thread, K_SECONDS(1)), "worker did not exit");
	check_stacks();
}

ZTEST_SUITE(dual_stack, NULL, NULL, NULL, NULL, NULL);

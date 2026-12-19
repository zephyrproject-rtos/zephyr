/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Xiaomi Corporation
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>

#include "host.h"

static void require(bool condition, const char *message)
{
	if (!condition) {
		printk("FAIL: %s\n", message);
		k_panic();
	}
}

static bool in_guest_stack(uintptr_t address)
{
	const struct k_thread *thread = k_current_get();

	return address >= thread->stack_info.start &&
	       address - thread->stack_info.start < thread->stack_info.size;
}

static void check_stacks(const char *thread_name, const char *phase)
{
	uintptr_t host_address;
	const uintptr_t guest_address = (uintptr_t)&host_address;
	size_t unused;

	bool on_pthread_stack = probe_pthread_stack(&host_address);

	require(in_guest_stack(guest_address), "guest local outside Zephyr stack");
	require(on_pthread_stack, "host local outside pthread stack");
	require(!in_guest_stack(host_address), "host local inside Zephyr stack");
	require(k_thread_stack_space_get(k_current_get(), &unused) == 0,
		"unable to read guest stack watermark");

	printk("%s%s: guest=%p host=%p guest used=%zu/%zu bytes\n",
	       thread_name, phase, (void *)guest_address, (void *)host_address,
	       k_current_get()->stack_info.size - unused, k_current_get()->stack_info.size);
}

static void worker(void *done, void *unused1, void *unused2)
{
	ARG_UNUSED(unused1);
	ARG_UNUSED(unused2);

	check_stacks(__func__, "");
	k_sleep(K_MSEC(10));
	check_stacks(__func__, " after timer");
	k_sem_give(done);
}

int main(void)
{
	static K_THREAD_STACK_DEFINE(worker_stack, 8192);
	static struct k_thread worker_thread;
	struct k_sem done;

	require(k_sem_init(&done, 0U, 1U) == 0, "unable to initialize semaphore");
	check_stacks(__func__, "");
	k_thread_create(&worker_thread, worker_stack, K_THREAD_STACK_SIZEOF(worker_stack),
			worker, &done, NULL, NULL, K_PRIO_PREEMPT(1), 0U, K_NO_WAIT);
	require(k_sem_take(&done, K_SECONDS(1)) == 0, "worker did not finish");
	require(k_thread_join(&worker_thread, K_SECONDS(1)) == 0, "worker did not exit");
	check_stacks(__func__, " after join");

	printk("PASS: guest and pthread stacks verified\n");

	return 0;
}

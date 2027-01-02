/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

#define STACK_SIZE (1024 + CONFIG_TEST_EXTRA_STACK_SIZE)

static K_SEM_DEFINE(sem, 0, 1);
static K_THREAD_STACK_DEFINE(user_stack, STACK_SIZE);
static struct k_thread user_thread;
static volatile bool user_thread_oopsed;

void k_sys_fatal_error_handler(unsigned int reason, const struct arch_esf *esf)
{
	ARG_UNUSED(esf);

	if (reason == K_ERR_KERNEL_OOPS && k_current_get() == &user_thread) {
		/* Returning aborts only the user thread. */
		user_thread_oopsed = true;
		return;
	}

	printk("Unexpected fatal error %u\n", reason);
	k_fatal_halt(reason);
}

static void call_listed(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	k_sem_give(&sem);
}

static void call_unlisted(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	k_sem_reset(&sem);
}

static void run_user_thread(k_thread_entry_t entry)
{
	user_thread_oopsed = false;

	k_thread_create(&user_thread, user_stack, K_THREAD_STACK_SIZEOF(user_stack), entry, NULL,
			NULL, NULL, K_PRIO_PREEMPT(1), K_USER, K_FOREVER);
	k_thread_access_grant(&user_thread, &sem);
	k_thread_start(&user_thread);
	k_thread_join(&user_thread, K_FOREVER);
}

/**
 * @brief A user thread can invoke a listed system call
 */
ZTEST(syscall_allowlist, test_listed_syscall)
{
	run_user_thread(call_listed);

	zassert_false(user_thread_oopsed, "listed system call oopsed");
	zassert_equal(k_sem_take(&sem, K_NO_WAIT), 0, "listed system call did not run");
}

/**
 * @brief A user thread invoking an unlisted system call is killed
 */
ZTEST(syscall_allowlist, test_unlisted_syscall)
{
	k_sem_give(&sem);

	run_user_thread(call_unlisted);

	zassert_true(user_thread_oopsed, "unlisted system call did not oops");
	zassert_equal(k_sem_count_get(&sem), 1, "unlisted system call ran");
	k_sem_reset(&sem);
}

ZTEST_SUITE(syscall_allowlist, NULL, NULL, NULL, NULL, NULL);

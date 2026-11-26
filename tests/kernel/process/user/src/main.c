/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <time.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/clock.h>
#include <zephyr/sys/process.h>
#include <zephyr/sys/thread.h>
#include <zephyr/ztest.h>

#define CHILD_STACK_SIZE 2048
#define SLEEP_EXIT_CODE  7

static K_THREAD_STACK_DEFINE(child_stack, CHILD_STACK_SIZE);
static struct k_thread child;

/* user mode, never entering the kernel */
static void spin_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	while (true) {
		/* no system call */
	}
}

/* user mode: a one-second sleep, then the exit code tells whether it completed */
static void sleep_entry(void *p1, void *p2, void *p3)
{
	const struct timespec duration = {.tv_sec = 1};
	struct timespec rem;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	k_exit((sys_clock_nanosleep(SYS_CLOCK_MONOTONIC, 0, &duration, &rem) == 0) ? SLEEP_EXIT_CODE
										 : 1);
}

/* a child process whose only thread runs entry in user mode, preemptible so this thread runs */
static k_pid_t clone_user(k_thread_entry_t entry)
{
	struct sys_clone_args args = {
		.entry = entry,
		.thread = &child,
		.stack = child_stack,
		.stack_size = K_THREAD_STACK_SIZEOF(child_stack),
		.prio = K_LOWEST_APPLICATION_THREAD_PRIO,
		.options = K_USER,
	};

	zassert_ok(sys_clone(&args, NULL));

	return &child;
}

/* K_SIG_KILL ends a process whose thread spins in user mode */
static void kill_spinning(void)
{
	int ws = 0;
	k_pid_t pid = clone_user(spin_entry);

	k_msleep(100);
	zassert_ok(k_kill(pid, K_SIG_KILL));
	zassert_ok(k_waitpid(pid, NULL, &ws, 0, K_SECONDS(5)), "the spinning child lives on");
	zassert_true(K_WIFSIGNALED(ws) && (K_WTERMSIG(ws) == K_SIG_KILL), "status 0x%x", ws);
}

/* K_SIG_KILL ends a process whose thread sleeps in a system call; its exit takes no further
 * signal
 */
static void kill_sleeping(void)
{
	int ws = 0;
	k_pid_t pid = clone_user(sleep_entry);

	k_msleep(100);
	zassert_ok(k_kill(pid, K_SIG_KILL));
	zassert_ok(k_waitpid(pid, NULL, &ws, 0, K_SECONDS(5)), "the sleeping child lives on");
	zassert_true(K_WIFSIGNALED(ws) && (K_WTERMSIG(ws) == K_SIG_KILL), "status 0x%x", ws);
}

ZTEST(kernel_process_user, test_kill)
{
	kill_spinning();
	kill_sleeping();
}

ZTEST_SUITE(kernel_process_user, NULL, NULL, NULL, NULL, NULL);

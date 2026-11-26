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

/* a stop halts a process spinning in user mode where it is, and K_SIG_CONT resumes it */
static void kill_stop_spinning(void)
{
	int ws = 0;
	k_pid_t pid = clone_user(spin_entry);

	k_msleep(100);
	zassert_ok(k_kill(pid, K_SIG_STOP));
	zassert_ok(k_waitpid(pid, NULL, &ws, K_PROCESS_WUNTRACED, K_SECONDS(5)),
		   "the spinning child did not stop");
	zassert_true(K_WIFSTOPPED(ws) && (K_WSTOPSIG(ws) == K_SIG_STOP), "status 0x%x", ws);
	zassert_ok(k_kill(pid, K_SIG_CONT));
	zassert_ok(k_waitpid(pid, NULL, &ws, K_PROCESS_WCONTINUED, K_SECONDS(5)));
	zassert_true(K_WIFCONTINUED(ws), "status 0x%x", ws);
	zassert_ok(k_kill(pid, K_SIG_KILL));
	zassert_ok(k_waitpid(pid, NULL, &ws, 0, K_SECONDS(5)));
	zassert_true(K_WIFSIGNALED(ws) && (K_WTERMSIG(ws) == K_SIG_KILL), "status 0x%x", ws);
}

/* a stop halts a sleeping process at once; the sleep goes on and completes once it continues */
static void kill_stop_sleeping(void)
{
	int ws = 0;
	k_pid_t pid = clone_user(sleep_entry);

	k_msleep(100);
	zassert_ok(k_kill(pid, K_SIG_STOP));
	zassert_ok(k_waitpid(pid, NULL, &ws, K_PROCESS_WUNTRACED, K_MSEC(500)),
		   "the sleeping child did not stop while it slept");
	zassert_true(K_WIFSTOPPED(ws), "status 0x%x", ws);
	/* the sleep ends while the child is stopped */
	k_msleep(1200);
	zassert_ok(k_kill(pid, K_SIG_CONT));
	zassert_ok(k_waitpid(pid, NULL, &ws, 0, K_SECONDS(5)));
	zassert_true(K_WIFEXITED(ws), "status 0x%x", ws);
	zassert_equal(K_WEXITSTATUS(ws), SLEEP_EXIT_CODE, "the sleep failed after the stop");
}

/* user mode: a delivery point every millisecond */
static void nap_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	while (true) {
		k_msleep(1);
	}
}

static K_THREAD_STACK_DEFINE(ignorer_stack, CHILD_STACK_SIZE);
static struct k_thread ignorer;

/* user mode, in the test process: accepts K_SIG_CHLD, ignores it, waits for the child's exit */
static void ignorer_entry(void *p1, void *p2, void *p3)
{
	struct k_sig_set set;
	int ws = 0;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	k_sig_emptyset(&set);
	k_sig_addset(&set, K_SIG_CHLD);
	(void)k_sig_mask(K_SIG_UNBLOCK, &set, NULL);
	(void)k_waitpid((k_pid_t)p1, NULL, &ws, 0, K_FOREVER);
}

/*
 * The stops and continues of a child are reported to a parent that ignores K_SIG_CHLD and
 * stays in its system call: the notifications hold no queue slots.
 */
static void kill_stop_ignored(void)
{
	int ret;
	struct k_sig_set set;
	k_pid_t pid = clone_user(nap_entry);

	k_thread_create(&ignorer, ignorer_stack, K_THREAD_STACK_SIZEOF(ignorer_stack),
			ignorer_entry, pid, NULL, NULL, K_LOWEST_APPLICATION_THREAD_PRIO,
			K_USER | K_INHERIT_PERMS, K_NO_WAIT);
	k_msleep(100);

	for (int i = 0; i < CONFIG_SIGNAL_QUEUE_SIZE + CONFIG_SIGNAL_QUEUE_SIZE_ADD_PROCESS; i++) {
		zassert_ok(k_kill(pid, K_SIG_STOP));
		k_msleep(5);
		zassert_ok(k_kill(pid, K_SIG_CONT));
		k_msleep(5);
	}

	k_sig_emptyset(&set);
	k_sig_addset(&set, K_SIG_USR2);
	ret = k_sig_queue(k_current_get(), K_SIG_USR2, (union k_sig_val){0}, K_SIG_SCOPE_THREAD);
	zassert_ok(ret, "the ignored notifications filled the queue (%d)", ret);
	zassert_equal(k_sig_timedwait(&set, NULL, K_SECONDS(1)), K_SIG_USR2);

	zassert_ok(k_kill(pid, K_SIG_KILL));
	zassert_ok(k_thread_join(&ignorer, K_SECONDS(5)), "the waiter did not see the exit");
}

ZTEST(kernel_process_user, test_kill)
{
	kill_spinning();
	kill_sleeping();
	if (IS_ENABLED(CONFIG_PROCESS_STOP)) {
		kill_stop_spinning();
		kill_stop_sleeping();
		kill_stop_ignored();
	}
}

ZTEST_SUITE(kernel_process_user, NULL, NULL, NULL, NULL, NULL);

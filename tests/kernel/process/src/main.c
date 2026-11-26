/*
 * Copyright (c) 2026, Friedt Professional Engineering Services, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdlib.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/fdtable.h>
#include <zephyr/sys/process.h>
#include <zephyr/ztest.h>

#define STATIC_PROC_STACK_SIZE 1024
#define EXIT_CODE 42

static K_SEM_DEFINE(static_exits_ran, 0, 1);
static K_SEM_DEFINE(static_returns_ran, 0, 1);
static volatile k_pid_t static_exits_self;
static volatile k_pid_t static_exits_parent;
static volatile k_pid_t static_returns_self;
static volatile k_pid_t static_returns_parent;

static void proc_entry_exit_code(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	static_exits_self = k_getpid();
	static_exits_parent = k_getppid();
	k_sem_give(&static_exits_ran);

	k_exit(EXIT_CODE);
}

static void proc_entry_return(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	static_returns_self = k_getpid();
	static_returns_parent = k_getppid();
	k_sem_give(&static_returns_ran);
}

K_PROCESS_DEFINE(proc_exits, STATIC_PROC_STACK_SIZE, proc_entry_exit_code, NULL, NULL, NULL,
		 K_LOWEST_APPLICATION_THREAD_PRIO, 0, 0);
K_PROCESS_DEFINE(proc_returns, STATIC_PROC_STACK_SIZE, proc_entry_return, NULL, NULL, NULL,
		 K_LOWEST_APPLICATION_THREAD_PRIO, 0, 0);

ZTEST(kernel_process, test_reserved_processes)
{
	k_pid_t idle = sys_process_find(0);
	k_pid_t init = sys_process_find(1);
	k_pid_t kth = sys_process_find(2);

	zassert_not_null(idle);
	zassert_not_null(init);
	zassert_not_null(kth);
	zassert_true((idle != init) && (init != kth) && (idle != kth));

	zassert_equal(sys_process_id(idle), 0);
	zassert_equal(sys_process_id(init), 1);
	zassert_equal(sys_process_id(kth), 2);

	/* each reserved process leads its own process group and session */
	zassert_not_null(k_getpgid(idle));
	zassert_true((k_getpgid(idle) != k_getpgid(init)) &&
		     (k_getpgid(init) != k_getpgid(kth)));
	zassert_true((k_getsid(idle) != k_getsid(init)) && (k_getsid(init) != k_getsid(kth)));
	zassert_equal(sys_pgrp_id(k_getpgid(idle)), 0);
	zassert_equal(sys_session_id(k_getsid(idle)), 0);
	zassert_equal(sys_pgrp_id(k_getpgid(init)), 1);
	zassert_equal(sys_session_id(k_getsid(init)), 1);
	zassert_equal(sys_pgrp_id(k_getpgid(kth)), 2);
	zassert_equal(sys_session_id(k_getsid(kth)), 2);
}

ZTEST(kernel_process, test_static_pids)
{
	int pid_a = sys_process_id(proc_exits);
	int pid_b = sys_process_id(proc_returns);

	zassert_true(pid_a >= 3);
	zassert_true(pid_b >= 3);
	zassert_not_equal(pid_a, pid_b);
	zassert_equal(sys_process_find(pid_a), proc_exits);
	zassert_equal(sys_process_find(pid_b), proc_returns);

	zassert_is_null(sys_process_find(-1));
	zassert_is_null(sys_process_find(1000000));
	zassert_equal(sys_process_id(NULL), -ESRCH);
}

ZTEST(kernel_process, test_membership)
{
	k_pid_t self = k_getpid();

	/* ztest threads are kernel threads created during boot: the kthread process */
	zassert_equal(self, sys_process_find(2));
	zassert_equal(sys_process_id(self), 2);
	zassert_equal(k_getppid(), sys_process_find(0));
	zassert_equal(k_getpgid(NULL), k_getpgid(self));
	zassert_equal(k_getsid(NULL), k_getsid(self));

	/* Linux-style: a live member thread's handle names its group */
	zassert_equal(sys_process_id(k_current_get()), 2);
}

static void child_thread_entry(void *p1, void *p2, void *p3)
{
	k_pid_t *out = p1;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	*out = k_getpid();
}

static K_THREAD_STACK_DEFINE(child_stack_a, STATIC_PROC_STACK_SIZE);
static struct k_thread child_a;

ZTEST(kernel_process, test_membership_inherit)
{
	k_pid_t seen = NULL;

	k_tid_t tid = k_thread_create(&child_a, child_stack_a, STATIC_PROC_STACK_SIZE,
				      child_thread_entry, &seen, NULL, NULL,
				      K_LOWEST_APPLICATION_THREAD_PRIO, 0, K_NO_WAIT);

	zassert_ok(k_thread_join(tid, K_SECONDS(5)));
	zassert_equal(seen, k_getpid());
}

ZTEST(kernel_process, test_static_process_lifecycle)
{
	zassert_ok(k_sem_take(&static_exits_ran, K_SECONDS(5)));
	zassert_ok(k_sem_take(&static_returns_ran, K_SECONDS(5)));

	/* each static process runs as its own process, parented by init */
	zassert_equal(static_exits_self, proc_exits);
	zassert_equal(static_exits_parent, sys_process_find(1));
	zassert_equal(static_returns_self, proc_returns);
	zassert_equal(static_returns_parent, sys_process_find(1));

	/*
	 * Wait for both leaders to exit. Joining is safe here: these leader
	 * thread objects are static and are never reaped or recycled in this
	 * test, so the handles stay valid thread objects throughout.
	 */
	zassert_ok(k_thread_join(proc_exits, K_SECONDS(5)));
	zassert_ok(k_thread_join(proc_returns, K_SECONDS(5)));

	/* an unreaped (zombie) process keeps its identity and still exists */
	zassert_equal(sys_process_find(sys_process_id(proc_exits)), proc_exits);
	zassert_equal(sys_process_find(sys_process_id(proc_returns)), proc_returns);
}

static void waitpid_orphan_reaped(void);

#ifdef CONFIG_SIGNAL
static void waitpid_chld_drop(void);
static void waitpid_chld_handled(void);
#endif /* CONFIG_SIGNAL */

static void busy_child_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);
	k_busy_wait(2000);
	k_exit(4);
}

/* the cycles of a child are its parent's to read while it is a zombie */
static void waitpid_cpu_stats(void)
{
	int ws = 0;
	uint64_t s = 1;
	uint64_t c = 1;
	k_pid_t reaped = NULL;
	k_pid_t child = &child_a;
	struct sys_clone_args args = {
		.entry = busy_child_entry,
		.thread = &child_a,
		.stack = child_stack_a,
		.stack_size = STATIC_PROC_STACK_SIZE,
		.prio = K_LOWEST_APPLICATION_THREAD_PRIO,
	};

	zassert_ok(sys_clone(&args, NULL));
	zassert_ok(k_waitpid(child, &reaped, &ws, K_PROCESS_WNOWAIT, K_SECONDS(5)));
	zassert_equal(reaped, child);
	zassert_ok(k_process_cpu_stats(child, &s, &c));
	if (IS_ENABLED(CONFIG_SCHED_THREAD_USAGE)) {
		zassert_true(s > 0, "the zombie's cycles");
	} else {
		zassert_equal(s, 0);
	}
	zassert_equal(c, 0);
	zassert_ok(k_process_cpu_stats(NULL, &s, &c));
	zassert_equal(k_process_cpu_stats((k_pid_t)(uintptr_t)0x4, &s, &c), -ESRCH);
	zassert_ok(k_waitpid(child, NULL, &ws, 0, K_SECONDS(5)));
	zassert_true(K_WIFEXITED(ws) && (K_WEXITSTATUS(ws) == 4), "0x%x", ws);
	zassert_equal(k_process_cpu_stats(child, &s, &c), -ESRCH, "reaped");
}

ZTEST(kernel_process, test_waitpid)
{
	int ws;
	k_pid_t reaped;

	/* the test's process (kthreadd) has no children */
	zassert_equal(k_waitpid(NULL, &reaped, &ws, 0, K_NO_WAIT), -ECHILD);
	zassert_equal(k_waitpid(NULL, &reaped, &ws, K_PROCESS_WNOHANG, K_NO_WAIT),
		      -ECHILD);
	zassert_equal(k_waitpid(NULL, &reaped, &ws, K_PROCESS_WUNTRACED, K_NO_WAIT),
		      IS_ENABLED(CONFIG_PROCESS_STOP) ? -ECHILD : -ENOTSUP);
#ifdef CONFIG_SIGNAL
	waitpid_chld_drop();
	waitpid_chld_handled();
#endif /* CONFIG_SIGNAL */
	waitpid_cpu_stats();
	/* positive reap paths are covered once sys_clone() creates children */
	waitpid_orphan_reaped();
}

ZTEST(kernel_process, test_setsid)
{
	/* kthreadd is its own process-group leader */
	zassert_is_null(sys_setsid());
}

static K_THREAD_STACK_DEFINE(child_stack_b, STATIC_PROC_STACK_SIZE);
static struct k_thread child_b;

static volatile k_pid_t spawn_seen_ppid;

static void spawn_entry_exit(void *p1, void *p2, void *p3)
{
	int code = (int)(intptr_t)p1;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	spawn_seen_ppid = k_getppid();
	k_exit(code);
}

static volatile k_pid_t orphan_grandchild;

static void orphan_grandchild_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	/* outlive the parent: adopted by init, then exit with no one waiting */
	k_msleep(50);
	k_exit(3);
}

static void orphan_parent_entry(void *p1, void *p2, void *p3)
{
	struct sys_clone_args args = {
		.entry = orphan_grandchild_entry,
		.thread = &child_b,
		.stack = child_stack_b,
		.stack_size = STATIC_PROC_STACK_SIZE,
		.prio = K_LOWEST_APPLICATION_THREAD_PRIO,
	};

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	if (sys_clone(&args, (k_pid_t *)&orphan_grandchild) != 0) {
		k_exit(1);
	}
	k_exit(0);
}

/* a child that outlives its parent is reparented to init, which reaps it on exit */
static void waitpid_orphan_reaped(void)
{
	int ws = -1;
	int pid;
	struct sys_clone_args args = {
		.entry = orphan_parent_entry,
		.thread = &child_a,
		.stack = child_stack_a,
		.stack_size = STATIC_PROC_STACK_SIZE,
		.prio = K_LOWEST_APPLICATION_THREAD_PRIO,
	};

	orphan_grandchild = NULL;
	zassert_ok(sys_clone(&args, NULL));
	zassert_ok(k_waitpid(&child_a, NULL, &ws, 0, K_SECONDS(5)));
	zassert_true(K_WIFEXITED(ws) && (K_WEXITSTATUS(ws) == 0));
	zassert_equal(orphan_grandchild, (k_pid_t)&child_b);
	pid = sys_process_id(&child_b);
	zassert_true(pid > 0);
	/* alive and adopted: init is its parent now, and it is not our child */
	zassert_equal(sys_process_find(pid), (k_pid_t)&child_b);
	zassert_equal(k_waitpid(&child_b, NULL, &ws, K_PROCESS_WNOHANG, K_NO_WAIT), -ECHILD);

	/* its exit retires the pid without any waitpid() */
	for (int i = 0; (i < 100) && (sys_process_find(pid) != NULL); i++) {
		k_msleep(10);
	}
	zassert_is_null(sys_process_find(pid), "adopted orphan not reaped");
	zassert_equal(sys_process_id(&child_b), -ESRCH);
}

#ifdef CONFIG_SIGNAL
static void disp_noop_handler(int sig, struct k_sig_info *info, void *ucontext)
{
	ARG_UNUSED(sig);
	ARG_UNUSED(info);
	ARG_UNUSED(ucontext);
}

static void disp_child_entry(void *p1, void *p2, void *p3)
{
	int code = 0;
	struct k_sig_action oact;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	/* a fresh process inherits ignored dispositions, and only those */
	if ((k_sig_action(K_SIG_USR2, NULL, &oact) != 0) || (oact.handler != K_SIG_IGN)) {
		code |= 1;
	}
	if ((k_sig_action(K_SIG_USR1, NULL, &oact) != 0) || (oact.handler != K_SIG_DFL)) {
		code |= 2;
	}
	/* its own change: the inherited copy is the child's, not the parent's */
	oact = (struct k_sig_action){.handler = K_SIG_DFL};
	if (k_sig_action(K_SIG_USR2, &oact, NULL) != 0) {
		code |= 4;
	}
	k_exit(code);
}

static void disp_member_entry(void *p1, void *p2, void *p3)
{
	struct k_sig_action *oact = p1;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	/* the disposition another member installed is in force for this one */
	(void)k_sig_action(K_SIG_USR1, NULL, oact);
}

static void spawn_dispositions(void)
{
	int ws = -1;
	k_tid_t tid;
	k_pid_t child = &child_a;
	struct k_sig_action oact;
	struct k_sig_action act = {.handler = K_SIG_IGN};
	struct sys_clone_args args = {
		.entry = disp_child_entry,
		.thread = &child_a,
		.stack = child_stack_a,
		.stack_size = STATIC_PROC_STACK_SIZE,
		.prio = K_LOWEST_APPLICATION_THREAD_PRIO,
	};

	zassert_ok(k_sig_emptyset(&act.mask));
	zassert_ok(k_sig_action(K_SIG_USR2, &act, NULL));
	act.handler = disp_noop_handler;
	zassert_ok(k_sig_action(K_SIG_USR1, &act, NULL));

	zassert_ok(sys_clone(&args, NULL));
	zassert_ok(k_waitpid(child, NULL, &ws, 0, K_FOREVER));
	zassert_true(K_WIFEXITED(ws) && (K_WEXITSTATUS(ws) == 0),
		     "dispositions not inherited as a fresh image requires (code=%d)",
		     K_WEXITSTATUS(ws));
	zassert_ok(k_sig_action(K_SIG_USR2, NULL, &oact));
	zassert_equal(oact.handler, K_SIG_IGN, "the child's change leaked into the parent");

	oact.handler = K_SIG_DFL;
	tid = k_thread_create(&child_a, child_stack_a, STATIC_PROC_STACK_SIZE, disp_member_entry,
			      &oact, NULL, NULL, K_LOWEST_APPLICATION_THREAD_PRIO, 0, K_NO_WAIT);
	zassert_ok(k_thread_join(tid, K_SECONDS(5)));
	zassert_equal(oact.handler, disp_noop_handler, "the disposition is process-wide");

	act.handler = K_SIG_DFL;
	zassert_ok(k_sig_action(K_SIG_USR1, &act, NULL));
	zassert_ok(k_sig_action(K_SIG_USR2, &act, NULL));
}
#endif /* CONFIG_SIGNAL */

ZTEST(kernel_process, test_spawn)
{
	int ws = 0;
	int pid;
	k_pid_t reaped = NULL;
	k_pid_t child = &child_a;
	struct sys_clone_args args = {
		.entry = spawn_entry_exit,
		.p1 = (void *)(intptr_t)7,
		.thread = &child_a,
		.stack = child_stack_a,
		.stack_size = STATIC_PROC_STACK_SIZE,
		.prio = K_LOWEST_APPLICATION_THREAD_PRIO,
	};

	spawn_seen_ppid = NULL;
	zassert_ok(sys_clone(&args, NULL));

	/* the initial thread's handle is the process handle */
	pid = sys_process_id(child);
	zassert_true(pid >= 3);
	zassert_equal(sys_process_find(pid), child);

	/* observe the zombie without reaping: the handle is still owned */
	zassert_ok(k_waitpid(child, NULL, NULL, K_PROCESS_WNOWAIT, K_FOREVER));
	zassert_equal(sys_clone(&args, NULL), -EBUSY);
	zassert_equal(spawn_seen_ppid, k_getpid());

	/* blocking reap retires the handle */
	zassert_ok(k_waitpid(child, &reaped, &ws, 0, K_FOREVER));
	zassert_equal(reaped, child);
	zassert_true(K_WIFEXITED(ws));
	zassert_equal(K_WEXITSTATUS(ws), 7);
	zassert_equal(sys_process_id(child), -ESRCH);
	zassert_is_null(sys_process_find(pid));

	/* the leader thread object is reusable as a new leader after reap */
	zassert_ok(sys_clone(&args, NULL));
	/* a timed wait: the wake must leave no timeout behind for the next pend */
	zassert_ok(k_waitpid(child, NULL, NULL, 0, K_SECONDS(10)));

#ifdef CONFIG_SIGNAL
	/* a kernel caller's explicit mask is honored verbatim, KILL included */
	struct sys_clone_args pargs = {
		.flags = SYS_CLONE_PAUSED,
		.entry = spawn_entry_exit,
		.p1 = (void *)(intptr_t)4,
		.thread = &child_b,
		.stack = child_stack_b,
		.stack_size = STATIC_PROC_STACK_SIZE,
		.prio = K_LOWEST_APPLICATION_THREAD_PRIO,
	};
	struct k_sig_set spawn_fill;

	k_sig_fillset(&spawn_fill);
	pargs.sigmask = &spawn_fill;
	zassert_ok(sys_clone(&pargs, NULL));
	zassert_equal(k_sig_ismember(&child_b.base.sig.mask, K_SIG_KILL), 1);
	zassert_equal(k_sig_ismember(&child_b.base.sig.mask, K_SIG_STOP), 1);
	k_thread_start(&child_b);
	zassert_ok(k_waitpid(&child_b, NULL, NULL, 0, K_FOREVER));
#endif /* CONFIG_SIGNAL */

	/* the thread tier: a member of this process, not a new process */
	k_pid_t seen = NULL;
	k_tid_t member = NULL;
	struct sys_clone_args targs = {
		.flags = SYS_CLONE_THREAD,
		.entry = child_thread_entry,
		.p1 = &seen,
		.thread = &child_b,
		.stack = child_stack_b,
		.stack_size = STATIC_PROC_STACK_SIZE,
		.prio = K_LOWEST_APPLICATION_THREAD_PRIO,
	};

	zassert_equal(sys_clone(&(struct sys_clone_args){.flags = SYS_CLONE_THREAD |
							 SYS_CLONE_VM_COPY},
			       NULL),
		      -EINVAL);
	zassert_ok(sys_clone(&targs, &member));
	zassert_equal(member, (k_pid_t)&child_b);
	zassert_ok(k_thread_join(&child_b, K_SECONDS(5)));
	zassert_equal(seen, k_getpid());

#ifdef CONFIG_SIGNAL
	spawn_dispositions();
#endif /* CONFIG_SIGNAL */
}

ZTEST(kernel_process, test_spawn_waitpid_selectors)
{
	int ws = 0;
	k_pid_t reaped = NULL;
	k_pid_t child = &child_b;
	struct sys_clone_args args = {
		.entry = spawn_entry_exit,
		.p1 = (void *)(intptr_t)3,
		.thread = &child_b,
		.stack = child_stack_b,
		.stack_size = STATIC_PROC_STACK_SIZE,
		.prio = K_LOWEST_APPLICATION_THREAD_PRIO,
	};

	zassert_ok(sys_clone(&args, NULL));

	/* WNOHANG returns EAGAIN while the child still runs, 0 once it exits */
	int ret;

	do {
		ret = k_waitpid(NULL, &reaped, &ws, K_PROCESS_WNOHANG, K_NO_WAIT);
		if (ret == -EAGAIN) {
			k_sleep(K_MSEC(10));
		}
	} while (ret == -EAGAIN);

	zassert_ok(ret);
	zassert_equal(reaped, child);
	zassert_equal(K_WEXITSTATUS(ws), 3);
}

static K_THREAD_STACK_DEFINE(child_stack_c, STATIC_PROC_STACK_SIZE);
static struct k_thread child_c;

static void spawn_entry_libc_exit(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	/* libc exit(): runs atexit handlers, then _exit() -> k_exit() */
	exit(5);
}

ZTEST(kernel_process, test_spawn_libc_exit)
{
	int ws = 0;

	if (IS_ENABLED(CONFIG_NATIVE_LIBC) || !IS_ENABLED(CONFIG_COMMON_LIBC_EXIT)) {
		/* exit() only reaches k_exit() through the common libc exit path */
		ztest_test_skip();
		return;
	}

	struct sys_clone_args args = {
		.entry = spawn_entry_libc_exit,
		.thread = &child_c,
		.stack = child_stack_c,
		.stack_size = STATIC_PROC_STACK_SIZE,
		.prio = K_LOWEST_APPLICATION_THREAD_PRIO,
	};

	zassert_ok(sys_clone(&args, NULL));
	zassert_ok(k_waitpid(&child_c, NULL, &ws, 0, K_FOREVER));
	zassert_true(K_WIFEXITED(ws));
	zassert_equal(K_WEXITSTATUS(ws), 5);
}

#ifdef CONFIG_TEST_SHARED_DESCRIPTION
static void exit_only_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	k_exit(0);
}

static K_THREAD_STACK_DEFINE(shared_desc_stack, 1024);
static struct k_thread shared_desc_thread;
static K_SEM_DEFINE(shared_desc_done, 0, 1);

/* two children in turn: the second clone drains the descriptor table the first left behind */
static void shared_desc_worker(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	for (int i = 0; i < 2; i++) {
		int ws = -1;
		struct sys_clone_args args = {
			.entry = exit_only_entry,
			.thread = &child_a,
			.stack = child_stack_a,
			.stack_size = STATIC_PROC_STACK_SIZE,
			.prio = K_LOWEST_APPLICATION_THREAD_PRIO,
		};

		if ((sys_clone(&args, NULL) != 0) ||
		    (k_waitpid(&child_a, NULL, &ws, 0, K_FOREVER) != 0) ||
		    !K_WIFEXITED(ws)) {
			return;
		}
	}
	k_sem_give(&shared_desc_done);
}

/*
 * A process exits while another thread holds the lock of a description it shares, as a
 * blocking console read holds the console's: releasing its descriptor must not wait for it.
 */
ZTEST(kernel_process, test_exit_shared_description)
{
	const struct fd_op_vtable *vtable;
	struct k_mutex *lock = NULL;
	int ret;

	(void)zvfs_get_fd_obj_and_vtable(0, &vtable, &lock);
	zassert_not_null(lock);
	zassert_ok(k_mutex_lock(lock, K_NO_WAIT));
	k_sem_reset(&shared_desc_done);
	(void)k_thread_create(&shared_desc_thread, shared_desc_stack,
			      K_THREAD_STACK_SIZEOF(shared_desc_stack), shared_desc_worker, NULL,
			      NULL, NULL, K_LOWEST_APPLICATION_THREAD_PRIO, 0, K_NO_WAIT);
	ret = k_sem_take(&shared_desc_done, K_SECONDS(2));
	k_mutex_unlock(lock);
	zassert_ok(k_thread_join(&shared_desc_thread, K_SECONDS(2)));
	zassert_ok(ret, "the exit waited for the console description's lock");
}
#endif /* CONFIG_TEST_SHARED_DESCRIPTION */

#if defined(CONFIG_USERSPACE) && defined(CONFIG_ZVFS)
static const struct fd_op_vtable inherit_vtable;
static int inherit_obj[2];
static int inherit_usable_fd = -1;
static int inherit_hidden_fd = -1;

/* in kernel mode the descriptor calls see this process's own table, unchecked */
static void inherit_probe_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	if (zvfs_fcntl(inherit_usable_fd, ZVFS_F_GETFD, 0) < 0) {
		k_exit(1);
	}
	if (zvfs_fcntl(inherit_hidden_fd, ZVFS_F_GETFD, 0) >= 0) {
		k_exit(2);
	}
	k_exit(0);
}

/* a clone copies the descriptors its creator may use, and no others */
ZTEST(kernel_process, test_clone_inherits_usable_descriptors)
{
	int ws = -1;
	struct sys_clone_args args = {
		.entry = inherit_probe_entry,
		.thread = &child_a,
		.stack = child_stack_a,
		.stack_size = STATIC_PROC_STACK_SIZE,
		.prio = K_LOWEST_APPLICATION_THREAD_PRIO,
	};

	inherit_usable_fd = zvfs_reserve_fd();
	zassert_true(inherit_usable_fd >= 0);
	zvfs_finalize_fd(inherit_usable_fd, &inherit_obj[0], &inherit_vtable);
	inherit_hidden_fd = zvfs_reserve_fd();
	zassert_true(inherit_hidden_fd >= 0);
	zvfs_finalize_fd(inherit_hidden_fd, &inherit_obj[1], &inherit_vtable);
	/* as a kernel thread's descriptor sits in the boot table: present, not the creator's */
	k_object_access_revoke(zvfs_test_fd_entry_kobj(inherit_hidden_fd), k_current_get());

	zassert_ok(sys_clone(&args, NULL));
	zassert_ok(k_waitpid(&child_a, NULL, &ws, 0, K_FOREVER));
	zassert_true(K_WIFEXITED(ws));
	zassert_equal(K_WEXITSTATUS(ws), 0, "child status %d", K_WEXITSTATUS(ws));
	zassert_ok(zvfs_close(inherit_hidden_fd));
	zassert_ok(zvfs_close(inherit_usable_fd));
}
#endif /* CONFIG_USERSPACE && CONFIG_ZVFS */

ZTEST(kernel_process, test_spawn_invalid)
{
	struct sys_clone_args args = {0};

	zassert_equal(sys_clone(NULL, NULL), -EINVAL);
	zassert_equal(sys_clone(&args, NULL), -EINVAL);

	/* undefined flags are invalid; the fork model awaits its substrate */
	args.flags = BIT64(63);
	zassert_equal(sys_clone(&args, NULL), -EINVAL);
	args.flags = SYS_CLONE_VM_COPY;
	args.entry = NULL;
	zassert_equal(sys_clone(&args, NULL), -ENOTSUP);
	zassert_equal(sys_fork(NULL), -ENOTSUP);
}

#if (CONFIG_SYS_PROCESS_MAX >= 4) && (CONFIG_HEAP_MEM_POOL_SIZE > 0)
#define HEAP_KIDS 6

static K_THREAD_STACK_ARRAY_DEFINE(heap_stacks, HEAP_KIDS, STATIC_PROC_STACK_SIZE);
static struct k_thread heap_threads[HEAP_KIDS];
static K_SEM_DEFINE(heap_gate, 0, HEAP_KIDS);

static void heap_child_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	k_sem_take(&heap_gate, K_FOREVER);
	k_exit(0);
}

ZTEST(kernel_process, test_spawn_heap_growth)
{
	struct sys_clone_args args = {
		.entry = heap_child_entry,
		.stack_size = STATIC_PROC_STACK_SIZE,
		.prio = K_LOWEST_APPLICATION_THREAD_PRIO,
	};

	/* more concurrent processes than the static minimum: the tail is heap-grown */
	for (int i = 0; i < HEAP_KIDS; i++) {
		args.thread = &heap_threads[i];
		args.stack = heap_stacks[i];
		zassert_ok(sys_clone(&args, NULL), "spawn %d", i);
	}
	for (int i = 0; i < HEAP_KIDS; i++) {
		k_sem_give(&heap_gate);
	}
	for (int i = 0; i < HEAP_KIDS; i++) {
		int ws = 1;
		k_pid_t reaped = NULL;

		zassert_ok(k_waitpid(NULL, &reaped, &ws, 0, K_FOREVER));
		zassert_not_null(reaped);
		zassert_true(K_WIFEXITED(ws) && (K_WEXITSTATUS(ws) == 0));
	}
	zassert_equal(k_waitpid(NULL, NULL, NULL, 0, K_NO_WAIT), -ECHILD);
}
#endif /* CONFIG_SYS_PROCESS_MAX >= 4 && CONFIG_HEAP_MEM_POOL_SIZE > 0 */

static K_SEM_DEFINE(pgrp_gate, 0, 2);

static void pgrp_child_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	k_sem_take(&pgrp_gate, K_FOREVER);
	k_exit(0);
}

ZTEST(kernel_process, test_setpgid)
{
	k_pid_t child = &child_a;
	struct sys_clone_args args = {
		.entry = pgrp_child_entry,
		.thread = &child_a,
		.stack = child_stack_a,
		.stack_size = STATIC_PROC_STACK_SIZE,
		.prio = K_LOWEST_APPLICATION_THREAD_PRIO,
	};

	zassert_ok(sys_clone(&args, NULL));

	/* a spawned child inherits the caller's process group */
	zassert_equal(k_getpgid(child), k_getpgid(NULL));

	/* a NULL pgrp starts a new group led by the child, in its session */
	zassert_ok(sys_setpgid(child, NULL));
	zassert_not_equal(k_getpgid(child), k_getpgid(NULL));
	zassert_equal(sys_pgrp_id(k_getpgid(child)), sys_process_id(child));
	zassert_equal(k_getsid(child), k_getsid(NULL));

	/* joining the group it already leads is a no-op */
	zassert_ok(k_setpgid(child, k_getpgid(child)));
	zassert_equal(sys_pgrp_id(k_getpgid(child)), sys_process_id(child));

	/* a process that is neither the caller nor its child is not reachable */
	zassert_equal(sys_setpgid(sys_process_find(0), NULL), -ESRCH);

	/* a session leader cannot change its process group */
	zassert_equal(sys_setpgid(NULL, NULL), -EPERM);

	/* release and reap */
	k_sem_give(&pgrp_gate);
	zassert_ok(k_waitpid(child, NULL, NULL, 0, K_FOREVER));
}

#ifdef CONFIG_SIGNAL
/*
 * Each child blocks until it receives K_SIG_CHLD (default-ignore, so it never
 * terminates the thread asynchronously) and exits 0 only if it got the signal
 * the group fan-out was supposed to deliver. Consuming the signal also keeps the
 * shared signal slab from leaking an undelivered entry on exit.
 */
static void pgrp_sigwait_entry(void *p1, void *p2, void *p3)
{
	struct k_sig_set set;
	struct k_sig_info info;
	int ret = -1;
	int64_t deadline = k_uptime_get() + 5000;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	k_sig_emptyset(&set);
	k_sig_addset(&set, K_SIG_CHLD);

	/*
	 * Block K_SIG_CHLD so a fan-out delivered before this thread reaches
	 * k_sig_timedwait() stays pending (async delivery discards ignored
	 * signals) and is dequeued synchronously below.
	 */
	k_sig_mask(K_SIG_BLOCK, &set, NULL);

	do {
		ret = k_sig_timedwait(&set, &info, K_MSEC(100));
	} while ((ret < 0) && (k_uptime_get() < deadline));

	k_exit(ret == K_SIG_CHLD ? 0 : 1);
}


/* a pattern on the stack below the caller: what a callee leaves unset there is not zero */
static __noinline void stack_poison(void)
{
	volatile uint8_t junk[768];

	for (size_t i = 0; i < sizeof(junk); i++) {
		junk[i] = 0xa5;
	}
}

/* a member ignores the signal: it is discarded, and the group's wake-up wakes no one */
static void kill_pgrp_ignored(void)
{
	int ws = 1;
	struct k_sig_action ign = {.handler = K_SIG_IGN};
	struct k_sig_action dfl = {.handler = K_SIG_DFL};
	struct sys_clone_args args = {
		.entry = pgrp_sigwait_entry,
		.thread = &child_a,
		.stack = child_stack_a,
		.stack_size = STATIC_PROC_STACK_SIZE,
		.prio = K_LOWEST_APPLICATION_THREAD_PRIO,
	};

	/* the child is born ignoring K_SIG_USR2 */
	zassert_ok(k_sig_action(K_SIG_USR2, &ign, NULL));
	zassert_ok(sys_clone(&args, NULL));
	zassert_ok(k_sig_action(K_SIG_USR2, &dfl, NULL));
	zassert_ok(sys_setpgid(&child_a, NULL));

	stack_poison();
	zassert_ok(k_kill_pgrp(&child_a, K_SIG_USR2));
	/* and the group takes the next signal */
	zassert_ok(k_kill_pgrp(&child_a, K_SIG_CHLD));
	zassert_ok(k_waitpid(&child_a, NULL, &ws, 0, K_FOREVER));
	zassert_true(K_WIFEXITED(ws) && (K_WEXITSTATUS(ws) == 0), "member code=%d",
		     K_WEXITSTATUS(ws));
}

ZTEST(kernel_process, test_kill_pgrp)
{
	int wsa = 1;
	int wsb = 1;
	k_pid_t a = &child_a;
	k_pid_t b = &child_b;
	struct sys_clone_args args_a = {
		.entry = pgrp_sigwait_entry,
		.thread = &child_a,
		.stack = child_stack_a,
		.stack_size = STATIC_PROC_STACK_SIZE,
		.prio = K_LOWEST_APPLICATION_THREAD_PRIO,
	};
	struct sys_clone_args args_b = {
		.entry = pgrp_sigwait_entry,
		.thread = &child_b,
		.stack = child_stack_b,
		.stack_size = STATIC_PROC_STACK_SIZE,
		.prio = K_LOWEST_APPLICATION_THREAD_PRIO,
	};

	zassert_ok(sys_clone(&args_a, NULL));
	zassert_ok(sys_clone(&args_b, NULL));

	/* gather both children into a single new process group led by a */
	zassert_ok(sys_setpgid(a, NULL));
	k_pid_t grp = k_getpgid(a);

	zassert_ok(k_setpgid(b, grp));
	zassert_equal(k_getpgid(b), grp);
	zassert_equal(sys_pgrp_id(grp), sys_process_id(a));

	/* signal 0 checks the group exists and wakes no member */
	zassert_ok(k_kill_pgrp(grp, 0));

	/* fan-out delivers to one eligible thread of every group member */
	zassert_ok(k_kill_pgrp(grp, K_SIG_CHLD));

	/* the group variant reaps any child belonging to the group */
	zassert_ok(k_waitpid_pgrp(grp, NULL, &wsa, 0, K_FOREVER));
	zassert_ok(k_waitpid_pgrp(grp, NULL, &wsb, 0, K_FOREVER));
	zassert_true(K_WIFEXITED(wsa) && (K_WEXITSTATUS(wsa) == 0), "member a code=%d",
		     K_WEXITSTATUS(wsa));
	zassert_true(K_WIFEXITED(wsb) && (K_WEXITSTATUS(wsb) == 0), "member b code=%d",
		     K_WEXITSTATUS(wsb));

	kill_pgrp_ignored();
}

/*
 * A process whose leader blocks the signal but whose second thread does not:
 * k_kill() must deliver to the eligible (second) thread, not the leader.
 */
static K_SEM_DEFINE(elig_ready, 0, 1);
static ZTEST_BMEM volatile k_tid_t elig_recipient;
static ZTEST_BMEM volatile bool elig_handler_ran;

static void elig_handler(int sig, struct k_sig_info *info, void *ucontext)
{
	ARG_UNUSED(sig);
	ARG_UNUSED(info);
	ARG_UNUSED(ucontext);

	elig_recipient = k_current_get();
	elig_handler_ran = true;
}

static void elig_sibling(void *p1, void *p2, void *p3)
{
	struct k_sig_set set;
	struct k_sig_action action = {.handler = elig_handler};
	int64_t deadline = k_uptime_get() + 5000;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	/* this thread is willing to take K_SIG_USR1; the leader is not */
	k_sig_emptyset(&set);
	k_sig_addset(&set, K_SIG_USR1);
	k_sig_mask(K_SIG_UNBLOCK, &set, NULL);
	k_sig_action(K_SIG_USR1, &action, NULL);

	k_sem_give(&elig_ready);

	while (!elig_handler_ran && (k_uptime_get() < deadline)) {
		k_msleep(1);
	}

	action.handler = K_SIG_DFL;
	k_sig_action(K_SIG_USR1, &action, NULL);
	k_exit((elig_handler_ran && (elig_recipient == k_current_get())) ? 0 : 1);
}

static void elig_leader(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	/* the leader (a kernel thread) blocks all signals by default; spawn the
	 * sibling into this same process and then idle so it is never eligible
	 */
	k_thread_create(&child_b, child_stack_b, STATIC_PROC_STACK_SIZE, elig_sibling,
			NULL, NULL, NULL, K_LOWEST_APPLICATION_THREAD_PRIO, 0, K_NO_WAIT);
	k_sleep(K_FOREVER);
}

static volatile int unclaimed_seen;
static K_SEM_DEFINE(unclaimed_ready, 0, 1);

static void unclaimed_exit_leader(void *p1, void *p2, void *p3)
{
	struct k_sig_set set;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	/* an eligible target that exits before anything would claim the signal queued to it */
	k_sig_emptyset(&set);
	k_sig_addset(&set, K_SIG_USR1);
	(void)k_sig_mask(K_SIG_UNBLOCK, &set, NULL);
	k_sem_give(&unclaimed_ready);
	/* parked here with the signal queued: the killer takes the process down from outside */
	k_sleep(K_FOREVER);
}

static void unclaimed_probe_leader(void *p1, void *p2, void *p3)
{
	struct k_sig_set set;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	k_sig_emptyset(&set);
	k_sig_addset(&set, K_SIG_USR1);
	(void)k_sig_mask(K_SIG_UNBLOCK, &set, NULL);
	unclaimed_seen = k_sig_timedwait(&set, NULL, K_NO_WAIT);
	k_exit(0);
}

/* a signal a child never claimed does not reach the next child drawn on its thread object */
static void kill_unclaimed_reuse(void)
{
	int ws = 1;
	k_pid_t child = NULL;
	struct sys_clone_args pool = {
		.entry = unclaimed_exit_leader,
		.stack_size = STATIC_PROC_STACK_SIZE,
		.prio = K_LOWEST_APPLICATION_THREAD_PRIO,
	};

	zassert_ok(sys_clone(&pool, &child));
	zassert_ok(k_sem_take(&unclaimed_ready, K_SECONDS(5)));
	zassert_ok(k_kill(child, K_SIG_USR1));
	k_thread_abort(child);
	zassert_ok(k_waitpid(child, NULL, &ws, 0, K_FOREVER));

	unclaimed_seen = 0;
	pool.entry = unclaimed_probe_leader;
	zassert_ok(sys_clone(&pool, &child));
	zassert_ok(k_waitpid(child, NULL, &ws, 0, K_FOREVER));
	zassert_equal(unclaimed_seen, -EAGAIN,
		      "the previous child's signal reached its successor (%d; 0: it was terminated by it)",
		      unclaimed_seen);
}

static volatile bool stop_child_release;

/* a kernel thread that accepts the job-control signals: a delivery point every millisecond */
static void stop_child_entry(void *p1, void *p2, void *p3)
{
	struct k_sig_set set;
	int64_t deadline = k_uptime_get() + 5000;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	k_sig_emptyset(&set);
	k_sig_addset(&set, K_SIG_STOP);
	k_sig_addset(&set, K_SIG_CONT);
	(void)k_sig_mask(K_SIG_UNBLOCK, &set, NULL);

	while (!stop_child_release && (k_uptime_get() < deadline)) {
		k_msleep(1);
	}
	k_exit(0);
}

/* a stop and a continue, each reported once to the waiter asking for it */
static void kill_stop_continue(void)
{
	int ws = 0;
	k_pid_t child = &child_a;
	struct sys_clone_args args = {
		.entry = stop_child_entry,
		.thread = &child_a,
		.stack = child_stack_a,
		.stack_size = STATIC_PROC_STACK_SIZE,
		.prio = K_LOWEST_APPLICATION_THREAD_PRIO,
	};

	struct k_sig_set set;
	struct k_sig_info info;
	struct k_sig_action action = {.handler = K_SIG_DFL, .flags = K_SIG_SA_NOCLDSTOP};

	k_sig_emptyset(&set);
	k_sig_addset(&set, K_SIG_CHLD);
	while (k_sig_timedwait(&set, NULL, K_NO_WAIT) == K_SIG_CHLD) {
		/* notifications left by earlier children */
	}

	stop_child_release = false;
	zassert_ok(sys_clone(&args, NULL));
	zassert_ok(k_kill(child, K_SIG_STOP));
	zassert_ok(k_waitpid(child, NULL, &ws, K_PROCESS_WUNTRACED, K_SECONDS(5)));
	zassert_true(K_WIFSTOPPED(ws), "not stopped (0x%x)", ws);
	zassert_equal(K_WSTOPSIG(ws), K_SIG_STOP);
	/* the parent is told, as for an exit */
	zassert_equal(k_sig_timedwait(&set, &info, K_SECONDS(1)), K_SIG_CHLD);
	zassert_equal(info.code, K_SI_CLD_STOPPED);
	zassert_equal(info.pid, child);
	zassert_true(K_WIFSTOPPED(info.status) && (K_WSTOPSIG(info.status) == K_SIG_STOP));
	zassert_ok(k_kill(child, K_SIG_CONT));
	zassert_ok(k_waitpid(child, NULL, &ws, K_PROCESS_WCONTINUED, K_SECONDS(5)));
	zassert_true(K_WIFCONTINUED(ws), "not continued (0x%x)", ws);
	zassert_equal(k_sig_timedwait(&set, &info, K_SECONDS(1)), K_SIG_CHLD);
	zassert_equal(info.code, K_SI_CLD_CONTINUED);
	zassert_true(K_WIFCONTINUED(info.status));

	/* unless it asked not to be */
	zassert_ok(k_sig_action(K_SIG_CHLD, &action, NULL));
	zassert_ok(k_kill(child, K_SIG_STOP));
	zassert_ok(k_waitpid(child, NULL, &ws, K_PROCESS_WUNTRACED, K_SECONDS(5)));
	zassert_ok(k_kill(child, K_SIG_CONT));
	zassert_ok(k_waitpid(child, NULL, &ws, K_PROCESS_WCONTINUED, K_SECONDS(5)));
	zassert_equal(k_sig_timedwait(&set, &info, K_MSEC(100)), -EAGAIN,
		      "K_SIG_SA_NOCLDSTOP did not suppress the notification");
	action.flags = 0;
	zassert_ok(k_sig_action(K_SIG_CHLD, &action, NULL));

	stop_child_release = true;
	/* a wait for job events alone does not report the exit, nor consume it */
	zassert_equal(k_waitpid(child, NULL, &ws, K_PROCESS_WUNTRACED | K_PROCESS_WCONTINUED,
				K_MSEC(200)),
		      -EAGAIN);
	zassert_ok(k_waitpid(child, NULL, &ws, 0, K_SECONDS(5)));
	zassert_true(K_WIFEXITED(ws) && (K_WEXITSTATUS(ws) == 0), "0x%x", ws);
}

/*
 * The signals are generated around the child's first delivery point: before it on one
 * CPU, where the child runs only once the test thread blocks, and while it unblocks them
 * on several. CONT discards the pending stop signals, or voids the one the child claimed,
 * and KILL ends a stopped process.
 */
static void kill_stop_discard(void)
{
	int ws = 0;
	k_pid_t child = &child_a;
	struct sys_clone_args args = {
		.entry = stop_child_entry,
		.thread = &child_a,
		.stack = child_stack_a,
		.stack_size = STATIC_PROC_STACK_SIZE,
		.prio = K_LOWEST_APPLICATION_THREAD_PRIO,
	};

	stop_child_release = false;
	zassert_ok(sys_clone(&args, NULL));
	zassert_ok(k_kill(child, K_SIG_STOP));
	zassert_ok(k_kill(child, K_SIG_CONT));
	stop_child_release = true;
	zassert_ok(k_waitpid(child, NULL, &ws, 0, K_SECONDS(5)),
		   "the stop pending when CONT was generated was not discarded");
	zassert_true(K_WIFEXITED(ws), "0x%x", ws);

	stop_child_release = false;
	zassert_ok(sys_clone(&args, NULL));
	zassert_ok(k_kill(child, K_SIG_CONT));
	zassert_ok(k_kill(child, K_SIG_STOP));
	zassert_ok(k_waitpid(child, NULL, &ws, K_PROCESS_WUNTRACED, K_SECONDS(5)));
	zassert_true(K_WIFSTOPPED(ws), "not stopped (0x%x)", ws);
	zassert_ok(k_kill(child, K_SIG_KILL));
	zassert_ok(k_waitpid(child, NULL, &ws, 0, K_SECONDS(5)),
		   "KILL did not end the stopped process");
	zassert_true(K_WIFSIGNALED(ws) && (K_WTERMSIG(ws) == K_SIG_KILL), "0x%x", ws);
}

static K_THREAD_STACK_DEFINE(stop_member_stack, STATIC_PROC_STACK_SIZE);
static struct k_thread stop_member;
static volatile bool stop_member_suspended;

/* suspended, whatever else the thread was at: on several CPUs it may have gone to sleep first */
static bool thread_suspended(k_tid_t thread)
{
	char state[32];

	return strstr(k_thread_state_str(thread, state, sizeof(state)), "suspended") != NULL;
}

static void stop_member_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	k_sleep(K_FOREVER);
}

/* the leader suspends a member of its own before it takes the stop */
static void stop_leader_entry(void *p1, void *p2, void *p3)
{
	k_tid_t member = k_thread_create(&stop_member, stop_member_stack, STATIC_PROC_STACK_SIZE,
					 stop_member_entry, NULL, NULL, NULL,
					 K_LOWEST_APPLICATION_THREAD_PRIO, 0, K_NO_WAIT);

	k_thread_suspend(member);
	stop_member_suspended = true;
	stop_child_entry(p1, p2, p3);
}

/* a member the application suspended itself is not resumed by the continue */
static void kill_stop_suspended_member(void)
{
	int ws = 0;
	k_pid_t child = &child_a;
	struct sys_clone_args args = {
		.entry = stop_leader_entry,
		.thread = &child_a,
		.stack = child_stack_a,
		.stack_size = STATIC_PROC_STACK_SIZE,
		.prio = K_LOWEST_APPLICATION_THREAD_PRIO,
	};

	stop_child_release = false;
	stop_member_suspended = false;
	zassert_ok(sys_clone(&args, NULL));
	/* on several CPUs the leader runs at once: the stop comes after its suspend */
	zassert_true(WAIT_FOR(stop_member_suspended, USEC_PER_SEC, k_msleep(1)),
		     "the leader did not suspend its member");
	zassert_ok(k_kill(child, K_SIG_STOP));
	zassert_ok(k_waitpid(child, NULL, &ws, K_PROCESS_WUNTRACED, K_SECONDS(5)));
	zassert_true(K_WIFSTOPPED(ws), "not stopped (0x%x)", ws);
	zassert_true(thread_suspended(&stop_member), "the member is not suspended");
	zassert_ok(k_kill(child, K_SIG_CONT));
	zassert_ok(k_waitpid(child, NULL, &ws, K_PROCESS_WCONTINUED, K_SECONDS(5)));
	zassert_true(K_WIFCONTINUED(ws), "not continued (0x%x)", ws);
	zassert_true(thread_suspended(&stop_member), "the continue resumed the suspended member");
	stop_child_release = true;
	zassert_ok(k_waitpid(child, NULL, &ws, 0, K_SECONDS(5)));
	zassert_true(K_WIFEXITED(ws) && (K_WEXITSTATUS(ws) == 0), "0x%x", ws);
}

/*
 * A storm of stops and continues from another CPU lands stops on a child that is in the
 * middle of taking one; a full queue is fine, the storm only has to keep going.
 */
static void kill_stop_storm(void)
{
	int ws = 0;
	int ret;
	k_pid_t child = &child_a;
	struct sys_clone_args args = {
		.entry = stop_child_entry,
		.thread = &child_a,
		.stack = child_stack_a,
		.stack_size = STATIC_PROC_STACK_SIZE,
		.prio = K_LOWEST_APPLICATION_THREAD_PRIO,
	};

	stop_child_release = false;
	zassert_ok(sys_clone(&args, NULL));
	for (int i = 0; i < 10000; i++) {
		ret = k_kill(child, K_SIG_STOP);
		zassert_true((ret == 0) || (ret == -EAGAIN), "STOP: %d", ret);
		ret = k_kill(child, K_SIG_CONT);
		zassert_true((ret == 0) || (ret == -EAGAIN), "CONT: %d", ret);
	}
	/* the storm's SIGCHLDs may still fill the queue: a continue does not need a slot */
	ret = k_kill(child, K_SIG_CONT);
	zassert_true((ret == 0) || (ret == -EAGAIN), "the last CONT: %d", ret);
	stop_child_release = true;
	zassert_ok(k_waitpid(child, NULL, &ws, 0, K_SECONDS(5)));
	zassert_true(K_WIFEXITED(ws), "0x%x", ws);
}

static K_THREAD_STACK_DEFINE(waiter_stack, STATIC_PROC_STACK_SIZE);
static struct k_thread waiter_thread;
static K_SEM_DEFINE(waiter_ready, 0, 1);
static K_SEM_DEFINE(waiter_event, 0, 8);
static int waiter_history[8];
static volatile int waiter_n;
static volatile int waiter_chld_handled;

static void waiter_chld_handler(int sig, struct k_sig_info *info, void *context)
{
	ARG_UNUSED(sig);
	ARG_UNUSED(info);
	ARG_UNUSED(context);
	waiter_chld_handled++;
}

/*
 * In the test process, accepting and handling K_SIG_CHLD: reports every state
 * change of its child. The handled signal does not hide the state change that
 * generated it from the wait.
 */
static void waiter_entry(void *p1, void *p2, void *p3)
{
	struct k_sig_action act = {.handler = waiter_chld_handler, .flags = K_SIG_SA_SIGINFO};
	struct k_sig_action old;
	struct k_sig_set set;
	int ws = 0;
	int ret;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	(void)k_sig_action(K_SIG_CHLD, &act, &old);
	k_sig_emptyset(&set);
	k_sig_addset(&set, K_SIG_CHLD);
	(void)k_sig_mask(K_SIG_UNBLOCK, &set, NULL);
	k_sem_give(&waiter_ready);
	for (;;) {
		ret = k_waitpid((k_pid_t)p1, NULL, &ws,
				K_PROCESS_WEXITED | K_PROCESS_WUNTRACED | K_PROCESS_WCONTINUED,
				K_SECONDS(5));
		if (ret == -EINTR) {
			continue;
		}
		if (ret != 0) {
			break;
		}
		(void)k_sig_timedwait(&set, NULL, K_NO_WAIT);
		if (waiter_n < (int)ARRAY_SIZE(waiter_history)) {
			waiter_history[waiter_n] = ws;
		}
		waiter_n++;
		k_sem_give(&waiter_event);
		if (K_WIFEXITED(ws) || K_WIFSIGNALED(ws)) {
			break;
		}
	}
	(void)k_sig_action(K_SIG_CHLD, &old, NULL);
}

/*
 * The sender and the waiter share a priority. On one CPU a continue wakes the waiter
 * and the sender does not resume until the waiter has reported it; a stop generated
 * before the report would take its place (as on Linux), so on several CPUs the report
 * is taken before the next stop.
 */
static void kill_continue_observed(void)
{
	k_pid_t child = &child_a;
	struct sys_clone_args args = {
		.entry = stop_child_entry,
		.thread = &child_a,
		.stack = child_stack_a,
		.stack_size = STATIC_PROC_STACK_SIZE,
		.prio = 0,
	};
	int prio = k_thread_priority_get(k_current_get());

	waiter_n = 0;
	waiter_chld_handled = 0;
	stop_child_release = false;
	zassert_ok(sys_clone(&args, NULL));
	k_thread_create(&waiter_thread, waiter_stack, STATIC_PROC_STACK_SIZE, waiter_entry, child,
			NULL, NULL, 0, 0, K_NO_WAIT);
	zassert_ok(k_sem_take(&waiter_ready, K_SECONDS(1)));
	k_thread_priority_set(k_current_get(), 0);

	zassert_ok(k_kill(child, K_SIG_STOP));
	zassert_ok(k_sem_take(&waiter_event, K_SECONDS(1)));
	zassert_ok(k_kill(child, K_SIG_CONT));
	if (CONFIG_MP_MAX_NUM_CPUS == 1) {
		zassert_equal(waiter_n, 2, "the sender resumed before the waiter saw the continue");
	}
	zassert_ok(k_sem_take(&waiter_event, K_SECONDS(1)));
	zassert_ok(k_kill(child, K_SIG_STOP));
	zassert_ok(k_sem_take(&waiter_event, K_SECONDS(1)));
	zassert_ok(k_kill(child, K_SIG_CONT));
	zassert_ok(k_sem_take(&waiter_event, K_SECONDS(1)));
	stop_child_release = true;
	zassert_ok(k_sem_take(&waiter_event, K_SECONDS(5)));
	k_thread_priority_set(k_current_get(), prio);
	zassert_ok(k_thread_join(&waiter_thread, K_SECONDS(1)));

	zassert_equal(waiter_n, 5, "%d reports", waiter_n);
	zassert_true(waiter_chld_handled > 0, "the waiter's K_SIG_CHLD handler never ran");
	zassert_true(K_WIFSTOPPED(waiter_history[0]), "0x%x", waiter_history[0]);
	zassert_true(K_WIFCONTINUED(waiter_history[1]), "0x%x", waiter_history[1]);
	zassert_true(K_WIFSTOPPED(waiter_history[2]), "0x%x", waiter_history[2]);
	zassert_true(K_WIFCONTINUED(waiter_history[3]), "0x%x", waiter_history[3]);
	zassert_true(K_WIFEXITED(waiter_history[4]), "0x%x", waiter_history[4]);
}

static void storm_child_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);
	k_exit(0);
}

/*
 * Children that exit the moment they run while their parent signals them: on
 * two CPUs the exit's halt and the signal's wake-up meet, each holding one of
 * the scheduler lock and process_lock.
 */
static void kill_exit_storm(void)
{
	k_pid_t child = &child_a;
	struct sys_clone_args args = {
		.entry = storm_child_entry,
		.thread = &child_a,
		.stack = child_stack_a,
		.stack_size = STATIC_PROC_STACK_SIZE,
		.prio = 0,
	};
	int prio = k_thread_priority_get(k_current_get());

	k_thread_priority_set(k_current_get(), 0);
	for (int i = 0; i < 64; i++) {
		zassert_ok(sys_clone(&args, NULL));
		(void)k_kill(child, K_SIG_CONT);
		(void)k_kill(child, K_SIG_STOP);
		(void)k_kill(child, K_SIG_CONT);
		zassert_ok(k_waitpid(child, NULL, NULL, 0, K_SECONDS(5)), "round %d", i);
	}
	/* a kill that lands on the exit itself: the exit runs once, the status is either's */
	for (int i = 0; i < 64; i++) {
		int ws = -1;

		zassert_ok(sys_clone(&args, NULL));
		zassert_ok(k_kill(child, K_SIG_KILL));
		zassert_ok(k_waitpid(child, NULL, &ws, 0, K_SECONDS(5)), "kill round %d", i);
		zassert_true((K_WIFEXITED(ws) && (K_WEXITSTATUS(ws) == 0)) ||
			     (K_WIFSIGNALED(ws) && (K_WTERMSIG(ws) == K_SIG_KILL)),
			     "kill round %d status 0x%x", i, ws);
	}
	/*
	 * A stop and a continue before the kill, the parent's delay swept so that on two CPUs
	 * the stop meets the exit in every phase: a stop that lands on an exiting process halts
	 * nothing, so the continue has nothing to resume and the exit completes.
	 */
	for (int i = 0; i < 64; i++) {
		int ws = -1;

		zassert_ok(sys_clone(&args, NULL));
		k_busy_wait(i);
		(void)k_kill(child, K_SIG_STOP);
		(void)k_kill(child, K_SIG_CONT);
		zassert_ok(k_kill(child, K_SIG_KILL));
		zassert_ok(k_waitpid(child, NULL, &ws, 0, K_SECONDS(5)), "stop round %d", i);
		zassert_true((K_WIFEXITED(ws) && (K_WEXITSTATUS(ws) == 0)) ||
			     (K_WIFSIGNALED(ws) && (K_WTERMSIG(ws) == K_SIG_KILL)),
			     "stop round %d status 0x%x", i, ws);
	}
	k_thread_priority_set(k_current_get(), prio);
}

/* a kernel thread that lets the kill through, asleep in the kernel: the kill reaches it there */
static void sleep_child_entry(void *p1, void *p2, void *p3)
{
	struct k_sig_set set;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	k_sig_emptyset(&set);
	k_sig_addset(&set, K_SIG_KILL);
	(void)k_sig_mask(K_SIG_UNBLOCK, &set, NULL);
	k_sleep(K_SECONDS(10));
	k_exit(0);
}

/* K_SIG_KILL ends a process whose member sleeps in the kernel; its exit takes no further signal */
static void kill_sleeping_member(void)
{
	int ws = 0;
	k_pid_t child = &child_a;
	struct sys_clone_args args = {
		.entry = sleep_child_entry,
		.thread = &child_a,
		.stack = child_stack_a,
		.stack_size = STATIC_PROC_STACK_SIZE,
		.prio = K_LOWEST_APPLICATION_THREAD_PRIO,
	};

	zassert_ok(sys_clone(&args, NULL));
	k_msleep(50);
	zassert_ok(k_kill(child, K_SIG_KILL));
	zassert_ok(k_waitpid(child, NULL, &ws, 0, K_SECONDS(5)), "the sleeping child lives on");
	zassert_true(K_WIFSIGNALED(ws) && (K_WTERMSIG(ws) == K_SIG_KILL), "status 0x%x", ws);
}

ZTEST(kernel_process, test_kill)
{
	int ws = 1;
	k_pid_t child = &child_a;
	struct sys_clone_args args = {
		.entry = elig_leader,
		.thread = &child_a,
		.stack = child_stack_a,
		.stack_size = STATIC_PROC_STACK_SIZE,
		.prio = K_LOWEST_APPLICATION_THREAD_PRIO,
	};

	/* existence checks: self (explicit and NULL), a bogus handle, a zombie */
	zassert_ok(k_kill(k_getpid(), 0));
	zassert_ok(k_kill(NULL, 0));
	zassert_equal(k_kill((k_pid_t)(uintptr_t)0x4, 0), -ESRCH);
	/* zombies exist until reaped: a signal to one is discarded, not refused */
	zassert_ok(k_kill(proc_exits, 0));
	zassert_ok(k_kill(proc_exits, K_SIG_USR1));
	if (IS_ENABLED(CONFIG_SIGNAL)) {
		zassert_ok(k_sig_queue(proc_exits, K_SIG_USR1, (union k_sig_val){.sival_int = 1},
				       K_SIG_SCOPE_PROCESS));
	}

	/* eligible-thread delivery: leader blocks USR1, sibling accepts it */
	elig_handler_ran = false;
	elig_recipient = NULL;
	zassert_ok(sys_clone(&args, NULL));
	zassert_ok(k_sem_take(&elig_ready, K_SECONDS(5)));

	zassert_ok(k_kill(child, K_SIG_USR1));

	zassert_ok(k_waitpid(child, NULL, &ws, 0, K_FOREVER));
	zassert_true(K_WIFEXITED(ws) && (K_WEXITSTATUS(ws) == 0),
		     "signal was not delivered to the eligible non-leader thread (code=%d)",
		     K_WEXITSTATUS(ws));
	/* the process handle is the leader's handle */
	zassert_not_equal(elig_recipient, child,
			  "signal was delivered to the leader, not the eligible thread");

	kill_sleeping_member();

	if (IS_ENABLED(CONFIG_PROCESS_STOP)) {
		kill_stop_continue();
		kill_stop_discard();
		kill_stop_suspended_member();
		kill_continue_observed();
		kill_exit_storm();
		kill_stop_storm();
	}

	if (IS_ENABLED(CONFIG_SYS_THREAD)) {
		kill_unclaimed_reuse();
	}
}

ZTEST(kernel_process, test_kill_all)
{
	int ws = 1;
	k_pid_t child = &child_a;
	struct sys_clone_args args = {
		.entry = elig_leader,
		.thread = &child_a,
		.stack = child_stack_a,
		.stack_size = STATIC_PROC_STACK_SIZE,
		.prio = K_LOWEST_APPLICATION_THREAD_PRIO,
	};

	/*
	 * Broadcast excludes the caller's process and the reserved records.
	 * Other test processes (static topology members, unreaped boot-time
	 * processes) may or may not be alive here, so only the error space of
	 * the existence probe is fixed.
	 */
	int probe = k_kill_all(0);

	zassert_true((probe == 0) || (probe == -ESRCH), "k_kill_all(0) returned %d", probe);

	elig_handler_ran = false;
	elig_recipient = NULL;
	zassert_ok(sys_clone(&args, NULL));
	zassert_ok(k_sem_take(&elig_ready, K_SECONDS(5)));

	/* with another process alive, existence and delivery both succeed */
	zassert_ok(k_kill_all(0));
	zassert_ok(k_kill_all(K_SIG_USR1));

	zassert_ok(k_waitpid(child, NULL, &ws, 0, K_FOREVER));
	zassert_true(K_WIFEXITED(ws) && (K_WEXITSTATUS(ws) == 0),
		     "broadcast did not reach the eligible non-leader thread (code=%d)",
		     K_WEXITSTATUS(ws));
	zassert_not_equal(elig_recipient, child,
			  "broadcast was delivered to the leader, not the eligible thread");
}
#endif /* CONFIG_SIGNAL */

#ifdef CONFIG_SIGNAL

#define SIGCHLD_OK	   0x51
#define SIGCHLD_BAD_SPAWN  0x52
#define SIGCHLD_BAD_WAIT   0x53
#define SIGCHLD_BAD_INFO   0x54

/*
 * K_SIG_CHLD is delivered to an eligible thread of the parent process, so the
 * assertions run inside a spawned parent process; the result is reported
 * through the parent's own exit status.
 */
static void sig_parent_entry(void *p1, void *p2, void *p3)
{
	int ws;
	struct k_sig_set set;
	struct k_sig_info info;
	k_pid_t child = &child_b;
	struct sys_clone_args args = {
		.entry = spawn_entry_exit,
		.p1 = (void *)(intptr_t)9,
		.thread = &child_b,
		.stack = child_stack_b,
		.stack_size = STATIC_PROC_STACK_SIZE,
		.prio = K_LOWEST_APPLICATION_THREAD_PRIO,
	};

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	k_sig_emptyset(&set);
	k_sig_addset(&set, K_SIG_CHLD);

	if (sys_clone(&args, NULL) != 0) {
		k_exit(SIGCHLD_BAD_SPAWN);
	}

	{
		/*
		 * k_sig_timedwait() can return before its full timeout when no
		 * signal is queued yet; poll in finite chunks as the POSIX
		 * sigwait() implementation does.
		 */
		int ret;
		int64_t deadline = k_uptime_get() + 5000;

		do {
			ret = k_sig_timedwait(&set, &info, K_MSEC(100));
		} while ((ret < 0) && (k_uptime_get() < deadline));

		if (ret != K_SIG_CHLD) {
			k_exit(SIGCHLD_BAD_WAIT);
		}
	}

	if ((info.signo != K_SIG_CHLD) || (info.code != K_SI_CLD_EXITED) ||
	    (info.pid != child) || !K_WIFEXITED(info.status) ||
	    (K_WEXITSTATUS(info.status) != 9)) {
		k_exit(SIGCHLD_BAD_INFO);
	}

	/* the child is still reapable after notification */
	if (k_waitpid(child, NULL, &ws, 0, K_FOREVER) != 0) {
		k_exit(SIGCHLD_BAD_WAIT);
	}

	k_exit(SIGCHLD_OK);
}

ZTEST(kernel_process, test_sigchld)
{
	int ws = 0;
	struct sys_clone_args args = {
		.entry = sig_parent_entry,
		.thread = &child_a,
		.stack = child_stack_a,
		.stack_size = STATIC_PROC_STACK_SIZE,
		.prio = K_LOWEST_APPLICATION_THREAD_PRIO,
	};

	zassert_ok(sys_clone(&args, NULL));
	zassert_ok(k_waitpid(&child_a, NULL, &ws, 0, K_FOREVER));
	zassert_true(K_WIFEXITED(ws));
	zassert_equal(K_WEXITSTATUS(ws), SIGCHLD_OK, "parent reported 0x%x", K_WEXITSTATUS(ws));
}

/* reap retires an unclaimed CHLD notification: no signal-queue slot may leak */
static void waitpid_chld_drop(void)
{
	int ret;
	int ws = 0;
	struct k_sig_set set;
	struct k_sig_info info;
	int64_t deadline;
	struct sys_clone_args args = {
		.entry = spawn_entry_exit,
		.p1 = (void *)(intptr_t)1,
		.thread = &child_a,
		.stack = child_stack_a,
		.stack_size = STATIC_PROC_STACK_SIZE,
		.prio = K_LOWEST_APPLICATION_THREAD_PRIO,
	};

	k_sig_emptyset(&set);
	k_sig_addset(&set, K_SIG_CHLD);

	for (int i = 0; i < CONFIG_SIGNAL_QUEUE_SIZE + 2; ++i) {
		zassert_ok(sys_clone(&args, NULL));
		/* let the child exit and the notifier queue its CHLD first */
		k_sleep(K_MSEC(20));
		zassert_ok(k_waitpid(&child_a, NULL, NULL, 0, K_FOREVER));
	}

	/*
	 * A later notification still finds a queue slot, and the first claim is
	 * that fresh notification: reap left no stale entries to claim instead.
	 */
	args.p1 = (void *)(intptr_t)42;
	zassert_ok(sys_clone(&args, NULL));
	deadline = k_uptime_get() + 5000;
	do {
		ret = k_sig_timedwait(&set, &info, K_MSEC(100));
	} while ((ret < 0) && (k_uptime_get() < deadline));
	zassert_equal(ret, K_SIG_CHLD);
	zassert_equal(info.pid, &child_a);
	zassert_true(K_WIFEXITED(info.status));
	zassert_equal(K_WEXITSTATUS(info.status), 42);
	zassert_ok(k_waitpid(&child_a, NULL, &ws, 0, K_FOREVER));
	zassert_true(K_WIFEXITED(ws));
}

static volatile k_pid_t chld_seen_pid;
static volatile int chld_seen_id;
static volatile int chld_seen_status;

static void chld_handler(int sig, struct k_sig_info *info, void *ucontext)
{
	ARG_UNUSED(sig);
	ARG_UNUSED(ucontext);

	chld_seen_pid = info->pid;
	chld_seen_id = info->child_id;
	chld_seen_status = info->status;
}

/* a handled notification outlives the reap: the handler runs after k_waitpid() */
static void waitpid_chld_handled(void)
{
	int id;
	int ws = 0;
	struct k_sig_set set;
	struct k_sig_action action = {.handler = chld_handler};
	struct sys_clone_args args = {
		.entry = spawn_entry_exit,
		.p1 = (void *)(intptr_t)7,
		.thread = &child_a,
		.stack = child_stack_a,
		.stack_size = STATIC_PROC_STACK_SIZE,
		.prio = K_LOWEST_APPLICATION_THREAD_PRIO,
	};

	k_sig_emptyset(&set);
	k_sig_addset(&set, K_SIG_CHLD);
	zassert_ok(k_sig_action(K_SIG_CHLD, &action, NULL));
	zassert_ok(k_sig_mask(K_SIG_UNBLOCK, &set, NULL));
	chld_seen_pid = NULL;

	zassert_ok(sys_clone(&args, NULL));
	id = sys_process_id(&child_a);
	zassert_true(id > 0);
	zassert_ok(k_waitpid(&child_a, NULL, &ws, 0, K_FOREVER));
	zassert_true(K_WIFEXITED(ws) && (K_WEXITSTATUS(ws) == 7), "0x%x", ws);
	/* a delivery point for a kernel thread */
	k_msleep(1);
	zassert_equal(chld_seen_pid, &child_a, "the reap discarded the pending K_SIG_CHLD");
	/* the number was captured at generation: the handle is retired by now */
	zassert_equal(chld_seen_id, id, "%d != %d", chld_seen_id, id);
	zassert_true(K_WIFEXITED(chld_seen_status) && (K_WEXITSTATUS(chld_seen_status) == 7),
		     "0x%x", chld_seen_status);

	action.handler = K_SIG_DFL;
	zassert_ok(k_sig_action(K_SIG_CHLD, &action, NULL));
	zassert_ok(k_sig_mask(K_SIG_BLOCK, &set, NULL));
}
#endif /* CONFIG_SIGNAL */

#ifdef CONFIG_PROCESS_INIT
static K_SEM_DEFINE(init_ran, 0, 1);
static volatile k_pid_t init_self;
static volatile k_pid_t init_parent;

void z_process_init_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	init_self = k_getpid();
	init_parent = k_getppid();
	k_sem_give(&init_ran);

	k_sleep(K_FOREVER);
}

ZTEST(kernel_process, test_init_process)
{
	zassert_ok(k_sem_take(&init_ran, K_SECONDS(5)), "init thread did not run");

	/* the init thread runs in the init process (pid 1), parented by idle */
	zassert_equal(init_self, sys_process_find(1));
	zassert_equal(sys_process_id(init_self), 1);
	zassert_equal(init_parent, sys_process_find(0));
}
#endif /* CONFIG_PROCESS_INIT */

K_SESSION_DEFINE(topo_session, topo_proc);
K_PROCESS_GROUP_DEFINE(topo_group, &topo_session, topo_proc);
K_PROCESS_GROUP_DEFINE(topo_group2, &topo_session, topo_proc3);

static K_SEM_DEFINE(topo_proc_ran, 0, 3);
static K_SEM_DEFINE(topo_thread_ran, 0, 2);
static volatile k_pid_t topo_seen_pgrp;
static volatile k_pid_t topo_seen_session;
static volatile k_pid_t topo_thread_pid;
static volatile k_pid_t topo_thread2_pid;

static void topo_proc_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	if (p1 != NULL) {
		topo_seen_pgrp = k_getpgid(NULL);
		topo_seen_session = k_getsid(NULL);
	}
	k_sem_give(&topo_proc_ran);
	k_sleep(K_FOREVER);
}

static void topo_thread_entry(void *p1, void *p2, void *p3)
{
	volatile k_pid_t *out = p1;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	*out = k_getpid();
	k_sem_give(&topo_thread_ran);
	k_sleep(K_FOREVER);
}

K_PROCESS_DEFINE_EXT(topo_proc, &topo_group, STATIC_PROC_STACK_SIZE, topo_proc_entry,
		     (void *)1, NULL, NULL, K_LOWEST_APPLICATION_THREAD_PRIO, 0, 0);
K_PROCESS_DEFINE_EXT(topo_proc2, &topo_group, STATIC_PROC_STACK_SIZE, topo_proc_entry, NULL,
		     NULL, NULL, K_LOWEST_APPLICATION_THREAD_PRIO, 0, 0);
K_PROCESS_DEFINE_EXT(topo_proc3, &topo_group2, STATIC_PROC_STACK_SIZE, topo_proc_entry, NULL,
		     NULL, NULL, K_LOWEST_APPLICATION_THREAD_PRIO, 0, 0);
K_THREAD_DEFINE_EXT(topo_thread, topo_proc, STATIC_PROC_STACK_SIZE, topo_thread_entry,
		    (void *)&topo_thread_pid, NULL, NULL, K_LOWEST_APPLICATION_THREAD_PRIO, 0, 0);
K_THREAD_DEFINE_EXT(topo_thread2, topo_proc, STATIC_PROC_STACK_SIZE, topo_thread_entry,
		    (void *)&topo_thread2_pid, NULL, NULL, K_LOWEST_APPLICATION_THREAD_PRIO, 0, 0);

ZTEST(kernel_process, test_static_topology)
{
	for (int i = 0; i < 3; i++) {
		zassert_ok(k_sem_take(&topo_proc_ran, K_SECONDS(5)));
	}
	for (int i = 0; i < 2; i++) {
		zassert_ok(k_sem_take(&topo_thread_ran, K_SECONDS(5)));
	}

	/* the process was placed in the statically defined group and session, which it leads */
	zassert_equal(topo_seen_pgrp, topo_proc);
	zassert_equal(topo_seen_session, topo_proc);
	zassert_equal(k_getpgid(topo_proc), topo_proc);
	zassert_equal(k_getsid(topo_proc), topo_proc);
	zassert_equal(topo_group.leader, topo_proc);
	zassert_equal(topo_session.leader, topo_proc);

	/* two processes share the first group; the second group holds (and is led by) the third */
	zassert_equal(k_getpgid(topo_proc2), topo_proc);
	zassert_equal(k_getpgid(topo_proc3), topo_proc3);
	zassert_not_equal(k_getpgid(topo_proc2), k_getpgid(topo_proc3));

	/* both groups belong to the one statically defined session */
	zassert_equal(k_getsid(topo_proc2), topo_proc);
	zassert_equal(k_getsid(topo_proc3), topo_proc);

	/* both statically defined member threads joined topo_proc, not their creator */
	zassert_equal(topo_thread_pid, topo_proc);
	zassert_equal(topo_thread2_pid, topo_proc);
	zassert_equal(sys_process_id(topo_thread), sys_process_id(topo_proc));
	zassert_equal(sys_process_id(topo_thread2), sys_process_id(topo_proc));

	/* a group or session is numbered after its declared leader, as a pgid is a pid */
	int p1 = sys_process_id(topo_proc);
	int p3 = sys_process_id(topo_proc3);

	zassert_equal(sys_pgrp_id(k_getpgid(topo_proc)), p1);
	zassert_equal(sys_pgrp_id(k_getpgid(topo_proc2)), p1);
	zassert_equal(sys_pgrp_id(k_getpgid(topo_proc3)), p3);
	zassert_equal(sys_session_id(k_getsid(topo_proc)), p1);
	zassert_equal(sys_pgrp_find(p3), topo_proc3);
	zassert_equal(sys_session_find(p1), topo_proc);
}

static struct k_process pi_record;
static struct k_process pi_record2;

ZTEST(kernel_process, test_k_clone)
{
	int ws = 0;
	k_tid_t child = NULL;
	k_pid_t seen = NULL;
	struct k_clone_args args = {
		.entry = spawn_entry_exit,
		.p1 = (void *)(intptr_t)9,
		.thread = &child_a,
		.stack = child_stack_a,
		.stack_size = STATIC_PROC_STACK_SIZE,
		.prio = K_LOWEST_APPLICATION_THREAD_PRIO,
		.process = &pi_record,
	};
	struct k_clone_args bad;

	zassert_equal(k_clone(NULL, NULL), -EINVAL);
	bad = args;
	bad.entry = NULL;
	zassert_equal(k_clone(&bad, NULL), -EINVAL);
	bad = args;
	bad.flags = K_CLONE_THREAD;
	/* the thread tier and a process record are mutually exclusive */
	zassert_equal(k_clone(&bad, NULL), -EINVAL);
	bad = args;
	bad.process = NULL;
	zassert_equal(k_clone(&bad, NULL), -EINVAL);

	/* new process from caller-provided record, thread, and stack: no allocation */
	zassert_ok(k_clone(&args, &child));
	zassert_equal(child, &child_a);
	zassert_ok(k_waitpid(child, NULL, &ws, 0, K_FOREVER));
	zassert_true(K_WIFEXITED(ws));
	zassert_equal(K_WEXITSTATUS(ws), 9);

	/* thread tier, paused: the new thread is a member of this process */
	bad = (struct k_clone_args){
		.flags = K_CLONE_THREAD | K_CLONE_PAUSED,
		.entry = child_thread_entry,
		.p1 = &seen,
		.thread = &child_b,
		.stack = child_stack_b,
		.stack_size = STATIC_PROC_STACK_SIZE,
		.prio = K_LOWEST_APPLICATION_THREAD_PRIO,
	};
#ifdef CONFIG_SIGNAL
	/* a kernel caller's explicit mask is honored verbatim, KILL included */
	struct k_sig_set fill;

	k_sig_fillset(&fill);
	bad.sigmask = &fill;
#endif /* CONFIG_SIGNAL */
	zassert_ok(k_clone(&bad, &child));
	zassert_equal(child, &child_b);
#ifdef CONFIG_SIGNAL
	zassert_equal(k_sig_ismember(&child->base.sig.mask, K_SIG_KILL), 1);
	zassert_equal(k_sig_ismember(&child->base.sig.mask, K_SIG_STOP), 1);
#endif /* CONFIG_SIGNAL */
	k_thread_start(child);
	zassert_ok(k_thread_join(child, K_SECONDS(5)));
	zassert_equal(seen, k_getpid());
}
static volatile k_pid_t pi_seen_pid_a;
static volatile k_pid_t pi_seen_pid_b;

static void pi_entry_exit(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	pi_seen_pid_a = k_getpid();
	k_exit((int)(intptr_t)p1);
}

static void pi_entry_wait(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	pi_seen_pid_b = k_getpid();
	k_sleep(K_FOREVER);
}

static void process_init_invalid(void)
{
	k_tid_t list[1] = {NULL};

	zassert_equal(k_process_init(NULL, list, 1), -EINVAL);
	zassert_equal(k_process_init(&pi_record, NULL, 1), -EINVAL);
	zassert_equal(k_process_init(&pi_record, list, 0), -EINVAL);
	zassert_equal(k_process_init(&pi_record, list, 1), -EINVAL);
}

static void process_init_two_threads(void)
{
	int ws = 0;
	k_tid_t list[2];

	list[0] = k_thread_create(&child_a, child_stack_a, STATIC_PROC_STACK_SIZE, pi_entry_exit,
				  (void *)(intptr_t)5, NULL, NULL,
				  K_LOWEST_APPLICATION_THREAD_PRIO, 0, K_FOREVER);
	list[1] = k_thread_create(&child_b, child_stack_b, STATIC_PROC_STACK_SIZE, pi_entry_wait,
				  NULL, NULL, NULL, K_LOWEST_APPLICATION_THREAD_PRIO, 0,
				  K_FOREVER);

	/* caller-provided record: the kernel initializes, callers allocate */
	zassert_ok(k_process_init(&pi_record, list, 2));

	/* re-initializing a busy record, or reusing a busy leader, errors */
	zassert_equal(k_process_init(&pi_record, list, 2), -EBUSY);
	zassert_equal(k_process_init(&pi_record2, list, 1), -EBUSY);

	/* both listed threads are members and observe the leader handle as pid */
	pi_seen_pid_b = NULL;
	k_thread_start(list[1]);
	/* b records its pid before a's k_exit() can abort it */
	while (pi_seen_pid_b == NULL) {
		k_msleep(1);
	}
	k_thread_start(list[0]);
	zassert_ok(k_waitpid(list[0], NULL, &ws, 0, K_FOREVER));
	zassert_true(K_WIFEXITED(ws));
	zassert_equal(K_WEXITSTATUS(ws), 5);
	zassert_equal(pi_seen_pid_a, list[0]);
	zassert_equal(pi_seen_pid_b, list[0]);
}

static void process_init_reuse(void)
{
	int ws = 0;
	k_tid_t tid = k_thread_create(&child_a, child_stack_a, STATIC_PROC_STACK_SIZE,
				      pi_entry_exit, (void *)(intptr_t)6, NULL, NULL,
				      K_LOWEST_APPLICATION_THREAD_PRIO, 0, K_FOREVER);

	/* a reaped record and a reaped leader are both reusable */
	zassert_ok(k_process_init(&pi_record, &tid, 1));
	k_thread_start(tid);
	zassert_ok(k_waitpid(tid, NULL, &ws, 0, K_FOREVER));
	zassert_true(K_WIFEXITED(ws));
	zassert_equal(K_WEXITSTATUS(ws), 6);
}

ZTEST(kernel_process, test_process_init)
{
	process_init_invalid();
	process_init_two_threads();
	process_init_reuse();
}

static K_SEM_DEFINE(pgi_gate, 0, 1);
static struct k_process_group pgi_cell;
static struct k_process_group pgi_cell2;

static void pgi_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	k_sem_take(&pgi_gate, K_FOREVER);
	k_exit(0);
}

ZTEST(kernel_process, test_process_group_init)
{
	k_pid_t child = &child_a;
	struct sys_clone_args args = {
		.entry = pgi_entry,
		.thread = &child_a,
		.stack = child_stack_a,
		.stack_size = STATIC_PROC_STACK_SIZE,
		.prio = K_LOWEST_APPLICATION_THREAD_PRIO,
	};

	zassert_ok(sys_clone(&args, NULL));

	/* a caller-provided cell becomes a new group led by the child */
	zassert_ok(k_process_group_init(&pgi_cell, child));
	zassert_equal(k_getpgid(child), child);
	zassert_equal(pgi_cell.leader, child);

	/* re-initializing a busy group cell errors */
	zassert_equal(k_process_group_init(&pgi_cell, child), -EBUSY);

	/* a process already leading its group does not consume the cell */
	zassert_equal(k_process_group_init(&pgi_cell2, child), -EALREADY);

	/* the group dies with its only member; the caller's cell is reusable */
	k_sem_give(&pgi_gate);
	zassert_ok(k_waitpid(child, NULL, NULL, 0, K_FOREVER));
	zassert_is_null(pgi_cell.session);

	zassert_ok(sys_clone(&args, NULL));
	zassert_ok(k_process_group_init(&pgi_cell, child));
	k_sem_give(&pgi_gate);
	zassert_ok(k_waitpid(child, NULL, NULL, 0, K_FOREVER));
}

static K_SEM_DEFINE(si_ready, 0, 1);
static K_SEM_DEFINE(si_gate, 0, 1);
static struct k_session si_session;
static struct k_session si_session2;
static struct k_process_group si_group;
static struct k_process_group si_group2;
static volatile int si_ret;

static void si_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	si_ret = k_session_init(&si_session, &si_group);
	k_sem_give(&si_ready);
	k_sem_take(&si_gate, K_FOREVER);
	k_exit(0);
}

ZTEST(kernel_process, test_session_init)
{
	k_pid_t child = &child_a;
	struct sys_clone_args args = {
		.entry = si_entry,
		.thread = &child_a,
		.stack = child_stack_a,
		.stack_size = STATIC_PROC_STACK_SIZE,
		.prio = K_LOWEST_APPLICATION_THREAD_PRIO,
	};

	/* the calling process leads its own group: refused */
	zassert_equal(k_session_init(&si_session2, &si_group2), -EPERM);

	/* a non-leader child starts a session in caller-provided cells */
	zassert_ok(sys_clone(&args, NULL));
	k_sem_take(&si_ready, K_FOREVER);
	zassert_ok(si_ret);
	zassert_equal(k_getsid(child), child);
	zassert_equal(si_session.leader, child);

	/* busy cells refuse re-initialization */
	zassert_equal(k_session_init(&si_session, &si_group2), -EBUSY);
	zassert_equal(k_session_init(&si_session2, &si_group), -EBUSY);

	/* the session dies with its last member; the cells are reusable */
	k_sem_give(&si_gate);
	zassert_ok(k_waitpid(child, NULL, NULL, 0, K_FOREVER));
	zassert_is_null(si_group.session);
}

ZTEST(kernel_process, test_spawn_pooled_leader)
{
	int ws = 0;
	int pid;
	k_pid_t child = NULL;
	k_pid_t other = NULL;
	k_pid_t reaped = NULL;
	struct sys_clone_args args = {
		.entry = spawn_entry_exit,
		.p1 = (void *)(intptr_t)9,
		.stack_size = STATIC_PROC_STACK_SIZE,
		.prio = K_LOWEST_APPLICATION_THREAD_PRIO,
	};

	if (!IS_ENABLED(CONFIG_SYS_THREAD)) {
		ztest_test_skip();
	}

	zassert_ok(sys_clone(&args, &child));
	pid = sys_process_id(child);
	zassert_true(pid >= 3);

	/* the zombie is observable without reaping; the leader thread is dead */
	zassert_ok(k_waitpid(child, NULL, NULL, K_PROCESS_WNOWAIT, K_FOREVER));

	/* a join is synchronization only: the TCB stays the pid until reap */
	zassert_ok(k_thread_join(child, K_SECONDS(5)));
	zassert_equal(sys_process_id(child), pid);
	zassert_equal(sys_process_find(pid), child);

	/* the joined, unreaped leader must not be recycled into the pool */
	zassert_ok(sys_clone(&args, &other));
	zassert_true(other != child);
	zassert_true(sys_process_id(other) != pid);
	zassert_ok(k_waitpid(other, NULL, NULL, 0, K_FOREVER));

	/* reap retires the pid and hands the leader back to the pool */
	zassert_ok(k_waitpid(child, &reaped, &ws, 0, K_FOREVER));
	zassert_equal(reaped, child);
	zassert_true(K_WIFEXITED(ws));
	zassert_equal(K_WEXITSTATUS(ws), 9);
	zassert_equal(sys_process_id(child), -ESRCH);

	/* the deferred release ran: pooled spawn still succeeds after reap */
	zassert_ok(sys_clone(&args, &child));
	zassert_ok(k_waitpid(child, NULL, NULL, 0, K_FOREVER));
}

ZTEST_SUITE(kernel_process, NULL, NULL, NULL, NULL, NULL);

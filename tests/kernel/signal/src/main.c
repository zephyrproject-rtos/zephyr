/*
 * Copyright (c) 2024, Friedt Professional Engineering Services, Inc
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <setjmp.h>
#include <string.h>
#include <time.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/clock.h>
#include <zephyr/sys/sem.h>
#include <zephyr/ztest.h>

#include <kernel_internal.h>

BUILD_ASSERT(K_SIG_NUM_RT >= 0);

static void block_rt_signals(void);
static void k_sig_queue_reused_thread_object(void);
static void k_sig_queue_dead_target(void);
static void k_sig_queue_pinned_target(void);
static void k_sig_queue_kill(void);

static struct k_sig_set rt_sigset;

ZTEST(signal, test_k_sig_queue)
{
	{
		/* Degenerate cases */
		zassert_not_ok(k_sig_queue(NULL, -1, (union k_sig_val){0}, K_SIG_SCOPE_THREAD));
		zassert_not_ok(k_sig_queue(NULL, K_SIG_RTMIN, (union k_sig_val){0},
					   K_SIG_SCOPE_THREAD));
		zassert_not_ok(k_sig_queue((k_pid_t)k_current_get(), -1, (union k_sig_val){0},
					   K_SIG_SCOPE_THREAD));
	}

	struct k_sig_info info;
	const k_timeout_t timeout = K_NO_WAIT;
	const struct k_sig_set set = rt_sigset;

	block_rt_signals();

	/*
	 * Test for multiple real-time signals of the same type being returned in the order
	 * they were queued.
	 */
	for (int i = 0; i < SIGNAL_QUEUE_SIZE; ++i) {
		zassert_ok(k_sig_queue((k_pid_t)k_current_get(), K_SIG_RTMIN,
				       (union k_sig_val){.sival_int = i}, K_SIG_SCOPE_THREAD),
			   "failed to queue the %d-th signal", i);
	}

	/* Test that queuing another signal will fail once the queue is full */
	zassert_equal(-EAGAIN, k_sig_queue((k_pid_t)k_current_get(), K_SIG_RTMIN,
				    (union k_sig_val){0}, K_SIG_SCOPE_THREAD));

	for (int i = 0; i < SIGNAL_QUEUE_SIZE; ++i) {
		int actual;

		info = (struct k_sig_info){0};
		actual = k_sig_timedwait(&set, &info, timeout);

		zassert_equal(
			K_SIG_RTMIN, actual,
			"iteration %d expected K_SIG_RTMIN (%d) but k_sig_timedwait() returned %d "
			"(errno: %d)",
			i, K_SIG_RTMIN, actual, errno);
		zassert_equal(info.value.sival_int, i);
	}

	/*
	 * test for different real-time signals being delivered lowest-numbered first
	 */
	for (int i = K_SIG_NUM_RT - 1; i >= 0; --i) {
		zassert_ok(k_sig_queue((k_pid_t)k_current_get(), (K_SIG_RTMIN + i),
				       (union k_sig_val){0}, K_SIG_SCOPE_THREAD),
			   "unable to queue signal %d", (K_SIG_RTMIN + i));
	}

	for (int i = 0; i < K_SIG_NUM_RT; ++i) {
		int actual = k_sig_timedwait(&set, NULL, timeout);

		zassert_equal((K_SIG_RTMIN + i), actual,
			      "expected signal %d, but k_sig_timedwait() returned %d",
			      (K_SIG_RTMIN + i), actual);
	}

	k_sig_queue_reused_thread_object();
	k_sig_queue_dead_target();
	k_sig_queue_pinned_target();
	k_sig_queue_kill();
}

static volatile int kill_handler_calls;

static void kill_handler(int sig, struct k_sig_info *info, void *ucontext)
{
	ARG_UNUSED(sig);
	ARG_UNUSED(info);
	ARG_UNUSED(ucontext);

	kill_handler_calls++;
}

ZTEST(signal, test_k_kill)
{
	struct k_sig_set set;
	struct k_sig_set pend;
	struct k_sig_info info;
	struct k_sig_action action = {.handler = kill_handler};

	/* degenerate cases */
	zassert_equal(k_kill(NULL, -1), -EINVAL);
	zassert_equal(k_sig_queue(NULL, K_SIG_USR1, (union k_sig_val){0}, (enum k_sig_scope)42),
		      -EINVAL);

	/* existence checks: NULL and any live thread handle name the single process */
	zassert_ok(k_kill(NULL, 0));
	zassert_ok(k_kill(k_current_get(), 0));

	/* every thread masks it (the kernel default): it pends at system scope */
	zassert_ok(k_kill(NULL, K_SIG_RTMIN));

	/* and the first thread to wait for it claims it */
	zassert_ok(k_sig_emptyset(&set));
	zassert_ok(k_sig_addset(&set, K_SIG_RTMIN));
	zassert_equal(k_sig_timedwait(&set, NULL, K_NO_WAIT), K_SIG_RTMIN);

	/* a caller with the signal unblocked takes the delivery itself */
	zassert_ok(k_sig_emptyset(&action.mask));
	zassert_ok(k_sig_action(K_SIG_USR1, &action, NULL));
	zassert_ok(k_sig_emptyset(&set));
	zassert_ok(k_sig_addset(&set, K_SIG_USR1));
	zassert_ok(k_sig_mask(K_SIG_UNBLOCK, &set, NULL));

	kill_handler_calls = 0;
	zassert_ok(k_kill(NULL, K_SIG_USR1));
	zassert_equal(kill_handler_calls, 1, "the eligible caller did not take the delivery");

	/* an ignored signal the caller has unblocked is discarded as generated: no slot is held */
	action.handler = K_SIG_IGN;
	zassert_ok(k_sig_action(K_SIG_USR1, &action, NULL));
	for (int i = 0; i < CONFIG_SIGNAL_QUEUE_SIZE + 2; ++i) {
		zassert_ok(k_kill(NULL, K_SIG_USR1), "ignored signal %d held a slot", i);
	}
	zassert_ok(k_sig_pending(&pend));
	zassert_equal(k_sig_ismember(&pend, K_SIG_USR1), 0, "a discarded signal is not pending");

	/* blocked, it pends whatever its action, and a wait claims it */
	zassert_ok(k_sig_mask(K_SIG_BLOCK, &set, NULL));
	zassert_ok(k_kill(NULL, K_SIG_USR1));
	zassert_equal(k_sig_timedwait(&set, NULL, K_NO_WAIT), K_SIG_USR1);

	/* the full form carries a value: it pends at system scope with the value intact */
	zassert_ok(k_sig_queue(NULL, K_SIG_RTMIN, (union k_sig_val){.sival_int = 41},
			       K_SIG_SCOPE_PROCESS));
	zassert_ok(k_sig_emptyset(&set));
	zassert_ok(k_sig_addset(&set, K_SIG_RTMIN));
	info = (struct k_sig_info){0};
	zassert_equal(k_sig_timedwait(&set, &info, K_NO_WAIT), K_SIG_RTMIN);
	zassert_equal(info.value.sival_int, 41);

	action.handler = K_SIG_DFL;
	zassert_ok(k_sig_action(K_SIG_USR1, &action, NULL));
}

static struct sigqueue_work {
	struct k_work_delayable dwork;
	k_tid_t tid;
} sigq_work;

static void do_queue(struct k_work *work)
{
	struct sigqueue_work *sq_work = CONTAINER_OF(
		CONTAINER_OF(work, struct k_work_delayable, work), struct sigqueue_work, dwork);

	zassert_ok(k_sig_queue(sq_work->tid, K_SIG_RTMIN, (union k_sig_val){0},
			       K_SIG_SCOPE_THREAD));
}

static void queue_signal_after_ms(k_tid_t tid, int delay_ms)
{
	sigq_work.tid = tid;
	k_work_init_delayable(&sigq_work.dwork, do_queue);
	k_work_schedule(&sigq_work.dwork, K_MSEC(delay_ms));
}

ZTEST(signal, test_k_sig_timedwait)
{
	struct k_sig_info info;
	k_pid_t self = (k_pid_t)k_current_get();
	uint32_t begin_ms, delta_ms, end_ms;
	const struct k_sig_set set = rt_sigset;

	const struct stw_args_exp {
		const struct k_sig_set *set;
		struct k_sig_info *info;
		k_timeout_t timeout;
		int expected_error;
	} harness[] = {
#ifdef CONFIG_TIMEOUT_64BIT
		{&set, &info, K_TIMEOUT_ABS_SEC(1), -EINVAL},
#endif
		{&set, NULL, K_NO_WAIT, 0},
		{&set, &info, K_NO_WAIT, 0},
	};

	block_rt_signals();

	ARRAY_FOR_EACH_PTR(harness, a) {
		errno = 0;
		if (a->expected_error == 0) {
			zassert_ok(k_sig_queue(self, K_SIG_RTMIN, (union k_sig_val){0},
					       K_SIG_SCOPE_THREAD));
			zassert_equal(K_SIG_RTMIN, k_sig_timedwait(a->set, a->info, K_NO_WAIT));
			if (a->info != NULL) {
				zassert_equal(a->info->signo, K_SIG_RTMIN);
			}
		} else {
			zassert_equal(a->expected_error,
				      k_sig_timedwait(a->set, a->info, a->timeout),
				      "k_sig_timeout() succeeded, but error %d was expected",
				      a->expected_error);
		}
	}

	/* Without a queued signal, k_sig_timedwait should timeout immediately if timespec == 0.0 */
	begin_ms = k_uptime_get_32();
	zassert_equal(-EAGAIN, k_sig_timedwait(&set, NULL, K_NO_WAIT));
	end_ms = k_uptime_get_32();
	delta_ms = end_ms - begin_ms;
	/* hard to say how fast this will execute on every platform, but 50 ms should be safe */
	zassert_true(delta_ms < 50);

	/* Without a queued signal, k_sig_timedwait should timeout after 100 ms if timeout is 100 ms
	 */
	begin_ms = k_uptime_get_32();
	zassert_equal(-EAGAIN, k_sig_timedwait(&set, NULL, K_MSEC(100)));
	end_ms = k_uptime_get_32();
	delta_ms = end_ms - begin_ms;
	zassert_true(delta_ms >= 100);

	/*
	 * Queue a signal after 1s. k_sig_timedwait should return successfully after 100 ms
	 * and before 200 ms
	 */
	begin_ms = k_uptime_get_32();
	queue_signal_after_ms(k_current_get(), 100);
	zassert_equal(K_SIG_RTMIN, k_sig_timedwait(&set, NULL, K_MSEC(300)));
	end_ms = k_uptime_get_32();
	delta_ms = end_ms - begin_ms;
	zassert_true(delta_ms >= 100);
	zassert_true(delta_ms < 200);
}

static void block_rt_signals(void)
{
	/* k_sig_timedwait() only works on masked signals */
	zassert_ok(k_sig_mask(K_SIG_BLOCK, &rt_sigset, NULL));
}

ZTEST_BMEM volatile bool noop_handler_called;
static ZTEST_BMEM volatile bool noop_handler_returned;
static K_THREAD_STACK_DEFINE(noop_test_stack, CONFIG_ZTEST_STACK_SIZE);
static struct k_thread noop_test_thread;

static void noop_sig_handler(int sig, struct k_sig_info *info, void *ucontext)
{
	ARG_UNUSED(sig);
	ARG_UNUSED(info);
	ARG_UNUSED(ucontext);

	noop_handler_called = true;
}

static void test_noop_signal_entry(void *arg1, void *arg2, void *arg3)
{
	struct k_sig_set mask;
	struct k_sig_action action = {
		.handler = noop_sig_handler,
	};

	if (!k_is_user_context()) {
		/* kernel threads must explicitly unmask any signals they wish to receive */

		zassert_ok(k_sig_emptyset(&mask));
		zassert_ok(k_sig_addset(&mask, K_SIG_USR1));
		zassert_ok(k_sig_mask(K_SIG_UNBLOCK, &mask, NULL));
	}

	zassert_ok(k_sig_mask(K_SIG_SETMASK, NULL, &mask));
	zassert_true(!k_sig_ismember(&mask, K_SIG_USR1));

	zassert_ok(k_sig_action(K_SIG_USR1, &action, NULL));

	/* test thread execution continues after "no-op" signal handler */
	zassert_ok(k_sig_queue((k_pid_t)k_current_get(), K_SIG_USR1, (union k_sig_val){0},
			       K_SIG_SCOPE_THREAD));
	k_msleep(0);

	noop_handler_returned = true;

	action.handler = K_SIG_DFL;
	zassert_ok(k_sig_action(K_SIG_USR1, &action, NULL));
}

/* a thread object whose memory holds a stale pending count still takes the signals queued to it */
static void k_sig_queue_reused_thread_object(void)
{
	noop_handler_called = false;
	atomic_set(&noop_test_thread.base.sig.pending, -1);

	k_thread_create(&noop_test_thread, noop_test_stack, K_THREAD_STACK_SIZEOF(noop_test_stack),
			(k_thread_entry_t)test_noop_signal_entry, NULL, NULL, NULL,
			K_LOWEST_APPLICATION_THREAD_PRIO, 0, K_NO_WAIT);
	zassert_ok(k_thread_join(&noop_test_thread, K_FOREVER));

	zassert_true(noop_handler_called, "the signal queued to the new thread was not delivered");
}

static ZTEST_BMEM volatile bool dead_target_blocked;

static void dead_target_entry(void *arg1, void *arg2, void *arg3)
{
	ARG_UNUSED(arg1);
	ARG_UNUSED(arg2);
	ARG_UNUSED(arg3);

	block_rt_signals();
	dead_target_blocked = true;
	k_sleep(K_FOREVER);
}

/* the signals queued for a thread go when it dies, joined or not, whoever owns its object */
static void k_sig_queue_dead_target(void)
{
	const union k_sig_val val = {0};

	dead_target_blocked = false;
	k_thread_create(&noop_test_thread, noop_test_stack, K_THREAD_STACK_SIZEOF(noop_test_stack),
			dead_target_entry, NULL, NULL, NULL, K_LOWEST_APPLICATION_THREAD_PRIO, 0,
			K_NO_WAIT);
	while (!dead_target_blocked) {
		k_msleep(10);
	}

	for (int i = 0; i < SIGNAL_QUEUE_SIZE; ++i) {
		zassert_ok(k_sig_queue((k_pid_t)&noop_test_thread, K_SIG_RTMIN, val,
				       K_SIG_SCOPE_THREAD),
			   "signal %d", i);
	}
	zassert_equal(k_sig_queue((k_pid_t)k_current_get(), K_SIG_RTMIN, val, K_SIG_SCOPE_THREAD),
		      -EAGAIN);

	k_thread_abort(&noop_test_thread);

	zassert_equal(k_sig_queue((k_pid_t)&noop_test_thread, K_SIG_RTMIN, val, K_SIG_SCOPE_THREAD),
		      -ESRCH);
	zassert_ok(k_sig_queue((k_pid_t)k_current_get(), K_SIG_RTMIN, val, K_SIG_SCOPE_THREAD));
	zassert_equal(k_sig_timedwait(&rt_sigset, NULL, K_NO_WAIT), K_SIG_RTMIN);
}

static void unpin_work_fn(struct k_work *work)
{
	ARG_UNUSED(work);

	z_sig_unpin(&noop_test_thread);
}

static K_WORK_DELAYABLE_DEFINE(unpin_work, unpin_work_fn);

/* a join does not return while a signal operation holds the thread */
static void k_sig_queue_pinned_target(void)
{
	uint32_t t0;

	k_thread_create(&noop_test_thread, noop_test_stack, K_THREAD_STACK_SIZEOF(noop_test_stack),
			dead_target_entry, NULL, NULL, NULL, K_LOWEST_APPLICATION_THREAD_PRIO, 0,
			K_FOREVER);
	z_sig_pin(&noop_test_thread);
	k_thread_abort(&noop_test_thread);

	t0 = k_uptime_get_32();
	(void)k_work_schedule(&unpin_work, K_MSEC(100));
	zassert_ok(k_thread_join(&noop_test_thread, K_FOREVER));
	zassert_true((k_uptime_get_32() - t0) >= 90U, "the join returned with the thread held");
}

static ZTEST_BMEM volatile bool kill_spinning;

static void kill_spin_entry(void *arg1, void *arg2, void *arg3)
{
	struct k_sig_set mask;

	ARG_UNUSED(arg1);
	ARG_UNUSED(arg2);
	ARG_UNUSED(arg3);

	if (!k_is_user_context()) {
		zassert_ok(k_sig_emptyset(&mask));
		zassert_ok(k_sig_addset(&mask, K_SIG_KILL));
		zassert_ok(k_sig_mask(K_SIG_UNBLOCK, &mask, NULL));
	}
	kill_spinning = true;
	while (true) {
		if (IS_ENABLED(CONFIG_ARCH_POSIX)) {
			/* simulated time stands still while every thread runs */
			k_busy_wait(100);
		}
	}
}

/* K_SIG_KILL ends a thread that never enters the kernel */
static void k_sig_queue_kill_run(uint32_t options)
{
	kill_spinning = false;
	k_thread_create(&noop_test_thread, noop_test_stack, K_THREAD_STACK_SIZEOF(noop_test_stack),
			kill_spin_entry, NULL, NULL, NULL, K_LOWEST_APPLICATION_THREAD_PRIO,
			options, K_NO_WAIT);
	while (!kill_spinning) {
		k_msleep(10);
	}
	zassert_ok(k_sig_queue((k_pid_t)&noop_test_thread, K_SIG_KILL, (union k_sig_val){0},
			       K_SIG_SCOPE_THREAD));
	zassert_ok(k_thread_join(&noop_test_thread, K_SECONDS(1)), "the spinning thread lives on");
}

static void k_sig_queue_kill(void)
{
	k_sig_queue_kill_run(0);
#ifdef CONFIG_USERSPACE
	if (IS_ENABLED(CONFIG_ARCH_HAS_SIGNAL_KILL) && !IS_ENABLED(CONFIG_COVERAGE)) {
		k_sig_queue_kill_run(K_USER | K_INHERIT_PERMS);
	}
#endif
}

ZTEST(signal, test_noop_signal_handler_kernel)
{
	noop_handler_called = false;
	noop_handler_returned = false;

	k_thread_create(&noop_test_thread, noop_test_stack, K_THREAD_STACK_SIZEOF(noop_test_stack),
			(k_thread_entry_t)test_noop_signal_entry, NULL, NULL, NULL,
			K_LOWEST_APPLICATION_THREAD_PRIO, 0, K_NO_WAIT);
	zassert_ok(k_thread_join(&noop_test_thread, K_FOREVER));

	zassert_true(noop_handler_called, "no-op signal handler was not called");
	zassert_true(noop_handler_returned, "no-op signal handler did not return properly");
}

#ifdef CONFIG_USERSPACE
ZTEST_USER(signal, test_noop_signal_handler_user)
{
	noop_handler_called = false;
	noop_handler_returned = false;

	k_thread_create(&noop_test_thread, noop_test_stack, K_THREAD_STACK_SIZEOF(noop_test_stack),
			(k_thread_entry_t)test_noop_signal_entry, NULL, NULL, NULL,
			K_LOWEST_APPLICATION_THREAD_PRIO, K_USER | K_INHERIT_PERMS, K_NO_WAIT);
	zassert_ok(k_thread_join(&noop_test_thread, K_FOREVER));

	zassert_true(noop_handler_called, "no-op signal handler was not called");
	zassert_true(noop_handler_returned, "no-op signal handler did not return properly");
}

#ifdef CONFIG_ARM64
#include <zephyr/syscall_list.h>

static ZTEST_BMEM volatile int ctx_handler_ran;

/* leaves every register a handler may change as it likes */
static void ctx_clobber_handler(int sig, struct k_sig_info *info, void *ucontext)
{
	ARG_UNUSED(sig);
	ARG_UNUSED(info);
	ARG_UNUSED(ucontext);
	ctx_handler_ran++;
	__asm__ volatile("mov x0, #0x90000000\n"
			 "msr nzcv, x0\n"
			 "mov x9, #0xdead\n mov x10, #0xdead\n mov x11, #0xdead\n mov x12, #0xdead\n"
			 "mov x13, #0xdead\n mov x14, #0xdead\n mov x15, #0xdead\n mov x16, #0xdead\n"
			 "mov x17, #0xdead\n mov x18, #0xdead\n"
			 : : : "x0", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17",
			       "x18", "cc", "memory");
}

/*
 * The handler runs between a syscall and the instruction after it. The callee-saved
 * registers (x19-x29), the stack pointer, the link register, the flags and the
 * syscall's return value must be what they were; the compiler keeps nothing else live
 * across the trap.
 */
ZTEST_USER(signal, test_handler_return_restores_context)
{
	struct k_sig_action action = {.handler = ctx_clobber_handler, .flags = K_SIG_SA_SIGINFO};
	uint64_t out[16] = {0}; /* ret, nzcv, sp before, sp after, lr, x19..x29 */
	struct {
		uint64_t o, tid, signo, id;
	} in = {(uint64_t)out, (uint64_t)k_current_get(), K_SIG_USR1, K_SYSCALL_K_SIG_QUEUE};

	zassert_ok(k_sig_action(K_SIG_USR1, &action, NULL));
	ctx_handler_ran = 0;
	__asm__ volatile("ldr x0, %[tid]\n"
			 "ldr x1, %[signo]\n"
			 "mov x2, #0\n"
			 "ldr x8, %[id]\n"
			 "ldr x3, %[o]\n"
			 "mov x4, sp\n"
			 "str x4, [x3, #16]\n"
			 "mov x19, #0x1013\n mov x20, #0x1014\n mov x21, #0x1015\n mov x22, #0x1016\n"
			 "mov x23, #0x1017\n mov x24, #0x1018\n mov x25, #0x1019\n mov x26, #0x101a\n"
			 "mov x27, #0x101b\n mov x28, #0x101c\n mov x29, #0x101d\n mov x30, #0x101e\n"
			 "mov x3, #0x60000000\n"
			 "msr nzcv, x3\n"
			 "mov x3, #0\n"
			 "svc #3\n"
			 "ldr x1, %[o]\n"
			 "str x0, [x1, #0]\n"
			 "mrs x0, nzcv\n"
			 "str x0, [x1, #8]\n"
			 "mov x0, sp\n"
			 "str x0, [x1, #24]\n"
			 "str x30, [x1, #32]\n"
			 "stp x19, x20, [x1, #40]\n stp x21, x22, [x1, #56]\n stp x23, x24, [x1, #72]\n"
			 "stp x25, x26, [x1, #88]\n stp x27, x28, [x1, #104]\n str x29, [x1, #120]\n"
			 :
			 : [o] "m"(in.o), [tid] "m"(in.tid), [signo] "m"(in.signo), [id] "m"(in.id)
			 : "x0", "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
			   "x12", "x13", "x14", "x15", "x16", "x17", "x18", "x19", "x20", "x21",
			   "x22", "x23", "x24", "x25", "x26", "x27", "x28", "x29", "x30", "cc",
			   "memory");
	zassert_equal(ctx_handler_ran, 1);
	zassert_equal(out[0], 0, "k_sig_queue() returned %lld", (long long)out[0]);
	zassert_equal(out[1], 0x60000000, "flags 0x%llx", (unsigned long long)out[1]);
	zassert_equal(out[2], out[3], "sp moved by %lld", (long long)(out[3] - out[2]));
	zassert_equal(out[4], 0x101e, "lr 0x%llx", (unsigned long long)out[4]);
	for (int i = 0; i < 11; i++) {
		zassert_equal(out[5 + i], 0x1013 + i, "x%d 0x%llx", 19 + i,
			      (unsigned long long)out[5 + i]);
	}
	action.handler = K_SIG_DFL;
	action.flags = 0;
	zassert_ok(k_sig_action(K_SIG_USR1, &action, NULL));
}
#elif defined(CONFIG_ARMV7_M_ARMV8_M_MAINLINE)
#include <zephyr/syscall_list.h>

static ZTEST_BMEM volatile int ctx_handler_ran;

/* leaves every register a handler may change as it likes */
static void ctx_clobber_handler(int sig, struct k_sig_info *info, void *ucontext)
{
	ARG_UNUSED(sig);
	ARG_UNUSED(info);
	ARG_UNUSED(ucontext);
	ctx_handler_ran++;
	__asm__ volatile("movs r0, #0\n"
			 "movw r1, #0xdead\n movw r2, #0xdead\n movw r3, #0xdead\n movw ip, #0xdead\n"
			 : : : "r0", "r1", "r2", "r3", "ip", "cc", "memory");
}

/*
 * The handler runs between a syscall and the instruction after it. The callee-saved
 * registers (r4-r11, less r6 and r8 that the syscall ABI owns and r7 that the test
 * cannot touch as the frame pointer), the stack pointer, the link register and the
 * syscall's return value must be what they were; the compiler keeps nothing else live
 * across the trap, the flags included.
 */
ZTEST_USER(signal, test_handler_return_restores_context)
{
	struct k_sig_action action = {.handler = ctx_clobber_handler, .flags = K_SIG_SA_SIGINFO};
	uint32_t out[9] = {0}; /* ret, sp before, sp after, lr, r4, r5, r9..r11 */
	struct {
		uint32_t o, tid, signo, id;
	} in = {(uint32_t)out, (uint32_t)k_current_get(), K_SIG_USR1, K_SYSCALL_K_SIG_QUEUE};

	zassert_ok(k_sig_action(K_SIG_USR1, &action, NULL));
	ctx_handler_ran = 0;
	__asm__ volatile("ldr r0, %[tid]\n"
			 "ldr r1, %[signo]\n"
			 "movs r2, #0\n"
			 "ldr r6, %[id]\n"
			 "ldr r3, %[o]\n"
			 "mov r4, sp\n"
			 "str r4, [r3, #4]\n"
			 "movw r4, #0x1014\n movw r5, #0x1015\n"
			 "movw r9, #0x1019\n movw r10, #0x101a\n movw r11, #0x101b\n"
			 "movw lr, #0x101e\n"
			 "movw r3, #0\n"
			 "svc #3\n"
			 "ldr r1, %[o]\n"
			 "str r0, [r1, #0]\n"
			 "mov r0, sp\n"
			 "str r0, [r1, #8]\n"
			 "str lr, [r1, #12]\n"
			 "str r4, [r1, #16]\n str r5, [r1, #20]\n"
			 "str r9, [r1, #24]\n str r10, [r1, #28]\n str r11, [r1, #32]\n"
			 :
			 : [o] "m"(in.o), [tid] "m"(in.tid), [signo] "m"(in.signo), [id] "m"(in.id)
			 : "r0", "r1", "r2", "r3", "r4", "r5", "r6", "r8", "r9", "r10", "r11", "ip",
			   "lr", "cc", "memory");
	zassert_equal(ctx_handler_ran, 1);
	zassert_equal(out[0], 0, "k_sig_queue() returned %d", (int)out[0]);
	zassert_equal(out[1], out[2], "sp moved by %d", (int)(out[2] - out[1]));
	zassert_equal(out[3], 0x101e, "lr 0x%x", out[3]);
	zassert_equal(out[4], 0x1014, "r4 0x%x", out[4]);
	zassert_equal(out[5], 0x1015, "r5 0x%x", out[5]);
	for (int i = 0; i < 3; i++) {
		zassert_equal(out[6 + i], 0x1019 + i, "r%d 0x%x", 9 + i, out[6 + i]);
	}
	action.handler = K_SIG_DFL;
	action.flags = 0;
	zassert_ok(k_sig_action(K_SIG_USR1, &action, NULL));
}
#endif /* CONFIG_ARM64 */

ZTEST_USER(signal, test_cannot_signal_kernel_from_user)
{
	/* By default, user threads do not have permissions on any kernel objects. So this thread
	 * should not be able to signal e.g. the main thread
	 */

	int ret;
	extern struct k_thread z_main_thread;

	ret = k_sig_queue((k_pid_t)&z_main_thread, K_SIG_SEGV, (union k_sig_val){0},
			  K_SIG_SCOPE_THREAD);
	zassert_equal(ret, -EPERM, "Should not have signaled. Expected: -EPERM actual: %d", ret);
}
#endif

/*
 * Handlers run in series: a signal that becomes deliverable while a handler is in progress
 * waits for k_sig_return(), and that return reinstates the mask the first delivery found.
 */
#define SERIAL_ORDER_LEN 3
static ZTEST_BMEM volatile int serial_order[SERIAL_ORDER_LEN];
static ZTEST_BMEM volatile int serial_count;
static ZTEST_BMEM volatile bool serial_returned;

static void serial_record(int step)
{
	if (serial_count < SERIAL_ORDER_LEN) {
		serial_order[serial_count] = step;
	}
	serial_count++;
}

static void serial_outer_handler(int sig, struct k_sig_info *info, void *ucontext)
{
	ARG_UNUSED(sig);
	ARG_UNUSED(info);
	ARG_UNUSED(ucontext);

	serial_record(1);
	/* unmasked here; its handler must still wait for this one to return */
	zassert_ok(k_sig_queue((k_pid_t)k_current_get(), K_SIG_USR2, (union k_sig_val){0},
			       K_SIG_SCOPE_THREAD));
	k_msleep(0);
	serial_record(2);
}

static void serial_inner_handler(int sig, struct k_sig_info *info, void *ucontext)
{
	ARG_UNUSED(sig);
	ARG_UNUSED(info);
	ARG_UNUSED(ucontext);

	serial_record(3);
}

static void test_k_sig_return_entry(void *arg1, void *arg2, void *arg3)
{
	struct k_sig_set set, before, after;
	struct k_sig_action outer = {.handler = serial_outer_handler};
	struct k_sig_action inner = {.handler = serial_inner_handler};

	ARG_UNUSED(arg1);
	ARG_UNUSED(arg2);
	ARG_UNUSED(arg3);

	zassert_ok(k_sig_emptyset(&set));
	zassert_ok(k_sig_addset(&set, K_SIG_USR1));
	zassert_ok(k_sig_addset(&set, K_SIG_USR2));
	zassert_ok(k_sig_mask(K_SIG_UNBLOCK, &set, NULL));
	zassert_ok(k_sig_mask(K_SIG_SETMASK, NULL, &before));

	zassert_ok(k_sig_action(K_SIG_USR1, &outer, NULL));
	zassert_ok(k_sig_action(K_SIG_USR2, &inner, NULL));

	zassert_ok(k_sig_queue((k_pid_t)k_current_get(), K_SIG_USR1, (union k_sig_val){0},
			       K_SIG_SCOPE_THREAD));
	k_msleep(0);
	/* the deferred delivery takes the next return to this context */
	k_msleep(0);

	zassert_ok(k_sig_mask(K_SIG_SETMASK, NULL, &after));
	zassert_mem_equal(&before, &after, sizeof(before), "mask not reinstated after handlers");
	zassert_equal(serial_count, SERIAL_ORDER_LEN, "expected %d handler steps, got %d",
		      SERIAL_ORDER_LEN, serial_count);
	zassert_equal(serial_order[0], 1);
	zassert_equal(serial_order[1], 2, "second handler ran inside the first");
	zassert_equal(serial_order[2], 3);
	serial_returned = true;

	outer.handler = K_SIG_DFL;
	zassert_ok(k_sig_action(K_SIG_USR1, &outer, NULL));
	zassert_ok(k_sig_action(K_SIG_USR2, &outer, NULL));
}

static void k_sig_return_serial(uint32_t options)
{
	serial_count = 0;
	serial_returned = false;
	memset((void *)serial_order, 0, sizeof(serial_order));

	k_thread_create(&noop_test_thread, noop_test_stack, K_THREAD_STACK_SIZEOF(noop_test_stack),
			test_k_sig_return_entry, NULL, NULL, NULL, K_LOWEST_APPLICATION_THREAD_PRIO,
			options, K_NO_WAIT);
	zassert_ok(k_thread_join(&noop_test_thread, K_FOREVER));
	zassert_true(serial_returned, "the handlers did not return to the interrupted context");
}

ZTEST(signal, test_k_sig_return)
{
	k_sig_return_serial(0);
#ifdef CONFIG_USERSPACE
	if (!IS_ENABLED(CONFIG_COVERAGE)) {
		k_sig_return_serial(K_USER | K_INHERIT_PERMS);
	}
#endif
}

/*
 * A handler that leaves by a non-local jump abandons its delivery: k_sig_abandon() ends the
 * handler, so later signals are delivered, and installs the mask it is given.
 */
static ZTEST_BMEM jmp_buf abandon_env;
static ZTEST_BMEM volatile int abandon_jumps;
static ZTEST_BMEM volatile bool abandon_with_mask;
static ZTEST_BMEM struct k_sig_set abandon_mask;

static void abandon_handler(int sig, struct k_sig_info *info, void *ucontext)
{
	ARG_UNUSED(sig);
	ARG_UNUSED(info);
	ARG_UNUSED(ucontext);

	abandon_jumps++;
	zassert_ok(k_sig_abandon(abandon_with_mask ? &abandon_mask : NULL));
	longjmp(abandon_env, abandon_jumps);
}

static void test_k_sig_abandon_entry(void *arg1, void *arg2, void *arg3)
{
	struct k_sig_set set, mask;
	struct k_sig_action action = {.handler = abandon_handler};

	ARG_UNUSED(arg1);
	ARG_UNUSED(arg2);
	ARG_UNUSED(arg3);

	zassert_ok(k_sig_emptyset(&set));
	zassert_ok(k_sig_addset(&set, K_SIG_USR1));
	zassert_ok(k_sig_mask(K_SIG_UNBLOCK, &set, NULL));
	zassert_ok(k_sig_mask(K_SIG_SETMASK, NULL, &abandon_mask));
	zassert_ok(k_sig_action(K_SIG_USR1, &action, NULL));

	/* without a mask, the signal stays blocked as it was on entry to the handler */
	abandon_jumps = 0;
	abandon_with_mask = false;
	if (setjmp(abandon_env) == 0) {
		zassert_ok(k_sig_queue((k_pid_t)k_current_get(), K_SIG_USR1, (union k_sig_val){0},
				       K_SIG_SCOPE_THREAD));
		k_msleep(0);
		zassert_unreachable("the handler did not jump out");
	}
	zassert_equal(abandon_jumps, 1);
	zassert_ok(k_sig_mask(K_SIG_SETMASK, NULL, &mask));
	zassert_equal(k_sig_ismember(&mask, K_SIG_USR1), 1, "the abandoned signal was unblocked");

	/* with a mask, it is installed; the abandoned handler does not hold up delivery */
	abandon_with_mask = true;
	if (setjmp(abandon_env) == 0) {
		zassert_ok(k_sig_queue((k_pid_t)k_current_get(), K_SIG_USR1, (union k_sig_val){0},
				       K_SIG_SCOPE_THREAD));
		zassert_ok(k_sig_mask(K_SIG_UNBLOCK, &set, NULL));
		k_msleep(0);
		zassert_unreachable("the handler did not jump out");
	}
	zassert_equal(abandon_jumps, 2);
	zassert_ok(k_sig_mask(K_SIG_SETMASK, NULL, &mask));
	zassert_mem_equal(&mask, &abandon_mask, sizeof(mask), "the jump's mask was not installed");

	abandon_with_mask = false;
	if (setjmp(abandon_env) == 0) {
		zassert_ok(k_sig_queue((k_pid_t)k_current_get(), K_SIG_USR1, (union k_sig_val){0},
				       K_SIG_SCOPE_THREAD));
		k_msleep(0);
		zassert_unreachable("the handler did not jump out");
	}
	zassert_equal(abandon_jumps, 3);

	action.handler = K_SIG_DFL;
	zassert_ok(k_sig_action(K_SIG_USR1, &action, NULL));
}

ZTEST(signal, test_k_sig_abandon)
{
	k_thread_create(&noop_test_thread, noop_test_stack, K_THREAD_STACK_SIZEOF(noop_test_stack),
			test_k_sig_abandon_entry, NULL, NULL, NULL,
			K_LOWEST_APPLICATION_THREAD_PRIO, 0, K_NO_WAIT);
	zassert_ok(k_thread_join(&noop_test_thread, K_FOREVER));
#ifdef CONFIG_USERSPACE
	if (!IS_ENABLED(CONFIG_COVERAGE)) {
		k_thread_create(&noop_test_thread, noop_test_stack,
				K_THREAD_STACK_SIZEOF(noop_test_stack), test_k_sig_abandon_entry,
				NULL, NULL, NULL, K_LOWEST_APPLICATION_THREAD_PRIO,
				K_USER | K_INHERIT_PERMS, K_NO_WAIT);
		zassert_ok(k_thread_join(&noop_test_thread, K_FOREVER));
	}
#endif
}

static void test_k_sig_alarm_entry(void *arg1, void *arg2, void *arg3)
{
	ARG_UNUSED(arg1);
	ARG_UNUSED(arg2);
	ARG_UNUSED(arg3);

	/* armed by a thread that exits long before it would fire */
	(void)k_sig_alarm(K_SECONDS(1));
}

static void k_sig_alarm_fires(void)
{
	struct k_sig_set set;
	struct k_sig_info info;

	zassert_ok(k_sig_emptyset(&set));
	zassert_ok(k_sig_addset(&set, K_SIG_ALRM));
	zassert_ok(k_sig_mask(K_SIG_BLOCK, &set, NULL));

	zassert_equal(0, k_sig_alarm(K_MSEC(50)), "nothing was armed");
	zassert_true(k_sig_alarm(K_MSEC(50)) > 0, "re-arming returns the time left");
	zassert_equal(K_SIG_ALRM, k_sig_timedwait(&set, &info, K_MSEC(500)));
	zassert_equal(K_SIG_ALRM, info.signo);
	zassert_equal(0, k_sig_alarm(K_FOREVER), "nothing is left after expiry");
}

static void k_sig_alarm_owner_exit(void)
{
	k_thread_create(&noop_test_thread, noop_test_stack, K_THREAD_STACK_SIZEOF(noop_test_stack),
			test_k_sig_alarm_entry, NULL, NULL, NULL, K_LOWEST_APPLICATION_THREAD_PRIO,
			0, K_NO_WAIT);
	zassert_ok(k_thread_join(&noop_test_thread, K_FOREVER));

	/* the alarm went with its owner */
	zassert_equal(0, k_sig_alarm(K_FOREVER), "an exited thread's alarm is still armed");
}

ZTEST(signal, test_k_sig_alarm)
{
	k_sig_alarm_fires();
	k_sig_alarm_owner_exit();
}

#ifdef CONFIG_SIGNAL_FAULT
/*
 * A fault a user thread takes generates a signal for that thread: a handler it can take runs on
 * it with the fault's code and address and may leave by a non-local jump; a handler that returns
 * ends the thread's process (here, with a kernel-reserved process, the thread).
 */
static ZTEST_BMEM jmp_buf fault_env;
static ZTEST_BMEM volatile int fault_signo;
static ZTEST_BMEM volatile int fault_code;
static ZTEST_BMEM void *volatile fault_addr;
static ZTEST_BMEM volatile bool fault_jump;
static ZTEST_BMEM volatile bool fault_resumed;

static void fault_handler(int sig, struct k_sig_info *info, void *ucontext)
{
	ARG_UNUSED(ucontext);

	fault_signo = sig;
	fault_code = info->code;
	fault_addr = info->addr;
	if (fault_jump) {
		zassert_ok(k_sig_abandon(NULL));
		longjmp(fault_env, 1);
	}
}

static void fault_store(void *addr)
{
	*(volatile int *)addr = 1;
}

#if defined(CONFIG_ARM64) || defined(CONFIG_RISCV) || defined(CONFIG_X86) ||                    \
	defined(CONFIG_CPU_CORTEX_M)
#define FAULT_INSTRUCTIONS 1

static void fault_undefined(void *addr)
{
	ARG_UNUSED(addr);

#if defined(CONFIG_ARM64)
	__asm__ volatile(".inst 0x00000000" ::: "memory");
#elif defined(CONFIG_RISCV)
	__asm__ volatile("unimp" ::: "memory");
#elif defined(CONFIG_CPU_CORTEX_M)
	__asm__ volatile("udf #0" ::: "memory");
#else
	__asm__ volatile("ud2" ::: "memory");
#endif
}

static void fault_breakpoint(void *addr)
{
	ARG_UNUSED(addr);

#if defined(CONFIG_ARM64)
	__asm__ volatile("brk #0" ::: "memory");
#elif defined(CONFIG_RISCV)
	__asm__ volatile("ebreak" ::: "memory");
#elif defined(CONFIG_CPU_CORTEX_M)
	__asm__ volatile("bkpt #0" ::: "memory");
#else
	__asm__ volatile("int3" ::: "memory");
#endif
}
#endif

#if defined(CONFIG_X86) || defined(CONFIG_CPU_CORTEX_M)
#define FAULT_DIVIDE 1

static void fault_divide(void *addr)
{
	volatile unsigned int zero = (unsigned int)(uintptr_t)addr;
	unsigned int quotient;

#if defined(CONFIG_CPU_CORTEX_M)
	/* traps with SCB->CCR.DIV_0_TRP, which the fault setup enables */
	__asm__ volatile("udiv %0, %1, %2" : "=r"(quotient) : "r"(1U), "r"(zero));
#else
	__asm__ volatile("divl %2" : "=a"(quotient) : "0"(1U), "r"(zero), "d"(0U));
#endif
}
#endif /* CONFIG_X86 || CONFIG_CPU_CORTEX_M */

#if defined(CONFIG_X86_64) || (defined(CONFIG_X86) && defined(CONFIG_FPU))
/* the x87 unit traps an unmasked exception at its next waiting instruction */
static void fault_x87_divide(void *addr)
{
	uint16_t cw;
	volatile double zero = (double)(uintptr_t)addr;
	double one = 1.0;

	__asm__ volatile("fnstcw %0" : "=m"(cw));
	cw &= ~BIT(2);
	__asm__ volatile("fldcw %0" : : "m"(cw));
	__asm__ volatile("fldl %1; fdivl %2; fwait; fstpl %0" : "=m"(one) : "m"(one), "m"(zero));
}
#define FAULT_X87_DIVIDE 1
#endif

static void fault_entry(void *arg1, void *arg2, void *arg3)
{
	void (*raise_fn)(void *arg) = arg1;
	struct k_sig_action action = {.handler = fault_handler};

	zassert_ok(k_sig_action((int)(intptr_t)arg2, &action, NULL));
	if (setjmp(fault_env) == 0) {
		raise_fn(arg3);
		fault_resumed = true;
	}
}

static void k_sig_fault_run(void (*raise_fn)(void *arg), int signo, void *addr, bool jump)
{
	fault_signo = 0;
	fault_code = 0;
	fault_addr = NULL;
	fault_jump = jump;
	fault_resumed = false;

	k_thread_create(&noop_test_thread, noop_test_stack, K_THREAD_STACK_SIZEOF(noop_test_stack),
			fault_entry, raise_fn, (void *)(intptr_t)signo, addr,
			K_LOWEST_APPLICATION_THREAD_PRIO, K_USER | K_INHERIT_PERMS, K_NO_WAIT);
	zassert_ok(k_thread_join(&noop_test_thread, K_FOREVER));
	zassert_ok(k_sig_action(signo, &(struct k_sig_action){.handler = K_SIG_DFL}, NULL));

	zassert_equal(fault_signo, signo, "signal %d, not %d", fault_signo, signo);
	zassert_false(fault_resumed, "the faulting code resumed");
}

static void k_sig_fault_unmapped(void)
{
	k_sig_fault_run(fault_store, K_SIG_SEGV, (void *)16, true);
	/* a memory protection unit tells no unmapped address from a forbidden one */
	zassert_equal(fault_code, IS_ENABLED(CONFIG_MMU) ? K_SEGV_MAPERR : K_SEGV_ACCERR, "code %d",
		      fault_code);
	zassert_equal(fault_addr, (void *)16);
}

static void k_sig_fault_kernel_memory(void)
{
	k_sig_fault_run(fault_store, K_SIG_SEGV, &noop_test_thread, true);
	/* absent from a user page table that leaves the kernel out (x86 KPTI) */
	zassert_true((fault_code == K_SEGV_ACCERR) || (fault_code == K_SEGV_MAPERR), "code %d",
		     fault_code);
	zassert_equal(fault_addr, (void *)&noop_test_thread);
}

static void k_sig_fault_handler_returns(void)
{
	k_sig_fault_run(fault_store, K_SIG_SEGV, (void *)16, false);
}

#ifdef FAULT_INSTRUCTIONS
static void k_sig_fault_undefined_instruction(void)
{
	k_sig_fault_run(fault_undefined, K_SIG_ILL, NULL, true);
	/* x86 reports an invalid opcode as an illegal operand, as Linux does */
	zassert_true((fault_code == K_ILL_ILLOPC) || (fault_code == K_ILL_ILLOPN), "code %d",
		     fault_code);
	zassert_not_null(fault_addr);
}

static void k_sig_fault_breakpoint(void)
{
	k_sig_fault_run(fault_breakpoint, K_SIG_TRAP, NULL, true);
	zassert_equal(fault_code, K_TRAP_BRKPT, "code %d", fault_code);
}
#endif /* FAULT_INSTRUCTIONS */

#ifdef FAULT_DIVIDE
static void k_sig_fault_divide(void)
{
	k_sig_fault_run(fault_divide, K_SIG_FPE, NULL, true);
	zassert_equal(fault_code, K_FPE_INTDIV, "code %d", fault_code);
}
#endif /* FAULT_DIVIDE */

#ifdef FAULT_X87_DIVIDE
static void k_sig_fault_x87_divide(void)
{
	k_sig_fault_run(fault_x87_divide, K_SIG_FPE, NULL, true);
	zassert_equal(fault_code, K_FPE_FLTDIV, "code %d", fault_code);
}
#endif /* FAULT_X87_DIVIDE */

ZTEST(signal, test_k_sig_fault)
{
	k_sig_fault_unmapped();
	k_sig_fault_kernel_memory();
	k_sig_fault_handler_returns();
#ifdef FAULT_INSTRUCTIONS
	k_sig_fault_undefined_instruction();
	k_sig_fault_breakpoint();
#endif /* FAULT_INSTRUCTIONS */
#ifdef FAULT_DIVIDE
	k_sig_fault_divide();
#endif /* FAULT_DIVIDE */
#ifdef FAULT_X87_DIVIDE
	k_sig_fault_x87_divide();
#endif /* FAULT_X87_DIVIDE */
}
#endif /* CONFIG_SIGNAL_FAULT */

static K_SEM_DEFINE(interrupt_sem, 0, 1);
static SYS_SEM_DEFINE(interrupt_sys_sem, 0, 1);
static ZTEST_BMEM volatile int interrupt_sleep_ret;
static ZTEST_BMEM volatile int interrupt_sys_sem_ret;
static ZTEST_BMEM volatile int interrupt_take_ret;
static ZTEST_BMEM volatile int interrupt_wait_ret;
static ZTEST_BMEM struct timespec interrupt_rem;
static ZTEST_BMEM volatile int interrupt_handled;
static ZTEST_BMEM volatile int interrupt_swap_ret;
static ZTEST_BMEM volatile int interrupt_swap_blocked;
static ZTEST_BMEM volatile int interrupt_swap_handled;
static ZTEST_BMEM volatile int interrupt_block_ret;
static ZTEST_BMEM volatile int interrupt_block_handled;
static ZTEST_BMEM volatile int interrupt_block_handled_after;

static void interrupt_handler(int sig, struct k_sig_info *info, void *ucontext)
{
	ARG_UNUSED(sig);
	ARG_UNUSED(info);
	ARG_UNUSED(ucontext);

	interrupt_handled++;
}

static void interrupt_wait_entry(void *arg1, void *arg2, void *arg3)
{
	struct k_sig_set mask;
	struct k_sig_set empty;
	struct k_sig_set cur;
	int handled;
	struct k_sig_action action = {
		.handler = interrupt_handler,
	};
	const struct timespec ten_s = {.tv_sec = 10};
	unsigned long token;

	ARG_UNUSED(arg1);
	ARG_UNUSED(arg2);
	ARG_UNUSED(arg3);

	zassert_ok(k_sig_emptyset(&mask));
	zassert_ok(k_sig_addset(&mask, K_SIG_USR1));
	zassert_ok(k_sig_mask(K_SIG_UNBLOCK, &mask, NULL));
	zassert_ok(k_sig_action(K_SIG_USR1, &action, NULL));

	/* a signal ends a sleep early, with the time left */
	interrupt_sleep_ret = sys_clock_nanosleep(SYS_CLOCK_MONOTONIC, 0, &ten_s, &interrupt_rem);
	/* a kernel thread may still hold the signal pending: it is not the next wait's */
	(void)k_sig_timedwait(&mask, NULL, K_NO_WAIT);

	/* and returns a pend marked interruptible -EINTR */
	if (z_sig_pend_begin(&token)) {
		interrupt_take_ret = k_sem_take(&interrupt_sem, K_SECONDS(10));
		(void)z_sig_pend_end(token);
	}
	(void)k_sig_timedwait(&mask, NULL, K_NO_WAIT);

	/* and ends a wait for other signals with -EINTR */
	zassert_ok(k_sig_emptyset(&mask));
	zassert_ok(k_sig_addset(&mask, K_SIG_USR2));
	interrupt_wait_ret = k_sig_timedwait(&mask, NULL, K_SECONDS(10));

	/* and a sys_sem take with -EINTR */
	interrupt_sys_sem_ret = sys_sem_take_interruptible(&interrupt_sys_sem, K_SECONDS(10));

	/*
	 * A wait under the mask a system call puts in place: a signal the mask lets through,
	 * which the thread's own mask blocks, ends the wait, and the thread's own mask is back
	 * once the handler ran.
	 */
	zassert_ok(k_sig_emptyset(&mask));
	zassert_ok(k_sig_addset(&mask, K_SIG_USR1));
	zassert_ok(k_sig_mask(K_SIG_BLOCK, &mask, NULL));
	zassert_ok(k_sig_emptyset(&empty));
	handled = interrupt_handled;
	z_sig_mask_swap(&empty);
	if (z_sig_pend_begin(&token)) {
		interrupt_swap_ret = k_sem_take(&interrupt_sem, K_SECONDS(10));
		(void)z_sig_pend_end(token);
	}
	z_sig_mask_unswap();
	zassert_ok(k_sig_mask(K_SIG_BLOCK, NULL, &cur));
	interrupt_swap_blocked = k_sig_ismember(&cur, K_SIG_USR1);
	interrupt_swap_handled = interrupt_handled - handled;

	/* one the mask blocks, which the thread's own mask lets through, waits for the return */
	zassert_ok(k_sig_mask(K_SIG_UNBLOCK, &mask, NULL));
	handled = interrupt_handled;
	z_sig_mask_swap(&mask);
	if (z_sig_pend_begin(&token)) {
		interrupt_block_ret = k_sem_take(&interrupt_sem, K_MSEC(300));
		(void)z_sig_pend_end(token);
	}
	interrupt_block_handled = interrupt_handled - handled;
	z_sig_mask_unswap();
	/* a delivery point */
	k_msleep(1);
	interrupt_block_handled_after = interrupt_handled - handled;

	action.handler = K_SIG_DFL;
	zassert_ok(k_sig_action(K_SIG_USR1, &action, NULL));
}

ZTEST(signal, test_k_sig_interrupts_wait)
{
	const uint32_t start = k_uptime_get_32();

	interrupt_sleep_ret = 0;
	interrupt_take_ret = 0;
	interrupt_wait_ret = 0;
	interrupt_sys_sem_ret = 0;
	interrupt_handled = 0;
	k_thread_create(&noop_test_thread, noop_test_stack, K_THREAD_STACK_SIZEOF(noop_test_stack),
			interrupt_wait_entry, NULL, NULL, NULL, K_LOWEST_APPLICATION_THREAD_PRIO, 0,
			K_NO_WAIT);
	for (int i = 0; i < 6; i++) {
		int rc;

		k_msleep(100);
		rc = k_sig_queue((k_pid_t)&noop_test_thread, K_SIG_USR1, (union k_sig_val){0},
				 K_SIG_SCOPE_THREAD);
		zassert_equal(rc, 0, "k_sig_queue() %d: %d", i, rc);
	}
	zassert_ok(k_thread_join(&noop_test_thread, K_FOREVER));

	zassert_true((k_uptime_get_32() - start) < 5000U, "the waits were not interrupted");
	zassert_equal(interrupt_sleep_ret, -EINTR);
	zassert_true(interrupt_rem.tv_sec >= 9, "time left %lld", (long long)interrupt_rem.tv_sec);
	zassert_equal(interrupt_take_ret, -EINTR);
	zassert_equal(interrupt_wait_ret, -EINTR);
	zassert_equal(interrupt_sys_sem_ret, -EINTR);
	zassert_equal(interrupt_swap_ret, -EINTR,
		      "the swapped mask did not let the signal through");
	zassert_equal(interrupt_swap_handled, 1, "handlers run during the wait: %d",
		      interrupt_swap_handled);
	zassert_equal(interrupt_swap_blocked, 1, "the thread's own mask did not come back");
	zassert_equal(interrupt_block_ret, -EAGAIN, "the swapped mask did not block the signal: %d",
		      interrupt_block_ret);
	zassert_equal(interrupt_block_handled, 0, "the handler ran under the mask that blocks it");
	zassert_equal(interrupt_block_handled_after, 1,
		      "the signal was not delivered once the call returned: %d",
		      interrupt_block_handled_after);
}

/*
 * A wait a caught signal interrupts restarts when the handler was installed with
 * K_SIG_SA_RESTART, and keeps its deadline however often it is interrupted; it fails with -EINTR
 * otherwise, always when the sleep asks for it (SYS_TIMER_NO_RESTART), and when its option is
 * disabled. A user thread restarts where the architecture enters the call again.
 */
enum restart_wait {
	RESTART_SLEEP,
	RESTART_TIMEDWAIT,
	RESTART_SEM,
	/* arg2: whether the wait restarts */
	RESTART_FUTEX,
};

static ZTEST_BMEM struct sys_sem restart_sys_sem;
static ZTEST_BMEM struct k_futex restart_futex;
static ZTEST_BMEM volatile int restart_ret;
static ZTEST_BMEM volatile uint32_t restart_ms;
static ZTEST_BMEM volatile int restart_handled;

static void restart_handler(int sig, struct k_sig_info *info, void *ucontext)
{
	ARG_UNUSED(sig);
	ARG_UNUSED(info);
	ARG_UNUSED(ucontext);

	restart_handled++;
}

static void restart_entry(void *arg1, void *arg2, void *arg3)
{
	const enum restart_wait wait = (enum restart_wait)POINTER_TO_INT(arg3);
	const struct timespec duration = {.tv_nsec = 300 * NSEC_PER_MSEC};
	struct k_sig_action action = {
		.handler = restart_handler,
		.flags = POINTER_TO_INT(arg1),
	};
	struct k_sig_set mask;
	uint32_t start;

	zassert_ok(k_sig_emptyset(&mask));
	zassert_ok(k_sig_addset(&mask, K_SIG_USR1));
	zassert_ok(k_sig_mask(K_SIG_UNBLOCK, &mask, NULL));
	zassert_ok(k_sig_action(K_SIG_USR1, &action, NULL));

	start = k_uptime_get_32();
	if (wait == RESTART_SLEEP) {
		restart_ret = sys_clock_nanosleep(SYS_CLOCK_MONOTONIC, POINTER_TO_INT(arg2),
						  &duration, NULL);
	} else if (wait == RESTART_SEM) {
		restart_ret = sys_sem_take_interruptible(&restart_sys_sem, K_MSEC(300));
	} else if (wait == RESTART_FUTEX) {
		restart_ret = k_futex_wait_interruptible(&restart_futex, 0, K_MSEC(300),
							 POINTER_TO_INT(arg2) != 0);
	} else {
		zassert_ok(k_sig_emptyset(&mask));
		zassert_ok(k_sig_addset(&mask, K_SIG_USR2));
		restart_ret = k_sig_timedwait(&mask, NULL, K_MSEC(300));
	}
	restart_ms = k_uptime_get_32() - start;

	action = (struct k_sig_action){.handler = K_SIG_DFL};
	zassert_ok(k_sig_action(K_SIG_USR1, &action, NULL));
}

/* a 300 ms wait that a signal interrupts every 50 ms */
static void restart_run(uint32_t options, int flags, int sleep_flags, enum restart_wait wait,
			int expect)
{
	restart_ret = 1;
	restart_ms = 0;
	restart_handled = 0;
	zassert_ok(sys_sem_init(&restart_sys_sem, 0, 1));
	(void)atomic_set(&restart_futex.val, 0);
	(void)atomic_clear(&restart_futex.waiters);

	k_thread_create(&noop_test_thread, noop_test_stack, K_THREAD_STACK_SIZEOF(noop_test_stack),
			restart_entry, INT_TO_POINTER(flags), INT_TO_POINTER(sleep_flags),
			INT_TO_POINTER(wait), K_LOWEST_APPLICATION_THREAD_PRIO, options, K_NO_WAIT);
	for (int i = 0; i < 5; i++) {
		k_msleep(50);
		(void)k_sig_queue((k_pid_t)&noop_test_thread, K_SIG_USR1, (union k_sig_val){0},
				  K_SIG_SCOPE_THREAD);
	}
	zassert_ok(k_thread_join(&noop_test_thread, K_FOREVER));

	zassert_true(restart_handled > 0, "no handler ran");
	zassert_equal(restart_ret, expect, "wait %d, flags %#x/%#x: %d", wait, flags, sleep_flags,
		      restart_ret);
	if (expect == -EINTR) {
		zassert_true(restart_ms < 250U, "the first signal did not end the wait: %u ms",
			     restart_ms);
	} else {
		/* restarted with the full timeout each time, it would end after 550 ms */
		zassert_true((restart_ms >= 290U) && (restart_ms < 500U),
			     "the wait did not keep its deadline: %u ms", restart_ms);
	}
}

static void k_sig_action_restart(uint32_t options)
{
	const bool restarts =
		((options & K_USER) == 0U) || IS_ENABLED(CONFIG_ARCH_HAS_SIGNAL_RESTART);
	const bool sleep = restarts && IS_ENABLED(CONFIG_SYS_CLOCK_NANOSLEEP_RESTART);
	const bool wait = restarts && IS_ENABLED(CONFIG_SIGNAL_TIMEDWAIT_RESTART);
	const bool sem = restarts && IS_ENABLED(CONFIG_SYS_SEM_TAKE_RESTART);

	restart_run(options, K_SIG_SA_RESTART, 0, RESTART_SLEEP, sleep ? 0 : -EINTR);
	restart_run(options, K_SIG_SA_RESTART, SYS_TIMER_NO_RESTART, RESTART_SLEEP, -EINTR);
	restart_run(options, 0, 0, RESTART_SLEEP, -EINTR);
	restart_run(options, K_SIG_SA_RESTART, 0, RESTART_TIMEDWAIT, wait ? -EAGAIN : -EINTR);
	restart_run(options, K_SIG_SA_RESTART, 0, RESTART_SEM, sem ? -ETIMEDOUT : -EINTR);
	restart_run(options, 0, 0, RESTART_SEM, -EINTR);
	restart_run(options, K_SIG_SA_RESTART, 1, RESTART_FUTEX, restarts ? -ETIMEDOUT : -EINTR);
	restart_run(options, K_SIG_SA_RESTART, 0, RESTART_FUTEX, -EINTR);
}

#ifndef CONFIG_PROCESS
static ZTEST_BMEM volatile bool action_owner_inherited;

static void action_owner_entry(void *arg1, void *arg2, void *arg3)
{
	struct k_sig_action action = {.handler = noop_sig_handler};

	ARG_UNUSED(arg2);
	ARG_UNUSED(arg3);

	if (arg1 != NULL) {
		/* installed, and left behind */
		zassert_ok(k_sig_action(K_SIG_USR1, &action, NULL));
		return;
	}
	zassert_ok(k_sig_action(K_SIG_USR1, NULL, &action));
	action_owner_inherited = action.handler == noop_sig_handler;
}

/* a thread's actions go with it: the next thread in its object starts with none */
static void k_sig_action_owner_exit(void)
{
	action_owner_inherited = true;
	for (int i = 1; i >= 0; --i) {
		k_thread_create(&noop_test_thread, noop_test_stack,
				K_THREAD_STACK_SIZEOF(noop_test_stack), action_owner_entry,
				INT_TO_POINTER(i), NULL, NULL, K_LOWEST_APPLICATION_THREAD_PRIO, 0,
				K_NO_WAIT);
		zassert_ok(k_thread_join(&noop_test_thread, K_FOREVER));
	}
	zassert_false(action_owner_inherited);
}
#endif /* !CONFIG_PROCESS */

ZTEST(signal, test_k_sig_action)
{
#ifndef CONFIG_PROCESS
	k_sig_action_owner_exit();
#endif /* !CONFIG_PROCESS */
	k_sig_action_restart(0);
#ifdef CONFIG_USERSPACE
	if (!IS_ENABLED(CONFIG_COVERAGE)) {
		k_sig_action_restart(K_USER | K_INHERIT_PERMS);
	}
#endif
}


static void *setup(void)
{
	k_sig_emptyset(&rt_sigset);

	for (int i = 0; i < K_SIG_NUM_RT; ++i) {
		k_sig_addset(&rt_sigset, (K_SIG_RTMIN + i));
	}

	return NULL;
}

static void before(void *arg)
{
	ARG_UNUSED(arg);

#ifdef CONFIG_USERSPACE
	k_thread_access_grant(k_current_get(), &noop_test_thread, &noop_test_stack);
#endif
}

ZTEST_SUITE(signal, NULL, setup, before, NULL, NULL);

/*
 * The handler's third argument is the context it was entered with: the mask k_sig_return()
 * installs, which the handler may change, and the stack it runs on.
 */
static ZTEST_BMEM struct k_sig_set ucontext_before;
static ZTEST_BMEM volatile bool ucontext_mask_matched;

static void ucontext_handler(int sig, struct k_sig_info *info, void *ucontext)
{
	struct k_sig_ucontext *const uc = ucontext;

	ARG_UNUSED(sig);
	ARG_UNUSED(info);

	ucontext_mask_matched = memcmp(&uc->mask, &ucontext_before, sizeof(uc->mask)) == 0;
	/* resume with K_SIG_USR2 blocked; K_SIG_KILL cannot be blocked this way either */
	zassert_ok(k_sig_addset(&uc->mask, K_SIG_USR2));
	zassert_ok(k_sig_addset(&uc->mask, K_SIG_KILL));
}

static void test_k_sig_ucontext_entry(void *arg1, void *arg2, void *arg3)
{
	struct k_sig_set set, after;
	struct k_sig_action act = {.handler = ucontext_handler};

	ARG_UNUSED(arg1);
	ARG_UNUSED(arg2);
	ARG_UNUSED(arg3);

	zassert_ok(k_sig_emptyset(&set));
	zassert_ok(k_sig_addset(&set, K_SIG_USR1));
	zassert_ok(k_sig_addset(&set, K_SIG_USR2));
	zassert_ok(k_sig_mask(K_SIG_UNBLOCK, &set, NULL));
	zassert_ok(k_sig_mask(K_SIG_SETMASK, NULL, &ucontext_before));
	zassert_ok(k_sig_action(K_SIG_USR1, &act, NULL));

	ucontext_mask_matched = false;
	zassert_ok(k_sig_queue((k_pid_t)k_current_get(), K_SIG_USR1, (union k_sig_val){0},
			       K_SIG_SCOPE_THREAD));
	k_msleep(0);
	k_msleep(0);

	zassert_true(ucontext_mask_matched, "the context did not carry the interrupted mask");
	zassert_ok(k_sig_mask(K_SIG_SETMASK, NULL, &after));
	zassert_equal(k_sig_ismember(&after, K_SIG_USR2), 1,
		      "the mask the handler set was not installed");
	if (k_is_user_context()) {
		zassert_equal(k_sig_ismember(&after, K_SIG_KILL), 0,
			      "K_SIG_KILL blocked through the context");
	}

	act.handler = K_SIG_DFL;
	zassert_ok(k_sig_action(K_SIG_USR1, &act, NULL));
	zassert_ok(k_sig_mask(K_SIG_SETMASK, &ucontext_before, NULL));
}

static void k_sig_ucontext_run(uint32_t options)
{
	k_thread_create(&noop_test_thread, noop_test_stack, K_THREAD_STACK_SIZEOF(noop_test_stack),
			test_k_sig_ucontext_entry, NULL, NULL, NULL,
			K_LOWEST_APPLICATION_THREAD_PRIO, options, K_NO_WAIT);
	zassert_ok(k_thread_join(&noop_test_thread, K_FOREVER));
}

ZTEST(signal, test_k_sig_ucontext)
{
	k_sig_ucontext_run(0);
#ifdef CONFIG_USERSPACE
	if (!IS_ENABLED(CONFIG_COVERAGE)) {
		k_sig_ucontext_run(K_USER | K_INHERIT_PERMS);
	}
#endif
}

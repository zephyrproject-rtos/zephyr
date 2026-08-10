/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

#include <kernel_internal.h>

/*
 * A signal interrupts a wait that polls a shared signal (every reader of one
 * pipe waits on the same one): the target wakes, the other waiters do not
 * take its wake-up in its place.
 */

#define WAIT_STACK_SIZE 1024

static K_THREAD_STACK_DEFINE(wait_first_stack, WAIT_STACK_SIZE);
static K_THREAD_STACK_DEFINE(wait_second_stack, WAIT_STACK_SIZE);
static struct k_thread wait_first_thread;
static struct k_thread wait_second_thread;
static struct k_poll_signal wait_shared_sig;
static volatile int wait_first_interrupted = -1;
static volatile int wait_second_interrupted = -1;
static volatile bool wait_shared_ready;

static void wait_begin_handler(int sig, struct k_sig_info *info, void *ucontext)
{
	ARG_UNUSED(sig);
	ARG_UNUSED(info);
	ARG_UNUSED(ucontext);
}

/* the shape of an interruptible wait on a poll signal, as zvfs' waits are built */
static void wait_begin_entry(void *arg1, void *arg2, void *arg3)
{
	volatile int *interrupted = arg1;
	struct k_sig_action action = {.handler = wait_begin_handler};
	struct k_sig_set mask;
	struct k_poll_event ev = K_POLL_EVENT_INITIALIZER(K_POLL_TYPE_SIGNAL,
							  K_POLL_MODE_NOTIFY_ONLY,
							  &wait_shared_sig);
	unsigned long token;

	ARG_UNUSED(arg2);
	ARG_UNUSED(arg3);

	zassert_ok(k_sig_emptyset(&mask));
	zassert_ok(k_sig_addset(&mask, K_SIG_USR1));
	zassert_ok(k_sig_mask(K_SIG_UNBLOCK, &mask, NULL));
	zassert_ok(k_sig_action(K_SIG_USR1, &action, NULL));

	/* as a pipe reader does: wake, look for a signal or data, otherwise wait again */
	while (true) {
		if (!z_sig_wait_begin(&wait_shared_sig, &token)) {
			*interrupted = 1;
			break;
		}
		zassert_ok(k_poll(&ev, 1, K_FOREVER));
		if (z_sig_wait_end(token)) {
			*interrupted = 1;
			break;
		}
		if (wait_shared_ready) {
			*interrupted = 0;
			break;
		}
		k_poll_signal_reset(&wait_shared_sig);
	}

	action.handler = K_SIG_DFL;
	zassert_ok(k_sig_action(K_SIG_USR1, &action, NULL));
}

ZTEST(signal, test_z_sig_wait_begin)
{
	k_poll_signal_init(&wait_shared_sig);
	k_thread_access_grant(k_current_get(), &wait_first_thread, &wait_first_stack,
			      &wait_second_thread, &wait_second_stack);
	wait_shared_ready = false;
	wait_first_interrupted = -1;
	wait_second_interrupted = -1;

	/* the first to wait registers first on the signal: a raise reaches it first */
	k_thread_create(&wait_first_thread, wait_first_stack,
			K_THREAD_STACK_SIZEOF(wait_first_stack),
			wait_begin_entry, (void *)&wait_first_interrupted, NULL, NULL,
			K_LOWEST_APPLICATION_THREAD_PRIO, 0, K_NO_WAIT);
	k_msleep(50);
	k_thread_create(&wait_second_thread, wait_second_stack,
			K_THREAD_STACK_SIZEOF(wait_second_stack), wait_begin_entry,
			(void *)&wait_second_interrupted, NULL, NULL,
			K_LOWEST_APPLICATION_THREAD_PRIO, 0, K_NO_WAIT);
	k_msleep(50);

	/* a signal for the second waiter ends its wait, and only its wait */
	zassert_ok(k_sig_queue((k_pid_t)&wait_second_thread, K_SIG_USR1, (union k_sig_val){0},
			       K_SIG_SCOPE_THREAD));
	zassert_ok(k_thread_join(&wait_second_thread, K_MSEC(500)),
		   "the signalled waiter did not wake");
	zassert_equal(wait_second_interrupted, 1, "the signalled waiter saw no interrupt");
	zassert_equal(k_thread_join(&wait_first_thread, K_NO_WAIT), -EBUSY,
		      "the other waiter took the wake-up");
	zassert_equal(wait_first_interrupted, -1);

	/* the other waiter still ends on its own data, uninterrupted */
	wait_shared_ready = true;
	k_poll_signal_raise(&wait_shared_sig, 0);
	zassert_ok(k_thread_join(&wait_first_thread, K_MSEC(500)));
	zassert_equal(wait_first_interrupted, 0, "an uninterrupted wait reported an interrupt");
}

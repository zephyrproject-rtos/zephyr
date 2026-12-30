/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

/*
 * A pending signal the thread ignores (a child notification stays queued for
 * wait()) ahead of one it handles: the return to the thread delivers the
 * handled one, it does not stop at discarding the ignored one, which would
 * leave the handled one pending with nothing left to wake the thread.
 */

#define CLAIM_STACK_SIZE 1024

static K_THREAD_STACK_DEFINE(claim_stack, CLAIM_STACK_SIZE);
static struct k_thread claim_thread;
static ZTEST_BMEM volatile int claim_handled;
static ZTEST_BMEM volatile int claim_ret;

static void claim_handler(int sig, struct k_sig_info *info, void *ucontext)
{
	ARG_UNUSED(sig);
	ARG_UNUSED(info);
	ARG_UNUSED(ucontext);
	claim_handled++;
}

static void claim_entry(void *arg1, void *arg2, void *arg3)
{
	struct k_sig_action action = {.handler = claim_handler};
	struct k_sig_set mask;
	struct k_sig_set none;

	ARG_UNUSED(arg1);
	ARG_UNUSED(arg2);
	ARG_UNUSED(arg3);

	zassert_ok(k_sig_emptyset(&mask));
	zassert_ok(k_sig_addset(&mask, K_SIG_USR1));
	zassert_ok(k_sig_addset(&mask, K_SIG_CHLD));
	zassert_ok(k_sig_mask(K_SIG_UNBLOCK, &mask, NULL));
	zassert_ok(k_sig_action(K_SIG_USR1, &action, NULL));

	/*
	 * As pause() waits: a wait no signal in the set ends, repeated until a
	 * handler has run. Nothing but the delivery on the way out of the wait
	 * can end this loop: a deliverable signal left pending there is never
	 * delivered, and the next wait blocks for good.
	 */
	zassert_ok(k_sig_emptyset(&none));
	while (claim_handled == 0) {
		claim_ret = k_sig_timedwait(&none, NULL, K_FOREVER);
	}

	action.handler = K_SIG_DFL;
	zassert_ok(k_sig_action(K_SIG_USR1, &action, NULL));
}

/* the wait of a user thread ends through the return to user mode, a kernel thread's inline */
static void z_sig_claim_run(uint32_t options)
{
	claim_handled = 0;
	claim_ret = 1;

	k_thread_create(&claim_thread, claim_stack, K_THREAD_STACK_SIZEOF(claim_stack), claim_entry,
			NULL, NULL, NULL, K_LOWEST_APPLICATION_THREAD_PRIO, options, K_NO_WAIT);
	k_msleep(50);

	/*
	 * The ignored child notification first: its wake-up ends the wait, which finds
	 * nothing to do and waits again with the notification still queued. The handled
	 * signal arrives behind it.
	 */
	zassert_ok(k_sig_queue((k_pid_t)&claim_thread, K_SIG_CHLD, (union k_sig_val){0},
			       K_SIG_SCOPE_THREAD));
	k_msleep(50);
	zassert_ok(k_sig_queue((k_pid_t)&claim_thread, K_SIG_USR1, (union k_sig_val){0},
			       K_SIG_SCOPE_THREAD));

	zassert_ok(k_thread_join(&claim_thread, K_MSEC(3000)), "the wait did not end");
	zassert_equal(claim_ret, -EINTR, "the wait ended with %d", claim_ret);
	zassert_equal(claim_handled, 1,
		      "the handled signal behind the ignored one was not delivered");
}

ZTEST(signal, test_z_sig_claim)
{
	k_thread_access_grant(k_current_get(), &claim_thread, &claim_stack);

	z_sig_claim_run(0);
	if (IS_ENABLED(CONFIG_USERSPACE)) {
		z_sig_claim_run(K_USER | K_INHERIT_PERMS);
	}
}

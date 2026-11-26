/*
 * Copyright (c) 2026, Friedt Professional Engineering Services, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Deferred work on the return from a system call: a signal.
 *
 * Not compiled with __ZEPHYR_SUPERVISOR__: the trampoline runs in the thread's own mode, so a
 * user thread's handlers execute in user mode.
 */

#include <zephyr/internal/syscall_handler.h>
#include <zephyr/kernel.h>
#include <kernel_internal.h>

/* work pending somewhere: the generated wrappers test this inline, see syscall.h */
atomic_t z_syscall_work_pending;

/*
 * A wrapper reached from kernel code with interrupts locked - under a spinlock, half-way
 * through taking the current thread off the run queue - is not a delivery point.
 */
static bool z_syscall_hook_deliverable(void)
{
	unsigned int key = arch_irq_lock();
	bool unlocked = arch_irq_unlocked(key);

	arch_irq_unlock(key);

	return unlocked;
}

void z_sig_trampoline(void)
{
	struct k_sig_info info;
	struct k_sig_action action;
	struct k_sig_ucontext uc;

	k_sig_current(&info, &action, &uc);

#ifdef CONFIG_SIGNAL
	if ((action.flags & K_SIG_SA_RESETHAND) != 0) {
		struct k_sig_action reset_action = action;

		reset_action.handler = K_SIG_DFL;
		reset_action.flags &= ~K_SIG_SA_SIGINFO;

		(void)k_sig_action(info.signo, &reset_action, NULL);
	}
#endif /* CONFIG_SIGNAL */

	action.handler(info.signo, &info, &uc);
	k_sig_return(&uc);
}

#ifndef CONFIG_ARCH_HAS_SIGNAL_TRAMPOLINE
void arch_sig_trampoline(void)
{
	z_sig_trampoline();
}
#endif

#if defined(CONFIG_SIGNAL) && defined(CONFIG_USERSPACE)
static bool sig_restart_eintr(uint8_t state)
{
	return (state == Z_SIG_RESTART_EINTR) || (state == Z_SIG_RESTART_EINTR_ONLY);
}

/* the frame re-enters the interrupted call: now, or when the handler about to run returns */
static void sig_restart_user(k_tid_t tid, void *user, uint8_t state)
{
#ifdef CONFIG_ARCH_HAS_SIGNAL_RESTART
	arch_sig_restart(tid, user);
	tid->base.sig.restart = state;
	atomic_set(&tid->base.sig.work, 1);
#else
	ARG_UNUSED(user);
	ARG_UNUSED(state);
	/* the architecture cannot issue the call again: it fails with EINTR */
	tid->base.sig.restart = Z_SIG_RESTART_NONE;
#endif /* CONFIG_ARCH_HAS_SIGNAL_RESTART */
}
#endif /* CONFIG_SIGNAL && CONFIG_USERSPACE */

static int sig_handle(void *user)
{
	if (IS_ENABLED(CONFIG_USERSPACE)) {
		__ASSERT(!k_is_user_context(),
			 "%s() should not be called from userspace", __func__);
	}

	if (k_is_pre_kernel() || k_is_in_isr()) {
		return 0;
	}

	k_tid_t const tid = _current;
	struct k_sig_ctx *const ctx = &tid->base.sig;
	bool redirect = false;

#ifdef CONFIG_SIGNAL
	if (ctx->killed) {
		z_sig_kill_self();
	}
#endif /* CONFIG_SIGNAL */

	if (ctx->handling) {
		/* handlers run in series: the next delivery waits for k_sig_return() */
		return 0;
	}

#if defined(CONFIG_SIGNAL) && defined(CONFIG_USERSPACE)
	if ((user != NULL) && (ctx->restart == Z_SIG_RESTART_CALL)) {
		/* the restarted call returns */
		ctx->restart = Z_SIG_RESTART_NONE;
	}
#endif /* CONFIG_SIGNAL && CONFIG_USERSPACE */

#ifdef CONFIG_SIGNAL_FAULT
	if (!redirect) {
		redirect = z_sig_fault_claim(tid) != 0;
	}
#endif
#ifdef CONFIG_SIGNAL
	if (!redirect) {
		redirect = z_sig_claim(tid) != 0;
	}
#endif
	if (!redirect) {
#if defined(CONFIG_SIGNAL) && defined(CONFIG_USERSPACE)
		if ((user != NULL) && sig_restart_eintr(ctx->restart)) {
			/* no handler runs: the call does not fail */
			sig_restart_user(tid, user, Z_SIG_RESTART_CALL);
		}
#endif /* CONFIG_SIGNAL && CONFIG_USERSPACE */
		return 0;
	}

	ctx->handling = true;
#ifdef CONFIG_USERSPACE
	if (user != NULL) {
#ifdef CONFIG_SIGNAL
		if ((ctx->restart == Z_SIG_RESTART_EINTR) &&
		    ((ctx->action.flags & K_SIG_SA_RESTART) != 0)) {
			sig_restart_user(tid, user, Z_SIG_RESTART_PENDING);
		} else if (sig_restart_eintr(ctx->restart)) {
			ctx->restart = Z_SIG_RESTART_NONE;
		}
#endif /* CONFIG_SIGNAL */
		arch_sig_pre(tid, user);
	}
#endif

	return 1;
}

/* what a later return from a system call still has to look at */
static bool sig_work_remains(const struct k_sig_ctx *ctx)
{
	bool remains = false;

#ifdef CONFIG_SIGNAL
	remains = z_sig_pending_any(_current) || (ctx->restart != Z_SIG_RESTART_NONE);
#endif /* CONFIG_SIGNAL */
#ifdef CONFIG_SIGNAL_FAULT
	remains = remains || (ctx->fault != K_SIG_FAULT_NONE);
#endif /* CONFIG_SIGNAL_FAULT */

	return remains;
}

int z_sig_handle(void *user)
{
	struct k_sig_ctx *const ctx = &_current->base.sig;
	int ret;

	/* cleared before the scan: work queued during it sets the flag again */
	atomic_set(&ctx->work, 0);
	ret = sig_handle(user);
	if (sig_work_remains(ctx)) {
		atomic_set(&ctx->work, 1);
	}

	return ret;
}

void z_impl_k_sig_current(struct k_sig_info *info, struct k_sig_action *action,
			  struct k_sig_ucontext *uc)
{
	__ASSERT_NO_MSG(!k_is_pre_kernel());
	__ASSERT_NO_MSG(!k_is_in_isr());

	struct k_sig_ctx *const ctx = &_current->base.sig;

	*info = ctx->info;
	*action = ctx->action;
	*uc = (struct k_sig_ucontext){0};
#ifdef CONFIG_SIGNAL
	uc->mask = ctx->restore;
#endif
}

#ifdef CONFIG_USERSPACE
static inline void z_vrfy_k_sig_current(struct k_sig_info *info, struct k_sig_action *action,
					struct k_sig_ucontext *uc)
{
	K_OOPS(K_SYSCALL_MEMORY_WRITE(info, sizeof(*info)));
	K_OOPS(K_SYSCALL_MEMORY_WRITE(action, sizeof(*action)));
	K_OOPS(K_SYSCALL_MEMORY_WRITE(uc, sizeof(*uc)));

	z_impl_k_sig_current(info, action, uc);
}
#include <zephyr/syscalls/k_sig_current_mrsh.c>
#endif

void z_impl_k_sig_return(const struct k_sig_ucontext *uc)
{
	_current->base.sig.handling = false;
	/* the mask about to come back may let a pending signal through */
	atomic_set(&_current->base.sig.work, 1);
#if defined(CONFIG_SIGNAL) && defined(CONFIG_USERSPACE)
	if (_current->base.sig.restart == Z_SIG_RESTART_PENDING) {
		/* the context resumes in the interrupted call */
		_current->base.sig.restart = Z_SIG_RESTART_CALL;
		atomic_set(&_current->base.sig.work, 1);
	}
#endif /* CONFIG_SIGNAL && CONFIG_USERSPACE */
#ifdef CONFIG_USERSPACE
	if (k_is_in_user_syscall()) {
		arch_sig_post(_current, _current->syscall_frame);
	}
#endif

#ifdef CONFIG_SIGNAL
	if (uc != NULL) {
		/* the handler may have changed the mask the interrupted context resumes with */
		_current->base.sig.mask = uc->mask;
#ifdef CONFIG_USERSPACE
		if (k_is_in_user_syscall()) {
			(void)k_sig_delset(&_current->base.sig.mask, K_SIG_KILL);
			(void)k_sig_delset(&_current->base.sig.mask, K_SIG_STOP);
		}
#endif /* CONFIG_USERSPACE */
	} else {
		_current->base.sig.mask = _current->base.sig.restore;
	}
#endif /* CONFIG_SIGNAL */
}

#ifdef CONFIG_USERSPACE
static inline void z_vrfy_k_sig_return(const struct k_sig_ucontext *uc)
{
	struct k_sig_ucontext kuc;

	if (uc != NULL) {
		K_OOPS(k_usermode_from_copy(&kuc, uc, sizeof(kuc)));
		uc = &kuc;
	}
	z_impl_k_sig_return(uc);
}
#include <zephyr/syscalls/k_sig_return_mrsh.c>
#endif

void z_syscall_sig_check_slow(void)
{
#ifdef CONFIG_USERSPACE
	if (k_is_in_user_syscall()) {
		/*
		 * Reached from a syscall wrapper invoked in kernel context while a user
		 * syscall is in progress (e.g. k_kill() calling k_sig_queue()). Do not act
		 * here: that would run k_sig_return() -> arch_sig_post() against the outer
		 * syscall's frame with no matching arch_sig_pre(). The arch userspace-return
		 * path acts instead.
		 */
		return;
	}
#endif /* CONFIG_USERSPACE */

	if (k_is_pre_kernel() || k_is_in_isr() || !z_syscall_hook_deliverable()) {
		return;
	}

	k_tid_t const tid = _current;
	bool pending = false;

#ifdef CONFIG_SIGNAL
	pending = z_sig_pending_any(tid);
#endif
	if (pending) {
		while (z_sig_handle(NULL)) {
			z_sig_trampoline();
		}
	}
}

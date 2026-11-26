/*
 * Copyright (c) 2026, Friedt Professional Engineering Services, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#include <zephyr/kernel.h>

void arch_sig_pre(struct k_thread *thread, void *arg)
{
	struct arch_sig_ctx *const psf = arg;
	struct arch_sig_ctx *const backup = &thread->base.sig.user;

	/*
	 * Backup the original SP, PC (return address), LR, and R0 from PSF. The PSF is a
	 * four-word stack frame: it does not carry the callee-saved registers, which are
	 * captured separately in assembly at redirection.
	 */
	backup->sp = psf->sp;
	backup->lr = psf->lr;
	backup->r0 = psf->r0;
	backup->pc = psf->pc;

	/* a restart waits for the handler: it leaves with the interrupted context */
	memcpy(backup->args, backup->args_in, sizeof(backup->args));
	backup->restart = backup->redispatch;
	backup->redispatch = 0;

	/* Overwrite PC (return address) to resume execution in arch_sig_trampoline() */
	psf->pc = (unsigned long)arch_sig_trampoline;
}

void arch_sig_post(struct k_thread *thread, void *arg)
{
	struct arch_sig_ctx *const psf = arg;
	struct arch_sig_ctx *const backup = &thread->base.sig.user;

	/* Restore the original SP, PC (return address), LR, and R0 into PSF */
	psf->sp = backup->sp;
	psf->lr = backup->lr;
	psf->r0 = backup->r0;
	psf->pc = backup->pc;

	memcpy(backup->args_in, backup->args, sizeof(backup->args_in));
	backup->redispatch = backup->restart;
	backup->restart = 0;
}

#ifdef CONFIG_SIGNAL
void arch_sig_restart(struct k_thread *thread, void *arg)
{
	ARG_UNUSED(arg);

	/* the system call return path dispatches the call again (userspace.S) */
	thread->base.sig.user.redispatch = 1;
}
#endif /* CONFIG_SIGNAL */

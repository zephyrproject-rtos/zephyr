/*
 * Copyright (c) 2026, Friedt Professional Engineering Services, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <zephyr/kernel.h>

void arch_sig_pre(struct k_thread *thread, void *arg)
{
	struct arch_esf *const esf = arg;
	struct arch_sig_ctx *const sig = &thread->base.sig.user;

	/* Backup the original RA, SP, A0, S0, and MEPC into storage */
	sig->ra = esf->ra;
	sig->sp = esf->sp;
	sig->a0 = esf->a0;
	sig->s0 = esf->s0;
	sig->mepc = esf->mepc;
	/* the call registers: a restart enters the call again with them */
	sig->t0 = esf->t0;
	sig->a[0] = esf->a1;
	sig->a[1] = esf->a2;
	sig->a[2] = esf->a3;
	sig->a[3] = esf->a4;
	sig->a[4] = esf->a5;

	/* Overwrite MEPC to resume execution in arch_sig_trampoline() */
	esf->mepc = (unsigned long)arch_sig_trampoline;
}

void arch_sig_post(struct k_thread *thread, void *arg)
{
	struct arch_esf *const esf = arg;
	struct arch_sig_ctx *const sig = &thread->base.sig.user;

	/* Restore the original RA, SP, A0, S0, and MEPC into esf */
	esf->ra = sig->ra;
	esf->sp = sig->sp;
	esf->a0 = sig->a0;
	esf->s0 = sig->s0;
	esf->mepc = sig->mepc;
	/* t0 still names k_sig_return() for its exit path, which restores it */
	esf->a1 = sig->a[0];
	esf->a2 = sig->a[1];
	esf->a3 = sig->a[2];
	esf->a4 = sig->a[3];
	esf->a5 = sig->a[4];
}

#ifdef CONFIG_SIGNAL
void arch_sig_restart(struct k_thread *thread, void *arg)
{
	struct arch_esf *const esf = arg;

	/* back onto the ecall, with the a0 it was entered with */
	esf->a0 = thread->base.sig.user.a0_in;
	esf->mepc -= 4;
}
#endif /* CONFIG_SIGNAL */

/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 */

#include "sig_isoc.h"

#include <errno.h>
#include <signal.h>

#include <zephyr/kernel.h>
#include <zephyr/kernel/signal.h>

void (*signal(int sig, void (*func)(int)))(int)
{
	int ret;
	struct k_sig_action oact;
	struct k_sig_action act = {0};

	if (!z_isoc_sig_valid(sig)) {
		errno = EINVAL;
		return SIG_ERR;
	}

	if ((func == SIG_DFL) || (func == SIG_IGN)) {
		act.handler = (func == SIG_IGN) ? K_SIG_IGN : K_SIG_DFL;
	} else if (z_sig_shim != NULL) {
		/*
		 * The identical registration sigaction() makes for a plain handler, so a
		 * disposition installed through either function is visible to the other.
		 */
		act.handler = z_sig_shim;
		act.user_data = (void *)func;
	} else {
		/*
		 * Without the POSIX layer the handler takes delivery directly; it ignores the
		 * trailing arguments the kernel passes.
		 */
		act.handler = (k_sig_handler_t)func;
	}

	if ((func != SIG_DFL) && (func != SIG_IGN)) {
		/* a handler installed here restarts the calls it interrupts */
		act.flags = K_SIG_SA_RESTART;
	}

	/* ISO C dispositions carry no mask */
	k_sig_emptyset(&act.mask);

	ret = k_sig_action(sig, &act, &oact);
	if (ret < 0) {
		errno = -ret;
		return SIG_ERR;
	}

	if ((z_sig_shim != NULL) && (oact.handler == z_sig_shim)) {
		return (void (*)(int))oact.user_data;
	}

	return (void (*)(int))oact.handler;
}

/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_LIB_LIBC_COMMON_SOURCE_SIGNAL_SIG_ISOC_H_
#define ZEPHYR_LIB_LIBC_COMMON_SOURCE_SIGNAL_SIG_ISOC_H_

#include <signal.h>
#include <stdbool.h>

#include <zephyr/kernel.h>
#include <zephyr/kernel/signal.h>
#include <zephyr/toolchain.h>

/*
 * The ISO C dispositions must be representable as kernel dispositions, since signal() hands
 * them straight to k_sig_action() and hands k_sig_action()'s output straight back to the caller.
 */
BUILD_ASSERT((void *)SIG_DFL == K_SIG_DFL, "SIG_DFL does not match K_SIG_DFL");
BUILD_ASSERT((void *)SIG_IGN == K_SIG_IGN, "SIG_IGN does not match K_SIG_IGN");
BUILD_ASSERT((void *)SIG_ERR == K_SIG_ERR, "SIG_ERR does not match K_SIG_ERR");

/*
 * Every C library on Zephyr numbers signals as the kernel does, so signal() and raise() hand the
 * number straight to the kernel. The two numbers reserved for thread cancellation are not an
 * application's to act on.
 */
static inline bool z_isoc_sig_valid(int sig)
{
	return (sig > 0) && (sig != K_SIG_CANCEL) && (sig != K_SIG_RESERVED);
}

/*
 * Provided by the POSIX signals option group when it is linked; resolves to NULL otherwise. It is
 * the handler the POSIX layer registers with the kernel: it recovers the application handler from
 * the action's user_data and invokes it with the signal number.
 */
void z_sig_shim(int sig, struct k_sig_info *info, void *context) __attribute__((__weak__));

#endif /* ZEPHYR_LIB_LIBC_COMMON_SOURCE_SIGNAL_SIG_ISOC_H_ */

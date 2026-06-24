/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_LIB_LIBC_NEWLIB_INCLUDE_SIGNAL_H_
#define ZEPHYR_LIB_LIBC_NEWLIB_INCLUDE_SIGNAL_H_

#include_next <signal.h>

#if defined(_POSIX_C_SOURCE) || defined(__DOXYGEN__)

/*
 * Newlib's <signal.h> defines SIGRTMIN as 32. Match Linux/glibc NPTL layout:
 * reserve 32 (cancel) and 33, with application RT signals from 34.
 */
#undef SIGRTMIN
#define SIGRTMIN (CONFIG_THREAD_CANCEL_SIGNAL_NUMBER + 2)
#if defined(_POSIX_REALTIME_SIGNALS) || defined(__DOXYGEN__)
#undef SIGRTMAX
#define SIGRTMAX (SIGRTMIN + CONFIG_POSIX_RTSIG_MAX)
#else
#undef SIGRTMAX
#define SIGRTMAX SIGRTMIN
#endif

/*
 * Newlib's macro implementations of the following are unfortunately non-conformant
 *
 * - sigaddset()
 * - sigdelset()
 * - sigismember()
 *
 * For additional info, see
 * https://pubs.opengroup.org/onlinepubs/9799919799/functions/sigaddset.html
 * https://pubs.opengroup.org/onlinepubs/9799919799/functions/sigdelset.html
 * https://pubs.opengroup.org/onlinepubs/9799919799/functions/sigismember.html
 */
#undef sigaddset
#undef sigdelset
#undef sigismember

#if defined(_POSIX_REALTIME_SIGNALS)
#define _SIGEVENT_DECLARED
#define _SIGVAL_DECLARED
#endif

#endif /* defined(_POSIX_C_SOURCE) || defined(__DOXYGEN__) */

#if defined(_XOPEN_SOURCE) || defined(__DOXYGEN__)
/*
 * The context a three-argument handler receives. The interrupted thread's registers are kept
 * by the kernel, so the machine context is opaque.
 */
typedef struct {
	const void *__context;
} mcontext_t;

typedef struct ucontext {
	struct ucontext *uc_link;
	sigset_t uc_sigmask;
	stack_t uc_stack;
	mcontext_t uc_mcontext;
} ucontext_t;
#endif /* defined(_XOPEN_SOURCE) || defined(__DOXYGEN__) */

#endif /* ZEPHYR_LIB_LIBC_NEWLIB_INCLUDE_SIGNAL_H_ */

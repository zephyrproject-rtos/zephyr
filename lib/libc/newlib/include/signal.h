/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_LIB_LIBC_NEWLIB_INCLUDE_SIGNAL_H_
#define ZEPHYR_LIB_LIBC_NEWLIB_INCLUDE_SIGNAL_H_

#include_next <signal.h>

/*
 * Newlib numbers the signals beyond ISO C's six as Cygwin does (SIGUSR1 is 25). On Zephyr a
 * signal number means the same thing to the C library, to the POSIX layer and to the kernel, whose
 * numbering every <signal.h> follows; SIGEMT and SIGLOST, which newlib names and the kernel
 * does not, are no signals here.
 */
#include <zephyr/kernel/signal.h>
#undef SIGHUP
#define SIGHUP K_SIG_HUP
#undef SIGQUIT
#define SIGQUIT K_SIG_QUIT
#undef SIGTRAP
#define SIGTRAP K_SIG_TRAP
#undef SIGBUS
#define SIGBUS K_SIG_BUS
#undef SIGKILL
#define SIGKILL K_SIG_KILL
#undef SIGUSR1
#define SIGUSR1 K_SIG_USR1
#undef SIGUSR2
#define SIGUSR2 K_SIG_USR2
#undef SIGPIPE
#define SIGPIPE K_SIG_PIPE
#undef SIGALRM
#define SIGALRM K_SIG_ALRM
#undef SIGCHLD
#define SIGCHLD K_SIG_CHLD
#undef SIGCONT
#define SIGCONT K_SIG_CONT
#undef SIGSTOP
#define SIGSTOP K_SIG_STOP
#undef SIGTSTP
#define SIGTSTP K_SIG_TSTP
#undef SIGTTIN
#define SIGTTIN K_SIG_TTIN
#undef SIGTTOU
#define SIGTTOU K_SIG_TTOU
#undef SIGURG
#define SIGURG K_SIG_URG
#undef SIGXCPU
#define SIGXCPU K_SIG_XCPU
#undef SIGXFSZ
#define SIGXFSZ K_SIG_XFSZ
#undef SIGVTALRM
#define SIGVTALRM K_SIG_VTALRM
#undef SIGPROF
#define SIGPROF K_SIG_PROF
#undef SIGPOLL
#define SIGPOLL K_SIG_POLL
#undef SIGSYS
#define SIGSYS K_SIG_SYS
#undef SIGIOT
#define SIGIOT SIGABRT
#undef SIGCLD
#define SIGCLD SIGCHLD
#undef SIGIO
#define SIGIO SIGPOLL
#undef SIGEMT
#undef SIGLOST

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

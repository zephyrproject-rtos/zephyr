/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_LIB_LIBC_PICOLIBC_INCLUDE_SIGNAL_H_
#define ZEPHYR_LIB_LIBC_PICOLIBC_INCLUDE_SIGNAL_H_

#include_next <signal.h>

/*
 * Picolibc numbers the signals beyond ISO C's six as Cygwin does (SIGUSR1 is 30). On Zephyr a
 * signal number means the same thing to the C library, to the POSIX layer and to the kernel, whose
 * numbering every <signal.h> follows; SIGEMT and SIGLOST, which picolibc names and the kernel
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

#include <zephyr/toolchain.h>

#if defined(_POSIX_C_SOURCE) || defined(__DOXYGEN__)

/*
 * Picolibc's <signal.h> defines SIGRTMIN as 32. Match Linux/glibc NPTL layout:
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

#ifndef _PID_T_DECLARED
typedef __pid_t pid_t;
#define _PID_T_DECLARED
#endif

/*
 * si_code values as Linux numbers them, which the kernel's K_SI_* and per-signal fault codes
 * follow: SI_* zero or negative, the codes of each signal from 1. Picolibc's SI_* are positive
 * and it defines no fault codes.
 */
#undef SI_USER
#undef SI_QUEUE
#undef SI_TIMER
#undef SI_MESGQ
#undef SI_ASYNCIO
#define SI_USER    0
#define SI_QUEUE   (-1)
#define SI_TIMER   (-2)
#define SI_MESGQ   (-3)
#define SI_ASYNCIO (-4)

#define ILL_ILLOPC 1
#define ILL_ILLOPN 2
#define ILL_ILLADR 3
#define ILL_ILLTRP 4
#define ILL_PRVOPC 5
#define ILL_PRVREG 6
#define ILL_COPROC 7
#define ILL_BADSTK 8
#define FPE_INTDIV 1
#define FPE_INTOVF 2
#define FPE_FLTDIV 3
#define FPE_FLTOVF 4
#define FPE_FLTUND 5
#define FPE_FLTRES 6
#define FPE_FLTINV 7
#define FPE_FLTSUB 8
#define SEGV_MAPERR 1
#define SEGV_ACCERR 2
#define BUS_ADRALN 1
#define BUS_ADRERR 2
#define BUS_OBJERR 3
#if defined(_XOPEN_SOURCE) || defined(__DOXYGEN__)
#define TRAP_BRKPT 1
#define TRAP_TRACE 2
#endif

#if defined(_POSIX_THREADS) || defined(__DOXYGEN__)
int pthread_sigmask(int how, const sigset_t *ZRESTRICT set, sigset_t *ZRESTRICT oset);
#endif

/*
 * Picolibc's macro implementations of the following are unfortunately non-conformant
 *
 * - sigaddset()
 * - sigdelset()
 * - sigismember()
 *
 * For additional info, see
 * https://github.com/picolibc/picolibc/blob/\
 *   c1218d79199fbfbad400223502726563d24cb8e7/newlib/libc/include/signal.h#L248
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

#endif /* ZEPHYR_LIB_LIBC_PICOLIBC_INCLUDE_SIGNAL_H_ */

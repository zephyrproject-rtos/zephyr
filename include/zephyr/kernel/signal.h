/*
 * Copyright (c) 2024, Friedt Professional Engineering Services, Inc
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Kernel signal APIs
 */

#ifndef ZEPHYR_INCLUDE_ZEPHYR_KERNEL_SIGNAL_H_
#define ZEPHYR_INCLUDE_ZEPHYR_KERNEL_SIGNAL_H_

#include <zephyr/toolchain.h>
#include <zephyr/arch/exception.h>
#include <zephyr/sys/atomic_types.h>
#include <zephyr/sys/dlist.h>
#include <zephyr/sys/util.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Kernel Signal APIs
 * @defgroup k_sig_apis Kernel Signal APIs
 * @ingroup kernel_apis
 * @{
 */

/**
 * @brief Block signals in the accompanying @ref k_sig_set
 *
 * @see @ref k_sig_mask
 */
#define K_SIG_BLOCK 0

/**
 * @brief Set signals in the accompanying @ref k_sig_set
 *
 * @see @ref k_sig_mask
 */
#define K_SIG_SETMASK 2

/**
 * @brief Unblock signals in the accompanying @ref k_sig_set
 *
 * @see @ref k_sig_mask
 */
#define K_SIG_UNBLOCK 1

/**
 * @brief Thread cancellation (the Linux SIGCANCEL slot).
 *
 * @ref k_thread_cancel never queues it. Queued to a thread explicitly with @ref k_sig_queue, as
 * a runtime speaking the Linux ABI does, it runs the handler that runtime installed with
 * @ref k_sig_action or, by default, cancels the thread.
 */
#define K_SIG_CANCEL CONFIG_THREAD_CANCEL_SIGNAL_NUMBER

/** Reserved (Linux NPTL slot 33); not delivered to applications. */
#define K_SIG_RESERVED (CONFIG_THREAD_CANCEL_SIGNAL_NUMBER + 1)

/**
 * @brief Minimum realtime signal number
 *
 * Programs should only attempt to iterate over real-time signals relative to K_SIG_RTMIN and
 * @ref K_SIG_NUM_RT.
 *
 * For example:
 *
 * @code{.c}
 * for (int i = 0; i < K_SIG_NUM_RT; ++i) {
 *   int sig = K_SIG_RTMIN + i;
 *   // Do something with sig
 * }
 * @endcode
 *
 * @note K_SIG_RTMAX is intentionally not defined since it would inevitably lead to off-by-one
 * errors.
 */
#define K_SIG_RTMIN (CONFIG_THREAD_CANCEL_SIGNAL_NUMBER + 2)

/** @brief Number of supported realtime signals */
#define K_SIG_NUM_RT MAX(SIGNAL_SET_SIZE - K_SIG_RTMIN, 0)

/** @brief Default signal handler with respect to a specified signal */
#define K_SIG_DFL ((void *)0)
/** @brief Ignore a specified signal */
#define K_SIG_IGN ((void *)1)
/** @brief Signal handler error indictor */
#define K_SIG_ERR ((void *)(-1))

/**
 * @brief Signal action flag to reset the signal handler to @ref K_SIG_DFL and clear the
 * @ref K_SIG_SA_SIGINFO flag on entry to the signal handler
 */
#define K_SIG_SA_RESETHAND BIT(2)
/** @brief Signal action flag: no @ref K_SIG_CHLD when a child stops or continues */
#define K_SIG_SA_NOCLDSTOP BIT(0)
/** @brief Signal action flag to provide additional signal information to the signal handler */
#define K_SIG_SA_SIGINFO BIT(4)
/** @brief Signal action flag to indicate the signal being handled should not be blocked */
#define K_SIG_SA_NODEFER BIT(6)
/**
 * @brief Signal action flag: a system call the signal interrupts restarts when the handler returns
 */
#define K_SIG_SA_RESTART BIT(3)

/**
 * @brief Signal value
 *
 * This union is passed to @ref k_sig_queue and is embedded in @ref k_sig_info, as an output
 * parameter of @ref k_sig_timedwait.
 */
union k_sig_val {
	int sival_int; /**< Integer signal value */
	void *sival_ptr; /**< Pointer signal value */
};

/**
 * @brief Scope of a signal's target
 *
 * Selects what the handle passed to @ref k_sig_queue names.
 */
enum k_sig_scope {
	/** The thread the handle names: the signal pends on that thread while it blocks it */
	K_SIG_SCOPE_THREAD,
	/**
	 * The process (thread group) the handle names: the signal is delivered to one member
	 * thread that has it unblocked, and otherwise pends at process scope for the first
	 * member to unblock or wait for it
	 */
	K_SIG_SCOPE_PROCESS,
	/**
	 * The process group led by the process the handle names: delivered to every member
	 * process as @ref K_SIG_SCOPE_PROCESS would
	 */
	K_SIG_SCOPE_PGRP,
	/**
	 * Every process but the caller's and the reserved system processes; the handle is ignored
	 */
	K_SIG_SCOPE_ALL,
};

struct k_timer;

struct k_thread;

/**
 * @brief Signal info
 *
 * A pointer to an instance of this structure may be passed to @ref k_sig_timedwait to receive
 * additional signal information.
 */
struct k_sig_info {
	int signo; /**< Signal number */
	int code; /**< Additional signal code */
	union k_sig_val value; /**< Signal value */
#ifdef CONFIG_SIGNAL_FAULT
	/** Faulting data address of a memory fault, else the faulting instruction */
	void *addr;
#endif /* CONFIG_SIGNAL_FAULT */
#ifdef CONFIG_PROCESS
	/**
	 * Handle of the child process that changed state (@ref K_SIG_CHLD).
	 * An identity value (@ref k_pid_t): the child may already be reaped.
	 */
	struct k_thread *pid;
	/**
	 * Numeric ID of that child as the system layer numbers processes, captured
	 * when the notification is generated: the handle alone does not resolve
	 * once the child is reaped (0 without CONFIG_SYS_PROCESS)
	 */
	int child_id;
	/** Wait status of the child, in the K_WSTATUS_* encoding (@ref K_SIG_CHLD) */
	int status;
#endif /* CONFIG_PROCESS */
#ifdef CONFIG_TIMER_SIGNAL
	/**
	 * Timer that generated this signal (@ref K_SI_TIMER), as an opaque identifier
	 * (the Linux `si_timerid` analog); NULL for all other signals.
	 */
	struct k_timer *timer;
#endif /* CONFIG_TIMER_SIGNAL */
};

/**
 * @name Fault codes
 *
 * Values for the @c code member of @ref k_sig_info of a signal a fault generates (see
 * @kconfig{CONFIG_SIGNAL_FAULT}), per signal.
 *
 * @{
 */
#define K_SEGV_MAPERR 1 /**< Address not mapped */
#define K_SEGV_ACCERR 2 /**< Invalid permissions for a mapped address */
#define K_BUS_ADRALN 1 /**< Invalid address alignment */
#define K_BUS_ADRERR 2 /**< Nonexistent physical address */
#define K_BUS_OBJERR 3 /**< Object-specific hardware error */
#define K_ILL_ILLOPC 1 /**< Illegal opcode */
#define K_ILL_ILLOPN 2 /**< Illegal operand */
#define K_ILL_ILLADR 3 /**< Illegal addressing mode */
#define K_ILL_ILLTRP 4 /**< Illegal trap */
#define K_ILL_PRVOPC 5 /**< Privileged opcode */
#define K_ILL_PRVREG 6 /**< Privileged register */
#define K_ILL_COPROC 7 /**< Coprocessor error */
#define K_ILL_BADSTK 8 /**< Internal stack error */
#define K_FPE_INTDIV 1 /**< Integer divide by zero */
#define K_FPE_INTOVF 2 /**< Integer overflow */
#define K_FPE_FLTDIV 3 /**< Floating-point divide by zero */
#define K_FPE_FLTOVF 4 /**< Floating-point overflow */
#define K_FPE_FLTUND 5 /**< Floating-point underflow */
#define K_FPE_FLTRES 6 /**< Floating-point inexact result */
#define K_FPE_FLTINV 7 /**< Invalid floating-point operation */
#define K_FPE_FLTSUB 8 /**< Subscript out of range */
#define K_TRAP_BRKPT 1 /**< Breakpoint */
#define K_TRAP_TRACE 2 /**< Trace trap */
/**
 * @}
 */

/**
 * @brief Kernel signal reserved for system timer function-notification dispatch
 *
 * When @kconfig{CONFIG_TIMER_SIGNAL} is enabled, the highest signal number is reserved to wake
 * the system timer dispatcher (see sys_timer_create()); applications should not queue or wait
 * for it directly.
 */
#define K_SIG_SYS_TIMER SIGNAL_SET_SIZE

/** @brief A bitset large enough to contain all signal bits. */
struct k_sig_set {
	/** One bit per signal: signal number N is bit (N - 1) */
	unsigned long sig[DIV_ROUND_UP(MAX(SIGNAL_SET_SIZE, 1), BITS_PER_LONG)];
};

/**
 * @brief Signal handler function pointer type
 *
 * Function handler type for signal handling.
 */
typedef void (*k_sig_handler_t)(int sig, struct k_sig_info *info, void *context);

/** @brief Signal action descriptor */
struct k_sig_action {
	k_sig_handler_t handler; /**< Signal handler */
	struct k_sig_set mask; /**< Additional signals to block during signal handling */
	int flags; /**< Signal handling flags */
	/**
	 * Available for application use; stored and delivered with the action, and retrievable
	 * during signal handling via k_sig_current(). Layers that interpose their own
	 * @ref k_sig_handler_t can use it to carry the wrapped handler.
	 */
	void *user_data;
};

/**
 * @brief The context a signal handler is entered with
 *
 * The signal trampoline builds one on the handler's stack and passes its address as the
 * handler's third argument. k_sig_return() installs @a mask as the thread's signal mask, so a
 * handler that changes it chooses the mask the interrupted context resumes with; the signals that
 * cannot be blocked stay unblocked.
 */
struct k_sig_ucontext {
	struct k_sig_set mask; /**< The signal mask in force before delivery */
};

struct k_poll_signal;
struct k_thread;

/** @brief A stored reference to the thread a notification signals: gone when the thread is */
struct k_sig_target {
	sys_dnode_t node;     /**< Among the references to the thread */
	struct k_thread *tid; /**< The thread, or NULL */
	bool follow;          /**< It passes to another thread of the process when this one ends */
};

/** @brief Per-thread signal context */
struct k_sig_ctx {
	/** Non-zero when the return from a system call has work to do for the thread */
	atomic_t work;
#ifdef CONFIG_SIGNAL_TARGET
	/** The stored references to this thread */
	sys_dlist_t targets;
#endif /* CONFIG_SIGNAL_TARGET */
#ifdef CONFIG_SIGNAL
	struct k_sig_set mask; /**< Masked signals */
	/**
	 * The poll signal a blocking wait of this thread polls, raised when a signal is queued to
	 * it
	 */
	struct k_poll_signal *wait_sig;
	/** The thread pends in a wait signals interrupt (z_sig_pend_begin()) */
	bool pend_interruptible;
	/** A deliverable signal interrupted that wait: the pend returns -EINTR */
	bool pend_interrupted;
	/** Whether and how the thread's interrupted system call restarts (internal) */
	uint8_t restart;
	/** Tick at which the timeout of the interrupted system call ends */
	uint64_t deadline;
	/** A K_SIG_KILL reached the thread: it ends at its next return to user mode */
	bool killed;
#ifdef CONFIG_PROCESS_STOP
	/** A stop of the thread's process halted it: a continue resumes it */
	bool stopped;
#endif /* CONFIG_PROCESS_STOP */
	struct k_sig_set restore; /**< Signal mask to restore after handling signal */
	/**
	 * The mask a system call put in place for its wait: back when the call returns (internal)
	 */
	struct k_sig_set saved;
	/** @ref saved holds a mask to put back */
	bool has_saved;
#endif
	struct k_sig_info info; /**< Information about a signal being handled */
	struct k_sig_action action; /**< Action for a signal being handled */
	/** A handler is in progress: further deliveries wait for k_sig_return() */
	bool handling;
#ifdef CONFIG_SIGNAL_FAULT
	/** K_SIG_FAULT_* progress of a fault this thread took in user mode */
	uint8_t fault;
	/** The signal that fault generated */
	uint8_t fault_signo;
#endif /* CONFIG_SIGNAL_FAULT */
#if defined(CONFIG_SYSCALL_RETURN_HOOK) && defined(CONFIG_USERSPACE)
	struct arch_sig_ctx user; /**< Arch-specific userspace context for signal being handled */
#endif
#ifdef CONFIG_SIGNAL
	atomic_t pending; /**< Count of signals pending delivery */
	atomic_t delivered; /**< Count of signals delivered to a handler */
	/** Signal operations in flight that hold this thread: its object stays until they end */
	atomic_t pins;
#endif
};

/* Signal numbers used by Zephyr */

#define K_SIG_HUP 1 /**< Hangup */
#define K_SIG_INT 2 /**< Interrupt */
#define K_SIG_QUIT 3 /**< Quit */
#define K_SIG_ILL 4 /**< Illegal instruction */
#define K_SIG_TRAP 5 /**< Trace/breakpoint trap */
#define K_SIG_ABRT 6 /**< Aborted */
#define K_SIG_BUS 7 /**< Bus error */
#define K_SIG_FPE 8 /**< Arithmetic exception */
#define K_SIG_KILL 9 /**< Killed */
#define K_SIG_USR1 10 /**< User-defined signal 1 */
#define K_SIG_SEGV 11 /**< Invalid memory reference */
#define K_SIG_USR2 12 /**< User-defined signal 2 */
#define K_SIG_PIPE 13 /**< Broken pipe */
#define K_SIG_ALRM 14 /**< Alarm clock */
#define K_SIG_TERM 15 /**< Terminated */
/* 16 not used */
#define K_SIG_CHLD 17 /**< Child status changed */
#define K_SIG_CONT 18 /**< Continued */
#define K_SIG_STOP 19 /**< Stop executing */
#define K_SIG_TSTP 20 /**< Stopped */
#define K_SIG_TTIN 21 /**< Stopped (read) */
#define K_SIG_TTOU 22 /**< Stopped (write) */
#define K_SIG_URG 23 /**< Urgent I/O condition */
#define K_SIG_XCPU 24 /**< CPU time limit exceeded */
#define K_SIG_XFSZ 25 /**< File size limit exceeded */
#define K_SIG_VTALRM 26 /**< Virtual timer expired */
#define K_SIG_PROF 27 /**< Profiling timer expired */
/* 28 not used */
#define K_SIG_POLL 29 /**< Pollable event occurred */
/* 30 not used */
#define K_SIG_SYS 31 /**< Bad system call */
/* 32 is used for thread cancellation */
/* 33 is used for thread ownership change notification */

/**
 * @name Signal codes
 *
 * Values for the @c code member of @ref k_sig_info, identifying the origin of a queued signal.
 *
 * @{
 */
#define K_SI_QUEUE (-1) /**< Queued with k_sig_queue() */
/** Generated by a kernel timer expiry (see @kconfig{CONFIG_TIMER_SIGNAL}) */
#define K_SI_TIMER (-2)
#define K_SI_MSGQ  (-3) /**< Generated by message arrival (see @kconfig{CONFIG_MSGQ_NOTIFY}) */
/** Generated by asynchronous I/O completion (see @kconfig{CONFIG_SYS_AIO}) */
#define K_SI_ASYNCIO (-4)
#define K_SI_CLD_EXITED 1 /**< Child has exited (see @kconfig{CONFIG_PROCESS}) */
#define K_SI_CLD_KILLED 2 /**< Child was terminated by a signal and did not dump core */
#define K_SI_CLD_DUMPED 3 /**< Child was terminated by a signal and dumped core */
#define K_SI_CLD_TRAPPED 4 /**< Traced child has trapped */
#define K_SI_CLD_STOPPED 5 /**< Child has stopped */
#define K_SI_CLD_CONTINUED 6 /**< Stopped child has continued */
/**
 * @}
 */

/**
 * @}
 */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_ZEPHYR_KERNEL_SIGNAL_H_ */

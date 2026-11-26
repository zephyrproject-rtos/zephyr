/*
 * Copyright (c) 2024, Friedt Professional Engineering Services, Inc
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>
#include <stdalign.h>

#include <zephyr/internal/syscall_handler.h>
#include <zephyr/kernel.h>
#include <kernel_internal.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/math_extras.h>
#include <zephyr/sys/ring_buffer.h>
#include <zephyr/sys/thread.h>
#include <zephyr/sys/util.h>

#define UNMASKABLE_MASK (BIT64(K_SIG_KILL - 1) | BIT64(K_SIG_STOP - 1))

LOG_MODULE_REGISTER(k_sig, CONFIG_SIGNAL_LOG_LEVEL);

struct k_sig_fifo_element {
	k_tid_t tid;
#ifdef CONFIG_PROCESS
	/* non-NULL: pending at process scope; any member may claim it */
	struct k_process *proc;
#endif /* CONFIG_PROCESS */
	struct k_sig_info info;
	struct k_sig_action action;
#ifdef CONFIG_PROCESS_STOP
	/* the process's continue count when the signal was queued */
	uint32_t cont_gen;
#endif /* CONFIG_PROCESS_STOP */
};

/*
 * We use a ring buffer of bytes, where each byte is an index of an allocated k_sig_fifo_element
 * from the slab below. This should save some space, since 256 signals should be well beyond
 * enough to queue.
 */
BUILD_ASSERT(SIGNAL_QUEUE_SIZE > 0, "SIGQUEUE_MAX is too small");
BUILD_ASSERT(SIGNAL_QUEUE_SIZE <= BIT(BITS_PER_BYTE), "SIGQUEUE_MAX is too large");

BUILD_ASSERT(SIGNAL_SET_SIZE >= 0);

RING_BUF_DECLARE_STATIC(k_sig_fifo, SIGNAL_QUEUE_SIZE);
static struct k_poll_signal k_sig_fifo_ready = K_POLL_SIGNAL_INITIALIZER(k_sig_fifo_ready);
K_MEM_SLAB_DEFINE_STATIC(k_sig_slab, sizeof(struct k_sig_fifo_element), SIGNAL_QUEUE_SIZE,
			 alignof(struct k_sig_fifo_element));
#ifndef CONFIG_PROCESS
struct k_sig_fifo_element signal_actions[SIGNAL_ACTION_DB_SIZE];
#endif /* !CONFIG_PROCESS */

#ifndef CONFIG_PROCESS
/* signals pending at system scope: the single (figurative) process */
static atomic_t sig_pending_sys;
#endif /* !CONFIG_PROCESS */
static struct k_sig_fifo_element *const k_sig_array =
	(struct k_sig_fifo_element *)_k_mem_slab_buf_k_sig_slab;
static struct k_spinlock *const k_sig_lock = &k_sig_slab.lock;

static int z_sig_set_min(const struct k_sig_set *set, bool rt);
static void z_sig_unset(struct k_sig_set *result, const struct k_sig_set *set);
static void z_sig_orset(struct k_sig_set *result, const struct k_sig_set *set2);
static void z_sig_fifo_dump(void);
static k_sig_handler_t z_sig_resolve(int sig);
static void z_sig_handler_term(int sig, struct k_sig_info *info, void *ucontext);
static void z_sig_handler_core(int sig, struct k_sig_info *info, void *ucontext);
static int z_sig_action(int sig, const struct k_sig_action *act, struct k_sig_action *oact,
			k_tid_t tid);
static void z_sig_set_dump(const struct k_sig_set *set, const char *label);
#ifdef CONFIG_PROCESS_STOP
static void z_sig_handler_stop(int sig, struct k_sig_info *info, void *ucontext);
#endif /* CONFIG_PROCESS_STOP */

/*
 * A slot goes back with k_sig_lock held and without k_mem_slab_free(): that would wake
 * waiters under the scheduler lock, which is taken before k_sig_lock when a thread halts,
 * and nothing ever waits for a slot.
 */
static void sig_slab_put_unlocked(uint8_t pos)
{
	void *mem = &k_sig_array[pos];

	*(char **)mem = k_sig_slab.free_list;
	k_sig_slab.free_list = mem;
	k_sig_slab.info.num_used--;
}

static void sig_slab_put(uint8_t pos)
{
	K_SPINLOCK(k_sig_lock) {
		sig_slab_put_unlocked(pos);
	}
}

static void z_sig_slab_free_unlocked(uint8_t pos)
{
#ifdef CONFIG_TIMER_SIGNAL
	/* every caller of this function discards (rather than delivers) the signal */
	if (k_sig_array[pos].info.timer != NULL) {
		z_timer_sig_discarded(k_sig_array[pos].info.timer);
		k_sig_array[pos].info.timer = NULL;
	}
#endif /* CONFIG_TIMER_SIGNAL */

	sig_slab_put_unlocked(pos);
}

static bool sig_entry_for(const struct k_sig_fifo_element *entry, k_tid_t tid)
{
#ifdef CONFIG_PROCESS
	if ((entry->proc != NULL) && (entry->proc == tid->process)) {
		return true;
	}
#else
	if (entry->tid == NULL) {
		/* system scope: any thread of the single (figurative) process may claim */
		return true;
	}
#endif /* CONFIG_PROCESS */
	return entry->tid == tid;
}

static bool z_sig_pid_is_valid(k_pid_t pid)
{
	k_tid_t const tid = (k_tid_t)pid;
	const uint32_t invalid_states = _THREAD_DUMMY | _THREAD_DEAD | _THREAD_ABORTING;

	if (pid == NULL) {
		LOG_DBG("pid is NULL");
		return false;
	}

	if (!k_is_in_isr() && (_current == tid)) {
		return true;
	}

	if ((tid->base.thread_state & invalid_states) == 0) {
		return true;
	}

	LOG_DBG("thread state %x is invalid (invalid mask: %x)", tid->base.thread_state,
		invalid_states);

	return false;
}

static bool z_sig_is_valid(int signo)
{
	return (signo >= 0) && (signo <= K_SIG_RTMIN + K_SIG_NUM_RT);
}

static bool z_sig_may_be_caught(int signo)
{
	return !((signo == K_SIG_KILL) || (signo == K_SIG_STOP));
}

static bool z_sig_may_be_ignored(int signo)
{
	return !((signo == K_SIG_KILL) || (signo == K_SIG_STOP) || (signo == K_SIG_CONT));
}

#ifdef CONFIG_SIGNAL_TARGET
void z_sig_target_init(struct k_sig_target *ref)
{
	sys_dnode_init(&ref->node);
	ref->tid = NULL;
	ref->follow = false;
}

int z_sig_target_set(struct k_sig_target *ref, k_tid_t tid, bool follow)
{
	int ret = 0;

	K_SPINLOCK(k_sig_lock) {
		if (sys_dnode_is_linked(&ref->node)) {
			sys_dlist_remove(&ref->node);
		}
		ref->tid = NULL;
		ref->follow = follow;
		if (tid == NULL) {
			K_SPINLOCK_BREAK;
		}
		if (!z_sig_pid_is_valid(tid)) {
			ret = -ESRCH;
			K_SPINLOCK_BREAK;
		}
		ref->tid = tid;
		sys_dlist_append(&tid->base.sig.targets, &ref->node);
	}

	return ret;
}

void z_sig_target_clear(struct k_sig_target *ref)
{
	(void)z_sig_target_set(ref, NULL, false);
}

k_tid_t z_sig_target_get(const struct k_sig_target *ref)
{
	k_tid_t tid = NULL;

	K_SPINLOCK(k_sig_lock) {
		tid = ref->tid;
	}

	return tid;
}

void z_sig_target_copy(struct k_sig_target *ref, const struct k_sig_target *from)
{
	sys_dnode_init(&ref->node);
	K_SPINLOCK(k_sig_lock) {
		ref->tid = from->tid;
		ref->follow = from->follow;
		if (ref->tid != NULL) {
			sys_dlist_append(&ref->tid->base.sig.targets, &ref->node);
		}
	}
}

#ifdef CONFIG_USERSPACE
int z_sig_target_perms_inherit(const struct k_sig_target *ref, struct k_thread *child)
{
	k_tid_t const tid = z_sig_target_pin(ref);

	if (tid == NULL) {
		return -ESRCH;
	}
	k_thread_perms_inherit(tid, child);
	z_sig_unpin(tid);

	return 0;
}
#endif /* CONFIG_USERSPACE */

k_tid_t z_sig_target_pin(const struct k_sig_target *ref)
{
	k_tid_t tid = NULL;

	K_SPINLOCK(k_sig_lock) {
		tid = ref->tid;
		if (tid != NULL) {
			/* under the lock its thread has not ended yet */
			z_sig_pin(tid);
		}
	}

	return tid;
}

/* the references to a thread that ends: on to its successor, or to no thread */
static void sig_targets_pass(struct k_thread *tid, struct k_thread *successor)
{
	struct k_sig_target *ref, *next;

	K_SPINLOCK(k_sig_lock) {
		SYS_DLIST_FOR_EACH_CONTAINER_SAFE(&tid->base.sig.targets, ref, next, node) {
			sys_dlist_remove(&ref->node);
			ref->tid = ref->follow ? successor : NULL;
			if (ref->tid != NULL) {
				sys_dlist_append(&successor->base.sig.targets, &ref->node);
			}
		}
	}
}
#endif /* CONFIG_SIGNAL_TARGET */

static void z_sig_pending_unlocked(struct k_sig_set *set, struct k_thread *tid)
{
	k_sig_emptyset(set);
	for (size_t i = 0, N = ring_buf_size_get(&k_sig_fifo); i < N; ++i) {
		uint8_t pos;
		struct k_sig_fifo_element *entry;

		ring_buf_get(&k_sig_fifo, &pos, 1);
		entry = &((struct k_sig_fifo_element *)k_sig_slab.buffer)[pos];

		if (sig_entry_for(entry, tid) && !k_is_in_isr()) {
			k_sig_addset(set, entry->info.signo);
		}
		ring_buf_put(&k_sig_fifo, &pos, 1);
	}
}

int z_impl_k_sig_action(int sig, const struct k_sig_action *act, struct k_sig_action *oact)
{
	return z_sig_action(sig, act, oact, _current);
}

#ifdef CONFIG_USERSPACE
int z_vrfy_k_sig_action(int sig, const struct k_sig_action *act, struct k_sig_action *oact)
{
	if (act != NULL) {
		K_OOPS(K_SYSCALL_MEMORY_READ(act, sizeof(*act)));
	}
	if (oact != NULL) {
		K_OOPS(K_SYSCALL_MEMORY_WRITE(oact, sizeof(*oact)));
	}

	return z_impl_k_sig_action(sig, act, oact);
}
#include <zephyr/syscalls/k_sig_action_mrsh.c>
#endif

/*
 * Scan the queue for a pending signal targeting tid that is in 'match', preferring
 * real-time signals; on success store its queue index in *pos. ignore_mask scans
 * past tid's signal mask (e.g. for timed wait).
 */
static bool z_sig_match(const struct k_sig_set *match, uint8_t *pos, k_tid_t tid, bool ignore_mask)
{
	bool found = false;
	/* if filter_signo <= 0, any signal will do, otherwise choose only the specified signal */
	int filter_sig = 0;
	struct k_sig_set set;
	struct k_sig_set pend;
	struct k_sig_set *const mask = &tid->base.sig.mask;

	K_SPINLOCK(k_sig_lock) {
		z_sig_pending_unlocked(&pend, tid);

		z_sig_set_dump(match, "match  : ");
		z_sig_set_dump(&pend, "pending: ");
		z_sig_set_dump(mask, "mask:    ");

		if (ignore_mask) {
			ARRAY_FOR_EACH(set.sig, i) {
				set.sig[i] = match->sig[i] & pend.sig[i];
			}
		} else {
			ARRAY_FOR_EACH(set.sig, i) {
				set.sig[i] = match->sig[i] & pend.sig[i] & ~mask->sig[i];
			}
		}

		if (k_sig_setisempty(&set)) {
			found = false;
			K_SPINLOCK_BREAK;
		}

		filter_sig = z_sig_set_min(&set, true);

		for (int i = 0, N = ring_buf_size_get(&k_sig_fifo); i < N; ++i) {
			uint8_t p;
			struct k_sig_fifo_element *entry;

			ring_buf_get(&k_sig_fifo, &p, 1);
			entry = &k_sig_array[p];

			if (!found && sig_entry_for(entry, tid) && (filter_sig > 0) &&
			    (entry->info.signo == filter_sig)) {
				*pos = p;
				found = true;
			} else if (!found && sig_entry_for(entry, tid) && (filter_sig <= 0) &&
				   ((bool)k_sig_ismember(&set, entry->info.signo))) {
				*pos = p;
				found = true;
			} else {
				ring_buf_put(&k_sig_fifo, &p, 1);
			}
		}
	}

	return found;
}

/* queued to the thread itself, not claimable by its process */
static bool sig_entry_thread_scoped(const struct k_sig_fifo_element *entry, k_tid_t tid)
{
#ifdef CONFIG_PROCESS
	if (entry->proc != NULL) {
		return false;
	}
#endif /* CONFIG_PROCESS */
	return entry->tid == tid;
}

#ifdef CONFIG_PROCESS_STOP
bool z_sig_is_pending(struct k_thread *tid, int signo)
{
	struct k_sig_set pend;

	K_SPINLOCK(k_sig_lock) {
		z_sig_pending_unlocked(&pend, tid);
	}

	return k_sig_ismember(&pend, signo) == 1;
}

/* generation of CONT discards the pending stop signals of the process, and vice versa */
void z_sig_process_discard(struct k_process *proc, const struct k_sig_set *set)
{
	K_SPINLOCK(k_sig_lock) {
		for (size_t i = 0, N = ring_buf_size_get(&k_sig_fifo); i < N; ++i) {
			uint8_t pos;
			struct k_sig_fifo_element *entry;
			struct k_process *scope;

			ring_buf_get(&k_sig_fifo, &pos, 1);
			entry = &k_sig_array[pos];
			scope = (entry->proc != NULL) ? entry->proc : entry->tid->process;
			if ((scope == proc) && (k_sig_ismember(set, entry->info.signo) == 1)) {
				if (entry->proc != NULL) {
					atomic_dec(&entry->proc->sig_pending);
				} else {
					atomic_dec(&entry->tid->base.sig.pending);
				}
				atomic_dec(&z_syscall_work_pending);
				z_sig_slab_free_unlocked(pos);
			} else {
				ring_buf_put(&k_sig_fifo, &pos, 1);
			}
		}
	}
}
#endif /* CONFIG_PROCESS_STOP */

void z_sig_thread_drop(struct k_thread *tid)
{
	K_SPINLOCK(k_sig_lock) {
		for (size_t i = 0, N = ring_buf_size_get(&k_sig_fifo); i < N; ++i) {
			uint8_t pos;
			struct k_sig_fifo_element *entry;

			ring_buf_get(&k_sig_fifo, &pos, 1);
			entry = &k_sig_array[pos];
			if (sig_entry_thread_scoped(entry, tid)) {
				atomic_dec(&tid->base.sig.pending);
				atomic_dec(&z_syscall_work_pending);
				z_sig_slab_free_unlocked(pos);
			} else {
				ring_buf_put(&k_sig_fifo, &pos, 1);
			}
		}
#ifndef CONFIG_PROCESS
		ARRAY_FOR_EACH(signal_actions, i) {
			if (signal_actions[i].tid == tid) {
				signal_actions[i] = (struct k_sig_fifo_element){0};
			}
		}
#endif /* !CONFIG_PROCESS */
		/*
		 * none of the object's entries is left: its counters start anew, not from its
		 * memory
		 */
		atomic_clear(&tid->base.sig.pending);
		atomic_clear(&tid->base.sig.delivered);
	}
	tid->base.sig.restart = Z_SIG_RESTART_NONE;
	tid->base.sig.killed = false;
}

#ifdef CONFIG_PROCESS_STOP
/* signo stops tid's process: unblocked, and its action is the default stop */
/* the continue count of the process a signal to tid, or to proc, is for */
static uint32_t sig_cont_gen(k_tid_t tid, struct k_process *proc)
{
	if (proc == NULL) {
		proc = tid->process;
	}

	return (proc != NULL) ? proc->cont_gen : 0U;
}

static bool sig_stops_in_place(k_tid_t tid, int signo)
{
	struct k_sig_action action;

	if ((signo != K_SIG_STOP) && (signo != K_SIG_TSTP) && (signo != K_SIG_TTIN) &&
	    (signo != K_SIG_TTOU)) {
		return false;
	}
	if (k_sig_ismember(&tid->base.sig.mask, signo) != 0) {
		/* it pends until unblocked, and stops the process when claimed */
		return false;
	}
	if (z_sig_action(signo, NULL, &action, tid) < 0) {
		return false;
	}
	if (action.handler == K_SIG_DFL) {
		action.handler = z_sig_resolve(signo);
	}

	return action.handler == z_sig_handler_stop;
}
#endif /* CONFIG_PROCESS_STOP */

/* tid has signo unblocked and its action, explicit or default, is to ignore it */
static bool sig_ignored_unblocked(k_tid_t tid, int signo)
{
	struct k_sig_action action;

	if (k_sig_ismember(&tid->base.sig.mask, signo) != 0) {
		return false;
	}
	if (z_sig_action(signo, NULL, &action, tid) < 0) {
		return false;
	}
	if (action.handler == K_SIG_DFL) {
		action.handler = z_sig_resolve(signo);
	}

	return action.handler == K_SIG_IGN;
}

/* a deliverable signal is pending for the current thread: unblocked, not ignored */
bool z_sig_interrupts(void)
{
	struct k_sig_set pend;
	struct k_sig_action action;

	if (_current->base.sig.killed) {
		return true;
	}
	if (_current->base.sig.handling) {
		/* handlers run in series: a call one makes waits for nothing to be delivered */
		return false;
	}

	K_SPINLOCK(k_sig_lock) {
		z_sig_pending_unlocked(&pend, _current);
	}
	z_sig_unset(&pend, &_current->base.sig.mask);

	for (int signo = 1; signo <= SIGNAL_SET_SIZE; signo++) {
		if (k_sig_ismember(&pend, signo) != 1) {
			continue;
		}
		if (z_sig_action(signo, NULL, &action, _current) < 0) {
			return true;
		}
		if (action.handler == K_SIG_DFL) {
			action.handler = z_sig_resolve(signo);
		}
		if (action.handler != K_SIG_IGN) {
			return true;
		}
	}

	return false;
}

static void z_sig_wait_set(struct k_poll_signal *sig)
{
	K_SPINLOCK(k_sig_lock) {
		_current->base.sig.wait_sig = sig;
	}
}

bool z_sig_wait_begin(struct k_poll_signal *sig, unsigned long *token)
{
	z_sig_wait_set(sig);
	*token = (unsigned long)atomic_get(&_current->base.sig.delivered);
	if (z_sig_interrupts()) {
		z_sig_wait_set(NULL);
		return false;
	}

	return true;
}

bool z_sig_wait_end(unsigned long token)
{
	z_sig_wait_set(NULL);

	/* claimed for delivery on the way back to user mode, or still to be claimed */
	return ((unsigned long)atomic_get(&_current->base.sig.delivered) != token) ||
	       z_sig_interrupts();
}

bool z_sig_pend_begin(unsigned long *token)
{
	struct k_sig_ctx *const ctx = &_current->base.sig;

	ctx->pend_interrupted = false;
	ctx->pend_interruptible = true;
	*token = (unsigned long)atomic_get(&ctx->delivered);
	if (z_sig_interrupts()) {
		ctx->pend_interruptible = false;
		return false;
	}

	return true;
}

bool z_sig_pend_end(unsigned long token)
{
	struct k_sig_ctx *const ctx = &_current->base.sig;

	ctx->pend_interruptible = false;
	ctx->pend_interrupted = false;

	return ((unsigned long)atomic_get(&ctx->delivered) != token) || z_sig_interrupts();
}

bool z_sig_interrupted(unsigned long token, bool restart, k_timepoint_t end)
{
	struct k_sig_ctx *const ctx = &_current->base.sig;

	BUILD_ASSERT(sizeof(end) <= sizeof(ctx->deadline));

	if (ctx->handling) {
		return false;
	}

#ifdef CONFIG_USERSPACE
	if (k_is_in_user_syscall()) {
		/* the return to user mode delivers the signal and decides */
		memcpy(&ctx->deadline, &end, sizeof(end));
		ctx->restart = restart ? Z_SIG_RESTART_EINTR : Z_SIG_RESTART_EINTR_ONLY;
		atomic_set(&ctx->work, 1);
		return false;
	}
#endif /* CONFIG_USERSPACE */

	ARG_UNUSED(end);

	/* a kernel thread runs the handler here, unless a system call of its wait already did */
	if ((unsigned long)atomic_get(&ctx->delivered) == token) {
		z_syscall_sig_check_slow();
	}
	if ((unsigned long)atomic_get(&ctx->delivered) == token) {
		/* no handler ran: wait on, unless the signal cannot be delivered here */
		return !z_sig_interrupts();
	}
#ifdef CONFIG_PROCESS_STOP
	if (ctx->action.handler == z_sig_handler_stop) {
		return true;
	}
#endif /* CONFIG_PROCESS_STOP */

	return restart && ((ctx->action.flags & K_SIG_SA_RESTART) != 0);
}

bool z_sig_restarting(void)
{
	struct k_sig_ctx *const ctx = &_current->base.sig;

	return (ctx->restart == Z_SIG_RESTART_CALL) && !ctx->handling;
}

void z_sig_mask_swap(const struct k_sig_set *mask)
{
	struct k_sig_ctx *const ctx = &_current->base.sig;

	if (!ctx->has_saved) {
		ctx->saved = ctx->mask;
		ctx->has_saved = true;
	}
	ctx->mask = *mask;
	/* the return puts the mask back */
	atomic_set(&ctx->work, 1);
	ctx->mask.sig[0] &= ~UNMASKABLE_MASK;
}

void z_sig_mask_unswap(void)
{
	struct k_sig_ctx *const ctx = &_current->base.sig;

	/* a signal the wait let through is due: the delivery at the return puts the mask back */
	if (ctx->has_saved && !z_sig_interrupts()) {
		ctx->mask = ctx->saved;
		ctx->has_saved = false;
	}
}

k_timepoint_t z_sig_deadline(k_timeout_t timeout)
{
	k_timepoint_t end;

	if (z_sig_restarting()) {
		memcpy(&end, &_current->base.sig.deadline, sizeof(end));
	} else {
		end = sys_timepoint_calc(timeout);
	}

	return end;
}

/* the thread a queued signal reaches, if it is in a wait that signal interrupts */
static void z_sig_interrupt_target(k_tid_t pid, struct k_process *proc, int signo)
{
	k_tid_t tid = pid;
	bool member = false;

#ifdef CONFIG_PROCESS
	if ((tid == NULL) && (proc != NULL)) {
		/* comes pinned */
		tid = z_process_sig_target(proc, signo);
		member = tid != NULL;
	}
#else
	ARG_UNUSED(proc);
#endif /* CONFIG_PROCESS */
	if ((tid != NULL) && (k_sig_ismember(&tid->base.sig.mask, signo) == 0)) {
		z_sched_sig_interrupt(tid);
	}
	if (member) {
		z_sig_unpin(tid);
	}
}


/* a kill reaches a thread however it runs; false when the thread is gone already */
static bool sig_kill_force(k_tid_t tid)
{
	if (k_sig_ismember(&tid->base.sig.mask, K_SIG_KILL) == 1) {
		/* a kernel thread that blocks it takes it once it unblocks it */
		return true;
	}
#ifdef CONFIG_PROCESS
	if (z_process_kill(tid->process)) {
		/* directed at one member or not, it ends the whole process */
		return true;
	}
#endif /* CONFIG_PROCESS */
	if ((tid->base.user_options & K_USER) == 0U) {
		if (tid == _current) {
			/* the return from the system call that sent it ends the thread */
			return true;
		}
		/* a kernel thread has no user context to leave by */
		k_thread_abort(tid);
		return false;
	}
	tid->base.sig.killed = true;
	atomic_set(&tid->base.sig.work, 1);
	z_sched_kick(tid);

	return true;
}

static void sig_wake(struct k_sig_wake *wake);

void z_sig_wake(struct k_sig_wake *wake)
{
	sig_wake(wake);
	if (wake->pinned) {
		wake->pinned = false;
		z_sig_unpin(wake->tid);
	}
}

static void sig_wake(struct k_sig_wake *wake)
{
#ifdef CONFIG_PROCESS_STOP
	if (wake->stop) {
		z_process_stop(wake->tid->process, wake->signo, wake->cont_gen);
		return;
	}
#endif /* CONFIG_PROCESS_STOP */
	if (wake->signo == 0) {
		/* the signal was discarded, or only checked for */
		return;
	}
	if ((wake->signo == K_SIG_KILL) && (wake->tid != NULL) && !sig_kill_force(wake->tid)) {
		return;
	}
#ifdef CONFIG_PROCESS
	if ((wake->signo == K_SIG_KILL) && (wake->tid == NULL)) {
		(void)z_process_kill(wake->proc);
	}
#endif /* CONFIG_PROCESS */
	if (wake->wait_sig != NULL) {
		/* the target blocks in a wait signals interrupt: it returns to claim */
		/*
		 * The signal may have other pollers, every reader of one pipe, and
		 * a raise wakes one of them: wake them all, the others find no
		 * signal of their own and wait again.
		 */
		z_poll_signal_raise_all(wake->wait_sig, 0);
	}
	k_poll_signal_raise(&k_sig_fifo_ready, (int)(intptr_t)wake->tid);
	z_sig_interrupt_target(wake->tid, wake->proc, wake->signo);
}

static int z_sig_queue_wake(k_pid_t pid, int signo, union k_sig_val value, int code,
			    struct k_timer *timer, k_pid_t child_pid, int child_status,
			    int child_id, struct k_process *proc, bool resolved,
			    struct k_sig_wake *wake);

static int z_sig_queue_common(k_pid_t pid, int signo, union k_sig_val value, int code,
			      struct k_timer *timer, k_pid_t child_pid, int child_status,
			      int child_id, struct k_process *proc, bool resolved)
{
	return z_sig_queue_wake(pid, signo, value, code, timer, child_pid, child_status, child_id,
				proc, resolved, NULL);
}

static int sig_queue_wake(k_pid_t pid, int signo, union k_sig_val value, int code,
			  struct k_timer *timer, k_pid_t child_pid, int child_status, int child_id,
			  struct k_process *proc, bool resolved, struct k_sig_wake *wake);

static int z_sig_queue_wake(k_pid_t pid, int signo, union k_sig_val value, int code,
			    struct k_timer *timer, k_pid_t child_pid, int child_status,
			    int child_id, struct k_process *proc, bool resolved,
			    struct k_sig_wake *wake)
{
	int ret;

	if (pid != NULL) {
		/* the caller's to name: held from here until its wake is done */
		z_sig_pin(pid);
	}
	ret = sig_queue_wake(pid, signo, value, code, timer, child_pid, child_status, child_id,
			     proc, resolved, wake);
	if ((wake != NULL) && (wake->tid != NULL)) {
		wake->pinned = true;
	} else if (pid != NULL) {
		z_sig_unpin(pid);
	}

	return ret;
}

static int sig_queue_wake(k_pid_t pid, int signo, union k_sig_val value, int code,
			  struct k_timer *timer, k_pid_t child_pid, int child_status, int child_id,
			  struct k_process *proc, bool resolved, struct k_sig_wake *wake)
{
	struct k_sig_wake w = {.tid = pid, .proc = proc, .signo = signo};
#ifdef CONFIG_PROCESS
	const bool system = false;
#else
	/* a NULL pid from a resolved kernel path pends at system scope */
	const bool system = resolved && (pid == NULL);
#endif /* CONFIG_PROCESS */

	if (wake != NULL) {
		/* a call that queues nothing has nothing to wake */
		*wake = (struct k_sig_wake){0};
	}

	if ((signo < 0) || (signo > SIGNAL_SET_SIZE)) {
		LOG_DBG("invalid signo %d", signo);
		return -EINVAL;
	}

	if (!system && (proc == NULL) && !z_sig_pid_is_valid(pid)) {
		LOG_DBG("invalid pid %p", pid);
		return -ESRCH;
	}

	if (signo == 0) {
		/* Only check if pid is valid. Do not attempt to deliver signo */
		LOG_DBG("pid %lx is valid", POINTER_TO_UINT(pid));
		return 0;
	}

#if defined(CONFIG_USERSPACE) && defined(CONFIG_DYNAMIC_OBJECTS)
	if (!k_is_in_isr() && !resolved && (proc == NULL) && (timer == NULL) &&
	    (code != K_SI_MSGQ) && (code != K_SI_ASYNCIO) &&
	    (k_object_validate(k_object_find(pid), K_OBJ_THREAD, _OBJ_INIT_TRUE) < 0)) {
		/*
		 * Only allow signals from threads granted access. Timer-, message-
		 * arrival-, and I/O-completion-generated signals are kernel-originated
		 * - they fire in the context of whatever thread sends, not the
		 * registrant's - and their target was validated when the notification
		 * was attached, armed, or submitted.
		 * An ISR has no caller to check.
		 */
		LOG_ERR("tid %lx does not have permissions for tid %lx", POINTER_TO_UINT(_current),
			POINTER_TO_UINT(pid));
		return -EPERM;
	}
#endif

	uint8_t pos;
	k_spinlock_key_t key;
	struct k_sig_fifo_element *entry = NULL;

	/*
	 * The action is associated with a signal at delivery, so a signal that is blocked
	 * stays pending whatever its action is now (POSIX leaves the fate of a blocked,
	 * ignored signal unspecified; a later handler or a wait may still want it). A signal
	 * that its target has unblocked and ignores could only ever be discarded at delivery:
	 * it is discarded here instead, so a flood of ignored signals holds no slots. The
	 * notification of a child's exit carries a reaped status and keeps its own accounting,
	 * unlike that of its stop or continue; timer, message-queue and asynchronous I/O
	 * notifications are not kill()-generated.
	 */
	if ((pid != NULL) &&
	    ((signo != K_SIG_CHLD) ? (code == K_SI_QUEUE)
				   : ((code == K_SI_CLD_STOPPED) || (code == K_SI_CLD_CONTINUED))) &&
	    sig_ignored_unblocked(pid, signo)) {
		LOG_DBG("%lx: discarded ignored signal %d", POINTER_TO_UINT(pid), signo);
		return 0;
	}

#ifdef CONFIG_PROCESS_STOP
	if ((pid != NULL) && sig_stops_in_place(pid, signo)) {
		/* the sender stops the process where it is: nothing is left to deliver */
		w.stop = true;
		w.cont_gen = sig_cont_gen(pid, NULL);
		if (wake != NULL) {
			*wake = w;
		} else {
			z_sig_wake(&w);
		}
		return 0;
	}
#endif /* CONFIG_PROCESS_STOP */

	if (k_mem_slab_alloc(&k_sig_slab, (void **)&entry, K_NO_WAIT) != 0) {
		LOG_DBG("no more signals to alloc");
		return -EAGAIN;
	}

	if (k_is_in_isr()) {
		if (k_spin_trylock(k_sig_lock, &key) < 0) {
			sig_slab_put(entry - k_sig_array);
			return -EWOULDBLOCK;
		}
	} else {
		key = k_spin_lock(k_sig_lock);
	}

	if (!system && (proc == NULL) && !z_sig_pid_is_valid(pid)) {
		/* it died since the check above, and its entries went with it */
		sig_slab_put_unlocked(entry - k_sig_array);
		k_spin_unlock(k_sig_lock, key);
		return -ESRCH;
	}

	*entry = (struct k_sig_fifo_element){
		.tid = pid,
#ifdef CONFIG_PROCESS
		.proc = proc,
#endif /* CONFIG_PROCESS */
		.info = {
			.signo = signo,
			.code = code,
			.value = value,
#ifdef CONFIG_PROCESS
			.pid = child_pid,
			.child_id = child_id,
			.status = child_status,
#endif /* CONFIG_PROCESS */
#ifdef CONFIG_TIMER_SIGNAL
			/* the generating timer doubles as one-pending/overrun state */
			.timer = timer,
#endif /* CONFIG_TIMER_SIGNAL */
		},
#ifdef CONFIG_PROCESS_STOP
		.cont_gen = sig_cont_gen(pid, proc),
#endif /* CONFIG_PROCESS_STOP */
	};
	pos = entry - k_sig_array;

	ring_buf_put(&k_sig_fifo, &pos, 1);
#ifdef CONFIG_PROCESS
	if (proc != NULL) {
		atomic_inc(&proc->sig_pending);
	} else
#else
	if (system) {
		atomic_inc(&sig_pending_sys);
	} else
#endif /* CONFIG_PROCESS */
	{
		atomic_inc(&pid->base.sig.pending);
		atomic_set(&pid->base.sig.work, 1);
	}
	atomic_inc(&z_syscall_work_pending);

	if (pid != NULL) {
		w.wait_sig = pid->base.sig.wait_sig;
	}

	if (IS_ENABLED(CONFIG_SIGNAL_LOG_LEVEL_DBG)) {
		struct k_sig_set pend;

		LOG_DBG("%lx: pushed signal %d", POINTER_TO_UINT(_current), signo);
		z_sig_pending_unlocked(&pend, _current);
		z_sig_set_dump(&pend, "pending: ");
		z_sig_fifo_dump();
	}

	k_spin_unlock(k_sig_lock, key);

	if (wake != NULL) {
		*wake = w;
	} else {
		z_sig_wake(&w);
	}

	return 0;
}

#ifdef CONFIG_PROCESS
int z_sig_queue_thread(k_tid_t tid, int signo, union k_sig_val value)
{
	return z_sig_queue_common(tid, signo, value, K_SI_QUEUE, NULL, NULL, 0, 0, NULL, true);
}

int z_sig_queue_process(struct k_process *proc, int signo, union k_sig_val value)
{
	return z_sig_queue_common(NULL, signo, value, K_SI_QUEUE, NULL, NULL, 0, 0, proc, true);
}

int z_sig_queue_thread_deferred(k_tid_t tid, int signo, union k_sig_val value,
				struct k_sig_wake *wake)
{
	return z_sig_queue_wake(tid, signo, value, K_SI_QUEUE, NULL, NULL, 0, 0, NULL, true, wake);
}

int z_sig_queue_process_deferred(struct k_process *proc, int signo, union k_sig_val value,
				 struct k_sig_wake *wake)
{
	return z_sig_queue_wake(NULL, signo, value, K_SI_QUEUE, NULL, NULL, 0, 0, proc, true, wake);
}

/*
 * Duplicate @a parent's dispositions for @a child at process creation:
 * every disposition for the fork model (@a all), only ignored signals for a
 * fresh image (fork+exec-like birth, where handled dispositions default).
 */
int z_sig_actions_clone(struct k_process *parent, struct k_process *child, bool all)
{
	if ((parent == NULL) || (child == NULL)) {
		return 0;
	}

	K_SPINLOCK(k_sig_lock) {
		if (all) {
			memcpy(child->sig_actions, parent->sig_actions, sizeof(child->sig_actions));
		} else {
			ARRAY_FOR_EACH(parent->sig_actions, i) {
				if (parent->sig_actions[i].handler == K_SIG_IGN) {
					child->sig_actions[i] = parent->sig_actions[i];
				}
			}
		}
	}

	return 0;
}

/* a notification about the reaped child that nothing observes: no handler is installed for it */
static bool sig_chld_unhandled_unlocked(const struct k_sig_fifo_element *entry,
					const struct k_process *reaped)
{
	const struct k_process *recipient;
	k_sig_handler_t handler;

	if ((entry->info.signo != K_SIG_CHLD) || (entry->info.pid != reaped->leader)) {
		return false;
	}
	recipient = (entry->proc != NULL) ? entry->proc : entry->tid->process;
	if (recipient == NULL) {
		return true;
	}
	handler = recipient->sig_actions[K_SIG_CHLD - 1].handler;

	return (handler == K_SIG_DFL) || (handler == K_SIG_IGN);
}

/*
 * Drop pending signals at reap: those scoped to the retiring record, and
 * K_SIG_CHLD entries about the reaped child that no handler would observe
 * (its status has been collected, so an unclaimed notification would otherwise
 * occupy a queue slot forever). A handled notification outlives the reap. The
 * record's dispositions need no purge: the next record drawn from the pool is
 * zeroed.
 */
void z_sig_process_drop(struct k_process *proc)
{
	K_SPINLOCK(k_sig_lock) {
		for (size_t i = 0, N = ring_buf_size_get(&k_sig_fifo); i < N; ++i) {
			uint8_t pos;
			struct k_sig_fifo_element *entry;

			ring_buf_get(&k_sig_fifo, &pos, 1);
			entry = &k_sig_array[pos];
			if ((entry->proc == proc) || sig_chld_unhandled_unlocked(entry, proc)) {
				if (entry->proc != NULL) {
					atomic_dec(&entry->proc->sig_pending);
				} else {
					atomic_dec(&entry->tid->base.sig.pending);
				}
				atomic_dec(&z_syscall_work_pending);
				z_sig_slab_free_unlocked(pos);
			} else {
				ring_buf_put(&k_sig_fifo, &pos, 1);
			}
		}
	}
}
#endif /* CONFIG_PROCESS */

#ifndef CONFIG_PROCESS
/*
 * Without process objects the system is the single (figurative) process:
 * NULL and any live thread handle name it. Delivery is process-directed:
 * the caller takes the signal when it has it unblocked, otherwise it pends
 * at system scope for the first thread that unblocks or waits for it.
 */
static int sig_kill_system(k_pid_t pid, int signo, union k_sig_val value)
{
	if ((pid != NULL) && !z_sig_pid_is_valid(pid)) {
		return -ESRCH;
	}
	if (signo == 0) {
		/* existence check only */
		return 0;
	}
	if (!k_is_in_isr() &&
	    (k_sig_ismember(&_current->base.sig.mask, signo) == 0)) {
		return z_sig_queue_common(_current, signo, value, K_SI_QUEUE, NULL, NULL, 0, 0,
					  NULL, true);
	}
	return z_sig_queue_common(NULL, signo, value, K_SI_QUEUE, NULL, NULL, 0, 0, NULL, true);
}
#endif /* !CONFIG_PROCESS */

#ifdef CONFIG_THREAD_CANCEL
/* an uncaught cancellation signal queued to a thread is a cancellation request */
static bool z_sig_is_cancel_request(k_pid_t pid, int signo)
{
	struct k_sig_action act;

	return (signo == K_SIG_CANCEL) && z_sig_pid_is_valid(pid) &&
	       (z_sig_action(signo, NULL, &act, pid) == 0) && (act.handler == K_SIG_DFL);
}
#endif /* CONFIG_THREAD_CANCEL */

int z_impl_k_sig_queue(k_pid_t pid, int signo, union k_sig_val value, enum k_sig_scope scope)
{
	switch (scope) {
	case K_SIG_SCOPE_THREAD:
#ifdef CONFIG_THREAD_CANCEL
		if (z_sig_is_cancel_request(pid, signo)) {
			return z_impl_k_thread_cancel(pid);
		}
#endif /* CONFIG_THREAD_CANCEL */
		return z_sig_queue_common(pid, signo, value, K_SI_QUEUE, NULL, NULL, 0, 0, NULL,
					  false);
	case K_SIG_SCOPE_PROCESS:
	case K_SIG_SCOPE_PGRP:
	case K_SIG_SCOPE_ALL:
#ifdef CONFIG_PROCESS
		return z_process_sig_queue(pid, signo, value, scope);
#else
		if (scope == K_SIG_SCOPE_ALL) {
			/* the single process has no others to signal */
			return -ESRCH;
		}
		return sig_kill_system(pid, signo, value);
#endif /* CONFIG_PROCESS */
	default:
		return -EINVAL;
	}
}

#ifdef CONFIG_PROCESS
int z_sig_queue_chld(k_tid_t tid, struct k_process *proc, k_pid_t child_pid, int child_status,
		     int code, int child_id, struct k_sig_wake *wake)
{
	/* kernel-originated: the target was resolved under process_lock, and the exiting child
	 * holds no permission on its parent's threads
	 */
	return z_sig_queue_wake(tid, K_SIG_CHLD, (union k_sig_val){0}, code, NULL, child_pid,
				child_status, child_id, proc, true, wake);
}

/* the process asked not to be told about its children stopping or continuing */
bool z_sig_nocldstop(struct k_process *proc)
{
	bool nocldstop = false;

	if ((proc == NULL) || !z_sig_is_valid(K_SIG_CHLD)) {
		return false;
	}

	K_SPINLOCK(k_sig_lock) {
		nocldstop = (proc->sig_actions[K_SIG_CHLD - 1].flags & K_SIG_SA_NOCLDSTOP) != 0;
	}

	return nocldstop;
}
#endif /* CONFIG_PROCESS */

#ifdef CONFIG_MSGQ_NOTIFY
int z_sig_queue_msgq(k_pid_t pid, int signo, union k_sig_val value)
{
	return z_sig_queue_common(pid, signo, value, K_SI_MSGQ, NULL, NULL, 0, 0, NULL, false);
}
#endif /* CONFIG_MSGQ_NOTIFY */

#ifdef CONFIG_SYS_AIO
int z_sig_queue_aio(k_pid_t pid, int signo, union k_sig_val value)
{
	return z_sig_queue_common(pid, signo, value, K_SI_ASYNCIO, NULL, NULL, 0, 0, NULL, false);
}
#endif /* CONFIG_SYS_AIO */
#ifdef CONFIG_TIMER_SIGNAL
int z_sig_queue_timer(struct k_timer *timer, k_pid_t pid, int signo, union k_sig_val value)
{
	return z_sig_queue_common(pid, signo, value, K_SI_TIMER, timer, NULL, 0, 0, NULL, false);
}

void z_sig_purge_timer(struct k_timer *timer)
{
	/*
	 * Lock order: callers must not hold the timer lock (the sanctioned order is
	 * timer lock -> k_sig_lock only on the expiry path, which never purges).
	 */
	K_SPINLOCK(k_sig_lock) {
		for (size_t i = 0, N = ring_buf_size_get(&k_sig_fifo); i < N; ++i) {
			uint8_t pos;
			struct k_sig_fifo_element *entry;

			ring_buf_get(&k_sig_fifo, &pos, 1);
			entry = &k_sig_array[pos];

			if (entry->info.timer == timer) {
				atomic_dec(&entry->tid->base.sig.pending);
				atomic_dec(&z_syscall_work_pending);
				/* timer signals are always thread-scoped */
				/* frees the element and reports the discard to the timer */
				z_sig_slab_free_unlocked(pos);
			} else {
				ring_buf_put(&k_sig_fifo, &pos, 1);
			}
		}
	}
}
#endif /* CONFIG_TIMER_SIGNAL */

#ifdef CONFIG_USERSPACE
int z_vrfy_k_sig_queue(k_pid_t pid, int signo, union k_sig_val value, enum k_sig_scope scope)
{
	if (scope == K_SIG_SCOPE_THREAD) {
		int ret = k_object_validate(k_object_find(pid), K_OBJ_THREAD, _OBJ_INIT_TRUE);

		if (ret == -EPERM) {
			return -EPERM;
		}
		if (ret != 0) {
			return -ESRCH;
		}
	} else if (!IS_ENABLED(CONFIG_PROCESS) && (pid != NULL)) {
		K_OOPS(K_SYSCALL_OBJ(pid, K_OBJ_THREAD));
	}
	/* a process handle is resolved by identity value and never dereferenced */

	return z_impl_k_sig_queue(pid, signo, value, scope);
}
#include <zephyr/syscalls/k_sig_queue_mrsh.c>
#endif

static bool sig_set_empty(const struct k_sig_set *set)
{
	for (size_t i = 0; i < ARRAY_SIZE(set->sig); i++) {
		if (set->sig[i] != 0UL) {
			return false;
		}
	}

	return true;
}

/* the wait fails with -EINTR: a signal is due, or was delivered since @a token */
static bool sig_timedwait_interrupted(unsigned long *token, bool restart, k_timepoint_t end)
{
	if (!z_sig_interrupts() &&
	    ((unsigned long)atomic_get(&_current->base.sig.delivered) == *token)) {
		return false;
	}
	if (z_sig_interrupted(*token, restart, end)) {
		/* a kernel thread's handler ran: it waits on */
		*token = (unsigned long)atomic_get(&_current->base.sig.delivered);
		return false;
	}

	return true;
}

int z_impl_k_sig_timedwait(const struct k_sig_set *ZRESTRICT set, struct k_sig_info *ZRESTRICT info,
			   k_timeout_t timeout)
{
	/* wait durations are relative; K_FOREVER (an unbounded wait) is also permitted */
	if (!K_TIMEOUT_EQ(timeout, K_FOREVER) && !Z_IS_TIMEOUT_RELATIVE(timeout)) {
		return -EINVAL;
	}

	__ASSERT_NO_MSG(!k_is_in_isr());

	int ret = -EAGAIN;
	unsigned long token = (unsigned long)atomic_get(&_current->base.sig.delivered);
	uint8_t pos = UINT8_MAX;
	k_tid_t const tid = _current;
	int self = (int)(intptr_t)tid;
	k_timepoint_t end = z_sig_deadline(timeout);
	/* waiting for no signal is waiting for a handler: that never restarts */
	const bool restart = IS_ENABLED(CONFIG_SIGNAL_TIMEDWAIT_RESTART) && !sig_set_empty(set);

	do {

		if (z_sig_match(set, &pos, tid, true)) {
			ret = k_sig_array[pos].info.signo;
			break;
		}

		ret = k_poll(&(struct k_poll_event)K_POLL_EVENT_INITIALIZER(K_POLL_TYPE_SIGNAL,
									    K_POLL_MODE_NOTIFY_ONLY,
									    &k_sig_fifo_ready),
			     1, sys_timepoint_timeout(end));
		if (ret < 0) {
			z_sig_set_dump(set, "time-out waiting for a signal");
			ret = -EAGAIN;
			break;
		}

		int signalled = 0;
		int result = 0;

		k_poll_signal_check(&k_sig_fifo_ready, &signalled, &result);

		if ((bool)signalled) {
			/*
			 * We cheat slighly on 64-bit platforms by shoe-horning the
			 * least-significant 32-bits of a k_tid_t into the signal. Not a problem on
			 * 32-bit platforms. Even on 64-bit platforms, not really a major concern
			 * because we check the queue every time anyway, but this allows us to
			 * re-post signals for other threads.
			 */
			if (result == self) {
				k_poll_signal_reset(&k_sig_fifo_ready);
				if (z_sig_match(set, &pos, _current, true)) {
					ret = k_sig_array[pos].info.signo;
					break;
				}

				/*
				 * A stale or already-consumed raise: no matching signal is
				 * queued (yet). Keep waiting until the deadline rather than
				 * returning a spurious -EAGAIN.
				 */
				LOG_DBG("signaled, but failed to match! signalled: %d "
					"result: %x ",
					signalled, result);
				if (sig_timedwait_interrupted(&token, restart, end)) {
					/*
					 * a signal outside the set is due, or was delivered
					 * meanwhile
					 */
					ret = -EINTR;
					break;
				}
				ret = 0;
			} else {
				/*
				 * The raise belongs to another thread. A raise notifies only
				 * the first registered poller, and that may have been us: hand
				 * the wake-up onward by re-raising, which notifies the next
				 * waiter in line (the owner, if it is blocked here too).
				 * Without this, a perpetual waiter (e.g. the system timer
				 * dispatcher) starves every lower-priority signal waiter.
				 *
				 * Do not reset the signal (that would lose the owner's
				 * wake-up), and do not re-poll immediately - that would
				 * busy-spin on the still-raised signal, fatally so on
				 * native_sim, where a never-blocking thread stops simulated
				 * time (and with it every timeout) entirely. Yield for a tick
				 * so the owner can consume its raise.
				 */
				if (sys_timepoint_expired(end)) {
					ret = -EAGAIN;
					break;
				}
				(void)k_poll_signal_raise(&k_sig_fifo_ready, result);
				if (sig_timedwait_interrupted(&token, restart, end)) {
					/*
					 * a signal of our own is due: it does not wait out the tick
					 */
					ret = -EINTR;
					break;
				}
				k_sleep(K_TICKS(1));
				ret = 0;
			}
		}

	} while (!sys_timepoint_expired(end));

	if (ret < 0) {
		return ret;
	}

	if (ret == 0) {
		/*
		 * The fifo-ready poll signal was raised for another thread (or a stale
		 * raise was observed) and the deadline passed without a matching signal
		 * for this thread: a timeout, not a delivery.
		 */
		return -EAGAIN;
	}

	__ASSERT_NO_MSG(ret != 0);
	__ASSERT_NO_MSG(pos < SIGNAL_QUEUE_SIZE);

	if (info != NULL) {
		*info = (struct k_sig_info){
			.signo = ret,
			.code = k_sig_array[pos].info.code,
			.value = k_sig_array[pos].info.value,
#ifdef CONFIG_PROCESS
			.pid = k_sig_array[pos].info.pid,
			.status = k_sig_array[pos].info.status,
#endif /* CONFIG_PROCESS */
#ifdef CONFIG_TIMER_SIGNAL
			.timer = k_sig_array[pos].info.timer,
#endif /* CONFIG_TIMER_SIGNAL */
		};
	}

#ifdef CONFIG_TIMER_SIGNAL
	/* accepting a signal via sigwait-style APIs is delivery */
	struct k_timer *const gen_timer = k_sig_array[pos].info.timer;

#endif /* CONFIG_TIMER_SIGNAL */

#ifdef CONFIG_PROCESS
	if (k_sig_array[pos].proc != NULL) {
		atomic_dec(&k_sig_array[pos].proc->sig_pending);
	} else
#else
	if (k_sig_array[pos].tid == NULL) {
		atomic_dec(&sig_pending_sys);
	} else
#endif /* CONFIG_PROCESS */
	{
		atomic_dec(&tid->base.sig.pending);
	}
	atomic_dec(&z_syscall_work_pending);
	sig_slab_put(pos);

#ifdef CONFIG_TIMER_SIGNAL
	if (gen_timer != NULL) {
		z_timer_sig_delivered(gen_timer);
	}
#endif /* CONFIG_TIMER_SIGNAL */

	if (IS_ENABLED(CONFIG_SIGNAL_LOG_LEVEL_DBG)) {
		struct k_sig_set pend;

		K_SPINLOCK(k_sig_lock) {
			z_sig_pending_unlocked(&pend, tid);
			LOG_DBG("%lx: popped signal %d", POINTER_TO_UINT(tid), ret);
			z_sig_set_dump(&pend, "pending: ");
			z_sig_fifo_dump();
		}
	}

	return ret;
}

#ifdef CONFIG_USERSPACE
int z_vrfy_k_sig_timedwait(const struct k_sig_set *ZRESTRICT set, struct k_sig_info *ZRESTRICT info,
			   k_timeout_t timeout)
{
	K_OOPS(K_SYSCALL_MEMORY_READ(set, sizeof(struct k_sig_set)));
	if (info != NULL) {
		K_OOPS(K_SYSCALL_MEMORY_WRITE(info, sizeof(struct k_sig_info)));
	}

	return z_impl_k_sig_timedwait(set, info, timeout);
}
#include <zephyr/syscalls/k_sig_timedwait_mrsh.c>
#endif

int z_impl_k_sig_mask(int how, const struct k_sig_set *set, struct k_sig_set *oset)
{
	k_tid_t tid = _current;

	if (!((how == K_SIG_BLOCK) || (how == K_SIG_SETMASK) || (how == K_SIG_UNBLOCK))) {
		LOG_DBG("invalid how %d", how);
		return -EINVAL;
	}

	if (oset != NULL) {
		*oset = tid->base.sig.mask;
	}

	if (set == NULL) {
		return 0;
	}

	switch (how) {
	case K_SIG_BLOCK:
		z_sig_orset(&tid->base.sig.mask, set);
		break;
	case K_SIG_SETMASK:
		tid->base.sig.mask = *set;
		break;
	case K_SIG_UNBLOCK:
		z_sig_unset(&tid->base.sig.mask, set);
		break;
	default:
		break;
	}

#if defined(CONFIG_USERSPACE) || defined(CONFIG_PROCESS_STOP)
	/*
	 * Explicitly unmask signals which may not be masked. Kernel-mode
	 * callers are otherwise trusted to mask anything, but with stop
	 * support the stop and kill signals must remain deliverable.
	 */
	{
		bool enforce = IS_ENABLED(CONFIG_PROCESS_STOP);

#ifdef CONFIG_USERSPACE
		enforce = enforce || k_is_in_user_syscall();
#endif /* CONFIG_USERSPACE */
		if (enforce) {
			tid->base.sig.mask.sig[0] &= ~UNMASKABLE_MASK;
		}
	}
#endif

	/* a signal this unblocks is delivered on the way out */
	atomic_set(&tid->base.sig.work, 1);

	return 0;
}

#ifdef CONFIG_USERSPACE
int z_vrfy_k_sig_mask(int how, const struct k_sig_set *set, struct k_sig_set *oset)
{
	if (set != NULL) {
		K_OOPS(K_SYSCALL_MEMORY_READ(set, sizeof(*set)));
	}

	if (oset != NULL) {
		K_OOPS(K_SYSCALL_MEMORY_WRITE(oset, sizeof(*oset)));
	}

	return z_impl_k_sig_mask(how, set, oset);
}
#include <zephyr/syscalls/k_sig_mask_mrsh.c>
#endif

int z_impl_k_sig_abandon(const struct k_sig_set *mask)
{
	k_tid_t tid = _current;

	tid->base.sig.handling = false;
	if (tid->base.sig.restart == Z_SIG_RESTART_PENDING) {
		/* the interrupted context the call was to restart in is left behind */
		tid->base.sig.restart = Z_SIG_RESTART_NONE;
	}
#ifdef CONFIG_SIGNAL_FAULT
	tid->base.sig.fault = K_SIG_FAULT_NONE;
#endif /* CONFIG_SIGNAL_FAULT */

	if (mask != NULL) {
		tid->base.sig.mask = *mask;
#ifdef CONFIG_USERSPACE
		if (k_is_in_user_syscall()) {
			tid->base.sig.mask.sig[0] &= ~UNMASKABLE_MASK;
		}
#endif
	}

	return 0;
}

#ifdef CONFIG_USERSPACE
int z_vrfy_k_sig_abandon(const struct k_sig_set *mask)
{
	if (mask != NULL) {
		K_OOPS(K_SYSCALL_MEMORY_READ(mask, sizeof(*mask)));
	}

	return z_impl_k_sig_abandon(mask);
}
#include <zephyr/syscalls/k_sig_abandon_mrsh.c>
#endif

int z_impl_k_sig_pending(struct k_sig_set *set)
{
	if (k_is_in_isr()) {
		return -EFAULT;
	}

	K_SPINLOCK(k_sig_lock) {
		z_sig_pending_unlocked(set, _current);
	}

	return 0;
}

#ifdef CONFIG_USERSPACE
int z_vrfy_k_sig_pending(struct k_sig_set *set)
{
	K_OOPS(K_SYSCALL_MEMORY_WRITE(set, sizeof(*set)));
	return z_impl_k_sig_pending(set);
}
#include <zephyr/syscalls/k_sig_pending_mrsh.c>
#endif

static k_tid_t z_sig_alarm_target;

static void z_sig_alarm_expiry(struct k_timer *timer)
{
	k_tid_t const tid = z_sig_alarm_target;

	ARG_UNUSED(timer);

	if ((tid != NULL) && z_sig_pid_is_valid(tid)) {
		(void)z_impl_k_sig_queue(tid, K_SIG_ALRM, (union k_sig_val){0}, K_SIG_SCOPE_THREAD);
	}
}

static K_TIMER_DEFINE(z_sig_alarm_timer, z_sig_alarm_expiry, NULL);

void z_sig_thread_exit(struct k_thread *tid)
{
	/*
	 * The alarm goes with the thread that armed it: never a stale target.
	 * Called from halt_thread() under the scheduler lock, so the timer is
	 * left to expire; without a target the expiry queues nothing, and
	 * k_sig_alarm() reports no time left.
	 */
	if (z_sig_alarm_target == tid) {
		z_sig_alarm_target = NULL;
	}
#if defined(CONFIG_SIGNAL_TARGET) && defined(CONFIG_PROCESS)
	sig_targets_pass(tid, z_process_sibling(tid));
#elif defined(CONFIG_SIGNAL_TARGET)
	sig_targets_pass(tid, NULL);
#endif /* CONFIG_SIGNAL_TARGET */
	/* nothing queued or stored names it from here on, wherever its memory goes */
	z_sig_thread_drop(tid);
}

k_ticks_t z_impl_k_sig_alarm(k_timeout_t timeout)
{
	k_ticks_t remaining =
		(z_sig_alarm_target == NULL) ? 0 : k_timer_remaining_ticks(&z_sig_alarm_timer);

	k_timer_stop(&z_sig_alarm_timer);

	if (!K_TIMEOUT_EQ(timeout, K_FOREVER)) {
		z_sig_alarm_target = _current;
		k_timer_start(&z_sig_alarm_timer, timeout, K_NO_WAIT);
	} else {
		z_sig_alarm_target = NULL;
	}

	return remaining;
}

#ifdef CONFIG_USERSPACE
k_ticks_t z_vrfy_k_sig_alarm(k_timeout_t timeout)
{
	return z_impl_k_sig_alarm(timeout);
}
#include <zephyr/syscalls/k_sig_alarm_mrsh.c>
#endif

unsigned long z_impl_k_sig_delivered(void)
{
	return (unsigned long)atomic_get(&_current->base.sig.delivered);
}

#ifdef CONFIG_USERSPACE
unsigned long z_vrfy_k_sig_delivered(void)
{
	return z_impl_k_sig_delivered();
}
#include <zephyr/syscalls/k_sig_delivered_mrsh.c>
#endif

int k_sig_addset(struct k_sig_set *set, int sig)
{
	int bit = (sig - 1) & BIT_MASK(LOG2(BITS_PER_LONG));
	int i = (sig - 1) >> LOG2(BITS_PER_LONG);

	if (set == NULL || sig <= 0 || sig > SIGNAL_SET_SIZE) {
		return -EINVAL;
	}

	if (IS_ENABLED(CONFIG_64BIT)) {
		set->sig[i] |= BIT64(bit);
	} else {
		set->sig[i] |= BIT(bit);
	}

	return 0;
}

int k_sig_delset(struct k_sig_set *set, int sig)
{
	int bit = (sig - 1) & BIT_MASK(LOG2(BITS_PER_LONG));
	int i = (sig - 1) >> LOG2(BITS_PER_LONG);

	if (set == NULL || sig <= 0 || sig > SIGNAL_SET_SIZE) {
		return -EINVAL;
	}

	if (IS_ENABLED(CONFIG_64BIT)) {
		set->sig[i] &= ~BIT64(bit);
	} else {
		set->sig[i] &= ~BIT(bit);
	}

	return 0;
}

int k_sig_ismember(const struct k_sig_set *set, int sig)
{
	int bit = (sig - 1) & BIT_MASK(LOG2(BITS_PER_LONG));
	int i = (sig - 1) >> LOG2(BITS_PER_LONG);

	if (set == NULL || sig <= 0 || sig > SIGNAL_SET_SIZE) {
		return -EINVAL;
	}

	if (IS_ENABLED(CONFIG_64BIT)) {
		return (set->sig[i] & BIT64(bit)) != 0;
	} else {
		return (set->sig[i] & BIT(bit)) != 0;
	}
}

int k_sig_fillset(struct k_sig_set *set)
{
	if (set == NULL) {
		return -EINVAL;
	}

	ARRAY_FOR_EACH(set->sig, i) {
		set->sig[i] = -1;
	}

	return 0;
}

int k_sig_emptyset(struct k_sig_set *set)
{
	if (set == NULL) {
		return -EINVAL;
	}

	ARRAY_FOR_EACH(set->sig, i) {
		set->sig[i] = 0;
	}

	return 0;
}

static void z_sig_orset(struct k_sig_set *result, const struct k_sig_set *set2)
{
	ARRAY_FOR_EACH(result->sig, i) {
		result->sig[i] |= set2->sig[i];
	}
}

static void z_sig_unset(struct k_sig_set *result, const struct k_sig_set *set)
{
	ARRAY_FOR_EACH(result->sig, i) {
		result->sig[i] &= ~set->sig[i];
	}
}

/*
 * Finds the lowest-numbered signal in a set, or zero. Set 'rt' to 'true' to restrict the search
 * to real-time signals.
 */
static int z_sig_set_min(const struct k_sig_set *set, bool rt)
{
	unsigned long word;

	if ((rt && (K_SIG_NUM_RT == 0)) || k_sig_setisempty(set)) {
		return 0;
	}

	ARRAY_FOR_EACH(set->sig, i) {
		word = set->sig[i];

		if (rt) {
			const int word_base = i * BITS_PER_LONG;
			const int rtmin_bit = K_SIG_RTMIN - 1 - word_base;

			if (rtmin_bit >= BITS_PER_LONG) {
				word = 0;
			} else if (rtmin_bit > 0) {
				word &= ~BIT_MASK(rtmin_bit);
			}
		}

		if (word == 0) {
			continue;
		}

		return (i * BITS_PER_LONG) +
		       (IS_ENABLED(CONFIG_64BIT) ? u64_count_trailing_zeros(word)
						 : u32_count_trailing_zeros(word)) +
		       1;
	}

	return 0;
}

static void z_sig_fifo_dump(void)
{
	if (IS_ENABLED(CONFIG_SIGNAL_LOG_LEVEL_DBG)) {
		uint8_t buf[SIGNAL_QUEUE_SIZE];
		size_t N = ring_buf_size_get(&k_sig_fifo);

		if (N == 0) {
			LOG_DBG("sigq: (empty)");
			return;
		}

		ring_buf_peek(&k_sig_fifo, buf, N);

		LOG_HEXDUMP_DBG(buf, N, "sigq");
	}
}

static void z_sig_set_dump(const struct k_sig_set *set, const char *label)
{
	if (IS_ENABLED(CONFIG_SIGNAL_LOG_LEVEL_DBG)) {
		LOG_HEXDUMP_DBG(set, sizeof(*set), label);
	}
}

bool z_sig_pending_any(struct k_thread *tid)
{
	bool anything = atomic_get(&tid->base.sig.pending) > 0;

#ifdef CONFIG_PROCESS
	anything = anything ||
		   ((tid->process != NULL) && (atomic_get(&tid->process->sig_pending) > 0));
#else
	anything = anything || (atomic_get(&sig_pending_sys) > 0);
#endif /* CONFIG_PROCESS */

	return anything;
}

#ifdef CONFIG_SIGNAL_FAULT
bool z_sig_fault(int signo, int code, void *addr)
{
	k_tid_t const tid = _current;
	struct k_sig_ctx *const ctx = &tid->base.sig;
	struct k_sig_action act;

	if (k_is_pre_kernel() || ((tid->base.user_options & K_USER) == 0U) ||
	    (ctx->fault != K_SIG_FAULT_NONE)) {
		/* a fault on the way to the signal: nothing more can run in user mode */
		return false;
	}

#ifdef CONFIG_MEM_BUS_FAULT_HOOK
	if ((signo == K_SIG_SEGV) && z_mem_bus_fault(addr)) {
		signo = K_SIG_BUS;
		code = K_BUS_ADRERR;
	}
#endif /* CONFIG_MEM_BUS_FAULT_HOOK */

	(void)z_sig_action(signo, NULL, &act, tid);
	if (!ctx->handling && (act.handler != K_SIG_DFL) && (act.handler != K_SIG_IGN) &&
	    (k_sig_ismember(&ctx->mask, signo) == 0)) {
		ctx->info = (struct k_sig_info){.signo = signo, .code = code, .addr = addr};
		ctx->fault = K_SIG_FAULT_PENDING;
		atomic_set(&ctx->work, 1);
	} else if (!z_process_self_is_reserved()) {
		/* blocked, ignored or inside a handler: the default action, as on Linux */
		ctx->fault = K_SIG_FAULT_FORCED;
		atomic_set(&ctx->work, 1);
	} else {
		return false;
	}
	ctx->fault_signo = (uint8_t)signo;

	return true;
}

int z_sig_fault_claim(struct k_thread *tid)
{
	struct k_sig_ctx *const ctx = &tid->base.sig;

	if (ctx->fault != K_SIG_FAULT_PENDING) {
		return 0;
	}
	ctx->fault = K_SIG_FAULT_DELIVERED;

	(void)z_sig_action(ctx->info.signo, NULL, &ctx->action, tid);
	if ((ctx->action.handler == K_SIG_DFL) || (ctx->action.handler == K_SIG_IGN)) {
		/* another member reset the disposition since the fault */
		z_process_exit_signaled(ctx->info.signo);
	}

	ctx->restore = ctx->mask;
	if ((ctx->action.flags & K_SIG_SA_NODEFER) == 0) {
		k_sig_addset(&ctx->mask, ctx->info.signo);
	}
	z_sig_orset(&ctx->mask, &ctx->action.mask);

	return 1;
}

#endif /* CONFIG_SIGNAL_FAULT */

#ifdef CONFIG_USERSPACE
void z_impl_k_sig_fault(void)
{
	struct k_sig_ctx *const ctx = &_current->base.sig;

	if (ctx->killed) {
		z_sig_kill_self();
	}
#ifdef CONFIG_SIGNAL_FAULT
	if (ctx->fault == K_SIG_FAULT_PENDING) {
		/* the return from this call runs the handler */
		return;
	}

	/* the default action, or the handler returned (undefined for a fault: POSIX) */
	ctx->fault = K_SIG_FAULT_NONE;
	z_process_exit_signaled((ctx->fault_signo != 0U) ? ctx->fault_signo : K_SIG_SEGV);
#endif /* CONFIG_SIGNAL_FAULT */
}

static inline void z_vrfy_k_sig_fault(void)
{
	z_impl_k_sig_fault();
}
#include <zephyr/syscalls/k_sig_fault_mrsh.c>
#endif /* CONFIG_USERSPACE */

/* claim one pending signal: 1 set up for delivery, 0 none to deliver, -EAGAIN one discarded */
static int sig_claim_one(struct k_thread *tid)
{
	struct k_sig_ctx *const ctx = &tid->base.sig;

	if (!z_sig_pending_any(tid)) {
		return 0;
	}

	uint8_t pos = UINT8_MAX;
	struct k_sig_set pending;

	k_sig_fillset(&pending);
	if (!z_sig_match(&pending, &pos, tid, false)) {
		/* No signal has been received for tid, or all signals have been masked */
		return 0;
	}

	__ASSERT_NO_MSG(pos < SIGNAL_QUEUE_SIZE);

	struct k_sig_fifo_element entry = k_sig_array[pos];

	sig_slab_put(pos);
#ifdef CONFIG_PROCESS
	if (entry.proc != NULL) {
		atomic_dec(&entry.proc->sig_pending);
	} else
#else
	if (entry.tid == NULL) {
		atomic_dec(&sig_pending_sys);
	} else
#endif /* CONFIG_PROCESS */
	{
		atomic_dec(&ctx->pending);
	}
	atomic_dec(&z_syscall_work_pending);

	/* the action in force for the claiming thread, whatever the entry's scope */
	if (z_sig_action(entry.info.signo, NULL, &entry.action, tid) < 0) {
		/* assertion is valid since we are only querying the existing handler */
		__ASSERT(false, "signal at position %d has invalid signal number %d", pos,
			 entry.info.signo);
	}

	if (entry.action.handler == K_SIG_IGN) {
		/*
		 * An ignored signal that was blocked, or whose action changed since it was
		 * generated, is discarded here; an unblocked one never reached the queue.
		 *
		 * See also z_sig_queue_wake().
		 */
#ifdef CONFIG_TIMER_SIGNAL
		if (entry.info.timer != NULL) {
			z_timer_sig_discarded(entry.info.timer);
		}
#endif /* CONFIG_TIMER_SIGNAL */
		return -EAGAIN;
	}

	if (entry.action.handler == K_SIG_DFL) {
		entry.action.handler = z_sig_resolve(entry.info.signo);
	}

	__ASSERT_NO_MSG(entry.action.handler != NULL);

	ctx->info = entry.info;
	ctx->action = entry.action;

	LOG_DBG("Delivering signal %d, code %d, value %p to thread %p", ctx->info.signo,
		ctx->info.code, ctx->info.value.sival_ptr, tid);

	atomic_inc(&ctx->delivered);

#ifdef CONFIG_TIMER_SIGNAL
	if (entry.info.timer != NULL) {
		z_timer_sig_delivered(entry.info.timer);
	}
#endif /* CONFIG_TIMER_SIGNAL */

	if (ctx->has_saved) {
		/* the handler's return puts back the mask a system call set aside for its wait */
		ctx->restore = ctx->saved;
		ctx->has_saved = false;
	} else {
		ctx->restore = ctx->mask;
	}

	if ((ctx->action.flags & K_SIG_SA_NODEFER) == 0) {
		/* Mask the signal being delivered unless K_SIG_SA_NODEFER is present in flags */
		k_sig_addset(&ctx->mask, ctx->info.signo);
	}

	z_sig_orset(&ctx->mask, &ctx->action.mask);

	if ((ctx->action.handler == z_sig_handler_term) ||
	    (ctx->action.handler == z_sig_handler_core)) {
		/* ends the process here: the default actions are not user-mode code */
		ctx->action.handler(ctx->info.signo, &ctx->info, NULL);
	}
#ifdef CONFIG_PROCESS_STOP
	if (ctx->action.handler == z_sig_handler_stop) {
		/* stops here until continued, for the same reason; nothing is left to deliver */
		ctx->mask = ctx->restore;
		z_process_stop(tid->process, ctx->info.signo, entry.cont_gen);
		return 0;
	}
#endif /* CONFIG_PROCESS_STOP */

	return 1;
}

int z_sig_claim(struct k_thread *tid)
{
	int ret;

	/* a discarded ignored signal may stand ahead of one to deliver: look again */
	do {
		ret = sig_claim_one(tid);
	} while (ret == -EAGAIN);

	return ret;
}
static void z_sig_handler_term(int sig, struct k_sig_info *info, void *ucontext)
{
	ARG_UNUSED(info);
	ARG_UNUSED(ucontext);

	z_process_exit_signaled(sig);
}

FUNC_NORETURN void z_sig_kill_self(void)
{
	z_sig_handler_term(K_SIG_KILL, NULL, NULL);
	CODE_UNREACHABLE;
}

#ifdef CONFIG_PROCESS_STOP
/* the default stop action, by identity: the stop is applied where its signal is generated or
 * claimed
 */
static void z_sig_handler_stop(int sig, struct k_sig_info *info, void *ucontext)
{
	ARG_UNUSED(sig);
	ARG_UNUSED(info);
	ARG_UNUSED(ucontext);
}
#endif /* CONFIG_PROCESS_STOP */

/**
 * @brief The coredump signal handler
 *
 * The coredump signal handler first triggers a coredump, and then terminates the calling thread.
 *
 * @param sig signal number
 * @param info signal information
 * @param ucontext signal user context
 */
static void z_sig_handler_core(int sig, struct k_sig_info *info, void *ucontext)
{
	/* trigger a coredump (not yet implemented) */

	z_sig_handler_term(sig, info, ucontext);
}

#ifdef CONFIG_PROCESS
/* the default disposition: nothing installed for the signal */
static bool action_is_default(const struct k_sig_action *act)
{
	return (act->handler == K_SIG_DFL) && (act->flags == 0) && (act->user_data == NULL) &&
	       k_sig_setisempty(&act->mask);
}
#endif /* CONFIG_PROCESS */

static int z_sig_action(int sig, const struct k_sig_action *act, struct k_sig_action *oact,
			k_tid_t tid)
{
	bool installed = false;
#ifdef CONFIG_PROCESS
	struct k_process *const proc = (tid == NULL) ? NULL : tid->process;
	struct k_sig_action *slot = NULL;
	struct k_sig_action cur = {0};
#else
	struct k_sig_fifo_element *custom = NULL;
#endif /* CONFIG_PROCESS */

	if ((sig < 1) || !z_sig_is_valid(sig)) {
		return -EINVAL;
	}

#ifdef CONFIG_PROCESS
	if (proc != NULL) {
		/* the process's own entry, in force for every member */
		slot = &proc->sig_actions[sig - 1];
		K_SPINLOCK(k_sig_lock) {
			cur = *slot;
		}
		installed = !action_is_default(&cur);
	}
#else
	K_SPINLOCK(k_sig_lock) {
		ARRAY_FOR_EACH(signal_actions, i) {
			if (signal_actions[i].info.signo == 0) {
				continue;
			}
			if (!((signal_actions[i].info.signo == sig) &&
				(signal_actions[i].tid == tid))) {
				continue;
			}

			custom = &signal_actions[i];
			break;
		}
	}
	installed = custom != NULL;
#endif /* CONFIG_PROCESS */

	if (oact != NULL) {
		if (!installed) {
			*oact = (struct k_sig_action){
				.handler =
					(z_sig_resolve(sig) == K_SIG_IGN) ? K_SIG_IGN : K_SIG_DFL,
			};
		} else {
#ifdef CONFIG_PROCESS
			*oact = cur;
#else
			*oact = custom->action;
#endif /* CONFIG_PROCESS */
		}
	}

	if (act == NULL) {
		return 0;
	}

	if ((act->handler == K_SIG_IGN) && !z_sig_may_be_ignored(sig)) {
		LOG_DBG("attempt to %s signal %d", "ignore", sig);
		return -EINVAL;
	}

	if (!z_sig_may_be_caught(sig)) {
		LOG_DBG("attempt to %s signal %d", "catch", sig);
		return -EINVAL;
	}

#ifdef CONFIG_PROCESS
	if (slot == NULL) {
		/* a thread outside any process (boot, or retiring) has nowhere to keep it */
		LOG_DBG("no process to install action for signal %d in thread %p", sig, tid);
		return -ENOMEM;
	}

	K_SPINLOCK(k_sig_lock) {
		*slot = *act;
		/* explicitly unmask signals which may not be masked */
		slot->mask.sig[0] &= ~UNMASKABLE_MASK;
	}

	LOG_DBG("installed action for signal %d in process %p", sig, proc);

	return 0;
#else
	if ((SIGNAL_ACTION_DB_SIZE == 0) && (act != K_SIG_DFL)) {
		return -ENOMEM;
	}

	if ((act->handler == K_SIG_DFL) && (act->flags == 0) &&
	    k_sig_setisempty(&act->mask)) {
		/* Install default == uninstall custom */
		if (custom != NULL) {
			LOG_DBG("uninstalling action for signal %d in thread %p", sig, tid);
			K_SPINLOCK(k_sig_lock) {
				*custom = (struct k_sig_fifo_element){0};
			}
		}

		return 0;
	}

	if (custom == NULL) {
		K_SPINLOCK(k_sig_lock) {
			ARRAY_FOR_EACH(signal_actions, i) {
				if (signal_actions[i].info.signo == 0) {
					custom = &signal_actions[i];
					break;
				}
			}
		}

		if (custom == NULL) {
			LOG_DBG("no space to install custom action for signal %d in thread %p", sig,
				tid);
			return -ENOMEM;
		}
	}

	*custom = (struct k_sig_fifo_element){
		.tid = tid,
		.info.signo = sig,
		.action = *act,
	};

	/* explicitly unmask signals which may not be masked */
	custom->action.mask.sig[0] &= ~UNMASKABLE_MASK;

	LOG_DBG("installed custom action for signal %d in thread %p", sig, tid);

	return 0;
#endif /* CONFIG_PROCESS */
}

/* Resolve the default behaviour for a signal */
static k_sig_handler_t z_sig_resolve(int sig)
{
	switch (sig) {
	/* all signals that have default 'Term' behaviour */
	case K_SIG_HUP:
	case K_SIG_INT:
	case K_SIG_KILL:
	case K_SIG_USR1:
	case K_SIG_USR2:
	case K_SIG_PIPE:
	case K_SIG_ALRM:
	case K_SIG_TERM:
	case K_SIG_VTALRM:
	case K_SIG_PROF:
		return z_sig_handler_term;

	/* all signals that have default 'Core' behaviour */
	case K_SIG_QUIT:
	case K_SIG_ILL:
	case K_SIG_TRAP:
	case K_SIG_ABRT:
	case K_SIG_BUS:
	case K_SIG_FPE:
	case K_SIG_SEGV:
	case K_SIG_XCPU:
	case K_SIG_XFSZ:
	case K_SIG_SYS:
		return z_sig_handler_core;

#ifdef CONFIG_THREAD_CANCEL
	case K_SIG_CANCEL:
		return z_thread_cancel_handler;
#endif

#ifdef CONFIG_PROCESS_STOP
	case K_SIG_STOP:
	case K_SIG_TSTP:
	case K_SIG_TTIN:
	case K_SIG_TTOU:
		return z_sig_handler_stop;
#else
	/* without stop support these are ignored, as is a delivered CONT */
	case K_SIG_STOP:
	case K_SIG_TSTP:
	case K_SIG_TTIN:
	case K_SIG_TTOU:
#endif /* CONFIG_PROCESS_STOP */
	/* all signals that have default 'Ign' behaviour */
	case K_SIG_CHLD:
	case K_SIG_URG:
	/* continuation happens at generation; the delivery itself is ignored */
	case K_SIG_CONT:
	default:
		if ((sig >= K_SIG_RTMIN) && (sig < K_SIG_RTMIN + K_SIG_NUM_RT)) {
			/* default behaviour for RT signals is also to terminate */
			return z_sig_handler_term;
		}

		return K_SIG_IGN;
	}

	CODE_UNREACHABLE;
}

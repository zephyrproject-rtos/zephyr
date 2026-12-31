/*
 * SPDX-FileCopyrightText: Copyright Felipe Neves <ryukokki.felipe@gmail.com>
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <ipi.h>
#include <ksched.h>
#include <ksmp.h>
#include <run_q.h>
#include "transport.h"

#define DRAIN_BUDGET 16U

enum location {
	OFF_QUEUE,
	INBOX,
	ON_QUEUE,
	REKEY,
};

struct dispatch {
	atomic_t busy;
	atomic_t halt;
#ifndef CONFIG_SCHED_SIMPLE
	sys_dlist_t members;
#endif
	bool dirty;
	bool local;
	bool shared;
} Z_DCACHE_ALIGN_SMP_CPU;

static struct dispatch cpus[CONFIG_MP_MAX_NUM_CPUS];
static atomic_t relay;

BUILD_ASSERT(sizeof(struct dispatch) <= 256U);

/* The simple queue is already iterable, even with stale priority keys.
 * Trees and bitmaps need a separate index for remote priority changes.
 */
#ifdef CONFIG_SCHED_SIMPLE
#define MEMBER_NODE base.qnode_dlist
#else
#define MEMBER_NODE base.owned_node
#endif

static ALWAYS_INLINE sys_dlist_t *members(unsigned int id)
{
#ifdef CONFIG_SCHED_SIMPLE
	return &_kernel.cpus[id].ready_q.runq;
#else
	return &cpus[id].members;
#endif
}

static uint32_t allowed(const struct k_thread *thread)
{
	return thread->base.cpu_mask & IPI_ALL_CPUS_MASK;
}

void z_owned_init(void)
{
#ifndef CONFIG_SCHED_SIMPLE
	for (size_t i = 0; i < ARRAY_SIZE(cpus); i++) {
		sys_dlist_init(members(i));
	}
#endif
}

/*
 * This guard protects the handoff between current, inbox and run queue.
 * Shared state transitions exclude dispatch in increasing CPU order. A
 * dispatcher never takes the scheduler lock while holding a local guard.
 */
static void enter(unsigned int id)
{
	while (!atomic_cas(&cpus[id].busy, 0, 1)) {
		do {
			arch_spin_relax();
		} while (atomic_get(&cpus[id].busy) != 0);
	}
}

static void leave(unsigned int id)
{
	atomic_clear(&cpus[id].busy);
}

void z_owned_freeze(void)
{
	for (size_t i = 0; i < ARRAY_SIZE(cpus); i++) {
		enter(i);
	}
	cpus[_current_cpu->id].shared = true;
}

void z_owned_thaw(void)
{
	cpus[_current_cpu->id].shared = false;
	for (size_t i = ARRAY_SIZE(cpus); i > 0; i--) {
		leave(i - 1U);
	}
}

/* The scheduler lock stabilizes wait queue membership and affinity.
 * A waiter still switching out must finish dispatch under its last
 * CPU's guard. Narrow the lock set only for a known destination.
 */
unsigned int z_owned_guard_waiter(struct k_thread *thread)
{
	unsigned int id = thread->base.cpu;
	uint32_t mask = allowed(thread);

	if (id < ARRAY_SIZE(cpus) && mask == BIT(id)) {
		enter(id);
		return id;
	}
	z_owned_freeze();
	return ARRAY_SIZE(cpus);
}

void z_owned_release_waiter(unsigned int guard)
{
	if (guard == ARRAY_SIZE(cpus)) {
		z_owned_thaw();
	} else {
		leave(guard);
	}
}

static bool needs_shared(unsigned int id)
{
	return atomic_get(&cpus[id].halt) || z_is_thread_halting(_kernel.cpus[id].current);
}

/* Pending the current thread touches only its CPU and shared wait state.
 * Retain both locks through z_swap_locked(). A halt may touch
 * other queues, so restart guard acquisition in CPU order in that case.
 */
void z_owned_pend_lock(void)
{
	(void)k_spin_lock(&_sched_spinlock);
	unsigned int id = _current_cpu->id;

	enter(id);
	if (needs_shared(id) || z_is_thread_queued(_kernel.cpus[id].current)) {
		leave(id);
		z_owned_freeze();
	}
}

void z_owned_check_dispatch(void)
{
	struct dispatch *cpu = &cpus[arch_curr_cpu()->id];

	__ASSERT_NO_MSG(cpu->local && !cpu->shared && atomic_get(&cpu->busy));
	ARG_UNUSED(cpu);
}

/* Only the owner repairs stale keys. Unchanged peers keep their FIFO order. */
static void repair(unsigned int id)
{
	struct dispatch *cpu = &cpus[id];
	struct k_thread *thread;
	struct k_thread *next;
	sys_dlist_t changed;

	sys_dlist_init(&changed);
	cpu->dirty = false;
#ifndef CONFIG_SCHED_SIMPLE
	/* MULTIQ initialization assumes a zeroed priority bitmap. */
	memset(curr_cpu_runq(), 0, sizeof(_current_cpu->ready_q.runq));
	_priq_run_init(curr_cpu_runq());
#endif
	SYS_DLIST_FOR_EACH_CONTAINER_SAFE(members(id), thread, next, MEMBER_NODE) {
		if (thread->base.runq_state == REKEY) {
			sys_dlist_remove(&thread->MEMBER_NODE);
			thread->base.runq_state = OFF_QUEUE;
			if (z_is_thread_queued(thread)) {
				sys_dlist_append(&changed, &thread->base.owned_node);
			}
			continue;
		}
#ifndef CONFIG_SCHED_SIMPLE
		_priq_run_add(curr_cpu_runq(), thread);
#endif
	}
	/* Changed threads re-enter behind peers at their new priority. */
	while (!sys_dlist_is_empty(&changed)) {
		sys_dnode_t *node = sys_dlist_get(&changed);

		z_owned_requeue(CONTAINER_OF(node, struct k_thread, base.owned_node));
	}
}

static ALWAYS_INLINE void refresh(unsigned int id)
{
	if (unlikely(cpus[id].dirty)) {
		repair(id);
	}
}

void z_owned_requeue(struct k_thread *thread)
{
	unsigned int id = arch_curr_cpu()->id;

	__ASSERT_NO_MSG(thread->base.runq_state == OFF_QUEUE);
	__ASSERT_NO_MSG(!sys_dnode_is_linked(&thread->base.owned_node));
	__ASSERT_NO_MSG((allowed(thread) & BIT(id)) != 0U);
	refresh(id);
	thread->base.runq_cpu = id;
	thread->base.runq_state = ON_QUEUE;
#ifndef CONFIG_SCHED_SIMPLE
	sys_dlist_append(members(id), &thread->base.owned_node);
#endif
	_priq_run_add(curr_cpu_runq(), thread);
}

static void publish(struct k_thread *thread, unsigned int dst)
{
	thread->base.runq_cpu = dst;
	if (z_owned_post(arch_curr_cpu()->id, dst, &thread->base.owned_node)) {
		flag_ipi(BIT(dst));
	}
}

void z_owned_add(struct k_thread *thread)
{
	uint32_t mask = allowed(thread);
	unsigned int dst;

	if (mask == 0U || thread->base.runq_state != OFF_QUEUE) {
		return;
	}
	dst = u32_count_trailing_zeros(mask);
	if (dst == arch_curr_cpu()->id) {
		z_owned_requeue(thread);
	} else {
		thread->base.runq_state = INBOX;
		publish(thread, dst);
	}
}

void z_owned_remove(struct k_thread *thread)
{
	unsigned int id = thread->base.runq_cpu;

	if (thread->base.runq_state == INBOX) {
		z_owned_cancel(id, &thread->base.owned_node);
	} else if (thread->base.runq_state == ON_QUEUE || thread->base.runq_state == REKEY) {
		if (id != arch_curr_cpu()->id) {
			/* A rekey is a logical dequeue/enqueue pair under the
			 * same shared lock. A halt instead runs on the owner.
			 */
			thread->base.runq_state = REKEY;
			cpus[id].dirty = true;
			flag_ipi(BIT(id));
			return;
		}
		refresh(id);
		if (thread->base.runq_state == OFF_QUEUE) {
			return;
		}
		_priq_run_remove(curr_cpu_runq(), thread);
#ifndef CONFIG_SCHED_SIMPLE
		sys_dlist_remove(&thread->base.owned_node);
#endif
	}
	thread->base.runq_state = OFF_QUEUE;
}

struct _cpu *z_owned_halt_target(struct k_thread *thread)
{
	unsigned int id = thread->base.runq_cpu;

	if ((thread->base.runq_state != ON_QUEUE && thread->base.runq_state != REKEY) ||
	    id == _current_cpu->id) {
		return NULL;
	}
	atomic_set(&cpus[id].halt, 1);
	return &_kernel.cpus[id];
}

static void halt(struct k_thread *thread)
{
	z_sched_halt_thread_locked(
		thread, z_is_thread_aborting(thread) ? _THREAD_DEAD : _THREAD_SUSPENDED, NULL);
}

static void halt_pending(void)
{
	unsigned int id = _current_cpu->id;
	struct dispatch *cpu = &cpus[id];
	struct k_thread *thread;
	struct k_thread *next;

	if (atomic_get(&cpu->halt) != 0) {
		atomic_clear(&cpu->halt);
		refresh(id);
		SYS_DLIST_FOR_EACH_CONTAINER_SAFE(members(id), thread, next, MEMBER_NODE) {
			if (z_is_thread_halting(thread)) {
				halt(thread);
			}
		}
	}
	if (z_is_thread_halting(_current)) {
		halt(_current);
	}
}

void z_owned_service_halts(void)
{
	if (atomic_get(&cpus[_current_cpu->id].halt) || z_is_thread_halting(_current)) {
		Z_SCHED_SPINLOCK
		{
			halt_pending();
		}
	}
}

/* Directed IPIs cannot target the sender. When a batch overflows, have a
 * peer return a doorbell. The relay holds CPU bits, never thread pointers.
 */
void z_owned_notify(void)
{
	unsigned int id = _current_cpu->id;
	uint32_t mask = 0U;

	if (atomic_get(&relay) != 0) {
		mask = atomic_and(&relay, BIT(id)) & ~BIT(id);
	}

	if (mask != 0U) {
		flag_ipi(mask);
		signal_pending_ipi();
	}
}

static void request_return(unsigned int id)
{
	atomic_or(&relay, BIT(id));
	flag_ipi(IPI_ALL_CPUS_MASK & ~BIT(id));
}

static __noinline void drain(unsigned int id)
{
	for (unsigned int n = 0; n < DRAIN_BUDGET; n++) {
		if (n != 0U && !z_owned_pending(id)) {
			return;
		}
		sys_dnode_t *node = z_owned_take(id);
		struct k_thread *thread = CONTAINER_OF(node, struct k_thread, base.owned_node);

		__ASSERT_NO_MSG(thread->base.runq_state == INBOX);
		__ASSERT_NO_MSG(thread->base.runq_cpu == id);

		thread->base.runq_state = OFF_QUEUE;
		z_owned_requeue(thread);
	}
	if (z_owned_pending(id)) {
		request_return(id);
	}
}

static __noinline void finish_shared(unsigned int id)
{
	halt_pending();
	/* Retain the owner's guard across the shared-to-local handoff. */
	for (size_t i = ARRAY_SIZE(cpus); i > 0; i--) {
		if (i - 1U != id) {
			leave(i - 1U);
		}
	}
	cpus[id].shared = false;
}

void z_owned_dispatch_begin(bool sched_locked)
{
	unsigned int id = arch_curr_cpu()->id;

	if (!sched_locked) {
		enter(id);
		if (needs_shared(id)) {
			leave(id);
			(void)z_sched_spinlock_lock();
			sched_locked = true;
		}
	}
	if (sched_locked) {
		if (cpus[id].shared) {
			finish_shared(id);
		}
		k_spin_release(&_sched_spinlock);
	}
	cpus[id].local = true;
	refresh(id);
	if (unlikely(z_owned_pending(id))) {
		drain(id);
	}
}

void z_owned_dispatch_end(void)
{
	unsigned int id = arch_curr_cpu()->id;

	z_owned_check_dispatch();
	signal_pending_ipi();
	cpus[id].local = false;
	leave(id);
}

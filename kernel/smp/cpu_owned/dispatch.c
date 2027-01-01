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
	IN_TRANSIT,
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
#ifdef CONFIG_SMP_CPU_OWNED_RUNQ_LOAD_BALANCE
	bool check_offers;
	bool booting;
	uint8_t running_peers;
	uint8_t wake_mask;
	atomic_t capacity;
	atomic_t donors;
	int incoming;
	struct k_thread *outgoing;
#endif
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

#ifdef CONFIG_SMP_CPU_OWNED_RUNQ_TEST
struct z_owned_counters z_owned_stats[CONFIG_MP_MAX_NUM_CPUS];
#define COUNT_EVENT(id, field) atomic_inc(&z_owned_stats[id].field)
#else
#define COUNT_EVENT(id, field)                                                                     \
	do {                                                                                       \
	} while (false)
#endif

static uint32_t allowed(const struct k_thread *thread)
{
#ifdef CONFIG_SCHED_CPU_MASK
	return thread->base.cpu_mask & IPI_ALL_CPUS_MASK;
#else
	ARG_UNUSED(thread);
	return IPI_ALL_CPUS_MASK;
#endif
}

void z_owned_init(void)
{
	for (size_t i = 0; i < ARRAY_SIZE(cpus); i++) {
#ifndef CONFIG_SCHED_SIMPLE
		sys_dlist_init(members(i));
#endif
#ifdef CONFIG_SMP_CPU_OWNED_RUNQ_LOAD_BALANCE
		atomic_set(&cpus[i].capacity, INT_MIN);
		cpus[i].incoming = INT_MAX;
#endif
	}
}

/*
 * This guard protects the handoff between current, inbox and run queue.
 * Shared state transitions exclude dispatch in increasing CPU order. A
 * dispatcher never takes the scheduler lock while holding a local guard.
 */
static void enter(unsigned int id)
{
	while (!atomic_cas(&cpus[id].busy, 0, 1)) {
		COUNT_EVENT(id, contended);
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

#ifdef CONFIG_SMP_CPU_OWNED_RUNQ_LOAD_BALANCE
/* An idle, unreserved CPU wins every placement tie. */
static bool idle_target(unsigned int id)
{
	struct k_thread *running = _kernel.cpus[id].current;

	return running != NULL && z_is_idle_thread_object(running) && z_is_thread_ready(running) &&
	       sys_dlist_is_empty(members(id)) && !z_owned_pending(id);
}

/* The scheduler lock keeps the waiter blocked. Synchronize with its last
 * dispatch before moving on to a different CPU. Never nest two guards.
 * Only the caller uses wake_mask, with IRQs masked through publication.
 * switch_handle stays NULL until last's runq_requeue, even after current
 * has already moved to idle. Do not enqueue to a peer in that window.
 */
static unsigned int guard_idle(struct k_thread *thread, unsigned int last, uint32_t mask)
{
	unsigned int self = arch_curr_cpu()->id;
	uint32_t peers = mask & ~BIT(self) & ~BIT(last);

	if (last != self && (mask & BIT(last)) != 0U &&
	    atomic_get(&cpus[last].capacity) == INT_MAX) {
		enter(last);
		if (idle_target(last)) {
			cpus[self].wake_mask = BIT(last);
			COUNT_EVENT(last, idle_wakes);
			return last;
		}
		leave(last);
	}
	if (thread->switch_handle == NULL) {
		return ARRAY_SIZE(cpus);
	}
	while (peers != 0U) {
		unsigned int dst = u32_count_trailing_zeros(peers);

		peers &= ~BIT(dst);
		if (atomic_get(&cpus[dst].capacity) != INT_MAX) {
			continue;
		}
		enter(dst);
		if (idle_target(dst)) {
			cpus[self].wake_mask = BIT(dst);
			COUNT_EVENT(dst, alternate_wakes);
			return dst;
		}
		leave(dst);
	}
	return ARRAY_SIZE(cpus);
}

/* A remote enqueue to an idle CPU already has an inbox notification.
 * Do not inspect unrelated CPUs: only the destination may be guarded.
 */
bool z_owned_idle_wake(struct k_thread *thread)
{
	if (thread->base.runq_state != INBOX) {
		return false;
	}
	struct k_thread *running = _kernel.cpus[thread->base.runq_cpu].current;

	return running != NULL && z_is_idle_thread_object(running);
}
#endif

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
		COUNT_EVENT(id, pinned_wakes);
		return id;
	}
#ifdef CONFIG_SMP_CPU_OWNED_RUNQ_LOAD_BALANCE
	if (id < ARRAY_SIZE(cpus) && !thread_is_metairq(thread)) {
		unsigned int dst = guard_idle(thread, id, mask);

		if (dst < ARRAY_SIZE(cpus)) {
			return dst;
		}
	}
#endif
	z_owned_freeze();
	return ARRAY_SIZE(cpus);
}

void z_owned_release_waiter(unsigned int guard)
{
	if (guard == ARRAY_SIZE(cpus)) {
		z_owned_thaw();
	} else {
#ifdef CONFIG_SMP_CPU_OWNED_RUNQ_LOAD_BALANCE
		cpus[arch_curr_cpu()->id].wake_mask = 0U;
#endif
		leave(guard);
	}
}

static bool needs_shared(unsigned int id)
{
#ifdef CONFIG_SMP_CPU_OWNED_RUNQ_LOAD_BALANCE
	if (cpus[id].outgoing != NULL) {
		return true;
	}
#endif
	return atomic_get(&cpus[id].halt) || z_is_thread_halting(_kernel.cpus[id].current);
}

/* Pending the current thread touches only its CPU and shared wait state.
 * Retain both locks through z_swap_locked(). A halt or handoff may touch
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
	} else {
		COUNT_EVENT(id, local_waits);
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
#ifdef CONFIG_SMP_CPU_OWNED_RUNQ_LOAD_BALANCE
	cpu->check_offers = true;
#endif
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
#ifdef CONFIG_SMP_CPU_OWNED_RUNQ_LOAD_BALANCE
	if (allowed(thread) != BIT(id)) {
		cpus[id].check_offers = true;
	}
#endif
	_priq_run_add(curr_cpu_runq(), thread);
}

#ifdef CONFIG_SMP_CPU_OWNED_RUNQ_LOAD_BALANCE
/* The secondary has acknowledged startup but is still waiting for the
 * boot CPU's release. Its first dispatch will drain any reserved work.
 */
void z_owned_boot_secondary(unsigned int id)
{
	Z_SCHED_SPINLOCK
	{
		cpus[id].booting = true;
	}
}

/* A larger value means there is room for a lower priority thread. An
 * offline or non-preemptible CPU cannot take ordinary work immediately.
 */
static int capacity(struct k_thread *running)
{
	/* A suspended current thread may still be inside the ISR that
	 * suspended it, waiting for a resumer to run on another CPU.
	 * Do not advertise that CPU until it actually switches to idle.
	 */
	if (running == NULL || !z_is_thread_ready(running)) {
		return INT_MIN;
	}
	if (z_is_idle_thread_object(running)) {
		return INT_MAX;
	}
	return thread_is_preemptible(running) ? running->base.prio : INT_MIN;
}

/* A scan requires all guards. Singletons and committed idle targets need
 * only the destination guard. Count reservations as work so that several
 * wakeups before the first IPI can fill distinct idle CPUs.
 */
static unsigned int place(struct k_thread *thread, uint32_t mask)
{
	unsigned int id = arch_curr_cpu()->id;
	unsigned int dst = u32_count_trailing_zeros(mask);
	unsigned int spare = ARRAY_SIZE(cpus);
	unsigned int last = thread->base.cpu;
	int best = INT_MIN;

	if (mask == BIT(dst)) {
		return dst;
	}

	if (cpus[id].wake_mask != 0U) {
		__ASSERT_NO_MSG((mask & cpus[id].wake_mask) != 0U);
		return u32_count_trailing_zeros(cpus[id].wake_mask);
	}
	if (last < ARRAY_SIZE(cpus) && (mask & BIT(last)) && !thread_is_metairq(thread) &&
	    idle_target(last)) {
		return last;
	}

	/* A MetaIRQ raised here must not wait on a remote CPU that may
	 * have masked interrupts until the MetaIRQ completes.
	 */
	if (thread_is_metairq(thread) && (mask & BIT(id)) != 0U) {
		return id;
	}

	for (unsigned int i = 0; i < ARRAY_SIZE(cpus); i++) {
		struct k_thread *running = _kernel.cpus[i].current;
		struct k_thread *ready;
		bool pending;
		int room;

		if ((mask & BIT(i)) == 0U) {
			continue;
		}
		if (cpus[i].booting) {
			running = _kernel.cpus[i].idle_thread;
		}
		if (running == NULL) {
			continue;
		}
		pending = z_owned_pending(i);
		if (z_is_thread_ready(running) && !pending &&
		    (!thread_is_preemptible(thread) || thread_is_preemptible(running)) &&
		    sys_dlist_is_empty(members(i)) &&
		    (spare == ARRAY_SIZE(cpus) || i == thread->base.cpu)) {
			spare = i;
		}
		room = capacity(running);
		if (room == INT_MIN && thread_is_metairq(thread)) {
			room = running->base.prio;
		}
		if (pending) {
			/* A cooperative reservation may occupy the CPU until
			 * its next yield, regardless of the next arrival.
			 */
			room = cpus[i].incoming < 0 ? INT_MIN : MIN(room, cpus[i].incoming);
		}
		SYS_DLIST_FOR_EACH_CONTAINER(members(i), ready, MEMBER_NODE) {
			if (room == INT_MIN) {
				break;
			}
			room = thread_is_preemptible(ready) ? MIN(room, ready->base.prio) : INT_MIN;
		}
		/* The last CPU already had first refusal. No other CPU can
		 * improve on an idle peer with neither reservations nor work.
		 */
		if (room == INT_MAX && !thread_is_metairq(thread)) {
			return i;
		}
		if (room > best || (room == best && i == last)) {
			dst = i;
			best = room;
		}
	}
	/* Queue locally if no CPU can run the thread yet. Avoid sending an
	 * interrupt to a busy peer solely to store a lower priority thread.
	 */
	if (best <= thread->base.prio && (mask & BIT(id)) != 0U) {
		/* The first worker may mask interrupts before the owner
		 * can service another request. Spread the burst even if
		 * the workers themselves are preemptible.
		 */
		if (spare < ARRAY_SIZE(cpus) && !sys_dlist_is_empty(members(id))) {
			return spare;
		}
		return id;
	}
	return dst;
}
#endif

static void publish(struct k_thread *thread, unsigned int dst)
{
#ifdef CONFIG_SMP_CPU_OWNED_RUNQ_LOAD_BALANCE
	int prio = thread->base.prio;

	cpus[dst].incoming = z_owned_pending(dst) ? MIN(cpus[dst].incoming, prio) : prio;
#endif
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
#ifdef CONFIG_SMP_CPU_OWNED_RUNQ_LOAD_BALANCE
	dst = place(thread, mask);
#else
	dst = u32_count_trailing_zeros(mask);
#endif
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

	if (thread->base.runq_state == INBOX || thread->base.runq_state == IN_TRANSIT) {
		if (thread->base.runq_state == IN_TRANSIT) {
			COUNT_EVENT(id, canceled);
		}
		z_owned_cancel(id, &thread->base.owned_node);
	} else if (thread->base.runq_state == ON_QUEUE || thread->base.runq_state == REKEY) {
#ifdef CONFIG_SMP_CPU_OWNED_RUNQ_LOAD_BALANCE
		if (cpus[id].outgoing == thread) {
			cpus[id].outgoing = NULL;
		}
#endif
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
#ifdef CONFIG_SMP_CPU_OWNED_RUNQ_LOAD_BALANCE
		if (allowed(thread) != BIT(id)) {
			cpus[id].check_offers = true;
		}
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

	COUNT_EVENT(id, ipis);
#ifdef CONFIG_SMP_CPU_OWNED_RUNQ_LOAD_BALANCE
	/* Capacity notifications share the scheduling IPI. Only this CPU
	 * sets or consumes check_offers, with local interrupts masked.
	 */
	cpus[id].check_offers = true;
#endif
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

#ifdef CONFIG_SMP_CPU_OWNED_RUNQ_LOAD_BALANCE
/* The remote summaries are hints only. A request to move the running
 * thread must first let it switch out on its own CPU. This is useful
 * when a less urgent pinned thread would otherwise leave a peer idle.
 */
bool z_owned_displace(struct k_thread *next)
{
	struct dispatch *cpu = &cpus[_current_cpu->id];
	uint32_t peers = allowed(_current) & ~allowed(next);

	if (peers == 0U || thread_is_metairq(_current) || z_is_idle_thread_object(next) ||
	    !should_preempt(next, _current_cpu->swap_ok)) {
		return false;
	}
	for (unsigned int i = 0; i < ARRAY_SIZE(cpus); i++) {
		if ((peers & BIT(i)) && atomic_get(&cpus[i].capacity) > next->base.prio) {
			cpu->outgoing = _current;
			return true;
		}
	}
	return false;
}

/* Never wait for a second guard: a peer may itself be trying to send us
 * work, or a shared operation may be acquiring the guards in order.
 */
static bool transfer(struct k_thread *thread, unsigned int dst)
{
	unsigned int src = _current_cpu->id;
	struct dispatch *target = &cpus[dst];
	bool accepted = false;
	bool guarded = cpus[src].shared;

	if (thread->switch_handle == NULL || (!guarded && !atomic_cas(&target->busy, 0, 1))) {
		COUNT_EVENT(src, refused);
		request_return(src);
		return false;
	}
	/* Refusal leaves the thread on the source queue. Once published,
	 * shared operations can cancel the transfer under the same guards.
	 */
	/* Respect the same cooperative reservation as place(). Otherwise
	 * a higher-priority arrival can immediately follow an earlier worker
	 * into the same inbox, leaving no work for a local yield.
	 */
	if ((!z_owned_pending(dst) ||
	     (target->incoming >= 0 && target->incoming > thread->base.prio)) &&
	    capacity(_kernel.cpus[dst].current) > thread->base.prio && z_is_thread_ready(thread) &&
	    !z_is_thread_halting(thread)) {
		z_owned_remove(thread);
		thread->base.runq_origin = src;
		thread->base.runq_state = IN_TRANSIT;
		publish(thread, dst);
		accepted = true;
	} else {
		COUNT_EVENT(src, refused);
	}
	if (!guarded) {
		leave(dst);
	}
	return accepted;
}

/* A yield gives one opportunity to move. The shared path serializes this
 * transfer with stop requests after switch-out, before local selection.
 */
static void complete_handoff(unsigned int id)
{
	struct k_thread *old = cpus[id].outgoing;

	if (old == NULL) {
		return;
	}
	cpus[id].outgoing = NULL;
	refresh(id);
	/* The first replacement may already have blocked. */
	if (!z_is_thread_ready(_current) && !sys_dlist_has_multiple_nodes(members(id))) {
		return;
	}
	for (unsigned int i = 0; i < ARRAY_SIZE(cpus); i++) {
		if (i != id && (allowed(old) & BIT(i)) && transfer(old, i)) {
			break;
		}
	}
}

/* A pinned waiter can make the running thread a donor. Include both
 * before checking remote capacity, even when only one can migrate.
 */
static uint32_t running_peers(unsigned int id)
{
	struct k_thread *running = _kernel.cpus[id].current;

	if (sys_dlist_is_empty(members(id)) || z_is_idle_thread_object(running)) {
		return 0U;
	}
	return allowed(running) & ~BIT(id);
}

static uint32_t destinations(unsigned int id)
{
	struct dispatch *cpu = &cpus[id];
	struct k_thread *thread;
	uint32_t mask = cpu->running_peers;

	SYS_DLIST_FOR_EACH_CONTAINER(members(id), thread, MEMBER_NODE) {
		mask |= allowed(thread);
		if (mask == IPI_ALL_CPUS_MASK) {
			break;
		}
	}
	return mask & ~BIT(id);
}

/* Only the owner writes this summary, under its dispatch guard. */
static void advertise(struct dispatch *cpu, uint32_t peers)
{
	if ((uint32_t)atomic_get(&cpu->donors) != peers) {
		atomic_set(&cpu->donors, peers);
	}
}

/* Select at most one offer per peer. Only the local membership list is
 * inspected. A strict improvement is required, so busy equals stay put.
 */
static __noinline void balance(unsigned int id, uint32_t peers)
{
	struct dispatch *cpu = &cpus[id];
	struct k_thread *thread;
	bool moved = false;

	COUNT_EVENT(id, balances);
	while (peers != 0U) {
		unsigned int i = u32_count_trailing_zeros(peers);
		struct k_thread *best = NULL;
		int room = atomic_get(&cpus[i].capacity);

		peers &= ~BIT(i);
		if (room == INT_MIN) {
			continue;
		}
		SYS_DLIST_FOR_EACH_CONTAINER(members(id), thread, MEMBER_NODE) {
			if ((allowed(thread) & BIT(i)) == 0U || z_is_thread_halting(thread)) {
				continue;
			}
			if (room > thread->base.prio &&
			    (best == NULL || z_sched_prio_cmp(thread, best) > 0)) {
				best = thread;
				if (IS_ENABLED(CONFIG_SCHED_SIMPLE)) {
					break;
				}
			}
		}
		if (best == NULL) {
			continue;
		}
		if (transfer(best, i)) {
			moved = true;
			if (sys_dlist_is_empty(members(id))) {
				break;
			}
		} else {
			/* A reservation or a busy guard can clear without a
			 * change to the destination's advertised capacity.
			 */
			cpu->check_offers = true;
		}
	}
	if (moved) {
		cpu->running_peers = running_peers(id);
		advertise(cpu, destinations(id));
	}
}

static void update_load(unsigned int id)
{
	struct dispatch *cpu = &cpus[id];
	/* The CPU record already names the incoming thread before arch_switch(). */
	int room = capacity(_kernel.cpus[id].current);
	int before = atomic_get(&cpu->capacity);
	uint32_t running = running_peers(id);

	/* Publish demand before checking for donors. Publish supply before
	 * checking demand too, so a concurrent idle transition is not lost.
	 */
	if (room != before) {
		atomic_set(&cpu->capacity, room);
	}
	/* Exchanging two pinned threads does not change the supply. A
	 * mobile arrival, removal, rekey or peer notification does.
	 */
	if (cpu->check_offers || running != cpu->running_peers) {
		cpu->check_offers = false;
		cpu->running_peers = running;
		uint32_t peers = destinations(id);

		advertise(cpu, peers);
		if (peers != 0U) {
			balance(id, peers);
		}
	}
	if (room > before) {
		for (unsigned int i = 0; i < ARRAY_SIZE(cpus); i++) {
			if ((atomic_get(&cpus[i].donors) & BIT(id)) != 0U) {
				flag_ipi(BIT(i));
			}
		}
	}
}
#endif

static __noinline void drain(unsigned int id)
{
	for (unsigned int n = 0; n < DRAIN_BUDGET; n++) {
		if (n != 0U && !z_owned_pending(id)) {
			return;
		}
		sys_dnode_t *node = z_owned_take(id);
		struct k_thread *thread = CONTAINER_OF(node, struct k_thread, base.owned_node);

		__ASSERT_NO_MSG(thread->base.runq_state == INBOX ||
				thread->base.runq_state == IN_TRANSIT);
		__ASSERT_NO_MSG(thread->base.runq_cpu == id);
		COUNT_EVENT(id, messages);
#ifdef CONFIG_SMP_CPU_OWNED_RUNQ_LOAD_BALANCE
		/* The destination guard excludes concurrent cancellation. This
		 * is the acceptance point; no reference remains at the sender.
		 * Changing affinity requires a prior suspend, which unlinks the
		 * message, just like abort or a priority change in transit.
		 */
		if (thread->base.runq_state == IN_TRANSIT) {
			__ASSERT_NO_MSG(thread->base.runq_origin != id);
			__ASSERT_NO_MSG(thread->switch_handle != NULL);
			COUNT_EVENT(id, accepted);
		}
		if (!z_is_thread_queued(thread) || (allowed(thread) & BIT(id)) == 0U) {
			thread->base.runq_state = OFF_QUEUE;
			continue;
		}
#endif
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
#ifdef CONFIG_SMP_CPU_OWNED_RUNQ_LOAD_BALANCE
	complete_handoff(id);
#endif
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
#ifdef CONFIG_SMP_CPU_OWNED_RUNQ_LOAD_BALANCE
	cpus[id].booting = false;
#endif
	cpus[id].local = true;
	COUNT_EVENT(id, dispatches);
	refresh(id);
	if (unlikely(z_owned_pending(id))) {
		drain(id);
	}
}

void z_owned_dispatch_end(void)
{
	unsigned int id = arch_curr_cpu()->id;

	z_owned_check_dispatch();
#ifdef CONFIG_SMP_CPU_OWNED_RUNQ_LOAD_BALANCE
	update_load(id);
#endif
	/* Include offers made after switch-out in the same IPI drain. */
	signal_pending_ipi();
	cpus[id].local = false;
	leave(id);
}

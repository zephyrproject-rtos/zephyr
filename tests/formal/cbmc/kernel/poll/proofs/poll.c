/*
 * Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief CBMC proofs for polling, kernel/poll.c.
 *
 * The proofs cover threads that wait in k_poll() and the signaling of their
 * events: by a poll signal, and by the kernel objects through
 * z_handle_obj_poll_events(), which the proofs of those objects take from the
 * kernel model.
 *
 * An object keeps the events registered on it in a list, in the order of the
 * priorities of the threads that poll. Signaling an object takes the first
 * event off the list, marks it ready and wakes its thread.
 *
 * Lists of up to MAX_EVENTS events are covered, and calls of k_poll() with up
 * to MAX_POLLED events on a semaphore and a queue. Triggered work is not
 * covered.
 *
 * k_poll() is not verified with events on a poll signal, a message queue or a
 * pipe. It reads their state as event->signal->signaled, through a pointer
 * taken from a union member through another pointer, and CBMC 6.11.0 reads
 * another object there when the first member of the union has a different
 * type, with no check failing. The semaphore and the queue of an event are
 * read by a function the pointer is passed to, which CBMC handles.
 */

#include <errno.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/dlist.h>
#include <zephyr/sys/sflist.h>
#include <ksched.h>
#include <kthread.h>
#include <wait_q.h>

#include "cbmc_kernel_model.h"

#define MAX_EVENTS CBMC_MAX_WAITERS
#define MAX_POLLED 2U
#define MAX_LISTED (MAX_EVENTS + MAX_POLLED)

/* The mode of a thread that polls, as kernel/poll.c defines it. */
#define MODE_POLL 1U

struct k_work;
struct k_work_q;

static struct k_poll_signal signal;
static struct k_queue queue;
static struct k_sem sem;
static struct k_thread current;

/* The item of a queue that is not empty. */
static sys_sfnode_t item;

/* The wait queue of the threads that poll. */
static _wait_q_t pollers_q;

/*
 * The threads that poll and the event each of them registered. Separate
 * objects, as the threads are: the lists reach the events through pointers.
 */
CBMC_WAITERS_DEFINE(pollers);
static struct k_poll_event event_0;
static struct k_poll_event event_1;
static struct k_poll_event event_2;
static struct k_poll_event *const event[] = {&event_0, &event_1, &event_2};

BUILD_ASSERT(ARRAY_SIZE(event) == MAX_EVENTS);

/* The events the caller polls. */
static struct k_poll_event polled[MAX_POLLED];

/*
 * The proofs register events on two objects. The second is the semaphore, the
 * first is the poll signal, or the queue in the proofs of k_poll().
 */
static sys_dlist_t *first_events;

/* State before the call. */
static struct {
	/* Events registered on the first object and on the semaphore. */
	size_t n_first;
	size_t n_sem;
	bool pending[MAX_EVENTS];
	bool polling[MAX_EVENTS];
	bool runnable[MAX_EVENTS];
	uint32_t state[MAX_EVENTS];
	struct k_poll_signal signal;
	unsigned int sem_count;
	bool queue_empty;
	/* The call of k_poll(). */
	int num_events;
	uint32_t type[MAX_POLLED];
	uint32_t polled_state[MAX_POLLED];
	bool met[MAX_POLLED];
} before;

/* What other contexts did during the call of k_poll(). */
static struct {
	/* The events of the caller were all registered, in order, when it waited. */
	bool registered_ok;
	/* An event of the caller was signaled before it waited. */
	bool signaled_before;
	bool signaled[MAX_POLLED];
} waited;

/* Triggered work is not covered: no event of the proofs belongs to a work item. */
int z_work_submit_to_queue(struct k_work_q *work_q, struct k_work *work)
{
	ARG_UNUSED(work_q);
	ARG_UNUSED(work);

	__CPROVER_assert(false, "no triggered work is signaled");

	return 0;
}

/* The list links exactly the given events, in order. */
static bool list_is(const sys_dlist_t *list, struct k_poll_event *const events[], size_t n)
{
	const sys_dnode_t *prev = list;

	for (size_t i = 0; i < MAX_LISTED; i++) {
		if (i < n) {
			const sys_dnode_t *node = &events[i]->_node;

			if ((prev->next != node) || (node->prev != prev)) {
				return false;
			}
			prev = node;
		}
	}

	return (prev->next == list) && (list->tail == prev);
}

/* The state an event of a type gets when its condition is met. */
static uint32_t ready_state(uint32_t type)
{
	return (type == K_POLL_TYPE_DATA_AVAILABLE) ? K_POLL_STATE_DATA_AVAILABLE
						    : K_POLL_STATE_SEM_AVAILABLE;
}

/*
 * Set up the objects with up to max_events arbitrary events registered on them
 * by threads that poll, some of which wait and some of which are yet to.
 */
static void poll_setup(bool with_queue, size_t max_events)
{
	size_t n_first = nondet_size();
	size_t n_sem = nondet_size();

	cbmc_kernel_model_init(NULL);

	__CPROVER_havoc_object(&current);
	_kernel.cpus[0].current = &current;

	__CPROVER_assume((n_first <= max_events) && (n_sem <= (max_events - n_first)));

	__CPROVER_havoc_object(&signal);
	__CPROVER_havoc_object(&queue);
	__CPROVER_havoc_object(&sem);
	sys_dlist_init(&signal.poll_events);
	sys_dlist_init(&queue.poll_events);
	sys_dlist_init(&sem.poll_events);
	z_waitq_init(&queue.wait_q);
	z_waitq_init(&sem.wait_q);
	queue.data_q.head = nondet_bool() ? &item : NULL;
	first_events = with_queue ? &queue.poll_events : &signal.poll_events;

	z_waitq_init(&pollers_q);
	cbmc_waitq_fill(&pollers_q, pollers, MAX_EVENTS);

	for (size_t i = 0; i < MAX_EVENTS; i++) {
		bool on_first = i < n_first;
		bool listed = i < (n_first + n_sem);

		__CPROVER_havoc_object(event[i]);
		pollers[i]->poller.mode = MODE_POLL;
		before.pending[i] = nondet_bool();
		if (!before.pending[i]) {
			/* A thread that registered its events and is yet to wait. */
			sys_dlist_remove(&pollers[i]->base.qnode_dlist);
			pollers[i]->base.thread_state &= ~_THREAD_PENDING;
			pollers[i]->base.pended_on = NULL;
		}
		before.polling[i] = pollers[i]->poller.is_polling;
		before.runnable[i] = (pollers[i]->base.thread_state &
				      (_THREAD_SLEEPING | _THREAD_DUMMY | _THREAD_SUSPENDED)) == 0U;

		if (!on_first) {
			event[i]->type = K_POLL_TYPE_SEM_AVAILABLE;
			event[i]->sem = &sem;
		} else if (with_queue) {
			event[i]->type = K_POLL_TYPE_DATA_AVAILABLE;
			event[i]->queue = &queue;
		} else {
			event[i]->type = K_POLL_TYPE_SIGNAL;
			event[i]->signal = &signal;
		}
		event[i]->poller = &pollers[i]->poller;
		before.state[i] = event[i]->state;
		/* The bound is a constant, which keeps the other events off the lists for CBMC. */
		if ((i < max_events) && listed) {
			sys_dlist_append(on_first ? first_events : &sem.poll_events,
					 &event[i]->_node);
		}

		/* Invariant: the events of a list are in the order of the priorities. */
		__CPROVER_assume((i == 0U) || (i == n_first) || !listed ||
				 (pollers[i - 1U]->base.prio <= pollers[i]->base.prio));
	}

	before.n_first = n_first;
	before.n_sem = n_sem;
	before.signal = signal;
	before.sem_count = sem.count;
	before.queue_empty = sys_sflist_is_empty(&queue.data_q);
}

/*
 * The first events of a list were signaled with a state: they are ready and
 * belong to no thread, and their threads stopped polling and, if they waited,
 * were woken with the result that goes with the state.
 */
static bool signaled(size_t first, size_t count, uint32_t state)
{
	size_t readied = 0U;

	for (size_t i = 0; i < MAX_EVENTS; i++) {
		if ((i < first) || ((i - first) >= count)) {
			continue;
		}

		if ((event[i]->poller != NULL) || (event[i]->state != (before.state[i] | state)) ||
		    pollers[i]->poller.is_polling) {
			return false;
		}
		if (!before.pending[i]) {
			if (z_is_thread_pending(pollers[i])) {
				return false;
			}
			continue;
		}
		if (!cbmc_thread_woken_with(pollers[i],
					    (state == K_POLL_STATE_CANCELLED) ? -EINTR : 0)) {
			return false;
		}
		if (before.runnable[i]) {
			if (cbmc_km.ready[readied] != pollers[i]) {
				return false;
			}
			readied++;
		}
	}

	return cbmc_km.readied == readied;
}

/* An event and its thread are as they were. */
static bool event_unchanged(size_t i)
{
	return (event[i]->poller == &pollers[i]->poller) && (event[i]->state == before.state[i]) &&
	       (pollers[i]->poller.is_polling == before.polling[i]) &&
	       (z_is_thread_pending(pollers[i]) == before.pending[i]);
}

/* The events from an index on and their threads are as they were. */
static bool events_unchanged(size_t from)
{
	for (size_t i = 0; i < MAX_EVENTS; i++) {
		if ((i >= from) && !event_unchanged(i)) {
			return false;
		}
	}

	return true;
}

/*
 * k_poll_event_init() produces an event of the given type on the given object
 * that is not ready and belongs to no thread.
 */
void proof_k_poll_event_init(void)
{
	uint32_t type = nondet_bool() ? K_POLL_TYPE_SIGNAL : K_POLL_TYPE_SEM_AVAILABLE;
	void *obj = (type == K_POLL_TYPE_SIGNAL) ? (void *)&signal : (void *)&sem;

	cbmc_kernel_model_init(NULL);
	__CPROVER_havoc_object(&event_0);

	k_poll_event_init(&event_0, type, K_POLL_MODE_NOTIFY_ONLY, obj);

	__CPROVER_assert((event_0.type == type) && (event_0.obj == obj) &&
			 (event_0.mode == K_POLL_MODE_NOTIFY_ONLY),
			 "the event has the type, object and mode given");
	__CPROVER_assert((event_0.state == K_POLL_STATE_NOT_READY) && (event_0.poller == NULL),
			 "the event is not ready and belongs to no thread");
}

/*
 * k_poll_signal_init() produces a signal that is not raised and has no event,
 * k_poll_signal_check() reports whether a signal is raised and its result, and
 * k_poll_signal_reset() lowers it.
 */
void proof_k_poll_signal(void)
{
	unsigned int raised;
	int result;

	poll_setup(false, MAX_EVENTS);

	k_poll_signal_check(&signal, &raised, &result);

	__CPROVER_assert((raised == before.signal.signaled) && (result == before.signal.result),
			 "whether the signal is raised and its result are reported");

	if (nondet_bool()) {
		k_poll_signal_reset(&signal);

		__CPROVER_assert(signal.signaled == 0U, "the signal is not raised after a reset");
		__CPROVER_assert((signal.result == before.signal.result) &&
				 list_is(&signal.poll_events, event, before.n_first) &&
				 events_unchanged(0U) && (cbmc_km.readied == 0U),
				 "the result and the events of the signal are unchanged");
	} else {
		k_poll_signal_init(&signal);

		__CPROVER_assert((signal.signaled == 0U) &&
				 sys_dlist_is_empty(&signal.poll_events),
				 "an initialized signal is not raised and has no event");
	}
}

/*
 * k_poll_signal_raise() raises the signal with a result and signals the first
 * event registered on it.
 */
void proof_k_poll_signal_raise(void)
{
	int result = nondet_int();
	bool irq_locked;
	size_t count;
	int ret;

	poll_setup(false, MAX_EVENTS);
	irq_locked = cbmc_km.irq_locked;
	count = (before.n_first != 0U) ? 1U : 0U;

	ret = k_poll_signal_raise(&signal, result);

	__CPROVER_assert(ret == 0, "the signal is raised");
	__CPROVER_assert((signal.signaled == 1U) && (signal.result == result),
			 "the signal is raised with the result given");
	__CPROVER_assert(signaled(0U, count, K_POLL_STATE_SIGNALED),
			 "the first event is signaled and its thread woken");
	__CPROVER_assert(list_is(&signal.poll_events, &event[count], before.n_first - count) &&
			 list_is(&sem.poll_events, &event[before.n_first], before.n_sem) &&
			 events_unchanged(count),
			 "the other events stay registered in order");
	__CPROVER_assert(cbmc_km.reschedules == count,
			 "the scheduler is invoked if an event was signaled");
	__CPROVER_assert((cbmc_km.irq_locked == irq_locked) &&
			 (cbmc_km.releases == (irq_locked ? 0U : 1U)) && (cbmc_km.pends == 0U),
			 "the lock is dropped once and the caller does not pend");
}

/* Signal the first event of the semaphore, or every event, and check the outcome. */
static void handle_and_check(bool all)
{
	uint32_t state = nondet_bool() ? K_POLL_STATE_SEM_AVAILABLE : K_POLL_STATE_CANCELLED;
	bool irq_locked;
	size_t count;
	bool ret;

	poll_setup(false, MAX_EVENTS);
	irq_locked = cbmc_km.irq_locked;
	count = all ? before.n_sem : ((before.n_sem != 0U) ? 1U : 0U);

	ret = all ? z_handle_obj_poll_events_all(&sem.poll_events, state)
		  : z_handle_obj_poll_events(&sem.poll_events, state);

	__CPROVER_assert(ret == (before.n_sem != 0U), "whether an event was signaled is returned");
	__CPROVER_assert(signaled(before.n_first, count, state),
			 "the first event, or every event, is signaled and its thread woken");
	__CPROVER_assert(list_is(&sem.poll_events, &event[before.n_first + count],
				 before.n_sem - count) &&
			 list_is(&signal.poll_events, event, before.n_first),
			 "the other events stay registered in order");
	for (size_t i = 0; i < MAX_EVENTS; i++) {
		bool hit = (i >= before.n_first) && ((i - before.n_first) < count);

		__CPROVER_assert(hit || event_unchanged(i), "the other events are unchanged");
	}
	__CPROVER_assert((cbmc_km.reschedules == 0U) && (cbmc_km.pends == 0U),
			 "the scheduler is not invoked and the caller does not pend");
	__CPROVER_assert((cbmc_km.irq_locked == irq_locked) &&
			 (cbmc_km.releases == (irq_locked ? 0U : 1U)),
			 "the lock is dropped once unless the caller holds it");
}

/*
 * z_handle_obj_poll_events() signals the first event of an object and reports
 * whether there was one.
 */
void proof_z_handle_obj_poll_events(void)
{
	handle_and_check(false);
}

/* z_handle_obj_poll_events_all() signals every event of an object. */
void proof_z_handle_obj_poll_events_all(void)
{
	handle_and_check(true);
}

/* Events a list holds while the caller waits: those registered before, and the caller's. */
static bool list_while_waiting(const sys_dlist_t *list, uint32_t type, size_t first, size_t n)
{
	struct k_poll_event *expected[MAX_LISTED];
	size_t count = 0U;
	bool placed = false;

	/* The events of the caller go behind those of threads of a higher or the same priority. */
	for (size_t i = 0; i <= MAX_EVENTS; i++) {
		bool listed = (i >= first) && ((i - first) < n);
		bool behind = listed &&
			      (pollers[MIN(i, MAX_EVENTS - 1U)]->base.prio <= current.base.prio);

		if ((i >= first) && !behind && !placed) {
			for (size_t j = 0; j < MAX_POLLED; j++) {
				if ((j < (size_t)before.num_events) && (before.type[j] == type)) {
					expected[count] = &polled[j];
					count++;
				}
			}
			placed = true;
		}
		if (listed) {
			expected[count] = event[i];
			count++;
		}
	}

	return list_is(list, expected, count);
}

/* An event of the caller is registered. */
static bool registered(size_t i)
{
	return (i < (size_t)before.num_events) && (polled[i].poller == &current.poller);
}

/*
 * Another context runs during k_poll(): it signals any of the events the
 * caller has registered.
 */
static void signal_registered(void)
{
	for (size_t i = 0; i < MAX_POLLED; i++) {
		if (registered(i) && (before.type[i] != K_POLL_TYPE_IGNORE) && nondet_bool()) {
			sys_dlist_remove(&polled[i]._node);
			polled[i].poller = NULL;
			polled[i].state |= ready_state(before.type[i]);
			current.poller.is_polling = false;
			waited.signaled[i] = true;
		}
	}
}

/* The caller waits in k_poll(): its events are registered. */
static void caller_pended(void)
{
	waited.registered_ok =
		list_while_waiting(&queue.poll_events, K_POLL_TYPE_DATA_AVAILABLE, 0U,
				   before.n_first) &&
		list_while_waiting(&sem.poll_events, K_POLL_TYPE_SEM_AVAILABLE, before.n_first,
				   before.n_sem);

	for (size_t i = 0; i < MAX_POLLED; i++) {
		waited.registered_ok = waited.registered_ok &&
				       ((i >= (size_t)before.num_events) || registered(i));
		waited.signaled_before = waited.signaled_before || waited.signaled[i];
	}

	signal_registered();
}

/*
 * Call k_poll() with the given number of arbitrary events on the queue and
 * the semaphore, and check the outcome.
 */
static void poll_and_check(int num_events)
{
	k_timeout_t timeout = {.ticks = nondet_ticks()};
	bool any_met = false;
	bool any_signaled = false;
	bool irq_locked = cbmc_km.irq_locked;
	int ret;

	__CPROVER_havoc_object(polled);
	before.num_events = num_events;
	waited.registered_ok = true;
	waited.signaled_before = false;

	for (size_t i = 0; i < MAX_POLLED; i++) {
		uint32_t type = nondet_bool() ? K_POLL_TYPE_IGNORE
					      : (nondet_bool() ? K_POLL_TYPE_DATA_AVAILABLE
							       : K_POLL_TYPE_SEM_AVAILABLE);

		polled[i].type = type;
		polled[i].mode = K_POLL_MODE_NOTIFY_ONLY;
		if (type == K_POLL_TYPE_DATA_AVAILABLE) {
			polled[i].queue = &queue;
		} else {
			polled[i].sem = &sem;
		}
		polled[i].poller = NULL;
		waited.signaled[i] = false;

		before.type[i] = type;
		before.polled_state[i] = polled[i].state;
		before.met[i] = (i < (size_t)num_events) &&
				(((type == K_POLL_TYPE_DATA_AVAILABLE) && !before.queue_empty) ||
				 ((type == K_POLL_TYPE_SEM_AVAILABLE) && (sem.count > 0U)));
		any_met = any_met || before.met[i];
	}

	/* API precondition: a thread polls, not an ISR. */
	__CPROVER_assume(!arch_is_in_isr());

	ret = k_poll(polled, num_events, timeout);

	__CPROVER_assert(list_is(&queue.poll_events, event, before.n_first) &&
			 list_is(&sem.poll_events, &event[before.n_first], before.n_sem) &&
			 events_unchanged(0U),
			 "no event of the caller stays registered, and the others are unchanged");
	__CPROVER_assert((sys_sflist_is_empty(&queue.data_q) == before.queue_empty) &&
			 (sem.count == before.sem_count),
			 "the objects polled are unchanged");
	__CPROVER_assert((cbmc_km.readied == 0U) && (cbmc_km.reschedules == 0U),
			 "no thread is woken and the scheduler is not invoked");
	__CPROVER_assert(cbmc_km.irq_locked == irq_locked, "the interrupt lock state is restored");
	__CPROVER_assert(!current.poller.is_polling, "the caller no longer polls");

	for (size_t i = 0; i < MAX_POLLED; i++) {
		uint32_t state = before.polled_state[i];

		if (before.met[i] || waited.signaled[i]) {
			state |= ready_state(before.type[i]);
		}
		__CPROVER_assert((i >= (size_t)num_events) ||
				 ((polled[i].poller == NULL) && (polled[i].state == state)),
				 "an event is ready exactly if it was met or signaled");
		any_signaled = any_signaled || waited.signaled[i];
	}

	if (any_met) {
		__CPROVER_assert(ret == 0, "an event that is ready is reported");
		__CPROVER_assert(cbmc_km.pends == 0U, "the caller does not pend");
	} else if (K_TIMEOUT_EQ(timeout, K_NO_WAIT)) {
		__CPROVER_assert(ret == -EAGAIN, "events that are not ready are not waited for");
		__CPROVER_assert(cbmc_km.pends == 0U, "the caller does not pend");
	} else if (cbmc_km.pends == 0U) {
		__CPROVER_assert(any_signaled && (ret == 0),
				 "an event signaled before the caller waits is reported");
	} else {
		__CPROVER_assert((cbmc_km.pends == 1U) &&
				 K_TIMEOUT_EQ(cbmc_km.pend_timeout, timeout),
				 "the caller waits with the given timeout");
		__CPROVER_assert(!waited.signaled_before,
				 "the caller waits only if no event was signaled");
		__CPROVER_assert(waited.registered_ok,
				 "its events are registered in the order of the priorities");
		__CPROVER_assert(ret == cbmc_km.pend_ret, "the result of the wait is returned");
	}
}

/*
 * k_poll() marks the events whose condition is met as ready and returns 0 if
 * there is one. Otherwise it returns -EAGAIN if the timeout is K_NO_WAIT, and
 * else registers the events, behind those of threads of a higher or the same
 * priority, and waits. However it returns, none of its events stays registered.
 * Other contexts signal the events while the caller waits.
 */
void proof_k_poll(void)
{
	int num_events = nondet_int();

	__CPROVER_assume((num_events >= 0) && (num_events <= (int)MAX_POLLED));

	poll_setup(true, MAX_EVENTS);
	cbmc_km.on_pend = caller_pended;

	poll_and_check(num_events);
}

/*
 * k_poll() does not wait if its event is signaled between its registration and
 * the wait. Other contexts signal the event whenever the lock is dropped.
 */
void proof_k_poll_signaled(void)
{
	poll_setup(true, MAX_EVENTS);
	cbmc_km.on_release = signal_registered;
	cbmc_km.on_pend = caller_pended;

	poll_and_check(1);
}

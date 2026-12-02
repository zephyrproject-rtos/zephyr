/*
 * Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief CBMC proofs for the kernel queue, kernel/queue.c.
 *
 * Each proof_*() function starts from an arbitrary queue that satisfies the
 * queue invariant, calls one API function with arbitrary arguments and asserts
 * the resulting list of items, the item handed to a waiter or to the caller,
 * the wrappers allocated and freed, the return value and the scheduler
 * requests. The flagged list functions the queue inlines are part of the
 * proofs.
 *
 * Queue invariant: the list links distinct items, each either through its own
 * first word or through an allocated wrapper that is flagged and points to the
 * item, the tail is the last item, and threads wait only while the list is
 * empty.
 *
 * Queues of up to MAX_ITEMS items and lists of up to MAX_NEW new items are
 * covered.
 */

#include <errno.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/dlist.h>
#include <zephyr/sys/minmax.h>
#include <zephyr/sys/sflist.h>
#include <zephyr/sys/slist.h>
#include <zephyr/sys/util.h>
#include <ksched.h>
#include <wait_q.h>

#include "cbmc_kernel_model.h"

#define MAX_ITEMS   3U
#define MAX_NEW     3U
#define MAX_ENTRIES (MAX_ITEMS + MAX_NEW)

/* Operations per run of the sequence proof and items it uses. */
#define SEQUENCE_STEPS 4
#define SEQUENCE_ITEMS 4U

/* An item: the queue uses its first word as the link. */
struct item {
	sys_sfnode_t node;
	uint32_t payload;
};

/* Wrapper the queue allocates to link an item, laid out as struct alloc_node of kernel/queue.c. */
struct wrapper {
	sys_sfnode_t node;
	void *data;
};

/* What the queue holds at a position: the node linked there and the item it stands for. */
struct entry {
	const sys_sfnode_t *node;
	bool wrapped;
	const void *data;
};

/* The ways an item is added. */
enum insert_op {
	OP_APPEND,
	OP_PREPEND,
	OP_INSERT,
	OP_ALLOC_APPEND,
	OP_ALLOC_PREPEND,
	OP_UNIQUE_APPEND,
};

static struct k_queue queue;
static struct k_thread current;
CBMC_WAITERS_DEFINE(waiters);

/*
 * The items the queue holds, their wrappers and the items a call adds.
 * Separate objects, as the threads are: the queue reaches them through
 * pointers.
 */
static struct item item_0;
static struct item item_1;
static struct item item_2;
static struct item *const item[] = {&item_0, &item_1, &item_2};
static struct wrapper wrapper_0;
static struct wrapper wrapper_1;
static struct wrapper wrapper_2;
static struct wrapper *const wrapper[] = {&wrapper_0, &wrapper_1, &wrapper_2};
static struct item new_0;
static struct item new_1;
static struct item new_2;
static struct item *const new[] = {&new_0, &new_1, &new_2};

BUILD_ASSERT(ARRAY_SIZE(item) == MAX_ITEMS);
BUILD_ASSERT(ARRAY_SIZE(wrapper) == MAX_ITEMS);
BUILD_ASSERT(ARRAY_SIZE(new) == MAX_NEW);

/* Queue before the call. */
static struct {
	size_t n;
	bool wrapped[MAX_ITEMS];
	size_t n_waiters;
	uint32_t payload[MAX_ITEMS];
	struct item new[MAX_NEW];
} before;

/* List the call left behind when it dropped the lock. */
static struct {
	bool valid;
	sys_sflist_t list;
	sys_sflist_t list_after;
} released;

/* Item the current thread is handed while it pends. */
static void *handed;

static const sys_sfnode_t *node_next(const sys_sfnode_t *node)
{
	return (const sys_sfnode_t *)(node->next_and_flags & ~SYS_SFLIST_FLAGS_MASK);
}

/* Entry of an item the queue held before the call. */
static struct entry queued(size_t i)
{
	return (struct entry){
		.node = before.wrapped[i] ? &wrapper[i]->node : &item[i]->node,
		.wrapped = before.wrapped[i],
		.data = item[i],
	};
}

/* Entry of an item linked through its first word. */
static struct entry direct(const struct item *data)
{
	return (struct entry){.node = &data->node, .wrapped = false, .data = data};
}

/* Entry of an item linked through the wrapper the call allocated. */
static struct entry allocated(const struct item *data)
{
	return (struct entry){.node = cbmc_km.malloc_ret, .wrapped = true, .data = data};
}

/* The queue links exactly the given entries, in order. */
static bool queue_holds(const struct entry *entries, size_t n)
{
	const sys_sfnode_t *node = queue.data_q.head;
	const sys_sfnode_t *last = NULL;

	for (size_t i = 0; i < MAX_ENTRIES; i++) {
		if (i >= n) {
			continue;
		}
		if ((node != entries[i].node) ||
		    ((node->next_and_flags & SYS_SFLIST_FLAGS_MASK) !=
		     (entries[i].wrapped ? 1U : 0U))) {
			return false;
		}
		if (entries[i].wrapped &&
		    (((const struct wrapper *)node)->data != entries[i].data)) {
			return false;
		}
		last = node;
		node = node_next(node);
	}

	return (node == NULL) && (queue.data_q.tail == last);
}

/* The queue holds the items it held before the call without the given one, in order. */
static bool queue_holds_before_without(size_t skip)
{
	struct entry entries[MAX_ENTRIES];
	size_t n = 0U;

	for (size_t i = 0; i < MAX_ITEMS; i++) {
		if ((i < before.n) && (i != skip)) {
			entries[n] = queued(i);
			n++;
		}
	}

	return queue_holds(entries, n);
}

static bool queue_unchanged(void)
{
	return queue_holds_before_without(MAX_ITEMS);
}

/* The queue holds the items it held before the call with the given entries after the first at. */
static bool queue_holds_before_with(size_t at, const struct entry *added, size_t n_added)
{
	struct entry entries[MAX_ENTRIES];
	size_t n = 0U;

	for (size_t i = 0; i < MAX_ITEMS; i++) {
		if (i < min(at, before.n)) {
			entries[n] = queued(i);
			n++;
		}
	}
	for (size_t i = 0; i < MAX_NEW; i++) {
		if (i < n_added) {
			entries[n] = added[i];
			n++;
		}
	}
	for (size_t i = 0; i < MAX_ITEMS; i++) {
		if ((i >= at) && (i < before.n)) {
			entries[n] = queued(i);
			n++;
		}
	}

	return queue_holds(entries, n);
}

/* The queue wrote none of the payloads. */
static bool payloads_unchanged(void)
{
	for (size_t i = 0; i < MAX_ITEMS; i++) {
		if (item[i]->payload != before.payload[i]) {
			return false;
		}
	}
	for (size_t i = 0; i < MAX_NEW; i++) {
		if (new[i]->payload != before.new[i].payload) {
			return false;
		}
	}

	return true;
}

/* The first threads were woken with the first new items, in order, and no other thread was. */
static bool waiters_given(size_t count, bool items)
{
	if (cbmc_km.readied != count) {
		return false;
	}

	for (size_t i = 0; i < CBMC_MAX_WAITERS; i++) {
		if ((i < count) &&
		    ((cbmc_km.ready[i] != waiters[i]) || !cbmc_thread_woken_with(waiters[i], 0) ||
		     (waiters[i]->base.swap_data != (items ? (void *)new[i] : NULL)))) {
			return false;
		}
	}

	return cbmc_waitq_is(&queue.wait_q, &waiters[count], before.n_waiters - count);
}

/*
 * Other contexts run once the lock is dropped. Record the list the call
 * produced and replace it with an empty one, so that a proof fails if the call
 * depends on the list after dropping the lock.
 */
static void queue_released(void)
{
	released.valid = true;
	released.list = queue.data_q;
	sys_sflist_init(&queue.data_q);
	released.list_after = queue.data_q;
}

/* The caller waits. A context that adds an item hands it one, or cancels the wait. */
static void caller_pended(void)
{
	queue_released();

	handed = nondet_bool() ? (void *)&new_0 : NULL;
	current.base.swap_data = handed;
}

/* Set up an arbitrary queue meeting the invariant and arbitrary new items. */
static void queue_setup(void)
{
	size_t n = nondet_size();
	size_t n_waiters = nondet_size();
	sys_sfnode_t *next = NULL;

	cbmc_kernel_model_init(queue_released);
	cbmc_km.on_pend = caller_pended;
	released.valid = false;
	handed = NULL;

	__CPROVER_havoc_object(&current);
	_kernel.cpus[0].current = &current;

	__CPROVER_assume(n <= MAX_ITEMS);
	__CPROVER_assume(n_waiters <= CBMC_MAX_WAITERS);
	__CPROVER_assume((n_waiters == 0U) || (n == 0U));

	__CPROVER_havoc_object(&queue);
	z_waitq_init(&queue.wait_q);
	cbmc_waitq_fill(&queue.wait_q, waiters, n_waiters);

	before.n = n;
	before.n_waiters = n_waiters;
	queue.data_q.head = NULL;
	queue.data_q.tail = NULL;
	for (size_t i = MAX_ITEMS; i > 0U; i--) {
		size_t k = i - 1U;
		sys_sfnode_t *node;

		__CPROVER_havoc_object(item[k]);
		__CPROVER_havoc_object(wrapper[k]);
		before.wrapped[k] = nondet_bool();
		before.payload[k] = item[k]->payload;
		if (k >= n) {
			continue;
		}

		node = before.wrapped[k] ? &wrapper[k]->node : &item[k]->node;
		node->next_and_flags = (uintptr_t)next | (before.wrapped[k] ? 1U : 0U);
		wrapper[k]->data = item[k];
		if (next == NULL) {
			queue.data_q.tail = node;
		}
		queue.data_q.head = node;
		next = node;
	}

	for (size_t i = 0; i < MAX_NEW; i++) {
		__CPROVER_havoc_object(new[i]);
		before.new[i] = *new[i];
	}
}

/*
 * Check how the call handled the lock: dropped as often as expected, and with
 * no write to the list afterwards. Leave the list the call produced in place.
 */
static void queue_result(bool irq_locked, unsigned int releases)
{
	__CPROVER_assert(cbmc_km.irq_locked == irq_locked, "the interrupt lock state is restored");
	__CPROVER_assert(cbmc_km.releases == (irq_locked ? 0U : releases),
			 "the lock is dropped once if taken, unless the caller holds it");

	if (!released.valid) {
		return;
	}

	__CPROVER_assert((queue.data_q.head == released.list_after.head) &&
			 (queue.data_q.tail == released.list_after.tail),
			 "the list is not written after the lock is dropped");

	queue.data_q = released.list;
}

/* Nothing was asked of the scheduler, the heap or the waiters. */
static bool no_effects(void)
{
	return (cbmc_km.readied == 0U) && (cbmc_km.reschedules == 0U) && (cbmc_km.pends == 0U) &&
	       (cbmc_km.mallocs == 0U) && (cbmc_km.frees == 0U) && (cbmc_km.polls == 0U) &&
	       cbmc_waitq_is(&queue.wait_q, waiters, before.n_waiters) && payloads_unchanged();
}

/* The scheduler is invoked exactly if a thread was woken or a poller was signaled. */
static bool rescheduled_if(bool woken)
{
	bool resched = woken;

#ifdef CONFIG_POLL
	resched = resched || ((cbmc_km.polls != 0U) && cbmc_km.poll_ret);
#endif

	return cbmc_km.reschedules == (resched ? 1U : 0U);
}

/*
 * An item is added: the first waiter is handed it if there is one. Otherwise
 * it is linked at its place, through its first word or through a wrapper the
 * call allocates, and pollers are told that data is available.
 */
static void check_insert(enum insert_op op)
{
	bool alloc = (op == OP_ALLOC_APPEND) || (op == OP_ALLOC_PREPEND);
	bool append = (op == OP_APPEND) || (op == OP_ALLOC_APPEND) || (op == OP_UNIQUE_APPEND);
	bool has_prev = nondet_bool();
	size_t prev = nondet_size();
	bool irq_locked;
	struct entry added;
	int32_t ret = 0;
	size_t at;

	queue_setup();
	irq_locked = cbmc_km.irq_locked;

	/* API precondition: the item to insert after is queued without a wrapper. */
	__CPROVER_assume(!has_prev || ((prev < before.n) && !before.wrapped[prev]));

	switch (op) {
	case OP_APPEND:
		k_queue_append(&queue, &new_0);
		break;
	case OP_PREPEND:
		k_queue_prepend(&queue, &new_0);
		break;
	case OP_INSERT:
		k_queue_insert(&queue, has_prev ? item[prev] : NULL, &new_0);
		break;
	case OP_ALLOC_APPEND:
		ret = k_queue_alloc_append(&queue, &new_0);
		break;
	case OP_ALLOC_PREPEND:
		ret = k_queue_alloc_prepend(&queue, &new_0);
		break;
	default:
		__CPROVER_assert(k_queue_unique_append(&queue, &new_0),
				 "an item the queue does not hold is appended");
		break;
	}

	queue_result(irq_locked, 1U);

	__CPROVER_assert(payloads_unchanged(), "no payload is written");
	__CPROVER_assert((cbmc_km.pends == 0U) && (cbmc_km.frees == 0U),
			 "the caller does not pend and nothing is freed");

	if (before.n_waiters > 0U) {
		__CPROVER_assert(ret == 0, "an item handed to a waiter is accepted");
		__CPROVER_assert(waiters_given(1U, true),
				 "the first waiter is handed the item and the others keep waiting");
		__CPROVER_assert(queue_unchanged(), "the queue stays empty");
		__CPROVER_assert(new_0.node.next_and_flags == before.new[0].node.next_and_flags,
				 "the item handed over is not written");
		__CPROVER_assert((cbmc_km.mallocs == 0U) && (cbmc_km.polls == 0U),
				 "nothing is allocated and no poller is signaled");
		__CPROVER_assert(cbmc_km.reschedules == 1U, "the scheduler is invoked");
		return;
	}

	__CPROVER_assert(waiters_given(0U, true), "no thread is woken");

	if (alloc) {
		__CPROVER_assert((cbmc_km.mallocs == 1U) &&
				 (cbmc_km.malloc_size == sizeof(struct wrapper)),
				 "one wrapper is allocated");
		if (cbmc_km.malloc_ret == NULL) {
			__CPROVER_assert(ret == -ENOMEM, "a failed allocation is reported");
			__CPROVER_assert(queue_unchanged(), "the queue is unchanged");
			__CPROVER_assert((cbmc_km.polls == 0U) && (cbmc_km.reschedules == 0U),
					 "no poller is signaled and the scheduler is not invoked");
			return;
		}
		added = allocated(&new_0);
	} else {
		__CPROVER_assert(cbmc_km.mallocs == 0U, "nothing is allocated");
		added = direct(&new_0);
	}

	if (append) {
		at = before.n;
	} else if ((op == OP_INSERT) && has_prev) {
		at = prev + 1U;
	} else {
		at = 0U;
	}

	__CPROVER_assert(ret == 0, "the item is accepted");
	__CPROVER_assert(queue_holds_before_with(at, &added, 1U),
			 "the item is linked at its place and the others keep their order");
#ifdef CONFIG_POLL
	__CPROVER_assert((cbmc_km.polls == 1U) &&
			 (cbmc_km.poll_state == K_POLL_STATE_DATA_AVAILABLE),
			 "pollers are told that data is available");
#endif
	__CPROVER_assert(rescheduled_if(false), "the scheduler is invoked if a poller was woken");
}

/*
 * A list of items is added: the waiters are handed the first items, one each,
 * and the rest is appended in order.
 */
static void check_append_list(bool merge)
{
	size_t n_new = nondet_size();
	struct entry added[MAX_NEW];
	sys_slist_t list;
	bool irq_locked;
	size_t n_given;
	size_t n_added = 0U;
	int ret;

	queue_setup();
	irq_locked = cbmc_km.irq_locked;

	/* API precondition: the items are linked through their first word, the last link null. */
	__CPROVER_assume((n_new >= 1U) && (n_new <= MAX_NEW));
	for (size_t i = 0; i < MAX_NEW; i++) {
		if (i < n_new) {
			new[i]->node.next_and_flags =
				((i + 1U) < n_new) ? (uintptr_t)new[i + 1U] : (uintptr_t)NULL;
			before.new[i] = *new[i];
		}
	}

	if (merge) {
		list.head = (sys_snode_t *)&new_0;
		list.tail = (sys_snode_t *)new[n_new - 1U];
		ret = k_queue_merge_slist(&queue, &list);
		__CPROVER_assert(sys_slist_is_empty(&list), "the list merged is left empty");
	} else {
		ret = k_queue_append_list(&queue, &new_0, new[n_new - 1U]);
	}

	queue_result(irq_locked, 1U);

	n_given = min(n_new, before.n_waiters);
	for (size_t i = 0; i < MAX_NEW; i++) {
		if ((i >= n_given) && (i < n_new)) {
			added[n_added] = direct(new[i]);
			n_added++;
		}
	}

	__CPROVER_assert(ret == 0, "the list is accepted");
	__CPROVER_assert(waiters_given(n_given, true),
			 "the waiters are handed the first items, one each, in order");
	__CPROVER_assert(queue_holds_before_with(before.n, added, n_added),
			 "the other items are appended in order");
	__CPROVER_assert(payloads_unchanged(), "no payload is written");
	__CPROVER_assert((cbmc_km.pends == 0U) && (cbmc_km.mallocs == 0U) && (cbmc_km.frees == 0U),
			 "the caller does not pend and the heap is not used");
#ifdef CONFIG_POLL
	__CPROVER_assert(cbmc_km.polls == ((n_added != 0U) ? 1U : 0U),
			 "pollers are signaled if an item was appended");
#endif
	__CPROVER_assert(rescheduled_if(n_given != 0U),
			 "the scheduler is invoked if a thread or a poller was woken");
}

/*
 * k_queue_init() produces an empty queue with no waiters.
 */
void proof_k_queue_init(void)
{
	cbmc_kernel_model_init(NULL);
	__CPROVER_havoc_object(&queue);
	before.n = 0U;

	k_queue_init(&queue);

	__CPROVER_assert(queue_unchanged(), "the queue is empty");
	__CPROVER_assert(cbmc_waitq_is(&queue.wait_q, waiters, 0), "no thread waits");
#ifdef CONFIG_POLL
	__CPROVER_assert(sys_dlist_is_empty(&queue.poll_events), "no poll event is registered");
#endif
}

/* k_queue_append() links the item at the tail. */
void proof_k_queue_append(void)
{
	check_insert(OP_APPEND);
}

/* k_queue_prepend() links the item at the head. */
void proof_k_queue_prepend(void)
{
	check_insert(OP_PREPEND);
}

/* k_queue_insert() links the item after a given one, or at the head. */
void proof_k_queue_insert(void)
{
	check_insert(OP_INSERT);
}

/* k_queue_alloc_append() links a wrapper of the item at the tail. */
void proof_k_queue_alloc_append(void)
{
	check_insert(OP_ALLOC_APPEND);
}

/* k_queue_alloc_prepend() links a wrapper of the item at the head. */
void proof_k_queue_alloc_prepend(void)
{
	check_insert(OP_ALLOC_PREPEND);
}

/* k_queue_append_list() adds a list of items given by its first and last item. */
void proof_k_queue_append_list(void)
{
	check_append_list(false);
}

/* k_queue_merge_slist() adds the items of a list and empties that list. */
void proof_k_queue_merge_slist(void)
{
	check_append_list(true);
}

/*
 * k_queue_append_list() and k_queue_merge_slist() reject a list without items
 * and do not touch the queue.
 */
void proof_k_queue_append_list_invalid(void)
{
	sys_slist_t list;
	bool irq_locked;

	queue_setup();
	irq_locked = cbmc_km.irq_locked;
	sys_slist_init(&list);

	__CPROVER_assert(k_queue_append_list(&queue, NULL, &new_0) == -EINVAL,
			 "a list without a first item is rejected");
	__CPROVER_assert(k_queue_append_list(&queue, &new_0, NULL) == -EINVAL,
			 "a list without a last item is rejected");
	__CPROVER_assert(k_queue_merge_slist(&queue, &list) == -EINVAL,
			 "an empty list is rejected");

	queue_result(irq_locked, 0U);
	__CPROVER_assert(queue_unchanged() && no_effects(), "the queue is unchanged");
}

/*
 * k_queue_get() removes the first item and frees its wrapper. With an empty
 * queue it returns NULL without waiting if the timeout is K_NO_WAIT, and
 * otherwise pends the caller and returns the item it is handed, or NULL.
 */
void proof_k_queue_get(void)
{
	k_timeout_t timeout = {.ticks = nondet_ticks()};
	bool irq_locked;
	void *ret;

	queue_setup();
	irq_locked = cbmc_km.irq_locked;

	/* API precondition: only K_NO_WAIT is allowed in an ISR. */
	__CPROVER_assume(!arch_is_in_isr() || K_TIMEOUT_EQ(timeout, K_NO_WAIT));

	ret = k_queue_get(&queue, timeout);

	queue_result(irq_locked, 1U);

	__CPROVER_assert(payloads_unchanged(), "no payload is written");
	__CPROVER_assert(waiters_given(0U, false), "the waiters are unchanged");
	__CPROVER_assert((cbmc_km.reschedules == 0U) && (cbmc_km.mallocs == 0U) &&
			 (cbmc_km.polls == 0U),
			 "the scheduler, the heap and the pollers are not involved");

	if (before.n > 0U) {
		__CPROVER_assert(ret == item[0], "the first item is returned");
		__CPROVER_assert(queue_holds_before_without(0U),
				 "the other items stay queued in order");
		__CPROVER_assert(before.wrapped[0]
					 ? ((cbmc_km.frees == 1U) && (cbmc_km.freed == wrapper[0]))
					 : (cbmc_km.frees == 0U),
				 "the wrapper of the item is freed, and nothing else");
		__CPROVER_assert(cbmc_km.pends == 0U, "the caller does not pend");
		return;
	}

	__CPROVER_assert(queue_unchanged() && (cbmc_km.frees == 0U), "the queue stays empty");

	if (K_TIMEOUT_EQ(timeout, K_NO_WAIT)) {
		__CPROVER_assert(ret == NULL, "an item that is not there is not waited for");
		__CPROVER_assert(cbmc_km.pends == 0U, "the caller does not pend");
	} else {
		__CPROVER_assert((cbmc_km.pends == 1U) && (cbmc_km.pend_wait_q == &queue.wait_q) &&
				 K_TIMEOUT_EQ(cbmc_km.pend_timeout, timeout),
				 "the caller pends on the queue with the given timeout");
		__CPROVER_assert(ret == ((cbmc_km.pend_ret == 0) ? handed : NULL),
				 "the item the caller is handed is returned, or NULL");
	}
}

/*
 * k_queue_remove() removes the given item if the queue holds it and frees its
 * wrapper.
 */
void proof_k_queue_remove(void)
{
	size_t which = nondet_size();
	bool irq_locked;
	bool held;
	bool ret;

	queue_setup();
	irq_locked = cbmc_km.irq_locked;

	/* One of the items, queued or not, or an item the queue never held. */
	__CPROVER_assume(which <= MAX_ITEMS);
	held = which < before.n;

	ret = k_queue_remove(&queue, (which < MAX_ITEMS) ? (void *)item[which] : (void *)&new_0);

	queue_result(irq_locked, 1U);

	__CPROVER_assert(ret == held, "whether the queue held the item is returned");
	__CPROVER_assert(queue_holds_before_without(held ? which : MAX_ITEMS),
			 "the item is removed and the others stay queued in order");
	__CPROVER_assert((held && before.wrapped[which])
				 ? ((cbmc_km.frees == 1U) && (cbmc_km.freed == wrapper[which]))
				 : (cbmc_km.frees == 0U),
			 "the wrapper of the item is freed, and nothing else");
	__CPROVER_assert(payloads_unchanged() && waiters_given(0U, false) &&
			 (cbmc_km.reschedules == 0U) && (cbmc_km.pends == 0U) &&
			 (cbmc_km.mallocs == 0U) && (cbmc_km.polls == 0U),
			 "nothing else is affected");
}

/* k_queue_unique_append() appends an item the queue does not hold. */
void proof_k_queue_unique_append(void)
{
	check_insert(OP_UNIQUE_APPEND);
}

/* k_queue_unique_append() refuses an item the queue holds and leaves the queue as it is. */
void proof_k_queue_unique_append_held(void)
{
	size_t which = nondet_size();
	bool irq_locked;

	queue_setup();
	irq_locked = cbmc_km.irq_locked;
	__CPROVER_assume(which < before.n);

	__CPROVER_assert(!k_queue_unique_append(&queue, item[which]),
			 "an item the queue holds is refused");

	queue_result(irq_locked, 1U);
	__CPROVER_assert(queue_unchanged() && no_effects(), "the queue is unchanged");
}

/*
 * k_queue_peek_head(), k_queue_peek_tail() and k_queue_is_empty() report the
 * first item, the last item and whether there is none, and change nothing.
 */
void proof_k_queue_peek(void)
{
	bool irq_locked;
	bool head = nondet_bool();
	void *ret;

	queue_setup();
	irq_locked = cbmc_km.irq_locked;

	__CPROVER_assert((k_queue_is_empty(&queue) != 0) == (before.n == 0U),
			 "a queue is empty exactly if it holds no item");
	__CPROVER_assert(cbmc_km.releases == 0U, "the emptiness test does not use the lock");

	ret = head ? k_queue_peek_head(&queue) : k_queue_peek_tail(&queue);

	queue_result(irq_locked, 1U);

	if (before.n == 0U) {
		__CPROVER_assert(ret == NULL, "an empty queue has no first or last item");
	} else {
		__CPROVER_assert(ret == (head ? item[0] : item[before.n - 1U]),
				 "the first or the last item is returned");
	}
	__CPROVER_assert(queue_unchanged() && no_effects(), "the queue is unchanged");
}

/*
 * k_queue_cancel_wait() wakes the first waiter without an item and cancels the
 * pollers.
 */
void proof_k_queue_cancel_wait(void)
{
	bool irq_locked;
	bool woken;

	queue_setup();
	irq_locked = cbmc_km.irq_locked;
	woken = before.n_waiters != 0U;

	k_queue_cancel_wait(&queue);

	queue_result(irq_locked, 1U);

	__CPROVER_assert(waiters_given(woken ? 1U : 0U, false),
			 "the first waiter is woken without an item and the others keep waiting");
	__CPROVER_assert(queue_unchanged() && payloads_unchanged(), "the queue is unchanged");
	__CPROVER_assert((cbmc_km.pends == 0U) && (cbmc_km.mallocs == 0U) && (cbmc_km.frees == 0U),
			 "the caller does not pend and the heap is not used");
#ifdef CONFIG_POLL
	__CPROVER_assert((cbmc_km.polls == 1U) && (cbmc_km.poll_state == K_POLL_STATE_CANCELLED),
			 "the pollers are cancelled");
#endif
	__CPROVER_assert(rescheduled_if(woken),
			 "the scheduler is invoked if a thread or a poller was woken");
}

/*
 * From initialization on, any sequence of non-blocking operations by a single
 * context makes the queue behave as a list of items.
 */
void proof_k_queue_sequence(void)
{
	struct item *const items[] = {&item_0, &item_1, &item_2, &new_0};
	void *list[SEQUENCE_ITEMS];
	bool held[SEQUENCE_ITEMS] = {false};
	size_t count = 0U;

	BUILD_ASSERT(ARRAY_SIZE(items) == SEQUENCE_ITEMS);

	cbmc_kernel_model_init(NULL);
	__CPROVER_havoc_object(&current);
	_kernel.cpus[0].current = &current;
	__CPROVER_havoc_object(&queue);

	k_queue_init(&queue);

	for (size_t step = 0; step < SEQUENCE_STEPS; step++) {
		size_t which = nondet_size();
		unsigned int op = nondet_uint() % 5U;
		bool add = false;
		bool front = false;
		size_t at = SEQUENCE_ITEMS;

		__CPROVER_assume(which < SEQUENCE_ITEMS);

		switch (op) {
		case 0U:
			if (!held[which]) {
				k_queue_append(&queue, items[which]);
				add = true;
			}
			break;
		case 1U:
			if (!held[which]) {
				k_queue_prepend(&queue, items[which]);
				add = true;
				front = true;
			}
			break;
		case 2U:
			if (!held[which]) {
				add = k_queue_alloc_append(&queue, items[which]) == 0;
			}
			break;
		case 3U:
			__CPROVER_assert(k_queue_get(&queue, K_NO_WAIT) ==
					 ((count != 0U) ? list[0] : NULL),
					 "the first item is taken, or none from an empty queue");
			at = 0U;
			break;
		default:
			__CPROVER_assert(k_queue_remove(&queue, items[which]) == held[which],
					 "an item is removed exactly if the queue holds it");
			for (size_t i = 0; i < SEQUENCE_ITEMS; i++) {
				if ((i < count) && (list[i] == items[which])) {
					at = i;
				}
			}
			break;
		}

		if (add) {
			if (front) {
				for (size_t i = SEQUENCE_ITEMS - 1U; i > 0U; i--) {
					list[i] = list[i - 1U];
				}
				list[0] = items[which];
			} else {
				list[count] = items[which];
			}
			held[which] = true;
			count++;
		} else if (at < count) {
			for (size_t i = 0; i < SEQUENCE_ITEMS; i++) {
				if (list[at] == items[i]) {
					held[i] = false;
				}
			}
			for (size_t i = 0; (i + 1U) < SEQUENCE_ITEMS; i++) {
				if (i >= at) {
					list[i] = list[i + 1U];
				}
			}
			count--;
		}

		__CPROVER_assert((k_queue_is_empty(&queue) != 0) == (count == 0U),
				 "the queue is empty exactly if the list is");
		__CPROVER_assert(k_queue_peek_head(&queue) == ((count != 0U) ? list[0] : NULL),
				 "the first item of the queue is the first of the list");
		__CPROVER_assert(k_queue_peek_tail(&queue) ==
				 ((count != 0U) ? list[count - 1U] : NULL),
				 "the last item of the queue is the last of the list");
	}

	__CPROVER_assert((cbmc_km.pends == 0U) && (cbmc_km.readied == 0U),
			 "no thread pends or is readied");
}

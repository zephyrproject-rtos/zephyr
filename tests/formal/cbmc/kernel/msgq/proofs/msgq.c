/*
 * Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief CBMC proofs for the kernel message queue, kernel/msg_q.c.
 *
 * Each proof_*() function starts from an arbitrary message queue that
 * satisfies the queue invariant, calls one API function with arbitrary
 * arguments and asserts the resulting queue, the bytes copied, the return
 * value and the scheduler requests.
 *
 * Queue invariant: the read and write pointers address message slots of the
 * buffer, the write pointer is the used count of slots ahead of the read
 * pointer, the used count does not exceed the capacity, senders wait only
 * while the queue is full and receivers only while it is empty.
 *
 * Message sizes and capacities up to MAX_MSG_SIZE and MAX_MSGS are covered.
 */

#include <errno.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/dlist.h>
#include <zephyr/sys/math_extras.h>
#include <ksched.h>
#include <wait_q.h>

#include "cbmc_kernel_model.h"

#define MAX_MSG_SIZE 3U
#define MAX_MSGS     3U
#define BUFFER_SIZE  (MAX_MSG_SIZE * MAX_MSGS)

/* Largest arguments of the allocating initialization that are not a power of two. */
#define MAX_ALLOC_ARG 64U

/* Operations per run of the sequence proof. */
#define SEQUENCE_STEPS 4

/* No slot, for buffer_unchanged_except(). */
#define NO_SLOT MAX_MSGS

struct msg {
	char bytes[MAX_MSG_SIZE];
};

struct ring {
	char bytes[BUFFER_SIZE];
};

struct queue_state {
	uint32_t used_msgs;
	char *read_ptr;
	char *write_ptr;
	struct ring ring;
};

static struct k_msgq msgq;
static struct ring ring;
CBMC_WAITERS_DEFINE(waiters);

/*
 * Messages of the waiters. Separate objects, as the threads are: the queue
 * reaches them through pointers.
 */
static struct msg waiter_msg_0;
static struct msg waiter_msg_1;
static struct msg waiter_msg_2;
static struct msg *const waiter_msg[] = {&waiter_msg_0, &waiter_msg_1, &waiter_msg_2};

BUILD_ASSERT(ARRAY_SIZE(waiter_msg) == CBMC_MAX_WAITERS);

static struct k_thread current;

/* Message the caller passes in or receives. */
static struct msg msg;

/* State before the call. */
static struct {
	struct k_msgq msgq;
	struct ring ring;
	struct msg waiter_msg[CBMC_MAX_WAITERS];
	struct msg msg;
} before;

/* Queue the operation left behind when it dropped the lock. */
static struct {
	bool valid;
	struct queue_state state;
	struct queue_state after;
} released;

/* Message the current thread offered or asked for when it pended. */
static void *pended_swap_data;

static struct queue_state queue_state_get(void)
{
	return (struct queue_state){
		.used_msgs = msgq.used_msgs,
		.read_ptr = msgq.read_ptr,
		.write_ptr = msgq.write_ptr,
		.ring = ring,
	};
}

static bool ring_equal(const struct ring *a, const struct ring *b)
{
	for (size_t i = 0; i < BUFFER_SIZE; i++) {
		if (a->bytes[i] != b->bytes[i]) {
			return false;
		}
	}

	return true;
}

/*
 * Other contexts run once the lock is dropped. Record the queue the operation
 * produced and replace it with an arbitrary one, so that a proof fails if the
 * operation depends on the queue after dropping the lock.
 */
static void msgq_released(void)
{
	if (cbmc_km.pends != 0U) {
		pended_swap_data = current.base.swap_data;
	}

	if (released.valid) {
		return;
	}

	released.valid = true;
	released.state = queue_state_get();

	msgq.used_msgs = nondet_uint();
	msgq.read_ptr = NULL;
	msgq.write_ptr = NULL;
	__CPROVER_havoc_object(&ring);
	released.after = queue_state_get();
}

/*
 * Offsets, sizes and counts of the buffer fit eight bits. Dividing them as such
 * keeps the proofs fast.
 */
BUILD_ASSERT(BUFFER_SIZE <= UINT8_MAX);

/* Slot a buffer offset lies in. */
static size_t offset_slot(const struct k_msgq *q, size_t offset)
{
	return (uint8_t)offset / (uint8_t)q->msg_size;
}

/* Slot the pointer addresses. */
static size_t slot_of(const struct k_msgq *q, const char *ptr)
{
	return offset_slot(q, (size_t)(ptr - q->buffer_start));
}

/* Slot of the message at an index, oldest message first. */
static size_t msg_slot(const struct k_msgq *q, uint32_t idx)
{
	return (uint8_t)(slot_of(q, q->read_ptr) + idx) % (uint8_t)q->max_msgs;
}

static bool slot_ptr_valid(const struct k_msgq *q, const char *ptr)
{
	return (ptr >= q->buffer_start) && (ptr < q->buffer_end) &&
	       (((uint8_t)(ptr - q->buffer_start) % (uint8_t)q->msg_size) == 0U);
}

static bool msgq_valid(void)
{
	return (msgq.msg_size == before.msgq.msg_size) &&
	       (msgq.max_msgs == before.msgq.max_msgs) &&
	       (msgq.buffer_start == ring.bytes) &&
	       (msgq.buffer_end == (ring.bytes + (msgq.max_msgs * msgq.msg_size))) &&
	       slot_ptr_valid(&msgq, msgq.read_ptr) && slot_ptr_valid(&msgq, msgq.write_ptr) &&
	       (msgq.used_msgs <= msgq.max_msgs) &&
	       (slot_of(&msgq, msgq.write_ptr) == msg_slot(&msgq, msgq.used_msgs));
}

/* Set up an arbitrary message queue meeting the invariant. Returns the number of waiters. */
static size_t msgq_setup(void)
{
	size_t msg_size = nondet_size();
	uint32_t max_msgs = nondet_uint();
	uint32_t used_msgs = nondet_uint();
	uint32_t first = nondet_uint();
	size_t n = nondet_size();

	__CPROVER_assume((msg_size >= 1U) && (msg_size <= MAX_MSG_SIZE));
	__CPROVER_assume((max_msgs >= 1U) && (max_msgs <= MAX_MSGS));
	__CPROVER_assume(used_msgs <= max_msgs);
	__CPROVER_assume(first < max_msgs);
	__CPROVER_assume(n <= CBMC_MAX_WAITERS);
	__CPROVER_assume((n == 0U) || (used_msgs == 0U) || (used_msgs == max_msgs));

	cbmc_kernel_model_init(msgq_released);
	released.valid = false;
	pended_swap_data = NULL;

	__CPROVER_havoc_object(&current);
	_kernel.cpus[0].current = &current;

	__CPROVER_havoc_object(&ring);
	__CPROVER_havoc_object(&msg);
	__CPROVER_havoc_object(&msgq);
	z_waitq_init(&msgq.wait_q);
	msgq.msg_size = msg_size;
	msgq.max_msgs = max_msgs;
	msgq.buffer_start = ring.bytes;
	msgq.buffer_end = ring.bytes + (max_msgs * msg_size);
	msgq.read_ptr = ring.bytes + (first * msg_size);
	msgq.write_ptr = ring.bytes +
			 (((uint8_t)(first + used_msgs) % (uint8_t)max_msgs) * msg_size);
	msgq.used_msgs = used_msgs;

	cbmc_waitq_fill(&msgq.wait_q, waiters, n);
	__CPROVER_havoc_object(&waiter_msg_0);
	__CPROVER_havoc_object(&waiter_msg_1);
	__CPROVER_havoc_object(&waiter_msg_2);
	for (size_t i = 0; i < CBMC_MAX_WAITERS; i++) {
		if (i < n) {
			waiters[i]->base.swap_data = waiter_msg[i]->bytes;
		}
	}

	before.msgq = msgq;
	before.ring = ring;
	before.msg = msg;
	for (size_t i = 0; i < CBMC_MAX_WAITERS; i++) {
		before.waiter_msg[i] = *waiter_msg[i];
	}

	return n;
}

/*
 * Check how the operation handled the lock: dropped exactly once if the caller
 * did not hold it, never otherwise, and with no write to the queue afterwards.
 * Leave the queue the operation produced in place.
 */
static void msgq_result(bool irq_locked)
{
	__CPROVER_assert(cbmc_km.irq_locked == irq_locked, "the interrupt lock state is restored");
	__CPROVER_assert(cbmc_km.releases == (irq_locked ? 0U : 1U),
			 "the lock is dropped once unless the caller holds it");

	if (!released.valid) {
		return;
	}

	__CPROVER_assert((msgq.used_msgs == released.after.used_msgs) &&
			 (msgq.read_ptr == released.after.read_ptr) &&
			 (msgq.write_ptr == released.after.write_ptr) &&
			 ring_equal(&ring, &released.after.ring),
			 "the queue is not written after the lock is dropped");

	msgq.used_msgs = released.state.used_msgs;
	msgq.read_ptr = released.state.read_ptr;
	msgq.write_ptr = released.state.write_ptr;
	ring = released.state.ring;
}

/* The first bytes hold the message and the rest of the object is as it was. */
static bool msg_is(const struct msg *m, const char *bytes, const struct msg *m_before)
{
	for (size_t i = 0; i < MAX_MSG_SIZE; i++) {
		if (m->bytes[i] != ((i < msgq.msg_size) ? bytes[i] : m_before->bytes[i])) {
			return false;
		}
	}

	return true;
}

static bool msg_unchanged(const struct msg *m, const struct msg *m_before)
{
	return msg_is(m, m_before->bytes, m_before);
}

/* Message at an index of the queue, oldest first. */
static const char *queued(uint32_t idx)
{
	return ring.bytes + (msg_slot(&msgq, idx) * msgq.msg_size);
}

/* Message at an index of the queue before the call. */
static const char *queued_before(uint32_t idx)
{
	return before.ring.bytes + (msg_slot(&before.msgq, idx) * before.msgq.msg_size);
}

/*
 * Loops over messages and their bytes run to the constant maximum and skip the
 * rest, which keeps the proofs fast.
 */
static bool bytes_equal(const char *a, const char *b)
{
	for (size_t i = 0; i < MAX_MSG_SIZE; i++) {
		if ((i < msgq.msg_size) && (a[i] != b[i])) {
			return false;
		}
	}

	return true;
}

/* The queue holds count messages of the queue before the call, starting at index from. */
static bool queued_are_before(uint32_t idx, uint32_t from, uint32_t count)
{
	for (uint32_t i = 0; i < MAX_MSGS; i++) {
		if ((i < count) && !bytes_equal(queued(idx + i), queued_before(from + i))) {
			return false;
		}
	}

	return true;
}

/* No byte of the buffer changed except in the given slot. */
static bool buffer_unchanged_except(size_t slot)
{
	for (size_t i = 0; i < BUFFER_SIZE; i++) {
		if ((offset_slot(&msgq, i) != slot) && (ring.bytes[i] != before.ring.bytes[i])) {
			return false;
		}
	}

	return true;
}

static bool queue_unchanged(void)
{
	return (msgq.used_msgs == before.msgq.used_msgs) &&
	       (msgq.read_ptr == before.msgq.read_ptr) &&
	       (msgq.write_ptr == before.msgq.write_ptr) && buffer_unchanged_except(NO_SLOT);
}

/* The messages of the waiters from the given one on are as they were. */
static bool waiter_msgs_unchanged(size_t from)
{
	for (size_t i = from; i < CBMC_MAX_WAITERS; i++) {
		if (!msg_unchanged(waiter_msg[i], &before.waiter_msg[i])) {
			return false;
		}
	}

	return true;
}

/* Nothing was asked of the scheduler. */
static bool scheduler_idle(size_t n)
{
	return (cbmc_km.pends == 0U) && (cbmc_km.readied == 0U) && (cbmc_km.reschedules == 0U) &&
	       (cbmc_km.polls == 0U) && cbmc_waitq_is(&msgq.wait_q, waiters, n) &&
	       waiter_msgs_unchanged(0);
}

/* Exactly the first waiter was woken with a return value of zero. */
static bool first_waiter_woken(size_t n)
{
	return (cbmc_km.pends == 0U) && (cbmc_km.readied == 1U) &&
	       (cbmc_km.ready[0] == waiters[0]) && cbmc_thread_woken_with(waiters[0], 0) &&
	       cbmc_waitq_is(&msgq.wait_q, &waiters[1], n - 1U) && (cbmc_km.reschedules == 1U) &&
	       (cbmc_km.polls == 0U);
}

/* The current thread pended on the queue offering or asking for the message. */
static bool pended_with(k_timeout_t timeout, int ret, size_t n)
{
	return (cbmc_km.pends == 1U) && (cbmc_km.pend_wait_q == &msgq.wait_q) &&
	       K_TIMEOUT_EQ(cbmc_km.pend_timeout, timeout) && (ret == cbmc_km.pend_ret) &&
	       (pended_swap_data == msg.bytes) && (cbmc_km.readied == 0U) &&
	       (cbmc_km.reschedules == 0U) && (cbmc_km.polls == 0U) &&
	       cbmc_waitq_is(&msgq.wait_q, waiters, n) && waiter_msgs_unchanged(0);
}

/*
 * k_msgq_init() produces an empty queue over the given buffer.
 */
void proof_k_msgq_init(void)
{
	size_t msg_size = nondet_size();
	uint32_t max_msgs = nondet_uint();

	/* API precondition: neither is zero and the buffer holds max_msgs messages. */
	__CPROVER_assume((msg_size >= 1U) && (msg_size <= MAX_MSG_SIZE));
	__CPROVER_assume((max_msgs >= 1U) && (max_msgs <= MAX_MSGS));

	cbmc_kernel_model_init(NULL);
	__CPROVER_havoc_object(&msgq);

	k_msgq_init(&msgq, ring.bytes, msg_size, max_msgs);

	before.msgq.msg_size = msg_size;
	before.msgq.max_msgs = max_msgs;
	__CPROVER_assert(msgq_valid(), "the queue is valid");
	__CPROVER_assert(msgq.used_msgs == 0U, "the queue is empty");
	__CPROVER_assert(msgq.flags == 0U, "the buffer is not owned by the queue");
	__CPROVER_assert(cbmc_waitq_is(&msgq.wait_q, waiters, 0), "no thread waits");
#ifdef CONFIG_POLL
	__CPROVER_assert(sys_dlist_is_empty(&msgq.poll_events), "no poll event is registered");
#endif
}

/*
 * k_msgq_alloc_init() rejects a zero or overflowing buffer size, reports a
 * failed allocation, and otherwise produces an empty queue over a buffer of
 * the thread's resource pool, which the queue owns.
 */
void proof_k_msgq_alloc_init(void)
{
	size_t msg_size = nondet_size();
	uint32_t max_msgs = nondet_uint();
	size_t total;
	bool fits = !size_mul_overflow(msg_size, max_msgs, &total);
	struct k_msgq unchanged;
	int ret;

	/*
	 * A product of two arbitrary sizes is out of reach of the solver. Cover message
	 * sizes that are a power of two with any capacity, which includes every overflow
	 * of the buffer size, and small values of both.
	 */
	__CPROVER_assume(IS_POWER_OF_TWO(msg_size) ||
			 ((msg_size <= MAX_ALLOC_ARG) && (max_msgs <= MAX_ALLOC_ARG)));

	cbmc_kernel_model_init(NULL);
	__CPROVER_havoc_object(&msgq);
	unchanged = msgq;

	ret = k_msgq_alloc_init(&msgq, msg_size, max_msgs);

	if (!fits || (total == 0U)) {
		__CPROVER_assert(ret == -EINVAL, "an invalid buffer size is rejected");
		__CPROVER_assert(cbmc_km.mallocs == 0U, "nothing is allocated");
	} else {
		__CPROVER_assert((cbmc_km.mallocs == 1U) && (cbmc_km.malloc_size == total),
				 "a buffer for max_msgs messages is requested once");
		__CPROVER_assert(ret == ((cbmc_km.malloc_ret != NULL) ? 0 : -ENOMEM),
				 "the result of the allocation is reported");
	}

	if (ret != 0) {
		__CPROVER_assert((msgq.msg_size == unchanged.msg_size) &&
				 (msgq.max_msgs == unchanged.max_msgs) &&
				 (msgq.buffer_start == unchanged.buffer_start) &&
				 (msgq.buffer_end == unchanged.buffer_end) &&
				 (msgq.read_ptr == unchanged.read_ptr) &&
				 (msgq.write_ptr == unchanged.write_ptr) &&
				 (msgq.used_msgs == unchanged.used_msgs) &&
				 (msgq.flags == unchanged.flags),
				 "a failed call leaves the queue unchanged");
	} else {
		char *buffer = cbmc_km.malloc_ret;

		__CPROVER_assert((msgq.msg_size == msg_size) && (msgq.max_msgs == max_msgs),
				 "the message size and capacity are set");
		__CPROVER_assert((msgq.buffer_start == buffer) &&
				 (msgq.buffer_end == (buffer + total)) &&
				 (msgq.read_ptr == buffer) && (msgq.write_ptr == buffer),
				 "the queue uses the allocated buffer");
		__CPROVER_assert(msgq.used_msgs == 0U, "the queue is empty");
		__CPROVER_assert(msgq.flags == K_MSGQ_FLAG_ALLOC, "the queue owns the buffer");
		__CPROVER_assert(cbmc_waitq_is(&msgq.wait_q, waiters, 0), "no thread waits");
	}

	__CPROVER_assert(cbmc_km.frees == 0U, "nothing is freed");
}

/*
 * k_msgq_cleanup() fails with -EBUSY while a thread waits, and otherwise
 * frees the buffer once if the queue owns it.
 */
void proof_k_msgq_cleanup(void)
{
	size_t n = msgq_setup();
	bool irq_locked = cbmc_km.irq_locked;
	int ret;

	ret = k_msgq_cleanup(&msgq);

	msgq_result(irq_locked);

	__CPROVER_assert(msgq_valid() && queue_unchanged(), "the queue contents are unchanged");
	__CPROVER_assert(scheduler_idle(n), "the scheduler is not involved");

	if (n > 0U) {
		__CPROVER_assert(ret == -EBUSY, "a queue with waiters is not cleaned up");
		__CPROVER_assert(cbmc_km.frees == 0U, "nothing is freed");
		__CPROVER_assert(msgq.flags == before.msgq.flags, "the flags are unchanged");
	} else if ((before.msgq.flags & K_MSGQ_FLAG_ALLOC) != 0U) {
		__CPROVER_assert(ret == 0, "the cleanup succeeds");
		__CPROVER_assert((cbmc_km.frees == 1U) && (cbmc_km.freed == ring.bytes),
				 "the owned buffer is freed once");
		__CPROVER_assert(msgq.flags == (before.msgq.flags & ~K_MSGQ_FLAG_ALLOC),
				 "the queue no longer owns the buffer");
	} else {
		__CPROVER_assert(ret == 0, "the cleanup succeeds");
		__CPROVER_assert(cbmc_km.frees == 0U, "a buffer the queue does not own is kept");
		__CPROVER_assert(msgq.flags == before.msgq.flags, "the flags are unchanged");
	}
}

/*
 * Common to k_msgq_put() and k_msgq_put_front(). With room in the queue, the
 * message goes to the first waiting receiver if there is one and otherwise
 * into the queue, behind or ahead of the messages it holds. With a full queue
 * the call fails with -ENOMSG if the timeout is K_NO_WAIT and otherwise pends
 * the caller with the given timeout and returns the result of the wait.
 */
static void check_put(bool front)
{
	size_t n = msgq_setup();
	bool irq_locked = cbmc_km.irq_locked;
	k_timeout_t timeout = {.ticks = front ? 0 : nondet_ticks()};
	uint32_t used = before.msgq.used_msgs;
	int ret;

	/* API precondition: only K_NO_WAIT is allowed in an ISR. */
	__CPROVER_assume(!arch_is_in_isr() || K_TIMEOUT_EQ(timeout, K_NO_WAIT));

	if (front) {
		ret = k_msgq_put_front(&msgq, msg.bytes);
	} else {
		ret = k_msgq_put(&msgq, msg.bytes, timeout);
	}

	msgq_result(irq_locked);

	__CPROVER_assert(msgq_valid(), "the queue is valid");
	__CPROVER_assert(msg_unchanged(&msg, &before.msg), "the message is not modified");
	__CPROVER_assert(msgq.flags == before.msgq.flags, "the flags are unchanged");

	if ((used < before.msgq.max_msgs) && (n > 0U)) {
		__CPROVER_assert(ret == 0, "the message is accepted");
		__CPROVER_assert(msg_is(waiter_msg[0], msg.bytes, &before.waiter_msg[0]),
				 "the first waiting receiver gets the message");
		__CPROVER_assert(first_waiter_woken(n), "exactly the first receiver is woken");
		__CPROVER_assert(waiter_msgs_unchanged(1), "the other receivers get nothing");
		__CPROVER_assert(queue_unchanged(), "the queue stays empty");
	} else if (used < before.msgq.max_msgs) {
		size_t slot = msg_slot(&msgq, front ? 0U : used);

		__CPROVER_assert(ret == 0, "the message is accepted");
		__CPROVER_assert(msgq.used_msgs == (used + 1U), "the queue holds one more message");
		__CPROVER_assert(bytes_equal(queued(front ? 0U : used), msg.bytes),
				 "the message is at the requested end of the queue");
		__CPROVER_assert(queued_are_before(front ? 1U : 0U, 0U, used),
				 "the queued messages keep their order");
		__CPROVER_assert(buffer_unchanged_except(slot), "only one slot is written");
		__CPROVER_assert((cbmc_km.pends == 0U) && (cbmc_km.readied == 0U) &&
				 cbmc_waitq_is(&msgq.wait_q, waiters, 0),
				 "no thread pends or is readied");
#ifdef CONFIG_POLL
		__CPROVER_assert((cbmc_km.polls == 1U) &&
				 (cbmc_km.poll_state == K_POLL_STATE_MSGQ_DATA_AVAILABLE),
				 "data is signaled as available to pollers");
		__CPROVER_assert(cbmc_km.reschedules == (cbmc_km.poll_ret ? 1U : 0U),
				 "the scheduler is invoked if a poller was woken");
#else
		__CPROVER_assert(cbmc_km.reschedules == 0U, "the scheduler is not invoked");
#endif
	} else if (K_TIMEOUT_EQ(timeout, K_NO_WAIT)) {
		__CPROVER_assert(ret == -ENOMSG, "a full queue is not waited for");
		__CPROVER_assert(queue_unchanged(), "the queue is unchanged");
		__CPROVER_assert(scheduler_idle(n), "the scheduler is not involved");
	} else {
		__CPROVER_assert(pended_with(timeout, ret, n),
				 "the caller pends with its message and the given timeout");
		__CPROVER_assert(queue_unchanged(), "the queue is unchanged");
	}
}

void proof_k_msgq_put(void)
{
	check_put(false);
}

void proof_k_msgq_put_front(void)
{
	check_put(true);
}

/*
 * k_msgq_get() removes the oldest message and copies it out; if a sender
 * waits, its message is appended and the sender is woken. With an empty queue
 * the call fails with -ENOMSG if the timeout is K_NO_WAIT and otherwise pends
 * the caller with the given timeout and returns the result of the wait.
 */
void proof_k_msgq_get(void)
{
	size_t n = msgq_setup();
	bool irq_locked = cbmc_km.irq_locked;
	k_timeout_t timeout = {.ticks = nondet_ticks()};
	uint32_t used = before.msgq.used_msgs;
	int ret;

	/* API precondition: only K_NO_WAIT is allowed in an ISR. */
	__CPROVER_assume(!arch_is_in_isr() || K_TIMEOUT_EQ(timeout, K_NO_WAIT));

	ret = k_msgq_get(&msgq, msg.bytes, timeout);

	msgq_result(irq_locked);

	__CPROVER_assert(msgq_valid(), "the queue is valid");
	__CPROVER_assert(msgq.flags == before.msgq.flags, "the flags are unchanged");

	if ((used > 0U) && (n > 0U)) {
		__CPROVER_assert(ret == 0, "a message is received");
		__CPROVER_assert(msg_is(&msg, queued_before(0), &before.msg),
				 "the oldest message is copied out");
		__CPROVER_assert(msgq.used_msgs == used, "the queue stays full");
		__CPROVER_assert(queued_are_before(0U, 1U, used - 1U),
				 "the remaining messages keep their order");
		__CPROVER_assert(bytes_equal(queued(used - 1U), before.waiter_msg[0].bytes),
				 "the message of the first waiting sender is the last of the queue");
		__CPROVER_assert(buffer_unchanged_except(msg_slot(&msgq, used - 1U)),
				 "only one slot is written");
		__CPROVER_assert(first_waiter_woken(n), "exactly the first sender is woken");
		__CPROVER_assert(waiter_msgs_unchanged(0), "the messages of the senders are kept");
	} else if (used > 0U) {
		__CPROVER_assert(ret == 0, "a message is received");
		__CPROVER_assert(msg_is(&msg, queued_before(0), &before.msg),
				 "the oldest message is copied out");
		__CPROVER_assert(msgq.used_msgs == (used - 1U), "the queue holds one message less");
		__CPROVER_assert(queued_are_before(0U, 1U, used - 1U),
				 "the remaining messages keep their order");
		__CPROVER_assert(buffer_unchanged_except(NO_SLOT), "the buffer is not written");
		__CPROVER_assert(scheduler_idle(0), "the scheduler is not involved");
	} else if (K_TIMEOUT_EQ(timeout, K_NO_WAIT)) {
		__CPROVER_assert(ret == -ENOMSG, "an empty queue is not waited for");
		__CPROVER_assert(msg_unchanged(&msg, &before.msg), "nothing is copied out");
		__CPROVER_assert(queue_unchanged(), "the queue is unchanged");
		__CPROVER_assert(scheduler_idle(n), "the scheduler is not involved");
	} else {
		__CPROVER_assert(pended_with(timeout, ret, n),
				 "the caller pends with its buffer and the given timeout");
		__CPROVER_assert(queue_unchanged(), "the queue is unchanged");
	}
}

/*
 * Common to k_msgq_peek() and k_msgq_peek_at(): the message at the index is
 * copied out if the queue holds that many, and the queue is unchanged.
 */
static void check_peek(bool at)
{
	size_t n = msgq_setup();
	bool irq_locked = cbmc_km.irq_locked;
	uint32_t idx = at ? nondet_uint() : 0U;
	int ret;

	if (at) {
		ret = k_msgq_peek_at(&msgq, msg.bytes, idx);
	} else {
		ret = k_msgq_peek(&msgq, msg.bytes);
	}

	msgq_result(irq_locked);

	__CPROVER_assert(msgq_valid() && queue_unchanged(), "the queue is unchanged");
	__CPROVER_assert(msgq.flags == before.msgq.flags, "the flags are unchanged");
	__CPROVER_assert(scheduler_idle(n), "the scheduler is not involved");

	if (idx < before.msgq.used_msgs) {
		__CPROVER_assert(ret == 0, "a message is read");
		__CPROVER_assert(msg_is(&msg, queued_before(idx), &before.msg),
				 "the message at the index is copied out");
	} else {
		__CPROVER_assert(ret == -ENOMSG, "there is no message at the index");
		__CPROVER_assert(msg_unchanged(&msg, &before.msg), "nothing is copied out");
	}
}

void proof_k_msgq_peek(void)
{
	check_peek(false);
}

void proof_k_msgq_peek_at(void)
{
	check_peek(true);
}

/*
 * k_msgq_purge() empties the queue and makes every waiter return -ENOMSG.
 */
void proof_k_msgq_purge(void)
{
	size_t n = msgq_setup();
	bool irq_locked = cbmc_km.irq_locked;

	k_msgq_purge(&msgq);

	msgq_result(irq_locked);

	__CPROVER_assert(msgq_valid(), "the queue is valid");
	__CPROVER_assert(msgq.used_msgs == 0U, "the queue is empty");
	__CPROVER_assert(buffer_unchanged_except(NO_SLOT), "the buffer is not written");
	__CPROVER_assert(msgq.flags == before.msgq.flags, "the flags are unchanged");
	__CPROVER_assert((cbmc_km.pends == 0U) && (cbmc_km.polls == 0U),
			 "the caller does not pend and no poll event is signaled");
	__CPROVER_assert(cbmc_waitq_is(&msgq.wait_q, waiters, 0), "no thread waits");
	__CPROVER_assert(cbmc_km.readied == n, "every waiter is readied");
	__CPROVER_assert(cbmc_km.reschedules == ((n > 0U) ? 1U : 0U),
			 "the scheduler is invoked if a thread was readied");
	__CPROVER_assert(waiter_msgs_unchanged(0), "no message is copied to or from a waiter");

	for (size_t i = 0; i < n; i++) {
		__CPROVER_assert(cbmc_km.ready[i] == waiters[i],
				 "the waiters are readied in queue order");
		__CPROVER_assert(cbmc_thread_woken_with(waiters[i], -ENOMSG),
				 "each waiter returns -ENOMSG");
	}
}

/*
 * k_msgq_get_attrs(), k_msgq_num_used_get() and k_msgq_num_free_get() report
 * the message size, the capacity and the fill level and have no other effect.
 */
void proof_k_msgq_get_attrs(void)
{
	size_t n = msgq_setup();
	bool irq_locked = cbmc_km.irq_locked;
	struct k_msgq_attrs attrs;

	k_msgq_get_attrs(&msgq, &attrs);

	__CPROVER_assert((attrs.msg_size == before.msgq.msg_size) &&
			 (attrs.max_msgs == before.msgq.max_msgs) &&
			 (attrs.used_msgs == before.msgq.used_msgs),
			 "the attributes are reported");
	__CPROVER_assert(k_msgq_num_used_get(&msgq) == before.msgq.used_msgs,
			 "the number of queued messages is reported");
	__CPROVER_assert(k_msgq_num_free_get(&msgq) ==
			 (before.msgq.max_msgs - before.msgq.used_msgs),
			 "the number of free slots is reported");

	__CPROVER_assert(msgq_valid() && queue_unchanged(), "the queue is unchanged");
	__CPROVER_assert(scheduler_idle(n), "the scheduler is not involved");
	__CPROVER_assert((cbmc_km.irq_locked == irq_locked) && (cbmc_km.releases == 0U),
			 "the lock is not used");
}

/*
 * From initialization on, any sequence of non-blocking operations by a single
 * context keeps the queue equal to a list of messages: k_msgq_put() appends,
 * k_msgq_put_front() prepends, k_msgq_get() removes the first and
 * k_msgq_purge() removes all.
 */
void proof_k_msgq_sequence(void)
{
	size_t msg_size = nondet_size();
	uint32_t max_msgs = nondet_uint();
	struct msg list[MAX_MSGS];
	uint32_t count = 0;

	__CPROVER_assume((msg_size >= 1U) && (msg_size <= MAX_MSG_SIZE));
	__CPROVER_assume((max_msgs >= 1U) && (max_msgs <= MAX_MSGS));

	cbmc_kernel_model_init(NULL);
	__CPROVER_havoc_object(&current);
	_kernel.cpus[0].current = &current;
	__CPROVER_havoc_object(&msgq);
	k_msgq_init(&msgq, ring.bytes, msg_size, max_msgs);

	for (size_t step = 0; step < SEQUENCE_STEPS; step++) {
		unsigned int op = nondet_uint() % 4U;
		int expected = 0;
		int ret = 0;

		__CPROVER_havoc_object(&msg);

		if (op == 0U) {
			ret = k_msgq_put(&msgq, msg.bytes, K_NO_WAIT);
			if (count < max_msgs) {
				list[count] = msg;
				count++;
			} else {
				expected = -ENOMSG;
			}
		} else if (op == 1U) {
			ret = k_msgq_put_front(&msgq, msg.bytes);
			if (count < max_msgs) {
				for (uint32_t i = count; i > 0U; i--) {
					list[i] = list[i - 1U];
				}
				list[0] = msg;
				count++;
			} else {
				expected = -ENOMSG;
			}
		} else if (op == 2U) {
			ret = k_msgq_get(&msgq, msg.bytes, K_NO_WAIT);
			if (count > 0U) {
				__CPROVER_assert(bytes_equal(msg.bytes, list[0].bytes),
						 "the first message of the list is received");
				for (uint32_t i = 1; i < count; i++) {
					list[i - 1U] = list[i];
				}
				count--;
			} else {
				expected = -ENOMSG;
			}
		} else {
			k_msgq_purge(&msgq);
			count = 0;
		}

		__CPROVER_assert(ret == expected, "the operation succeeds unless full or empty");
		__CPROVER_assert(k_msgq_num_used_get(&msgq) == count,
				 "the queue holds as many messages as the list");

		for (uint32_t i = 0; i < count; i++) {
			struct msg peeked;

			__CPROVER_assert(k_msgq_peek_at(&msgq, peeked.bytes, i) == 0,
					 "every message of the list can be read");
			__CPROVER_assert(bytes_equal(peeked.bytes, list[i].bytes),
					 "the queue holds the messages of the list in order");
		}
	}

	__CPROVER_assert((cbmc_km.pends == 0U) && (cbmc_km.readied == 0U),
			 "no thread pends or is readied");
}

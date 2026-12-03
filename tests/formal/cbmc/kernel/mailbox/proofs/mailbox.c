/*
 * Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief CBMC proofs for the kernel mailbox, kernel/mailbox.c.
 *
 * Each proof_*() function starts from an arbitrary mailbox with arbitrary
 * senders and receivers waiting on it, calls one API function with arbitrary
 * arguments and asserts which waiter the message is matched with, what the
 * two message descriptors hold afterwards, the bytes copied, which threads are
 * woken and the return value.
 *
 * A message is matched with the first waiter whose descriptor accepts it: the
 * sender names the receiver or any thread, and the receiver names the sender
 * or any thread.
 *
 * Synchronous sends of messages of up to MAX_DATA bytes are covered. The
 * proofs are built without asynchronous messages.
 */

#include <errno.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/dlist.h>
#include <zephyr/sys/minmax.h>
#include <ksched.h>
#include <wait_q.h>

#include "cbmc_kernel_model.h"

BUILD_ASSERT(CONFIG_NUM_MBOX_ASYNC_MSGS == 0, "asynchronous messages are not covered");

#define MAX_DATA 3U

struct bytes {
	uint8_t b[MAX_DATA];
};

static struct k_mbox mbox;
static struct k_thread current;

/* A thread that is neither the caller nor a waiter, and a sender that waits for its data. */
static struct k_thread stranger;
static struct k_thread peer;

/*
 * The waiting senders and receivers with their message descriptors, and the
 * data of the senders. Separate objects, as the threads are: the mailbox
 * reaches them through pointers.
 */
CBMC_WAITERS_DEFINE(senders);
CBMC_WAITERS_DEFINE(receivers);
static struct k_mbox_msg sender_msg_0;
static struct k_mbox_msg sender_msg_1;
static struct k_mbox_msg sender_msg_2;
static struct k_mbox_msg *const sender_msg[] = {&sender_msg_0, &sender_msg_1, &sender_msg_2};
static struct k_mbox_msg receiver_msg_0;
static struct k_mbox_msg receiver_msg_1;
static struct k_mbox_msg receiver_msg_2;
static struct k_mbox_msg *const receiver_msg[] = {&receiver_msg_0, &receiver_msg_1,
						  &receiver_msg_2};
static struct bytes sender_data_0;
static struct bytes sender_data_1;
static struct bytes sender_data_2;
static struct bytes *const sender_data[] = {&sender_data_0, &sender_data_1, &sender_data_2};

BUILD_ASSERT(ARRAY_SIZE(sender_msg) == CBMC_MAX_WAITERS);
BUILD_ASSERT(ARRAY_SIZE(receiver_msg) == CBMC_MAX_WAITERS);
BUILD_ASSERT(ARRAY_SIZE(sender_data) == CBMC_MAX_WAITERS);

/* Message descriptor, data and buffer of the caller, and the descriptor of the peer. */
static struct k_mbox_msg msg;
static struct bytes data;
static struct bytes buffer;
static struct k_mbox_msg peer_msg;

/* Mailbox before the call. */
static struct {
	size_t n_senders;
	size_t n_receivers;
	struct k_mbox_msg sender_msg[CBMC_MAX_WAITERS];
	struct k_mbox_msg receiver_msg[CBMC_MAX_WAITERS];
	struct k_mbox_msg msg;
	struct bytes buffer;
} before;

/* Descriptor of the caller when it pended, and as a sender left it. */
static struct {
	void *swap_data;
	struct k_mbox_msg msg;
} pended;

/* The call under proof receives a message. */
static bool receiving;

static bool msg_equal(const struct k_mbox_msg *a, const struct k_mbox_msg *b)
{
	return (a->size == b->size) && (a->info == b->info) && (a->tx_data == b->tx_data) &&
	       (a->rx_source_thread == b->rx_source_thread) &&
	       (a->tx_target_thread == b->tx_target_thread) &&
	       (a->_syncing_thread == b->_syncing_thread);
}

/* A sender's descriptor and a receiver's descriptor accept each other. */
static bool matches(const struct k_mbox_msg *tx, const struct k_mbox_msg *rx)
{
	return ((tx->tx_target_thread == K_ANY) ||
		(tx->tx_target_thread == rx->tx_target_thread)) &&
	       ((rx->rx_source_thread == K_ANY) ||
		(rx->rx_source_thread == tx->rx_source_thread));
}

/*
 * The descriptors of a sender and a receiver after a match: each names the
 * other thread, the information words are exchanged and the receiver gets the
 * data, the smaller of the two sizes and the thread to wake once the data is
 * taken.
 */
static bool matched(const struct k_mbox_msg *tx, const struct k_mbox_msg *tx_before,
		    const struct k_mbox_msg *rx, const struct k_mbox_msg *rx_before)
{
	return (tx->tx_target_thread == rx_before->tx_target_thread) &&
	       (tx->rx_source_thread == tx_before->rx_source_thread) &&
	       (tx->info == rx_before->info) && (tx->size == tx_before->size) &&
	       (tx->tx_data == tx_before->tx_data) &&
	       (tx->_syncing_thread == tx_before->_syncing_thread) &&
	       (rx->rx_source_thread == tx_before->rx_source_thread) &&
	       (rx->tx_target_thread == rx_before->tx_target_thread) &&
	       (rx->info == tx_before->info) &&
	       (rx->size == min(rx_before->size, tx_before->size)) &&
	       (rx->tx_data == tx_before->tx_data) &&
	       (rx->_syncing_thread == tx_before->_syncing_thread);
}

/* The caller waits to receive: a sender matches its descriptor and gives it a message. */
static void caller_pended(void)
{
	pended.swap_data = current.base.swap_data;

	if (!receiving) {
		return;
	}

	msg.size = nondet_size();
	__CPROVER_assume(msg.size <= before.msg.size);
	msg.info = nondet_uint();
	msg.tx_data = nondet_bool() ? data.b : NULL;
	msg.rx_source_thread = &peer;
	msg._syncing_thread = &peer;
	peer.base.swap_data = &peer_msg;
	pended.msg = msg;
}

/* A thread other than the waiters: any thread, the caller or a stranger. */
static k_tid_t other_thread(void)
{
	return nondet_bool() ? K_ANY : (nondet_bool() ? &current : &stranger);
}

/* Set up an arbitrary mailbox, and arbitrary data and buffer for the caller. */
static void mbox_setup(void)
{
	size_t n_senders = nondet_size();
	size_t n_receivers = nondet_size();

	cbmc_kernel_model_init(NULL);
	cbmc_km.on_pend = caller_pended;

	__CPROVER_havoc_object(&current);
	_kernel.cpus[0].current = &current;
	__CPROVER_havoc_object(&peer);
	peer.base.thread_state |= _THREAD_PENDING;
	peer.base.pended_on = NULL;
	__CPROVER_havoc_object(&peer_msg);
	pended.swap_data = NULL;
	receiving = false;

	__CPROVER_assume((n_senders <= CBMC_MAX_WAITERS) && (n_receivers <= CBMC_MAX_WAITERS));

	__CPROVER_havoc_object(&mbox);
	z_waitq_init(&mbox.tx_msg_queue);
	z_waitq_init(&mbox.rx_msg_queue);
	cbmc_waitq_fill(&mbox.tx_msg_queue, senders, n_senders);
	cbmc_waitq_fill(&mbox.rx_msg_queue, receivers, n_receivers);

	for (size_t i = 0; i < CBMC_MAX_WAITERS; i++) {
		__CPROVER_havoc_object(sender_msg[i]);
		__CPROVER_havoc_object(receiver_msg[i]);
		__CPROVER_havoc_object(sender_data[i]);

		/* A waiting sender names itself as the source, a waiting receiver as the target. */
		__CPROVER_assume(sender_msg[i]->size <= MAX_DATA);
		sender_msg[i]->tx_data = nondet_bool() ? sender_data[i]->b : NULL;
		sender_msg[i]->rx_source_thread = senders[i];
		sender_msg[i]->_syncing_thread = senders[i];
		sender_msg[i]->tx_target_thread = other_thread();
		senders[i]->base.swap_data = sender_msg[i];

		__CPROVER_assume(receiver_msg[i]->size <= MAX_DATA);
		receiver_msg[i]->tx_target_thread = receivers[i];
		receiver_msg[i]->rx_source_thread = other_thread();
		receivers[i]->base.swap_data = receiver_msg[i];

		before.sender_msg[i] = *sender_msg[i];
		before.receiver_msg[i] = *receiver_msg[i];
	}

	__CPROVER_havoc_object(&msg);
	__CPROVER_havoc_object(&data);
	__CPROVER_havoc_object(&buffer);
	__CPROVER_assume(msg.size <= MAX_DATA);

	before.n_senders = n_senders;
	before.n_receivers = n_receivers;
	before.buffer = buffer;
}

/* The waiters of a queue are those before the call without the given one, in order. */
static bool queue_without(const _wait_q_t *wait_q, struct k_thread *const threads[], size_t n,
			  size_t skip)
{
	struct k_thread *expected[CBMC_MAX_WAITERS];
	size_t count = 0U;

	for (size_t i = 0; i < CBMC_MAX_WAITERS; i++) {
		if ((i < n) && (i != skip)) {
			expected[count] = threads[i];
			count++;
		}
	}

	return cbmc_waitq_is(wait_q, expected, count);
}

/* The descriptors of the waiters are those before the call, except the given ones. */
static bool waiters_unchanged(size_t sender, size_t receiver)
{
	for (size_t i = 0; i < CBMC_MAX_WAITERS; i++) {
		if ((i != sender) && !msg_equal(sender_msg[i], &before.sender_msg[i])) {
			return false;
		}
		if ((i != receiver) && !msg_equal(receiver_msg[i], &before.receiver_msg[i])) {
			return false;
		}
	}

	return true;
}

/* The buffer holds the first bytes of the data and is otherwise as before the call. */
static bool buffer_holds(const uint8_t *bytes, size_t size)
{
	for (size_t i = 0; i < MAX_DATA; i++) {
		if (buffer.b[i] != ((i < size) ? bytes[i] : before.buffer.b[i])) {
			return false;
		}
	}

	return true;
}

/*
 * A message that was received: with a buffer its data is copied and the sender
 * is told how much was taken and woken. Without a buffer the sender is woken
 * only if there is no data, and waits for the data to be taken otherwise.
 */
static void check_data(const struct k_mbox_msg *received, struct k_thread *sender,
		       struct k_mbox_msg *sender_descriptor, bool with_buffer, bool discard,
		       unsigned int readied_before)
{
	bool copied = with_buffer && !discard && (received->tx_data != NULL);
	bool disposed = with_buffer || (received->size == 0U);
	size_t size = (with_buffer && discard) ? 0U : received->size;

	__CPROVER_assert(buffer_holds(copied ? received->tx_data : before.buffer.b,
				      copied ? received->size : 0U),
			 "the data of the message is copied to the buffer, and nothing else");
	__CPROVER_assert(msg.size == size, "the size is that of the data taken");

	if (disposed && (sender != NULL)) {
		__CPROVER_assert(msg._syncing_thread == NULL, "the message is disposed of");
		__CPROVER_assert(sender_descriptor->size == size,
				 "the sender is told how much data was taken");
		__CPROVER_assert((cbmc_km.readied == (readied_before + 1U)) &&
				 (cbmc_km.ready[readied_before] == sender) &&
				 ((sender->base.thread_state & _THREAD_PENDING) == 0U) &&
				 (sender->callee_saved.retval == 0U),
				 "the sender is woken once its data is taken");
		__CPROVER_assert(cbmc_km.reschedules == 1U, "the scheduler is invoked");
	} else {
		__CPROVER_assert(msg._syncing_thread == sender,
				 "a message whose data is still to be taken keeps its sender");
		__CPROVER_assert((cbmc_km.readied == readied_before) && (cbmc_km.reschedules == 0U),
				 "no thread is woken and the scheduler is not invoked");
	}
}

/*
 * k_mbox_init() produces a mailbox with no waiting senders or receivers.
 */
void proof_k_mbox_init(void)
{
	cbmc_kernel_model_init(NULL);
	__CPROVER_havoc_object(&mbox);

	k_mbox_init(&mbox);

	__CPROVER_assert(cbmc_waitq_is(&mbox.tx_msg_queue, senders, 0) &&
			 cbmc_waitq_is(&mbox.rx_msg_queue, receivers, 0),
			 "no thread waits");
}

/*
 * k_mbox_put() gives the message to the first waiting receiver that matches,
 * wakes it and makes the caller wait until the receiver has taken the data.
 * Without a match it returns -ENOMSG if the timeout is K_NO_WAIT, and
 * otherwise waits on the mailbox for a receiver.
 */
void proof_k_mbox_put(void)
{
	k_timeout_t timeout = {.ticks = nondet_ticks()};
	size_t match = CBMC_MAX_WAITERS;
	bool irq_locked;
	int ret;

	mbox_setup();
	irq_locked = cbmc_km.irq_locked;

	msg.tx_data = nondet_bool() ? data.b : NULL;
	msg.tx_target_thread = nondet_bool() ? K_ANY
					     : (nondet_bool() ? receivers[0] : receivers[1]);
	before.msg = msg;
	before.msg.rx_source_thread = &current;
	before.msg._syncing_thread = &current;

	/* API precondition: a thread sends, not an ISR. */
	__CPROVER_assume(!arch_is_in_isr());

	ret = k_mbox_put(&mbox, &msg, timeout);

	for (size_t i = CBMC_MAX_WAITERS; i > 0U; i--) {
		if (((i - 1U) < before.n_receivers) &&
		    matches(&before.msg, &before.receiver_msg[i - 1U])) {
			match = i - 1U;
		}
	}

	__CPROVER_assert(pended.swap_data == ((cbmc_km.pends != 0U) ? &msg : NULL),
			 "a caller that waits leaves its message in its swap data");
	__CPROVER_assert(cbmc_waitq_is(&mbox.tx_msg_queue, senders, before.n_senders) &&
			 waiters_unchanged(CBMC_MAX_WAITERS, match),
			 "the waiting senders and the other receivers are unchanged");
	__CPROVER_assert(queue_without(&mbox.rx_msg_queue, receivers, before.n_receivers, match),
			 "only the matching receiver stops waiting");
	__CPROVER_assert(cbmc_km.reschedules == 0U, "the scheduler is not invoked");
	__CPROVER_assert((cbmc_km.irq_locked == irq_locked) &&
			 (cbmc_km.releases == (irq_locked ? 0U : 1U)),
			 "the lock is dropped once unless the caller holds it");

	if (match < CBMC_MAX_WAITERS) {
		__CPROVER_assert(matched(&msg, &before.msg, receiver_msg[match],
					 &before.receiver_msg[match]),
				 "the first matching receiver is given the message");
		__CPROVER_assert((cbmc_km.readied == 1U) &&
				 (cbmc_km.ready[0] == receivers[match]) &&
				 cbmc_thread_woken_with(receivers[match], 0),
				 "the receiver is woken");
		__CPROVER_assert((cbmc_km.pends == 1U) && (cbmc_km.pend_wait_q == NULL) &&
				 K_TIMEOUT_EQ(cbmc_km.pend_timeout, K_FOREVER),
				 "the caller waits for the receiver to take the data");
		__CPROVER_assert(ret == cbmc_km.pend_ret, "the result of the wait is returned");
		return;
	}

	__CPROVER_assert(msg_equal(&msg, &before.msg) && (cbmc_km.readied == 0U),
			 "a message without a matching receiver is unchanged and wakes no thread");

	if (K_TIMEOUT_EQ(timeout, K_NO_WAIT)) {
		__CPROVER_assert(ret == -ENOMSG, "a receiver that is not there is not waited for");
		__CPROVER_assert(cbmc_km.pends == 0U, "the caller does not pend");
	} else {
		__CPROVER_assert((cbmc_km.pends == 1U) &&
				 (cbmc_km.pend_wait_q == &mbox.tx_msg_queue) &&
				 K_TIMEOUT_EQ(cbmc_km.pend_timeout, timeout),
				 "the caller waits on the mailbox for a receiver");
		__CPROVER_assert(ret == cbmc_km.pend_ret, "the result of the wait is returned");
	}
}

/*
 * k_mbox_get() takes the message of the first waiting sender that matches.
 * Without a match it returns -ENOMSG if the timeout is K_NO_WAIT, and
 * otherwise waits on the mailbox for a sender. A message it gets has its data
 * copied to the buffer, if one is given.
 */
void proof_k_mbox_get(void)
{
	k_timeout_t timeout = {.ticks = nondet_ticks()};
	bool with_buffer = nondet_bool();
	size_t match = CBMC_MAX_WAITERS;
	bool irq_locked;
	int ret;

	mbox_setup();
	irq_locked = cbmc_km.irq_locked;

	receiving = true;
	msg.rx_source_thread = nondet_bool() ? K_ANY : (nondet_bool() ? senders[0] : senders[1]);
	before.msg = msg;
	before.msg.tx_target_thread = &current;

	/* API precondition: a thread receives, not an ISR. */
	__CPROVER_assume(!arch_is_in_isr());

	ret = k_mbox_get(&mbox, &msg, with_buffer ? buffer.b : NULL, timeout);

	for (size_t i = CBMC_MAX_WAITERS; i > 0U; i--) {
		if (((i - 1U) < before.n_senders) &&
		    matches(&before.sender_msg[i - 1U], &before.msg)) {
			match = i - 1U;
		}
	}

	__CPROVER_assert(cbmc_waitq_is(&mbox.rx_msg_queue, receivers, before.n_receivers) &&
			 waiters_unchanged(match, CBMC_MAX_WAITERS),
			 "the waiting receivers and the other senders are unchanged");
	__CPROVER_assert(queue_without(&mbox.tx_msg_queue, senders, before.n_senders, match),
			 "only the matching sender stops waiting on the mailbox");
	__CPROVER_assert(cbmc_km.irq_locked == irq_locked, "the interrupt lock state is restored");

	if (match < CBMC_MAX_WAITERS) {
		struct k_mbox_msg received = before.msg;

		received.rx_source_thread = senders[match];
		received.info = before.sender_msg[match].info;
		received.size = min(before.msg.size, before.sender_msg[match].size);
		received.tx_data = before.sender_msg[match].tx_data;

		__CPROVER_assert(ret == 0, "a message is received");
		__CPROVER_assert(cbmc_km.pends == 0U, "the caller does not pend");
		__CPROVER_assert((msg.rx_source_thread == senders[match]) &&
				 (msg.tx_target_thread == &current) &&
				 (msg.info == received.info) && (msg.tx_data == received.tx_data),
				 "the caller is given the message of the first matching sender");
		__CPROVER_assert((sender_msg[match]->tx_target_thread == &current) &&
				 (sender_msg[match]->info == before.msg.info),
				 "the sender is told who received the message");
		check_data(&received, senders[match], sender_msg[match], with_buffer, false, 0U);
		return;
	}

	if (K_TIMEOUT_EQ(timeout, K_NO_WAIT)) {
		__CPROVER_assert(ret == -ENOMSG, "a sender that is not there is not waited for");
		__CPROVER_assert((cbmc_km.pends == 0U) && msg_equal(&msg, &before.msg) &&
				 buffer_holds(before.buffer.b, 0U) && (cbmc_km.readied == 0U),
				 "nothing is received and the caller does not pend");
		return;
	}

	__CPROVER_assert((cbmc_km.pends == 1U) && (cbmc_km.pend_wait_q == &mbox.rx_msg_queue) &&
			 K_TIMEOUT_EQ(cbmc_km.pend_timeout, timeout) && (pended.swap_data == &msg),
			 "the caller waits on the mailbox with its message descriptor");
	__CPROVER_assert(ret == cbmc_km.pend_ret, "the result of the wait is returned");

	if (ret == 0) {
		check_data(&pended.msg, &peer, &peer_msg, with_buffer, false, 0U);
	} else {
		__CPROVER_assert(buffer_holds(before.buffer.b, 0U) && (cbmc_km.readied == 0U),
				 "a failed wait copies no data and wakes no thread");
	}
}

/*
 * k_mbox_data_get() copies the data of a message received without a buffer,
 * or discards it if no buffer is given, and wakes the sender.
 */
void proof_k_mbox_data_get(void)
{
	bool with_buffer = nondet_bool();
	bool has_sender = nondet_bool();
	struct k_mbox_msg received;

	mbox_setup();

	/* A message as k_mbox_get() leaves it when it is given no buffer. */
	msg.tx_data = nondet_bool() ? data.b : NULL;
	msg._syncing_thread = has_sender ? &peer : NULL;
	peer.base.swap_data = &peer_msg;
	received = msg;

	k_mbox_data_get(&msg, with_buffer ? buffer.b : NULL);

	__CPROVER_assert(cbmc_waitq_is(&mbox.tx_msg_queue, senders, before.n_senders) &&
			 cbmc_waitq_is(&mbox.rx_msg_queue, receivers, before.n_receivers) &&
			 waiters_unchanged(CBMC_MAX_WAITERS, CBMC_MAX_WAITERS),
			 "the mailbox is unchanged");
	__CPROVER_assert(cbmc_km.pends == 0U, "the caller does not pend");

	/* Without a buffer the data is discarded: the sender is told that none was taken. */
	received.size = with_buffer ? received.size : 0U;
	check_data(&received, has_sender ? &peer : NULL, &peer_msg, true, !with_buffer, 0U);
}

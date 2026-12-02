/*
 * Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief CBMC proofs for the kernel pipe, kernel/pipe.c.
 *
 * Each proof_*() function starts from an arbitrary pipe that satisfies the
 * pipe invariant, calls one API function with arbitrary arguments and asserts
 * the resulting pipe, the bytes copied, the return value and the scheduler
 * requests. The ring buffer functions the pipe inlines are part of the proofs.
 *
 * A read or a write is a sequence of passes over the pipe, with the caller
 * waiting between two passes. Other contexts run while it waits, so every pass
 * starts from an arbitrary pipe meeting the invariant and is checked on its
 * own. The first pass can leave any number of bytes transferred, so the pass
 * after one wait stands for the pass after any wait.
 *
 * Pipe invariant: the ring buffer indices are within twice the buffer size and
 * no more bytes are held than the buffer size, readers wait only while the
 * pipe is empty and writers only while it is full, no thread waits on a closed
 * or resetting pipe, every thread on a wait queue is counted as waiting and a
 * resetting pipe has a waiting thread left to end the reset.
 *
 * Buffers up to MAX_SIZE bytes, transfers up to MAX_LEN bytes and calls that
 * wait up to MAX_PENDS times are covered. The unwinding bounds of the proofs
 * follow from these numbers.
 */

#include <errno.h>
#include <limits.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/dlist.h>
#include <zephyr/sys/minmax.h>
#include <zephyr/sys/ring_buffer.h>
#include <zephyr/sys/util.h>
#include <ksched.h>
#include <wait_q.h>

#include "cbmc_kernel_model.h"

BUILD_ASSERT(!IS_ENABLED(CONFIG_KERNEL_COHERENCE), "readers are served from the writer's context");

#define MAX_SIZE  3U
#define MAX_LEN   3U
#define MAX_PENDS 1U

/* Threads counted as waiting that are on no wait queue: woken but yet to run. */
#define MAX_WOKEN 8U

/* Operations per run of the sequence proof. */
#define SEQUENCE_STEPS 3

/* Offsets and counts of the buffer fit eight bits, which keeps the proofs fast. */
BUILD_ASSERT((2U * MAX_SIZE) <= UINT8_MAX);

struct bytes {
	uint8_t b[MAX_LEN];
};

struct ring {
	uint8_t b[MAX_SIZE];
};

/*
 * Request a waiting reader leaves in its swap data, laid out as struct
 * pipe_buf_spec of kernel/pipe.c.
 */
struct reader_spec {
	uint8_t *data;
	size_t len;
	size_t used;
};

/* What a call may not write once it dropped the lock. */
struct pipe_vars {
	size_t waiting;
	uint8_t flags;
	ring_buf_idx_t read_idx;
	ring_buf_idx_t write_idx;
	struct ring ring;
};

static struct k_pipe pipe;
static struct ring ring;
static struct k_thread current;

/* Threads waiting for data and threads waiting for space. */
CBMC_WAITERS_DEFINE(reader);
CBMC_WAITERS_DEFINE(writer);

/*
 * Buffers and requests of the waiting readers. Separate objects, as the
 * threads are: the pipe reaches them through pointers.
 */
static struct bytes reader_data_0;
static struct bytes reader_data_1;
static struct bytes reader_data_2;
static struct bytes *const reader_data[] = {&reader_data_0, &reader_data_1, &reader_data_2};
static struct reader_spec reader_spec_0;
static struct reader_spec reader_spec_1;
static struct reader_spec reader_spec_2;
static struct reader_spec *const reader_spec[] = {&reader_spec_0, &reader_spec_1, &reader_spec_2};

BUILD_ASSERT(ARRAY_SIZE(reader_data) == CBMC_MAX_WAITERS);
BUILD_ASSERT(ARRAY_SIZE(reader_spec) == CBMC_MAX_WAITERS);

/* Buffer the caller reads into or writes from. */
static struct bytes caller;

/* Pipe at the start of the current pass. */
static struct {
	struct k_pipe pipe;
	struct ring ring;
	size_t readers;
	size_t writers;
	struct reader_spec reader_spec[CBMC_MAX_WAITERS];
	struct bytes reader_data[CBMC_MAX_WAITERS];
} pass;

/* Call under proof. */
static struct {
	bool read;
	size_t len;
	k_timeout_t timeout;
	/* Bytes transferred by the passes checked so far. */
	size_t done;
	/* Times the caller waited. */
	unsigned int pends;
	/* Contents the buffer of a reading caller must have. */
	struct bytes expected;
} op;

/* Pipe the call left behind when it dropped the lock for the last time. */
static struct {
	bool valid;
	struct pipe_vars state;
	struct pipe_vars after;
} released;

static void check_pass(bool pended);

static bool closed(const struct k_pipe *p)
{
	return (p->flags & PIPE_FLAG_OPEN) == 0U;
}

static bool resetting(const struct k_pipe *p)
{
	return (p->flags & PIPE_FLAG_RESET) != 0U;
}

/* Ring buffer index a number of bytes further. Indices run to twice the buffer size. */
static uint8_t idx_advance(const struct k_pipe *p, uint8_t idx, uint8_t n)
{
	uint8_t limit = 2U * (uint8_t)p->buf.size;
	uint8_t value = idx + n;

	return (value >= limit) ? (uint8_t)(value - limit) : value;
}

/* Buffer offset of a ring buffer index. */
static uint8_t idx_offset(const struct k_pipe *p, uint8_t idx)
{
	uint8_t size = (uint8_t)p->buf.size;

	return (idx >= size) ? (uint8_t)(idx - size) : idx;
}

/* Number of bytes the pipe holds. */
static uint8_t held(const struct k_pipe *p)
{
	uint8_t limit = 2U * (uint8_t)p->buf.size;
	uint8_t read_idx = (uint8_t)p->buf.read_idx;
	uint8_t write_idx = (uint8_t)p->buf.write_idx;

	return (write_idx >= read_idx) ? (uint8_t)(write_idx - read_idx)
				       : (uint8_t)((write_idx + limit) - read_idx);
}

/* Byte at a position of the data the pipe holds, oldest first. */
static uint8_t held_byte(const struct k_pipe *p, const struct ring *r, uint8_t pos)
{
	return r->b[idx_offset(p, idx_advance(p, (uint8_t)p->buf.read_idx, pos))];
}

/*
 * Loops over bytes and waiters run to the constant maximum and skip the rest,
 * which keeps the proofs fast.
 */
static bool bytes_equal(const struct bytes *a, const struct bytes *b)
{
	for (size_t i = 0; i < MAX_LEN; i++) {
		if (a->b[i] != b->b[i]) {
			return false;
		}
	}

	return true;
}

static bool ring_equal(const struct ring *a, const struct ring *b)
{
	for (size_t i = 0; i < MAX_SIZE; i++) {
		if (a->b[i] != b->b[i]) {
			return false;
		}
	}

	return true;
}

static struct pipe_vars pipe_vars_get(void)
{
	return (struct pipe_vars){
		.waiting = pipe.waiting,
		.flags = pipe.flags,
		.read_idx = pipe.buf.read_idx,
		.write_idx = pipe.buf.write_idx,
		.ring = ring,
	};
}

/* The scalar part of the pipe invariant. */
static bool pipe_valid(void)
{
	uint8_t size = (uint8_t)pipe.buf.size;

	return (pipe.buf.buffer == ring.b) && (pipe.buf.size == pass.pipe.buf.size) &&
	       ((size == 0U) ? ((pipe.buf.read_idx == 0U) && (pipe.buf.write_idx == 0U))
			     : ((pipe.buf.read_idx < (2U * size)) &&
				(pipe.buf.write_idx < (2U * size)))) &&
	       (held(&pipe) <= size) &&
	       ((pipe.flags & ~(PIPE_FLAG_OPEN | PIPE_FLAG_RESET)) == 0U) &&
	       (!resetting(&pipe) || (pipe.waiting != 0U));
}

/* Buffer, indices, flags and held bytes are those of the start of the pass. */
static bool pipe_unchanged(void)
{
	return (pipe.buf.buffer == pass.pipe.buf.buffer) &&
	       (pipe.buf.size == pass.pipe.buf.size) &&
	       (pipe.buf.read_idx == pass.pipe.buf.read_idx) &&
	       (pipe.buf.write_idx == pass.pipe.buf.write_idx) &&
	       (pipe.flags == pass.pipe.flags) && ring_equal(&ring, &pass.ring);
}

/* The waiting readers from an index on have the request and the bytes of the start of the pass. */
static bool readers_unchanged(size_t from)
{
	for (size_t i = 0; i < CBMC_MAX_WAITERS; i++) {
		if ((i < from) || (i >= pass.readers)) {
			continue;
		}
		if ((reader_spec[i]->data != pass.reader_spec[i].data) ||
		    (reader_spec[i]->len != pass.reader_spec[i].len) ||
		    (reader_spec[i]->used != pass.reader_spec[i].used) ||
		    !bytes_equal(reader_data[i], &pass.reader_data[i])) {
			return false;
		}
	}

	return true;
}

/* The first of the threads were woken with 0, in queue order, and no other thread was. */
static bool first_woken(struct k_thread *const threads[], size_t count)
{
	if (cbmc_km.readied != count) {
		return false;
	}

	for (size_t i = 0; i < CBMC_MAX_WAITERS; i++) {
		if ((i < count) && ((cbmc_km.ready[i] != threads[i]) ||
				    !cbmc_thread_woken_with(threads[i], 0) ||
				    (threads[i]->base.swap_data != NULL))) {
			return false;
		}
	}

	return true;
}

/*
 * Make the pipe an arbitrary one meeting the invariant and record it as the
 * start of a pass. A resumed caller is counted as waiting.
 */
static void pipe_arbitrary(bool resumed)
{
	uint32_t size = nondet_uint();
	uint32_t read_idx = nondet_uint();
	uint32_t held_bytes = nondet_uint();
	uint32_t write_idx;
	size_t readers = nondet_size();
	size_t writers = nondet_size();
	size_t woken = nondet_size();
	uint8_t flags = (nondet_bool() ? PIPE_FLAG_OPEN : 0U) |
			(nondet_bool() ? PIPE_FLAG_RESET : 0U);

	__CPROVER_assume(size <= MAX_SIZE);
	__CPROVER_assume((size == 0U) ? (read_idx == 0U) : (read_idx < (2U * size)));
	__CPROVER_assume(held_bytes <= size);
	__CPROVER_assume((readers <= CBMC_MAX_WAITERS) && (writers <= CBMC_MAX_WAITERS));
	__CPROVER_assume((readers == 0U) || (writers == 0U));
	__CPROVER_assume((readers == 0U) || (held_bytes == 0U));
	__CPROVER_assume((writers == 0U) || (held_bytes == size));
	__CPROVER_assume((flags == PIPE_FLAG_OPEN) || ((readers == 0U) && (writers == 0U)));
	__CPROVER_assume(woken <= MAX_WOKEN);
	__CPROVER_assume(((flags & PIPE_FLAG_RESET) == 0U) || resumed || (woken != 0U));

	write_idx = read_idx + held_bytes;
	if (write_idx >= (2U * size)) {
		write_idx -= 2U * size;
	}

	__CPROVER_havoc_object(&pipe);
	__CPROVER_havoc_object(&ring);
	z_waitq_init(&pipe.data);
	z_waitq_init(&pipe.space);
	cbmc_waitq_fill(&pipe.data, reader, readers);
	cbmc_waitq_fill(&pipe.space, writer, writers);

	/*
	 * Set once the wait queues are filled. Linking threads writes the pipe
	 * through list pointers, after which CBMC no longer knows what a pointer
	 * stored in the pipe addresses and copies through it become expensive.
	 */
	pipe.buf.buffer = ring.b;
	pipe.buf.size = (ring_buf_size_t)size;
	pipe.buf.read_idx = (ring_buf_idx_t)read_idx;
	pipe.buf.write_idx = (ring_buf_idx_t)write_idx;
	pipe.flags = flags;
	pipe.waiting = readers + writers + woken + (resumed ? 1U : 0U);

	__CPROVER_havoc_object(&reader_data_0);
	__CPROVER_havoc_object(&reader_data_1);
	__CPROVER_havoc_object(&reader_data_2);
	for (size_t i = 0; i < CBMC_MAX_WAITERS; i++) {
		size_t len = nondet_size();
		size_t used = nondet_size();

		/* A reader waits for at least one more byte. */
		__CPROVER_assume((len <= MAX_LEN) && (used < len));
		*reader_spec[i] = (struct reader_spec){
			.data = reader_data[i]->b,
			.len = len,
			.used = used,
		};
		if (i < readers) {
			reader[i]->base.swap_data = reader_spec[i];
		}
		if (i < writers) {
			writer[i]->base.swap_data = NULL;
		}
	}

	pass.pipe = pipe;
	pass.ring = ring;
	pass.readers = readers;
	pass.writers = writers;
	for (size_t i = 0; i < CBMC_MAX_WAITERS; i++) {
		pass.reader_spec[i] = *reader_spec[i];
		pass.reader_data[i] = *reader_data[i];
	}
}

/*
 * The caller waits. Check the pass that ends here, then let other contexts
 * leave an arbitrary pipe behind, and an arbitrary number of bytes more in the
 * buffer of a reader.
 */
static void caller_pended(void)
{
	struct reader_spec *spec = current.base.swap_data;

	op.pends = cbmc_km.pends;
	__CPROVER_assume(op.pends <= MAX_PENDS);

	check_pass(true);

	pipe_arbitrary(true);
	/* The caller stops waiting before anything else. */
	pass.pipe.waiting--;
	cbmc_km.readied = 0U;
	cbmc_km.polls = 0U;

	if (op.read) {
		size_t used = nondet_size();

		__CPROVER_assume((used >= op.done) && (used <= op.len));
		for (size_t i = 0; i < MAX_LEN; i++) {
			if ((i >= op.done) && (i < used)) {
				caller.b[i] = (uint8_t)nondet_uint();
			}
		}
		spec->used = used;
		op.expected = caller;
		op.done = used;
	}
}

/*
 * Other contexts run once the lock is dropped at the end of the call. Record
 * the pipe the call produced and replace it with an arbitrary one, so that a
 * proof fails if the call depends on the pipe after dropping the lock.
 */
static void pipe_released(void)
{
	if (released.valid) {
		return;
	}

	released.valid = true;
	released.state = pipe_vars_get();

	pipe.waiting = nondet_size();
	pipe.flags = (uint8_t)nondet_uint();
	pipe.buf.read_idx = (ring_buf_idx_t)nondet_uint();
	pipe.buf.write_idx = (ring_buf_idx_t)nondet_uint();
	__CPROVER_havoc_object(&ring);
	released.after = pipe_vars_get();
}

/* Set up the model, the current thread and an arbitrary pipe meeting the invariant. */
static void pipe_setup(void)
{
	cbmc_kernel_model_init(pipe_released);
	cbmc_km.on_pend = caller_pended;
	released.valid = false;

	__CPROVER_havoc_object(&current);
	_kernel.cpus[0].current = &current;

	pipe_arbitrary(false);

	__CPROVER_havoc_object(&caller);
	op.read = false;
	op.len = 0U;
	op.timeout = K_NO_WAIT;
	op.done = 0U;
	op.pends = 0U;
	op.expected = caller;
}

/* Arbitrary arguments of a read or a write. */
static void op_setup(bool read)
{
	pipe_setup();

	op.read = read;
	op.len = nondet_size();
	op.timeout.ticks = nondet_ticks();

	__CPROVER_assume((op.len <= MAX_LEN) || (op.len > INT_MAX));
	/* API precondition: only K_NO_WAIT is allowed in an ISR. */
	__CPROVER_assume(!arch_is_in_isr() || K_TIMEOUT_EQ(op.timeout, K_NO_WAIT));
}

/*
 * Check how the call handled the lock: dropped once per wait and once at the
 * end if the caller did not hold it, never otherwise, and with no write to the
 * pipe after the last time. Leave the pipe the call produced in place.
 */
static void pipe_result(bool irq_locked)
{
	__CPROVER_assert(cbmc_km.irq_locked == irq_locked, "the interrupt lock state is restored");
	__CPROVER_assert(cbmc_km.releases == (irq_locked ? 0U : (op.pends + 1U)),
			 "the lock is dropped per wait and at the end unless the caller holds it");

	if (!released.valid) {
		return;
	}

	__CPROVER_assert((pipe.waiting == released.after.waiting) &&
			 (pipe.flags == released.after.flags) &&
			 (pipe.buf.read_idx == released.after.read_idx) &&
			 (pipe.buf.write_idx == released.after.write_idx) &&
			 ring_equal(&ring, &released.after.ring),
			 "the pipe is not written after the lock is dropped");

	pipe.waiting = released.state.waiting;
	pipe.flags = released.state.flags;
	pipe.buf.read_idx = released.state.read_idx;
	pipe.buf.write_idx = released.state.write_idx;
	ring = released.state.ring;
}

/* The wait the pass ends with is the one the call asked for. */
static void check_pend(_wait_q_t *wait_q)
{
	__CPROVER_assert(!closed(&pass.pipe), "no thread waits on a closed pipe");
	__CPROVER_assert(op.done < op.len, "the caller waits only if bytes are left");
	__CPROVER_assert((cbmc_km.pend_wait_q == wait_q) &&
			 K_TIMEOUT_EQ(cbmc_km.pend_timeout, cbmc_km.timepoint_timeout),
			 "the caller waits on its queue for the time left");
	__CPROVER_assert(!K_TIMEOUT_EQ(op.timeout, K_NO_WAIT), "a call that may not wait does not");
	__CPROVER_assert(!K_TIMEOUT_EQ(op.timeout, K_FOREVER) ||
			 K_TIMEOUT_EQ(cbmc_km.pend_timeout, K_FOREVER),
			 "a call without a time limit waits without one");
	__CPROVER_assert(cbmc_km.reschedules == 0U, "the scheduler is not invoked before a wait");
}

/*
 * A pass of k_pipe_read(): a full pipe has its writers woken, then the caller
 * gets the oldest bytes held, as many as it still asks for. Returns whether
 * the pass asks for the scheduler.
 */
static bool check_read_pass(bool pended)
{
	uint8_t count = held(&pass.pipe);
	uint8_t read_idx = (uint8_t)pass.pipe.buf.read_idx;
	bool full = count == pass.pipe.buf.size;
	size_t take = min((size_t)count, op.len - op.done);

	__CPROVER_assert(first_woken(writer, full ? pass.writers : 0U),
			 "the writers of a full pipe are woken in queue order");
	__CPROVER_assert(cbmc_waitq_is(&pipe.space, writer, 0), "no writer is left waiting");
	__CPROVER_assert(cbmc_waitq_is(&pipe.data, reader, pass.readers) && readers_unchanged(0),
			 "the waiting readers are unchanged");

	for (size_t i = 0; i < MAX_LEN; i++) {
		if (i < take) {
			op.expected.b[op.done + i] = held_byte(&pass.pipe, &pass.ring, (uint8_t)i);
		}
	}
	__CPROVER_assert(bytes_equal(&caller, &op.expected),
			 "the caller gets the oldest bytes and nothing else");

	__CPROVER_assert((pipe.buf.buffer == ring.b) && (pipe.buf.size == pass.pipe.buf.size) &&
			 (pipe.buf.write_idx == pass.pipe.buf.write_idx) &&
			 (pipe.buf.read_idx == idx_advance(&pass.pipe, read_idx, (uint8_t)take)) &&
			 ring_equal(&ring, &pass.ring),
			 "the bytes read are removed and the others stay");
	__CPROVER_assert(pipe.flags == pass.pipe.flags, "the flags are unchanged");
	__CPROVER_assert(pipe.waiting == (pass.pipe.waiting + (pended ? 1U : 0U)),
			 "the caller is counted as waiting while it waits");

	op.done += take;

	if (pended) {
		const struct reader_spec *spec = current.base.swap_data;

		check_pend(&pipe.data);
		__CPROVER_assert((spec->data == caller.b) && (spec->len == op.len) &&
				 (spec->used == op.done),
				 "the caller waits with its buffer and the bytes it has");
	}

	return full && (pass.writers != 0U);
}

/*
 * A pass of k_pipe_write(): the waiting readers get the bytes first, in queue
 * order, and those that are complete are woken, then the pipe stores what
 * fits. Returns whether the pass asks for the scheduler.
 */
static bool check_write_pass(bool pended)
{
	size_t left = op.len - op.done;
	size_t direct = 0U;
	size_t woken = 0U;
	size_t added = 0U;
	uint8_t count = held(&pass.pipe);
	uint8_t write_idx = (uint8_t)pass.pipe.buf.write_idx;
	struct ring expected = pass.ring;
	bool resched;

	for (size_t i = 0; i < CBMC_MAX_WAITERS; i++) {
		size_t used = pass.reader_spec[i].used;
		size_t want = pass.reader_spec[i].len - used;
		size_t give = min(left - direct, want);

		if (i >= pass.readers) {
			continue;
		}

		__CPROVER_assert((reader_spec[i]->data == pass.reader_spec[i].data) &&
				 (reader_spec[i]->len == pass.reader_spec[i].len) &&
				 (reader_spec[i]->used == (used + give)),
				 "a waiting reader is given what it asks for while bytes are left");
		for (size_t j = 0; j < MAX_LEN; j++) {
			bool given = (j >= used) && (j < (used + give));

			__CPROVER_assert(reader_data[i]->b[j] ==
					 (given ? caller.b[op.done + direct + (j - used)]
						: pass.reader_data[i].b[j]),
					 "a waiting reader gets the next bytes after those it has");
		}

		if (give == want) {
			woken++;
		}
		direct += give;
	}

	__CPROVER_assert(first_woken(reader, woken), "the readers that are complete are woken");
	__CPROVER_assert(cbmc_waitq_is(&pipe.data, &reader[woken], pass.readers - woken),
			 "the other readers keep waiting in order");
	__CPROVER_assert(cbmc_waitq_is(&pipe.space, writer, pass.writers),
			 "the waiting writers are unchanged");

	if (direct < left) {
		added = min((size_t)(pass.pipe.buf.size - count), left - direct);
	}
	for (size_t i = 0; i < MAX_SIZE; i++) {
		if (i < added) {
			uint8_t idx = idx_advance(&pass.pipe, write_idx, (uint8_t)i);

			expected.b[idx_offset(&pass.pipe, idx)] = caller.b[op.done + direct + i];
		}
	}

	__CPROVER_assert((pipe.buf.buffer == ring.b) && (pipe.buf.size == pass.pipe.buf.size) &&
			 (pipe.buf.read_idx == pass.pipe.buf.read_idx) &&
			 (pipe.buf.write_idx ==
			  idx_advance(&pass.pipe, write_idx, (uint8_t)added)) &&
			 ring_equal(&ring, &expected),
			 "the bytes that fit are stored after those held");
	__CPROVER_assert(bytes_equal(&caller, &op.expected), "the bytes written are unchanged");
	__CPROVER_assert(pipe.flags == pass.pipe.flags, "the flags are unchanged");
	__CPROVER_assert(pipe.waiting == (pass.pipe.waiting + (pended ? 1U : 0U)),
			 "the caller is counted as waiting while it waits");

	resched = woken != 0U;
#ifdef CONFIG_POLL
	__CPROVER_assert(cbmc_km.polls == ((added != 0U) ? 1U : 0U),
			 "pollers are signaled if bytes were stored");
	__CPROVER_assert((added == 0U) || (cbmc_km.poll_state == K_POLL_STATE_PIPE_DATA_AVAILABLE),
			 "pollers are told that data is available");
	resched = resched || ((added != 0U) && cbmc_km.poll_ret);
#endif

	op.done += direct + added;

	if (pended) {
		check_pend(&pipe.space);
		__CPROVER_assert(current.base.swap_data == NULL,
				 "a writer waits without a request");
	}

	return resched;
}

static void check_pass(bool pended)
{
	if (op.read) {
		(void)check_read_pass(pended);
	} else {
		(void)check_write_pass(pended);
	}
}

/* The pipe and the waiters are as at the start of the pass and nothing was asked for. */
static void check_untouched(void)
{
	__CPROVER_assert(pipe_unchanged() && (pipe.waiting == pass.pipe.waiting),
			 "the pipe is unchanged");
	__CPROVER_assert(cbmc_waitq_is(&pipe.data, reader, pass.readers) &&
			 cbmc_waitq_is(&pipe.space, writer, pass.writers) && readers_unchanged(0),
			 "the waiters are unchanged");
	__CPROVER_assert(bytes_equal(&caller, &op.expected),
			 "the buffer of the caller is unchanged");
	__CPROVER_assert((cbmc_km.readied == 0U) && (cbmc_km.reschedules == 0U),
			 "no thread is readied and the scheduler is not invoked");
}

/* Bytes transferred, or the error if there are none. */
static int done_or(int err)
{
	return (op.done != 0U) ? (int)op.done : err;
}

/*
 * Check the return value and the last pass of a read or a write. Returns
 * whether that pass ran to its end, that is neither was refused nor ended a
 * failed wait.
 */
static bool check_result(int ret)
{
	bool resched;

	__CPROVER_assert(!K_TIMEOUT_EQ(op.timeout, K_NO_WAIT) || (op.pends == 0U),
			 "a call that may not wait does not");

	if (op.len > INT_MAX) {
		__CPROVER_assert(ret == -EOVERFLOW,
				 "a length the result cannot express is refused");
		__CPROVER_assert(op.pends == 0U, "a refused call does not wait");
		check_untouched();
		return false;
	}

	if ((op.pends == 0U) && resetting(&pass.pipe)) {
		__CPROVER_assert(ret == -ECANCELED, "a resetting pipe refuses the call");
		check_untouched();
		return false;
	}

	if ((op.pends != 0U) && resetting(&pass.pipe)) {
		/* The last waiter to resume ends the reset. */
		if (pass.pipe.waiting == 0U) {
			pass.pipe.flags &= ~PIPE_FLAG_RESET;
		}
		__CPROVER_assert(ret == -ECANCELED, "a reset cancels the waiting call");
		check_untouched();
		return false;
	}

	if ((op.pends != 0U) && (cbmc_km.pend_ret != 0)) {
		__CPROVER_assert(ret == ((cbmc_km.pend_ret == -EAGAIN) ? done_or(-EAGAIN)
								       : cbmc_km.pend_ret),
				 "a wait that timed out returns the bytes transferred or -EAGAIN");
		check_untouched();
		return false;
	}

	if (!op.read && closed(&pass.pipe)) {
		__CPROVER_assert(ret == -EPIPE, "a closed pipe refuses the write");
		check_untouched();
		return false;
	}

	resched = op.read ? check_read_pass(false) : check_write_pass(false);

	__CPROVER_assert(cbmc_km.reschedules == (resched ? 1U : 0U),
			 "the scheduler is invoked if a thread was woken");

	if (op.done == op.len) {
		__CPROVER_assert(ret == (int)op.len, "a complete transfer returns the length");
	} else if (op.read && closed(&pass.pipe)) {
		__CPROVER_assert(ret == done_or(-EPIPE),
				 "a closed pipe returns the bytes it held or -EPIPE");
	} else {
		__CPROVER_assert(K_TIMEOUT_EQ(cbmc_km.timepoint_timeout, K_NO_WAIT),
				 "an incomplete transfer ends only when no time is left");
		__CPROVER_assert(ret == done_or(-EAGAIN),
				 "an incomplete transfer returns the bytes transferred or -EAGAIN");
	}

	return true;
}

/*
 * k_pipe_init() produces an open, empty pipe over the given buffer with no
 * waiters.
 */
void proof_k_pipe_init(void)
{
	size_t size = nondet_size();

	/* API precondition: the ring buffer limits the buffer size. */
	__CPROVER_assume(size <= RING_BUFFER_MAX_SIZE);

	cbmc_kernel_model_init(NULL);
	__CPROVER_havoc_object(&pipe);

	k_pipe_init(&pipe, ring.b, size);

	__CPROVER_assert((pipe.buf.buffer == ring.b) && (pipe.buf.size == size),
			 "the pipe uses the given buffer");
	__CPROVER_assert((pipe.buf.read_idx == 0U) && (pipe.buf.write_idx == 0U),
			 "the pipe is empty");
	__CPROVER_assert(pipe.flags == PIPE_FLAG_OPEN, "the pipe is open and not resetting");
	__CPROVER_assert(pipe.waiting == 0U, "no thread is counted as waiting");
	__CPROVER_assert(cbmc_waitq_is(&pipe.data, reader, 0) &&
			 cbmc_waitq_is(&pipe.space, writer, 0),
			 "no thread waits");
#ifdef CONFIG_POLL
	__CPROVER_assert(sys_dlist_is_empty(&pipe.poll_events), "no poll event is registered");
#endif
}

/*
 * k_pipe_write() gives the bytes to the waiting readers first and stores the
 * rest. It waits for space while bytes are left, unless the pipe is closed or
 * resetting or the time is up, and returns the number of bytes transferred.
 */
void proof_k_pipe_write(void)
{
	bool irq_locked;
	int ret;

	op_setup(false);
	irq_locked = cbmc_km.irq_locked;

	ret = k_pipe_write(&pipe, caller.b, op.len, op.timeout);

	pipe_result(irq_locked);
	(void)check_result(ret);
	__CPROVER_assert(pipe_valid(), "the pipe invariant holds");
}

/*
 * k_pipe_read() wakes the writers of a full pipe and takes the oldest bytes.
 * It waits for data while bytes are missing, unless the pipe is closed or
 * resetting or the time is up, and returns the number of bytes transferred.
 */
void proof_k_pipe_read(void)
{
	bool irq_locked;
	int ret;

	op_setup(true);
	irq_locked = cbmc_km.irq_locked;

	ret = k_pipe_read(&pipe, caller.b, op.len, op.timeout);

	pipe_result(irq_locked);
	(void)check_result(ret);
	__CPROVER_assert(pipe_valid(), "the pipe invariant holds");
}

/*
 * k_pipe_reset() discards the bytes held and wakes every waiter. The pipe is
 * resetting afterwards if a thread is counted as waiting. The scheduler is not
 * invoked: the woken threads run at the next scheduling point.
 */
void proof_k_pipe_reset(void)
{
	bool irq_locked;

	pipe_setup();
	irq_locked = cbmc_km.irq_locked;

	k_pipe_reset(&pipe);

	pipe_result(irq_locked);

	__CPROVER_assert((pipe.buf.read_idx == 0U) && (pipe.buf.write_idx == 0U),
			 "the pipe is empty");
	__CPROVER_assert((pipe.buf.buffer == ring.b) && (pipe.buf.size == pass.pipe.buf.size) &&
			 ring_equal(&ring, &pass.ring),
			 "the buffer is unchanged");
	__CPROVER_assert(pipe.waiting == pass.pipe.waiting,
			 "the count of waiting threads is unchanged");
	__CPROVER_assert(pipe.flags == ((pass.pipe.waiting != 0U)
						? (pass.pipe.flags | PIPE_FLAG_RESET)
						: pass.pipe.flags),
			 "the pipe is resetting if a thread is counted as waiting");
	__CPROVER_assert(first_woken((pass.readers != 0U) ? reader : writer,
				     pass.readers + pass.writers),
			 "every waiter is woken");
	__CPROVER_assert(cbmc_waitq_is(&pipe.data, reader, 0) &&
			 cbmc_waitq_is(&pipe.space, writer, 0),
			 "no thread waits");
	__CPROVER_assert(readers_unchanged(0), "the buffers of the readers are unchanged");
	__CPROVER_assert(cbmc_km.pends == 0U, "the caller does not pend");
	__CPROVER_assert(cbmc_km.reschedules == 0U, "the scheduler is not invoked");
	__CPROVER_assert(pipe_valid(), "the pipe invariant holds");
}

/*
 * k_pipe_close() closes the pipe, keeps the bytes held and wakes every waiter.
 */
void proof_k_pipe_close(void)
{
	bool irq_locked;
	bool resched;

	pipe_setup();
	irq_locked = cbmc_km.irq_locked;

	k_pipe_close(&pipe);

	pipe_result(irq_locked);

	__CPROVER_assert(pipe.flags == 0U, "the pipe is closed and not resetting");
	__CPROVER_assert((pipe.buf.buffer == ring.b) && (pipe.buf.size == pass.pipe.buf.size) &&
			 (pipe.buf.read_idx == pass.pipe.buf.read_idx) &&
			 (pipe.buf.write_idx == pass.pipe.buf.write_idx) &&
			 ring_equal(&ring, &pass.ring),
			 "the bytes held are kept");
	__CPROVER_assert(pipe.waiting == pass.pipe.waiting,
			 "the count of waiting threads is unchanged");
	__CPROVER_assert(first_woken((pass.readers != 0U) ? reader : writer,
				     pass.readers + pass.writers),
			 "every waiter is woken");
	__CPROVER_assert(cbmc_waitq_is(&pipe.data, reader, 0) &&
			 cbmc_waitq_is(&pipe.space, writer, 0),
			 "no thread waits");
	__CPROVER_assert(readers_unchanged(0), "the buffers of the readers are unchanged");
	__CPROVER_assert(cbmc_km.pends == 0U, "the caller does not pend");

	resched = (pass.readers + pass.writers) != 0U;
#ifdef CONFIG_POLL
	__CPROVER_assert((cbmc_km.polls >= 1U) &&
			 (cbmc_km.poll_state == K_POLL_STATE_PIPE_DATA_AVAILABLE) &&
			 !cbmc_km.poll_ret,
			 "pollers are signaled until none is left");
	resched = resched || (cbmc_km.polls > 1U);
#endif
	__CPROVER_assert(cbmc_km.reschedules == (resched ? 1U : 0U),
			 "the scheduler is invoked if a thread was woken");
}

/*
 * From initialization on, any sequence of non-blocking operations by a single
 * context makes the pipe behave as a queue of bytes of the buffer size.
 */
void proof_k_pipe_sequence(void)
{
	uint32_t size = nondet_uint();
	struct ring queue;
	size_t count = 0U;

	__CPROVER_assume(size <= MAX_SIZE);

	cbmc_kernel_model_init(NULL);
	__CPROVER_havoc_object(&current);
	_kernel.cpus[0].current = &current;
	__CPROVER_havoc_object(&pipe);
	__CPROVER_havoc_object(&ring);

	k_pipe_init(&pipe, ring.b, size);

	for (size_t step = 0; step < SEQUENCE_STEPS; step++) {
		size_t len = nondet_size();
		size_t n;
		int ret;

		__CPROVER_assume(len <= MAX_LEN);

		switch (nondet_uint() % 3U) {
		case 0U:
			__CPROVER_havoc_object(&caller);
			ret = k_pipe_write(&pipe, caller.b, len, K_NO_WAIT);

			n = min(len, size - count);
			for (size_t i = 0; i < MAX_LEN; i++) {
				if (i < n) {
					queue.b[count + i] = caller.b[i];
				}
			}
			count += n;
			break;
		case 1U:
			ret = k_pipe_read(&pipe, caller.b, len, K_NO_WAIT);

			n = min(len, count);
			for (size_t i = 0; i < MAX_LEN; i++) {
				__CPROVER_assert((i >= n) || (caller.b[i] == queue.b[i]),
						 "the oldest bytes are read");
			}
			for (size_t i = 0; i < MAX_SIZE; i++) {
				if ((i + n) < count) {
					queue.b[i] = queue.b[i + n];
				}
			}
			count -= n;
			break;
		default:
			k_pipe_reset(&pipe);

			len = 0U;
			n = 0U;
			ret = 0;
			count = 0U;
			break;
		}

		__CPROVER_assert(ret == ((n == len) ? (int)len : ((n != 0U) ? (int)n : -EAGAIN)),
				 "the bytes transferred are returned, or -EAGAIN without any");
		__CPROVER_assert(held(&pipe) == count, "the pipe holds the bytes of the queue");
	}

	__CPROVER_assert((cbmc_km.pends == 0U) && (cbmc_km.readied == 0U),
			 "no thread pends or is readied");
}

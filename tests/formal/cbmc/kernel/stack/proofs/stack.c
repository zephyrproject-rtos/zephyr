/*
 * Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief CBMC proofs for the kernel stack, kernel/stack.c.
 *
 * Each proof_*() function starts from an arbitrary stack that satisfies the
 * stack invariant, calls one API function with arbitrary arguments and asserts
 * the resulting stack, the value stored, handed over or returned, the return
 * value and the scheduler requests.
 *
 * Stack invariant: the next free entry lies between the base and the top of
 * the buffer, and threads wait only while the stack is empty.
 *
 * Stacks of up to MAX_ENTRIES entries are covered.
 */

#include <errno.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/dlist.h>
#include <zephyr/sys/math_extras.h>
#include <ksched.h>
#include <wait_q.h>

#include "cbmc_kernel_model.h"

#define MAX_ENTRIES 3U

/* Operations per run of the sequence proof. */
#define SEQUENCE_STEPS 4

/* Entry point of the kernel that cleans up a stack with the scheduler lock held or not. */
int z_stack_cleanup(struct k_stack *stack, bool locked);

static struct k_stack stack;
static stack_data_t buffer[MAX_ENTRIES];
static struct k_thread current;
CBMC_WAITERS_DEFINE(waiters);

/* Stack before the call. */
static struct {
	uint32_t capacity;
	uint32_t used;
	uint8_t flags;
	size_t n_waiters;
	stack_data_t buffer[MAX_ENTRIES];
} before;

/* Next free entry the call left behind when it dropped the lock. */
static struct {
	bool valid;
	stack_data_t *next;
} released;

/* Value the current thread is handed while it pends. */
static stack_data_t handed;

/*
 * Other contexts run once the lock is dropped. Record the stack the call
 * produced and replace its next free entry, so that a proof fails if the call
 * depends on the stack after dropping the lock.
 */
static void stack_released(void)
{
	released.valid = true;
	released.next = stack.next;
	stack.next = NULL;
}

/* The caller waits. A context that pushes a value hands it that value. */
static void caller_pended(void)
{
	stack_released();

	handed = nondet_size();
	current.base.swap_data = (void *)handed;
}

/* Set up an arbitrary stack meeting the invariant. */
static void stack_setup(void)
{
	uint32_t capacity = nondet_uint();
	uint32_t used = nondet_uint();
	size_t n_waiters = nondet_size();

	cbmc_kernel_model_init(stack_released);
	cbmc_km.on_pend = caller_pended;
	released.valid = false;

	__CPROVER_havoc_object(&current);
	_kernel.cpus[0].current = &current;

	__CPROVER_assume(capacity <= MAX_ENTRIES);
	__CPROVER_assume(used <= capacity);
	__CPROVER_assume(n_waiters <= CBMC_MAX_WAITERS);
	__CPROVER_assume((n_waiters == 0U) || (used == 0U));

	__CPROVER_havoc_object(&stack);
	__CPROVER_havoc_object(&buffer);
	z_waitq_init(&stack.wait_q);
	cbmc_waitq_fill(&stack.wait_q, waiters, n_waiters);

	stack.base = buffer;
	stack.next = &buffer[used];
	stack.top = &buffer[capacity];
	stack.flags = nondet_bool() ? K_STACK_FLAG_ALLOC : (uint8_t)0;

	before.capacity = capacity;
	before.used = used;
	before.flags = stack.flags;
	before.n_waiters = n_waiters;
	for (size_t i = 0; i < MAX_ENTRIES; i++) {
		before.buffer[i] = buffer[i];
	}
}

/*
 * Check how the call handled the lock: dropped exactly once if the caller did
 * not hold it, never otherwise, and with no write to the stack afterwards.
 * Leave the stack the call produced in place.
 */
static void stack_result(bool irq_locked)
{
	__CPROVER_assert(cbmc_km.irq_locked == irq_locked, "the interrupt lock state is restored");
	__CPROVER_assert(cbmc_km.releases == (irq_locked ? 0U : 1U),
			 "the lock is dropped once unless the caller holds it");

	if (!released.valid) {
		return;
	}

	__CPROVER_assert(stack.next == NULL, "the stack is not written after the lock is dropped");
	stack.next = released.next;
}

/* The stack holds the given number of values and no entry changed except the given one. */
static bool stack_is(uint32_t used, size_t changed)
{
	if ((stack.base != buffer) || (stack.top != &buffer[before.capacity]) ||
	    (stack.next != &buffer[used]) || (stack.flags != before.flags)) {
		return false;
	}

	for (size_t i = 0; i < MAX_ENTRIES; i++) {
		if ((i != changed) && (buffer[i] != before.buffer[i])) {
			return false;
		}
	}

	return true;
}

/* The first threads were woken with 0, in queue order, and the others keep waiting. */
static bool first_woken(size_t count)
{
	if (cbmc_km.readied != count) {
		return false;
	}

	for (size_t i = 0; i < CBMC_MAX_WAITERS; i++) {
		if ((i < count) &&
		    ((cbmc_km.ready[i] != waiters[i]) || !cbmc_thread_woken_with(waiters[i], 0))) {
			return false;
		}
	}

	return cbmc_waitq_is(&stack.wait_q, &waiters[count], before.n_waiters - count);
}

/*
 * k_stack_init() produces an empty stack over the given buffer with no
 * waiters.
 */
void proof_k_stack_init(void)
{
	uint32_t num_entries = nondet_uint();

	/* API precondition: the buffer holds the entries. */
	__CPROVER_assume(num_entries <= MAX_ENTRIES);

	cbmc_kernel_model_init(NULL);
	__CPROVER_havoc_object(&stack);

	k_stack_init(&stack, buffer, num_entries);

	__CPROVER_assert((stack.base == buffer) && (stack.top == &buffer[num_entries]),
			 "the stack uses the given buffer");
	__CPROVER_assert(stack.next == buffer, "the stack is empty");
	__CPROVER_assert(stack.flags == 0U, "the stack does not own the buffer");
	__CPROVER_assert(cbmc_waitq_is(&stack.wait_q, waiters, 0), "no thread waits");
}

/*
 * k_stack_alloc_init() allocates a buffer for the requested number of entries
 * and initializes the stack over it. It fails without touching the stack if
 * the size of the buffer cannot be represented or the allocation fails.
 */
void proof_k_stack_alloc_init(void)
{
	uint32_t num_entries = nondet_uint();
	struct k_stack unchanged;
	size_t size;
	bool fits = !size_mul_overflow(num_entries, sizeof(stack_data_t), &size);
	int32_t ret;

	cbmc_kernel_model_init(NULL);
	__CPROVER_havoc_object(&stack);
	unchanged = stack;

	ret = k_stack_alloc_init(&stack, num_entries);

	if (fits) {
		__CPROVER_assert((cbmc_km.mallocs == 1U) && (cbmc_km.malloc_size == size),
				 "a buffer for the entries is requested once");
	} else {
		__CPROVER_assert(cbmc_km.mallocs == 0U, "nothing is allocated");
	}

	if (fits && (cbmc_km.malloc_ret != NULL)) {
		stack_data_t *base = cbmc_km.malloc_ret;

		__CPROVER_assert(ret == 0, "a successful allocation is reported");
		__CPROVER_assert((stack.base == base) && (stack.top == (base + num_entries)),
				 "the stack uses the allocated buffer");
		__CPROVER_assert(stack.next == base, "the stack is empty");
		__CPROVER_assert(stack.flags == K_STACK_FLAG_ALLOC, "the stack owns the buffer");
		__CPROVER_assert(cbmc_waitq_is(&stack.wait_q, waiters, 0), "no thread waits");
	} else {
		__CPROVER_assert(ret == -ENOMEM, "a failed allocation is reported");
		__CPROVER_assert((stack.base == unchanged.base) && (stack.next == unchanged.next) &&
				 (stack.top == unchanged.top) && (stack.flags == unchanged.flags),
				 "a failed call leaves the stack unchanged");
	}
}

/*
 * The cleanup of a stack refuses a stack with waiters. Otherwise it frees the
 * buffer if the stack owns it, and gives up that ownership.
 */
void proof_k_stack_cleanup(void)
{
	bool sched_locked = nondet_bool();
	bool irq_locked;
	int ret;

	stack_setup();
	irq_locked = cbmc_km.irq_locked;

	ret = sched_locked ? z_stack_cleanup(&stack, true) : k_stack_cleanup(&stack);

	stack_result(irq_locked);

	__CPROVER_assert(first_woken(0U), "the waiters are unchanged");
	__CPROVER_assert((cbmc_km.reschedules == 0U) && (cbmc_km.pends == 0U),
			 "the scheduler is not invoked and the caller does not pend");

	if (before.n_waiters > 0U) {
		__CPROVER_assert(ret == -EAGAIN, "a stack with waiters is not cleaned up");
		__CPROVER_assert(stack_is(before.used, MAX_ENTRIES) && (cbmc_km.frees == 0U),
				 "the stack is unchanged and nothing is freed");
	} else if ((before.flags & K_STACK_FLAG_ALLOC) != 0U) {
		__CPROVER_assert(ret == 0, "the cleanup succeeds");
		__CPROVER_assert((cbmc_km.frees == 1U) && (cbmc_km.freed == buffer),
				 "the buffer the stack owns is freed once");
		__CPROVER_assert((stack.base == NULL) && (stack.flags == 0U),
				 "the stack gives up the buffer");
	} else {
		__CPROVER_assert(ret == 0, "the cleanup succeeds");
		__CPROVER_assert(stack_is(before.used, MAX_ENTRIES) && (cbmc_km.frees == 0U),
				 "a buffer the stack does not own is kept");
	}
}

/*
 * k_stack_push() refuses a value if the stack is full. Otherwise it hands the
 * value to the first waiter if there is one, and stores it on the stack if
 * not.
 */
void proof_k_stack_push(void)
{
	stack_data_t data = nondet_size();
	bool irq_locked;
	int ret;

	stack_setup();
	irq_locked = cbmc_km.irq_locked;

	ret = k_stack_push(&stack, data);

	stack_result(irq_locked);

	__CPROVER_assert(cbmc_km.pends == 0U, "the caller does not pend");

	if (before.used == before.capacity) {
		__CPROVER_assert(ret == -ENOMEM, "a full stack refuses the value");
		__CPROVER_assert(stack_is(before.used, MAX_ENTRIES), "the stack is unchanged");
		__CPROVER_assert(first_woken(0U) && (cbmc_km.reschedules == 0U),
				 "no thread is woken and the scheduler is not invoked");
	} else if (before.n_waiters > 0U) {
		__CPROVER_assert(ret == 0, "the value is accepted");
		__CPROVER_assert(first_woken(1U), "exactly the first waiter is woken");
		__CPROVER_assert(waiters[0]->base.swap_data == (void *)data,
				 "the first waiter is handed the value");
		__CPROVER_assert(stack_is(before.used, MAX_ENTRIES), "the stack stays empty");
		__CPROVER_assert(cbmc_km.reschedules == 1U, "the scheduler is invoked");
	} else {
		__CPROVER_assert(ret == 0, "the value is accepted");
		__CPROVER_assert(stack_is(before.used + 1U, before.used) &&
				 (buffer[before.used] == data),
				 "the value is stored above the values the stack holds");
		__CPROVER_assert(first_woken(0U) && (cbmc_km.reschedules == 0U),
				 "no thread is woken and the scheduler is not invoked");
	}
}

/*
 * k_stack_pop() takes the value stored last. With an empty stack it returns
 * -EBUSY without waiting if the timeout is K_NO_WAIT, and otherwise pends the
 * caller and returns the value it is handed or the error of the wait.
 */
void proof_k_stack_pop(void)
{
	k_timeout_t timeout = {.ticks = nondet_ticks()};
	stack_data_t data_before = nondet_size();
	stack_data_t data = data_before;
	bool irq_locked;
	int ret;

	stack_setup();
	irq_locked = cbmc_km.irq_locked;

	/* API precondition: only K_NO_WAIT is allowed in an ISR. */
	__CPROVER_assume(!arch_is_in_isr() || K_TIMEOUT_EQ(timeout, K_NO_WAIT));

	ret = k_stack_pop(&stack, &data, timeout);

	stack_result(irq_locked);

	__CPROVER_assert(first_woken(0U), "the waiters are unchanged");
	__CPROVER_assert(cbmc_km.reschedules == 0U, "the scheduler is not invoked");

	if (before.used > 0U) {
		__CPROVER_assert(ret == 0, "a value is taken");
		__CPROVER_assert(data == before.buffer[before.used - 1U],
				 "the value stored last is returned");
		__CPROVER_assert(stack_is(before.used - 1U, MAX_ENTRIES),
				 "the other values stay on the stack");
		__CPROVER_assert(cbmc_km.pends == 0U, "the caller does not pend");
		return;
	}

	__CPROVER_assert(stack_is(0U, MAX_ENTRIES), "the stack stays empty");

	if (K_TIMEOUT_EQ(timeout, K_NO_WAIT)) {
		__CPROVER_assert(ret == -EBUSY, "a value that is not there is not waited for");
		__CPROVER_assert(data == data_before, "no value is returned");
		__CPROVER_assert(cbmc_km.pends == 0U, "the caller does not pend");
	} else {
		__CPROVER_assert((cbmc_km.pends == 1U) && (cbmc_km.pend_wait_q == &stack.wait_q) &&
				 K_TIMEOUT_EQ(cbmc_km.pend_timeout, timeout),
				 "the caller pends on the stack with the given timeout");
		__CPROVER_assert(ret == cbmc_km.pend_ret, "the result of the wait is returned");
		__CPROVER_assert(data == ((ret == 0) ? handed : data_before),
				 "the value the caller is handed is returned, if any");
	}
}

/*
 * From initialization on, any sequence of non-blocking operations by a single
 * context makes the stack return values in the reverse of the order they were
 * stored in, and refuse a value exactly when it is full.
 */
void proof_k_stack_sequence(void)
{
	uint32_t capacity = nondet_uint();
	stack_data_t values[MAX_ENTRIES];
	uint32_t count = 0U;

	__CPROVER_assume(capacity <= MAX_ENTRIES);

	cbmc_kernel_model_init(NULL);
	__CPROVER_havoc_object(&current);
	_kernel.cpus[0].current = &current;
	__CPROVER_havoc_object(&stack);
	__CPROVER_havoc_object(&buffer);

	k_stack_init(&stack, buffer, capacity);

	for (size_t step = 0; step < SEQUENCE_STEPS; step++) {
		stack_data_t data = nondet_size();

		if (nondet_bool()) {
			if (count == capacity) {
				__CPROVER_assert(k_stack_push(&stack, data) == -ENOMEM,
						 "a full stack refuses a value");
			} else {
				__CPROVER_assert(k_stack_push(&stack, data) == 0,
						 "a stack with room accepts a value");
				values[count] = data;
				count++;
			}
		} else if (count == 0U) {
			__CPROVER_assert(k_stack_pop(&stack, &data, K_NO_WAIT) == -EBUSY,
					 "an empty stack has no value to take");
		} else {
			__CPROVER_assert(k_stack_pop(&stack, &data, K_NO_WAIT) == 0,
					 "a stack that holds a value gives one");
			count--;
			__CPROVER_assert(data == values[count], "the value stored last is taken");
		}
	}

	__CPROVER_assert((cbmc_km.pends == 0U) && (cbmc_km.readied == 0U),
			 "no thread pends or is readied");
}

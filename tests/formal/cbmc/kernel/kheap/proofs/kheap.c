/*
 * Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief CBMC proofs for the kernel heap, kernel/kheap.c.
 *
 * The kernel heap adds a lock and a wait queue to a heap of the sys_heap
 * library: an allocation that fails waits for memory to be freed and tries
 * again. Each proof_*() function starts from a kernel heap with arbitrary
 * waiters, calls one API function with arbitrary arguments and asserts how the
 * heap is called, when the caller waits, which waiters are woken and what is
 * returned.
 *
 * The heap itself is not analyzed here: this file replaces the sys_heap
 * functions by functions that record how they are called and return an
 * arbitrary result.
 *
 * Calls that wait up to MAX_PENDS times are covered.
 */

#include <errno.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/dlist.h>
#include <zephyr/sys/math_extras.h>
#include <zephyr/sys/sys_heap.h>
#include <zephyr/sys/util.h>
#include <ksched.h>
#include <wait_q.h>

#include "cbmc_kernel_model.h"

#define MAX_PENDS  2U
#define BLOCK_SIZE 4U

struct block {
	uint8_t bytes[BLOCK_SIZE];
};

static struct k_heap heap;
static struct k_thread current;
CBMC_WAITERS_DEFINE(waiters);

/* Number of threads that wait on the heap before the call. */
static size_t n_waiters;

/* Memory the heap hands out. */
static struct block block;
static struct block other_block;

/* Calls of the heap made by the function under proof. */
static struct {
	unsigned int inits;
	unsigned int allocs;
	unsigned int reallocs;
	unsigned int frees;
	unsigned int usable_sizes;
	/* A call was made without the lock, with another heap or with other arguments. */
	bool unlocked;
	bool differs;
	/* Arguments every call must have. */
	bool aligned;
	size_t align;
	size_t bytes;
	void *ptr;
	/* Arguments and results of the last call of each kind. */
	void *mem;
	void *ret;
	size_t usable_size[2];
	/* The caller pended without one attempt to allocate since the last wait. */
	bool pended_without_attempt;
	/* The caller pended on another wait queue or for another time than the time left. */
	bool pended_elsewhere;
} calls;

static void heap_called(const struct sys_heap *h)
{
	calls.unlocked = calls.unlocked || !cbmc_km.irq_locked;
	calls.differs = calls.differs || (h != &heap.heap);
}

void sys_heap_init(struct sys_heap *h, void *mem, size_t bytes)
{
	calls.inits++;
	calls.differs = calls.differs || (h != &heap.heap);
	calls.mem = mem;
	calls.bytes = bytes;
}

/* An allocation fails or returns a block that holds the bytes asked for. */
static void *allocate(struct sys_heap *h, size_t align, size_t bytes, bool aligned)
{
	heap_called(h);
	calls.allocs++;
	calls.differs = calls.differs || (aligned != calls.aligned) || (align != calls.align) ||
			(bytes != calls.bytes);
	calls.ret = ((bytes <= BLOCK_SIZE) && nondet_bool()) ? &block : NULL;

	return calls.ret;
}

void *sys_heap_noalign_alloc(struct sys_heap *h, size_t align, size_t bytes)
{
	return allocate(h, align, bytes, false);
}

void *sys_heap_aligned_alloc(struct sys_heap *h, size_t align, size_t bytes)
{
	return allocate(h, align, bytes, true);
}

/* A reallocation fails, keeps the block or moves it. A size of zero frees the block. */
void *sys_heap_realloc(struct sys_heap *h, void *ptr, size_t bytes)
{
	heap_called(h);
	calls.reallocs++;
	calls.differs = calls.differs || (ptr != calls.ptr) || (bytes != calls.bytes);

	if ((bytes == 0U) || (bytes > BLOCK_SIZE) || nondet_bool()) {
		calls.ret = NULL;
	} else {
		calls.ret = ((ptr != NULL) && nondet_bool()) ? ptr : &other_block;
	}

	return calls.ret;
}

void sys_heap_free(struct sys_heap *h, void *mem)
{
	heap_called(h);
	calls.frees++;
	calls.mem = mem;
}

size_t sys_heap_usable_size(struct sys_heap *h, void *mem)
{
	size_t size = nondet_size();

	heap_called(h);
	calls.differs = calls.differs || (mem != calls.ptr);
	if (calls.usable_sizes < ARRAY_SIZE(calls.usable_size)) {
		calls.usable_size[calls.usable_sizes] = size;
	}
	calls.usable_sizes++;

	return size;
}

/* The caller waits: it tried to allocate once since it last waited. */
static void caller_pended(void)
{
	__CPROVER_assume(cbmc_km.pends <= MAX_PENDS);

	calls.pended_without_attempt = calls.pended_without_attempt ||
				       ((calls.allocs + calls.reallocs) != cbmc_km.pends);
	calls.pended_elsewhere = calls.pended_elsewhere ||
				 (cbmc_km.pend_wait_q != &heap.wait_q) ||
				 !K_TIMEOUT_EQ(cbmc_km.pend_timeout, cbmc_km.timepoint_timeout);
}

/* Set up a kernel heap with arbitrary waiters. */
static void heap_setup(void)
{
	n_waiters = nondet_size();

	cbmc_kernel_model_init(NULL);
	cbmc_km.on_pend = caller_pended;

	__CPROVER_havoc_object(&current);
	_kernel.cpus[0].current = &current;

	__CPROVER_havoc_object(&heap);
	z_waitq_init(&heap.wait_q);
	__CPROVER_assume(n_waiters <= CBMC_MAX_WAITERS);
	cbmc_waitq_fill(&heap.wait_q, waiters, n_waiters);

	__CPROVER_havoc_object(&block);
	__CPROVER_havoc_object(&other_block);
	__CPROVER_havoc_object(&calls);
	calls.inits = 0U;
	calls.allocs = 0U;
	calls.reallocs = 0U;
	calls.frees = 0U;
	calls.usable_sizes = 0U;
	calls.unlocked = false;
	calls.differs = false;
	calls.pended_without_attempt = false;
	calls.pended_elsewhere = false;
	calls.ret = NULL;
}

/* Every waiter was unpended and readied, in queue order. */
static bool all_woken(void)
{
	if (cbmc_km.readied != n_waiters) {
		return false;
	}

	for (size_t i = 0; i < CBMC_MAX_WAITERS; i++) {
		if ((i < n_waiters) &&
		    ((cbmc_km.ready[i] != waiters[i]) || (waiters[i]->base.pended_on != NULL) ||
		     ((waiters[i]->base.thread_state & _THREAD_PENDING) != 0U))) {
			return false;
		}
	}

	return cbmc_waitq_is(&heap.wait_q, waiters, 0);
}

static bool none_woken(void)
{
	return (cbmc_km.readied == 0U) && cbmc_waitq_is(&heap.wait_q, waiters, n_waiters);
}

/*
 * A call that waits for memory: the lock is held whenever the heap is called
 * and dropped once per wait and at the end, the caller waits on the heap for
 * the time left, and gives up only when no time is left.
 */
static void check_waits(bool irq_locked, k_timeout_t timeout, unsigned int attempts,
			bool gave_up)
{
	__CPROVER_assert(!calls.unlocked && !calls.differs,
			 "the heap is called with the lock held and the arguments given");
	__CPROVER_assert(!calls.pended_without_attempt && (attempts == (cbmc_km.pends + 1U)),
			 "the heap is tried once, and once more after each wait");
	__CPROVER_assert(cbmc_km.irq_locked == irq_locked, "the interrupt lock state is restored");
	__CPROVER_assert(cbmc_km.releases == (irq_locked ? 0U : (cbmc_km.pends + 1U)),
			 "the lock is dropped per wait and at the end unless the caller holds it");
	__CPROVER_assert(!K_TIMEOUT_EQ(timeout, K_NO_WAIT) || (cbmc_km.pends == 0U),
			 "a call that may not wait does not");
	__CPROVER_assert(!calls.pended_elsewhere, "the caller waits on the heap for the time left");
	__CPROVER_assert(!gave_up || K_TIMEOUT_EQ(cbmc_km.timepoint_timeout, K_NO_WAIT),
			 "a failed attempt is the last one only when no time is left");
}

/*
 * k_heap_init() initializes the heap over the given memory and produces a
 * kernel heap with no waiters.
 */
void proof_k_heap_init(void)
{
	size_t bytes = nondet_size();

	heap_setup();

	k_heap_init(&heap, &block, bytes);

	__CPROVER_assert((calls.inits == 1U) && !calls.differs && (calls.mem == &block) &&
			 (calls.bytes == bytes),
			 "the heap is initialized once over the given memory");
	__CPROVER_assert(cbmc_waitq_is(&heap.wait_q, waiters, 0), "no thread waits");
}

/*
 * k_heap_alloc() and k_heap_aligned_alloc() return the memory the heap
 * allocates. While the heap has none they wait for memory to be freed and try
 * again, until no time is left.
 */
void proof_k_heap_alloc(void)
{
	k_timeout_t timeout = {.ticks = nondet_ticks()};
	bool irq_locked;
	void *ret;

	heap_setup();
	irq_locked = cbmc_km.irq_locked;
	calls.aligned = nondet_bool();
	calls.align = calls.aligned ? nondet_size() : 0U;

	/*
	 * API preconditions: only K_NO_WAIT in an ISR, and an alignment that is a power of
	 * two. An explicit alignment of zero is left out: the kernel tests it with
	 * "align & (align - 1)", whose well-defined wrap CBMC reports as an overflow.
	 */
	__CPROVER_assume(!arch_is_in_isr() || K_TIMEOUT_EQ(timeout, K_NO_WAIT));
	__CPROVER_assume(!calls.aligned || IS_POWER_OF_TWO(calls.align));

	ret = calls.aligned ? k_heap_aligned_alloc(&heap, calls.align, calls.bytes, timeout)
			    : k_heap_alloc(&heap, calls.bytes, timeout);

	check_waits(irq_locked, timeout, calls.allocs, ret == NULL);
	__CPROVER_assert(ret == calls.ret, "the result of the last attempt is returned");
	__CPROVER_assert((calls.reallocs == 0U) && (calls.frees == 0U), "nothing is freed");
	__CPROVER_assert(none_woken() && (cbmc_km.reschedules == 0U),
			 "no thread is woken and the scheduler is not invoked");
}

/*
 * k_heap_calloc() allocates memory for a number of elements and clears it. It
 * fails without calling the heap if the size cannot be represented.
 */
void proof_k_heap_calloc(void)
{
	k_timeout_t timeout = {.ticks = nondet_ticks()};
	size_t num = nondet_size();
	size_t size = nondet_size();
	struct block before;
	bool irq_locked;
	bool fits;
	void *ret;

	heap_setup();
	irq_locked = cbmc_km.irq_locked;
	before = block;
	fits = !size_mul_overflow(num, size, &calls.bytes);
	calls.aligned = false;
	calls.align = 0U;

	/*
	 * A product of two arbitrary sizes is out of reach of the solver: element sizes
	 * that are a power of two, which includes every overflow, and small values.
	 */
	__CPROVER_assume(IS_POWER_OF_TWO(size) || ((num <= BLOCK_SIZE) && (size <= BLOCK_SIZE)));
	__CPROVER_assume(!arch_is_in_isr() || K_TIMEOUT_EQ(timeout, K_NO_WAIT));

	ret = k_heap_calloc(&heap, num, size, timeout);

	__CPROVER_assert(none_woken() && (cbmc_km.reschedules == 0U),
			 "no thread is woken and the scheduler is not invoked");

	if (!fits) {
		__CPROVER_assert(ret == NULL, "a size that cannot be represented fails");
		__CPROVER_assert((calls.allocs == 0U) && (cbmc_km.pends == 0U) &&
				 (cbmc_km.releases == 0U),
				 "the heap and the lock are not used");
		return;
	}

	check_waits(irq_locked, timeout, calls.allocs, ret == NULL);
	__CPROVER_assert(ret == calls.ret, "the result of the last attempt is returned");

	for (size_t i = 0; i < BLOCK_SIZE; i++) {
		__CPROVER_assert(block.bytes[i] ==
				 (((ret != NULL) && (i < calls.bytes)) ? 0U : before.bytes[i]),
				 "the memory allocated is cleared, and nothing else");
	}
}

/*
 * k_heap_realloc() returns the memory the heap reallocates and waits as an
 * allocation does, except for a size of zero. It wakes every waiter if the
 * call freed memory: the block was freed, moved or shrunk.
 */
void proof_k_heap_realloc(void)
{
	k_timeout_t timeout = {.ticks = nondet_ticks()};
	bool irq_locked;
	bool freed;
	void *ret;

	heap_setup();
	irq_locked = cbmc_km.irq_locked;
	calls.ptr = nondet_bool() ? &block : NULL;

	__CPROVER_assume(!arch_is_in_isr() || K_TIMEOUT_EQ(timeout, K_NO_WAIT));

	ret = k_heap_realloc(&heap, calls.ptr, calls.bytes, timeout);

	check_waits(irq_locked, timeout, calls.reallocs, (ret == NULL) && (calls.bytes != 0U));
	__CPROVER_assert(ret == calls.ret, "the result of the last attempt is returned");
	__CPROVER_assert((calls.bytes != 0U) || (cbmc_km.pends == 0U),
			 "a reallocation to no memory does not wait");
	__CPROVER_assert((calls.allocs == 0U) && (calls.frees == 0U),
			 "the heap is only asked to reallocate");

	if (calls.ptr == NULL) {
		freed = false;
		__CPROVER_assert(calls.usable_sizes == 0U, "no size is asked for without a block");
	} else if ((calls.bytes == 0U) || ((ret != NULL) && (ret != calls.ptr))) {
		freed = true;
		__CPROVER_assert(calls.usable_sizes == 1U,
				 "the size of the block is asked for once");
	} else if ((ret == calls.ptr) && (calls.bytes < calls.usable_size[0])) {
		freed = calls.usable_size[1] < calls.usable_size[0];
		__CPROVER_assert(calls.usable_sizes == 2U,
				 "the size of a block kept in place is asked for again");
	} else {
		freed = false;
		__CPROVER_assert(calls.usable_sizes == 1U,
				 "the size of the block is asked for once");
	}

	if (freed) {
		__CPROVER_assert(all_woken(), "every waiter is woken when memory was freed");
		__CPROVER_assert(cbmc_km.reschedules == ((n_waiters != 0U) ? 1U : 0U),
				 "the scheduler is invoked if a thread was woken");
	} else {
		__CPROVER_assert(none_woken() && (cbmc_km.reschedules == 0U),
				 "no thread is woken and the scheduler is not invoked");
	}
}

/*
 * k_heap_free() frees the memory and wakes every waiter.
 */
void proof_k_heap_free(void)
{
	void *mem = nondet_bool() ? &block : NULL;
	bool irq_locked;

	heap_setup();
	irq_locked = cbmc_km.irq_locked;

	k_heap_free(&heap, mem);

	__CPROVER_assert((calls.frees == 1U) && (calls.mem == mem) && !calls.unlocked &&
			 !calls.differs,
			 "the memory is freed once, with the lock held");
	__CPROVER_assert((calls.allocs == 0U) && (calls.reallocs == 0U), "nothing is allocated");
	__CPROVER_assert(all_woken(), "every waiter is woken");
	__CPROVER_assert(cbmc_km.reschedules == ((n_waiters != 0U) ? 1U : 0U),
			 "the scheduler is invoked if a thread was woken");
	__CPROVER_assert((cbmc_km.irq_locked == irq_locked) &&
			 (cbmc_km.releases == (irq_locked ? 0U : 1U)),
			 "the lock is dropped once unless the caller holds it");
	__CPROVER_assert(cbmc_km.pends == 0U, "the caller does not pend");
}

/*
 * Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief CBMC proofs for the kernel memory slab, kernel/mem_slab.c.
 *
 * Each proof_*() function starts from an arbitrary memory slab that satisfies
 * the slab invariant, calls one API function with arbitrary arguments and
 * asserts the resulting free list, the block handed out or taken back, the
 * return value and the scheduler requests.
 *
 * Slab invariant: the free list links distinct blocks of the buffer in any
 * order, the used count is the number of blocks that are not on the list, and
 * threads wait only while the list is empty.
 *
 * Slabs of up to MAX_BLOCKS blocks of one or two words are covered.
 */

#include <errno.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/dlist.h>
#include <zephyr/sys/math_extras.h>
#include <zephyr/sys/mem_stats.h>
#include <zephyr/sys/minmax.h>
#include <zephyr/sys/util.h>
#include <ksched.h>
#include <wait_q.h>

#include "cbmc_kernel_model.h"

#define WORD_SIZE       sizeof(void *)
#define MAX_BLOCKS      3U
#define MAX_BLOCK_WORDS 2U
#define BUFFER_WORDS    (MAX_BLOCKS * MAX_BLOCK_WORDS)

/* Operations per run of the sequence proof. */
#define SEQUENCE_STEPS 4

/* Blocks in the order of a free list. */
struct block_list {
	size_t n;
	size_t block[MAX_BLOCKS];
};

static struct k_mem_slab slab;
static struct k_thread current;
CBMC_WAITERS_DEFINE(waiters);

/* The buffer is an array of words: a block is word aligned and starts with the list link. */
static void *buffer[BUFFER_WORDS];

/* Slab before the call. */
static struct {
	struct k_mem_slab_info info;
	bool two_words;
	struct block_list free;
	size_t n_waiters;
	void *buffer[BUFFER_WORDS];
} before;

/* Slab the call left behind when it dropped the lock. */
static struct {
	bool valid;
	char *free_list;
	uint32_t num_used;
	char *free_list_after;
	uint32_t num_used_after;
} released;

/* Block the current thread is handed while it pends. */
static void *handed;

/* First word of a block. */
static size_t block_word(size_t block)
{
	return before.two_words ? (2U * block) : block;
}

static char *block_ptr(size_t block)
{
	return (char *)&buffer[block_word(block)];
}

/* The free list links exactly the given blocks, in order. */
static bool free_list_is(const char *head, const struct block_list *list)
{
	const char *p = head;

	for (size_t i = 0; i < MAX_BLOCKS; i++) {
		if (i < list->n) {
			if (p != block_ptr(list->block[i])) {
				return false;
			}
			p = *(char *const *)p;
		}
	}

	return p == NULL;
}

static bool on_list(const struct block_list *list, size_t block)
{
	for (size_t i = 0; i < MAX_BLOCKS; i++) {
		if ((i < list->n) && (list->block[i] == block)) {
			return true;
		}
	}

	return false;
}

/* No word of the buffer changed except the given one. */
static bool buffer_unchanged_except(size_t word)
{
	for (size_t i = 0; i < BUFFER_WORDS; i++) {
		if ((i != word) && (buffer[i] != before.buffer[i])) {
			return false;
		}
	}

	return true;
}

/*
 * Other contexts run once the lock is dropped. Record the slab the call
 * produced and replace it with an arbitrary one, so that a proof fails if the
 * call depends on the slab after dropping the lock.
 */
static void slab_released(void)
{
	released.valid = true;
	released.free_list = slab.free_list;
	released.num_used = slab.info.num_used;

	slab.free_list = NULL;
	slab.info.num_used = nondet_uint();
	released.free_list_after = slab.free_list;
	released.num_used_after = slab.info.num_used;
}

/* The caller waits. A context that frees a block hands it an arbitrary one. */
static void caller_pended(void)
{
	size_t block = nondet_size();

	slab_released();

	__CPROVER_assume(block < before.info.num_blocks);
	handed = block_ptr(block);
	current.base.swap_data = handed;
}

/* Set up an arbitrary memory slab meeting the invariant. */
static void slab_setup(void)
{
	uint32_t num_blocks = nondet_uint();
	size_t n_waiters = nondet_size();
	struct block_list free;

	cbmc_kernel_model_init(slab_released);
	cbmc_km.on_pend = caller_pended;
	released.valid = false;
	handed = NULL;

	__CPROVER_havoc_object(&current);
	_kernel.cpus[0].current = &current;

	free.n = nondet_size();
	__CPROVER_assume(num_blocks <= MAX_BLOCKS);
	__CPROVER_assume(free.n <= num_blocks);
	__CPROVER_assume(n_waiters <= CBMC_MAX_WAITERS);
	__CPROVER_assume((n_waiters == 0U) || (free.n == 0U));
	for (size_t i = 0; i < MAX_BLOCKS; i++) {
		free.block[i] = nondet_size();
		__CPROVER_assume(free.block[i] < MAX_BLOCKS);
		if (i < free.n) {
			__CPROVER_assume(free.block[i] < num_blocks);
			for (size_t j = 0; j < i; j++) {
				__CPROVER_assume(free.block[j] != free.block[i]);
			}
		}
	}

	before.two_words = nondet_bool();
	before.free = free;
	before.n_waiters = n_waiters;

	__CPROVER_havoc_object(&slab);
	__CPROVER_havoc_object(&buffer);
	z_waitq_init(&slab.wait_q);
	cbmc_waitq_fill(&slab.wait_q, waiters, n_waiters);

	slab.buffer = (char *)buffer;
	slab.info.num_blocks = num_blocks;
	slab.info.block_size = (before.two_words ? 2U : 1U) * WORD_SIZE;
	slab.info.num_used = num_blocks - (uint32_t)free.n;
#ifdef CONFIG_MEM_SLAB_TRACE_MAX_UTILIZATION
	__CPROVER_assume((slab.info.max_used >= slab.info.num_used) &&
			 (slab.info.max_used <= num_blocks));
#endif
	slab.free_list = NULL;
	for (size_t i = MAX_BLOCKS; i > 0U; i--) {
		if ((i - 1U) < free.n) {
			char *block = block_ptr(free.block[i - 1U]);

			*(char **)block = slab.free_list;
			slab.free_list = block;
		}
	}

	before.info = slab.info;
	for (size_t i = 0; i < BUFFER_WORDS; i++) {
		before.buffer[i] = buffer[i];
	}
}

/*
 * Check how the call handled the lock: dropped exactly once if the caller did
 * not hold it, never otherwise, and with no write to the slab afterwards.
 * Leave the slab the call produced in place.
 */
static void slab_result(bool irq_locked)
{
	__CPROVER_assert(cbmc_km.irq_locked == irq_locked, "the interrupt lock state is restored");
	__CPROVER_assert(cbmc_km.releases == (irq_locked ? 0U : 1U),
			 "the lock is dropped once unless the caller holds it");

	if (!released.valid) {
		return;
	}

	__CPROVER_assert((slab.free_list == released.free_list_after) &&
			 (slab.info.num_used == released.num_used_after),
			 "the slab is not written after the lock is dropped");

	slab.free_list = released.free_list;
	slab.info.num_used = released.num_used;
}

/* The geometry of the slab and its waiters from the given one on are those before the call. */
static bool slab_unchanged(size_t first_waiter)
{
	return (slab.buffer == (char *)buffer) &&
	       (slab.info.num_blocks == before.info.num_blocks) &&
	       (slab.info.block_size == before.info.block_size) &&
	       cbmc_waitq_is(&slab.wait_q, &waiters[first_waiter],
			     before.n_waiters - first_waiter);
}

/* The used count is the number of blocks that are not on the given list. */
static bool used_matches(const struct block_list *list)
{
	return slab.info.num_used == (before.info.num_blocks - (uint32_t)list->n);
}

/*
 * k_mem_slab_init() rejects a block size that is zero or not a multiple of the
 * word size and a buffer whose size or end address overflows. Otherwise it
 * produces a slab with no waiters whose free list holds every block of the
 * buffer, lowest address first.
 */
void proof_k_mem_slab_init(void)
{
	size_t block_size = nondet_size();
	uint32_t num_blocks = nondet_uint();
	bool misaligned = (block_size == 0U) || ((block_size & (WORD_SIZE - 1U)) != 0U);
	size_t size;
	size_t end;
	bool overflow = size_mul_overflow(block_size, num_blocks, &size) ||
			size_add_overflow((size_t)(uintptr_t)buffer, size, &end);
	struct block_list all;
	int ret;

	/*
	 * API precondition: the buffer holds the blocks. A product of two
	 * arbitrary sizes is out of reach of the solver, so sizes that
	 * overflow are covered for block sizes that are a power of two.
	 */
	__CPROVER_assume(misaligned || (IS_POWER_OF_TWO(block_size) && overflow) ||
			 ((block_size <= (MAX_BLOCK_WORDS * WORD_SIZE)) &&
			  (num_blocks <= MAX_BLOCKS)));

	cbmc_kernel_model_init(NULL);
	__CPROVER_havoc_object(&slab);
	__CPROVER_havoc_object(&buffer);

	ret = k_mem_slab_init(&slab, buffer, block_size, num_blocks);

	if (misaligned || overflow) {
		__CPROVER_assert(ret == -EINVAL, "an invalid block size or buffer is rejected");
		return;
	}

	before.two_words = block_size == (2U * WORD_SIZE);
	all.n = num_blocks;
	for (size_t i = 0; i < MAX_BLOCKS; i++) {
		all.block[i] = i;
	}

	__CPROVER_assert(ret == 0, "a valid slab is accepted");
	__CPROVER_assert((slab.buffer == (char *)buffer) && (slab.info.num_blocks == num_blocks) &&
			 (slab.info.block_size == block_size),
			 "the slab uses the given buffer and block size");
	__CPROVER_assert(free_list_is(slab.free_list, &all),
			 "every block is free, lowest address first");
	__CPROVER_assert(slab.info.num_used == 0U, "no block is used");
#ifdef CONFIG_MEM_SLAB_TRACE_MAX_UTILIZATION
	__CPROVER_assert(slab.info.max_used == 0U, "no block was ever used");
#endif
	__CPROVER_assert(cbmc_waitq_is(&slab.wait_q, waiters, 0), "no thread waits");
}

/*
 * k_mem_slab_alloc() hands out the first block of the free list. With no free
 * block it returns -ENOMEM without waiting if the timeout is K_NO_WAIT, and
 * otherwise pends the caller and returns the block it is handed or the error
 * of the wait.
 */
void proof_k_mem_slab_alloc(void)
{
	k_timeout_t timeout = {.ticks = nondet_ticks()};
	void *mem_before;
	void *mem;
	bool irq_locked;
	int ret;

	slab_setup();
	irq_locked = cbmc_km.irq_locked;
	__CPROVER_havoc_object(&mem);
	mem_before = mem;

	/* API precondition: only K_NO_WAIT is allowed in an ISR. */
	__CPROVER_assume(!arch_is_in_isr() || K_TIMEOUT_EQ(timeout, K_NO_WAIT));

	ret = k_mem_slab_alloc(&slab, &mem, timeout);

	slab_result(irq_locked);

	__CPROVER_assert(slab_unchanged(0), "the geometry and the waiters are unchanged");
	__CPROVER_assert(buffer_unchanged_except(BUFFER_WORDS), "no block is written");
	__CPROVER_assert((cbmc_km.readied == 0U) && (cbmc_km.reschedules == 0U),
			 "no thread is readied and the scheduler is not invoked");

	if (before.free.n > 0U) {
		struct block_list rest = {.n = before.free.n - 1U};

		for (size_t i = 0; (i + 1U) < MAX_BLOCKS; i++) {
			rest.block[i] = before.free.block[i + 1U];
		}

		__CPROVER_assert(ret == 0, "a free block is allocated");
		__CPROVER_assert(mem == block_ptr(before.free.block[0]),
				 "the first block of the free list is handed out");
		__CPROVER_assert(free_list_is(slab.free_list, &rest),
				 "the other free blocks stay on the list in order");
		__CPROVER_assert(used_matches(&rest), "the block is counted as used");
#ifdef CONFIG_MEM_SLAB_TRACE_MAX_UTILIZATION
		__CPROVER_assert(slab.info.max_used ==
				 max(before.info.max_used, slab.info.num_used),
				 "the highest used count is kept");
#endif
		__CPROVER_assert(cbmc_km.pends == 0U, "the caller does not pend");
		return;
	}

	__CPROVER_assert((slab.free_list == NULL) && used_matches(&before.free),
			 "the slab stays without a free block");

	if (K_TIMEOUT_EQ(timeout, K_NO_WAIT)) {
		__CPROVER_assert(ret == -ENOMEM, "a block that is not free is not waited for");
		__CPROVER_assert(mem == NULL, "no block is handed out");
		__CPROVER_assert(cbmc_km.pends == 0U, "the caller does not pend");
	} else {
		__CPROVER_assert((cbmc_km.pends == 1U) && (cbmc_km.pend_wait_q == &slab.wait_q) &&
				 K_TIMEOUT_EQ(cbmc_km.pend_timeout, timeout),
				 "the caller pends on the slab with the given timeout");
		__CPROVER_assert(ret == cbmc_km.pend_ret, "the result of the wait is returned");
		__CPROVER_assert(mem == ((ret == 0) ? handed : mem_before),
				 "the block the caller is handed is returned, if any");
	}
}

/*
 * k_mem_slab_free() hands the block to the first waiter if there is one, and
 * otherwise puts it at the head of the free list.
 */
void proof_k_mem_slab_free(void)
{
	size_t block = nondet_size();
	bool irq_locked;
	void *mem;

	slab_setup();
	irq_locked = cbmc_km.irq_locked;

	/* API precondition: the block was allocated from the slab and not freed since. */
	__CPROVER_assume((block < before.info.num_blocks) && !on_list(&before.free, block));
	mem = block_ptr(block);

	k_mem_slab_free(&slab, mem);

	slab_result(irq_locked);

	__CPROVER_assert(cbmc_km.pends == 0U, "the caller does not pend");

	if (before.n_waiters > 0U) {
		__CPROVER_assert((cbmc_km.readied == 1U) && (cbmc_km.ready[0] == waiters[0]) &&
				 cbmc_thread_woken_with(waiters[0], 0),
				 "exactly the first waiter is woken");
		__CPROVER_assert(waiters[0]->base.swap_data == mem,
				 "the first waiter is handed the block");
		__CPROVER_assert(slab_unchanged(1), "the other waiters keep waiting in order");
		__CPROVER_assert((slab.free_list == NULL) && used_matches(&before.free),
				 "the block stays used");
		__CPROVER_assert(buffer_unchanged_except(BUFFER_WORDS), "no block is written");
		__CPROVER_assert(cbmc_km.reschedules == 1U, "the scheduler is invoked");
	} else {
		struct block_list list = {.n = before.free.n + 1U, .block = {block}};

		for (size_t i = 0; (i + 1U) < MAX_BLOCKS; i++) {
			list.block[i + 1U] = before.free.block[i];
		}

		__CPROVER_assert(free_list_is(slab.free_list, &list),
				 "the block is put at the head of the free list");
		__CPROVER_assert(used_matches(&list), "the block is no longer counted as used");
		__CPROVER_assert(buffer_unchanged_except(block_word(block)),
				 "only the link of the block is written");
		__CPROVER_assert(slab_unchanged(0),
				 "the geometry is unchanged and no thread waits");
		__CPROVER_assert((cbmc_km.readied == 0U) && (cbmc_km.reschedules == 0U),
				 "no thread is readied and the scheduler is not invoked");
	}
}

/*
 * k_mem_slab_runtime_stats_get() reports the bytes of the used and of the free
 * blocks and has no other effect.
 */
void proof_k_mem_slab_runtime_stats_get(void)
{
	struct sys_memory_stats stats;
	bool irq_locked;
	int ret;

	slab_setup();
	irq_locked = cbmc_km.irq_locked;
	__CPROVER_havoc_object(&stats);

	__CPROVER_assert(k_mem_slab_runtime_stats_get(NULL, &stats) == -EINVAL,
			 "a missing slab is rejected");
	__CPROVER_assert(k_mem_slab_runtime_stats_get(&slab, NULL) == -EINVAL,
			 "a missing result is rejected");
	__CPROVER_assert(cbmc_km.releases == 0U, "a rejected call does not use the lock");

	ret = k_mem_slab_runtime_stats_get(&slab, &stats);

	slab_result(irq_locked);

	__CPROVER_assert(ret == 0, "the statistics are reported");
	__CPROVER_assert(stats.allocated_bytes ==
			 ((before.info.num_blocks - before.free.n) * before.info.block_size),
			 "the bytes of the used blocks are reported");
	__CPROVER_assert(stats.free_bytes == (before.free.n * before.info.block_size),
			 "the bytes of the free blocks are reported");
#ifdef CONFIG_MEM_SLAB_TRACE_MAX_UTILIZATION
	__CPROVER_assert(stats.max_allocated_bytes ==
			 (before.info.max_used * before.info.block_size),
			 "the bytes of the highest used count are reported");
#else
	__CPROVER_assert(stats.max_allocated_bytes == 0U, "no highest used count is reported");
#endif
	__CPROVER_assert(free_list_is(slab.free_list, &before.free) &&
			 used_matches(&before.free) && slab_unchanged(0) &&
			 buffer_unchanged_except(BUFFER_WORDS),
			 "the slab is unchanged");
}

/*
 * From initialization on, any sequence of non-blocking allocations and frees
 * by a single context hands out each block to one owner at a time, and fails
 * to allocate exactly when every block is used.
 */
void proof_k_mem_slab_sequence(void)
{
	uint32_t num_blocks = nondet_uint();
	bool used[MAX_BLOCKS] = {false};
	uint32_t num_used = 0U;

	__CPROVER_assume(num_blocks <= MAX_BLOCKS);
	before.two_words = nondet_bool();

	cbmc_kernel_model_init(NULL);
	__CPROVER_havoc_object(&current);
	_kernel.cpus[0].current = &current;
	__CPROVER_havoc_object(&slab);
	__CPROVER_havoc_object(&buffer);

	__CPROVER_assume(k_mem_slab_init(&slab, buffer, (before.two_words ? 2U : 1U) * WORD_SIZE,
					 num_blocks) == 0);

	for (size_t step = 0; step < SEQUENCE_STEPS; step++) {
		size_t block = nondet_size();
		void *mem;
		int ret;

		__CPROVER_assume(block < MAX_BLOCKS);

		if (nondet_bool()) {
			ret = k_mem_slab_alloc(&slab, &mem, K_NO_WAIT);

			if (num_used == num_blocks) {
				__CPROVER_assert((ret == -ENOMEM) && (mem == NULL),
						 "no block is handed out when all are used");
			} else {
				size_t got = MAX_BLOCKS;

				for (size_t i = 0; i < MAX_BLOCKS; i++) {
					if (mem == block_ptr(i)) {
						got = i;
					}
				}

				__CPROVER_assert(ret == 0,
						 "a block is handed out while one is free");
				__CPROVER_assert((got < num_blocks) && !used[got],
						 "the block handed out is one that is not used");
				if (got < MAX_BLOCKS) {
					used[got] = true;
				}
				num_used++;
			}
		} else if (used[block]) {
			k_mem_slab_free(&slab, block_ptr(block));
			used[block] = false;
			num_used--;
		}

		__CPROVER_assert(k_mem_slab_num_used_get(&slab) == num_used,
				 "the used count is the number of blocks handed out");
		__CPROVER_assert(k_mem_slab_num_free_get(&slab) == (num_blocks - num_used),
				 "the free count is the number of the other blocks");
	}

	__CPROVER_assert((cbmc_km.pends == 0U) && (cbmc_km.readied == 0U),
			 "no thread pends or is readied");
}

/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/ztest.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/arch/hexagon/hvx.h>

#define VEC_WORDS   32U
#define NUM_VREGS   32U
#define NUM_QREGS   4U
#ifdef HEXAGON_HVX_QFEXT
/* Followed by the qfext bits of each V register */
#define DUMP_VECS   (NUM_VREGS + NUM_QREGS + NUM_VREGS)
#else
#define DUMP_VECS   (NUM_VREGS + NUM_QREGS)
#endif
#define DUMP_WORDS  (DUMP_VECS * VEC_WORDS)
#define MAX_CONTEXTS 8U
/* More HVX threads than contexts, so some get saved and restored */
#define EXTRA_THREADS 2U
#define MAX_THREADS  (MAX_CONTEXTS + EXTRA_THREADS)
#define STACK_SIZE  2048U
#define ITERATIONS  32U

#define PRIO_LOW  K_PRIO_PREEMPT(6)
#define PRIO_MID  K_PRIO_PREEMPT(5)
#define PRIO_HIGH K_PRIO_PREEMPT(4)

void hvx_test_fill(uint32_t seed);
void hvx_test_dump(uint32_t *buf);

static K_THREAD_STACK_ARRAY_DEFINE(stacks, MAX_THREADS, STACK_SIZE);
static struct k_thread threads[MAX_THREADS];
static uint32_t dumps[MAX_THREADS][DUMP_WORDS] __aligned(128);
static atomic_t failures;

static uint32_t make_seed(uint32_t id, uint32_t iter)
{
	return ((id + 1U) * 0x01030507U) ^ (iter * 0x00110011U) ^ 0x5a000000U;
}

/* Check a dump against hvx_test_fill(seed). */
static bool dump_matches(const uint32_t *buf, uint32_t seed)
{
	const uint8_t *q = (const uint8_t *)&buf[32U * VEC_WORDS];

	for (uint32_t v = 0U; v < 32U; v++) {
		for (uint32_t w = 0U; w < VEC_WORDS; w++) {
			if (buf[(v * VEC_WORDS) + w] != (seed + v)) {
				printk("V%u word %u: 0x%08x, expected 0x%08x\n", v, w,
				       buf[(v * VEC_WORDS) + w], seed + v);
				return false;
			}
		}
	}

	for (uint32_t j = 0U; j < 4U; j++) {
		for (uint32_t b = 0U; b < (VEC_WORDS * 4U); b++) {
			uint8_t seed_byte = (uint8_t)(seed >> (8U * (b % 4U)));
			uint8_t expected = ((seed_byte & BIT(j)) != 0U) ? 0xffU : 0U;

			if (q[(j * VEC_WORDS * 4U) + b] != expected) {
				printk("Q%u byte %u: 0x%02x, expected 0x%02x\n", j, b,
				       q[(j * VEC_WORDS * 4U) + b], expected);
				return false;
			}
		}
	}

#ifdef HEXAGON_HVX_QFEXT
	const size_t vec_bytes = VEC_WORDS * sizeof(uint32_t);
	const uint8_t *qfext = &q[NUM_QREGS * vec_bytes];
	/* V31 has the qfext bits of V30 */
	const uint32_t last_src = NUM_VREGS - 2U;

	for (uint32_t v = 0U; v < NUM_VREGS; v++) {
		uint32_t src = MIN(v, last_src);

		for (size_t b = 0U; b < vec_bytes; b++) {
			uint32_t shift = BITS_PER_BYTE * (b % sizeof(uint32_t));
			uint8_t src_byte = (uint8_t)((seed + src) >> shift);
			bool set = (src_byte & BIT(src % BITS_PER_BYTE)) != 0U;
			uint8_t expected = set ? 0xffU : 0U;

			if (qfext[(v * vec_bytes) + b] != expected) {
				printk("V%u qfext byte %zu: 0x%02x, expected 0x%02x\n", v, b,
				       qfext[(v * vec_bytes) + b], expected);
				return false;
			}
		}
	}
#endif

	return true;
}

static bool dump_is_zero(const uint32_t *buf)
{
	for (uint32_t i = 0U; i < DUMP_WORDS; i++) {
		if (buf[i] != 0U) {
			printk("word %u: 0x%08x, expected 0\n", i, buf[i]);
			return false;
		}
	}

	return true;
}

static void check(uint32_t id, uint32_t seed)
{
	hvx_test_dump(dumps[id]);
	if (!dump_matches(dumps[id], seed)) {
		printk("thread %u: HVX state lost\n", id);
		atomic_inc(&failures);
	}
}

static void start(uint32_t id, k_thread_entry_t entry, void *p2, int prio)
{
	k_thread_create(&threads[id], stacks[id], STACK_SIZE, entry, UINT_TO_POINTER(id), p2,
			NULL, prio, 0, K_NO_WAIT);
}

static void join_all(uint32_t count)
{
	for (uint32_t id = 0U; id < count; id++) {
		zassert_ok(k_thread_join(&threads[id], K_FOREVER));
	}
}

static uint32_t owner_slots(void)
{
	return hexagon_hvx_contexts() + EXTRA_THREADS;
}

ZTEST(hexagon_hvx, test_contexts)
{
	zassert_between_inclusive(hexagon_hvx_contexts(), 1U, MAX_CONTEXTS);
}

ZTEST(hexagon_hvx, test_release_discards_state)
{
	static uint32_t buf[DUMP_WORDS] __aligned(128);
	uint32_t seed = make_seed(MAX_THREADS, 0U);

	hvx_test_fill(seed);
	hvx_test_dump(buf);
	zassert_true(dump_matches(buf, seed));

	zassert_ok(hexagon_hvx_release());
	hvx_test_dump(buf);
	zassert_true(dump_is_zero(buf), "state survived release");
}

static void fill_and_exit(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	hvx_test_fill(make_seed(POINTER_TO_UINT(p1), 0U));
	/* Keep the context until every thread has one. */
	k_yield();
}

static void dump_first(void *p1, void *p2, void *p3)
{
	uint32_t id = POINTER_TO_UINT(p1);

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	hvx_test_dump(dumps[id]);
	if (!dump_is_zero(dumps[id])) {
		atomic_inc(&failures);
	}
	k_yield();
}

/* A context taken over from an exited thread reads as zero. */
ZTEST(hexagon_hvx, test_fresh_context_is_zero)
{
	uint32_t n = hexagon_hvx_contexts();

	for (uint32_t id = 0U; id < n; id++) {
		start(id, fill_and_exit, NULL, PRIO_MID);
	}
	join_all(n);

	for (uint32_t id = 0U; id < n; id++) {
		start(id, dump_first, NULL, PRIO_MID);
	}
	join_all(n);

	zassert_equal(atomic_get(&failures), 0);
}

static void yield_worker(void *p1, void *p2, void *p3)
{
	uint32_t id = POINTER_TO_UINT(p1);

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	for (uint32_t iter = 0U; iter < ITERATIONS; iter++) {
		uint32_t seed = make_seed(id, iter);

		hvx_test_fill(seed);
		k_yield();
		check(id, seed);
	}
}

/* More HVX threads than contexts: state survives eviction. */
ZTEST(hexagon_hvx, test_yield_isolation)
{
	uint32_t n = owner_slots();

	zassert_true(n > hexagon_hvx_contexts(), "need more threads than contexts");

	for (uint32_t id = 0U; id < n; id++) {
		start(id, yield_worker, NULL, PRIO_MID);
	}
	join_all(n);

	zassert_equal(atomic_get(&failures), 0);
}

static void holder(void *p1, void *p2, void *p3)
{
	uint32_t id = POINTER_TO_UINT(p1);
	uint32_t seed = make_seed(id, 1U);

	ARG_UNUSED(p3);

	hvx_test_fill(seed);
	k_sem_take(p2, K_FOREVER);
	check(id, seed);
}

static void spinner(void *p1, void *p2, void *p3)
{
	uint32_t id = POINTER_TO_UINT(p1);
	uint32_t seed = make_seed(id, 2U);

	ARG_UNUSED(p3);

	hvx_test_fill(seed);
	while (atomic_get(p2) == 0) {
	}
	check(id, seed);
}

static void preempter(void *p1, void *p2, void *p3)
{
	uint32_t id = POINTER_TO_UINT(p1);
	uint32_t seed = make_seed(id, 3U);

	ARG_UNUSED(p3);

	k_msleep(5);
	hvx_test_fill(seed);
	check(id, seed);
	atomic_set(p2, 1);
}

/*
 * A thread preempted by an interrupt keeps its state while a
 * higher-priority thread takes its context or another one.
 */
ZTEST(hexagon_hvx, test_preempt_isolation)
{
	static K_SEM_DEFINE(release_holders, 0, MAX_THREADS);
	static atomic_t done;
	uint32_t holders = hexagon_hvx_contexts() - 1U;
	uint32_t id;

	atomic_clear(&done);

	for (id = 0U; id < holders; id++) {
		start(id, holder, &release_holders, PRIO_HIGH);
	}
	start(id, spinner, &done, PRIO_LOW);
	id++;
	start(id, preempter, &done, PRIO_HIGH);
	id++;

	zassert_ok(k_thread_join(&threads[holders + 1U], K_FOREVER));
	for (uint32_t i = 0U; i < holders; i++) {
		k_sem_give(&release_holders);
	}
	join_all(id);

	zassert_equal(atomic_get(&failures), 0);
}

/* HVM may not provide HVX, or may not allow hwconfig to this VM. */
static void before(void *fixture)
{
	ARG_UNUSED(fixture);

	if (hexagon_hvx_contexts() == 0U) {
		ztest_test_skip();
	}
}

static void after(void *fixture)
{
	ARG_UNUSED(fixture);

	(void)hexagon_hvx_release();
	atomic_clear(&failures);
}

ZTEST_SUITE(hexagon_hvx, NULL, NULL, before, after, NULL);

/*
 * Copyright (c) 2026 Måns Ansgariusson <mansgariusson@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>

#include "memref_testcases.h"

#define MEMREF_TEST_MAX_BLOCKS 16

void memref_test_independent_allocs(memref_test_alloc_t alloc)
{
	const size_t count = 3;
	uint32_t *mem[3];

	for (size_t i = 0; i < count; i++) {
		mem[i] = alloc();
		zassert_not_null(mem[i], "alloc %zu failed", i);
		*mem[i] = (uint32_t)(0xA5A50000u + i);
	}

	for (size_t i = 0; i < count; i++) {
		zassert_equal(*mem[i], (uint32_t)(0xA5A50000u + i),
			      "alloc %zu aliased or corrupted", i);
		memref_unref(mem[i]);
	}
}

void memref_test_stress_allocs(memref_test_alloc_t alloc)
{
	void *mem;
	const size_t iterations = 100;

	for (size_t i = 0; i < iterations; i++) {
		mem = alloc();
		zassert_not_null(mem, "alloc failed");
		memref_unref(mem);
	}
}

void memref_test_varied_sizes(const struct memref_backend *be, size_t align)
{
	const size_t sizes[] = {1, 3, 7, 13, 31, 64, 100, 200};
	uint8_t *mem[ARRAY_SIZE(sizes)];

	for (size_t i = 0; i < ARRAY_SIZE(sizes); i++) {
		mem[i] = memref_alloc(be, sizes[i]);
		zassert_not_null(mem[i], "alloc of %zu failed", sizes[i]);
		zassert_equal((uintptr_t)mem[i] % align, 0, "payload of %zu not aligned to %zu",
			      sizes[i], align);
		for (size_t j = 0; j < sizes[i]; j++) {
			mem[i][j] = (uint8_t)(i + j);
		}
	}

	for (size_t i = 0; i < ARRAY_SIZE(sizes); i++) {
		for (size_t j = 0; j < sizes[i]; j++) {
			zassert_equal(mem[i][j], (uint8_t)(i + j), "alloc of %zu corrupted at %zu",
				      sizes[i], j);
		}
		memref_unref(mem[i]);
	}
}

void memref_test_payload_rw(memref_test_alloc_t alloc)
{
	uint8_t *mem;
	const size_t len = 16;

	mem = alloc();
	zassert_not_null(mem, "alloc failed");

	for (size_t i = 0; i < len; i++) {
		mem[i] = (uint8_t)(i + 1);
	}
	for (size_t i = 0; i < len; i++) {
		zassert_equal(mem[i], (uint8_t)(i + 1), "payload corrupted at %zu", i);
	}

	memref_unref(mem);
}

void memref_test_exhaustion(memref_test_alloc_t alloc, size_t capacity)
{
	void *mem[MEMREF_TEST_MAX_BLOCKS];

	zassert_true(capacity <= MEMREF_TEST_MAX_BLOCKS, "capacity too large for test");

	for (size_t i = 0; i < capacity; i++) {
		mem[i] = alloc();
		zassert_not_null(mem[i], "alloc %zu failed before exhaustion", i);
	}

	zassert_is_null(alloc(), "alloc succeeded past capacity");

	memref_unref(mem[0]);
	mem[0] = alloc();
	zassert_not_null(mem[0], "alloc failed after freeing a block");

	for (size_t i = 0; i < capacity; i++) {
		memref_unref(mem[i]);
	}
}

void memref_test_full_reuse(memref_test_alloc_t alloc, size_t capacity, size_t align)
{
	void *mem[MEMREF_TEST_MAX_BLOCKS];

	zassert_true(capacity <= MEMREF_TEST_MAX_BLOCKS, "capacity too large for test");

	for (size_t round = 0; round < 2; round++) {
		for (size_t i = 0; i < capacity; i++) {
			mem[i] = alloc();
			zassert_not_null(mem[i], "round %zu alloc %zu failed", round, i);
			zassert_equal((uintptr_t)mem[i] % align, 0,
				      "round %zu block %zu not aligned to %zu", round, i, align);
		}
		for (size_t i = 0; i < capacity; i++) {
			memref_unref(mem[i]);
		}
	}
}

static void *core_alloc(void)
{
	return memref_alloc(&mempool_backend, sizeof(uint32_t));
}

static void *core_alloc_cb(memref_destroy_cb_t destroy)
{
#ifdef CONFIG_MEMREF_DESTROY_CB
	return memref_alloc_with_destroy(&mempool_backend, sizeof(uint32_t), destroy);
#else
	ARG_UNUSED(destroy);

	return NULL;
#endif
}

static void *core_block_alloc_cb(memref_destroy_cb_t destroy)
{
#ifdef CONFIG_MEMREF_DESTROY_CB
	return memref_block_alloc_with_destroy(&memslab_backend, destroy);
#else
	ARG_UNUSED(destroy);

	return NULL;
#endif
}

ZTEST_SUITE(memref_core, NULL, NULL, NULL, NULL, NULL);

ZTEST(memref_core, test_alloc_overflow)
{
	zassert_is_null(memref_alloc(&mempool_backend, SIZE_MAX), "alloc overflow not rejected");
}

ZTEST(memref_core, test_zero_size_alloc)
{
	zassert_is_null(memref_alloc(&mempool_backend, 0), "zero size alloc not rejected");
}

ZTEST(memref_core, test_drop)
{
	const uint32_t pattern = 0xA5A5A5A5U;
	uint32_t *mem;
	uint32_t *ref;

	mem = core_alloc();
	zassert_not_null(mem, "alloc failed");
	*mem = pattern;

	ref = memref_ref(mem);
	zassert_equal_ptr(ref, mem, "memref_ref returned a different pointer");

	memref_drop(ref);
	zassert_is_null(ref, "memref_drop did not clear the variable");
	zassert_equal(*mem, pattern, "payload changed while a reference remains");

	memref_drop(mem);
	zassert_is_null(mem, "memref_drop did not clear the last reference");

	memref_drop(mem);
	zassert_is_null(mem, "memref_drop on NULL changed the variable");
}

ZTEST(memref_core, test_take)
{
	const uint32_t pattern = 0xA5A5A5A5U;
	uint32_t *mem;
	uint32_t *taken;

	mem = core_alloc();
	zassert_not_null(mem, "alloc failed");
	*mem = pattern;

	taken = memref_take(mem);
	zassert_is_null(mem, "memref_take did not clear the variable");
	zassert_not_null(taken, "memref_take returned NULL");
	zassert_equal(*taken, pattern, "payload changed after memref_take");

	zassert_is_null(memref_take(mem), "memref_take on NULL did not return NULL");
	zassert_is_null(mem, "memref_take on NULL changed the variable");

	memref_drop(taken);
}

ZTEST(memref_core, test_take_single_eval)
{
	void *mem[2];
	void *taken;
	size_t i = 0;

	mem[0] = core_alloc();
	mem[1] = core_alloc();
	zassert_not_null(mem[0], "first alloc failed");
	zassert_not_null(mem[1], "second alloc failed");

	taken = memref_take(mem[i++]);
	zassert_equal(i, 1U, "memref_take evaluated its argument %zu times", i);
	zassert_is_null(mem[0], "memref_take did not clear the variable");
	zassert_not_null(mem[1], "memref_take cleared the wrong variable");
	zassert_not_null(taken, "memref_take returned NULL");

	memref_drop(taken);
	memref_drop(mem[1]);
}

static void *destroyed_ptr;

static void record_destroy(void *ptr)
{
	destroyed_ptr = ptr;
}

static int destroy_count;

static void count_destroy(void *ptr)
{
	ARG_UNUSED(ptr);

	destroy_count++;
}

static void destroy_pointer_identity(void *(*alloc_cb)(memref_destroy_cb_t destroy))
{
	void *mem;

	destroyed_ptr = NULL;
	mem = alloc_cb(record_destroy);
	zassert_not_null(mem, "alloc_cb failed");
	memref_unref(mem);
	zassert_equal(destroyed_ptr, mem, "destroy received a different pointer");
}

static void ref_depth(void *(*alloc_cb)(memref_destroy_cb_t destroy))
{
	const int depth = 5;
	void *mem;

	destroy_count = 0;
	mem = alloc_cb(count_destroy);
	zassert_not_null(mem, "alloc_cb failed");

	for (int i = 0; i < depth; i++) {
		memref_ref(mem);
	}
	for (int i = 0; i < depth; i++) {
		memref_unref(mem);
		zassert_equal(destroy_count, 0, "destroy called while refs remain");
	}

	memref_unref(mem);
	zassert_equal(destroy_count, 1, "destroy not called exactly once");
}

static void drop_releases(void *(*alloc_cb)(memref_destroy_cb_t destroy))
{
	void *mem;
	void *ref;

	destroy_count = 0;
	mem = alloc_cb(count_destroy);
	zassert_not_null(mem, "alloc_cb failed");

	ref = memref_ref(mem);
	memref_drop(ref);
	zassert_equal(destroy_count, 0, "destroy called while a reference remains");

	memref_drop(mem);
	zassert_equal(destroy_count, 1, "destroy not called exactly once");
	zassert_is_null(mem, "memref_drop did not clear the variable");
}

ZTEST(memref_core, test_destroy_pointer_identity)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_MEMREF_DESTROY_CB);
	destroy_pointer_identity(core_alloc_cb);
	destroy_pointer_identity(core_block_alloc_cb);
}

ZTEST(memref_core, test_ref_depth)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_MEMREF_DESTROY_CB);
	ref_depth(core_alloc_cb);
	ref_depth(core_block_alloc_cb);
}

ZTEST(memref_core, test_drop_releases)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_MEMREF_DESTROY_CB);
	drop_releases(core_alloc_cb);
	drop_releases(core_block_alloc_cb);
}

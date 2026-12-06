/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/objpool.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#define OBJ_COUNT   CONFIG_TEST_OBJPOOL_COUNT
#define HEAP_BACKED IS_ENABLED(CONFIG_TEST_OBJPOOL_HEAP)
#define OBJ_ALIGN   32
#define NUM_ROUNDS  100

struct test_obj {
	uint32_t id;
	uint8_t data[13];
};

struct aligned_obj {
	uint8_t data;
} __aligned(OBJ_ALIGN);

SYS_OBJPOOL_DEFINE_STATIC_CONFIGURABLE(test_pool, struct test_obj, TEST);

static void alloc_all(struct test_obj *objs[OBJ_COUNT])
{
	for (size_t i = 0; i < OBJ_COUNT; i++) {
		objs[i] = sys_objpool_zalloc(&test_pool);
		zassert_not_null(objs[i], "Allocation %zu failed", i);
	}
}

/* Allocate, mark, yield, check and free objects to interleave with another thread. */
static void alloc_free_rounds(uint32_t id)
{
	for (size_t i = 0; i < NUM_ROUNDS; i++) {
		struct test_obj *obj = sys_objpool_zalloc(&test_pool);

		zassert_not_null(obj, "Allocation failed in round %zu", i);
		zexpect_equal(obj->id, 0, "Object is not zeroed in round %zu", i);
		obj->id = id;
		k_yield();
		zexpect_equal(obj->id, id, "Object is shared in round %zu", i);
		sys_objpool_free(&test_pool, obj);
		k_yield();
	}
}

static void worker(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	alloc_free_rounds(POINTER_TO_UINT(p1));
}

static void free_all(void *fixture)
{
	struct test_obj *obj;

	ARG_UNUSED(fixture);

	SYS_OBJPOOL_FOR_EACH(&test_pool, obj) {
		sys_objpool_free(&test_pool, obj);
	}
}

/* The backing of the pool follows the Kconfig options of the template. */
ZTEST(sys_objpool, test_kconfig)
{
	zexpect_equal(sys_objpool_capacity(&test_pool), OBJ_COUNT);
	zexpect_equal(test_pool.heap, HEAP_BACKED);
	zexpect_equal(HEAP_BACKED, IS_ENABLED(CONFIG_SYS_OBJPOOL_PREFER_HEAP) ||
					   !IS_ENABLED(CONFIG_TEST_OBJPOOL_STATIC));
}

/* A pool hands out as many distinct objects as it was defined with. */
ZTEST(sys_objpool, test_alloc_until_full)
{
	struct test_obj *objs[OBJ_COUNT];

	zexpect_equal(sys_objpool_num_allocated(&test_pool), 0);

	alloc_all(objs);

	for (size_t i = 0; i < OBJ_COUNT; i++) {
		for (size_t j = i + 1; j < OBJ_COUNT; j++) {
			zexpect_not_equal(objs[i], objs[j], "Objects %zu and %zu are the same", i,
					  j);
		}
	}

	zexpect_equal(sys_objpool_num_allocated(&test_pool), OBJ_COUNT);
	zexpect_is_null(sys_objpool_alloc(&test_pool), "Allocated from a full pool");

	sys_objpool_free(&test_pool, objs[1]);
	zexpect_equal(sys_objpool_num_allocated(&test_pool), OBJ_COUNT - 1);
	zexpect_not_null(sys_objpool_alloc(&test_pool), "Freed object is not available");
}

/* sys_objpool_zalloc() zero-fills an object, also when it was used before. */
ZTEST(sys_objpool, test_zalloc)
{
	static const struct test_obj zeroed;
	struct test_obj *objs[OBJ_COUNT];

	alloc_all(objs);
	for (size_t i = 0; i < OBJ_COUNT; i++) {
		(void)memset(objs[i], 0xff, sizeof(*objs[i]));
		sys_objpool_free(&test_pool, objs[i]);
	}

	alloc_all(objs);
	for (size_t i = 0; i < OBJ_COUNT; i++) {
		zexpect_mem_equal(objs[i], &zeroed, sizeof(zeroed), "Object %zu is not zeroed", i);
	}
}

/* The index identifies an object for as long as it is allocated. */
ZTEST(sys_objpool, test_index)
{
	struct test_obj *objs[OBJ_COUNT];
	bool seen[OBJ_COUNT] = {0};
	size_t index;

	alloc_all(objs);

	for (size_t i = 0; i < OBJ_COUNT; i++) {
		index = sys_objpool_index(&test_pool, objs[i]);

		zassert_true(index < OBJ_COUNT, "Index %zu is out of range", index);
		zexpect_false(seen[index], "Index %zu is used twice", index);
		seen[index] = true;
		zexpect_equal(sys_objpool_from_index(&test_pool, index), objs[i]);
	}

	index = sys_objpool_index(&test_pool, objs[2]);
	sys_objpool_free(&test_pool, objs[2]);
	zexpect_is_null(sys_objpool_from_index(&test_pool, index), "Free object has an index");
	zexpect_is_null(sys_objpool_from_index(&test_pool, OBJ_COUNT));
}

/* Only pointers to allocated objects of the pool are accepted. */
ZTEST(sys_objpool, test_is_allocated)
{
	struct test_obj other;
	struct test_obj *obj = sys_objpool_alloc(&test_pool);

	zassert_not_null(obj);

	zexpect_true(sys_objpool_is_allocated(&test_pool, obj));
	zexpect_false(sys_objpool_is_allocated(&test_pool, NULL));
	zexpect_false(sys_objpool_is_allocated(&test_pool, &other));
	zexpect_false(sys_objpool_is_allocated(&test_pool, &obj->data[0]));

	sys_objpool_free(&test_pool, obj);
	zexpect_false(sys_objpool_is_allocated(&test_pool, obj));
}

/* The allocated objects are visited once, in index order, and can be freed while visited. */
ZTEST(sys_objpool, test_foreach)
{
	struct test_obj *objs[OBJ_COUNT];
	struct test_obj *obj;
	size_t num = 0;
	size_t last = 0;

	SYS_OBJPOOL_FOR_EACH(&test_pool, obj) {
		num++;
	}
	zexpect_equal(num, 0, "Visited %zu objects of an empty pool", num);
	zexpect_is_null(obj);

	alloc_all(objs);
	sys_objpool_free(&test_pool, objs[0]);
	sys_objpool_free(&test_pool, objs[3]);

	SYS_OBJPOOL_FOR_EACH(&test_pool, obj) {
		size_t index = sys_objpool_index(&test_pool, obj);

		zexpect_true((num == 0) || (index > last), "Index %zu visited after %zu", index,
			     last);
		zexpect_true((obj != objs[0]) && (obj != objs[3]), "Visited a free object");
		last = index;
		num++;
		sys_objpool_free(&test_pool, obj);
	}
	zexpect_equal(num, OBJ_COUNT - 2);
	zexpect_equal(sys_objpool_num_allocated(&test_pool), 0);
}

/* Objects have the alignment of their type, whatever the backing. */
ZTEST(sys_objpool, test_alignment)
{
	SYS_OBJPOOL_DEFINE_STATIC_BACKING(aligned_pool, struct aligned_obj, 3, HEAP_BACKED);
	struct aligned_obj *objs[3];

	for (size_t i = 0; i < ARRAY_SIZE(objs); i++) {
		objs[i] = sys_objpool_alloc(&aligned_pool);

		zassert_not_null(objs[i], "Allocation %zu failed", i);
		zexpect_true(IS_ALIGNED(objs[i], OBJ_ALIGN), "Object %zu at %p is misaligned", i,
			     objs[i]);
		zexpect_equal(sys_objpool_from_index(&aligned_pool,
						     sys_objpool_index(&aligned_pool, objs[i])),
			      objs[i]);
	}

	for (size_t i = 0; i < ARRAY_SIZE(objs); i++) {
		sys_objpool_free(&aligned_pool, objs[i]);
	}
	zexpect_equal(sys_objpool_num_allocated(&aligned_pool), 0);
}

/* A static array with more objects than a bitmap element tracks. */
ZTEST(sys_objpool, test_large_array)
{
	SYS_OBJPOOL_DEFINE_STATIC(large_pool, uint8_t, ATOMIC_BITS + 2);
	const size_t count = sys_objpool_capacity(&large_pool);
	uint8_t *obj;

	for (size_t i = 0; i < count; i++) {
		obj = sys_objpool_alloc(&large_pool);

		zassert_not_null(obj, "Allocation %zu failed", i);
		zexpect_equal(sys_objpool_index(&large_pool, obj), i);
	}
	zexpect_is_null(sys_objpool_alloc(&large_pool), "Allocated from a full pool");

	/* The first bitmap element stays full */
	sys_objpool_free(&large_pool, sys_objpool_from_index(&large_pool, count - 1U));
	obj = sys_objpool_alloc(&large_pool);
	zassert_not_null(obj, "Freed object is not available");
	zexpect_equal(sys_objpool_index(&large_pool, obj), count - 1U);

	sys_objpool_free(&large_pool, sys_objpool_from_index(&large_pool, 1));
	obj = sys_objpool_alloc(&large_pool);
	zassert_not_null(obj, "Freed object is not available");
	zexpect_equal(sys_objpool_index(&large_pool, obj), 1);

	SYS_OBJPOOL_FOR_EACH(&large_pool, obj) {
		sys_objpool_free(&large_pool, obj);
	}
	zexpect_equal(sys_objpool_num_allocated(&large_pool), 0);
}

/* Every instance of a structure with a pool member has its own pool. */
ZTEST(sys_objpool, test_member)
{
	struct parent {
		SYS_OBJPOOL_MEMBER(objs, struct test_obj, 2);
		uint8_t id;
	};
	static struct parent parents[2];
	struct test_obj *objs[2];
	struct test_obj *obj;
	size_t num = 0;

	objs[0] = sys_objpool_alloc(SYS_OBJPOOL_OF(&parents[0].objs));
	objs[1] = sys_objpool_alloc(SYS_OBJPOOL_OF(&parents[0].objs));
	zassert_not_null(objs[0]);
	zassert_not_null(objs[1]);
	zexpect_not_equal(objs[0], objs[1]);
	zexpect_is_null(sys_objpool_alloc(SYS_OBJPOOL_OF(&parents[0].objs)),
			"Allocated from a full pool");
	zexpect_equal(sys_objpool_capacity(SYS_OBJPOOL_OF(&parents[0].objs)), 2);

	zexpect_equal(sys_objpool_num_allocated(SYS_OBJPOOL_OF(&parents[1].objs)), 0);
	zexpect_false(sys_objpool_is_allocated(SYS_OBJPOOL_OF(&parents[1].objs), objs[0]));
	zexpect_true(sys_objpool_is_allocated(SYS_OBJPOOL_OF(&parents[0].objs), objs[0]));
	zexpect_equal(sys_objpool_from_index(SYS_OBJPOOL_OF(&parents[0].objs), 1), objs[1]);

	SYS_OBJPOOL_FOR_EACH(SYS_OBJPOOL_OF(&parents[0].objs), obj) {
		num++;
		sys_objpool_free(SYS_OBJPOOL_OF(&parents[0].objs), obj);
	}
	zexpect_equal(num, 2);
	zexpect_equal(sys_objpool_num_allocated(SYS_OBJPOOL_OF(&parents[0].objs)), 0);
}

/* A failed heap allocation leaves the pool unchanged. */
ZTEST(sys_objpool, test_heap_exhausted)
{
#if defined(CONFIG_TEST_OBJPOOL_HEAP)
	struct huge_obj {
		uint8_t data[K_HEAP_MEM_POOL_SIZE];
	};
	SYS_OBJPOOL_DEFINE_STATIC_BACKING(huge_pool, struct huge_obj, 2, 1);
	atomic_ptr_t *table = huge_pool.storage;

	zexpect_is_null(sys_objpool_alloc(&huge_pool), "Allocated more than the heap holds");
	zexpect_equal(sys_objpool_num_allocated(&huge_pool), 0);
	zexpect_is_null(atomic_ptr_get(&table[0]), "Table entry is still reserved");
#else
	ztest_test_skip();
#endif
}

/* Objects allocated by different threads are distinct. */
ZTEST(sys_objpool, test_threads)
{
	static K_THREAD_STACK_DEFINE(stack, 1024 + CONFIG_TEST_EXTRA_STACK_SIZE);
	static struct k_thread thread;

	k_thread_create(&thread, stack, K_THREAD_STACK_SIZEOF(stack), worker, UINT_TO_POINTER(2),
			NULL, NULL, k_thread_priority_get(k_current_get()), 0, K_NO_WAIT);

	alloc_free_rounds(1);

	zassert_ok(k_thread_join(&thread, K_SECONDS(10)));
	zexpect_equal(sys_objpool_num_allocated(&test_pool), 0);
}

ZTEST_SUITE(sys_objpool, NULL, NULL, NULL, free_all, NULL);

/*
 * Copyright (c) 2018 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>
#include <zephyr/kernel.h>
#include <zephyr/portability/cmsis_os2.h>
#include <zephyr/portability/cmsis_types.h>
#include <zephyr/sys/heap_listener.h>

#define MAX_BLOCKS    10
#define TIMEOUT_TICKS 10

struct mem_block {
	int member1;
	int member2;
};

static char __aligned(sizeof(void *)) sample_mem[sizeof(struct mem_block) * MAX_BLOCKS];
static const osMemoryPoolAttr_t mp_attrs = {
	.name = "TestMempool",
	.attr_bits = 0,
	.cb_mem = NULL,
	.cb_size = 0,
	.mp_mem = sample_mem,
	.mp_size = sizeof(struct mem_block) * MAX_BLOCKS,
};

static void mempool_common_tests(osMemoryPoolId_t mp_id, const char *expected_name)
{
	int i;
	osMemoryPoolId_t dummy_id = NULL;
	const char *name;
	struct mem_block *addr_list[MAX_BLOCKS + 1];
	osStatus_t status;

	zassert_true(osMemoryPoolGetName(dummy_id) == NULL,
		     "Something's wrong with osMemoryPoolGetName!");

	name = osMemoryPoolGetName(mp_id);
	zassert_str_equal(expected_name, name, "Error getting mempool name");

	zassert_equal(osMemoryPoolGetCapacity(dummy_id), 0,
		      "Something's wrong with osMemoryPoolGetCapacity!");

	zassert_equal(osMemoryPoolGetCapacity(mp_id), MAX_BLOCKS,
		      "Something's wrong with osMemoryPoolGetCapacity!");

	zassert_equal(osMemoryPoolGetBlockSize(dummy_id), 0,
		      "Something's wrong with osMemoryPoolGetBlockSize!");

	zassert_equal(osMemoryPoolGetBlockSize(mp_id), sizeof(struct mem_block),
		      "Something's wrong with osMemoryPoolGetBlockSize!");

	/* The memory pool should be completely available at this point */
	zassert_equal(osMemoryPoolGetCount(mp_id), 0,
		      "Something's wrong with osMemoryPoolGetCount!");
	zassert_equal(osMemoryPoolGetSpace(mp_id), MAX_BLOCKS,
		      "Something's wrong with osMemoryPoolGetSpace!");

	for (i = 0; i < MAX_BLOCKS; i++) {
		addr_list[i] = (struct mem_block *)osMemoryPoolAlloc(mp_id, osWaitForever);
		zassert_true(addr_list[i] != NULL, "mempool allocation failed");
	}

	/* The memory pool should be completely in use at this point */
	zassert_equal(osMemoryPoolGetCount(mp_id), MAX_BLOCKS,
		      "Something's wrong with osMemoryPoolGetCount!");
	zassert_equal(osMemoryPoolGetSpace(mp_id), 0,
		      "Something's wrong with osMemoryPoolGetSpace!");

	/* All blocks in mempool are allocated, any more allocation
	 * without free should fail
	 */
	addr_list[i] = (struct mem_block *)osMemoryPoolAlloc(mp_id, TIMEOUT_TICKS);
	zassert_true(addr_list[i] == NULL, "allocation happened."
					   " Something's wrong!");

	zassert_equal(osMemoryPoolFree(dummy_id, addr_list[0]), osErrorParameter,
		      "mempool free worked unexpectedly!");

	for (i = 0; i < MAX_BLOCKS; i++) {
		status = osMemoryPoolFree(mp_id, addr_list[i]);
		zassert_true(status == osOK, "mempool free failed");
	}

	/* The memory pool should be completely available again at this point */
	zassert_equal(osMemoryPoolGetCount(mp_id), 0,
		      "Something's wrong with osMemoryPoolGetCount!");
	zassert_equal(osMemoryPoolGetSpace(mp_id), MAX_BLOCKS,
		      "Something's wrong with osMemoryPoolGetSpace!");

	/* The freed blocks should be available for new allocations */
	addr_list[0] = (struct mem_block *)osMemoryPoolAlloc(mp_id, 0);
	zassert_true(addr_list[0] != NULL, "mempool allocation after free failed");
	zassert_equal(osMemoryPoolFree(mp_id, addr_list[0]), osOK, "mempool free failed");

	zassert_equal(osMemoryPoolDelete(dummy_id), osErrorParameter,
		      "mempool delete worked unexpectedly!");

	status = osMemoryPoolDelete(mp_id);
	zassert_true(status == osOK, "mempool delete failure");
}

/**
 * @brief Test dynamic memory pool allocation and free
 *
 * @see osMemoryPoolNew(), osMemoryPoolAlloc(), osMemoryPoolFree(),
 */
ZTEST(cmsis_mempool, test_mempool_dynamic)
{
	osMemoryPoolId_t mp_id;

	mp_id = osMemoryPoolNew(MAX_BLOCKS, sizeof(struct mem_block), NULL);
	zassert_true(mp_id != NULL, "mempool creation failed");

	mempool_common_tests(mp_id, "ZephyrMemPool");
}

/**
 * @brief Test memory pool allocation and free
 *
 * @see osMemoryPoolNew(), osMemoryPoolAlloc(), osMemoryPoolFree(),
 */
ZTEST(cmsis_mempool, test_mempool)
{
	osMemoryPoolId_t mp_id;

	/* Create memory pool with invalid block size */
	mp_id = osMemoryPoolNew(MAX_BLOCKS + 1, sizeof(struct mem_block), &mp_attrs);
	zassert_true(mp_id == NULL, "osMemoryPoolNew worked unexpectedly!");

	mp_id = osMemoryPoolNew(MAX_BLOCKS, sizeof(struct mem_block), &mp_attrs);
	zassert_true(mp_id != NULL, "mempool creation failed");

	mempool_common_tests(mp_id, mp_attrs.name);
}

static struct cmsis_rtos_mempool_cb mempool_cb2;
static const osMemoryPoolAttr_t mp_attrs2 = {
	.name = "TestMempool2",
	.attr_bits = 0,
	.cb_mem = &mempool_cb2,
	.cb_size = sizeof(mempool_cb2),
	.mp_mem = sample_mem,
	.mp_size = sizeof(struct mem_block) * MAX_BLOCKS,
};
/**
 * @brief Test memory pool allocation and free
 *
 * @see osMemoryPoolNew(), osMemoryPoolAlloc(), osMemoryPoolFree(),
 */
ZTEST(cmsis_mempool, test_mempool_static_allocation)
{
	osMemoryPoolId_t mp_id;

	mp_id = osMemoryPoolNew(MAX_BLOCKS, sizeof(struct mem_block), &mp_attrs2);
	zassert_true(mp_id != NULL, "mempool creation failed");

	mempool_common_tests(mp_id, mp_attrs2.name);
}

#define STACKSZ          CONFIG_CMSIS_V2_THREAD_MAX_STACK_SIZE
#define DYNAMIC_MEM_SIZE 64

extern struct k_heap _system_heap;

struct dynamic_pool {
	uint32_t block_size;
	k_tid_t thread;
	osMemoryPoolId_t id;
	/* Whether the thread got memory from the heap, and its address until it is freed */
	bool allocated;
	void *mem;
};

static struct dynamic_pool pool1;
static struct dynamic_pool pool2;
static struct dynamic_pool *last_pool;

static void on_heap_alloc(uintptr_t heap_id, void *mem, size_t bytes)
{
	struct dynamic_pool *pool;

	ARG_UNUSED(heap_id);
	ARG_UNUSED(bytes);

	/* An interrupt sees the thread that it interrupts as the current one */
	if (k_is_in_isr()) {
		return;
	}

	if (k_current_get() == pool1.thread) {
		pool = &pool1;
	} else if (k_current_get() == pool2.thread) {
		pool = &pool2;
	} else {
		return;
	}
	pool->allocated = true;
	pool->mem = mem;
}

static void on_heap_free(uintptr_t heap_id, void *mem, size_t bytes)
{
	ARG_UNUSED(heap_id);
	ARG_UNUSED(bytes);

	if (mem == pool1.mem) {
		pool1.mem = NULL;
	} else if (mem == pool2.mem) {
		pool2.mem = NULL;
	} else {
		/* Not the memory of one of the pools */
	}
}

static HEAP_LISTENER_ALLOC_DEFINE(alloc_listener, HEAP_ID_FROM_POINTER(&_system_heap.heap),
				  on_heap_alloc);
static HEAP_LISTENER_FREE_DEFINE(free_listener, HEAP_ID_FROM_POINTER(&_system_heap.heap),
				 on_heap_free);

static void create_dynamic_pool(void *arg)
{
	struct dynamic_pool *pool = arg;

	pool->thread = k_current_get();
	pool->id = osMemoryPoolNew(1, pool->block_size, NULL);
	last_pool = pool;
}

/* Release everything that is left of a pool, but nothing twice */
static void delete_dynamic_pool(struct dynamic_pool *pool)
{
	struct cmsis_rtos_mempool_cb *cb = pool->id;

	if (cb == NULL) {
		k_heap_free(&_system_heap, pool->mem);
	} else {
		cb->is_dynamic_allocation = (pool->mem != NULL);
		zexpect_ok(osMemoryPoolDelete(cb));
	}
}

/**
 * @brief Test that a failing osMemoryPoolNew() doesn't free the memory of another pool
 *
 * Two threads wait in osMemoryPoolNew() for a control block. The first one gets it, but fails and
 * frees it again. This wakes the second one, which has a higher priority by then, so it creates its
 * pool with the same control block before the first one continues.
 *
 * The test never stops early, because it must release everything also if it fails.
 *
 * @see osMemoryPoolNew()
 */
ZTEST(cmsis_mempool, test_mempool_new_fail)
{
	static K_THREAD_STACK_DEFINE(stack1, STACKSZ);
	static K_THREAD_STACK_DEFINE(stack2, STACKSZ);
	static struct cmsis_rtos_thread_cb cb1;
	static struct cmsis_rtos_thread_cb cb2;
	static const osThreadAttr_t attr1 = {
		.attr_bits = osThreadJoinable,
		.cb_mem = &cb1,
		.cb_size = sizeof(cb1),
		.stack_mem = &stack1,
		.stack_size = STACKSZ,
		.priority = osPriorityNormal,
	};
	static const osThreadAttr_t attr2 = {
		.attr_bits = osThreadJoinable,
		.cb_mem = &cb2,
		.cb_size = sizeof(cb2),
		.stack_mem = &stack2,
		.stack_size = STACKSZ,
		.priority = osPriorityLow,
	};
	static struct mem_block mem[CONFIG_CMSIS_V2_MEM_SLAB_MAX_COUNT] __aligned(sizeof(void *));
	osMemoryPoolId_t ids[CONFIG_CMSIS_V2_MEM_SLAB_MAX_COUNT];
	osThreadId_t thread1;
	osThreadId_t thread2;

	/* The block size of the first pool is invalid, because it is not pointer-aligned */
	pool1 = (struct dynamic_pool){.block_size = DYNAMIC_MEM_SIZE + 1};
	pool2 = (struct dynamic_pool){.block_size = DYNAMIC_MEM_SIZE};
	last_pool = NULL;

	/* Use up all control blocks */
	ARRAY_FOR_EACH(ids, i) {
		const osMemoryPoolAttr_t attr = {.mp_mem = &mem[i], .mp_size = sizeof(mem[i])};

		ids[i] = osMemoryPoolNew(1, sizeof(mem[i]), &attr);
		zexpect_not_null(ids[i], "mempool creation failed");
	}

	heap_listener_register(&alloc_listener);
	heap_listener_register(&free_listener);

	/* The other threads always run first now, until they wait or end */
	k_thread_priority_set(k_current_get(), K_LOWEST_APPLICATION_THREAD_PRIO);

	thread1 = osThreadNew(create_dynamic_pool, &pool1, &attr1);
	thread2 = osThreadNew(create_dynamic_pool, &pool2, &attr2);

	/* The first thread gets the control block, but can't run before the priority has changed */
	osKernelLock();
	zexpect_ok(osMemoryPoolDelete(ids[0]));
	zexpect_ok(osThreadSetPriority(thread2, osPriorityHigh));
	osKernelUnlock();

	/* Both threads have ended already, unless something went wrong */
	(void)osThreadJoin(thread1);
	(void)osThreadJoin(thread2);
	heap_listener_unregister(&alloc_listener);
	heap_listener_unregister(&free_listener);

	/* The first thread got the control block and the memory, but failed and freed both */
	zexpect_true(pool1.allocated, "the first thread didn't get any memory");
	zexpect_is_null(pool1.id, "osMemoryPoolNew worked unexpectedly!");
	zexpect_is_null(pool1.mem, "the memory of the first pool was not freed");

	/* The second thread got it next, before the first one returned, and kept its memory */
	zexpect_equal(pool2.id, ids[0], "the control block was not reused");
	zexpect_equal(last_pool, &pool1, "the control block was reused too late");
	zexpect_not_null(pool2.mem, "the memory of the second pool is not allocated");

	delete_dynamic_pool(&pool1);
	delete_dynamic_pool(&pool2);
	for (size_t i = 1; i < ARRAY_SIZE(ids); i++) {
		zexpect_ok(osMemoryPoolDelete(ids[i]));
	}
}
ZTEST_SUITE(cmsis_mempool, NULL, NULL, NULL, NULL, NULL);

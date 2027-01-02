/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/objpool.h>
#include <zephyr/sys/util.h>

/*
 * Without a system heap this is a constant, which keeps the references to the
 * heap allocator out of the build, also when it is not optimized.
 */
#if defined(K_HEAP_MEM_POOL_SIZE) && (K_HEAP_MEM_POOL_SIZE > 0)
#define IS_HEAP_BACKED(pool) ((pool)->heap)
#else
#define IS_HEAP_BACKED(pool) false
#endif

/*
 * Array backing: the objects are the elements of a static array and a bitmap
 * tells which of them are allocated.
 */

static inline void *array_obj(const struct sys_objpool *pool, size_t index)
{
	return (uint8_t *)pool->storage + (index * pool->obj_size);
}

static bool array_contains(const struct sys_objpool *pool, const void *obj)
{
	uintptr_t start = (uintptr_t)pool->storage;
	uintptr_t addr = (uintptr_t)obj;

	return (addr >= start) && (addr < (start + (pool->count * pool->obj_size))) &&
	       (((addr - start) % pool->obj_size) == 0U);
}

static inline size_t array_index(const struct sys_objpool *pool, const void *obj)
{
	return ((uintptr_t)obj - (uintptr_t)pool->storage) / pool->obj_size;
}

static void *array_alloc(const struct sys_objpool *pool)
{
	/* One bitmap element at a time, to skip the ones without a free object */
	for (size_t first = 0; first < pool->count; first += ATOMIC_BITS) {
		size_t end = MIN(first + ATOMIC_BITS, pool->count);

		if (atomic_get(ATOMIC_ELEM(pool->bitmap, first)) == ~(atomic_val_t)0) {
			continue;
		}

		for (size_t i = first; i < end; i++) {
			if (!atomic_test_and_set_bit(pool->bitmap, i)) {
				return array_obj(pool, i);
			}
		}
	}

	return NULL;
}

/*
 * Heap backing: a table holds a pointer per object, which is NULL while the
 * object is free. The index of an object is stored in front of it.
 */

/* Table entry of an object that is being allocated, never a valid object */
static inline void *heap_reserved(const struct sys_objpool *pool)
{
	return pool->storage;
}

static inline size_t heap_align(const struct sys_objpool *pool)
{
	return MAX(pool->obj_align, __alignof__(size_t));
}

static inline size_t heap_hdr_size(const struct sys_objpool *pool)
{
	return ROUND_UP(sizeof(size_t), heap_align(pool));
}

static inline size_t *heap_index_ptr(const void *obj)
{
	return (size_t *)((uintptr_t)obj - sizeof(size_t));
}

static void *heap_alloc(const struct sys_objpool *pool)
{
	atomic_ptr_t *table = pool->storage;
	size_t hdr_size = heap_hdr_size(pool);

	for (size_t i = 0; i < pool->count; i++) {
		uint8_t *mem;
		void *obj;

		if (!atomic_ptr_cas(&table[i], NULL, heap_reserved(pool))) {
			continue;
		}

		mem = k_aligned_alloc(heap_align(pool), hdr_size + pool->obj_size);
		if (mem == NULL) {
			(void)atomic_ptr_clear(&table[i]);
			return NULL;
		}

		obj = mem + hdr_size;
		*heap_index_ptr(obj) = i;
		(void)atomic_ptr_set(&table[i], obj);

		return obj;
	}

	return NULL;
}

static void *heap_from_index(const struct sys_objpool *pool, size_t index)
{
	atomic_ptr_t *table = pool->storage;
	void *obj = atomic_ptr_get(&table[index]);

	return (obj == heap_reserved(pool)) ? NULL : obj;
}

static bool heap_is_allocated(const struct sys_objpool *pool, const void *obj)
{
	for (size_t i = 0; i < pool->count; i++) {
		if (heap_from_index(pool, i) == obj) {
			return true;
		}
	}

	return false;
}

void *sys_objpool_alloc(const struct sys_objpool *pool)
{
	if (IS_HEAP_BACKED(pool)) {
		return heap_alloc(pool);
	}

	return array_alloc(pool);
}

void sys_objpool_free(const struct sys_objpool *pool, void *obj)
{
	size_t index = sys_objpool_index(pool, obj);

	if (IS_HEAP_BACKED(pool)) {
		atomic_ptr_t *table = pool->storage;

		/* Only the context that takes the object out of the table frees it */
		if ((index < pool->count) && atomic_ptr_cas(&table[index], obj, NULL)) {
			k_free((uint8_t *)obj - heap_hdr_size(pool));
		}

		return;
	}

	atomic_clear_bit(pool->bitmap, index);
}

bool sys_objpool_is_allocated(const struct sys_objpool *pool, const void *obj)
{
	if (obj == NULL) {
		return false;
	}

	if (IS_HEAP_BACKED(pool)) {
		return heap_is_allocated(pool, obj);
	}

	return array_contains(pool, obj) && atomic_test_bit(pool->bitmap, array_index(pool, obj));
}

size_t sys_objpool_index(const struct sys_objpool *pool, const void *obj)
{
	size_t index;

	__ASSERT(obj != NULL, "NULL is not an object");

	if (IS_HEAP_BACKED(pool)) {
		index = *heap_index_ptr(obj);

		__ASSERT((index < pool->count) && (heap_from_index(pool, index) == obj),
			 "%p is not an allocated object of pool %p", obj, pool);

		return index;
	}

	__ASSERT(array_contains(pool, obj), "%p is not an object of pool %p", obj, pool);

	index = array_index(pool, obj);

	__ASSERT(atomic_test_bit(pool->bitmap, index), "%p of pool %p is not allocated", obj, pool);

	return index;
}

void *sys_objpool_from_index(const struct sys_objpool *pool, size_t index)
{
	if (index >= pool->count) {
		return NULL;
	}

	if (IS_HEAP_BACKED(pool)) {
		return heap_from_index(pool, index);
	}

	return atomic_test_bit(pool->bitmap, index) ? array_obj(pool, index) : NULL;
}

void *sys_objpool_next(const struct sys_objpool *pool, size_t *index)
{
	for (size_t i = *index; i < pool->count; i++) {
		void *obj = sys_objpool_from_index(pool, i);

		if (obj != NULL) {
			*index = i;
			return obj;
		}
	}

	return NULL;
}

size_t sys_objpool_num_allocated(const struct sys_objpool *pool)
{
	size_t num = 0;

	for (size_t i = 0; i < pool->count; i++) {
		if (sys_objpool_from_index(pool, i) != NULL) {
			num++;
		}
	}

	return num;
}

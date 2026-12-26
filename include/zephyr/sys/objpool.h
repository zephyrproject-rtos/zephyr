/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Header file for object pools.
 * @ingroup sys_objpool
 */

#ifndef ZEPHYR_INCLUDE_SYS_OBJPOOL_H_
#define ZEPHYR_INCLUDE_SYS_OBJPOOL_H_

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include <zephyr/linker/section_tags.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>
#include <zephyr/toolchain.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup sys_objpool Object pools
 * @ingroup memory_management
 * @since 4.6
 * @version 0.1.0
 * @{
 */

/**
 * @brief Object pool
 *
 * A bounded set of objects of one type, stored in a static array or on the
 * system heap. Define it with @ref SYS_OBJPOOL_DEFINE or one of its variants.
 */
struct sys_objpool {
	/** @cond INTERNAL_HIDDEN */
	/* Array backing: one bit per object, set while it is allocated */
	atomic_t *bitmap;
	/* Array backing: the objects. Heap backing: one atomic_ptr_t per object */
	void *storage;
	size_t obj_size;
	size_t obj_align;
	size_t count;
	bool heap;
	/** @endcond */
};

/** @cond INTERNAL_HIDDEN */

#ifdef K_HEAP_MEM_POOL_SIZE
#define Z_SYS_OBJPOOL_HEAP_SIZE K_HEAP_MEM_POOL_SIZE
#else
#define Z_SYS_OBJPOOL_HEAP_SIZE 0
#endif

/* The storage of a pool: a bitmap and an array of objects, or a table of object pointers */
#define Z_SYS_OBJPOOL_STORAGE(name, type, obj_count, heap_backed)                                  \
	BUILD_ASSERT((obj_count) > 0, "Object pool " #name " is empty");                           \
	COND_CODE_1(heap_backed,                                                                   \
		    (BUILD_ASSERT(Z_SYS_OBJPOOL_HEAP_SIZE > 0,                                     \
				  "Heap backed object pool " #name " needs a system heap");        \
		     static atomic_ptr_t _sys_objpool_objs_##name[obj_count]),                     \
		    (static ATOMIC_DEFINE(_sys_objpool_bitmap_##name, obj_count);                  \
		     static __noinit type _sys_objpool_objs_##name[obj_count]))

#define Z_SYS_OBJPOOL_INITIALIZER(name, type, obj_count, heap_backed)                              \
	{                                                                                          \
		.bitmap = COND_CODE_1(heap_backed, (NULL), (_sys_objpool_bitmap_##name)),          \
		.storage = _sys_objpool_objs_##name,                                               \
		.obj_size = sizeof(type),                                                          \
		.obj_align = __alignof__(type),                                                    \
		.count = (obj_count),                                                              \
		.heap = (heap_backed) != 0,                                                        \
	}

#define Z_SYS_OBJPOOL_FOR_EACH(pool, obj, idx)                                                     \
	for (size_t idx = 0; ((obj) = sys_objpool_next(pool, &(idx))) != NULL; (idx)++)

/** @endcond */

/**
 * @brief Define an object pool with a selectable backing.
 *
 * Declare it elsewhere with `extern const struct sys_objpool <name>;`.
 *
 * @param name Name of the pool
 * @param type Type of the objects
 * @param obj_count Maximum number of allocated objects, at least 1
 * @param heap_backed 1 for the system heap, 0 for a static array, or a macro
 *                    expanding to one of these such as IS_ENABLED()
 */
#define SYS_OBJPOOL_DEFINE_BACKING(name, type, obj_count, heap_backed)                             \
	Z_SYS_OBJPOOL_STORAGE(name, type, obj_count, heap_backed);                                 \
	extern const struct sys_objpool name;                                                      \
	const struct sys_objpool name =                                                            \
		Z_SYS_OBJPOOL_INITIALIZER(name, type, obj_count, heap_backed)

/**
 * @brief Define an object pool with a selectable backing in a private (static) scope.
 *
 * @param name Name of the pool
 * @param type Type of the objects
 * @param obj_count Maximum number of allocated objects, at least 1
 * @param heap_backed 1 for the system heap, 0 for a static array, or a macro
 *                    expanding to one of these such as IS_ENABLED()
 */
#define SYS_OBJPOOL_DEFINE_STATIC_BACKING(name, type, obj_count, heap_backed)                      \
	Z_SYS_OBJPOOL_STORAGE(name, type, obj_count, heap_backed);                                 \
	static const struct sys_objpool name =                                                     \
		Z_SYS_OBJPOOL_INITIALIZER(name, type, obj_count, heap_backed)

/**
 * @brief Define an object pool backed by a static array.
 *
 * @param name Name of the pool
 * @param type Type of the objects
 * @param obj_count Number of objects, at least 1
 */
#define SYS_OBJPOOL_DEFINE(name, type, obj_count)                                                  \
	SYS_OBJPOOL_DEFINE_BACKING(name, type, obj_count, 0)

/**
 * @brief Define an object pool backed by a static array in a private (static) scope.
 *
 * @param name Name of the pool
 * @param type Type of the objects
 * @param obj_count Number of objects, at least 1
 */
#define SYS_OBJPOOL_DEFINE_STATIC(name, type, obj_count)                                           \
	SYS_OBJPOOL_DEFINE_STATIC_BACKING(name, type, obj_count, 0)

/**
 * @brief Define an object pool with a configurable number of objects and backing.
 *
 * The number of objects and the backing come from the options that
 * `lib/utils/Kconfig.template.objpool` creates.
 *
 * @param name Name of the pool
 * @param type Type of the objects
 * @param prefix Value of `objpool` the Kconfig template was sourced with
 */
#define SYS_OBJPOOL_DEFINE_CONFIGURABLE(name, type, prefix)                                        \
	SYS_OBJPOOL_DEFINE_BACKING(name, type, CONFIG_##prefix##_OBJPOOL_COUNT,                    \
				   IS_ENABLED(CONFIG_##prefix##_OBJPOOL_HEAP))

/**
 * @brief Define an object pool with a configurable number of objects and backing in a
 *        private (static) scope.
 *
 * @param name Name of the pool
 * @param type Type of the objects
 * @param prefix Value of `objpool` the Kconfig template was sourced with
 */
#define SYS_OBJPOOL_DEFINE_STATIC_CONFIGURABLE(name, type, prefix)                                 \
	SYS_OBJPOOL_DEFINE_STATIC_BACKING(name, type, CONFIG_##prefix##_OBJPOOL_COUNT,             \
					  IS_ENABLED(CONFIG_##prefix##_OBJPOOL_HEAP))

/**
 * @brief Declare an object pool as a member of a structure.
 *
 * Every instance of the structure gets its own pool, backed by an array inside
 * the member. A zero-filled member is an empty pool, which is how it has to
 * start. Use @ref SYS_OBJPOOL_OF to operate on it.
 *
 * @code{.c}
 * struct foo {
 *         SYS_OBJPOOL_MEMBER(bars, struct bar, 4);
 * };
 *
 * struct bar *bar = sys_objpool_alloc(SYS_OBJPOOL_OF(&foo->bars));
 * @endcode
 *
 * @param name Name of the member
 * @param type Type of the objects
 * @param obj_count Number of objects, at least 1
 */
#define SYS_OBJPOOL_MEMBER(name, type, obj_count)                                                  \
	struct {                                                                                   \
		ATOMIC_DEFINE(bitmap, obj_count);                                                  \
		type objs[obj_count];                                                              \
	} name

/**
 * @brief Get the object pool of a structure member.
 *
 * The pool is valid in the block it is obtained in. This expands to a compound
 * literal, which makes it usable from C code only.
 *
 * @param member Pointer to a member declared with @ref SYS_OBJPOOL_MEMBER,
 *               evaluated more than once
 *
 * @return Pointer to the pool
 */
#define SYS_OBJPOOL_OF(member)                                                                     \
	((const struct sys_objpool *)&(const struct sys_objpool){                                  \
		.bitmap = (member)->bitmap,                                                        \
		.storage = (member)->objs,                                                         \
		.obj_size = sizeof((member)->objs[0]),                                             \
		.obj_align = __alignof__((member)->objs[0]),                                       \
		.count = ARRAY_SIZE((member)->objs),                                               \
	})

/**
 * @brief Allocate an object.
 *
 * The contents of the object are undefined, see @ref sys_objpool_zalloc.
 *
 * @isr_ok
 *
 * @param pool Object pool
 *
 * @return The object, or NULL if the pool is full or the heap is exhausted
 */
void *sys_objpool_alloc(const struct sys_objpool *pool);

/**
 * @brief Allocate a zero-filled object.
 *
 * @isr_ok
 *
 * @param pool Object pool
 *
 * @return The object, or NULL if the pool is full or the heap is exhausted
 */
static inline void *sys_objpool_zalloc(const struct sys_objpool *pool)
{
	void *obj = sys_objpool_alloc(pool);

	if (obj != NULL) {
		(void)memset(obj, 0, pool->obj_size);
	}

	return obj;
}

/**
 * @brief Free an object.
 *
 * @isr_ok
 *
 * @param pool Object pool @p obj was allocated from
 * @param obj Allocated object
 */
void sys_objpool_free(const struct sys_objpool *pool, void *obj);

/**
 * @brief Check whether a pointer is an allocated object of a pool.
 *
 * Any pointer can be passed. A heap backed pool compares it to every
 * allocated object.
 *
 * @param pool Object pool
 * @param obj Pointer to check
 *
 * @retval true @p obj is an allocated object of @p pool
 * @retval false @p obj is NULL, free or not part of @p pool
 */
bool sys_objpool_is_allocated(const struct sys_objpool *pool, const void *obj);

/**
 * @brief Get the index of an allocated object.
 *
 * The index is unique among the allocated objects and does not change while
 * the object is allocated.
 *
 * @param pool Object pool @p obj was allocated from
 * @param obj Allocated object
 *
 * @return Index of the object, less than sys_objpool_capacity()
 */
size_t sys_objpool_index(const struct sys_objpool *pool, const void *obj);

/**
 * @brief Get the allocated object with a given index.
 *
 * @param pool Object pool
 * @param index Index as returned by sys_objpool_index()
 *
 * @return The object, or NULL if no object with that index is allocated
 */
void *sys_objpool_from_index(const struct sys_objpool *pool, size_t index);

/**
 * @brief Get the allocated object with the lowest index starting from a given index.
 *
 * This is the iteration step of @ref SYS_OBJPOOL_FOR_EACH.
 *
 * @param pool Object pool
 * @param[in,out] index Index to start from, updated to the index of the
 *                      returned object
 *
 * @return The object, or NULL if no object with that or a higher index is allocated
 */
void *sys_objpool_next(const struct sys_objpool *pool, size_t *index);

/**
 * @brief Get the number of allocated objects.
 *
 * @param pool Object pool
 *
 * @return Number of allocated objects
 */
size_t sys_objpool_num_allocated(const struct sys_objpool *pool);

/**
 * @brief Get the maximum number of allocated objects.
 *
 * @param pool Object pool
 *
 * @return Number of objects the pool was defined with
 */
static inline size_t sys_objpool_capacity(const struct sys_objpool *pool)
{
	return pool->count;
}

/**
 * @brief Iterate over the allocated objects of a pool.
 *
 * The objects are visited in order of their index. The body may free the
 * object it is visiting. Objects allocated or freed by other contexts while
 * iterating may or may not be visited, and one of them can be visited before
 * it is initialized or after it is freed: serialize against those contexts if
 * the body accesses the objects.
 *
 * @code{.c}
 * struct foo *foo;
 *
 * SYS_OBJPOOL_FOR_EACH(&foo_pool, foo) {
 *         if (foo->id == id) {
 *                 break;
 *         }
 * }
 * @endcode
 *
 * @param pool Object pool
 * @param obj Pointer variable of the object type, set to each allocated
 *            object in turn and to NULL when the loop completes
 */
#define SYS_OBJPOOL_FOR_EACH(pool, obj)                                                            \
	Z_SYS_OBJPOOL_FOR_EACH(pool, obj, UTIL_CAT(_sys_objpool_idx_, __LINE__))

/**
 * @}
 */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_SYS_OBJPOOL_H_ */

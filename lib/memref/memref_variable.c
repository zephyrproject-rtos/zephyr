/*
 * Copyright (c) 2026 Måns Ansgariusson <mansgariusson@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <zephyr/kernel.h>
#include <zephyr/sys/memref.h>
#include <zephyr/sys/zassert.h>
#include <zephyr/sys/math_extras.h>
#include <zephyr/sys/sys_heap.h>

#include "memref_priv.h"

ZASSERT_MODULE(DEFAULT);

static void *alloc_impl(const struct memref_backend *be, size_t size, memref_destroy_cb_t destroy)
{
	size_t total;
	struct memref_ctrl_block *ctrl;

	ZASSERT(be != NULL && be->alloc_fn != NULL && be->free_fn != NULL);

	if (unlikely(size_add_overflow(size, MEMREF_CTRL_BLOCK_SIZE, &total) || size == 0)) {
		return NULL;
	}

	ctrl = be->alloc_fn(be->ctx, total);
	if (ctrl == NULL) {
		return NULL;
	}

	return z_memref_ctrl_init(ctrl, be, destroy);
}

void *memref_alloc(const struct memref_backend *be, size_t size)
{
	return alloc_impl(be, size, NULL);
}

#ifdef CONFIG_MEMREF_DESTROY_CB
void *memref_alloc_with_destroy(const struct memref_backend *be, size_t size,
				memref_destroy_cb_t destroy)
{
	return alloc_impl(be, size, destroy);
}
#endif /* CONFIG_MEMREF_DESTROY_CB */

void *z_memref_k_heap_alloc(void *ctx, size_t size)
{
	struct z_memref_k_heap *h = ctx;
	size_t rewind = MEMREF_CTRL_BLOCK_SIZE & (h->align - 1);
	k_spinlock_key_t key = k_spin_lock(&h->heap->lock);
	void *mem = sys_heap_aligned_alloc(&h->heap->heap, h->align | rewind, size);

	k_spin_unlock(&h->heap->lock, key);

	return mem;
}

void z_memref_k_heap_free(void *ctx, void *mem)
{
	k_heap_free(((struct z_memref_k_heap *)ctx)->heap, mem);
}

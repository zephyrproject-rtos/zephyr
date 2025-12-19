/*
 * Copyright (c) 2026 Måns Ansgariusson <mansgariusson@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <zephyr/kernel.h>
#include <zephyr/sys/memref.h>
#include <zephyr/sys/zassert.h>

#include "memref_priv.h"

ZASSERT_MODULE(DEFAULT);

void *z_memref_k_mem_slab_alloc(void *ctx, size_t size)
{
	struct z_memref_k_mem_slab *s = ctx;
	void *mem;

	ARG_UNUSED(size);

	if (k_mem_slab_alloc(s->slab, &mem, K_NO_WAIT) != 0) {
		return NULL;
	}

	return (uint8_t *)mem + s->ctrl_offset;
}

void z_memref_k_mem_slab_free(void *ctx, void *mem)
{
	struct z_memref_k_mem_slab *s = ctx;

	k_mem_slab_free(s->slab, (uint8_t *)mem - s->ctrl_offset);
}

static void *block_alloc_impl(const struct memref_block_backend *be, memref_destroy_cb_t destroy)
{
	struct memref_ctrl_block *ctrl;

	ZASSERT(be != NULL && be->base.alloc_fn != NULL && be->base.free_fn != NULL);

	ctrl = be->base.alloc_fn(be->base.ctx, MEMREF_CTRL_BLOCK_SIZE);
	if (ctrl == NULL) {
		return NULL;
	}

	return z_memref_ctrl_init(ctrl, &be->base, destroy);
}

void *memref_block_alloc(const struct memref_block_backend *be)
{
	return block_alloc_impl(be, NULL);
}

#ifdef CONFIG_MEMREF_DESTROY_CB
void *memref_block_alloc_with_destroy(const struct memref_block_backend *be,
				      memref_destroy_cb_t destroy)
{
	return block_alloc_impl(be, destroy);
}
#endif /* CONFIG_MEMREF_DESTROY_CB */

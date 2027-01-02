/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdlib.h>

#include <zephyr/kernel.h>
#if defined(CONFIG_VIDEO_LIBAVC_SMH_ALLOC)
#include <zephyr/multi_heap/shared_multi_heap.h>
#endif
#include <zephyr/sys/util.h>

#include "video_libavc_mem.h"

#if defined(CONFIG_VIDEO_LIBAVC_HEAP_ALLOC)
#if defined(CONFIG_VIDEO_LIBAVC_HEAP_ZEPHYR_REGION)
#define LIBAVC_HEAP_SECTION Z_GENERIC_SECTION(CONFIG_VIDEO_LIBAVC_HEAP_ZEPHYR_REGION_NAME)
#else
#define LIBAVC_HEAP_SECTION __noinit
#endif

/*
 * Initialized by the first libavc device instead of with K_HEAP_DEFINE, as the region might not
 * be accessible that early.
 */
static char LIBAVC_HEAP_SECTION
	__aligned(8) libavc_heap_mem[MAX(CONFIG_VIDEO_LIBAVC_HEAP_SIZE, Z_HEAP_MIN_SIZE)];
static struct k_heap libavc_heap;

void video_libavc_mem_init(void)
{
	static bool initialized;

	/* Devices are initialized one at a time */
	if (!initialized) {
		k_heap_init(&libavc_heap, libavc_heap_mem, sizeof(libavc_heap_mem));
		initialized = true;
	}
}

void *video_libavc_mem_alloc(size_t align, size_t size)
{
	return k_heap_aligned_alloc(&libavc_heap, align, size, K_NO_WAIT);
}

void video_libavc_mem_free(void *ptr)
{
	if (ptr != NULL) {
		k_heap_free(&libavc_heap, ptr);
	}
}
#elif defined(CONFIG_VIDEO_LIBAVC_SMH_ALLOC)
void video_libavc_mem_init(void)
{
}

void *video_libavc_mem_alloc(size_t align, size_t size)
{
	return shared_multi_heap_aligned_alloc(CONFIG_VIDEO_LIBAVC_SMH_ATTRIBUTE, align, size);
}

void video_libavc_mem_free(void *ptr)
{
	if (ptr != NULL) {
		shared_multi_heap_free(ptr);
	}
}
#else
void video_libavc_mem_init(void)
{
}

void *video_libavc_mem_alloc(size_t align, size_t size)
{
	return aligned_alloc(align, ROUND_UP(size, align));
}

void video_libavc_mem_free(void *ptr)
{
	free(ptr);
}
#endif

/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_VIDEO_VIDEO_LIBAVC_MEM_H_
#define ZEPHYR_DRIVERS_VIDEO_VIDEO_LIBAVC_MEM_H_

#include <stddef.h>

/*
 * Memory of the libavc codecs, which don't allocate it themselves: from the C library heap, a
 * dedicated heap or the shared multi-heap, see CONFIG_VIDEO_LIBAVC_MEM_ALLOC.
 */

/* Called by every libavc device at init, before allocating anything */
void video_libavc_mem_init(void);

/* Returns NULL when out of memory */
void *video_libavc_mem_alloc(size_t align, size_t size);

/* Accepts NULL */
void video_libavc_mem_free(void *ptr);

#endif /* ZEPHYR_DRIVERS_VIDEO_VIDEO_LIBAVC_MEM_H_ */

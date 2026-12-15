/*
 * Copyright (c) 2026 Analog Devices, Inc
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Driver handling zephyr,memory-region based address
 * translation related functions
 *
 * The driver uses the sys_mm_drv_page_phys_get() API to access
 * the address space.
 */

#include <zephyr/kernel.h>
#include <zephyr/drivers/mm/rat.h>
#include <zephyr/drivers/mm/system_mm.h>
#include <zephyr/sys/__assert.h>


#define IS_MAPPED_MEM_REGION(n)              \
	UTIL_AND(DT_REG_HAS_NAME(n, global), \
		 DT_REG_HAS_NAME(n, local))

/* Local base, physical base and size of memory region node_id */
#define ENTRY_LOCAL_ADDR(node_id)                          \
	((uintptr_t)DT_REG_ADDR_BY_NAME(node_id, local))

#define ENTRY_GLOBAL_ADDR(node_id)                         \
	((uintptr_t)DT_REG_ADDR_BY_NAME(node_id, global))

#define ENTRY_SIZE(node_id)                                \
	((uintptr_t)DT_REG_SIZE_BY_NAME(node_id, local))

/* Ternary term moving addr from base "from" to base "to" if it lies within the region */
#define Z_MEM_REMAP_TERM(addr, from, to, size)                         \
	(((addr) - (from)) < (size)) ? (((addr) - (from)) + (to)) :

#define MAPPED_REGION_ENTRY(node_id)                           \
	IF_ENABLED(IS_MAPPED_MEM_REGION(node_id),                      \
		   ({ .global = ENTRY_GLOBAL_ADDR(node_id), \
		      .local = ENTRY_LOCAL_ADDR(node_id),        \
		      .size = ENTRY_SIZE(node_id),        \
		    },))

struct map_entry {
	uintptr_t local;
	uintptr_t global;
	size_t size;
};

static const struct map_entry mappings[] = {
	DT_FOREACH_STATUS_OKAY(zephyr_memory_region, MAPPED_REGION_ENTRY)
};

int sys_mm_drv_page_phys_get(void *virt, uintptr_t *phys)
{
	if (phys == NULL) {
		/*
		 * NULL phys means the caller wants to check if a virtual address is
		 * valid. For RAT, even addresses without a mapping are still valid and
		 * are mapped as pass-through in HW, so we always return 0(valid) here.
		 */
		return 0;
	}
	uintptr_t pa = (uintptr_t)virt;
	uintptr_t *va = phys;

	for (size_t i = 0; i < ARRAY_SIZE(mappings); i++) {
		const struct map_entry *mapping = &mappings[i];

		uint64_t start_addr = mapping->local;
		uint64_t end_addr = start_addr + mapping->size;

		if (pa < start_addr || pa > end_addr) {
			continue;
		}

		/* translate input address to output address */
		uint32_t offset = pa - start_addr;
		*va = mapping->global + offset;

		return 0;
	}

	/* no mapping found, set output = input */
	*va = pa;

	return 0;
}

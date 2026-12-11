/*
 * Copyright (c) 2026 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SOC_INTEL_ADSP_MEMORY_REGIONS_H_
#define ZEPHYR_SOC_INTEL_ADSP_MEMORY_REGIONS_H_

#include <stdint.h>
#include <zephyr/devicetree.h>

/**
 * @brief Add a virtual memory region to the regions table.
 *
 * @param region_address Start address of the region in the virtual L2 window.
 * @param region_size Size of the region in bytes.
 * @param attr Attribute of the region.
 * @return 0 on success, -EINVAL if the region is outside the virtual L2 window
 *         or overlaps an existing one, -ENOMEM if the regions table is full.
 */
int adsp_add_virtual_memory_region(uintptr_t region_address, uint32_t region_size, uint32_t attr);

#define TLB_SIZE DT_REG_SIZE(DT_NODELABEL(tlb))

#endif /* ZEPHYR_SOC_INTEL_ADSP_MEMORY_REGIONS_H_ */

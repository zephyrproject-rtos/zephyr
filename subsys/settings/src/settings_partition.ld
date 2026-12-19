/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Silicon Laboratories Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Fail the link when the image reaches into the partition that the settings
 * backend writes to. The linker region of an image that is not linked into a
 * code partition (CONFIG_USE_DT_CODE_PARTITION=n) is not limited by the
 * partitions of the flash memory, so nothing else stops the image from
 * growing into that partition. The last part of an image is the initial
 * values of its data, which a store of settings would then overwrite.
 *
 * The Cortex-M linker script has the .last_section that marks the end of the
 * image, which is why CONFIG_SETTINGS_IMAGE_OVERLAP_CHECK depends on that
 * architecture.
 */

#include <zephyr/devicetree.h>

#if DT_HAS_CHOSEN(zephyr_settings_partition)
#define SETTINGS_PARTITION_NODE DT_CHOSEN(zephyr_settings_partition)
#else
#define SETTINGS_PARTITION_NODE DT_NODELABEL(storage_partition)
#endif

#if DT_PARTITION_EXISTS(SETTINGS_PARTITION_NODE)

/* DT_MEM_FROM_PARTITION() and DT_PARTITION_ADDR() do not cover a child of a
 * fixed-subpartitions node.
 */
#if DT_FIXED_SUBPARTITION_EXISTS(SETTINGS_PARTITION_NODE)
#define SETTINGS_PARTITION_MEM  DT_MEM_FROM_FIXED_SUBPARTITION(SETTINGS_PARTITION_NODE)
#define SETTINGS_PARTITION_ADDR DT_FIXED_SUBPARTITION_ADDR(SETTINGS_PARTITION_NODE)
#else
#define SETTINGS_PARTITION_MEM  DT_MEM_FROM_PARTITION(SETTINGS_PARTITION_NODE)
#define SETTINGS_PARTITION_ADDR DT_PARTITION_ADDR(SETTINGS_PARTITION_NODE)
#endif

/* Only a partition of the flash memory that holds the image has an address
 * that can be compared with the addresses of the image.
 */
#if DT_NODE_EXISTS(SETTINGS_PARTITION_MEM)
#if DT_SAME_NODE(SETTINGS_PARTITION_MEM, DT_CHOSEN(zephyr_flash))
ASSERT(LOADADDR(.last_section) + SIZEOF(.last_section) <= SETTINGS_PARTITION_ADDR ||
	__rom_region_start >= SETTINGS_PARTITION_ADDR + DT_REG_SIZE(SETTINGS_PARTITION_NODE),
	"The image overlaps the settings partition")
#endif
#endif

#endif /* DT_PARTITION_EXISTS(SETTINGS_PARTITION_NODE) */

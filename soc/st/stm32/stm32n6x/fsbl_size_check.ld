/*
 * Copyright (c) 2026 Gaiaochos
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/devicetree.h>
#include <zephyr/linker/linker-defs.h>



/*
 * Since MCUboot runs from RAM, nothing checks if
 * the image writtten to the "mcuboot" partitioon
 * fits it. This check does that.
 * */

#define FSBL_HEADER_SIZE 0x400
#define FSBL_PARTITION_SIZE DT_REG_SIZE(DT_NODELABEL(boot_partition))

ASSERT((FSBL_HEADER_SIZE + ALIGN(__data_region_end - CONFIG_SRAM_BASE_ADDRESS, 32)) <=
	FSBL_PARTITION_SIZE,
	"
	MCUboot image does not fit in the boot partition.
	")

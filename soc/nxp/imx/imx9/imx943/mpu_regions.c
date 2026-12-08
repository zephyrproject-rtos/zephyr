/*
 * SPDX-FileCopyrightText: Copyright 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/arch/arm/mpu/arm_mpu_mem_cfg.h>

#ifdef CONFIG_ARM_MPU_SRAM_WRITE_THROUGH
#define ARM_MPU_SRAM_REGION_ATTR REGION_RAM_WT_ATTR
#else
#define ARM_MPU_SRAM_REGION_ATTR REGION_RAM_ATTR
#endif

/* The architecture supplies a lowest-priority, no-access catch-all region. */
static const struct arm_mpu_region mpu_regions[] = {
	MPU_REGION_ENTRY("PERIPHERALS", 0x40000000, REGION_IO_ATTR(REGION_512M)),
	MPU_REGION_ENTRY("PPB", 0xe0000000U, REGION_PPB_ATTR(REGION_512M)),

	/* Keep shared DDR non-cacheable and XN outside the selected application RAM. */
	MPU_REGION_ENTRY("DDR", 0x80000000U, REGION_RAM_NOCACHE_ATTR(REGION_1G)),

#ifdef CONFIG_XIP
	/* Application mappings override the broader SoC regions above. */
	MPU_REGION_ENTRY("FLASH_0", CONFIG_FLASH_BASE_ADDRESS,
			 REGION_FLASH_ATTR(REGION_FLASH_SIZE)),
#endif
	MPU_REGION_ENTRY("SRAM_0", DT_CHOSEN_SRAM_ADDR,
			 ARM_MPU_SRAM_REGION_ATTR(REGION_SRAM_SIZE)),
};

const struct arm_mpu_config mpu_config = {
	.num_regions = ARRAY_SIZE(mpu_regions),
	.mpu_regions = mpu_regions,
};

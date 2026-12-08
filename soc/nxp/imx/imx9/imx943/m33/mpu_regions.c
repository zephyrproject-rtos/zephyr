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

/* ARMv8-M regions must not overlap; shared memory is mapped by devicetree. */
static const struct arm_mpu_region mpu_regions[] = {
	MPU_REGION_ENTRY("PERIPHERALS", 0x40000000,
			 REGION_IO_ATTR(0x40000000, 0x20000000)),
	MPU_REGION_ENTRY("PPB", 0xe0000000U,
			 REGION_IO_ATTR(0xe0000000U, 0x20000000)),

#ifdef CONFIG_XIP
	MPU_REGION_ENTRY("FLASH_0", CONFIG_FLASH_BASE_ADDRESS,
			 REGION_FLASH_ATTR(CONFIG_FLASH_BASE_ADDRESS, CONFIG_FLASH_SIZE * 1024)),
#endif
	MPU_REGION_ENTRY("SRAM_0", DT_CHOSEN_SRAM_ADDR,
			 ARM_MPU_SRAM_REGION_ATTR(DT_CHOSEN_SRAM_ADDR, DT_CHOSEN_SRAM_SIZE)),
};

const struct arm_mpu_config mpu_config = {
	.num_regions = ARRAY_SIZE(mpu_regions),
	.mpu_regions = mpu_regions,
};

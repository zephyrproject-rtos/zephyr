/*
 * SPDX-FileCopyrightText: Copyright 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/arch/arm/mpu/arm_mpu_mem_cfg.h>
#include <zephyr/devicetree.h>

#ifdef CONFIG_ARM_MPU_SRAM_WRITE_THROUGH
#define ARM_MPU_SRAM_REGION_ATTR REGION_RAM_WT_ATTR
#else
#define ARM_MPU_SRAM_REGION_ATTR REGION_RAM_ATTR
#endif

#define PERIPHERAL_NODE  DT_NODELABEL(mpu_peripheral)
#define PPB_NODE         DT_NODELABEL(mpu_ppb)
#define MPU_REGION_ALIGN CONFIG_ARM_MPU_REGION_MIN_ALIGN_AND_SIZE

#define MPU_DT_ASSERT(node)                                                                        \
	BUILD_ASSERT(DT_NODE_HAS_STATUS_OKAY(node), "Required MPU window must be enabled");        \
	BUILD_ASSERT(DT_REG_SIZE(node) > 0 && IS_ALIGNED(DT_REG_ADDR(node), MPU_REGION_ALIGN) &&   \
			     IS_ALIGNED(DT_REG_SIZE(node), MPU_REGION_ALIGN),                      \
		     "MPU window must be nonempty and MPU-aligned");                               \
	BUILD_ASSERT((uint64_t)DT_REG_ADDR(node) + DT_REG_SIZE(node) <= BIT64(32),                 \
		     "MPU window must fit in the 32-bit address space")

MPU_DT_ASSERT(PERIPHERAL_NODE);
MPU_DT_ASSERT(PPB_NODE);
BUILD_ASSERT((uint64_t)DT_REG_ADDR(PERIPHERAL_NODE) + DT_REG_SIZE(PERIPHERAL_NODE) <=
			     DT_REG_ADDR(PPB_NODE) ||
		     (uint64_t)DT_REG_ADDR(PPB_NODE) + DT_REG_SIZE(PPB_NODE) <=
			     DT_REG_ADDR(PERIPHERAL_NODE),
	     "ARMv8-M MPU windows must not overlap");

/* ARMv8-M regions must not overlap; shared memory is mapped by devicetree. */
static const struct arm_mpu_region mpu_regions[] = {
	MPU_REGION_ENTRY(
		"PERIPHERALS", DT_REG_ADDR(PERIPHERAL_NODE),
		REGION_IO_ATTR(DT_REG_ADDR(PERIPHERAL_NODE), DT_REG_SIZE(PERIPHERAL_NODE))),
	MPU_REGION_ENTRY("PPB", DT_REG_ADDR(PPB_NODE),
			 REGION_IO_ATTR(DT_REG_ADDR(PPB_NODE), DT_REG_SIZE(PPB_NODE))),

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

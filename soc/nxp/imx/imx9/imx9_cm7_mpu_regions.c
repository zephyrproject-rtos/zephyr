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

#define PERIPHERAL_NODE DT_NODELABEL(mpu_peripheral)
#define PPB_NODE        DT_NODELABEL(mpu_ppb)
#define DDR_NODE        DT_NODELABEL(mpu_ddr)

#define MPU_DT_SIZE(node) REGION_CUSTOMED_MEMORY_SIZE(DT_REG_SIZE(node) / 1024)

/* REGION_CUSTOMED_MEMORY_SIZE() supports regions of at least 16 KiB. */
#define MPU_DT_ASSERT(node)                                                                        \
	BUILD_ASSERT(DT_NODE_HAS_STATUS_OKAY(node), "Required MPU window must be enabled");        \
	BUILD_ASSERT(DT_REG_SIZE(node) >= KB(16) &&                                                \
			     (DT_REG_SIZE(node) & (DT_REG_SIZE(node) - 1)) == 0,                   \
		     "MPU window size must be a power of two >= 16 KiB");                          \
	BUILD_ASSERT((DT_REG_ADDR(node) & (DT_REG_SIZE(node) - 1)) == 0,                           \
		     "MPU window base must align to its size")

MPU_DT_ASSERT(PERIPHERAL_NODE);
MPU_DT_ASSERT(PPB_NODE);
MPU_DT_ASSERT(DDR_NODE);

/* The architecture supplies a lowest-priority, no-access catch-all region. */
static const struct arm_mpu_region mpu_regions[] = {
	MPU_REGION_ENTRY("PERIPHERALS", DT_REG_ADDR(PERIPHERAL_NODE),
			 REGION_IO_ATTR(MPU_DT_SIZE(PERIPHERAL_NODE))),
	MPU_REGION_ENTRY("PPB", DT_REG_ADDR(PPB_NODE), REGION_PPB_ATTR(MPU_DT_SIZE(PPB_NODE))),

	/* Keep shared DDR non-cacheable and XN outside the selected application RAM. */
	MPU_REGION_ENTRY("DDR", DT_REG_ADDR(DDR_NODE),
			 REGION_RAM_NOCACHE_ATTR(MPU_DT_SIZE(DDR_NODE))),

#ifdef CONFIG_XIP
	/* Application mappings override the broader SoC regions above. */
	MPU_REGION_ENTRY("FLASH_0", CONFIG_FLASH_BASE_ADDRESS,
			 REGION_FLASH_ATTR(REGION_FLASH_SIZE)),
#endif
	MPU_REGION_ENTRY("SRAM_0", DT_CHOSEN_SRAM_ADDR, ARM_MPU_SRAM_REGION_ATTR(REGION_SRAM_SIZE)),
};

const struct arm_mpu_config mpu_config = {
	.num_regions = ARRAY_SIZE(mpu_regions),
	.mpu_regions = mpu_regions,
};

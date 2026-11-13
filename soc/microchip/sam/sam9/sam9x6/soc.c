/*
 * Copyright (C) 2026 Microchip Technology Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 */

#include <soc.h>
#include <zephyr/arch/arm/mmu/arm_mmu.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>

#define MMU_REGION_SFR_DEFN(name)								\
		IF_ENABLED(DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(name)),				\
			   (MMU_REGION_FLAT_ENTRY(#name, DT_REG_ADDR(DT_NODELABEL(name)),	\
						  DT_REG_SIZE(DT_NODELABEL(name)),		\
						  MT_STRONGLY_ORDERED | MPERM_R | MPERM_W),))

static const struct arm_mmu_region mmu_regions[] = {
	MMU_REGION_ENTRY("vectors", CONFIG_KERNEL_VM_BASE, 0, 0x1000,
			 MT_STRONGLY_ORDERED | MPERM_R | MPERM_X),

	MMU_REGION_SFR_DEFN(aic)
	MMU_REGION_SFR_DEFN(dbgu)
	MMU_REGION_SFR_DEFN(pit)
	MMU_REGION_SFR_DEFN(pit64b)
	MMU_REGION_SFR_DEFN(pmc)
};

const struct arm_mmu_config mmu_config = {
	.num_regions = ARRAY_SIZE(mmu_regions),
	.mmu_regions = mmu_regions,
};

void soc_early_init_hook(void)
{
	/* Apply SoC related preinit configuration */
}

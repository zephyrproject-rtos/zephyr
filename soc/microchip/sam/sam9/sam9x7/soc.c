/*
 * Copyright (C) 2025-2026 Microchip Technology Inc.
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

#define CONFIGURE_GCLK(idx, div, src)								\
	PMC_REGS->PMC_PCR = PMC_PCR_CMD(1) | PMC_PCR_GCLKEN(1) | PMC_PCR_EN(1) |		\
				PMC_PCR_GCLKDIV((div) - 1) | (src) |				\
				PMC_PCR_PID(idx);

static const struct arm_mmu_region mmu_regions[] = {
	MMU_REGION_ENTRY("vectors", CONFIG_KERNEL_VM_BASE, 0, 0x1000,
			 MT_STRONGLY_ORDERED | MPERM_R | MPERM_X),

	MMU_REGION_SFR_DEFN(aic)
	MMU_REGION_SFR_DEFN(dbgu)
	MMU_REGION_SFR_DEFN(lvdsc)
	MMU_REGION_SFR_DEFN(pioa)
	MMU_REGION_SFR_DEFN(piob)
	MMU_REGION_SFR_DEFN(pioc)
	MMU_REGION_SFR_DEFN(piod)
	MMU_REGION_SFR_DEFN(pit64b0)
	MMU_REGION_SFR_DEFN(pmc)
	MMU_REGION_SFR_DEFN(xlcdc)
};

const struct arm_mmu_config mmu_config = {
	.num_regions = ARRAY_SIZE(mmu_regions),
	.mmu_regions = mmu_regions,
};

void soc_early_init_hook(void)
{
	/* Enable Generic clock for PIT64B0 for system tick */
	CONFIGURE_GCLK(ID_PIT64B0, 40, PMC_PCR_GCLKCSS_PLLADIV2CLK);

	/*
	 * One peripheral clock, PIOA's, serves all PIO controllers. It is off after reset;
	 * reading a pin level needs it, driving one does not (DS60001813 25.3.1, 42.4.3).
	 */
	if (DT_HAS_COMPAT_STATUS_OKAY(microchip_pio_g1_gpio)) {
		PMC_REGS->PMC_PCR = PMC_PCR_CMD(1) | PMC_PCR_EN(1) | PMC_PCR_PID(ID_PIOA);
	}
}

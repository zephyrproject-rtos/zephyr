/*
 * Copyright (c) 2021 Weidmueller Interface GmbH & Co. KG
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/arch/cpu.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#include <cmsis_core.h>
#include <zephyr/arch/arm/mmu/arm_mmu.h>
#include "soc.h"

/* System Level Control Registers (SLCR) */
#define SLCR_UNLOCK     0x0008
#define SLCR_UNLOCK_KEY 0xdf0d
#define SLCR_PSS_RST_CTRL 0x0200
#define SLCR_SOFT_RST     BIT(0)

/* Snoop Control Unit (SCU) in the MPCore private region */
#define SCU_CTRL           0xF8F00000U
#define SCU_CTRL_ENABLE    BIT(0)
#define SCU_INVALIDATE     0xF8F0000CU
#define SCU_INVALIDATE_ALL 0xFFFFU

#define AXI_GPIO_MMU_ENTRY(id)\
	MMU_REGION_FLAT_ENTRY("axigpio",\
			      DT_REG_ADDR(id),\
			      DT_REG_SIZE(id),\
			      MT_DEVICE | MATTR_SHARED | MPERM_R | MPERM_W),

static const struct arm_mmu_region mmu_regions[] = {

	MMU_REGION_FLAT_ENTRY("vectors",
			      0x00000000,
			      0x1000,
			      MT_STRONGLY_ORDERED | MPERM_R | MPERM_X),
	MMU_REGION_FLAT_ENTRY("mpcore",
			      0xF8F00000,
			      0x2000,
			      MT_STRONGLY_ORDERED | MPERM_R | MPERM_W),
	MMU_REGION_FLAT_ENTRY("ocm",
			      DT_REG_ADDR(DT_CHOSEN(zephyr_ocm)),
			      DT_REG_SIZE(DT_CHOSEN(zephyr_ocm)),
			      MT_STRONGLY_ORDERED | MPERM_R | MPERM_W),
	/* ARM Arch timer, GIC are covered by the MPCore mapping */

#if defined(CONFIG_REBOOT) && DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(slcr))
	MMU_REGION_FLAT_ENTRY("slcr",
			      DT_REG_ADDR(DT_NODELABEL(slcr)),
			      DT_REG_SIZE(DT_NODELABEL(slcr)),
			      MT_STRONGLY_ORDERED | MPERM_R | MPERM_W),
#endif
DT_FOREACH_STATUS_OKAY(xlnx_xps_gpio_1_00_a, AXI_GPIO_MMU_ENTRY)

};

const struct arm_mmu_config mmu_config = {
	.num_regions = ARRAY_SIZE(mmu_regions),
	.mmu_regions = mmu_regions,
};

#if defined(CONFIG_REBOOT) && DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(slcr))
void sys_arch_reboot(int type)
{
	mm_reg_t base = DT_REG_ADDR(DT_NODELABEL(slcr));

	/* Both reboot types use the processing system software reset. */
	ARG_UNUSED(type);
	sys_write32(SLCR_UNLOCK_KEY, base + SLCR_UNLOCK);
	sys_write32(SLCR_SOFT_RST, base + SLCR_PSS_RST_CTRL);
	__DSB();
}
#endif

/* Platform-specific early initialization */

void soc_reset_hook(void)
{
	/*
	 * When coming out of u-boot rather than downloading the Zephyr binary
	 * via JTAG, a few things modified by u-boot have to be re-set to a
	 * suitable default value for Zephyr to run, namely:
	 *
	 * - u-boot places the exception vectors somewhere in RAM and then
	 *   lets the VBAR register point to them. Zephyr uses the default
	 *   vector table location at address zero (and maybe at some later
	 *   time alternatively the HIVECS position). If VBAR isn't reset
	 *   to zero, the system crashes during the first context switch when
	 *   SVC is invoked.
	 * - u-boot sets the following bits in the SCTLR register:
	 *   - [I] ICache enable
	 *   - [C] DCache enable
	 *   - [Z] Branch prediction enable
	 *   - [A] Enforce strict alignment enable
	 *   [I] and [C] will be enabled during the MMU init -> disable them
	 *   until then. [Z] is probably not harmful. [A] will cause a crash
	 *   as early as z_mem_manage_init when an unaligned access is performed
	 *   -> clear [A].
	 */

	uint32_t vbar = 0;

	__set_VBAR(vbar);

	uint32_t sctlr = __get_SCTLR();

	sctlr &= ~SCTLR_I_Msk;
	sctlr &= ~SCTLR_C_Msk;
	sctlr &= ~SCTLR_A_Msk;
	__set_SCTLR(sctlr);

	/*
	 * The FSBL enables the SCU, U-Boot SPL does not. Enable it, with its tag
	 * RAMs invalidated, before any core takes part in the coherency. Once the
	 * first core has done this, the check skips it on the second.
	 */
	if ((sys_read32(SCU_CTRL) & SCU_CTRL_ENABLE) == 0U) {
		sys_write32(SCU_INVALIDATE_ALL, SCU_INVALIDATE);
		sys_write32(sys_read32(SCU_CTRL) | SCU_CTRL_ENABLE, SCU_CTRL);
		__DSB();
	}

	/*
	 * Take part in the SCU coherency (ACTLR.SMP) and broadcast cache and TLB
	 * maintenance (ACTLR.FW) before the caches are enabled. This runs on
	 * every core; the FSBL sets the same bits on CPU 0 only.
	 */
	__set_ACTLR(__get_ACTLR() | ACTLR_SMP_Msk | ACTLR_FW_Msk);

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(slcr))
	mm_reg_t addr = DT_REG_ADDR(DT_NODELABEL(slcr));

	/* Unlock System Level Control Registers (SLCR) */
	sys_write32(SLCR_UNLOCK_KEY, addr + SLCR_UNLOCK);
#endif
}

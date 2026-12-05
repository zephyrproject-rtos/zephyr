/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/devicetree.h>
#include <zephyr/arch/arm64/cpu.h>
#include <zephyr/arch/arm64/lib_helpers.h>
#include <zephyr/drivers/interrupt_controller/gic.h>
#include <zephyr/arch/common/sys_io.h>
#include <zephyr/sys/sys_io.h>

#define GICR_BASE            DT_REG_ADDR_BY_IDX(DT_INST(0, arm_gic), 1)
#define GICR_FRAME_STRIDE    0x20000UL
#define GICR_SGI_FRAME_OFF   0x10000UL
#define GICR_WAKER           0x14UL
#define GICR_WAKER_PS        BIT(1)
#define GICR_WAKER_CA        BIT(2)
#define GICD_IGROUPR(n)      (GIC_DIST_BASE + 0x80UL + 4UL * (n))
#define GICD_IGROUPMODR(n)   (GIC_DIST_BASE + 0xd00UL + 4UL * (n))
#define GICR_IGROUPR0_OFF    0x80UL
#define GICR_IGROUPMODR0_OFF 0xd00UL

/* ARE_S | ARE_NS | EnableGrp1S | EnableGrp1NS | EnableGrp0 */
#define GICD_CTLR_ALL_ENABLED 0x37U

/*
 * Without TF-A the GIC is still in its reset state, where every interrupt is Group 0.
 * Zephyr runs in Non-secure state and cannot reconfigure those, so this is done from EL3.
 */
void z_arm64_el3_plat_init(void)
{
	uint32_t num_words = (sys_read32(GICD_TYPER) & GICD_TYPER_ITLINESNUM_MASK) + 1U;
	mem_addr_t rdist = GICR_BASE + MPIDR_AFFLVL(GET_MPIDR(), 0) * GICR_FRAME_STRIDE;

	sys_write32(GICD_CTLR_ALL_ENABLED, GICD_CTLR);
	write_sysreg(1, ICC_IGRPEN1_EL3);

	/* Word 0 covers SGIs and PPIs, which are banked in the redistributor */
	for (uint32_t i = 1U; i < num_words; i++) {
		sys_write32(0xffffffffU, GICD_IGROUPR(i));
		sys_write32(0U, GICD_IGROUPMODR(i));
	}

	sys_write32(sys_read32(rdist + GICR_WAKER) & ~GICR_WAKER_PS, rdist + GICR_WAKER);
	while ((sys_read32(rdist + GICR_WAKER) & GICR_WAKER_CA) != 0U) {
	}

	sys_write32(0xffffffffU, rdist + GICR_SGI_FRAME_OFF + GICR_IGROUPR0_OFF);
	sys_write32(0U, rdist + GICR_SGI_FRAME_OFF + GICR_IGROUPMODR0_OFF);
}

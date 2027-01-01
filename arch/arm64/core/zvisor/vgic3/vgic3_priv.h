/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_ARCH_ARM64_CORE_ZVISOR_VGIC3_VGIC3_PRIV_H_
#define ZEPHYR_ARCH_ARM64_CORE_ZVISOR_VGIC3_VGIC3_PRIV_H_

#include <zephyr/drivers/interrupt_controller/gic.h>
#include <zephyr/sys/sys_io.h>

#include "vgic3.h"

extern mem_addr_t gic_rdists[CONFIG_MP_MAX_NUM_CPUS];

/* Offsets common to the distributor and to the SGI frame of a redistributor */
#define REG_IGROUPR	0x080
#define REG_ISENABLER	0x100
#define REG_ICENABLER	0x180
#define REG_ISPENDR	0x200
#define REG_ICPENDR	0x280
#define REG_ISACTIVER	0x300
#define REG_ICACTIVER	0x380
#define REG_IPRIORITYR	0x400
#define REG_IPRIORITYR_END 0x800
#define REG_ICFGR	0xc00
#define REG_ICFGR_END	0xd00

#define GICR_SGI_FRAME	0x10000

#define CTLR_ENABLE_GRP1 BIT(1)

BUILD_ASSERT(ARM64_VGIC3_NUM_BANKS <= 32, "pending_banks bitmask requires at most 32 banks");
BUILD_ASSERT(CONFIG_MP_MAX_NUM_CPUS <= 32, "sync pinned bitmask requires at most 32 CPUs");

static inline struct arm64_vgic3_bank *arm64_vgic3_bank_get(struct arm64_vgic3_cpu *cpu,
							    unsigned int n)
{
	return n == 0U ? &cpu->sgi_ppi : &cpu->gic->spi[n - 1U];
}

/* Write the bit of an SPI in a bitmap register of the physical distributor */
static inline void arm64_vgic3_phys_write(uint32_t reg, uint32_t pintid)
{
	sys_write32(BIT(pintid % 32U), GIC_DIST_BASE + reg + 4U * (pintid / 32U));
}

/* Mark bank n as potentially having work for a vCPU */
static inline void arm64_vgic3_mark_bank(struct arm64_vgic3_cpu *cpu, unsigned int n)
{
	(void)atomic_or(&cpu->pending_banks, (atomic_val_t)BIT(n));
}

/* Mark bank n as potentially having work for all vCPUs */
static inline void arm64_vgic3_mark_bank_all(struct arm64_vgic3 *gic, unsigned int n)
{
	for (unsigned int i = 0; i < gic->num_cpus; i++) {
		arm64_vgic3_mark_bank(&gic->cpus[i], n);
	}
}

/* Merge lockless SGI pending bits into cpu->sgi_ppi.pending. Lock held. */
void arm64_vgic3_absorb_sgi(struct arm64_vgic3_cpu *cpu);

/* Find a virtual CPU, or get NULL */
struct arm64_vgic3_cpu *arm64_vgic3_cpu_by_affinity(struct arm64_vgic3 *gic, uint32_t affinity);

/* Move the list registers of a CPU outside the guest back into the banks */
void arm64_vgic3_cpu_fold(struct arm64_vgic3_cpu *cpu);

/* Mask of deliverable interrupts in a bank */
static inline uint32_t arm64_vgic3_deliverable(const struct arm64_vgic3 *gic,
					       const struct arm64_vgic3_bank *bank)
{
	return (gic->ctlr & CTLR_ENABLE_GRP1) != 0U ? bank->pending & bank->enabled : 0U;
}

#endif /* ZEPHYR_ARCH_ARM64_CORE_ZVISOR_VGIC3_VGIC3_PRIV_H_ */

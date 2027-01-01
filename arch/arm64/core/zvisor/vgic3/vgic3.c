/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Virtual GICv3
 *
 * The guest uses the virtual CPU interface of the hardware. The distributor and
 * the redistributors are emulated: their state is kept in banks, except while
 * an interrupt is in a list register of a running virtual CPU. Exits fold
 * active list registers back into the banks, and entries refill them only when
 * pending work exists. Register accesses synchronize only the virtual CPUs that
 * hold affected list registers.
 *
 * Hardware interrupts are level-triggered. While the guest handles one, the
 * physical interrupt is active. The end of the virtual interrupt deactivates
 * it, and the hardware signals it again if its line is still asserted.
 */

#include <string.h>

#include <zephyr/arch/cpu.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/barrier.h>
#include <kernel_arch_func.h>

#include "vgic3_priv.h"

void arm64_vgic3_cpu_kick(struct arm64_vgic3_cpu *cpu)
{
	z_arm64_zvisor_ipi(cpu->pcpu);
}

void arm64_vgic3_absorb_sgi(struct arm64_vgic3_cpu *cpu)
{
	uint32_t sgis;

	if (atomic_get(&cpu->sgi_pending) == 0) {
		return;
	}

	/* Publish bank 0 before clearing sgi_pending so both are never zero simultaneously */
	arm64_vgic3_mark_bank(cpu, 0U);
	sgis = (uint32_t)atomic_clear(&cpu->sgi_pending);
	cpu->sgi_ppi.pending |= sgis;
}

struct arm64_vgic3_cpu *arm64_vgic3_cpu_by_affinity(struct arm64_vgic3 *gic, uint32_t affinity)
{
	for (unsigned int i = 0; i < gic->num_cpus; i++) {
		if (gic->cpus[i].affinity == affinity) {
			return &gic->cpus[i];
		}
	}

	return NULL;
}

void arm64_vgic3_cpu_set_ppi(struct arm64_vgic3_cpu *cpu, uint32_t intid, bool level)
{
	uint32_t bit = BIT(intid);
	k_spinlock_key_t key = k_spin_lock(&cpu->gic->lock);
	bool active = (cpu->sgi_ppi.active & bit) != 0U;

	if (level && !active) {
		cpu->sgi_ppi.pending |= bit;
		arm64_vgic3_mark_bank(cpu, 0U);
	} else {
		cpu->sgi_ppi.pending &= ~bit;
	}

	/* An asserted line must not end every guest run */
	sys_write32(bit, gic_rdists[cpu->pcpu] + GICR_SGI_FRAME +
				 (level || active ? REG_ISACTIVER : REG_ICACTIVER));
	barrier_dsync_fence_full();

	k_spin_unlock(&cpu->gic->lock, key);
}

void arm64_vgic3_cpu_clear_ppi(struct arm64_vgic3_cpu *cpu, uint32_t intid)
{
	uint32_t bit = BIT(intid);
	mem_addr_t sgi_base = gic_rdists[cpu->pcpu] + GICR_SGI_FRAME;

	sys_write32(bit, sgi_base + REG_ICACTIVER);
	sys_write32(bit, sgi_base + REG_ICPENDR);
	barrier_dsync_fence_full();
}

void arm64_vgic3_forward_irq(struct arm64_vgic3 *gic, uint32_t intid)
{
	unsigned int n = intid / 32U;
	struct arm64_vgic3_bank *bank = &gic->spi[n - 1U];
	unsigned int i = intid % 32U;
	uint32_t bit = BIT(i);
	k_spinlock_key_t key = k_spin_lock(&gic->lock);

	if ((bank->hw & bit) != 0U) {
		/* Keep the asserted line quiet until a virtual CPU takes the interrupt */
		arm_gic_irq_disable(bank->pintid[i]);
		if (!gic->resetting && (bank->enabled & bit) != 0U) {
			struct arm64_vgic3_cpu *target =
				arm64_vgic3_cpu_by_affinity(gic, bank->route[i]);

			bank->pending |= bit;
			if (target != NULL) {
				arm64_vgic3_mark_bank(target, n);
				arm64_vgic3_cpu_kick(target);
			}
		}
	}

	k_spin_unlock(&gic->lock, key);
}

void arm64_vgic3_send_sgi(struct arm64_vgic3_cpu *cpu, uint64_t val)
{
	struct arm64_vgic3 *gic = cpu->gic;
	bool all_others = (val & BIT64(40)) != 0U;
	uint32_t cluster = ((val >> 16) & GENMASK64(23, 16)) | ((val >> 8) & GENMASK64(15, 8));
	uint32_t targets = val & 0xffffU;
	uint32_t bit = BIT((val >> 24) & 0xfU);

	for (unsigned int i = 0; i < gic->num_cpus; i++) {
		uint32_t affinity = gic->cpus[i].affinity;
		bool targeted = (affinity & ~0xffU) == cluster &&
				(targets & BIT(affinity & 0xffU)) != 0U;

		if (all_others ? i != cpu->id : targeted) {
			(void)atomic_or(&gic->cpus[i].sgi_pending, (atomic_val_t)bit);
			if (i != cpu->id) {
				arm64_vgic3_cpu_kick(&gic->cpus[i]);
			}
		}
	}
}

void arm64_vgic3_reset_begin(struct arm64_vgic3 *gic)
{
	k_spinlock_key_t key = k_spin_lock(&gic->lock);

	gic->resetting = true;
	k_spin_unlock(&gic->lock, key);

	/* Quiesce previously assigned physical SPIs before clearing software state */
	for (unsigned int n = 0; n < ARM64_VGIC3_NUM_BANKS - 1U; n++) {
		uint32_t hw = gic->spi[n].hw;

		while (hw != 0U) {
			unsigned int i = find_lsb_set(hw) - 1U;
			uint32_t pintid = gic->spi[n].pintid[i];

			hw &= ~BIT(i);
			arm_gic_irq_disable(pintid);
			arm64_vgic3_phys_write(REG_ICACTIVER, pintid);
		}
	}

	key = k_spin_lock(&gic->lock);
	gic->ctlr = 0U;
	memset(gic->spi, 0, sizeof(gic->spi));
	for (unsigned int i = 0; i < gic->num_cpus; i++) {
		memset(&gic->cpus[i].sgi_ppi, 0, sizeof(gic->cpus[i].sgi_ppi));
		memset(gic->cpus[i].lr, 0, sizeof(gic->cpus[i].lr));
		gic->cpus[i].used_lrs = 0U;
		gic->cpus[i].sync_waiters = 0U;
		gic->cpus[i].hcr = 0U;
		(void)atomic_clear(&gic->cpus[i].lrs_live);
		(void)atomic_clear(&gic->cpus[i].sgi_pending);
		(void)atomic_clear(&gic->cpus[i].pending_banks);
		gic->cpus[i].asleep = true;
	}
	k_spin_unlock(&gic->lock, key);
}

void arm64_vgic3_assign_irq(struct arm64_vgic3 *gic, uint32_t intid, uint32_t pintid)
{
	struct arm64_vgic3_bank *bank = &gic->spi[intid / 32U - 1U];
	unsigned int i = intid % 32U;
	k_spinlock_key_t key;

	arm_gic_irq_disable(pintid);
	arm64_vgic3_phys_write(REG_ICACTIVER, pintid);
	arm_gic_irq_set_affinity(pintid, gic->cpus[0].mpidr);

	key = k_spin_lock(&gic->lock);
	bank->pintid[i] = pintid;
	bank->route[i] = gic->cpus[0].affinity;
	bank->hw |= BIT(i);
	k_spin_unlock(&gic->lock, key);
}

void arm64_vgic3_reset_end(struct arm64_vgic3 *gic)
{
	k_spinlock_key_t key = k_spin_lock(&gic->lock);

	gic->resetting = false;
	k_spin_unlock(&gic->lock, key);
}

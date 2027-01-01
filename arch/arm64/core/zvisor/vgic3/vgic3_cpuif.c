/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

/* Virtual CPU interface: list registers */

#include <limits.h>
#include <string.h>

#include <zephyr/arch/cpu.h>
#include <zephyr/arch/arm64/cpu.h>
#include <zephyr/arch/arm64/lib_helpers.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/barrier.h>

#include "vgic3_priv.h"

#define ICH_AP0R0_EL2	S3_4_C12_C8_0
#define ICH_AP0R1_EL2	S3_4_C12_C8_1
#define ICH_AP0R2_EL2	S3_4_C12_C8_2
#define ICH_AP0R3_EL2	S3_4_C12_C8_3
#define ICH_AP1R0_EL2	S3_4_C12_C9_0
#define ICH_AP1R1_EL2	S3_4_C12_C9_1
#define ICH_AP1R2_EL2	S3_4_C12_C9_2
#define ICH_AP1R3_EL2	S3_4_C12_C9_3
#define ICH_HCR_EL2	S3_4_C12_C11_0
#define ICH_VTR_EL2	S3_4_C12_C11_1
#define ICH_VMCR_EL2	S3_4_C12_C11_7
#define ICH_LR0_EL2	S3_4_C12_C12_0
#define ICH_LR1_EL2	S3_4_C12_C12_1
#define ICH_LR2_EL2	S3_4_C12_C12_2
#define ICH_LR3_EL2	S3_4_C12_C12_3
#define ICH_LR4_EL2	S3_4_C12_C12_4
#define ICH_LR5_EL2	S3_4_C12_C12_5
#define ICH_LR6_EL2	S3_4_C12_C12_6
#define ICH_LR7_EL2	S3_4_C12_C12_7
#define ICH_LR8_EL2	S3_4_C12_C13_0
#define ICH_LR9_EL2	S3_4_C12_C13_1
#define ICH_LR10_EL2	S3_4_C12_C13_2
#define ICH_LR11_EL2	S3_4_C12_C13_3
#define ICH_LR12_EL2	S3_4_C12_C13_4
#define ICH_LR13_EL2	S3_4_C12_C13_5
#define ICH_LR14_EL2	S3_4_C12_C13_6
#define ICH_LR15_EL2	S3_4_C12_C13_7

#define ICH_HCR_EN	BIT64(0)
#define ICH_HCR_UIE	BIT64(1)	/* exit when at most one list register is in use */

#define ICH_VTR_LISTREGS_MASK	0x1fU
#define ICH_VTR_PREBITS_SHIFT	26
#define ICH_VTR_PREBITS_MASK	0x7U

#define LR_PENDING	BIT64(62)
#define LR_ACTIVE	BIT64(63)
#define LR_HW		BIT64(61)
#define LR_GROUP1	BIT64(60)
#define LR_EOI		BIT64(41)
#define LR_PRIO_SHIFT	48
#define LR_PINTID_SHIFT	32

/* Interrupt of the virtual CPU interface, assigned by the Arm BSA */
#define MAINTENANCE_IRQ	25
#define ARM64_VGIC3_NO_IRQ	UINT32_MAX

bool arm64_vgic3_cpu_probe(void)
{
	uint64_t vtr = read_sysreg(ICH_VTR_EL2);
	uint32_t num_lrs = (uint32_t)(vtr & ICH_VTR_LISTREGS_MASK) + 1U;

	return num_lrs >= ARM64_VGIC3_NUM_LRS;
}

#define CLEAR_LR(n, _)                                                                             \
	if (num_lrs > (n)) {                                                                       \
		zero_sysreg(ICH_LR##n##_EL2);                                                      \
	}

static void clear_hw_lrs(uint32_t num_lrs)
{
	LISTIFY(16, CLEAR_LR, (;));
}

static void write_hw_lr(unsigned int idx, uint64_t val)
{
	switch (idx) {
	case 0U:
		write_sysreg(val, ICH_LR0_EL2);
		break;
	case 1U:
		write_sysreg(val, ICH_LR1_EL2);
		break;
	case 2U:
		write_sysreg(val, ICH_LR2_EL2);
		break;
	case 3U:
		write_sysreg(val, ICH_LR3_EL2);
		break;
	default:
		break;
	}
}

static uint64_t read_and_clear_hw_lr(unsigned int idx)
{
	uint64_t val = 0U;

	switch (idx) {
	case 0U:
		val = read_sysreg(ICH_LR0_EL2);
		zero_sysreg(ICH_LR0_EL2);
		break;
	case 1U:
		val = read_sysreg(ICH_LR1_EL2);
		zero_sysreg(ICH_LR1_EL2);
		break;
	case 2U:
		val = read_sysreg(ICH_LR2_EL2);
		zero_sysreg(ICH_LR2_EL2);
		break;
	case 3U:
		val = read_sysreg(ICH_LR3_EL2);
		zero_sysreg(ICH_LR3_EL2);
		break;
	default:
		break;
	}

	return val;
}

void arm64_vgic3_cpu_fold(struct arm64_vgic3_cpu *cpu)
{
	uint8_t count = cpu->used_lrs;

	if (count == 0U) {
		return;
	}

	for (unsigned int i = 0; i < count; i++) {
		uint64_t lr = cpu->lr[i];
		uint32_t intid;
		unsigned int n;
		struct arm64_vgic3_bank *bank;
		uint32_t bit;

		cpu->lr[i] = 0U;
		if (lr == 0U) {
			continue;
		}

		intid = (uint32_t)lr;
		n = intid / 32U;
		bank = arm64_vgic3_bank_get(cpu, n);
		bit = BIT(intid % 32U);

		bank->in_lr &= ~bit;
		if ((lr & LR_ACTIVE) != 0U) {
			bank->active |= bit;
			bank->owner[intid % 32U] = cpu->id;
			arm64_vgic3_mark_bank(cpu, n);
		}
		if ((lr & LR_PENDING) != 0U) {
			/* The line of a hardware interrupt decides whether it is pending */
			if ((lr & LR_HW) == 0U) {
				bank->pending |= bit;
				if (n == 0U) {
					arm64_vgic3_mark_bank(cpu, 0U);
				} else {
					struct arm64_vgic3_cpu *route = arm64_vgic3_cpu_by_affinity(
						cpu->gic, bank->route[intid % 32U]);

					if (route != NULL) {
						arm64_vgic3_mark_bank(route, n);
					}
				}
			} else if (intid >= 32U) {
				arm64_vgic3_phys_write(REG_ICACTIVER, bank->pintid[intid % 32U]);
			}
		}

		/* If a rerouted SPI finished EOI while pending, wake its new target */
		if (intid >= 32U && (lr & LR_ACTIVE) == 0U &&
		    (arm64_vgic3_deliverable(cpu->gic, bank) & bit) != 0U) {
			struct arm64_vgic3_cpu *target =
				arm64_vgic3_cpu_by_affinity(cpu->gic, bank->route[intid % 32U]);

			if (target != NULL) {
				arm64_vgic3_mark_bank(target, n);
				if (target != cpu) {
					arm64_vgic3_cpu_kick(target);
				}
			}
		}
	}

	cpu->used_lrs = 0U;
}

/* Find the next interrupt for a list register within the candidate bank mask */
static uint32_t next_irq(struct arm64_vgic3_cpu *cpu, uint32_t bank_mask)
{
	unsigned int best_prio = UINT_MAX;
	uint32_t best = ARM64_VGIC3_NO_IRQ;
	uint32_t mask = bank_mask & (uint32_t)BIT_MASK(ARM64_VGIC3_NUM_BANKS);

	while (mask != 0U) {
		unsigned int n = find_lsb_set(mask) - 1U;
		const struct arm64_vgic3_bank *bank = arm64_vgic3_bank_get(cpu, n);
		uint32_t todo =
			(bank->active | arm64_vgic3_deliverable(cpu->gic, bank)) & ~bank->in_lr;

		mask &= ~BIT(n);
		while (todo != 0U) {
			unsigned int i = find_lsb_set(todo) - 1U;
			bool active = (bank->active & BIT(i)) != 0U;
			unsigned int prio = active ? 0U : bank->prio[i] + 1U;
			bool targeted;

			todo &= ~BIT(i);
			if (n == 0U) {
				targeted = true;
			} else if (active) {
				targeted = bank->owner[i] == cpu->id;
			} else {
				targeted = bank->route[i] == cpu->affinity;
			}
			if (targeted && prio < best_prio) {
				best_prio = prio;
				best = (n * 32U) + i;
			}
		}
	}

	return best;
}

static bool phys_spi_active(uint32_t pintid)
{
	mem_addr_t reg = GIC_DIST_BASE + REG_ISACTIVER + 4U * (pintid / 32U);

	return (sys_read32(reg) & BIT(pintid % 32U)) != 0U;
}

/*
 * Check if any deliverable inactive hardware SPI routed to this vCPU is still
 * physically active on the previous host CPU awaiting EOI in isr_wrapper.
 */
static uint32_t pending_hw_spi_active(struct arm64_vgic3_cpu *cpu, uint32_t bank_mask)
{
	uint32_t mask = bank_mask & (uint32_t)BIT_MASK(ARM64_VGIC3_NUM_BANKS) & ~BIT(0);

	while (mask != 0U) {
		unsigned int n = find_lsb_set(mask) - 1U;
		const struct arm64_vgic3_bank *bank = arm64_vgic3_bank_get(cpu, n);
		uint32_t todo = arm64_vgic3_deliverable(cpu->gic, bank) & bank->hw &
				~bank->active & ~bank->in_lr;

		mask &= ~BIT(n);
		while (todo != 0U) {
			unsigned int i = find_lsb_set(todo) - 1U;

			todo &= ~BIT(i);
			if (bank->route[i] == cpu->affinity && phys_spi_active(bank->pintid[i])) {
				return bank->pintid[i];
			}
		}
	}

	return 0U;
}

/* Move an interrupt from its bank to a list register value */
static uint64_t take_irq(struct arm64_vgic3_cpu *cpu, unsigned int intid, bool *hw_written)
{
	struct arm64_vgic3_bank *bank = arm64_vgic3_bank_get(cpu, intid / 32U);
	unsigned int i = intid % 32U;
	uint32_t bit = BIT(i);
	bool was_active = (bank->active & bit) != 0U;
	uint64_t lr = LR_GROUP1 | ((uint64_t)bank->prio[i] << LR_PRIO_SHIFT) | intid;

	/* An interrupt has one list register, even when active and pending */
	if ((arm64_vgic3_deliverable(cpu->gic, bank) & bit) != 0U) {
		if (intid < 32U || bank->route[i] == cpu->affinity) {
			lr |= LR_PENDING;
			bank->pending &= ~bit;
		} else if ((bank->hw & bit) == 0U) {
			/* Exit on EOI so the new route target receives the pending SPI */
			lr |= LR_EOI;
		}
	}
	if (was_active) {
		lr |= LR_ACTIVE;
		bank->active &= ~bit;
	}

	bank->in_lr |= bit;
	bank->lr_cpu[i] = cpu->id;

	if ((bank->hw & bit) != 0U) {
		uint32_t pintid = bank->pintid[i];

		lr |= LR_HW | ((uint64_t)pintid << LR_PINTID_SHIFT);
		if (intid >= 32U) {
			arm64_vgic3_phys_write(REG_ISACTIVER, pintid);
			if ((bank->enabled & bit) != 0U) {
				arm64_vgic3_phys_write(REG_ISENABLER, pintid);
			}
			*hw_written = true;
		}
	}

	return lr;
}

bool arm64_vgic3_cpu_pending(struct arm64_vgic3_cpu *cpu)
{
	k_spinlock_key_t key = k_spin_lock(&cpu->gic->lock);
	bool pending;

	arm64_vgic3_absorb_sgi(cpu);
	pending = next_irq(cpu, (uint32_t)BIT_MASK(ARM64_VGIC3_NUM_BANKS)) != ARM64_VGIC3_NO_IRQ;
	k_spin_unlock(&cpu->gic->lock, key);

	return pending;
}

bool arm64_vgic3_cpu_enter(struct arm64_vgic3_cpu *cpu)
{
	k_spinlock_key_t key;
	uint32_t banks;
	uint64_t hcr = ICH_HCR_EN;
	uint8_t count = 0U;
	bool hw_written = false;

	if (atomic_get(&cpu->sgi_pending) == 0 && atomic_get(&cpu->pending_banks) == 0) {
		return true;
	}

	key = k_spin_lock(&cpu->gic->lock);
	arm64_vgic3_absorb_sgi(cpu);
	banks = (uint32_t)atomic_get(&cpu->pending_banks);
	if (cpu->sync_waiters > 0U || pending_hw_spi_active(cpu, banks) != 0U) {
		k_spin_unlock(&cpu->gic->lock, key);
		return false;
	}

	banks = (uint32_t)atomic_clear(&cpu->pending_banks);
	for (unsigned int i = 0; i < ARM64_VGIC3_NUM_LRS; i++) {
		uint32_t intid = next_irq(cpu, banks);

		if (intid == ARM64_VGIC3_NO_IRQ) {
			break;
		}
		cpu->lr[i] = take_irq(cpu, intid, &hw_written);
		count++;
	}
	if (count == ARM64_VGIC3_NUM_LRS && next_irq(cpu, banks) != ARM64_VGIC3_NO_IRQ) {
		hcr |= ICH_HCR_UIE;
		(void)atomic_or(&cpu->pending_banks, (atomic_val_t)banks);
	}

	cpu->used_lrs = count;
	if (count > 0U) {
		(void)atomic_set(&cpu->lrs_live, 1);
	}
	k_spin_unlock(&cpu->gic->lock, key);

	if (hw_written) {
		/* Ensure physical SPI activation reaches the GIC before LR_HW */
		barrier_dsync_fence_full();
	}
	for (unsigned int i = 0; i < count; i++) {
		write_hw_lr(i, cpu->lr[i]);
	}
	if (hcr != cpu->hcr) {
		cpu->hcr = hcr;
		write_sysreg(hcr, ICH_HCR_EL2);
	}

	return true;
}

void arm64_vgic3_cpu_exit(struct arm64_vgic3_cpu *cpu)
{
	uint8_t count = cpu->used_lrs;
	k_spinlock_key_t key;

	if (count == 0U) {
		return;
	}

	for (unsigned int i = 0; i < count; i++) {
		cpu->lr[i] = read_and_clear_hw_lr(i);
	}
	if ((cpu->hcr & ICH_HCR_UIE) != 0U) {
		cpu->hcr = ICH_HCR_EN;
		write_sysreg(cpu->hcr, ICH_HCR_EL2);
	}
	barrier_isync_fence_full();

	(void)atomic_clear(&cpu->lrs_live);

	key = k_spin_lock(&cpu->gic->lock);
	arm64_vgic3_cpu_fold(cpu);
	k_spin_unlock(&cpu->gic->lock, key);
}

void arm64_vgic3_cpu_reset(struct arm64_vgic3_cpu *cpu, uint32_t ppis)
{
	uint64_t vtr = read_sysreg(ICH_VTR_EL2);
	uint32_t num_lrs = (uint32_t)(vtr & ICH_VTR_LISTREGS_MASK) + 1U;
	uint32_t pre_bits = (uint32_t)((vtr >> ICH_VTR_PREBITS_SHIFT) & ICH_VTR_PREBITS_MASK) + 1U;
	k_spinlock_key_t key = k_spin_lock(&cpu->gic->lock);

	cpu->sgi_ppi = (struct arm64_vgic3_bank){.hw = ppis};
	ARRAY_FOR_EACH(cpu->sgi_ppi.pintid, i) {
		cpu->sgi_ppi.pintid[i] = i;
	}
	memset(cpu->lr, 0, sizeof(cpu->lr));
	cpu->used_lrs = 0U;
	(void)atomic_clear(&cpu->lrs_live);
	(void)atomic_clear(&cpu->sgi_pending);
	/* Scan shared SPI banks once on first entry in case SPIs arrived while offline */
	(void)atomic_set(&cpu->pending_banks,
			 (atomic_val_t)(BIT_MASK(ARM64_VGIC3_NUM_BANKS) & ~BIT(0)));
	cpu->asleep = true;

	k_spin_unlock(&cpu->gic->lock, key);

	if (ppis != 0U) {
		mem_addr_t sgi_base = gic_rdists[cpu->pcpu] + GICR_SGI_FRAME;

		sys_write32(ppis, sgi_base + REG_ICACTIVER);
		sys_write32(ppis, sgi_base + REG_ICPENDR);
		barrier_dsync_fence_full();
	}

	zero_sysreg(ICH_HCR_EL2);
	zero_sysreg(ICH_VMCR_EL2);
	zero_sysreg(ICH_AP0R0_EL2);
	zero_sysreg(ICH_AP1R0_EL2);
	if (pre_bits >= 6U) {
		zero_sysreg(ICH_AP0R1_EL2);
		zero_sysreg(ICH_AP1R1_EL2);
	}
	if (pre_bits >= 7U) {
		zero_sysreg(ICH_AP0R2_EL2);
		zero_sysreg(ICH_AP0R3_EL2);
		zero_sysreg(ICH_AP1R2_EL2);
		zero_sysreg(ICH_AP1R3_EL2);
	}
	clear_hw_lrs(num_lrs);
	cpu->hcr = ICH_HCR_EN;
	write_sysreg(cpu->hcr, ICH_HCR_EL2);
	write_sysreg(ICC_SRE_ELx_SRE_BIT | ICC_SRE_ELx_DFB_BIT | ICC_SRE_ELx_DIB_BIT, ICC_SRE_EL1);
	barrier_isync_fence_full();
}

void arm64_vgic3_cpu_cleanup(struct arm64_vgic3_cpu *cpu)
{
	uint64_t vtr = read_sysreg(ICH_VTR_EL2);
	uint32_t num_lrs = (uint32_t)(vtr & ICH_VTR_LISTREGS_MASK) + 1U;
	k_spinlock_key_t key;

	zero_sysreg(ICH_HCR_EL2);
	cpu->hcr = 0U;
	clear_hw_lrs(num_lrs);
	barrier_isync_fence_full();

	(void)atomic_clear(&cpu->lrs_live);

	key = k_spin_lock(&cpu->gic->lock);
	arm64_vgic3_cpu_fold(cpu);
	(void)atomic_clear(&cpu->sgi_pending);
	(void)atomic_clear(&cpu->pending_banks);
	k_spin_unlock(&cpu->gic->lock, key);
}

/* The interrupt only has to end the guest run, which removes its cause */
static void maintenance_isr(const void *arg)
{
	ARG_UNUSED(arg);
}

void arm64_vgic3_cpu_init(void)
{
	IRQ_CONNECT(MAINTENANCE_IRQ, IRQ_DEFAULT_PRIORITY, maintenance_isr, NULL, IRQ_TYPE_LEVEL);
	irq_enable(MAINTENANCE_IRQ);
}

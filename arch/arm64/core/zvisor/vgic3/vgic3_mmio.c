/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

/* Emulation of the distributor and redistributor registers */

#include <zephyr/arch/cpu.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>

#include "vgic3_priv.h"

#define GICD_REG_CTLR	0x0000
#define GICD_REG_TYPER	0x0004
#define GICD_REG_IROUTER 0x6000
#define GICR_REG_TYPER	0x0008
#define GICR_REG_WAKER	0x0014
#define GIC_REG_PIDR2	0xffe8

#define CTLR_ENABLE_MASK BIT_MASK(2)
#define CTLR_ARE	BIT(4)
#define CTLR_DS		BIT(6)
#define TYPER_IDBITS_10	(9U << 19)
#define TYPER_NO1N	BIT(25)
#define TYPER_LAST	BIT(4)
#define WAKER_SLEEP	BIT(1)
#define WAKER_ASLEEP	BIT(2)
#define PIDR2_GICV3	0x30U
#define IROUTER_AFF_MASK 0x00ffffffU

static bool access_valid(bool dist, uint32_t off, unsigned int size)
{
	uint32_t sgi_off;

	if ((size != 1U && size != 2U && size != 4U && size != 8U) || !IS_ALIGNED(off, size)) {
		return false;
	}

	if (size == 8U) {
		if (dist) {
			return off >= GICD_REG_IROUTER + 8U * 32U &&
			       off < GICD_REG_IROUTER + 8U * 32U * ARM64_VGIC3_NUM_BANKS;
		}
		return off == GICR_REG_TYPER;
	}

	if (size < 4U) {
		if (dist) {
			return off >= REG_IPRIORITYR && off < REG_IPRIORITYR_END;
		}
		if (off < GICR_SGI_FRAME) {
			return false;
		}
		sgi_off = off - GICR_SGI_FRAME;
		return sgi_off >= REG_IPRIORITYR && sgi_off < REG_IPRIORITYR_END;
	}

	return true;
}

static bool fixed_read(struct arm64_vgic3_cpu *target, bool dist, uint32_t off, unsigned int size,
		       uint64_t *val)
{
	if (dist) {
		if (off == GICD_REG_TYPER && size == 4U) {
			*val = TYPER_NO1N | TYPER_IDBITS_10 | (ARM64_VGIC3_NUM_BANKS - 1U);
			return true;
		}
		if (off == GIC_REG_PIDR2 && size == 4U) {
			*val = PIDR2_GICV3;
			return true;
		}
		if (off >= REG_IGROUPR && off < REG_IGROUPR + 4U * ARM64_VGIC3_NUM_BANKS &&
		    size == 4U) {
			*val = off == REG_IGROUPR ? 0U : UINT32_MAX;
			return true;
		}
		return false;
	}

	if (off == GICR_REG_TYPER) {
		uint64_t low = ((uint64_t)target->id << 8) |
			       (target->id == target->gic->num_cpus - 1U ? TYPER_LAST : 0U);

		*val = size == 8U ? low | ((uint64_t)target->affinity << 32) : low;
		return true;
	}
	if (off == GICR_REG_TYPER + 4U && size == 4U) {
		*val = target->affinity;
		return true;
	}
	if (off == GIC_REG_PIDR2 && size == 4U) {
		*val = PIDR2_GICV3;
		return true;
	}
	if (off == GICR_SGI_FRAME + REG_IGROUPR && size == 4U) {
		*val = UINT32_MAX;
		return true;
	}

	return false;
}

struct arm64_vgic3_sync_ctx {
	struct arm64_vgic3 *gic;
	k_spinlock_key_t key;
	uint32_t pinned;
};

/*
 * Ensure every vCPU in mask has no unfolded hardware LRs and fold its state
 * into the banks. Drops gic->lock only when a target still holds live hardware
 * LRs, pinning every target in mask first so none can load LRs until
 * sync_release().
 */
static void sync_cpus(struct arm64_vgic3_sync_ctx *sync, uint32_t mask)
{
	struct arm64_vgic3 *gic = sync->gic;
	uint32_t wait = 0U;
	uint32_t todo = mask;

	while (todo != 0U) {
		unsigned int id = find_lsb_set(todo) - 1U;
		uint32_t cpu_bit = (uint32_t)BIT(id);

		todo &= ~cpu_bit;
		if (atomic_get(&gic->cpus[id].lrs_live) != 0) {
			wait |= cpu_bit;
		}
	}

	if (wait != 0U) {
		todo = mask & ~sync->pinned;
		while (todo != 0U) {
			unsigned int id = find_lsb_set(todo) - 1U;
			uint32_t cpu_bit = (uint32_t)BIT(id);

			todo &= ~cpu_bit;
			gic->cpus[id].sync_waiters++;
			sync->pinned |= cpu_bit;
		}

		k_spin_unlock(&gic->lock, sync->key);

		todo = wait;
		while (todo != 0U) {
			unsigned int id = find_lsb_set(todo) - 1U;

			todo &= ~(uint32_t)BIT(id);
			arm64_vgic3_cpu_kick(&gic->cpus[id]);
		}

		/* EL2 SGI cannot be masked by the guest; hardware lockup uses the watchdog */
		todo = wait;
		while (todo != 0U) {
			unsigned int id = find_lsb_set(todo) - 1U;

			if (atomic_get(&gic->cpus[id].lrs_live) == 0) {
				todo &= ~(uint32_t)BIT(id);
			} else {
				arch_nop();
			}
		}

		sync->key = k_spin_lock(&gic->lock);
	}

	todo = mask;
	while (todo != 0U) {
		unsigned int id = find_lsb_set(todo) - 1U;
		struct arm64_vgic3_cpu *cpu = &gic->cpus[id];

		todo &= ~(uint32_t)BIT(id);
		arm64_vgic3_cpu_fold(cpu);
		arm64_vgic3_absorb_sgi(cpu);
	}
}

static void sync_release(struct arm64_vgic3_sync_ctx *sync)
{
	uint32_t pinned = sync->pinned;

	while (pinned != 0U) {
		unsigned int id = find_lsb_set(pinned) - 1U;

		pinned &= ~(uint32_t)BIT(id);
		sync->gic->cpus[id].sync_waiters--;
	}
	sync->pinned = 0U;
}

/* Fold LRs of every vCPU currently holding any interrupt in the bitmask */
static void sync_bank_holders(struct arm64_vgic3_sync_ctx *sync,
			      const struct arm64_vgic3_bank *bank, uint32_t irqs)
{
	while (true) {
		uint32_t live = bank->in_lr & irqs;
		uint32_t cpus = 0U;

		if (live == 0U) {
			break;
		}

		while (live != 0U) {
			unsigned int i = find_lsb_set(live) - 1U;

			live &= ~(uint32_t)BIT(i);
			cpus |= (uint32_t)BIT(bank->lr_cpu[i]);
		}
		sync_cpus(sync, cpus);
	}
}

/* Mark and kick vCPUs that have newly deliverable SPIs (including suspended vCPUs) */
static void kick_deliverable_spis(struct arm64_vgic3 *gic, const struct arm64_vgic3_bank *bank,
				  unsigned int n, uint32_t irqs)
{
	uint32_t ready = arm64_vgic3_deliverable(gic, bank) & ~bank->in_lr & irqs;

	while (ready != 0U) {
		unsigned int i = find_lsb_set(ready) - 1U;
		struct arm64_vgic3_cpu *target = arm64_vgic3_cpu_by_affinity(gic, bank->route[i]);

		ready &= ~BIT(i);
		if (target != NULL) {
			arm64_vgic3_mark_bank(target, n);
			arm64_vgic3_cpu_kick(target);
		}
	}
}

static uint32_t bank_read(struct arm64_vgic3_sync_ctx *sync, const struct arm64_vgic3_bank *bank,
			  bool dist, uint32_t reg, uint32_t off)
{
	switch (reg) {
	case REG_ISENABLER:
	case REG_ICENABLER:
		return bank->enabled;
	case REG_ISPENDR:
	case REG_ICPENDR:
		if (dist) {
			sync_bank_holders(sync, bank, UINT32_MAX);
		}
		return bank->pending;
	case REG_ISACTIVER:
	case REG_ICACTIVER:
		if (dist) {
			sync_bank_holders(sync, bank, UINT32_MAX);
		}
		return bank->active;
	case REG_IPRIORITYR:
		return sys_get_le32(&bank->prio[off % 32U]);
	case REG_ICFGR:
		return bank->cfg[(off / 4U) % 2U];
	default:
		return 0U;
	}
}

/* Software cannot change the pending and active state of hardware interrupts */
static void bank_write(struct arm64_vgic3_sync_ctx *sync, struct arm64_vgic3_cpu *target,
		       struct arm64_vgic3_bank *bank, unsigned int n, uint32_t reg, uint32_t off,
		       uint32_t val, uint32_t mask)
{
	struct arm64_vgic3 *gic = target->gic;
	uint32_t masked = val & mask;
	uint32_t hw_spis = n > 0U ? masked & bank->hw : 0U;

	switch (reg) {
	case REG_ISENABLER:
		bank->enabled |= masked;
		while (hw_spis != 0U) {
			unsigned int i = find_lsb_set(hw_spis) - 1U;

			hw_spis &= ~BIT(i);
			arm64_vgic3_phys_write(REG_ISENABLER, bank->pintid[i]);
		}
		if (n > 0U) {
			kick_deliverable_spis(gic, bank, n, masked);
		} else if ((arm64_vgic3_deliverable(gic, bank) & masked) != 0U) {
			arm64_vgic3_mark_bank(target, 0U);
			arm64_vgic3_cpu_kick(target);
		}
		break;
	case REG_ICENABLER:
		if (n > 0U) {
			sync_bank_holders(sync, bank, masked);
		}
		bank->enabled &= ~masked;
		bank->pending &= ~hw_spis;
		while (hw_spis != 0U) {
			unsigned int i = find_lsb_set(hw_spis) - 1U;

			hw_spis &= ~BIT(i);
			arm_gic_irq_disable(bank->pintid[i]);
		}
		break;
	case REG_ISPENDR: {
		uint32_t sw = masked & ~bank->hw;

		if (n > 0U) {
			sync_bank_holders(sync, bank, sw);
		}
		bank->pending |= sw;
		if (n > 0U) {
			kick_deliverable_spis(gic, bank, n, sw);
		} else if ((arm64_vgic3_deliverable(gic, bank) & sw) != 0U) {
			arm64_vgic3_mark_bank(target, 0U);
			arm64_vgic3_cpu_kick(target);
		} else {
			/* No newly deliverable local interrupt */
		}
		break;
	}
	case REG_ICPENDR:
		if (n > 0U) {
			sync_bank_holders(sync, bank, masked & ~bank->hw);
		}
		bank->pending &= ~(masked & ~bank->hw);
		break;
	case REG_ISACTIVER: {
		uint32_t sw = masked & ~bank->hw;
		uint32_t newly_active;

		if (n > 0U) {
			sync_bank_holders(sync, bank, sw);
		}
		newly_active = sw & ~bank->active;
		bank->active |= sw;
		if (n == 0U) {
			if (newly_active != 0U) {
				arm64_vgic3_mark_bank(target, 0U);
			}
		} else if (newly_active != 0U) {
			uint32_t set = newly_active;

			while (set != 0U) {
				unsigned int i = find_lsb_set(set) - 1U;

				set &= ~BIT(i);
				bank->owner[i] = target->id;
			}
			arm64_vgic3_mark_bank(target, n);
		}
		break;
	}
	case REG_ICACTIVER: {
		uint32_t sw = masked & ~bank->hw;

		if (n > 0U) {
			sync_bank_holders(sync, bank, sw);
		}
		bank->active &= ~sw;
		if (n > 0U) {
			kick_deliverable_spis(gic, bank, n, sw);
		} else if ((arm64_vgic3_deliverable(gic, bank) & sw) != 0U) {
			arm64_vgic3_mark_bank(target, 0U);
			arm64_vgic3_cpu_kick(target);
		}
		break;
	}
	case REG_IPRIORITYR:
		if (n > 0U) {
			sync_bank_holders(sync, bank, 0xfU << (off % 32U));
		}
		for (unsigned int i = 0; i < 4U; i++) {
			if ((mask & (0xffU << (8U * i))) != 0U) {
				bank->prio[off % 32U + i] = val >> (8U * i);
			}
		}
		if (n == 0U) {
			arm64_vgic3_mark_bank(target, 0U);
		} else {
			arm64_vgic3_mark_bank_all(gic, n);
		}
		break;
	case REG_ICFGR: {
		unsigned int idx = (off / 4U) % 2U;

		bank->cfg[idx] = (bank->cfg[idx] & ~mask) | (val & mask);
		break;
	}
	default:
		break;
	}
}

/*
 * Access a register that describes a range of interrupts. The distributor has
 * those from 32 up, and a redistributor those below.
 */
static uint32_t bank_access(struct arm64_vgic3_sync_ctx *sync, struct arm64_vgic3_cpu *target,
			    bool dist, uint32_t off, bool write, uint32_t val, uint32_t mask)
{
	struct arm64_vgic3_bank *bank;
	uint32_t reg;
	unsigned int n;

	if (off < REG_IPRIORITYR) {
		reg = off & ~0x7fU;
		n = (off & 0x7fU) / 4U;
	} else if (off < REG_IPRIORITYR_END) {
		reg = REG_IPRIORITYR;
		n = (off - reg) / 32U;
	} else if (off >= REG_ICFGR && off < REG_ICFGR_END) {
		reg = REG_ICFGR;
		n = (off - reg) / 8U;
	} else {
		return 0U;
	}

	if (dist == (n == 0U) || n >= ARM64_VGIC3_NUM_BANKS) {
		return 0U;
	}

	bank = arm64_vgic3_bank_get(target, n);
	if (write) {
		bank_write(sync, target, bank, n, reg, off, val, mask);
		return 0U;
	}

	return bank_read(sync, bank, dist, reg, off);
}

static uint32_t irouter_access(struct arm64_vgic3_sync_ctx *sync, unsigned int intid, bool high,
			       bool write, uint32_t val)
{
	struct arm64_vgic3 *gic = sync->gic;
	struct arm64_vgic3_bank *bank = &gic->spi[intid / 32U - 1U];
	unsigned int i = intid % 32U;
	uint32_t bit = BIT(i);

	if (high) {
		return 0U;
	}

	if (write) {
		/* GICD_TYPER.No1N is set, so IRM (bit 31) and Aff3 are RES0 */
		uint32_t aff = val & IROUTER_AFF_MASK;
		struct arm64_vgic3_cpu *target = arm64_vgic3_cpu_by_affinity(gic, aff);

		sync_bank_holders(sync, bank, bit);
		bank->route[i] = aff;
		if ((bank->hw & bit) != 0U && target != NULL) {
			arm_gic_irq_set_affinity(bank->pintid[i], target->mpidr);
		}
		if (target != NULL && (arm64_vgic3_deliverable(gic, bank) & bit) != 0U) {
			arm64_vgic3_mark_bank(target, intid / 32U);
			arm64_vgic3_cpu_kick(target);
		}
	}

	return bank->route[i];
}

static uint32_t dist_access(struct arm64_vgic3_sync_ctx *sync, struct arm64_vgic3_cpu *caller,
			    uint32_t off, bool write, uint32_t val, uint32_t mask)
{
	struct arm64_vgic3 *gic = caller->gic;

	if (off == GICD_REG_CTLR) {
		if (write) {
			uint32_t next = val & CTLR_ENABLE_MASK;
			uint32_t prev;

			if ((gic->ctlr & CTLR_ENABLE_GRP1) != 0U &&
			    (next & CTLR_ENABLE_GRP1) == 0U) {
				uint32_t others = (uint32_t)BIT_MASK(gic->num_cpus) &
						  ~(uint32_t)BIT(caller->id);

				sync_cpus(sync, others);
			}
			prev = gic->ctlr;
			gic->ctlr = next;
			if ((prev & CTLR_ENABLE_GRP1) == 0U && (next & CTLR_ENABLE_GRP1) != 0U) {
				for (unsigned int n = 0; n < ARM64_VGIC3_NUM_BANKS - 1U; n++) {
					kick_deliverable_spis(gic, &gic->spi[n], n + 1U,
							      UINT32_MAX);
				}
				for (unsigned int i = 0; i < gic->num_cpus; i++) {
					arm64_vgic3_absorb_sgi(&gic->cpus[i]);
					if (arm64_vgic3_deliverable(gic, &gic->cpus[i].sgi_ppi) !=
					    0U) {
						arm64_vgic3_mark_bank(&gic->cpus[i], 0U);
						arm64_vgic3_cpu_kick(&gic->cpus[i]);
					}
				}
			}
		}
		return gic->ctlr | CTLR_ARE | CTLR_DS;
	} else if (off >= GICD_REG_IROUTER + 8U * 32U &&
		   off < GICD_REG_IROUTER + 8U * 32U * ARM64_VGIC3_NUM_BANKS) {
		return irouter_access(sync, (off - GICD_REG_IROUTER) / 8U, (off & 4U) != 0U, write,
				      val);
	}

	return bank_access(sync, caller, true, off, write, val, mask);
}

static uint32_t rdist_access(struct arm64_vgic3_sync_ctx *sync, struct arm64_vgic3_cpu *target,
			     uint32_t off, bool write, uint32_t val, uint32_t mask)
{
	if (off == GICR_REG_WAKER) {
		if (write) {
			target->asleep = (val & WAKER_SLEEP) != 0U;
		}
		return target->asleep ? WAKER_SLEEP | WAKER_ASLEEP : 0U;
	}

	if (off < GICR_SGI_FRAME) {
		return 0U;
	}

	arm64_vgic3_absorb_sgi(target);

	return bank_access(sync, target, false, off - GICR_SGI_FRAME, write, val, mask);
}

/* Registers are 32 bits wide; the 64-bit ones are handled as two halves */
static void reg_access(struct arm64_vgic3_cpu *caller, struct arm64_vgic3_cpu *target, bool dist,
		       uint32_t off, unsigned int size, bool write, uint64_t *val)
{
	struct arm64_vgic3_sync_ctx sync = {
		.gic = target->gic,
	};
	unsigned int shift;
	uint32_t mask;

	if (!write) {
		*val = 0U;
	}

	if (!access_valid(dist, off, size)) {
		return;
	}

	if (!write && fixed_read(target, dist, off, size, val)) {
		return;
	}

	shift = 8U * (off % 4U);
	mask = size < 4U ? (uint32_t)(BIT_MASK(8U * size) << shift) : UINT32_MAX;

	sync.key = k_spin_lock(&target->gic->lock);
	if (!dist && caller != target) {
		sync_cpus(&sync, (uint32_t)BIT(target->id));
	}

	for (unsigned int i = 0; i < size; i += 4U) {
		uint32_t reg = (off & ~3U) + i;
		uint32_t in = (uint32_t)(*val >> (8U * i)) << shift;
		uint32_t out = dist ? dist_access(&sync, caller, reg, write, in, mask)
				    : rdist_access(&sync, target, reg, write, in, mask);

		if (!write) {
			*val |= (uint64_t)((out & mask) >> shift) << (8U * i);
		}
	}

	sync_release(&sync);
	k_spin_unlock(&target->gic->lock, sync.key);
}

void arm64_vgic3_dist_mmio(void *dev_data, uint32_t vcpu_id, uint64_t offset, size_t width,
			   bool write, uint64_t *val)
{
	struct arm64_vgic3 *gic = dev_data;
	struct arm64_vgic3_cpu *caller = &gic->cpus[vcpu_id];

	reg_access(caller, caller, true, (uint32_t)offset, (unsigned int)width, write, val);
}

void arm64_vgic3_rdist_mmio(void *dev_data, uint32_t vcpu_id, uint64_t offset, size_t width,
			    bool write, uint64_t *val)
{
	struct arm64_vgic3 *gic = dev_data;
	struct arm64_vgic3_cpu *caller = &gic->cpus[vcpu_id];
	uint64_t target_idx = offset / ARM64_VGIC3_RDIST_SIZE;
	uint32_t rdist_off = (uint32_t)(offset % ARM64_VGIC3_RDIST_SIZE);

	reg_access(caller, &gic->cpus[target_idx], false, rdist_off, (unsigned int)width, write,
		   val);
}

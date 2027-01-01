/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

/* Virtual GICv3 for EL1 guests */

#ifndef ZEPHYR_ARCH_ARM64_CORE_ZVISOR_VGIC3_VGIC3_H_
#define ZEPHYR_ARCH_ARM64_CORE_ZVISOR_VGIC3_VGIC3_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/spinlock.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>

/* Size of the emulated register frames */
#define ARM64_VGIC3_DIST_SIZE	KB(64)
#define ARM64_VGIC3_RDIST_SIZE	KB(128)	/* per virtual CPU */

/* Number of list registers used by the virtual GIC */
#define ARM64_VGIC3_NUM_LRS	4
#define ARM64_VGIC3_NUM_BANKS	(1U + DIV_ROUND_UP(CONFIG_ZVISOR_ARM64_VGIC3_MAX_SPIS, 32U))
#define ARM64_VGIC3_MAX_SPIS	((ARM64_VGIC3_NUM_BANKS - 1U) * 32U)

/* State of 32 virtual interrupts, except those held in list registers */
struct arm64_vgic3_bank {
	uint32_t enabled;
	uint32_t pending;
	uint32_t active;
	uint32_t hw;		/* backed by a physical interrupt */
	uint32_t in_lr;		/* currently loaded in a list register */
	uint32_t cfg[2];
	uint8_t prio[32];
	uint8_t owner[32];	/* index of the virtual CPU on which the interrupt is active */
	uint8_t lr_cpu[32];	/* index of the virtual CPU holding this interrupt in an LR */
	uint16_t pintid[32];	/* physical interrupt */
	uint32_t route[32];	/* affinity of the virtual CPU that takes a shared interrupt */
};

struct arm64_vgic3;

/*
 * Virtual CPU interface and redistributor.
 * - gic, id, pcpu, affinity, mpidr: static configuration, set before start.
 * - sgi_ppi, used_lrs, sync_waiters, asleep: protected by gic->lock (used_lrs
 *   is read by the owning physical CPU before clearing lrs_live, then cleared
 *   under gic->lock; sync_waiters blocks LR loading while > 0).
 * - lr: owned by the physical CPU while lrs_live != 0; published to gic->lock
 *   holders when lrs_live transitions 1 -> 0.
 * - hcr: owned exclusively by the physical CPU.
 * - lrs_live, sgi_pending, pending_banks: atomic cross-CPU publication fields.
 */
struct arm64_vgic3_cpu {
	struct arm64_vgic3 *gic;
	uint8_t id;			/* index in the virtual GIC */
	uint8_t pcpu;			/* logical number of the physical CPU */
	uint8_t used_lrs;		/* populated entries in lr[] */
	uint32_t sync_waiters;		/* active cross-CPU sync operations pinning this vCPU */
	uint32_t affinity;		/* seen by the guest, up to level 2 */
	uint64_t mpidr;			/* affinity of the physical CPU */
	struct arm64_vgic3_bank sgi_ppi;
	uint64_t lr[ARM64_VGIC3_NUM_LRS];
	uint64_t hcr;			/* cached ICH_HCR_EL2 */
	atomic_t lrs_live;		/* hardware LRs hold unfolded state */
	atomic_t sgi_pending;		/* lockless SGI pending bits (0..15) */
	atomic_t pending_banks;		/* bitmask of banks with work for this vCPU */
	bool asleep;			/* GICR_WAKER.ProcessorSleep */
};

struct arm64_vgic3 {
	struct arm64_vgic3_cpu *cpus;
	uint8_t num_cpus;
	struct k_spinlock lock;
	bool resetting;
	uint32_t ctlr;
	struct arm64_vgic3_bank spi[ARM64_VGIC3_NUM_BANKS - 1];
};

/* Probe virtual GICv3 hardware capability on the current physical CPU */
bool arm64_vgic3_cpu_probe(void);

/* Quiesce physical SPIs and begin resetting the distributor while no vCPU runs */
void arm64_vgic3_reset_begin(struct arm64_vgic3 *gic);

/* Assign a level-triggered physical SPI during reset */
void arm64_vgic3_assign_irq(struct arm64_vgic3 *gic, uint32_t intid, uint32_t pintid);

/* Finish resetting the distributor and allow forwarded interrupts again */
void arm64_vgic3_reset_end(struct arm64_vgic3 *gic);

/* Prepare the current physical CPU to run a virtual CPU */
void arm64_vgic3_cpu_init(void);

/* Reset or tear down a virtual CPU on its physical CPU. ppis is the set of hardware PPIs. */
void arm64_vgic3_cpu_reset(struct arm64_vgic3_cpu *cpu, uint32_t ppis);
void arm64_vgic3_cpu_cleanup(struct arm64_vgic3_cpu *cpu);

/*
 * Load the list registers, or take them back. IRQs must be locked.
 * arm64_vgic3_cpu_enter() returns false without loading LRs (preserving
 * pending_banks) when a cross-CPU sync or physical SPI EOI is in progress;
 * the caller must unlock IRQs and retry.
 */
bool arm64_vgic3_cpu_enter(struct arm64_vgic3_cpu *cpu);
void arm64_vgic3_cpu_exit(struct arm64_vgic3_cpu *cpu);

/* Set or clear the line of a hardware PPI on the current physical CPU */
void arm64_vgic3_cpu_set_ppi(struct arm64_vgic3_cpu *cpu, uint32_t intid, bool level);
void arm64_vgic3_cpu_clear_ppi(struct arm64_vgic3_cpu *cpu, uint32_t intid);

/* Check whether the guest has an interrupt to handle */
bool arm64_vgic3_cpu_pending(struct arm64_vgic3_cpu *cpu);

/* Force a virtual CPU out of the guest */
void arm64_vgic3_cpu_kick(struct arm64_vgic3_cpu *cpu);

/* Handle an assigned physical SPI, in its interrupt handler. intid is the virtual one. */
void arm64_vgic3_forward_irq(struct arm64_vgic3 *gic, uint32_t intid);

/* Emulate a guest write to ICC_SGI1R_EL1 */
void arm64_vgic3_send_sgi(struct arm64_vgic3_cpu *cpu, uint64_t val);

/* Emulate an access to the distributor or redistributor MMIO frame */
void arm64_vgic3_dist_mmio(void *dev_data, uint32_t vcpu_id, uint64_t offset, size_t width,
			   bool write, uint64_t *val);
void arm64_vgic3_rdist_mmio(void *dev_data, uint32_t vcpu_id, uint64_t offset, size_t width,
			    bool write, uint64_t *val);

#endif /* ZEPHYR_ARCH_ARM64_CORE_ZVISOR_VGIC3_VGIC3_H_ */

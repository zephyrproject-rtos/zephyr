/*
 * Copyright (c) 2018 Marvell
 * Copyright (c) 2018 Lexmark International, Inc.
 * Copyright (c) 2019 Stephanos Ioannidis <root@stephanos.io>
 * Copyright 2024 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * NOTE: This driver implements the GICv1 and GICv2 interfaces.
 */

#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/arch/cpu.h>
#include <zephyr/devicetree.h>
#include <zephyr/spinlock.h>
#include <zephyr/sw_isr_table.h>
#include <zephyr/dt-bindings/interrupt-controller/arm-gic.h>
#include <zephyr/drivers/interrupt_controller/gic.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/barrier.h>

#include "intc_gic_cpu_targets.h"

#if defined(CONFIG_GIC_V1)
#define DT_DRV_COMPAT arm_gic_v1
#elif defined(CONFIG_GIC_V2)
#define DT_DRV_COMPAT arm_gic_v2
#else
#error "Unknown GIC controller compatible for this configuration"
#endif

/*
 * Read the current CPU's target mask from hardware.
 * GICD_ITARGETSR bytes 0-3 (SGIs, IRQs 0-3) are banked per-CPU
 * and read-only, returning this CPU's own interface target bit.
 * This is reliable regardless of what the device tree defines.
 */
static uint8_t gic_get_cpu_mask(void)
{
	return sys_read8(GICD_ITARGETSRn);
}

#if defined(CONFIG_SMP)
static struct gic_cpu_target gic_cpu_targets[CONFIG_MP_MAX_NUM_CPUS];

static void gic_register_cpu_target(void)
{
	unsigned int cpu = arch_curr_cpu()->id;

	gic_cpu_target_register(&gic_cpu_targets[cpu], MPIDR_TO_CORE(GET_MPIDR()),
				gic_get_cpu_mask());
}

static uint8_t gic_get_target_mask(uint64_t target_aff)
{
	return gic_cpu_target_mask(gic_cpu_targets, ARRAY_SIZE(gic_cpu_targets),
				   MPIDR_TO_CORE(target_aff));
}
#endif

void arm_gic_irq_enable(unsigned int irq)
{
	int int_grp, int_off;

	int_grp = irq / 32;
	int_off = irq % 32;

#ifdef CONFIG_GIC_SAFE_CONFIG
	/*
	 * Ensure the calling CPU is included in the SPI's target list.
	 * We OR the local CPU mask into the existing value so that if
	 * another core has already registered itself, it is not removed.
	 * This allows shared SPIs (e.g., for testing 1-of-N delivery)
	 * while still routing private SPIs to the calling core.
	 *
	 * This per-IRQ affinity update is required in two cases:
	 *  - AMP (non-SMP) mode, where gic_dist_init() leaves all SPI
	 *    targets cleared and each core adds its own mask on demand.
	 *  - CONFIG_GIC_SAFE_CONFIG, where a later Zephyr instance may
	 *    have skipped gic_dist_init() (another OS already brought up
	 *    the distributor) and therefore still needs to route its own
	 *    SPIs to itself.
	 *
	 * SGIs (irq 0-15) and PPIs (irq 16-31) are banked per-CPU and do
	 * not have a shareable ITARGETSR, so skip them.
	 *
	 * Limitation: this is a read-modify-write of a distributor register
	 * that is shared across all OSes/cores. There is no inter-OS
	 * serialization here, so two independent Zephyr instances enabling
	 * the *same* shared SPI concurrently may race and lose an update.
	 * Concurrent enable of the same shared SPI from multiple OSes is
	 * considered out of scope for CONFIG_GIC_SAFE_CONFIG.
	 */
	if (irq >= GIC_SPI_INT_BASE) {
		uint8_t cur = sys_read8(GICD_ITARGETSRn + irq);

		sys_write8(cur | gic_get_cpu_mask(), GICD_ITARGETSRn + irq);
	}
#endif

	sys_write32((1 << int_off), (GICD_ISENABLERn + int_grp * 4));
}

void arm_gic_irq_disable(unsigned int irq)
{
	int int_grp, int_off;

	int_grp = irq / 32;
	int_off = irq % 32;

	sys_write32((1 << int_off), (GICD_ICENABLERn + int_grp * 4));
}

bool arm_gic_irq_is_enabled(unsigned int irq)
{
	int int_grp, int_off;
	unsigned int enabler;

	int_grp = irq / 32;
	int_off = irq % 32;

	enabler = sys_read32(GICD_ISENABLERn + int_grp * 4);

	return (enabler & (1 << int_off)) != 0;
}

bool arm_gic_irq_is_pending(unsigned int irq)
{
	int int_grp, int_off;
	unsigned int enabler;

	int_grp = irq / 32;
	int_off = irq % 32;

	enabler = sys_read32(GICD_ISPENDRn + int_grp * 4);

	return (enabler & (1 << int_off)) != 0;
}

void arm_gic_irq_set_pending(unsigned int irq)
{
	int int_grp, int_off;

	int_grp = irq / 32;
	int_off = irq % 32;

	sys_write32((1 << int_off), (GICD_ISPENDRn + int_grp * 4));
}

void arm_gic_irq_clear_pending(unsigned int irq)
{
	int int_grp, int_off;

	int_grp = irq / 32;
	int_off = irq % 32;

	sys_write32((1 << int_off), (GICD_ICPENDRn + int_grp * 4));
}

void arm_gic_irq_set_priority(
	unsigned int irq, unsigned int prio, uint32_t flags)
{
	int int_grp, int_off;

	/* Set priority */
	sys_write8(prio & 0xff, GICD_IPRIORITYRn + irq);

	/* Set interrupt type */
	int_grp = (irq / 16) * 4;
	int_off = (irq % 16) * 2;

	/* GICD_ICFGR0 is read-only; SGIs are always edge-triggered */
	if (int_grp != 0) {
		static struct k_spinlock icfgr_lock;
		k_spinlock_key_t key = k_spin_lock(&icfgr_lock);
		uint32_t val = sys_read32(GICD_ICFGRn + int_grp);

		val &= ~(GICD_ICFGR_MASK << int_off);
		if (flags & IRQ_TYPE_EDGE) {
			val |= (GICD_ICFGR_TYPE << int_off);
		}

		sys_write32(val, GICD_ICFGRn + int_grp);
		k_spin_unlock(&icfgr_lock, key);
	}
}

unsigned int arm_gic_get_active(void)
{
	unsigned int irq;

	/*
	 * "ARM Generic Interrupt Controller Architecture version 2.0" states that
	 * [4.4.5 End of Interrupt Register, GICC_EOIR)]:
	 * """
	 * For compatibility with possible extensions to the GIC architecture
	 * specification, ARM recommends that software preserves the entire register
	 * value read from the GICC_IAR when it acknowledges the interrupt, and uses
	 * that entire value for its corresponding write to the GICC_EOIR.
	 * """
	 * Because of that, we read the entire value here, to be later written back to GICC_EOIR
	 */
	irq = sys_read32(GICC_IAR);
	return irq;
}

void arm_gic_eoi(unsigned int irq)
{
	/*
	 * Ensure the write to peripheral registers are *complete* before the write
	 * to GIC_EOIR.
	 *
	 * Note: The completion guarantee depends on various factors of system design
	 * and the barrier is the best core can do by which execution of further
	 * instructions waits till the barrier is alive.
	 */
	barrier_dsync_fence_full();

	/* set to inactive */
	sys_write32(irq, GICC_EOIR);
}

void gic_raise_sgi(unsigned int sgi_id, uint64_t target_aff,
		uint16_t target_list)
{
	uint32_t sgi_val;

	ARG_UNUSED(target_aff);

	sgi_val = GICD_SGIR_TGTFILT_CPULIST |
		GICD_SGIR_CPULIST(target_list & GICD_SGIR_CPULIST_MASK) |
		sgi_id;

	barrier_dsync_fence_full();
	sys_write32(sgi_val, GICD_SGIR);
	barrier_isync_fence_full();
}

int gic_raise_sgi_by_affinity(unsigned int sgi_id, uint64_t target_aff)
{
	uint8_t target_mask;

	if (!GIC_IS_SGI(sgi_id)) {
		return -EINVAL;
	}

#ifdef CONFIG_SMP
	target_mask = gic_get_target_mask(target_aff);
#else
	/* Only the local CPU's affinity-to-target mapping is known without SMP. */
	if (MPIDR_TO_CORE(target_aff) != MPIDR_TO_CORE(GET_MPIDR())) {
		return -ENOENT;
	}

	target_mask = gic_get_cpu_mask();
#endif

	if (target_mask == 0U) {
		if (MPIDR_TO_CORE(target_aff) != MPIDR_TO_CORE(GET_MPIDR())) {
			return -ENOENT;
		}

		/* Single-interface implementations can make the CPU target registers RAZ. */
		barrier_dsync_fence_full();
		sys_write32(GICD_SGIR_TGTFILT_REQONLY | sgi_id, GICD_SGIR);
		barrier_isync_fence_full();
		return 0;
	}

	gic_raise_sgi(sgi_id, target_aff, target_mask);
	return 0;
}

#if defined(CONFIG_SMP) && !defined(CONFIG_GIC_SAFE_CONFIG)
static void gic_dist_add_cpu_target(void)
{
	static struct k_spinlock lock;
	unsigned int gic_irqs, i;
	uint32_t cpu_mask = gic_get_cpu_mask();
	uint32_t reg_val;
	k_spinlock_key_t key;

	gic_irqs = sys_read32(GICD_TYPER) & 0x1fU;
	gic_irqs = (gic_irqs + 1U) * 32U;
	if (gic_irqs > 1020U) {
		gic_irqs = 1020U;
	}

	reg_val = cpu_mask | (cpu_mask << 8U) | (cpu_mask << 16U) | (cpu_mask << 24U);
	key = k_spin_lock(&lock);

	for (i = GIC_SPI_INT_BASE; i < gic_irqs; i += 4U) {
		sys_write32(sys_read32(GICD_ITARGETSRn + i) | reg_val, GICD_ITARGETSRn + i);
	}
	k_spin_unlock(&lock, key);
}
#endif

static void gic_dist_init(void)
{
	unsigned int gic_irqs, i;
	uint32_t reg_val;

#ifdef CONFIG_GIC_SAFE_CONFIG
	/*
	 * In AMP configurations multiple independent OSes share the same
	 * GIC distributor.  If another core has already set up the
	 * distributor (forwarding enabled), skip re-initialization to
	 * avoid clobbering its SPI enables, targets and priorities.
	 * Per-SPI affinity for this core is handled later by
	 * arm_gic_irq_enable() when each driver enables its IRQ.
	 */
	if (sys_read32(GICD_CTLR) & BIT(0)) {
		return;
	}
#endif

	gic_irqs = sys_read32(GICD_TYPER) & 0x1f;
	gic_irqs = (gic_irqs + 1) * 32;
	if (gic_irqs > 1020) {
		gic_irqs = 1020;
	}

	/*
	 * Disable the forwarding of pending interrupts
	 * from the Distributor to the CPU interfaces
	 */
	sys_write32(0, GICD_CTLR);

#ifdef CONFIG_GIC_SAFE_CONFIG
	/*
	 * In non-SMP (AMP) mode, clear all SPI targets during init.
	 * Each driver's arm_gic_irq_enable() will OR in its own CPU
	 * mask, so only the cores that actually register a handler
	 * are included in the target list.  This avoids pre-routing
	 * SPIs to cores that have no handler for them.
	 */
	reg_val = 0;
#else
	/*
	 * Target SPIs to the boot CPU. Each secondary CPU adds its
	 * hardware target mask after its CPU interface is initialized.
	 */
	{
		uint32_t cpu_mask = gic_get_cpu_mask();

		reg_val = cpu_mask | (cpu_mask << 8U) | (cpu_mask << 16U) | (cpu_mask << 24U);
	}
#endif

	for (i = GIC_SPI_INT_BASE; i < gic_irqs; i += 4) {
		sys_write32(reg_val, GICD_ITARGETSRn + i);
	}

	/*
	 * Set all global interrupts to be level triggered, active low.
	 */
	for (i = GIC_SPI_INT_BASE; i < gic_irqs; i += 16) {
		sys_write32(0, GICD_ICFGRn + i / 4);
	}

	/*  Set priority on all global interrupts.   */
	for (i = GIC_SPI_INT_BASE; i < gic_irqs; i += 4) {
		sys_write32(0, GICD_IPRIORITYRn + i);
	}

	/* Set all interrupts to group 0 */
	for (i = GIC_SPI_INT_BASE; i < gic_irqs; i += 32) {
		sys_write32(0, GICD_IGROUPRn + i / 8);
	}

	/*
	 * Disable all interrupts.  Leave the PPI and SGIs alone
	 * as these enables are banked registers.
	 */
	for (i = GIC_SPI_INT_BASE; i < gic_irqs; i += 32) {
#ifndef CONFIG_GIC_V1
		sys_write32(0xffffffff, GICD_ICACTIVERn + i / 8);
#endif
		sys_write32(0xffffffff, GICD_ICENABLERn + i / 8);
	}

	/*
	 * Enable the forwarding of pending interrupts
	 * from the Distributor to the CPU interfaces
	 */
	sys_write32(1, GICD_CTLR);
}

static void gic_cpu_init(void)
{
	int i;
	uint32_t val;

	/*
	 * Deal with the banked PPI and SGI interrupts - disable all
	 * PPI interrupts, ensure all SGI interrupts are enabled.
	 */
#ifndef CONFIG_GIC_V1
	sys_write32(0xffffffff, GICD_ICACTIVERn);
#endif
	sys_write32(0xffff0000, GICD_ICENABLERn);
	sys_write32(0x0000ffff, GICD_ISENABLERn);

	/*
	 * Set priority on PPI and SGI interrupts
	 */
	for (i = 0; i < 32; i += 4) {
		sys_write32(0xa0a0a0a0, GICD_IPRIORITYRn + i);
	}

	sys_write32(0xf0, GICC_PMR);

	/*
	 * Enable interrupts and signal them using the IRQ signal.
	 */
	val = sys_read32(GICC_CTLR);
#ifndef CONFIG_GIC_V1
	val &= ~GICC_CTLR_BYPASS_MASK;
#endif
	val |= GICC_CTLR_ENABLE_MASK;
	sys_write32(val, GICC_CTLR);
}

#define GIC_PARENT_IRQ 0
#define GIC_PARENT_IRQ_PRI 0
#define GIC_PARENT_IRQ_FLAGS 0

/**
 * @brief Initialize the GIC device driver
 */
int arm_gic_init(const struct device *dev)
{
	/* Init of Distributor interface registers */
	gic_dist_init();

	/* Init CPU interface registers */
	gic_cpu_init();

#ifdef CONFIG_SMP
	gic_register_cpu_target();
#endif

	return 0;
}

DEVICE_DT_INST_DEFINE(0, arm_gic_init, NULL, NULL, NULL,
		      PRE_KERNEL_1, CONFIG_INTC_INIT_PRIORITY, NULL);

#ifdef CONFIG_SMP
void arm_gic_secondary_init(void)
{
	/* Init CPU interface registers for each secondary core */
	gic_cpu_init();
	gic_register_cpu_target();

#ifndef CONFIG_GIC_SAFE_CONFIG
	gic_dist_add_cpu_target();
#endif
}
#endif

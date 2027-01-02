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
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/barrier.h>

#if defined(CONFIG_GIC_V1)
#define DT_DRV_COMPAT arm_gic_v1
#elif defined(CONFIG_GIC_V2)
#define DT_DRV_COMPAT arm_gic_v2
#else
#error "Unknown GIC controller compatible for this configuration"
#endif

static const uint64_t cpu_mpid_list[] = {
	DT_FOREACH_CPU_STATUS_OKAY_SEP(DT_REG_ADDR, (,))
};

BUILD_ASSERT(ARRAY_SIZE(cpu_mpid_list) >= CONFIG_MP_MAX_NUM_CPUS,
		"The count of CPU Cores nodes in dts is less than CONFIG_MP_MAX_NUM_CPUS\n");

/* Indexed by the immutable devicetree affinity list. */
static atomic_t gic_cpu_targets[ARRAY_SIZE(cpu_mpid_list)];

#define GIC_CPU_MAX 8
BUILD_ASSERT(GIC_CPU_MAX >= CONFIG_MP_MAX_NUM_CPUS, "GICv1/v2 supports up to eight CPU interfaces");

/* Read the current CPU's mask from the banked SGI and PPI target registers. */
static uint8_t gic_get_cpu_mask(void)
{
	for (uint32_t offset = 0U; offset < GIC_SPI_INT_BASE; offset += 4U) {
		uint32_t targets = sys_read32(GICD_ITARGETSRn + offset);
		uint8_t mask =
			(uint8_t)(targets | (targets >> 8) | (targets >> 16) | (targets >> 24));

		if (mask != 0U) {
			return mask;
		}
	}

	return 0U;
}

static uint32_t gic_irq_count(void)
{
	uint32_t typer = sys_read32(GICD_TYPER);
	uint32_t irq_count = ((typer & GICD_TYPER_ITLINESNUM_MASK) + 1U) * 32U;

	return MIN(irq_count, GIC_SPI_MAX_INTID + 1U);
}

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

static int32_t gic_find_cpu_by_mpid(uint64_t mpid)
{
	for (size_t i = 0; i < ARRAY_SIZE(cpu_mpid_list); i++) {
		if (cpu_mpid_list[i] == mpid) {
			return i;
		}
	}

	return -1;
}

static void gic_send_sgi(uint32_t sgi_val)
{
	barrier_dsync_fence_full();
	sys_write32(sgi_val, GICD_SGIR);
	barrier_isync_fence_full();
}

void gic_raise_sgi(unsigned int sgi_id, uint64_t target_aff, uint16_t target_list)
{
	ARG_UNUSED(target_aff);

	gic_send_sgi(GICD_SGIR_TGTFILT_CPULIST |
		     GICD_SGIR_CPULIST(target_list & GICD_SGIR_CPULIST_MASK) | sgi_id);
}

int gic_raise_sgi_by_affinity(unsigned int sgi_id, uint64_t target_aff)
{
	uint64_t affinity = MPIDR_TO_CORE(target_aff);
	int32_t cpu = gic_find_cpu_by_mpid(affinity);
	uint8_t mask = 0U;

	if (!GIC_IS_SGI(sgi_id)) {
		return -EINVAL;
	}

	if (cpu >= 0) {
		mask = (uint8_t)atomic_get(&gic_cpu_targets[cpu]);
	}

	if (mask != 0U) {
		gic_raise_sgi(sgi_id, affinity, mask);
	} else if (affinity == MPIDR_TO_CORE(GET_MPIDR())) {
		gic_send_sgi(GICD_SGIR_TGTFILT_REQONLY | sgi_id);
	} else {
		return -ENOENT;
	}

	return 0;
}

static uint32_t gic_spi_target_word(uint8_t mask)
{
	return (uint32_t)mask * 0x01010101U;
}

static void gic_dist_init(uint8_t cpu_mask)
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

	gic_irqs = gic_irq_count();

	/*
	 * Disable the forwarding of pending interrupts
	 * from the Distributor to the CPU interfaces
	 */
	sys_write32(0, GICD_CTLR);

	/* Safe configuration adds targets per IRQ as drivers enable them. */
	if (IS_ENABLED(CONFIG_GIC_SAFE_CONFIG)) {
		reg_val = 0U;
	} else {
		/* Start with the boot CPU. A uniprocessor GIC may read as zero. */
		reg_val = gic_spi_target_word(cpu_mask != 0U ? cpu_mask : 1U);
	}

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

static void gic_cpu_init(uint8_t cpu_mask)
{
	uint64_t mpid = MPIDR_TO_CORE(GET_MPIDR());
	int32_t cpu = gic_find_cpu_by_mpid(mpid);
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

	if (cpu >= 0) {
		atomic_set(&gic_cpu_targets[cpu], cpu_mask);
	}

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
	uint8_t cpu_mask = gic_get_cpu_mask();

	gic_dist_init(cpu_mask);
	gic_cpu_init(cpu_mask);

	return 0;
}

DEVICE_DT_INST_DEFINE(0, arm_gic_init, NULL, NULL, NULL,
		      PRE_KERNEL_1, CONFIG_INTC_INIT_PRIORITY, NULL);

#ifdef CONFIG_SMP
void arm_gic_secondary_init(void)
{
	static struct k_spinlock spi_lock;
	uint8_t cpu_mask = gic_get_cpu_mask();

	gic_cpu_init(cpu_mask);

	if (!IS_ENABLED(CONFIG_GIC_SAFE_CONFIG) && cpu_mask != 0U) {
		uint32_t targets = gic_spi_target_word(cpu_mask);
		uint32_t irq_count = gic_irq_count();
		k_spinlock_key_t key = k_spin_lock(&spi_lock);

		for (uint32_t irq = GIC_SPI_INT_BASE; irq < irq_count; irq += 4U) {
			uintptr_t addr = GICD_ITARGETSRn + irq;

			sys_write32(sys_read32(addr) | targets, addr);
		}

		barrier_dsync_fence_full();
		k_spin_unlock(&spi_lock, key);
	}
}
#endif

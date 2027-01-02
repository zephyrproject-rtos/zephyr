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

#include <zephyr/device.h>
#include <zephyr/arch/cpu.h>
#include <zephyr/devicetree.h>
#include <zephyr/spinlock.h>
#include <zephyr/sw_isr_table.h>
#include <zephyr/dt-bindings/interrupt-controller/arm-gic.h>
#include <zephyr/drivers/interrupt_controller/gic.h>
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
	/* The distributor is mapped as Device memory, so the write can be
	 * buffered. Read the register back so that the line is disabled
	 * when this function returns.
	 */
	(void)sys_read32(GICD_ICENABLERn + int_grp * 4);
	barrier_dsync_fence_full();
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
		uint32_t old = sys_read32(GICD_ICFGRn + int_grp);
		/*
		 * Touch only the trigger-mode bit. The low bit of each
		 * two-bit field is implementation-defined and reads as one on
		 * some GICs (for example GIC-400 SPIs); masking it in would
		 * make the value always differ from the readback and defeat
		 * the unchanged-write skip below.
		 */
		uint32_t val = old & ~(GICD_ICFGR_TYPE << int_off);

		if (flags & IRQ_TYPE_EDGE) {
			val |= (GICD_ICFGR_TYPE << int_off);
		}

		/* Skip the write when nothing changes: another core may do its own
		 * read-modify-write of this word, which no local lock covers.
		 */
		if (val != old) {
			sys_write32(val, GICD_ICFGRn + int_grp);
		}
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
	 * The INTID is held in GICC_IAR[9:0]; for an SGI bits [12:10] also
	 * carry the source CPU ID, so the full value must be masked before it
	 * is range-checked (an SGI from CPU 1 reads back as 0x400 and would
	 * otherwise be mistaken for a special INTID).
	 *
	 * Special INTIDs 1020-1023 are not real interrupts (spurious reads or
	 * group acknowledges). The architecture requires no end-of-interrupt
	 * for them, and reserved IDs 1020-1021 must not be written to
	 * GICC_EOIR, so drop out before touching the CPU interface.
	 */
	if ((irq & 0x3ffU) >= 1020U) {
		return;
	}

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

	/*
	 * Order the priority drop before the next GICC_IAR read so the
	 * running priority is up to date when the next interrupt is
	 * acknowledged. On a posted-write interconnect the GICC_EOIR write
	 * can otherwise still be in flight when the handler returns, leaving
	 * the next same- or lower-priority interrupt masked by the stale
	 * running priority.
	 */
	barrier_dsync_fence_full();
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
	 * In SMP mode, target SPIs to all CPUs.
	 * Get the current CPU's hardware target mask from the GIC
	 * and combine it with all CPUs from the device tree.
	 */
	{
		uint8_t cpu_mask = gic_get_cpu_mask();
		unsigned int num_cpus = arch_num_cpus();

		for (i = 0; i < num_cpus; i++) {
			cpu_mask |= BIT(cpu_mpid_list[i]);
		}

		reg_val = cpu_mask | (cpu_mask << 8) | (cpu_mask << 16) | (cpu_mask << 24);
	}
#endif

	for (i = GIC_SPI_INT_BASE; i < gic_irqs; i += 4) {
		sys_write32(reg_val, GICD_ITARGETSRn + i);
	}

	/*
	 * Disable all SPIs and clear any active or pending state left by the
	 * boot loader or a previous image before reconfiguring them. Changing
	 * the trigger mode of an enabled interrupt is unpredictable, and a
	 * stale pending line would be delivered as soon as a driver enables
	 * it. Leave the PPI and SGIs alone as these enables are banked
	 * registers.
	 */
	for (i = GIC_SPI_INT_BASE; i < gic_irqs; i += 32) {
#ifndef CONFIG_GIC_V1
		sys_write32(0xffffffffU, GICD_ICACTIVERn + i / 8);
#endif
		sys_write32(0xffffffffU, GICD_ICENABLERn + i / 8);
		sys_write32(0xffffffffU, GICD_ICPENDRn + i / 8);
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
	sys_write32(0xffff0000U, GICD_ICPENDRn); /* stale PPI pending state */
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

	return 0;
}

DEVICE_DT_INST_DEFINE(0, arm_gic_init, NULL, NULL, NULL,
		      PRE_KERNEL_1, CONFIG_INTC_INIT_PRIORITY, NULL);

#ifdef CONFIG_SMP
void arm_gic_secondary_init(void)
{
	/* Init CPU interface registers for each secondary core */
	gic_cpu_init();
}
#endif

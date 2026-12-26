/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-FileCopyrightText: Copyright (c) 2026 Xukai Wang
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/devicetree/interrupt_controller.h>
#include <zephyr/arch/riscv/csr.h>
#include <zephyr/arch/riscv/irq.h>
#include <zephyr/drivers/interrupt_controller/riscv_aia.h>
#include <zephyr/irq.h>
#include <zephyr/irq_multilevel.h>
#include <zephyr/kernel.h>
#include <zephyr/spinlock.h>
#include <zephyr/sw_isr_table.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>
#include <soc.h>

#define APLIC_NODE DT_COMPAT_GET_ANY_STATUS_OKAY(spacemit_k3_aplic)
#define IMSIC_NODE DT_PHANDLE(APLIC_NODE, msi_parent)

#define APLIC_BASE    DT_REG_ADDR(APLIC_NODE)
#define APLIC_SOURCES DT_PROP(APLIC_NODE, riscv_num_sources)
#define IMSIC_IDS     DT_PROP(IMSIC_NODE, riscv_num_ids)
#define ISR_OFFSET    INTC_BASE_ISR_TBL_OFFSET(APLIC_NODE)
#define MAX_EIID      MIN(APLIC_SOURCES, IMSIC_IDS)

#define K3_SISELECT    0x150
#define K3_SIREG       0x151
#define K3_STOPEI      0x15c
#define K3_EIDELIVERY  0x70
#define K3_EITHRESHOLD 0x72
#define K3_EIP0        0x80
#define K3_EIE0        0xc0

BUILD_ASSERT(!IS_ENABLED(CONFIG_RISCV_AIA), "K3 and generic AIA backends are exclusive");
BUILD_ASSERT(CONFIG_RV_BOOT_HART == 0, "K3 AIA currently routes wired IRQs to hart 0");
BUILD_ASSERT(DT_IRQN(APLIC_NODE) == RISCV_IRQ_SEXT);
BUILD_ASSERT(ISR_OFFSET + MAX_EIID < CONFIG_NUM_IRQS);

static struct k_spinlock k3_aplic_lock;

static uint32_t k3_aplic_read(uint32_t offset)
{
	return sys_read32(APLIC_BASE + offset);
}

static void k3_aplic_write(uint32_t offset, uint32_t value)
{
	sys_write32(value, APLIC_BASE + offset);
}

/* Caller holds k3_aplic_lock. Resample level-triggered sources. */
static void k3_aplic_retrigger_level(uint32_t src)
{
	uint32_t mode = k3_aplic_read(aplic_sourcecfg_off(src)) & APLIC_SOURCECFG_SM_MASK;

	if (mode == APLIC_SM_LEVEL_HIGH || mode == APLIC_SM_LEVEL_LOW) {
		/* In MSI mode, SETIPNUM samples the asserted level. */
		k3_aplic_write(APLIC_SETIPNUM, src);
	}
}

static uint32_t k3_irq_source(uint32_t irq)
{
	uint32_t src = irq_from_level_2(irq);

	/* Identity zero is reserved. Valid sources map directly to nonzero EIIDs. */
	if (irq_get_level(irq) != 2U || irq_parent_level_2(irq) != RISCV_IRQ_SEXT ||
	    !IN_RANGE(src, 1U, MAX_EIID)) {
		k_panic();
	}
	return src;
}

/* Call with local interrupts locked. The RV64 selectors advance by two. */
static void k3_imsic_enable(uint32_t eiid)
{
	csr_write(K3_SISELECT, K3_EIE0 + 2U * (eiid / 64U));
	csr_set(K3_SIREG, BIT64(eiid % 64U));
}

void riscv_aia_irq_enable(uint32_t irq)
{
	uint32_t src = k3_irq_source(irq);
	k_spinlock_key_t key = k_spin_lock(&k3_aplic_lock);

	/* All wired sources target hart 0, guest 0. EIE is set at boot. */
	k3_aplic_write(aplic_target_off(src), src);
	k3_aplic_write(APLIC_SETIENUM, src);
	k_spin_unlock(&k3_aplic_lock, key);
}

void riscv_aia_irq_disable(uint32_t irq)
{
	uint32_t src = k3_irq_source(irq);
	k_spinlock_key_t key = k_spin_lock(&k3_aplic_lock);

	/* Masking the APLIC source leaves any pending MSI in the IMSIC. */
	k3_aplic_write(APLIC_CLRIENUM, src);
	k_spin_unlock(&k3_aplic_lock, key);
}

int riscv_aia_irq_is_enabled(uint32_t irq)
{
	uint32_t src = k3_irq_source(irq);

	return !!(k3_aplic_read(APLIC_SETIE_BASE + 4U * (src / 32U)) & BIT(src % 32U));
}

void riscv_aia_config_source(uint32_t irq, uint32_t mode)
{
	uint32_t src = k3_irq_source(irq);

	/* Source modes 2 and 3 are reserved by the AIA specification. */
	if (mode == 2U || mode == 3U || mode > APLIC_SM_LEVEL_LOW) {
		k_panic();
		return;
	}

	k_spinlock_key_t key = k_spin_lock(&k3_aplic_lock);

	k3_aplic_write(aplic_sourcecfg_off(src), mode);
	k3_aplic_retrigger_level(src);
	k_spin_unlock(&k3_aplic_lock, key);
}

void riscv_aia_set_priority(uint32_t irq, uint32_t prio)
{
	(void)k3_irq_source(irq);
	/* MSI priority is implicit in the EIID ordering. */
	ARG_UNUSED(prio);
}

static void k3_imsic_isr(const void *arg)
{
	ARG_UNUSED(arg);
	uint32_t eiid = (csr_swap(K3_STOPEI, 0) >> 16) & 0x7ffU;

	if (eiid == 0U) {
		return;
	}
	if (eiid > MAX_EIID) {
		z_irq_spurious(NULL);
		return;
	}

	const struct _isr_table_entry *entry = &_sw_isr_table[ISR_OFFSET + eiid];

	entry->isr(entry->arg);

	/*
	 * Order device ISR MMIO before resampling a level-sensitive source.
	 * MSI delivery clears the APLIC pending bit even if the line stays asserted.
	 */
	__asm__ volatile("fence iorw, iorw" ::: "memory");

	k_spinlock_key_t key = k_spin_lock(&k3_aplic_lock);

	k3_aplic_retrigger_level(eiid);
	k_spin_unlock(&k3_aplic_lock, key);
}

static void k3_imsic_local_init(bool wired_target)
{
	csr_write(K3_SISELECT, K3_EIDELIVERY);
	csr_write(K3_SIREG, 0);
	for (uint32_t i = 0U; i <= IMSIC_IDS / 32U; i += 2U) {
		csr_write(K3_SISELECT, K3_EIE0 + i);
		csr_write(K3_SIREG, 0);
		csr_write(K3_SISELECT, K3_EIP0 + i);
		csr_write(K3_SIREG, 0);
	}
	csr_write(K3_SISELECT, K3_EITHRESHOLD);
	csr_write(K3_SIREG, 0);

	/* Enable wired MSIs on hart 0; individual sources are masked at the APLIC. */
	if (wired_target) {
		for (uint32_t eiid = 1U; eiid <= MAX_EIID; eiid++) {
			k3_imsic_enable(eiid);
		}
	}

	csr_write(K3_SISELECT, K3_EIDELIVERY);
	csr_write(K3_SIREG, 1);
}

#ifdef CONFIG_SMP
void spacemit_k3_aia_secondary_init(void)
{
	unsigned int key = arch_irq_lock();

	k3_imsic_local_init(false);
	irq_enable(RISCV_IRQ_SEXT);
	arch_irq_unlock(key);
}
#endif

static int k3_aia_init(const struct device *dev)
{
	ARG_UNUSED(dev);
	unsigned int key = arch_irq_lock();
	uint32_t domain = k3_aplic_read(APLIC_DOMAINCFG);

	k3_aplic_write(APLIC_DOMAINCFG, (domain & ~APLIC_DOMAINCFG_IE) | APLIC_DOMAINCFG_DM);

	for (uint32_t src = 1U; src <= APLIC_SOURCES; src++) {
		k3_aplic_write(APLIC_CLRIENUM, src);
	}

	k3_imsic_local_init(true);

	IRQ_CONNECT(DT_IRQN(APLIC_NODE), 0, k3_imsic_isr, NULL, 0);

	k3_aplic_write(APLIC_DOMAINCFG, domain | APLIC_DOMAINCFG_DM | APLIC_DOMAINCFG_IE);
	irq_enable(RISCV_IRQ_SEXT);
	arch_irq_unlock(key);

	return 0;
}

DEVICE_DT_DEFINE(APLIC_NODE, k3_aia_init, NULL, NULL, NULL, PRE_KERNEL_1, CONFIG_INTC_INIT_PRIORITY,
		 NULL);

IRQ_PARENT_ENTRY_DEFINE(k3_aia, DEVICE_DT_GET(APLIC_NODE), DT_IRQN(APLIC_NODE), ISR_OFFSET,
			DT_INTC_GET_AGGREGATOR_LEVEL(APLIC_NODE));

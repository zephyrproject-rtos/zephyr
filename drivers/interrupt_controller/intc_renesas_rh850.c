/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Linumiz
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT renesas_rh850_intc

#include <zephyr/arch/cpu.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/interrupt_controller/intc_renesas_rh850.h>
#include <zephyr/irq.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/sys/util.h>

#define INTC1_BASE DT_INST_REG_ADDR_BY_NAME(0, intc1)
#define INTC2_BASE DT_INST_REG_ADDR_BY_NAME(0, intc2)

/* Channels 0-31 are in INTC1 of the CPU, the others in INTC2 */
#define INTC1_CHANNELS 32U

/* EEICn with 64 priority levels, else EICn; byte writes keep EIRF */
#if CONFIG_NUM_IRQ_PRIO_LEVELS > 16
#define ICR_INTC1_OFFSET 0x200U
#define ICR_INTC2_OFFSET 0x4000U
#define ICR_STRIDE       4U
#define ICR_MASK_BYTE    2U
#define ICR_FLAG_BYTE    3U
#define ICR_EIP          GENMASK(5, 0)
#else
#define ICR_INTC1_OFFSET 0U
#define ICR_INTC2_OFFSET 0U
#define ICR_STRIDE       2U
#define ICR_MASK_BYTE    0U
#define ICR_FLAG_BYTE    1U
#define ICR_EIP          GENMASK(3, 0)
#endif

#define ICR_EIMK BIT(7)
#define ICR_EITB BIT(6)
#define ICR_EIRF BIT(4)

/* IMR holds one EIMK bit per channel */
#define IMR_INTC1_OFFSET 0x0f0U
#define IMR_INTC2_OFFSET 0x1000U

static mem_addr_t intc_rh850_eic(unsigned int irq)
{
	__ASSERT(irq < CONFIG_NUM_IRQS, "channel %u out of range", irq);

	if (irq < INTC1_CHANNELS) {
		return INTC1_BASE + ICR_INTC1_OFFSET + (ICR_STRIDE * irq);
	}

	return INTC2_BASE + ICR_INTC2_OFFSET + (ICR_STRIDE * irq);
}

#if CONFIG_NUM_IRQ_PRIO_LEVELS <= 16
static mem_addr_t intc_rh850_imr(unsigned int irq)
{
	if (irq < INTC1_CHANNELS) {
		return INTC1_BASE + IMR_INTC1_OFFSET + (irq / 8U);
	}

	return INTC2_BASE + IMR_INTC2_OFFSET + (irq / 8U);
}
#endif

/* Dummy read and SYNCP complete the write */
static inline void intc_rh850_sync(mem_addr_t reg)
{
	(void)sys_read8(reg);
	__asm__ volatile("syncp" ::: "memory");
}

/* Mask through IMR so EIOV in EICn is not rewritten */
static void intc_rh850_mask(unsigned int irq, bool mask)
{
#if CONFIG_NUM_IRQ_PRIO_LEVELS > 16
	mem_addr_t reg = intc_rh850_eic(irq) + ICR_MASK_BYTE;
	uint8_t bit = ICR_EIMK;
#else
	mem_addr_t reg = intc_rh850_imr(irq);
	uint8_t bit = BIT(irq % 8U);
#endif
	unsigned int key = irq_lock();
	uint8_t val = sys_read8(reg);

	sys_write8(mask ? (val | bit) : (val & (uint8_t)~bit), reg);
	intc_rh850_sync(reg);
	irq_unlock(key);
}

void intc_rh850_irq_set_priority(unsigned int irq, unsigned int prio)
{
	mem_addr_t eic = intc_rh850_eic(irq);
	unsigned int key;
	uint8_t lo;

	__ASSERT(prio < CONFIG_NUM_IRQ_PRIO_LEVELS, "invalid priority %u for channel %u", prio,
		 irq);

	key = irq_lock();
	lo = sys_read8(eic);
	lo &= (uint8_t)~ICR_EIP;
	lo |= (uint8_t)FIELD_PREP(ICR_EIP, prio);
	if (ICR_MASK_BYTE == 0U) {
		lo &= (uint8_t)~ICR_EITB;
	} else {
		sys_write8(sys_read8(eic + ICR_MASK_BYTE) & (uint8_t)~ICR_EITB,
			   eic + ICR_MASK_BYTE);
	}
	sys_write8(lo, eic);
	intc_rh850_sync(eic);
	irq_unlock(key);
}

void intc_rh850_irq_enable(unsigned int irq)
{
	intc_rh850_mask(irq, false);
}

void intc_rh850_irq_disable(unsigned int irq)
{
	intc_rh850_mask(irq, true);
}

bool intc_rh850_irq_is_enabled(unsigned int irq)
{
	return (sys_read8(intc_rh850_eic(irq) + ICR_MASK_BYTE) & ICR_EIMK) == 0U;
}

void intc_rh850_irq_raise(unsigned int irq)
{
	mem_addr_t reg = intc_rh850_eic(irq) + ICR_FLAG_BYTE;

	sys_write8(ICR_EIRF, reg);
	intc_rh850_sync(reg);
}

bool intc_rh850_irq_is_pending(unsigned int irq)
{
	return (sys_read8(intc_rh850_eic(irq) + ICR_FLAG_BYTE) & ICR_EIRF) != 0U;
}

void intc_rh850_irq_clear_pending(unsigned int irq)
{
	mem_addr_t reg = intc_rh850_eic(irq) + ICR_FLAG_BYTE;

	sys_write8(0, reg);
	intc_rh850_sync(reg);
}

/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/arch/riscv/csr.h>
#include <zephyr/drivers/interrupt_controller/riscv_ipic.h>
#include <zephyr/drivers/interrupt_controller/rv1106_intmux.h>
#include <zephyr/irq.h>
#include <zephyr/irq_multilevel.h>

/*
 * The common RISC-V IRQ code does not handle the SCR1 IPIC and RV1106
 * INTMUX cascade. Each controller decodes its own line from the full IRQ.
 */
void arch_irq_enable(unsigned int irq)
{
#ifdef CONFIG_SCR_IPIC
	unsigned int level = irq_get_level(irq);

	if (level == 2U) {
		riscv_ipic_irq_enable(irq);
		return;
	}
#ifdef CONFIG_RV1106_SCR1_INTMUX
	if (level == 3U) {
		rv1106_intmux_irq_enable(irq);
		return;
	}
#endif
#endif

	__ASSERT_NO_MSG(irq < 32U);
	if (irq < 32U) {
		(void)csr_read_set(mie, BIT(irq));
	}
}

void arch_irq_disable(unsigned int irq)
{
#ifdef CONFIG_SCR_IPIC
	unsigned int level = irq_get_level(irq);

	if (level == 2U) {
		riscv_ipic_irq_disable(irq);
		return;
	}
#ifdef CONFIG_RV1106_SCR1_INTMUX
	if (level == 3U) {
		rv1106_intmux_irq_disable(irq);
		return;
	}
#endif
#endif

	__ASSERT_NO_MSG(irq < 32U);
	if (irq < 32U) {
		(void)csr_read_clear(mie, BIT(irq));
	}
}

int arch_irq_is_enabled(unsigned int irq)
{
#ifdef CONFIG_SCR_IPIC
	unsigned int level = irq_get_level(irq);

	if (level == 2U) {
		return riscv_ipic_irq_is_enabled(irq);
	}
#ifdef CONFIG_RV1106_SCR1_INTMUX
	if (level == 3U) {
		return rv1106_intmux_irq_is_enabled(irq);
	}
#endif
#endif

	__ASSERT_NO_MSG(irq < 32U);
	return irq < 32U && (csr_read(mie) & BIT(irq)) != 0U;
}

#ifdef CONFIG_RISCV_SOC_INTERRUPT_INIT
void soc_interrupt_init(void)
{
	(void)arch_irq_lock();
	csr_write(mie, 0);
	csr_write(mip, 0);
}
#endif

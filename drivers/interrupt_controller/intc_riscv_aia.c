/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Unified AIA coordinator - wraps APLIC and IMSIC for Zephyr integration.
 *
 * This driver presents AIA (APLIC + IMSIC) as a single interrupt controller
 * to Zephyr, hiding the internal complexity. Like PLIC, AIA external interrupt
 * sources are represented as second-level Zephyr IRQs. The local second-level
 * IRQ number is used as both APLIC source and IMSIC EIID.
 */

#include <zephyr/kernel.h>
#include <zephyr/devicetree.h>
#include <zephyr/devicetree/interrupt_controller.h>
#include <zephyr/drivers/interrupt_controller/riscv_aia.h>
#include <zephyr/drivers/interrupt_controller/riscv_aplic.h>
#ifdef CONFIG_RISCV_APLIC_DIRECT
#include <zephyr/drivers/interrupt_controller/riscv_aplic_direct.h>
#endif
#ifdef CONFIG_RISCV_APLIC_MSI
#include <zephyr/drivers/interrupt_controller/riscv_imsic.h>
#endif
#include <zephyr/irq_multilevel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sw_isr_table.h>

LOG_MODULE_REGISTER(intc_riscv_aia, CONFIG_LOG_DEFAULT_LEVEL);

#define APLIC_NODE             DT_COMPAT_GET_ANY_STATUS_OKAY(riscv_aplic)
#define APLIC_ISR_TABLE_OFFSET INTC_BASE_ISR_TBL_OFFSET(APLIC_NODE)

IRQ_PARENT_ENTRY_DEFINE(riscv_aia, DEVICE_DT_GET(APLIC_NODE), DT_IRQN(APLIC_NODE),
			APLIC_ISR_TABLE_OFFSET, DT_INTC_GET_AGGREGATOR_LEVEL(APLIC_NODE));

static inline uint32_t riscv_aia_irq_to_src(uint32_t irq)
{
	return irq_from_level_2(irq);
}

static bool riscv_aia_src_is_valid(const struct device *aplic, uint32_t src)
{
	return src > 0 && src <= riscv_aplic_get_num_sources(aplic);
}

void riscv_aia_irq_enable(uint32_t irq)
{
	const struct device *aplic = riscv_aplic_get_dev();
	uint32_t src = riscv_aia_irq_to_src(irq);

	__ASSERT_NO_MSG(riscv_aia_src_is_valid(aplic, src));

	/*
	 * The identity is enabled in the interrupt file of the hart that runs
	 * this code, so that is the hart the source must be routed to. Keep the
	 * thread on that hart between the two steps.
	 */
	unsigned int key = arch_irq_lock();

#ifdef CONFIG_RISCV_IMSIC
	riscv_imsic_enable_eiid(src);
#endif
#ifdef CONFIG_RISCV_APLIC_MSI
	riscv_aplic_msi_route(aplic, src, arch_curr_cpu()->id, src);
#endif

	arch_irq_unlock(key);

	riscv_aplic_enable_src(aplic, src, true);
}

void riscv_aia_irq_disable(uint32_t irq)
{
	const struct device *aplic = riscv_aplic_get_dev();
	uint32_t src = riscv_aia_irq_to_src(irq);

	__ASSERT_NO_MSG(riscv_aia_src_is_valid(aplic, src));

	riscv_aplic_enable_src(aplic, src, false);

#ifdef CONFIG_RISCV_IMSIC
	riscv_imsic_disable_eiid(src);
#endif
}

int riscv_aia_irq_is_enabled(uint32_t irq)
{
	uint32_t src = riscv_aia_irq_to_src(irq);

	__ASSERT_NO_MSG(riscv_aia_src_is_valid(riscv_aplic_get_dev(), src));

	/*
	 * All harts share the enable bit of the source in the APLIC, while the
	 * one of the identity in the IMSIC belongs to the hart that enabled it.
	 */
	return riscv_aplic_is_enabled(src);
}

void riscv_aia_set_priority(uint32_t irq, uint32_t prio)
{
	uint32_t src = riscv_aia_irq_to_src(irq);

#ifdef CONFIG_RISCV_APLIC_MSI
	/*
	 * APLIC-MSI mode has no per-source priority registers. Priority in AIA
	 * is handled via IMSIC EITHRESHOLD or implicit EIID ordering.
	 */
	if (prio != 0) {
		LOG_WRN("AIA-MSI: per-source priority not supported (src %u, prio %u ignored)", src,
			prio);
	}
#else
	const struct device *aplic = riscv_aplic_get_dev();

	riscv_aplic_set_priority(aplic, src, prio);
#endif
}

void riscv_aia_config_source(uint32_t irq, uint32_t mode)
{
	const struct device *aplic = riscv_aplic_get_dev();
	uint32_t src = riscv_aia_irq_to_src(irq);

	__ASSERT_NO_MSG(riscv_aia_src_is_valid(aplic, src));

	riscv_aplic_config_src(aplic, src, mode);
}

#ifdef CONFIG_RISCV_APLIC_MSI
void riscv_aia_route_to_hart(uint32_t irq, uint32_t hart, uint32_t eiid)
{
	const struct device *aplic = riscv_aplic_get_dev();
	uint32_t src = riscv_aia_irq_to_src(irq);

	__ASSERT_NO_MSG(riscv_aia_src_is_valid(aplic, src));

	riscv_aplic_msi_route(aplic, src, hart, eiid);
}

void riscv_aia_inject_msi(uint32_t hart, uint32_t eiid)
{
	riscv_aplic_msi_inject_genmsi(hart, eiid);
}
#endif /* CONFIG_RISCV_APLIC_MSI */
#ifdef CONFIG_RISCV_APLIC_DIRECT_IRQ_AFFINITY
void riscv_aia_route_to_hart(uint32_t irq, uint32_t hart)
{
	const struct device *aplic = riscv_aplic_get_dev();
	uint32_t src = riscv_aia_irq_to_src(irq);

	if (!riscv_aia_src_is_valid(aplic, src)) {
		return;
	}

	riscv_aplic_irq_set_affinity(aplic, src, hart);
}
#endif /* CONFIG_RISCV_APLIC_DIRECT_IRQ_AFFINITY */

void riscv_aia_enable_source(uint32_t irq)
{
	riscv_aia_irq_enable(irq);
}

void riscv_aia_dispatch_eiid(uint32_t eiid)
{
	const struct device *aplic = riscv_aplic_get_dev();
	struct _isr_table_entry entry;

	if (!riscv_aia_src_is_valid(aplic, eiid)) {
		/* A call to z_irq_spurious will not return. */
		z_irq_spurious(NULL);
	}

	z_sw_isr_table_lookup(APLIC_ISR_TABLE_OFFSET + eiid, &entry);
	entry.isr(entry.arg);
}

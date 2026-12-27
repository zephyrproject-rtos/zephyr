/* Copyright 2023 The ChromiumOS Authors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/irq.h>
#include <zephyr/devicetree.h>
#include <zephyr/device.h>

bool intc_mtk_adsp_get_enable(const struct device *dev, int irq);
void intc_mtk_adsp_set_enable(const struct device *dev, int irq, bool val);

#if defined(CONFIG_SOC_SERIES_MT8195) || defined(CONFIG_SOC_SERIES_MT8196)
struct intc_vector {
	unsigned int vector;
	const struct device *dev;
};

#define INTC_VECTOR(node_id) { DT_IRQN(node_id), DEVICE_DT_GET(node_id) },

static const struct intc_vector intc_vectors[] = {
	DT_FOREACH_STATUS_OKAY(mediatek_adsp_intc, INTC_VECTOR)
};

/* The controller wired to Xtensa interrupt 'vector'.  It is looked up
 * by its interrupt rather than its instance number, as the instance
 * numbers follow the order of the nodes in the devicetree, which lists
 * them by address.
 */
static const struct device *intc_on_vector(unsigned int vector)
{
	for (size_t i = 0; i < ARRAY_SIZE(intc_vectors); i++) {
		if (intc_vectors[i].vector == vector) {
			return intc_vectors[i].dev;
		}
	}

	__ASSERT(false, "no interrupt controller on vector %u", vector);
	return NULL;
}
#endif

static const struct device *irq_dev(unsigned int *irq_inout)
{
#ifdef CONFIG_SOC_SERIES_MT8195
	/* The two controllers are on Xtensa vectors 1 and 23. */
	if ((*irq_inout & 0xff) == 1) {
		*irq_inout >>= 8;
		return intc_on_vector(1);
	}
	__ASSERT_NO_MSG((*irq_inout & 0xff) == 23);
	*irq_inout = (*irq_inout >> 8) - 1;
	return intc_on_vector(23);
#elif defined(CONFIG_SOC_SERIES_MT8196)
	/* Two subcontrollers on core IRQs 1 and 2 */
	uint32_t lvl1 = *irq_inout & 0xff;

	*irq_inout = (*irq_inout >> 8) - 1;
	__ASSERT_NO_MSG(lvl1 == 1 || lvl1 == 2);
	return intc_on_vector(lvl1);
#elif defined(CONFIG_SOC_SERIES_MT8365)
	/* Controller 0 is on Xtensa vector 1 */
	if ((*irq_inout & 0xff) == 1) {
		*irq_inout = (*irq_inout >> 8) - 1;
	}
	return DEVICE_DT_GET(DT_INST(0, mediatek_adsp_intc));
#else
	/* Only one on 818x */
	return DEVICE_DT_GET(DT_INST(0, mediatek_adsp_intc));
#endif
}

void z_soc_irq_enable(unsigned int irq)
{
	/* First 32 IRQs are the Xtensa architectural vectors,  */
	if (irq < 32) {
		xtensa_irq_enable(irq);
#if defined(CONFIG_SOC_MT8188)
		if (irq < 25) {
			*(volatile uint32_t*)(DT_REG_ADDR(DT_NODELABEL(intc2))) |= BIT(irq);
		}
#elif defined(CONFIG_SOC_SERIES_MT8365)
		if (irq >= 2 && irq <= 5) {
			const struct device *dev =
				DEVICE_DT_GET(DT_INST(0, mediatek_adsp_intc));
			intc_mtk_adsp_set_enable(dev, irq - 2, true);
		}
#endif
	} else {
		const struct device *dev = irq_dev(&irq);

		intc_mtk_adsp_set_enable(dev, irq, true);
	}
}

void z_soc_irq_disable(unsigned int irq)
{
	if (irq < 32) {
		xtensa_irq_disable(irq);
#if defined(CONFIG_SOC_MT8188)
		if (irq < 25) {
			*(volatile uint32_t*)(DT_REG_ADDR(DT_NODELABEL(intc2))) &= ~BIT(irq);
		}
#elif defined(CONFIG_SOC_SERIES_MT8365)
		if (irq >= 2 && irq <= 5) {
			const struct device *dev =
				DEVICE_DT_GET(DT_INST(0, mediatek_adsp_intc));
			intc_mtk_adsp_set_enable(dev, irq - 2, false);
		}
#endif
	} else {
		const struct device *dev = irq_dev(&irq);

		intc_mtk_adsp_set_enable(dev, irq, false);
	}
}

int z_soc_irq_is_enabled(unsigned int irq)
{
	if (irq < 32) {
		return xtensa_irq_is_enabled(irq);
	}
	return intc_mtk_adsp_get_enable(irq_dev(&irq), irq);
}

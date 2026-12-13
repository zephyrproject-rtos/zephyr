/*
 * Copyright (c) 2023 Antmicro
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>
#include <zephyr/device.h>
#include <zephyr/devicetree/cpu.h>
#include <zephyr/ztest.h>

uint32_t get_hart_context(const struct device *dev, uint32_t hartid);
uint32_t local_irq_to_reg_index(uint32_t local_irq);
uint32_t local_irq_to_reg_offset(uint32_t local_irq);

ZTEST_SUITE(intc_plic, NULL, NULL, NULL, NULL, NULL);

/* Test calculating the register index from a local IRQ number */
ZTEST(intc_plic, test_local_irq_to_reg_index)
{
	zassert_equal(0, local_irq_to_reg_index(0x1f));
	zassert_equal(1, local_irq_to_reg_index(0x20));
	zassert_equal(1, local_irq_to_reg_index(0x3f));
	zassert_equal(2, local_irq_to_reg_index(0x40));
}

/* Test calculating the register offset from a local IRQ number */
ZTEST(intc_plic, test_local_irq_to_reg_offset)
{
	zassert_equal(0, local_irq_to_reg_offset(0x1f));
	zassert_equal(4, local_irq_to_reg_offset(0x20));
	zassert_equal(4, local_irq_to_reg_offset(0x3f));
	zassert_equal(8, local_irq_to_reg_offset(0x40));
}

ZTEST(intc_plic, test_hart_context_mapping)
{
	static const uint32_t hart_ids[] = {
		DT_FOREACH_CPU_SEP(DT_REG_ADDR, (,))
	};
	const struct device *dev = DEVICE_DT_GET(DT_NODELABEL(plic));
	const bool smode = IS_ENABLED(CONFIG_RISCV_S_MODE);
	const bool alt = IS_ENABLED(CONFIG_TEST_INTC_PLIC_ALT_MAPPING);

	/* The alternate layout omits hart 0's supervisor context. */
	for (uint32_t i = 0U; i < ARRAY_SIZE(hart_ids); i++) {
		uint32_t context = 2U * i + (smode ? 1U : 0U);

		if (alt && i == 0U && smode) {
			continue;
		}
		if (alt && i > 0U) {
			context--;
		}
		zassert_equal(get_hart_context(dev, hart_ids[i]), context, "hart %u", hart_ids[i]);
	}
}

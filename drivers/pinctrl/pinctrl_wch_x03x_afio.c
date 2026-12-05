/*
 * Copyright (c) 2026 Chen Ren
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT wch_x03x_afio

#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/dt-bindings/pinctrl/ch32x035-pinctrl.h>

#include <hal_ch32fun.h>

static GPIO_TypeDef *const wch_afio_pinctrl_regs[] = {
	(GPIO_TypeDef *)DT_REG_ADDR(DT_NODELABEL(gpioa)),
	(GPIO_TypeDef *)DT_REG_ADDR(DT_NODELABEL(gpiob)),
	(GPIO_TypeDef *)DT_REG_ADDR(DT_NODELABEL(gpioc)),
};

int pinctrl_configure_pins(const pinctrl_soc_pin_t *pins, uint8_t pin_cnt, uintptr_t reg)
{
	int i;

	for (i = 0; i < pin_cnt; i++, pins++) {
		uint8_t port = FIELD_GET(CH32X035_PINCTRL_PORT_MASK, pins->config);
		uint8_t pin = FIELD_GET(CH32X035_PINCTRL_PIN_MASK, pins->config);
		uint8_t bit0 = FIELD_GET(CH32X035_PINCTRL_BASE_MASK, pins->config);
		uint8_t remap = FIELD_GET(CH32X035_PINCTRL_RM_MASK, pins->config);
		uint8_t remap_width = FIELD_GET(CH32X035_PINCTRL_RM_WIDTH_MASK, pins->config);
		uint32_t remap_mask = (BIT(remap_width) - 1) << bit0;
		GPIO_TypeDef *regs = wch_afio_pinctrl_regs[port];
		uint8_t cfg = 0;

		/*
		 * MODE/CNF encoding: MODE 01 selects output mode (the CH32X035
		 * has no output speed selection), CNF 10 selects alternate function
		 * output, and in input mode CNF 10 selects pull-up/pull-down.
		 * Open drain is not encoded: the CH32X035 only defines the
		 * alternate function push-pull configuration, which the I2C
		 * peripheral automatically turns into open drain (RM 8.3.1.1).
		 */
		if (pins->output_high || pins->output_low) {
			cfg |= BIT(0);
			/* Select the alternate function */
			cfg |= BIT(3);
		} else {
			if (pins->bias_pull_up || pins->bias_pull_down) {
				/* CNF 10 selects pull-up/pull-down. */
				cfg |= BIT(3);
			} else {
				/* CNF 01 selects floating input. */
				cfg |= BIT(2);
			}
		}

		if (pin < 16) {
			volatile uint32_t *cfgreg = (pin < 8) ? &regs->CFGLR : &regs->CFGHR;
			uint32_t shift = ((pin < 8) ? pin : pin - 8) * 4;

			*cfgreg = (*cfgreg & ~(0x0FU << shift)) | ((uint32_t)cfg << shift);

			if (pins->output_high) {
				regs->BSHR = BIT(pin);
			} else if (pins->output_low) {
				/* Reset the pin. */
				regs->BCR = BIT(pin);
			} else {
				if (pins->bias_pull_up) {
					regs->BSHR = BIT(pin);
				}
				if (pins->bias_pull_down) {
					regs->BCR = BIT(pin);
				}
			}
		} else {
			/* Pins 16-23 are configured and set/reset through the
			 * extended CFGXR/BSXR registers.
			 */
			uint32_t shift = (pin - 16) * 4;

			regs->CFGXR = (regs->CFGXR & ~(0x0FU << shift)) | ((uint32_t)cfg << shift);

			if (pins->output_high) {
				regs->BSXR = BIT(pin - 16);
			} else if (pins->output_low) {
				regs->BSXR = BIT(pin - 16) << 16;
			} else {
				if (pins->bias_pull_up) {
					regs->BSXR = BIT(pin - 16);
				}
				if (pins->bias_pull_down) {
					regs->BSXR = BIT(pin - 16) << 16;
				}
			}
		}

		/*
		 * Update the full remap field: ORing the remap value in would not
		 * be able to restore the default (remap 0) mapping.
		 */
		RCC->APB2PCENR |= RCC_AFIOEN;
		AFIO->PCFR1 = (AFIO->PCFR1 & ~remap_mask) | ((uint32_t)remap << bit0);
	}

	return 0;
}

#define GPIO_CLOCK_ENABLE(node)                                                                    \
	clock_control_on(DEVICE_DT_GET(DT_CLOCKS_CTLR(node)),                                      \
			 (clock_control_subsys_t *)(uintptr_t)DT_CLOCKS_CELL(node, id))

static int pinctrl_clock_init(void)
{
	const struct device *clock_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(0));
	uint8_t clock_id = DT_INST_CLOCKS_CELL(0, id);
	int ret;

	ret = clock_control_on(clock_dev, (clock_control_subsys_t *)(uintptr_t)clock_id);
	if (ret != 0) {
		return ret;
	}

	/*
	 * The pin configuration registers belong to the GPIO ports, whose
	 * clocks have to be enabled as well: pinctrl may be used without the
	 * GPIO driver (CONFIG_GPIO=n), in which case nothing else enables them.
	 */
#define GPIO_CLOCK_ON(node)                                                                        \
	do {                                                                                       \
		if (ret == 0) {                                                                    \
			ret = GPIO_CLOCK_ENABLE(node);                                             \
		}                                                                                  \
	} while (0);

	DT_FOREACH_STATUS_OKAY(wch_gpio, GPIO_CLOCK_ON)
#undef GPIO_CLOCK_ON

	return ret;
}

SYS_INIT(pinctrl_clock_init, PRE_KERNEL_1, 0);

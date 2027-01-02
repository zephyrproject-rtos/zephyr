/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Chen Ren
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT wch_x03x_afio

#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/dt-bindings/pinctrl/ch32x035-pinctrl.h>

#include <errno.h>
#include <hal_ch32fun.h>

struct wch_afio_pinctrl_port {
	GPIO_TypeDef *regs;
	const struct device *clock_dev;
	clock_control_subsys_t clock_sys;
};

/* Indexed by port. */
#define WCH_AFIO_PINCTRL_PORT_INIT(node)                                                           \
	{                                                                                          \
		.regs = (GPIO_TypeDef *)DT_REG_ADDR(node),                                         \
		.clock_dev = DEVICE_DT_GET(DT_CLOCKS_CTLR(node)),                                  \
		.clock_sys = (clock_control_subsys_t)(uintptr_t)DT_CLOCKS_CELL(node, id),          \
	}

static const struct wch_afio_pinctrl_port wch_afio_pinctrl_ports[] = {
	WCH_AFIO_PINCTRL_PORT_INIT(DT_NODELABEL(gpioa)),
	WCH_AFIO_PINCTRL_PORT_INIT(DT_NODELABEL(gpiob)),
	WCH_AFIO_PINCTRL_PORT_INIT(DT_NODELABEL(gpioc)),
};

int pinctrl_configure_pins(const pinctrl_soc_pin_t *pins, uint8_t pin_cnt, uintptr_t reg)
{
	int i;

	for (i = 0; i < pin_cnt; i++) {
		uint8_t port = FIELD_GET(CH32X035_PINCTRL_PORT_MASK, pins[i].config);
		uint8_t pin = FIELD_GET(CH32X035_PINCTRL_PIN_MASK, pins[i].config);

		/* The WCH SDK limits input pull-down to PA0-PA15 and PC16-PC17. */
		if (pins[i].bias_pull_down &&
		    !((port == CH32X035_PINMUX_PORT_PA && pin < 16) ||
		      (port == CH32X035_PINMUX_PORT_PC && pin >= 16 && pin <= 17))) {
			return -ENOTSUP;
		}
	}

	for (i = 0; i < pin_cnt; i++, pins++) {
		uint8_t port = FIELD_GET(CH32X035_PINCTRL_PORT_MASK, pins->config);
		uint8_t pin = FIELD_GET(CH32X035_PINCTRL_PIN_MASK, pins->config);
		uint8_t bit0 = FIELD_GET(CH32X035_PINCTRL_BASE_MASK, pins->config);
		uint8_t remap = FIELD_GET(CH32X035_PINCTRL_RM_MASK, pins->config);
		uint8_t remap_width = FIELD_GET(CH32X035_PINCTRL_RM_WIDTH_MASK, pins->config);
		uint32_t remap_mask = (BIT(remap_width) - 1) << bit0;
		GPIO_TypeDef *regs = wch_afio_pinctrl_ports[port].regs;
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
			/*
			 * Pins 16-23 are configured and set/reset through the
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

static int pinctrl_clock_init(void)
{
	const struct device *clock_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(0));
	uint8_t clock_id = DT_INST_CLOCKS_CELL(0, id);
	int ret;
	int i;

	ret = clock_control_on(clock_dev, (clock_control_subsys_t)(uintptr_t)clock_id);
	if (ret != 0) {
		return ret;
	}

	/*
	 * The pin configuration registers belong to the GPIO ports, whose
	 * clocks have to be enabled as well: pinctrl may be used without the
	 * GPIO driver (CONFIG_GPIO=n), in which case nothing else enables them.
	 * Enable them for every port regardless of the GPIO node status, as
	 * pinctrl may configure pins of a port whose GPIO node is disabled.
	 */
	for (i = 0; i < ARRAY_SIZE(wch_afio_pinctrl_ports); i++) {
		ret = clock_control_on(wch_afio_pinctrl_ports[i].clock_dev,
				       wch_afio_pinctrl_ports[i].clock_sys);
		if (ret != 0) {
			return ret;
		}
	}

	return 0;
}

SYS_INIT(pinctrl_clock_init, PRE_KERNEL_1, 0);

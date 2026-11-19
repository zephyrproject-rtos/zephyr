/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Microchip Technology Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/pinctrl.h>
#include <pinctrl_soc.h>

#define DT_DRV_COMPAT microchip_gpio_g1_pinctrl

#define CNPU_BASE 0x3648
#define CNPU_STRIDE 0x24

#define MCHP_DSPIC_GET_PORT_ADDR_OR_NONE(nodelabel)                                        \
	IF_ENABLED(DT_NODE_EXISTS(DT_NODELABEL(nodelabel)),                                        \
		   (DT_REG_ADDR(DT_NODELABEL(nodelabel))))

static int pinctrl_configure_pin(pinctrl_soc_pin_t soc_pin)
{
	uint32_t port;
	uint32_t pin;
	uint32_t func;
	int ret = 0;

	/* GPIO port addresses */
	static const uint32_t gpios[] = {
		MCHP_DSPIC_GET_PORT_ADDR_OR_NONE(gpioa),
		MCHP_DSPIC_GET_PORT_ADDR_OR_NONE(gpiob),
		MCHP_DSPIC_GET_PORT_ADDR_OR_NONE(gpioc),
		MCHP_DSPIC_GET_PORT_ADDR_OR_NONE(gpiod),
#if defined(CONFIG_SOC_P33AK512MPS512)
		MCHP_DSPIC_GET_PORT_ADDR_OR_NONE(gpioe),
		MCHP_DSPIC_GET_PORT_ADDR_OR_NONE(gpiof),
		MCHP_DSPIC_GET_PORT_ADDR_OR_NONE(gpiog),
		MCHP_DSPIC_GET_PORT_ADDR_OR_NONE(gpioh),
#endif
	};

	port = DSPIC33_PINMUX_PORT(soc_pin.pinmux);
	pin = DSPIC33_PINMUX_PIN(soc_pin.pinmux);
	func = DSPIC33_PINMUX_FUNC(soc_pin.pinmux);

	if (gpios[port] != 0U) {

		if (func == FIXED_FUNC || func == FIXED_FUNC_PU) {
			/* Fixed-function pin: configure as digital */
#if defined(CONFIG_SOC_P33AK128MC106)
			if ((port == PORT_A) || (port == PORT_B)) {
				volatile uint32_t *ansel =
					(void *)(gpios[0] + OFFSET_ANSEL + (port * 0x24U));
				*ansel &= ~(1U << pin);
			}
#elif defined(CONFIG_SOC_P33AK512MPS512)
			volatile uint32_t *ansel =
				(void *)(gpios[0] + OFFSET_ANSEL + (port * 0x24U));
			*ansel &= ~(1U << pin);
#endif
			if (func == FIXED_FUNC_PU) {
				volatile uint32_t *cnpu =
					(void *)(CNPU_BASE + (port * CNPU_STRIDE));
				*cnpu |= (1U << pin);
			}
		} else if ((func & 0xFF00U) == 0U) {
			/* Output Remappable functionality pins */
			uint32_t reg_shift =
				((pin  < 4U) ? (0U) : (pin / 4U));
			uint32_t reg_index = pin % 4U;
			uint32_t rpor_base = gpios[0] + OFFSET_RPOR;

			func = (func << (reg_index * 8u));
			volatile uint32_t *rpor_reg =
				(void *)(rpor_base + (port * 0x10U) + (reg_shift * 4U));
			*rpor_reg |= func;

			/* Setting latch bit */
			volatile uint32_t *latch = (void *)(gpios[port] + OFFSET_LATCH);
			*latch |= (1U << pin);

			/* Setting TRIS bit*/
			volatile uint32_t *tris = (void *)(gpios[port] + OFFSET_TRIS);
			*tris &= ~(1U << pin);

			/* setting ANSEl bit */
#if defined(CONFIG_SOC_P33AK128MC106)
			if ((port == PORT_A) || (port == PORT_B)) {
				volatile uint32_t *ansel =
					(void *)(gpios[0] + OFFSET_ANSEL + (port * 0x24U));
				*ansel &= ~(1U << pin);
			}
#elif defined(CONFIG_SOC_P33AK512MPS512)
				volatile uint32_t *ansel =
					(void *)(gpios[0] + OFFSET_ANSEL + (port * 0x24U));
				*ansel &= ~(1U << pin);
#endif
		} else {
			/* Input Remappable functionality pins */
			int pin_rpin = (port * 0x10U) + pin + 1U;
			volatile uint8_t *rpin_reg = (void *)(DSPIC33_PINMUX_FUNC(soc_pin.pinmux));
			*rpin_reg |= pin_rpin;

			/* setting ANSEl bit */
#if defined(CONFIG_SOC_P33AK128MC106)
			if ((port == PORT_A) || (port == PORT_B)) {
				volatile uint32_t *ansel =
					(void *)(gpios[0] + OFFSET_ANSEL + (port * 0x24U));
				*ansel &= ~(1U << pin);
			}
#elif defined(CONFIG_SOC_P33AK512MPS512)
			volatile uint32_t *ansel =
				(void *)(gpios[0] + OFFSET_ANSEL + (port * 0x24U));
			*ansel &= ~(1U << pin);
#endif
		}
	} else {
		ret = -EINVAL;
	}

	return ret;
}

int pinctrl_configure_pins(const pinctrl_soc_pin_t *pins, uint8_t pin_cnt, uintptr_t reg)
{
	ARG_UNUSED(reg);

	int ret = 0;

	for (uint8_t i = 0U; i < pin_cnt; i++) {
		ret = pinctrl_configure_pin(pins[i]);
		if (ret != 0) {
			break;
		}
	}

	return ret;
}

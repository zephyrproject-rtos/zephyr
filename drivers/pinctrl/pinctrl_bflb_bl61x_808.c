/*
 * Copyright (c) 2025 MASSDRIVER EI (massdriver.space)
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/drivers/pinctrl.h>

#include <bflb_soc.h>
#include <glb_reg.h>
#include <hbn_reg.h>
#include <zephyr/dt-bindings/pinctrl/bflb-common-pinctrl.h>

#if defined(CONFIG_SOC_SERIES_BL61X)
#include <zephyr/dt-bindings/pinctrl/bl61x-pinctrl.h>
#elif defined(CONFIG_SOC_SERIES_BL616CL)
#include <zephyr/dt-bindings/pinctrl/bl616cl-pinctrl.h>
#elif defined(CONFIG_SOC_SERIES_BL808)
#include <zephyr/dt-bindings/pinctrl/bl808-pinctrl.h>
#else
#error "Unsupported Platform"
#endif

#define BFLB_CLK_OUT_SEL_MSK	0x3

void pinctrl_bflb_configure_uart(uint8_t pin, uint8_t func)
{
	uint32_t regval, regval2;
	uint8_t sig, sig_pos;

	/* gpio pad check goes here */

	sig = pin % 12;

	if (sig < 8) {
		sig_pos = sig << 2;

		regval = sys_read32(GLB_BASE + GLB_UART_CFG1_OFFSET);
		regval &= (~(0x0f << sig_pos));
		regval |= (func << sig_pos);

		for (uint8_t i = 0; i < 8; i++) {
			/* reset other sigs which are the same as func */
			sig_pos = i << 2;
			if (((regval & (0x0f << sig_pos)) == (func << sig_pos))
				&& (i != sig) && (func != 0x0f)) {
				regval &= (~(0x0f << sig_pos));
				regval |= (0x0f << sig_pos);
			}
		}
		regval2 = sys_read32(GLB_BASE + GLB_UART_CFG2_OFFSET);

		for (uint8_t i = 8; i < 12; i++) {
			/* reset other sigs which are the same as func */
			sig_pos = (i - 8) << 2;
			if (((regval2 & (0x0f << sig_pos)) == (func << sig_pos))
				&& (i != sig) && (func != 0x0f)) {
				regval2 &= (~(0x0f << sig_pos));
				regval2 |= (0x0f << sig_pos);
			}
		}
		sys_write32(regval, GLB_BASE + GLB_UART_CFG1_OFFSET);
		sys_write32(regval2, GLB_BASE + GLB_UART_CFG2_OFFSET);
	} else {
		sig_pos = (sig - 8) << 2;

		regval = sys_read32(GLB_BASE + GLB_UART_CFG2_OFFSET);
		regval &= (~(0x0f << sig_pos));
		regval |= (func << sig_pos);

		for (uint8_t i = 8; i < 12; i++) {
			/* reset other sigs which are the same as func */
			sig_pos = (i - 8) << 2;
			if (((regval & (0x0f << sig_pos)) == (func << sig_pos))
				&& (i != sig) && (func != 0x0f)) {
				regval &= (~(0x0f << sig_pos));
				regval |= (0x0f << sig_pos);
			}
		}
		regval2 = sys_read32(GLB_BASE + GLB_UART_CFG1_OFFSET);

		for (uint8_t i = 0; i < 8; i++) {
			/* reset other sigs which are the same as func */
			sig_pos = i << 2;
			if (((regval2 & (0x0f << sig_pos)) == (func << sig_pos))
				&& (i != sig) && (func != 0x0f)) {
				regval2 &= (~(0x0f << sig_pos));
				regval2 |= (0x0f << sig_pos);
			}
		}
		sys_write32(regval, GLB_BASE + GLB_UART_CFG2_OFFSET);
		sys_write32(regval2, GLB_BASE + GLB_UART_CFG1_OFFSET);
	}
}

void pinctrl_bflb_configure_clk_out(pinctrl_soc_pin_t pin)
{
	uint8_t sig = BFLB_PINMUX_GET_SIGNAL(pin);
	uint32_t inst = BFLB_PINMUX_GET_INST(pin);
	uint32_t tmp;

	tmp = sys_read32(GLB_BASE + GLB_DIG_CLK_CFG2_OFFSET);
	tmp |= 1U << (GLB_CHIP_CLK_OUT_0_EN_POS + inst);
	tmp &= ~(BFLB_CLK_OUT_SEL_MSK << (GLB_CHIP_CLK_OUT_0_SEL_POS + inst * 2U));
	tmp |= sig << (GLB_CHIP_CLK_OUT_0_SEL_POS + inst * 2U);
	sys_write32(tmp, GLB_BASE + GLB_DIG_CLK_CFG2_OFFSET);
}

#if defined(CONFIG_SOC_SERIES_BL61X)
/* On BL616, 3 pads:
 * SF1: Embedded pad, io3 to io0 and io2 to cs swaps.
 * SF2: External pad, io3 to io0 swap.
 * SF3: External pad, No swap.
 */
void pinctrl_bflb_configure_sf_pads(pinctrl_soc_pin_t pin)
{
	uint8_t funinst = (pin >> BFLB_PINMUX_FUN_INST_POS) & BFLB_PINMUX_FUN_INST_MASK;
	uint8_t sig = BFLB_PINMUX_GET_SIGNAL(pin);
	uint8_t real_pin = BFLB_PINMUX_GET_PIN(pin);
	uint32_t tmp;

	if (funinst == BFLB_PINMUX_FUN_INST_sf2) {
		if (sig == BFLB_PINMUX_SIGNAL_d0 && (real_pin == 9 || real_pin == 7)) {
			tmp = sys_read32(GLB_BASE + GLB_PARM_CFG0_OFFSET);
			if (real_pin == 7) {
				tmp &= ~GLB_SWAP_SFLASH2_IO_3_IO_0_MSK;
			} else {
				tmp |= GLB_SWAP_SFLASH2_IO_3_IO_0_MSK;
			}
			sys_write32(tmp, GLB_BASE + GLB_PARM_CFG0_OFFSET);
		}
	} else if (funinst == BFLB_PINMUX_FUN_INST_sf1) {
		if (sig == BFLB_PINMUX_SIGNAL_d0 && (real_pin == 40 || real_pin == 37)) {
			tmp = sys_read32(GLB_BASE + GLB_PARM_CFG0_OFFSET);
			if (real_pin == 37) {
				tmp &= ~GLB_SWAP_SFLASH_IO_3_IO_0_MSK;
			} else {
				tmp |= GLB_SWAP_SFLASH_IO_3_IO_0_MSK;
			}
			sys_write32(tmp, GLB_BASE + GLB_PARM_CFG0_OFFSET);
		} else if (sig == BFLB_PINMUX_SIGNAL_cs && (real_pin == 39 || real_pin == 36)) {
			tmp = sys_read32(GLB_BASE + GLB_PARM_CFG0_OFFSET);
			if (real_pin == 36) {
				tmp &= ~GLB_SWAP_SFLASH_IO_2_CS_MSK;
			} else {
				tmp |= GLB_SWAP_SFLASH_IO_2_CS_MSK;
			}
			sys_write32(tmp, GLB_BASE + GLB_PARM_CFG0_OFFSET);
		} else {
			/* All cases are handled */
		}
	} else {
		/* All cases are handled */
	}
}
#elif defined(CONFIG_SOC_SERIES_BL616CL)
/* On BL616CL, 3 pads:
 * SF1: Embedded pad, io3 to io0 and io2 to cs swaps.
 * SF2: External pad, io3 to io0 swap.
 * SF3: External pad, No swap.
 */
void pinctrl_bflb_configure_sf_pads(pinctrl_soc_pin_t pin)
{
	uint8_t funinst = (pin >> BFLB_PINMUX_FUN_INST_POS) & BFLB_PINMUX_FUN_INST_MASK;
	uint8_t sig = BFLB_PINMUX_GET_SIGNAL(pin);
	uint8_t real_pin = BFLB_PINMUX_GET_PIN(pin);
	uint32_t tmp;

	if (funinst == BFLB_PINMUX_FUN_INST_sf2) {
		if (sig == BFLB_PINMUX_SIGNAL_d0 && (real_pin == 11 || real_pin == 9)) {
			tmp = sys_read32(GLB_BASE + GLB_PARM_CFG0_OFFSET);
			if (real_pin == 9) {
				tmp &= ~GLB_SWAP_SFLASH2_IO_3_IO_0_MSK;
			} else {
				tmp |= GLB_SWAP_SFLASH2_IO_3_IO_0_MSK;
			}
			sys_write32(tmp, GLB_BASE + GLB_PARM_CFG0_OFFSET);
		}
	} else if (funinst == BFLB_PINMUX_FUN_INST_sf1) {
		if (sig == BFLB_PINMUX_SIGNAL_d0 && (real_pin == 42 || real_pin == 39)) {
			tmp = sys_read32(GLB_BASE + GLB_PARM_CFG0_OFFSET);
			if (real_pin == 39) {
				tmp &= ~GLB_SWAP_SFLASH_IO_3_IO_0_MSK;
			} else {
				tmp |= GLB_SWAP_SFLASH_IO_3_IO_0_MSK;
			}
			sys_write32(tmp, GLB_BASE + GLB_PARM_CFG0_OFFSET);
		} else if (sig == BFLB_PINMUX_SIGNAL_cs && (real_pin == 41 || real_pin == 38)) {
			tmp = sys_read32(GLB_BASE + GLB_PARM_CFG0_OFFSET);
			if (real_pin == 38) {
				tmp &= ~GLB_SWAP_SFLASH_IO_2_CS_MSK;
			} else {
				tmp |= GLB_SWAP_SFLASH_IO_2_CS_MSK;
			}
			sys_write32(tmp, GLB_BASE + GLB_PARM_CFG0_OFFSET);
		} else {
			/* All cases are handled */
		}
	} else {
		/* All cases are handled */
	}
}
#elif defined(CONFIG_SOC_SERIES_BL808)
/* On BL808, 2 pads:
 * SF1: Embedded pad, io3 to io0 swap.
 * SF2: External pad, no swap
 */
void pinctrl_bflb_configure_sf_pads(pinctrl_soc_pin_t pin)
{
	uint8_t funinst = (pin >> BFLB_PINMUX_FUN_INST_POS) & BFLB_PINMUX_FUN_INST_MASK;
	uint8_t sig = BFLB_PINMUX_GET_SIGNAL(pin);
	uint8_t real_pin = BFLB_PINMUX_GET_PIN(pin);
	uint32_t tmp;

	if (funinst == BFLB_PINMUX_FUN_INST_sf1) {
		if (sig == BFLB_PINMUX_SIGNAL_d0 && (real_pin == 48 || real_pin == 51)) {
			tmp = sys_read32(GLB_BASE + GLB_PARM_CFG0_OFFSET);
			if (real_pin == 48) {
				tmp &= ~GLB_SWAP_SFLASH_IO_3_IO_0_MSK;
			} else {
				tmp |= GLB_SWAP_SFLASH_IO_3_IO_0_MSK;
			}
			sys_write32(tmp, GLB_BASE + GLB_PARM_CFG0_OFFSET);
		}
	}
}
#endif

void pinctrl_bflb_init_pin(pinctrl_soc_pin_t pin)
{
	uint8_t drive;
	uint8_t function;
	uint16_t mode;
	uint8_t real_pin;
	uint32_t cfg = 0;

	real_pin = BFLB_PINMUX_GET_PIN(pin);
	function = BFLB_PINMUX_GET_FUN(pin);
	mode = BFLB_PINMUX_GET_MODE(pin);
	drive = BFLB_PINMUX_GET_DRIVER_STRENGTH(pin);

	/* gpio pad check goes here */

#if defined(CONFIG_SOC_SERIES_BL61X)
	/* disable RC32K muxing */
	if (real_pin == 16) {
		*(volatile uint32_t *)(HBN_BASE + HBN_PAD_CTRL_0_OFFSET)
			&= ~(1 << HBN_REG_EN_AON_CTRL_GPIO_POS);
	} else if (real_pin == 17) {
		*(volatile uint32_t *)(HBN_BASE + HBN_PAD_CTRL_0_OFFSET)
			&= ~(1 << (HBN_REG_EN_AON_CTRL_GPIO_POS + 1));
	}
#endif

	/* mask interrupt */
	cfg = GLB_REG_GPIO_0_INT_MASK_MSK;

	if (mode == BFLB_PINMUX_MODE_analog) {
		function = 10;
	} else if (mode == BFLB_PINMUX_MODE_periph) {
		cfg |= GLB_REG_GPIO_0_IE_MSK;
	} else {
		function = 11;

		if (mode == BFLB_PINMUX_MODE_input) {
			cfg |= GLB_REG_GPIO_0_IE_MSK;
		}

		if (mode == BFLB_PINMUX_MODE_output) {
			cfg |= GLB_REG_GPIO_0_OE_MSK;
		}
	}

	uint8_t pull_up = BFLB_PINMUX_GET_PULL_UP(pin);
	uint8_t pull_down = BFLB_PINMUX_GET_PULL_DOWN(pin);

	if (pull_up) {
		cfg |= GLB_REG_GPIO_0_PU_MSK;
	} else if (pull_down) {
		cfg |= GLB_REG_GPIO_0_PD_MSK;
	} else {
	}

	if (BFLB_PINMUX_GET_SMT(pin)) {
		cfg |= GLB_REG_GPIO_0_SMT_MSK;
	}

	cfg |= (drive << GLB_REG_GPIO_0_DRV_POS);
	cfg |= (function << GLB_REG_GPIO_0_FUNC_SEL_POS);

	/* output is controlled by _set and _clr and not value of _o*/
	cfg |= 0x1 << GLB_REG_GPIO_0_MODE_POS;

	sys_write32(cfg, GLB_BASE + GLB_GPIO_CFG0_OFFSET + (real_pin << 2));
}

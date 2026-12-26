/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Copyright (c) 2024 Realtek Semiconductor Corporation, SIBG-SD7
 * Author: Lin Yu-Cheng <lin_yu_cheng@realtek.com>
 */

#include <zephyr/kernel.h>
#include <zephyr/pm/pm.h>

#include <reg/reg_system.h>
#include "device_power.h"
#include "soc_clock.h"

/* I2C can only wake the system when clocked from the PLL */
static void rts5912_i2c_clk_use_pll(SYSTEM_Type *sys_reg, uint32_t inst)
{
	uint32_t src = 4U * inst + 1U;
	uint32_t div_pos = 4U * inst + 2U;

	/* PLL source, /4 */
	sys_reg->I2CCLK = (sys_reg->I2CCLK & ~GENMASK(div_pos + 1U, div_pos)) |
			  BIT(src) | (2UL << div_pos);
}

static void realtek_WFI(void)
{
	__DSB();
	__WFI();
}

static void rts5912_heavy_sleep(void)
{
	SYSTEM_Type *sys_reg = RTS5912_SCCON_REG_BASE;
	int main_clk_src_record = sys_reg->SYSCLK;
	int PLL_en_record = sys_reg->PLLCTRL;
	uint32_t i2cclk_record = sys_reg->I2CCLK;

	before_rts5912_sleep();

	if ((main_clk_src_record & SYSTEM_SYSCLK_SRC_Msk) == 0x0) {
		if ((PLL_en_record & SYSTEM_PLLCTRL_EN_Msk) == 0x0) {
			sys_reg->PLLCTRL |= SYSTEM_PLLCTRL_EN_Msk; /* Force to enable PLL */
			while ((sys_reg->PLLCTRL & SYSTEM_PLLCTRL_RDY_Msk) == 0x00) {
				; /* Wait until PLL is ready */
			}
		}
		sys_reg->SYSCLK |= SYSTEM_SYSCLK_SRC_Msk; /* Switch system clock to PLL */
	}

	sys_reg->SLPCTRL |= (SYSTEM_SLPCTRL_SLPMDSEL_Msk | SYSTEM_SLPCTRL_GPIOWKEN_Msk |
			     SYSTEM_SLPCTRL_I2CWKEN_Msk);
	sys_reg->PERICLKPWR1 |= SYSTEM_PERICLKPWR1_I2CAUTOCLKPWR_Msk;

	/* I2C0..I2C7, skipping instances that are not powered */
	for (uint32_t inst = 0U; inst < 8U; inst++) {
		if ((sys_reg->I2CCLK & BIT(4U * inst)) != 0U) {
			rts5912_i2c_clk_use_pll(sys_reg, inst);
		}
	}

	rts5912_clock_capture_low_freq_timer();

	realtek_WFI();

	/* If we were running on the PLL before sleep, wait for it to become
	 * stable and ready before we resume system execution.
	 */
	if ((main_clk_src_record & SYSTEM_SYSCLK_SRC_Msk) != 0) {
		while ((sys_reg->PLLCTRL & SYSTEM_PLLCTRL_RDY_Msk) == 0x00) {
			; /* Busy-wait on the safe clock until PLL locks */
		}
	}

	if ((main_clk_src_record & SYSTEM_SYSCLK_SRC_Msk) == 0) {
		sys_reg->SYSCLK &= ~SYSTEM_SYSCLK_SRC_Msk; /* Return system clock to 25M */
		if ((PLL_en_record & SYSTEM_PLLCTRL_EN_Msk) == 0x0) {
			sys_reg->PLLCTRL &= ~SYSTEM_PLLCTRL_EN_Msk; /* Disable PLL */
		}
	}

	sys_reg->I2CCLK = i2cclk_record;
	sys_reg->SLPCTRL &= ~SYSTEM_SLPCTRL_I2CWKEN_Msk;
	sys_reg->PERICLKPWR1 &= ~SYSTEM_PERICLKPWR1_I2CAUTOCLKPWR_Msk;

	rts5912_clock_compensate_system_timer();

	after_rts5912_sleep();
}

void pm_state_set(enum pm_state state, uint8_t substate_id)
{

	switch (state) {
	case PM_STATE_SUSPEND_TO_IDLE:
		rts5912_heavy_sleep();
		break;
	default:
		break;
	}
}

void pm_state_exit_post_ops(enum pm_state state, uint8_t substate_id)
{
	ARG_UNUSED(state);
	ARG_UNUSED(substate_id);
}

/*
 * Copyright (C) 2025 Savoir-faire Linux, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <soc.h>
#include <stm32_ll_bus.h>
#include <stm32_ll_rcc.h>
#include <zephyr/arch/cpu.h>
#include <zephyr/drivers/clock_control/stm32_clock_control.h>
#include <zephyr/sys/util.h>

static int stm32_clock_control_on(const struct device *dev, clock_control_subsys_t sub_system)
{
	struct stm32_pclken *pclken = (struct stm32_pclken *) sub_system;

	ARG_UNUSED(dev);

	if (!IN_RANGE(pclken->bus, STM32_CLOCK_PERIPH_MIN, STM32_CLOCK_PERIPH_MAX)) {
		/* Only peripheral gates can be enabled; clock source IDs are query-only */
		return -ENOTSUP;
	}

	sys_set_bits(DT_REG_ADDR(DT_NODELABEL(rcc)) + pclken->bus, pclken->enr);

	return 0;
}

static int stm32_clock_control_off(const struct device *dev, clock_control_subsys_t sub_system)
{
	struct stm32_pclken *pclken = (struct stm32_pclken *) sub_system;

	ARG_UNUSED(dev);

	if (!IN_RANGE(pclken->bus, STM32_CLOCK_PERIPH_MIN, STM32_CLOCK_PERIPH_MAX)) {
		/* Only peripheral gates can be disabled; clock source IDs are query-only */
		return -ENOTSUP;
	}

	sys_clear_bits(DT_REG_ADDR(DT_NODELABEL(rcc)) + pclken->bus, pclken->enr);

	return 0;
}

/**
 * @brief Get the frequency of a clock crossbar input
 *
 * The crossbar input list is fixed by the hardware, unlike the list of
 * peripherals it feeds.
 *
 * @param xbar_source Crossbar input, as a LL_RCC_XBAR_CLKSRC_* value
 * @param rate Frequency of the crossbar input, in Hz
 *
 * @retval 0 Success
 * @retval -ENOTSUP Crossbar input with no known frequency
 */
static int get_xbar_source_rate(uint32_t xbar_source, uint32_t *rate)
{
	LL_PLL_ClocksTypeDef pll_clocks;

	switch (xbar_source) {
	case LL_RCC_XBAR_CLKSRC_HSI:
	case LL_RCC_XBAR_CLKSRC_HSIKER:
		*rate = HSI_VALUE;
		break;
	case LL_RCC_XBAR_CLKSRC_HSE:
	case LL_RCC_XBAR_CLKSRC_HSEKER:
		*rate = HSE_VALUE;
		break;
	case LL_RCC_XBAR_CLKSRC_MSI:
	case LL_RCC_XBAR_CLKSRC_MSIKER:
		*rate = MSI_VALUE;
		break;
	case LL_RCC_XBAR_CLKSRC_LSI:
		*rate = LSI_VALUE;
		break;
	case LL_RCC_XBAR_CLKSRC_LSE:
		*rate = LSE_VALUE;
		break;
#if defined(LL_RCC_XBAR_CLKSRC_AUDIOCLK)
	case LL_RCC_XBAR_CLKSRC_AUDIOCLK:
#elif defined(LL_RCC_XBAR_CLKSRC_I2S)
	case LL_RCC_XBAR_CLKSRC_I2S:
#else
	case LL_RCC_XBAR_CLKSRC_CK_IN:
#endif
		*rate = EXTERNAL_CLOCK_VALUE;
		break;
	case LL_RCC_XBAR_CLKSRC_PLL4_FOUTPOSTDIV:
		LL_RCC_GetPLL4ClockFreq(&pll_clocks);
		*rate = pll_clocks.freq;
		break;
	case LL_RCC_XBAR_CLKSRC_PLL5_FOUTPOSTDIV:
		LL_RCC_GetPLL5ClockFreq(&pll_clocks);
		*rate = pll_clocks.freq;
		break;
	case LL_RCC_XBAR_CLKSRC_PLL6_FOUTPOSTDIV:
		LL_RCC_GetPLL6ClockFreq(&pll_clocks);
		*rate = pll_clocks.freq;
		break;
	case LL_RCC_XBAR_CLKSRC_PLL7_FOUTPOSTDIV:
		LL_RCC_GetPLL7ClockFreq(&pll_clocks);
		*rate = pll_clocks.freq;
		break;
	case LL_RCC_XBAR_CLKSRC_PLL8_FOUTPOSTDIV:
		LL_RCC_GetPLL8ClockFreq(&pll_clocks);
		*rate = pll_clocks.freq;
		break;
	default:
		/* SPDIF symbol clock, or no source selected */
		return -ENOTSUP;
	}

	return 0;
}

/**
 * @brief Get the output frequency of a clock crossbar (flexgen) channel
 *
 * @param channel Flexgen channel, in the 0..STM32_SRC_FLEXGEN_CHANNEL_MAX range
 * @param rate Frequency of the channel output, in Hz
 *
 * @retval 0 Success
 * @retval -ENOTSUP Channel fed by a crossbar input with no known frequency
 */
static int get_flexgen_rate(uint32_t channel, uint32_t *rate)
{
	uint32_t prediv;
	uint32_t findiv;
	uint32_t src_rate;
	int ret;

	ret = get_xbar_source_rate(LL_RCC_GetCrossbarSource(channel), &src_rate);
	if (ret != 0) {
		return ret;
	}

	prediv = READ_BIT(RCC->PREDIVxCFGR[channel], RCC_PREDIVxCFGR_PREDIVx_Msk);
	findiv = READ_BIT(RCC->FINDIVxCFGR[channel], RCC_FINDIVxCFGR_FINDIVx_Msk);
	*rate = src_rate / ((prediv + 1U) * (findiv + 1U));

	return 0;
}

static bool source_is_ready(uint32_t src)
{
	if (IN_RANGE(src, STM32_SRC_FLEXGEN_MIN, STM32_SRC_FLEXGEN_MAX)) {
		uint32_t channel = src - STM32_SRC_FLEXGEN_MIN;

		/* The channel output is gated by both the crossbar and the final divider */
		return (READ_BIT(RCC->XBARxCFGR[channel], RCC_XBARxCFGR_XBARxEN) != 0U) &&
		       (READ_BIT(RCC->FINDIVxCFGR[channel], RCC_FINDIVxCFGR_FINDIVxEN) != 0U);
	}

	switch (src) {
	case STM32_SRC_SYSCLK:
	case STM32_SRC_ICN_LS_MCU:
	case STM32_SRC_PCLK1:
	case STM32_SRC_PCLK2:
	case STM32_SRC_PCLK3:
	case STM32_SRC_PCLK4:
#if defined(RCC_APB5DIVR_APB5DIV)
	case STM32_SRC_PCLK5:
#endif /* RCC_APB5DIVR_APB5DIV */
	case STM32_SRC_PCLKDBG:
		/* Running by construction: the Cortex-M33 executes off these clocks */
		return true;
	case STM32_SRC_HSI:
		return LL_RCC_HSI_IsReady() == 1U;
	case STM32_SRC_HSE:
		return LL_RCC_HSE_IsReady() == 1U;
	case STM32_SRC_MSI:
		return LL_RCC_MSI_IsReady() == 1U;
	case STM32_SRC_LSE:
		return LL_RCC_LSE_IsReady() == 1U;
	case STM32_SRC_LSI:
		return LL_RCC_LSI_IsReady() == 1U;
	case STM32_SRC_PLL4:
		return LL_RCC_PLL4_IsReady() == 1U;
	case STM32_SRC_PLL5:
		return LL_RCC_PLL5_IsReady() == 1U;
	case STM32_SRC_PLL6:
		return LL_RCC_PLL6_IsReady() == 1U;
	case STM32_SRC_PLL7:
		return LL_RCC_PLL7_IsReady() == 1U;
	case STM32_SRC_PLL8:
		return LL_RCC_PLL8_IsReady() == 1U;
	default:
		return false;
	}
}

static int stm32_clock_control_get_subsys_rate(const struct device *dev,
					       clock_control_subsys_t sub_system, uint32_t *rate)
{
	struct stm32_pclken *pclken = (struct stm32_pclken *)(sub_system);
	LL_PLL_ClocksTypeDef pll_clocks;
	int ret;

	ARG_UNUSED(dev);

	if (IN_RANGE(pclken->bus, STM32_SRC_FLEXGEN_MIN, STM32_SRC_FLEXGEN_MAX)) {
		ret = get_flexgen_rate(pclken->bus - STM32_SRC_FLEXGEN_MIN, rate);
		if (ret != 0) {
			return ret;
		}
		goto apply_div;
	}

	switch (pclken->bus) {
	case STM32_CLOCK_PERIPH_TIM12:
		/* Timer group 1 kernel clock equals APB1 when APB1 is not divided */
		if (LL_RCC_GetAPB1Prescaler() != 0U) {
			return -ENOTSUP;
		}
		*rate = SystemCoreClock >> LL_RCC_Get_LSMCUDIVR();
		break;
	case STM32_CLOCK_PERIPH_WWDG1:
		/* The WWDG1 clock is derived from the APB3 clock */
		*rate = SystemCoreClock >> LL_RCC_Get_LSMCUDIVR();
		*rate >>= LL_RCC_GetAPB3Prescaler();
		break;
	case STM32_SRC_SYSCLK:
		*rate = SystemCoreClock;
		break;
	case STM32_SRC_ICN_LS_MCU:
		*rate = SystemCoreClock >> LL_RCC_Get_LSMCUDIVR();
		break;
	/* APB clocks derive from ck_icn_ls_mcu; prescaler values are shift counts. */
	case STM32_SRC_PCLK1:
		*rate = SystemCoreClock >> LL_RCC_Get_LSMCUDIVR();
		*rate >>= LL_RCC_GetAPB1Prescaler();
		break;
	case STM32_SRC_PCLK2:
		*rate = SystemCoreClock >> LL_RCC_Get_LSMCUDIVR();
		*rate >>= LL_RCC_GetAPB2Prescaler();
		break;
	case STM32_SRC_PCLK3:
		*rate = SystemCoreClock >> LL_RCC_Get_LSMCUDIVR();
		*rate >>= LL_RCC_GetAPB3Prescaler();
		break;
	case STM32_SRC_PCLK4:
		*rate = SystemCoreClock >> LL_RCC_Get_LSMCUDIVR();
		*rate >>= LL_RCC_GetAPB4Prescaler();
		break;
#if defined(RCC_APB5DIVR_APB5DIV)
	case STM32_SRC_PCLK5:
		*rate = SystemCoreClock >> LL_RCC_Get_LSMCUDIVR();
		*rate >>= LL_RCC_GetAPB5Prescaler();
		break;
#endif /* RCC_APB5DIVR_APB5DIV */
	case STM32_SRC_PCLKDBG:
		*rate = SystemCoreClock >> LL_RCC_Get_LSMCUDIVR();
		*rate >>= LL_RCC_GetAPBDBGPrescaler();
		break;
	case STM32_SRC_HSI:
		*rate = HSI_VALUE;
		break;
	case STM32_SRC_HSE:
		*rate = HSE_VALUE;
		break;
	case STM32_SRC_MSI:
		*rate = MSI_VALUE;
		break;
	case STM32_SRC_LSE:
		*rate = LSE_VALUE;
		break;
	case STM32_SRC_LSI:
		*rate = LSI_VALUE;
		break;
	case STM32_SRC_PLL4:
		LL_RCC_GetPLL4ClockFreq(&pll_clocks);
		*rate = pll_clocks.freq;
		break;
	case STM32_SRC_PLL5:
		LL_RCC_GetPLL5ClockFreq(&pll_clocks);
		*rate = pll_clocks.freq;
		break;
	case STM32_SRC_PLL6:
		LL_RCC_GetPLL6ClockFreq(&pll_clocks);
		*rate = pll_clocks.freq;
		break;
	case STM32_SRC_PLL7:
		LL_RCC_GetPLL7ClockFreq(&pll_clocks);
		*rate = pll_clocks.freq;
		break;
	case STM32_SRC_PLL8:
		LL_RCC_GetPLL8ClockFreq(&pll_clocks);
		*rate = pll_clocks.freq;
		break;
	default:
		return -ENOTSUP;
	}

apply_div:
	if (pclken->div != 0U) {
		*rate /= ((uint32_t)pclken->div + 1U);
	}

	if (*rate == 0U) {
		return -ENOTSUP;
	}

	return 0;
}

static enum clock_control_status stm32_clock_control_get_status(const struct device *dev,
								clock_control_subsys_t sub_system)
{
	struct stm32_pclken *pclken = (struct stm32_pclken *)sub_system;

	ARG_UNUSED(dev);

	if (IN_RANGE(pclken->bus, STM32_CLOCK_PERIPH_MIN, STM32_CLOCK_PERIPH_MAX)) {
		if ((sys_read32(DT_REG_ADDR(DT_NODELABEL(rcc)) + pclken->bus) & pclken->enr) ==
		    pclken->enr) {
			return CLOCK_CONTROL_STATUS_ON;
		} else {
			return CLOCK_CONTROL_STATUS_OFF;
		}
	}

	return source_is_ready(pclken->bus) ? CLOCK_CONTROL_STATUS_ON : CLOCK_CONTROL_STATUS_OFF;
}

static int stm32_clock_control_configure(const struct device *dev,
					 clock_control_subsys_t sub_system, void *data)
{
	/*
	 * This driver does not program the clock crossbar: kernel clock sources
	 * are selected by the software that sets up the clock tree. STM32
	 * peripheral drivers call clock_control_configure() on their domain clock
	 * entry, so succeed instead of failing their initialization with -ENOSYS.
	 */
	ARG_UNUSED(dev);
	ARG_UNUSED(sub_system);
	ARG_UNUSED(data);

	return 0;
}

static DEVICE_API(clock_control, stm32_clock_control_api) = {
	.on = stm32_clock_control_on,
	.off = stm32_clock_control_off,
	.get_rate = stm32_clock_control_get_subsys_rate,
	.get_status = stm32_clock_control_get_status,
	.configure = stm32_clock_control_configure,
};

static int stm32_clock_control_init(const struct device *dev)
{
	ARG_UNUSED(dev);
	return 0;
}

/**
 * @brief RCC device, note that priority is intentionally set to 1 so
 * that the device init runs just after SOC init
 */
DEVICE_DT_DEFINE(DT_NODELABEL(rcc), stm32_clock_control_init, NULL, NULL, NULL, PRE_KERNEL_1,
		 CONFIG_CLOCK_CONTROL_INIT_PRIORITY, &stm32_clock_control_api);

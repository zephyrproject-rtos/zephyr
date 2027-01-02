/*
 * SPDX-FileCopyrightText: Copyright Michael Hope <michaelh@juju.nz>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/clock_control.h>
#include <zephyr/dt-bindings/clock/ch32v00x-clocks.h>
#include <zephyr/ztest.h>

#include <hal_ch32fun.h>

#define RCC_NODE     DT_NODELABEL(rcc)
#define CLK_SRC_NODE DT_CLOCKS_CTLR(RCC_NODE)
#define RCC_DEVICE   DEVICE_DT_GET(RCC_NODE)

static uint32_t expected_hpre(void)
{
	switch (DT_PROP(RCC_NODE, hb_prescaler)) {
	case 1:
		return RCC_HPRE_DIV1;
	case 2:
		return RCC_HPRE_DIV2;
	case 3:
		return RCC_HPRE_DIV3;
	case 4:
		return RCC_HPRE_DIV4;
	case 5:
		return RCC_HPRE_DIV5;
	case 6:
		return RCC_HPRE_DIV6;
	case 7:
		return RCC_HPRE_DIV7;
	case 8:
		return RCC_HPRE_DIV8;
	case 16:
		return RCC_HPRE_DIV16;
	case 32:
		return RCC_HPRE_DIV32;
	case 64:
		return RCC_HPRE_DIV64;
	case 128:
		return RCC_HPRE_DIV128;
	case 256:
		return RCC_HPRE_DIV256;
	default:
		ztest_test_fail();
		return 0;
	}
}

static uint32_t expected_adcpre(void)
{
	switch (DT_PROP(RCC_NODE, adc_prescaler)) {
	case 2:
		return RCC_ADCPRE_DIV2;
	case 4:
		return RCC_ADCPRE_DIV4;
	case 6:
		return RCC_ADCPRE_DIV6;
	case 8:
		return RCC_ADCPRE_DIV8;
	case 12:
		return RCC_ADCPRE_DIV12;
	case 16:
		return RCC_ADCPRE_DIV16;
	case 24:
		return RCC_ADCPRE_DIV24;
	case 32:
		return RCC_ADCPRE_DIV32;
	case 48:
		return RCC_ADCPRE_DIV48;
	case 64:
		return RCC_ADCPRE_DIV64;
	case 96:
		return RCC_ADCPRE_DIV96;
	case 128:
		return RCC_ADCPRE_DIV128;
	default:
		ztest_test_fail();
		return 0;
	}
}

static uint32_t expected_flash_latency(void)
{
	uint32_t hclk = CONFIG_SYS_CLOCK_HW_CYCLES_PER_SEC;

#if defined(CONFIG_SOC_CH32V003)
	if (hclk <= 24000000U) {
		return FLASH_ACTLR_LATENCY_0;
	} else {
		return FLASH_ACTLR_LATENCY_1;
	}
#elif defined(CONFIG_SOC_CH32V006)
	if (hclk <= 15000000U) {
		return FLASH_ACTLR_LATENCY_0;
	} else if (hclk <= 24000000U) {
		return FLASH_ACTLR_LATENCY_1;
	} else {
		return FLASH_ACTLR_LATENCY_2;
	}
#else
#error "Unsupported CH32V00x SoC for flash latency"
#endif
}

ZTEST(wch_clock_configuration, test_sysclk_source)
{
	uint32_t cfgr0 = RCC->CFGR0;
	uint32_t sws = cfgr0 & RCC_SWS;

#if DT_NODE_HAS_COMPAT(CLK_SRC_NODE, wch_ch32v00x_pll_clock)
	zassert_equal(sws, RCC_SWS_PLL, "Expected SWS PLL, CFGR0=0x%08x", cfgr0);
#elif DT_NODE_HAS_COMPAT(CLK_SRC_NODE, wch_ch32v00x_hse_clock)
	zassert_equal(sws, RCC_SWS_HSE, "Expected SWS HSE, CFGR0=0x%08x", cfgr0);
#elif DT_NODE_HAS_COMPAT(CLK_SRC_NODE, wch_ch32v00x_hsi_clock)
	zassert_equal(sws, RCC_SWS_HSI, "Expected SWS HSI, CFGR0=0x%08x", cfgr0);
#else
#error "Unsupported CH32V00x RCC clock source"
#endif
}

#if DT_NODE_HAS_COMPAT(CLK_SRC_NODE, wch_ch32v00x_pll_clock)
ZTEST(wch_clock_configuration, test_pll_source)
{
	uint32_t cfgr0 = RCC->CFGR0;

#if DT_NODE_HAS_COMPAT(DT_CLOCKS_CTLR(CLK_SRC_NODE), wch_ch32v00x_hse_clock)
	zassert_equal(cfgr0 & RCC_PLLSRC, RCC_PLLSRC_HSE_Mul2,
		      "Expected HSE PLL source, CFGR0=0x%08x", cfgr0);
#elif DT_NODE_HAS_COMPAT(DT_CLOCKS_CTLR(CLK_SRC_NODE), wch_ch32v00x_hsi_clock)
	zassert_equal(cfgr0 & RCC_PLLSRC, RCC_PLLSRC_HSI_Mul2,
		      "Expected HSI PLL source, CFGR0=0x%08x", cfgr0);
#else
#error "Unsupported CH32V00x PLL source"
#endif
}
#endif

ZTEST(wch_clock_configuration, test_hb_prescaler)
{
	uint32_t expected = expected_hpre();

	zassert_equal(RCC->CFGR0 & RCC_HPRE, expected,
		      "hb-prescaler %u: CFGR0 HPRE 0x%x, expected 0x%x",
		      DT_PROP(RCC_NODE, hb_prescaler), RCC->CFGR0 & RCC_HPRE, expected);
}

ZTEST(wch_clock_configuration, test_adc_prescaler)
{
	uint32_t expected = expected_adcpre();

	zassert_equal(RCC->CFGR0 & RCC_ADCPRE, expected,
		      "adc-prescaler %u: CFGR0 ADCPRE 0x%x, expected 0x%x",
		      DT_PROP(RCC_NODE, adc_prescaler), RCC->CFGR0 & RCC_ADCPRE, expected);
}

ZTEST(wch_clock_configuration, test_hclk_freq)
{
	uint32_t rate = 0;
	int err;

	zassert_true(device_is_ready(RCC_DEVICE));

	err = clock_control_get_rate(RCC_DEVICE, (clock_control_subsys_t)CH32V00X_CLOCK_DMA1,
				     &rate);
	zassert_ok(err, "clock_control_get_rate failed: %d", err);
	zassert_equal(rate, CONFIG_SYS_CLOCK_HW_CYCLES_PER_SEC, "Expected HCLK %u, got %u",
		      CONFIG_SYS_CLOCK_HW_CYCLES_PER_SEC, rate);
}

ZTEST(wch_clock_configuration, test_flash_latency)
{
	uint32_t actlr = FLASH->ACTLR;
	uint32_t expected = expected_flash_latency();

	zassert_equal(actlr & FLASH_ACTLR_LATENCY, expected,
		      "HCLK %u: FLASH ACTLR latency 0x%x, expected 0x%x",
		      CONFIG_SYS_CLOCK_HW_CYCLES_PER_SEC, actlr & FLASH_ACTLR_LATENCY, expected);
}

ZTEST(wch_clock_configuration, test_bus_rates)
{
	static const uint32_t clocks[] = {
		CH32V00X_CLOCK_I2C1,   /* PB1 */
		CH32V00X_CLOCK_USART1, /* PB2 */
	};

	for (size_t i = 0; i < ARRAY_SIZE(clocks); i++) {
		uint32_t rate = 0;

		zassert_ok(clock_control_get_rate(RCC_DEVICE, (clock_control_subsys_t)clocks[i],
						  &rate));
		zassert_equal(rate, CONFIG_SYS_CLOCK_HW_CYCLES_PER_SEC,
			      "Expected rate %u for clock 0x%x, got %u",
			      CONFIG_SYS_CLOCK_HW_CYCLES_PER_SEC, clocks[i], rate);
	}
}

ZTEST(wch_clock_configuration, test_adc_rate)
{
	uint32_t rate = 0;
	uint32_t expected = CONFIG_SYS_CLOCK_HW_CYCLES_PER_SEC / DT_PROP(RCC_NODE, adc_prescaler);

	zassert_ok(clock_control_get_rate(RCC_DEVICE, (clock_control_subsys_t)CH32V00X_CLOCK_ADC1,
					  &rate));
	zassert_equal(rate, expected, "Expected ADC rate %u, got %u", expected, rate);
}

ZTEST(wch_clock_configuration, test_clock_enable)
{
	static const struct {
		uint32_t clock_id;
		volatile uint32_t *reg;
		uint32_t bit;
	} cases[] = {
		{CH32V00X_CLOCK_DMA1, &RCC->AHBPCENR, 0},
		{CH32V00X_CLOCK_TIM2, &RCC->APB1PCENR, 0},
		{CH32V00X_CLOCK_USART2, &RCC->APB2PCENR, 13},
	};

	for (size_t i = 0; i < ARRAY_SIZE(cases); i++) {
		zassert_false(*cases[i].reg & BIT(cases[i].bit), "clock 0x%x enabled before test",
			      cases[i].clock_id);
		zassert_ok(clock_control_on(RCC_DEVICE, (clock_control_subsys_t)cases[i].clock_id));
		zassert_true(*cases[i].reg & BIT(cases[i].bit), "clock 0x%x not enabled",
			     cases[i].clock_id);
	}
}

ZTEST_SUITE(wch_clock_configuration, NULL, NULL, NULL, NULL, NULL);

/*
 *
 * Copyright (c) 2019 Linaro Limited.
 * Copyright (c) 2020 Jeremy LOCHE
 * Copyright (c) 2021 Electrolance Solutions
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <soc.h>
#include <stm32_bitops.h>
#include <stm32_ll_bus.h>
#include <stm32_ll_pwr.h>
#include <stm32_ll_rcc.h>
#include <stm32_ll_utils.h>
#include <zephyr/arch/cpu.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/sys/util.h>
#include <zephyr/drivers/clock_control/stm32_clock_control.h>
#include <stm32_backup_domain.h>
#include <stm32_hsem.h>

#include "clock_stm32_flash_latency.h"

/* Power supply / regulator configuration node */
#define PWRC_NODE DT_INST(0, st_stm32h7_pwr)

/* Dummy value to use automatic voltage scale selection */
#define VOLTAGE_SCALE_AUTO_HIGHEST 0xFFFFFFFFu

#define SELECTED_VOLTAGE_SCALE DT_PROP_OR(PWRC_NODE, voltage_scale, VOLTAGE_SCALE_AUTO_HIGHEST)

/* Macros to fill up prescaler values */
#if defined(CONFIG_SOC_SERIES_STM32H7RSX)
#define hsi_divider(v) CONCAT(LL_RCC_HSI_DIV_, v)
#else
#define hsi_divider(v) CONCAT(LL_RCC_HSI_DIV, v)
#endif

#define sysclk_prescaler(v) CONCAT(LL_RCC_SYSCLK_DIV_, v)
#define ahb_prescaler(v) CONCAT(LL_RCC_AHB_DIV_, v)
#define apb1_prescaler(v) CONCAT(LL_RCC_APB1_DIV_, v)
#define apb2_prescaler(v) CONCAT(LL_RCC_APB2_DIV_, v)
#define apb3_prescaler(v) CONCAT(LL_RCC_APB3_DIV_, v)
#define apb4_prescaler(v) CONCAT(LL_RCC_APB4_DIV_, v)
#define apb5_prescaler(v) CONCAT(LL_RCC_APB5_DIV_, v)

/* VCOH frequency range */
#define VCOH_MIN_FREQ DT_PROP_BY_IDX(STM32_CLOCK_CONTROL_NODE, st_vcoh_frequency_range, 0)
#define VCOH_MAX_FREQ DT_PROP_BY_IDX(STM32_CLOCK_CONTROL_NODE, st_vcoh_frequency_range, 1)

/* PLLx fractional ratio is 2^13 */
#define PLL_FRACN_DIVISOR 8192

/* Given source clock and dividers, compute the output frequency of PLLx_P */
#define PLLX_VCO_FREQ(pllsrc_freq, divm, divn, fracn) \
	((((pllsrc_freq) / (divm)) * (((divn) * PLL_FRACN_DIVISOR) + (fracn))) / PLL_FRACN_DIVISOR)

#define PLLX_OUT_FREQ(pllsrc_freq, divm, divn, fracn, out_div) \
	(PLLX_VCO_FREQ((pllsrc_freq), (divm), (divn), (fracn)) / (out_div))

/* Macro to check for clock feasibility */
/* It is Cortex M7's responsibility to setup clock tree */
/* This check should only be performed for the M7 core code */
#ifdef CONFIG_CPU_CORTEX_M7

/* Choose PLL SRC : same source for all the PLL */
#if defined(STM32_PLL_SRC_HSI) || defined(STM32_PLL2_SRC_HSI) || defined(STM32_PLL3_SRC_HSI)
#define PLLSRC_FREQ  ((STM32_HSI_FREQ)/(STM32_HSI_DIVISOR))
#endif

#if defined(STM32_PLL_SRC_CSI) || defined(STM32_PLL2_SRC_CSI) || defined(STM32_PLL3_SRC_CSI)
#if !defined(PLLSRC_FREQ)
#define PLLSRC_FREQ  STM32_CSI_FREQ
#else
#error "All PLLs must have the same clock source"
#endif
#endif

#if defined(STM32_PLL_SRC_HSE) || defined(STM32_PLL2_SRC_HSE) || defined(STM32_PLL3_SRC_HSE)
#if !defined(PLLSRC_FREQ)
#define PLLSRC_FREQ  STM32_HSE_FREQ
#else
#error "All PLLs must have the same clock source"
#endif
#endif

#if !defined(PLLSRC_FREQ)
#define PLLSRC_FREQ  0
#endif

/* PLL P output frequency value */
#define PLLP_VALUE \
	PLLX_OUT_FREQ(PLLSRC_FREQ, STM32_PLL_M_DIVISOR, STM32_PLL_N_MULTIPLIER, \
		      STM32_PLL_FRACN_VALUE, STM32_PLL_P_DIVISOR)

/* SYSCLKSRC before the D1CPRE prescaler */
#if defined(STM32_SYSCLK_SRC_PLL)
#define SYSCLKSRC_FREQ	PLLP_VALUE
#elif defined(STM32_SYSCLK_SRC_HSI)
#define SYSCLKSRC_FREQ	((STM32_HSI_FREQ)/(STM32_HSI_DIVISOR))
#elif defined(STM32_SYSCLK_SRC_CSI)
#define SYSCLKSRC_FREQ	STM32_CSI_FREQ
#elif defined(STM32_SYSCLK_SRC_HSE)
#define SYSCLKSRC_FREQ	STM32_HSE_FREQ
#endif

/* ARM Sys CPU Clock before HPRE prescaler */
#if defined(CONFIG_SOC_SERIES_STM32H7RSX)
#define SYSCLK_FREQ	((SYSCLKSRC_FREQ)/(STM32_D1CPRE))
#define AHB_FREQ	((SYSCLK_FREQ)/(STM32_HPRE))
#define APB1_FREQ	((AHB_FREQ)/(STM32_PPRE1))
#define APB2_FREQ	((AHB_FREQ)/(STM32_PPRE2))
#define APB4_FREQ	((AHB_FREQ)/(STM32_PPRE4))
#define APB5_FREQ	((AHB_FREQ)/(STM32_PPRE5))
#else
#define SYSCLK_FREQ	((SYSCLKSRC_FREQ)/(STM32_D1CPRE))
#define AHB_FREQ	((SYSCLK_FREQ)/(STM32_HPRE))
#define APB1_FREQ	((AHB_FREQ)/(STM32_D2PPRE1))
#define APB2_FREQ	((AHB_FREQ)/(STM32_D2PPRE2))
#define APB3_FREQ	((AHB_FREQ)/(STM32_D1PPRE))
#define APB4_FREQ	((AHB_FREQ)/(STM32_D3PPRE))
#endif /* CONFIG_SOC_SERIES_STM32H7RSX */

/* Datasheet maximum frequency definitions */
#if defined(CONFIG_SOC_STM32H742XX) || defined(CONFIG_SOC_STM32H743XX) ||\
	defined(CONFIG_SOC_STM32H745XX_M7) || defined(CONFIG_SOC_STM32H745XX_M4) ||\
	defined(CONFIG_SOC_STM32H747XX_M7) || defined(CONFIG_SOC_STM32H747XX_M4) ||\
	defined(CONFIG_SOC_STM32H750XX) ||\
	defined(CONFIG_SOC_STM32H753XX) ||\
	defined(CONFIG_SOC_STM32H755XX_M7) || defined(CONFIG_SOC_STM32H755XX_M4) ||\
	defined(CONFIG_SOC_STM32H757XX_M7) || defined(CONFIG_SOC_STM32H757XX_M4)
/* All h7 SoC with maximum 480MHz SYSCLK */
#define SYSCLK_FREQ_MAX		480000000UL
#define AHB_FREQ_MAX		240000000UL
#define APBx_FREQ_MAX		120000000UL
#define VOS_CPU_FREQ_LIMITS_MHZ 480U, 400U, 300U, 200U
#define VOS_AHB_FREQ_LIMITS_MHZ 240U, 200U, 150U, 100U
#elif defined(CONFIG_SOC_STM32H723XX) ||\
	  defined(CONFIG_SOC_STM32H725XX) ||\
	  defined(CONFIG_SOC_STM32H730XX) || defined(CONFIG_SOC_STM32H730XXQ) ||\
	  defined(CONFIG_SOC_STM32H735XX)
/* All h7 SoC with maximum 550MHz SYSCLK */
#define SYSCLK_FREQ_MAX		550000000UL
#define AHB_FREQ_MAX		275000000UL
#define APBx_FREQ_MAX		137500000UL
#define VOS_CPU_FREQ_LIMITS_MHZ 550U, 400U, 300U, 170U
#define VOS_AHB_FREQ_LIMITS_MHZ 275U, 200U, 150U, 85U /* DS13313 Table 12 */
#elif defined(CONFIG_SOC_STM32H7A3XX) || defined(CONFIG_SOC_STM32H7A3XXQ) ||\
	  defined(CONFIG_SOC_STM32H7B0XX) || defined(CONFIG_SOC_STM32H7B0XXQ) ||\
	  defined(CONFIG_SOC_STM32H7B3XX) || defined(CONFIG_SOC_STM32H7B3XXQ)
#define SYSCLK_FREQ_MAX		280000000UL
#define AHB_FREQ_MAX		280000000UL
#define APBx_FREQ_MAX		140000000UL
#define VOS_CPU_FREQ_LIMITS_MHZ 280U, 225U, 160U, 88U
#define VOS_AHB_FREQ_LIMITS_MHZ 280U, 225U, 160U, 88U
#elif defined(CONFIG_SOC_SERIES_STM32H7RSX)
/* All h7RS SoC with maximum 600MHz SYSCLK (refer to Datasheet DS14359 rev 4) */
#define SYSCLK_FREQ_MAX		600000000UL
#define AHB_FREQ_MAX		300000000UL
#define APBx_FREQ_MAX		150000000UL
/* VOS selection is unsupported on H7RSx */
#else
/* Default: All h7 SoC with maximum 280MHz SYSCLK */
#define SYSCLK_FREQ_MAX		280000000UL
#define AHB_FREQ_MAX		140000000UL
#define APBx_FREQ_MAX		70000000UL
/* There are no other H7 SoCs than A3xx, B0xx and B3xx that have maximum CPU
 * frequency of 280 MHz (source:
 * https://www.st.com/en/microcontrollers-microprocessors/stm32h7-series/products.html).
 * No valid device should ever choose this block. Leave VOS limits undefined.
 */
#endif

#if SYSCLK_FREQ > SYSCLK_FREQ_MAX
#error "SYSCLK frequency is too high!"
#endif
#if AHB_FREQ > AHB_FREQ_MAX
#error "AHB frequency is too high!"
#endif
#if APB1_FREQ > APBx_FREQ_MAX
#error "APB1 frequency is too high!"
#endif
#if APB2_FREQ > APBx_FREQ_MAX
#error "APB2 frequency is too high!"
#endif
#if APB3_FREQ > APBx_FREQ_MAX
#error "APB3 frequency is too high!"
#endif
#if APB4_FREQ > APBx_FREQ_MAX
#error "APB4 frequency is too high!"
#endif

/* end of clock feasibility check */
#endif /* CONFIG_CPU_CORTEX_M7 */


#if defined(CONFIG_CPU_CORTEX_M7)
#if STM32_D1CPRE > 1
/*
 * D1CPRE prescaler allows to set a HCLK frequency lower than SYSCLK frequency.
 * Though, zephyr doesn't make a difference today between these two clocks.
 * So, changing this prescaler is not allowed until it is made possible to
 * use them independently in zephyr clock subsystem.
 */
#error "D1CPRE prescaler can't be higher than 1"
#endif
#endif /* CONFIG_CPU_CORTEX_M7 */

/* Sleep mode clock enable (LPENR) register matching a bus clock enable register */
static mem_addr_t stm32h7_bus_lpen_reg(uint32_t bus)
{
#if defined(CONFIG_SOC_SERIES_STM32H7RSX)
	/* AHB3 and APB5 LPENR registers do not follow the common offset */
	if (bus == STM32_CLOCK_BUS_AHB3) {
		return DT_REG_ADDR(DT_NODELABEL(rcc)) + offsetof(RCC_TypeDef, AHB3LPENR);
	}
	if (bus == STM32_CLOCK_BUS_APB5) {
		return DT_REG_ADDR(DT_NODELABEL(rcc)) + offsetof(RCC_TypeDef, APB5LPENR);
	}
#endif

	return DT_REG_ADDR(DT_NODELABEL(rcc)) + bus +
	       (offsetof(RCC_TypeDef, AHB1LPENR) - offsetof(RCC_TypeDef, AHB1ENR));
}

#if IS_ENABLED(STM32_PLL_P_ENABLED)
BUILD_ASSERT(((STM32_PLL_P_DIVISOR == 1) || (STM32_PLL_P_DIVISOR % 2) == 0),
	     "STM32H7/H7RS PLL1 DIVP divisor factor must be 1 or even");
#endif /* STM32_PLL_P_ENABLED */

#if defined(SYSCFG_PWRCR_ODEN)
#define DEFAULT_VOS_SCALE                                                                          \
	(DT_ENUM_HAS_VALUE(PWRC_NODE, power_supply, ldo) ||                                        \
			 DT_ENUM_HAS_VALUE(PWRC_NODE, power_supply, smps_ldo) ||                   \
			 DT_ENUM_HAS_VALUE(PWRC_NODE, power_supply, smps_ext_ldo)                  \
		 ? 0                                                                               \
		 : 1)
#else
#define DEFAULT_VOS_SCALE 0
#endif

#if defined(VOS_CPU_FREQ_LIMITS_MHZ) && !defined(CONFIG_CPU_CORTEX_M4)
/* Asserts fSYSCLK <= `freq_mhz` if `vos` is selected on PWR node */
#define ASSERT_VALID_VOS_CPU_FREQ(vos, freq_mhz)                                                   \
	BUILD_ASSERT(DT_PROP_OR(PWRC_NODE, voltage_scale, DEFAULT_VOS_SCALE) != (vos) ||           \
			     CONFIG_SYS_CLOCK_HW_CYCLES_PER_SEC <= MHZ(freq_mhz),                  \
		     "Maximal system clock frequency in voltage scale " #vos " is " #freq_mhz      \
		     " MHz.");

FOR_EACH_IDX(ASSERT_VALID_VOS_CPU_FREQ, (;), VOS_CPU_FREQ_LIMITS_MHZ)
	;
#endif

#if defined(VOS_AHB_FREQ_LIMITS_MHZ) && !defined(CONFIG_CPU_CORTEX_M4)
#define ASSERT_VALID_VOS_AHB_FREQ(vos, freq_mhz)                                                   \
	BUILD_ASSERT(DT_PROP_OR(PWRC_NODE, voltage_scale, DEFAULT_VOS_SCALE) != (vos) ||           \
			     (CONFIG_SYS_CLOCK_HW_CYCLES_PER_SEC / STM32_HPRE) <= MHZ(freq_mhz),   \
		     "Maximal AHB bus frequency in voltage scale " #vos " is " #freq_mhz " MHz.");

FOR_EACH_IDX(ASSERT_VALID_VOS_AHB_FREQ, (;), VOS_AHB_FREQ_LIMITS_MHZ)
	;
#endif

#if defined(SYSCFG_PWRCR_ODEN)
#if !DT_ENUM_HAS_VALUE(PWRC_NODE, power_supply, ldo) &&                                            \
	!DT_ENUM_HAS_VALUE(PWRC_NODE, power_supply, smps_ldo) &&                                   \
	!DT_ENUM_HAS_VALUE(PWRC_NODE, power_supply, smps_ext_ldo)
BUILD_ASSERT(DT_PROP_OR(PWRC_NODE, voltage_scale, 1) != 0,
	     "VOS0 is only valid when Vcore is generated by the LDO. "
	     "Other supply modes are limited to VOS1.");
#endif
#endif

static uint32_t get_bus_clock(uint32_t clock, uint32_t prescaler)
{
	return clock / prescaler;
}

__unused
static uint32_t get_pllout_frequency(uint32_t pllsrc_freq,
				     unsigned int pllm_div,
				     unsigned int plln_mul,
				     unsigned int plln_frac,
				     unsigned int pllout_div)
{
	uint64_t plln_mul_u64 = plln_mul;

	__ASSERT_NO_MSG(pllm_div != 0 && pllout_div != 0);

	return PLLX_OUT_FREQ(pllsrc_freq, pllm_div, plln_mul_u64, plln_frac, pllout_div);
}

__unused
static uint32_t get_pllsrc_frequency(void)
{
/* M4 is not expected to call this function */
#ifdef CONFIG_CPU_CORTEX_M7
	return PLLSRC_FREQ;
#else
	return 0;
#endif
}

__unused
static uint32_t get_startup_hclk_frequency(void)
{
	uint32_t sysclk = 0;

	switch (LL_RCC_GetSysClkSource()) {
	case LL_RCC_SYS_CLKSOURCE_STATUS_CSI:
		sysclk = STM32_CSI_FREQ;
		break;
	case LL_RCC_SYS_CLKSOURCE_STATUS_HSI:
		/* Use HAL define instead of STM32_HSI_FREQ, which can be 0 when node is disabled */
		sysclk = HSI_VALUE;
		break;
	case LL_RCC_SYS_CLKSOURCE_STATUS_HSE:
		sysclk = STM32_HSE_FREQ;
		break;
	case LL_RCC_SYS_CLKSOURCE_STATUS_PLL1:
#ifdef CONFIG_BOOTLOADER_MCUBOOT
		/* When using a bootloader, we can't rely on the #define values as the bootloader
		 * may have configured the clock tree differently. Instead, we must read the actual
		 * clock configuration from the RCC registers to determine the current HCLK
		 * frequency.
		 */
		return HAL_RCC_GetHCLKFreq();
#else
		sysclk = get_pllsrc_frequency();
		break;
#endif
	default:
		__ASSERT(0, "Unexpected startup freq");
		return 0;
	}

	return sysclk / STM32_HPRE;
}

static uint32_t get_sysclk_frequency(void)
{
#if defined(STM32_SYSCLK_SRC_PLL)
	return get_pllout_frequency(get_pllsrc_frequency(),
				    STM32_PLL_M_DIVISOR,
				    STM32_PLL_N_MULTIPLIER,
				    STM32_PLL_FRACN_VALUE,
				    STM32_PLL_P_DIVISOR);
#elif defined(STM32_SYSCLK_SRC_CSI)
	return STM32_CSI_FREQ;
#elif defined(STM32_SYSCLK_SRC_HSE)
	return STM32_HSE_FREQ;
#elif defined(STM32_SYSCLK_SRC_HSI)
	return STM32_HSI_FREQ;
#else
	__ASSERT(0, "No SYSCLK Source configured");
	return 0;
#endif
}

#if !defined(CONFIG_CPU_CORTEX_M4)

#if !defined(CONFIG_SOC_SERIES_STM32H7RSX)
static uint32_t vos_reg_val_get(uint32_t scale)
{
	switch (scale) {
	case 1:
		return PWR_REGULATOR_VOLTAGE_SCALE1;
	case 2:
		return PWR_REGULATOR_VOLTAGE_SCALE2;
	case 3:
		return PWR_REGULATOR_VOLTAGE_SCALE3;
	default:
		return PWR_REGULATOR_VOLTAGE_SCALE0;
	}
}
#endif

static int32_t activate_vos0(void)
{
#if defined(CONFIG_SOC_SERIES_STM32H7RSX)
	/* VOS0 is always safe to use on STM32H7RS */
	LL_PWR_SetRegulVoltageScaling(LL_PWR_REGU_VOLTAGE_SCALE0);
	while (LL_PWR_IsActiveFlag_VOSRDY() == 0) {
	}
#elif defined(SYSCFG_PWRCR_ODEN)
	/*
	 * On STM32H74x/H75x lines, VOS0 is the overdrive scale entered by
	 * setting SYSCFG_PWRCR.ODEN, and is only valid when Vcore is generated
	 * by the LDO (H7 Data Sheets; stm32h7xx_hal_pwr.h). Other supply modes
	 * (e.g. SMPS-direct, LDO off) are limited to VOS1.
	 */
	if (DT_ENUM_HAS_VALUE(PWRC_NODE, power_supply, ldo) ||
	    DT_ENUM_HAS_VALUE(PWRC_NODE, power_supply, smps_ldo) ||
	    DT_ENUM_HAS_VALUE(PWRC_NODE, power_supply, smps_ext_ldo)) {
		__HAL_PWR_VOLTAGESCALING_CONFIG(PWR_REGULATOR_VOLTAGE_SCALE0);
	} else {
		__HAL_PWR_VOLTAGESCALING_CONFIG(PWR_REGULATOR_VOLTAGE_SCALE1);
	}

	while (LL_PWR_IsActiveFlag_VOS() == 0) {
	}
#else
	/* On other STM32H7 lines VOS0 does not use ODEN and is always safe */
	__HAL_PWR_VOLTAGESCALING_CONFIG(PWR_REGULATOR_VOLTAGE_SCALE0);
	while (LL_PWR_IsActiveFlag_VOS() == 0) {
	}
#endif

#if defined(FLASH_OPTSR2_CPUFREQ_BOOST)
	/* Above 520MHz, VOS0 voltage scale also requires OptionByte CPUFREQ_BOOST to be set */
	if ((CONFIG_SYS_CLOCK_HW_CYCLES_PER_SEC > MHZ(520)) &&
		(stm32_reg_read_bits(&FLASH->OPTSR2_PRG, FLASH_OPTSR2_CPUFREQ_BOOST)) !=
			FLASH_OPTSR2_CPUFREQ_BOOST) {
		__ASSERT(0, "CPU freq above 520MHz requires CPUFREQ_BOOST Option Byte");
		return -ENOTSUP;
	}
#endif

	return 0;
}

static int32_t set_regulator_vos(uint32_t scale)
{
	if ((scale == VOLTAGE_SCALE_AUTO_HIGHEST) || (scale == 0)) {
		return activate_vos0();
	}

#if !defined(CONFIG_SOC_SERIES_STM32H7RSX)
	__HAL_PWR_VOLTAGESCALING_CONFIG(vos_reg_val_get(scale));
	while (LL_PWR_IsActiveFlag_VOS() == 0) {
	}
#endif
	return 0;
}

static bool is_current_vos_higher_than(uint32_t scale)
{
#if defined(SYSCFG_PWRCR_ODEN)
	bool oden = (SYSCFG->PWRCR & SYSCFG_PWRCR_ODEN) != 0U;
#endif

	switch (LL_PWR_GetRegulVoltageScaling()) {
	case LL_PWR_REGU_VOLTAGE_SCALE1:
#if defined(SYSCFG_PWRCR_ODEN)
		/* LL_PWR_REGU_VOLTAGE_SCALE0 and LL_PWR_REGU_VOLTAGE_SCALE1
		 * have identical values. Use ODEN to tell them apart
		 */
		return (scale > 1 && !oden) || (scale > 0 && oden);
#else
		return scale > 1;
#endif

#if !defined(CONFIG_SOC_SERIES_STM32H7RSX)
	case LL_PWR_REGU_VOLTAGE_SCALE2:
		return scale > 2;
	case LL_PWR_REGU_VOLTAGE_SCALE3:
		return false; /* This is the lowest VOS */
#endif
	default:
		return scale > 0;
	}
}

__maybe_unused
static int get_vco_parameters(uint32_t ref_ck, uint32_t target_vco_ck,
			      uint32_t *inrange, uint32_t *vcosel)
{
	/*
	 * Some constraints are consistent across all lines of STM32H7 SoCs:
	 * - In VCOL mode: 1 MHz <= ref_ck <= 2 MHz, 150 MHz <= vco_ck <= 420 MHz
	 * - In VCOH mode: 2 MHz <= ref_ck <= 16 MHz
	 *
	 * Constraints on vco_ck when operating in VCOH mode vary depending on the
	 * product line and are taken from DT. Refer to figure "PLL block diagram"
	 * or section "PLL description" of RM0399, RM0433, RM0455, RM0468 and RM0477
	 * for more details.
	 */
	const bool vcol_input_ok = IN_RANGE(ref_ck, MHZ(1), MHZ(2));
	const bool vcol_output_ok = IN_RANGE(target_vco_ck, MHZ(150), MHZ(420));

	const bool vcoh_input_ok = IN_RANGE(ref_ck, MHZ(2), MHZ(16));
	const bool vcoh_output_ok = IN_RANGE(target_vco_ck, VCOH_MIN_FREQ, VCOH_MAX_FREQ);

	if (vcol_input_ok && vcol_output_ok) {
		/* Prefer VCOL if possible (lower power consumption) */
		*vcosel = LL_RCC_PLLVCORANGE_MEDIUM;
		*inrange = LL_RCC_PLLINPUTRANGE_1_2;
	} else if (vcoh_input_ok && vcoh_output_ok) {
		/* Otherwise, use VCOH if the configuration is achievable */
		*vcosel = LL_RCC_PLLVCORANGE_WIDE;

		if (IN_RANGE(ref_ck, MHZ(2), MHZ(4))) {
			*inrange = LL_RCC_PLLINPUTRANGE_2_4;
		} else if (IN_RANGE(ref_ck, MHZ(4), MHZ(8))) {
			*inrange = LL_RCC_PLLINPUTRANGE_4_8;
		} else { /* 8 MHz < ref_ck <= 16 MHz */
			*inrange = LL_RCC_PLLINPUTRANGE_8_16;
		}
	} else {
		/* Illegal clock configuration for this hardware */
		return -ERANGE;
	}

	return 0;
}

#endif /* ! CONFIG_CPU_CORTEX_M4 */

/** @brief Verifies clock is part of active clock configuration */
int enabled_clock(uint32_t src_clk)
{

	if ((src_clk == STM32_SRC_SYSCLK) ||
	    ((src_clk == STM32_SRC_CKPER) && IS_ENABLED(STM32_CKPER_ENABLED)) ||
	    ((src_clk == STM32_SRC_HSE) && IS_ENABLED(STM32_HSE_ENABLED)) ||
	    ((src_clk == STM32_SRC_HSI_KER) && IS_ENABLED(STM32_HSI_ENABLED)) ||
	    ((src_clk == STM32_SRC_CSI_KER) && IS_ENABLED(STM32_CSI_ENABLED)) ||
	    ((src_clk == STM32_SRC_HSI48) && IS_ENABLED(STM32_HSI48_ENABLED)) ||
	    ((src_clk == STM32_SRC_LSE) && IS_ENABLED(STM32_LSE_ENABLED)) ||
	    ((src_clk == STM32_SRC_LSI) && IS_ENABLED(STM32_LSI_ENABLED)) ||
	    ((src_clk == STM32_SRC_PLL1_P) && IS_ENABLED(STM32_PLL_P_ENABLED)) ||
	    ((src_clk == STM32_SRC_PLL1_Q) && IS_ENABLED(STM32_PLL_Q_ENABLED)) ||
	    ((src_clk == STM32_SRC_PLL1_R) && IS_ENABLED(STM32_PLL_R_ENABLED)) ||
	    ((src_clk == STM32_SRC_PLL2_P) && IS_ENABLED(STM32_PLL2_P_ENABLED)) ||
	    ((src_clk == STM32_SRC_PLL2_Q) && IS_ENABLED(STM32_PLL2_Q_ENABLED)) ||
	    ((src_clk == STM32_SRC_PLL2_R) && IS_ENABLED(STM32_PLL2_R_ENABLED)) ||
	    ((src_clk == STM32_SRC_PLL3_P) && IS_ENABLED(STM32_PLL3_P_ENABLED)) ||
	    ((src_clk == STM32_SRC_PLL3_Q) && IS_ENABLED(STM32_PLL3_Q_ENABLED)) ||
	    (src_clk == STM32_SRC_TIMPCLK1) ||
	    (src_clk == STM32_SRC_TIMPCLK2) ||
	    (src_clk == STM32_SRC_PCLK1) ||
	    (src_clk == STM32_SRC_PCLK2) ||
	    (src_clk == STM32_SRC_PCLK4) ||
	    (src_clk == STM32_SRC_HCLK3) ||
#if !defined(CONFIG_SOC_SERIES_STM32H7RSX)
	    (src_clk == STM32_SRC_PCLK3) ||
#else
	    (src_clk == STM32_SRC_HCLK1) ||
	    (src_clk == STM32_SRC_HCLK2) ||
	    (src_clk == STM32_SRC_HCLK4) ||
	    (src_clk == STM32_SRC_HCLK5) ||
	    (src_clk == STM32_SRC_PCLK5) ||
	    ((src_clk == STM32_SRC_PLL2_S) && IS_ENABLED(STM32_PLL2_S_ENABLED)) ||
	    ((src_clk == STM32_SRC_PLL2_T) && IS_ENABLED(STM32_PLL2_T_ENABLED)) ||
	    ((src_clk == STM32_SRC_PLL3_S) && IS_ENABLED(STM32_PLL3_S_ENABLED)) ||
#endif
	    ((src_clk == STM32_SRC_PLL3_R) && IS_ENABLED(STM32_PLL3_R_ENABLED))) {
		return 0;
	}

	return -ENOTSUP;
}

static int stm32_clock_control_configure(const struct device *dev,
					 clock_control_subsys_t sub_system, void *data);

static int stm32_clock_control_on(const struct device *dev, clock_control_subsys_t sub_system)
{
	struct stm32_pclken *pclken = (struct stm32_pclken *)(sub_system);
	volatile int temp;

	if (!IN_RANGE(pclken->bus, STM32_PERIPH_BUS_MIN, STM32_PERIPH_BUS_MAX)) {
		/* Source selection entry: apply it instead of toggling a gate */
		return stm32_clock_control_configure(dev, sub_system, NULL);
	}

	z_stm32_hsem_lock(CFG_HW_RCC_SEMID, HSEM_LOCK_DEFAULT_RETRY);

	sys_set_bits(DT_REG_ADDR(DT_NODELABEL(rcc)) + pclken->bus, pclken->enr);
	/* Keep the clock running in CSleep, whatever the LPENR value found at boot */
	sys_set_bits(stm32h7_bus_lpen_reg(pclken->bus), pclken->enr);
	/* Delay after enabling the clock, to allow it to become active.
	 * See RM0433 8.5.10 "Clock enabling delays"
	 */
	temp = sys_read32(DT_REG_ADDR(DT_NODELABEL(rcc)) + pclken->bus);
	(void)temp;

	z_stm32_hsem_unlock(CFG_HW_RCC_SEMID);

	return 0;
}

static int stm32_clock_control_off(const struct device *dev, clock_control_subsys_t sub_system)
{
	struct stm32_pclken *pclken = (struct stm32_pclken *)(sub_system);

	ARG_UNUSED(dev);

	if (!IN_RANGE(pclken->bus, STM32_PERIPH_BUS_MIN, STM32_PERIPH_BUS_MAX)) {
		/* Attempt to toggle a wrong periph clock bit */
		return -ENOTSUP;
	}

	z_stm32_hsem_lock(CFG_HW_RCC_SEMID, HSEM_LOCK_DEFAULT_RETRY);

	sys_clear_bits(DT_REG_ADDR(DT_NODELABEL(rcc)) + pclken->bus, pclken->enr);
	sys_clear_bits(stm32h7_bus_lpen_reg(pclken->bus), pclken->enr);

	z_stm32_hsem_unlock(CFG_HW_RCC_SEMID);

	return 0;
}

static int stm32_clock_control_configure(const struct device *dev,
					 clock_control_subsys_t sub_system,
					 void *data)
{
	struct stm32_pclken *pclken = (struct stm32_pclken *)(sub_system);
	uint32_t enr = pclken->enr;
	uint32_t reg = STM32_DT_CLKSEL_REG_GET(enr);
	uint32_t shift = STM32_DT_CLKSEL_SHIFT_GET(enr);
	int err;

	ARG_UNUSED(dev);
	ARG_UNUSED(data);

	err = enabled_clock(pclken->bus);
	if (err < 0) {
		/* Attempt to configure a src clock not available or not valid */
		return err;
	}

	if (pclken->enr == NO_SEL) {
		/* Domain clock is fixed. Nothing to set. Exit */
		return 0;
	}

	z_stm32_hsem_lock(CFG_HW_RCC_SEMID, HSEM_LOCK_DEFAULT_RETRY);

	stm32_reg_modify_bits((uint32_t *)(DT_REG_ADDR(DT_NODELABEL(rcc)) + reg),
			      STM32_DT_CLKSEL_MASK_GET(enr) << shift,
			      STM32_DT_CLKSEL_VAL_GET(enr) << shift);

	z_stm32_hsem_unlock(CFG_HW_RCC_SEMID);

	return 0;
}

static int stm32_clock_control_get_subsys_rate(const struct device *clock,
					       clock_control_subsys_t sub_system,
					       uint32_t *rate)
{
	struct stm32_pclken *pclken = (struct stm32_pclken *)(sub_system);
	/*
	 * Get AHB Clock (= SystemCoreClock = SYSCLK/prescaler)
	 * SystemCoreClock is preferred to CONFIG_SYS_CLOCK_HW_CYCLES_PER_SEC
	 * since it will be updated after clock configuration and hence
	 * more likely to contain actual clock speed
	 */
#if defined(CONFIG_CPU_CORTEX_M4)
	uint32_t ahb_clock = SystemCoreClock;
#else
	uint32_t ahb_clock = get_bus_clock(SystemCoreClock, STM32_HPRE);
#endif
#if defined(CONFIG_SOC_SERIES_STM32H7RSX)
	uint32_t apb1_clock = get_bus_clock(ahb_clock, STM32_PPRE1);
	uint32_t apb2_clock = get_bus_clock(ahb_clock, STM32_PPRE2);
	uint32_t apb4_clock = get_bus_clock(ahb_clock, STM32_PPRE4);
	uint32_t apb5_clock = get_bus_clock(ahb_clock, STM32_PPRE5);
#else
	uint32_t apb1_clock = get_bus_clock(ahb_clock, STM32_D2PPRE1);
	uint32_t apb2_clock = get_bus_clock(ahb_clock, STM32_D2PPRE2);
	uint32_t apb3_clock = get_bus_clock(ahb_clock, STM32_D1PPRE);
	uint32_t apb4_clock = get_bus_clock(ahb_clock, STM32_D3PPRE);
#endif

	ARG_UNUSED(clock);

	switch (pclken->bus) {
	case STM32_CLOCK_BUS_AHB1:
	case STM32_CLOCK_BUS_AHB2:
	case STM32_CLOCK_BUS_AHB3:
	case STM32_CLOCK_BUS_AHB4:
	/* HCLKn is a possible source clock for some peripherals */
	case STM32_SRC_HCLK3:
#if defined(CONFIG_SOC_SERIES_STM32H7RSX)
	case STM32_SRC_HCLK1:
	case STM32_SRC_HCLK2:
	case STM32_SRC_HCLK4:
	case STM32_SRC_HCLK5:
#endif /* CONFIG_SOC_SERIES_STM32H7RSX */
		*rate = ahb_clock;
		break;
	case STM32_CLOCK_BUS_APB1:
	case STM32_CLOCK_BUS_APB1_2:
	/* PCLK1 is a possible source clock for some peripherals */
	case STM32_SRC_PCLK1:
		*rate = apb1_clock;
		break;
	case STM32_CLOCK_BUS_APB2:
	/* PCLK2 is a possible source clock for some peripherals */
	case STM32_SRC_PCLK2:
		*rate = apb2_clock;
		break;
#if !defined(CONFIG_SOC_SERIES_STM32H7RSX)
	case STM32_CLOCK_BUS_APB3:
	/* PCLK3 is a possible source clock for some peripherals */
	case STM32_SRC_PCLK3:
		*rate = apb3_clock;
		break;
#endif /* !CONFIG_SOC_SERIES_STM32H7RSX */
	case STM32_CLOCK_BUS_APB4:
	/* PCLK4 is a possible source clock for some peripherals */
	case STM32_SRC_PCLK4:
		*rate = apb4_clock;
		break;
#if defined(CONFIG_SOC_SERIES_STM32H7RSX)
	case STM32_CLOCK_BUS_APB5:
#if defined(CONFIG_SOC_SERIES_STM32H7RSX)
	/* PCLK5 is a possible source clock for some peripherals */
	case STM32_SRC_PCLK5:
#endif
		*rate = apb5_clock;
		break;
	case STM32_CLOCK_BUS_AHB5:
		*rate = ahb_clock;
		break;
#endif /* CONFIG_SOC_SERIES_STM32H7RSX */
	case STM32_SRC_SYSCLK:
		*rate = get_sysclk_frequency();
		break;
#if defined(STM32_CKPER_ENABLED)
	case STM32_SRC_CKPER:
		*rate = LL_RCC_GetCLKPClockFreq(LL_RCC_CLKP_CLKSOURCE);
		break;
#endif /* STM32_CKPER_ENABLED */
#if defined(STM32_HSE_ENABLED)
	case STM32_SRC_HSE:
		*rate = STM32_HSE_FREQ;
		break;
#endif /* STM32_HSE_ENABLED */
#if defined(STM32_LSE_ENABLED)
	case STM32_SRC_LSE:
		*rate = STM32_LSE_FREQ;
		break;
#endif /* STM32_LSE_ENABLED */
#if defined(STM32_LSI_ENABLED)
	case STM32_SRC_LSI:
		*rate = STM32_LSI_FREQ;
		break;
#endif /* STM32_LSI_ENABLED */
#if defined(STM32_HSI_ENABLED)
	case STM32_SRC_HSI_KER:
		*rate = STM32_HSI_FREQ/STM32_HSI_DIVISOR;
	break;
#endif /* STM32_HSI_ENABLED */
#if defined(STM32_HSI48_ENABLED)
	case STM32_SRC_HSI48:
		*rate = STM32_HSI48_FREQ;
		break;
#endif /* STM32_HSI48_ENABLED */
#if defined(STM32_PLL_ENABLED)
	case STM32_SRC_PLL1_P:
		*rate = get_pllout_frequency(get_pllsrc_frequency(),
					      STM32_PLL_M_DIVISOR,
					      STM32_PLL_N_MULTIPLIER,
					      STM32_PLL_FRACN_VALUE,
					      STM32_PLL_P_DIVISOR);
		break;
	case STM32_SRC_PLL1_Q:
		*rate = get_pllout_frequency(get_pllsrc_frequency(),
					      STM32_PLL_M_DIVISOR,
					      STM32_PLL_N_MULTIPLIER,
					      STM32_PLL_FRACN_VALUE,
					      STM32_PLL_Q_DIVISOR);
		break;
	case STM32_SRC_PLL1_R:
		*rate = get_pllout_frequency(get_pllsrc_frequency(),
					      STM32_PLL_M_DIVISOR,
					      STM32_PLL_N_MULTIPLIER,
					      STM32_PLL_FRACN_VALUE,
					      STM32_PLL_R_DIVISOR);
		break;
#if defined(CONFIG_SOC_SERIES_STM32H7RSX)
	case STM32_SRC_PLL1_S:
		*rate = get_pllout_frequency(get_pllsrc_frequency(),
					      STM32_PLL_M_DIVISOR,
					      STM32_PLL_N_MULTIPLIER,
					      STM32_PLL_FRACN_VALUE,
					      STM32_PLL_S_DIVISOR);
		break;
	/* PLL 1 has no T-divider */
#endif /* CONFIG_SOC_SERIES_STM32H7RSX */
#endif /* STM32_PLL_ENABLED */
#if defined(STM32_PLL2_ENABLED)
	case STM32_SRC_PLL2_P:
		*rate = get_pllout_frequency(get_pllsrc_frequency(),
					      STM32_PLL2_M_DIVISOR,
					      STM32_PLL2_N_MULTIPLIER,
					      STM32_PLL2_FRACN_VALUE,
					      STM32_PLL2_P_DIVISOR);
		break;
	case STM32_SRC_PLL2_Q:
		*rate = get_pllout_frequency(get_pllsrc_frequency(),
					      STM32_PLL2_M_DIVISOR,
					      STM32_PLL2_N_MULTIPLIER,
					      STM32_PLL2_FRACN_VALUE,
					      STM32_PLL2_Q_DIVISOR);
		break;
	case STM32_SRC_PLL2_R:
		*rate = get_pllout_frequency(get_pllsrc_frequency(),
					      STM32_PLL2_M_DIVISOR,
					      STM32_PLL2_N_MULTIPLIER,
					      STM32_PLL2_FRACN_VALUE,
					      STM32_PLL2_R_DIVISOR);
		break;
#if defined(CONFIG_SOC_SERIES_STM32H7RSX)
	case STM32_SRC_PLL2_S:
		*rate = get_pllout_frequency(get_pllsrc_frequency(),
					      STM32_PLL2_M_DIVISOR,
					      STM32_PLL2_N_MULTIPLIER,
					      STM32_PLL2_FRACN_VALUE,
					      STM32_PLL2_S_DIVISOR);
		break;
	case STM32_SRC_PLL2_T:
		*rate = get_pllout_frequency(get_pllsrc_frequency(),
					      STM32_PLL2_M_DIVISOR,
					      STM32_PLL2_N_MULTIPLIER,
					      STM32_PLL2_FRACN_VALUE,
					      STM32_PLL2_T_DIVISOR);
		break;
#endif /* CONFIG_SOC_SERIES_STM32H7RSX */
#endif /* STM32_PLL2_ENABLED */
#if defined(STM32_PLL3_ENABLED)
	case STM32_SRC_PLL3_P:
		*rate = get_pllout_frequency(get_pllsrc_frequency(),
					      STM32_PLL3_M_DIVISOR,
					      STM32_PLL3_N_MULTIPLIER,
					      STM32_PLL3_FRACN_VALUE,
					      STM32_PLL3_P_DIVISOR);
		break;
	case STM32_SRC_PLL3_Q:
		*rate = get_pllout_frequency(get_pllsrc_frequency(),
					      STM32_PLL3_M_DIVISOR,
					      STM32_PLL3_N_MULTIPLIER,
					      STM32_PLL3_FRACN_VALUE,
					      STM32_PLL3_Q_DIVISOR);
		break;
	case STM32_SRC_PLL3_R:
		*rate = get_pllout_frequency(get_pllsrc_frequency(),
					      STM32_PLL3_M_DIVISOR,
					      STM32_PLL3_N_MULTIPLIER,
					      STM32_PLL3_FRACN_VALUE,
					      STM32_PLL3_R_DIVISOR);
		break;
#if defined(CONFIG_SOC_SERIES_STM32H7RSX)
	case STM32_SRC_PLL3_S:
		*rate = get_pllout_frequency(get_pllsrc_frequency(),
					      STM32_PLL3_M_DIVISOR,
					      STM32_PLL3_N_MULTIPLIER,
					      STM32_PLL3_FRACN_VALUE,
					      STM32_PLL3_S_DIVISOR);
		break;
	/* PLL 3  has no T-divider */
#endif /* CONFIG_SOC_SERIES_STM32H7RSX */
#endif /* STM32_PLL3_ENABLED */
	case STM32_SRC_TIMPCLK1:
#if defined(CONFIG_SOC_SERIES_STM32H7RSX)
		if (IS_ENABLED(STM32_TIMER_PRESCALER)) {
			*rate = STM32_PPRE1 <= 4 ? ahb_clock : apb1_clock * 4;
		} else {
			*rate = STM32_PPRE1 <= 2 ? ahb_clock : apb1_clock * 2;
		}
#else /* CONFIG_SOC_SERIES_STM32H7RSX */
		if (IS_ENABLED(STM32_TIMER_PRESCALER)) {
			*rate = STM32_D2PPRE1 <= 4 ? ahb_clock : apb1_clock * 4;
		} else {
			*rate = STM32_D2PPRE1 <= 2 ? ahb_clock : apb1_clock * 2;
		}
#endif /* CONFIG_SOC_SERIES_STM32H7RSX */
		break;
	case STM32_SRC_TIMPCLK2:
#if defined(CONFIG_SOC_SERIES_STM32H7RSX)
		if (IS_ENABLED(STM32_TIMER_PRESCALER)) {
			*rate = STM32_PPRE2 <= 4 ? ahb_clock : apb2_clock * 4;
		} else {
			*rate = STM32_PPRE2 <= 2 ? ahb_clock : apb2_clock * 2;
		}
#else /* CONFIG_SOC_SERIES_STM32H7RSX */
		if (IS_ENABLED(STM32_TIMER_PRESCALER)) {
			*rate = STM32_D2PPRE2 <= 4 ? ahb_clock : apb2_clock * 4;
		} else {
			*rate = STM32_D2PPRE2 <= 2 ? ahb_clock : apb2_clock * 2;
		}
#endif /* CONFIG_SOC_SERIES_STM32H7RSX */
		break;
	default:
		return -ENOTSUP;
	}

	if (pclken->div) {
		*rate /= (pclken->div + 1);
	}

	return 0;
}

static enum clock_control_status stm32_clock_control_get_status(const struct device *dev,
								clock_control_subsys_t sub_system)
{
	struct stm32_pclken *pclken = (struct stm32_pclken *)sub_system;

	ARG_UNUSED(dev);

	if (IN_RANGE(pclken->bus, STM32_PERIPH_BUS_MIN, STM32_PERIPH_BUS_MAX) == true) {
		/* Gated clocks */
		if ((sys_read32(DT_REG_ADDR(DT_NODELABEL(rcc)) + pclken->bus) & pclken->enr)
			== pclken->enr) {
			return CLOCK_CONTROL_STATUS_ON;
		} else {
			return CLOCK_CONTROL_STATUS_OFF;
		}
	} else {
		/* Domain clock sources */
		if (enabled_clock(pclken->bus) == 0) {
			return CLOCK_CONTROL_STATUS_ON;
		} else {
			return CLOCK_CONTROL_STATUS_OFF;
		}
	}
}

static DEVICE_API(clock_control, stm32_clock_control_api) = {
	.on = stm32_clock_control_on,
	.off = stm32_clock_control_off,
	.get_rate = stm32_clock_control_get_subsys_rate,
	.get_status = stm32_clock_control_get_status,
	.configure = stm32_clock_control_configure,
};

__unused
static void set_up_fixed_clock_sources(void)
{

	if (IS_ENABLED(STM32_HSE_ENABLED)) {
		/* Enable HSE oscillator */
		if (IS_ENABLED(STM32_HSE_BYPASS)) {
			LL_RCC_HSE_EnableBypass();
		} else {
			LL_RCC_HSE_DisableBypass();
		}

		LL_RCC_HSE_Enable();
		while (LL_RCC_HSE_IsReady() != 1) {
		}

#ifdef STM32_HSE_CSS
		/* Enable HSE clock security system */
		z_arm_nmi_set_handler(HAL_RCC_NMI_IRQHandler);
		LL_RCC_HSE_EnableCSS();
#endif /* STM32_HSE_CSS */
	}

	if (IS_ENABLED(STM32_HSI_ENABLED)) {
		if (IS_ENABLED(STM32_PLL_SRC_HSI) || IS_ENABLED(STM32_PLL2_SRC_HSI) ||
		    IS_ENABLED(STM32_PLL3_SRC_HSI)) {
			/* HSI calibration */
			LL_RCC_HSI_SetCalibTrimming(RCC_HSICALIBRATION_DEFAULT);
		}
		/* Enable HSI if not enabled */
		if (LL_RCC_HSI_IsReady() != 1) {
			/* Enable HSI oscillator */
			LL_RCC_HSI_Enable();
			while (LL_RCC_HSI_IsReady() != 1) {
			/* Wait for HSI ready */
			}
		}
		/* HSI divider configuration */
		LL_RCC_HSI_SetDivider(hsi_divider(STM32_HSI_DIVISOR));
	}

	if (IS_ENABLED(STM32_CSI_ENABLED)) {
		/* Enable CSI oscillator */
		LL_RCC_CSI_Enable();
		while (LL_RCC_CSI_IsReady() != 1) {
		}
	}

	if (IS_ENABLED(STM32_LSI_ENABLED)) {
		/* Enable LSI oscillator */
		LL_RCC_LSI_Enable();
		while (LL_RCC_LSI_IsReady() != 1) {
		}
	}

	if (IS_ENABLED(STM32_LSE_ENABLED)) {
		stm32_backup_domain_enable_access();

		/* Configure driving capability */
		LL_RCC_LSE_SetDriveCapability(STM32_LSE_DRIVING << RCC_BDCR_LSEDRV_Pos);

		if (IS_ENABLED(STM32_LSE_BYPASS)) {
			/* Configure LSE bypass */
			LL_RCC_LSE_EnableBypass();
		}

		/* Enable LSE oscillator */
		LL_RCC_LSE_Enable();
		while (LL_RCC_LSE_IsReady() != 1) {
		}

		stm32_backup_domain_disable_access();
	}

	if (IS_ENABLED(STM32_HSI48_ENABLED)) {
		LL_RCC_HSI48_Enable();
		while (LL_RCC_HSI48_IsReady() != 1) {
		}
	}
}

/*
 * Unconditionally switch the system clock source to HSI.
 */
__unused
static void stm32_clock_switch_to_hsi(void)
{
	/* Enable HSI if not enabled */
	if (LL_RCC_HSI_IsReady() != 1) {
		/* Enable HSI */
		LL_RCC_HSI_Enable();
		while (LL_RCC_HSI_IsReady() != 1) {
			/* Wait for HSI ready */
		}
	}

	/* Set HSI as SYSCLCK source */
	LL_RCC_SetSysClkSource(LL_RCC_SYS_CLKSOURCE_HSI);
	while (LL_RCC_GetSysClkSource() != LL_RCC_SYS_CLKSOURCE_STATUS_HSI) {
	}
}

__unused
static int set_up_plls(void)
{
#if !defined(CONFIG_CPU_CORTEX_M4) &&                                                              \
	(defined(STM32_PLL_ENABLED) || defined(STM32_PLL2_ENABLED) || defined(STM32_PLL3_ENABLED))
	int r;
	uint32_t vco_input_range;
	uint32_t vco_output_range;

	/*
	 * Case of chain-loaded applications:
	 * Switch to HSI and disable the PLL before configuration.
	 * (Switching to HSI makes sure we have a SYSCLK source in
	 * case we're currently running from the PLL we're about to
	 * turn off and reconfigure.)
	 *
	 */
	if (LL_RCC_GetSysClkSource() == LL_RCC_SYS_CLKSOURCE_STATUS_PLL1) {
		stm32_clock_switch_to_hsi();
		LL_RCC_SetAHBPrescaler(LL_RCC_SYSCLK_DIV_1);
	}

#if defined(CONFIG_FLASH_STM32_NOR_MEMMAP) && defined(CONFIG_BOOTLOADER_MCUBOOT)
	/*
	 * Don't disable PLL during application initialization
	 * that runs in memmap mode when (Q/O)SPI uses PLL
	 * as its clock source.
	 */
#if defined(OCTOSPI1) || defined(OCTOSPI2)
	if (LL_RCC_GetOSPIClockSource(LL_RCC_OSPI_CLKSOURCE) != LL_RCC_OSPI_CLKSOURCE_PLL1Q) {
		LL_RCC_PLL1_Disable();
	}
	if (LL_RCC_GetOSPIClockSource(LL_RCC_OSPI_CLKSOURCE) != LL_RCC_OSPI_CLKSOURCE_PLL2R) {
		LL_RCC_PLL2_Disable();
	}
#elif defined(QUADSPI)
	if (LL_RCC_GetQSPIClockSource(LL_RCC_QSPI_CLKSOURCE) != LL_RCC_QSPI_CLKSOURCE_PLL1Q) {
		LL_RCC_PLL1_Disable();
	}
	if (LL_RCC_GetQSPIClockSource(LL_RCC_QSPI_CLKSOURCE) != LL_RCC_QSPI_CLKSOURCE_PLL2R) {
		LL_RCC_PLL2_Disable();
	}
#else
	LL_RCC_PLL1_Disable();
	LL_RCC_PLL2_Disable();
#endif
#else
	LL_RCC_PLL1_Disable();
	LL_RCC_PLL2_Disable();
#endif
	LL_RCC_PLL3_Disable();

	/* Configure PLL source */

	/* Can be HSE , HSI 64Mhz/HSIDIV, CSI 4MHz*/
	if (IS_ENABLED(STM32_PLL_SRC_HSE) ||
		IS_ENABLED(STM32_PLL2_SRC_HSE) ||
		IS_ENABLED(STM32_PLL3_SRC_HSE)) {
		/* Main PLL configuration and activation */
		LL_RCC_PLL_SetSource(LL_RCC_PLLSOURCE_HSE);
	} else if (IS_ENABLED(STM32_PLL_SRC_CSI) ||
		IS_ENABLED(STM32_PLL2_SRC_CSI) ||
		IS_ENABLED(STM32_PLL3_SRC_CSI)) {
		/* Main PLL configuration and activation */
		LL_RCC_PLL_SetSource(LL_RCC_PLLSOURCE_CSI);
	} else if (IS_ENABLED(STM32_PLL_SRC_HSI) ||
		IS_ENABLED(STM32_PLL2_SRC_HSI) ||
		IS_ENABLED(STM32_PLL3_SRC_HSI)) {
		/* Main PLL configuration and activation */
		LL_RCC_PLL_SetSource(LL_RCC_PLLSOURCE_HSI);
	} else {
		return -ENOTSUP;
	}

#if defined(STM32_PLL_ENABLED)
	const uint32_t vco1_ck = PLLX_VCO_FREQ(
		PLLSRC_FREQ, UINT64_C(STM32_PLL_M_DIVISOR),
		STM32_PLL_N_MULTIPLIER, STM32_PLL_FRACN_VALUE);

	r = get_vco_parameters(
		PLLSRC_FREQ / STM32_PLL_M_DIVISOR, vco1_ck,
		&vco_input_range, &vco_output_range);
	if (r < 0) {
		return r;
	}

	LL_RCC_PLL1_SetM(STM32_PLL_M_DIVISOR);

	LL_RCC_PLL1_SetVCOInputRange(vco_input_range);
	LL_RCC_PLL1_SetVCOOutputRange(vco_output_range);

	LL_RCC_PLL1_SetN(STM32_PLL_N_MULTIPLIER);

	LL_RCC_PLL1FRACN_Disable();
	if (IS_ENABLED(STM32_PLL_FRACN_ENABLED)) {
		LL_RCC_PLL1_SetFRACN(STM32_PLL_FRACN_VALUE);
		LL_RCC_PLL1FRACN_Enable();
	}

	if (IS_ENABLED(STM32_PLL_P_ENABLED)) {
		LL_RCC_PLL1_SetP(STM32_PLL_P_DIVISOR);
		LL_RCC_PLL1P_Enable();
	}

	if (IS_ENABLED(STM32_PLL_Q_ENABLED)) {
		LL_RCC_PLL1_SetQ(STM32_PLL_Q_DIVISOR);
		LL_RCC_PLL1Q_Enable();
	}

	if (IS_ENABLED(STM32_PLL_R_ENABLED)) {
		LL_RCC_PLL1_SetR(STM32_PLL_R_DIVISOR);
		LL_RCC_PLL1R_Enable();
	}

#if defined(CONFIG_SOC_SERIES_STM32H7RSX)
	if (IS_ENABLED(STM32_PLL_S_ENABLED)) {
		LL_RCC_PLL1_SetS(STM32_PLL_S_DIVISOR);
		LL_RCC_PLL1S_Enable();
	}
#endif /* CONFIG_SOC_SERIES_STM32H7RSX */
	LL_RCC_PLL1_Enable();
	while (LL_RCC_PLL1_IsReady() != 1U) {
	}

#endif /* STM32_PLL_ENABLED */

#if defined(STM32_PLL2_ENABLED)
	const uint32_t vco2_ck = PLLX_VCO_FREQ(
		PLLSRC_FREQ, UINT64_C(STM32_PLL2_M_DIVISOR),
		STM32_PLL2_N_MULTIPLIER, STM32_PLL2_FRACN_VALUE);

	r = get_vco_parameters(
		PLLSRC_FREQ / STM32_PLL2_M_DIVISOR, vco2_ck,
		&vco_input_range, &vco_output_range);
	if (r < 0) {
		return r;
	}

	LL_RCC_PLL2_SetM(STM32_PLL2_M_DIVISOR);

	LL_RCC_PLL2_SetVCOInputRange(vco_input_range);
	LL_RCC_PLL2_SetVCOOutputRange(vco_output_range);

	LL_RCC_PLL2_SetN(STM32_PLL2_N_MULTIPLIER);

	LL_RCC_PLL2FRACN_Disable();
	if (IS_ENABLED(STM32_PLL2_FRACN_ENABLED)) {
		LL_RCC_PLL2_SetFRACN(STM32_PLL2_FRACN_VALUE);
		LL_RCC_PLL2FRACN_Enable();
	}

	if (IS_ENABLED(STM32_PLL2_P_ENABLED)) {
		LL_RCC_PLL2_SetP(STM32_PLL2_P_DIVISOR);
		LL_RCC_PLL2P_Enable();
	}

	if (IS_ENABLED(STM32_PLL2_Q_ENABLED)) {
		LL_RCC_PLL2_SetQ(STM32_PLL2_Q_DIVISOR);
		LL_RCC_PLL2Q_Enable();
	}

	if (IS_ENABLED(STM32_PLL2_R_ENABLED)) {
		LL_RCC_PLL2_SetR(STM32_PLL2_R_DIVISOR);
		LL_RCC_PLL2R_Enable();
	}

#if defined(CONFIG_SOC_SERIES_STM32H7RSX)
	if (IS_ENABLED(STM32_PLL2_S_ENABLED)) {
		LL_RCC_PLL2_SetS(STM32_PLL2_S_DIVISOR);
		LL_RCC_PLL2S_Enable();
	}

	if (IS_ENABLED(STM32_PLL2_T_ENABLED)) {
		LL_RCC_PLL2_SetT(STM32_PLL2_T_DIVISOR);
		LL_RCC_PLL2T_Enable();
	}

#endif /* CONFIG_SOC_SERIES_STM32H7RSX */
	LL_RCC_PLL2_Enable();
	while (LL_RCC_PLL2_IsReady() != 1U) {
	}

#endif /* STM32_PLL2_ENABLED */

#if defined(STM32_PLL3_ENABLED)
	const uint32_t vco3_ck = PLLX_VCO_FREQ(
		PLLSRC_FREQ, UINT64_C(STM32_PLL3_M_DIVISOR),
		STM32_PLL3_N_MULTIPLIER, STM32_PLL3_FRACN_VALUE);

	r = get_vco_parameters(
		PLLSRC_FREQ / STM32_PLL3_M_DIVISOR, vco3_ck,
		&vco_input_range, &vco_output_range);
	if (r < 0) {
		return r;
	}

	LL_RCC_PLL3_SetM(STM32_PLL3_M_DIVISOR);

	LL_RCC_PLL3_SetVCOInputRange(vco_input_range);
	LL_RCC_PLL3_SetVCOOutputRange(vco_output_range);

	LL_RCC_PLL3_SetN(STM32_PLL3_N_MULTIPLIER);

	LL_RCC_PLL3FRACN_Disable();
	if (IS_ENABLED(STM32_PLL3_FRACN_ENABLED)) {
		LL_RCC_PLL3_SetFRACN(STM32_PLL3_FRACN_VALUE);
		LL_RCC_PLL3FRACN_Enable();
	}

	if (IS_ENABLED(STM32_PLL3_P_ENABLED)) {
		LL_RCC_PLL3_SetP(STM32_PLL3_P_DIVISOR);
		LL_RCC_PLL3P_Enable();
	}

	if (IS_ENABLED(STM32_PLL3_Q_ENABLED)) {
		LL_RCC_PLL3_SetQ(STM32_PLL3_Q_DIVISOR);
		LL_RCC_PLL3Q_Enable();
	}

	if (IS_ENABLED(STM32_PLL3_R_ENABLED)) {
		LL_RCC_PLL3_SetR(STM32_PLL3_R_DIVISOR);
		LL_RCC_PLL3R_Enable();
	}

#if defined(CONFIG_SOC_SERIES_STM32H7RSX)
	if (IS_ENABLED(STM32_PLL3_S_ENABLED)) {
		LL_RCC_PLL3_SetS(STM32_PLL3_S_DIVISOR);
		LL_RCC_PLL3S_Enable();
	}

#endif /* CONFIG_SOC_SERIES_STM32H7RSX */
	LL_RCC_PLL3_Enable();
	while (LL_RCC_PLL3_IsReady() != 1U) {
	}

#endif /* STM32_PLL3_ENABLED */

#else
	/* Init PLL source to None */
	LL_RCC_PLL_SetSource(LL_RCC_PLLSOURCE_NONE);

#endif /* !CONFIG_CPU_CORTEX_M4 && (STM32_PLL_ENABLED || STM32_PLL2_ENABLED || STM32_PLL3_ENABLED)
	*/

	return 0;
}

int stm32_clock_control_init(const struct device *dev)
{
	int r = 0;

#if defined(CONFIG_CPU_CORTEX_M7)
	uint32_t old_hclk_freq;
	uint32_t new_hclk_freq;

	/* HW semaphore Clock enable */
#if defined(CONFIG_SOC_STM32H7A3XX) || defined(CONFIG_SOC_STM32H7A3XXQ) || \
	defined(CONFIG_SOC_STM32H7B0XX) || defined(CONFIG_SOC_STM32H7B0XXQ) || \
	defined(CONFIG_SOC_STM32H7B3XX) || defined(CONFIG_SOC_STM32H7B3XXQ)
	LL_AHB2_GRP1_EnableClock(LL_AHB2_GRP1_PERIPH_HSEM);
#elif !defined(CONFIG_SOC_SERIES_STM32H7RSX)
	/* The stm32h7RS series has no HSEM peripheral */
	LL_AHB4_GRP1_EnableClock(LL_AHB4_GRP1_PERIPH_HSEM);
#endif
	z_stm32_hsem_lock(CFG_HW_RCC_SEMID, HSEM_LOCK_DEFAULT_RETRY);

#if defined(CONFIG_SOC_SERIES_STM32H7RSX)
#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(sram1))
	LL_AHB2_GRP1_EnableClock(LL_AHB2_GRP1_PERIPH_AHBSRAM1);
#endif
#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(sram2))
	LL_AHB2_GRP1_EnableClock(LL_AHB2_GRP1_PERIPH_AHBSRAM2);
#endif
#endif

#if defined(SYSCFG_PWRCR_ODEN)
	/* Enable the SYSCFG clock so any ODEN writes take effect. */
	LL_APB4_GRP1_EnableClock(LL_APB4_GRP1_PERIPH_SYSCFG);
#endif

	/* A chain-loading bootloader already configured the clock tree */
	if (IS_ENABLED(CONFIG_CLOCK_STM32_CHAINLOAD_SKIP_RECONFIG)) {
		SystemCoreClockUpdate();
		z_stm32_hsem_unlock(CFG_HW_RCC_SEMID);
		return 0;
	}

	/* Set up individual enabled clocks */
	set_up_fixed_clock_sources();

	/* Set voltage scale before setting up PLLs to comply with RM0433 rev. 8
	 * section 6.6.4 (p. 286) where on Stop exit, the voltage scale is set
	 * first and the PLLs are enabled once VOSRDY is set.
	 */
	if ((SELECTED_VOLTAGE_SCALE == VOLTAGE_SCALE_AUTO_HIGHEST) ||
	    !is_current_vos_higher_than(SELECTED_VOLTAGE_SCALE)) {
		/* If taking over from bootloader, the current scale might be
		 * higher than selected and PLL might already be set up, so it
		 * would be unsafe to lower it. Only set the scale if it is not
		 * lower than the current one.
		 */
		r = set_regulator_vos(SELECTED_VOLTAGE_SCALE);
		if (r < 0) {
			__ASSERT(0, "Voltage regulator setup failed");
			return r;
		}
	}

	/* Current hclk value */
	old_hclk_freq = get_startup_hclk_frequency();

	/* Set up PLLs */
	r = set_up_plls();
	if (r < 0) {
		__ASSERT(0, "PLL setup failed");
		return r;
	}

	/* AHB is HCLK clock to configure */
	new_hclk_freq = get_bus_clock(CONFIG_SYS_CLOCK_HW_CYCLES_PER_SEC, STM32_HPRE);

	/* Set flash latency */

	/* AHB/AXI/HCLK clock is SYSCLK / HPRE */
	/* If freq increases, set flash latency before any clock setting */
	if (new_hclk_freq > old_hclk_freq) {
		stm32_set_flash_latency(new_hclk_freq);
	}

	/* Preset the prescalers prior to choosing SYSCLK */
	/* Prevents APB clock to go over limits */
	/* Set buses (Sys,AHB, APB1, APB2 & APB4) prescalers */
	LL_RCC_SetSysPrescaler(sysclk_prescaler(STM32_D1CPRE));
	LL_RCC_SetAHBPrescaler(ahb_prescaler(STM32_HPRE));
#if defined(CONFIG_SOC_SERIES_STM32H7RSX)
	LL_RCC_SetAPB1Prescaler(apb1_prescaler(STM32_PPRE1));
	LL_RCC_SetAPB2Prescaler(apb2_prescaler(STM32_PPRE2));
	LL_RCC_SetAPB4Prescaler(apb4_prescaler(STM32_PPRE4));
	LL_RCC_SetAPB5Prescaler(apb5_prescaler(STM32_PPRE5));

#else
	LL_RCC_SetAPB1Prescaler(apb1_prescaler(STM32_D2PPRE1));
	LL_RCC_SetAPB2Prescaler(apb2_prescaler(STM32_D2PPRE2));
	LL_RCC_SetAPB3Prescaler(apb3_prescaler(STM32_D1PPRE));
	LL_RCC_SetAPB4Prescaler(apb4_prescaler(STM32_D3PPRE));

#endif
	/* Set up sys clock */
	if (IS_ENABLED(STM32_SYSCLK_SRC_PLL)) {
		/* Set PLL1 as System Clock Source */
		LL_RCC_SetSysClkSource(LL_RCC_SYS_CLKSOURCE_PLL1);
		while (LL_RCC_GetSysClkSource() != LL_RCC_SYS_CLKSOURCE_STATUS_PLL1) {
		}
	} else if (IS_ENABLED(STM32_SYSCLK_SRC_HSE)) {
		/* Set sysclk source to HSE */
		LL_RCC_SetSysClkSource(LL_RCC_SYS_CLKSOURCE_HSE);
		while (LL_RCC_GetSysClkSource() !=
					LL_RCC_SYS_CLKSOURCE_STATUS_HSE) {
		}
	} else if (IS_ENABLED(STM32_SYSCLK_SRC_HSI)) {
		/* Set sysclk source to HSI */
		stm32_clock_switch_to_hsi();
	} else if (IS_ENABLED(STM32_SYSCLK_SRC_CSI)) {
		/* Set sysclk source to CSI */
		LL_RCC_SetSysClkSource(LL_RCC_SYS_CLKSOURCE_CSI);
		while (LL_RCC_GetSysClkSource() !=
					LL_RCC_SYS_CLKSOURCE_STATUS_CSI) {
		}
	} else {
		__ASSERT(0, "Invalid SYSCLK source selected");
		return -ENOTSUP;
	}

	/*
	 * LL_SetFlashLatency reads the current voltage scale to calculate the
	 * required number of wait states, so it must be called with the new
	 * clock frequency _after_ setting the voltage scale.
	 *
	 * However, the voltage scale cannot be lowered safely with the current
	 * flash latency. According to RM0433, Rev.8, Table 17, lowering VOS
	 * with fixed clock frequency might increase the required number of
	 * flash wait states. To ensure correct operation of the hardware, set
	 * maximum flash latency first, then set the selected voltage scale and
	 * the number of flash wait states required for the new clock frequency.
	 */
	LL_FLASH_SetLatency(LL_FLASH_LATENCY_7);
	set_regulator_vos(SELECTED_VOLTAGE_SCALE);
	stm32_set_flash_latency(new_hclk_freq);

	z_stm32_hsem_unlock(CFG_HW_RCC_SEMID);
#endif /* CONFIG_CPU_CORTEX_M7 */

	if (IS_ENABLED(STM32_TIMER_PRESCALER)) {
		LL_RCC_SetTIMPrescaler(LL_RCC_TIM_PRESCALER_FOUR_TIMES);
	} else {
		LL_RCC_SetTIMPrescaler(LL_RCC_TIM_PRESCALER_TWICE);
	}

	ARG_UNUSED(dev);

	/* Update CMSIS variable */
	SystemCoreClock = CONFIG_SYS_CLOCK_HW_CYCLES_PER_SEC;

	return r;
}

#if defined(STM32_HSE_CSS)
void __weak stm32_hse_css_callback(void) {}

/* Called by the HAL in response to an HSE CSS interrupt */
void HAL_RCC_CSSCallback(void)
{
	stm32_hse_css_callback();
}
#endif /* STM32_HSE_CSS */

/**
 * @brief RCC device, note that priority is intentionally set to 1 so
 * that the device init runs just after SOC init
 */
DEVICE_DT_DEFINE(DT_NODELABEL(rcc),
		    stm32_clock_control_init,
		    NULL,
		    NULL, NULL,
		    PRE_KERNEL_1,
		    CONFIG_CLOCK_CONTROL_INIT_PRIORITY,
		    &stm32_clock_control_api);

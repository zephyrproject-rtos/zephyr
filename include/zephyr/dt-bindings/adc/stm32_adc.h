/*
 * SPDX-FileCopyrightText: Copyright 2026 STMicroelectronics
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_DT_BINDINGS_ADC_STM32_ADC_H_
#define ZEPHYR_INCLUDE_DT_BINDINGS_ADC_STM32_ADC_H_

/**
 * @brief STM32 ADC internal channel selections.
 *
 * Use these values with the @c input_positive field of @c adc_channel_cfg to
 * enable an internal channel. @ref STM32_ADC_INPUT_NONE is the default for
 * standard channels and does not need to be explicitly set.
 */
#define STM32_ADC_INPUT_NONE		0U
#define STM32_ADC_INPUT_VREFINT	        (STM32_ADC_INPUT_NONE + 1U)
#define STM32_ADC_INPUT_VBAT		(STM32_ADC_INPUT_VREFINT + 1U)
#define STM32_ADC_INPUT_TEMPSENSOR	(STM32_ADC_INPUT_VBAT + 1U)
#define STM32_ADC_INPUT_VDDCORE	        (STM32_ADC_INPUT_TEMPSENSOR + 1U)
#define STM32_ADC_INPUT_DAC1_OUT1	(STM32_ADC_INPUT_VDDCORE + 1U)
#define STM32_ADC_INPUT_DAC1_OUT2	(STM32_ADC_INPUT_DAC1_OUT1 + 1U)

/* Number of internal inputs, excluding STM32_ADC_INPUT_NONE: keep equal to the last input */
#define STM32_NB_INTERNAL_INPUTS	STM32_ADC_INPUT_DAC1_OUT2

#endif /* ZEPHYR_INCLUDE_DT_BINDINGS_ADC_STM32_ADC_H_ */

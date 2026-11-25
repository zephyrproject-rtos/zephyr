/*
 * Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_DT_BINDINGS_ADC_QCR373_ADC_H_
#define ZEPHYR_INCLUDE_DT_BINDINGS_ADC_QCR373_ADC_H_

/* External inputs use hardware indexes 0 through 11. Internal inputs are ADC0 only. */
/* The VBAT divider provides an effective gain of 1/2. */
#define QCR373_ADC_INPUT_VBAT_DIV 13
#define QCR373_ADC_INPUT_GND      14

#endif /* ZEPHYR_INCLUDE_DT_BINDINGS_ADC_QCR373_ADC_H_ */

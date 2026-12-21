/*
 * SPDX-FileCopyrightText: 2026 Texas Instruments Incorporated
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SOC_TI_AM26X_AM261X_TOP_CTRL_H_
#define ZEPHYR_SOC_TI_AM26X_AM261X_TOP_CTRL_H_

#include <zephyr/sys/util.h>

/* TOP_CTRL register offsets from the TOP_CTRL base */
#define AM26X_TOP_CTRL_MASK_ANA_ISO        0x0DC4U
#define AM26X_TOP_CTRL_ADC_REFBUF0_CTRL    0x0B00U
#define AM26X_TOP_CTRL_ADC_REF_COMP_CTRL   0x0B10U
#define AM26X_TOP_CTRL_ADC_REF_GOOD_STATUS 0x0B14U

/* MASK_ANA_ISO: mask the coarse voltage monitors of the analog islands */
#define AM26X_TOP_CTRL_MASK_ANA_ISO_MASK_ALL GENMASK(2, 0)

/* ADC_REFBUF0_CTRL/ADC_REF_COMP_CTRL: enable the reference buffer and the reference comparators */
#define AM26X_TOP_CTRL_ADC_REF_ENABLE GENMASK(2, 0)

/* ADC_REF_GOOD_STATUS: reference good for ADC0 and ADC1 */
#define AM26X_TOP_CTRL_ADC0_REF_GOOD BIT(0)
#define AM26X_TOP_CTRL_ADC1_REF_GOOD BIT(1)
#define AM26X_TOP_CTRL_ADC_REF_GOOD_ALL                                                            \
	(AM26X_TOP_CTRL_ADC0_REF_GOOD | AM26X_TOP_CTRL_ADC1_REF_GOOD)

#endif /* ZEPHYR_SOC_TI_AM26X_AM261X_TOP_CTRL_H_ */

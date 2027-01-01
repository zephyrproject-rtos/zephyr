/*
 * Copyright (c) 2026 Chingbin Li
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SOC_RISCV_NUCLEI_E203_PINCTRL_H
#define ZEPHYR_SOC_RISCV_NUCLEI_E203_PINCTRL_H

#include <zephyr/types.h>

typedef struct pinctrl_soc_pin_t {
	uint8_t pin;
	uint8_t iof;
	uint8_t bank;
} pinctrl_soc_pin_t;

#define NUCLEI_DT_PIN(node_id)				\
{							\
	.pin = DT_PROP_BY_IDX(node_id, pinmux, 0),	\
	.iof = DT_PROP_BY_IDX(node_id, pinmux, 1),	\
	.bank = DT_PROP_BY_IDX(node_id, pinmux, 2)	\
},

#define Z_PINCTRL_STATE_PIN_INIT(node_id, prop, idx)		\
		NUCLEI_DT_PIN(DT_PROP_BY_IDX(node_id, prop, idx))

#define Z_PINCTRL_STATE_PINS_INIT(node_id, prop)		\
{ DT_FOREACH_PROP_ELEM(node_id, prop, Z_PINCTRL_STATE_PIN_INIT) }

#endif /* ZEPHYR_SOC_RISCV_NUCLEI_E203_PINCTRL_H */

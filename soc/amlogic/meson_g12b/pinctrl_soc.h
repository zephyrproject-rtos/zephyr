/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Pin configuration and devicetree initializers for Amlogic Meson G12A and G12B.
 * @ingroup pinctrl_interface
 */

#ifndef ZEPHYR_SOC_AMLOGIC_MESON_G12B_PINCTRL_SOC_H_
#define ZEPHYR_SOC_AMLOGIC_MESON_G12B_PINCTRL_SOC_H_

#include <stdint.h>

#include <zephyr/devicetree.h>
#include <zephyr/dt-bindings/pinctrl/amlogic-meson-g12a-pinctrl.h>
#include <zephyr/sys/util.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @cond INTERNAL_HIDDEN */

#define MESON_PINCTRL_AOBUS_COMPAT   amlogic_meson_g12a_aobus_pinctrl
#define MESON_PINCTRL_PERIPHS_COMPAT amlogic_meson_g12a_periphs_pinctrl

#define MESON_PINCTRL_BIAS_UNCHANGED 0U
#define MESON_PINCTRL_BIAS_DISABLE   1U
#define MESON_PINCTRL_BIAS_PULL_DOWN 2U
#define MESON_PINCTRL_BIAS_PULL_UP   3U

/* Drive strength codes 0 through 3 select 500, 2500, 3000 and 4000 uA. */
#define MESON_PINCTRL_DRIVE_UNCHANGED 4U

typedef struct meson_pinctrl_soc_pin {
	uint32_t pinmux; /* Bank, pin and function encoded by MESON_G12A_PINMUX(). */
	uint8_t bias;    /* MESON_PINCTRL_BIAS_* value. */
	uint8_t drive;   /* Hardware drive code (0..3) or MESON_PINCTRL_DRIVE_UNCHANGED. */
} pinctrl_soc_pin_t;

/* Encode numeric fields at runtime, evaluating each argument once. */
static inline uint32_t meson_g12a_pinmux(uint32_t bank, uint32_t pin, uint32_t func)
{
	if (bank > MESON_G12A_PINMUX_BANK_MASK) {
		return MESON_G12A_PINMUX_MAX + 1U;
	}

	return Z_MESON_G12A_PINMUX(bank, pin, func);
}

#define Z_MESON_PINCTRL_IS_AOBUS(pinmux)                                                           \
	(MESON_G12A_PINMUX_BANK((uint32_t)(pinmux)) <= MESON_G12A_BANK_E)

#define Z_MESON_PINCTRL_PIN_VALID(pinmux)                                                          \
	(((uint32_t)(pinmux) <= MESON_G12A_PINMUX_MAX) &&                                          \
	 (MESON_G12A_PINMUX_PIN((uint32_t)(pinmux)) <                                              \
	  MESON_G12A_BANK_SIZE(MESON_G12A_PINMUX_BANK((uint32_t)(pinmux)))))

#define Z_MESON_PINCTRL_DT_CONTROLLER_MATCH(group, pinmux)                                         \
	((Z_MESON_PINCTRL_IS_AOBUS(pinmux)                                                         \
		  ? DT_NODE_HAS_COMPAT_STATUS(DT_GPARENT(group), MESON_PINCTRL_AOBUS_COMPAT, okay) \
		  : DT_NODE_HAS_COMPAT_STATUS(DT_GPARENT(group), MESON_PINCTRL_PERIPHS_COMPAT,     \
					      okay)) != 0)

/* Fail compilation with a negative array bound when cond is false. */
#define Z_MESON_PINCTRL_CHECK(cond) ((uint32_t)sizeof(char[1 - (2 * (int)!(cond))]) - 1U)

#define Z_MESON_PINCTRL_DT_PINMUX(group, pinmux)                                                   \
	((uint32_t)(pinmux) +                                                                      \
	 Z_MESON_PINCTRL_CHECK(Z_MESON_PINCTRL_PIN_VALID(pinmux) &&                                \
			       Z_MESON_PINCTRL_DT_CONTROLLER_MATCH(group, pinmux)))

#define Z_MESON_PINCTRL_DT_BIAS(group)                                                             \
	COND_CASE_1(DT_PROP(group, bias_pull_up), (MESON_PINCTRL_BIAS_PULL_UP),                    \
		    DT_PROP(group, bias_pull_down), (MESON_PINCTRL_BIAS_PULL_DOWN),                \
		    DT_PROP(group, bias_disable), (MESON_PINCTRL_BIAS_DISABLE),                    \
		    (MESON_PINCTRL_BIAS_UNCHANGED))

#define Z_MESON_PINCTRL_DT_PIN_INIT(group, prop, idx)                                              \
	{                                                                                          \
		.pinmux = Z_MESON_PINCTRL_DT_PINMUX(group, DT_PROP_BY_IDX(group, prop, idx)),      \
		.bias = Z_MESON_PINCTRL_DT_BIAS(group),                                            \
		.drive = (uint8_t)DT_ENUM_IDX_OR(group, drive_strength_microamp,                   \
						 MESON_PINCTRL_DRIVE_UNCHANGED),                   \
	},

#define Z_MESON_PINCTRL_DT_STATE_PINS(state)                                                       \
	IF_ENABLED(DT_NODE_HAS_STATUS_OKAY(state),                                                 \
		   (DT_FOREACH_CHILD_STATUS_OKAY_VARGS(state, DT_FOREACH_PROP_ELEM, pinmux,        \
						       Z_MESON_PINCTRL_DT_PIN_INIT)))

#define Z_MESON_PINCTRL_DT_STATE_INIT(node_id, prop, idx, unused)                                  \
	Z_MESON_PINCTRL_DT_STATE_PINS(DT_PHANDLE_BY_IDX(node_id, prop, idx))

#define Z_PINCTRL_STATE_PINS_INIT(node_id, prop)                                                   \
	{                                                                                          \
		DT_FOREACH_PROP_ELEM_VARGS(node_id, prop, Z_MESON_PINCTRL_DT_STATE_INIT,           \
					   0) /* VARGS allows nested DT_FOREACH_PROP_ELEM. */      \
	}

/** @endcond */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_SOC_AMLOGIC_MESON_G12B_PINCTRL_SOC_H_ */

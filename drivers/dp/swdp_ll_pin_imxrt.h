/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_DP_SWDP_LL_PIN_IMXRT_H
#define ZEPHYR_DRIVERS_DP_SWDP_LL_PIN_IMXRT_H

#include <fsl_clock.h>
#include <fsl_gpio.h>

#define CPU_CLOCK               CLOCK_GetCoreSysClkFreq()
#define FAST_BITBANG_HW_SUPPORT 1

static ALWAYS_INLINE void swdp_ll_pin_input(void *const base, uint8_t pin)
{
	GPIO_Type *reg = base;

	reg->GDIR &= ~BIT(pin);
}

static ALWAYS_INLINE void swdp_ll_pin_output(void *const base, uint8_t pin)
{
	GPIO_Type *reg = base;

	reg->GDIR |= BIT(pin);
}

static ALWAYS_INLINE void swdp_ll_pin_set(void *const base, uint8_t pin)
{
	GPIO_PortSet(base, BIT(pin));
}

static ALWAYS_INLINE void swdp_ll_pin_clr(void *const base, uint8_t pin)
{
	GPIO_PortClear(base, BIT(pin));
}

static ALWAYS_INLINE uint32_t swdp_ll_pin_get(void *const base, uint8_t pin)
{
	GPIO_Type *reg = base;

	return (reg->PSR >> pin) & 1U;
}

#endif /* ZEPHYR_DRIVERS_DP_SWDP_LL_PIN_IMXRT_H */

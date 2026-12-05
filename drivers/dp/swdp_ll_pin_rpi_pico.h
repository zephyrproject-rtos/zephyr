/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_DP_SWDP_LL_PIN_RPI_PICO_H_
#define ZEPHYR_DRIVERS_DP_SWDP_LL_PIN_RPI_PICO_H_

#include <hardware/structs/sio.h>

#define CPU_CLOCK DT_PROP(DT_NODELABEL(clk_sys), clock_frequency)
#define FAST_BITBANG_HW_SUPPORT 1

/* Fixed SIO cost measured across a 1024-bit SWD output sequence. */
#if defined(CONFIG_SOC_SERIES_RP2040)
#define SWDP_BIT_OVERHEAD_CYCLES 54U
#elif defined(CONFIG_SOC_SERIES_RP2350) && defined(CONFIG_CPU_CORTEX_M33)
#define SWDP_BIT_OVERHEAD_CYCLES 40U
#elif defined(CONFIG_SOC_SERIES_RP2350) && defined(CONFIG_RISCV)
#define SWDP_BIT_OVERHEAD_CYCLES 46U
#endif

/* The GPIO port's reg cell is a bank index. Bank 0 is encoded as NULL. */
#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(gpio0_hi))
#define SWDP_RPI_PICO_SIO_REG(base, reg) \
	(*((base) != NULL ? &sio_hw->gpio_hi_##reg : &sio_hw->gpio_##reg))
#else
#define SWDP_RPI_PICO_SIO_REG(base, reg) (sio_hw->gpio_##reg)
#endif

static ALWAYS_INLINE void swdp_ll_pin_input(void *const base, uint8_t pin)
{
	SWDP_RPI_PICO_SIO_REG(base, oe_clr) = BIT(pin);
}

static ALWAYS_INLINE void swdp_ll_pin_output(void *const base, uint8_t pin)
{
	SWDP_RPI_PICO_SIO_REG(base, set) = BIT(pin);
	SWDP_RPI_PICO_SIO_REG(base, oe_set) = BIT(pin);
}

static ALWAYS_INLINE void swdp_ll_pin_set(void *const base, uint8_t pin)
{
	SWDP_RPI_PICO_SIO_REG(base, set) = BIT(pin);
}

static ALWAYS_INLINE void swdp_ll_pin_clr(void *const base, uint8_t pin)
{
	SWDP_RPI_PICO_SIO_REG(base, clr) = BIT(pin);
}

static ALWAYS_INLINE uint32_t swdp_ll_pin_get(void *const base, uint8_t pin)
{
	return (SWDP_RPI_PICO_SIO_REG(base, in) >> pin) & 1U;
}

#endif /* ZEPHYR_DRIVERS_DP_SWDP_LL_PIN_RPI_PICO_H_ */

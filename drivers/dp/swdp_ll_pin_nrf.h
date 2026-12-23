/*
 * Copyright (c) 2023 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define FAST_BITBANG_HW_SUPPORT 1

#if defined(CONFIG_SOC_SERIES_NRF54L)

#if !DT_NODE_EXISTS(DT_NODELABEL(hfpll))
#error "No hfpll node to take the CPU frequency from"
#endif

#define CPU_CLOCK DT_PROP(DT_NODELABEL(hfpll), clock_frequency)

static ALWAYS_INLINE void swdp_ll_pin_input(void *const base, uint8_t pin)
{
	NRF_GPIO_Type *reg = base;

	reg->DIRCLR = BIT(pin);
}

static ALWAYS_INLINE void swdp_ll_pin_output(void *const base, uint8_t pin)
{
	NRF_GPIO_Type *reg = base;

	reg->DIRSET = BIT(pin);
}

#elif defined(CONFIG_SOC_SERIES_NRF52) || defined(CONFIG_SOC_SERIES_NRF53)

#define CPU_CLOCK 64000000U

static ALWAYS_INLINE void swdp_ll_pin_input(void *const base, uint8_t pin)
{
	NRF_GPIO_Type *reg = base;

	reg->PIN_CNF[pin] = 0b0000;
}

static ALWAYS_INLINE void swdp_ll_pin_output(void *const base, uint8_t pin)
{
	NRF_GPIO_Type *reg = base;

	reg->PIN_CNF[pin] = 0b0001;
}

#endif

static ALWAYS_INLINE void swdp_ll_pin_set(void *const base, uint8_t pin)
{
	NRF_GPIO_Type *reg = base;

	reg->OUTSET = BIT(pin);
}

static ALWAYS_INLINE void swdp_ll_pin_clr(void *const base, uint8_t pin)
{
	NRF_GPIO_Type *reg = base;

	reg->OUTCLR = BIT(pin);
}

static ALWAYS_INLINE uint32_t swdp_ll_pin_get(void *const base, uint8_t pin)
{
	NRF_GPIO_Type *reg = base;

	return ((reg->IN >> pin) & 1);
}

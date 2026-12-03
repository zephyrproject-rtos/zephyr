/*
 * Copyright (c) 2025 STMicroelectronics
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <stm32_bitops.h>
#include <stm32_ll_rng.h>

#if defined(CONFIG_SOC_SERIES_STM32MP13X)
/* STM32MP13 provides no LL RNG or PKA headers. */
static inline void LL_RNG_EnableIT(RNG_TypeDef *rng)
{
	SET_BIT(rng->CR, RNG_CR_IE);
}

static inline uint32_t LL_RNG_IsActiveFlag_SEIS(const RNG_TypeDef *rng)
{
	return (READ_BIT(rng->SR, RNG_SR_SEIS) == RNG_SR_SEIS) ? 1U : 0U;
}

static inline void LL_RNG_ClearFlag_SEIS(RNG_TypeDef *rng)
{
	WRITE_REG(rng->SR, ~RNG_SR_SEIS);
}

static inline uint32_t LL_RNG_IsActiveFlag_SECS(const RNG_TypeDef *rng)
{
	return (READ_BIT(rng->SR, RNG_SR_SECS) == RNG_SR_SECS) ? 1U : 0U;
}

static inline uint32_t LL_RNG_IsActiveFlag_DRDY(const RNG_TypeDef *rng)
{
	return (READ_BIT(rng->SR, RNG_SR_DRDY) == RNG_SR_DRDY) ? 1U : 0U;
}

static inline uint32_t LL_RNG_ReadRandData32(const RNG_TypeDef *rng)
{
	return READ_REG(rng->DR);
}

static inline void LL_RNG_Disable(RNG_TypeDef *rng)
{
	CLEAR_BIT(rng->CR, RNG_CR_RNGEN);
}

static inline void LL_RNG_Enable(RNG_TypeDef *rng)
{
	SET_BIT(rng->CR, RNG_CR_RNGEN);
}

static inline uint32_t LL_RNG_IsEnabled(const RNG_TypeDef *rng)
{
	return (READ_BIT(rng->CR, RNG_CR_RNGEN) == RNG_CR_RNGEN) ? 1U : 0U;
}

static inline uint32_t LL_RNG_IsActiveFlag_CECS(const RNG_TypeDef *rng)
{
	return (READ_BIT(rng->SR, RNG_SR_CECS) == RNG_SR_CECS) ? 1U : 0U;
}

static inline void LL_RNG_EnableCondReset(RNG_TypeDef *rng)
{
	SET_BIT(rng->CR, RNG_CR_CONDRST);
}

static inline void LL_RNG_DisableCondReset(RNG_TypeDef *rng)
{
	CLEAR_BIT(rng->CR, RNG_CR_CONDRST);
}

static inline uint32_t LL_RNG_IsEnabledCondReset(const RNG_TypeDef *rng)
{
	return (READ_BIT(rng->CR, RNG_CR_CONDRST) == RNG_CR_CONDRST) ? 1U : 0U;
}

#if defined(PKA)
static inline uint32_t LL_PKA_IsEnabled(const PKA_TypeDef *pka)
{
	return (READ_BIT(pka->CR, PKA_CR_EN) == PKA_CR_EN) ? 1U : 0U;
}
#endif /* PKA */
#endif /* CONFIG_SOC_SERIES_STM32MP13X */

/**
 * This driver supports two compatibles:
 *	- "st,stm32-rng" for TRNG with IRQ lines
 *	- "st,stm32-rng-noirq" for TRNG without IRQ lines
 */
#define IRQLESS_TRNG DT_HAS_COMPAT_STATUS_OKAY(st_stm32_rng_noirq)

#if IRQLESS_TRNG
#define DT_DRV_COMPAT st_stm32_rng_noirq
#define TRNG_GENERATION_DELAY	K_NSEC(DT_INST_PROP_OR(0, generation_delay_ns, 0))

/* In IRQ-less hardware, the system workqueue is used to poll the TRNG
 * during driver initialization. Since the workqueue service is not available
 * in PRE_KERNEL_1/PRE_KERNEL_2, the init routine must run at POST_KERNEL.
 */
#define STM32_TRNG_INIT_LEVEL POST_KERNEL

#else /* !IRQLESS_TRNG */
#define DT_DRV_COMPAT st_stm32_rng
#define IRQN		DT_INST_IRQN(0)
#define IRQ_PRIO	DT_INST_IRQ(0, priority)
#define STM32_TRNG_INIT_LEVEL PRE_KERNEL_1
#endif /* IRQLESS_TRNG */

/* Cross-series LL compatibility wrappers */
static inline void ll_rng_enable_it(RNG_TypeDef *RNGx)
{
	/* Silence "unused" warning on IRQ-less hardware*/
	ARG_UNUSED(RNGx);
#if !IRQLESS_TRNG
#	if defined(CONFIG_SOC_STM32WB09XX)
		LL_RNG_EnableEnErrorIrq(RNGx);
		LL_RNG_EnableEnFfFullIrq(RNGx);
#	else
		LL_RNG_EnableIT(RNGx);
#	endif
#endif /* !IRQLESS_TRNG */
}

static inline uint32_t ll_rng_is_active_seis(RNG_TypeDef *RNGx)
{
#if defined(CONFIG_SOC_STM32WB09XX)
	return LL_RNG_IsActiveFlag_ENTROPY_ERR(RNGx);
#elif defined(CONFIG_SOC_SERIES_STM32WB0X)
	/* STM32WB05 / STM32WB06 / STM32WB07 */
	return LL_RNG_IsActiveFlag_FAULT(RNGx);
#else
	return LL_RNG_IsActiveFlag_SEIS(RNGx);
#endif /* CONFIG_SOC_SERIES_STM32WB0X */
}

static inline void ll_rng_clear_seis(RNG_TypeDef *RNGx)
{
#if defined(CONFIG_SOC_STM32WB09XX)
	LL_RNG_SetResetHealthErrorFlags(RNGx, 1);
	stm32_reg_write(&RNGx->IRQ_SR, RNG_IRQ_SR_ERROR_IRQ);
#elif defined(CONFIG_SOC_SERIES_STM32WB0X)
	/* STM32WB05 / STM32WB06 / STM32WB07 */
	LL_RNG_ClearFlag_FAULT(RNGx);
#else
	LL_RNG_ClearFlag_SEIS(RNGx);
#endif /* CONFIG_SOC_SERIES_STM32WB0X */
}

static inline uint32_t ll_rng_is_active_secs(RNG_TypeDef *RNGx)
{
#if !defined(CONFIG_SOC_SERIES_STM32WB0X)
	return LL_RNG_IsActiveFlag_SECS(RNGx);
#else
	/**
	 * STM32WB0x RNG has no equivalent of SECS.
	 * Since this flag is always checked in conjunction
	 * with FAULT (the SEIS equivalent), returning 0 is OK.
	 */
	return 0;
#endif /* !CONFIG_SOC_SERIES_STM32WB0X */
}

static inline uint32_t ll_rng_is_active_drdy(RNG_TypeDef *RNGx)
{
#if defined(CONFIG_SOC_STM32WB09XX)
	return LL_RNG_IsActiveFlag_VAL_READY(RNGx);
#elif defined(CONFIG_SOC_SERIES_STM32WB0X)
	/* STM32WB05 / STM32WB06 / STM32WB07 */
	return LL_RNG_IsActiveFlag_RNGRDY(RNGx);
#else
	return LL_RNG_IsActiveFlag_DRDY(RNGx);
#endif /* CONFIG_SOC_SERIES_STM32WB0X */
}

#if defined(CONFIG_SOC_SERIES_STM32WB0X) && !defined(CONFIG_SOC_STM32WB09XX)
/* STM32WB05, STM32WB06 and STM32WB07 have 16-bit data register */
typedef uint16_t rng_sample_t;
#else
/* All other TRNG IPs have 32-bit data register */
typedef uint32_t rng_sample_t;
#endif

static inline rng_sample_t ll_rng_read_rand_data(RNG_TypeDef *RNGx)
{
#if defined(CONFIG_SOC_STM32WB09XX)
	rng_sample_t rnd = LL_RNG_GetRndVal(RNGx);

	/**
	 * STM32WB09 TRNG does not clear IRQ flags in hardware.
	 * We must clear the "FIFO full" flag now that we consumed data
	 * from it to ensure the TRNG's IRQ line goes back to low state.
	 *
	 * Raw register access is performed because STM32CubeWB0 v1.0.0
	 * package is lacking the LL function to clear IRQ flags.
	 */
	stm32_reg_write(&RNGx->IRQ_SR, RNG_IRQ_SR_FF_FULL_IRQ);

	return rnd;
#elif defined(CONFIG_SOC_SERIES_STM32WB0X)
	/* STM32WB05 / STM32WB06 / STM32WB07 */
	return LL_RNG_ReadRandData16(RNGx);
#else
	return LL_RNG_ReadRandData32(RNGx);
#endif /* CONFIG_SOC_SERIES_STM32WB0X */
}

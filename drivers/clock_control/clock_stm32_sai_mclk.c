/*
 * Copyright (c) 2026 Mario Paja
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <soc.h>
#include <stm32_bitops.h>
#include <zephyr/device.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/clock_control/stm32_clock_control.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(clock_stm32_sai_mclk, CONFIG_CLOCK_CONTROL_LOG_LEVEL);

/*
 * The MCLK node is a child of a SAI sub-block, itself a child of the SAI. The sub-block registers
 * and the SAI kernel clock are taken from these parents, so devicetree orders the initialization.
 */
struct stm32_sai_mclk_cfg {
	SAI_Block_TypeDef *regs;
	struct stm32_pclken sai_ker_ck;
	struct stm32_pclken sai_b_ker_ck; /* Dedicated to SAIn_B, if applicable */
	bool has_sai_ker_ck: 1;
	bool has_sai_b_ker_ck: 1;
	bool is_sub_b: 1;
	bool mclk_enable: 1;
};

/*
 * Whether i2s_configure() set the sub-block up to output MCLK: a controller (MODE[1] = 0) with
 * mclk-enable. CR1 resets to a controller with 8-bit data, a size the I2S driver never configures,
 * so a DS field still at its reset value means the sub-block is not configured.
 */
static bool stm32_sai_mclk_configured(const struct stm32_sai_mclk_cfg *cfg, uint32_t cr1)
{
	return cfg->mclk_enable && ((cr1 & SAI_xCR1_MODE_1) == 0U) &&
	       ((cr1 & SAI_xCR1_DS_Msk) != SAI_xCR1_DS_1);
}

/*
 * MCLK belongs to the SAI sub-block configuration: i2s_configure() sets MCKDIV and, on SAIs that
 * have it, the MCKEN bit, while the sub-block is disabled.
 *
 * With MCKEN, MCLK is generated as soon as MCKEN is set, even before the sub-block is enabled
 * (SAIEN). The reference manual only switches MCKEN glitch-free while SAIEN = 0, and advises
 * against clearing it while SAIEN = 1, so .on and .off return -EBUSY when they would have to
 * change MCKEN on an enabled sub-block. The next i2s_configure() sets MCKEN again.
 *
 * Without MCKEN (F4, F7, older L4), MCLK runs only while the sub-block is enabled and cannot be
 * gated on its own: .on also requires SAIEN, and .off warns and returns 0, so that consumers
 * pairing on and off do not fail.
 */
static int stm32_sai_mclk_on(const struct device *dev, clock_control_subsys_t sys)
{
	const struct stm32_sai_mclk_cfg *cfg = dev->config;
	uint32_t cr1 = stm32_reg_read(&cfg->regs->CR1);

	ARG_UNUSED(sys);

	if (!stm32_sai_mclk_configured(cfg, cr1)) {
		return -EAGAIN;
	}

#if defined(SAI_xCR1_MCKEN)
	if ((cr1 & SAI_xCR1_MCKEN) != 0U) {
		return 0;
	}

	if ((cr1 & SAI_xCR1_SAIEN) != 0U) {
		return -EBUSY;
	}

	stm32_reg_set_bits(&cfg->regs->CR1, SAI_xCR1_MCKEN);
#else
	if ((cr1 & SAI_xCR1_SAIEN) == 0U) {
		return -EAGAIN;
	}
#endif /* SAI_xCR1_MCKEN */

	return 0;
}

static int stm32_sai_mclk_off(const struct device *dev, clock_control_subsys_t sys)
{
	ARG_UNUSED(sys);

#if defined(SAI_xCR1_MCKEN)
	const struct stm32_sai_mclk_cfg *cfg = dev->config;
	uint32_t cr1 = stm32_reg_read(&cfg->regs->CR1);

	if ((cr1 & SAI_xCR1_MCKEN) == 0U) {
		return 0;
	}

	if ((cr1 & SAI_xCR1_SAIEN) != 0U) {
		return -EBUSY;
	}

	stm32_reg_clear_bits(&cfg->regs->CR1, SAI_xCR1_MCKEN);
#else
	LOG_WRN("%s: MCLK cannot be disabled without stopping the SAI on " CONFIG_SOC_SERIES,
		dev->name);
#endif /* SAI_xCR1_MCKEN */

	return 0;
}

static int stm32_sai_mclk_get_rate(const struct device *dev, clock_control_subsys_t sys,
				   uint32_t *rate)
{
	const struct stm32_sai_mclk_cfg *cfg = dev->config;
	uint32_t cr1 = stm32_reg_read(&cfg->regs->CR1);
	const struct stm32_pclken *ker_ck;
	uint32_t mckdiv, ker_ck_freq;
	int ret;

	ARG_UNUSED(sys);

	if (!stm32_sai_mclk_configured(cfg, cr1)) {
		return -ENODATA;
	}

#if defined(SAI_xCR1_MCKEN)
	if ((cr1 & SAI_xCR1_MCKEN) == 0U) {
		return -ENODATA;
	}
#endif /* SAI_xCR1_MCKEN */

	if (cfg->is_sub_b && cfg->has_sai_b_ker_ck) {
		ker_ck = &cfg->sai_b_ker_ck;
	} else if (cfg->has_sai_ker_ck) {
		ker_ck = &cfg->sai_ker_ck;
	} else {
		/* Kernel clock source not described in devicetree: rate unknown */
		return -ENODATA;
	}

	ret = clock_control_get_rate(DEVICE_DT_GET(STM32_CLOCK_CONTROL_NODE),
				     (clock_control_subsys_t)ker_ck, &ker_ck_freq);
	if (ret < 0) {
		return ret;
	}

	mckdiv = (cr1 & SAI_xCR1_MCKDIV_Msk) >> SAI_xCR1_MCKDIV_Pos;

	/* MCKDIV = 0 divides by 1 on all series */
	if (mckdiv == 0U) {
		*rate = ker_ck_freq;
	} else {
#if defined(SAI_xCR1_OSR)
		/* MCLK_x = SAI_CK_x / MCKDIV */
		*rate = ker_ck_freq / mckdiv;
#else
		/* SAI without OSR (F4, F7, older L4): MCLK_x = SAI_CK_x / (MCKDIV * 2) */
		*rate = ker_ck_freq / (mckdiv * 2U);
#endif /* SAI_xCR1_OSR */
	}

	return 0;
}

static DEVICE_API(clock_control, stm32_sai_mclk_api) = {
	.on = stm32_sai_mclk_on,
	.off = stm32_sai_mclk_off,
	.get_rate = stm32_sai_mclk_get_rate,
};

/* Sub-block B is always at offset 0x24 from its parent SAI, block A at 0x04, on every series */
#define STM32_SAI_MCLK_IS_SUB_B(sub)                                                               \
	((DT_REG_ADDR(sub) - DT_REG_ADDR(DT_PARENT(sub))) == 0x24U)

#define STM32_SAI_MCLK_KER_CK_INIT(sai, n)                                                         \
	COND_CODE_1(DT_CLOCKS_HAS_NAME(sai, n),                                                    \
		    (.n = STM32_DT_CLOCK_INFO_BY_NAME(sai, n), .has_##n = true,), ())

#define STM32_SAI_MCLK_CFG(mclk) CONCAT(stm32_sai_mclk_cfg_, DT_DEP_ORD(mclk))

/*
 * Use the I2S init priority: the device must not be initialized before its parent sub-block. The
 * SAI driver enables the SAI bus clock, which the sub-block registers need.
 */
#define STM32_SAI_MCLK_DEFINE(mclk)                                                                \
	static const struct stm32_sai_mclk_cfg STM32_SAI_MCLK_CFG(mclk) = {                        \
		.regs = (SAI_Block_TypeDef *)DT_REG_ADDR(DT_PARENT(mclk)),                         \
		STM32_SAI_MCLK_KER_CK_INIT(DT_GPARENT(mclk), sai_ker_ck)                           \
		STM32_SAI_MCLK_KER_CK_INIT(DT_GPARENT(mclk), sai_b_ker_ck)                         \
		.is_sub_b = STM32_SAI_MCLK_IS_SUB_B(DT_PARENT(mclk)),                              \
		.mclk_enable = DT_PROP(DT_PARENT(mclk), mclk_enable),                              \
	};                                                                                         \
	DEVICE_DT_DEFINE(mclk, NULL, NULL, NULL, &STM32_SAI_MCLK_CFG(mclk), POST_KERNEL,           \
			 CONFIG_I2S_INIT_PRIORITY, &stm32_sai_mclk_api);

#define STM32_SAI_SUB_MCLK_INIT(sub)                                                               \
	IF_ENABLED(DT_NODE_HAS_STATUS_OKAY(DT_CHILD(sub, mclk)),                                   \
		   (STM32_SAI_MCLK_DEFINE(DT_CHILD(sub, mclk))))

/* Same nodes as the SAI driver: enabled sub-blocks of enabled SAIs */
#define STM32_SAI_MCLK_INIT(sai) DT_FOREACH_CHILD_STATUS_OKAY(sai, STM32_SAI_SUB_MCLK_INIT)

DT_FOREACH_STATUS_OKAY(st_stm32_sai, STM32_SAI_MCLK_INIT)

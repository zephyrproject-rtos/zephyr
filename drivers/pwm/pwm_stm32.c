/*
 * Copyright (c) 2016 Linaro Limited.
 * Copyright (c) 2020 Teslabs Engineering S.L.
 * Copyright (c) 2023 Nobleo Technology
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT st_stm32_pwm

#include <errno.h>

#include <soc.h>
#include <stm32_ll_rcc.h>
#include <stm32_ll_tim.h>
#include <zephyr/drivers/dma.h>
#include <zephyr/cache.h>
#include <zephyr/drivers/pwm.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/reset.h>
#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/init.h>

#include <zephyr/drivers/clock_control/stm32_clock_control.h>
#include <zephyr/dt-bindings/pwm/stm32_pwm.h>

#include <zephyr/logging/log.h>
#include <zephyr/irq.h>

LOG_MODULE_REGISTER(pwm_stm32, CONFIG_PWM_LOG_LEVEL);

#ifdef CONFIG_STM32_HAL2
#define STM32_TIM_OCIDLESTATE_RESET	LL_TIM_OCIDLESTATE_RESET
#define STM32_TIM_OCIDLESTATE_SET	LL_TIM_OCIDLESTATE_SET
#define STM32_TIM_ACTIVEINPUT_DIRECT	LL_TIM_ACTIVEINPUT_DIRECT
#define STM32_TIM_ACTIVEINPUT_INDIRECT	LL_TIM_ACTIVEINPUT_INDIRECT
#else /* CONFIG_STM32_HAL2 */
#ifdef LL_TIM_OCIDLESTATE_LOW
#define STM32_TIM_OCIDLESTATE_RESET	LL_TIM_OCIDLESTATE_LOW
#endif /* LL_TIM_OCIDLESTATE_LOW */
#ifdef LL_TIM_OCIDLESTATE_HIGH
#define STM32_TIM_OCIDLESTATE_SET	LL_TIM_OCIDLESTATE_HIGH
#endif /* LL_TIM_OCIDLESTATE_HIGH */
#define STM32_TIM_ACTIVEINPUT_DIRECT	LL_TIM_ACTIVEINPUT_DIRECTTI
#define STM32_TIM_ACTIVEINPUT_INDIRECT	LL_TIM_ACTIVEINPUT_INDIRECTTI
#endif /* CONFIG_STM32_HAL2 */

/* L0 series MCUs only have 16-bit timers and don't have below macro defined */
#ifndef IS_TIM_32B_COUNTER_INSTANCE
#define IS_TIM_32B_COUNTER_INSTANCE(INSTANCE) (0)
#endif

/* Some series (e.g., WB0) don't support this feature and lack the macro */
#ifdef IS_TIM_MASTER_INSTANCE
#define HAS_MASTERMODE_SUPPORT 1
#else
#define HAS_MASTERMODE_SUPPORT 0
#define IS_TIM_MASTER_INSTANCE(INSTANCE) 0
#endif

#ifdef CONFIG_PWM_CAPTURE

/**
 * @brief Capture state when in 4-channel support mode
 */
enum capture_state {
	CAPTURE_STATE_IDLE = 0,
	CAPTURE_STATE_WAIT_FOR_UPDATE_EVENT = 1,
	CAPTURE_STATE_WAIT_FOR_PULSE_START = 2,
	CAPTURE_STATE_WAIT_FOR_PERIOD_END = 3
};

/** Return the complementary channel number
 * that is used to capture the end of the pulse.
 */
static const uint32_t complementary_channel[] = {2, 1, 4, 3};

struct pwm_stm32_capture_data {
	pwm_capture_callback_handler_t callback;
#if defined(CONFIG_PWM_CAPTURE_WITH_DMA)
	pwm_capture_multiple_callback_handler_t capture_multiple_callback;
	/* Application-provided sample buffers */
	uint32_t *capture_multiple_period_buf;
	uint32_t *capture_multiple_pulse_buf;
	size_t capture_multiple_buf_len;
#endif /* CONFIG_PWM_CAPTURE_WITH_DMA */
	void *user_data;
	uint32_t period;
	uint32_t pulse;
	uint32_t overflows;
	uint8_t skip_irq;
	bool capture_period;
	bool capture_pulse;
	bool continuous;
	uint8_t channel;
	uint8_t prescaler_bits;

	/* only used when four_channel_capture_support */
	enum capture_state state;
#ifdef CONFIG_PWM_CAPTURE_WITH_DMA
	/* DMA descriptors: slot 0 = period stream, slot 1 = pulse stream */
	struct dma_config dma_cfg[2];
	struct dma_block_config dma_blk[2];
	bool started;
#endif /* CONFIG_PWM_CAPTURE_WITH_DMA */
};

/* When PWM capture is done by resetting the counter with UIF then the
 * first capture is always nonsense, second is nonsense when polarity changed
 * This is not the case when using four-channel-support.
 */
#define SKIPPED_PWM_CAPTURES 2u

#endif /*CONFIG_PWM_CAPTURE*/

/** PWM data. */
struct pwm_stm32_data {
	/** Timer clock (Hz). */
	uint32_t tim_clk;
	/* Reset controller device configuration */
	const struct reset_dt_spec reset;
#ifdef CONFIG_PWM_CAPTURE
	struct pwm_stm32_capture_data capture;
#endif /* CONFIG_PWM_CAPTURE */
};

/** PWM configuration. */
struct pwm_stm32_config {
	TIM_TypeDef *timer;
	uint32_t prescaler;
	uint32_t countermode;
	uint32_t deadtime;
	uint32_t mastermode;
	uint32_t slavemode;
	uint32_t slave_trigger;
	const struct stm32_pclken *pclken;
	size_t pclk_len;
	const struct pinctrl_dev_config *pcfg;
#ifdef CONFIG_PWM_CAPTURE
	void (*irq_config_func)(const struct device *dev);
	const bool four_channel_capture_support;
#ifdef CONFIG_PWM_CAPTURE_WITH_DMA
	const struct device *dma_dev[4];
	uint32_t dma_channel[4];
	uint32_t dma_slot[4];
#endif /* CONFIG_PWM_CAPTURE_WITH_DMA */
#endif /* CONFIG_PWM_CAPTURE */
};

/** Maximum number of timer channels : some stm32 soc have 6 else only 4 */
#if defined(LL_TIM_CHANNEL_CH6)
#define TIMER_HAS_6CH 1
#define TIMER_MAX_CH 6u
#else
#define TIMER_HAS_6CH 0
#define TIMER_MAX_CH 4u
#endif

/** Channel to LL mapping. */
static const uint32_t ch2ll[TIMER_MAX_CH] = {
	LL_TIM_CHANNEL_CH1, LL_TIM_CHANNEL_CH2,
	LL_TIM_CHANNEL_CH3, LL_TIM_CHANNEL_CH4,
#if TIMER_HAS_6CH
	LL_TIM_CHANNEL_CH5, LL_TIM_CHANNEL_CH6
#endif
};

/** STM32 MCUs have between 1 and 4 complementary channels */
static const uint32_t ch2ll_n[] = {
#if defined(LL_TIM_CHANNEL_CH1N)
	LL_TIM_CHANNEL_CH1N,
#if defined(LL_TIM_CHANNEL_CH2N)
	LL_TIM_CHANNEL_CH2N,
#if defined(LL_TIM_CHANNEL_CH3N)
	LL_TIM_CHANNEL_CH3N,
#if defined(LL_TIM_CHANNEL_CH4N)
	LL_TIM_CHANNEL_CH4N,
#endif /* LL_TIM_CHANNEL_CH4N */
#endif /* LL_TIM_CHANNEL_CH3N */
#endif /* LL_TIM_CHANNEL_CH2N */
#endif /* LL_TIM_CHANNEL_CH1N */
};
/** Maximum number of complemented timer channels is ARRAY_SIZE(ch2ll_n)*/

#ifdef CONFIG_PWM_CAPTURE
static const uint32_t flag2icpsc[] = {
	LL_TIM_ICPSC_DIV1,
	LL_TIM_ICPSC_DIV2,
	LL_TIM_ICPSC_DIV4,
	LL_TIM_ICPSC_DIV8,
};
#endif /* CONFIG_PWM_CAPTURE */

/** Channel to compare set function mapping. */
static void (*const set_timer_compare[TIMER_MAX_CH])(TIM_TypeDef *,
						     uint32_t) = {
	LL_TIM_OC_SetCompareCH1, LL_TIM_OC_SetCompareCH2,
	LL_TIM_OC_SetCompareCH3, LL_TIM_OC_SetCompareCH4,
#if TIMER_HAS_6CH
	LL_TIM_OC_SetCompareCH5, LL_TIM_OC_SetCompareCH6
#endif
};

/** Channel to capture get function mapping. */
#if !defined(CONFIG_SOC_SERIES_STM32MP1X)
static uint32_t __maybe_unused (*const get_channel_capture[])(const TIM_TypeDef *) = {
#else
static uint32_t __maybe_unused (*const get_channel_capture[])(TIM_TypeDef *) = {
#endif
	LL_TIM_IC_GetCaptureCH1, LL_TIM_IC_GetCaptureCH2,
	LL_TIM_IC_GetCaptureCH3, LL_TIM_IC_GetCaptureCH4
};


/** Channel to enable capture interrupt mapping. */
static void __maybe_unused (*const enable_capture_interrupt[])(TIM_TypeDef *) = {
	LL_TIM_EnableIT_CC1, LL_TIM_EnableIT_CC2,
	LL_TIM_EnableIT_CC3, LL_TIM_EnableIT_CC4
};

/** Channel to disable capture interrupt mapping. */
static void __maybe_unused (*const disable_capture_interrupt[])(TIM_TypeDef *) = {
	LL_TIM_DisableIT_CC1, LL_TIM_DisableIT_CC2,
	LL_TIM_DisableIT_CC3, LL_TIM_DisableIT_CC4
};

/** Channel to is capture active flag mapping. */
#if !defined(CONFIG_SOC_SERIES_STM32MP1X)
static uint32_t __maybe_unused (*const is_capture_active[])(const TIM_TypeDef *) = {
#else
static uint32_t __maybe_unused (*const is_capture_active[])(TIM_TypeDef *) = {
#endif
	LL_TIM_IsActiveFlag_CC1, LL_TIM_IsActiveFlag_CC2,
	LL_TIM_IsActiveFlag_CC3, LL_TIM_IsActiveFlag_CC4
};

/** Channel to clearing capture flag mapping. */
static void __maybe_unused (*const clear_capture_interrupt[])(TIM_TypeDef *) = {
	LL_TIM_ClearFlag_CC1, LL_TIM_ClearFlag_CC2,
	LL_TIM_ClearFlag_CC3, LL_TIM_ClearFlag_CC4
};

#ifdef CONFIG_PWM_CAPTURE_WITH_DMA
static uint32_t (*const get_over_capture[])(const TIM_TypeDef *) = {
	LL_TIM_IsActiveFlag_CC1OVR, LL_TIM_IsActiveFlag_CC2OVR,
	LL_TIM_IsActiveFlag_CC3OVR, LL_TIM_IsActiveFlag_CC4OVR
};

static void (*const clear_over_capture[])(TIM_TypeDef *) = {
	LL_TIM_ClearFlag_CC1OVR, LL_TIM_ClearFlag_CC2OVR,
	LL_TIM_ClearFlag_CC3OVR, LL_TIM_ClearFlag_CC4OVR
};

/*
 * DMA-based capture of multiple samples
 *
 * Timer capture/compare events are streamed directly into application
 * buffers via DMA. This reduces CPU interrupt load
 * while collecting period and pulse samples.
 */

/* Ring-buffer slots. */
#define PWM_DMA_PERIOD_SLOT 0U
#define PWM_DMA_PULSE_SLOT  1U

/** Channel to capture/compare DMA-request enable mapping. */
static void (*const enable_dma_request[])(TIM_TypeDef *) = {
	LL_TIM_EnableDMAReq_CC1, LL_TIM_EnableDMAReq_CC2,
	LL_TIM_EnableDMAReq_CC3, LL_TIM_EnableDMAReq_CC4
};

/** Channel to capture/compare DMA-request disable mapping. */
static void (*const disable_dma_request[])(TIM_TypeDef *) = {
	LL_TIM_DisableDMAReq_CC1, LL_TIM_DisableDMAReq_CC2,
	LL_TIM_DisableDMAReq_CC3, LL_TIM_DisableDMAReq_CC4
};

static int pwm_stm32_disable_capture(const struct device *dev, uint32_t channel);
static void pwm_stm32_dma_callback(const struct device *dma_dev, void *user_data,
				   uint32_t dma_channel, int status);

static uintptr_t pwm_stm32_ccr_addr(TIM_TypeDef *timer, uint32_t channel)
{
	switch (channel) {
	case 1u:
		return (uintptr_t)&timer->CCR1;
	case 2u:
		return (uintptr_t)&timer->CCR2;
	case 3u:
		return (uintptr_t)&timer->CCR3;
	default:
		return (uintptr_t)&timer->CCR4;
	}
}

/*
 * Configure and start one circular capture DMA stream.
 *
 * @param tim_channel timer channel (1..4) whose CCRx feeds the stream
 * @param slot        ring-buffer slot (PWM_DMA_PERIOD_SLOT / PWM_DMA_PULSE_SLOT)
 * @param notify      true for the primary stream that drives the callback
 */
static int pwm_stm32_dma_capture_start(const struct device *dev, uint32_t tim_channel,
				       uint32_t slot, bool notify)
{
	const struct pwm_stm32_config *cfg = dev->config;
	struct pwm_stm32_data *data = dev->data;
	struct pwm_stm32_capture_data *cpt = &data->capture;
	TIM_TypeDef *timer = cfg->timer;
	const struct device *dma = cfg->dma_dev[tim_channel - 1u];
	struct dma_config *dma_cfg = &cpt->dma_cfg[slot];
	struct dma_block_config *blk = &cpt->dma_blk[slot];
	int ret;

	if ((dma == NULL) || !device_is_ready(dma)) {
		LOG_ERR("DMA controller for capture channel %u not ready", tim_channel);
		return -ENODEV;
	}

	*blk = (struct dma_block_config){
		.source_address = pwm_stm32_ccr_addr(timer, tim_channel),
		.dest_address = (slot == PWM_DMA_PERIOD_SLOT) ?
			(uintptr_t)cpt->capture_multiple_period_buf :
			(uintptr_t)cpt->capture_multiple_pulse_buf,
		.block_size = cpt->capture_multiple_buf_len * sizeof(uint32_t),
		.source_addr_adj = DMA_ADDR_ADJ_NO_CHANGE,
		.dest_addr_adj = DMA_ADDR_ADJ_INCREMENT,
		/* source_reload_en puts the STM32 DMA stream into circular mode */
		.source_reload_en = 1u,
		.dest_reload_en = 1u,
	};

	*dma_cfg = (struct dma_config){
		.channel_direction = PERIPHERAL_TO_MEMORY,
		.half_complete_callback_en = notify ? 1U : 0U,
		.complete_callback_en = notify ? 1U : 0U,
		.source_data_size = sizeof(uint32_t),
		.dest_data_size = sizeof(uint32_t),
		.source_burst_length = sizeof(uint32_t),
		.dest_burst_length = sizeof(uint32_t),
		.dma_slot = cfg->dma_slot[tim_channel - 1u],
		.block_count = 1u,
		.head_block = blk,
		.cyclic = 1u,
	};
	if (notify) {
		dma_cfg->dma_callback = pwm_stm32_dma_callback;
		dma_cfg->user_data = (void *)dev;
	}

	ret = sys_cache_data_flush_and_invd_range(
		(slot == PWM_DMA_PERIOD_SLOT) ? cpt->capture_multiple_period_buf :
						cpt->capture_multiple_pulse_buf,
		cpt->capture_multiple_buf_len * sizeof(uint32_t));
	if ((ret != 0) && (ret != -ENOTSUP)) {
		return ret;
	}

	clear_capture_interrupt[tim_channel - 1U](timer);
	clear_over_capture[tim_channel - 1U](timer);

	ret = dma_config(dma, cfg->dma_channel[tim_channel - 1u], dma_cfg);
	if (ret != 0) {
		LOG_ERR("dma_config failed for capture channel %u (%d)", tim_channel, ret);
		return ret;
	}

	ret = dma_start(dma, cfg->dma_channel[tim_channel - 1u]);
	if (ret != 0) {
		LOG_ERR("dma_start failed for capture channel %u (%d)", tim_channel, ret);
		return ret;
	}

	enable_dma_request[tim_channel - 1u](timer);

	return 0;
}

static void pwm_stm32_dma_capture_stop(const struct device *dev, uint32_t tim_channel)
{
	const struct pwm_stm32_config *cfg = dev->config;
	const struct device *dma = cfg->dma_dev[tim_channel - 1u];

	disable_dma_request[tim_channel - 1u](cfg->timer);

	if ((dma != NULL) && device_is_ready(dma)) {
		(void)dma_stop(dma, cfg->dma_channel[tim_channel - 1u]);
	}
}

/*
 * Start DMA capture on the given channel.
 *
 * Period is captured on the direct channel, pulse on its complementary
 * channel. The direct (period) stream owns the callback; when both period and
 * pulse are requested the pulse stream just fills its buffer in lockstep and is
 * read out from the same completion event.
 */
static int pwm_stm32_dma_start_capture(const struct device *dev, uint32_t channel)
{
	struct pwm_stm32_data *data = dev->data;
	struct pwm_stm32_capture_data *cpt = &data->capture;
	uint32_t comp = complementary_channel[channel - 1u];
	bool primary_is_period = cpt->capture_period;
	int ret;

	/* Primary stream (drives the callback) */
	if (primary_is_period) {
		ret = pwm_stm32_dma_capture_start(dev, channel, PWM_DMA_PERIOD_SLOT, true);
	} else {
		ret = pwm_stm32_dma_capture_start(dev, comp, PWM_DMA_PULSE_SLOT, true);
	}
	if (ret != 0) {
		return ret;
	}

	/* Secondary pulse stream, only when both period and pulse are wanted */
	if (cpt->capture_period && cpt->capture_pulse) {
		ret = pwm_stm32_dma_capture_start(dev, comp, PWM_DMA_PULSE_SLOT, false);
		if (ret != 0) {
			pwm_stm32_dma_capture_stop(dev, channel);
			return ret;
		}
	}

	cpt->started = true;

	return 0;
}

static void pwm_stm32_dma_stop_capture(const struct device *dev, uint32_t channel)
{
	struct pwm_stm32_data *data = dev->data;
	struct pwm_stm32_capture_data *cpt = &data->capture;
	uint32_t comp = complementary_channel[channel - 1u];
	uint32_t primary = cpt->capture_period ? channel : comp;

	if (!cpt->started) {
		return;
	}

	pwm_stm32_dma_capture_stop(dev, primary);
	if (cpt->capture_period && cpt->capture_pulse) {
		pwm_stm32_dma_capture_stop(dev, comp);
	}

	cpt->started = false;
}

static void pwm_stm32_dma_callback(const struct device *dma_dev, void *user_data,
				   uint32_t dma_channel, int status)
{
	const struct device *dev = user_data;
	const struct pwm_stm32_config *cfg = dev->config;
	struct pwm_stm32_data *data = dev->data;
	struct pwm_stm32_capture_data *cpt = &data->capture;
	size_t sample_offset = 0U;
	size_t sample_count = cpt->capture_multiple_buf_len / 2U;
	uint32_t primary = cpt->capture_period ? cpt->channel :
		complementary_channel[cpt->channel - 1U];
	int cb_status = 0;

	ARG_UNUSED(dma_dev);
	ARG_UNUSED(dma_channel);

	if (cpt->capture_multiple_callback == NULL) {
		return;
	}

	if (status < 0) {
		/*
		 * Stop capture on DMA error.
		 */
		pwm_stm32_dma_stop_capture(dev, cpt->channel);
		LL_TIM_SetUpdateSource(cfg->timer, LL_TIM_UPDATESOURCE_REGULAR);
		LL_TIM_CC_DisableChannel(cfg->timer, ch2ll[cpt->channel - 1u]);
		if (cpt->capture_pulse) {
			LL_TIM_CC_DisableChannel(cfg->timer,
				ch2ll[complementary_channel[cpt->channel - 1u] - 1u]);
		}

		cpt->capture_multiple_callback(dev, cpt->channel, NULL, NULL, 0u,
					       status, cpt->user_data);
		return;
	}

	if (status == DMA_STATUS_COMPLETE) {
		sample_offset = sample_count;
	} else if (status != DMA_STATUS_BLOCK) {
		LOG_ERR("Unexpected DMA callback status %d", status);
		return;
	}

	if (get_over_capture[primary - 1U](cfg->timer)) {
		clear_over_capture[primary - 1U](cfg->timer);
		cb_status = -EOVERFLOW;
	}
	if (cpt->capture_period && cpt->capture_pulse &&
	    get_over_capture[complementary_channel[cpt->channel - 1U] - 1U](cfg->timer)) {
		clear_over_capture[complementary_channel[cpt->channel - 1U] - 1U](cfg->timer);
		cb_status = -EOVERFLOW;
	}

	/*
	 * Invalidate only the completed window so the other half remains available
	 * to the DMA controller while the application processes this one.
	 */
	if (cpt->capture_period && cpt->capture_multiple_period_buf != NULL) {
		sys_cache_data_invd_range(&cpt->capture_multiple_period_buf[sample_offset],
					   sample_count * sizeof(uint32_t));
	}
	if (cpt->capture_pulse && cpt->capture_multiple_pulse_buf != NULL) {
		sys_cache_data_invd_range(&cpt->capture_multiple_pulse_buf[sample_offset],
					   sample_count * sizeof(uint32_t));
	}

	/* Notify the application that the selected window is ready. */
	cpt->capture_multiple_callback(dev, cpt->channel,
			    &cpt->capture_multiple_period_buf[sample_offset],
			    &cpt->capture_multiple_pulse_buf[sample_offset], sample_count,
			    cb_status, cpt->user_data);
}
#endif /* CONFIG_PWM_CAPTURE_WITH_DMA */

/**
 * Obtain LL polarity from PWM flags.
 *
 * @param flags PWM flags.
 *
 * @return LL polarity.
 */
static uint32_t get_polarity(pwm_flags_t flags)
{
	if ((flags & PWM_POLARITY_MASK) == PWM_POLARITY_NORMAL) {
		return LL_TIM_OCPOLARITY_HIGH;
	}

	return LL_TIM_OCPOLARITY_LOW;
}

/**
 * @brief  Check if LL counter mode is center-aligned.
 *
 * @param  ll_countermode LL counter mode.
 *
 * @return `true` when center-aligned, otherwise `false`.
 */
static inline bool is_center_aligned(const uint32_t ll_countermode)
{
	return ((ll_countermode == LL_TIM_COUNTERMODE_CENTER_DOWN) ||
		(ll_countermode == LL_TIM_COUNTERMODE_CENTER_UP) ||
		(ll_countermode == LL_TIM_COUNTERMODE_CENTER_UP_DOWN));
}

static void ll_tim_set_trigger_output(TIM_TypeDef *timer, uint32_t mode)
{
#if HAS_MASTERMODE_SUPPORT
	LL_TIM_SetTriggerOutput(timer, mode);
#else
	ARG_UNUSED(timer);
	ARG_UNUSED(mode);
#endif
}

static int pwm_stm32_set_cycles(const struct device *dev, uint32_t channel,
				uint32_t period_cycles, uint32_t pulse_cycles,
				pwm_flags_t flags)
{
	const struct pwm_stm32_config *cfg = dev->config;
	TIM_TypeDef *timer = cfg->timer;
#ifdef CONFIG_PWM_CAPTURE_WITH_DMA
	struct pwm_stm32_data *data = dev->data;
	struct pwm_stm32_capture_data *cpt = &data->capture;
#endif /* CONFIG_PWM_CAPTURE_WITH_DMA */

	uint32_t ll_channel;
	uint32_t current_ll_channel; /* complementary output if used */
	uint32_t negative_ll_channel;

	if (channel < 1u || channel > TIMER_MAX_CH) {
		LOG_ERR("Invalid channel (%d)", channel);
		return -EINVAL;
	}

	/*
	 * Non 32-bit timers count from 0 up to the value in the ARR register
	 * (16-bit). Thus period_cycles cannot be greater than UINT16_MAX + 1.
	 */
	if (!IS_TIM_32B_COUNTER_INSTANCE(timer) &&
	    (period_cycles > UINT16_MAX + 1)) {
		LOG_ERR("Cannot set PWM output, period cycles %u exceeds 16-bit timer limit.",
			period_cycles);
		return -ENOTSUP;
	}

#ifdef CONFIG_PWM_CAPTURE
	if (LL_TIM_IsEnabledIT_CC1(timer) || LL_TIM_IsEnabledIT_CC2(timer) ||
	    LL_TIM_IsEnabledIT_CC3(timer) || LL_TIM_IsEnabledIT_CC4(timer)) {
		LOG_ERR("Cannot set PWM output, capture in progress");
		return -EBUSY;
	}
#ifdef CONFIG_PWM_CAPTURE_WITH_DMA
	if (cpt->started) {
		LOG_ERR("Cannot set PWM output, DMA capture in progress");
		return -EBUSY;
	}
#endif /* CONFIG_PWM_CAPTURE_WITH_DMA */
#endif /* CONFIG_PWM_CAPTURE */

	ll_channel = ch2ll[channel - 1u];

	if (channel <= ARRAY_SIZE(ch2ll_n)) {
		negative_ll_channel = ch2ll_n[channel - 1u];
	} else {
		negative_ll_channel = 0;
	}

	/* in LL_TIM_CC_DisableChannel and LL_TIM_CC_IsEnabledChannel,
	 * the channel param could be the complementary one
	 */
	if ((flags & STM32_PWM_COMPLEMENTARY_MASK) == STM32_PWM_COMPLEMENTARY) {
		if (!negative_ll_channel) {
			/* setting a flag on a channel that has not this capability */
			LOG_ERR("Channel %d has NO complementary output", channel);
			return -EINVAL;
		}
		current_ll_channel = negative_ll_channel;
	} else {
		current_ll_channel = ll_channel;
	}

	if (period_cycles == 0u) {
		LL_TIM_CC_DisableChannel(timer, current_ll_channel);
		return 0;
	}

	if (cfg->countermode == LL_TIM_COUNTERMODE_UP) {
		/* remove 1 period cycle, accounts for 1 extra low cycle */
		period_cycles -= 1U;
	} else if (cfg->countermode == LL_TIM_COUNTERMODE_DOWN) {
		/* remove 1 pulse cycle, accounts for 1 extra high cycle */
		pulse_cycles -= 1U;
		/* remove 1 period cycle, accounts for 1 extra low cycle */
		period_cycles -= 1U;
	} else if (is_center_aligned(cfg->countermode)) {
		pulse_cycles /= 2U;
		period_cycles /= 2U;
	} else {
		return -ENOTSUP;
	}

	LL_TIM_OC_SetPolarity(timer, current_ll_channel, get_polarity(flags));
	set_timer_compare[channel - 1u](timer, pulse_cycles);
	LL_TIM_SetAutoReload(timer, period_cycles);

	if (!LL_TIM_CC_IsEnabledChannel(timer, current_ll_channel)) {
#ifdef CONFIG_PWM_CAPTURE
		if (IS_TIM_SLAVE_INSTANCE(timer) && !cfg->four_channel_capture_support) {
			LL_TIM_SetSlaveMode(timer,
					LL_TIM_SLAVEMODE_DISABLED);
			/* LL_TIM_TS_ITR0 is not defined on WB0, nor on WBA23/WBA25 (no TIM1) */
#ifdef LL_TIM_TS_ITR0
			LL_TIM_SetTriggerInput(timer, LL_TIM_TS_ITR0);
#endif
#if HAS_MASTERMODE_SUPPORT
			LL_TIM_DisableMasterSlaveMode(timer);
#endif
		}
#endif /* CONFIG_PWM_CAPTURE */

		LL_TIM_OC_SetMode(timer, ll_channel, LL_TIM_OCMODE_PWM1);
#ifdef STM32_TIM_OCIDLESTATE_RESET
		LL_TIM_OC_SetIdleState(timer, current_ll_channel, STM32_TIM_OCIDLESTATE_RESET);
#endif
		LL_TIM_CC_EnableChannel(timer, current_ll_channel);
		/* in LL_TIM_OC_EnablePreload, the channel is always the non-complementary */
		LL_TIM_OC_EnablePreload(timer, ll_channel);
		LL_TIM_GenerateEvent_UPDATE(timer);
	}

	return 0;
}

#ifdef CONFIG_PWM_CAPTURE
static void init_capture_channels(const struct device *dev, uint32_t channel,
				pwm_flags_t flags)
{
	const struct pwm_stm32_config *cfg = dev->config;
	TIM_TypeDef *timer = cfg->timer;
	bool is_inverted = (flags & PWM_POLARITY_MASK) == PWM_POLARITY_INVERTED;
	bool capture_pulse = (flags & PWM_CAPTURE_TYPE_PULSE) != 0u;
	uint32_t ll_channel = ch2ll[channel - 1];
	uint32_t ll_complementary_channel = ch2ll[complementary_channel[channel - 1] - 1];
	uint32_t prescaler_bits = (flags & STM32_PWM_CAPTURE_PSC_MASK) >> STM32_PWM_CAPTURE_PSC_POS;
	uint32_t icpsc = flag2icpsc[prescaler_bits];

	/* Setup main channel */
	LL_TIM_IC_SetPrescaler(timer, ll_channel, icpsc);
	LL_TIM_IC_SetFilter(timer, ll_channel, LL_TIM_IC_FILTER_FDIV1);
	LL_TIM_IC_SetActiveInput(timer, ll_channel, STM32_TIM_ACTIVEINPUT_DIRECT);
	LL_TIM_IC_SetPolarity(timer, ll_channel,
			      is_inverted ? LL_TIM_IC_POLARITY_FALLING : LL_TIM_IC_POLARITY_RISING);

	if (capture_pulse) {
		/* Setup complementary channel for pulse-width capture */
		LL_TIM_IC_SetPrescaler(timer, ll_complementary_channel, icpsc);
		LL_TIM_IC_SetFilter(timer, ll_complementary_channel, LL_TIM_IC_FILTER_FDIV1);
		LL_TIM_IC_SetActiveInput(timer, ll_complementary_channel,
					 STM32_TIM_ACTIVEINPUT_INDIRECT);
		LL_TIM_IC_SetPolarity(timer, ll_complementary_channel,
				      is_inverted ? LL_TIM_IC_POLARITY_RISING
						  : LL_TIM_IC_POLARITY_FALLING);
	}
}

static int pwm_stm32_configure_capture(const struct device *dev,
				       uint32_t channel, pwm_flags_t flags,
				       pwm_capture_callback_handler_t cb,
				       void *user_data)
{
	/*
	 * Capture is implemented in two different ways, depending on the
	 * four-channel-capture-support setting in the node.
	 *  - Two Channel Support:
	 *	Only two channels (1 and 2) are available for capture. It uses
	 *	the slave mode controller to reset the counter on each edge.
	 *  - Four Channel Support:
	 *	All four channels are available for capture. Instead of the
	 *	slave mode controller it uses the ISR to reset the counter.
	 *	This is slightly less accurate, but still within acceptable
	 *	bounds.
	 */

	const struct pwm_stm32_config *cfg = dev->config;
	TIM_TypeDef *timer = cfg->timer;
	struct pwm_stm32_data *data = dev->data;
	struct pwm_stm32_capture_data *cpt = &data->capture;
	uint32_t prescaler_bits = (flags & STM32_PWM_CAPTURE_PSC_MASK) >> STM32_PWM_CAPTURE_PSC_POS;

	if (!cfg->four_channel_capture_support) {
		if ((channel != 1u) && (channel != 2u)) {
			LOG_ERR("PWM capture only supported on first two channels");
			return -ENOTSUP;
		}
	} else {
		if ((channel < 1u) || (channel > 4u)) {
			LOG_ERR("PWM capture only exists on channels 1, 2, 3 and 4.");
			return -ENOTSUP;
		}
	}

	if (LL_TIM_IsEnabledIT_CC1(timer) || LL_TIM_IsEnabledIT_CC2(timer) ||
	    LL_TIM_IsEnabledIT_CC3(timer) || LL_TIM_IsEnabledIT_CC4(timer)) {
		LOG_ERR("PWM capture already in progress");
		return -EBUSY;
	}

	if (!(flags & PWM_CAPTURE_TYPE_MASK)) {
		LOG_ERR("No PWM capture type specified");
		return -EINVAL;
	}

	if (((flags & PWM_CAPTURE_TYPE_PULSE) != 0) && prescaler_bits != 0) {
		LOG_ERR("Input capture prescaler > 1 not supported with pulse capture");
		return -EINVAL;
	}

	if (!cfg->four_channel_capture_support && !IS_TIM_SLAVE_INSTANCE(timer)) {
		/* slave mode is only used when not in four channel mode */
		LOG_ERR("Timer does not support slave mode for PWM capture");
		return -ENOTSUP;
	}

	cpt->callback = cb; /* even if the cb is reset, this is not an error */
#ifdef CONFIG_PWM_CAPTURE_WITH_DMA
	/* Selecting the interrupt path clears any previous DMA sample callback. */
	cpt->capture_multiple_callback = NULL;
#endif /* CONFIG_PWM_CAPTURE_WITH_DMA */
	cpt->user_data = user_data;
	cpt->capture_period = (flags & PWM_CAPTURE_TYPE_PERIOD) ? true : false;
	cpt->capture_pulse = (flags & PWM_CAPTURE_TYPE_PULSE) ? true : false;
	cpt->continuous = (flags & PWM_CAPTURE_MODE_CONTINUOUS) ? true : false;
	cpt->prescaler_bits = prescaler_bits;

	/* Prevents faulty behavior while making changes */
	if (!cfg->four_channel_capture_support) {
		LL_TIM_SetSlaveMode(timer, LL_TIM_SLAVEMODE_DISABLED);
	}

	init_capture_channels(dev, channel, flags);

	if (!cfg->four_channel_capture_support) {
		if (channel == 1u) {
			LL_TIM_SetTriggerInput(timer, LL_TIM_TS_TI1FP1);
		} else {
			LL_TIM_SetTriggerInput(timer, LL_TIM_TS_TI2FP2);
		}
		LL_TIM_SetSlaveMode(timer, LL_TIM_SLAVEMODE_RESET);
	}

	if (!IS_TIM_32B_COUNTER_INSTANCE(timer)) {
		LL_TIM_SetAutoReload(timer, 0xffffu);
	} else {
		LL_TIM_SetAutoReload(timer, 0xffffffffu);
	}
	LL_TIM_EnableUpdateEvent(timer);

	return 0;
}

#ifdef CONFIG_PWM_CAPTURE_WITH_DMA
static int pwm_stm32_configure_capture_multiple(const struct device *dev,
					const struct pwm_capture_multiple *capture_multiple_cfg)
{
	const struct pwm_stm32_config *cfg = dev->config;
	struct pwm_stm32_data *data = dev->data;
	struct pwm_stm32_capture_data *cpt = &data->capture;
	size_t line_size;
	size_t window_size;
	int ret;

	if (capture_multiple_cfg == NULL || capture_multiple_cfg->callback == NULL) {
		LOG_ERR("PWM DMA capture requires a valid configuration and callback");
		return -EINVAL;
	}

	if (capture_multiple_cfg->period_buf == NULL || capture_multiple_cfg->pulse_buf == NULL) {
		LOG_ERR("PWM DMA capture requires application-provided buffers");
		return -EINVAL;
	}

	if ((capture_multiple_cfg->flags & PWM_CAPTURE_MODE_CONTINUOUS) == 0U) {
		return -ENOTSUP;
	}

	if ((capture_multiple_cfg->count < 2U) ||
	    (capture_multiple_cfg->count > UINT32_MAX / sizeof(uint32_t))) {
		LOG_ERR("PWM DMA capture buffer length is invalid");
		return -EINVAL;
	}
	if ((capture_multiple_cfg->count % 2U) != 0U) {
		LOG_ERR("Continuous PWM DMA capture buffer length must be even and >= 2");
		return -EINVAL;
	}

	line_size = sys_cache_data_line_size_get();
	window_size = (capture_multiple_cfg->count / 2U) * sizeof(uint32_t);
	if ((line_size != 0U) &&
	    (!IS_ALIGNED(capture_multiple_cfg->period_buf, line_size) ||
	     !IS_ALIGNED(capture_multiple_cfg->pulse_buf, line_size) ||
	     !IS_ALIGNED(window_size, line_size))) {
		LOG_ERR("Capture buffers and windows must be %zu-byte cache line aligned",
			line_size);
		return -EINVAL;
	}

	if (cfg->four_channel_capture_support) {
		LOG_ERR("PWM DMA capture requires slave-mode (2-channel) capture");
		return -ENOTSUP;
	}

	if (cpt->started) {
		LOG_ERR("PWM capture already in progress");
		return -EBUSY;
	}

	/*
	 * Reuse the common input-capture setup (slave-mode counter reset, input
	 * routing, ARR = max) then register the sample callback. The per-edge
	 * interrupt is never enabled for the DMA path.
	 */
	ret = pwm_stm32_configure_capture(dev, capture_multiple_cfg->channel,
					  capture_multiple_cfg->flags, NULL,
					  capture_multiple_cfg->user_data);
	if (ret != 0) {
		return ret;
	}

	/* Store application-provided buffers */
	cpt->capture_multiple_callback = capture_multiple_cfg->callback;
	cpt->capture_multiple_period_buf = capture_multiple_cfg->period_buf;
	cpt->capture_multiple_pulse_buf = capture_multiple_cfg->pulse_buf;
	cpt->capture_multiple_buf_len = capture_multiple_cfg->count;

	return 0;
}
#endif /* CONFIG_PWM_CAPTURE_WITH_DMA */

static int pwm_stm32_enable_capture(const struct device *dev, uint32_t channel)
{
	const struct pwm_stm32_config *cfg = dev->config;
	TIM_TypeDef *timer = cfg->timer;
	struct pwm_stm32_data *data = dev->data;
	struct pwm_stm32_capture_data *cpt = &data->capture;

	if (!cfg->four_channel_capture_support) {
		if ((channel != 1u) && (channel != 2u)) {
			LOG_ERR("PWM capture only supported on first two channels");
			return -ENOTSUP;
		}
	} else {
		if ((channel < 1u) || (channel > 4u)) {
			LOG_ERR("PWM capture only exists on channels 1, 2, 3 and 4.");
			return -ENOTSUP;
		}
	}

	if (LL_TIM_IsEnabledIT_CC1(timer) || LL_TIM_IsEnabledIT_CC2(timer) ||
	    LL_TIM_IsEnabledIT_CC3(timer) || LL_TIM_IsEnabledIT_CC4(timer)) {
		LOG_ERR("PWM capture already active");
		return -EBUSY;
	}

#ifdef CONFIG_PWM_CAPTURE_WITH_DMA
	if (cpt->started) {
		LOG_ERR("PWM capture already active");
		return -EBUSY;
	}

	if (cpt->capture_multiple_callback != NULL) {
		int ret;

		/* DMA capture path for multiple samples. */
		cpt->channel = channel;
		cpt->overflows = 0u;

		clear_capture_interrupt[channel - 1](timer);
		LL_TIM_ClearFlag_UPDATE(timer);
		LL_TIM_SetUpdateSource(timer, LL_TIM_UPDATESOURCE_COUNTER);

		ret = pwm_stm32_dma_start_capture(dev, channel);
		if (ret != 0) {
			return ret;
		}

		LL_TIM_CC_EnableChannel(timer, ch2ll[channel - 1]);
		if (cpt->capture_pulse) {
			LL_TIM_CC_EnableChannel(timer,
						ch2ll[complementary_channel[channel - 1] - 1]);
		}
		LL_TIM_GenerateEvent_UPDATE(timer);

		return 0;
	}
#endif /* CONFIG_PWM_CAPTURE_WITH_DMA */

	if (!data->capture.callback) {
		LOG_ERR("PWM capture not configured");
		return -EINVAL;
	}

	cpt->channel = channel;
	cpt->state = CAPTURE_STATE_WAIT_FOR_PULSE_START;
	data->capture.skip_irq = cfg->four_channel_capture_support ?  0 : SKIPPED_PWM_CAPTURES;
	data->capture.overflows = 0u;

	clear_capture_interrupt[channel - 1](timer);
	LL_TIM_ClearFlag_UPDATE(timer);

	LL_TIM_SetUpdateSource(timer, LL_TIM_UPDATESOURCE_COUNTER);

	enable_capture_interrupt[channel - 1](timer);

	LL_TIM_CC_EnableChannel(timer, ch2ll[channel - 1]);
	if (cpt->capture_pulse) {
		LL_TIM_CC_EnableChannel(timer, ch2ll[complementary_channel[channel - 1] - 1]);
	}
	LL_TIM_GenerateEvent_UPDATE(timer);

	return 0;
}

static int pwm_stm32_disable_capture(const struct device *dev, uint32_t channel)
{
	const struct pwm_stm32_config *cfg = dev->config;
	TIM_TypeDef *timer = cfg->timer;
	struct pwm_stm32_data *data = dev->data;
	struct pwm_stm32_capture_data *cpt = &data->capture;

	if (!cfg->four_channel_capture_support) {
		if ((channel != 1u) && (channel != 2u)) {
			LOG_ERR("PWM capture only supported on first two channels");
			return -ENOTSUP;
		}
	} else {
		if ((channel < 1u) || (channel > 4u)) {
			LOG_ERR("PWM capture only exists on channels 1, 2, 3 and 4.");
			return -ENOTSUP;
		}
	}

#ifdef CONFIG_PWM_CAPTURE_WITH_DMA
	if (cpt->started) {
		pwm_stm32_dma_stop_capture(dev, channel);

		LL_TIM_SetUpdateSource(timer, LL_TIM_UPDATESOURCE_REGULAR);
		LL_TIM_CC_DisableChannel(timer, ch2ll[channel - 1]);
		if (cpt->capture_pulse) {
			LL_TIM_CC_DisableChannel(timer,
					 ch2ll[complementary_channel[channel - 1] - 1]);
		}
		return 0;
	}
#endif /* CONFIG_PWM_CAPTURE_WITH_DMA */

#if HAS_MASTERMODE_SUPPORT
	/* Preventing desynchronization between master and slave instances
	 * triggered by software update events (LL_TIM_GenerateEvent_UPDATE) during reconfiguration
	 */
	if (cfg->mastermode != LL_TIM_TRGO_UPDATE || !is_center_aligned(cfg->countermode)) {
		LL_TIM_SetUpdateSource(timer, LL_TIM_UPDATESOURCE_REGULAR);
	}
#else /* HAS_MASTERMODE_SUPPORT */
	LL_TIM_SetUpdateSource(timer, LL_TIM_UPDATESOURCE_REGULAR);
#endif /* HAS_MASTERMODE_SUPPORT */

	disable_capture_interrupt[channel - 1](timer);

	LL_TIM_DisableIT_UPDATE(timer);
	LL_TIM_CC_DisableChannel(timer, ch2ll[channel - 1]);
	if (cpt->capture_pulse) {
		LL_TIM_CC_DisableChannel(timer, ch2ll[complementary_channel[channel - 1] - 1]);
	}

	return 0;
}

static void pwm_stm32_isr(const struct device *dev)
{
	const struct pwm_stm32_config *cfg = dev->config;
	TIM_TypeDef *timer = cfg->timer;
	struct pwm_stm32_data *data = dev->data;
	struct pwm_stm32_capture_data *cpt = &data->capture;
	uint8_t channel = cpt->channel;
	int status = 0;

	if (cpt->skip_irq != 0u) {
		if (LL_TIM_IsActiveFlag_UPDATE(timer)) {
			LL_TIM_ClearFlag_UPDATE(timer);
		}

		if (LL_TIM_IsActiveFlag_CC1(timer)
				|| LL_TIM_IsActiveFlag_CC2(timer)
				|| LL_TIM_IsActiveFlag_CC3(timer)
				|| LL_TIM_IsActiveFlag_CC4(timer)) {
			LL_TIM_ClearFlag_CC1(timer);
			LL_TIM_ClearFlag_CC2(timer);
			LL_TIM_ClearFlag_CC3(timer);
			LL_TIM_ClearFlag_CC4(timer);
			cpt->skip_irq--;
		}

		return;
	}

	if (LL_TIM_IsActiveFlag_UPDATE(timer)) {
		LL_TIM_ClearFlag_UPDATE(timer);
		if (cfg->four_channel_capture_support &&
				cpt->state == CAPTURE_STATE_WAIT_FOR_UPDATE_EVENT) {
			/* Special handling of UPDATE event in case it's triggered */
			cpt->state = CAPTURE_STATE_WAIT_FOR_PERIOD_END;
		} else {
			cpt->overflows++;
		}
	}

	if (!cfg->four_channel_capture_support) {
		if (is_capture_active[channel - 1](timer) ||
		    is_capture_active[complementary_channel[channel - 1] - 1](timer)) {
			clear_capture_interrupt[channel - 1](timer);
			clear_capture_interrupt
					[complementary_channel[channel - 1] - 1](timer);

			cpt->period = get_channel_capture[channel - 1](timer);
			cpt->pulse = get_channel_capture
					[complementary_channel[channel - 1] - 1](timer);
		}
	} else {
		if (cpt->state == CAPTURE_STATE_WAIT_FOR_PULSE_START &&
		    is_capture_active[channel - 1](timer)) {
			/* Reset the counter manually instead of automatically by HW
			 * This sets the pulse-start at 0 and makes the pulse-end
			 * and period related to that number. Sure we loose some
			 * accuracy but it's within acceptable range.
			 *
			 * This is done through an UPDATE event to also reset
			 * the prescalar. This could look like an overflow event
			 * and might therefore require special handling.
			 */
			cpt->state = CAPTURE_STATE_WAIT_FOR_UPDATE_EVENT;
			LL_TIM_GenerateEvent_UPDATE(timer);

		} else if ((cpt->state == CAPTURE_STATE_WAIT_FOR_UPDATE_EVENT ||
				cpt->state == CAPTURE_STATE_WAIT_FOR_PERIOD_END) &&
			    is_capture_active[channel - 1](timer)) {
			cpt->state = CAPTURE_STATE_IDLE;
			/* The end of the period. Both capture channels should now contain
			 * the timer value when the pulse and period ended respectively.
			 */
			cpt->pulse = get_channel_capture[complementary_channel[channel - 1] - 1]
					(timer);
			cpt->period = get_channel_capture[channel - 1](timer);
			/* Reset the counter manually for next cycle */
			LL_TIM_GenerateEvent_UPDATE(timer);
		}

		clear_capture_interrupt[channel - 1](timer);

		if (cpt->state != CAPTURE_STATE_IDLE) {
			/* Still waiting for a complete capture */
			return;
		}
	}

	if (cpt->overflows) {
		status = -ERANGE;
	}

	if (!cpt->continuous) {
		pwm_stm32_disable_capture(dev, channel);
	} else {
		cpt->overflows = 0u;
		cpt->state = CAPTURE_STATE_WAIT_FOR_PERIOD_END;
	}

	/*
	 * Compensate input capture prescaler by right-shifting the measured period.
	 * prescaler_bits: 0..3 correspond to division by 1, 2, 4 or 8.
	 * Pulse measurement enforces prescaler_bits == 0, no scaling is required in that case.
	 */
	cpt->period = cpt->period >> cpt->prescaler_bits;

	if (cpt->callback != NULL) {
		cpt->callback(dev, channel, cpt->capture_period ? cpt->period : 0u,
				cpt->capture_pulse ? cpt->pulse : 0u, status, cpt->user_data);
	}
}

#endif /* CONFIG_PWM_CAPTURE */

static int pwm_stm32_get_cycles_per_sec(const struct device *dev,
					uint32_t channel, uint64_t *cycles)
{
	struct pwm_stm32_data *data = dev->data;
	const struct pwm_stm32_config *cfg = dev->config;

	*cycles = (uint64_t)(data->tim_clk / (cfg->prescaler + 1));

	return 0;
}

static DEVICE_API(pwm, pwm_stm32_driver_api) = {
	.set_cycles = pwm_stm32_set_cycles,
	.get_cycles_per_sec = pwm_stm32_get_cycles_per_sec,
#ifdef CONFIG_PWM_CAPTURE
	.configure_capture = pwm_stm32_configure_capture,
#ifdef CONFIG_PWM_CAPTURE_WITH_DMA
	.configure_capture_multiple = pwm_stm32_configure_capture_multiple,
#endif /* CONFIG_PWM_CAPTURE_WITH_DMA */
	.enable_capture = pwm_stm32_enable_capture,
	.disable_capture = pwm_stm32_disable_capture,
#endif /* CONFIG_PWM_CAPTURE */
};

static int pwm_stm32_init(const struct device *dev)
{
	struct pwm_stm32_data *data = dev->data;
	const struct pwm_stm32_config *cfg = dev->config;
	TIM_TypeDef *timer = cfg->timer;
	const struct device *clk = DEVICE_DT_GET(STM32_CLOCK_CONTROL_NODE);
	uint32_t tim_clk;
	int r;

	/* Enable clock and store its speed */
	r = clock_control_on(clk, (clock_control_subsys_t)&cfg->pclken[0]);
	if (r < 0) {
		LOG_ERR("Could not initialize clock (%d)", r);
		return r;
	}

	if (cfg->pclk_len > 1) {
		/* Enable Timer clock source */
		r = clock_control_configure(clk, (clock_control_subsys_t)&cfg->pclken[1], NULL);
		if (r != 0) {
			LOG_ERR("Could not configure clock (%d)", r);
			return r;
		}

		r = clock_control_get_rate(clk, (clock_control_subsys_t)&cfg->pclken[1], &tim_clk);
	} else if (IS_ENABLED(CONFIG_SOC_SERIES_STM32MP1X) ||
		   IS_ENABLED(CONFIG_SOC_SERIES_STM32MP2X)) {
		/* No selectable source: the gate clock rate is the timer clock rate */
		r = clock_control_get_rate(clk, (clock_control_subsys_t)&cfg->pclken[0], &tim_clk);
	} else {
		LOG_ERR("Timer clock source is not specified");
		return -EINVAL;
	}
	if (r < 0) {
		LOG_ERR("Timer clock rate get error (%d)", r);
		return r;
	}

	data->tim_clk = tim_clk;

	/* Reset timer to default state using RCC */
	(void)reset_line_toggle_dt(&data->reset);

	/* configure pinmux */
	r = pinctrl_apply_state(cfg->pcfg, PINCTRL_STATE_DEFAULT);
	if (r < 0) {
		LOG_ERR("PWM pinctrl setup failed (%d)", r);
		return r;
	}

	/* initialize timer */
	LL_TIM_SetPrescaler(timer, cfg->prescaler);
	LL_TIM_SetAutoReload(timer, 0U);
	LL_TIM_EnableARRPreload(timer);

	if (IS_TIM_COUNTER_MODE_SELECT_INSTANCE(timer)) {
		LL_TIM_SetCounterMode(timer, cfg->countermode);
	}

	if (IS_TIM_CLOCK_DIVISION_INSTANCE(timer)) {
		LL_TIM_SetClockDivision(timer, LL_TIM_CLOCKDIVISION_DIV1);
	}

#ifdef IS_TIM_REPETITION_COUNTER_INSTANCE
	if (IS_TIM_REPETITION_COUNTER_INSTANCE(timer)) {
		LL_TIM_SetRepetitionCounter(timer, 0U);
	}
#endif

	if (IS_TIM_MASTER_INSTANCE(timer)) {
#if HAS_MASTERMODE_SUPPORT
		/* Preventing desynchronization between master and slave instances
		 * triggered by software update events (LL_TIM_GenerateEvent_UPDATE) during
		 * reconfiguration
		 */
		if (cfg->mastermode == LL_TIM_TRGO_UPDATE && is_center_aligned(cfg->countermode)) {
			LL_TIM_SetUpdateSource(timer, LL_TIM_UPDATESOURCE_COUNTER);
		}
#endif /* HAS_MASTERMODE_SUPPORT */
		ll_tim_set_trigger_output(timer, cfg->mastermode);
	} else {
		if (cfg->mastermode != 0) {
			LOG_ERR("%s: Timer does not support mastermode", dev->name);
			return -ENOTSUP;
		}
	}

	if (IS_TIM_SLAVE_INSTANCE(timer)) {
		LL_TIM_SetSlaveMode(timer, cfg->slavemode);
		LL_TIM_SetTriggerInput(timer, cfg->slave_trigger);
	} else {
		if (cfg->slavemode != LL_TIM_SLAVEMODE_DISABLED || cfg->slave_trigger != 0) {
			LOG_ERR("%s: Timer does not support slave mode", dev->name);
			return -ENOTSUP;
		}
	}

#ifdef IS_TIM_BREAK_INSTANCE
	/* Use the macro IS_TIM_BREAK_INSTANCE to check for supporting the
	 * break instance timers since some socs like L0/L1 will not
	 * compile and this checks explicitly for the api instead of the soc
	 */
	if (IS_TIM_BREAK_INSTANCE(timer)) {
		/* set the deadtime from the configuration */
		LL_TIM_OC_SetDeadTime(timer, cfg->deadtime);

		/* enable outputs and counter */
		LL_TIM_EnableAllOutputs(timer);
	} else if (cfg->deadtime != 0) {
		LOG_ERR("Setting deadtime %d on a non-break timer %s",
			cfg->deadtime, dev->name);
		return -ENOTSUP;
	}
#else
	if (cfg->deadtime != 0) {
		LOG_ERR("Setting deadtime %d on a non-break timer %s",
			cfg->deadtime, dev->name);
		return -ENOTSUP;
	}
#endif /* IS_TIM_BREAK_INSTANCE */

	LL_TIM_EnableCounter(timer);

#ifdef CONFIG_PWM_CAPTURE
	cfg->irq_config_func(dev);
#endif /* CONFIG_PWM_CAPTURE */

	return 0;
}

#define PWM(index) DT_INST_PARENT(index)

/*
 * The trigger input (TRGI) source is only used when the timer runs in slave
 * mode. Some series (e.g., WB0) lack some or all internal trigger (ITRx)
 * source macros, so only resolve LL_TIM_TS_* when slave mode is enabled;
 * otherwise use 0.
 */
#define PWM_SLAVE_TRIGGER(index)						\
	COND_CODE_0(DT_ENUM_HAS_VALUE(PWM(index), st_slavemode, disabled),	\
		    (CONCAT(LL_TIM_TS_,						\
			    DT_STRING_TOKEN(PWM(index),				\
					    st_trigger_selection))),		\
		    (0))

#ifdef CONFIG_PWM_CAPTURE
#define IRQ_CONNECT_AND_ENABLE_BY_NAME(index, name)				\
	{									\
		IRQ_CONNECT(DT_IRQ_BY_NAME(PWM(index), name, irq),		\
			    DT_IRQ_BY_NAME(PWM(index), name, priority),		\
			    pwm_stm32_isr, DEVICE_DT_INST_GET(index), 0);	\
		irq_enable(DT_IRQ_BY_NAME(PWM(index), name, irq));		\
	}

#define IRQ_CONNECT_AND_ENABLE_DEFAULT(index)					\
	{									\
		IRQ_CONNECT(DT_IRQN(PWM(index)),				\
			    DT_IRQ(PWM(index), priority),			\
			    pwm_stm32_isr, DEVICE_DT_INST_GET(index), 0);	\
		irq_enable(DT_IRQN(PWM(index)));				\
	}

#define IRQ_CONFIG_FUNC(index)                                                  \
	static void pwm_stm32_irq_config_func_##index(const struct device *dev)	\
	{									\
		COND_CODE_1(DT_IRQ_HAS_NAME(PWM(index), cc),			\
			    (IRQ_CONNECT_AND_ENABLE_BY_NAME(index, cc)),	\
			    (IRQ_CONNECT_AND_ENABLE_DEFAULT(index)))		\
	}

#ifdef CONFIG_PWM_CAPTURE_WITH_DMA
#define PWM_DMA_DEV_OR_NULL(index, name)					\
	COND_CODE_1(DT_INST_DMAS_HAS_NAME(index, name),				\
		    (DEVICE_DT_GET(DT_INST_DMAS_CTLR_BY_NAME(index, name))),	\
		    (NULL))

#define PWM_DMA_CH_OR_ZERO(index, name)						\
	COND_CODE_1(DT_INST_DMAS_HAS_NAME(index, name),				\
		    (DT_INST_DMAS_CELL_BY_NAME(index, name, channel)),		\
		    (0))

#define PWM_DMA_SLOT_OR_ZERO(index, name)					\
	COND_CODE_1(DT_INST_DMAS_HAS_NAME(index, name),				\
		    (DT_INST_DMAS_CELL_BY_NAME(index, name, slot)),		\
		    (0))

#define CAPTURE_DMA_INIT(index)							\
	.dma_dev = {								\
		PWM_DMA_DEV_OR_NULL(index, cc1),				\
		PWM_DMA_DEV_OR_NULL(index, cc2),				\
		PWM_DMA_DEV_OR_NULL(index, cc3),				\
		PWM_DMA_DEV_OR_NULL(index, cc4),				\
	},									\
	.dma_channel = {							\
		PWM_DMA_CH_OR_ZERO(index, cc1),					\
		PWM_DMA_CH_OR_ZERO(index, cc2),					\
		PWM_DMA_CH_OR_ZERO(index, cc3),					\
		PWM_DMA_CH_OR_ZERO(index, cc4),					\
	},									\
	.dma_slot = {								\
		PWM_DMA_SLOT_OR_ZERO(index, cc1),				\
		PWM_DMA_SLOT_OR_ZERO(index, cc2),				\
		PWM_DMA_SLOT_OR_ZERO(index, cc3),				\
		PWM_DMA_SLOT_OR_ZERO(index, cc4),				\
	},
#else /* CONFIG_PWM_CAPTURE_WITH_DMA */
#define CAPTURE_DMA_INIT(index)
#endif /* CONFIG_PWM_CAPTURE_WITH_DMA */

#define CAPTURE_INIT(index)									\
	.irq_config_func = pwm_stm32_irq_config_func_##index,					\
	.four_channel_capture_support = DT_INST_PROP(index, four_channel_capture_support),	\
	CAPTURE_DMA_INIT(index)
#else /* CONFIG_PWM_CAPTURE */
#define IRQ_CONFIG_FUNC(index)
#define CAPTURE_INIT(index)
#endif /* CONFIG_PWM_CAPTURE */

#define PWM_DEVICE_INIT(index)							\
	static struct pwm_stm32_data pwm_stm32_data_##index = {			\
		.reset = RESET_DT_SPEC_GET(PWM(index)),				\
	};									\
										\
	IRQ_CONFIG_FUNC(index)							\
										\
	PINCTRL_DT_INST_DEFINE(index);						\
										\
	static const struct stm32_pclken pclken_##index[] =			\
					STM32_DT_CLOCKS(PWM(index));		\
										\
	static const struct pwm_stm32_config pwm_stm32_config_##index = {	\
		.timer = (TIM_TypeDef *)DT_REG_ADDR(PWM(index)),		\
		.prescaler = DT_PROP(PWM(index), st_prescaler),			\
		.countermode = DT_PROP(PWM(index), st_countermode),		\
		.deadtime = DT_PROP(PWM(index), st_deadtime),			\
		.mastermode = COND_CODE_1(HAS_MASTERMODE_SUPPORT,		\
					  (CONCAT(LL_TIM_TRGO_,			\
						  DT_STRING_TOKEN(PWM(index),	\
						  st_mastermode))),		\
					  (0)),					\
		.slavemode = CONCAT(LL_TIM_SLAVEMODE_,				\
					DT_STRING_UPPER_TOKEN(PWM(index),	\
						st_slavemode)),			\
		.slave_trigger = PWM_SLAVE_TRIGGER(index),			\
		.pclken = pclken_##index,					\
		.pclk_len = DT_NUM_CLOCKS(PWM(index)),				\
		.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(index),			\
		CAPTURE_INIT(index)						\
	};									\
										\
	IF_ENABLED(CONFIG_PWM_CAPTURE, (					\
		BUILD_ASSERT(							\
			DT_INST_PROP(index, four_channel_capture_support) == 1	\
			|| CONCAT(LL_TIM_SLAVEMODE_,				\
				DT_STRING_UPPER_TOKEN(PWM(index), st_slavemode))\
			== LL_TIM_SLAVEMODE_DISABLED,				\
			"Slave mode is only compatible with capture mode in "	\
			"`four-channel-capture-support` mode!");		\
		)								\
	)									\
										\
	DEVICE_DT_INST_DEFINE(index, &pwm_stm32_init, NULL,			\
			    &pwm_stm32_data_##index,				\
			    &pwm_stm32_config_##index, POST_KERNEL,		\
			    CONFIG_PWM_INIT_PRIORITY,				\
			    &pwm_stm32_driver_api);

DT_INST_FOREACH_STATUS_OKAY(PWM_DEVICE_INIT)

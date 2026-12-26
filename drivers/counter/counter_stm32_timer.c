/*
 * Copyright (c) 2021 Kent Hall.
 * Copyright (c) 2026 Meta Platforms
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT st_stm32_counter

#include <zephyr/drivers/counter.h>
#include <zephyr/drivers/clock_control/stm32_clock_control.h>
#include <zephyr/drivers/dma.h>
#include <zephyr/drivers/reset.h>
#include <zephyr/irq.h>
#include <zephyr/cache.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/drivers/counter/stm32.h>
#include <zephyr/drivers/pinctrl.h>
#include <stm32_ll_tim.h>
#include <stm32_ll_rcc.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(counter_timer_stm32, CONFIG_COUNTER_LOG_LEVEL);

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

#ifndef LL_TIM_ACTIVEINPUT_DIRECTTI
#define LL_TIM_ACTIVEINPUT_DIRECTTI LL_TIM_ACTIVEINPUT_DIRECT
#endif

#ifndef LL_TIM_IC_POLARITY_BOTHEDGE
#define LL_TIM_IC_POLARITY_BOTHEDGE LL_TIM_IC_POLARITY_RISING_FALLING
#endif


/** Maximum number of timer channels. */
#define TIMER_MAX_CH 4U

/** Number of channels for timer by index. */
#define NUM_CH(timx)				\
	(IS_TIM_CC4_INSTANCE(timx) ? 4U :	\
	 (IS_TIM_CC3_INSTANCE(timx) ? 3U :	\
	  (IS_TIM_CC2_INSTANCE(timx) ? 2U :	\
	   (IS_TIM_CC1_INSTANCE(timx) ? 1U :	\
	    0U))))

/** Channel to compare set function mapping. */
static void(*const set_timer_compare[TIMER_MAX_CH])(TIM_TypeDef *,
						    uint32_t) = {
	LL_TIM_OC_SetCompareCH1, LL_TIM_OC_SetCompareCH2,
	LL_TIM_OC_SetCompareCH3, LL_TIM_OC_SetCompareCH4,
};

/** Channel to compare get function mapping. */
#if !defined(CONFIG_SOC_SERIES_STM32MP1X)
static uint32_t(*const get_timer_compare[TIMER_MAX_CH])(const TIM_TypeDef *) = {
	LL_TIM_OC_GetCompareCH1, LL_TIM_OC_GetCompareCH2,
	LL_TIM_OC_GetCompareCH3, LL_TIM_OC_GetCompareCH4,
};
#else
static uint32_t(*const get_timer_compare[TIMER_MAX_CH])(TIM_TypeDef *) = {
	LL_TIM_OC_GetCompareCH1, LL_TIM_OC_GetCompareCH2,
	LL_TIM_OC_GetCompareCH3, LL_TIM_OC_GetCompareCH4,
};
#endif

#ifdef CONFIG_COUNTER_CAPTURE
/** Channel to LL mapping. */
static const uint32_t ch2ll[TIMER_MAX_CH] = {
	LL_TIM_CHANNEL_CH1, LL_TIM_CHANNEL_CH2,
	LL_TIM_CHANNEL_CH3, LL_TIM_CHANNEL_CH4,
};

static uint32_t (*const get_timer_capture[TIMER_MAX_CH])(const TIM_TypeDef *) = {
	LL_TIM_IC_GetCaptureCH1, LL_TIM_IC_GetCaptureCH2,
	LL_TIM_IC_GetCaptureCH3, LL_TIM_IC_GetCaptureCH4,
};

static uint32_t (*const get_over_capture[TIMER_MAX_CH])(const TIM_TypeDef *) = {
	LL_TIM_IsActiveFlag_CC1OVR, LL_TIM_IsActiveFlag_CC2OVR,
	LL_TIM_IsActiveFlag_CC3OVR, LL_TIM_IsActiveFlag_CC4OVR,
};

static void (*const clear_over_capture[TIMER_MAX_CH])(TIM_TypeDef *) = {
	LL_TIM_ClearFlag_CC1OVR, LL_TIM_ClearFlag_CC2OVR,
	LL_TIM_ClearFlag_CC3OVR, LL_TIM_ClearFlag_CC4OVR,
};

#ifdef CONFIG_COUNTER_CAPTURE_WITH_DMA
static void (*const enable_dma_request[TIMER_MAX_CH])(TIM_TypeDef *timer) = {
	LL_TIM_EnableDMAReq_CC1, LL_TIM_EnableDMAReq_CC2,
	LL_TIM_EnableDMAReq_CC3, LL_TIM_EnableDMAReq_CC4,
};

static void (*const disable_dma_request[TIMER_MAX_CH])(TIM_TypeDef *timer) = {
	LL_TIM_DisableDMAReq_CC1, LL_TIM_DisableDMAReq_CC2,
	LL_TIM_DisableDMAReq_CC3, LL_TIM_DisableDMAReq_CC4,
};
#endif /* CONFIG_COUNTER_CAPTURE_WITH_DMA */
#endif /* CONFIG_COUNTER_CAPTURE */

/** Channel to interrupt enable function mapping. */
static void(*const enable_it[TIMER_MAX_CH])(TIM_TypeDef *) = {
	LL_TIM_EnableIT_CC1, LL_TIM_EnableIT_CC2,
	LL_TIM_EnableIT_CC3, LL_TIM_EnableIT_CC4,
};

/** Channel to interrupt enable function mapping. */
static void(*const disable_it[TIMER_MAX_CH])(TIM_TypeDef *) = {
	LL_TIM_DisableIT_CC1, LL_TIM_DisableIT_CC2,
	LL_TIM_DisableIT_CC3, LL_TIM_DisableIT_CC4,
};

#ifdef CONFIG_ASSERT
/** Channel to interrupt enable check function mapping. */
#if !defined(CONFIG_SOC_SERIES_STM32MP1X)
static uint32_t(*const check_it_enabled[TIMER_MAX_CH])(const TIM_TypeDef *) = {
	LL_TIM_IsEnabledIT_CC1, LL_TIM_IsEnabledIT_CC2,
	LL_TIM_IsEnabledIT_CC3, LL_TIM_IsEnabledIT_CC4,
};
#else
static uint32_t(*const check_it_enabled[TIMER_MAX_CH])(TIM_TypeDef *) = {
	LL_TIM_IsEnabledIT_CC1, LL_TIM_IsEnabledIT_CC2,
	LL_TIM_IsEnabledIT_CC3, LL_TIM_IsEnabledIT_CC4,
};
#endif
#endif

/** Channel to interrupt flag clear function mapping. */
static void(*const clear_it_flag[TIMER_MAX_CH])(TIM_TypeDef *) = {
	LL_TIM_ClearFlag_CC1, LL_TIM_ClearFlag_CC2,
	LL_TIM_ClearFlag_CC3, LL_TIM_ClearFlag_CC4,
};

struct counter_stm32_data {
	counter_top_callback_t top_cb;
	void *top_user_data;
	uint32_t guard_period;
	atomic_t cc_int_pending;
	uint32_t freq;
};

struct counter_stm32_ch_data {
	counter_alarm_callback_t alarm_cb;
#ifdef CONFIG_COUNTER_CAPTURE
	counter_capture_cb_t capture_cb;
	bool single_shot_capture;
#ifdef CONFIG_COUNTER_CAPTURE_WITH_DMA
	const struct device *dev;
	counter_capture_multiple_cb_t capture_multiple_cb;
	uint32_t *capture_multiple_ticks;
	size_t capture_multiple_count;
	struct dma_config dma_cfg;
	struct dma_block_config dma_block;
	uint8_t channel;
	bool dma_started;
#endif /* CONFIG_COUNTER_CAPTURE_WITH_DMA */
#endif /* CONFIG_COUNTER_CAPTURE */
	void *user_data;
};

struct counter_stm32_config {
	struct counter_config_info info;
	struct counter_stm32_ch_data *ch_data;
	TIM_TypeDef *timer;
	uint32_t prescaler;
	uint8_t mastermode;
	const struct stm32_pclken *pclken;
	size_t pclk_len;
	void (*irq_config_func)(const struct device *dev);
	uint32_t irqn;
	/* Reset controller device configuration */
	const struct reset_dt_spec reset;
#ifdef CONFIG_COUNTER_CAPTURE
	const struct pinctrl_dev_config *pcfg;
#ifdef CONFIG_COUNTER_CAPTURE_WITH_DMA
	const struct device *dma_dev[TIMER_MAX_CH];
	uint32_t dma_channel[TIMER_MAX_CH];
	uint32_t dma_slot[TIMER_MAX_CH];
#endif /* CONFIG_COUNTER_CAPTURE_WITH_DMA */
#endif /* CONFIG_COUNTER_CAPTURE */

	LOG_INSTANCE_PTR_DECLARE(log);
};

static int counter_stm32_start(const struct device *dev)
{
	const struct counter_stm32_config *config = dev->config;
	TIM_TypeDef *timer = config->timer;

	/* enable counter */
	LL_TIM_EnableCounter(timer);

	return 0;
}

static int counter_stm32_stop(const struct device *dev)
{
	const struct counter_stm32_config *config = dev->config;
	TIM_TypeDef *timer = config->timer;

	/* disable counter */
	LL_TIM_DisableCounter(timer);

	return 0;
}

static uint32_t counter_stm32_get_top_value(const struct device *dev)
{
	const struct counter_stm32_config *config = dev->config;

	return LL_TIM_GetAutoReload(config->timer);
}

static uint32_t counter_stm32_read(const struct device *dev)
{
	const struct counter_stm32_config *config = dev->config;

	return LL_TIM_GetCounter(config->timer);
}

static int counter_stm32_get_value(const struct device *dev, uint32_t *ticks)
{
	*ticks = counter_stm32_read(dev);
	return 0;
}

static int counter_stm32_reset(const struct device *dev)
{
	const struct counter_stm32_config *config = dev->config;

	LL_TIM_SetCounter(config->timer, 0);
	return 0;
}

static uint32_t counter_stm32_ticks_add(uint32_t val1, uint32_t val2, uint32_t top)
{
	uint32_t to_top;

	if (likely(IS_BIT_MASK(top))) {
		return (val1 + val2) & top;
	}

	to_top = top - val1;

	return (val2 <= to_top) ? val1 + val2 : val2 - to_top - 1U;
}

static uint32_t counter_stm32_ticks_sub(uint32_t val, uint32_t old, uint32_t top)
{
	if (likely(IS_BIT_MASK(top))) {
		return (val - old) & top;
	}

	/* if top is not 2^n-1 */
	return (val >= old) ? (val - old) : val + top + 1U - old;
}

static void counter_stm32_counter_stm32_set_cc_int_pending(const struct device *dev, uint8_t chan)
{
	const struct counter_stm32_config *config = dev->config;
	struct counter_stm32_data *data = dev->data;

	atomic_or(&data->cc_int_pending, BIT(chan));
	k_irq_set_pending(config->irqn);
}

static int counter_stm32_set_cc(const struct device *dev, uint8_t id,
				const struct counter_alarm_cfg *alarm_cfg)
{
	const struct counter_stm32_config *config = dev->config;
	struct counter_stm32_data *data = dev->data;

	__ASSERT_NO_MSG(data->guard_period < counter_stm32_get_top_value(dev));
	uint32_t val = alarm_cfg->ticks;
	uint32_t flags = alarm_cfg->flags;
	bool absolute = flags & COUNTER_ALARM_CFG_ABSOLUTE;
	bool irq_on_late;
	TIM_TypeDef *timer = config->timer;
	uint32_t top = counter_stm32_get_top_value(dev);
	int err = 0;
	uint32_t prev_val;
	uint32_t now;
	uint32_t diff;
	uint32_t max_rel_val;

	__ASSERT(!check_it_enabled[id](timer),
		 "Expected that CC interrupt is disabled.");

	/* First take care of a risk of an event coming from CC being set to
	 * next tick. Reconfigure CC to future (now tick is the furthest
	 * future).
	 */
	now = counter_stm32_read(dev);
	prev_val = get_timer_compare[id](timer);
	set_timer_compare[id](timer, now);
	clear_it_flag[id](timer);

	if (absolute) {
		max_rel_val = top - data->guard_period;
		irq_on_late = flags & COUNTER_ALARM_CFG_EXPIRE_WHEN_LATE;
	} else {
		/* If relative value is smaller than half of the counter range
		 * it is assumed that there is a risk of setting value too late
		 * and late detection algorithm must be applied. When late
		 * setting is detected, interrupt shall be triggered for
		 * immediate expiration of the timer. Detection is performed
		 * by limiting relative distance between CC and counter.
		 *
		 * Note that half of counter range is an arbitrary value.
		 */
		irq_on_late = val < (top / 2U);
		/* limit max to detect short relative being set too late. */
		max_rel_val = irq_on_late ? top / 2U : top;
		val = counter_stm32_ticks_add(now, val, top);
	}

	set_timer_compare[id](timer, val);

	/* decrement value to detect also case when val == counter_stm32_read(dev). Otherwise,
	 * condition would need to include comparing diff against 0.
	 */
	diff = counter_stm32_ticks_sub(counter_stm32_ticks_sub(val, 1U, top),
				       counter_stm32_read(dev), top);
	if (diff > max_rel_val) {
		if (absolute) {
			err = -ETIME;
		}

		/* Interrupt is triggered always for relative alarm and
		 * for absolute depending on the flag.
		 */
		if (irq_on_late) {
			counter_stm32_counter_stm32_set_cc_int_pending(dev, id);
		} else {
			config->ch_data[id].alarm_cb = NULL;
		}
	} else {
		enable_it[id](timer);
	}

	return err;
}

static int counter_stm32_set_alarm(const struct device *dev, uint8_t chan,
				   const struct counter_alarm_cfg *alarm_cfg)
{
	const struct counter_stm32_config *config = dev->config;
	struct counter_stm32_ch_data *chdata = &config->ch_data[chan];

	if (alarm_cfg->ticks >  counter_stm32_get_top_value(dev)) {
		return -EINVAL;
	}

	if (chdata->alarm_cb) {
		return -EBUSY;
	}

#ifdef CONFIG_COUNTER_CAPTURE
	/* Can't use channel if is used for a capture */
	if (LL_TIM_CC_IsEnabledChannel(config->timer, ch2ll[chan])) {
		LOG_ERR("%s: cannot use channel %d for alarm while capture is enabled",
			dev->name, chan);
		return -EBUSY;
	}
#endif /* CONFIG_COUNTER_CAPTURE */

	chdata->alarm_cb = alarm_cfg->callback;
	chdata->user_data = alarm_cfg->user_data;

	return counter_stm32_set_cc(dev, chan, alarm_cfg);
}

static int counter_stm32_cancel_alarm(const struct device *dev, uint8_t chan)
{
	const struct counter_stm32_config *config = dev->config;

	disable_it[chan](config->timer);
	config->ch_data[chan].alarm_cb = NULL;

	return 0;
}

static int counter_stm32_set_top_value(const struct device *dev,
				       const struct counter_top_cfg *cfg)
{
	const struct counter_stm32_config *config = dev->config;
	TIM_TypeDef *timer = config->timer;
	struct counter_stm32_data *data = dev->data;
	int err = 0;

	for (int i = 0; i < counter_get_num_of_channels(dev); i++) {
		/* Overflow can be changed only when all alarms are
		 * disabled.
		 */
		if (config->ch_data[i].alarm_cb) {
			return -EBUSY;
		}
	}

	LL_TIM_DisableIT_UPDATE(timer);
	LL_TIM_SetAutoReload(timer, cfg->ticks);
	LL_TIM_ClearFlag_UPDATE(timer);

	data->top_cb = cfg->callback;
	data->top_user_data = cfg->user_data;

	if (!(cfg->flags & COUNTER_TOP_CFG_DONT_RESET)) {
		LL_TIM_SetCounter(timer, 0);
	} else if (counter_stm32_read(dev) >= cfg->ticks) {
		err = -ETIME;
		if (cfg->flags & COUNTER_TOP_CFG_RESET_WHEN_LATE) {
			LL_TIM_SetCounter(timer, 0);
		}
	}

	if (cfg->callback) {
		LL_TIM_EnableIT_UPDATE(timer);
	}

	return err;
}

static uint32_t counter_stm32_get_pending_int(const struct device *dev)
{
	const struct counter_stm32_config *cfg = dev->config;
	uint32_t pending = 0;

	switch (counter_get_num_of_channels(dev)) {
	case 4U:
		pending |= LL_TIM_IsActiveFlag_CC4(cfg->timer);
		__fallthrough;
	case 3U:
		pending |= LL_TIM_IsActiveFlag_CC3(cfg->timer);
		__fallthrough;
	case 2U:
		pending |= LL_TIM_IsActiveFlag_CC2(cfg->timer);
		__fallthrough;
	case 1U:
		pending |= LL_TIM_IsActiveFlag_CC1(cfg->timer);
	}

	return !!pending;
}

static int counter_stm32_init_timer(const struct device *dev)
{
	const struct counter_stm32_config *cfg = dev->config;
	struct counter_stm32_data *data = dev->data;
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
		if (r < 0) {
			LOG_ERR("Timer clock rate get error (%d)", r);
			return r;
		}
	} else {
		LOG_ERR("Timer clock source is not specified");
		return -EINVAL;
	}

	data->freq = tim_clk / (cfg->prescaler + 1U);

	if (!device_is_ready(cfg->reset.dev)) {
		LOG_ERR("reset controller not ready");
		return -ENODEV;
	}

	/* Reset timer to default state using RCC */
	(void)reset_line_toggle_dt(&cfg->reset);

	/* config/enable IRQ */
	cfg->irq_config_func(dev);

#ifdef CONFIG_COUNTER_CAPTURE
	if (cfg->pcfg) {
		r = pinctrl_apply_state(cfg->pcfg, PINCTRL_STATE_DEFAULT);
		if (r < 0) {
			LOG_ERR("%s: Counter Capture pinctrl setup failed (%d)", dev->name, r);
			return r;
		}
	}
#endif /* CONFIG_COUNTER_CAPTURE */

	/* initialize timer */
	LL_TIM_SetPrescaler(timer, cfg->prescaler);
	LL_TIM_SetAutoReload(timer, counter_get_max_top_value(dev));

	if (IS_TIM_COUNTER_MODE_SELECT_INSTANCE(timer)) {
		LL_TIM_SetCounterMode(timer, LL_TIM_COUNTERMODE_UP);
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
		LL_TIM_SetTriggerOutput(timer, cfg->mastermode);
#endif
	} else {
		if (cfg->mastermode != 0) {
			LOG_ERR("%s: Timer does not support mastermode", dev->name);
			return -ENOTSUP;
		}
	}

	/* Generate an update event to reload the Prescaler
	 * and the repetition counter value (if applicable) immediately
	 */
	LL_TIM_GenerateEvent_UPDATE(timer);

	return 0;
}

static uint32_t counter_stm32_get_guard_period(const struct device *dev, uint32_t flags)
{
	struct counter_stm32_data *data = dev->data;

	ARG_UNUSED(flags);
	return data->guard_period;
}

static int counter_stm32_set_guard_period(const struct device *dev, uint32_t guard,
					  uint32_t flags)
{
	struct counter_stm32_data *data = dev->data;

	ARG_UNUSED(flags);
	__ASSERT_NO_MSG(guard < counter_stm32_get_top_value(dev));

	data->guard_period = guard;
	return 0;
}

static uint32_t counter_stm32_get_freq(const struct device *dev)
{
	struct counter_stm32_data *data = dev->data;

	return data->freq;
}

static int counter_stm32_set_value(const struct device *dev, uint32_t ticks)
{
	const struct counter_stm32_config *config = dev->config;
	TIM_TypeDef *timer = config->timer;

	LL_TIM_SetCounter(timer, ticks);

	return 0;
}


#ifdef CONFIG_COUNTER_CAPTURE
#ifdef CONFIG_COUNTER_CAPTURE_WITH_DMA
static void counter_stm32_dma_stop(const struct device *dev, uint8_t channel);

static uintptr_t counter_stm32_ccr_address(TIM_TypeDef *timer, uint8_t channel)
{
	switch (channel) {
	case 0U:
		return (uintptr_t)&timer->CCR1;
	case 1U:
		return (uintptr_t)&timer->CCR2;
	case 2U:
		return (uintptr_t)&timer->CCR3;
	default:
		return (uintptr_t)&timer->CCR4;
	}
}

static void counter_stm32_dma_callback(const struct device *dma_dev, void *user_data,
				       uint32_t dma_channel, int status)
{
	struct counter_stm32_ch_data *chdata = user_data;
	const struct counter_stm32_config *config = chdata->dev->config;
	counter_capture_multiple_cb_t capture_multiple_cb;
	size_t callback_count;
	uint32_t *callback_ticks;
	int cb_status = 0;

	ARG_UNUSED(dma_dev);
	ARG_UNUSED(dma_channel);

	capture_multiple_cb = chdata->capture_multiple_cb;
	if (capture_multiple_cb == NULL) {
		return;
	}

	if (status < 0) {
		disable_dma_request[chdata->channel](config->timer);
		LL_TIM_CC_DisableChannel(config->timer, ch2ll[chdata->channel]);
		chdata->capture_multiple_cb = NULL;
		capture_multiple_cb(chdata->dev, chdata->channel, NULL, 0U, status,
				    chdata->user_data);
		return;
	}

	callback_count = chdata->capture_multiple_count / 2U;
	callback_ticks = chdata->capture_multiple_ticks;
	if (status == DMA_STATUS_COMPLETE) {
		callback_ticks += callback_count;
	} else if (status != DMA_STATUS_BLOCK) {
		LOG_ERR("%s: unexpected DMA callback status %d", chdata->dev->name, status);
		return;
	}

	/* DMA capture does not enable the capture interrupt, so check CCxOF here. */
	if (get_over_capture[chdata->channel](config->timer)) {
		LOG_ERR("%s: overcapture on channel %d", chdata->dev->name, chdata->channel);
		clear_over_capture[chdata->channel](config->timer);
		cb_status = -EOVERFLOW;
	}

	sys_cache_data_invd_range(callback_ticks,
				  callback_count * sizeof(*callback_ticks));
	capture_multiple_cb(chdata->dev, chdata->channel, callback_ticks,
			    callback_count, cb_status, chdata->user_data);
}

static int counter_stm32_dma_start(const struct device *dev, uint8_t channel)
{
	const struct counter_stm32_config *config = dev->config;
	struct counter_stm32_ch_data *chdata = &config->ch_data[channel];
	const struct device *dma = config->dma_dev[channel];
	const size_t buffer_size = chdata->capture_multiple_count *
				   sizeof(*chdata->capture_multiple_ticks);
	int ret;

	if ((dma == NULL) || !device_is_ready(dma)) {
		return -ENODEV;
	}

	chdata->dma_block = (struct dma_block_config){
		.source_address = counter_stm32_ccr_address(config->timer, channel),
		.dest_address = (uintptr_t)chdata->capture_multiple_ticks,
		.block_size = buffer_size,
		.source_addr_adj = DMA_ADDR_ADJ_NO_CHANGE,
		.dest_addr_adj = DMA_ADDR_ADJ_INCREMENT,
		.source_reload_en = 1U,
		.dest_reload_en = 1U,
	};

	chdata->dma_cfg = (struct dma_config){
		.channel_direction = PERIPHERAL_TO_MEMORY,
		.half_complete_callback_en = 1U,
		.complete_callback_en = 1U,
		.source_data_size = sizeof(uint32_t),
		.dest_data_size = sizeof(uint32_t),
		.source_burst_length = sizeof(uint32_t),
		.dest_burst_length = sizeof(uint32_t),
		.dma_slot = config->dma_slot[channel],
		.block_count = 1U,
		.head_block = &chdata->dma_block,
		.cyclic = 1U,
		.dma_callback = counter_stm32_dma_callback,
		.user_data = chdata,
	};

	/* Write back and drop stale lines so they cannot overwrite DMA data later */
	ret = sys_cache_data_flush_and_invd_range(chdata->capture_multiple_ticks, buffer_size);
	if ((ret != 0) && (ret != -ENOTSUP)) {
		return ret;
	}

	/* Discard an overcapture left over from a previous run */
	clear_over_capture[channel](config->timer);

	ret = dma_config(dma, config->dma_channel[channel], &chdata->dma_cfg);
	if (ret != 0) {
		return ret;
	}

	ret = dma_start(dma, config->dma_channel[channel]);
	if (ret != 0) {
		return ret;
	}

	enable_dma_request[channel](config->timer);
	chdata->dma_started = true;

	return 0;
}

static void counter_stm32_dma_stop(const struct device *dev, uint8_t channel)
{
	const struct counter_stm32_config *config = dev->config;
	struct counter_stm32_ch_data *chdata = &config->ch_data[channel];
	const struct device *dma = config->dma_dev[channel];

	disable_dma_request[channel](config->timer);
	if ((dma != NULL) && device_is_ready(dma)) {
		(void)dma_stop(dma, config->dma_channel[channel]);
	}
	chdata->dma_started = false;
}
#endif /* CONFIG_COUNTER_CAPTURE_WITH_DMA */

static int counter_stm32_enable_capture(const struct device *dev, uint8_t chan)
{
	const struct counter_stm32_config *config = dev->config;
	TIM_TypeDef *timer = config->timer;
	struct counter_stm32_ch_data *chdata = &config->ch_data[chan];

	/* Prevent configuring capture on a channel already used for alarms */
	if (chdata->alarm_cb != NULL) {
		LOG_ERR("%s: Channel %d already configured for alarm, cannot set capture",
			dev->name, chan);
		return -EBUSY;
	}

	/* Make sure a capture callback is set */
	if ((chdata->capture_cb == NULL)
#ifdef CONFIG_COUNTER_CAPTURE_WITH_DMA
	    && (chdata->capture_multiple_cb == NULL)
#endif
	) {
		LOG_ERR("%s: Capture callback not set for channel %d, please configure",
			dev->name, chan);
		return -EINVAL;
	}

#ifdef CONFIG_COUNTER_CAPTURE_WITH_DMA
	if (chdata->capture_multiple_cb != NULL) {
		int ret = counter_stm32_dma_start(dev, chan);

		if (ret != 0) {
			return ret;
		}
	} else {
		enable_it[chan](timer);
	}
#else
	enable_it[chan](timer);
#endif /* CONFIG_COUNTER_CAPTURE_WITH_DMA */

	LL_TIM_CC_EnableChannel(timer, ch2ll[chan]);

	return 0;
}

static int counter_stm32_disable_capture(const struct device *dev, uint8_t chan)
{
	const struct counter_stm32_config *config = dev->config;
	struct counter_stm32_ch_data *chdata = &config->ch_data[chan];
	TIM_TypeDef *timer = config->timer;

	LL_TIM_CC_DisableChannel(timer, ch2ll[chan]);

#ifdef CONFIG_COUNTER_CAPTURE_WITH_DMA
	chdata->capture_multiple_cb = NULL;
	if (chdata->dma_started) {
		counter_stm32_dma_stop(dev, chan);
	}
#endif /* CONFIG_COUNTER_CAPTURE_WITH_DMA */

	/* disable interrupt */
	disable_it[chan](timer);
	chdata->capture_cb = NULL;

	return 0;
}

static int counter_stm32_capture_configure(const struct device *dev, uint8_t chan,
					      counter_capture_flags_t flags,
					      counter_capture_cb_t cb, void *user_data)
{
	const struct counter_stm32_config *config = dev->config;
	struct counter_stm32_ch_data *chdata = &config->ch_data[chan];
	TIM_TypeDef *timer = config->timer;
	uint32_t config_flags = LL_TIM_ACTIVEINPUT_DIRECTTI;

	/* Prevent configuring capture on a channel already used for alarms */
	if (chdata->alarm_cb != NULL) {
		LOG_ERR("%s: Channel %d already configured for alarm, cannot set capture",
			dev->name, chan);
		return -EBUSY;
	}

	/* Config is only writable when it is off */
	if (LL_TIM_CC_IsEnabledChannel(timer, ch2ll[chan])) {
		LOG_ERR("%s: Capture channel %d is enabled, cannot reconfigure", dev->name, chan);
		return -EBUSY;
	}

	/* Configure polarity */
	if ((flags & COUNTER_CAPTURE_BOTH_EDGES) == COUNTER_CAPTURE_BOTH_EDGES) {
		config_flags |= LL_TIM_IC_POLARITY_BOTHEDGE;
	} else if (flags & COUNTER_CAPTURE_FALLING_EDGE) {
		config_flags |= LL_TIM_IC_POLARITY_FALLING;
	} else if (flags & COUNTER_CAPTURE_RISING_EDGE) {
		config_flags |= LL_TIM_IC_POLARITY_RISING;
	} else {
		return -EINVAL;
	}

	/* Configure prescaler */
	switch (flags & COUNTER_CAPTURE_STM32_PRESCALER_DIV_MSK) {
	case COUNTER_CAPTURE_STM32_PRESCALER_DIV1:
		config_flags |= LL_TIM_ICPSC_DIV1;
		break;
	case COUNTER_CAPTURE_STM32_PRESCALER_DIV2:
		config_flags |= LL_TIM_ICPSC_DIV2;
		break;
	case COUNTER_CAPTURE_STM32_PRESCALER_DIV4:
		config_flags |= LL_TIM_ICPSC_DIV4;
		break;
	case COUNTER_CAPTURE_STM32_PRESCALER_DIV8:
		config_flags |= LL_TIM_ICPSC_DIV8;
		break;
	default:
		return -EINVAL;
	}

	/* Configure filter */
	switch (flags & COUNTER_CAPTURE_STM32_FILTER_MSK) {
	case COUNTER_CAPTURE_STM32_FILTER_DTS_DIV1_N1:
		config_flags |= LL_TIM_IC_FILTER_FDIV1;
		break;
	case COUNTER_CAPTURE_STM32_FILTER_TIM_KER_CK_N2:
		config_flags |= LL_TIM_IC_FILTER_FDIV1_N2;
		break;
	case COUNTER_CAPTURE_STM32_FILTER_TIM_KER_CK_N4:
		config_flags |= LL_TIM_IC_FILTER_FDIV1_N4;
		break;
	case COUNTER_CAPTURE_STM32_FILTER_TIM_KER_CK_N8:
		config_flags |= LL_TIM_IC_FILTER_FDIV1_N8;
		break;
	case COUNTER_CAPTURE_STM32_FILTER_DTS_DIV2_N6:
		config_flags |= LL_TIM_IC_FILTER_FDIV2_N6;
		break;
	case COUNTER_CAPTURE_STM32_FILTER_DTS_DIV2_N8:
		config_flags |= LL_TIM_IC_FILTER_FDIV2_N8;
		break;
	case COUNTER_CAPTURE_STM32_FILTER_DTS_DIV4_N6:
		config_flags |= LL_TIM_IC_FILTER_FDIV4_N6;
		break;
	case COUNTER_CAPTURE_STM32_FILTER_DTS_DIV4_N8:
		config_flags |= LL_TIM_IC_FILTER_FDIV4_N8;
		break;
	case COUNTER_CAPTURE_STM32_FILTER_DTS_DIV8_N6:
		config_flags |= LL_TIM_IC_FILTER_FDIV8_N6;
		break;
	case COUNTER_CAPTURE_STM32_FILTER_DTS_DIV8_N8:
		config_flags |= LL_TIM_IC_FILTER_FDIV8_N8;
		break;
	case COUNTER_CAPTURE_STM32_FILTER_DTS_DIV16_N5:
		config_flags |= LL_TIM_IC_FILTER_FDIV16_N5;
		break;
	case COUNTER_CAPTURE_STM32_FILTER_DTS_DIV16_N6:
		config_flags |= LL_TIM_IC_FILTER_FDIV16_N6;
		break;
	case COUNTER_CAPTURE_STM32_FILTER_DTS_DIV16_N8:
		config_flags |= LL_TIM_IC_FILTER_FDIV16_N8;
		break;
	case COUNTER_CAPTURE_STM32_FILTER_DTS_DIV32_N5:
		config_flags |= LL_TIM_IC_FILTER_FDIV32_N5;
		break;
	case COUNTER_CAPTURE_STM32_FILTER_DTS_DIV32_N6:
		config_flags |= LL_TIM_IC_FILTER_FDIV32_N6;
		break;
	case COUNTER_CAPTURE_STM32_FILTER_DTS_DIV32_N8:
		config_flags |= LL_TIM_IC_FILTER_FDIV32_N8;
		break;
	default:
		return -EINVAL;
	}

	chdata->capture_cb = cb;
#ifdef CONFIG_COUNTER_CAPTURE_WITH_DMA
	chdata->capture_multiple_cb = NULL;
#endif /* CONFIG_COUNTER_CAPTURE_WITH_DMA */
	chdata->user_data = user_data;
	chdata->single_shot_capture = (flags & COUNTER_CAPTURE_SINGLE_SHOT) ? true : false;

	/* Apply configuration */
	LL_TIM_IC_Config(timer, ch2ll[chan], config_flags);

	return 0;
}

#ifdef CONFIG_COUNTER_CAPTURE_WITH_DMA
static int counter_stm32_capture_multiple_configure(
	const struct device *dev, const struct counter_capture_multiple *capture_cfg)
{
	const struct counter_stm32_config *config = dev->config;
	struct counter_stm32_ch_data *chdata;
	size_t line_size;
	size_t half_size;
	int ret;

	if ((capture_cfg == NULL) || (capture_cfg->chan_id >= counter_get_num_of_channels(dev)) ||
	    (capture_cfg->ticks == NULL) || (capture_cfg->callback == NULL)) {
		return -EINVAL;
	}

	if ((capture_cfg->count < 2U) || ((capture_cfg->count % 2U) != 0U)) {
		LOG_ERR("%s: capture buffer size must be an even value >= 2 (got %zu)",
			dev->name, capture_cfg->count);
		return -EINVAL;
	}

	line_size = sys_cache_data_line_size_get();
	half_size = (capture_cfg->count / 2U) * sizeof(*capture_cfg->ticks);
	if ((line_size != 0U) &&
	    (!IS_ALIGNED(capture_cfg->ticks, line_size) || !IS_ALIGNED(half_size, line_size))) {
		LOG_ERR("%s: buffer and half-buffer size must be %zu-byte cache line aligned",
			dev->name, line_size);
		return -EINVAL;
	}

	if ((capture_cfg->flags & COUNTER_CAPTURE_SINGLE_SHOT) != 0U) {
		return -ENOTSUP;
	}

	if (config->dma_dev[capture_cfg->chan_id] == NULL) {
		return -ENODEV;
	}

	ret = counter_stm32_capture_configure(dev, capture_cfg->chan_id, capture_cfg->flags,
					      NULL, capture_cfg->user_data);
	if (ret != 0) {
		return ret;
	}

	chdata = &config->ch_data[capture_cfg->chan_id];
	chdata->dev = dev;
	chdata->channel = capture_cfg->chan_id;
	chdata->capture_multiple_cb = capture_cfg->callback;
	chdata->capture_multiple_ticks = capture_cfg->ticks;
	chdata->capture_multiple_count = capture_cfg->count;

	return 0;
}
#endif /* CONFIG_COUNTER_CAPTURE_WITH_DMA */
#endif

static void counter_stm32_top_irq_handle(const struct device *dev)
{
	struct counter_stm32_data *data = dev->data;

	counter_top_callback_t cb = data->top_cb;

	__ASSERT(cb != NULL, "top event enabled - expecting callback");
	cb(dev, data->top_user_data);
}

static void counter_stm32_irq_handle(const struct device *dev, uint32_t id)
{
	const struct counter_stm32_config *config = dev->config;
	struct counter_stm32_data *data = dev->data;
	TIM_TypeDef *timer = config->timer;

	struct counter_stm32_ch_data *chdata;

	atomic_and(&data->cc_int_pending, ~BIT(id));

	chdata = &config->ch_data[id];

#ifdef CONFIG_COUNTER_CAPTURE
	/* With Counter Capture, we need to check which mode it was configured for */
	if (LL_TIM_IC_GetActiveInput(timer, ch2ll[id]) == LL_TIM_ACTIVEINPUT_DIRECTTI) {
		counter_capture_cb_t cb = chdata->capture_cb;

		/*
		 * CCxOF is also set if at least two consecutive captures
		 * occurred whereas the flag was not cleared
		 */
		if (get_over_capture[id](timer)) {
			LOG_ERR("%s: overcapture on channel %d", dev->name, id);
			clear_over_capture[id](timer);
		}

		if (cb) {
			uint32_t cc_val = get_timer_capture[id](timer);
			uint32_t pol = LL_TIM_IC_GetPolarity(timer, ch2ll[id]);
			uint32_t filter = LL_TIM_IC_GetFilter(timer, ch2ll[id]);
			uint32_t prescaler = LL_TIM_IC_GetPrescaler(timer, ch2ll[id]);
			counter_capture_flags_t flags = 0;

			/* translate stm32 flags to zephyr flags */
			if (pol == LL_TIM_IC_POLARITY_RISING) {
				flags = COUNTER_CAPTURE_RISING_EDGE;
			} else if (pol == LL_TIM_IC_POLARITY_FALLING) {
				flags = COUNTER_CAPTURE_FALLING_EDGE;
			} else if (pol == LL_TIM_IC_POLARITY_BOTHEDGE) {
				flags = COUNTER_CAPTURE_BOTH_EDGES;
			}

			/* Set Vendor flags */
			flags |= FIELD_PREP(COUNTER_CAPTURE_STM32_FILTER_MSK, filter);
			flags |= FIELD_PREP(COUNTER_CAPTURE_STM32_PRESCALER_DIV_MSK, prescaler);

			/* For single shot capture, disable the channel after capture event */
			if (chdata->single_shot_capture) {
				flags |= COUNTER_CAPTURE_SINGLE_SHOT;
				counter_stm32_disable_capture(dev, id);
			} else {
				flags |= COUNTER_CAPTURE_CONTINUOUS;
			}

			cb(dev, id, flags, cc_val, chdata->user_data);
		}
	} else {
#endif
		counter_alarm_callback_t cb;

		/* alarm is one-shot, disable the interrupt after it fires */
		disable_it[id](timer);

		cb = chdata->alarm_cb;
		chdata->alarm_cb = NULL;

		if (cb) {
			uint32_t cc_val = get_timer_compare[id](timer);

			cb(dev, id, cc_val, chdata->user_data);
		}
#ifdef CONFIG_COUNTER_CAPTURE
	}
#endif
}

static DEVICE_API(counter, counter_stm32_driver_api) = {
	.start = counter_stm32_start,
	.stop = counter_stm32_stop,
	.get_value = counter_stm32_get_value,
	.reset = counter_stm32_reset,
	.set_alarm = counter_stm32_set_alarm,
	.cancel_alarm = counter_stm32_cancel_alarm,
	.set_top_value = counter_stm32_set_top_value,
	.get_pending_int = counter_stm32_get_pending_int,
	.get_top_value = counter_stm32_get_top_value,
	.get_guard_period = counter_stm32_get_guard_period,
	.set_guard_period = counter_stm32_set_guard_period,
	.get_freq = counter_stm32_get_freq,
	.set_value = counter_stm32_set_value,
#ifdef CONFIG_COUNTER_CAPTURE
	.enable_capture = counter_stm32_enable_capture,
	.disable_capture = counter_stm32_disable_capture,
	.capture_configure = counter_stm32_capture_configure,
#ifdef CONFIG_COUNTER_CAPTURE_WITH_DMA
	.capture_multiple_configure = counter_stm32_capture_multiple_configure,
#endif
#endif
};

#define TIM_IRQ_HANDLE_CC(timx, cc)						\
	do {									\
		bool hw_irq = LL_TIM_IsActiveFlag_CC##cc(timer) &&		\
			      LL_TIM_IsEnabledIT_CC##cc(timer);			\
		if (hw_irq || (data->cc_int_pending & BIT(cc - 1U))) {		\
			if (hw_irq) {						\
				LL_TIM_ClearFlag_CC##cc(timer);			\
			}							\
			counter_stm32_irq_handle(dev, cc - 1U);			\
		}								\
	} while (0)

static void counter_stm32_irq_handler_cc(const struct device *dev)
{
	const struct counter_stm32_config *config = dev->config;
	struct counter_stm32_data *data = dev->data;
	TIM_TypeDef *timer = config->timer;

	/* Capture compare events */
	switch (counter_get_num_of_channels(dev)) {
	case 4U:
		TIM_IRQ_HANDLE_CC(timer, 4);
		__fallthrough;
	case 3U:
		TIM_IRQ_HANDLE_CC(timer, 3);
		__fallthrough;
	case 2U:
		TIM_IRQ_HANDLE_CC(timer, 2);
		__fallthrough;
	case 1U:
		TIM_IRQ_HANDLE_CC(timer, 1);
		__fallthrough;
	default:
		break;
	}
}

static void counter_stm32_irq_handler_up(const struct device *dev)
{
	const struct counter_stm32_config *config = dev->config;
	TIM_TypeDef *timer = config->timer;

	/* TIM Update event */
	if (LL_TIM_IsActiveFlag_UPDATE(timer) && LL_TIM_IsEnabledIT_UPDATE(timer)) {
		LL_TIM_ClearFlag_UPDATE(timer);
		counter_stm32_top_irq_handle(dev);
	}
}

static void counter_stm32_irq_handler_brk_up_trg_com(const struct device *dev)
{
	counter_stm32_irq_handler_up(dev);
}

static void __maybe_unused counter_stm32_irq_handler_global(const struct device *dev)
{
	counter_stm32_irq_handler_cc(dev);
	counter_stm32_irq_handler_brk_up_trg_com(dev);
}

#define TIMER(idx)              DT_INST_PARENT(idx)

/** TIMx instance from DT */
#define TIM(idx) ((TIM_TypeDef *)DT_REG_ADDR(TIMER(idx)))

#if defined(CONFIG_GIC)
#define COUNTER_STM32_GET_IRQ_FLAGS(index, name) DT_IRQ_BY_NAME(TIMER(index), name, flags)
#else /* NVIC */
#define COUNTER_STM32_GET_IRQ_FLAGS(index, name) 0
#endif /* CONFIG_GIC */
#ifdef CONFIG_COUNTER_CAPTURE_WITH_DMA
#define COUNTER_DMA_DEV_OR_NULL(index, name)						\
	COND_CODE_1(DT_INST_DMAS_HAS_NAME(index, name),					\
		    (DEVICE_DT_GET(DT_INST_DMAS_CTLR_BY_NAME(index, name))), (NULL))

#define COUNTER_DMA_CH_OR_ZERO(index, name)						\
	COND_CODE_1(DT_INST_DMAS_HAS_NAME(index, name),					\
		    (DT_INST_DMAS_CELL_BY_NAME(index, name, channel)), (0U))

#define COUNTER_DMA_SLOT_OR_ZERO(index, name)						\
	DT_DMAS_CELL_BY_NAME_OR(DT_DRV_INST(index), name, slot, 0U)

#define COUNTER_DMA_INIT(index)								\
	.dma_dev = {									\
		COUNTER_DMA_DEV_OR_NULL(index, cc1),					\
		COUNTER_DMA_DEV_OR_NULL(index, cc2),					\
		COUNTER_DMA_DEV_OR_NULL(index, cc3),					\
		COUNTER_DMA_DEV_OR_NULL(index, cc4),					\
	},										\
	.dma_channel = {								\
		COUNTER_DMA_CH_OR_ZERO(index, cc1),					\
		COUNTER_DMA_CH_OR_ZERO(index, cc2),					\
		COUNTER_DMA_CH_OR_ZERO(index, cc3),					\
		COUNTER_DMA_CH_OR_ZERO(index, cc4),					\
	},										\
	.dma_slot = {									\
		COUNTER_DMA_SLOT_OR_ZERO(index, cc1),					\
		COUNTER_DMA_SLOT_OR_ZERO(index, cc2),					\
		COUNTER_DMA_SLOT_OR_ZERO(index, cc3),					\
		COUNTER_DMA_SLOT_OR_ZERO(index, cc4),					\
	},
#else
#define COUNTER_DMA_INIT(index)
#endif /* CONFIG_COUNTER_CAPTURE_WITH_DMA */

#define IRQ_CONNECT_AND_ENABLE_BY_NAME(index, name)				\
{										\
	IRQ_CONNECT(DT_IRQ_BY_NAME(TIMER(index), name, irq),			\
		    DT_IRQ_BY_NAME(TIMER(index), name, priority),		\
		    counter_stm32_irq_handler_##name, DEVICE_DT_INST_GET(index),	\
		    COUNTER_STM32_GET_IRQ_FLAGS(index, name));			\
	irq_enable(DT_IRQ_BY_NAME(TIMER(index), name, irq));			\
}

#define COUNTER_DEVICE_INIT(idx)						  \
	BUILD_ASSERT(DT_PROP(TIMER(idx), st_prescaler) <= 0xFFFF,		  \
		     "TIMER prescaler out of range");				  \
	BUILD_ASSERT(NUM_CH(TIM(idx)) <= TIMER_MAX_CH,				  \
		     "TIMER too many channels");				  \
										  \
	IF_ENABLED(CONFIG_COUNTER_CAPTURE,					  \
		(IF_ENABLED(DT_INST_PINCTRL_HAS_NAME(idx, default),		  \
		(PINCTRL_DT_INST_DEFINE(idx);))))				  \
										  \
	static struct counter_stm32_data counter##idx##_data;			  \
	static struct counter_stm32_ch_data counter##idx##_ch_data[TIMER_MAX_CH]; \
										  \
	static void counter_##idx##_stm32_irq_config(const struct device *dev)	  \
	{									  \
		IF_ENABLED(DT_IRQ_HAS_NAME(TIMER(idx), up),			  \
			(IRQ_CONNECT_AND_ENABLE_BY_NAME(idx, up)))		  \
		IF_ENABLED(DT_IRQ_HAS_NAME(TIMER(idx), brk_up_trg_com),		  \
			(IRQ_CONNECT_AND_ENABLE_BY_NAME(idx, brk_up_trg_com)))	  \
		COND_CASE_1(							  \
			DT_IRQ_HAS_NAME(TIMER(idx), cc),			  \
				(IRQ_CONNECT_AND_ENABLE_BY_NAME(idx, cc)),	  \
			DT_IRQ_HAS_NAME(TIMER(idx), global),			  \
				(IRQ_CONNECT_AND_ENABLE_BY_NAME(idx, global)),	  \
		(BUILD_ASSERT(0, "Timer has no 'cc' or 'global' interrupt!")))	  \
	}									  \
										  \
	static const struct stm32_pclken pclken_##idx[] =			  \
					STM32_DT_CLOCKS(TIMER(idx));		  \
										  \
	static const struct counter_stm32_config counter##idx##_config = {	  \
		.info = {							  \
			.max_top_value =					  \
				IS_TIM_32B_COUNTER_INSTANCE(TIM(idx)) ?		  \
				0xFFFFFFFF : 0x0000FFFF,			  \
			.flags = COUNTER_CONFIG_INFO_COUNT_UP,			  \
			.channels = NUM_CH(TIM(idx)),				  \
		},								  \
		.ch_data = counter##idx##_ch_data,				  \
		.timer = TIM(idx),						  \
		.prescaler = DT_PROP(TIMER(idx), st_prescaler),			  \
		.mastermode = COND_CODE_1(					  \
			HAS_MASTERMODE_SUPPORT,					  \
			(CONCAT(LL_TIM_TRGO_,					  \
				DT_STRING_TOKEN(DT_INST_PARENT(idx),		  \
				st_mastermode))),				  \
			(0)),							  \
		.pclken = pclken_##idx,						  \
		.pclk_len = DT_NUM_CLOCKS(TIMER(idx)),				  \
		.irq_config_func = counter_##idx##_stm32_irq_config,		  \
		.irqn = COND_CODE_1(DT_IRQ_HAS_NAME(TIMER(idx), cc),		  \
				    (DT_IRQ_BY_NAME(TIMER(idx), cc, irq)),	  \
				    (DT_IRQ_BY_NAME(TIMER(idx), global, irq))),	  \
		.reset = RESET_DT_SPEC_GET(TIMER(idx)),				  \
		IF_ENABLED(CONFIG_COUNTER_CAPTURE,				  \
			(.pcfg = COND_CODE_1(					  \
				DT_NODE_HAS_PROP(DT_DRV_INST(idx), pinctrl_0),	  \
				(PINCTRL_DT_INST_DEV_CONFIG_GET(idx)), (NULL)),)) \
		COUNTER_DMA_INIT(idx)						  \
	};									  \
										  \
	DEVICE_DT_INST_DEFINE(idx,						  \
			      counter_stm32_init_timer,				  \
			      NULL,						  \
			      &counter##idx##_data,				  \
			      &counter##idx##_config,				  \
			      PRE_KERNEL_1, CONFIG_COUNTER_INIT_PRIORITY,	  \
			      &counter_stm32_driver_api);

DT_INST_FOREACH_STATUS_OKAY(COUNTER_DEVICE_INIT)

/*
 * Copyright (c) 2022 KT-Elektronik, Klaucke und Partner GmbH
 * Copyright 2026 NXP
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 *
 * Counter driver for the Quad Timer through the MCUxpresso SDK. Based mainly on counter_mcux_gpt.c
 *
 * Each quad timer module has four channels (0-3) that can operate independently, but the Zephyr
 * counter-API does not support starting or stopping different channels independently. Hence, each
 * channel is represented as an independent counter device.
 */

#include <zephyr/drivers/counter.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/irq.h>
#include <fsl_qtmr.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/barrier.h>

LOG_MODULE_REGISTER(mcux_qtmr, CONFIG_COUNTER_LOG_LEVEL);

#ifdef CONFIG_COUNTER_CAPTURE
#define QTMR_CAPTURE_VALID_FLAGS \
	(COUNTER_CAPTURE_BOTH_EDGES | COUNTER_CAPTURE_SINGLE_SHOT)
#endif /* CONFIG_COUNTER_CAPTURE */

struct mcux_qtmr_config {
	/* info must be first element */
	struct counter_config_info info;
	const struct device *clock_dev;
	clock_control_subsys_t clock_subsys;
	TMR_Type *base;
	unsigned int irqn;
	clock_name_t clock_source;
	qtmr_channel_selection_t channel;
	qtmr_config_t qtmr_config;
	qtmr_counting_mode_t mode;
};

struct mcux_qtmr_data {
	counter_alarm_callback_t alarm_callback;
	counter_top_callback_t top_callback;
	void *alarm_user_data;
	void *top_user_data;
#ifdef CONFIG_COUNTER_CAPTURE
	counter_capture_cb_t capture_callback;
	void *capture_user_data;
	qtmr_input_capture_edge_t capture_edge;
	counter_capture_flags_t capture_flags;
	bool capture_single_shot;
#endif /* CONFIG_COUNTER_CAPTURE */
	qtmr_status_flags_t interrupt_mask;
	uint32_t freq;
	uint32_t guard_period;
	atomic_t irq_pending;
};

#ifdef CONFIG_COUNTER_CAPTURE
static int mcux_qtmr_disable_capture(const struct device *dev, uint8_t chan_id);
#endif /* CONFIG_COUNTER_CAPTURE */

/* Only one interrupt per QTMR module. Each of which has four timers. */
#define DT_DRV_COMPAT nxp_imx_qtmr

/**
 * @brief ISR for a specific timer channel
 *
 * @param dev	timer channel device
 */
void mcux_qtmr_timer_handler(const struct device *dev, uint32_t status)
{
	const struct mcux_qtmr_config *config = dev->config;
	struct mcux_qtmr_data *data = dev->data;
	uint32_t current = QTMR_GetCurrentTimerCount(config->base, config->channel);
	uint32_t clear_status = status;

#ifdef CONFIG_COUNTER_CAPTURE
	if ((status & kQTMR_EdgeFlag) && data->capture_callback) {
		counter_capture_cb_t capture_callback = data->capture_callback;
		void *capture_user_data = data->capture_user_data;
		counter_capture_flags_t capture_flags = data->capture_flags;
		uint32_t capture_ticks =
			config->base->CHANNEL[config->channel].CAPT;

		clear_status &= ~kQTMR_EdgeFlag;

		if (data->capture_single_shot) {
			capture_flags |= COUNTER_CAPTURE_SINGLE_SHOT;
			(void)mcux_qtmr_disable_capture(dev, 0);
		} else {
			capture_flags |= COUNTER_CAPTURE_CONTINUOUS;
			QTMR_ClearStatusFlags(config->base, config->channel,
					      kQTMR_EdgeFlag);
		}

		barrier_dsync_fence_full();
		capture_callback(dev, 0, capture_flags, capture_ticks,
				 capture_user_data);
	}
#endif /* CONFIG_COUNTER_CAPTURE */

	if (clear_status != 0U) {
		QTMR_ClearStatusFlags(config->base, config->channel,
				      clear_status);
		barrier_dsync_fence_full();
	}

	if ((status & kQTMR_Compare1Flag) && data->alarm_callback) {
		QTMR_DisableInterrupts(config->base, config->channel,
				       kQTMR_Compare1InterruptEnable);
		data->interrupt_mask &= ~kQTMR_Compare1InterruptEnable;
		counter_alarm_callback_t alarm_cb = data->alarm_callback;

		data->alarm_callback = NULL;
		/* each QTMR channel is exposed as its own counter device, so 0 is the
		 * only alarm channel this driver accepts. Report that rather than the
		 * hardware channel from the dts.
		 */
		alarm_cb(dev, 0, current, data->alarm_user_data);
	}

	if ((status & kQTMR_OverflowFlag) && data->top_callback) {
		data->top_callback(dev, data->top_user_data);
	}
}

/**
 * @brief ISR for the QTMR
 *
 * @param timers	array containing the counter devices for each channel of the timer module
 */
static void mcux_qtmr_isr(const struct device *timers[])
{
	/* the interrupt can be triggered by any of the four channels of the QTMR. Check status
	 * of all channels and trigger the ISR for the channel(s) that has/have triggered the
	 * interrupt.
	 */
	for (qtmr_channel_selection_t ch = kQTMR_Channel_0; ch <= kQTMR_Channel_3 ; ch++) {
		if (timers[ch] != NULL) {
			const struct mcux_qtmr_config *config = timers[ch]->config;
			struct mcux_qtmr_data *data = timers[ch]->data;

			uint32_t channel_status = QTMR_GetStatus(config->base, ch);
			bool sw_pending = (atomic_clear(&data->irq_pending) != 0);

			/* A late alarm forced through k_irq_set_pending() has no
			 * hardware compare flag set. Synthesize the compare event
			 * so the handler runs the alarm callback immediately.
			 */
			if (sw_pending) {
				channel_status |= kQTMR_Compare1Flag;
			}

			if (((channel_status & data->interrupt_mask) != 0) || sw_pending) {
				mcux_qtmr_timer_handler(timers[ch], channel_status);
			}
		}
	}
}

#define INIT_TIMER(node_id) [DT_PROP(node_id, channel)] = DEVICE_DT_GET(node_id),

#define QTMR_DEVICE_INIT_MCUX(n)							\
	static const struct device *const timers_##n[4] = {				\
		DT_FOREACH_CHILD_STATUS_OKAY(DT_DRV_INST(n), INIT_TIMER)		\
	};										\
	static int init_irq_##n(void)							\
	{										\
		IRQ_CONNECT(DT_INST_IRQN(n), DT_INST_IRQ(n, priority), mcux_qtmr_isr,	\
				timers_##n, 0);						\
		irq_enable(DT_INST_IRQN(n));						\
		return 0;								\
	}										\
											\
	SYS_INIT(init_irq_##n, POST_KERNEL, CONFIG_COUNTER_INIT_PRIORITY);

DT_INST_FOREACH_STATUS_OKAY(QTMR_DEVICE_INIT_MCUX)

#undef DT_DRV_COMPAT
#define DT_DRV_COMPAT nxp_imx_tmr

static int mcux_qtmr_start(const struct device *dev)
{
	const struct mcux_qtmr_config *config = dev->config;

	QTMR_StartTimer(config->base, config->channel, config->mode);

	return 0;
}

static int mcux_qtmr_stop(const struct device *dev)
{
	const struct mcux_qtmr_config *config = dev->config;

	QTMR_StopTimer(config->base, config->channel);

	return 0;
}

static int mcux_qtmr_get_value(const struct device *dev, uint32_t *ticks)
{
	const struct mcux_qtmr_config *config = dev->config;

	*ticks = QTMR_GetCurrentTimerCount(config->base, config->channel);
	return 0;
}

static int mcux_qtmr_reset(const struct device *dev)
{
	const struct mcux_qtmr_config *config = dev->config;

	if ((config->base->CHANNEL[config->channel].CTRL &
	     TMR_CTRL_DIR_MASK) != 0U) {
		config->base->CHANNEL[config->channel].CNTR = config->info.max_top_value;
	} else {
		config->base->CHANNEL[config->channel].CNTR = 0U;
	}

	return 0;
}

static int mcux_qtmr_set_alarm(const struct device *dev, uint8_t chan_id,
			      const struct counter_alarm_cfg *alarm_cfg)
{
	const struct mcux_qtmr_config *config = dev->config;
	struct mcux_qtmr_data *data = dev->data;
	uint32_t top_val = config->info.max_top_value;
	uint32_t flags = alarm_cfg->flags;
	uint32_t now;
	uint32_t target;
	uint32_t guard;
	bool irq_on_late;
	int err = 0;

	if (chan_id != 0) {
		LOG_ERR("Invalid channel id");
		return -EINVAL;
	}

	if (alarm_cfg->ticks > top_val) {
		LOG_ERR("Alarm ticks exceed top value");
		return -EINVAL;
	}

	if (data->alarm_callback) {
		return -EBUSY;
	}

#ifdef CONFIG_COUNTER_CAPTURE
	if (data->capture_callback) {
		return -EBUSY;
	}
#endif /* CONFIG_COUNTER_CAPTURE */

	now = QTMR_GetCurrentTimerCount(config->base, config->channel);
	target = alarm_cfg->ticks;

	if (flags & COUNTER_ALARM_CFG_ABSOLUTE) {
		__ASSERT_NO_MSG(data->guard_period < top_val);
		guard = data->guard_period;
		irq_on_late = !!(flags & COUNTER_ALARM_CFG_EXPIRE_WHEN_LATE);
	} else {
		/*
		 * If the relative value is smaller than half the counter range
		 * there is a risk of programming the compare register too late.
		 * In that case late detection is applied and, when late, the
		 * alarm is expired immediately instead of after a full wrap.
		 */
		irq_on_late = target < (top_val / 2U);
		guard = irq_on_late ? (top_val - top_val / 2U) : 0U;
		target += now;
	}

	target &= top_val;

	data->alarm_callback = alarm_cfg->callback;
	data->alarm_user_data = alarm_cfg->user_data;

	config->base->CHANNEL[config->channel].COMP1 = target;

	/* Clear any stale compare flag to prevent alarm firing immediately */
	QTMR_ClearStatusFlags(config->base, config->channel, kQTMR_Compare1Flag);

	data->interrupt_mask |= kQTMR_Compare1InterruptEnable;
	QTMR_EnableInterrupts(config->base, config->channel,
			      kQTMR_Compare1InterruptEnable);

	/*
	 * Re-read the counter after programming the compare register. If it
	 * has already advanced past the target by fewer than guard ticks,
	 * the alarm is late and would otherwise only expire after a full wrap.
	 */
	if (guard != 0U &&
	    ((QTMR_GetCurrentTimerCount(config->base, config->channel) - target) & top_val) <
		    guard) {
		if (flags & COUNTER_ALARM_CFG_ABSOLUTE) {
			err = -ETIME;
		}

		if (irq_on_late) {
			/*
			 * The shared QTMR ISR is driven by hardware status
			 * flags, so mark this channel software-pending before
			 * forcing the interrupt.
			 */
			atomic_set(&data->irq_pending, 1);
			k_irq_set_pending(config->irqn);
		} else {
			QTMR_DisableInterrupts(config->base, config->channel,
					       kQTMR_Compare1InterruptEnable);
			data->interrupt_mask &= ~kQTMR_Compare1InterruptEnable;
			data->alarm_callback = NULL;
		}
	}

	return err;
}

static int mcux_qtmr_cancel_alarm(const struct device *dev, uint8_t chan_id)
{
	const struct mcux_qtmr_config *config = dev->config;
	struct mcux_qtmr_data *data = dev->data;

	if (chan_id != 0) {
		LOG_ERR("Invalid channel id");
		return -EINVAL;
	}

	QTMR_DisableInterrupts(config->base, config->channel,
			       kQTMR_Compare1InterruptEnable);
	data->interrupt_mask &= ~kQTMR_Compare1InterruptEnable;
	data->alarm_callback = NULL;

	return 0;
}

static uint32_t mcux_qtmr_get_pending_int(const struct device *dev)
{
	const struct mcux_qtmr_config *config = dev->config;

	return QTMR_GetStatus(config->base, config->channel);
}

static uint32_t mcux_qtmr_get_guard_period(const struct device *dev, uint32_t flags)
{
	struct mcux_qtmr_data *data = dev->data;

	ARG_UNUSED(flags);

	return data->guard_period;
}

static int mcux_qtmr_set_guard_period(const struct device *dev, uint32_t ticks,
				      uint32_t flags)
{
	const struct mcux_qtmr_config *config = dev->config;
	struct mcux_qtmr_data *data = dev->data;

	ARG_UNUSED(flags);

	if (ticks >= config->info.max_top_value) {
		return -EINVAL;
	}

	data->guard_period = ticks;

	return 0;
}

static int mcux_qtmr_set_top_value(const struct device *dev,
				  const struct counter_top_cfg *cfg)
{
	const struct mcux_qtmr_config *config = dev->config;
	struct mcux_qtmr_data *data = dev->data;

	if (cfg->ticks != config->info.max_top_value) {
		LOG_ERR("Wrap can only be set to 0x%x",
			config->info.max_top_value);
		return -ENOTSUP;
	}

	if ((cfg->flags & COUNTER_TOP_CFG_DONT_RESET) == 0) {
		if ((config->base->CHANNEL[config->channel].CTRL & TMR_CTRL_DIR_MASK) != 0U) {
			/* counting down, reset to the maximum count */
			config->base->CHANNEL[config->channel].CNTR = config->info.max_top_value;
		} else {
			/* counting up, reset to 0 */
			config->base->CHANNEL[config->channel].CNTR = 0;
		}
	}

	if (cfg->callback != NULL) {
		data->top_callback = cfg->callback;
		data->top_user_data = cfg->user_data;

		data->interrupt_mask |= kQTMR_OverflowInterruptEnable;
		QTMR_EnableInterrupts(config->base, config->channel, kQTMR_OverflowInterruptEnable);
	}

	return 0;
}

static uint32_t mcux_qtmr_get_top_value(const struct device *dev)
{
	const struct mcux_qtmr_config *config = dev->config;

	return config->info.max_top_value;
}

static uint32_t mcux_qtmr_get_freq(const struct device *dev)
{
	struct mcux_qtmr_data *data = dev->data;

	return data->freq;
}

#ifdef CONFIG_COUNTER_CAPTURE
static bool mcux_qtmr_mode_uses_secondary_source(qtmr_counting_mode_t mode)
{
	return mode == kQTMR_PriSrcRiseEdgeSecInpHigh ||
	       mode == kQTMR_QuadCountMode ||
	       mode == kQTMR_PriSrcRiseEdgeSecDir ||
	       mode == kQTMR_SecSrcTrigPriCnt;
}

static int mcux_qtmr_capture_edge(counter_capture_flags_t flags,
				  qtmr_input_capture_edge_t *edge)
{
	if ((flags & ~QTMR_CAPTURE_VALID_FLAGS) != 0U) {
		return -EINVAL;
	}

	if ((flags & COUNTER_CAPTURE_BOTH_EDGES) ==
	    COUNTER_CAPTURE_BOTH_EDGES) {
		*edge = kQTMR_RisingAndFallingEdge;
	} else if ((flags & COUNTER_CAPTURE_FALLING_EDGE) != 0U) {
		*edge = kQTMR_FallingEdge;
	} else if ((flags & COUNTER_CAPTURE_RISING_EDGE) != 0U) {
		*edge = kQTMR_RisingEdge;
	} else {
		return -EINVAL;
	}

	return 0;
}

static int mcux_qtmr_capture_configure(const struct device *dev,
				       uint8_t chan_id,
				       counter_capture_flags_t flags,
				       counter_capture_cb_t cb,
				       void *user_data)
{
	const struct mcux_qtmr_config *config = dev->config;
	struct mcux_qtmr_data *data = dev->data;
	qtmr_input_capture_edge_t edge;
	int ret;

	if (chan_id != 0) {
		return -EINVAL;
	}

	if (cb == NULL) {
		return -EINVAL;
	}

	if (data->alarm_callback != NULL) {
		return -EBUSY;
	}

	if (mcux_qtmr_mode_uses_secondary_source(config->mode)) {
		return -ENOTSUP;
	}

	if ((data->interrupt_mask & kQTMR_EdgeInterruptEnable) != 0U) {
		return -EBUSY;
	}

	ret = mcux_qtmr_capture_edge(flags, &edge);
	if (ret != 0) {
		return ret;
	}

	data->capture_callback = cb;
	data->capture_user_data = user_data;
	data->capture_edge = edge;
	data->capture_flags = flags & COUNTER_CAPTURE_BOTH_EDGES;
	data->capture_single_shot = (flags & COUNTER_CAPTURE_SINGLE_SHOT) != 0U;

	return 0;
}

static int mcux_qtmr_enable_capture(const struct device *dev, uint8_t chan_id)
{
	const struct mcux_qtmr_config *config = dev->config;
	struct mcux_qtmr_data *data = dev->data;

	if (chan_id != 0) {
		return -EINVAL;
	}

	if (data->alarm_callback != NULL) {
		return -EBUSY;
	}

	if (data->capture_callback == NULL) {
		return -EINVAL;
	}

	if ((data->interrupt_mask & kQTMR_EdgeInterruptEnable) != 0U) {
		return -EBUSY;
	}

	QTMR_SetupInputCapture(config->base, config->channel,
			       config->qtmr_config.secondarySource, false,
			       false, data->capture_edge);
	QTMR_ClearStatusFlags(config->base, config->channel, kQTMR_EdgeFlag);

	data->interrupt_mask |= kQTMR_EdgeInterruptEnable;
	QTMR_EnableInterrupts(config->base, config->channel,
			      kQTMR_EdgeInterruptEnable);

	return 0;
}

static int mcux_qtmr_disable_capture(const struct device *dev, uint8_t chan_id)
{
	const struct mcux_qtmr_config *config = dev->config;
	struct mcux_qtmr_data *data = dev->data;

	if (chan_id != 0) {
		return -EINVAL;
	}

	QTMR_DisableInterrupts(config->base, config->channel,
			       kQTMR_EdgeInterruptEnable);
	data->interrupt_mask &= ~kQTMR_EdgeInterruptEnable;
	QTMR_SetupInputCapture(config->base, config->channel,
			       config->qtmr_config.secondarySource, false,
			       false, kQTMR_NoCapture);
	QTMR_ClearStatusFlags(config->base, config->channel, kQTMR_EdgeFlag);

	data->capture_callback = NULL;
	data->capture_user_data = NULL;
	data->capture_flags = 0U;
	data->capture_single_shot = false;

	return 0;
}
#endif /* CONFIG_COUNTER_CAPTURE */

/**
 * @brief look up table for dividers when using internal clock sources kQTMR_ClockDivide_1 to
 * kQTMR_ClockDivide_128
 */
static const uint8_t qtmr_primary_source_divider[] = {1, 2, 4, 8, 16, 32, 64, 128};

static int mcux_qtmr_init(const struct device *dev)
{
	const struct mcux_qtmr_config *config = dev->config;
	struct mcux_qtmr_data *data = dev->data;

	if (config->qtmr_config.primarySource < kQTMR_ClockDivide_1) {
		/* for external sources, use the value from the dts (if given) */
		data->freq = config->info.freq;
	} else {
		/* bus clock with divider */
		if (!device_is_ready(config->clock_dev)) {
			LOG_ERR("clock control device not ready");
			return -ENODEV;
		}

		if (clock_control_get_rate(config->clock_dev, config->clock_subsys,
					&data->freq)) {
			return -EINVAL;
		}

		data->freq /= qtmr_primary_source_divider[config->qtmr_config.primarySource -
								kQTMR_ClockDivide_1];
	}

	QTMR_Init(config->base, config->channel, &config->qtmr_config);

	return 0;
}

static DEVICE_API(counter, mcux_qtmr_driver_api) = {
	.start = mcux_qtmr_start,
	.stop = mcux_qtmr_stop,
	.reset = mcux_qtmr_reset,
	.get_value = mcux_qtmr_get_value,
	.set_alarm = mcux_qtmr_set_alarm,
	.cancel_alarm = mcux_qtmr_cancel_alarm,
	.set_top_value = mcux_qtmr_set_top_value,
	.get_pending_int = mcux_qtmr_get_pending_int,
	.get_top_value = mcux_qtmr_get_top_value,
	.get_freq = mcux_qtmr_get_freq,
	.get_guard_period = mcux_qtmr_get_guard_period,
	.set_guard_period = mcux_qtmr_set_guard_period,
#ifdef CONFIG_COUNTER_CAPTURE
	.capture_configure = mcux_qtmr_capture_configure,
	.enable_capture = mcux_qtmr_enable_capture,
	.disable_capture = mcux_qtmr_disable_capture,
#endif /* CONFIG_COUNTER_CAPTURE */
};

#define MCUX_QTMR_CLK_SUBSYS(n)                            \
	COND_CODE_1(DT_PHA_HAS_CELL_AT_IDX(DT_INST_PARENT(n), clocks, 0, name),    \
		((clock_control_subsys_t)DT_CLOCKS_CELL_BY_IDX(DT_INST_PARENT(n), 0, name)), \
		((clock_control_subsys_t)0))

#define TMR_DEVICE_INIT_MCUX(n)									\
	static struct mcux_qtmr_data mcux_qtmr_data_ ## n;					\
												\
	static const struct mcux_qtmr_config mcux_qtmr_config_ ## n = {				\
		.base = (void *)DT_REG_ADDR(DT_INST_PARENT(n)),					\
		.irqn = DT_IRQN(DT_INST_PARENT(n)),						\
		.clock_dev = DEVICE_DT_GET(DT_CLOCKS_CTLR(DT_INST_PARENT(n))),			\
		.clock_subsys = MCUX_QTMR_CLK_SUBSYS(n),				\
		.info = {									\
			.max_top_value = TMR_CNTR_COUNTER_MASK,					\
			.freq = DT_INST_PROP_OR(n, freq, 0),					\
			.channels = 1,								\
			.flags = COUNTER_CONFIG_INFO_COUNT_UP,					\
		},										\
		.channel = DT_INST_PROP(n, channel),						\
		.qtmr_config = {								\
			.debugMode = kQTMR_RunNormalInDebug,					\
			.enableExternalForce = false,						\
			.enableMasterMode = false,						\
			.faultFilterCount = DT_INST_PROP_OR(n, filter_count, 0),		\
			.faultFilterPeriod = DT_INST_PROP_OR(n, filter_period, 0),		\
			.primarySource = DT_INST_ENUM_IDX(n, primary_source),			\
			.secondarySource = DT_INST_ENUM_IDX_OR(n, secondary_source, 0),		\
		},										\
		.mode = DT_INST_ENUM_IDX(n, mode),						\
	};											\
												\
	DEVICE_DT_INST_DEFINE(n,								\
			    mcux_qtmr_init,							\
			    NULL,								\
			    &mcux_qtmr_data_ ## n,						\
			    &mcux_qtmr_config_ ## n,						\
			    POST_KERNEL,							\
			    CONFIG_COUNTER_INIT_PRIORITY,					\
			    &mcux_qtmr_driver_api);						\

DT_INST_FOREACH_STATUS_OKAY(TMR_DEVICE_INIT_MCUX)

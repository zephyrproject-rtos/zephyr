/*
 * Copyright 2021-2023, 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/counter.h>
#include <zephyr/drivers/wuc.h>
#include <zephyr/irq.h>
#include <fsl_rtc.h>
#include "fsl_power.h"
#include <zephyr/logging/log.h>
#include <soc.h>

LOG_MODULE_REGISTER(mcux_rtc, CONFIG_COUNTER_LOG_LEVEL);

struct mcux_lpc_rtc_data {
	counter_alarm_callback_t alarm_callback;
	counter_top_callback_t top_callback;
	void *alarm_user_data;
	void *top_user_data;
	uint32_t value;
	bool owns_rtc_enable;
};

struct mcux_lpc_rtc_config {
	struct counter_config_info info;
	RTC_Type *base;
	const struct device *rtc_dev;
	int (*irq_config_func)(const struct device *dev);
	/* Device defined as wake-up source */
	bool wakeup_source;
};

#if CONFIG_COUNTER_MCUX_LPC_RTC_HIGHRES
static void mcux_lpc_rtc_highres_isr(const struct device *dev);
#endif

static inline void mcux_lpc_rtc_update_ctrl(RTC_Type *base, uint32_t set, uint32_t clear)
{
	/* Acknowledge only the write-one-to-clear flags explicitly included in set. */
	uint32_t ctrl = base->CTRL & ~(RTC_CTRL_ALARM1HZ_MASK | RTC_CTRL_WAKE1KHZ_MASK);

#ifdef RTC_CTRL_OFD_MASK
	ctrl &= ~RTC_CTRL_OFD_MASK;
#endif

	base->CTRL = (ctrl & ~clear) | set;
}

static inline bool mcux_lpc_rtc_highres_is_running(RTC_Type *base)
{
	const uint32_t enables = RTC_CTRL_RTC_EN_MASK | RTC_CTRL_RTC1KHZ_EN_MASK;

	return (base->CTRL & enables) == enables;
}

#if CONFIG_COUNTER_MCUX_LPC_RTC_1HZ

#define DT_DRV_COMPAT nxp_lpc_rtc

static void mcux_lpc_rtc_isr(const struct device *dev)
{
	const struct counter_config_info *info = dev->config;
	const struct mcux_lpc_rtc_config *config =
		CONTAINER_OF(info, struct mcux_lpc_rtc_config, info);
	struct mcux_lpc_rtc_data *data = dev->data;
	counter_alarm_callback_t cb;
	uint32_t current = RTC_GetSecondsTimerCount(config->base);
	uint32_t pending;
	unsigned int key;

	LOG_DBG("Current time is %d ticks", current);

	if ((RTC_GetStatusFlags(config->base) & RTC_CTRL_ALARM1HZ_MASK) &&
	    (data->alarm_callback)) {
		cb = data->alarm_callback;
		data->alarm_callback = NULL;
		cb(dev, 0, current, data->alarm_user_data);
	}

	/*
	 * Clear any conditions to ack the IRQ
	 *
	 * callback may have already reset the alarm flag if a new
	 * alarm value was programmed to the TAR
	 */
	key = irq_lock();
	pending = RTC_GetStatusFlags(config->base) &
		  (RTC_CTRL_ALARM1HZ_MASK |
		   (config->rtc_dev == NULL ? RTC_CTRL_WAKE1KHZ_MASK : 0U));
	if (pending != 0U) {
		mcux_lpc_rtc_update_ctrl(config->base, pending, 0U);
	}
	irq_unlock(key);

#if CONFIG_COUNTER_MCUX_LPC_RTC_HIGHRES
	if (config->rtc_dev != NULL) {
		mcux_lpc_rtc_highres_isr(config->rtc_dev);
	}
#endif
}

static int mcux_lpc_rtc_start(const struct device *dev)
{
	const struct counter_config_info *info = dev->config;
	const struct mcux_lpc_rtc_config *config =
		CONTAINER_OF(info, struct mcux_lpc_rtc_config, info);
	unsigned int key = irq_lock();

	if (config->rtc_dev != NULL) {
		struct mcux_lpc_rtc_data *highres_data = config->rtc_dev->data;

		/* Keep the shared RTC clock running when the wake counter stops. */
		highres_data->owns_rtc_enable = false;
	}

	mcux_lpc_rtc_update_ctrl(config->base, RTC_CTRL_RTC_EN_MASK, 0U);
	irq_unlock(key);

	return 0;
}

static int mcux_lpc_rtc_stop(const struct device *dev)
{
	const struct counter_config_info *info = dev->config;
	const struct mcux_lpc_rtc_config *config =
		CONTAINER_OF(info, struct mcux_lpc_rtc_config, info);
	unsigned int key = irq_lock();

	if (config->rtc_dev != NULL && mcux_lpc_rtc_highres_is_running(config->base)) {
		/* The seconds counter cannot stop without stopping the wake counter. */
		irq_unlock(key);
		return -EBUSY;
	}

	mcux_lpc_rtc_update_ctrl(config->base, RTC_CTRL_ALARM1HZ_MASK, RTC_CTRL_RTC_EN_MASK);
	irq_unlock(key);

	return 0;
}

static uint32_t mcux_lpc_rtc_read(const struct device *dev)
{
	const struct counter_config_info *info = dev->config;
	const struct mcux_lpc_rtc_config *config =
		CONTAINER_OF(info, struct mcux_lpc_rtc_config, info);

	uint32_t ticks = RTC_GetSecondsTimerCount(config->base);

	return ticks;
}

static int mcux_lpc_rtc_get_value(const struct device *dev, uint32_t *ticks)
{
	*ticks = mcux_lpc_rtc_read(dev);
	return 0;
}

static int mcux_lpc_rtc_set_alarm(const struct device *dev, uint8_t chan_id,
			      const struct counter_alarm_cfg *alarm_cfg)
{
	const struct counter_config_info *info = dev->config;
	const struct mcux_lpc_rtc_config *config =
		CONTAINER_OF(info, struct mcux_lpc_rtc_config, info);
	const struct mcux_lpc_rtc_data *highres_data =
		config->rtc_dev != NULL ? config->rtc_dev->data : NULL;
	struct mcux_lpc_rtc_data *data = dev->data;
	uint32_t ticks = alarm_cfg->ticks;
	uint32_t current;
	unsigned int key;

	if (chan_id != 0U) {
		LOG_ERR("Invalid channel id");
		return -EINVAL;
	}

	key = irq_lock();
	if (data->alarm_callback != NULL ||
	    (highres_data != NULL && highres_data->owns_rtc_enable)) {
		irq_unlock(key);
		return -EBUSY;
	}

	current = mcux_lpc_rtc_read(dev);
	if ((alarm_cfg->flags & COUNTER_ALARM_CFG_ABSOLUTE) == 0) {
		/*
		 * A relative alarm cannot be late by definition, so the
		 * late check below only applies to absolute alarms.
		 */
		ticks += current;
	} else if (ticks <= current) {
		/*
		 * The RTC alarm fires when the seconds counter increments to
		 * equal the match value, so an absolute target at or before
		 * the current time can never match. Report it as late.
		 */
		irq_unlock(key);
		LOG_ERR("Absolute alarm was set too late");
		return -ETIME;
	}

	data->alarm_callback = alarm_cfg->callback;
	data->alarm_user_data = alarm_cfg->user_data;

	RTC_SetSecondsTimerMatch(config->base, ticks);
	irq_unlock(key);

	LOG_DBG("Current time is %d ticks", current);
	LOG_DBG("Alarm set to %d ticks", ticks);

	return 0;
}

static int mcux_lpc_rtc_cancel_alarm(const struct device *dev, uint8_t chan_id)
{
	struct mcux_lpc_rtc_data *data = dev->data;

	if (chan_id != 0U) {
		LOG_ERR("Invalid channel id");
		return -EINVAL;
	}

	data->alarm_callback = NULL;

	return 0;
}

static int mcux_lpc_rtc_set_top_value(const struct device *dev,
				  const struct counter_top_cfg *cfg)
{
	return -ENOTSUP;
}

static uint32_t mcux_lpc_rtc_get_pending_int(const struct device *dev)
{
	const struct counter_config_info *info = dev->config;
	const struct mcux_lpc_rtc_config *config =
		CONTAINER_OF(info, struct mcux_lpc_rtc_config, info);

	return RTC_GetStatusFlags(config->base) & RTC_CTRL_ALARM1HZ_MASK;
}

static uint32_t mcux_lpc_rtc_get_top_value(const struct device *dev)
{
	const struct counter_config_info *info = dev->config;

	return info->max_top_value;
}

static int mcux_lpc_rtc_init(const struct device *dev)
{
	const struct counter_config_info *info = dev->config;
	const struct mcux_lpc_rtc_config *config =
		CONTAINER_OF(info, struct mcux_lpc_rtc_config, info);
	int ret;

	RTC_Init(config->base);

	/* Issue a software reset to set the registers to init state */
	RTC_Reset(config->base);

	ret = config->irq_config_func(dev);

	if (ret != 0) {
		return ret;
	}

	if (config->wakeup_source) {
		/* Enable the bit to wakeup from Deep Power Down mode */
		RTC_EnableAlarmTimerInterruptFromDPD(config->base, true);
	}

	return 0;
}

static DEVICE_API(counter, mcux_rtc_driver_api) = {
	.start = mcux_lpc_rtc_start,
	.stop = mcux_lpc_rtc_stop,
	.get_value = mcux_lpc_rtc_get_value,
	.set_alarm = mcux_lpc_rtc_set_alarm,
	.cancel_alarm = mcux_lpc_rtc_cancel_alarm,
	.set_top_value = mcux_lpc_rtc_set_top_value,
	.get_pending_int = mcux_lpc_rtc_get_pending_int,
	.get_top_value = mcux_lpc_rtc_get_top_value,
};

#define COUNTER_LPC_RTC_WAKE_CHILD(node_id)						\
	IF_ENABLED(DT_NODE_HAS_COMPAT(node_id, nxp_lpc_rtc_highres), (node_id,))

#define COUNTER_LPC_RTC_WAKE_NODE(id)							\
	COND_CODE_1(IS_ENABLED(CONFIG_COUNTER_MCUX_LPC_RTC_HIGHRES),			\
		(GET_ARG_N(1, DT_INST_FOREACH_CHILD_STATUS_OKAY(id, COUNTER_LPC_RTC_WAKE_CHILD) \
			      DT_INVALID_NODE)), (DT_INVALID_NODE))

#define COUNTER_LPC_RTC_DEVICE(id)						\
	static int mcux_lpc_rtc_irq_config_##id(const struct device *dev);	\
	static const struct mcux_lpc_rtc_config mcux_lpc_rtc_config_##id = {	\
		.base = (RTC_Type *)DT_INST_REG_ADDR(id),			\
		.irq_config_func = mcux_lpc_rtc_irq_config_##id,		\
		.rtc_dev = DEVICE_DT_GET_OR_NULL(COUNTER_LPC_RTC_WAKE_NODE(id)),	\
		.info = {						\
			.max_top_value = UINT32_MAX,			\
			.freq = 1,					\
			.flags = COUNTER_CONFIG_INFO_COUNT_UP,		\
			.channels = 1,					\
		},							\
		.wakeup_source = DT_INST_PROP(id, wakeup_source)	\
	};								\
	static struct mcux_lpc_rtc_data mcux_lpc_rtc_data_##id;		\
	DEVICE_DT_INST_DEFINE(id, &mcux_lpc_rtc_init, NULL,		\
				&mcux_lpc_rtc_data_##id, &mcux_lpc_rtc_config_##id.info,	\
				POST_KERNEL, CONFIG_COUNTER_INIT_PRIORITY,		\
				&mcux_rtc_driver_api);					\
	static int mcux_lpc_rtc_irq_config_##id(const struct device *dev)	\
	{									\
		IRQ_CONNECT(DT_INST_IRQN(id),					\
			DT_INST_IRQ(id, priority),				\
			mcux_lpc_rtc_isr, DEVICE_DT_INST_GET(id), 0);		\
		irq_enable(DT_INST_IRQN(id));					\
		IF_ENABLED(CONFIG_PM, (                                                            \
			if (DT_INST_PROP(id, wakeup_source)) {                                     \
				COND_CODE_1(DT_INST_NODE_HAS_PROP(id, wakeup_ctrls), (             \
					const struct wuc_dt_spec wakeup =                          \
						WUC_DT_SPEC_INST_GET(id);                          \
					return wuc_enable_wakeup_source_dt(&wakeup);               \
				), (NXP_ENABLE_WAKEUP_SIGNAL(DT_INST_IRQN(id));))                  \
			}                                                                          \
		))                                                                                 \
		return 0;                                                                          \
	}

DT_INST_FOREACH_STATUS_OKAY(COUNTER_LPC_RTC_DEVICE)
#endif

#if CONFIG_COUNTER_MCUX_LPC_RTC_HIGHRES

#undef DT_DRV_COMPAT
#define DT_DRV_COMPAT nxp_lpc_rtc_highres

static void mcux_lpc_rtc_highres_reload(const struct device *dev, RTC_Type *base)
{
	/* The WAKE register must not be written while the counter is counting. */
	mcux_lpc_rtc_update_ctrl(base, RTC_CTRL_WAKE1KHZ_MASK, RTC_CTRL_RTC1KHZ_EN_MASK);
	base->WAKE = RTC_WAKE_VAL(counter_get_top_value(dev));
	mcux_lpc_rtc_update_ctrl(base, RTC_CTRL_RTC1KHZ_EN_MASK, 0U);
}

static void mcux_lpc_rtc_highres_isr(const struct device *dev)
{
	const struct counter_config_info *info = dev->config;
	const struct mcux_lpc_rtc_config *config =
		CONTAINER_OF(info, struct mcux_lpc_rtc_config, info);
	struct mcux_lpc_rtc_data *data = dev->data;
	counter_top_callback_t callback = NULL;
	void *user_data = NULL;
	unsigned int key = irq_lock();
	uint32_t pending = RTC_GetStatusFlags(config->base) &
			   (RTC_CTRL_WAKE1KHZ_MASK |
			    (config->rtc_dev == NULL ? RTC_CTRL_ALARM1HZ_MASK : 0U));

	if ((pending & RTC_CTRL_WAKE1KHZ_MASK) != 0U &&
	    mcux_lpc_rtc_highres_is_running(config->base)) {
		mcux_lpc_rtc_highres_reload(dev, config->base);
		pending &= ~RTC_CTRL_WAKE1KHZ_MASK;
		callback = data->top_callback;
		user_data = data->top_user_data;
	}

	if (pending != 0U) {
		mcux_lpc_rtc_update_ctrl(config->base, pending, 0U);
	}
	irq_unlock(key);

	if (callback != NULL) {
		callback(dev, user_data);
	}
}

static int mcux_lpc_rtc_highres_start(const struct device *dev)
{
	const struct counter_config_info *info = dev->config;
	const struct mcux_lpc_rtc_config *config =
		CONTAINER_OF(info, struct mcux_lpc_rtc_config, info);
	const struct mcux_lpc_rtc_data *seconds_data =
		config->rtc_dev != NULL ? config->rtc_dev->data : NULL;
	struct mcux_lpc_rtc_data *data = dev->data;
	unsigned int key = irq_lock();

	/* The 1 kHz counter needs the master enable even when the 1 Hz device is stopped. */
	if ((config->base->CTRL & RTC_CTRL_RTC_EN_MASK) == 0U) {
		uint32_t set = RTC_CTRL_RTC_EN_MASK;

		if (seconds_data != NULL) {
			/* Do not restart an armed alarm on the stopped 1 Hz counter. */
			if (seconds_data->alarm_callback != NULL) {
				irq_unlock(key);
				return -EBUSY;
			}

			/* Move the stale match behind the stopped count. */
			RTC_SetSecondsTimerMatch(config->base,
						 RTC_GetSecondsTimerCount(config->base) - 1U);
			set |= RTC_CTRL_ALARM1HZ_MASK;
		}

		mcux_lpc_rtc_update_ctrl(config->base, set, 0U);
		data->owns_rtc_enable = true;
	}

	mcux_lpc_rtc_highres_reload(dev, config->base);
	irq_unlock(key);

	return 0;
}

static int mcux_lpc_rtc_highres_stop(const struct device *dev)
{
	const struct counter_config_info *info = dev->config;
	const struct mcux_lpc_rtc_config *config =
		CONTAINER_OF(info, struct mcux_lpc_rtc_config, info);
	struct mcux_lpc_rtc_data *data = dev->data;
	uint32_t clear = RTC_CTRL_RTC1KHZ_EN_MASK;
	unsigned int key = irq_lock();

	if (config->rtc_dev == NULL || data->owns_rtc_enable) {
		clear |= RTC_CTRL_RTC_EN_MASK;
		data->owns_rtc_enable = false;
	}

	mcux_lpc_rtc_update_ctrl(config->base, RTC_CTRL_WAKE1KHZ_MASK, clear);
	irq_unlock(key);

	return 0;
}

static uint32_t mcux_lpc_rtc_highres_read(const struct device *dev)
{
	const struct counter_config_info *info = dev->config;
	const struct mcux_lpc_rtc_config *config =
		CONTAINER_OF(info, struct mcux_lpc_rtc_config, info);

	uint32_t ticks = RTC_GetWakeupCount(config->base);

	return ticks;
}

static int mcux_lpc_rtc_highres_set_alarm(const struct device *dev, uint8_t chan_id,
					  const struct counter_alarm_cfg *alarm_cfg)
{
	return -ENOTSUP;
}

static int mcux_lpc_rtc_highres_cancel_alarm(const struct device *dev, uint8_t chan_id)
{
	return -ENOTSUP;
}


static int mcux_lpc_rtc_highres_get_value(const struct device *dev, uint32_t *ticks)
{
	*ticks = mcux_lpc_rtc_highres_read(dev);
	return 0;
}

static int mcux_lpc_rtc_highres_set_top_value(const struct device *dev,
				  const struct counter_top_cfg *cfg)
{
	const struct counter_config_info *info = dev->config;
	const struct mcux_lpc_rtc_config *config =
		CONTAINER_OF(info, struct mcux_lpc_rtc_config, info);
	struct mcux_lpc_rtc_data *data = dev->data;
	unsigned int key;

	if (cfg->flags & COUNTER_TOP_CFG_DONT_RESET) {
		return -ENOTSUP;
	}

	key = irq_lock();
	data->value = cfg->ticks;
	data->top_callback = cfg->callback;
	data->top_user_data = cfg->user_data;

	if (mcux_lpc_rtc_highres_is_running(config->base)) {
		mcux_lpc_rtc_highres_reload(dev, config->base);
	}
	irq_unlock(key);

	return 0;
}

static uint32_t mcux_lpc_rtc_highres_get_pending_int(const struct device *dev)
{
	const struct counter_config_info *info = dev->config;
	const struct mcux_lpc_rtc_config *config =
		CONTAINER_OF(info, struct mcux_lpc_rtc_config, info);

	return RTC_GetStatusFlags(config->base) & RTC_CTRL_WAKE1KHZ_MASK;
}

static uint32_t mcux_lpc_rtc_highres_get_top_value(const struct device *dev)
{
	struct mcux_lpc_rtc_data *data = dev->data;
	const struct counter_config_info *info = dev->config;

	if (data->value == 0) {
		return info->max_top_value;
	} else {
		return data->value;
	}
}

static int mcux_lpc_rtc_highres_init(const struct device *dev)
{
	const struct counter_config_info *info = dev->config;
	const struct mcux_lpc_rtc_config *config =
		CONTAINER_OF(info, struct mcux_lpc_rtc_config, info);

	/* Initialize the RTC if this is only driver using it */
	if (config->rtc_dev == NULL) {
		RTC_Init(config->base);

		/* Issue a software reset to set the registers to init state */
		RTC_Reset(config->base);

		int ret = config->irq_config_func(dev);

		if (ret != 0) {
			return ret;
		}
	}

	if (config->wakeup_source) {
		/* Enable the bit to wakeup from Deep Power Down mode */
		RTC_EnableWakeUpTimerInterruptFromDPD(config->base, true);
	}

	return 0;
}

static DEVICE_API(counter, mcux_rtc_highres_driver_api) = {
	.start = mcux_lpc_rtc_highres_start,
	.stop = mcux_lpc_rtc_highres_stop,
	.get_value = mcux_lpc_rtc_highres_get_value,
	.set_alarm = mcux_lpc_rtc_highres_set_alarm,
	.cancel_alarm = mcux_lpc_rtc_highres_cancel_alarm,
	.set_top_value = mcux_lpc_rtc_highres_set_top_value,
	.get_pending_int = mcux_lpc_rtc_highres_get_pending_int,
	.get_top_value = mcux_lpc_rtc_highres_get_top_value,
};

#define COUNTER_LPC_RTC_HIGHRES_HAS_SECONDS_COUNTER(id)					\
	UTIL_AND(IS_ENABLED(CONFIG_COUNTER_MCUX_LPC_RTC_1HZ),				\
		 DT_NODE_HAS_COMPAT_STATUS(DT_INST_PARENT(id), nxp_lpc_rtc, okay))

#define COUNTER_LPC_RTC_HIGHRES_COUNT(node_id)							\
	+ DT_NODE_HAS_COMPAT(node_id, nxp_lpc_rtc_highres)

#define COUNTER_LPC_RTC_HIGHRES_DEVICE(id)							\
	BUILD_ASSERT((0 DT_FOREACH_CHILD_STATUS_OKAY(DT_INST_PARENT(id),			\
						    COUNTER_LPC_RTC_HIGHRES_COUNT)) == 1,	\
		     "Only one high-resolution counter is supported per RTC");			\
	static int mcux_lpc_rtc_highres_irq_config_##id(const struct device *dev);		\
	static const struct mcux_lpc_rtc_config mcux_lpc_rtc_highres_config_##id = {		\
		.base = (RTC_Type *)DT_REG_ADDR(DT_INST_PARENT(id)),				\
		.rtc_dev = COND_CODE_1(COUNTER_LPC_RTC_HIGHRES_HAS_SECONDS_COUNTER(id),		\
				      (DEVICE_DT_GET(DT_INST_PARENT(id))), (NULL)),		\
		.irq_config_func = mcux_lpc_rtc_highres_irq_config_##id,			\
		.info = {									\
			.max_top_value = UINT16_MAX,						\
			.freq = 1000,								\
			.channels = 0,								\
		},										\
		.wakeup_source = DT_INST_PROP(id, wakeup_source)				\
	};											\
	static struct mcux_lpc_rtc_data mcux_lpc_rtc_highres_data_##id;				\
	DEVICE_DT_INST_DEFINE(id, &mcux_lpc_rtc_highres_init, NULL,				\
				&mcux_lpc_rtc_highres_data_##id,				\
				&mcux_lpc_rtc_highres_config_##id.info,				\
				POST_KERNEL, CONFIG_COUNTER_INIT_PRIORITY,			\
				&mcux_rtc_highres_driver_api);					\
	static int mcux_lpc_rtc_highres_irq_config_##id(const struct device *dev)		\
	{											\
		COND_CODE_1(COUNTER_LPC_RTC_HIGHRES_HAS_SECONDS_COUNTER(id), (), (		\
		IRQ_CONNECT(DT_IRQN(DT_INST_PARENT(id)),                                           \
			DT_IRQ(DT_INST_PARENT(id), priority),                                      \
			mcux_lpc_rtc_highres_isr,                                                  \
			DEVICE_DT_INST_GET(id), 0);                                                \
		irq_enable(DT_IRQN(DT_INST_PARENT(id)));                                           \
		IF_ENABLED(CONFIG_PM, (                                                            \
			if (DT_INST_PROP(id, wakeup_source)) {                                     \
				COND_CODE_1(DT_NODE_HAS_PROP(DT_INST_PARENT(id), wakeup_ctrls), (  \
					const struct wuc_dt_spec wakeup =                          \
						WUC_DT_SPEC_GET(DT_INST_PARENT(id));               \
					return wuc_enable_wakeup_source_dt(&wakeup);               \
				), (NXP_ENABLE_WAKEUP_SIGNAL(DT_IRQN(DT_INST_PARENT(id)));))       \
			}                                                                          \
		))                                                                                 \
		))                                                                                 \
		return 0;                                                                          \
	}

DT_INST_FOREACH_STATUS_OKAY(COUNTER_LPC_RTC_HIGHRES_DEVICE)

#endif

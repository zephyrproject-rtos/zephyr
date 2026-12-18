/*
 * Copyright 2023, 2025-2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT nxp_lpit

#include <zephyr/drivers/counter.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/irq.h>
#include <zephyr/pm/device.h>
#include <zephyr/pm/policy.h>
#include <zephyr/spinlock.h>
#include <fsl_lpit.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(counter_lpit, CONFIG_COUNTER_LOG_LEVEL);

#define LPIT_RUNTIME_AUTO(node)                                                                    \
	(IS_ENABLED(CONFIG_PM_DEVICE_RUNTIME) &&                                                   \
	 (IS_ENABLED(CONFIG_PM_DEVICE_RUNTIME_DEFAULT_ENABLE) ||                                   \
	  DT_PROP_OR(node, zephyr_pm_device_runtime_auto, 0)))

/* Only gate dedicated LPIT clocks that can be controlled with interrupts locked. */
#define LPIT_PM_CLOCK_CONTROL(node) \
	(DT_NODE_HAS_COMPAT(node, nxp_kinetis_pcc) || \
	 DT_NODE_HAS_COMPAT(node, nxp_mcxw7x_clock) || \
	 DT_NODE_HAS_COMPAT(node, nxp_imx_ccm_rev2) || \
	 DT_NODE_HAS_COMPAT(node, nxp_imx_ccm_rev3))

/* Device holds a pointer to pointer to data */
#define LPIT_CHANNEL_DATA(dev) (*(struct mcux_lpit_channel_data *const *const)dev->data)

/* dev->config->data is an array of data pointers ordered by channel number,
 * dev->data is a pointer to one of these pointers in that array,
 * so the value of the dev->data - dev->config->data is the channel index
 */
#define LPIT_CHANNEL_ID(dev)                                                                       \
	(((struct mcux_lpit_channel_data *const *)dev->data) -                                     \
	 ((const struct mcux_lpit_config *)dev->config)->data)

struct mcux_lpit_channel_data {
	uint32_t top;                        /* Top value of the counter */
	counter_top_callback_t top_callback; /* Callback when counter turns around */
	void *top_user_data;                 /* User data for top callback */
};

struct mcux_lpit_data {
	struct k_spinlock lock;
	uint32_t running;
	uint32_t suspended_channels;
	bool configured;
	bool active;
};

struct mcux_lpit_config {
	struct counter_config_info info;
	LPIT_Type *base;           /* Pointer to LPIT peripheral instance base address*/
	lpit_config_t lpit_config; /* LPIT configuration structure */
	int num_channels;          /* Number of channels for one LPIT instance*/
	void (*irq_config_func)(const struct device *dev);
	const struct device *clock_dev;
	clock_control_subsys_t clock_subsys;
	const struct device *parent;
	bool pm_clock_control;
#if defined(CONFIG_PM_POLICY_DEVICE_CONSTRAINTS)
	bool pm_constraints;
#endif
	/* Point to array of channels data for this LPIT instance */
	struct mcux_lpit_channel_data *const *data;
	/* Point to array of channel devices for this LPIT instance */
	const struct device *const *channels;
};

static bool mcux_lpit_channel_is_active(const struct mcux_lpit_data *data, uint32_t mask)
{
	return data->active && (data->suspended_channels & mask) == 0U;
}

static uint32_t mcux_lpit_get_top_value(const struct device *dev)
{
	const struct mcux_lpit_config *config = dev->config;
	struct mcux_lpit_data *data = config->parent->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	uint32_t top = LPIT_CHANNEL_DATA(dev)->top;

	k_spin_unlock(&data->lock, key);
	return top;
}

static void mcux_lpit_start_timer(LPIT_Type *base, uint8_t channel_id)
{
	LPIT_EnableInterrupts(base, BIT(channel_id));
	LPIT_StartTimer(base, channel_id);
}

static void mcux_lpit_stop_timer(LPIT_Type *base, uint8_t channel_id)
{
	LPIT_DisableInterrupts(base, BIT(channel_id));
	LPIT_StopTimer(base, channel_id);
}

static int mcux_lpit_start(const struct device *dev)
{
	const struct mcux_lpit_config *config = dev->config;
	struct mcux_lpit_data *data = config->parent->data;
	uint8_t channel_id = LPIT_CHANNEL_ID(dev);
	uint32_t mask = BIT(channel_id);
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	if (!mcux_lpit_channel_is_active(data, mask)) {
		k_spin_unlock(&data->lock, key);
		return -EACCES;
	}

	if (data->running == 0U) {
		pm_device_busy_set(config->parent);
#if defined(CONFIG_PM_POLICY_DEVICE_CONSTRAINTS)
		if (config->pm_constraints) {
			pm_policy_device_power_lock_get(config->parent);
		}
#endif
	}
	data->running |= mask;
	pm_device_busy_set(dev);
	LOG_DBG("period is %u", LPIT_CHANNEL_DATA(dev)->top);
	mcux_lpit_start_timer(config->base, channel_id);
	k_spin_unlock(&data->lock, key);
	return 0;
}

static int mcux_lpit_stop(const struct device *dev)
{
	const struct mcux_lpit_config *config = dev->config;
	struct mcux_lpit_data *data = config->parent->data;
	uint8_t channel_id = LPIT_CHANNEL_ID(dev);
	uint32_t mask = BIT(channel_id);
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	if (!mcux_lpit_channel_is_active(data, mask)) {
		k_spin_unlock(&data->lock, key);
		return -EACCES;
	}

	mcux_lpit_stop_timer(config->base, channel_id);
	if ((data->running & mask) != 0U) {
		data->running &= ~mask;
		pm_device_busy_clear(dev);
		if (data->running == 0U) {
#if defined(CONFIG_PM_POLICY_DEVICE_CONSTRAINTS)
			if (config->pm_constraints) {
				pm_policy_device_power_lock_put(config->parent);
			}
#endif
			pm_device_busy_clear(config->parent);
		}
	}
	k_spin_unlock(&data->lock, key);
	return 0;
}

static int mcux_lpit_get_value(const struct device *dev, uint32_t *ticks)
{
	const struct mcux_lpit_config *config = dev->config;
	struct mcux_lpit_data *data = config->parent->data;
	uint8_t channel_id = LPIT_CHANNEL_ID(dev);
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	if (!mcux_lpit_channel_is_active(data, BIT(channel_id))) {
		k_spin_unlock(&data->lock, key);
		return -EACCES;
	}

	*ticks = LPIT_GetCurrentTimerCount(config->base, channel_id);

	k_spin_unlock(&data->lock, key);
	return 0;
}

static int mcux_lpit_set_top_value(const struct device *dev, const struct counter_top_cfg *cfg)
{
	const struct mcux_lpit_config *config = dev->config;
	struct mcux_lpit_channel_data *data = LPIT_CHANNEL_DATA(dev);
	struct mcux_lpit_data *parent_data = config->parent->data;
	uint8_t channel_id = LPIT_CHANNEL_ID(dev);
	uint32_t mask = BIT(channel_id);
	k_spinlock_key_t key;
	bool running;

	/* Note: The underlying HAL driver function LPIT_SetTimerPeriod() assert(ticks > 2U) */
	if (cfg->ticks < 2U || cfg->ticks > config->info.max_top_value) {
		return -EINVAL;
	}

	key = k_spin_lock(&parent_data->lock);
	if (!mcux_lpit_channel_is_active(parent_data, mask)) {
		k_spin_unlock(&parent_data->lock, key);
		return -EACCES;
	}

	data->top_callback = cfg->callback;
	data->top_user_data = cfg->user_data;

	running = (parent_data->running & mask) != 0U;
	if (running && (cfg->flags & COUNTER_TOP_CFG_DONT_RESET) != 0U) {
		k_spin_unlock(&parent_data->lock, key);
		return -ENOTSUP;
	}

	data->top = cfg->ticks;

	/* Temporarily restart the timer without dropping its PM protection. */
	if (running) {
		mcux_lpit_stop_timer(config->base, channel_id);
	}
	LPIT_SetTimerPeriod(config->base, channel_id, cfg->ticks);
	if (running) {
		mcux_lpit_start_timer(config->base, channel_id);
	}

	k_spin_unlock(&parent_data->lock, key);
	return 0;
}

static uint32_t mcux_lpit_get_pending_int(const struct device *dev)
{
	const struct mcux_lpit_config *config = dev->config;
	struct mcux_lpit_data *data = config->parent->data;
	uint8_t channel_id = LPIT_CHANNEL_ID(dev);
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	uint32_t pending = 0U;

	if (mcux_lpit_channel_is_active(data, BIT(channel_id))) {
		pending = (LPIT_GetStatusFlags(config->base) >> channel_id) & 0x1U;
	}

	k_spin_unlock(&data->lock, key);
	return pending;
}

static uint32_t mcux_lpit_get_frequency(const struct device *dev)
{
	const struct mcux_lpit_config *config = dev->config;
	uint32_t clock_rate;

	if (clock_control_get_rate(config->clock_dev, config->clock_subsys, &clock_rate)) {
		LOG_ERR("Failed to get clock rate");
		return 0;
	}

	return clock_rate;
}

static void mcux_lpit_isr(const struct device *dev)
{
	const struct mcux_lpit_config *config = dev->config;
	struct mcux_lpit_data *parent_data = dev->data;
	uint32_t flags = 0U;

	LOG_DBG("lpit counter isr");

	K_SPINLOCK(&parent_data->lock) {
		if (parent_data->active) {
			flags = LPIT_GetStatusFlags(config->base);
		}
	}

	for (int channel_index = 0; channel_index < config->num_channels; channel_index++) {
		const struct device *channel = config->channels[channel_index];
		uint32_t mask = BIT(channel_index);
		counter_top_callback_t callback = NULL;
		void *user_data;
		k_spinlock_key_t key;

		if ((flags & mask) == 0U) {
			continue;
		}

		key = k_spin_lock(&parent_data->lock);
		/* A previous callback may have suspended and resumed the module. */
		if (parent_data->active && (LPIT_GetStatusFlags(config->base) & mask) != 0U) {
			LPIT_ClearStatusFlags(config->base, mask);
			if (channel != NULL && mcux_lpit_channel_is_active(parent_data, mask)) {
				const struct mcux_lpit_channel_data *data =
					LPIT_CHANNEL_DATA(channel);

				callback = data->top_callback;
				user_data = data->top_user_data;
			}
		}
		k_spin_unlock(&parent_data->lock, key);
		if (callback != NULL) {
			callback(dev, user_data);
		}
	}
}

static void mcux_lpit_restore_channels(const struct mcux_lpit_config *config)
{
	for (int channel_index = 0U; channel_index < config->num_channels; channel_index++) {
		const struct mcux_lpit_channel_data *channel = config->data[channel_index];
		uint32_t top = channel != NULL ? channel->top : config->info.max_top_value;

		LPIT_SetTimerPeriod(config->base, channel_index, top);
	}
}

static int mcux_lpit_prepare_clock(const struct mcux_lpit_config *config)
{
	int ret;

	if (!device_is_ready(config->clock_dev)) {
		LOG_ERR("Clock control device not ready");
		return -ENODEV;
	}

	ret = clock_control_configure(config->clock_dev, config->clock_subsys, NULL);
	if (ret != 0 && ret != -ENOSYS) {
		LOG_ERR("Failed to configure clock: %d", ret);
		return ret;
	}

#if FSL_SDK_DISABLE_DRIVER_CLOCK_CONTROL
	ret = clock_control_on(config->clock_dev, config->clock_subsys);
	if (ret != 0) {
		LOG_ERR("Failed to enable clock: %d", ret);
		return ret;
	}
#endif /* FSL_SDK_DISABLE_DRIVER_CLOCK_CONTROL */

	return 0;
}

static int mcux_lpit_turn_on(const struct device *dev)
{
	const struct mcux_lpit_config *config = dev->config;
	struct mcux_lpit_data *data = dev->data;
	lpit_config_t lpit_config;
	int ret;

	if (config->pm_clock_control) {
		ret = mcux_lpit_prepare_clock(config);
		if (ret != 0) {
			return ret;
		}
	}

	LPIT_GetDefaultConfig(&lpit_config);
	lpit_config.enableRunInDebug = config->lpit_config.enableRunInDebug;
	lpit_config.enableRunInDoze = config->lpit_config.enableRunInDoze;

	LPIT_Init(config->base, &lpit_config);
	mcux_lpit_restore_channels(config);

	config->irq_config_func(dev);

	/* TURN_ON leaves the module disabled until RESUME. */
	config->base->MCR &= ~LPIT_MCR_M_CEN_MASK;
	if (config->pm_clock_control) {
		ret = clock_control_off(config->clock_dev, config->clock_subsys);
		if (ret != 0) {
			LOG_ERR("Failed to disable clock: %d", ret);
			return ret;
		}
	}

	K_SPINLOCK(&data->lock) {
		data->configured = true;
	}
	return 0;
}

static int mcux_lpit_suspend(const struct device *dev)
{
	const struct mcux_lpit_config *config = dev->config;
	struct mcux_lpit_data *data = dev->data;
	uint32_t mask = BIT_MASK(config->num_channels);
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	int ret;

	if (data->running != 0U) {
		k_spin_unlock(&data->lock, key);
		return -EBUSY;
	}

	LPIT_DisableInterrupts(config->base, mask);
	LPIT_ClearStatusFlags(config->base, mask);
	config->base->MCR &= ~LPIT_MCR_M_CEN_MASK;
	if (config->pm_clock_control) {
		ret = clock_control_off(config->clock_dev, config->clock_subsys);
		if (ret != 0) {
			config->base->MCR |= LPIT_MCR_M_CEN_MASK;
			k_spin_unlock(&data->lock, key);
			LOG_ERR("Failed to disable clock: %d", ret);
			return ret;
		}
	}

	data->active = false;
	k_spin_unlock(&data->lock, key);
	return 0;
}

static int mcux_lpit_resume(const struct device *dev)
{
	const struct mcux_lpit_config *config = dev->config;
	struct mcux_lpit_data *data = dev->data;
	k_spinlock_key_t key;
	int ret;

	/* System PM can call RESUME even after a failed TURN_ON. */
	key = k_spin_lock(&data->lock);
	if (!data->configured) {
		k_spin_unlock(&data->lock, key);
		return -EIO;
	}
	k_spin_unlock(&data->lock, key);

	if (config->pm_clock_control) {
		ret = clock_control_on(config->clock_dev, config->clock_subsys);
		if (ret != 0) {
			LOG_ERR("Failed to enable clock: %d", ret);
			return ret;
		}
	}

	key = k_spin_lock(&data->lock);
	/* Gating a peripheral clock can also reset the LPIT register context. */
	config->base->MCR = LPIT_MCR_DBG_EN(config->lpit_config.enableRunInDebug ? 1U : 0U) |
			    LPIT_MCR_DOZE_EN(config->lpit_config.enableRunInDoze ? 1U : 0U) |
			    LPIT_MCR_M_CEN_MASK;
	mcux_lpit_restore_channels(config);
	data->active = true;
	k_spin_unlock(&data->lock, key);
	return 0;
}

static int mcux_lpit_pm_action(const struct device *dev, enum pm_device_action action)
{
	struct mcux_lpit_data *data = dev->data;

	switch (action) {
	case PM_DEVICE_ACTION_TURN_ON:
		return mcux_lpit_turn_on(dev);
	case PM_DEVICE_ACTION_SUSPEND:
		return mcux_lpit_suspend(dev);
	case PM_DEVICE_ACTION_RESUME:
		return mcux_lpit_resume(dev);
	case PM_DEVICE_ACTION_TURN_OFF:
		/* The module is already suspended; invalidate its hardware context. */
		K_SPINLOCK(&data->lock) {
			data->configured = false;
		}
		return 0;
	default:
		return -ENOTSUP;
	}
}

static int mcux_lpit_init(const struct device *dev)
{
	const struct mcux_lpit_config *config = dev->config;
	int ret;

	/* Initialize other clocks once, e.g. the shared SCMI bus clocks on i.MX95. */
	if (!config->pm_clock_control) {
		ret = mcux_lpit_prepare_clock(config);
		if (ret != 0) {
			return ret;
		}
	}

	return pm_device_driver_init(dev, mcux_lpit_pm_action);
}

static int mcux_lpit_channel_pm_action(const struct device *dev, enum pm_device_action action)
{
	const struct mcux_lpit_config *config = dev->config;
	struct mcux_lpit_data *data = config->parent->data;
	uint32_t mask = BIT(LPIT_CHANNEL_ID(dev));
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	int ret = 0;

	switch (action) {
	case PM_DEVICE_ACTION_SUSPEND:
		if ((data->running & mask) != 0U) {
			ret = -EBUSY;
		} else {
			data->suspended_channels |= mask;
		}
		break;
	case PM_DEVICE_ACTION_RESUME:
		data->suspended_channels &= ~mask;
		break;
	case PM_DEVICE_ACTION_TURN_ON:
	case PM_DEVICE_ACTION_TURN_OFF:
		/* The module owns all hardware state. */
		break;
	default:
		ret = -ENOTSUP;
		break;
	}

	k_spin_unlock(&data->lock, key);
	return ret;
}

static int mcux_lpit_channel_init(const struct device *dev)
{
	const struct mcux_lpit_config *config = dev->config;

	if (!device_is_ready(config->parent)) {
		LOG_ERR("LPIT module not ready");
		return -ENODEV;
	}

	return pm_device_driver_init(dev, mcux_lpit_channel_pm_action);
}

static DEVICE_API(counter, mcux_lpit_driver_api) = {
	.start = mcux_lpit_start,
	.stop = mcux_lpit_stop,
	.get_value = mcux_lpit_get_value,
	.set_top_value = mcux_lpit_set_top_value,
	.get_pending_int = mcux_lpit_get_pending_int,
	.get_top_value = mcux_lpit_get_top_value,
	.get_freq = mcux_lpit_get_frequency,
};

/* Creates a device for a channel (needed for counter API) */
#define MCUX_LPIT_CHANNEL_DEV_INIT(node, lpit_inst)                                                \
	BUILD_ASSERT(!LPIT_RUNTIME_AUTO(DT_PARENT(node)) ||                                        \
			     (LPIT_RUNTIME_AUTO(node) &&                                           \
			      DT_SAME_NODE(DT_PHANDLE(node, power_domains), DT_PARENT(node))),     \
		     "Runtime-managed LPIT modules need runtime PM and a domain on each channel"); \
	PM_DEVICE_DT_DEFINE(node, mcux_lpit_channel_pm_action);                                    \
	DEVICE_DT_DEFINE(node, mcux_lpit_channel_init, PM_DEVICE_DT_GET(node),                     \
			 (void *)&mcux_lpit_##lpit_inst##_channel_datas[DT_REG_ADDR(node)],        \
			 &mcux_lpit_##lpit_inst##_config, POST_KERNEL,                             \
			 CONFIG_COUNTER_INIT_PRIORITY, &mcux_lpit_driver_api);

/* Creates a declaration for each lpit channel */
#define MCUX_LPIT_CHANNEL_DECLARATIONS(node)                                                       \
	static struct mcux_lpit_channel_data mcux_lpit_channel_data_##node = {                     \
		.top = DT_PROP(DT_PARENT(node), max_load_value),                                   \
	};

/* Initializes an element of the channel data pointer array */
#define MCUX_LPIT_INSERT_CHANNEL_INTO_ARRAY(node)                                                  \
	[DT_REG_ADDR(node)] = &mcux_lpit_channel_data_##node,

#define MCUX_LPIT_INSERT_CHANNEL_DEVICE_INTO_ARRAY(node) [DT_REG_ADDR(node)] = DEVICE_DT_GET(node),

#define LPIT_IRQ_CONNECT_IDX(idx, inst)                                                       \
	do {                                                                                  \
		IRQ_CONNECT(DT_INST_IRQ_BY_IDX(inst, idx, irq),                               \
		DT_INST_IRQ_BY_IDX(inst, idx, priority),                        \
			mcux_lpit_isr, DEVICE_DT_INST_GET(inst), 0);                    \
		irq_enable(DT_INST_IRQ_BY_IDX(inst, idx, irq));                               \
	} while (0)

#define MCUX_LPIT_IRQ_CONFIG_DECLARATIONS(n)	\
	static void mcux_lpit_irq_config_func_##n(const struct device *dev)	\
	{	\
		ARG_UNUSED(dev);	\
		COND_CODE_1(	\
			IS_EQ(DT_NUM_IRQS(DT_DRV_INST(n)), 1),	\
			(/* single IRQ */	\
				IRQ_CONNECT(DT_INST_IRQ_BY_IDX(n, 0, irq),	\
						DT_INST_IRQ_BY_IDX(n, 0, priority),	\
						mcux_lpit_isr,	\
						DEVICE_DT_INST_GET(n), 0);	\
				irq_enable(DT_INST_IRQN(n));	\
			),	\
			(/* multiple IRQs */	\
				LISTIFY(DT_INST_NUM_IRQS(n),	\
						LPIT_IRQ_CONNECT_IDX,	\
						(;),	\
						n);	\
			));	\
	}

#define MCUX_LPIT_SETUP_IRQ_CONFIG(n) MCUX_LPIT_IRQ_CONFIG_DECLARATIONS(n);
#define MCUX_LPIT_SETUP_IRQ_ARRAY(ignored)

#if defined(CONFIG_PM_POLICY_DEVICE_CONSTRAINTS)
#define MCUX_LPIT_PM_CONSTRAINTS_INIT(n)                                                     \
	.pm_constraints = DT_INST_NODE_HAS_PROP(n, zephyr_disabling_power_states),
#else
#define MCUX_LPIT_PM_CONSTRAINTS_INIT(n)
#endif

#define COUNTER_MCUX_LPIT_DEVICE_INIT(n)                                                           \
                                                                                                   \
	BUILD_ASSERT(!LPIT_RUNTIME_AUTO(DT_DRV_INST(n)) ||                                         \
			     IS_ENABLED(CONFIG_PM_DEVICE_POWER_DOMAIN),                            \
		     "Runtime-managed LPIT modules require CONFIG_PM_DEVICE_POWER_DOMAIN");        \
	static struct mcux_lpit_data mcux_lpit_##n##_data;                                         \
	PM_DEVICE_DT_INST_DEFINE(n, mcux_lpit_pm_action);                                          \
                                                                                                   \
	/* Setup the IRQ either for parent irq or per channel irq */                               \
	MCUX_LPIT_SETUP_IRQ_CONFIG(n)                                                              \
                                                                                                   \
	/* Create channel declarations */                                                          \
	DT_INST_FOREACH_CHILD_STATUS_OKAY(n, MCUX_LPIT_CHANNEL_DECLARATIONS)                       \
                                                                                                   \
	/* Array of channel devices */                                                             \
	static struct mcux_lpit_channel_data                                                       \
		*const mcux_lpit_##n##_channel_datas[DT_INST_FOREACH_CHILD_SEP_VARGS(              \
			n, DT_NODE_HAS_COMPAT, (+), nxp_lpit_channel)] = {                         \
			DT_INST_FOREACH_CHILD_STATUS_OKAY(n,                                       \
							  MCUX_LPIT_INSERT_CHANNEL_INTO_ARRAY)};   \
                                                                                                   \
	/* forward declaration */                                                                  \
	static const struct mcux_lpit_config mcux_lpit_##n##_config;                               \
                                                                                                   \
	/* Create all the channel/counter devices */                                               \
	DT_INST_FOREACH_CHILD_STATUS_OKAY_VARGS(n, MCUX_LPIT_CHANNEL_DEV_INIT, n)                  \
                                                                                                   \
	/* This channel device array is needed by the module device ISR */                         \
	const struct device *const mcux_lpit_##n##_channels[DT_INST_FOREACH_CHILD_SEP_VARGS(       \
		n, DT_NODE_HAS_COMPAT, (+), nxp_lpit_channel)] = {                                 \
		DT_INST_FOREACH_CHILD_STATUS_OKAY(n, MCUX_LPIT_INSERT_CHANNEL_DEVICE_INTO_ARRAY)}; \
                                                                                                   \
	MCUX_LPIT_SETUP_IRQ_ARRAY(n)                                                               \
                                                                                                   \
	/* This config struct is shared by all the channels and parent device */                   \
	static const struct mcux_lpit_config mcux_lpit_##n##_config = {                            \
		.info =                                                                            \
			{                                                                          \
				.max_top_value = DT_INST_PROP(n, max_load_value),                  \
				.channels = 0U,                                                    \
			},                                                                         \
		.base = (LPIT_Type *)DT_INST_REG_ADDR(n),                                          \
		.lpit_config =                                                                     \
			{                                                                          \
				.enableRunInDebug = DT_INST_PROP(n, enable_run_in_debug),          \
				.enableRunInDoze = DT_INST_PROP(n, enable_run_in_doze),            \
			},                                                                         \
		.irq_config_func = mcux_lpit_irq_config_func_##n,                                  \
		.num_channels = DT_INST_FOREACH_CHILD_SEP_VARGS(n, DT_NODE_HAS_COMPAT, (+),        \
								nxp_lpit_channel),                 \
		.clock_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(n)),                                \
		.clock_subsys = (clock_control_subsys_t)DT_INST_CLOCKS_CELL(n, name),              \
		.parent = DEVICE_DT_INST_GET(n),                                                  \
		.pm_clock_control = LPIT_PM_CLOCK_CONTROL(DT_INST_CLOCKS_CTLR(n)),                 \
		MCUX_LPIT_PM_CONSTRAINTS_INIT(n)                                                  \
		.data = mcux_lpit_##n##_channel_datas,                                             \
		.channels = mcux_lpit_##n##_channels,                                              \
	};                                                                                         \
                                                                                                   \
	/* Init parent device in order to handle ISR and init. */                                  \
	DEVICE_DT_INST_DEFINE(n, &mcux_lpit_init, PM_DEVICE_DT_INST_GET(n),                        \
			      &mcux_lpit_##n##_data, &mcux_lpit_##n##_config,                      \
			      POST_KERNEL, CONFIG_COUNTER_INIT_PRIORITY, NULL);

DT_INST_FOREACH_STATUS_OKAY(COUNTER_MCUX_LPIT_DEVICE_INIT)

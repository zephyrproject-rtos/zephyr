/*
 * Copyright (c) 2020, Jiri Kerestes
 *
 * Based on wdt_mcux_wdog32.c, which is:
 * Copyright (c) 2019 Vestas Wind Systems A/S
 * Copyright 2018, 2025-2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT nxp_lpc_wwdt

#include <zephyr/drivers/watchdog.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/dt-bindings/clock/mcux_lpc_syscon_clock.h>
#include <zephyr/irq.h>
#include <zephyr/sys/clock.h>
#include <zephyr/sys/util.h>
#include <zephyr/pm/device.h>
#include <zephyr/pm/device_runtime.h>
#include <zephyr/pm/policy.h>
#include <fsl_wwdt.h>
#include <fsl_clock.h>

#define LOG_LEVEL CONFIG_WDT_LOG_LEVEL
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(wdt_mcux_wwdt);

#define MIN_TIMEOUT 0xFF
#define MAX_TIMEOUT WWDT_TC_COUNT_MASK
#define MCUX_WWDT_HAS_CLOCK_HALT \
	(IS_ENABLED(CONFIG_SOC_FAMILY_MCXN) || IS_ENABLED(CONFIG_SOC_FAMILY_MCXA))

struct mcux_wwdt_config {
	WWDT_Type *base;
	uint8_t clk_divider;
	const struct device *clock_dev;
	clock_control_subsys_t clock_subsys;
	void (*irq_config_func)(const struct device *dev);
	unsigned int irq;
};

enum mcux_wwdt_state {
	MCUX_WWDT_IDLE,
	MCUX_WWDT_INSTALLED,
	MCUX_WWDT_RUNNING,
	MCUX_WWDT_DISABLED
};

struct mcux_wwdt_data {
	wdt_callback_t callback;
	wwdt_config_t wwdt_config;
	enum mcux_wwdt_state state;
	bool active_before_sleep;
	bool busy_owned;
	bool runtime_owned;
};

#if MCUX_WWDT_HAS_CLOCK_HALT
static int mcux_wwdt_get_divider(const struct device *dev, clock_div_name_t *divider)
{
	const struct mcux_wwdt_config *config = dev->config;

	switch ((uint32_t)config->clock_subsys) {
	case MCUX_WWDT0_CLK:
#if defined(CONFIG_SOC_FAMILY_MCXA)
		*divider = kCLOCK_DivWWDT0;
#else
		*divider = kCLOCK_DivWdt0Clk;
#endif
		return 0;
#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(wwdt1))
	case MCUX_WWDT1_CLK:
#if defined(CONFIG_SOC_FAMILY_MCXA)
		*divider = kCLOCK_DivWWDT1;
#else
		*divider = kCLOCK_DivWdt1Clk;
#endif
		return 0;
#endif
	default:
		return -ENOTSUP;
	}
}
#endif

static int mcux_wwdt_halt_clock(const struct device *dev)
{
#if MCUX_WWDT_HAS_CLOCK_HALT
	clock_div_name_t divider;
	int ret = mcux_wwdt_get_divider(dev, &divider);

	if (ret != 0) {
		return ret;
	}

#if defined(CONFIG_SOC_FAMILY_MCXA)
	CLOCK_HaltClockDiv(divider);
	return CLOCK_GetClockDiv(divider) == 0U ? 0 : -EIO;
#else
	CLOCK_SetClkDiv(divider, 0U);
	return CLOCK_GetClkDiv(divider) == 0U ? 0 : -EIO;
#endif
#else
	ARG_UNUSED(dev);
	return -ENOTSUP;
#endif
}

static inline int mcux_wwdt_get_clock_frequency(const struct device *dev, uint32_t *freq)
{
	const struct mcux_wwdt_config *config = dev->config;
	int ret;

	if (!device_is_ready(config->clock_dev)) {
		LOG_ERR("clock control device not ready");
		return -ENODEV;
	}

#if MCUX_WWDT_HAS_CLOCK_HALT
	clock_div_name_t divider;

	ret = mcux_wwdt_get_divider(dev, &divider);
	if (ret != 0) {
		LOG_ERR("Unsupported watchdog divider: %d", ret);
		return ret;
	}
#if defined(CONFIG_SOC_FAMILY_MCXA)
	CLOCK_SetClockDiv(divider, config->clk_divider);
#else
	CLOCK_SetClkDiv(divider, config->clk_divider);
#endif
#else
	switch ((uint32_t)config->clock_subsys) {
#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(wwdt0)) || DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(wwdt))
	case MCUX_WWDT0_CLK:
#if defined(CONFIG_SOC_SERIES_MCXW2XX) || defined(CONFIG_SOC_SERIES_LPC55XXX) ||                   \
	defined(CONFIG_SOC_SERIES_LPC51U68) || defined(CONFIG_SOC_SERIES_LPC11U6X)
		CLOCK_SetClkDiv(kCLOCK_DivWdtClk, config->clk_divider, true);
#elif defined(CONFIG_SOC_FAMILY_MCXL)
		CLOCK_SetClockDiv(kCLOCK_DivWWDT0, config->clk_divider);
#endif
		break;
#endif
	default:
		break;
	}
#endif

	ret = clock_control_get_rate(config->clock_dev, config->clock_subsys, freq);
	if (ret) {
		LOG_ERR("Failed to get clock frequency: %d", ret);
		return ret;
	}

	return 0;
}

static int mcux_wwdt_runtime_release(const struct device *dev)
{
	struct mcux_wwdt_data *data = dev->data;
	int ret;

	if (!data->runtime_owned) {
		return 0;
	}

	ret = pm_device_runtime_put(dev);
	if (ret != 0) {
		LOG_ERR("Failed to release watchdog runtime reference: %d", ret);
		return ret;
	}
	data->runtime_owned = false;
	return 0;
}

static int mcux_wwdt_setup(const struct device *dev, uint8_t options)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct mcux_wwdt_config *config = dev->config;
	struct mcux_wwdt_data *data = dev->data;
	WWDT_Type *base = config->base;

	if (data->state == MCUX_WWDT_RUNNING) {
		LOG_ERR("Cannot set up watchdog: already started");
		return -EBUSY;
	}

	if (data->state == MCUX_WWDT_DISABLED) {
		LOG_ERR("Cannot restart a disabled watchdog");
		return -ENOTSUP;
	}

	if (data->state != MCUX_WWDT_INSTALLED) {
		LOG_ERR("No valid timeouts installed");
		return -EINVAL;
	}

	if (options != 0U) {
		return -ENOTSUP;
	}

	if (MCUX_WWDT_HAS_CLOCK_HALT) {
		enum pm_device_state state;
		int ret;

		if (!data->runtime_owned && pm_device_runtime_is_enabled(dev)) {
			ret = pm_device_runtime_get(dev);
			if (ret != 0) {
				LOG_ERR("Failed to resume watchdog: %d", ret);
				return ret;
			}
			data->runtime_owned = true;
		}

		ret = pm_device_state_get(dev, &state);
		if (ret == 0 && state != PM_DEVICE_STATE_ACTIVE) {
			ret = -EBUSY;
		}
		if (ret != 0) {
			int err;

			LOG_ERR("Cannot set up watchdog in its power state: %d", ret);
			err = mcux_wwdt_runtime_release(dev);
			return err != 0 ? err : ret;
		}
		pm_policy_device_power_lock_get(dev);
		if (IS_ENABLED(CONFIG_PM_DEVICE)) {
			data->busy_owned = !pm_device_is_busy(dev);
			if (data->busy_owned) {
				pm_device_busy_set(dev);
			}
		}
	}

	WWDT_Init(base, &data->wwdt_config);
	data->state = MCUX_WWDT_RUNNING;
	LOG_DBG("Setup the watchdog");
	return 0;
}

static int mcux_wwdt_disable(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct mcux_wwdt_data *data = dev->data;

	if (data->state != MCUX_WWDT_RUNNING) {
		if (MCUX_WWDT_HAS_CLOCK_HALT && data->state == MCUX_WWDT_DISABLED &&
		    data->runtime_owned) {
			return mcux_wwdt_runtime_release(dev);
		}
		LOG_ERR("Cannot disable watchdog: not started");
		return -EFAULT;
	}

#if MCUX_WWDT_HAS_CLOCK_HALT
	const struct mcux_wwdt_config *config = dev->config;
	unsigned int key = irq_lock();
	bool irq_enabled = irq_is_enabled(config->irq) != 0;

	irq_disable(config->irq);
	int ret = mcux_wwdt_halt_clock(dev);

	if (ret != 0) {
		if (irq_enabled) {
			irq_enable(config->irq);
		}
		irq_unlock(key);
		LOG_ERR("Cannot halt watchdog: %d", ret);
		return ret;
	}

	/* Disabled instances cannot restart; keep their IRQ disabled. */
	data->state = MCUX_WWDT_DISABLED;
	data->callback = NULL;
	data->active_before_sleep = false;
	irq_unlock(key);
	pm_policy_device_power_lock_put(dev);
	if (data->busy_owned) {
		pm_device_busy_clear(dev);
		data->busy_owned = false;
	}
	LOG_DBG("Disabled the watchdog");

	return mcux_wwdt_runtime_release(dev);
#else
	LOG_ERR("The watchdog cannot be disabled once started");
	return -EPERM;
#endif
}

/*
 * WWDT has an internal fixed divide-by-4 clock prescaler.
 * This prescaler is different from the clock divider specified in Device Tree.
 */
#define MSEC_TO_WWDT_TICKS(clock_freq, msec)                                                       \
	DIV_ROUND_UP((uint64_t)(clock_freq) * (msec), 4U * MSEC_PER_SEC)

static int mcux_wwdt_install_timeout(const struct device *dev,
				     const struct wdt_timeout_cfg *cfg)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct mcux_wwdt_data *data = dev->data;
	uint8_t flags = cfg->flags;
	uint64_t timeout_ticks;
	uint64_t min_ticks;
	uint32_t clock_freq;
	int ret;

	if (data->state == MCUX_WWDT_DISABLED) {
		LOG_ERR("Cannot restart a disabled watchdog");
		return -ENOTSUP;
	}

	if (data->state == MCUX_WWDT_RUNNING) {
		LOG_ERR("Cannot install timeout: already started");
		return -EBUSY;
	}

	if (data->state == MCUX_WWDT_INSTALLED) {
		LOG_ERR("No more timeouts can be installed");
		return -ENOMEM;
	}

	/*
	 * The window value is derived by subtracting the lower window bound from
	 * the timeout, so reject an inverted window before it underflows.
	 */
	if (cfg->window.min > cfg->window.max) {
		LOG_ERR("Invalid window: min %u is above max %u", cfg->window.min,
			cfg->window.max);
		return -EINVAL;
	}

	if (flags != WDT_FLAG_RESET_NONE && flags != WDT_FLAG_RESET_SOC) {
		LOG_ERR("The reset flag %u not supported", flags);
		return -ENOTSUP;
	}

	ret = mcux_wwdt_get_clock_frequency(dev, &clock_freq);
	if (ret) {
		return ret;
	}

	WWDT_GetDefaultConfig(&data->wwdt_config);

	data->wwdt_config.clockFreq_Hz = clock_freq;

	timeout_ticks = MSEC_TO_WWDT_TICKS(clock_freq, cfg->window.max);
	if (timeout_ticks < MIN_TIMEOUT || timeout_ticks > MAX_TIMEOUT) {
		LOG_ERR("Timeout %u ms out of range", cfg->window.max);
		return -EINVAL;
	}

	min_ticks = MSEC_TO_WWDT_TICKS(clock_freq, cfg->window.min);
	if (min_ticks >= timeout_ticks) {
		LOG_ERR("Invalid watchdog window: %u to %u ms", cfg->window.min, cfg->window.max);
		return -EINVAL;
	}

	/*
	 * WWDT uses a count-down counter.
	 * Window value specifies the highest timer value in which a watchdog
	 * feed can occur. Therefore, calculate the window value as:
	 * windowValue = timeoutValue - min_window_ticks (maybe 0)
	 */
	data->wwdt_config.timeoutValue = (uint32_t)timeout_ticks;
	data->wwdt_config.windowValue = (uint32_t)(timeout_ticks - min_ticks);

	if (cfg->flags == WDT_FLAG_RESET_SOC) {
		data->wwdt_config.enableWatchdogReset = true;
		LOG_DBG("Enabling SoC reset");
	}

	/*
	 * A non-zero warning configuration triggers the callback before expiry.
	 * For WDT_FLAG_RESET_NONE, leaving warningValue at 0 preserves the
	 * callback-at-expiry behavior used by callback-only flows.
	 * Other reset modes still require an early warning callback.
	 */
	if (cfg->callback != NULL) {
		if (CONFIG_WDT_MCUX_WWDT_WARNING_INTERRUPT_CFG > 0) {
			data->wwdt_config.warningValue =
				CONFIG_WDT_MCUX_WWDT_WARNING_INTERRUPT_CFG;
		} else if (flags == WDT_FLAG_RESET_SOC) {
			LOG_ERR("Callback without warning requires WDT_FLAG_RESET_NONE or "
				"CONFIG_WDT_MCUX_WWDT_WARNING_INTERRUPT_CFG > 0");
			return -ENOTSUP;
		}
	}

	data->callback = cfg->callback;

	data->state = MCUX_WWDT_INSTALLED;
	LOG_DBG("Installed timeout (timeoutValue = %d)",
		data->wwdt_config.timeoutValue);

	return 0;
}

static int mcux_wwdt_feed(const struct device *dev, int channel_id)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct mcux_wwdt_config *config = dev->config;
	WWDT_Type *base = config->base;

	if (channel_id != 0) {
		LOG_ERR("Invalid channel id");
		return -EINVAL;
	}

	if (MCUX_WWDT_HAS_CLOCK_HALT && IS_ENABLED(CONFIG_PM_DEVICE)) {
		const struct mcux_wwdt_data *data = dev->data;
		/* Keep disable from stopping the clock between the check and the write. */
		unsigned int key = irq_lock();

		if (data->state != MCUX_WWDT_RUNNING) {
			irq_unlock(key);
			LOG_ERR("Cannot feed watchdog: not running");
			return -EINVAL;
		}

		WWDT_Refresh(base);
		irq_unlock(key);
	} else {
		WWDT_Refresh(base);
	}
	LOG_DBG("Fed the watchdog");

	return 0;
}

static void mcux_wwdt_isr(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct mcux_wwdt_config *config = dev->config;
	struct mcux_wwdt_data *data = dev->data;
	WWDT_Type *base = config->base;
	uint32_t flags;

	flags = WWDT_GetStatusFlags(base);
	WWDT_ClearStatusFlags(base, flags);

	if (data->state != MCUX_WWDT_RUNNING) {
		return;
	}

	if (data->callback) {
		data->callback(dev, 0);
	}
}

/*
 * The MCXN/MCXA driver holds one runtime reference from setup until successful
 * hardware disable. Feed never drops that reference. A failed runtime release
 * after hardware stop may be retried with disable.
 */
static int mcux_wwdt_prepare_register_access(const struct device *dev, bool keep_access)
{
	const struct mcux_wwdt_config *config = dev->config;
	struct mcux_wwdt_data *data = dev->data;
	WWDT_Type *base = config->base;
	bool running = data->state == MCUX_WWDT_RUNNING;
	uint32_t clock_freq;
	int err = 0;
	int ret = clock_control_on(config->clock_dev, config->clock_subsys);

	if (ret != 0) {
		LOG_ERR("Failed to enable watchdog access clock: %d", ret);
		return ret;
	}
	if (data->state == MCUX_WWDT_DISABLED) {
		if ((base->MOD & WWDT_MOD_WDEN_MASK) != 0U) {
			ret = mcux_wwdt_halt_clock(dev);
		}
	} else if (running != ((base->MOD & WWDT_MOD_WDEN_MASK) != 0U)) {
		LOG_ERR("Watchdog state was lost during power transition");
		ret = -EIO;
	} else if (!running) {
		ret = mcux_wwdt_get_clock_frequency(dev, &clock_freq);
		if (ret == 0) {
			WWDT_ClearStatusFlags(base, WWDT_GetStatusFlags(base));
			k_irq_clear_pending(config->irq);
		}
	}
	if (ret == 0 && keep_access && data->state != MCUX_WWDT_DISABLED) {
		irq_enable(config->irq);
	} else {
		irq_disable(config->irq);
	}
	if (ret != 0) {
		LOG_ERR("Failed to restore watchdog power state: %d", ret);
	}
	if (ret != 0 || !keep_access) {
		err = clock_control_off(config->clock_dev, config->clock_subsys);
		if (err != 0) {
			LOG_ERR("Failed to release watchdog access clock: %d", err);
			if (ret == 0) {
				ret = err;
			}
		}
	}
	return ret;
}

static int mcux_wwdt_suspend(const struct device *dev)
{
	const struct mcux_wwdt_config *config = dev->config;
	struct mcux_wwdt_data *data = dev->data;
	int err = 0;

	if (MCUX_WWDT_HAS_CLOCK_HALT && IS_ENABLED(CONFIG_PM_DEVICE)) {
		bool irq_enabled;

		if (data->state == MCUX_WWDT_RUNNING) {
			return -EBUSY;
		}
		irq_enabled = irq_is_enabled(config->irq) != 0;
		irq_disable(config->irq);
		err = clock_control_off(config->clock_dev, config->clock_subsys);
		if (err != 0) {
			if (irq_enabled) {
				irq_enable(config->irq);
			}
			LOG_ERR("Failed to suspend watchdog access clock: %d", err);
		}
	}
	return err;
}

static int mcux_wwdt_resume(const struct device *dev)
{
	if (MCUX_WWDT_HAS_CLOCK_HALT && IS_ENABLED(CONFIG_PM_DEVICE)) {
		return mcux_wwdt_prepare_register_access(dev, true);
	}
	return 0;
}

static int mcux_wwdt_turn_on(const struct device *dev)
{
	if (MCUX_WWDT_HAS_CLOCK_HALT && IS_ENABLED(CONFIG_PM_DEVICE)) {
		return mcux_wwdt_prepare_register_access(dev, false);
	}

	/*
	 * Power Management:
	 * When the system enters sleep mode, this driver maintains awareness
	 * of whether the WWDT was active. After wake up, the WDT counter
	 * resets to its reload value.
	 */
	struct mcux_wwdt_data *data = dev->data;
	int err = 0;

	if (data->active_before_sleep) {
		err = mcux_wwdt_setup(dev, 0);
		data->active_before_sleep = false;
	}
	return err;
}

static int mcux_wwdt_turn_off(const struct device *dev)
{
	const struct mcux_wwdt_config *config = dev->config;
	struct mcux_wwdt_data *data = dev->data;

	if (MCUX_WWDT_HAS_CLOCK_HALT && IS_ENABLED(CONFIG_PM_DEVICE)) {
		if (data->state == MCUX_WWDT_RUNNING) {
			LOG_ERR("Power removal requested for a running watchdog");
			return -EBUSY;
		}
		return 0;
	}

	if (data->state == MCUX_WWDT_DISABLED) {
		data->active_before_sleep = false;
		return 0;
	}

	if (data->state == MCUX_WWDT_RUNNING) {
		data->state = MCUX_WWDT_INSTALLED;
	}
	if (config->base->MOD & WWDT_MOD_WDEN_MASK) {
		data->active_before_sleep = true;
	}
	return 0;
}

static int mcux_wwdt_driver_pm_action(const struct device *dev,
				      enum pm_device_action action)
{
	switch (action) {
	case PM_DEVICE_ACTION_RESUME:
		return mcux_wwdt_resume(dev);
	case PM_DEVICE_ACTION_SUSPEND:
		return mcux_wwdt_suspend(dev);
	case PM_DEVICE_ACTION_TURN_ON:
		return mcux_wwdt_turn_on(dev);
	case PM_DEVICE_ACTION_TURN_OFF:
		return mcux_wwdt_turn_off(dev);
	default:
		return -ENOTSUP;
	}
}

static int mcux_wwdt_init(const struct device *dev)
{
	const struct mcux_wwdt_config *config = dev->config;
	int ret;

	ret = clock_control_configure(config->clock_dev, config->clock_subsys, NULL);
	if (ret && ret != -ENOSYS) {
		/* Real error occurred */
		LOG_ERR("Failed to configure clock: %d", ret);
		return ret;
	}

	if (!MCUX_WWDT_HAS_CLOCK_HALT || !IS_ENABLED(CONFIG_PM_DEVICE)) {
		ret = clock_control_on(config->clock_dev, config->clock_subsys);
		if (ret) {
			LOG_ERR("Failed to enable clock: %d", ret);
			return ret;
		}
	}

	config->irq_config_func(dev);
	return pm_device_driver_init(dev, mcux_wwdt_driver_pm_action);
}

static DEVICE_API(wdt, mcux_wwdt_api) = {
	.setup = mcux_wwdt_setup,
	.disable = mcux_wwdt_disable,
	.install_timeout = mcux_wwdt_install_timeout,
	.feed = mcux_wwdt_feed,
};

#define MCUX_WWDT_INIT_CONFIG(id)                                                                  \
	static void mcux_wwdt_config_func_##id(const struct device *dev);                          \
                                                                                                   \
	static const struct mcux_wwdt_config mcux_wwdt_config_##id = {                             \
		.base = (WWDT_Type *)DT_INST_REG_ADDR(id),                                         \
		.clk_divider = DT_INST_PROP(id, clk_divider),                                      \
		.clock_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(id)),                               \
		.clock_subsys = (clock_control_subsys_t)DT_INST_CLOCKS_CELL(id, name),             \
		.irq_config_func = mcux_wwdt_config_func_##id,                                     \
		.irq = DT_INST_IRQN(id),                                                           \
	};                                                                                         \
                                                                                                   \
	static struct mcux_wwdt_data mcux_wwdt_data_##id;                                          \
                                                                                                   \
	PM_DEVICE_DT_INST_DEFINE(id, mcux_wwdt_driver_pm_action);                                  \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(id, mcux_wwdt_init, PM_DEVICE_DT_INST_GET(id),                       \
			      &mcux_wwdt_data_##id, &mcux_wwdt_config_##id, POST_KERNEL,           \
			      CONFIG_KERNEL_INIT_PRIORITY_DEVICE, &mcux_wwdt_api);                 \
                                                                                                   \
	static void mcux_wwdt_config_func_##id(const struct device *dev)                           \
	{                                                                                          \
		IRQ_CONNECT(DT_INST_IRQN(id), DT_INST_IRQ(id, priority), mcux_wwdt_isr,            \
			    DEVICE_DT_INST_GET(id), 0);                                            \
		if (MCUX_WWDT_HAS_CLOCK_HALT && IS_ENABLED(CONFIG_PM_DEVICE)) {                    \
			irq_disable(DT_INST_IRQN(id));                                            \
		} else {                                                                         \
			/* Defensive: clear any peripheral status and NVIC pending */              \
			WWDT_ClearStatusFlags((WWDT_Type *)DT_INST_REG_ADDR(id),                   \
				      WWDT_GetStatusFlags((WWDT_Type *)DT_INST_REG_ADDR(id)));     \
			k_irq_clear_pending(DT_INST_IRQN(id));                                    \
			irq_enable(DT_INST_IRQN(id));                                              \
		}                                                                                \
	}

DT_INST_FOREACH_STATUS_OKAY(MCUX_WWDT_INIT_CONFIG)

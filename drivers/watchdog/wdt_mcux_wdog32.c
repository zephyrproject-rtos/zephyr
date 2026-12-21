/*
 * Copyright (2) 2019 Vestas Wind Systems A/S
 * Copyright 2025-2026 NXP
 *
 * Based on wdt_mcux_wdog.c, which is:
 * Copyright (c) 2018, NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT nxp_wdog32

#include <zephyr/drivers/watchdog.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/sys/device_mmio.h>
#include <fsl_wdog32.h>

#define LOG_LEVEL CONFIG_WDT_LOG_LEVEL
#include <zephyr/logging/log.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
LOG_MODULE_REGISTER(wdt_mcux_wdog32);

#define MIN_TIMEOUT 1

#define DEV_CFG(_dev)  ((const struct mcux_wdog32_config *)(_dev)->config)
#define DEV_DATA(_dev) ((struct mcux_wdog32_data *)(_dev)->data)

struct mcux_wdog32_config {
	DEVICE_MMIO_NAMED_ROM(reg);
	uint32_t clock_frequency;
	const struct device *clock_dev;
	clock_control_subsys_t clock_subsys;
	wdog32_clock_source_t clk_source;
	wdog32_clock_prescaler_t clk_divider;
	void (*irq_config_func)(const struct device *dev);
};

struct mcux_wdog32_data {
	DEVICE_MMIO_NAMED_RAM(reg);
	wdt_callback_t callback;
	wdog32_config_t wdog_config;
	bool timeout_valid;
};

static inline WDOG_Type *get_base_address(const struct device *dev)
{
	return (WDOG_Type *)DEVICE_MMIO_NAMED_GET(dev, reg);
}

static inline int mcux_wdog32_get_clock_frequency(const struct device *dev, uint32_t *freq)
{
	const struct mcux_wdog32_config *config = DEV_CFG(dev);
	int ret = 0;

	if (config->clock_frequency != 0U) {
		*freq = config->clock_frequency;
		return ret;
	}

	if (!device_is_ready(config->clock_dev)) {
		LOG_ERR("clock control device not ready");
		return -ENODEV;
	}

	ret = clock_control_get_rate(config->clock_dev, config->clock_subsys, freq);
	if (ret) {
		LOG_ERR("Failed to get clock frequency: %d", ret);
		return ret;
	}

	return 0;
}

/* When system is boot up, WDOG32 is disabled. app must wait for at least 2.5
 * periods of wdog32 clock to reconfigure wodg32. So Delay a while to wait for
 * the previous configuration taking effect.
 */
#define WDOG32_CONFIG_WAIT(clock_hz, divider)                                                      \
	do {                                                                                       \
		uint64_t _num = 5ULL * 1000ULL * (uint64_t)divider;                                \
		uint64_t _den = 2UL * (uint64_t)clock_hz;                                          \
		uint32_t ms = (uint32_t)((_num + _den - 1ULL) / _den);                             \
		k_msleep(ms ? ms : 1u);                                                            \
	} while (0)

static int mcux_wdog32_setup(const struct device *dev, uint8_t options)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct mcux_wdog32_config *config = dev->config;
	struct mcux_wdog32_data *data = dev->data;
	WDOG_Type *base = get_base_address(dev);
	uint32_t clock_freq;
	int divider;
	int ret;

	if (!data->timeout_valid) {
		LOG_ERR("No valid timeouts installed");
		return -EINVAL;
	}

	data->wdog_config.workMode.enableStop = (options & WDT_OPT_PAUSE_IN_SLEEP) == 0U;

	data->wdog_config.workMode.enableDebug = (options & WDT_OPT_PAUSE_HALTED_BY_DBG) == 0U;

	ret = mcux_wdog32_get_clock_frequency(dev, &clock_freq);
	if (ret) {
		return ret;
	}

	divider = config->clk_divider == kWDOG32_ClockPrescalerDivide1 ? 1U : 256U;
	WDOG32_CONFIG_WAIT(clock_freq, divider);
	WDOG32_Init(base, &data->wdog_config);
	LOG_DBG("Setup the watchdog");

	return 0;
}

static int mcux_wdog32_disable(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct mcux_wdog32_data *data = dev->data;
	WDOG_Type *base = get_base_address(dev);

	WDOG32_Deinit(base);
	data->timeout_valid = false;
	LOG_DBG("Disabled the watchdog");

	return 0;
}

/*
 * TOVAL and WIN are 16-bit registers. Compute the tick count in 64 bits so
 * that a megahertz-class clock times a multi-second timeout cannot wrap, and
 * refuse a value the register cannot hold instead of truncating it: at
 * 32.768 kHz with divider 1 the counter holds at most 1999 ms, and a 2100 ms
 * request used to become 3276 ticks, a 100 ms window, without any error.
 */
static int mcux_wdog32_msec_to_ticks(uint32_t clock_freq, uint32_t divider, uint32_t msec,
				     uint16_t *ticks)
{
	uint64_t t = ((uint64_t)clock_freq * msec) / 1000ULL / divider;

	if (t > UINT16_MAX) {
		LOG_ERR("%u ms does not fit the 16-bit counter at %u Hz / %u (max %u ms)", msec,
			clock_freq, divider,
			(uint32_t)((uint64_t)UINT16_MAX * 1000ULL * divider / clock_freq));
		return -EINVAL;
	}

	*ticks = (uint16_t)t;

	return 0;
}

static int mcux_wdog32_install_timeout(const struct device *dev, const struct wdt_timeout_cfg *cfg)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct mcux_wdog32_config *config = dev->config;
	struct mcux_wdog32_data *data = dev->data;
	uint32_t clock_freq;
	int div;
	int ret;

	if (data->timeout_valid) {
		LOG_ERR("No more timeouts can be installed");
		return -ENOMEM;
	}

	ret = mcux_wdog32_get_clock_frequency(dev, &clock_freq);
	if (ret) {
		return ret;
	}

	div = config->clk_divider == kWDOG32_ClockPrescalerDivide1 ? 1U : 256U;

	WDOG32_GetDefaultConfig(&data->wdog_config);

	ret = mcux_wdog32_msec_to_ticks(clock_freq, div, cfg->window.max,
					&data->wdog_config.timeoutValue);
	if (ret) {
		return ret;
	}

	if (cfg->window.min) {
		data->wdog_config.enableWindowMode = true;
		ret = mcux_wdog32_msec_to_ticks(clock_freq, div, cfg->window.min,
						&data->wdog_config.windowValue);
		if (ret) {
			return ret;
		}
	} else {
		data->wdog_config.enableWindowMode = false;
		data->wdog_config.windowValue = 0;
	}

	if ((data->wdog_config.timeoutValue < MIN_TIMEOUT) ||
	    (data->wdog_config.timeoutValue < data->wdog_config.windowValue)) {
		LOG_ERR("Invalid timeout");
		return -EINVAL;
	}

	data->wdog_config.prescaler = config->clk_divider;
	data->wdog_config.clockSource = config->clk_source;
	data->wdog_config.enableInterrupt = cfg->callback != NULL;
	data->callback = cfg->callback;
	data->timeout_valid = true;
	LOG_DBG("Installed timeout (timeoutValue = %d)", data->wdog_config.timeoutValue);

	return 0;
}

static int mcux_wdog32_feed(const struct device *dev, int channel_id)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	WDOG_Type *base = get_base_address(dev);

	if (channel_id != 0) {
		LOG_ERR("Invalid channel id");
		return -EINVAL;
	}

	WDOG32_Refresh(base);
	LOG_DBG("Fed the watchdog");

	return 0;
}

static void mcux_wdog32_isr(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct mcux_wdog32_data *data = dev->data;
#ifndef CONFIG_SOC_MIMX9352
	WDOG_Type *base = get_base_address(dev);
	uint32_t flags;

	flags = WDOG32_GetStatusFlags(base);
	WDOG32_ClearStatusFlags(base, flags);
#endif

	if (data->callback) {
		data->callback(dev, 0);
	}
}

static int mcux_wdog32_init(const struct device *dev)
{
	const struct mcux_wdog32_config *config = dev->config;

	if (config->clock_frequency == 0U) {
		int ret;

		ret = clock_control_configure(config->clock_dev, config->clock_subsys, NULL);
		if (ret && ret != -ENOSYS) {
			/* Real error occurred */
			LOG_ERR("Failed to configure clock: %d", ret);
			return ret;
		}

#if FSL_SDK_DISABLE_DRIVER_CLOCK_CONTROL
		ret = clock_control_on(config->clock_dev, config->clock_subsys);
		if (ret) {
			LOG_ERR("Failed to enable clock: %d", ret);
			return ret;
		}
#endif /* FSL_SDK_DISABLE_DRIVER_CLOCK_CONTROL */
	}

	/* Map the named MMIO region */
	DEVICE_MMIO_NAMED_MAP(dev, reg, K_MEM_CACHE_NONE | K_MEM_DIRECT_MAP);

	config->irq_config_func(dev);

	return 0;
}

static DEVICE_API(wdt, mcux_wdog32_api) = {
	.setup = mcux_wdog32_setup,
	.disable = mcux_wdog32_disable,
	.install_timeout = mcux_wdog32_install_timeout,
	.feed = mcux_wdog32_feed,
};

#define TO_WDOG32_CLK_SRC(val) _DO_CONCAT(kWDOG32_ClockSource, val)
#define TO_WDOG32_CLK_DIV(val) _DO_CONCAT(kWDOG32_ClockPrescalerDivide, val)

#define WDOG32_CLK_SOURCE(id)      DT_INST_PROP(id, clk_source)
#define WDOG32_CLK_SOURCE_NAME(id) CONCAT(clksrc, WDOG32_CLK_SOURCE(id))

#define WDOG32_HAS_FIXED_CLOCK_FREQ(id)                                                            \
	DT_NODE_HAS_PROP(DT_INST_PHANDLE(id, clocks), clock_frequency)

#define WDOG32_CHECK_CLK_SOURCES(id)                                                               \
	IF_DISABLED(WDOG32_HAS_FIXED_CLOCK_FREQ(id),						\
	(BUILD_ASSERT(DT_INST_CLOCKS_HAS_NAME(id, WDOG32_CLK_SOURCE_NAME(id)),			\
			"WDOG32 instance " STRINGIFY(id) " clk-source without named clock")))

#define MCUX_WDOG32_INIT_CONFIG(id)                                                                \
	static void mcux_wdog32_config_func_##id(const struct device *dev);                        \
                                                                                                   \
	WDOG32_CHECK_CLK_SOURCES(id);                                                              \
                                                                                                   \
	static const struct mcux_wdog32_config mcux_wdog32_config_##id = {                         \
		DEVICE_MMIO_NAMED_ROM_INIT(reg, DT_DRV_INST(id)),                                  \
		.clock_frequency =                                                                 \
			COND_CODE_1(WDOG32_HAS_FIXED_CLOCK_FREQ(id),                               \
				    (DT_INST_PROP_BY_PHANDLE(id, clocks, clock_frequency)), (0)),  \
		.clock_dev = COND_CODE_1(WDOG32_HAS_FIXED_CLOCK_FREQ(id), (NULL),                  \
					 (DEVICE_DT_GET(DT_INST_CLOCKS_CTLR_BY_NAME(               \
						 id, WDOG32_CLK_SOURCE_NAME(id))))),               \
		.clock_subsys = COND_CODE_1(WDOG32_HAS_FIXED_CLOCK_FREQ(id), (NULL),               \
					    ((clock_control_subsys_t)(DT_INST_CLOCKS_CELL_BY_NAME( \
						    id, WDOG32_CLK_SOURCE_NAME(id), name)))),      \
		.clk_source = TO_WDOG32_CLK_SRC(DT_INST_PROP(id, clk_source)),                     \
		.clk_divider = TO_WDOG32_CLK_DIV(DT_INST_PROP(id, clk_divider)),                   \
		.irq_config_func = mcux_wdog32_config_func_##id,                                   \
	};                                                                                         \
                                                                                                   \
	static struct mcux_wdog32_data mcux_wdog32_data_##id;                                      \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(id, mcux_wdog32_init, NULL, &mcux_wdog32_data_##id,                  \
			      &mcux_wdog32_config_##id, POST_KERNEL,                               \
			      CONFIG_KERNEL_INIT_PRIORITY_DEVICE, &mcux_wdog32_api);               \
                                                                                                   \
	static void mcux_wdog32_config_func_##id(const struct device *dev)                         \
	{                                                                                          \
		IRQ_CONNECT(DT_INST_IRQN(id), DT_INST_IRQ(id, priority), mcux_wdog32_isr,          \
			    DEVICE_DT_INST_GET(id), 0);                                            \
		irq_enable(DT_INST_IRQN(id));                                                      \
	}

DT_INST_FOREACH_STATUS_OKAY(MCUX_WDOG32_INIT_CONFIG)

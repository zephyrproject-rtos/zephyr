/*
 * Copyright (C) 2017 Intel Corporation
 * Copyright (c) 2025-2026 Espressif Systems (Shanghai) Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT espressif_esp32_watchdog

#if defined(CONFIG_SOC_SERIES_ESP32C5) || defined(CONFIG_SOC_SERIES_ESP32C61) ||                   \
	defined(CONFIG_SOC_SERIES_ESP32C6) || defined(CONFIG_SOC_SERIES_ESP32H2)
#include <soc/lp_aon_reg.h>
#elif !defined(CONFIG_SOC_SERIES_ESP32P4) && !defined(CONFIG_SOC_SERIES_ESP32S31)
#include <soc/rtc_cntl_reg.h>
#endif
#include <soc/timer_group_reg.h>
#include <hal/mwdt_ll.h>
#include <hal/wdt_hal.h>

#include <string.h>
#include <zephyr/drivers/watchdog.h>
#include <zephyr/drivers/interrupt_controller/intc_esp32.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/device.h>

#if CONFIG_SOC_FAMILY_ESPRESSIF_PM_POWER_DOWN_PERIPHERAL_IN_LIGHT_SLEEP &&                         \
	SOC_MWDT_SUPPORT_SLEEP_RETENTION
#define WDT_SLEEP_RETENTION_ENABLED 1
#else
#define WDT_SLEEP_RETENTION_ENABLED 0
#endif

#if WDT_SLEEP_RETENTION_ENABLED
#include <hal/mwdt_periph.h>
#include <esp_private/sleep_retention.h>
#endif

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(wdt_esp32, CONFIG_WDT_LOG_LEVEL);

#define MWDT_TICK_PRESCALER		40000
#define MWDT_TICKS_PER_US		500

struct wdt_esp32_data {
	wdt_hal_context_t hal;
	uint32_t timeout;
	wdt_stage_action_t mode;
	wdt_callback_t callback;
};

struct wdt_esp32_config {
	wdt_inst_t wdt_inst;
	const struct device *clock_dev;
	const clock_control_subsys_t clock_subsys;
	void (*irq_configure)(void);
};

static inline void wdt_esp32_seal(const struct device *dev)
{
	struct wdt_esp32_data *data = dev->data;

	wdt_hal_write_protect_enable(&data->hal);
}

static inline void wdt_esp32_unseal(const struct device *dev)
{
	struct wdt_esp32_data *data = dev->data;

	wdt_hal_write_protect_disable(&data->hal);
}

static void wdt_esp32_enable(const struct device *dev)
{
	struct wdt_esp32_data *data = dev->data;

	wdt_esp32_unseal(dev);
	wdt_hal_enable(&data->hal);
	wdt_esp32_seal(dev);

}

static int wdt_esp32_disable(const struct device *dev)
{
	struct wdt_esp32_data *data = dev->data;

	wdt_esp32_unseal(dev);
	wdt_hal_disable(&data->hal);
	wdt_esp32_seal(dev);

	return 0;
}

static void wdt_esp32_isr(const void *arg);

static int wdt_esp32_feed(const struct device *dev, int channel_id)
{
	struct wdt_esp32_data *data = dev->data;

	wdt_esp32_unseal(dev);
	wdt_hal_feed(&data->hal);
	wdt_esp32_seal(dev);

	return 0;
}

static int wdt_esp32_set_config(const struct device *dev, uint8_t options)
{
	struct wdt_esp32_data *data = dev->data;

	wdt_esp32_unseal(dev);
	wdt_hal_config_stage(&data->hal, WDT_STAGE0, data->timeout, WDT_STAGE_ACTION_INT);
	wdt_hal_config_stage(&data->hal, WDT_STAGE1, data->timeout, data->mode);
	wdt_esp32_enable(dev);
	wdt_esp32_seal(dev);
	wdt_esp32_feed(dev, 0);

	return 0;
}

static int wdt_esp32_install_timeout(const struct device *dev,
				     const struct wdt_timeout_cfg *cfg)
{
	struct wdt_esp32_data *data = dev->data;

	if (cfg->window.min != 0U || cfg->window.max == 0U) {
		return -EINVAL;
	}

	data->timeout = cfg->window.max;
	data->callback = cfg->callback;

	/* Set mode of watchdog and callback */
	switch (cfg->flags) {
	case WDT_FLAG_RESET_SOC:
		data->mode = WDT_STAGE_ACTION_RESET_SYSTEM;
		LOG_DBG("Configuring reset SOC mode");
		break;

	case WDT_FLAG_RESET_CPU_CORE:
		data->mode = WDT_STAGE_ACTION_RESET_CPU;
		LOG_DBG("Configuring reset CPU mode");
		break;

	case WDT_FLAG_RESET_NONE:
		data->mode = WDT_STAGE_ACTION_OFF;
		LOG_DBG("Configuring non-reset mode");
		break;

	default:
		LOG_ERR("Unsupported watchdog config flag");
		return -EINVAL;
	}

	return 0;
}

#if WDT_SLEEP_RETENTION_ENABLED
static esp_err_t wdt_create_sleep_retention_cb(void *arg)
{
	uint32_t group_id = (uint32_t)(uintptr_t)arg;
	sleep_retention_module_t module =
		(group_id == 0) ? SLEEP_RETENTION_MODULE_TG0_WDT : SLEEP_RETENTION_MODULE_TG1_WDT;

	return sleep_retention_entries_create(tg_wdt_regs_retention[group_id].link_list,
					      tg_wdt_regs_retention[group_id].link_num,
					      REGDMA_LINK_PRI_SYS_PERIPH_LOW, module);
}

static void wdt_esp32_sleep_retention_init(uint32_t group_id)
{
	sleep_retention_module_t module =
		(group_id == 0) ? SLEEP_RETENTION_MODULE_TG0_WDT : SLEEP_RETENTION_MODULE_TG1_WDT;

	sleep_retention_module_init_param_t init_param = {
		.cbs = {.create = {.handle = wdt_create_sleep_retention_cb,
				   .arg = (void *)(uintptr_t)group_id}},
		.attribute = SLEEP_RETENTION_MODULE_ATTR_ATTACH,
		.depends = RETENTION_MODULE_BITMAP_INIT(CLOCK_SYSTEM)};

	esp_err_t err = sleep_retention_module_init(module, &init_param);

	if (err == ESP_OK) {
		err = sleep_retention_module_allocate(module);
	}
	if (err == ESP_OK) {
		err = sleep_retention_module_attach(module);
	}
	if (err != ESP_OK) {
		LOG_WRN("WDT%d sleep retention init failed (%d)", group_id, err);
	}
}
#endif /* WDT_SLEEP_RETENTION_ENABLED */

static int wdt_esp32_init(const struct device *dev)
{
	const struct wdt_esp32_config *const config = dev->config;
	struct wdt_esp32_data *data = dev->data;

	if (!device_is_ready(config->clock_dev)) {
		LOG_ERR("clock control device not ready");
		return -ENODEV;
	}

	clock_control_on(config->clock_dev, config->clock_subsys);

	wdt_hal_init(&data->hal, config->wdt_inst, MWDT_TICK_PRESCALER, true);

	config->irq_configure();

#if WDT_SLEEP_RETENTION_ENABLED
	wdt_esp32_sleep_retention_init(config->wdt_inst - WDT_MWDT0);
#endif

	return 0;
}

static void IRAM_ATTR wdt_esp32_isr(const void *arg)
{
	const struct device *dev = (const struct device *)arg;
	struct wdt_esp32_data *data = dev->data;

	if (data->callback) {
		data->callback(dev, 0);
	}

	wdt_hal_handle_intr(&data->hal);
}

static DEVICE_API(wdt, wdt_api) = {.setup = wdt_esp32_set_config,
				   .disable = wdt_esp32_disable,
				   .install_timeout = wdt_esp32_install_timeout,
				   .feed = wdt_esp32_feed};

/*
 * Instantiated per node label, so MWDT0 and MWDT1 keep their numbers whichever
 * of the two nodes are enabled.
 */
/* clang-format off */
#define ESP32_WDT_INIT(idx)                                                                        \
	static struct wdt_esp32_data wdt##idx##_data;                                              \
	static void wdt_esp32_##idx##_irq_configure(void)                                          \
	{                                                                                          \
		IRQ_CONNECT(DT_IRQN(DT_NODELABEL(wdt##idx)), IRQ_DEFAULT_PRIORITY, wdt_esp32_isr,  \
			    DEVICE_DT_GET(DT_NODELABEL(wdt##idx)), ESP_INTR_FLAG_IRAM);            \
		irq_enable(DT_IRQN(DT_NODELABEL(wdt##idx)));                                       \
	}                                                                                          \
	static const struct wdt_esp32_config wdt_esp32_config##idx = {                             \
		.wdt_inst = WDT_MWDT##idx,                                                         \
		.clock_dev = DEVICE_DT_GET(DT_CLOCKS_CTLR(DT_NODELABEL(wdt##idx))),                \
		.clock_subsys = (clock_control_subsys_t)DT_CLOCKS_CELL(DT_NODELABEL(wdt##idx),     \
								       offset),            \
		.irq_configure = wdt_esp32_##idx##_irq_configure,                                  \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_DEFINE(DT_NODELABEL(wdt##idx), wdt_esp32_init, NULL, &wdt##idx##_data,           \
			 &wdt_esp32_config##idx, PRE_KERNEL_1, CONFIG_KERNEL_INIT_PRIORITY_DEVICE, \
			 &wdt_api)
/* clang-format on */

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(wdt0))
ESP32_WDT_INIT(0);
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(wdt1))
ESP32_WDT_INIT(1);
#endif

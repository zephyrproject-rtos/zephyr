/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Infineon Technologies AG,
 * SPDX-FileCopyrightText: or an affiliate of Infineon Technologies AG. All rights reserved.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Watchdog timer driver for the Infineon PSOC4 HVMS family.
 *
 * The watchdog is a free-running 32-bit counter clocked by clk_lf and compared against absolute
 * warn and upper limits. Feeding the watchdog resets the counter to zero.
 */

#define DT_DRV_COMPAT infineon_wdt_hvms

#include <infineon_kconfig.h>
#include "cy_wdt.h"

#include <zephyr/devicetree.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/watchdog.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>
LOG_MODULE_REGISTER(wdt_infineon_hvms, CONFIG_WDT_LOG_LEVEL);

/* Enabling the WDT takes up to 3 clk_lf cycles to synchronize before Cy_WDT_IsEnabled() reflects
 * the new state.
 */
#define IFX_WDT_HVMS_ENABLE_TIMEOUT_US 1000U

struct ifx_wdt_hvms_config {
	const struct device *clk_dev;
	void (*irq_config)(void);
};

struct ifx_wdt_hvms_data {
	wdt_callback_t callback;
	uint32_t timeout_ms;
	bool timeout_installed;
	bool wdt_initialized;
};

static void ifx_wdt_hvms_isr(const struct device *dev)
{
	struct ifx_wdt_hvms_data *data = dev->data;

	if (data->callback != NULL) {
		data->callback(dev, 0);
	}
	Cy_WDT_MaskInterrupt();
}

/* Converts a timeout to clk_lf ticks, failing if clk_lf is off or the counter can't hold it. */
static int ifx_wdt_hvms_timeout_to_ticks(const struct device *dev, uint32_t timeout_ms,
					 uint32_t *ticks)
{
	const struct ifx_wdt_hvms_config *config = dev->config;
	uint32_t lf_freq = 0U;
	uint64_t ticks64;
	int ret;

	ret = clock_control_get_rate(config->clk_dev, NULL, &lf_freq);
	if (ret < 0 || lf_freq == 0U) {
		LOG_ERR("clk_lf rate is unavailable");
		return -EIO;
	}

	ticks64 = ((uint64_t)timeout_ms * lf_freq) / MSEC_PER_SEC;
	if (ticks64 == 0U || ticks64 > UINT32_MAX) {
		LOG_ERR("Invalid timeout");
		return -ENOTSUP;
	}

	*ticks = (uint32_t)ticks64;

	return 0;
}

static int ifx_wdt_hvms_setup(const struct device *dev, uint8_t options)
{
	struct ifx_wdt_hvms_data *data = dev->data;
	uint32_t upper_limit_ticks;
	int ret;

	if (data->wdt_initialized) {
		LOG_ERR("Already initialized");
		return -EBUSY;
	}

	ret = ifx_wdt_hvms_timeout_to_ticks(dev, data->timeout_ms, &upper_limit_ticks);
	if (ret < 0) {
		return ret;
	}

	/* Unlock and disable before doing other work */
	Cy_WDT_Unlock();
	Cy_WDT_Disable();

	Cy_WDT_ClearInterrupt();
	Cy_WDT_MaskInterrupt();

	/* Window mode is not supported: make sure no stale lower limit or auto service
	 * configuration is left over from earlier code.
	 */
	Cy_WDT_SetLowerLimit(CY_WDT_DEFAULT_LOWER_LIMIT);
	Cy_WDT_SetLowerAction(CY_WDT_LOW_UPPER_LIMIT_ACTION_NONE);
	Cy_WDT_SetAutoService(CY_WDT_DISABLE);

	Cy_WDT_SetUpperLimit(upper_limit_ticks);
	Cy_WDT_SetUpperAction(CY_WDT_LOW_UPPER_LIMIT_ACTION_RESET);

	if (data->callback != NULL) {
		/* Fire a warning interrupt at 75% of the timeout, ahead of the
		 * upper-limit reset, so the installed callback can run.
		 */
		Cy_WDT_SetWarnLimit((upper_limit_ticks / 4U) * 3U);
		Cy_WDT_SetWarnAction(CY_WDT_WARN_ACTION_INT);
	} else {
		Cy_WDT_SetWarnLimit(CY_WDT_DEFAULT_WARN_LIMIT);
		Cy_WDT_SetWarnAction(CY_WDT_WARN_ACTION_NONE);
	}

	Cy_WDT_SetDeepSleepPause((options & WDT_OPT_PAUSE_IN_SLEEP) ? CY_WDT_ENABLE
								    : CY_WDT_DISABLE);
	Cy_WDT_SetDebugRun((options & WDT_OPT_PAUSE_HALTED_BY_DBG) ? CY_WDT_DISABLE
								   : CY_WDT_ENABLE);

	Cy_WDT_Enable();
	WAIT_FOR(Cy_WDT_IsEnabled(), IFX_WDT_HVMS_ENABLE_TIMEOUT_US, k_busy_wait(1));
	/* Start counting from 0 so the first period is the full timeout */
	Cy_WDT_SetService();
	Cy_WDT_Lock();

	if (!Cy_WDT_IsEnabled()) {
		return -ENOMSG;
	}

	data->wdt_initialized = true;

	if (data->callback != NULL) {
		Cy_WDT_UnmaskInterrupt();
		irq_enable(DT_INST_IRQN(0));
	}

	return 0;
}

static int ifx_wdt_hvms_disable(const struct device *dev)
{
	struct ifx_wdt_hvms_data *data = dev->data;

	Cy_WDT_MaskInterrupt();
	irq_disable(DT_INST_IRQN(0));

	Cy_WDT_Unlock();
	Cy_WDT_Disable();
	Cy_WDT_Lock();

	data->wdt_initialized = false;
	data->timeout_installed = false;

	return 0;
}

static int ifx_wdt_hvms_install_timeout(const struct device *dev, const struct wdt_timeout_cfg *cfg)
{
	struct ifx_wdt_hvms_data *data = dev->data;

	if (data->timeout_installed) {
		LOG_ERR("No more timeouts can be installed");
		return -ENOMEM;
	}

	if (cfg->flags && cfg->flags != WDT_FLAG_RESET_SOC) {
		LOG_WRN("Watchdog config flags not supported");
	}

	/* Window watchdog not supported */
	if (cfg->window.min != 0U || cfg->window.max == 0U) {
		return -EINVAL;
	}

	data->callback = cfg->callback;
	data->timeout_ms = cfg->window.max;
	data->timeout_installed = true;

	return 0;
}

static int ifx_wdt_hvms_feed(const struct device *dev, int channel_id)
{
	ARG_UNUSED(dev);

	/* Only channel 0 is supported */
	if (channel_id != 0) {
		return -EINVAL;
	}

	Cy_WDT_Unlock();
	Cy_WDT_ClearWatchdog();
	/* Resets the free-running counter to 0 */
	Cy_WDT_SetService();
	Cy_WDT_Lock();

	return 0;
}

static int ifx_wdt_hvms_init(const struct device *dev)
{
	const struct ifx_wdt_hvms_config *config = dev->config;

	if (!device_is_ready(config->clk_dev)) {
		LOG_ERR("clk_lf is not ready");
		return -ENODEV;
	}

	config->irq_config();

	return 0;
}

static DEVICE_API(wdt, ifx_wdt_hvms_api) = {
	.setup = ifx_wdt_hvms_setup,
	.disable = ifx_wdt_hvms_disable,
	.install_timeout = ifx_wdt_hvms_install_timeout,
	.feed = ifx_wdt_hvms_feed,
};

static void ifx_wdt_hvms_irq_config(void)
{
	IRQ_CONNECT(DT_INST_IRQN(0), DT_INST_IRQ(0, priority), ifx_wdt_hvms_isr,
		    DEVICE_DT_INST_GET(0), 0);
}

static const struct ifx_wdt_hvms_config ifx_wdt_hvms_config = {
	.clk_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(0)),
	.irq_config = ifx_wdt_hvms_irq_config,
};

static struct ifx_wdt_hvms_data ifx_wdt_hvms_data;

DEVICE_DT_INST_DEFINE(0, ifx_wdt_hvms_init, NULL, &ifx_wdt_hvms_data, &ifx_wdt_hvms_config,
		      POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEVICE, &ifx_wdt_hvms_api);

/*
 * Copyright (c) 2026 Renesas Electronics Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @brief Independent Watchdog (IWDT) Driver for Renesas RA
 */

#define DT_DRV_COMPAT renesas_ra_iwdt

#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/watchdog.h>
#include <soc.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>
#include <stdint.h>

#include <r_iwdt.h>

#define LOG_LEVEL CONFIG_WDT_LOG_LEVEL
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(wdt_iwdt_ra);

#if defined(CONFIG_WDT_RENESAS_RA_IWDT_AUTO_START_MODE)
/* These options are converted to OFS0 bits in bsp_mcu_ofs_iwdt.h */
#define IWDT_AUTO_START_TIMEOUT CONFIG_WDT_RENESAS_RA_IWDT_AUTO_START_TIMEOUT_CYCLES
#define IWDT_AUTO_START_DIV     CONFIG_WDT_RENESAS_RA_IWDT_AUTO_START_CLOCK_DIVISION
#define IWDT_AUTO_START_WIN_S   CONFIG_WDT_RENESAS_RA_IWDT_AUTO_START_WINDOW_START
#define IWDT_AUTO_START_WIN_E   CONFIG_WDT_RENESAS_RA_IWDT_AUTO_START_WINDOW_END

BUILD_ASSERT(IWDT_AUTO_START_TIMEOUT == 128 || IWDT_AUTO_START_TIMEOUT == 512 ||
		     IWDT_AUTO_START_TIMEOUT == 1024 || IWDT_AUTO_START_TIMEOUT == 2048,
	     "WDT_RENESAS_RA_IWDT_AUTO_START_TIMEOUT_CYCLES must be 128, 512, 1024 or 2048");
BUILD_ASSERT(IWDT_AUTO_START_DIV == 1 || IWDT_AUTO_START_DIV == 16 || IWDT_AUTO_START_DIV == 32 ||
		     IWDT_AUTO_START_DIV == 64 || IWDT_AUTO_START_DIV == 128 ||
		     IWDT_AUTO_START_DIV == 256,
	     "WDT_RENESAS_RA_IWDT_AUTO_START_CLOCK_DIVISION must be 1, 16, 32, 64, 128 or 256");
BUILD_ASSERT(IWDT_AUTO_START_WIN_S == 100 || IWDT_AUTO_START_WIN_S == 75 ||
		     IWDT_AUTO_START_WIN_S == 50 || IWDT_AUTO_START_WIN_S == 25,
	     "WDT_RENESAS_RA_IWDT_AUTO_START_WINDOW_START must be 100, 75, 50 or 25");
BUILD_ASSERT(IWDT_AUTO_START_WIN_E == 0 || IWDT_AUTO_START_WIN_E == 25 ||
		     IWDT_AUTO_START_WIN_E == 50 || IWDT_AUTO_START_WIN_E == 75,
	     "WDT_RENESAS_RA_IWDT_AUTO_START_WINDOW_END must be 0, 25, 50 or 75");
/* The HW ignores the window end position if it is not smaller than the window start position */
BUILD_ASSERT(IWDT_AUTO_START_WIN_E < IWDT_AUTO_START_WIN_S,
	     "WDT_RENESAS_RA_IWDT_AUTO_START_WINDOW_END must be smaller than "
	     "WDT_RENESAS_RA_IWDT_AUTO_START_WINDOW_START");

/* Count period fixed in OFS0, in IWDTCLK cycles */
#define IWDT_AUTO_START_CYCLES (IWDT_AUTO_START_TIMEOUT * IWDT_AUTO_START_DIV)

/* The window covers the whole period, so a refresh is permitted at any time */
#define IWDT_AUTO_START_WINDOW_FULL (IWDT_AUTO_START_WIN_S == 100 && IWDT_AUTO_START_WIN_E == 0)
#endif

/* IWDTCLK frequency in Hz */
#define IWDT_RENESAS_RA_CLOCK_FREQ BSP_FEATURE_IWDT_CLOCK_FREQUENCY

/* In the register start mode the timing is calculated at install_timeout() */
#if !defined(CONFIG_WDT_RENESAS_RA_IWDT_AUTO_START_MODE)

#define IWDT_WINDOW_INVALID (-1)

/* IWDTCR clock division setting and its divisor (RM Table 25.1) */
struct iwdt_clk_div_map {
	wdt_clock_division_t reg_val;
	uint16_t divisor;
};

static const struct iwdt_clk_div_map iwdt_clk_div_table[] = {
	{WDT_CLOCK_DIVISION_1, 1},   {WDT_CLOCK_DIVISION_16, 16},   {WDT_CLOCK_DIVISION_32, 32},
	{WDT_CLOCK_DIVISION_64, 64}, {WDT_CLOCK_DIVISION_128, 128}, {WDT_CLOCK_DIVISION_256, 256},
};

/* IWDTTOPS timeout setting and its period in IWDTCLK cycles (RM Table 25.1/25.2) */
struct iwdt_timeout_map {
	wdt_timeout_t reg_val;
	uint16_t cycles;
};

static const struct iwdt_timeout_map iwdt_timeout_table[] = {
	{WDT_TIMEOUT_128, 128},
	{WDT_TIMEOUT_512, 512},
	{WDT_TIMEOUT_1024, 1024},
	{WDT_TIMEOUT_2048, 2048},
};

/* Window start for each quarter of the period (RM Table 25.3) */
static const int32_t iwdt_window_start_lut[] = {
	[0] = WDT_WINDOW_START_100, [1] = WDT_WINDOW_START_75, [2] = WDT_WINDOW_START_50,
	[3] = WDT_WINDOW_START_25,  [4] = IWDT_WINDOW_INVALID,
};

/* Window end for each quarter of the period (RM Table 25.3) */
static const int32_t iwdt_window_end_lut[] = {
	[0] = IWDT_WINDOW_INVALID, [1] = WDT_WINDOW_END_75, [2] = WDT_WINDOW_END_50,
	[3] = WDT_WINDOW_END_25,   [4] = WDT_WINDOW_END_0,
};

#endif /* !CONFIG_WDT_RENESAS_RA_IWDT_AUTO_START_MODE */

struct iwdt_config {
	/* iwdtclk */
	const struct device *clock_dev;
};

struct iwdt_data {
	struct k_mutex lock;
	iwdt_instance_ctrl_t fsp_ctrl;
	wdt_callback_t callback;
	wdt_reset_control_t reset_control;
#if !defined(CONFIG_WDT_RENESAS_RA_IWDT_AUTO_START_MODE)
	wdt_window_start_t start_window;
	wdt_window_end_t end_window;
	wdt_clock_division_t clock_division;
	wdt_timeout_t timeout;
#endif
	/* Timeout installed */
	bool timeout_installed;
	/* wdt_setup() done */
	bool started;
};

/* Check that the IWDTCLK source is ready and runs at IWDT_RENESAS_RA_CLOCK_FREQ */
static int iwdt_renesas_ra_init(const struct device *dev)
{
	const struct iwdt_config *cfg = dev->config;
	struct iwdt_data *data = dev->data;
	uint32_t rate;
	int ret;

	k_mutex_init(&data->lock);

	if (!device_is_ready(cfg->clock_dev)) {
		LOG_ERR("IWDTCLK source device is not ready");
		return -ENODEV;
	}

	if (clock_control_get_status(cfg->clock_dev, NULL) != CLOCK_CONTROL_STATUS_ON) {
		LOG_ERR("IWDTCLK source is not enabled");
		return -ENODEV;
	}

	ret = clock_control_get_rate(cfg->clock_dev, NULL, &rate);
	if (ret != 0) {
		LOG_ERR("Fail to get IWDTCLK source rate (%d)", ret);
		return ret;
	}

	if (rate != IWDT_RENESAS_RA_CLOCK_FREQ) {
		LOG_ERR("IWDTCLK rate %u Hz does not correct. Expect: %lu", rate,
			(unsigned long)IWDT_RENESAS_RA_CLOCK_FREQ);
		return -EINVAL;
	}

	return 0;
}

static int iwdt_renesas_ra_disable(const struct device *dev)
{
	struct iwdt_data *data = dev->data;

	if (!data->started) {
		LOG_ERR("iwdt has not been enabled yet");
		return -EFAULT;
	}

	LOG_ERR("Independent Watchdog cannot be stopped once started");

	return -EPERM;
}

static int iwdt_renesas_ra_feed(const struct device *dev, int channel_id)
{
	struct iwdt_data *data = dev->data;

	/* Single channel (0), valid after wdt_setup() */
	if (!data->started || channel_id != 0) {
		return -EINVAL;
	}

	if (R_IWDT_Refresh(&data->fsp_ctrl) != FSP_SUCCESS) {
		LOG_ERR("Fail to refresh watchdog!");
		return -EIO;
	}

	return 0;
}

#if defined(CONFIG_WDT_RENESAS_RA_IWDT_NMI)
static void iwdt_renesas_ra_callback_adapter(wdt_callback_args_t *p_args)
{
	const struct device *dev = p_args->p_context;
	struct iwdt_data *data = dev->data;

	if (data->callback != NULL) {
		data->callback(dev, 0);
	}
}
#endif /* CONFIG_WDT_RENESAS_RA_IWDT_NMI */

#if !defined(CONFIG_WDT_RENESAS_RA_IWDT_AUTO_START_MODE)
/*
 * Pick the shortest (clock_division, timeout) period that is >= window.max (always rounded up),
 * then map window.min/max to the nearest window start/end position (RM Table 25.1-25.3).
 * Return -EINVAL if window.max exceeds the longest period.
 */
static int iwdt_renesas_ra_timing_calculate(const struct wdt_timeout_cfg *z_cfg,
					    struct iwdt_data *data)
{
	size_t best_div_idx = 0;
	size_t best_timeout_idx = 0;
	/* Best period in IWDTCLK cycles * 1000 */
	uint64_t best_cycles_x1000 = UINT64_MAX;
	uint32_t best_period_ms;
	size_t window_start_idx;
	size_t window_end_idx;

	/* Compare in cycles (cycles * 1000 >= window.max * IWDTCLK) to avoid rounding errors */
	for (size_t i = 0; i < ARRAY_SIZE(iwdt_clk_div_table); i++) {
		for (size_t j = 0; j < ARRAY_SIZE(iwdt_timeout_table); j++) {
			uint64_t cycles_x1000 = 1000ULL * iwdt_clk_div_table[i].divisor *
						iwdt_timeout_table[j].cycles;

			if (cycles_x1000 <
			    (uint64_t)z_cfg->window.max * IWDT_RENESAS_RA_CLOCK_FREQ) {
				continue;
			}

			if (cycles_x1000 < best_cycles_x1000) {
				best_cycles_x1000 = cycles_x1000;
				best_div_idx = i;
				best_timeout_idx = j;
			}
		}
	}

	if (best_cycles_x1000 == UINT64_MAX) {
		LOG_ERR("iwdt window.max %u ms is longer than the longest period supported",
			z_cfg->window.max);
		return -EINVAL;
	}

	best_period_ms = (uint32_t)DIV_ROUND_UP(best_cycles_x1000, IWDT_RENESAS_RA_CLOCK_FREQ);

	/* The window can only sit at the 100/75/50/25/0% marks, round window.min/max up to one */
	window_start_idx = MIN((z_cfg->window.min * 4 + best_period_ms - 1) / best_period_ms, 4U);
	window_end_idx = MIN((z_cfg->window.max * 4 + best_period_ms - 1) / best_period_ms, 4U);

	/* The window end position must be smaller than the window start position (RM 25.2.3) */
	if (iwdt_window_start_lut[window_start_idx] == IWDT_WINDOW_INVALID ||
	    iwdt_window_end_lut[window_end_idx] == IWDT_WINDOW_INVALID ||
	    window_end_idx <= window_start_idx) {
		LOG_ERR("this iwdt window is not supported");
		return -ENOTSUP;
	}

	data->clock_division = iwdt_clk_div_table[best_div_idx].reg_val;
	data->timeout = iwdt_timeout_table[best_timeout_idx].reg_val;
	data->start_window = (wdt_window_start_t)iwdt_window_start_lut[window_start_idx];
	data->end_window = (wdt_window_end_t)iwdt_window_end_lut[window_end_idx];

	LOG_INF("iwdt actual period = %u ms, window start = %zu%%, window end = %zu%%",
		best_period_ms, (4 - window_start_idx) * 25, (4 - window_end_idx) * 25);

	return 0;
}
#endif /* !CONFIG_WDT_RENESAS_RA_IWDT_AUTO_START_MODE */

#define IWDT_RA_SUPPORTED_FLAGS (WDT_FLAG_RESET_NONE | WDT_FLAG_RESET_SOC)

static int iwdt_renesas_ra_install_timeout(const struct device *dev,
					   const struct wdt_timeout_cfg *z_cfg)
{
	struct iwdt_data *data = dev->data;
	int ret;

	/* Invalid window is reported before the state, whatever the IWDT state is */
	if (z_cfg->window.min > z_cfg->window.max || z_cfg->window.max == 0) {
		return -EINVAL;
	}

	k_mutex_lock(&data->lock, K_FOREVER);

	if (data->started) {
		LOG_ERR("cannot change timeout settings after wdt setup");
		ret = -EBUSY;
		goto end;
	}

	if (data->timeout_installed) {
		/* Single timeout only */
		ret = -ENOMEM;
		goto end;
	}

	if ((z_cfg->flags & ~IWDT_RA_SUPPORTED_FLAGS) != 0) {
		ret = -ENOTSUP;
		goto end;
	}

#if !defined(CONFIG_WDT_RENESAS_RA_IWDT_NMI)
	/* Without NMI only a reset response is supported (no RESET_NONE, no callback) */
	if (z_cfg->callback != NULL || (z_cfg->flags & WDT_FLAG_RESET_MASK) == 0) {
		LOG_ERR("IWDT NMI is not enabled, only a reset response is supported");
		ret = -ENOTSUP;
		goto end;
	}
#endif

	if (z_cfg->callback == NULL && (z_cfg->flags & WDT_FLAG_RESET_MASK) == 0) {
		LOG_ERR("no timeout callback set");
		ret = -EINVAL;
		goto end;
	}

	if (z_cfg->callback != NULL && (z_cfg->flags & WDT_FLAG_RESET_MASK) != 0) {
		LOG_ERR("WDT_FLAG_RESET_NONE should be chosen in case of interrupt response");
		ret = -ENOTSUP;
		goto end;
	}

#if defined(CONFIG_WDT_RENESAS_RA_IWDT_NMI) && defined(CONFIG_WDT_RENESAS_RA_IWDT_AUTO_START_MODE)
	/* OFS0 selects NMI in auto start mode, a reset-only timeout would never reset */
	if (z_cfg->callback == NULL) {
		LOG_ERR("IWDT is in NMI mode (OFS0), reset response is not available");
		ret = -ENOTSUP;
		goto end;
	}
#endif

#if defined(CONFIG_WDT_RENESAS_RA_IWDT_AUTO_START_MODE)
	/*
	 * The window, timeout and clock division are fixed in OFS0, so there is nothing to
	 * calculate. Only check that the fixed period is not shorter than window.max.
	 */
	if ((uint64_t)z_cfg->window.max * IWDT_RENESAS_RA_CLOCK_FREQ >
	    1000ULL * IWDT_AUTO_START_CYCLES) {
		LOG_ERR("iwdt window.max %u ms is longer than the period set in OFS0",
			z_cfg->window.max);
		ret = -EINVAL;
		goto end;
	}
#else
	ret = iwdt_renesas_ra_timing_calculate(z_cfg, data);
	if (ret != 0) {
		goto end;
	}
#endif

	data->callback = z_cfg->callback;
	data->reset_control =
		z_cfg->callback != NULL ? WDT_RESET_CONTROL_NMI : WDT_RESET_CONTROL_RESET;
	data->timeout_installed = true;

	ret = 0;

end:
	k_mutex_unlock(&data->lock);

	return ret;
}

static int iwdt_renesas_ra_setup(const struct device *dev, uint8_t options)
{
	struct iwdt_data *data = dev->data;
	wdt_cfg_t fsp_cfg = {0};
	int ret = 0;

#if defined(CONFIG_WDT_RENESAS_RA_IWDT_AUTO_START_MODE)
	/*
	 * The sleep behaviour is fixed by OFS0.IWDTSTPCTL at flash time, and the HAL sets it to 0
	 * (keep counting in Sleep, Snooze and Software Standby). It cannot be changed here, so the
	 * opt-in WDT_OPT_PAUSE_IN_SLEEP cannot be honored.
	 */
	if ((options & WDT_OPT_PAUSE_IN_SLEEP) != 0) {
		LOG_ERR("wdt pause in sleep mode not supported in auto start mode");
		return -ENOTSUP;
	}
#endif

	k_mutex_lock(&data->lock, K_FOREVER);

	if (data->started) {
		LOG_ERR("iwdt has been already setup");
		ret = -EBUSY;
		goto end;
	}

	if (!data->timeout_installed) {
		LOG_ERR("iwdt timeout should be installed before");
		ret = -EFAULT;
		goto end;
	}

#if !defined(CONFIG_WDT_RENESAS_RA_IWDT_AUTO_START_MODE)
	fsp_cfg.window_start = data->start_window;
	fsp_cfg.window_end = data->end_window;
	fsp_cfg.timeout = data->timeout;
	fsp_cfg.clock_division = data->clock_division;
	/* IWDTCSTPR.SLCSTP: stop counting in Sleep, Snooze and Software Standby */
	fsp_cfg.stop_control = (options & WDT_OPT_PAUSE_IN_SLEEP) != 0 ? WDT_STOP_CONTROL_ENABLE
								       : WDT_STOP_CONTROL_DISABLE;
#endif
	fsp_cfg.reset_control = data->reset_control;
	fsp_cfg.p_context = (void *)dev;
#if defined(CONFIG_WDT_RENESAS_RA_IWDT_NMI)
	fsp_cfg.p_callback = data->callback != NULL ? iwdt_renesas_ra_callback_adapter : NULL;
#endif

#if defined(CONFIG_WDT_RENESAS_RA_IWDT_AUTO_START_MODE)
	LOG_WRN("IWDT is configured for auto start mode; window, timeout and clock division "
		"are ignored here");
#elif !BSP_FEATURE_IWDT_SUPPORTS_REGISTER_START_MODE
#error "CONFIG_WDT_RENESAS_RA_IWDT_REGISTER_START_MODE is selected, but this SoC's "               \
	     "IWDT does not implement register start mode"
#endif

	if (R_IWDT_Open(&data->fsp_ctrl, &fsp_cfg) != FSP_SUCCESS) {
		LOG_ERR("Fail to setup IWDT");
		ret = -EIO;
		goto end;
	}

	/* Pause when halted by the debugger */
	R_DEBUG->DBGSTOPCR_b.DBGSTOP_IWDT = (options & WDT_OPT_PAUSE_HALTED_BY_DBG) != 0 ? 1 : 0;

#if !defined(CONFIG_WDT_RENESAS_RA_IWDT_AUTO_START_MODE) || IWDT_AUTO_START_WINDOW_FULL
	if (R_IWDT_Refresh(&data->fsp_ctrl) != FSP_SUCCESS) {
		LOG_ERR("Fail to kick IWDT");
		ret = -EIO;
		goto end;
	}
#else
	/*
	 * In auto start mode the counter has been running since reset. With a partial window this
	 * refresh could fall outside the refresh-permitted period and raise a refresh error
	 * (reset or NMI), so the first refresh is left to wdt_feed().
	 */
#endif

	data->started = true;

end:
	k_mutex_unlock(&data->lock);

	return ret;
}

static DEVICE_API(wdt, wdt_iwdt_ra_api) = {
	.disable = iwdt_renesas_ra_disable,
	.feed = iwdt_renesas_ra_feed,
	.install_timeout = iwdt_renesas_ra_install_timeout,
	.setup = iwdt_renesas_ra_setup,
};

#define IWDT_RENESAS_RA_DEFINE(idx)                                                                \
	static const struct iwdt_config iwdt_ra_cfg_##idx = {                                      \
		.clock_dev = DEVICE_DT_GET(DT_CLOCKS_CTLR(idx)),                                   \
	};                                                                                         \
	static struct iwdt_data iwdt_ra_data_##idx;                                                \
                                                                                                   \
	DEVICE_DT_DEFINE(idx, iwdt_renesas_ra_init, NULL, &iwdt_ra_data_##idx, &iwdt_ra_cfg_##idx, \
			 POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEVICE, &wdt_iwdt_ra_api);

DT_FOREACH_STATUS_OKAY(renesas_ra_iwdt, IWDT_RENESAS_RA_DEFINE)

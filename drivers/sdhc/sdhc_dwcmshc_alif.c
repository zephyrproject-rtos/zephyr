/*
 * SPDX-FileCopyrightText: Copyright (c) 2026, Analog Devices Inc.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Alif DWC MSHC SDHCI platform support
 */

#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/regulator.h>
#include <zephyr/logging/log.h>

#include "sdhc_dwcmshc.h"
#include "zephyr/drivers/sdhc.h"

#define DT_DRV_COMPAT alif_dwcmshc

LOG_MODULE_REGISTER(sdhc_dwcmshc_alif, CONFIG_SDHC_LOG_LEVEL);

struct alif_dwcmshc_config {
	const struct pinctrl_dev_config *pincfg;
	const struct device *clk_dev;
	const clock_control_subsys_t bclk;
	const clock_control_subsys_t tmclk;
	const clock_control_subsys_t hclk;
	const struct device *vmmc;
	const struct device *vqmmc;
	const struct gpio_dt_spec cd_gpio;
};

static int alif_dwcmshc_init(const struct device *dev)
{
	const struct sdhc_dwcmshc_host_config *config = dev->config;
	const struct alif_dwcmshc_config *plat_config = config->platform_config;
	int ret;

	/* Setup pin control and clocks */
	ret = pinctrl_apply_state(plat_config->pincfg, PINCTRL_STATE_DEFAULT);
	if (ret < 0) {
		LOG_ERR("Failed to apply pinctrl state: %d", ret);
		return ret;
	}

	ret = clock_control_on(plat_config->clk_dev, plat_config->bclk);
	if (ret < 0) {
		LOG_ERR("Failed to enable bclk: %d", ret);
		return ret;
	}

	ret = clock_control_on(plat_config->clk_dev, plat_config->tmclk);
	if (ret < 0) {
		LOG_ERR("Failed to enable tmclk: %d", ret);
		return ret;
	}

	ret = clock_control_on(plat_config->clk_dev, plat_config->hclk);
	if (ret < 0) {
		LOG_ERR("Failed to enable hclk: %d", ret);
		return ret;
	}

	if ((plat_config->cd_gpio.port != NULL) && gpio_is_ready_dt(&plat_config->cd_gpio)) {
		ret = gpio_pin_configure_dt(&plat_config->cd_gpio, GPIO_INPUT);
		if (ret < 0) {
			LOG_ERR("Failed to configure CD GPIO: %d", ret);
			return ret;
		}
	}

	if ((plat_config->vmmc != NULL) && !device_is_ready(plat_config->vmmc)) {
		LOG_ERR("vmmc regulator not ready");
		return -ENODEV;
	}

	if ((plat_config->vqmmc != NULL) && !device_is_ready(plat_config->vqmmc)) {
		LOG_ERR("vqmmc regulator not ready");
		return -ENODEV;
	}

	if (plat_config->vqmmc != NULL) {
		ret = regulator_enable(plat_config->vqmmc);
		if (ret < 0) {
			LOG_ERR("Failed to enable vqmmc: %d", ret);
		}
	}

	return 0;
}

static int alif_dwcmshc_set_ios_post(const struct device *dev, const struct sdhc_io *ios)
{
	const struct sdhc_dwcmshc_host_config *config = dev->config;
	const struct alif_dwcmshc_config *plat_config = config->platform_config;
	bool enabled;
	int ret;

	if (plat_config->vmmc != NULL) {
		/* regulator_enable() is reference counted: only switch on a state change. */
		enabled = regulator_is_enabled(plat_config->vmmc);
		if ((ios->power_mode == SDHC_POWER_ON) && !enabled) {
			ret = regulator_enable(plat_config->vmmc);
			if (ret < 0) {
				LOG_ERR("Failed to enable vmmc: %d", ret);
				return ret;
			}
		} else if ((ios->power_mode == SDHC_POWER_OFF) && enabled) {
			ret = regulator_disable(plat_config->vmmc);
			if (ret < 0) {
				LOG_ERR("Failed to disable vmmc: %d", ret);
				return ret;
			}
		}
	}

	/* Apply signal voltage */
	if (plat_config->vqmmc != NULL) {
		if (ios->signal_voltage == SD_VOL_3_3_V) {
			ret = regulator_set_voltage(plat_config->vqmmc, 3300000, 3300000);
		} else if (ios->signal_voltage == SD_VOL_1_8_V) {
			ret = regulator_set_voltage(plat_config->vqmmc, 1800000, 1800000);
		} else {
			LOG_ERR("Unsupported signal voltage!");
			ret = -ENOTSUP;
		}
		if (ret < 0) {
			LOG_ERR("Failed to apply regulator voltage: %d", ret);
			return ret;
		}
	}
	return 0;
}

static int alif_dwcmshc_get_card_present(const struct device *dev)
{
	const struct sdhc_dwcmshc_host_config *config = sdhc_dwcmshc_get_config(dev);
	const struct alif_dwcmshc_config *plat_config = config->platform_config;

	if ((plat_config->cd_gpio.port != NULL) && gpio_is_ready_dt(&plat_config->cd_gpio)) {
		return gpio_pin_get_dt(&plat_config->cd_gpio);
	} else if (config->non_removable) {
		return 1;
	}

	return ((sdhc_standard_read32(dev, SDHC_REG_PRESENT_STATE) &
		 SDHC_REG_PRESENT_STATE_CARD_INSERTED) != 0U)
		       ? 1
		       : 0;
}

static int alif_dwcmshc_set_clock(const struct device *dev, uint32_t tgt_clock)
{
	struct sdhc_dwcmshc_host *host = sdhc_dwcmshc_get_host(dev);
	uint32_t clk_div;
	uint32_t input_clk = host->max_clk;
	uint16_t clk;
	int ret;

	if (sdhc_dwcmshc_wait_inhibit_clear(
		    dev, SDHC_REG_PRESENT_STATE_CMD_INHIBIT | SDHC_REG_PRESENT_STATE_DAT_INHIBIT,
		    K_USEC(DWCMSHC_CMD_INHIBIT_TIMEOUT_US)) != 0) {
		LOG_ERR("clock change to %u blocked, present=0x%08x", tgt_clock,
			sdhc_standard_read32(dev, SDHC_REG_PRESENT_STATE));
		return -EBUSY;
	}

	sdhc_standard_write16(dev, SDHC_REG_CLOCK_CTRL, 0U);
	if (tgt_clock == 0U) {
		LOG_DBG("clock disabled");
		return 0;
	}

	/* The Alif IP appears to lie about its input clock- it runs in 10 bit divider
	 * mode, but the settings in the RM suggest an input clock of 200 MHz, not 100 MHz.
	 * reuse the generic 10 bit divider calculation with a doubled input clock
	 */
	clk = sdhc_dwcmshc_calc_clk(host, input_clk * 2U, tgt_clock, &clk_div);

	ret = sdhc_dwcmshc_enable_clk(dev, clk);
	if (ret == 0) {
		LOG_DBG("clock request=%u input=%u div=%u ctrl=0x%04x", tgt_clock,
			input_clk, clk_div, sdhc_standard_read16(dev, SDHC_REG_CLOCK_CTRL));
	}

	return ret;
}

const struct sdhc_dwcmshc_ops alif_mshc_ops = {.init = alif_dwcmshc_init,
					       .set_ios_post = alif_dwcmshc_set_ios_post,
					       .get_card_present = alif_dwcmshc_get_card_present,
					       .set_clock = alif_dwcmshc_set_clock};

static DEVICE_API(sdhc, alif_dwcmshc_api) = {
	.reset = sdhc_dwcmshc_reset,
	.request = sdhc_dwcmshc_request,
	.set_io = sdhc_dwcmshc_set_io,
	.get_card_present = sdhc_dwcmshc_get_card_present,
	.execute_tuning = sdhc_dwcmshc_execute_tuning,
	.card_busy = sdhc_dwcmshc_card_busy,
	.get_host_props = sdhc_dwcmshc_get_host_props,
};

#define ALIF_DWCMSHC_DEFINE(n)                                                                     \
	PINCTRL_DT_INST_DEFINE(n);                                                                 \
                                                                                                   \
	static void alif_dwcmshc_irq_config_##n(const struct device *dev)                          \
	{                                                                                          \
		ARG_UNUSED(dev);                                                                   \
		IRQ_CONNECT(DT_INST_IRQN(n), DT_INST_IRQ(n, priority), sdhc_dwcmshc_isr,           \
			    DEVICE_DT_INST_GET(n), 0);                                             \
		irq_enable(DT_INST_IRQN(n));                                                       \
	}                                                                                          \
                                                                                                   \
	static struct sdhc_dwcmshc_host alif_dwcmshc_data_##n;                                     \
                                                                                                   \
	static const struct alif_dwcmshc_config alif_dwcmshc_platform_config_##n = {               \
		.pincfg = PINCTRL_DT_INST_DEV_CONFIG_GET(n),                                       \
		.clk_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(n)),                                  \
		.bclk = (clock_control_subsys_t)DT_INST_CLOCKS_CELL_BY_NAME(n, bclk, clkid),       \
		.tmclk = (clock_control_subsys_t)DT_INST_CLOCKS_CELL_BY_NAME(n, tmclk, clkid),     \
		.hclk = (clock_control_subsys_t)DT_INST_CLOCKS_CELL_BY_NAME(n, hclk, clkid),       \
		.vmmc = DEVICE_DT_GET_OR_NULL(DT_INST_PHANDLE(n, vmmc_supply)),                    \
		.vqmmc = DEVICE_DT_GET_OR_NULL(DT_INST_PHANDLE(n, vqmmc_supply)),                  \
		.cd_gpio = GPIO_DT_SPEC_INST_GET_OR(n, cd_gpios, {}),                              \
	};                                                                                         \
                                                                                                   \
	static const struct sdhc_dwcmshc_host_config alif_dwcmshc_config_##n = {                   \
		.standard = SDHC_STANDARD_COMMON_CONFIG_DT_INIT(DT_DRV_INST(n), NULL),             \
		.non_removable = DT_INST_PROP(n, non_removable),                                   \
		.ops = &alif_mshc_ops,                                                             \
		.platform_config = &alif_dwcmshc_platform_config_##n,                              \
		.irq_config_func = alif_dwcmshc_irq_config_##n,                                    \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(n, sdhc_dwcmshc_init, NULL, &alif_dwcmshc_data_##n,                  \
			      &alif_dwcmshc_config_##n, POST_KERNEL, CONFIG_SDHC_INIT_PRIORITY,    \
			      &alif_dwcmshc_api);

DT_INST_FOREACH_STATUS_OKAY(ALIF_DWCMSHC_DEFINE)

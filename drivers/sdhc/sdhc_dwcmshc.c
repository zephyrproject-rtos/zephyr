/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-FileCopyrightText: Copyright 2026, Analog Devices Inc.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Generic SD Host Controller Interface core for DesignWare Cores MSHC.
 */

#include <errno.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/cache.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sd/sd_spec.h>
#include <zephyr/sys/byteorder.h>

#include "sdhc_dwcmshc.h"

LOG_MODULE_REGISTER(sdhc_dwcmshc, CONFIG_SDHC_LOG_LEVEL);

void sdhc_dwcmshc_isr(const struct device *dev)
{
	sdhc_standard_isr(dev);
}

int sdhc_dwcmshc_reset(const struct device *dev)
{
	return sdhc_standard_reset(dev);
}

int sdhc_dwcmshc_request(const struct device *dev, struct sdhc_command *cmd, struct sdhc_data *data)
{
	return sdhc_standard_request(dev, cmd, data);
}

int sdhc_dwcmshc_set_timing(const struct device *dev, enum sdhc_timing_mode timing)
{
	uint16_t ctrl;
	int ret;

	if (timing != SDHC_TIMING_HS400) {
		ret = sdhc_standard_timing_set(dev, timing);
		if ((ret == 0) && (timing == SDHC_TIMING_HS)) {
			/* The databook selects the SDR25 encoding for high speed mode. */
			ctrl = sdhc_standard_read16(dev, SDHC_REG_HOST_CTRL2);
			ctrl = (ctrl & ~SDHC_REG_HOST_CTRL2_UHS_MASK) |
			       SDHC_REG_HOST_CTRL2_UHS_SDR25;
			sdhc_standard_write16(dev, SDHC_REG_HOST_CTRL2, ctrl);
		}
		return ret;
	}

	/* HS400 uses a DWC MSHC-specific UHS Mode Select encoding. */
	ctrl = sdhc_standard_read16(dev, SDHC_REG_HOST_CTRL2);
	ctrl = (ctrl & ~SDHC_REG_HOST_CTRL2_UHS_MASK) | DWCMSHC_CTRL_UHS_HS400;
	sdhc_standard_write16(dev, SDHC_REG_HOST_CTRL2, ctrl);

	return 0;
}

int sdhc_dwcmshc_set_io(const struct device *dev, struct sdhc_io *ios)
{
	const struct sdhc_dwcmshc_host_config *config = sdhc_dwcmshc_get_config(dev);
	int ret;

	ret = sdhc_standard_set_io(dev, ios);
	if (ret != 0) {
		return ret;
	}

	/* Apply SoC-specific settings after the common host controls are programmed. */
	if ((config->ops != NULL) && (config->ops->set_ios_post != NULL)) {
		ret = config->ops->set_ios_post(dev, ios);
	}

	return ret;
}

int sdhc_dwcmshc_get_card_present(const struct device *dev)
{
	const struct sdhc_dwcmshc_host_config *config = sdhc_dwcmshc_get_config(dev);

	if (config->non_removable) {
		return 1;
	}

	if ((config->ops != NULL) && (config->ops->get_card_present != NULL)) {
		return config->ops->get_card_present(dev);
	}

	return sdhc_standard_get_card_present(dev);
}

int sdhc_dwcmshc_execute_tuning(const struct device *dev)
{
	return sdhc_standard_execute_tuning(dev);
}

int sdhc_dwcmshc_card_busy(const struct device *dev)
{
	return sdhc_standard_card_busy(dev);
}

int sdhc_dwcmshc_get_host_props(const struct device *dev, struct sdhc_host_props *props)
{
	int ret = sdhc_standard_get_host_props(dev, props);

	/* VDD1 capabilities alone do not describe the board's eMMC signaling voltage. */
	if ((ret == 0) && (props->hs200_support || props->hs400_support)) {
		props->host_caps.vol_180_support = 1U;
	}

	return ret;
}

int sdhc_dwcmshc_init(const struct device *dev)
{
	const struct sdhc_dwcmshc_host_config *config = sdhc_dwcmshc_get_config(dev);
	struct sdhc_dwcmshc_host *data = sdhc_dwcmshc_get_host(dev);
	struct sdhc_host_props *props = &data->standard.props;
	int ret;

#ifdef CONFIG_SDHC_DWCMSHC_ADMA2
	data->standard.adma2_boundary = DWCMSHC_ADMA2_BOUNDARY;
	data->standard.adma2_table = (uint8_t *)data->adma_desc;
	data->standard.adma2_table_size = sizeof(data->adma_desc);
#endif

	if ((config->ops != NULL) && (config->ops->init != NULL)) {
		ret = config->ops->init(dev);
		if (ret != 0) {
			return ret;
		}
	}

	sdhc_standard_host_init(dev);

	config->irq_config_func(dev);

	ret = sdhc_standard_init(dev);
	if (ret != 0) {
		return ret;
	}

	/* Restrict hardware capabilities to the wiring and platform hooks available. */
	if (config->standard.common.bus_width < 8U) {
		props->host_caps.bus_8_bit_support = 0U;
	}
	if (!props->host_caps.bus_8_bit_support) {
		props->hs400_support = false;
	}
	if (!props->hs400_support || (config->standard.ops == NULL) ||
	    (config->standard.ops->set_enhanced_strobe == NULL)) {
		props->hs400_enhanced_strobe_support = false;
	}

	return 0;
}

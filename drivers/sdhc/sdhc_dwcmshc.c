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

static int sdhc_dwcmshc_set_clock(const struct device *dev, uint32_t clock_hz)
{
	const struct sdhc_dwcmshc_host_config *config = sdhc_dwcmshc_get_config(dev);
	int ret;

	if ((config->ops != NULL) && (config->ops->set_clock != NULL)) {
		ret = config->ops->set_clock(dev, clock_hz);
	} else {
		ret = sdhc_standard_clock_set(dev, clock_hz);
	}

	return ret;
}

static int sdhc_dwcmshc_set_timing(const struct device *dev, enum sdhc_timing_mode timing)
{
	uint16_t ctrl;

	if (timing != SDHC_TIMING_HS400) {
		return sdhc_standard_timing_set(dev, timing);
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
	struct sdhc_standard_host_common_data *data = DEV_DATA(dev);
	struct sdhc_io *io = &data->io;
	int ret = 0;

	LOG_DBG("clock %u, bus mode %d, power %d, width %d, timing %s, driver %d, signal %s",
		(uint32_t)ios->clock, ios->bus_mode, ios->power_mode, ios->bus_width,
		sdhc_timing_mode_str(ios->timing), ios->driver_type,
		sd_voltage_str(ios->signal_voltage));

	if ((ios->bus_mode == SDHC_BUSMODE_OPENDRAIN) ||
	    ((ios->timing == SDHC_TIMING_HS400) && !data->props.hs400_support) ||
	    (ios->enhanced_strobe &&
	     ((ios->timing != SDHC_TIMING_HS400) || !data->props.hs400_enhanced_strobe_support))) {
		return -ENOTSUP;
	}

	if ((ios->clock != 0) &&
	    (((uint32_t)ios->clock > data->props.f_max) ||
	     ((uint32_t)ios->clock < data->props.f_min))) {
		return -ENOTSUP;
	}

	(void)k_mutex_lock(&data->lock, K_FOREVER);

	if ((ios->power_mode != 0) && (ios->power_mode != io->power_mode)) {
		if (ios->power_mode == SDHC_POWER_OFF) {
			sdhc_standard_power_off(dev);
			io->clock = 0;
		} else {
			data->init_clocks_needed = true;
			ret = sdhc_standard_power_on(dev);
			if (ret != 0) {
				goto out;
			}
		}
		io->power_mode = ios->power_mode;
	}

	if ((ios->signal_voltage != 0) && (ios->signal_voltage != io->signal_voltage)) {
		ret = sdhc_standard_signal_voltage_set(dev, ios->signal_voltage);
		if (ret != 0) {
			goto out;
		}
		io->signal_voltage = ios->signal_voltage;
	}

	if ((ios->driver_type != 0) && (ios->driver_type != io->driver_type)) {
		ret = sdhc_standard_driver_type_set(dev, ios->driver_type);
		if (ret != 0) {
			goto out;
		}
		io->driver_type = ios->driver_type;
	}

	if ((ios->timing != 0) && (ios->timing != io->timing)) {
		/* Stop the SD clock while the bus speed mode changes to avoid glitches */
		ret = sdhc_standard_sd_clock_stop(dev);
		if (ret != 0) {
			goto out;
		}
		io->clock = 0;

		ret = sdhc_dwcmshc_set_timing(dev, ios->timing);
		if (ret != 0) {
			goto out;
		}
		io->timing = ios->timing;
	}

	if (ios->clock != io->clock) {
		ret = sdhc_dwcmshc_set_clock(dev, ios->clock);
		if (ret != 0) {
			io->clock = 0;
			goto out;
		}
		io->clock = ios->clock;
	}

	if ((ios->bus_width != 0) && (ios->bus_width != io->bus_width)) {
		ret = sdhc_standard_bus_width_set(dev, ios->bus_width);
		if (ret != 0) {
			goto out;
		}
		io->bus_width = ios->bus_width;
	}

	if (ios->clock != 0 && data->init_clocks_needed) {
		/* Delay 74 clock cycles for SD card initialization */
		uint32_t delay_us =
			MAX(DIV_ROUND_UP(SDHC_STANDARD_INIT_CLOCK_CYCLES * USEC_PER_SEC,
			    ios->clock), SDHC_STANDARD_MIN_INIT_DELAY_US);

		k_usleep(delay_us);
		data->init_clocks_needed = false;
	}

	/* Apply SoC-specific settings after the common host controls are programmed. */
	if ((config->ops != NULL) && (config->ops->set_ios_post != NULL)) {
		ret = config->ops->set_ios_post(dev, ios);
		if (ret == 0) {
			io->enhanced_strobe = ios->enhanced_strobe;
		}
	}

out:
	k_mutex_unlock(&data->lock);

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

	if (config->ops != NULL) {
		data->standard.reset = config->ops->reset;
	}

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
	if (!props->hs400_support || (config->ops == NULL) || (config->ops->set_ios_post == NULL)) {
		props->hs400_enhanced_strobe_support = false;
	}

	return 0;
}

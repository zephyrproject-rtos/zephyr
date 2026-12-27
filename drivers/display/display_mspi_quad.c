/*
 * SPDX-FileCopyrightText: 2026 Muhammad Waleed Badar
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/display/mipi_display.h>
#include <zephyr/sys/util.h>

#include "display_mspi_quad.h"

static void display_mspi_quad_acquire(const struct display_mspi_quad_config *config,
				      struct display_mspi_quad_data *data,
				      enum mspi_io_mode io_mode)
{
	(void)k_sem_take(&data->lock, K_FOREVER);

	if (config->sw_multi_periph) {
		while (mspi_dev_config(config->bus, &config->dev_id, MSPI_DEVICE_CONFIG_ALL,
				       &data->dev_cfg) != 0) {
			;
		}
	} else {
		while (mspi_dev_config(config->bus, &config->dev_id, MSPI_DEVICE_CONFIG_NONE,
				       NULL) != 0) {
			;
		}
	}

	if (data->dev_cfg.io_mode != io_mode) {
		data->dev_cfg.io_mode = io_mode;
		while (mspi_dev_config(config->bus, &config->dev_id, MSPI_DEVICE_CONFIG_IO_MODE,
				       &data->dev_cfg) != 0) {
			;
		}
	}
}

static void display_mspi_quad_release(const struct display_mspi_quad_config *config,
				      struct display_mspi_quad_data *data)
{
	while (mspi_get_channel_status(config->bus, 0) != 0) {
		;
	}

	k_sem_give(&data->lock);
}

static int display_mspi_quad_transfer(const struct device *dev, enum mspi_io_mode io_mode,
				      uint8_t opcode, uint8_t cmd, const void *buf, size_t len)
{
	const struct display_mspi_quad_config *config = dev->config;
	struct display_mspi_quad_data *data = dev->data;
	const uint8_t *tx_buf = buf;
	struct mspi_xfer_packet packet = {
		.dir = MSPI_TX,
		.cmd = opcode,
		.address = (uint32_t)cmd << 8,
	};
	struct mspi_xfer xfer = {
		.cmd_length = 1U,
		.addr_length = 3U,
		.packets = &packet,
		.num_packet = 1U,
		.timeout = CONFIG_DISPLAY_MSPI_QUAD_TIMEOUT_MS,
	};
	int ret;

	display_mspi_quad_acquire(config, data, io_mode);

	/* Data longer than the controller's limit continues with chip enable held */
	do {
		size_t chunk = len;

		if (config->packet_data_limit != 0U) {
			chunk = MIN(len, config->packet_data_limit);
		}

		/* mspi_xfer_packet has no const buffer, TX only reads it */
		packet.data_buf = (uint8_t *)tx_buf;
		packet.num_bytes = (uint32_t)chunk;
		xfer.hold_ce = chunk < len;

		ret = mspi_transceive(config->bus, &config->dev_id, &xfer);
		if (ret < 0) {
			break;
		}

		len -= chunk;
		if (len > 0U) {
			tx_buf += chunk;
			packet.cmd = 0U;
			packet.address = 0U;
			xfer.cmd_length = 0U;
			xfer.addr_length = 0U;
		}
	} while (len > 0U);

	display_mspi_quad_release(config, data);

	return ret;
}

int display_mspi_quad_cmd_write(const struct device *dev, uint8_t cmd, const void *buf, size_t len)
{
	return display_mspi_quad_transfer(dev, MSPI_IO_MODE_SINGLE, DISPLAY_MSPI_QUAD_WRITE_CMD,
					  cmd, buf, len);
}

int display_mspi_quad_pixel_write(const struct device *dev, const void *buf, size_t len)
{
	return display_mspi_quad_transfer(dev, MSPI_IO_MODE_QUAD_1_1_4,
					  DISPLAY_MSPI_QUAD_WRITE_PIXEL,
					  MIPI_DCS_WRITE_MEMORY_START, buf, len);
}

int display_mspi_quad_init(const struct device *dev)
{
	const struct display_mspi_quad_config *config = dev->config;
	struct display_mspi_quad_data *data = dev->data;

	if (!device_is_ready(config->bus)) {
		return -ENODEV;
	}

	k_sem_init(&data->lock, 1, 1);

	return mspi_dev_config(config->bus, &config->dev_id,
			       MSPI_DEVICE_CONFIG_IO_MODE | MSPI_DEVICE_CONFIG_CPP |
				       MSPI_DEVICE_CONFIG_CE_NUM | MSPI_DEVICE_CONFIG_CE_POL |
				       MSPI_DEVICE_CONFIG_FREQUENCY,
			       &data->dev_cfg);
}

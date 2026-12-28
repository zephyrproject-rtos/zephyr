/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The panels behind a zephyr,mipi-dbi-spi host are not children of its SPI
 * controller, so the SPI emulation controller does not find emulators for
 * them. Define an emulator on each panel node, which is not on a bus known to
 * the emulation framework, and register it on the host's SPI emulation
 * controller ourselves, at the chip select the host uses for that panel.
 */

#include <string.h>
#include <zephyr/device.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>

#include "spi_sink_emul.h"

#define DT_DRV_COMPAT zephyr_mipi_dbi_spi

static int spi_sink_io(const struct emul *target, const struct spi_config *config,
		       const struct spi_buf_set *tx_bufs, const struct spi_buf_set *rx_bufs)
{
	struct spi_sink *sink = target->data;

	ARG_UNUSED(config);

	if (sink->fail) {
		return -EIO;
	}

	sink->transfers++;

	if (tx_bufs != NULL) {
		for (size_t i = 0; i < tx_bufs->count; i++) {
			sink->tx_bytes += tx_bufs->buffers[i].len;
		}
	}

	if (rx_bufs != NULL) {
		for (size_t i = 0; i < rx_bufs->count; i++) {
			if (rx_bufs->buffers[i].buf != NULL) {
				memset(rx_bufs->buffers[i].buf, 0, rx_bufs->buffers[i].len);
			}
		}
	}

	return 0;
}

static const struct spi_emul_api spi_sink_api = {
	.io = spi_sink_io,
};

static int spi_sink_init(const struct emul *target, const struct device *parent)
{
	ARG_UNUSED(target);
	ARG_UNUSED(parent);

	return 0;
}

#define SPI_SINK_DEFINE(node_id)                                                                   \
	static struct spi_sink spi_sink_##node_id = {                                              \
		.link = {.api = &spi_sink_api, .chipsel = DT_REG_ADDR(node_id)},                   \
	};                                                                                         \
	EMUL_DT_DEFINE(node_id, spi_sink_init, &spi_sink_##node_id, NULL, NULL, NULL);

#define SPI_SINK_REGISTER(node_id)                                                                 \
	if (!SPI_SINK_REPLACED(node_id)) {                                                         \
		spi_sink_##node_id.link.target = EMUL_DT_GET(node_id);                             \
		ret = spi_emul_register(DEVICE_DT_GET(DT_PHANDLE(DT_PARENT(node_id), spi_dev)),    \
					&spi_sink_##node_id.link);                                 \
		if (ret < 0) {                                                                     \
			return ret;                                                                \
		}                                                                                  \
	}

#define HOST_SINKS_DEFINE(inst) DT_INST_FOREACH_CHILD_STATUS_OKAY(inst, SPI_SINK_DEFINE)
#define HOST_SINKS_REGISTER(inst) DT_INST_FOREACH_CHILD_STATUS_OKAY(inst, SPI_SINK_REGISTER)

DT_INST_FOREACH_STATUS_OKAY(HOST_SINKS_DEFINE)

static int spi_sinks_register(void)
{
	int ret = 0;

	DT_INST_FOREACH_STATUS_OKAY(HOST_SINKS_REGISTER)

	return ret;
}

/* After the SPI controllers, before the MIPI DBI hosts and the displays */
BUILD_ASSERT(CONFIG_SPI_INIT_PRIORITY < 60 && CONFIG_MIPI_DBI_INIT_PRIORITY > 60);
SYS_INIT(spi_sinks_register, POST_KERNEL, 60);

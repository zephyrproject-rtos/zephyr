/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Linumiz
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT infineon_hyperram

#include <zephyr/device.h>
#include <zephyr/drivers/memc.h>
#include <zephyr/drivers/mspi.h>
#include <zephyr/drivers/mspi/devicetree.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(memc_mspi_infineon_hyperram, CONFIG_MEMC_LOG_LEVEL);

#define HR_CA_READ     BIT64(47)
#define HR_CA_REGISTER BIT64(46)

#define HR_XIP_READ     0xA0U
#define HR_XIP_WRITE    0x20U
#define HR_XIP_ADDR_LEN 5U

#define HR_ID0_LEN               2U
#define HR_ID0_MANUFACTURER      GENMASK(3, 0)
#define HR_MANUFACTURER_INFINEON 1U

struct hr_config {
	const struct device *bus;
	struct mspi_dev_id id;
	struct mspi_dev_cfg cfg;
	struct mspi_memmap_cfg memmap;
	uintptr_t window;
};

static int hr_read_id0(const struct device *dev, uint8_t *id0)
{
	const struct hr_config *config = dev->config;
	struct mspi_xfer_packet packet = {
		.dir = MSPI_RX,
		.cmd = (uint32_t)((HR_CA_READ | HR_CA_REGISTER) >> 32),
		.num_bytes = HR_ID0_LEN,
		.data_buf = id0,
	};
	struct mspi_xfer xfer = {
		.xfer_mode = MSPI_PIO,
		.rx_dummy = config->cfg.rx_dummy,
		.cmd_length = 2U,
		.addr_length = 4U,
		.packets = &packet,
		.num_packet = 1U,
		.timeout = CONFIG_MSPI_COMPLETION_TIMEOUT_TOLERANCE,
	};

	return mspi_transceive(config->bus, &config->id, &xfer);
}

static void *hr_get_mem_base(const struct device *dev)
{
	const struct hr_config *config = dev->config;

	return (void *)(config->window + config->memmap.address_offset);
}

static int hr_get_size(const struct device *dev, uint64_t *size)
{
	const struct hr_config *config = dev->config;

	*size = config->memmap.size;

	return 0;
}

static int hr_read_id(const struct device *dev, uint8_t *id, size_t len)
{
	const struct hr_config *config = dev->config;
	uint8_t id0[HR_ID0_LEN];
	int rc;

	rc = mspi_dev_config(config->bus, &config->id, MSPI_DEVICE_CONFIG_ALL, &config->cfg);
	if (rc != 0) {
		return rc;
	}

	rc = hr_read_id0(dev, id0);

	(void)mspi_get_channel_status(config->bus, 0U);

	if (rc != 0) {
		return rc;
	}

	memcpy(id, id0, MIN(len, sizeof(id0)));

	return 0;
}

static int hr_init(const struct device *dev)
{
	const struct hr_config *config = dev->config;
	uint8_t id0[HR_ID0_LEN];
	int rc;

	if (!device_is_ready(config->bus)) {
		return -ENODEV;
	}

	rc = mspi_dev_config(config->bus, &config->id, MSPI_DEVICE_CONFIG_ALL, &config->cfg);
	if (rc != 0) {
		return rc;
	}

	rc = hr_read_id0(dev, id0);

	if ((rc == 0) &&
	    (FIELD_GET(HR_ID0_MANUFACTURER, sys_get_le16(id0)) != HR_MANUFACTURER_INFINEON)) {
		LOG_ERR("Unexpected ID0 0x%04x", sys_get_le16(id0));
		rc = -ENODEV;
	}

	if (rc == 0) {
		rc = mspi_memmap_config(config->bus, &config->id, &config->memmap);
	}

	(void)mspi_get_channel_status(config->bus, 0U);

	return rc;
}

static DEVICE_API(memc, hr_api) = {
	.get_mem_base = hr_get_mem_base,
	.get_size = hr_get_size,
	.read_id = hr_read_id,
};

#define HR_DEFINE(inst)                                                                            \
	static const struct hr_config hr_config_##inst = {                                         \
		.bus = DEVICE_DT_GET(DT_INST_BUS(inst)),                                           \
		.id = MSPI_DEVICE_ID_DT_INST(inst),                                                \
		.cfg = {                                                                           \
			.ce_num = DT_INST_PROP_OR(inst, mspi_hardware_ce_num, 0),                  \
			.freq = DT_INST_PROP(inst, mspi_max_frequency),                            \
			.io_mode = MSPI_IO_MODE_OCTAL,                                             \
			.data_rate = MSPI_DATA_RATE_DUAL,                                          \
			.dqs_enable = true,                                                        \
			.rx_dummy = DT_INST_PROP(inst, rx_dummy),                                  \
			.tx_dummy = DT_INST_PROP(inst, rx_dummy),                                  \
			.read_cmd = HR_XIP_READ,                                                   \
			.write_cmd = HR_XIP_WRITE,                                                 \
			.cmd_length = 1U,                                                          \
			.addr_length = HR_XIP_ADDR_LEN,                                            \
		},                                                                                 \
		.memmap = MSPI_MEMMAP_CONFIG_DT_INST(inst),                                        \
		.window = DT_REG_ADDR_BY_IDX(DT_INST_BUS(inst), 1),                                \
	};                                                                                         \
	DEVICE_DT_INST_DEFINE(inst, hr_init, NULL, NULL, &hr_config_##inst,                        \
			      POST_KERNEL, CONFIG_MEMC_INIT_PRIORITY, &hr_api);

DT_INST_FOREACH_STATUS_OKAY(HR_DEFINE)

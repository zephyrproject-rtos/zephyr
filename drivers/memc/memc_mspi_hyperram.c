/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Linumiz
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT hyperram

#include <zephyr/device.h>
#include <zephyr/drivers/memc.h>
#include <zephyr/drivers/mspi.h>
#include <zephyr/drivers/mspi/devicetree.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(memc_mspi_hyperram, CONFIG_MEMC_LOG_LEVEL);

#define HR_CMD_MEM_READ  0x5U
#define HR_CMD_MEM_WRITE 0x1U
#define HR_CMD_REG_READ  0x7U
#define HR_CMD_LEN       1U
#define HR_ADDR_LEN      4U

#define HR_ID0_ADDR 0U
#define HR_ID0_LEN  2U

struct hr_config {
	const struct device *bus;
	struct mspi_dev_id id;
	struct mspi_dev_cfg cfg;
	struct mspi_memmap_cfg memmap;
	uintptr_t window;
};

struct hr_data {
	struct k_sem lock;
	uint8_t id0[HR_ID0_LEN];
};

/*
 * Read ID0 with the HyperBus register read command. The controller builds the
 * command-address from the command bits and the byte address.
 */
static int hr_read_id0(const struct device *dev, uint8_t *id0)
{
	const struct hr_config *config = dev->config;
	struct mspi_xfer_packet packet = {
		.dir = MSPI_RX,
		.cmd = HR_CMD_REG_READ,
		.address = HR_ID0_ADDR,
		.num_bytes = HR_ID0_LEN,
		.data_buf = id0,
	};
	struct mspi_xfer xfer = {
		.xfer_mode = MSPI_PIO,
		.rx_dummy = config->cfg.rx_dummy,
		.cmd_length = HR_CMD_LEN,
		.addr_length = HR_ADDR_LEN,
		.packets = &packet,
		.num_packet = 1U,
		.timeout = CONFIG_MSPI_COMPLETION_TIMEOUT_TOLERANCE,
	};

	return mspi_transceive(config->bus, &config->id, &xfer);
}

/* Take the device lock, then the bus with the device settings. */
static int hr_acquire(const struct device *dev)
{
	const struct hr_config *config = dev->config;
	struct hr_data *data = dev->data;
	int rc;

	(void)k_sem_take(&data->lock, K_FOREVER);

	rc = mspi_dev_config(config->bus, &config->id, MSPI_DEVICE_CONFIG_ALL, &config->cfg);
	if (rc != 0) {
		k_sem_give(&data->lock);
	}

	return rc;
}

/* Release the bus, then the device lock. */
static void hr_release(const struct device *dev)
{
	const struct hr_config *config = dev->config;
	struct hr_data *data = dev->data;

	(void)mspi_get_channel_status(config->bus, 0U);
	k_sem_give(&data->lock);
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
	const struct hr_data *data = dev->data;

	memcpy(id, data->id0, MIN(len, sizeof(data->id0)));

	return 0;
}

static int hr_init(const struct device *dev)
{
	const struct hr_config *config = dev->config;
	struct hr_data *data = dev->data;
	int rc;

	k_sem_init(&data->lock, 1, 1);

	if (!device_is_ready(config->bus)) {
		return -ENODEV;
	}

	rc = hr_acquire(dev);
	if (rc != 0) {
		return rc;
	}

	rc = hr_read_id0(dev, data->id0);
	if (rc == 0) {
		rc = mspi_memmap_config(config->bus, &config->id, &config->memmap);
	}

	hr_release(dev);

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
			.read_cmd = HR_CMD_MEM_READ,                                               \
			.write_cmd = HR_CMD_MEM_WRITE,                                             \
			.cmd_length = HR_CMD_LEN,                                                  \
			.addr_length = HR_ADDR_LEN,                                                \
		},                                                                                 \
		.memmap = MSPI_MEMMAP_CONFIG_DT_INST(inst),                                        \
		.window = DT_REG_ADDR_BY_IDX(DT_INST_BUS(inst), 1),                                \
	};                                                                                         \
	static struct hr_data hr_data_##inst;                                                      \
	DEVICE_DT_INST_DEFINE(inst, hr_init, NULL, &hr_data_##inst, &hr_config_##inst,             \
			      POST_KERNEL, CONFIG_MEMC_INIT_PRIORITY, &hr_api);

DT_INST_FOREACH_STATUS_OKAY(HR_DEFINE)

/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Linumiz
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT zephyr_pmbus

#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/drivers/pmbus.h>
#include <zephyr/drivers/smbus.h>
#include <zephyr/kernel.h>

struct pmbus_config {
	const struct device *smbus;
};

struct pmbus_data {
	/* Keeps the PAGE command and the command that follows it together */
	struct k_mutex lock;
};

static int pmbus_begin(const struct device *dev, uint16_t addr, uint8_t page)
{
	const struct pmbus_config *config = dev->config;
	struct pmbus_data *data = dev->data;
	int ret;

	k_mutex_lock(&data->lock, K_FOREVER);

	if (page == PMBUS_PAGE_NONE) {
		return 0;
	}

	ret = smbus_byte_data_write(config->smbus, addr, PMBUS_PAGE, page);
	if (ret < 0) {
		k_mutex_unlock(&data->lock);
	}

	return ret;
}

static int pmbus_end(const struct device *dev, int ret)
{
	struct pmbus_data *data = dev->data;

	k_mutex_unlock(&data->lock);

	return ret;
}

static int pmbus_op_read_byte(const struct device *dev, uint16_t addr, uint8_t page, uint8_t cmd,
			      uint8_t *val)
{
	const struct pmbus_config *config = dev->config;
	int ret = pmbus_begin(dev, addr, page);

	if (ret < 0) {
		return ret;
	}

	ret = smbus_byte_data_read(config->smbus, addr, cmd, val);

	return pmbus_end(dev, ret);
}

static int pmbus_op_read_word(const struct device *dev, uint16_t addr, uint8_t page, uint8_t cmd,
			      uint16_t *val)
{
	const struct pmbus_config *config = dev->config;
	int ret = pmbus_begin(dev, addr, page);

	if (ret < 0) {
		return ret;
	}

	ret = smbus_word_data_read(config->smbus, addr, cmd, val);

	return pmbus_end(dev, ret);
}

static int pmbus_op_send_byte(const struct device *dev, uint16_t addr, uint8_t page, uint8_t cmd)
{
	const struct pmbus_config *config = dev->config;
	int ret = pmbus_begin(dev, addr, page);

	if (ret < 0) {
		return ret;
	}

	ret = smbus_byte_write(config->smbus, addr, cmd);

	return pmbus_end(dev, ret);
}

static int pmbus_op_write_byte(const struct device *dev, uint16_t addr, uint8_t page, uint8_t cmd,
			       uint8_t val)
{
	const struct pmbus_config *config = dev->config;
	int ret = pmbus_begin(dev, addr, page);

	if (ret < 0) {
		return ret;
	}

	ret = smbus_byte_data_write(config->smbus, addr, cmd, val);

	return pmbus_end(dev, ret);
}

static int pmbus_op_write_word(const struct device *dev, uint16_t addr, uint8_t page, uint8_t cmd,
			       uint16_t val)
{
	const struct pmbus_config *config = dev->config;
	int ret = pmbus_begin(dev, addr, page);

	if (ret < 0) {
		return ret;
	}

	ret = smbus_word_data_write(config->smbus, addr, cmd, val);

	return pmbus_end(dev, ret);
}

static DEVICE_API(pmbus, pmbus_api) = {
	.read_byte = pmbus_op_read_byte,
	.read_word = pmbus_op_read_word,
	.send_byte = pmbus_op_send_byte,
	.write_byte = pmbus_op_write_byte,
	.write_word = pmbus_op_write_word,
};

static int pmbus_init(const struct device *dev)
{
	const struct pmbus_config *config = dev->config;
	struct pmbus_data *data = dev->data;

	if (!device_is_ready(config->smbus)) {
		return -ENODEV;
	}

	k_mutex_init(&data->lock);

	return 0;
}

#define PMBUS_DEFINE(n)                                                                            \
	static const struct pmbus_config pmbus_config_##n = {                                      \
		.smbus = DEVICE_DT_GET(DT_INST_PHANDLE(n, smbus)),                                 \
	};                                                                                         \
	static struct pmbus_data pmbus_data_##n;                                                   \
	DEVICE_DT_INST_DEFINE(n, pmbus_init, NULL, &pmbus_data_##n, &pmbus_config_##n,             \
			      POST_KERNEL, CONFIG_PMBUS_INIT_PRIORITY, &pmbus_api);

DT_INST_FOREACH_STATUS_OKAY(PMBUS_DEFINE)

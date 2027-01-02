/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT rockchip_rk806

#include <errno.h>
#include <zephyr/drivers/mfd/rk8xx.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(mfd_rk8xx, CONFIG_MFD_LOG_LEVEL);

#define RK806_CMD_READ  0x00U
#define RK806_CMD_WRITE BIT(7)
#define RK806_CHIP_NAME 0x5aU
#define RK806_CHIP_VER  0x5bU
#define RK806_CHIP_ID   0x806U

struct rk806_config {
	struct spi_dt_spec spi;
	struct spi_config read_config;
};

struct rk806_data {
#ifdef CONFIG_MULTITHREADING
	struct k_mutex lock;
#endif
	bool release_pending;
};

static void rk806_mutex_init(struct rk806_data *data)
{
#ifdef CONFIG_MULTITHREADING
	k_mutex_init(&data->lock);
#endif
}

static int rk806_mutex_lock(struct rk806_data *data)
{
#ifdef CONFIG_MULTITHREADING
	return k_mutex_lock(&data->lock, K_FOREVER);
#else
	return 0;
#endif
}

static void rk806_mutex_unlock(struct rk806_data *data)
{
#ifdef CONFIG_MULTITHREADING
	k_mutex_unlock(&data->lock);
#endif
}

static int rk806_release_read(const struct device *dev)
{
	const struct rk806_config *cfg = dev->config;
	struct rk806_data *data = dev->data;
	int ret;

	ret = spi_release(cfg->spi.bus, &cfg->read_config);
	data->release_pending = ret != 0;

	return ret;
}

/*
 * A failed release can leave the bus locked to read_config. Never start a
 * transfer with a different owner until the previous read has been released.
 */
static int rk806_lock(const struct device *dev)
{
	struct rk806_data *data = dev->data;
	int ret;

	if (k_is_in_isr()) {
		return -EWOULDBLOCK;
	}

	ret = rk806_mutex_lock(data);
	if (ret != 0) {
		return ret;
	}

	if (data->release_pending) {
		ret = rk806_release_read(dev);
		if (data->release_pending) {
			rk806_mutex_unlock(data);
			return ret;
		}
	}

	return 0;
}

int mfd_rk8xx_reg_read(const struct device *dev, uint8_t reg, uint8_t *value)
{
	const struct rk806_config *cfg = dev->config;
	struct rk806_data *data = dev->data;
	uint8_t cmd[] = {RK806_CMD_READ, reg, 0U};
	uint8_t rx;
	const struct spi_buf tx_buf = {.buf = cmd, .len = sizeof(cmd)};
	const struct spi_buf rx_buf = {.buf = &rx, .len = sizeof(rx)};
	const struct spi_buf_set tx_set = {.buffers = &tx_buf, .count = 1};
	const struct spi_buf_set rx_set = {.buffers = &rx_buf, .count = 1};
	int release_ret;
	int ret;

	if (value == NULL) {
		return -EINVAL;
	}

	ret = rk806_lock(dev);
	if (ret != 0) {
		return ret;
	}

	/*
	 * The PMIC drives the data line only after the three-byte command.
	 * Keep CS asserted and use the same lock owner for both phases.
	 */
	ret = spi_write(cfg->spi.bus, &cfg->read_config, &tx_set);
	if (ret != 0) {
		/*
		 * Some controllers release the lock on a failed initial
		 * transfer while others retain it. Attempt a best-effort
		 * release without marking ownership pending so an already
		 * unlocked bus does not wedge future accesses.
		 */
		release_ret = spi_release(cfg->spi.bus, &cfg->read_config);
		if (release_ret != 0) {
			LOG_DBG("SPI cleanup after failed command returned %d", release_ret);
		}
	} else {
		ret = spi_read(cfg->spi.bus, &cfg->read_config, &rx_set);
		release_ret = rk806_release_read(dev);
		if (data->release_pending) {
			LOG_ERR("Failed to release SPI bus: %d", release_ret);
		}
		if (ret == 0) {
			ret = release_ret;
		}
	}

	rk806_mutex_unlock(data);
	if (ret == 0) {
		*value = rx;
	}

	return ret;
}

int mfd_rk8xx_reg_write(const struct device *dev, uint8_t reg, uint8_t value)
{
	const struct rk806_config *cfg = dev->config;
	struct rk806_data *data = dev->data;
	uint8_t cmd[] = {RK806_CMD_WRITE, reg, 0U, value};
	const struct spi_buf buf = {.buf = cmd, .len = sizeof(cmd)};
	const struct spi_buf_set tx = {.buffers = &buf, .count = 1};
	int ret;

	ret = rk806_lock(dev);
	if (ret != 0) {
		return ret;
	}

	ret = spi_write_dt(&cfg->spi, &tx);
	rk806_mutex_unlock(data);

	return ret;
}

static int rk806_init(const struct device *dev)
{
	const struct rk806_config *cfg = dev->config;
	struct rk806_data *data = dev->data;
	uint8_t name;
	uint8_t version;
	int ret;

	if (!spi_is_ready_dt(&cfg->spi)) {
		LOG_ERR_DEVICE_NOT_READY(cfg->spi.bus);
		return -ENODEV;
	}

	rk806_mutex_init(data);
	ret = mfd_rk8xx_reg_read(dev, RK806_CHIP_NAME, &name);
	if (ret == 0) {
		ret = mfd_rk8xx_reg_read(dev, RK806_CHIP_VER, &version);
	}
	if (ret != 0) {
		/* A failed probe may never get another access to retry the release. */
		if (data->release_pending) {
			int err = rk806_release_read(dev);

			if (data->release_pending) {
				LOG_ERR("SPI release retry failed: %d", err);
			}
		}
		return ret;
	}

	/* The low nibble of CHIP_VER is the silicon revision. */
	if ((((uint16_t)name << 4) | (version >> 4)) != RK806_CHIP_ID) {
		LOG_ERR("Unexpected chip ID: %02x %02x", name, version);
		return -ENODEV;
	}

	return 0;
}

#define RK806_DEFINE(inst)                                                                         \
	BUILD_ASSERT(!DT_INST_PROP(inst, spi_hold_cs), "RK806 manages chip select internally");    \
	static const struct rk806_config rk806_cfg_##inst = {                                      \
		.spi = SPI_DT_SPEC_INST_GET(inst, SPI_WORD_SET(8)),                                \
		.read_config =                                                                     \
			SPI_CONFIG_DT_INST(inst, SPI_WORD_SET(8) | SPI_LOCK_ON | SPI_HOLD_ON_CS),  \
	};                                                                                         \
	static struct rk806_data rk806_data_##inst;                                                \
	DEVICE_DT_INST_DEFINE(inst, rk806_init, NULL, &rk806_data_##inst, &rk806_cfg_##inst,       \
			      POST_KERNEL, CONFIG_MFD_INIT_PRIORITY, NULL);

DT_INST_FOREACH_STATUS_OKAY(RK806_DEFINE)

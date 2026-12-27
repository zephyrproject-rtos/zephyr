/*
 * Copyright (c) 2026 Carlo Caione <ccaione@baylibre.com>
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/sys/byteorder.h>

#include "sx126x.h"

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(sx126x_hal_common, CONFIG_LORA_LOG_LEVEL);

#define SX126X_BUSY_DEFAULT_TIMEOUT 1000

/*
 * How long BUSY is polled without sleeping. Most commands take tens of microseconds, so a sleep
 * of a kernel tick or more would dominate. The longest transition that does not wait for a TCXO
 * or a calibration is the one from sleep with retention to standby, 340 us (RM0461, sub-GHz radio
 * operating mode transitions).
 */
#define SX126X_BUSY_SPIN_US 500U

/* NSS must be low for this long to wake the radio (RM0461 4.7.2) */
#define SX126X_WAKE_NSS_US 20U

/* NSS must stay high for this long after the command that starts the sleep (RM0461 4.7.2) */
#define SX126X_SLEEP_ENTRY_US 500U

static int spi_transfer(const struct spi_dt_spec *spi,
			const uint8_t *hdr, size_t hdr_len,
			uint8_t *data, size_t data_len, bool read)
{
	uint8_t rx_hdr[4];

	__ASSERT_NO_MSG(hdr_len <= sizeof(rx_hdr));

	struct spi_buf tx_bufs[] = {
		{ .buf = (uint8_t *)hdr, .len = hdr_len },
		{ .buf = read ? NULL : data, .len = data_len },
	};
	struct spi_buf rx_bufs[] = {
		{ .buf = rx_hdr, .len = hdr_len },
		{ .buf = data, .len = data_len },
	};
	int count = (data_len == 0) ? 1 : 2;
	struct spi_buf_set tx_set = { .buffers = tx_bufs, .count = count };
	struct spi_buf_set rx_set = { .buffers = rx_bufs, .count = count };

	return spi_transceive_dt(spi, &tx_set, read ? &rx_set : NULL);
}

int sx126x_hal_wait_busy(const struct device *dev, uint32_t timeout_ms)
{
	if (WAIT_FOR(!sx126x_hal_is_busy(dev), SX126X_BUSY_SPIN_US, NULL)) {
		return 0;
	}

	if (!WAIT_FOR(!sx126x_hal_is_busy(dev),
		      timeout_ms * 1000,
		      k_msleep(1))) {
		LOG_WRN("Busy timeout after %u ms", timeout_ms);
		return -ETIMEDOUT;
	}

	return 0;
}

void sx126x_hal_set_antenna_enable(const struct device *dev, bool enable)
{
	const struct sx126x_hal_config *config = dev->config;

	if (config->antenna_enable.port != NULL) {
		gpio_pin_set_dt(&config->antenna_enable, enable);
	}
}

void sx126x_hal_set_rf_switch(const struct device *dev, bool enable, bool tx)
{
	const struct sx126x_hal_config *config = dev->config;

	if (config->tx_enable.port != NULL) {
		gpio_pin_set_dt(&config->tx_enable, enable && tx);
	}

	if (config->rx_enable.port != NULL) {
		gpio_pin_set_dt(&config->rx_enable, enable && !tx);
	}
}

int sx126x_hal_configure_gpio(const struct gpio_dt_spec *gpio,
			      gpio_flags_t flags, const char *name)
{
	int ret;

	if (gpio->port == NULL) {
		return 0;
	}

	if (!gpio_is_ready_dt(gpio)) {
		LOG_ERR("%s GPIO not ready", name);
		return -ENODEV;
	}

	ret = gpio_pin_configure_dt(gpio, flags);
	if (ret < 0) {
		LOG_ERR("Failed to configure %s: %d", name, ret);
		return ret;
	}

	return 0;
}

int sx126x_hal_wakeup(const struct device *dev)
{
	const struct sx126x_hal_config *config = dev->config;
	struct sx126x_data *data = dev->data;
	uint8_t opcode = SX126X_CMD_GET_STATUS;
	/* Bytes that keep NSS low for long enough at the fastest clock the bus may use */
	size_t len = DIV_ROUND_UP((config->spi.config.frequency / 1000U) * SX126X_WAKE_NSS_US,
				  1000U * BITS_PER_BYTE);
	struct spi_buf tx_bufs[] = {
		{ .buf = &opcode, .len = sizeof(opcode) },
		{ .buf = NULL, .len = MAX(len, 2U) - sizeof(opcode) },
	};
	struct spi_buf_set tx_set = {
		.buffers = tx_bufs,
		.count = ARRAY_SIZE(tx_bufs),
	};
	int ret;

	/* The radio may still be on its way to sleep mode */
	if (!sys_timepoint_expired(data->hal.asleep)) {
		k_busy_wait(SX126X_SLEEP_ENTRY_US);
	}

	/*
	 * Send a write-only GET_STATUS command. The NSS falling edge wakes
	 * the chip from sleep. Use spi_write_dt() (TX-only) rather than
	 * spi_transceive_dt() because the chip's SDO line is undefined
	 * during sleep mode. The bytes that follow the opcode only make the
	 * transfer last.
	 */
	ret = spi_write_dt(&config->spi, &tx_set);
	if (ret < 0) {
		LOG_ERR("Wakeup SPI failed: %d", ret);
		return ret;
	}

	return sx126x_hal_wait_busy(dev, SX126X_BUSY_DEFAULT_TIMEOUT);
}

int sx126x_hal_write_cmd_busy(const struct device *dev, uint8_t opcode,
			      const uint8_t *data, size_t len, uint32_t busy_ms)
{
	const struct sx126x_hal_config *config = dev->config;
	struct sx126x_data *drv_data = dev->data;
	uint8_t hdr[1] = { opcode };
	int ret;

	ret = sx126x_hal_wait_busy(dev, SX126X_BUSY_DEFAULT_TIMEOUT);
	if (ret < 0) {
		return ret;
	}

	ret = spi_transfer(&config->spi, hdr, sizeof(hdr), (uint8_t *)data, len, false);
	if (ret < 0) {
		LOG_ERR("SPI write failed: %d", ret);
	}

	if (opcode == SX126X_CMD_SET_SLEEP) {
		/*
		 * The chip needs time to fully enter sleep mode before the
		 * next NSS falling edge can wake it up reliably: a wake-up
		 * that comes too early waits. The chip may have got the
		 * command even if the transfer is reported to fail. A part of
		 * the present tick has passed, hence one more.
		 */
		drv_data->hal.asleep = sys_timepoint_calc(
			K_TICKS(k_us_to_ticks_ceil32(SX126X_SLEEP_ENTRY_US) + 1U));
	} else if (ret == 0) {
		if (busy_ms > 0U) {
			k_msleep(busy_ms);
		}

		ret = sx126x_hal_wait_busy(dev, SX126X_BUSY_DEFAULT_TIMEOUT);
	}

	return ret;
}

int sx126x_hal_write_cmd(const struct device *dev, uint8_t opcode,
			 const uint8_t *data, size_t len)
{
	return sx126x_hal_write_cmd_busy(dev, opcode, data, len, 0U);
}

int sx126x_hal_read_cmd(const struct device *dev, uint8_t opcode,
			uint8_t *data, size_t len)
{
	const struct sx126x_hal_config *config = dev->config;
	uint8_t hdr[2] = { opcode, 0x00 };
	int ret;

	ret = sx126x_hal_wait_busy(dev, SX126X_BUSY_DEFAULT_TIMEOUT);
	if (ret < 0) {
		return ret;
	}

	ret = spi_transfer(&config->spi, hdr, sizeof(hdr), data, len, true);
	if (ret < 0) {
		LOG_ERR("SPI transceive failed: %d", ret);
		return ret;
	}

	return 0;
}

int sx126x_hal_write_regs(const struct device *dev, uint16_t address,
			  const uint8_t *data, size_t len)
{
	const struct sx126x_hal_config *config = dev->config;
	uint8_t hdr[3];
	int ret;

	ret = sx126x_hal_wait_busy(dev, SX126X_BUSY_DEFAULT_TIMEOUT);
	if (ret < 0) {
		return ret;
	}

	hdr[0] = SX126X_CMD_WRITE_REGISTER;
	sys_put_be16(address, &hdr[1]);

	ret = spi_transfer(&config->spi, hdr, sizeof(hdr), (uint8_t *)data, len, false);
	if (ret < 0) {
		LOG_ERR("SPI write regs failed: %d", ret);
		return ret;
	}

	return sx126x_hal_wait_busy(dev, SX126X_BUSY_DEFAULT_TIMEOUT);
}

int sx126x_hal_read_regs(const struct device *dev, uint16_t address,
			 uint8_t *data, size_t len)
{
	const struct sx126x_hal_config *config = dev->config;
	uint8_t hdr[4];
	int ret;

	ret = sx126x_hal_wait_busy(dev, SX126X_BUSY_DEFAULT_TIMEOUT);
	if (ret < 0) {
		return ret;
	}

	hdr[0] = SX126X_CMD_READ_REGISTER;
	sys_put_be16(address, &hdr[1]);
	hdr[3] = 0x00;

	ret = spi_transfer(&config->spi, hdr, sizeof(hdr), data, len, true);
	if (ret < 0) {
		LOG_ERR("SPI read regs failed: %d", ret);
		return ret;
	}

	return 0;
}

int sx126x_hal_write_buffer(const struct device *dev, uint8_t offset,
			    const uint8_t *data, size_t len)
{
	const struct sx126x_hal_config *config = dev->config;
	uint8_t hdr[2] = { SX126X_CMD_WRITE_BUFFER, offset };
	int ret;

	ret = sx126x_hal_wait_busy(dev, SX126X_BUSY_DEFAULT_TIMEOUT);
	if (ret < 0) {
		return ret;
	}

	ret = spi_transfer(&config->spi, hdr, sizeof(hdr), (uint8_t *)data, len, false);
	if (ret < 0) {
		LOG_ERR("SPI write buffer failed: %d", ret);
		return ret;
	}

	return sx126x_hal_wait_busy(dev, SX126X_BUSY_DEFAULT_TIMEOUT);
}

int sx126x_hal_read_buffer(const struct device *dev, uint8_t offset,
			   uint8_t *data, size_t len)
{
	const struct sx126x_hal_config *config = dev->config;
	uint8_t hdr[3] = { SX126X_CMD_READ_BUFFER, offset, 0x00 };
	int ret;

	ret = sx126x_hal_wait_busy(dev, SX126X_BUSY_DEFAULT_TIMEOUT);
	if (ret < 0) {
		return ret;
	}

	ret = spi_transfer(&config->spi, hdr, sizeof(hdr), data, len, true);
	if (ret < 0) {
		LOG_ERR("SPI read buffer failed: %d", ret);
		return ret;
	}

	return 0;
}

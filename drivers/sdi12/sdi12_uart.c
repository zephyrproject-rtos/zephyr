/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 RAKwireless Technology Limited
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief SDI-12 transport over a Zephyr UART
 *
 * All references to the spec refer to SDI-12 Specification version 1.4,
 * dated 2023-02-20.
 */

#define DT_DRV_COMPAT zephyr_sdi12_uart

#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/sdi12.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(sdi12_uart, CONFIG_SDI12_DRIVERS_LOG_LEVEL);

/** Bit rate of the SDI-12 bus (section 4.1). */
#define SDI12_UART_BAUD 1200U

/** Bits one character occupies, counting the start and stop bits. */
#define SDI12_UART_FRAME_BITS 10U

/* A zero byte holds the line spacing for every bit of its frame but the stop
 * bit, in both of the byte frame formats: the even parity of an all zero
 * character is itself zero.
 */
#define SDI12_UART_BREAK_BITS (SDI12_UART_FRAME_BITS - 1U)

/** Time a zero byte holds the line spacing for at @p baud. */
#define SDI12_UART_BREAK_US(baud) (SDI12_UART_BREAK_BITS * USEC_PER_SEC / (baud))

struct sdi12_uart_config {
	const struct device *uart;
	struct gpio_dt_spec dir;
	uint32_t break_baud;
};

struct sdi12_uart_data {
	struct k_sem tx_done;
	struct k_sem rx_done;
	struct k_sem break_done;
	struct k_timer gap_timer;
	const uint8_t *tx_buf;
	size_t tx_len;
	size_t tx_ctr;
	uint8_t *rx_buf;
	size_t rx_len;
	size_t rx_ctr;
	int rx_err;
	enum sdi12_format format;
	bool rx_active;
};

static void sdi12_uart_gap_expired(struct k_timer *timer)
{
	struct sdi12_uart_data *data = CONTAINER_OF(timer, struct sdi12_uart_data, gap_timer);

	k_sem_give(&data->rx_done);
}

static void sdi12_uart_rx_isr(const struct device *uart, struct sdi12_uart_data *data)
{
	while (uart_irq_rx_ready(uart) == 1) {
		uint8_t c;
		int err;

		if (uart_fifo_read(uart, &c, 1) != 1) {
			break;
		}

		err = uart_err_check(uart);

		/* Controllers that do not report a break condition deliver the
		 * spacing as a framed null character instead. A command never
		 * carries one, so it is unambiguous outside of a read.
		 */
		if ((err > 0 && (err & UART_BREAK) != 0) || (c == 0U && !data->rx_active)) {
			k_sem_give(&data->break_done);
		}

		if (!data->rx_active) {
			continue;
		}

		if (err > 0) {
			data->rx_err = -EIO;
		}

		if (data->rx_ctr < data->rx_len) {
			data->rx_buf[data->rx_ctr] = c;
			data->rx_ctr++;
		}

		if (data->rx_ctr == data->rx_len) {
			k_timer_stop(&data->gap_timer);
			k_sem_give(&data->rx_done);
		} else {
			k_timer_start(&data->gap_timer, K_USEC(SDI12_CHAR_PERIOD_MAX_US),
				      K_NO_WAIT);
		}
	}
}

static void sdi12_uart_tx_isr(const struct device *uart, struct sdi12_uart_data *data)
{
	if (uart_irq_tx_ready(uart) != 1) {
		return;
	}

	if (data->tx_ctr < data->tx_len) {
		int sent = uart_fifo_fill(uart, &data->tx_buf[data->tx_ctr],
					  (int)(data->tx_len - data->tx_ctr));

		if (sent > 0) {
			data->tx_ctr += (size_t)sent;
		}
	}

	if (data->tx_ctr == data->tx_len && uart_irq_tx_complete(uart) == 1) {
		uart_irq_tx_disable(uart);
		k_sem_give(&data->tx_done);
	}
}

static void sdi12_uart_isr(const struct device *uart, void *user_data)
{
	const struct device *dev = user_data;
	struct sdi12_uart_data *data = dev->data;

	uart_irq_update(uart);
	sdi12_uart_rx_isr(uart, data);
	sdi12_uart_tx_isr(uart, data);
}

static int sdi12_uart_dir_set(const struct device *dev, bool transmit)
{
	const struct sdi12_uart_config *config = dev->config;

	if (config->dir.port == NULL) {
		return 0;
	}

	return gpio_pin_set_dt(&config->dir, transmit ? 1 : 0);
}

/* The receiver follows the line the transmitter drives, so every transmission
 * is echoed back into the FIFO. The break is echoed as a framing error and a
 * break condition, both of which stay latched until they are read, so the
 * error state is discarded along with the characters.
 */
static void sdi12_uart_rx_flush(const struct device *dev)
{
	const struct sdi12_uart_config *config = dev->config;
	uint8_t c;

	while (uart_fifo_read(config->uart, &c, 1) == 1) {
	}

	(void)uart_err_check(config->uart);
}

static int sdi12_uart_apply(const struct device *dev, uint32_t baudrate, enum sdi12_format format)
{
	const struct sdi12_uart_config *config = dev->config;
	bool seven_bit = (format == SDI12_FORMAT_7E1);
	struct uart_config cfg = {
		.baudrate = baudrate,
		.parity = seven_bit ? UART_CFG_PARITY_EVEN : UART_CFG_PARITY_NONE,
		.stop_bits = UART_CFG_STOP_BITS_1,
		.data_bits = seven_bit ? UART_CFG_DATA_BITS_7 : UART_CFG_DATA_BITS_8,
		.flow_ctrl = UART_CFG_FLOW_CTRL_NONE,
	};

	return uart_configure(config->uart, &cfg);
}

/**
 * @brief Transmit a buffer and wait for the last stop bit to leave the shifter.
 *
 * @param baudrate Bit rate the UART is configured for, which the break is sent
 *                 at a lower value of than the rest of the bus traffic.
 */
static int sdi12_uart_tx(const struct device *dev, const uint8_t *buf, size_t len,
			 uint32_t baudrate)
{
	const struct sdi12_uart_config *config = dev->config;
	struct sdi12_uart_data *data = dev->data;
	uint32_t bits = 2U * (uint32_t)len * SDI12_UART_FRAME_BITS;
	uint32_t budget_us;

	data->tx_buf = buf;
	data->tx_len = len;
	data->tx_ctr = 0U;

	budget_us = DIV_ROUND_UP(bits * USEC_PER_SEC, baudrate);

	k_sem_reset(&data->tx_done);
	uart_irq_tx_enable(config->uart);

	if (k_sem_take(&data->tx_done, K_USEC(budget_us)) != 0) {
		uart_irq_tx_disable(config->uart);
		LOG_ERR("transmission of %zu characters did not complete", len);
		return -EIO;
	}

	return 0;
}

static int sdi12_uart_send_break(const struct device *dev, uint32_t break_us, uint32_t marking_us)
{
	const struct sdi12_uart_config *config = dev->config;
	struct sdi12_uart_data *data = dev->data;
	const uint8_t zero = 0U;
	uint32_t spacing_us;
	int err;

	if (break_us < SDI12_BREAK_MIN_US || marking_us < SDI12_MARKING_MIN_US) {
		return -EINVAL;
	}

	spacing_us = SDI12_UART_BREAK_US(config->break_baud);
	if (spacing_us < break_us) {
		LOG_ERR("break-baud %u gives %u us, %u us requested", config->break_baud,
			spacing_us, break_us);
		return -ENOTSUP;
	}

	err = sdi12_uart_dir_set(dev, true);
	if (err != 0) {
		return err;
	}

	err = sdi12_uart_apply(dev, config->break_baud, data->format);
	if (err == 0) {
		err = sdi12_uart_tx(dev, &zero, sizeof(zero), config->break_baud);
	}

	/* Restore the bus bit rate even when the break failed, so that the
	 * line is left in a state the next transaction can use.
	 */
	if (sdi12_uart_apply(dev, SDI12_UART_BAUD, data->format) != 0 && err == 0) {
		err = -EIO;
	}

	if (err == 0) {
		k_sleep(K_USEC(marking_us));
	}

	(void)sdi12_uart_dir_set(dev, false);
	sdi12_uart_rx_flush(dev);

	return err;
}

static int sdi12_uart_write(const struct device *dev, const uint8_t *buf, size_t len)
{
	int err;

	if (len == 0U) {
		return -EINVAL;
	}

	err = sdi12_uart_dir_set(dev, true);
	if (err != 0) {
		return err;
	}

	err = sdi12_uart_tx(dev, buf, len, SDI12_UART_BAUD);

	(void)sdi12_uart_dir_set(dev, false);
	sdi12_uart_rx_flush(dev);

	return err;
}

static int sdi12_uart_read(const struct device *dev, uint8_t *buf, size_t len, k_timeout_t timeout)
{
	const struct sdi12_uart_config *config = dev->config;
	struct sdi12_uart_data *data = dev->data;

	if (len == 0U) {
		return -EINVAL;
	}

	data->rx_buf = buf;
	data->rx_len = len;
	data->rx_ctr = 0U;
	data->rx_err = 0;
	data->rx_active = true;

	k_sem_reset(&data->rx_done);
	uart_irq_rx_enable(config->uart);

	(void)k_sem_take(&data->rx_done, timeout);

	uart_irq_rx_disable(config->uart);
	k_timer_stop(&data->gap_timer);
	data->rx_active = false;

	if (data->rx_err != 0) {
		return data->rx_err;
	}

	return (int)data->rx_ctr;
}

static int sdi12_uart_wait_break(const struct device *dev, k_timeout_t timeout)
{
	const struct sdi12_uart_config *config = dev->config;
	struct sdi12_uart_data *data = dev->data;
	int err;

	k_sem_reset(&data->break_done);
	uart_irq_rx_enable(config->uart);

	err = k_sem_take(&data->break_done, timeout);

	uart_irq_rx_disable(config->uart);
	sdi12_uart_rx_flush(dev);

	return (err == 0) ? 0 : -EAGAIN;
}

static int sdi12_uart_set_format(const struct device *dev, enum sdi12_format format)
{
	struct sdi12_uart_data *data = dev->data;
	int err;

	err = sdi12_uart_apply(dev, SDI12_UART_BAUD, format);
	if (err != 0) {
		return err;
	}

	data->format = format;

	return 0;
}

static DEVICE_API(sdi12, sdi12_uart_driver_api) = {
	.send_break = sdi12_uart_send_break,
	.write = sdi12_uart_write,
	.read = sdi12_uart_read,
	.wait_break = sdi12_uart_wait_break,
	.set_format = sdi12_uart_set_format,
};

static int sdi12_uart_init(const struct device *dev)
{
	const struct sdi12_uart_config *config = dev->config;
	struct sdi12_uart_data *data = dev->data;
	int err;

	if (!device_is_ready(config->uart)) {
		LOG_ERR_DEVICE_NOT_READY(config->uart);
		return -ENODEV;
	}

	if (config->dir.port != NULL) {
		if (!gpio_is_ready_dt(&config->dir)) {
			LOG_ERR_DEVICE_NOT_READY(config->dir.port);
			return -ENODEV;
		}

		err = gpio_pin_configure_dt(&config->dir, GPIO_OUTPUT_INACTIVE);
		if (err != 0) {
			return err;
		}
	}

	k_sem_init(&data->tx_done, 0, 1);
	k_sem_init(&data->rx_done, 0, 1);
	k_sem_init(&data->break_done, 0, 1);
	k_timer_init(&data->gap_timer, sdi12_uart_gap_expired, NULL);

	data->format = SDI12_FORMAT_7E1;

	uart_irq_rx_disable(config->uart);
	uart_irq_tx_disable(config->uart);

	err = uart_irq_callback_user_data_set(config->uart, sdi12_uart_isr, (void *)dev);
	if (err != 0) {
		return err;
	}

	return sdi12_uart_apply(dev, SDI12_UART_BAUD, SDI12_FORMAT_7E1);
}

#define SDI12_UART_DEFINE(inst)                                                                    \
	BUILD_ASSERT(SDI12_UART_BREAK_US(DT_INST_PROP(inst, break_baud)) >= SDI12_BREAK_MIN_US,    \
		     "break-baud is too high to reach a 12 ms break");                             \
                                                                                                   \
	static struct sdi12_uart_data sdi12_uart_data_##inst;                                      \
                                                                                                   \
	static const struct sdi12_uart_config sdi12_uart_config_##inst = {                         \
		.uart = DEVICE_DT_GET(DT_INST_BUS(inst)),                                          \
		.dir = GPIO_DT_SPEC_INST_GET_OR(inst, dir_gpios, {0}),                             \
		.break_baud = DT_INST_PROP(inst, break_baud),                                      \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(inst, &sdi12_uart_init, NULL, &sdi12_uart_data_##inst,               \
			      &sdi12_uart_config_##inst, POST_KERNEL, CONFIG_SDI12_INIT_PRIORITY,  \
			      &sdi12_uart_driver_api);

DT_INST_FOREACH_STATUS_OKAY(SDI12_UART_DEFINE)

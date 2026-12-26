/*
 * Copyright (c) 2026 Process Mission
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief UART driver for Amlogic Meson UART controllers.
 *
 * The register layout and bit positions below follow the publicly documented
 * Amlogic Meson UART programming interface and the devicetree binding used by
 * mainline Linux and U-Boot.
 *
 * Supports polled and interrupt-driven operation.
 */

#define DT_DRV_COMPAT amlogic_meson_g12a_uart

#include <errno.h>
#include <stdbool.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#ifdef CONFIG_CLOCK_CONTROL
#include <zephyr/drivers/clock_control.h>
#endif
#ifdef CONFIG_PINCTRL
#include <zephyr/drivers/pinctrl.h>
#endif
#include <zephyr/drivers/uart.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>
#include <zephyr/toolchain.h>

LOG_MODULE_REGISTER(uart_meson, CONFIG_UART_LOG_LEVEL);

/* Register offsets */
#define UART_MESON_WFIFO   0x00U
#define UART_MESON_RFIFO   0x04U
#define UART_MESON_CONTROL 0x08U
#define UART_MESON_STATUS  0x0cU
#define UART_MESON_MISC    0x10U
#define UART_MESON_REG5    0x14U

/* CONTROL register bits */
#define UART_MESON_CONTROL_TX_EN          BIT(12)
#define UART_MESON_CONTROL_RX_EN          BIT(13)
#define UART_MESON_CONTROL_TWO_WIRE_EN    BIT(15)
#define UART_MESON_CONTROL_STOP_BITS_MASK (0x03U << 16)
#define UART_MESON_CONTROL_STOP_BITS_1    (0x00U << 16)
#define UART_MESON_CONTROL_STOP_BITS_2    (0x01U << 16)
#define UART_MESON_CONTROL_PARITY_TYPE    BIT(18) /* 0: even, 1: odd */
#define UART_MESON_CONTROL_PARITY_EN      BIT(19)
#define UART_MESON_CONTROL_DATA_BITS_MASK (0x03U << 20)
#define UART_MESON_CONTROL_DATA_BITS_8    (0x00U << 20)
#define UART_MESON_CONTROL_DATA_BITS_7    (0x01U << 20)
#define UART_MESON_CONTROL_DATA_BITS_6    (0x02U << 20)
#define UART_MESON_CONTROL_DATA_BITS_5    (0x03U << 20)
#define UART_MESON_CONTROL_TX_RST         BIT(22)
#define UART_MESON_CONTROL_RX_RST         BIT(23)
#define UART_MESON_CONTROL_CLEAR_ERR      BIT(24)
#define UART_MESON_CONTROL_RX_IRQ_EN      BIT(27)
#define UART_MESON_CONTROL_TX_IRQ_EN      BIT(28)
/* Preserve both interrupt enables when reconfiguring the port. */
#define UART_MESON_CONTROL_IRQ_MASK (UART_MESON_CONTROL_RX_IRQ_EN | UART_MESON_CONTROL_TX_IRQ_EN)

/* STATUS register bits */
#define UART_MESON_STATUS_TX_COUNT_MASK GENMASK(14, 8)
#define UART_MESON_STATUS_PARITY_ERR    BIT(16)
#define UART_MESON_STATUS_FRAME_ERR     BIT(17)
#define UART_MESON_STATUS_TX_FIFO_WERR  BIT(18) /* TX FIFO write error, not RX overrun */
#define UART_MESON_STATUS_RX_EMPTY      BIT(20)
#define UART_MESON_STATUS_TX_FULL       BIT(21)
#define UART_MESON_STATUS_TX_EMPTY      BIT(22)
#define UART_MESON_STATUS_RX_OVERFLOW   BIT(24) /* RECV_FIFO_OVERFLOW */
#define UART_MESON_STATUS_XMIT_BUSY     BIT(25)
#define UART_MESON_STATUS_ERR_MASK                                                                 \
	(UART_MESON_STATUS_PARITY_ERR | UART_MESON_STATUS_FRAME_ERR |                              \
	 UART_MESON_STATUS_TX_FIFO_WERR | UART_MESON_STATUS_RX_OVERFLOW)

/* MISC register: interrupt when RX has data or TX FIFO drains. */
#define UART_MESON_MISC_RX_THRESHOLD 1U
#define UART_MESON_TX_THRESHOLD      1U
#define UART_MESON_MISC_TX_THRESHOLD (UART_MESON_TX_THRESHOLD << 8)

/* REG5 register bits */
#define UART_MESON_REG5_BAUD_MASK      GENMASK(22, 0)
#define UART_MESON_REG5_BAUD_USE       BIT(23)
#define UART_MESON_REG5_BAUD_XTAL      BIT(24)
#define UART_MESON_REG5_BAUD_XTAL_DIV2 BIT(27)

#define UART_MESON_XTAL_FREQ_HZ 24000000U

/*
 * A 10-bit 8N1 frame tolerates about 5% total clock error; keep the driver
 * budget to 2% so that both ends retain sampling margin.
 */
#define UART_MESON_BAUD_TOLERANCE_PCT 2U

/* A full 64-byte FIFO plus the shift register, with up to 12 bits per frame. */
#define UART_MESON_MAX_FRAME_BITS  12U
#define UART_MESON_TX_DRAIN_BITS   ((64U + 1U) * UART_MESON_MAX_FRAME_BITS)
#define UART_MESON_TX_IDLE_MIN_US  (100U * USEC_PER_MSEC)
#define UART_MESON_TX_IDLE_POLL_US 10U

struct uart_meson_config {
	DEVICE_MMIO_ROM;
	uint32_t clock_frequency;
	bool xtal_div3;
	bool has_rtscts;
#ifdef CONFIG_PINCTRL
	const struct pinctrl_dev_config *pincfg;
#endif
#ifdef CONFIG_CLOCK_CONTROL
	const struct device *pclk;
	clock_control_subsys_t pclk_id;
#endif
#ifdef CONFIG_UART_MESON_INTERRUPT_DRIVEN
	void (*irq_config)(const struct device *dev);
	unsigned int irq;
#endif
};

struct uart_meson_data {
	DEVICE_MMIO_RAM;
	struct uart_config uart_cfg;
	struct k_spinlock lock;
	atomic_t tx_count;
#ifdef CONFIG_UART_MESON_INTERRUPT_DRIVEN
	struct k_timer tx_timer;
	const struct device *dev;
	uart_irq_callback_user_data_t callback;
	void *callback_data;
	uint32_t rx_count;
	bool tx_irq_requested;
	bool tx_irq_pending;
	bool tx_irq_updated;
	bool tx_fifo_was_empty;
	bool tx_timer_active;
#endif
};

static inline uint32_t uart_meson_read(const struct device *dev, uint32_t reg)
{
	return sys_read32(DEVICE_MMIO_GET(dev) + reg);
}

static inline void uart_meson_write(const struct device *dev, uint32_t reg, uint32_t val)
{
	sys_write32(val, DEVICE_MMIO_GET(dev) + reg);
}

/*
 * The FIFO can be empty while the shift register is still sending a frame.
 */
static inline bool uart_meson_tx_idle(uint32_t status)
{
	return (status & (UART_MESON_STATUS_TX_EMPTY | UART_MESON_STATUS_XMIT_BUSY)) ==
	       UART_MESON_STATUS_TX_EMPTY;
}

static void uart_meson_wait_tx_complete(const struct device *dev, uint32_t target)
{
	struct uart_meson_data *data = dev->data;

	while (true) {
		/* Read the count first so a racing write can only delay completion. */
		uint32_t later = (uint32_t)atomic_get(&data->tx_count) - target;
		uint32_t status = uart_meson_read(dev, UART_MESON_STATUS);
		uint32_t pending = FIELD_GET(UART_MESON_STATUS_TX_COUNT_MASK, status);

		/* Once only later bytes remain in the FIFO and shifter, ours is sent. */
		if ((status & UART_MESON_STATUS_XMIT_BUSY) != 0U) {
			pending++;
		}
		if (uart_meson_tx_idle(status) || ((later != 0U) && (pending <= later))) {
			return;
		}
	}
}

#ifdef CONFIG_UART_MESON_INTERRUPT_DRIVEN
static bool uart_meson_tx_irq_enabled(const struct device *dev)
{
	return (uart_meson_read(dev, UART_MESON_CONTROL) & UART_MESON_CONTROL_TX_IRQ_EN) != 0U;
}

static bool uart_meson_tx_near_empty(uint32_t status)
{
	return ((status & UART_MESON_STATUS_TX_FULL) == 0U) &&
	       (FIELD_GET(UART_MESON_STATUS_TX_COUNT_MASK, status) <= UART_MESON_TX_THRESHOLD);
}

/* Report the transition to empty only once across shared TX and RX interrupts. */
static bool uart_meson_tx_fifo_empty(struct uart_meson_data *data, uint32_t status)
{
	bool was_empty = data->tx_fifo_was_empty;

	/* The hardware TX interrupt threshold is a FIFO count below one. */
	data->tx_fifo_was_empty = (status & UART_MESON_STATUS_TX_EMPTY) != 0U;
	return data->tx_fifo_was_empty && !was_empty;
}

static void uart_meson_request_tx_irq(const struct device *dev)
{
	const struct uart_meson_config *config = dev->config;
	struct uart_meson_data *data = dev->data;

	data->tx_irq_requested = true;
	k_irq_set_pending(config->irq);
}

static void uart_meson_tx_timer_start(struct uart_meson_data *data, uint32_t min_delay_us)
{
	if (!data->tx_timer_active) {
		uint32_t frame_us = DIV_ROUND_UP(UART_MESON_MAX_FRAME_BITS * USEC_PER_SEC,
						 data->uart_cfg.baudrate);

		data->tx_timer_active = true;
		k_timer_start(&data->tx_timer, K_USEC(MAX(frame_us, min_delay_us)), K_NO_WAIT);
	}
}

static void uart_meson_tx_timer_stop(struct uart_meson_data *data)
{
	if (data->tx_timer_active) {
		data->tx_timer_active = false;
		k_timer_stop(&data->tx_timer);
	}
}
#endif /* CONFIG_UART_MESON_INTERRUPT_DRIVEN */

static uint32_t uart_meson_tx_written(const struct device *dev, uint32_t count)
{
	struct uart_meson_data *data = dev->data;
	uint32_t total = (uint32_t)atomic_add(&data->tx_count, count) + count;

#ifdef CONFIG_UART_MESON_INTERRUPT_DRIVEN
	/* This write has serviced any queued TX request. */
	data->tx_irq_requested = false;
	if (uart_meson_tx_irq_enabled(dev)) {
		uint32_t status = uart_meson_read(dev, UART_MESON_STATUS);

		if ((status & UART_MESON_STATUS_TX_EMPTY) == 0U) {
			data->tx_fifo_was_empty = false;
		}
		if (uart_meson_tx_near_empty(status)) {
			/* A short write may finish without another FIFO threshold edge. */
			uart_meson_tx_timer_start(data, 0U);
		} else {
			uart_meson_tx_timer_stop(data);
		}
	}
#endif

	return total;
}

static void uart_meson_clear_errors(const struct device *dev)
{
	uint32_t control = uart_meson_read(dev, UART_MESON_CONTROL);

	/* CLEAR_ERR is not self-clearing; pulse it and leave it deasserted. */
	uart_meson_write(dev, UART_MESON_CONTROL, control | UART_MESON_CONTROL_CLEAR_ERR);
	uart_meson_write(dev, UART_MESON_CONTROL, control & ~UART_MESON_CONTROL_CLEAR_ERR);
}

static int uart_meson_calc_baud(const struct device *dev, uint32_t baudrate, uint32_t *reg5)
{
	const struct uart_meson_config *config = dev->config;
	uint32_t clk_hz = config->clock_frequency;
	uint32_t src_div;
	uint32_t divisor;
	uint32_t val = UART_MESON_REG5_BAUD_USE;

	if ((baudrate == 0U) || (clk_hz == 0U)) {
		return -EINVAL;
	}

	if (clk_hz == UART_MESON_XTAL_FREQ_HZ) {
		if (config->xtal_div3) {
			/* GX (GXL/GXM) divides the 24 MHz crystal by 3. */
			src_div = clk_hz / 3U;
			val |= UART_MESON_REG5_BAUD_XTAL;
		} else {
			src_div = clk_hz / 2U;
			val |= UART_MESON_REG5_BAUD_XTAL_DIV2 | UART_MESON_REG5_BAUD_XTAL;
		}
	} else {
		/* Non-standard clock: divide the peripheral clock by 4. */
		src_div = clk_hz / 4U;
	}

	if (baudrate > src_div) {
		return -EINVAL;
	}

	divisor = DIV_ROUND_CLOSEST(src_div, baudrate);

	{
		uint64_t src_div_u64 = (uint64_t)src_div;
		uint64_t target = (uint64_t)baudrate * (uint64_t)divisor;
		uint64_t diff =
			(src_div_u64 > target) ? (src_div_u64 - target) : (target - src_div_u64);

		if ((diff * 100ULL) > (target * (uint64_t)UART_MESON_BAUD_TOLERANCE_PCT)) {
			return -EINVAL;
		}
	}

	divisor -= 1U;
	if (divisor > UART_MESON_REG5_BAUD_MASK) {
		return -EINVAL;
	}

	*reg5 = val | divisor;

	return 0;
}

static int uart_meson_poll_in(const struct device *dev, unsigned char *p_char)
{
	struct uart_meson_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	if ((uart_meson_read(dev, UART_MESON_STATUS) & UART_MESON_STATUS_RX_EMPTY) != 0U) {
		k_spin_unlock(&data->lock, key);
		return -1;
	}

	*p_char = (unsigned char)(uart_meson_read(dev, UART_MESON_RFIFO) & 0xffU);
#ifdef CONFIG_UART_MESON_INTERRUPT_DRIVEN
	data->rx_count++;
	data->tx_irq_updated = false;
#endif
	k_spin_unlock(&data->lock, key);

	return 0;
}

static void uart_meson_poll_out(const struct device *dev, unsigned char out_char)
{
	struct uart_meson_data *data = dev->data;
	uint32_t target;

	while (true) {
		k_spinlock_key_t key = k_spin_lock(&data->lock);

		if ((uart_meson_read(dev, UART_MESON_STATUS) & UART_MESON_STATUS_TX_FULL) == 0U) {
			uart_meson_write(dev, UART_MESON_WFIFO, out_char);
			target = uart_meson_tx_written(dev, 1U);
			k_spin_unlock(&data->lock, key);
			break;
		}
		k_spin_unlock(&data->lock, key);

		/* Wait outside the lock, then recheck under the lock. */
		while ((uart_meson_read(dev, UART_MESON_STATUS) & UART_MESON_STATUS_TX_FULL) !=
		       0U) {
		}
	}

	uart_meson_wait_tx_complete(dev, target);
}

static int uart_meson_err_check(const struct device *dev)
{
	struct uart_meson_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	uint32_t status = uart_meson_read(dev, UART_MESON_STATUS);
	int errors = 0;

	if ((status & UART_MESON_STATUS_ERR_MASK) != 0U) {
		uart_meson_clear_errors(dev);
	}

	if ((status & UART_MESON_STATUS_PARITY_ERR) != 0U) {
		errors |= UART_ERROR_PARITY;
	}

	if ((status & UART_MESON_STATUS_FRAME_ERR) != 0U) {
		errors |= UART_ERROR_FRAMING;
	}

	if ((status & UART_MESON_STATUS_RX_OVERFLOW) != 0U) {
		errors |= UART_ERROR_OVERRUN;
	}

	/*
	 * UART_MESON_STATUS_TX_FIFO_WERR reports a write to a full TX FIFO,
	 * not an RX overrun. It is cleared above but has no matching RX stop
	 * reason in the UART API, so it is not reported as UART_ERROR_OVERRUN.
	 */

	k_spin_unlock(&data->lock, key);

	return errors;
}

#ifdef CONFIG_UART_MESON_INTERRUPT_DRIVEN
static int uart_meson_fifo_fill(const struct device *dev, const uint8_t *buf, int size)
{
	struct uart_meson_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	int written = 0;

	data->tx_irq_pending = false;
	while ((written < size) &&
	       ((uart_meson_read(dev, UART_MESON_STATUS) & UART_MESON_STATUS_TX_FULL) == 0U)) {
		uart_meson_write(dev, UART_MESON_WFIFO, buf[written]);
		written++;
	}
	if (written > 0) {
		uart_meson_tx_written(dev, (uint32_t)written);
	}
	k_spin_unlock(&data->lock, key);

	return written;
}

static int uart_meson_fifo_read(const struct device *dev, uint8_t *buf, const int size)
{
	struct uart_meson_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	int received = 0;

	while ((received < size) &&
	       ((uart_meson_read(dev, UART_MESON_STATUS) & UART_MESON_STATUS_RX_EMPTY) == 0U)) {
		buf[received] = (uint8_t)(uart_meson_read(dev, UART_MESON_RFIFO) & 0xffU);
		received++;
	}
	if (received > 0) {
		data->rx_count += (uint32_t)received;
		data->tx_irq_updated = false;
	}
	k_spin_unlock(&data->lock, key);

	return received;
}

static bool uart_meson_tx_ready(uint32_t irq_mask, uint32_t status)
{
	return ((irq_mask & UART_MESON_CONTROL_TX_IRQ_EN) != 0U) &&
	       ((status & UART_MESON_STATUS_TX_FULL) == 0U);
}

static bool uart_meson_rx_ready(uint32_t irq_mask, uint32_t status)
{
	return ((irq_mask & UART_MESON_CONTROL_RX_IRQ_EN) != 0U) &&
	       ((status & UART_MESON_STATUS_RX_EMPTY) == 0U);
}

static int uart_meson_irq_tx_ready(const struct device *dev)
{
	uint32_t control = uart_meson_read(dev, UART_MESON_CONTROL);
	uint32_t status = uart_meson_read(dev, UART_MESON_STATUS);

	return uart_meson_tx_ready(control, status) ? 1 : 0;
}

static int uart_meson_irq_rx_ready(const struct device *dev)
{
	uint32_t control = uart_meson_read(dev, UART_MESON_CONTROL);
	uint32_t status = uart_meson_read(dev, UART_MESON_STATUS);

	return uart_meson_rx_ready(control, status) ? 1 : 0;
}

static int uart_meson_irq_tx_complete(const struct device *dev)
{
	return uart_meson_tx_idle(uart_meson_read(dev, UART_MESON_STATUS)) ? 1 : 0;
}

static void uart_meson_irq_update(const struct device *dev)
{
	struct uart_meson_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	/*
	 * Retire the previous TX event on the next servicing pass. RX service
	 * resets the marker so a callback processing RX first can still handle TX.
	 */
	if (data->tx_irq_updated) {
		data->tx_irq_pending = false;
	}
	data->tx_irq_updated = true;
	k_spin_unlock(&data->lock, key);
}

static int uart_meson_irq_is_pending(const struct device *dev)
{
	struct uart_meson_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	uint32_t control = uart_meson_read(dev, UART_MESON_CONTROL);
	uint32_t status = uart_meson_read(dev, UART_MESON_STATUS);
	bool pending = (data->tx_irq_pending && uart_meson_tx_ready(control, status)) ||
		       uart_meson_rx_ready(control, status);

	k_spin_unlock(&data->lock, key);

	return pending ? 1 : 0;
}

static void uart_meson_tx_timer_expiry(struct k_timer *timer)
{
	struct uart_meson_data *data = CONTAINER_OF(timer, struct uart_meson_data, tx_timer);
	const struct device *dev = data->dev;
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	uint32_t expiry;

	if (!data->tx_timer_active) {
		k_spin_unlock(&data->lock, key);
		return;
	}

	/* A concurrent restart clears the expiry count for the new timeout. */
	expiry = k_timer_status_get(timer);
	if (expiry != 0U) {
		uint32_t status = uart_meson_read(dev, UART_MESON_STATUS);

		data->tx_timer_active = false;
		if (uart_meson_tx_idle(status)) {
			uart_meson_request_tx_irq(dev);
		} else if (uart_meson_tx_near_empty(status)) {
			/* Limit retries if CTS holds up a short transfer. */
			uart_meson_tx_timer_start(data, USEC_PER_MSEC);
		} else {
			/* The FIFO threshold interrupt will resume TX service. */
		}
	}

	k_spin_unlock(&data->lock, key);
}

static void uart_meson_irq_set(const struct device *dev, uint32_t mask, bool enable)
{
	const struct uart_meson_config *config = dev->config;
	struct uart_meson_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	uint32_t control = uart_meson_read(dev, UART_MESON_CONTROL);

	uart_meson_write(dev, UART_MESON_CONTROL, enable ? (control | mask) : (control & ~mask));
	if (mask == UART_MESON_CONTROL_TX_IRQ_EN) {
		if (!enable) {
			data->tx_irq_requested = false;
			data->tx_irq_pending = false;
			uart_meson_tx_timer_stop(data);
		} else if (uart_meson_tx_ready(mask, uart_meson_read(dev, UART_MESON_STATUS))) {
			uart_meson_request_tx_irq(dev);
		} else {
			/* A full FIFO will raise its own threshold interrupt. */
			data->tx_fifo_was_empty = false;
		}
	} else if (enable && uart_meson_rx_ready(mask, uart_meson_read(dev, UART_MESON_STATUS))) {
		/* RX data may have arrived before its interrupt was enabled. */
		k_irq_set_pending(config->irq);
	} else if (!enable && ((control & UART_MESON_CONTROL_RX_IRQ_EN) != 0U)) {
		data->tx_irq_updated = false;
	} else {
		/* No software pending action needed. */
	}

	k_spin_unlock(&data->lock, key);
}

static void uart_meson_irq_tx_enable(const struct device *dev)
{
	uart_meson_irq_set(dev, UART_MESON_CONTROL_TX_IRQ_EN, true);
}

static void uart_meson_irq_tx_disable(const struct device *dev)
{
	uart_meson_irq_set(dev, UART_MESON_CONTROL_TX_IRQ_EN, false);
}

static void uart_meson_irq_rx_enable(const struct device *dev)
{
	uart_meson_irq_set(dev, UART_MESON_CONTROL_RX_IRQ_EN, true);
}

static void uart_meson_irq_rx_disable(const struct device *dev)
{
	uart_meson_irq_set(dev, UART_MESON_CONTROL_RX_IRQ_EN, false);
}

static void uart_meson_irq_callback_set(const struct device *dev, uart_irq_callback_user_data_t cb,
					void *user_data)
{
	struct uart_meson_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	bool resume = (data->callback == NULL) && (cb != NULL);

	data->callback = cb;
	data->callback_data = user_data;
	if (resume) {
		uint32_t control = uart_meson_read(dev, UART_MESON_CONTROL);
		uint32_t status = uart_meson_read(dev, UART_MESON_STATUS);

		if (uart_meson_tx_ready(control, status)) {
			/* The FIFO may have drained while the callback was absent. */
			uart_meson_request_tx_irq(dev);
		} else if (uart_meson_rx_ready(control, status)) {
			const struct uart_meson_config *config = dev->config;

			/* RX data may have arrived while the callback was absent. */
			k_irq_set_pending(config->irq);
		} else {
			/* Neither direction requires service. */
		}
	}
	k_spin_unlock(&data->lock, key);
}

static void uart_meson_isr(const struct device *dev)
{
	const struct uart_meson_config *config = dev->config;
	struct uart_meson_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	uart_irq_callback_user_data_t callback = data->callback;
	void *user_data = data->callback_data;
	atomic_val_t tx_count = atomic_get(&data->tx_count);
	uint32_t rx_count = data->rx_count;
	uint32_t irq_mask = uart_meson_read(dev, UART_MESON_CONTROL) & UART_MESON_CONTROL_IRQ_MASK;
	uint32_t status = uart_meson_read(dev, UART_MESON_STATUS);
	bool tx_fifo_drained = uart_meson_tx_fifo_empty(data, status);
	bool tx_pending = uart_meson_tx_ready(irq_mask, status) &&
			  (data->tx_irq_requested || tx_fifo_drained);
	bool rx_ready = uart_meson_rx_ready(irq_mask, status);

	data->tx_irq_requested = false;
	if (tx_pending && uart_meson_tx_near_empty(status)) {
		if (uart_meson_tx_idle(status)) {
			uart_meson_tx_timer_stop(data);
		} else {
			/* The FIFO threshold IRQ can precede the end of the last frame. */
			uart_meson_tx_timer_start(data, 0U);
		}
	}

	if ((callback == NULL) || (!tx_pending && !rx_ready)) {
		k_spin_unlock(&data->lock, key);
		return;
	}

	data->tx_irq_pending = tx_pending;
	data->tx_irq_updated = false;
	k_spin_unlock(&data->lock, key);
	callback(dev, user_data);

	key = k_spin_lock(&data->lock);
	{
		uint32_t cur_mask =
			uart_meson_read(dev, UART_MESON_CONTROL) & UART_MESON_CONTROL_IRQ_MASK;
		bool tx_progress = atomic_get(&data->tx_count) != tx_count;
		bool made_progress =
			tx_progress || (data->rx_count != rx_count) || (cur_mask != irq_mask);
		bool tx_unhandled = data->tx_irq_pending && made_progress;

		status = uart_meson_read(dev, UART_MESON_STATUS);
		tx_fifo_drained = uart_meson_tx_fifo_empty(data, status);
		/*
		 * Catch the FIFO draining during an RX callback and short writes
		 * that leave it empty. Bulk writes get their next threshold IRQ.
		 */
		if (data->tx_fifo_was_empty && (tx_fifo_drained || tx_progress || tx_unhandled) &&
		    uart_meson_tx_ready(cur_mask, status)) {
			uart_meson_request_tx_irq(dev);
		} else if (made_progress && uart_meson_rx_ready(cur_mask, status)) {
			k_irq_set_pending(config->irq);
		} else {
			/* No further interrupt is needed. */
		}
	}
	data->tx_irq_pending = false;
	k_spin_unlock(&data->lock, key);
}
#endif /* CONFIG_UART_MESON_INTERRUPT_DRIVEN */

static bool uart_meson_configure_if_idle(const struct device *dev, const struct uart_config *cfg,
					 uint32_t control, uint32_t reg5)
{
	struct uart_meson_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	bool idle = uart_meson_tx_idle(uart_meson_read(dev, UART_MESON_STATUS));

	if (idle) {
		control |= uart_meson_read(dev, UART_MESON_CONTROL) & UART_MESON_CONTROL_IRQ_MASK;
		uart_meson_write(dev, UART_MESON_REG5, reg5);
		uart_meson_write(dev, UART_MESON_CONTROL, control);
		data->uart_cfg = *cfg;
	}
	k_spin_unlock(&data->lock, key);

	return idle;
}

static bool uart_meson_wait_and_configure(const struct device *dev, const struct uart_config *cfg,
					  uint32_t control, uint32_t reg5)
{
	struct uart_meson_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	uint32_t baudrate = data->uart_cfg.baudrate;
	uint32_t timeout_us;

	k_spin_unlock(&data->lock, key);

	/* Allow two FIFO drain times at the current speed and bound CTS stalls. */
	timeout_us = MAX(UART_MESON_TX_IDLE_MIN_US,
			 DIV_ROUND_UP(2U * UART_MESON_TX_DRAIN_BITS * USEC_PER_SEC, baudrate));

#ifdef CONFIG_SYS_CLOCK_EXISTS
	/* Keep each WAIT_FOR interval within the 32-bit cycle counter range. */
	do {
		uint32_t wait_us = MIN(timeout_us, UART_MESON_TX_IDLE_MIN_US);

		if (WAIT_FOR(uart_meson_configure_if_idle(dev, cfg, control, reg5), wait_us,
			     k_busy_wait(UART_MESON_TX_IDLE_POLL_US))) {
			return true;
		}
		timeout_us -= wait_us;
	} while (timeout_us != 0U);
#else
	uint32_t polls = DIV_ROUND_UP(timeout_us, UART_MESON_TX_IDLE_POLL_US);

	for (uint32_t i = 0U; i <= polls; i++) {
		if (uart_meson_configure_if_idle(dev, cfg, control, reg5)) {
			return true;
		}
		if (i < polls) {
			k_busy_wait(UART_MESON_TX_IDLE_POLL_US);
		}
	}
#endif

	return false;
}

static int uart_meson_configure(const struct device *dev, const struct uart_config *cfg)
{
	const struct uart_meson_config *config = dev->config;
	uint32_t control;
	uint32_t reg5;
	int ret;

	if (cfg == NULL) {
		return -EINVAL;
	}

	ret = uart_meson_calc_baud(dev, cfg->baudrate, &reg5);
	if (ret < 0) {
		return ret;
	}

	control = UART_MESON_CONTROL_TX_EN | UART_MESON_CONTROL_RX_EN;

	switch (cfg->data_bits) {
	case UART_CFG_DATA_BITS_5:
		control |= UART_MESON_CONTROL_DATA_BITS_5;
		break;
	case UART_CFG_DATA_BITS_6:
		control |= UART_MESON_CONTROL_DATA_BITS_6;
		break;
	case UART_CFG_DATA_BITS_7:
		control |= UART_MESON_CONTROL_DATA_BITS_7;
		break;
	case UART_CFG_DATA_BITS_8:
		control |= UART_MESON_CONTROL_DATA_BITS_8;
		break;
	default:
		return -ENOTSUP;
	}

	switch (cfg->parity) {
	case UART_CFG_PARITY_NONE:
		break;
	case UART_CFG_PARITY_ODD:
		control |= UART_MESON_CONTROL_PARITY_EN | UART_MESON_CONTROL_PARITY_TYPE;
		break;
	case UART_CFG_PARITY_EVEN:
		control |= UART_MESON_CONTROL_PARITY_EN;
		break;
	default:
		return -ENOTSUP;
	}

	switch (cfg->stop_bits) {
	case UART_CFG_STOP_BITS_1:
		control |= UART_MESON_CONTROL_STOP_BITS_1;
		break;
	case UART_CFG_STOP_BITS_2:
		control |= UART_MESON_CONTROL_STOP_BITS_2;
		break;
	default:
		return -ENOTSUP;
	}

	switch (cfg->flow_ctrl) {
	case UART_CFG_FLOW_CTRL_NONE:
		control |= UART_MESON_CONTROL_TWO_WIRE_EN;
		break;
	case UART_CFG_FLOW_CTRL_RTS_CTS:
		if (!config->has_rtscts) {
			return -ENOTSUP;
		}
		break;
	default:
		return -ENOTSUP;
	}

	if (!uart_meson_wait_and_configure(dev, cfg, control, reg5)) {
		return -ETIMEDOUT;
	}

	return 0;
}

#ifdef CONFIG_UART_USE_RUNTIME_CONFIGURE
static int uart_meson_config_get(const struct device *dev, struct uart_config *cfg)
{
	struct uart_meson_data *data = dev->data;
	k_spinlock_key_t key;

	if (cfg == NULL) {
		return -EINVAL;
	}

	key = k_spin_lock(&data->lock);
	*cfg = data->uart_cfg;
	k_spin_unlock(&data->lock, key);

	return 0;
}
#endif /* CONFIG_UART_USE_RUNTIME_CONFIGURE */

static int uart_meson_init(const struct device *dev)
{
	struct uart_meson_data *data = dev->data;
	uint32_t control;
	int ret;

#ifdef CONFIG_PINCTRL
	{
		const struct uart_meson_config *config = dev->config;

		if (config->pincfg != NULL) {
			ret = pinctrl_apply_state(config->pincfg, PINCTRL_STATE_DEFAULT);
			if (ret < 0) {
				LOG_ERR("%s: default pin state failed (%d)", dev->name, ret);
				return ret;
			}
		}
	}
#endif

#ifdef CONFIG_CLOCK_CONTROL
	{
		const struct uart_meson_config *config = dev->config;

		if (config->pclk != NULL) {
			if (!device_is_ready(config->pclk)) {
				return -ENODEV;
			}
			ret = clock_control_on(config->pclk, config->pclk_id);
			if ((ret < 0) && (ret != -EALREADY)) {
				return ret;
			}
		}
	}
#endif /* CONFIG_CLOCK_CONTROL */

	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);

	/* Reset TX/RX FIFOs and clear sticky error flags. */
	control = uart_meson_read(dev, UART_MESON_CONTROL) & ~UART_MESON_CONTROL_IRQ_MASK;
	uart_meson_write(dev, UART_MESON_CONTROL,
			 control | UART_MESON_CONTROL_TX_RST | UART_MESON_CONTROL_RX_RST |
				 UART_MESON_CONTROL_CLEAR_ERR);
	uart_meson_write(dev, UART_MESON_CONTROL,
			 control & ~(UART_MESON_CONTROL_TX_RST | UART_MESON_CONTROL_RX_RST |
				     UART_MESON_CONTROL_CLEAR_ERR));

	ret = uart_meson_configure(dev, &data->uart_cfg);
#ifdef CONFIG_UART_MESON_INTERRUPT_DRIVEN
	if (ret == 0) {
		const struct uart_meson_config *config = dev->config;

		data->dev = dev;
		k_timer_init(&data->tx_timer, uart_meson_tx_timer_expiry, NULL);
		uart_meson_write(dev, UART_MESON_MISC,
				 UART_MESON_MISC_RX_THRESHOLD | UART_MESON_MISC_TX_THRESHOLD);
		config->irq_config(dev);
	}
#endif
	return ret;
}

static DEVICE_API(uart, uart_meson_driver_api) = {
	.poll_in = uart_meson_poll_in,
	.poll_out = uart_meson_poll_out,
	.err_check = uart_meson_err_check,
#ifdef CONFIG_UART_USE_RUNTIME_CONFIGURE
	.configure = uart_meson_configure,
	.config_get = uart_meson_config_get,
#endif
#ifdef CONFIG_UART_MESON_INTERRUPT_DRIVEN
	.fifo_fill = uart_meson_fifo_fill,
	.fifo_read = uart_meson_fifo_read,
	.irq_tx_enable = uart_meson_irq_tx_enable,
	.irq_tx_disable = uart_meson_irq_tx_disable,
	.irq_tx_ready = uart_meson_irq_tx_ready,
	.irq_tx_complete = uart_meson_irq_tx_complete,
	.irq_rx_enable = uart_meson_irq_rx_enable,
	.irq_rx_disable = uart_meson_irq_rx_disable,
	.irq_rx_ready = uart_meson_irq_rx_ready,
	.irq_is_pending = uart_meson_irq_is_pending,
	.irq_update = uart_meson_irq_update,
	.irq_callback_set = uart_meson_irq_callback_set,
#endif
};

#ifdef CONFIG_UART_MESON_INTERRUPT_DRIVEN
#define UART_MESON_IRQ_CONFIG(n, compat)                                                           \
	static void uart_meson_irq_config_##compat##_##n(const struct device *dev)                 \
	{                                                                                          \
		ARG_UNUSED(dev);                                                                   \
		IRQ_CONNECT(DT_INST_IRQN(n), DT_INST_IRQ(n, priority), uart_meson_isr,             \
			    DEVICE_DT_INST_GET(n), DT_INST_IRQ(n, flags));                         \
		irq_enable(DT_INST_IRQN(n));                                                       \
	}
#define UART_MESON_IRQ_CONFIG_INIT(n, compat)                                                      \
	.irq_config = uart_meson_irq_config_##compat##_##n, .irq = DT_INST_IRQN(n),
#else
#define UART_MESON_IRQ_CONFIG(n, compat)
#define UART_MESON_IRQ_CONFIG_INIT(n, compat)
#endif

#ifdef CONFIG_PINCTRL
#define UART_MESON_DEFAULT_FIRST(n)                                                                \
	COND_CODE_1(DT_INST_PINCTRL_HAS_NAME(n, default),                                          \
		    (IS_EQ(DT_INST_PINCTRL_NAME_TO_IDX(n, default), 0)), (0))

#define UART_MESON_PINCTRL_DEFINE(n)                                                               \
	BUILD_ASSERT(!DT_INST_PINCTRL_HAS_IDX(n, 0) || UART_MESON_DEFAULT_FIRST(n),                \
		     DT_NODE_PATH(DT_DRV_INST(n)) " requires default as the first pinctrl state"); \
	IF_ENABLED(UART_MESON_DEFAULT_FIRST(n),                                                    \
		   (BUILD_ASSERT(CONFIG_SERIAL_INIT_PRIORITY > 0,                                  \
				 "UART pinctrl requires CONFIG_SERIAL_INIT_PRIORITY > 0");         \
		    PINCTRL_DT_INST_DEFINE(n);))

#define UART_MESON_PINCTRL_INIT(n)                                                                 \
	IF_ENABLED(UART_MESON_DEFAULT_FIRST(n), (.pincfg = PINCTRL_DT_INST_DEV_CONFIG_GET(n),))
#else
#define UART_MESON_PINCTRL_DEFINE(n)
#define UART_MESON_PINCTRL_INIT(n)
#endif

#define UART_MESON_BAUD(n) DT_INST_CLOCKS_CTLR_BY_NAME(n, baud)

#define UART_MESON_BAUD_OKAY(n)                                                                    \
	COND_CODE_1(DT_INST_CLOCKS_HAS_NAME(n, baud),                                              \
		    ((DT_NODE_HAS_COMPAT(UART_MESON_BAUD(n), fixed_clock) != 0) &&                 \
		     (DT_NODE_HAS_STATUS_OKAY(UART_MESON_BAUD(n)) != 0) &&                         \
		     (DT_PROP_OR(UART_MESON_BAUD(n), clock_frequency, 0) > 0)), (true))

#define UART_MESON_CLOCK_FREQUENCY(n)                                                              \
	DT_INST_PROP_OR(n, clock_frequency,                                                        \
			COND_CODE_1(DT_INST_CLOCKS_HAS_NAME(n, baud),                              \
				    (DT_PROP_OR(DT_INST_CLOCKS_CTLR_BY_NAME(n, baud),              \
						clock_frequency, UART_MESON_XTAL_FREQ_HZ)),        \
				    (UART_MESON_XTAL_FREQ_HZ)))

#ifdef CONFIG_CLOCK_CONTROL
#define UART_MESON_PCLK(n) DT_INST_CLOCKS_CTLR_BY_NAME(n, pclk)

#define UART_MESON_PCLK_FIXED(n) DT_NODE_HAS_COMPAT(UART_MESON_PCLK(n), fixed_clock)

#define UART_MESON_HAS_GATE(n)                                                                     \
	COND_CODE_1(DT_INST_CLOCKS_HAS_NAME(n, pclk), (IS_EQ(UART_MESON_PCLK_FIXED(n), 0)), (0))

#define UART_MESON_PCLK_OKAY(n)                                                                    \
	COND_CODE_1(DT_INST_CLOCKS_HAS_NAME(n, pclk),                                              \
		    (DT_NODE_HAS_STATUS_OKAY(UART_MESON_PCLK(n))), (1))

#define UART_MESON_CHECK_PCLK(n)                                                                   \
	BUILD_ASSERT(UART_MESON_PCLK_OKAY(n) != 0,                                                 \
		     DT_NODE_PATH(DT_DRV_INST(n)) " requires an enabled pclk provider");           \
	BUILD_ASSERT((UART_MESON_HAS_GATE(n) == 0) ||                                              \
			     (CONFIG_CLOCK_CONTROL_INIT_PRIORITY < CONFIG_SERIAL_INIT_PRIORITY),   \
		     DT_NODE_PATH(DT_DRV_INST(n)) " bus clock must initialize before UART");

#define UART_MESON_PCLK_INIT(n)                                                                    \
	IF_ENABLED(UART_MESON_HAS_GATE(n),                                                         \
		   (.pclk = DEVICE_DT_GET(UART_MESON_PCLK(n)),                                     \
		    .pclk_id = UINT_TO_POINTER(DT_INST_CLOCKS_CELL_BY_NAME(n, pclk, id)),))
#else
#define UART_MESON_CHECK_PCLK(n)
#define UART_MESON_PCLK_INIT(n)
#endif /* CONFIG_CLOCK_CONTROL */

#define UART_MESON_DT_PARITY(n)    DT_INST_ENUM_IDX_OR(n, parity, UART_CFG_PARITY_NONE)
#define UART_MESON_DT_STOP_BITS(n) DT_INST_ENUM_IDX_OR(n, stop_bits, UART_CFG_STOP_BITS_1)
#define UART_MESON_DT_DATA_BITS(n) DT_INST_ENUM_IDX_OR(n, data_bits, UART_CFG_DATA_BITS_8)

#define UART_MESON_INIT(n, compat)                                                                 \
	BUILD_ASSERT(UART_MESON_DT_PARITY(n) <= UART_CFG_PARITY_EVEN,                              \
		     DT_NODE_PATH(DT_DRV_INST(n)) " has unsupported parity");                      \
	BUILD_ASSERT(UART_MESON_DT_DATA_BITS(n) <= UART_CFG_DATA_BITS_8,                           \
		     DT_NODE_PATH(DT_DRV_INST(n)) " has unsupported data-bits");                   \
	BUILD_ASSERT(UART_MESON_DT_STOP_BITS(n) == UART_CFG_STOP_BITS_1 ||                         \
			     UART_MESON_DT_STOP_BITS(n) == UART_CFG_STOP_BITS_2,                   \
		     DT_NODE_PATH(DT_DRV_INST(n)) " has unsupported stop-bits");                   \
	UART_MESON_PINCTRL_DEFINE(n)                                                               \
	BUILD_ASSERT(DT_INST_PROP_LEN_OR(n, clocks, 0) == DT_INST_PROP_LEN_OR(n, clock_names, 0),  \
		     DT_NODE_PATH(DT_DRV_INST(n)) " requires one clock name per clock");           \
	BUILD_ASSERT(DT_INST_PROP_LEN_OR(n, clock_names, 0) == (DT_INST_CLOCKS_HAS_NAME(n, xtal) + \
								DT_INST_CLOCKS_HAS_NAME(n, pclk) + \
								DT_INST_CLOCKS_HAS_NAME(n, baud)), \
		     DT_NODE_PATH(DT_DRV_INST(n)) " requires distinct clock names");               \
	BUILD_ASSERT(UART_MESON_BAUD_OKAY(n),                                                      \
		     DT_NODE_PATH(DT_DRV_INST(n)) " baud input must be an enabled fixed clock");   \
	UART_MESON_CHECK_PCLK(n)                                                                   \
	UART_MESON_IRQ_CONFIG(n, compat)                                                           \
	static struct uart_meson_data uart_meson_data_##compat##_##n = {                           \
		.uart_cfg =                                                                        \
			{                                                                          \
				.baudrate = DT_INST_PROP(n, current_speed),                        \
				.parity = UART_MESON_DT_PARITY(n),                                 \
				.stop_bits = UART_MESON_DT_STOP_BITS(n),                           \
				.data_bits = UART_MESON_DT_DATA_BITS(n),                           \
				.flow_ctrl = DT_INST_PROP(n, hw_flow_control)                      \
						     ? UART_CFG_FLOW_CTRL_RTS_CTS                  \
						     : UART_CFG_FLOW_CTRL_NONE,                    \
			},                                                                         \
	};                                                                                         \
                                                                                                   \
	static const struct uart_meson_config uart_meson_config_##compat##_##n = {                 \
		DEVICE_MMIO_ROM_INIT(DT_DRV_INST(n)),                                              \
		.clock_frequency = UART_MESON_CLOCK_FREQUENCY(n),                                  \
		.xtal_div3 = DT_INST_NODE_HAS_COMPAT(n, amlogic_meson_gx_uart),                    \
		.has_rtscts =                                                                      \
			DT_INST_PROP(n, uart_has_rtscts) || DT_INST_PROP(n, hw_flow_control),      \
		UART_MESON_PINCTRL_INIT(n) UART_MESON_PCLK_INIT(n)                                 \
		UART_MESON_IRQ_CONFIG_INIT(n, compat)};                                            \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(n, uart_meson_init, NULL, &uart_meson_data_##compat##_##n,           \
			      &uart_meson_config_##compat##_##n, PRE_KERNEL_1,                     \
			      CONFIG_SERIAL_INIT_PRIORITY, &uart_meson_driver_api);

DT_INST_FOREACH_STATUS_OKAY_VARGS(UART_MESON_INIT, DT_DRV_COMPAT)

/* GX UARTs divide the 24 MHz crystal by 3 and use a separate binding. */
#undef DT_DRV_COMPAT
#define DT_DRV_COMPAT amlogic_meson_gx_uart

DT_INST_FOREACH_STATUS_OKAY_VARGS(UART_MESON_INIT, DT_DRV_COMPAT)

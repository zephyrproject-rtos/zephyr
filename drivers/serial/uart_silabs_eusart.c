/*
 * Copyright (c) 2024, Yishai Jaffe
 * Copyright (c) 2025 Silicon Laboratories Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT silabs_eusart_uart

#include <errno.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/clock_control/clock_control_silabs.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/irq.h>
#include <zephyr/logging/log.h>
#include <zephyr/pm/device.h>
#include <zephyr/pm/pm.h>
#include <zephyr/pm/policy.h>
#include <zephyr/drivers/dma.h>
#include <zephyr/drivers/dma/dma_silabs_ldma.h>

#include <sl_hal_eusart.h>

LOG_MODULE_REGISTER(uart_silabs_eusart, CONFIG_UART_LOG_LEVEL);

/* Compatibility section for older EUSART IP versions (e.g., xg22 SoC Series).
 *
 * Older EUSART hardware (IP version 0x00000000) lacks the RXTO (RX Timeout) interrupt,
 * which is used to detect when the RX line becomes idle after receiving partial data.
 *
 * For these devices, we implement a pure polling mode using a work queue that periodically
 * checks the RXIDLE status instead of relying on hardware timeout interrupts. It indead can
 * introduce a some bad behavior with really slow/high timeout values.
 *
 * The EUSART_RXTO flag helps to enable/disable this workaround, and we define dummy values for the
 * missing RXTO interrupt flags to avoid compilation errors.
 */
#if (_EUSART_IPVERSION_RESETVALUE == 0x00000000UL)

#define EUSART_IF_RXTO                 -1
#define EUSART_CFG1_RXTIMEOUT_ONEFRAME -1

#else

#define EUSART_RXTO 1

#endif

struct eusart_dma_channel {
	const struct device *dma_dev;
	uint32_t dma_channel;
	struct dma_block_config blk_cfg;
	struct dma_config dma_cfg;
	uint8_t priority;
	uint8_t *buffer;
	size_t buffer_length;
	size_t counter;
	size_t offset;
	struct k_work_delayable timeout_work;
	int32_t timeout;
	bool enabled;
};

struct eusart_config {
	EUSART_TypeDef *eusart;
	const struct pinctrl_dev_config *pcfg;
	const struct device *clock_dev;
	const struct silabs_clock_control_cmu_config clock_cfg;
	void (*irq_config_func)(const struct device *dev);
};

enum eusart_pm_lock {
	EUSART_PM_LOCK_TX,
	EUSART_PM_LOCK_RX,
	EUSART_PM_LOCK_COUNT,
};

struct eusart_data {
	struct uart_config uart_cfg;
#ifdef CONFIG_UART_INTERRUPT_DRIVEN
	uart_irq_callback_user_data_t callback;
	void *cb_data;
	struct k_spinlock tx_lock;
	bool tx_active;
	bool tx_draining;
#endif
#ifdef CONFIG_UART_SILABS_EUSART_ASYNC
	const struct device *uart_dev;
	uart_callback_t async_cb;
	void *async_user_data;
	struct eusart_dma_channel dma_rx;
	struct eusart_dma_channel dma_tx;
	uint8_t *rx_next_buffer;
	size_t rx_next_buffer_len;
#endif
#ifdef CONFIG_PM
	ATOMIC_DEFINE(pm_lock, EUSART_PM_LOCK_COUNT);
	struct pm_notifier pm_notifier;
	bool em2_disabled;
#endif
};

static int eusart_pm_action(const struct device *dev, enum pm_device_action action);

/**
 * @brief Get PM lock on low power states
 *
 * @param dev  UART device struct
 * @param lock UART PM lock type
 *
 * @return true if lock was taken, false otherwise
 */
static __maybe_unused bool eusart_pm_lock_get(const struct device *dev, enum eusart_pm_lock lock)
{
#ifdef CONFIG_PM
	struct eusart_data *data = dev->data;
	bool was_locked = atomic_test_and_set_bit(data->pm_lock, lock);

	if (!was_locked) {
		/* Lock out low-power states that would interfere with UART traffic */
		pm_policy_state_lock_get(PM_STATE_SUSPEND_TO_IDLE, PM_ALL_SUBSTATES);
		pm_policy_state_lock_get(PM_STATE_STANDBY, PM_ALL_SUBSTATES);
	}

	return !was_locked;
#else
	return false;
#endif
}

/**
 * @brief Release PM lock on low power states
 *
 * @param dev  UART device struct
 * @param lock UART PM lock type
 *
 * @return true if lock was released, false otherwise
 */
static __maybe_unused bool eusart_pm_lock_put(const struct device *dev, enum eusart_pm_lock lock)
{
#ifdef CONFIG_PM
	struct eusart_data *data = dev->data;
	bool was_locked = atomic_test_and_clear_bit(data->pm_lock, lock);

	if (was_locked) {
		/* Unlock low-power states that would interfere with UART traffic */
		pm_policy_state_lock_put(PM_STATE_SUSPEND_TO_IDLE, PM_ALL_SUBSTATES);
		pm_policy_state_lock_put(PM_STATE_STANDBY, PM_ALL_SUBSTATES);
	}

	return was_locked;
#else
	return false;
#endif
}

#ifdef CONFIG_PM
/**
 * @brief Prepare a non EM2-capable EUSART instance for EM2/EM3 entry
 *
 * EUSART instances in power domain PD1 are not EM2-capable: their clock
 * is gated in EM2, and if the transmitter or receiver is left enabled
 * across the sleep, the transceiver FIFO state is corrupted and TX/RX
 * stop working once the clock is restored. The driver holds PM locks
 * while interrupt-driven or asynchronous transfers are in progress, but
 * an idle instance with TX/RX enabled and no lock held will allow EM2.
 *
 * Follow the EM2 entry sequence documented for the peripheral: disable
 * TX and RX, wait for the commands to synchronize, and wait for the
 * transceiver to report disabled. The transmitter is idle at this
 * point: polled TX waits for TXC before returning, and interrupt-driven
 * and asynchronous TX hold a PM lock that prevents EM2 until TXC.
 */
static void eusart_pm_state_entry(const struct device *dev, enum pm_state state)
{
	const struct eusart_config *config = dev->config;
	struct eusart_data *data = dev->data;
	EUSART_TypeDef *eusart = config->eusart;
	enum pm_device_state pm_state;

	if (state == PM_STATE_RUNTIME_IDLE) {
		/* EM1: clocks keep running, state is retained */
		return;
	}

	if (pm_device_state_get(dev, &pm_state) == 0 &&
	    (pm_state == PM_DEVICE_STATE_SUSPENDED || pm_state == PM_DEVICE_STATE_OFF)) {
		/* Already suspended by device PM, clock is off */
		return;
	}

	if (!(eusart->EN & EUSART_EN_EN)) {
		return;
	}

	sl_hal_eusart_disable_tx(eusart);
	sl_hal_eusart_disable_rx(eusart);
	sl_hal_eusart_wait_sync(eusart, EUSART_SYNCBUSY_TXDIS | EUSART_SYNCBUSY_RXDIS);
	while (eusart->STATUS & (EUSART_STATUS_TXENS | EUSART_STATUS_RXENS)) {
	}

	data->em2_disabled = true;
}

/**
 * @brief Restore a non EM2-capable EUSART instance after EM2/EM3 exit
 */
static void eusart_pm_state_exit(const struct device *dev, enum pm_state state)
{
	const struct eusart_config *config = dev->config;
	struct eusart_data *data = dev->data;

	ARG_UNUSED(state);

	if (!data->em2_disabled) {
		return;
	}

	data->em2_disabled = false;
	sl_hal_eusart_enable_tx(config->eusart);
	sl_hal_eusart_enable_rx(config->eusart);
}

static void eusart_pm_notifier_register(const struct device *dev)
{
	__maybe_unused const struct eusart_config *config = dev->config;
	struct eusart_data *data = dev->data;

	if (EUSART_EM2_CAPABLE(EUSART_NUM(config->eusart))) {
		/* State is retained in EM2, nothing to do around sleep */
		return;
	}

	pm_notifier_register(&data->pm_notifier);
}
#endif /* CONFIG_PM */

static int eusart_poll_in(const struct device *dev, unsigned char *c)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct eusart_config *config = dev->config;

	if (sl_hal_eusart_get_status(config->eusart) & EUSART_STATUS_RXFL) {
		*c = (unsigned char)sl_hal_eusart_rx(config->eusart);
		return 0;
	}

	return -1;
}

static void eusart_poll_out(const struct device *dev, unsigned char c)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct eusart_config *config = dev->config;
#ifdef CONFIG_PM
	struct eusart_data *data = dev->data;

	/* If the peripheral has been shut down to prepare for deep sleep, drop the character so a
	 * call from another notifier or pm_state_set() with immediate logging can't spin here.
	 */
	if (data->em2_disabled) {
		return;
	}
#endif

	/* sl_hal_eusart_tx function already waits for the transmit buffer being empty
	 * and waits for the bus to be free to transmit.
	 */
	sl_hal_eusart_tx(config->eusart, c);

	while (!(sl_hal_eusart_get_status(config->eusart) & EUSART_STATUS_TXC)) {
	}
}

static int eusart_err_check(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct eusart_config *config = dev->config;
	uint32_t flags = sl_hal_eusart_get_pending_interrupts(config->eusart);
	int err = 0;

	if (flags & EUSART_IF_RXOF) {
		err |= UART_ERROR_OVERRUN;
		sl_hal_eusart_clear_interrupts(config->eusart, EUSART_IF_RXOF);
	}

	if (flags & EUSART_IF_PERR) {
		err |= UART_ERROR_PARITY;
		sl_hal_eusart_clear_interrupts(config->eusart, EUSART_IF_PERR);
	}

	if (flags & EUSART_IF_FERR) {
		err |= UART_ERROR_FRAMING;
		sl_hal_eusart_clear_interrupts(config->eusart, EUSART_IF_FERR);
	}

	return err;
}

#ifdef CONFIG_UART_INTERRUPT_DRIVEN
static bool eusart_irq_tx_busy(const struct device *dev)
{
	const struct eusart_config *config = dev->config;
	struct eusart_data *data = dev->data;

	return data->tx_active && !(sl_hal_eusart_get_status(config->eusart) & EUSART_STATUS_TXC);
}

static void eusart_irq_tx_idle(const struct device *dev)
{
	const struct eusart_config *config = dev->config;
	struct eusart_data *data = dev->data;

	if (data->tx_draining) {
		sl_hal_eusart_disable_interrupts(config->eusart, EUSART_IEN_TXC);
		sl_hal_eusart_clear_interrupts(config->eusart, EUSART_IF_TXC);
		data->tx_draining = false;
	}

	data->tx_active = false;
	eusart_pm_lock_put(dev, EUSART_PM_LOCK_TX);
}

static void eusart_irq_tx_abort_drain(const struct device *dev)
{
	struct eusart_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->tx_lock);

	if (data->tx_draining) {
		eusart_irq_tx_idle(dev);
	}
	data->tx_active = false;

	k_spin_unlock(&data->tx_lock, key);
}

static int eusart_fifo_fill(const struct device *dev, const uint8_t *tx_data, int len)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct eusart_config *config = dev->config;
	struct eusart_data *data = dev->data;
	int i = 0;

	while ((i < len) && (sl_hal_eusart_get_status(config->eusart) & EUSART_STATUS_TXFL)) {
		config->eusart->TXDATA = (uint32_t)tx_data[i++];
	}

	if (i > 0) {
		data->tx_active = true;
	}

	if (!(sl_hal_eusart_get_status(config->eusart) & EUSART_STATUS_TXFL)) {
		sl_hal_eusart_clear_interrupts(config->eusart, EUSART_IF_TXFL);
	}

	return i;
}

static int eusart_fifo_read(const struct device *dev, uint8_t *rx_data, const int len)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct eusart_config *config = dev->config;
	int i = 0;

	while ((i < len) && (sl_hal_eusart_get_status(config->eusart) & EUSART_STATUS_RXFL)) {
		rx_data[i++] = (uint8_t)config->eusart->RXDATA;
	}

	if (!(sl_hal_eusart_get_status(config->eusart) & EUSART_STATUS_RXFL)) {
		sl_hal_eusart_clear_interrupts(config->eusart, EUSART_IF_RXFL);
	}

	return i;
}

static void eusart_irq_tx_enable(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct eusart_config *config = dev->config;
	struct eusart_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->tx_lock);

	if (data->tx_draining) {
		sl_hal_eusart_disable_interrupts(config->eusart, EUSART_IEN_TXC);
		data->tx_draining = false;
	}

	eusart_pm_lock_get(dev, EUSART_PM_LOCK_TX);
	sl_hal_eusart_clear_interrupts(config->eusart, EUSART_IF_TXFL);
	sl_hal_eusart_enable_interrupts(config->eusart, EUSART_IEN_TXFL);

	k_spin_unlock(&data->tx_lock, key);
}

static void eusart_irq_tx_disable(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct eusart_config *config = dev->config;
	struct eusart_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->tx_lock);

	sl_hal_eusart_disable_interrupts(config->eusart, EUSART_IEN_TXFL);
	sl_hal_eusart_clear_interrupts(config->eusart, EUSART_IF_TXFL);

	if (data->tx_active && !data->tx_draining) {
		sl_hal_eusart_clear_interrupts(config->eusart, EUSART_IF_TXC);
		if (eusart_irq_tx_busy(dev)) {
			data->tx_draining = true;
			sl_hal_eusart_enable_interrupts(config->eusart, EUSART_IEN_TXC);
		}
	}

	if (!data->tx_draining) {
		eusart_irq_tx_idle(dev);
	}

	k_spin_unlock(&data->tx_lock, key);
}

static int eusart_irq_tx_complete(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	return eusart_irq_tx_busy(dev) ? 0 : 1;
}

static int eusart_irq_tx_ready(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct eusart_config *config = dev->config;

	return (sl_hal_eusart_get_enabled_pending_interrupts(config->eusart) & EUSART_IF_TXFL);
}

static void eusart_irq_rx_enable(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct eusart_config *config = dev->config;

	eusart_pm_lock_get(dev, EUSART_PM_LOCK_RX);
	sl_hal_eusart_clear_interrupts(config->eusart, EUSART_IEN_RXFL);
	sl_hal_eusart_enable_interrupts(config->eusart, EUSART_IEN_RXFL);
}

static void eusart_irq_rx_disable(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct eusart_config *config = dev->config;

	sl_hal_eusart_disable_interrupts(config->eusart, EUSART_IEN_RXFL);
	sl_hal_eusart_clear_interrupts(config->eusart, EUSART_IEN_RXFL);
	eusart_pm_lock_put(dev, EUSART_PM_LOCK_RX);
}

static int eusart_irq_rx_ready(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct eusart_config *config = dev->config;

	return sl_hal_eusart_get_enabled_pending_interrupts(config->eusart) & EUSART_IF_RXFL;
}

static void eusart_irq_err_enable(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct eusart_config *config = dev->config;

	sl_hal_eusart_clear_interrupts(config->eusart,
				       EUSART_IF_RXOF | EUSART_IF_PERR | EUSART_IF_FERR);
	sl_hal_eusart_enable_interrupts(config->eusart,
					EUSART_IF_RXOF | EUSART_IF_PERR | EUSART_IF_FERR);
}

static void eusart_irq_err_disable(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct eusart_config *config = dev->config;

	sl_hal_eusart_disable_interrupts(config->eusart,
					 EUSART_IF_RXOF | EUSART_IF_PERR | EUSART_IF_FERR);
	sl_hal_eusart_clear_interrupts(config->eusart,
				       EUSART_IF_RXOF | EUSART_IF_PERR | EUSART_IF_FERR);
}

static int eusart_irq_is_pending(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	return eusart_irq_tx_ready(dev) || eusart_irq_rx_ready(dev);
}

static void eusart_irq_callback_set(const struct device *dev, uart_irq_callback_user_data_t cb,
				    void *cb_data)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct eusart_data *data = dev->data;

	data->callback = cb;
	data->cb_data = cb_data;

#if defined(CONFIG_UART_SILABS_EUSART_ASYNC) && defined(CONFIG_UART_EXCLUSIVE_API_CALLBACKS)
	data->async_cb = NULL;
	data->async_user_data = NULL;
#endif
}

static void eusart_irq_isr(const struct device *dev, uint32_t flags)
{
	const struct eusart_config *config = dev->config;
	struct eusart_data *data = dev->data;

	if (flags & EUSART_IF_TXC) {
		/* TXC is only enabled by the interrupt-driven API to end a TX drain */
		k_spinlock_key_t key = k_spin_lock(&data->tx_lock);

		sl_hal_eusart_clear_interrupts(config->eusart, EUSART_IF_TXC);
		if (!data->tx_draining) {
			sl_hal_eusart_disable_interrupts(config->eusart, EUSART_IEN_TXC);
		} else if (!eusart_irq_tx_busy(dev)) {
			eusart_irq_tx_idle(dev);
		}

		k_spin_unlock(&data->tx_lock, key);
	}

	if (data->callback && (flags & (EUSART_IF_TXFL | EUSART_IF_RXFL | EUSART_IF_RXOF |
					EUSART_IF_PERR | EUSART_IF_FERR))) {
		data->callback(dev, data->cb_data);
	}
}
#endif /* CONFIG_UART_INTERRUPT_DRIVEN */

#ifdef CONFIG_UART_SILABS_EUSART_ASYNC
static void eusart_async_user_callback(struct eusart_data *data, struct uart_event *event)
{
	if (data->async_cb) {
		data->async_cb(data->uart_dev, event, data->async_user_data);
	}
}

static void eusart_async_timer_start(struct k_work_delayable *work, int32_t timeout)
{
	if (timeout != SYS_FOREVER_US && timeout != 0) {
		k_work_reschedule(work, K_USEC(timeout));
	}
}

static void eusart_async_evt_rx_rdy(struct eusart_data *data)
{
	struct uart_event event = {
		.type = UART_RX_RDY,
		.data.rx.buf = data->dma_rx.buffer,
		.data.rx.len = data->dma_rx.counter - data->dma_rx.offset,
		.data.rx.offset = data->dma_rx.offset
	};

	data->dma_rx.offset = data->dma_rx.counter;

	if (event.data.rx.len > 0) {
		eusart_async_user_callback(data, &event);
	}
}

static void eusart_async_evt_tx_done(struct eusart_data *data)
{
	struct uart_event event = {
		.type = UART_TX_DONE,
		.data.tx.buf = data->dma_tx.buffer,
		.data.tx.len = data->dma_tx.counter
	};

	data->dma_tx.buffer_length = 0;
	data->dma_tx.counter = 0;

	eusart_async_user_callback(data, &event);
}

static void eusart_async_evt_tx_abort(struct eusart_data *data)
{
	struct uart_event event = {
		.type = UART_TX_ABORTED,
		.data.tx.buf = data->dma_tx.buffer,
		.data.tx.len = data->dma_tx.counter
	};

	data->dma_tx.buffer_length = 0;
	data->dma_tx.counter = 0;

	eusart_async_user_callback(data, &event);
}

static void eusart_async_evt_rx_err(struct eusart_data *data, int err_code)
{
	struct uart_event event = {
		.type = UART_RX_STOPPED,
		.data.rx_stop.reason = err_code,
		.data.rx_stop.data.len = data->dma_rx.counter,
		.data.rx_stop.data.offset = 0,
		.data.rx_stop.data.buf = data->dma_rx.buffer
	};

	eusart_async_user_callback(data, &event);
}

static void eusart_async_evt_rx_buf_release(struct eusart_data *data)
{
	struct uart_event evt = {
		.type = UART_RX_BUF_RELEASED,
		.data.rx_buf.buf = data->dma_rx.buffer,
	};

	eusart_async_user_callback(data, &evt);
}

static void eusart_async_evt_rx_buf_request(struct eusart_data *data)
{
	struct uart_event evt = {
		.type = UART_RX_BUF_REQUEST,
	};

	eusart_async_user_callback(data, &evt);
}

static int eusart_async_callback_set(const struct device *dev, uart_callback_t callback,
				     void *user_data)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct eusart_data *data = dev->data;

	data->async_cb = callback;
	data->async_user_data = user_data;

#if defined(CONFIG_UART_INTERRUPT_DRIVEN) && defined(CONFIG_UART_EXCLUSIVE_API_CALLBACKS)
	data->callback = NULL;
	data->cb_data = NULL;
#endif

	return 0;
}

static void eusart_async_rx_irq_disable(EUSART_TypeDef *eusart)
{
	sl_hal_eusart_disable_interrupts(eusart, EUSART_IF_RXOF);
	sl_hal_eusart_clear_interrupts(eusart, EUSART_IF_RXOF);

	if (IS_ENABLED(EUSART_RXTO)) {
		sl_hal_eusart_disable_interrupts(eusart, EUSART_IF_RXTO);
		sl_hal_eusart_clear_interrupts(eusart, EUSART_IF_RXTO);
	}
}

static void eusart_dma_replace_buffer(const struct device *dev)
{
	struct eusart_data *data = dev->data;

	data->dma_rx.offset = 0;
	data->dma_rx.counter = 0;
	data->dma_rx.buffer = data->rx_next_buffer;
	data->dma_rx.buffer_length = data->rx_next_buffer_len;
	data->rx_next_buffer = NULL;
	data->rx_next_buffer_len = 0;

	eusart_async_evt_rx_buf_request(data);
}

static void eusart_dma_rx_flush(struct eusart_data *data)
{
	struct dma_status stat;
	size_t rx_rcv_len;

	if (!dma_get_status(data->dma_rx.dma_dev, data->dma_rx.dma_channel, &stat)) {
		rx_rcv_len = data->dma_rx.buffer_length - stat.pending_length;
		if (rx_rcv_len > data->dma_rx.offset) {
			data->dma_rx.counter = rx_rcv_len;
			eusart_async_evt_rx_rdy(data);
		}
	}
}

__maybe_unused static void eusart_dma_rx_cb(const struct device *dma_dev, void *user_data,
					    uint32_t channel, int status)
{
	const struct device *uart_dev = user_data;
	const struct eusart_config *config = uart_dev->config;
	struct eusart_data *data = uart_dev->data;
	struct uart_event disabled_event = {
		.type = UART_RX_DISABLED
	};

	if (status < 0) {
		eusart_async_evt_rx_err(data, status);
		return;
	}

	k_work_cancel_delayable(&data->dma_rx.timeout_work);

	data->dma_rx.counter = data->dma_rx.buffer_length;

	eusart_async_evt_rx_rdy(data);

	if (data->rx_next_buffer) {
		eusart_async_evt_rx_buf_release(data);
		eusart_dma_replace_buffer(uart_dev);

		if (!IS_ENABLED(EUSART_RXTO)) {
			eusart_async_timer_start(&data->dma_rx.timeout_work, data->dma_rx.timeout);
		}

	} else {
		dma_stop(data->dma_rx.dma_dev, data->dma_rx.dma_channel);
		eusart_async_rx_irq_disable(config->eusart);
		data->dma_rx.enabled = false;
		eusart_async_evt_rx_buf_release(data);
		eusart_pm_lock_put(uart_dev, EUSART_PM_LOCK_RX);
		eusart_async_user_callback(data, &disabled_event);
	}
}

__maybe_unused static void eusart_dma_tx_cb(const struct device *dma_dev, void *user_data,
					    uint32_t channel, int status)
{
	const struct device *uart_dev = user_data;
	struct eusart_data *data = uart_dev->data;
	const struct eusart_config *config = uart_dev->config;

	dma_stop(data->dma_tx.dma_dev, data->dma_tx.dma_channel);
	data->dma_tx.enabled = false;

	sl_hal_eusart_enable_interrupts(config->eusart, EUSART_IF_TXC);
}

static int eusart_async_tx(const struct device *dev, const uint8_t *tx_data, size_t buf_size,
			   int32_t timeout)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct eusart_config *config = dev->config;
	struct eusart_data *data = dev->data;
	int ret;

	if (!data->dma_tx.dma_dev) {
		return -ENODEV;
	}

	if (data->dma_tx.buffer_length) {
		return -EBUSY;
	}

	data->dma_tx.buffer = (uint8_t *)tx_data;
	data->dma_tx.buffer_length = buf_size;
	data->dma_tx.timeout = timeout;

	data->dma_tx.blk_cfg.source_address = (uint32_t)data->dma_tx.buffer;
	data->dma_tx.blk_cfg.block_size = data->dma_tx.buffer_length;

	eusart_pm_lock_get(dev, EUSART_PM_LOCK_TX);

	sl_hal_eusart_clear_interrupts(config->eusart, EUSART_IF_TXC);

	ret = dma_config(data->dma_tx.dma_dev, data->dma_tx.dma_channel, &data->dma_tx.dma_cfg);
	if (ret) {
		LOG_ERR("dma tx config error!");
		return ret;
	}

	/* These 2 lines need to be call before dma_start otherwise uart and dma callback are
	 * called just after before the execution of these lines.
	 */
	data->dma_tx.enabled = true;

	eusart_async_timer_start(&data->dma_tx.timeout_work, data->dma_tx.timeout);

	ret = dma_start(data->dma_tx.dma_dev, data->dma_tx.dma_channel);
	if (ret) {
		LOG_ERR("UART err: TX DMA start failed!");
		data->dma_tx.enabled = false;
		k_work_cancel_delayable(&data->dma_tx.timeout_work);
		return ret;
	}

	return 0;
}

static int eusart_async_tx_abort(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct eusart_config *config = dev->config;
	struct eusart_data *data = dev->data;
	size_t tx_buffer_length = data->dma_tx.buffer_length;
	struct dma_status stat;

	if (!tx_buffer_length) {
		return -EFAULT;
	}

	dma_stop(data->dma_tx.dma_dev, data->dma_tx.dma_channel);

	sl_hal_eusart_disable_interrupts(config->eusart, EUSART_IF_TXC);
	sl_hal_eusart_clear_interrupts(config->eusart, EUSART_IF_TXC);
	eusart_pm_lock_put(dev, EUSART_PM_LOCK_TX);

	k_work_cancel_delayable(&data->dma_tx.timeout_work);

	if (!dma_get_status(data->dma_tx.dma_dev, data->dma_tx.dma_channel, &stat)) {
		data->dma_tx.counter = tx_buffer_length - stat.pending_length;
	}

	data->dma_tx.enabled = false;

	eusart_async_evt_tx_abort(data);

	return 0;
}

static int eusart_async_rx_enable(const struct device *dev, uint8_t *rx_buf, size_t buf_size,
				  int32_t timeout)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct eusart_config *config = dev->config;
	struct eusart_data *data = dev->data;
	unsigned int key;
	int ret;

	if (!data->dma_rx.dma_dev) {
		return -ENODEV;
	}

	if (data->dma_rx.enabled) {
		LOG_WRN("RX was already enabled");
		return -EBUSY;
	}

	data->dma_rx.offset = 0;
	data->dma_rx.buffer = rx_buf;
	data->dma_rx.buffer_length = buf_size;
	data->dma_rx.counter = 0;
	data->dma_rx.timeout = timeout;
	data->dma_rx.blk_cfg.block_size = buf_size;
	data->dma_rx.blk_cfg.dest_address = (uint32_t)data->dma_rx.buffer;

	ret = dma_config(data->dma_rx.dma_dev, data->dma_rx.dma_channel, &data->dma_rx.dma_cfg);

	if (ret) {
		LOG_ERR("UART ERR: RX DMA config failed!");
		return -EINVAL;
	}

	data->dma_rx.enabled = true;
	eusart_pm_lock_get(dev, EUSART_PM_LOCK_RX);

	key = irq_lock();

	sl_hal_eusart_clear_interrupts(config->eusart, EUSART_IF_RXOF);
	sl_hal_eusart_enable_interrupts(config->eusart, EUSART_IF_RXOF);

	if (IS_ENABLED(EUSART_RXTO)) {
		sl_hal_eusart_clear_interrupts(config->eusart, EUSART_IF_RXTO);
		sl_hal_eusart_enable_interrupts(config->eusart, EUSART_IF_RXTO);
	} else {
		/* Use pure polling via timeout work instead of RXTO interrupt.*/
		eusart_async_timer_start(&data->dma_rx.timeout_work, data->dma_rx.timeout);
	}

	if (dma_start(data->dma_rx.dma_dev, data->dma_rx.dma_channel)) {
		LOG_ERR("UART ERR: RX DMA start failed!");
		eusart_async_rx_irq_disable(config->eusart);
		irq_unlock(key);
		k_work_cancel_delayable(&data->dma_rx.timeout_work);
		data->dma_rx.enabled = false;
		eusart_pm_lock_put(dev, EUSART_PM_LOCK_RX);
		return -EFAULT;
	}

	eusart_async_evt_rx_buf_request(data);
	irq_unlock(key);

	return ret;
}

static int eusart_async_rx_disable(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct eusart_config *config = dev->config;
	EUSART_TypeDef *eusart = config->eusart;
	struct eusart_data *data = dev->data;
	struct uart_event disabled_event = {
		.type = UART_RX_DISABLED
	};

	if (!data->dma_rx.enabled) {
		return -EFAULT;
	}

	dma_stop(data->dma_rx.dma_dev, data->dma_rx.dma_channel);

	eusart_async_rx_irq_disable(eusart);

	k_work_cancel_delayable(&data->dma_rx.timeout_work);

	eusart_pm_lock_put(dev, EUSART_PM_LOCK_RX);

	eusart_dma_rx_flush(data);

	eusart_async_evt_rx_buf_release(data);

	if (data->rx_next_buffer) {
		struct uart_event rx_next_buf_release_evt = {
			.type = UART_RX_BUF_RELEASED,
			.data.rx_buf.buf = data->rx_next_buffer,
		};
		eusart_async_user_callback(data, &rx_next_buf_release_evt);
	}

	data->rx_next_buffer = NULL;
	data->rx_next_buffer_len = 0;

	data->dma_rx.enabled = false;

	eusart_async_user_callback(data, &disabled_event);

	return 0;
}

static int eusart_async_rx_buf_rsp(const struct device *dev, uint8_t *buf, size_t len)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct eusart_data *data = dev->data;
	unsigned int key;
	int ret;

	key = irq_lock();

	if (data->rx_next_buffer) {
		irq_unlock(key);
		return -EBUSY;
	} else if (!data->dma_rx.enabled) {
		irq_unlock(key);
		return -EACCES;
	}

	data->rx_next_buffer = buf;
	data->rx_next_buffer_len = len;
	data->dma_rx.blk_cfg.dest_address = (uint32_t)buf;
	data->dma_rx.blk_cfg.block_size = len;

	irq_unlock(key);

	ret = silabs_ldma_append_block(data->dma_rx.dma_dev, data->dma_rx.dma_channel,
				       &data->dma_rx.dma_cfg);
	if (ret) {
		LOG_ERR("UART ERR: RX DMA append failed!");
		return -EINVAL;
	}

	return ret;
}

static void eusart_async_rx_timeout(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct eusart_dma_channel *rx_channel =
		CONTAINER_OF(dwork, struct eusart_dma_channel, timeout_work);
	struct eusart_data *data = CONTAINER_OF(rx_channel, struct eusart_data, dma_rx);
	const struct eusart_config *config = data->uart_dev->config;
	struct dma_status stat;
	size_t pending = 0;

	if (IS_ENABLED(EUSART_RXTO)) {
		eusart_dma_rx_flush(data);
		return;
	}

	if (!dma_get_status(data->dma_rx.dma_dev, data->dma_rx.dma_channel, &stat)) {
		pending = stat.pending_length;
	}

	if (!(sl_hal_eusart_get_status(config->eusart) & EUSART_STATUS_RXIDLE)) {
		eusart_async_timer_start(&data->dma_rx.timeout_work, data->dma_rx.timeout);
		return;
	}

	/* some data has been received and the dma is not done yet*/
	if (pending < data->dma_rx.buffer_length) {
		eusart_dma_rx_flush(data);
	}

	/* Continue polling if RX is still enabled (for next transmission) */
	if (data->dma_rx.enabled) {
		eusart_async_timer_start(&data->dma_rx.timeout_work, data->dma_rx.timeout);
	}
}

static void eusart_async_tx_timeout(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct eusart_dma_channel *tx_channel =
		CONTAINER_OF(dwork, struct eusart_dma_channel, timeout_work);
	struct eusart_data *data = CONTAINER_OF(tx_channel, struct eusart_data, dma_tx);
	const struct device *dev = data->uart_dev;

	eusart_async_tx_abort(dev);
}

static int eusart_async_init(const struct device *dev)
{
	const struct eusart_config *config = dev->config;
	EUSART_TypeDef *eusart = config->eusart;
	struct eusart_data *data = dev->data;

	data->uart_dev = dev;

	if (data->dma_rx.dma_dev) {
		if (!device_is_ready(data->dma_rx.dma_dev)) {
			return -ENODEV;
		}

		data->dma_rx.dma_channel = dma_request_channel(data->dma_rx.dma_dev, NULL);
	}

	if (data->dma_tx.dma_dev) {
		if (!device_is_ready(data->dma_tx.dma_dev)) {
			return -ENODEV;
		}

		data->dma_tx.dma_channel = dma_request_channel(data->dma_tx.dma_dev, NULL);
	}

	data->dma_rx.enabled = false;
	data->dma_tx.enabled = false;

	k_work_init_delayable(&data->dma_rx.timeout_work, eusart_async_rx_timeout);
	k_work_init_delayable(&data->dma_tx.timeout_work, eusart_async_tx_timeout);

	memset(&data->dma_rx.blk_cfg, 0, sizeof(data->dma_rx.blk_cfg));
	data->dma_rx.blk_cfg.source_address = (uintptr_t)&(eusart->RXDATA);
	data->dma_rx.blk_cfg.dest_address = 0;
	data->dma_rx.blk_cfg.source_addr_adj = DMA_ADDR_ADJ_NO_CHANGE;
	data->dma_rx.blk_cfg.dest_addr_adj = DMA_ADDR_ADJ_INCREMENT;
	data->dma_rx.dma_cfg.complete_callback_en = 1;
	data->dma_rx.dma_cfg.channel_priority = 3;
	data->dma_rx.dma_cfg.channel_direction = PERIPHERAL_TO_MEMORY;
	data->dma_rx.dma_cfg.head_block = &data->dma_rx.blk_cfg;
	data->dma_rx.dma_cfg.user_data = (void *)dev;
	data->rx_next_buffer = NULL;
	data->rx_next_buffer_len = 0;

	memset(&data->dma_tx.blk_cfg, 0, sizeof(data->dma_tx.blk_cfg));
	data->dma_tx.blk_cfg.dest_address = (uintptr_t)&(eusart->TXDATA);
	data->dma_tx.blk_cfg.source_address = 0;
	data->dma_tx.blk_cfg.source_addr_adj = DMA_ADDR_ADJ_INCREMENT;
	data->dma_tx.blk_cfg.dest_addr_adj = DMA_ADDR_ADJ_NO_CHANGE;
	data->dma_tx.dma_cfg.complete_callback_en = 1;
	data->dma_tx.dma_cfg.channel_direction = MEMORY_TO_PERIPHERAL;
	data->dma_tx.dma_cfg.head_block = &data->dma_tx.blk_cfg;
	data->dma_tx.dma_cfg.user_data = (void *)dev;

	return 0;
}

static uint32_t eusart_async_isr(const struct device *dev, uint32_t flags)
{
	const struct eusart_config *config = dev->config;
	EUSART_TypeDef *eusart = config->eusart;
	struct eusart_data *data = dev->data;
	struct dma_status stat;

	if (data->dma_rx.enabled) {
		if (IS_ENABLED(EUSART_RXTO) && (flags & EUSART_IF_RXTO)) {
			flags &= ~EUSART_IF_RXTO;
			if (data->dma_rx.timeout == 0) {
				eusart_dma_rx_flush(data);
			} else {
				eusart_async_timer_start(&data->dma_rx.timeout_work,
							 data->dma_rx.timeout);
			}

			sl_hal_eusart_clear_interrupts(eusart, EUSART_IF_RXTO);
		}

		if (flags & EUSART_IF_RXOF) {
			flags &= ~EUSART_IF_RXOF;
			eusart_async_evt_rx_err(data, UART_ERROR_OVERRUN);

			eusart_async_rx_disable(dev);

			sl_hal_eusart_clear_interrupts(eusart, EUSART_IF_RXOF);
		}
	}

	if (data->dma_tx.buffer_length && (flags & EUSART_IF_TXC)) {
		flags &= ~EUSART_IF_TXC;
		k_work_cancel_delayable(&data->dma_tx.timeout_work);

		if (!dma_get_status(data->dma_tx.dma_dev, data->dma_tx.dma_channel, &stat)) {
			data->dma_tx.counter = data->dma_tx.buffer_length - stat.pending_length;
		}

		if (data->dma_tx.counter == data->dma_tx.buffer_length) {
			sl_hal_eusart_disable_interrupts(eusart, EUSART_IF_TXC);
			sl_hal_eusart_clear_interrupts(eusart, EUSART_IF_TXC);
			eusart_pm_lock_put(dev, EUSART_PM_LOCK_TX);
		}

		eusart_async_evt_tx_done(data);
	}

	return flags;
}
#endif /* CONFIG_UART_SILABS_EUSART_ASYNC */

static void eusart_isr(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct eusart_config *config = dev->config;
	__maybe_unused uint32_t flags;

	flags = sl_hal_eusart_get_enabled_pending_interrupts(config->eusart);

#ifdef CONFIG_UART_SILABS_EUSART_ASYNC
	flags = eusart_async_isr(dev, flags);
#endif
#ifdef CONFIG_UART_INTERRUPT_DRIVEN
	eusart_irq_isr(dev, flags);
#endif
}

static sl_hal_eusart_parity_t eusart_cfg2ll_parity(enum uart_config_parity parity)
{
	switch (parity) {
	case UART_CFG_PARITY_ODD:
		return SL_HAL_EUSART_ODD_PARITY;
	case UART_CFG_PARITY_EVEN:
		return SL_HAL_EUSART_EVEN_PARITY;
	case UART_CFG_PARITY_NONE:
	default:
		return SL_HAL_EUSART_NO_PARITY;
	}
}

static sl_hal_eusart_stop_bits_t eusart_cfg2ll_stopbits(enum uart_config_stop_bits sb)
{
	switch (sb) {
	case UART_CFG_STOP_BITS_0_5:
		return SL_HAL_EUSART_STOP_BITS_0P5;
	case UART_CFG_STOP_BITS_1:
		return SL_HAL_EUSART_STOP_BITS_1;
	case UART_CFG_STOP_BITS_2:
		return SL_HAL_EUSART_STOP_BITS_2;
	case UART_CFG_STOP_BITS_1_5:
		return SL_HAL_EUSART_STOP_BITS_1P5;
	default:
		return SL_HAL_EUSART_STOP_BITS_1;
	}
}

static sl_hal_eusart_data_bits_t eusart_cfg2ll_databits(enum uart_config_data_bits db)
{
	switch (db) {
	case UART_CFG_DATA_BITS_7:
		return SL_HAL_EUSART_DATA_BITS_7;
	case UART_CFG_DATA_BITS_9:
		return SL_HAL_EUSART_DATA_BITS_9;
	case UART_CFG_DATA_BITS_8:
	default:
		return SL_HAL_EUSART_DATA_BITS_8;
	}
}

static sl_hal_eusart_hw_flow_control_t eusart_cfg2ll_hwctrl(enum uart_config_flow_control fc)
{
	if (fc == UART_CFG_FLOW_CTRL_RTS_CTS) {
		return SL_HAL_EUSART_HW_FLOW_CONTROL_CTS_RTS;
	}

	return SL_HAL_EUSART_HW_FLOW_CONTROL_NONE;
}

static int eusart_oversampling(uint32_t clock_rate, uint32_t baudrate, sl_hal_eusart_ovs_t *ovs)
{
	static const struct {
		uint8_t factor;
		sl_hal_eusart_ovs_t ovs;
	} options[] = {
		{16, SL_HAL_EUSART_OVS_16},
		{8, SL_HAL_EUSART_OVS_8},
		{6, SL_HAL_EUSART_OVS_6},
		{4, SL_HAL_EUSART_OVS_4},
	};

	ARRAY_FOR_EACH(options, i) {
		if (baudrate <= clock_rate / options[i].factor) {
			*ovs = options[i].ovs;
			return 0;
		}
	}

	return -ENOTSUP;
}

static void eusart_configure_peripheral(const struct device *dev, uint32_t clock_rate,
					sl_hal_eusart_ovs_t ovs, bool enable)
{
	sl_hal_eusart_uart_advanced_init_t advanced_init = SL_HAL_EUSART_UART_ADVANCED_INIT_DEFAULT;
	sl_hal_eusart_uart_init_t init = SL_HAL_EUSART_UART_INIT_DEFAULT_HF;
	const struct eusart_config *config = dev->config;
	const struct eusart_data *data = dev->data;

	init.oversampling = ovs;
	init.clock_div = sl_hal_eusart_uart_calculate_clock_div(clock_rate,
								data->uart_cfg.baudrate,
								init.oversampling);
	init.parity = eusart_cfg2ll_parity(data->uart_cfg.parity);
	init.stop_bits = eusart_cfg2ll_stopbits(data->uart_cfg.stop_bits);
	init.data_bits = eusart_cfg2ll_databits(data->uart_cfg.data_bits);
	advanced_init.hw_flow_control_mode = eusart_cfg2ll_hwctrl(data->uart_cfg.flow_ctrl);
	init.advanced_config = &advanced_init;

#if defined(CONFIG_UART_SILABS_EUSART_ASYNC) && defined(EUSART_RXTO)
	advanced_init.rx_timeout = 1;
#endif

	sl_hal_eusart_init_uart_hf(config->eusart, &init);

	if (enable) {
		sl_hal_eusart_enable(config->eusart);
		sl_hal_eusart_enable_tx(config->eusart);
		sl_hal_eusart_enable_rx(config->eusart);
	}
}

#ifdef CONFIG_UART_USE_RUNTIME_CONFIGURE
static int eusart_configure(const struct device *dev, const struct uart_config *cfg)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct eusart_config *config = dev->config;
	struct eusart_data *data = dev->data;
	struct uart_config *uart_cfg = &data->uart_cfg;
	sl_hal_eusart_ovs_t ovs;
	uint32_t clock_rate;
	unsigned int key;
	uint32_t ien;
	int err;

#ifdef CONFIG_UART_SILABS_EUSART_ASYNC
	if (data->dma_rx.enabled || (data->dma_tx.buffer_length > 0U)) {
		return -EBUSY;
	}
#endif

	if (cfg->parity == UART_CFG_PARITY_MARK || cfg->parity == UART_CFG_PARITY_SPACE) {
		return -ENOSYS;
	}

	if (cfg->parity > UART_CFG_PARITY_SPACE) {
		return -EINVAL;
	}

	if (cfg->flow_ctrl == UART_CFG_FLOW_CTRL_DTR_DSR ||
	    cfg->flow_ctrl == UART_CFG_FLOW_CTRL_RS485) {
		return -ENOSYS;
	}

	if (cfg->baudrate == 0) {
		return -EINVAL;
	}

	err = clock_control_get_rate(config->clock_dev, (clock_control_subsys_t)&config->clock_cfg,
				     &clock_rate);
	if (err < 0) {
		return err;
	}

	err = eusart_oversampling(clock_rate, cfg->baudrate, &ovs);
	if (err < 0) {
		return err;
	}

	*uart_cfg = *cfg;

#ifdef CONFIG_UART_INTERRUPT_DRIVEN
	eusart_irq_tx_abort_drain(dev);
#endif

	key = irq_lock();
	ien = config->eusart->IEN;
	config->eusart->IEN = 0;
	irq_unlock(key);

	eusart_configure_peripheral(dev, clock_rate, ovs, true);

	config->eusart->IEN = ien;

	return 0;
};

static int eusart_config_get(const struct device *dev, struct uart_config *cfg)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct eusart_data *data = dev->data;
	struct uart_config *uart_cfg = &data->uart_cfg;

	*cfg = *uart_cfg;

	return 0;
}
#endif /* CONFIG_UART_USE_RUNTIME_CONFIGURE */

static int eusart_init(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	int err;
	const struct eusart_config *config = dev->config;
	const struct eusart_data *data = dev->data;
	sl_hal_eusart_ovs_t ovs;
	uint32_t clock_rate;

	/* The peripheral and gpio clock are already enabled from soc and gpio driver */
	/* Enable EUSART clock */
	err = clock_control_on(config->clock_dev, (clock_control_subsys_t)&config->clock_cfg);
	if (err < 0 && err != -EALREADY) {
		return err;
	}

	err = clock_control_get_rate(config->clock_dev, (clock_control_subsys_t)&config->clock_cfg,
				     &clock_rate);
	if (err < 0) {
		return err;
	}

	err = eusart_oversampling(clock_rate, data->uart_cfg.baudrate, &ovs);
	if (err < 0) {
		return err;
	}

	eusart_configure_peripheral(dev, clock_rate, ovs, false);

	config->irq_config_func(dev);

#ifdef CONFIG_UART_SILABS_EUSART_ASYNC
	err = eusart_async_init(dev);
	if (err < 0) {
		return err;
	}
#endif

#ifdef CONFIG_PM
	eusart_pm_notifier_register(dev);
#endif

	return pm_device_driver_init(dev, eusart_pm_action);
}

static int eusart_pm_action(const struct device *dev, enum pm_device_action action)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	__maybe_unused struct eusart_data *data = dev->data;
	const struct eusart_config *config = dev->config;
	int err;

	if (action == PM_DEVICE_ACTION_RESUME) {
		err = clock_control_on(config->clock_dev,
				       (clock_control_subsys_t)&config->clock_cfg);
		if (err < 0 && err != -EALREADY) {
			return err;
		}

		err = pinctrl_apply_state(config->pcfg, PINCTRL_STATE_DEFAULT);
		if (err < 0) {
			return err;
		}

		sl_hal_eusart_enable(config->eusart);
		sl_hal_eusart_enable_tx(config->eusart);
		sl_hal_eusart_enable_rx(config->eusart);
	} else if (IS_ENABLED(CONFIG_PM_DEVICE) && (action == PM_DEVICE_ACTION_SUSPEND)) {
#ifdef CONFIG_UART_SILABS_EUSART_ASYNC
		/* Entering suspend requires there to be no active asynchronous calls. */
		__ASSERT_NO_MSG(!data->dma_rx.enabled);
		__ASSERT_NO_MSG(!data->dma_tx.enabled);
#endif
#ifdef CONFIG_UART_INTERRUPT_DRIVEN
		eusart_irq_tx_abort_drain(dev);
#endif
		sl_hal_eusart_disable_tx(config->eusart);
		sl_hal_eusart_disable_rx(config->eusart);
		sl_hal_eusart_wait_sync(config->eusart,
					EUSART_SYNCBUSY_RXDIS | EUSART_SYNCBUSY_TXDIS);
		sl_hal_eusart_disable(config->eusart);
		sl_hal_eusart_wait_ready(config->eusart);

		err = clock_control_off(config->clock_dev,
					(clock_control_subsys_t)&config->clock_cfg);
		if (err < 0) {
			return err;
		}

		err = pinctrl_apply_state(config->pcfg, PINCTRL_STATE_SLEEP);
		if (err < 0 && err != -ENOENT) {
			return err;
		}

	} else {
		return -ENOTSUP;
	}

	return 0;
}

static DEVICE_API(uart, eusart_driver_api) = {
	.poll_in = eusart_poll_in,
	.poll_out = eusart_poll_out,
	.err_check = eusart_err_check,
#ifdef CONFIG_UART_USE_RUNTIME_CONFIGURE
	.configure = eusart_configure,
	.config_get = eusart_config_get,
#endif
#ifdef CONFIG_UART_INTERRUPT_DRIVEN
	.fifo_fill = eusart_fifo_fill,
	.fifo_read = eusart_fifo_read,
	.irq_tx_enable = eusart_irq_tx_enable,
	.irq_tx_disable = eusart_irq_tx_disable,
	.irq_tx_complete = eusart_irq_tx_complete,
	.irq_tx_ready = eusart_irq_tx_ready,
	.irq_rx_enable = eusart_irq_rx_enable,
	.irq_rx_disable = eusart_irq_rx_disable,
	.irq_rx_ready = eusart_irq_rx_ready,
	.irq_err_enable = eusart_irq_err_enable,
	.irq_err_disable = eusart_irq_err_disable,
	.irq_is_pending = eusart_irq_is_pending,
	.irq_callback_set = eusart_irq_callback_set,
#endif
#ifdef CONFIG_UART_SILABS_EUSART_ASYNC
	.callback_set = eusart_async_callback_set,
	.tx = eusart_async_tx,
	.tx_abort = eusart_async_tx_abort,
	.rx_enable = eusart_async_rx_enable,
	.rx_disable = eusart_async_rx_disable,
	.rx_buf_rsp = eusart_async_rx_buf_rsp,
#endif
};

#ifdef CONFIG_UART_SILABS_EUSART_ASYNC

#define EUSART_DMA_CHANNEL_INIT(index, dir)                                                        \
	.dma_##dir = {                                                                             \
		.dma_dev = DEVICE_DT_GET(DT_INST_DMAS_CTLR_BY_NAME(index, dir)),                   \
		.dma_cfg = {                                                                       \
			.dma_slot = SILABS_LDMA_REQSEL_TO_SLOT(                                    \
				    DT_INST_DMAS_CELL_BY_NAME(index, dir, slot)),                  \
			.source_data_size = 1,                                                     \
			.dest_data_size = 1,                                                       \
			.source_burst_length = 1,                                                  \
			.dest_burst_length = 1,                                                    \
			.dma_callback = eusart_dma_##dir##_cb,                                     \
		}                                                                                  \
	},
#define EUSART_DMA_CHANNEL(index, dir)                                                             \
	COND_CODE_1(DT_INST_NODE_HAS_PROP(index, dmas),                                            \
		 (EUSART_DMA_CHANNEL_INIT(index, dir)), ())
#else
#define EUSART_DMA_CHANNEL(index, dir)
#endif


#ifdef CONFIG_PM
/* The PM notifier callbacks carry no context, so wrap the common handlers per instance. */
#define SILABS_EUSART_PM_NOTIFIER_DEFINE(idx)                                                      \
	static void eusart_pm_state_entry_##idx(enum pm_state state)                               \
	{                                                                                          \
		eusart_pm_state_entry(DEVICE_DT_INST_GET(idx), state);                             \
	}                                                                                          \
	static void eusart_pm_state_exit_##idx(enum pm_state state)                                \
	{                                                                                          \
		eusart_pm_state_exit(DEVICE_DT_INST_GET(idx), state);                              \
	}
#define SILABS_EUSART_PM_NOTIFIER_INIT(idx)                                                        \
	.pm_notifier = {                                                                           \
		.state_entry = eusart_pm_state_entry_##idx,                                        \
		.state_exit = eusart_pm_state_exit_##idx,                                          \
	},
#else
#define SILABS_EUSART_PM_NOTIFIER_DEFINE(idx)
#define SILABS_EUSART_PM_NOTIFIER_INIT(idx)
#endif

#define SILABS_EUSART_IRQ_HANDLER_FUNC(idx) .irq_config_func = eusart_config_func_##idx,
#define SILABS_EUSART_IRQ_HANDLER(idx)                                                             \
	static void eusart_config_func_##idx(const struct device *dev)                             \
	{                                                                                          \
		IRQ_CONNECT(DT_INST_IRQ_BY_NAME(idx, rx, irq),                                     \
			    DT_INST_IRQ_BY_NAME(idx, rx, priority), eusart_isr,                    \
			    DEVICE_DT_INST_GET(idx), 0);                                           \
		IRQ_CONNECT(DT_INST_IRQ_BY_NAME(idx, tx, irq),                                     \
			    DT_INST_IRQ_BY_NAME(idx, tx, priority), eusart_isr,                    \
			    DEVICE_DT_INST_GET(idx), 0);                                           \
                                                                                                   \
		irq_enable(DT_INST_IRQ_BY_NAME(idx, rx, irq));                                     \
		irq_enable(DT_INST_IRQ_BY_NAME(idx, tx, irq));                                     \
	}

#define SILABS_EUSART_INIT(idx)                                                                    \
	SILABS_EUSART_IRQ_HANDLER(idx);                                                            \
	SILABS_EUSART_PM_NOTIFIER_DEFINE(idx)                                                      \
	PINCTRL_DT_INST_DEFINE(idx);                                                               \
	PM_DEVICE_DT_INST_DEFINE(idx, eusart_pm_action);                                           \
                                                                                                   \
	static const struct eusart_config eusart_cfg_##idx = {                                     \
		.eusart = (EUSART_TypeDef *)DT_INST_REG_ADDR(idx),                                 \
		.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(idx),                                       \
		.clock_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(idx)),                              \
		.clock_cfg = SILABS_DT_INST_CLOCK_CFG(idx),                                        \
		SILABS_EUSART_IRQ_HANDLER_FUNC(idx)                                                \
	};                                                                                         \
                                                                                                   \
	BUILD_ASSERT(DT_INST_PROP(idx, current_speed) > 0, "Baudrate must be nonzero");            \
	static struct eusart_data eusart_data_##idx = {                                            \
		.uart_cfg = {                                                                      \
			.baudrate  = DT_INST_PROP(idx, current_speed),                             \
			.parity    = DT_INST_ENUM_IDX(idx, parity),                                \
			.stop_bits = DT_INST_ENUM_IDX(idx, stop_bits),                             \
			.data_bits = DT_INST_ENUM_IDX(idx, data_bits),                             \
			.flow_ctrl = DT_INST_PROP(idx, hw_flow_control)                            \
						? UART_CFG_FLOW_CTRL_RTS_CTS                       \
						: UART_CFG_FLOW_CTRL_NONE,                         \
		},                                                                                 \
		EUSART_DMA_CHANNEL(idx, rx)                                                        \
		EUSART_DMA_CHANNEL(idx, tx)                                                        \
		SILABS_EUSART_PM_NOTIFIER_INIT(idx)                                                \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(idx, eusart_init, PM_DEVICE_DT_INST_GET(idx), &eusart_data_##idx,    \
			      &eusart_cfg_##idx, PRE_KERNEL_1, CONFIG_SERIAL_INIT_PRIORITY,        \
			      &eusart_driver_api);

DT_INST_FOREACH_STATUS_OKAY(SILABS_EUSART_INIT)

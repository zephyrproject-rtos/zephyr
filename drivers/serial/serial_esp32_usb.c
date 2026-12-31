/*
 * Copyright (c) 2022 Libre Solar Technologies GmbH
 * Copyright (c) 2025 Espressif Systems (Shanghai) Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT espressif_esp32_usb_serial

#include <hal/usb_serial_jtag_ll.h>
#include <soc/soc_caps.h>

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <errno.h>
#include <soc.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/drivers/interrupt_controller/intc_esp32.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/sys/util.h>
#include <esp_attr.h>
#include <esp_rom_serial_output.h>
#include <esp_rom_sys.h>

#if defined(CONFIG_PM) && defined(SOC_USB_SERIAL_JTAG_SUPPORTED) &&                                \
	!defined(SOC_USB_SERIAL_JTAG_SUPPORT_LIGHT_SLEEP)
#define SERIAL_ESP32_USB_PM_LOCK 1
#else
#define SERIAL_ESP32_USB_PM_LOCK 0
#endif

#if defined(CONFIG_UART_INTERRUPT_DRIVEN) || SERIAL_ESP32_USB_PM_LOCK
#define SERIAL_ESP32_USB_HAS_ISR 1
#else
#define SERIAL_ESP32_USB_HAS_ISR 0
#endif

#if SERIAL_ESP32_USB_PM_LOCK
#include <zephyr/pm/pm.h>
#include <zephyr/pm/policy.h>
#include <zephyr/spinlock.h>

/*
 * Hold off disconnect long enough to ride through USB host port resets
 * (50-200 ms of SE0 without SOF frames during enumeration).
 */
#define USBSERIAL_SOF_TIMEOUT_MS 250U
#endif

/*
 * Timeout after which the poll_out function stops waiting for space in the tx fifo.
 *
 * Without this timeout, the function would get stuck forever and block the processor if no host is
 * connected to the USB port.
 *
 * USB full-speed uses a frame rate of 1 ms. Thus, a timeout of 50 ms provides plenty of safety
 * margin even for a loaded bus. This is the same value as used in the ESP-IDF.
 */
#define USBSERIAL_POLL_OUT_TIMEOUT_MS (50U)

struct serial_esp32_usb_config {
	const struct device *clock_dev;
	const clock_control_subsys_t clock_subsys;
	int irq_source;
	int irq_priority;
	int irq_flags;
};

struct serial_esp32_usb_data {
#if defined(CONFIG_UART_INTERRUPT_DRIVEN)
	uart_irq_callback_user_data_t irq_cb;
	void *irq_cb_data;
#endif
#if SERIAL_ESP32_USB_PM_LOCK
	struct k_timer sof_timer;
	struct pm_notifier notifier;
	struct k_spinlock pm_lock;
	uint32_t saved_int_ena;
	bool standby_locked;
#endif
	int64_t last_tx_time;
};

#if SERIAL_ESP32_USB_HAS_ISR
static void serial_esp32_usb_isr(void *arg);
#endif
#if SERIAL_ESP32_USB_PM_LOCK
static void check_usb_sof(struct k_timer *timer);
static void save_usb_int_ena(enum pm_state state);
static void restore_usb_int_ena(enum pm_state state);
#endif

static int serial_esp32_usb_poll_in(const struct device *dev, unsigned char *p_char)
{
	if (!usb_serial_jtag_ll_rxfifo_data_available()) {
		return -1;
	}

	usb_serial_jtag_ll_read_rxfifo(p_char, 1);

	return 0;
}

static void serial_esp32_usb_poll_out(const struct device *dev, unsigned char c)
{
	struct serial_esp32_usb_data *data = dev->data;
	int64_t start_time = k_uptime_get();

	/* WR_DONE is ignored while the host still owns the IN FIFO. It only
	 * recommits data whose commit was dropped by a USB bus reset.
	 */
	if (usb_serial_jtag_ll_txfifo_writable() == 0) {
		usb_serial_jtag_ll_txfifo_flush();
	}

	/*
	 * If there is no USB host connected, this function will busy-wait once for the timeout
	 * period, but return immediately for subsequent calls.
	 */
	do {
		if (usb_serial_jtag_ll_txfifo_writable()) {
			usb_serial_jtag_ll_write_txfifo(&c, 1);
			usb_serial_jtag_ll_txfifo_flush();
			data->last_tx_time = k_uptime_get();
			return;
		}
	} while ((k_uptime_get() - start_time) < USBSERIAL_POLL_OUT_TIMEOUT_MS &&
		 (k_uptime_get() - data->last_tx_time) < USBSERIAL_POLL_OUT_TIMEOUT_MS);
}

static int serial_esp32_usb_err_check(const struct device *dev)
{
	ARG_UNUSED(dev);

	return 0;
}

static int serial_esp32_usb_init(const struct device *dev)
{
	const struct serial_esp32_usb_config *config = dev->config;

	if (!device_is_ready(config->clock_dev)) {
		return -ENODEV;
	}

	int ret = clock_control_on(config->clock_dev, config->clock_subsys);

	if (ret != 0) {
		return ret;
	}

	usb_serial_jtag_ll_phy_enable_pad(true);

#if defined(CONFIG_SOC_SERIES_ESP32C5) || defined(CONFIG_SOC_SERIES_ESP32C61) ||                   \
	defined(CONFIG_SOC_SERIES_ESP32C6) || defined(CONFIG_SOC_SERIES_ESP32H2) ||                \
	defined(CONFIG_SOC_SERIES_ESP32P4) || defined(CONFIG_SOC_SERIES_ESP32S31)
	usb_serial_jtag_ll_phy_set_defaults();
#endif

#if SERIAL_ESP32_USB_PM_LOCK
	struct serial_esp32_usb_data *data = dev->data;

	k_timer_init(&data->sof_timer, check_usb_sof, NULL);
	data->notifier.state_entry = save_usb_int_ena;
	data->notifier.state_exit = restore_usb_int_ena;
	pm_notifier_register(&data->notifier);
#endif

#if SERIAL_ESP32_USB_HAS_ISR
	ret = esp_intr_alloc(config->irq_source,
			     ESP_PRIO_TO_FLAGS(config->irq_priority) |
				     ESP_INT_FLAGS_CHECK(config->irq_flags) | ESP_INTR_FLAG_IRAM,
			     (intr_handler_t)serial_esp32_usb_isr, (void *)dev, NULL);
	if (ret != 0) {
		return ret;
	}

	usb_serial_jtag_ll_clr_intsts_mask(USB_SERIAL_JTAG_INTR_BUS_RESET);
	usb_serial_jtag_ll_ena_intr_mask(USB_SERIAL_JTAG_INTR_BUS_RESET);
#if SERIAL_ESP32_USB_PM_LOCK
	usb_serial_jtag_ll_ena_intr_mask(USB_SERIAL_JTAG_INTR_SOF);
#endif
#endif
	return ret;
}

#ifdef CONFIG_UART_INTERRUPT_DRIVEN

static int serial_esp32_usb_fifo_fill(const struct device *dev, const uint8_t *tx_data, int len)
{
	ARG_UNUSED(dev);

	int ret = usb_serial_jtag_ll_write_txfifo(tx_data, len);

	usb_serial_jtag_ll_txfifo_flush();

	return ret;
}

static int serial_esp32_usb_fifo_read(const struct device *dev, uint8_t *rx_data, const int len)
{
	ARG_UNUSED(dev);

	return usb_serial_jtag_ll_read_rxfifo(rx_data, len);
}

static void serial_esp32_usb_irq_tx_enable(const struct device *dev)
{
	struct serial_esp32_usb_data *data = dev->data;

	usb_serial_jtag_ll_clr_intsts_mask(USB_SERIAL_JTAG_INTR_SERIAL_IN_EMPTY);
	usb_serial_jtag_ll_ena_intr_mask(USB_SERIAL_JTAG_INTR_SERIAL_IN_EMPTY);

	if (data->irq_cb != NULL) {
		unsigned int key = irq_lock();
		data->irq_cb(dev, data->irq_cb_data);
		irq_unlock(key);
	}
}

static void serial_esp32_usb_irq_tx_disable(const struct device *dev)
{
	ARG_UNUSED(dev);

	usb_serial_jtag_ll_disable_intr_mask(USB_SERIAL_JTAG_INTR_SERIAL_IN_EMPTY);
}

static int serial_esp32_usb_irq_tx_ready(const struct device *dev)
{
	ARG_UNUSED(dev);

	return (usb_serial_jtag_ll_txfifo_writable() &&
		usb_serial_jtag_ll_get_intr_ena_status() & USB_SERIAL_JTAG_INTR_SERIAL_IN_EMPTY);
}

static void serial_esp32_usb_irq_rx_enable(const struct device *dev)
{
	struct serial_esp32_usb_data *data = dev->data;
	unsigned int key = irq_lock();

	usb_serial_jtag_ll_clr_intsts_mask(USB_SERIAL_JTAG_INTR_SERIAL_OUT_RECV_PKT);
	usb_serial_jtag_ll_ena_intr_mask(USB_SERIAL_JTAG_INTR_SERIAL_OUT_RECV_PKT);

	if (data->irq_cb != NULL && usb_serial_jtag_ll_rxfifo_data_available() != 0) {
		data->irq_cb(dev, data->irq_cb_data);
	}

	irq_unlock(key);
}

static void serial_esp32_usb_irq_rx_disable(const struct device *dev)
{
	ARG_UNUSED(dev);

	usb_serial_jtag_ll_disable_intr_mask(USB_SERIAL_JTAG_INTR_SERIAL_OUT_RECV_PKT);
}

static int serial_esp32_usb_irq_tx_complete(const struct device *dev)
{
	ARG_UNUSED(dev);

	return usb_serial_jtag_ll_txfifo_writable();
}

static int serial_esp32_usb_irq_rx_ready(const struct device *dev)
{
	ARG_UNUSED(dev);

	return (usb_serial_jtag_ll_rxfifo_data_available() != 0) &&
	       ((usb_serial_jtag_ll_get_intr_ena_status() &
		 USB_SERIAL_JTAG_INTR_SERIAL_OUT_RECV_PKT) != 0U);
}

static void serial_esp32_usb_irq_err_enable(const struct device *dev)
{
	ARG_UNUSED(dev);
}

static void serial_esp32_usb_irq_err_disable(const struct device *dev)
{
	ARG_UNUSED(dev);
}

static int serial_esp32_usb_irq_is_pending(const struct device *dev)
{
	return serial_esp32_usb_irq_rx_ready(dev) || serial_esp32_usb_irq_tx_ready(dev);
}

static void serial_esp32_usb_irq_update(const struct device *dev)
{
	ARG_UNUSED(dev);

	usb_serial_jtag_ll_clr_intsts_mask(USB_SERIAL_JTAG_INTR_SERIAL_OUT_RECV_PKT);
	usb_serial_jtag_ll_clr_intsts_mask(USB_SERIAL_JTAG_INTR_SERIAL_IN_EMPTY);
}

static void serial_esp32_usb_irq_callback_set(const struct device *dev,
					      uart_irq_callback_user_data_t cb, void *cb_data)
{
	struct serial_esp32_usb_data *data = dev->data;

	data->irq_cb_data = cb_data;
	data->irq_cb = cb;
}

#endif /* CONFIG_UART_INTERRUPT_DRIVEN */

#if SERIAL_ESP32_USB_HAS_ISR
static void IRAM_ATTR serial_esp32_usb_isr(void *arg)
{
	const struct device *dev = (const struct device *)arg;
	struct serial_esp32_usb_data *data = dev->data;
	uint32_t uart_intr_status = usb_serial_jtag_ll_get_intsts_mask();

	if (uart_intr_status == 0U) {
		return;
	}
	usb_serial_jtag_ll_clr_intsts_mask(uart_intr_status);

	/* Every bus reset can drop a pending commit. Arm the EP1 IN token
	 * interrupt for one token only: it fires on every host poll once
	 * the port is open, and flushing before the host reads EP1 does
	 * not recover the data.
	 */
	if ((uart_intr_status & USB_SERIAL_JTAG_INTR_BUS_RESET) != 0U) {
		usb_serial_jtag_ll_clr_intsts_mask(USB_SERIAL_JTAG_INTR_TOKEN_REC_IN_EP1);
		usb_serial_jtag_ll_ena_intr_mask(USB_SERIAL_JTAG_INTR_TOKEN_REC_IN_EP1);
	}

	if ((uart_intr_status & USB_SERIAL_JTAG_INTR_TOKEN_REC_IN_EP1) != 0U) {
		usb_serial_jtag_ll_disable_intr_mask(USB_SERIAL_JTAG_INTR_TOKEN_REC_IN_EP1);
		if (usb_serial_jtag_ll_txfifo_writable() == 0) {
			usb_serial_jtag_ll_txfifo_flush();
		}
	}

#if SERIAL_ESP32_USB_PM_LOCK
	/* Kick the timer rather than calling the PM policy from an IRAM ISR,
	 * because the PM subsystem is placed in flash.
	 */
	if ((uart_intr_status &
	     (USB_SERIAL_JTAG_INTR_SOF | USB_SERIAL_JTAG_INTR_BUS_RESET)) != 0U) {
		k_spinlock_key_t key = k_spin_lock(&data->pm_lock);
		k_timeout_t delay =
			data->standby_locked ? K_MSEC(USBSERIAL_SOF_TIMEOUT_MS) : K_NO_WAIT;

		usb_serial_jtag_ll_disable_intr_mask(USB_SERIAL_JTAG_INTR_SOF);
		k_timer_start(&data->sof_timer, delay, K_MSEC(USBSERIAL_SOF_TIMEOUT_MS));
		k_spin_unlock(&data->pm_lock, key);
	}
#endif

#if defined(CONFIG_UART_INTERRUPT_DRIVEN)
	if (((uart_intr_status & ~(uint32_t)USB_SERIAL_JTAG_INTR_SOF) != 0U) &&
	    (data->irq_cb != NULL)) {
		data->irq_cb(dev, data->irq_cb_data);
	}
#endif
}
#endif /* SERIAL_ESP32_USB_HAS_ISR */

static DEVICE_API(uart, serial_esp32_usb_api) = {
	.poll_in = serial_esp32_usb_poll_in,
	.poll_out = serial_esp32_usb_poll_out,
	.err_check = serial_esp32_usb_err_check,
#ifdef CONFIG_UART_INTERRUPT_DRIVEN
	.fifo_fill = serial_esp32_usb_fifo_fill,
	.fifo_read = serial_esp32_usb_fifo_read,
	.irq_tx_enable = serial_esp32_usb_irq_tx_enable,
	.irq_tx_disable = serial_esp32_usb_irq_tx_disable,
	.irq_tx_ready = serial_esp32_usb_irq_tx_ready,
	.irq_rx_enable = serial_esp32_usb_irq_rx_enable,
	.irq_rx_disable = serial_esp32_usb_irq_rx_disable,
	.irq_tx_complete = serial_esp32_usb_irq_tx_complete,
	.irq_rx_ready = serial_esp32_usb_irq_rx_ready,
	.irq_err_enable = serial_esp32_usb_irq_err_enable,
	.irq_err_disable = serial_esp32_usb_irq_err_disable,
	.irq_is_pending = serial_esp32_usb_irq_is_pending,
	.irq_update = serial_esp32_usb_irq_update,
	.irq_callback_set = serial_esp32_usb_irq_callback_set,
#endif /* CONFIG_UART_INTERRUPT_DRIVEN */
};

static const DRAM_ATTR struct serial_esp32_usb_config serial_esp32_usb_cfg = {
	.clock_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(0)),
	.clock_subsys = (clock_control_subsys_t)DT_INST_CLOCKS_CELL(0, offset),
	.irq_source = DT_INST_IRQ_BY_IDX(0, 0, irq),
	.irq_priority = DT_INST_IRQ_BY_IDX(0, 0, priority),
	.irq_flags = DT_INST_IRQ_BY_IDX(0, 0, flags)
};

static struct serial_esp32_usb_data serial_esp32_usb_data_0;

DEVICE_DT_INST_DEFINE(0, serial_esp32_usb_init, NULL, &serial_esp32_usb_data_0,
		      &serial_esp32_usb_cfg, PRE_KERNEL_1,
		      CONFIG_SERIAL_INIT_PRIORITY, &serial_esp32_usb_api);

#if SERIAL_ESP32_USB_PM_LOCK
static void check_usb_sof(struct k_timer *timer)
{
	struct serial_esp32_usb_data *data =
		CONTAINER_OF(timer, struct serial_esp32_usb_data, sof_timer);
	k_spinlock_key_t key = k_spin_lock(&data->pm_lock);

	if (!data->standby_locked) {
		pm_policy_state_lock_get(PM_STATE_STANDBY, PM_ALL_SUBSTATES);
		data->standby_locked = true;
		usb_serial_jtag_ll_clr_intsts_mask(USB_SERIAL_JTAG_INTR_SOF);
	} else if ((usb_serial_jtag_ll_get_intraw_mask() &
		    (uint32_t)USB_SERIAL_JTAG_INTR_SOF) != 0U) {
		usb_serial_jtag_ll_clr_intsts_mask(USB_SERIAL_JTAG_INTR_SOF);
	} else {
		k_timer_stop(&data->sof_timer);
		pm_policy_state_lock_put(PM_STATE_STANDBY, PM_ALL_SUBSTATES);
		data->standby_locked = false;
		usb_serial_jtag_ll_clr_intsts_mask(USB_SERIAL_JTAG_INTR_SOF);
		usb_serial_jtag_ll_ena_intr_mask(USB_SERIAL_JTAG_INTR_SOF);
	}

	k_spin_unlock(&data->pm_lock, key);
}

/* Peripheral power down resets USB_SERIAL_JTAG registers in the TOP domain,
 * wiping the armed SOF and bus-reset interrupt masks across standby.
 */
static void save_usb_int_ena(enum pm_state state)
{
	struct serial_esp32_usb_data *data = &serial_esp32_usb_data_0;
	k_spinlock_key_t key;
	uint32_t int_ena;

	if (state != PM_STATE_STANDBY) {
		return;
	}

	key = k_spin_lock(&data->pm_lock);
	int_ena = usb_serial_jtag_ll_get_intr_ena_status();
	if (int_ena != 0U) {
		data->saved_int_ena = int_ena;
	}
	k_spin_unlock(&data->pm_lock, key);
}

static void restore_usb_int_ena(enum pm_state state)
{
	struct serial_esp32_usb_data *data = &serial_esp32_usb_data_0;
	k_spinlock_key_t key;

	if (state != PM_STATE_STANDBY) {
		return;
	}

	key = k_spin_lock(&data->pm_lock);
	if (usb_serial_jtag_ll_get_intr_ena_status() == 0U) {
		usb_serial_jtag_ll_ena_intr_mask(data->saved_int_ena);
	}
	k_spin_unlock(&data->pm_lock, key);
}
#endif /* SERIAL_ESP32_USB_PM_LOCK */

/*
 * Copyright 2026 Morse Micro
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/logging/log.h>
#include <zephyr/pm/policy.h>

#include <mmfno_datalink.h>
#include <mmfno_slip.h>

#include "morsemicro.h"

#define DT_DRV_COMPAT morsemicro_fno
LOG_MODULE_DECLARE(wifi_morsemicro_fno, CONFIG_WIFI_LOG_LEVEL);

#define FNO_UART_NODE DT_INST_PARENT(0)

#define WAKE_DEFINED DT_ANY_COMPAT_HAS_PROP_STATUS_OKAY(DT_DRV_COMPAT, wake_gpios)
#define BUSY_DEFINED DT_ANY_COMPAT_HAS_PROP_STATUS_OKAY(DT_DRV_COMPAT, busy_gpios)

#if WAKE_DEFINED && !BUSY_DEFINED
#error "morsemicro,fno: wake-gpios is defined without busy. Use a GPIO hog instead"
#elif BUSY_DEFINED && !WAKE_DEFINED
#error "morsemicro,fno: busy-gpios is defined without wake. Both need defining for effect"
#elif WAKE_DEFINED && BUSY_DEFINED
#define POWERSAVE
#define BUSY_WAIT_TIMEOUT_MS (100)
#define WAKE_TO_TX_SETTLE_MS (10)
#define PM_RELEASE_DELAY_MS  (1)

/*
 * Poll interval while waiting for the transmitter to go idle: roughly two byte
 * times at the configured baud. Assumes 8N1 (10 bit times per byte).
 */
#define TX_DRAIN_POLL_US                                                                           \
	(DIV_ROUND_UP(2 * 10 * USEC_PER_SEC, DT_PROP(FNO_UART_NODE, current_speed)))
#endif

#define UART_DATALINK_HDR_LENGTH (1)
#define UART_DATALINK_CRC_LENGTH (2)
#define RESET_HOLD_MS            100
#define AGENT_BOOT_DELAY_MS      1000
#define TX_BUFFER_SIZE           CONFIG_WIFI_MORSEMICRO_FNO_UART_TX_BUFFER_SIZE
#define RX_BUFFER_SIZE           CONFIG_WIFI_MORSEMICRO_FNO_UART_RX_BUFFER_SIZE

struct mmfno_datalink {
	const struct device *uart;
	struct slip_rx_state slip_rx_state;
	mmfno_datalink_rx_buffer_cb_t rx_buffer_callback;
	void *rx_buffer_cb_arg;
#ifdef POWERSAVE
	struct gpio_dt_spec wake;
	struct gpio_dt_spec busy;
	struct gpio_callback busy_cb;
	struct k_sem busy_ack;
	bool wake_asserted;
	bool tx_active;
	unsigned int holds;
	bool pm_locked;
	struct k_timer pm_release_timer;
#endif /* POWERSAVE */
	struct gpio_dt_spec resetn;
	uint8_t tx_buffer[TX_BUFFER_SIZE];
	size_t tx_len;
	size_t tx_pos;
};

static uint8_t slip_rx_buffer[RX_BUFFER_SIZE];

/* One frame in the TX buffer at a time */
static K_MUTEX_DEFINE(tx_mutex);
static K_SEM_DEFINE(tx_done_sem, 0, 1);

static const struct mmbuf_ops mmbuf_heap_ops = {.free_mmbuf = k_free};

static struct mmbuf *morse_mmbuf_alloc_on_heap(uint32_t space_at_start, uint32_t space_at_end)
{
	uint32_t hdr_len = ROUND_UP(sizeof(struct mmbuf), 4);
	uint32_t buf_len = ROUND_UP(space_at_start + space_at_end, 4);
	struct mmbuf *mmbuf = k_calloc(1, hdr_len + buf_len);

	if (mmbuf == NULL) {
		return NULL;
	}

	mmbuf_init(mmbuf, (uint8_t *)mmbuf + hdr_len, buf_len, space_at_start, &mmbuf_heap_ops);
	return mmbuf;
}

static void morse_init_slip_rx_state(struct mmfno_datalink *controller_dl)
{
	controller_dl->slip_rx_state.length = 0;
	controller_dl->slip_rx_state.frame_started = false;
}

static struct mmfno_datalink morse_uart_dl = {
	.uart = DEVICE_DT_GET(FNO_UART_NODE),
#ifdef POWERSAVE
	.wake = GPIO_DT_SPEC_INST_GET(0, wake_gpios),
	.busy = GPIO_DT_SPEC_INST_GET(0, busy_gpios),
#endif
	.resetn = GPIO_DT_SPEC_INST_GET(0, reset_gpios),
};

#ifdef POWERSAVE
static struct k_spinlock ps_lock;

static void morse_ps_pm_release(struct k_timer *timer)
{
	k_spinlock_key_t key = k_spin_lock(&ps_lock);

	ARG_UNUSED(timer);

	if (morse_uart_dl.pm_locked && !morse_uart_dl.wake_asserted) {
		pm_policy_state_lock_put(PM_STATE_SUSPEND_TO_IDLE, PM_ALL_SUBSTATES);
		morse_uart_dl.pm_locked = false;
	}

	k_spin_unlock(&ps_lock, key);
}

static void morse_ps_assert_wake(struct mmfno_datalink *controller_dl)
{
	k_timer_stop(&controller_dl->pm_release_timer);
	if (!controller_dl->pm_locked) {
		pm_policy_state_lock_get(PM_STATE_SUSPEND_TO_IDLE, PM_ALL_SUBSTATES);
		controller_dl->pm_locked = true;
	}

	gpio_pin_set_dt(&controller_dl->wake, 1);
	controller_dl->wake_asserted = true;
}

static void morse_ps_deassert_wake(struct mmfno_datalink *controller_dl)
{
	if (controller_dl->holds != 0U) {
		return;
	}

	gpio_pin_set_dt(&controller_dl->wake, 0);
	controller_dl->wake_asserted = false;
	k_timer_start(&controller_dl->pm_release_timer, K_MSEC(PM_RELEASE_DELAY_MS), K_NO_WAIT);
}

static int morse_ps_prepare_tx(struct mmfno_datalink *controller_dl)
{
	k_spinlock_key_t key = k_spin_lock(&ps_lock);
	bool awake = controller_dl->wake_asserted;

	controller_dl->tx_active = true;
	if (!awake) {
		k_sem_reset(&controller_dl->busy_ack);
		morse_ps_assert_wake(controller_dl);
	}

	k_spin_unlock(&ps_lock, key);

	if (awake) {
		return 0;
	}

	if (gpio_pin_get_dt(&controller_dl->busy) > 0 ||
	    k_sem_take(&controller_dl->busy_ack, K_MSEC(BUSY_WAIT_TIMEOUT_MS)) == 0) {
		/* Allow the chip's UART to settle before transmitting. */
		k_busy_wait(WAKE_TO_TX_SETTLE_MS * USEC_PER_MSEC);
		return 0;
	}

	LOG_ERR("Timed out waiting for chip to assert busy");
	key = k_spin_lock(&ps_lock);
	morse_ps_deassert_wake(controller_dl);
	controller_dl->tx_active = false;
	k_spin_unlock(&ps_lock, key);
	return -ETIMEDOUT;
}

static void morse_ps_finish_tx(struct mmfno_datalink *controller_dl)
{
	k_spinlock_key_t key = k_spin_lock(&ps_lock);

	controller_dl->tx_active = false;
	if (gpio_pin_get_dt(&controller_dl->busy) == 0) {
		morse_ps_deassert_wake(controller_dl);
	}

	k_spin_unlock(&ps_lock, key);
}

static void morse_busy_pin_isr(const struct device *port, struct gpio_callback *cb, uint32_t pins)
{
	k_spinlock_key_t key = k_spin_lock(&ps_lock);

	ARG_UNUSED(port);
	ARG_UNUSED(cb);
	ARG_UNUSED(pins);

	if (gpio_pin_get_dt(&morse_uart_dl.busy) > 0) {
		if (!morse_uart_dl.wake_asserted) {
			morse_ps_assert_wake(&morse_uart_dl);
		}

		k_sem_give(&morse_uart_dl.busy_ack);
	} else if (!morse_uart_dl.tx_active) {
		morse_ps_deassert_wake(&morse_uart_dl);
	}

	k_spin_unlock(&ps_lock, key);
}
#endif

void morse_datalink_hold(void)
{
#ifdef POWERSAVE
	k_spinlock_key_t key = k_spin_lock(&ps_lock);

	morse_uart_dl.holds++;

	k_spin_unlock(&ps_lock, key);
#endif
}

void morse_datalink_release(void)
{
#ifdef POWERSAVE
	k_spinlock_key_t key = k_spin_lock(&ps_lock);

	morse_uart_dl.holds--;
	if (morse_uart_dl.wake_asserted && !morse_uart_dl.tx_active &&
	    gpio_pin_get_dt(&morse_uart_dl.busy) == 0) {
		morse_ps_deassert_wake(&morse_uart_dl);
	}

	k_spin_unlock(&ps_lock, key);
#endif
}

static void morse_process_slip_packet(struct mmfno_datalink *controller_dl)
{
	struct mmbuf *rxbuf = morse_mmbuf_alloc_on_heap(0, controller_dl->slip_rx_state.length);

	if (rxbuf == NULL) {
		LOG_WRN("Dropped a %zu-byte frame: no heap", controller_dl->slip_rx_state.length);
		return;
	}

	mmbuf_append_data(rxbuf, controller_dl->slip_rx_state.buffer,
			  controller_dl->slip_rx_state.length);
	mmbuf_remove_from_start(rxbuf, UART_DATALINK_HDR_LENGTH);
	controller_dl->rx_buffer_callback(controller_dl, controller_dl->rx_buffer_cb_arg, rxbuf);
}

static void morse_uart_irq_handler(const struct device *dev, void *user_data)
{
	uart_irq_update(dev);

	if (uart_irq_rx_ready(dev) != 0) {
		uint8_t c;

		while (uart_fifo_read(dev, &c, 1) != 0) {
			enum slip_rx_status status = slip_rx(&morse_uart_dl.slip_rx_state, c);

			if (status == SLIP_RX_COMPLETE) {
				morse_process_slip_packet(&morse_uart_dl);
				morse_init_slip_rx_state(&morse_uart_dl);
			}
		}
	}

	if (uart_irq_tx_ready(dev) != 0) {
		int filled = uart_fifo_fill(dev, &morse_uart_dl.tx_buffer[morse_uart_dl.tx_pos],
					    morse_uart_dl.tx_len - morse_uart_dl.tx_pos);

		if (filled > 0) {
			morse_uart_dl.tx_pos += filled;
		}

		if (morse_uart_dl.tx_pos >= morse_uart_dl.tx_len) {
			uart_irq_tx_disable(dev);
			morse_uart_dl.tx_len = 0;
			morse_uart_dl.tx_pos = 0;
			k_sem_give(&tx_done_sem);
		}
	}
}

static int morse_slip_tx_handler(uint8_t c, void *arg)
{
	ARG_UNUSED(arg);

	if (morse_uart_dl.tx_len >= sizeof(morse_uart_dl.tx_buffer)) {
		return -1;
	}

	morse_uart_dl.tx_buffer[morse_uart_dl.tx_len++] = c;

	return 0;
}

struct mmbuf *mmfno_datalink_alloc_buffer_for_tx(struct mmfno_datalink *controller_dl,
						 size_t header_size, size_t payload_size)
{
	ARG_UNUSED(controller_dl);

	return morse_mmbuf_alloc_on_heap(header_size + UART_DATALINK_HDR_LENGTH,
					 payload_size + UART_DATALINK_CRC_LENGTH);
}

static int morse_controller_tx_buffer(struct mmfno_datalink *controller_dl, struct mmbuf *buf)
{
	uint16_t payload_len;
	uint16_t caller_len;
	uint8_t hdr = 0;
	int slip_ret;
	int ret;

	k_mutex_lock(&tx_mutex, K_FOREVER);

	morse_uart_dl.tx_len = 0;
	morse_uart_dl.tx_pos = 0;

	/* Only return the size of the data payload being sent, i.e. don't include the header */
	caller_len = (uint16_t)mmbuf_get_data_length(buf);

	mmbuf_prepend_data(buf, &hdr, sizeof(hdr));
	payload_len = (uint16_t)mmbuf_get_data_length(buf);

#ifdef POWERSAVE
	ret = morse_ps_prepare_tx(controller_dl);
	if (ret != 0) {
		goto out;
	}
#endif

	slip_ret = slip_tx(morse_slip_tx_handler, NULL, mmbuf_get_data_start(buf), payload_len);
	if (slip_ret != 0) {
		LOG_ERR("slip_tx failure: %d", slip_ret);
		morse_uart_dl.tx_len = 0;
		ret = -ENOTSUP;
		goto out;
	}

	k_sem_reset(&tx_done_sem);
	uart_irq_tx_enable(morse_uart_dl.uart);
	k_sem_take(&tx_done_sem, K_FOREVER);

#ifdef POWERSAVE
	while (uart_irq_tx_complete(morse_uart_dl.uart) == 0) {
		k_sleep(K_USEC(TX_DRAIN_POLL_US));
	}

	morse_ps_finish_tx(controller_dl);
#endif

	ret = caller_len;

out:
	k_mutex_unlock(&tx_mutex);
	mmbuf_release(buf);
	return ret;
}

int mmfno_datalink_tx_buffer(struct mmfno_datalink *controller_dl, struct mmbuf *buf)
{
	return morse_controller_tx_buffer(controller_dl, buf);
}

void mmfno_datalink_deinit(struct mmfno_datalink *controller_dl)
{
	ARG_UNUSED(controller_dl);
}

struct mmfno_datalink *mmfno_datalink_init(const struct mmfno_datalink_init_args *args)
{
	if (!device_is_ready(morse_uart_dl.uart)) {
		LOG_ERR("UART not ready");
		return NULL;
	}

	morse_uart_dl.rx_buffer_callback = args->rx_callback;
	morse_uart_dl.rx_buffer_cb_arg = args->rx_arg;
	morse_uart_dl.slip_rx_state =
		(struct slip_rx_state)SLIP_RX_STATE_INIT(slip_rx_buffer, sizeof(slip_rx_buffer));

	uart_irq_callback_set(morse_uart_dl.uart, morse_uart_irq_handler);
	uart_irq_rx_enable(morse_uart_dl.uart);
	uart_irq_tx_disable(morse_uart_dl.uart);

#ifdef POWERSAVE
	if (!gpio_is_ready_dt(&morse_uart_dl.wake)) {
		LOG_ERR("wake %s is not ready", morse_uart_dl.wake.port->name);
		return NULL;
	}

	if (gpio_pin_configure_dt(&morse_uart_dl.wake, GPIO_OUTPUT_ACTIVE) != 0) {
		LOG_ERR("wake %s failed to configure", morse_uart_dl.wake.port->name);
		return NULL;
	}

	if (!gpio_is_ready_dt(&morse_uart_dl.busy)) {
		LOG_ERR("busy %s is not ready", morse_uart_dl.busy.port->name);
		return NULL;
	}

	if (gpio_pin_configure_dt(&morse_uart_dl.busy, GPIO_INPUT) != 0) {
		LOG_ERR("busy %s failed to configure", morse_uart_dl.busy.port->name);
		return NULL;
	}

	/* Not a macro because it lives in the morse_uart_dl struct */
	k_sem_init(&morse_uart_dl.busy_ack, 0, 1);
	k_timer_init(&morse_uart_dl.pm_release_timer, morse_ps_pm_release, NULL);

	gpio_init_callback(&morse_uart_dl.busy_cb, morse_busy_pin_isr, BIT(morse_uart_dl.busy.pin));
	if (gpio_add_callback(morse_uart_dl.busy.port, &morse_uart_dl.busy_cb) != 0) {
		LOG_ERR("busy %s failed to add callback", morse_uart_dl.busy.port->name);
		return NULL;
	}

	morse_ps_assert_wake(&morse_uart_dl);
#endif

	if (!gpio_is_ready_dt(&morse_uart_dl.resetn)) {
		LOG_ERR("resetn %s is not ready", morse_uart_dl.resetn.port->name);
		return NULL;
	}

	if (gpio_pin_configure_dt(&morse_uart_dl.resetn, GPIO_OUTPUT_INACTIVE) != 0) {
		LOG_ERR("resetn %s failed to configure", morse_uart_dl.resetn.port->name);
		return NULL;
	}

	return &morse_uart_dl;
}

int morse_datalink_reset(void)
{
#ifdef POWERSAVE
	/* Hold the chip awake through reset and boot. */
	if (gpio_pin_interrupt_configure_dt(&morse_uart_dl.busy, GPIO_INT_DISABLE) != 0) {
		LOG_ERR("busy %s failed to disable interrupt", morse_uart_dl.busy.port->name);
		return -EIO;
	}

	k_spinlock_key_t key = k_spin_lock(&ps_lock);

	morse_ps_assert_wake(&morse_uart_dl);
	k_spin_unlock(&ps_lock, key);
#endif

	if (gpio_pin_set_dt(&morse_uart_dl.resetn, 1) != 0) {
		LOG_ERR("reset %s failed to assert", morse_uart_dl.resetn.port->name);
		return -EIO;
	}
	k_msleep(RESET_HOLD_MS);
	if (gpio_pin_set_dt(&morse_uart_dl.resetn, 0) != 0) {
		LOG_ERR("reset %s failed to deassert", morse_uart_dl.resetn.port->name);
		return -EIO;
	}
	k_msleep(AGENT_BOOT_DELAY_MS);

#ifdef POWERSAVE
	/* Delayed interrupt registration to avoid triggering during init  */
	if (gpio_pin_interrupt_configure_dt(&morse_uart_dl.busy, GPIO_INT_EDGE_BOTH) != 0) {
		LOG_ERR("busy %s failed to configure interrupt", morse_uart_dl.busy.port->name);
		return -EIO;
	}
#endif

	return 0;
}

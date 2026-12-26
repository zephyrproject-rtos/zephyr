/*
 * Copyright 2026 Morse Micro
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/logging/log.h>
#include <zephyr/pm/pm.h>
#include <zephyr/pm/policy.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/ring_buffer.h>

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
#endif

#define UART_DATALINK_HDR_LENGTH (1)
#define UART_DATALINK_CRC_LENGTH (2)
#define RESET_HOLD_MS            100
#define AGENT_BOOT_DELAY_MS      1000
#define TX_BUFFER_SIZE           CONFIG_WIFI_MORSEMICRO_FNO_UART_TX_BUFFER_SIZE
#define RX_BUFFER_SIZE           CONFIG_WIFI_MORSEMICRO_FNO_UART_RX_BUFFER_SIZE
#define FRAME_HDR_SIZE           ROUND_UP(sizeof(struct mmbuf), sizeof(void *))
#define RX_FRAME_DATA_SIZE       ROUND_UP(RX_BUFFER_SIZE, sizeof(void *))
/* SLIP escaping can double a frame on its way into the TX buffer */
#define TX_FRAME_DATA_SIZE       ROUND_UP(TX_BUFFER_SIZE / 2, sizeof(void *))
#define RX_RING_SIZE             CONFIG_WIFI_MORSEMICRO_FNO_UART_RX_RING_SIZE
#define RX_THREAD_STACK_SIZE     CONFIG_WIFI_MORSEMICRO_FNO_UART_RX_THREAD_STACK_SIZE
#define RX_THREAD_PRIO           (MORSEMICRO_WORKQ_PRIO - 1)

struct mmfno_datalink {
	const struct device *uart;
	struct slip_rx_state slip_rx;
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
	bool tx_in_flight;
};

static uint8_t slip_rx_buffer[RX_BUFFER_SIZE];

static uint8_t rx_ring_data[RX_RING_SIZE];
static struct ring_buf rx_ring = RING_BUF_INIT(rx_ring_data, RX_RING_SIZE);
static K_SEM_DEFINE(rx_sem, 0, 1);
static atomic_t rx_lost;
static K_KERNEL_STACK_DEFINE(rx_thread_stack, RX_THREAD_STACK_SIZE);
static struct k_thread rx_thread;

/* One frame in the TX buffer at a time */
static K_MUTEX_DEFINE(tx_mutex);
static K_SEM_DEFINE(tx_done_sem, 0, 1);

K_MEM_SLAB_DEFINE_STATIC(rx_frame_slab, FRAME_HDR_SIZE + RX_FRAME_DATA_SIZE,
			 CONFIG_WIFI_MORSEMICRO_FNO_UART_RX_FRAME_COUNT, sizeof(void *));
K_MEM_SLAB_DEFINE_STATIC(tx_frame_slab, FRAME_HDR_SIZE + TX_FRAME_DATA_SIZE,
			 CONFIG_WIFI_MORSEMICRO_FNO_UART_TX_FRAME_COUNT, sizeof(void *));

/* Guards tx_len, tx_pos and tx_in_flight */
static struct k_spinlock tx_lock;

static void morse_rx_frame_free(void *mmbuf)
{
	k_mem_slab_free(&rx_frame_slab, mmbuf);
}

static void morse_tx_frame_free(void *mmbuf)
{
	k_mem_slab_free(&tx_frame_slab, mmbuf);
}

static const struct mmbuf_ops rx_frame_ops = {.free_mmbuf = morse_rx_frame_free};
static const struct mmbuf_ops tx_frame_ops = {.free_mmbuf = morse_tx_frame_free};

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
static bool s2ram_resuming;

static void morse_pm_lock(void)
{
	pm_policy_state_lock_get(PM_STATE_SUSPEND_TO_IDLE, PM_ALL_SUBSTATES);
	if (IS_ENABLED(CONFIG_PM_S2RAM)) {
		pm_policy_state_lock_get(PM_STATE_SUSPEND_TO_RAM, PM_ALL_SUBSTATES);
	}
}

static void morse_pm_unlock(void)
{
	pm_policy_state_lock_put(PM_STATE_SUSPEND_TO_IDLE, PM_ALL_SUBSTATES);
	if (IS_ENABLED(CONFIG_PM_S2RAM)) {
		pm_policy_state_lock_put(PM_STATE_SUSPEND_TO_RAM, PM_ALL_SUBSTATES);
	}
}

static void morse_ps_pm_release(struct k_timer *timer)
{
	k_spinlock_key_t key = k_spin_lock(&ps_lock);

	ARG_UNUSED(timer);

	if (morse_uart_dl.pm_locked && !morse_uart_dl.wake_asserted) {
		morse_pm_unlock();
		morse_uart_dl.pm_locked = false;
	}

	k_spin_unlock(&ps_lock, key);
}

static void morse_ps_assert_wake(struct mmfno_datalink *controller_dl)
{
	k_timer_stop(&controller_dl->pm_release_timer);
	if (!controller_dl->pm_locked) {
		morse_pm_lock();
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
		k_msleep(WAKE_TO_TX_SETTLE_MS);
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

static void morse_ps_busy_update(void)
{
	k_spinlock_key_t key = k_spin_lock(&ps_lock);

	if (gpio_pin_get_dt(&morse_uart_dl.busy) > 0) {
		if (!morse_uart_dl.wake_asserted &&
		    !(IS_ENABLED(CONFIG_PM_S2RAM) && s2ram_resuming)) {
			morse_ps_assert_wake(&morse_uart_dl);
		}

		k_sem_give(&morse_uart_dl.busy_ack);
	} else if (!morse_uart_dl.tx_active) {
		morse_ps_deassert_wake(&morse_uart_dl);
	}

	k_spin_unlock(&ps_lock, key);
}

static void morse_busy_pin_isr(const struct device *port, struct gpio_callback *cb, uint32_t pins)
{
	ARG_UNUSED(port);
	ARG_UNUSED(cb);
	ARG_UNUSED(pins);

	morse_ps_busy_update();
}
#endif

#ifdef CONFIG_PM_S2RAM
#ifdef POWERSAVE
static void morse_s2ram_entry(enum pm_state state)
{
	if (state == PM_STATE_SUSPEND_TO_RAM) {
		s2ram_resuming = true;
	}
}
#endif

static void morse_s2ram_exit(enum pm_state state)
{
	if (state != PM_STATE_SUSPEND_TO_RAM) {
		return;
	}

	if (gpio_pin_configure_dt(&morse_uart_dl.resetn, GPIO_OUTPUT_INACTIVE) != 0) {
		LOG_ERR("resetn %s failed to restore", morse_uart_dl.resetn.port->name);
	}
	uart_irq_rx_enable(morse_uart_dl.uart);

#ifdef POWERSAVE
	k_spinlock_key_t key = k_spin_lock(&ps_lock);
	int ret;

	ret = gpio_pin_configure_dt(&morse_uart_dl.wake, morse_uart_dl.wake_asserted
								 ? GPIO_OUTPUT_ACTIVE
								 : GPIO_OUTPUT_INACTIVE);
	s2ram_resuming = false;
	k_spin_unlock(&ps_lock, key);
	if (ret != 0) {
		LOG_ERR("wake %s failed to restore", morse_uart_dl.wake.port->name);
	}

	if (gpio_pin_configure_dt(&morse_uart_dl.busy, GPIO_INPUT) != 0 ||
	    gpio_pin_interrupt_configure_dt(&morse_uart_dl.busy, GPIO_INT_EDGE_BOTH) != 0) {
		LOG_ERR("busy %s failed to restore", morse_uart_dl.busy.port->name);
	}

	morse_ps_busy_update();
#endif
}

static struct pm_notifier morse_s2ram_notifier = {
#ifdef POWERSAVE
	.state_entry = morse_s2ram_entry,
#endif
	.state_exit = morse_s2ram_exit,
};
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
	struct mmbuf *rxbuf;
	int ret;

	ret = k_mem_slab_alloc(&rx_frame_slab, (void **)&rxbuf, K_NO_WAIT);
	if (ret != 0) {
		LOG_WRN("Dropped a %zu-byte frame: no RX buffer", controller_dl->slip_rx.length);
		return;
	}

	mmbuf_init(rxbuf, (uint8_t *)rxbuf + FRAME_HDR_SIZE, RX_FRAME_DATA_SIZE, 0, &rx_frame_ops);
	mmbuf_append_data(rxbuf, controller_dl->slip_rx.buffer, controller_dl->slip_rx.length);
	mmbuf_remove_from_start(rxbuf, UART_DATALINK_HDR_LENGTH);
	controller_dl->rx_buffer_callback(controller_dl, controller_dl->rx_buffer_cb_arg, rxbuf);
}

static void morse_uart_rx_decode(const uint8_t *data, uint32_t len)
{
	for (uint32_t i = 0U; i < len; i++) {
		if (slip_rx(&morse_uart_dl.slip_rx, data[i]) == SLIP_RX_COMPLETE) {
			morse_process_slip_packet(&morse_uart_dl);
			slip_rx_state_reinit(&morse_uart_dl.slip_rx, slip_rx_buffer,
					     sizeof(slip_rx_buffer));
		}
	}
}

static void morse_uart_rx_drain(void)
{
	uint8_t *data;
	uint32_t len;

	while ((len = ring_buf_get_ptr(&rx_ring, &data, 0)) > 0U) {
		morse_uart_rx_decode(data, len);
		ring_buf_consume(&rx_ring, len);
	}
}

static void morse_uart_rx_resync(void)
{
	atomic_val_t lost;

	morse_uart_rx_drain();
	slip_rx_state_reinit(&morse_uart_dl.slip_rx, slip_rx_buffer, sizeof(slip_rx_buffer));
	lost = atomic_clear(&rx_lost);
	LOG_WRN("Lost %ld received bytes: RX ring full", (long)lost);
}

static void morse_uart_rx_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	while (true) {
		k_sem_take(&rx_sem, K_FOREVER);
		morse_uart_rx_drain();
		if (atomic_get(&rx_lost) != 0) {
			morse_uart_rx_resync();
		}
	}
}

static bool morse_uart_rx_fifo_discard(const struct device *dev)
{
	uint8_t scratch[16];
	int len;

	len = uart_fifo_read(dev, scratch, sizeof(scratch));
	if (len <= 0) {
		return false;
	}

	atomic_add(&rx_lost, len);
	return true;
}

static void morse_uart_rx_fifo_read(const struct device *dev)
{
	while (true) {
		uint8_t *data;
		uint32_t space;
		int len;

		/* Only push in-order bytes into the ring buffer */
		if (atomic_get(&rx_lost) != 0) {
			if (!morse_uart_rx_fifo_discard(dev)) {
				return;
			}

			continue;
		}

		space = ring_buf_put_ptr(&rx_ring, &data, 0);
		if (space == 0U) {
			if (!morse_uart_rx_fifo_discard(dev)) {
				return;
			}

			continue;
		}

		len = uart_fifo_read(dev, data, (int)space);
		if (len <= 0) {
			return;
		}

		ring_buf_commit(&rx_ring, len);
	}
}

static void morse_uart_tx_fifo_fill(const struct device *dev)
{
	k_spinlock_key_t key = k_spin_lock(&tx_lock);

	/* Also runs on RX interrupts. Guard against transmitting incomplete frames */
	if (!morse_uart_dl.tx_in_flight) {
		k_spin_unlock(&tx_lock, key);
		return;
	}

	if (morse_uart_dl.tx_pos < morse_uart_dl.tx_len) {
		int filled = uart_fifo_fill(dev, &morse_uart_dl.tx_buffer[morse_uart_dl.tx_pos],
					    morse_uart_dl.tx_len - morse_uart_dl.tx_pos);

		if (filled > 0) {
			morse_uart_dl.tx_pos += filled;
		}
	}

	if (morse_uart_dl.tx_pos >= morse_uart_dl.tx_len && uart_irq_tx_complete(dev) != 0) {
		uart_irq_tx_disable(dev);
		morse_uart_dl.tx_in_flight = false;
		k_sem_give(&tx_done_sem);
	}

	k_spin_unlock(&tx_lock, key);
}

static void morse_uart_irq_handler(const struct device *dev, void *user_data)
{
	ARG_UNUSED(user_data);

	uart_irq_update(dev);

	if (uart_irq_rx_ready(dev) != 0) {
		morse_uart_rx_fifo_read(dev);
		k_sem_give(&rx_sem);
	}

	if (uart_irq_tx_ready(dev) != 0) {
		morse_uart_tx_fifo_fill(dev);
	}
}

static int morse_slip_tx_handler(uint8_t c, void *arg)
{
	size_t *len = arg;

	if (*len >= sizeof(morse_uart_dl.tx_buffer)) {
		return -1;
	}

	morse_uart_dl.tx_buffer[(*len)++] = c;

	return 0;
}

struct mmbuf *mmfno_datalink_alloc_buffer_for_tx(struct mmfno_datalink *controller_dl,
						 size_t header_size, size_t payload_size)
{
	size_t space_at_start = header_size + UART_DATALINK_HDR_LENGTH;
	size_t frame_len = space_at_start + payload_size + UART_DATALINK_CRC_LENGTH;
	struct mmbuf *buf;

	ARG_UNUSED(controller_dl);

	if (frame_len > TX_FRAME_DATA_SIZE) {
		LOG_ERR("A %zu-byte TX frame exceeds %zu bytes", frame_len,
			(size_t)TX_FRAME_DATA_SIZE);
		return NULL;
	}

	if (k_mem_slab_alloc(&tx_frame_slab, (void **)&buf, K_NO_WAIT) != 0) {
		LOG_WRN("No TX buffer for a %zu-byte frame", frame_len);
		return NULL;
	}

	memset((uint8_t *)buf + FRAME_HDR_SIZE, 0, TX_FRAME_DATA_SIZE);
	mmbuf_init(buf, (uint8_t *)buf + FRAME_HDR_SIZE, TX_FRAME_DATA_SIZE, space_at_start,
		   &tx_frame_ops);
	return buf;
}

static int morse_controller_tx_buffer(struct mmfno_datalink *controller_dl, struct mmbuf *buf)
{
	uint16_t payload_len;
	uint16_t caller_len;
	k_spinlock_key_t key;
	size_t tx_len = 0;
	uint8_t hdr = 0;
	int slip_ret;
	int ret;

	k_mutex_lock(&tx_mutex, K_FOREVER);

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

	slip_ret = slip_tx(morse_slip_tx_handler, &tx_len, mmbuf_get_data_start(buf), payload_len);
	if (slip_ret != 0) {
		LOG_ERR("slip_tx failure: %d", slip_ret);
		ret = -ENOTSUP;
		goto out;
	}

	k_sem_reset(&tx_done_sem);

	key = k_spin_lock(&tx_lock);
	morse_uart_dl.tx_len = tx_len;
	morse_uart_dl.tx_pos = 0;
	morse_uart_dl.tx_in_flight = true;
	k_spin_unlock(&tx_lock, key);

	uart_irq_tx_enable(morse_uart_dl.uart);
	k_sem_take(&tx_done_sem, K_FOREVER);

#ifdef POWERSAVE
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
	morse_uart_dl.slip_rx =
		(struct slip_rx_state)SLIP_RX_STATE_INIT(slip_rx_buffer, sizeof(slip_rx_buffer));

	k_thread_create(&rx_thread, rx_thread_stack, K_KERNEL_STACK_SIZEOF(rx_thread_stack),
			morse_uart_rx_thread, NULL, NULL, NULL, RX_THREAD_PRIO, 0, K_NO_WAIT);
	k_thread_name_set(&rx_thread, "morse_uart_rx");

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

#ifdef CONFIG_PM_S2RAM
	pm_notifier_register(&morse_s2ram_notifier);
#endif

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

/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/drivers/virtio/virtqueue.h>
#include <zephyr/irq_offload.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/printk.h>
#include <zephyr/ztest.h>

#include "virtio_isr.h"

#define CONSOLE_NODE  DT_CHOSEN(zephyr_console)
#define CONSOLE_TX_VQ 1U

static const struct device *const console = DEVICE_DT_GET(CONSOLE_NODE);
static struct virtq *tx_vq;

#ifdef CONFIG_UART_VIRTIO_CONSOLE_F_MULTIPORT
static atomic_t first_port_sent;
static atomic_t no_port_complete;

static void send_on_first_port(const struct device *dev, void *user_data)
{
	static const uint8_t byte = 'P';

	ARG_UNUSED(user_data);
	uart_irq_update(dev);
	int ready = uart_irq_tx_ready(dev);

	if (ready == 0) {
		(void)atomic_set(&no_port_complete, uart_irq_tx_complete(dev));
		return;
	}
	if (ready > 0) {
		/* A later data completion must not mask a missing port notification. */
		if (tx_vq->avail->idx == 0U) {
			(void)atomic_set(&first_port_sent, uart_fifo_fill(dev, &byte, 1));
		}
		uart_irq_tx_disable(dev);
	}
}
#endif

/* Observe the static TX queue without exposing console internals to the test. */
void __wrap_virtio_isr(const struct device *dev, uint8_t status, struct virtq *vqs, uint16_t count)
{
	if ((tx_vq == NULL) && (dev == DEVICE_DT_GET(DT_PARENT(CONSOLE_NODE))) &&
	    (count > CONSOLE_TX_VQ)) {
		tx_vq = &vqs[CONSOLE_TX_VQ];
#ifdef CONFIG_UART_VIRTIO_CONSOLE_F_MULTIPORT
		/* Enable TX before the ISR processes the first port announcement. */
		if (uart_irq_callback_user_data_set(console, send_on_first_port, NULL) == 0) {
			uart_irq_tx_enable(console);
		}
#endif
	}
	__real_virtio_isr(dev, status, vqs, count);
}

static void capture_queue(const void *arg)
{
	virtio_pci_isr(arg);
}

static void *suite_setup(void)
{
	zassert_true(device_is_ready(console));
	irq_offload(capture_queue, DEVICE_DT_GET(DT_PARENT(CONSOLE_NODE)));
	zassert_not_null(tx_vq);
#ifdef CONFIG_UART_VIRTIO_CONSOLE_F_MULTIPORT
	/*
	 * The port announcement may arrive in a later interrupt. Check the result
	 * in the test so a timeout still allows callback cleanup.
	 */
	(void)WAIT_FOR(atomic_get(&first_port_sent) == 1, 1000000U, k_sleep(K_MSEC(1)));
	uart_irq_tx_disable(console);
	zassert_ok(uart_irq_callback_user_data_set(console, NULL, NULL));
#endif
	return NULL;
}

#ifdef CONFIG_UART_VIRTIO_CONSOLE_F_MULTIPORT
ZTEST(uart_virtio_console, test_tx_enabled_before_first_port)
{
	zassert_equal(atomic_get(&no_port_complete), 1, "TX should be idle before the first port");
	zassert_equal(atomic_get(&first_port_sent), 1, "first port did not wake the TX client");
}
#endif

static uint16_t submitted(void)
{
	return sys_le16_to_cpu(tx_vq->avail->idx);
}

static uint16_t completed(void)
{
	const volatile struct virtq_used *used = tx_vq->used;
	uint16_t used_idx = used->idx;

	return sys_le16_to_cpu(used_idx);
}

static bool wait_for_tx_drain(void)
{
	return WAIT_FOR(completed() == submitted(), 1000000U, k_sleep(K_MSEC(1)));
}

static void wait_tx_idle(void)
{
	zassert_true(wait_for_tx_drain(), "TX did not drain");
}

static void send_from_isr(const void *arg)
{
	ARG_UNUSED(arg);
	uart_poll_out(console, 'A');
	uart_poll_out(console, 'B');
}

ZTEST(uart_virtio_console, test_back_to_back_isr_output)
{
	wait_tx_idle();
	uint16_t before = submitted();

	irq_offload(send_from_isr, NULL);
	uint16_t sent = (uint16_t)(submitted() - before);

	/* The second byte can be accepted if the device has already returned the first. */
	zassert_true((sent == 1U) || (sent == 2U));
}

/* Simulate a busy queue without writing to the device-owned ring. */
static struct virtq_used *hold_tx(struct virtq_used *busy)
{
	struct virtq_used *used = tx_vq->used;

	wait_tx_idle();
	busy->idx = sys_cpu_to_le16((uint16_t)(submitted() - 1U));
	tx_vq->used = busy;
	return used;
}

ZTEST(uart_virtio_console, test_busy_tx_from_isr)
{
	struct virtq_used busy = {0};
	struct virtq_used *used = hold_tx(&busy);
	uint16_t before = submitted();

	irq_offload(send_from_isr, NULL);
	tx_vq->used = used;
	zassert_equal(submitted(), before, "ISR published to a busy queue");
	uart_poll_out(console, 'C');
	zassert_equal(submitted(), (uint16_t)(before + 1U));
}

static int fifo_ready;
static int fifo_complete;
static int fifo_accepted;

static void fill_fifo_from_isr(const void *arg)
{
	static const uint8_t bytes[] = {'A', 'B'};

	ARG_UNUSED(arg);
	uart_irq_update(console);
	fifo_ready = uart_irq_tx_ready(console);
	fifo_complete = uart_irq_tx_complete(console);
	fifo_accepted = uart_fifo_fill(console, bytes, sizeof(bytes));
}

ZTEST(uart_virtio_console, test_fifo_fill_counts_submitted_bytes)
{
	struct virtq_used busy = {0};
	struct virtq_used *used = hold_tx(&busy);
	uint16_t before = submitted();

	uart_irq_tx_enable(console);
	irq_offload(fill_fifo_from_isr, NULL);
	int busy_ready = fifo_ready;
	int busy_complete = fifo_complete;
	int busy_accepted = fifo_accepted;
	uint16_t after_busy = submitted();

	/* Release one slot and withhold the next completion. */
	busy.idx = sys_cpu_to_le16(before);
	irq_offload(fill_fifo_from_isr, NULL);
	tx_vq->used = used;
	uart_irq_tx_disable(console);

	zassert_equal(busy_accepted, 0);
	zassert_equal(after_busy, before);
	zassert_equal(busy_ready, 0);
	zassert_equal(busy_complete, 0);
	zassert_true(fifo_ready > 0);
	zassert_equal(fifo_complete, 1);
	zassert_equal(fifo_accepted, 1);
	zassert_equal(submitted(), (uint16_t)(before + 1U));
}

struct tx_client {
	struct k_sem drained;
	atomic_t callbacks;
	size_t sent;
	int first_fill;
	bool outside_isr;
};

static void drain_tx_fifo(const struct device *dev, void *user_data)
{
	static const uint8_t msg[] = "hello";
	struct tx_client *client = user_data;
	size_t remaining = sizeof(msg) - 1U - client->sent;

	(void)atomic_inc(&client->callbacks);
	if (!k_is_in_isr()) {
		client->outside_isr = true;
		k_sem_give(&client->drained);
		return;
	}

	uart_irq_update(dev);
	if ((uart_irq_is_pending(dev) <= 0) || (uart_irq_tx_ready(dev) <= 0)) {
		return;
	}

	/* Like the shell backend, disable TX only on the next empty callback. */
	if (remaining == 0U) {
		uart_irq_tx_disable(dev);
		k_sem_give(&client->drained);
		return;
	}

	int sent = uart_fifo_fill(dev, &msg[client->sent], (int)remaining);

	if (atomic_get(&client->callbacks) == 1) {
		client->first_fill = sent;
	}
	if (sent > 0) {
		client->sent += (size_t)sent;
	}
}

static void start_short_write_from_isr(const void *arg)
{
	struct virtq_used busy = {0};
	struct virtq_used *used = tx_vq->used;
	unsigned int key = irq_lock();

	ARG_UNUSED(arg);
	/* Force the initial five-byte fill to stop after one byte. */
	busy.idx = tx_vq->avail->idx;
	tx_vq->used = &busy;
	uart_irq_tx_enable(console);
	tx_vq->used = used;
	irq_unlock(key);
}

ZTEST(uart_virtio_console, test_tx_irq_resumes_short_write)
{
	struct tx_client client = {0};
	bool idle = false;

	wait_tx_idle();
	uint16_t before = submitted();

	zassert_ok(k_sem_init(&client.drained, 0, 1));
	zassert_ok(uart_irq_callback_user_data_set(console, drain_tx_fifo, &client));
	irq_offload(start_short_write_from_isr, NULL);

	int ret = k_sem_take(&client.drained, K_SECONDS(1));
	uint16_t after = submitted();
	atomic_val_t callbacks = atomic_get(&client.callbacks);

	/* A polled write after the empty callback must not re-enter the client. */
	if ((ret == 0) && !client.outside_isr) {
		uart_poll_out(console, '!');
		idle = wait_for_tx_drain();
		if (idle) {
			irq_offload(capture_queue, DEVICE_DT_GET(DT_PARENT(CONSOLE_NODE)));
		}
	}

	uart_irq_tx_disable(console);
	zassert_ok(uart_irq_callback_user_data_set(console, NULL, NULL));
	zassert_false(client.outside_isr, "TX callback ran outside ISR context");
	zassert_equal(client.first_fill, 1);
	zassert_ok(ret, "no TX callback after short write");
	zassert_true(idle, "TX did not drain");
	zassert_equal(client.sent, 5U);
	zassert_equal(after, (uint16_t)(before + 5U));
	zassert_equal(atomic_get(&client.callbacks), callbacks, "TX callback after disable");
}

static void release_tx(struct k_timer *timer)
{
	volatile struct virtq_used *busy = k_timer_user_data_get(timer);

	busy->idx = tx_vq->avail->idx;
}

ZTEST(uart_virtio_console, test_thread_waits_for_tx)
{
	struct virtq_used busy = {0};
	struct k_timer timer;
	struct virtq_used *used = hold_tx(&busy);
	uint16_t before = submitted();

	k_timer_init(&timer, release_tx, NULL);
	k_timer_user_data_set(&timer, &busy);
	k_timer_start(&timer, K_MSEC(5), K_NO_WAIT);
	uart_poll_out(console, 'T');
	k_timer_stop(&timer);
	bool released = completed() == before;

	tx_vq->used = used;
	zassert_true(released, "poll_out returned before the timer released TX");
	zassert_equal(submitted(), (uint16_t)(before + 1U));
}

ZTEST(uart_virtio_console, test_poll_out_with_irqs_locked)
{
	wait_tx_idle();
	uint16_t before = submitted();
	unsigned int key = irq_lock();

	uart_poll_out(console, 'A');
	uart_poll_out(console, 'B');
	irq_unlock(key);
	zassert_equal(submitted(), (uint16_t)(before + 2U));
}

ZTEST(uart_virtio_console, test_poll_out_with_sched_lock)
{
	wait_tx_idle();
	uint16_t before = submitted();

	k_sched_lock();
	uart_poll_out(console, 'A');
	uart_poll_out(console, 'B');
	k_sched_unlock();
	zassert_equal(submitted(), (uint16_t)(before + 2U));
}

ZTEST(uart_virtio_console, test_printk_submits_all_characters)
{
	wait_tx_idle();
	uint16_t before = submitted();

	printk("AB");
	zassert_equal(submitted(), (uint16_t)(before + 2U));
}

ZTEST_SUITE(uart_virtio_console, NULL, suite_setup, NULL, NULL, NULL);

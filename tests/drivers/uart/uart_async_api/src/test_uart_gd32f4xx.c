/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/irq.h>

#include "test_uart.h"

#if DT_NODE_HAS_COMPAT(UART_NODE, gd_gd32_usart) && DT_DMAS_HAS_NAME(UART_NODE, rx)
#define RX_DMA_CHANNEL DT_DMAS_CELL_BY_NAME(UART_NODE, rx, channel)
#define RX_DMA_IRQ     DT_IRQ_BY_IDX(DT_DMAS_CTLR_BY_NAME(UART_NODE, rx), RX_DMA_CHANNEL, irq)

static uint8_t first[2];
static uint8_t second[2];
static K_SEM_DEFINE(tail_ready, 0, 1);

static void rx_callback(const struct device *dev, struct uart_event *evt, void *user_data)
{
	if (evt->type == UART_RX_RDY && evt->data.rx.buf == second &&
	    evt->data.rx.offset == 0U && evt->data.rx.len == 1U) {
		k_sem_give(&tail_ready);
	}
}

ZTEST(uart_async_gd32f4xx, test_idle_before_dma_handoff)
{
	const struct device *dev = DEVICE_DT_GET(UART_NODE);
	const uint8_t tx[] = {0x31, 0x32, 0x33};
	int ret;

	k_sem_reset(&tail_ready);
	zassert_ok(uart_callback_set(dev, rx_callback, NULL));
	zassert_ok(uart_rx_enable(dev, first, sizeof(first), USEC_PER_MSEC));
	zassert_ok(uart_rx_buf_rsp(dev, second, sizeof(second)));

	/* Let IDLE fire with the last byte pending while the first DMA buffer is full. */
	irq_disable(RX_DMA_IRQ);
	for (size_t i = 0U; i < ARRAY_SIZE(tx); i++) {
		uart_poll_out(dev, tx[i]);
	}
	k_msleep(10);
	irq_enable(RX_DMA_IRQ);

	ret = k_sem_take(&tail_ready, K_MSEC(100));
	zassert_ok(uart_rx_disable(dev));
	zassert_ok(ret, "Timed out waiting for the byte after handoff");
	zassert_mem_equal(first, tx, sizeof(first));
	zassert_equal(second[0], tx[2]);
}

ZTEST_SUITE(uart_async_gd32f4xx, NULL, NULL, NULL, NULL, NULL);
#endif

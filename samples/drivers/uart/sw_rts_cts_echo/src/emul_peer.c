/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Peer for boards where the flow-controlled UART sits on an emulated UART,
 * such as native_sim. It sends lines faster than the echo bot processes them,
 * but only while RTS is asserted, as a peer with hardware flow control would,
 * and checks that every line comes back.
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/gpio/gpio_emul.h>
#include <zephyr/drivers/serial/uart_emul.h>
#include <zephyr/sys/printk.h>

#include <stdio.h>
#include <string.h>

#define UART_NODE DT_NODELABEL(sw_rts_cts_uart)

BUILD_ASSERT(DT_NODE_HAS_COMPAT(DT_PARENT(UART_NODE), zephyr_uart_emul),
	     "The emulated peer needs sw_rts_cts_uart on a zephyr,uart-emul parent");

#define LINE_COUNT      24U
#define LINE_SIZE       32U
#define ECHO_TIMEOUT_MS 10000

static const struct device *const parent = DEVICE_DT_GET(DT_PARENT(UART_NODE));
static const struct gpio_dt_spec rts = GPIO_DT_SPEC_GET(UART_NODE, rts_gpios);

static char echo_line[LINE_SIZE + 8U];
static size_t echo_pos;
static uint32_t echo_count;
static uint32_t echo_errors;

/* RTS is active low: a low level on the wire means the echo bot accepts data */
static bool rts_asserted(void)
{
	return gpio_emul_output_get_dt(&rts) == 0;
}

static void make_line(uint32_t n, char *buf, size_t size)
{
	(void)snprintf(buf, size, "Message %02u from the peer", n);
}

/* Collect what the echo bot sent and check the echoed lines */
static void drain_tx(void)
{
	uint8_t c;

	while (uart_emul_get_tx_data(parent, &c, 1) == 1U) {
		if ((c == '\r') || (c == '\n')) {
			char expected[LINE_SIZE + 8U];
			char line[LINE_SIZE];

			echo_line[echo_pos] = '\0';
			echo_pos = 0U;

			if (strncmp(echo_line, "Echo: ", 6) != 0) {
				continue;
			}

			make_line(echo_count, line, sizeof(line));
			(void)snprintf(expected, sizeof(expected), "Echo: %s", line);
			if (strcmp(echo_line, expected) != 0) {
				printk("peer: unexpected echo \"%s\"\n", echo_line);
				echo_errors++;
			}
			echo_count++;
		} else if (echo_pos < (sizeof(echo_line) - 1U)) {
			echo_line[echo_pos++] = (char)c;
		} else {
			/* Overlong line, reported as unexpected when it ends */
		}
	}
}

static void peer_thread(void *p1, void *p2, void *p3)
{
	char line[LINE_SIZE];
	uint32_t pauses = 0U;
	int64_t deadline;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	if (!device_is_ready(parent) || !gpio_is_ready_dt(&rts)) {
		printk("peer: devices not ready\n");
		return;
	}

	printk("peer: sending %u lines\n", LINE_COUNT);

	for (uint32_t i = 0U; i < LINE_COUNT; i++) {
		size_t len;

		if (!rts_asserted()) {
			printk("peer: RTS deasserted before line %u, waiting\n", i);
			pauses++;
			while (!rts_asserted()) {
				drain_tx();
				k_msleep(1);
			}
			printk("peer: RTS asserted, resuming\n");
		}

		make_line(i, line, sizeof(line));
		len = strlen(line);
		line[len++] = '\n';

		if (uart_emul_put_rx_data(parent, (const uint8_t *)line, len) != len) {
			printk("peer: emulated UART RX FIFO overflowed\n");
		}

		drain_tx();
		k_msleep(1);
	}

	deadline = k_uptime_get() + ECHO_TIMEOUT_MS;
	while ((echo_count < LINE_COUNT) && (k_uptime_get() < deadline)) {
		drain_tx();
		k_msleep(10);
	}

	printk("peer: %u of %u lines echoed, %u errors, paused %u times by RTS\n", echo_count,
	       LINE_COUNT, echo_errors, pauses);
}

K_THREAD_DEFINE(emul_peer, 2048, peer_thread, NULL, NULL, NULL, 5, 0, 100);

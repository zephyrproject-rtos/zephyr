/*
 * Copyright 2024 Basalte bv
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 */

#define DT_DRV_COMPAT uart_dummy

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/drivers/uart_emul.h>
#include <zephyr/drivers/serial/uart_emul.h>
#include <zephyr/drivers/emul_stub_device.h>
#include <zephyr/ztest.h>

#define UART_DUMMY_NODE        DT_NODELABEL(dummy)
#define EMUL_UART_NODE         DT_PARENT(UART_DUMMY_NODE)
#define EMUL_UART_RX_FIFO_SIZE DT_PROP(EMUL_UART_NODE, rx_fifo_size)
#define EMUL_UART_TX_FIFO_SIZE DT_PROP(EMUL_UART_NODE, tx_fifo_size)

/*
 * Leave one byte left in tx to avoid filling it completely which will block the UART
 * tx ready IRQ event.
 */
#define SAMPLE_DATA_SIZE MIN(EMUL_UART_RX_FIFO_SIZE, EMUL_UART_TX_FIFO_SIZE) - 1

struct uart_emul_device_fixture {
	const struct device *dev;
	uint8_t sample_data[SAMPLE_DATA_SIZE];
	uint8_t rx_content[SAMPLE_DATA_SIZE];
#ifdef CONFIG_UART_LINE_CTRL
	uint32_t line_ctrl_calls;
	uint32_t line_ctrl_last;
	uint32_t line_ctrl_last_val;
	struct k_sem line_started_sem;
	struct k_sem line_release_sem;
	bool line_block;
	uint32_t line_log[16];
	uint32_t line_log_count;
#endif /* CONFIG_UART_LINE_CTRL */
#ifdef CONFIG_UART_INTERRUPT_DRIVEN
	struct k_sem tx_done_sem;
	struct k_sem rx_done_sem;
	size_t tx_remaining;
	size_t rx_remaining;
#endif /* CONFIG_UART_INTERRUPT_DRIVEN */
#ifdef CONFIG_UART_ASYNC_API
	struct k_event async_events;
#endif /* CONFIG_UART_ASYNC_API */
};

static void *uart_emul_device_setup(void)
{
	static struct uart_emul_device_fixture fixture = {.dev = DEVICE_DT_GET(EMUL_UART_NODE)};

	for (size_t i = 0; i < SAMPLE_DATA_SIZE; i++) {
		fixture.sample_data[i] = i;
	}

#ifdef CONFIG_UART_INTERRUPT_DRIVEN
	k_sem_init(&fixture.tx_done_sem, 0, 1);
	k_sem_init(&fixture.rx_done_sem, 0, 1);
#endif /* CONFIG_UART_INTERRUPT_DRIVEN */

#ifdef CONFIG_UART_ASYNC_API
	k_event_init(&fixture.async_events);
#endif /* CONFIG_UART_ASYNC_API */

	zassert_not_null(fixture.dev);
	return &fixture;
}

static void uart_emul_device_before(void *f)
{
	struct uart_emul_device_fixture *fixture = f;

	uart_emul_flush_rx_data(fixture->dev);
	uart_emul_flush_tx_data(fixture->dev);

	uart_err_check(fixture->dev);

	memset(fixture->rx_content, 0, sizeof(fixture->rx_content));

#ifdef CONFIG_UART_INTERRUPT_DRIVEN
	uart_irq_tx_disable(fixture->dev);
	uart_irq_rx_disable(fixture->dev);

	k_sem_reset(&fixture->tx_done_sem);
	k_sem_reset(&fixture->rx_done_sem);

	fixture->tx_remaining = SAMPLE_DATA_SIZE;
	fixture->rx_remaining = SAMPLE_DATA_SIZE;
#endif /* CONFIG_UART_INTERRUPT_DRIVEN */

#ifdef CONFIG_UART_ASYNC_API
	uart_tx_abort(fixture->dev);
	uart_rx_disable(fixture->dev);

	k_event_set(&fixture->async_events, 0);
#endif /* CONFIG_UART_ASYNC_API */
}

ZTEST_F(uart_emul_device, test_polling)
{
	uint32_t len;
	uint8_t byte;
	int ret;

	for (size_t i = 0; i < SAMPLE_DATA_SIZE; ++i) {
		uart_poll_out(fixture->dev, i);
	}

	len = uart_emul_get_tx_data(fixture->dev, NULL, UINT32_MAX);
	zassert_equal(len, 0, "TX buffer should be empty");

	for (size_t i = 0; i < SAMPLE_DATA_SIZE; ++i) {
		ret = uart_poll_in(fixture->dev, &byte);
		zassert_equal(ret, 0);
		zassert_equal(byte, i);
	}

	ret = uart_poll_in(fixture->dev, &byte);
	zassert_equal(ret, -1, "RX buffer should be empty");
}

ZTEST_F(uart_emul_device, test_config_get_defaults)
{
	struct uart_config cfg;

	Z_TEST_SKIP_IFNDEF(CONFIG_UART_USE_RUNTIME_CONFIGURE);

	/* Poison the configuration so that every field has to be written */
	memset(&cfg, 0xff, sizeof(cfg));

	/* euart1 only sets current-speed = <0>, the other fields fall back to 8N1 */
	zassert_ok(uart_config_get(fixture->dev, &cfg));
	zassert_equal(cfg.baudrate, 0);
	zassert_equal(cfg.parity, UART_CFG_PARITY_NONE);
	zassert_equal(cfg.stop_bits, UART_CFG_STOP_BITS_1);
	zassert_equal(cfg.data_bits, UART_CFG_DATA_BITS_8);
	zassert_equal(cfg.flow_ctrl, UART_CFG_FLOW_CTRL_NONE);
}

#ifdef CONFIG_UART_LINE_CTRL
static void uart_emul_line_ctrl_changed(const struct device *dev, uint32_t ctrl, uint32_t val,
					void *user_data)
{
	struct uart_emul_device_fixture *fixture = user_data;

	fixture->line_ctrl_calls++;
	fixture->line_ctrl_last = ctrl;
	fixture->line_ctrl_last_val = val;
}

ZTEST_F(uart_emul_device, test_line_ctrl)
{
	const uint32_t lines[] = {UART_LINE_CTRL_RTS, UART_LINE_CTRL_DTR, UART_LINE_CTRL_DCD,
				  UART_LINE_CTRL_DSR};
	uint32_t baudrate;
	uint32_t val;

	zassert_ok(uart_emul_get_line_ctrl(fixture->dev, UART_LINE_CTRL_BAUD_RATE, &baudrate));
	uart_emul_callback_line_ctrl_set(fixture->dev, uart_emul_line_ctrl_changed, fixture);

	for (size_t i = 0; i < ARRAY_SIZE(lines); i++) {
		fixture->line_ctrl_calls = 0;

		zassert_ok(uart_line_ctrl_set(fixture->dev, lines[i], 1));
		zassert_equal(fixture->line_ctrl_calls, 1);
		zassert_equal(fixture->line_ctrl_last, lines[i]);
		zassert_equal(fixture->line_ctrl_last_val, 1);
		zassert_ok(uart_emul_get_line_ctrl(fixture->dev, lines[i], &val));
		zassert_equal(val, 1);
		zassert_ok(uart_line_ctrl_get(fixture->dev, lines[i], &val));
		zassert_equal(val, 1);

		/* The same value is no change */
		zassert_ok(uart_line_ctrl_set(fixture->dev, lines[i], 1));
		zassert_equal(fixture->line_ctrl_calls, 1);

		/* The peer side sets a line without the callback */
		zassert_ok(uart_emul_set_line_ctrl(fixture->dev, lines[i], 0));
		zassert_equal(fixture->line_ctrl_calls, 1);
		zassert_ok(uart_line_ctrl_get(fixture->dev, lines[i], &val));
		zassert_equal(val, 0);
	}

	zassert_ok(uart_line_ctrl_set(fixture->dev, UART_LINE_CTRL_BAUD_RATE, 9600));
	zassert_equal(fixture->line_ctrl_last, UART_LINE_CTRL_BAUD_RATE);
	zassert_ok(uart_line_ctrl_get(fixture->dev, UART_LINE_CTRL_BAUD_RATE, &val));
	zassert_equal(val, 9600);

	zassert_equal(uart_line_ctrl_set(fixture->dev, BIT(31), 1), -ENOTSUP);
	zassert_equal(uart_line_ctrl_get(fixture->dev, BIT(31), &val), -ENOTSUP);
	zassert_equal(uart_emul_set_line_ctrl(fixture->dev, BIT(31), 1), -ENOTSUP);
	zassert_equal(uart_emul_get_line_ctrl(fixture->dev, BIT(31), &val), -ENOTSUP);

	uart_emul_callback_line_ctrl_set(fixture->dev, NULL, NULL);
	zassert_ok(uart_emul_set_line_ctrl(fixture->dev, UART_LINE_CTRL_BAUD_RATE, baudrate));
}

static void uart_emul_line_ctrl_blocking(const struct device *dev, uint32_t ctrl, uint32_t val,
					 void *user_data)
{
	struct uart_emul_device_fixture *fixture = user_data;

	if (fixture->line_block) {
		fixture->line_block = false;
		k_sem_give(&fixture->line_started_sem);
		k_sem_take(&fixture->line_release_sem, K_FOREVER);
	}

	fixture->line_log[fixture->line_log_count++] = val;
}

static void uart_emul_line_ctrl_setter(void *p1, void *p2, void *p3)
{
	struct uart_emul_device_fixture *fixture = p1;

	zassert_ok(uart_line_ctrl_set(fixture->dev, UART_LINE_CTRL_DTR, 1));
}

K_THREAD_STACK_DEFINE(line_setter_stack, 1024);

/* A second setter must not deliver its change while the first callback runs */
ZTEST_F(uart_emul_device, test_line_ctrl_order)
{
	struct k_thread setter;

	fixture->line_block = true;
	fixture->line_log_count = 0;
	k_sem_init(&fixture->line_started_sem, 0, 1);
	k_sem_init(&fixture->line_release_sem, 0, 1);
	uart_emul_callback_line_ctrl_set(fixture->dev, uart_emul_line_ctrl_blocking, fixture);

	k_thread_create(&setter, line_setter_stack, K_THREAD_STACK_SIZEOF(line_setter_stack),
			uart_emul_line_ctrl_setter, fixture, NULL, NULL, K_PRIO_PREEMPT(0), 0,
			K_NO_WAIT);
	zassert_ok(k_sem_take(&fixture->line_started_sem, K_SECONDS(1)));

	/* DTR 1 is in its callback: DTR 0 is queued and returns without a callback */
	zassert_ok(uart_line_ctrl_set(fixture->dev, UART_LINE_CTRL_DTR, 0));
	zassert_equal(fixture->line_log_count, 0);

	/* DTR 0 is queued: 7 more changes fill the queue and the next one is refused */
	for (uint32_t i = 1; i <= 7; i++) {
		zassert_ok(uart_line_ctrl_set(fixture->dev, UART_LINE_CTRL_RTS, i % 2));
	}
	zassert_equal(uart_line_ctrl_set(fixture->dev, UART_LINE_CTRL_RTS, 0), -ENOBUFS);
	zassert_equal(fixture->line_log_count, 0);

	k_sem_give(&fixture->line_release_sem);
	zassert_ok(k_thread_join(&setter, K_SECONDS(1)));
	zassert_equal(fixture->line_log_count, 9);
	zassert_equal(fixture->line_log[0], 1);
	zassert_equal(fixture->line_log[1], 0);
	for (uint32_t i = 1; i <= 7; i++) {
		zassert_equal(fixture->line_log[i + 1], i % 2);
	}

	uart_emul_callback_line_ctrl_set(fixture->dev, NULL, NULL);
}
#endif /* CONFIG_UART_LINE_CTRL */

#ifdef CONFIG_UART_INTERRUPT_DRIVEN
static void uart_emul_device_isr_handle_tx_ready(struct uart_emul_device_fixture *fixture)
{
	uint32_t sample_data_it;
	int ret;

	if (fixture->tx_remaining) {
		sample_data_it = sizeof(fixture->sample_data) - fixture->tx_remaining;
		ret = uart_fifo_fill(fixture->dev, &fixture->sample_data[sample_data_it],
				     fixture->tx_remaining);
		fixture->tx_remaining -= (size_t)ret;
	}

	if (fixture->tx_remaining == 0) {
		uart_irq_tx_disable(fixture->dev);
		k_sem_give(&fixture->tx_done_sem);
	}
}

static void uart_emul_device_isr_handle_rx_ready(struct uart_emul_device_fixture *fixture)
{
	uint32_t rx_content_it;
	int ret;

	if (fixture->rx_remaining) {
		rx_content_it = sizeof(fixture->rx_content) - fixture->rx_remaining;
		ret = uart_fifo_read(fixture->dev, &fixture->rx_content[rx_content_it],
				     fixture->rx_remaining);
		fixture->rx_remaining -= (size_t)ret;
	}

	if (fixture->rx_remaining == 0) {
		k_sem_give(&fixture->rx_done_sem);
	}
}

static void uart_emul_device_isr(const struct device *dev, void *user_data)
{
	struct uart_emul_device_fixture *fixture = user_data;

	while (true) {
		uart_irq_update(dev);

		if (uart_irq_is_pending(dev) <= 0) {
			break;
		}

		if (uart_irq_tx_ready(fixture->dev)) {
			uart_emul_device_isr_handle_tx_ready(fixture);
		}
		if (uart_irq_rx_ready(fixture->dev)) {
			uart_emul_device_isr_handle_rx_ready(fixture);
		}
	}
}

ZTEST_F(uart_emul_device, test_irq)
{
	size_t tx_len;
	int rc;

	uart_irq_callback_user_data_set(fixture->dev, uart_emul_device_isr, fixture);
	/* enabling the rx irq will call the callback, if set */
	uart_irq_rx_enable(fixture->dev);
	/* enabling the tx irq will call the callback, if set */
	uart_irq_tx_enable(fixture->dev);

	/* Wait for all data to be received in full */
	zassert_ok(k_sem_take(&fixture->tx_done_sem, K_SECONDS(1)),
		   "Timeout waiting for UART TX ISR");

	tx_len = uart_emul_get_tx_data(fixture->dev, NULL, SAMPLE_DATA_SIZE);
	zassert_equal(tx_len, 0, "TX buffer should be empty");

	zassert_ok(k_sem_take(&fixture->rx_done_sem, K_SECONDS(1)),
		   "Timeout waiting for UART RX ISR");
	zassert_mem_equal(fixture->rx_content, fixture->sample_data, SAMPLE_DATA_SIZE);

	/* No more data in RX buffer */
	rc = uart_poll_in(fixture->dev, &fixture->rx_content[0]);
	zassert_equal(rc, -1, "RX buffer should be empty");

	uart_irq_rx_disable(fixture->dev);
}
#endif

#ifdef CONFIG_UART_ASYNC_API
static void uart_emul_callback(const struct device *dev, struct uart_event *evt, void *user_data)
{
	struct uart_emul_device_fixture *fixture = user_data;

	zassert_not_null(evt);
	k_event_post(&fixture->async_events, ((uint32_t)1 << evt->type));

	switch (evt->type) {
	case UART_TX_DONE:
		zassert_equal(evt->data.tx.len, sizeof(fixture->sample_data));
		zassert_equal(evt->data.tx.buf, fixture->sample_data);
		break;
	case UART_RX_RDY:
		zassert_equal(evt->data.rx.len, sizeof(fixture->sample_data));
		zassert_mem_equal(&evt->data.rx.buf[evt->data.rx.offset], fixture->sample_data,
				  sizeof(fixture->sample_data));
		break;
	case UART_RX_BUF_RELEASED:
		zassert_equal(evt->data.rx_buf.buf, fixture->rx_content);
		break;
	case UART_TX_ABORTED:
	case UART_RX_BUF_REQUEST:
	case UART_RX_DISABLED:
	case UART_RX_STOPPED:
		break;
	}
}

static bool uart_emul_device_wait_for_event(struct uart_emul_device_fixture *fixture,
					    enum uart_event_type event)
{
	return k_event_wait(&fixture->async_events, ((uint32_t)1 << event), false, K_SECONDS(1)) !=
	       0;
}

ZTEST_F(uart_emul_device, test_async)
{
	size_t tx_len;

	uart_emul_set_release_buffer_on_timeout(fixture->dev, true);

	zassert_ok(uart_callback_set(fixture->dev, uart_emul_callback, fixture));
	zassert_ok(uart_tx(fixture->dev, fixture->sample_data, sizeof(fixture->sample_data),
			   SYS_FOREVER_US));
	zassert_ok(uart_rx_enable(fixture->dev, fixture->rx_content, sizeof(fixture->rx_content),
				  SYS_FOREVER_US));

	/* Wait for all data to be received in full */
	zexpect_true(uart_emul_device_wait_for_event(fixture, UART_TX_DONE),
		     "UART_TX_DONE event expected");

	tx_len = uart_emul_get_tx_data(fixture->dev, NULL, SAMPLE_DATA_SIZE);
	zassert_equal(tx_len, 0, "TX buffer should be empty");

	zexpect_true(uart_emul_device_wait_for_event(fixture, UART_RX_BUF_REQUEST),
		     "UART_RX_BUF_REQUEST event expected");
	zexpect_true(uart_emul_device_wait_for_event(fixture, UART_RX_RDY),
		     "UART_RX_RDY event expected");
	zassert_mem_equal(fixture->rx_content, fixture->sample_data, SAMPLE_DATA_SIZE);
	zexpect_true(uart_emul_device_wait_for_event(fixture, UART_RX_BUF_RELEASED),
		     "UART_RX_BUF_RELEASED event expected");
	zexpect_true(uart_emul_device_wait_for_event(fixture, UART_RX_DISABLED),
		     "UART_RX_DISABLED event expected");
}
#endif /* CONFIG_UART_ASYNC_API */

ZTEST_SUITE(uart_emul_device, NULL, uart_emul_device_setup, uart_emul_device_before, NULL, NULL);

/* Driver details */

/* Our dummy device echoes all data received */
static void uart_dummy_emul_tx_ready(const struct device *dev, size_t size,
				     const struct emul *target)
{
	uint32_t ret;
	uint8_t byte;

	zassert_equal(target->bus_type, EMUL_BUS_TYPE_UART, "UART bus required");

	for (size_t i = 0; i < size; ++i) {
		ret = uart_emul_get_tx_data(dev, &byte, 1);
		zassert_equal(ret, 1);

		ret = uart_emul_put_rx_data(dev, &byte, 1);
		zassert_equal(ret, 1);
	}
}

static const struct uart_emul_device_api dummy_api = {
	.tx_data_ready = uart_dummy_emul_tx_ready,
};

static int uart_dummy_emul_init(const struct emul *target, const struct device *parent)
{
	ARG_UNUSED(target);
	ARG_UNUSED(parent);

	return 0;
}

#define UART_DUMMY_DEFINE(inst)                                                                    \
	EMUL_DT_INST_DEFINE(inst, uart_dummy_emul_init, NULL, NULL, &dummy_api, NULL)

/* Define both device and emulated driver */
DT_INST_FOREACH_STATUS_OKAY(EMUL_STUB_DEVICE)
DT_INST_FOREACH_STATUS_OKAY(UART_DUMMY_DEFINE)

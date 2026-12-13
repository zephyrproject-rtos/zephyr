/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/gpio/gpio_emul.h>
#include <zephyr/drivers/serial/uart_emul.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#define FC_NODE DT_NODELABEL(uart_fc_async)

static const struct device *const fc = DEVICE_DT_GET(FC_NODE);
static const struct device *const parent = DEVICE_DT_GET(DT_PARENT(FC_NODE));
static const struct gpio_dt_spec rts = GPIO_DT_SPEC_GET(FC_NODE, rts_gpios);
static const struct gpio_dt_spec cts = GPIO_DT_SPEC_GET(FC_NODE, cts_gpios);

/* Matches tx-fifo-size of the parent in the overlays */
#define PARENT_TX_FIFO 16

#define RX_BUF_LEN    16
#define RX_BUFS       4
#define RX_TIMEOUT_US 1000
#define TX_LEN        64
#define TX_TIMEOUT_US 2000
#define MAX_EVENTS    32

struct event_record {
	enum uart_event_type type;
	const uint8_t *buf;
	size_t len;
};

static struct event_record events[MAX_EVENTS];
static size_t num_events;

static uint8_t rx_bufs[RX_BUFS][RX_BUF_LEN];
static size_t rx_bufs_used;
/* Buffers the callback may still give in response to UART_RX_BUF_REQUEST */
static size_t rx_buf_budget;
static int rx_buf_rsp_err;

static uint8_t rx_data[RX_BUFS * RX_BUF_LEN];
static size_t rx_len;

static uint8_t pattern[RX_BUFS * RX_BUF_LEN];
static uint8_t tx_data[TX_LEN];

/* What the peer side does once a FIFO's worth of data arrived */
enum peer_action {
	PEER_NONE,
	/* Deassert CTS */
	PEER_DROP_CTS,
	/* The consumer calls uart_tx_abort() while the parent transmits */
	PEER_ABORT,
	/* Deassert CTS, then the consumer calls uart_tx_abort() */
	PEER_DROP_CTS_ABORT,
};

static uint8_t peer_data[TX_LEN];
static size_t peer_len;
static enum peer_action peer_next_action;
static int peer_abort_err;

static bool irq_cb_called;

static void settle(void)
{
	k_sleep(K_MSEC(5));
}

/* Let a timeout of the given length expire, whatever the tick length */
static void wait_timeout(int32_t us)
{
	k_sleep(K_USEC(us));
	k_sleep(K_MSEC(20));
}

static bool rts_asserted(void)
{
	return gpio_emul_output_get_dt(&rts) == 0;
}

static void cts_set(bool asserted)
{
	zassert_ok(gpio_emul_input_set_dt(&cts, asserted ? 0 : 1));
}

static void peer_send(const uint8_t *buf, size_t len)
{
	zassert_equal(uart_emul_put_rx_data(parent, buf, len), len);
	settle();
}

static uint8_t *next_rx_buf(void)
{
	zassert_true(rx_bufs_used < RX_BUFS, "test ran out of RX buffers");

	return rx_bufs[rx_bufs_used++];
}

static size_t count_events(enum uart_event_type type)
{
	size_t n = 0;

	for (size_t i = 0; i < num_events; i++) {
		if (events[i].type == type) {
			n++;
		}
	}

	return n;
}

static const struct event_record *last_event(enum uart_event_type type)
{
	for (size_t i = num_events; i > 0; i--) {
		if (events[i - 1].type == type) {
			return &events[i - 1];
		}
	}

	return NULL;
}

static void async_cb(const struct device *dev, struct uart_event *evt, void *user_data)
{
	ARG_UNUSED(user_data);

	if (num_events < MAX_EVENTS) {
		struct event_record *rec = &events[num_events++];

		rec->type = evt->type;
		rec->buf = NULL;
		rec->len = 0;

		switch (evt->type) {
		case UART_TX_DONE:
		case UART_TX_ABORTED:
			rec->buf = evt->data.tx.buf;
			rec->len = evt->data.tx.len;
			break;
		case UART_RX_RDY:
			rec->buf = evt->data.rx.buf;
			rec->len = evt->data.rx.len;
			break;
		case UART_RX_BUF_RELEASED:
			rec->buf = evt->data.rx_buf.buf;
			break;
		default:
			break;
		}
	}

	if (evt->type == UART_RX_RDY && rx_len + evt->data.rx.len <= sizeof(rx_data)) {
		memcpy(&rx_data[rx_len], &evt->data.rx.buf[evt->data.rx.offset], evt->data.rx.len);
		rx_len += evt->data.rx.len;
	}

	if (evt->type == UART_RX_BUF_REQUEST && rx_buf_budget > 0) {
		rx_buf_budget--;
		rx_buf_rsp_err = uart_rx_buf_rsp(dev, next_rx_buf(), RX_BUF_LEN);
	}
}

static void irq_cb(const struct device *dev, void *user_data)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(user_data);

	irq_cb_called = true;
}

/* Peer side: take everything the parent transmits, act once a FIFO's worth arrived */
static void peer_tx_ready(const struct device *dev, size_t size, void *user_data)
{
	enum peer_action action = peer_next_action;

	ARG_UNUSED(size);
	ARG_UNUSED(user_data);

	peer_len += uart_emul_get_tx_data(dev, &peer_data[peer_len], sizeof(peer_data) - peer_len);

	if (peer_len < PARENT_TX_FIFO) {
		return;
	}

	peer_next_action = PEER_NONE;

	switch (action) {
	case PEER_DROP_CTS:
		cts_set(false);
		break;
	case PEER_ABORT:
		peer_abort_err = uart_tx_abort(fc);
		break;
	case PEER_DROP_CTS_ABORT:
		cts_set(false);
		peer_abort_err = uart_tx_abort(fc);
		break;
	default:
		break;
	}
}

static void set_flow_ctrl(enum uart_config_flow_control flow)
{
	struct uart_config cfg;

	zassert_ok(uart_config_get(fc, &cfg));
	cfg.flow_ctrl = flow;
	zassert_ok(uart_configure(fc, &cfg));
}

static void *suite_setup(void)
{
	zassert_true(device_is_ready(fc), "flow control device not ready");

	for (size_t i = 0; i < sizeof(pattern); i++) {
		pattern[i] = (uint8_t)(i * 5 + 1);
	}
	for (size_t i = 0; i < sizeof(tx_data); i++) {
		tx_data[i] = (uint8_t)(0x40 + i);
	}

	return NULL;
}

static void before(void *fixture)
{
	ARG_UNUSED(fixture);

	zassert_ok(uart_callback_set(fc, async_cb, NULL));
	(void)uart_rx_disable(fc);
	(void)uart_tx_abort(fc);
	settle();

	set_flow_ctrl(UART_CFG_FLOW_CTRL_RTS_CTS);
	cts_set(true);
	uart_emul_callback_tx_data_ready_set(parent, peer_tx_ready, NULL);
	uart_emul_flush_rx_data(parent);
	uart_emul_flush_tx_data(parent);
	(void)uart_err_check(fc);

	num_events = 0;
	rx_bufs_used = 0;
	rx_buf_budget = 0;
	rx_buf_rsp_err = 0;
	rx_len = 0;
	peer_len = 0;
	peer_next_action = PEER_NONE;
	peer_abort_err = -1;
	irq_cb_called = false;
}

ZTEST(uart_sw_rts_cts_async, test_api_selection)
{
	uint8_t c;

	/* before() selected asynchronous mode with uart_callback_set() */
	zassert_false(rts_asserted(), "RTS asserted while reception is disabled");

	/* The interrupt-driven API is refused */
	zassert_equal(uart_poll_in(fc, &c), -ENOTSUP);
	zassert_equal(uart_fifo_read(fc, &c, 1), -ENOTSUP);
	zassert_equal(uart_fifo_fill(fc, tx_data, 1), -ENOTSUP);

	/* or does nothing: receive does not start and the data stays with the parent */
	uart_irq_callback_set(fc, irq_cb);
	uart_irq_rx_enable(fc);
	peer_send(pattern, 1);
	zassert_false(irq_cb_called, "interrupt callback called in asynchronous mode");
	zassert_false(rts_asserted(), "RTS asserted by uart_irq_rx_enable()");
	zassert_equal(uart_irq_rx_ready(fc), 0);
	zassert_ok(uart_poll_in(parent, &c), "data taken by uart_irq_rx_enable()");
	zassert_equal(c, pattern[0]);

	/* uart_poll_out() is available in both modes */
	uart_poll_out(fc, 'Z');
	zassert_equal(peer_len, 1);
	zassert_equal(peer_data[0], 'Z');
}

ZTEST(uart_sw_rts_cts_async, test_rx_rts_follows_buffers)
{
	/* The consumer answers the first buffer request only */
	rx_buf_budget = 1;
	zassert_ok(uart_rx_enable(fc, next_rx_buf(), RX_BUF_LEN, RX_TIMEOUT_US));
	zassert_equal(count_events(UART_RX_BUF_REQUEST), 1, "no request from uart_rx_enable()");
	zassert_ok(rx_buf_rsp_err);
	zassert_true(rts_asserted(), "RTS not asserted with two buffers");

	/* The first buffer fills, the parent moves on to the last one */
	peer_send(pattern, RX_BUF_LEN);
	zassert_equal(count_events(UART_RX_BUF_RELEASED), 1);
	zassert_equal(count_events(UART_RX_BUF_REQUEST), 2);
	zassert_false(rts_asserted(), "RTS asserted while the parent fills its last buffer");

	/* A late answer, while the parent still holds it as its next buffer */
	zassert_ok(uart_rx_buf_rsp(fc, next_rx_buf(), RX_BUF_LEN));
	zassert_true(rts_asserted(), "RTS not reasserted after the consumer gave a buffer");
	zassert_equal(uart_rx_buf_rsp(fc, rx_bufs[0], RX_BUF_LEN), -EBUSY);

	/* Fill the second buffer and part of the third, which arrives late */
	peer_send(&pattern[RX_BUF_LEN], RX_BUF_LEN + 4);
	/* The partly filled buffer is reported when the RX timeout expires */
	wait_timeout(RX_TIMEOUT_US);
	zassert_false(rts_asserted(), "RTS asserted while the parent fills its last buffer");

	zassert_equal(rx_len, 2 * RX_BUF_LEN + 4);
	zassert_mem_equal(rx_data, pattern, rx_len);
	zassert_equal(uart_err_check(fc), 0);

	zassert_ok(uart_rx_disable(fc));
	settle();
	zassert_equal(count_events(UART_RX_DISABLED), 1);
	zassert_false(rts_asserted());
	zassert_equal(uart_rx_buf_rsp(fc, rx_bufs[0], RX_BUF_LEN), -EACCES);
}

ZTEST(uart_sw_rts_cts_async, test_rx_disable)
{
	const struct event_record *rdy;

	rx_buf_budget = 1;
	zassert_ok(uart_rx_enable(fc, next_rx_buf(), RX_BUF_LEN, SYS_FOREVER_US));
	zassert_equal(uart_rx_enable(fc, rx_bufs[2], RX_BUF_LEN, SYS_FOREVER_US), -EBUSY);
	zassert_true(rts_asserted());

	peer_send(pattern, 3);

	zassert_ok(uart_rx_disable(fc));
	zassert_false(rts_asserted(), "RTS still asserted after uart_rx_disable()");
	settle();

	rdy = last_event(UART_RX_RDY);
	zassert_not_null(rdy, "buffered data not reported on disable");
	zassert_equal(rdy->buf, rx_bufs[0], "data not received into the consumer's buffer");
	zassert_equal(rdy->len, 3);
	zassert_mem_equal(rx_data, pattern, 3);
	zassert_equal(count_events(UART_RX_DISABLED), 1);
	zassert_equal(uart_rx_disable(fc), -EFAULT);

	/* The parent refuses while it is receiving already: reception stays disabled */
	zassert_ok(uart_rx_enable(parent, rx_bufs[3], RX_BUF_LEN, SYS_FOREVER_US));
	num_events = 0;
	zassert_equal(uart_rx_enable(fc, rx_bufs[2], RX_BUF_LEN, SYS_FOREVER_US), -EBUSY);
	zassert_equal(count_events(UART_RX_BUF_REQUEST), 0);
	zassert_false(rts_asserted(), "RTS asserted after the parent refused to receive");
	zassert_equal(uart_rx_disable(fc), -EFAULT);
	zassert_ok(uart_rx_disable(parent));
	settle();
}

ZTEST(uart_sw_rts_cts_async, test_rx_buf_rsp_refused_by_parent)
{
	size_t released = 0;

	/*
	 * The consumer answers each UART_RX_BUF_REQUEST at once, from the
	 * UART_RX_BUF_RELEASED that precedes it, while the parent still holds
	 * its next buffer and refuses another one with -EBUSY. The driver keeps
	 * the buffer and gives it to the parent on the parent's next request.
	 */
	rx_buf_budget = RX_BUFS - 1;
	zassert_ok(uart_rx_enable(fc, next_rx_buf(), RX_BUF_LEN, SYS_FOREVER_US));

	peer_send(pattern, RX_BUF_LEN);
	zassert_equal(count_events(UART_RX_BUF_REQUEST), 2);
	zassert_ok(rx_buf_rsp_err, "buffer refused by the parent not accepted");
	zassert_true(rts_asserted(), "RTS not asserted with a kept buffer");

	/* The parent requests a buffer when data arrives, and gets the kept one */
	peer_send(&pattern[RX_BUF_LEN], RX_BUF_LEN);
	zassert_equal(count_events(UART_RX_BUF_REQUEST), 3);
	zassert_ok(rx_buf_rsp_err);
	zassert_true(rts_asserted());
	zassert_equal(count_events(UART_RX_DISABLED), 0, "parent ran out of buffers");
	zassert_equal(rx_len, 2 * RX_BUF_LEN);
	zassert_mem_equal(rx_data, pattern, rx_len);

	/*
	 * The parent releases the buffer it got from the driver, then the driver
	 * releases the one it still keeps, before UART_RX_DISABLED.
	 */
	zassert_ok(uart_rx_disable(fc));
	settle();

	for (size_t i = 0; i < num_events; i++) {
		if (events[i].type == UART_RX_BUF_RELEASED) {
			zassert_true(released < RX_BUFS);
			zassert_equal(events[i].buf, rx_bufs[released],
				      "buffer %zu released out of order", released);
			released++;
		}
	}
	zassert_equal(released, RX_BUFS);
	zassert_equal(events[num_events - 1].type, UART_RX_DISABLED);
}

ZTEST(uart_sw_rts_cts_async, test_rx_single_buffer)
{
	/* The consumer does not answer the buffer request */
	zassert_ok(uart_rx_enable(fc, next_rx_buf(), RX_BUF_LEN, SYS_FOREVER_US));
	zassert_equal(count_events(UART_RX_BUF_REQUEST), 1);
	zassert_false(rts_asserted(), "RTS asserted with no buffer after the current one");

	zassert_ok(uart_rx_buf_rsp(fc, next_rx_buf(), RX_BUF_LEN));
	zassert_true(rts_asserted(), "RTS not asserted after the consumer gave a buffer");

	zassert_ok(uart_rx_disable(fc));
	settle();
	zassert_equal(count_events(UART_RX_DISABLED), 1);
}

ZTEST(uart_sw_rts_cts_async, test_rx_flow_ctrl_toggled)
{
	set_flow_ctrl(UART_CFG_FLOW_CTRL_NONE);
	zassert_ok(uart_rx_enable(fc, next_rx_buf(), RX_BUF_LEN, SYS_FOREVER_US));
	zassert_true(rts_asserted(), "RTS not left asserted without flow control");

	/* Flow control takes RTS back and finds no buffer after the current one */
	set_flow_ctrl(UART_CFG_FLOW_CTRL_RTS_CTS);
	zassert_false(rts_asserted(), "RTS asserted with no buffer after the current one");

	zassert_ok(uart_rx_buf_rsp(fc, next_rx_buf(), RX_BUF_LEN));
	zassert_true(rts_asserted());

	zassert_ok(uart_rx_disable(fc));
	settle();
	zassert_false(rts_asserted());
}

ZTEST(uart_sw_rts_cts_async, test_tx_waits_for_cts)
{
	const struct event_record *done;

	cts_set(false);
	zassert_ok(uart_tx(fc, tx_data, 40, SYS_FOREVER_US));
	zassert_equal(uart_tx(fc, tx_data, 1, SYS_FOREVER_US), -EBUSY);
	settle();

	zassert_equal(peer_len, 0, "sent while CTS was deasserted");
	zassert_equal(num_events, 0);

	cts_set(true);
	settle();

	done = last_event(UART_TX_DONE);
	zassert_not_null(done, "no UART_TX_DONE");
	zassert_equal(done->buf, tx_data);
	zassert_equal(done->len, 40);
	zassert_equal(peer_len, 40);
	zassert_mem_equal(peer_data, tx_data, 40);
}

ZTEST(uart_sw_rts_cts_async, test_tx_cts_drop_mid_transfer)
{
	const struct event_record *done;

	peer_next_action = PEER_DROP_CTS;
	zassert_ok(uart_tx(fc, tx_data, TX_LEN, SYS_FOREVER_US));
	settle();

	zassert_equal(peer_len, PARENT_TX_FIFO, "%zu bytes sent around a CTS drop", peer_len);
	zassert_equal(num_events, 0, "transfer reported finished while waiting for CTS");

	/*
	 * The parent's work queue has not run yet when it aborts the resumed
	 * transfer by itself: CTS is asserted, so the rest is restarted again.
	 */
	cts_set(true);
	zassert_ok(uart_tx_abort(parent));
	zassert_equal(num_events, 0, "parent's abort reported to the consumer");
	settle();

	zassert_equal(count_events(UART_TX_DONE), 1);
	zassert_equal(count_events(UART_TX_ABORTED), 0);
	done = last_event(UART_TX_DONE);
	zassert_equal(done->buf, tx_data, "UART_TX_DONE does not report the consumer's buffer");
	zassert_equal(done->len, TX_LEN);
	zassert_equal(peer_len, TX_LEN);
	zassert_mem_equal(peer_data, tx_data, TX_LEN);
}

ZTEST(uart_sw_rts_cts_async, test_tx_cts_timeout)
{
	const struct event_record *aborted;

	cts_set(false);
	zassert_ok(uart_tx(fc, tx_data, 8, TX_TIMEOUT_US));
	wait_timeout(TX_TIMEOUT_US);

	aborted = last_event(UART_TX_ABORTED);
	zassert_not_null(aborted, "no UART_TX_ABORTED after the CTS timeout");
	zassert_equal(aborted->buf, tx_data);
	zassert_equal(aborted->len, 0);

	cts_set(true);
	settle();
	zassert_equal(peer_len, 0, "sent after the transfer timed out");
}

ZTEST(uart_sw_rts_cts_async, test_tx_abort_while_waiting)
{
	const struct event_record *aborted;

	cts_set(false);
	zassert_ok(uart_tx(fc, tx_data, 8, SYS_FOREVER_US));
	zassert_ok(uart_tx_abort(fc));

	aborted = last_event(UART_TX_ABORTED);
	zassert_not_null(aborted);
	zassert_equal(aborted->len, 0);
	zassert_equal(uart_tx_abort(fc), -EFAULT);

	cts_set(true);
	settle();
	zassert_equal(peer_len, 0, "sent after the transfer was aborted");
}

ZTEST(uart_sw_rts_cts_async, test_tx_cts_timeout_mid_transfer)
{
	const struct event_record *aborted;

	peer_next_action = PEER_DROP_CTS;
	zassert_ok(uart_tx(fc, tx_data, TX_LEN, TX_TIMEOUT_US));
	settle();
	zassert_equal(peer_len, PARENT_TX_FIFO);

	wait_timeout(TX_TIMEOUT_US);

	zassert_equal(count_events(UART_TX_DONE), 0);
	zassert_equal(count_events(UART_TX_ABORTED), 1);
	aborted = last_event(UART_TX_ABORTED);
	zassert_equal(aborted->buf, tx_data);
	zassert_equal(aborted->len, PARENT_TX_FIFO, "%zu bytes reported sent", aborted->len);

	cts_set(true);
	settle();
	zassert_equal(peer_len, PARENT_TX_FIFO, "sent after the transfer timed out");
	zassert_mem_equal(peer_data, tx_data, PARENT_TX_FIFO);
}

ZTEST(uart_sw_rts_cts_async, test_tx_abort_mid_transfer)
{
	const struct event_record *aborted;

	peer_next_action = PEER_DROP_CTS;
	zassert_ok(uart_tx(fc, tx_data, TX_LEN, SYS_FOREVER_US));
	settle();
	zassert_equal(peer_len, PARENT_TX_FIFO);

	zassert_ok(uart_tx_abort(fc));

	zassert_equal(count_events(UART_TX_ABORTED), 1);
	aborted = last_event(UART_TX_ABORTED);
	zassert_equal(aborted->buf, tx_data);
	zassert_equal(aborted->len, PARENT_TX_FIFO, "%zu bytes reported sent", aborted->len);
	zassert_equal(uart_tx_abort(fc), -EFAULT);

	/* A new transfer starts from its own buffer */
	cts_set(true);
	zassert_ok(uart_tx(fc, &tx_data[1], 4, SYS_FOREVER_US));
	settle();
	zassert_equal(count_events(UART_TX_DONE), 1);
	zassert_equal(peer_len, PARENT_TX_FIFO + 4);
	zassert_mem_equal(&peer_data[PARENT_TX_FIFO], &tx_data[1], 4);
}

ZTEST(uart_sw_rts_cts_async, test_tx_abort_while_sending)
{
	const struct event_record *aborted;

	peer_next_action = PEER_ABORT;
	zassert_ok(uart_tx(fc, tx_data, TX_LEN, SYS_FOREVER_US));
	settle();

	zassert_ok(peer_abort_err);
	zassert_equal(count_events(UART_TX_DONE), 0);
	zassert_equal(count_events(UART_TX_ABORTED), 1);
	aborted = last_event(UART_TX_ABORTED);
	zassert_equal(aborted->buf, tx_data);
	zassert_equal(aborted->len, PARENT_TX_FIFO, "%zu bytes reported sent", aborted->len);
	zassert_equal(peer_len, PARENT_TX_FIFO, "sent after the transfer was aborted");

	/*
	 * An abort that comes after the parent took the whole buffer reports
	 * UART_TX_DONE. Here CTS drops and the consumer aborts while the parent
	 * reports its last chunk, then the parent completes.
	 */
	num_events = 0;
	peer_len = 0;
	peer_abort_err = -1;
	peer_next_action = PEER_DROP_CTS_ABORT;
	zassert_ok(uart_tx(fc, tx_data, PARENT_TX_FIFO, SYS_FOREVER_US));
	settle();

	zassert_ok(peer_abort_err);
	zassert_equal(count_events(UART_TX_ABORTED), 0);
	zassert_equal(count_events(UART_TX_DONE), 1);
	zassert_equal(last_event(UART_TX_DONE)->len, PARENT_TX_FIFO);
	zassert_equal(peer_len, PARENT_TX_FIFO);

	/*
	 * Also when the parent's UART_TX_ABORTED reports the whole buffer sent:
	 * an empty transfer, aborted before the parent's work queue ran
	 */
	cts_set(true);
	num_events = 0;
	zassert_ok(uart_tx(fc, tx_data, 0, SYS_FOREVER_US));
	zassert_ok(uart_tx_abort(fc));
	zassert_equal(count_events(UART_TX_ABORTED), 0);
	zassert_equal(count_events(UART_TX_DONE), 1);
	zassert_equal(last_event(UART_TX_DONE)->len, 0);
}

ZTEST(uart_sw_rts_cts_async, test_tx_resume_refused_by_parent)
{
	const struct event_record *aborted;

	peer_next_action = PEER_DROP_CTS;
	zassert_ok(uart_tx(fc, tx_data, TX_LEN, SYS_FOREVER_US));
	settle();
	zassert_equal(peer_len, PARENT_TX_FIFO);

	/* The parent is busy with another transfer when CTS comes back */
	zassert_ok(uart_tx(parent, &tx_data[1], 1, SYS_FOREVER_US));
	cts_set(true);

	zassert_equal(count_events(UART_TX_ABORTED), 1);
	aborted = last_event(UART_TX_ABORTED);
	zassert_equal(aborted->buf, tx_data);
	zassert_equal(aborted->len, PARENT_TX_FIFO, "%zu bytes reported sent", aborted->len);

	/* The other transfer's UART_TX_DONE is not reported to the consumer */
	settle();
	zassert_equal(num_events, 1);
	zassert_equal(peer_len, PARENT_TX_FIFO + 1);
	zassert_equal(peer_data[PARENT_TX_FIFO], tx_data[1]);
	zassert_ok(uart_tx(fc, tx_data, 1, SYS_FOREVER_US), "transfer not ended");
	settle();
}

ZTEST(uart_sw_rts_cts_async, test_flow_ctrl_disabled)
{
	cts_set(false);
	zassert_ok(uart_tx(fc, tx_data, 20, SYS_FOREVER_US));
	settle();
	zassert_equal(peer_len, 0);

	/* CTS is ignored from now on, the waiting transfer goes out */
	set_flow_ctrl(UART_CFG_FLOW_CTRL_NONE);
	settle();

	zassert_equal(count_events(UART_TX_DONE), 1);
	zassert_equal(peer_len, 20);
	zassert_mem_equal(peer_data, tx_data, 20);
	zassert_true(rts_asserted(), "RTS not left asserted without flow control");
}

ZTEST_SUITE(uart_sw_rts_cts_async, NULL, suite_setup, before, NULL, NULL);

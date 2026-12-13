/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Software-managed RTS/CTS flow control.
 *
 * This driver is a UART that sits on top of another UART (its devicetree
 * parent) and drives RTS and samples CTS as GPIOs. Consumers call the
 * standard UART API on this device; it forwards to the parent UART's driver
 * as described below. All configuration is per instance, from devicetree:
 * rx-buf-size, rx-high-watermark, rx-low-watermark and poll-out-timeout-us.
 *
 * Modes
 * -----
 *
 * One UART API implements the polling, interrupt-driven and (with
 * CONFIG_UART_ASYNC_API) asynchronous functions. Each instance uses its
 * parent in one of two modes:
 *
 * - interrupt-driven: the parent is used through its interrupt-driven API,
 *   and the consumer uses the polling and interrupt-driven APIs;
 * - asynchronous: the parent is used through its asynchronous API, so its
 *   DMA moves the consumer's data, and the consumer uses uart_poll_out() and
 *   the asynchronous API.
 *
 * The mode is detected from the parent at init. The parent supports the
 * interrupt-driven API if its driver API has irq_callback_set, and the
 * asynchronous API if CONFIG_UART_ASYNC_API is enabled, its driver API has
 * callback_set and uart_callback_set() on the parent succeeds; drivers that
 * enable the asynchronous API per instance refuse it on other instances.
 *
 * - Interrupt-driven only: interrupt-driven mode from init on. Receive
 *   starts and RTS is asserted at once.
 * - Asynchronous only: asynchronous mode from init on. RTS stays deasserted
 *   until the consumer provides receive buffers.
 * - Neither: init fails with -ENOTSUP.
 * - Both: the mode is undecided. RTS is deasserted and the parent's receive
 *   is not started. The consumer's first mode-specific call decides, and the
 *   mode then stays: uart_callback_set(), uart_rx_enable() and uart_tx()
 *   select asynchronous mode; uart_irq_callback_set(),
 *   uart_irq_callback_user_data_set(), uart_irq_rx_enable(),
 *   uart_irq_tx_enable(), uart_poll_in(), uart_fifo_read() and
 *   uart_fifo_fill() select interrupt-driven mode. Selecting interrupt-driven
 *   mode unregisters this driver's asynchronous callback from the parent and
 *   then starts receive as at init. The other calls (uart_poll_out(),
 *   uart_err_check(), runtime configuration, line control, uart_irq_update(),
 *   the uart_irq_*_ready() and uart_irq_is_pending() queries, the *_disable()
 *   calls, uart_irq_err_enable(), uart_tx_abort(), uart_rx_buf_rsp() and
 *   uart_rx_disable()) decide nothing; uart_irq_err_enable() is recorded and
 *   applied if interrupt-driven mode is selected later. The parent driver
 *   cannot tell which API its instance is configured for, so the consumer
 *   must use that API, as it would with the parent directly.
 *
 * The mode changes under data->lock, together with the parent calls that
 * start the interrupt-driven receive path, so the parent's interrupt handler
 * never sees a half-started instance; it is also kept in an atomic_t so that
 * calls of a decided instance read it without taking the lock. Once the mode
 * is decided, calls of the other mode do nothing: functions returning an int
 * return -ENOTSUP and the ready and pending queries return 0.
 *
 * In both modes, uart_poll_out() busy-waits for CTS in POLL_OUT_STEP_US
 * steps, then calls the parent's uart_poll_out(). After waiting
 * poll-out-timeout-us it drops the character, and it drops further
 * characters without waiting until CTS is seen asserted again.
 * uart_poll_out() cannot report the drop to the caller.
 *
 * Interrupt-driven mode
 * ---------------------
 *
 * Transmit: uart_fifo_fill() checks CTS (one GPIO read) and, while it is
 * asserted, calls the parent's uart_fifo_fill() with the consumer's buffer.
 * No data is copied or buffered here. While CTS is deasserted it returns 0
 * and the parent's TX interrupt is kept disabled, so the consumer's callback
 * is not called for TX; a both-edges GPIO interrupt on CTS re-enables it.
 * uart_irq_tx_ready() reports the parent's state, gated by CTS;
 * uart_irq_tx_complete() reports the parent's state unchanged.
 *
 * Receive has two variants, chosen per instance by rx-buf-size. Instances
 * using either variant can coexist in one build.
 *
 * Buffered receive (rx-buf-size > 0, the default): the parent's RX interrupt
 * stays enabled from the start of interrupt-driven mode on. Its handler reads
 * the parent's FIFO in RX_CHUNK byte pieces into a ring buffer of
 * rx-buf-size bytes owned by this driver and updates RTS: deasserted when the
 * fill level reaches rx-high-watermark percent of the buffer (at least one
 * byte), asserted again when it falls to rx-low-watermark percent. The space
 * above the high watermark absorbs what the peer sends after RTS is
 * deasserted. If the peer ignores RTS and the buffer is full, the excess is
 * dropped and uart_err_check() reports UART_ERROR_OVERRUN. uart_fifo_read()
 * and uart_poll_in() only read from the ring buffer, never from the parent,
 * so a consumer that polls still relies on the parent's interrupt handling.
 * The consumer's interrupt callback is called from the parent UART's
 * interrupt handler, after the RX FIFO has been drained into the ring buffer,
 * and called again while it keeps consuming buffered data. When the consumer
 * enables its RX interrupt while data is already buffered, there is no parent
 * interrupt to piggyback on, so the callback is called from a work item
 * instead, with interrupts locked so that it never runs concurrently with the
 * parent interrupt handler. In that context uart_irq_tx_ready() reports 0,
 * because the parent UART's TX status may only be read from its interrupt
 * handler.
 *
 * Direct receive (rx-buf-size = 0): this driver holds no received data; it
 * stays in the parent's hardware RX FIFO until the consumer reads it, as with
 * a UART whose hardware drives RTS. RTS follows the state of that FIFO:
 * asserted while it is known to be empty, deasserted as soon as received data
 * is waiting in it.
 *  - The parent's RX interrupt is used to learn that data arrived. While the
 *    consumer has its RX interrupt enabled, its callback runs from the
 *    parent's interrupt handler, uart_fifo_read() reads the parent's FIFO
 *    directly and RTS stays asserted: the parent interrupts again for
 *    anything left. While the consumer's RX interrupt is disabled, data
 *    arriving makes the handler deassert RTS and mask the parent's RX
 *    interrupt, leaving the data in the FIFO. A consumer that cannot take
 *    more data therefore disables its RX interrupt.
 *  - uart_poll_in() calls the parent's uart_poll_in(). When that finds the
 *    FIFO empty, RTS is asserted again and the parent's RX interrupt is
 *    unmasked. A uart_poll_in() that returns a character leaves RTS as it is,
 *    since more data may be waiting.
 *  - uart_irq_rx_enable() asserts RTS and unmasks the parent's RX interrupt,
 *    so data waiting in the FIFO is delivered to the callback at once.
 *  - The consumer's uart_irq_update() is passed to the parent, so that the
 *    parent's interrupt status is latched exactly once per interrupt, as if
 *    the consumer used the parent directly.
 * The only room for what the peer sends after RTS is deasserted is the free
 * space left in the parent's FIFO when its RX interrupt fires; see Timing.
 * Overruns are detected by the parent and reported by uart_err_check().
 *
 * Cost compared with using the parent directly: one GPIO read per
 * uart_fifo_fill() and uart_irq_tx_ready() call and a GPIO write when RTS
 * changes state. Buffered receive adds two copies per received byte (parent
 * FIFO to a stack buffer, then into the ring buffer) under a spinlock before
 * the consumer copies it out, and rx-buf-size bytes of RAM per instance.
 * Direct receive adds no copy and no RAM, but possibly an extra parent RX
 * interrupt each time RTS goes from deasserted to asserted.
 *
 * Asynchronous mode
 * -----------------
 *
 * Transmit: uart_tx() passes the consumer's buffer to the parent's uart_tx()
 * while CTS is asserted, so the parent's DMA reads it directly. When CTS is
 * deasserted during a transfer, the parent transfer is aborted with
 * uart_tx_abort() and the number of bytes it reports as sent is recorded.
 * When CTS is asserted again, the rest of the buffer is handed to the
 * parent's uart_tx(). The consumer gets a single UART_TX_DONE for the whole
 * buffer, or UART_TX_ABORTED with the number of bytes sent. The timeout
 * argument of uart_tx() limits each wait for CTS, as the asynchronous API
 * defines it for flow control; the parent's own transfers have no timeout.
 *
 * Receive: uart_rx_enable() and uart_rx_buf_rsp() pass the consumer's
 * buffers to the parent, whose DMA writes into them; UART_RX_RDY,
 * UART_RX_BUF_RELEASED, UART_RX_STOPPED and UART_RX_DISABLED are forwarded
 * unchanged. This driver issues UART_RX_BUF_REQUEST itself, once from
 * uart_rx_enable() and once each time the parent moves on to the buffer the
 * consumer provided last, so that it knows when the parent has no buffer
 * after the current one. RTS is asserted only while the parent has a buffer
 * after the current one: it stays deasserted after uart_rx_enable() until the
 * consumer answers the first UART_RX_BUF_REQUEST, and is deasserted again
 * each time the parent starts on the buffer provided last, until the consumer
 * provides the next one. The peer's overshoot therefore lands in a buffer
 * that has just been started. The parent's own buffer requests are not
 * forwarded: a buffer the parent could not accept yet (-EBUSY) is kept and
 * given to it on its next request. rx-buf-size and the watermarks do not
 * apply, but the ring buffer is allocated whatever the mode ends up being,
 * so rx-buf-size = <0> saves its RAM on instances used asynchronously.
 *
 * Callbacks: the consumer's callback is called from the parent's callback
 * context, from the CTS GPIO interrupt (UART_TX_ABORTED after
 * uart_tx_abort() while waiting for CTS is reported from the caller's
 * context) and, for a CTS wait timeout, from the system work queue.
 *
 * Cost compared with using the parent directly: no data is copied; one GPIO
 * read per uart_tx() and per CTS edge, an abort and restart of the parent
 * transfer per CTS deassertion, a GPIO write when RTS changes state.
 *
 * Init level
 * ----------
 *
 * The init level is chosen by CONFIG_UART_SW_RTS_CTS_INIT_LEVEL: POST_KERNEL
 * by default, or PRE_KERNEL_1 so that the console and early printk can use
 * an instance from boot. The parent UART and the RTS and CTS GPIO controllers
 * must initialize earlier, at the same or an earlier level with a lower
 * priority than CONFIG_UART_SW_RTS_CTS_INIT_PRIORITY; CONFIG_CHECK_INIT_PRIORITIES
 * fails the build otherwise. Init therefore neither blocks nor sleeps nor
 * submits work items; it only configures the GPIOs, registers the callbacks
 * with the parent and, in interrupt-driven mode, starts receive. Before the
 * kernel starts the system timer may not run, so uart_poll_out() then drops
 * the character at once while CTS is deasserted instead of waiting for it.
 *
 * Timing
 * ------
 *
 * Hardware flow control reacts within a bit time. This driver reacts in
 * software, so flow control is not byte-exact and the baud rate has to be
 * chosen with the reaction time in mind.
 *
 * Transmit: bytes already in the parent's hardware TX FIFO, or in a DMA
 * transfer that is being aborted, still go out after CTS is deasserted, and
 * the CTS GPIO interrupt latency adds to that. The peer must accept that
 * many bytes after it deasserts its RTS.
 *
 * Receive: after the condition that deasserts RTS (buffer at the high
 * watermark, data waiting in the parent's FIFO in direct receive, no next
 * buffer in asynchronous mode) RTS changes after the latency of the
 * interrupt that detects it plus the GPIO write. The peer then needs its own
 * reaction time to stop, and the character it is sending is completed. With
 * t_char = bits per character / baud rate (10 bits for 8N1), the peer sends
 * up to
 *
 *   overshoot = ceil((t_detect + t_rts + t_peer) / t_char) + 1
 *
 * characters after the condition, where t_detect includes any delay before
 * the parent raises its RX interrupt (a FIFO trigger level or receive
 * timeout). This must fit in the space above the high watermark (buffered),
 * in the parent's free FIFO space when its RX interrupt fires (direct) or in
 * the started buffer (asynchronous). Direct receive is the most sensitive: on
 * a parent with a single receive register and no FIFO there is no free space
 * at all, so the character the peer is sending when RTS changes overruns the
 * register unless the consumer has read the previous one; direct receive is
 * not suitable there unless the consumer keeps up by itself.
 */

#define DT_DRV_COMPAT zephyr_uart_sw_rts_cts

#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/ring_buffer.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(uart_sw_rts_cts, CONFIG_UART_LOG_LEVEL);

/* Bytes read from the parent UART per uart_fifo_read() call */
#define RX_CHUNK 16

/* Step of the uart_poll_out() busy-wait for CTS */
#define POLL_OUT_STEP_US 10

struct sw_rts_cts_config {
	const struct device *uart;
	struct gpio_dt_spec rts;
	struct gpio_dt_spec cts;
	/* Receive buffer, rx-buf-size bytes; direct receive if 0 */
	uint8_t *rx_buf;
	uint32_t rx_buf_size;
	/* Fill levels, in bytes, at which RTS is deasserted and asserted again */
	uint32_t rx_high;
	uint32_t rx_low;
	/* uart_poll_out() wait for CTS, 0 waits forever */
	uint32_t poll_out_timeout_us;
};

enum sw_rts_cts_mode {
	/* The parent supports both APIs, the consumer's first call decides */
	MODE_UNDECIDED,
	/* The parent is used through its interrupt-driven API */
	MODE_IRQ,
	/* The parent is used through its asynchronous API */
	MODE_ASYNC,
};

#ifdef CONFIG_UART_ASYNC_API
enum sw_rts_cts_tx_state {
	TX_IDLE,
	/* A parent transfer is running */
	TX_RUNNING,
	/* The parent transfer is being aborted because CTS was deasserted */
	TX_STOPPING_CTS,
	/* The parent transfer is being aborted by uart_tx_abort() */
	TX_STOPPING_USER,
	/* Waiting for CTS, no parent transfer running */
	TX_PAUSED,
};

/* Asynchronous mode state, protected by sw_rts_cts_data.lock */
struct sw_rts_cts_async {
	uart_callback_t cb;
	void *cb_data;

	const uint8_t *tx_buf;
	size_t tx_len;
	/* Bytes of tx_buf the parent has reported as sent */
	size_t tx_sent;
	int32_t tx_timeout;
	enum sw_rts_cts_tx_state tx_state;
	struct k_work_delayable tx_timeout_work;

	bool rx_en;
	/* uart_rx_disable() was called, UART_RX_DISABLED not seen yet */
	bool rx_stopping;
	/* The consumer provided the buffer that follows the parent's current one */
	bool rx_next;
	/* The parent's current buffer has no successor yet */
	bool rx_last;
	/* Buffer the parent refused with -EBUSY, given to it on its next request */
	uint8_t *rx_pending;
	size_t rx_pending_len;
};
#endif /* CONFIG_UART_ASYNC_API */

struct sw_rts_cts_data {
	const struct device *dev;

	/* Protects everything below except the consumer callback state */
	struct k_spinlock lock;
	/* enum sw_rts_cts_mode, changed only from MODE_UNDECIDED, with lock held */
	atomic_t mode;
	struct ring_buf rx_rb;
	/* Direct receive: received data is waiting in the parent's RX FIFO */
	bool rx_waiting;
	/* Direct receive: the parent's RX interrupt is masked while data waits */
	bool rx_masked;
	/* Direct receive: parent RX status the consumer last saw in this ISR */
	bool rx_seen;
	bool rx_seen_ready;
	/* Direct receive: bumped when the FIFO is found empty / data found waiting */
	uint32_t rx_drained_gen;
	uint32_t rx_waiting_gen;
	/* UART_ERROR_* flags raised by this driver, reported by uart_err_check() */
	int errors;
	/* RTS/CTS handling active, UART_CFG_FLOW_CTRL_RTS_CTS */
	bool flow_ctrl;
	bool rts_asserted;
	/* uart_poll_out() timed out, don't wait again until CTS is seen asserted */
	bool cts_timed_out;
	bool rx_irq_en;
	bool tx_irq_en;
	bool err_irq_en;

	struct gpio_callback cts_cb;

	/* Serializes calls to the consumer's interrupt callback */
	struct k_spinlock cb_lock;
	uart_irq_callback_user_data_t irq_cb;
	void *irq_cb_data;
	/* Consumer callback is running from kick_work, not the parent's ISR */
	bool in_kick;
	/* Interrupt-driven mode registered with the parent and receiving */
	bool irq_started;
	struct k_work kick_work;

#ifdef CONFIG_UART_ASYNC_API
	struct sw_rts_cts_async async;
#endif
};

static inline enum sw_rts_cts_mode mode_get(const struct device *dev)
{
	struct sw_rts_cts_data *data = dev->data;

	return (enum sw_rts_cts_mode)atomic_get(&data->mode);
}

/* Interrupt-driven mode without a receive buffer */
static inline bool rx_direct(const struct device *dev)
{
	const struct sw_rts_cts_config *cfg = dev->config;

	return cfg->rx_buf_size == 0U;
}

static bool cts_allows_tx(const struct device *dev)
{
	const struct sw_rts_cts_config *cfg = dev->config;
	const struct sw_rts_cts_data *data = dev->data;

	if (!data->flow_ctrl || cfg->cts.port == NULL) {
		return true;
	}

	/* Read the pin, not a cached state: this also runs with interrupts locked */
	return gpio_pin_get_dt(&cfg->cts) > 0;
}

static void rts_set(const struct device *dev, bool asserted)
{
	const struct sw_rts_cts_config *cfg = dev->config;
	struct sw_rts_cts_data *data = dev->data;
	int ret;

	if (cfg->rts.port == NULL) {
		return;
	}

	ret = gpio_pin_set_dt(&cfg->rts, asserted ? 1 : 0);
	if (ret < 0) {
		LOG_ERR("%s: setting RTS failed (%d)", dev->name, ret);
		return;
	}

	data->rts_asserted = asserted;
}

/*
 * Asynchronous mode: whether the peer may send. Must be called with
 * data->lock held.
 */
static bool async_rx_ready_locked(const struct device *dev)
{
#ifdef CONFIG_UART_ASYNC_API
	const struct sw_rts_cts_data *data = dev->data;

	return data->async.rx_en && !data->async.rx_stopping && !data->async.rx_last;
#else
	ARG_UNUSED(dev);

	return false;
#endif
}

/* Must be called with data->lock held */
static void rts_update_locked(const struct device *dev)
{
	const struct sw_rts_cts_config *cfg = dev->config;
	struct sw_rts_cts_data *data = dev->data;
	uint32_t used;

	if (!data->flow_ctrl || cfg->rts.port == NULL) {
		return;
	}

	if (mode_get(dev) != MODE_IRQ) {
		/* Undecided: the peer is held off until a mode starts receive */
		bool ready = async_rx_ready_locked(dev);

		if (ready != data->rts_asserted) {
			rts_set(dev, ready);
		}
		return;
	}

	if (rx_direct(dev)) {
		if (data->rx_waiting == data->rts_asserted) {
			rts_set(dev, !data->rx_waiting);
		}
		return;
	}

	used = ring_buf_size_get(&data->rx_rb);

	if (data->rts_asserted && used >= cfg->rx_high) {
		rts_set(dev, false);
	} else if (!data->rts_asserted && used <= cfg->rx_low) {
		rts_set(dev, true);
	}
}

/*
 * Enable the parent's TX interrupt only while the consumer wants it and CTS
 * allows transmission. Must be called with data->lock held.
 */
static void tx_irq_update_locked(const struct device *dev)
{
	const struct sw_rts_cts_config *cfg = dev->config;
	struct sw_rts_cts_data *data = dev->data;

	/* Not before parent_isr() is registered with the parent */
	if (!data->irq_started) {
		return;
	}

	if (data->tx_irq_en && cts_allows_tx(dev)) {
		uart_irq_tx_enable(cfg->uart);
	} else {
		uart_irq_tx_disable(cfg->uart);
	}
}

/* Must be called with data->lock held */
static void flow_ctrl_set_locked(const struct device *dev, bool enable)
{
	const struct sw_rts_cts_config *cfg = dev->config;
	struct sw_rts_cts_data *data = dev->data;

	enum sw_rts_cts_mode mode = mode_get(dev);

	data->flow_ctrl = enable;

	if (enable && mode != MODE_IRQ) {
		/* Undecided: async_rx_ready_locked() is false, the peer is held off */
		rts_set(dev, async_rx_ready_locked(dev));
	} else if (enable && rx_direct(dev)) {
		rts_set(dev, !data->rx_waiting);
	} else if (enable) {
		rts_set(dev, ring_buf_size_get(&data->rx_rb) < cfg->rx_high);
	} else {
		/* Leave RTS asserted, uart_line_ctrl_set() controls it from now on */
		rts_set(dev, true);
	}

	if (mode == MODE_IRQ) {
		tx_irq_update_locked(dev);
	}
}

#ifdef CONFIG_UART_ASYNC_API
static void async_tx_cts_update(const struct device *dev);
#endif

static void rx_drain(const struct device *dev)
{
	const struct sw_rts_cts_config *cfg = dev->config;
	struct sw_rts_cts_data *data = dev->data;
	uint8_t chunk[RX_CHUNK];

	while (uart_irq_rx_ready(cfg->uart) > 0) {
		int len = uart_fifo_read(cfg->uart, chunk, sizeof(chunk));

		if (len <= 0) {
			break;
		}

		K_SPINLOCK(&data->lock) {
			uint32_t put = ring_buf_put(&data->rx_rb, chunk, len);

			if (put < (uint32_t)len) {
				/* The peer ignored RTS for longer than the headroom allows */
				data->errors |= UART_ERROR_OVERRUN;
			}
			rts_update_locked(dev);
		}
	}
}

static bool rx_pending(const struct device *dev, uint32_t *buffered)
{
	struct sw_rts_cts_data *data = dev->data;
	bool pending = false;

	K_SPINLOCK(&data->lock) {
		*buffered = ring_buf_size_get(&data->rx_rb);
		pending = data->rx_irq_en && *buffered > 0;
	}

	return pending;
}

/*
 * Call the consumer's callback while it has something to do. Must be called
 * with data->cb_lock held.
 *
 * A hardware RX interrupt stays pending until its FIFO is drained, so keep
 * calling the callback while the consumer makes progress on buffered data.
 * TX needs no loop here: the parent's TX interrupt fires again by itself
 * while it stays enabled.
 */
static void consumer_dispatch_locked(const struct device *dev)
{
	struct sw_rts_cts_data *data = dev->data;
	uint32_t before;
	uint32_t after;

	if (data->irq_cb == NULL) {
		return;
	}

	if (!rx_pending(dev, &before) &&
	    (data->in_kick || !(data->tx_irq_en || data->err_irq_en))) {
		return;
	}

	while (true) {
		data->irq_cb(dev, data->irq_cb_data);

		if (!rx_pending(dev, &after) || after >= before) {
			break;
		}
		before = after;
	}
}

/*
 * Direct receive, at the end of a parent interrupt: make RTS follow the
 * parent's RX FIFO, and mask the parent's RX interrupt while data waits that
 * the consumer does not take from interrupt context.
 *
 * While the consumer has its RX interrupt enabled it takes data from its
 * callback, and the parent interrupts again for anything left, so RTS stays
 * asserted. Otherwise the parent's status decides. It was latched once in
 * this interrupt, by the consumer's uart_irq_update() or by parent_isr();
 * latching it again could acknowledge other interrupt sources. If the
 * consumer checked uart_irq_rx_ready() during its callback, its last answer
 * is the freshest view of the FIFO.
 */
static void rx_direct_update(const struct device *dev, uint32_t drained_gen)
{
	const struct sw_rts_cts_config *cfg = dev->config;
	struct sw_rts_cts_data *data = dev->data;

	K_SPINLOCK(&data->lock) {
		bool waiting;

		if (data->rx_masked || data->rx_drained_gen != drained_gen) {
			/*
			 * Masked: the parent reports no RX status. Drained: uart_poll_in()
			 * found the FIFO empty after this status was latched.
			 */
			K_SPINLOCK_BREAK;
		}

		if (data->rx_irq_en) {
			waiting = false;
		} else if (data->rx_seen) {
			waiting = data->rx_seen_ready;
		} else {
			waiting = uart_irq_rx_ready(cfg->uart) > 0;
		}

		data->rx_waiting = waiting;
		if (waiting) {
			data->rx_waiting_gen++;
			uart_irq_rx_disable(cfg->uart);
			data->rx_masked = true;
		}
		rts_update_locked(dev);
	}
}

/*
 * Direct receive: uart_poll_in() found the parent's RX FIFO empty. Ignored if
 * an interrupt found data waiting since waiting_gen was sampled, before the
 * parent was polled.
 */
static void rx_direct_drained(const struct device *dev, uint32_t waiting_gen)
{
	const struct sw_rts_cts_config *cfg = dev->config;
	struct sw_rts_cts_data *data = dev->data;

	K_SPINLOCK(&data->lock) {
		if (data->rx_waiting_gen != waiting_gen) {
			K_SPINLOCK_BREAK;
		}

		data->rx_drained_gen++;
		data->rx_waiting = false;
		if (data->rx_masked) {
			/* Interrupts again at once if data arrived meanwhile */
			data->rx_masked = false;
			uart_irq_rx_enable(cfg->uart);
		}
		rts_update_locked(dev);
	}
}

/* Direct receive: parent_isr() */
static void parent_isr_direct(const struct device *uart, const struct device *dev)
{
	struct sw_rts_cts_data *data = dev->data;
	uint32_t drained_gen;
	bool cb_runs;

	K_SPINLOCK(&data->lock) {
		drained_gen = data->rx_drained_gen;
		data->rx_seen = false;
	}

	K_SPINLOCK(&data->cb_lock) {
		cb_runs = data->irq_cb != NULL &&
			  (data->rx_irq_en || data->tx_irq_en || data->err_irq_en);

		if (cb_runs) {
			/* Its uart_irq_update() latches the parent's status, once */
			data->irq_cb(dev, data->irq_cb_data);
		} else {
			uart_irq_update(uart);
		}
	}

	rx_direct_update(dev, drained_gen);
}

static void parent_isr(const struct device *uart, void *user_data)
{
	const struct device *dev = user_data;
	struct sw_rts_cts_data *data = dev->data;

	if (rx_direct(dev)) {
		parent_isr_direct(uart, dev);
		return;
	}

	uart_irq_update(uart);
	rx_drain(dev);

	K_SPINLOCK(&data->cb_lock) {
		consumer_dispatch_locked(dev);
	}
}

static void kick_handler(struct k_work *work)
{
	struct sw_rts_cts_data *data = CONTAINER_OF(work, struct sw_rts_cts_data, kick_work);

	K_SPINLOCK(&data->cb_lock) {
		data->in_kick = true;
		consumer_dispatch_locked(data->dev);
		data->in_kick = false;
	}
}

static void cts_changed(const struct device *port, struct gpio_callback *cb, gpio_port_pins_t pins)
{
	struct sw_rts_cts_data *data = CONTAINER_OF(cb, struct sw_rts_cts_data, cts_cb);
	const struct device *dev = data->dev;

	ARG_UNUSED(port);
	ARG_UNUSED(pins);

	K_SPINLOCK(&data->lock) {
		if (cts_allows_tx(dev)) {
			data->cts_timed_out = false;
		}
		if (mode_get(dev) == MODE_IRQ) {
			tx_irq_update_locked(dev);
		}
	}

#ifdef CONFIG_UART_ASYNC_API
	/* uart_tx() checks CTS itself if it decides the mode after this */
	if (mode_get(dev) == MODE_ASYNC) {
		async_tx_cts_update(dev);
	}
#endif
}

/*
 * Start interrupt-driven mode: register with the parent and start receive.
 * The mode must already be MODE_IRQ. The parent is called without data->lock
 * held, because some drivers call their interrupt callback synchronously from
 * uart_irq_rx_enable() and parent_isr() takes the lock.
 */
static int irq_start(const struct device *dev)
{
	const struct sw_rts_cts_config *cfg = dev->config;
	struct sw_rts_cts_data *data = dev->data;
	bool err_en;
	int ret;

	ret = uart_irq_callback_user_data_set(cfg->uart, parent_isr, (void *)dev);
	if (ret < 0) {
		return ret;
	}

	K_SPINLOCK(&data->lock) {
		err_en = data->err_irq_en;
	}

	if (err_en) {
		uart_irq_err_enable(cfg->uart);
	}

	uart_irq_rx_enable(cfg->uart);

	/* Then tell the peer it may send */
	K_SPINLOCK(&data->lock) {
		if (err_en && !data->err_irq_en) {
			/* Disabled by the consumer meanwhile */
			uart_irq_err_disable(cfg->uart);
		}
		data->irq_started = true;
		rts_update_locked(dev);
		tx_irq_update_locked(dev);
	}

	return 0;
}

/*
 * Whether the instance is in the given mode, deciding it if it is still
 * undecided. Once decided, the mode never changes.
 */
static bool mode_claim(const struct device *dev, enum sw_rts_cts_mode want)
{
	struct sw_rts_cts_data *data = dev->data;
	enum sw_rts_cts_mode mode = mode_get(dev);
	bool start = false;
	int ret;

	if (mode != MODE_UNDECIDED) {
		return mode == want;
	}

	K_SPINLOCK(&data->lock) {
		if (mode_get(dev) != MODE_UNDECIDED) {
			K_SPINLOCK_BREAK;
		}

		/*
		 * Asynchronous: parent_async_cb() was registered at init and RTS
		 * stays deasserted until the consumer provides buffers.
		 */
		atomic_set(&data->mode, want);
		start = (want == MODE_IRQ);
	}

	if (start) {
#ifdef CONFIG_UART_ASYNC_API
		const struct sw_rts_cts_config *cfg = dev->config;

		/*
		 * Registered at init to probe the parent, no transfer was started.
		 * parent_async_cb() ignores events in interrupt-driven mode, for
		 * drivers that refuse a NULL callback.
		 */
		(void)uart_callback_set(cfg->uart, NULL, NULL);
#endif
		ret = irq_start(dev);
		if (ret < 0) {
			LOG_ERR("%s: starting interrupt-driven mode failed (%d)", dev->name, ret);
			return false;
		}
	}

	return mode_get(dev) == want;
}

static int sw_rts_cts_poll_in(const struct device *dev, unsigned char *c)
{
	const struct sw_rts_cts_config *cfg = dev->config;
	struct sw_rts_cts_data *data = dev->data;
	uint32_t got = 0;

	if (!mode_claim(dev, MODE_IRQ)) {
		return -ENOTSUP;
	}

	if (rx_direct(dev)) {
		uint32_t waiting_gen;
		int ret;

		K_SPINLOCK(&data->lock) {
			waiting_gen = data->rx_waiting_gen;
		}

		ret = uart_poll_in(cfg->uart, c);
		if (ret == -1) {
			rx_direct_drained(dev, waiting_gen);
		}

		return ret;
	}

	K_SPINLOCK(&data->lock) {
		got = ring_buf_get(&data->rx_rb, c, 1);
		rts_update_locked(dev);
	}

	return got == 1 ? 0 : -1;
}

static bool poll_out_wait_cts(const struct device *dev)
{
	const struct sw_rts_cts_config *cfg = dev->config;
	struct sw_rts_cts_data *data = dev->data;
	uint32_t waited = 0;

	while (!cts_allows_tx(dev)) {
		/* k_busy_wait() may not advance before the system timer runs */
		if (data->cts_timed_out || k_is_pre_kernel()) {
			return false;
		}

		if (cfg->poll_out_timeout_us != 0U && waited >= cfg->poll_out_timeout_us) {
			data->cts_timed_out = true;
			return false;
		}

		k_busy_wait(POLL_OUT_STEP_US);
		waited += POLL_OUT_STEP_US;
	}

	data->cts_timed_out = false;

	return true;
}

static void sw_rts_cts_poll_out(const struct device *dev, unsigned char c)
{
	const struct sw_rts_cts_config *cfg = dev->config;

	if (!poll_out_wait_cts(dev)) {
		return;
	}

	uart_poll_out(cfg->uart, c);
}

static int sw_rts_cts_err_check(const struct device *dev)
{
	const struct sw_rts_cts_config *cfg = dev->config;
	struct sw_rts_cts_data *data = dev->data;
	int errors = uart_err_check(cfg->uart);

	if (errors < 0) {
		errors = 0;
	}

	K_SPINLOCK(&data->lock) {
		errors |= data->errors;
		data->errors = 0;
	}

	return errors;
}

#ifdef CONFIG_UART_USE_RUNTIME_CONFIGURE
static int sw_rts_cts_configure(const struct device *dev, const struct uart_config *ucfg)
{
	const struct sw_rts_cts_config *cfg = dev->config;
	struct sw_rts_cts_data *data = dev->data;
	struct uart_config parent_cfg = *ucfg;
	int ret;

	if (ucfg->flow_ctrl != UART_CFG_FLOW_CTRL_NONE &&
	    ucfg->flow_ctrl != UART_CFG_FLOW_CTRL_RTS_CTS) {
		return -ENOTSUP;
	}

	/* The parent never handles flow control itself */
	parent_cfg.flow_ctrl = UART_CFG_FLOW_CTRL_NONE;

	ret = uart_configure(cfg->uart, &parent_cfg);
	if (ret < 0) {
		return ret;
	}

	K_SPINLOCK(&data->lock) {
		if (mode_get(dev) == MODE_IRQ) {
			/* Some parents disable their interrupts when reconfigured */
			if (!data->rx_masked) {
				uart_irq_rx_enable(cfg->uart);
			}
			if (data->err_irq_en) {
				uart_irq_err_enable(cfg->uart);
			}
		}
		flow_ctrl_set_locked(dev, ucfg->flow_ctrl == UART_CFG_FLOW_CTRL_RTS_CTS);
	}

#ifdef CONFIG_UART_ASYNC_API
	if (mode_get(dev) == MODE_ASYNC) {
		/* Start a transfer waiting for CTS, or stop one CTS no longer allows */
		async_tx_cts_update(dev);
	}
#endif

	return 0;
}

static int sw_rts_cts_config_get(const struct device *dev, struct uart_config *ucfg)
{
	const struct sw_rts_cts_config *cfg = dev->config;
	const struct sw_rts_cts_data *data = dev->data;
	int ret;

	ret = uart_config_get(cfg->uart, ucfg);
	if (ret < 0) {
		return ret;
	}

	ucfg->flow_ctrl = data->flow_ctrl ? UART_CFG_FLOW_CTRL_RTS_CTS : UART_CFG_FLOW_CTRL_NONE;

	return 0;
}
#endif /* CONFIG_UART_USE_RUNTIME_CONFIGURE */

static int sw_rts_cts_fifo_fill(const struct device *dev, const uint8_t *tx_data, int size)
{
	const struct sw_rts_cts_config *cfg = dev->config;
	struct sw_rts_cts_data *data = dev->data;

	if (!mode_claim(dev, MODE_IRQ)) {
		return -ENOTSUP;
	}

	if (data->in_kick) {
		return 0;
	}

	if (!cts_allows_tx(dev)) {
		/* CTS dropped and its interrupt has not been handled yet */
		K_SPINLOCK(&data->lock) {
			tx_irq_update_locked(dev);
		}
		return 0;
	}

	return uart_fifo_fill(cfg->uart, tx_data, size);
}

static int sw_rts_cts_fifo_read(const struct device *dev, uint8_t *rx_data, const int size)
{
	const struct sw_rts_cts_config *cfg = dev->config;
	struct sw_rts_cts_data *data = dev->data;
	uint32_t got = 0;

	if (!mode_claim(dev, MODE_IRQ)) {
		return -ENOTSUP;
	}

	if (rx_direct(dev)) {
		/* Called from the consumer's callback, in the parent's interrupt handler */
		return uart_fifo_read(cfg->uart, rx_data, size);
	}

	if (size <= 0) {
		return 0;
	}

	K_SPINLOCK(&data->lock) {
		got = ring_buf_get(&data->rx_rb, rx_data, size);
		rts_update_locked(dev);
	}

	return got;
}

static void sw_rts_cts_irq_tx_enable(const struct device *dev)
{
	struct sw_rts_cts_data *data = dev->data;

	if (!mode_claim(dev, MODE_IRQ)) {
		return;
	}

	K_SPINLOCK(&data->lock) {
		data->tx_irq_en = true;
		tx_irq_update_locked(dev);
	}
}

static void sw_rts_cts_irq_tx_disable(const struct device *dev)
{
	struct sw_rts_cts_data *data = dev->data;

	if (mode_get(dev) != MODE_IRQ) {
		return;
	}

	K_SPINLOCK(&data->lock) {
		data->tx_irq_en = false;
		tx_irq_update_locked(dev);
	}
}

static int sw_rts_cts_irq_tx_ready(const struct device *dev)
{
	const struct sw_rts_cts_config *cfg = dev->config;
	const struct sw_rts_cts_data *data = dev->data;

	if (mode_get(dev) != MODE_IRQ || !data->tx_irq_en || data->in_kick || !cts_allows_tx(dev)) {
		return 0;
	}

	return uart_irq_tx_ready(cfg->uart);
}

static int sw_rts_cts_irq_tx_complete(const struct device *dev)
{
	const struct sw_rts_cts_config *cfg = dev->config;

	if (mode_get(dev) != MODE_IRQ) {
		return 0;
	}

	return uart_irq_tx_complete(cfg->uart);
}

static void sw_rts_cts_irq_rx_enable(const struct device *dev)
{
	const struct sw_rts_cts_config *cfg = dev->config;
	struct sw_rts_cts_data *data = dev->data;
	bool kick = false;

	if (!mode_claim(dev, MODE_IRQ)) {
		return;
	}

	K_SPINLOCK(&data->lock) {
		data->rx_irq_en = true;

		if (rx_direct(dev)) {
			/* The consumer takes data from now on, waiting data included */
			data->rx_waiting = false;
			if (data->rx_masked) {
				data->rx_masked = false;
				uart_irq_rx_enable(cfg->uart);
			}
			rts_update_locked(dev);
		} else {
			kick = !ring_buf_is_empty(&data->rx_rb);
		}
	}

	if (kick) {
		(void)k_work_submit(&data->kick_work);
	}
}

static void sw_rts_cts_irq_rx_disable(const struct device *dev)
{
	struct sw_rts_cts_data *data = dev->data;

	if (mode_get(dev) != MODE_IRQ) {
		return;
	}

	K_SPINLOCK(&data->lock) {
		data->rx_irq_en = false;
	}
}

static int sw_rts_cts_irq_rx_ready(const struct device *dev)
{
	const struct sw_rts_cts_config *cfg = dev->config;
	struct sw_rts_cts_data *data = dev->data;
	int ready = 0;

	if (mode_get(dev) != MODE_IRQ) {
		return 0;
	}

	if (rx_direct(dev)) {
		/* Called from the consumer's callback, in the parent's interrupt handler */
		bool parent_ready = uart_irq_rx_ready(cfg->uart) > 0;

		K_SPINLOCK(&data->lock) {
			data->rx_seen = true;
			data->rx_seen_ready = parent_ready;
			ready = data->rx_irq_en && parent_ready;
		}

		return ready;
	}

	K_SPINLOCK(&data->lock) {
		ready = data->rx_irq_en && !ring_buf_is_empty(&data->rx_rb);
	}

	return ready;
}

static void sw_rts_cts_irq_err_enable(const struct device *dev)
{
	const struct sw_rts_cts_config *cfg = dev->config;
	struct sw_rts_cts_data *data = dev->data;

	/* Applied by irq_start() if the mode is still undecided */
	K_SPINLOCK(&data->lock) {
		data->err_irq_en = true;
		if (mode_get(dev) == MODE_IRQ) {
			uart_irq_err_enable(cfg->uart);
		}
	}
}

static void sw_rts_cts_irq_err_disable(const struct device *dev)
{
	const struct sw_rts_cts_config *cfg = dev->config;
	struct sw_rts_cts_data *data = dev->data;

	K_SPINLOCK(&data->lock) {
		data->err_irq_en = false;
		if (mode_get(dev) == MODE_IRQ) {
			uart_irq_err_disable(cfg->uart);
		}
	}
}

static int sw_rts_cts_irq_is_pending(const struct device *dev)
{
	return sw_rts_cts_irq_rx_ready(dev) || sw_rts_cts_irq_tx_ready(dev);
}

static void sw_rts_cts_irq_update(const struct device *dev)
{
	const struct sw_rts_cts_config *cfg = dev->config;

	if (mode_get(dev) == MODE_IRQ && rx_direct(dev)) {
		/* The consumer's callback runs in the parent's interrupt handler */
		uart_irq_update(cfg->uart);
	}

	/* Buffered: the parent's status was latched by parent_isr() before the callback */
}

static void sw_rts_cts_irq_callback_set(const struct device *dev, uart_irq_callback_user_data_t cb,
					void *user_data)
{
	struct sw_rts_cts_data *data = dev->data;

	if (!mode_claim(dev, MODE_IRQ)) {
		/* uart_irq_callback_set() reports success all the same */
		LOG_ERR("%s: interrupt-driven API used in asynchronous mode", dev->name);
		return;
	}

	K_SPINLOCK(&data->cb_lock) {
		data->irq_cb = cb;
		data->irq_cb_data = user_data;
	}
}

#ifdef CONFIG_UART_ASYNC_API
static void async_evt(const struct device *dev, struct uart_event *evt)
{
	struct sw_rts_cts_data *data = dev->data;
	uart_callback_t cb;
	void *cb_data;

	K_SPINLOCK(&data->lock) {
		cb = data->async.cb;
		cb_data = data->async.cb_data;
	}

	if (cb != NULL) {
		cb(dev, evt, cb_data);
	}
}

static void async_simple_evt(const struct device *dev, enum uart_event_type type)
{
	struct uart_event evt = {.type = type};

	async_evt(dev, &evt);
}

static void async_tx_evt(const struct device *dev, enum uart_event_type type, const uint8_t *buf,
			 size_t len)
{
	struct uart_event evt = {
		.type = type,
		.data.tx = {.buf = buf, .len = len},
	};

	async_evt(dev, &evt);
}

/*
 * End the consumer's transfer. Must be called with data->lock held; the
 * caller reports the returned buffer after releasing the lock.
 */
static const uint8_t *async_tx_end_locked(const struct device *dev)
{
	struct sw_rts_cts_data *data = dev->data;
	const uint8_t *buf = data->async.tx_buf;

	(void)k_work_cancel_delayable(&data->async.tx_timeout_work);
	data->async.tx_state = TX_IDLE;
	data->async.tx_buf = NULL;

	return buf;
}

/* Wait for CTS. Must be called with data->lock held. */
static void async_tx_pause_locked(const struct device *dev)
{
	struct sw_rts_cts_data *data = dev->data;

	data->async.tx_state = TX_PAUSED;

	if (data->async.tx_timeout != SYS_FOREVER_US) {
		(void)k_work_reschedule(&data->async.tx_timeout_work,
					K_USEC(data->async.tx_timeout));
	}
}

/*
 * Hand the rest of the consumer's buffer to the parent. The state must
 * already be TX_RUNNING. Returns the parent's error, after which the state
 * is unchanged and the caller ends the transfer.
 */
static int async_tx_start(const struct device *dev, const uint8_t *buf, size_t len)
{
	const struct sw_rts_cts_config *cfg = dev->config;
	struct sw_rts_cts_data *data = dev->data;
	bool do_abort = false;
	int ret;

	ret = uart_tx(cfg->uart, buf, len, SYS_FOREVER_US);
	if (ret < 0) {
		return ret;
	}

	/*
	 * CTS may have been deasserted while the transfer was being started, in
	 * which case its interrupt found no transfer to abort.
	 */
	K_SPINLOCK(&data->lock) {
		if (data->async.tx_state == TX_STOPPING_CTS ||
		    (data->async.tx_state == TX_RUNNING && !cts_allows_tx(dev))) {
			data->async.tx_state = TX_STOPPING_CTS;
			do_abort = true;
		}
	}

	if (do_abort) {
		/* Fails if the transfer completed meanwhile, UART_TX_DONE follows */
		(void)uart_tx_abort(cfg->uart);
	}

	return 0;
}

/* Restart a transfer that waited for CTS, ending it if the parent refuses */
static void async_tx_resume(const struct device *dev, const uint8_t *buf, size_t len)
{
	struct sw_rts_cts_data *data = dev->data;
	const uint8_t *end_buf = NULL;
	size_t sent = 0;

	if (async_tx_start(dev, buf, len) == 0) {
		return;
	}

	K_SPINLOCK(&data->lock) {
		if (data->async.tx_state == TX_RUNNING) {
			sent = data->async.tx_sent;
			end_buf = async_tx_end_locked(dev);
		}
	}

	if (end_buf != NULL) {
		async_tx_evt(dev, UART_TX_ABORTED, end_buf, sent);
	}
}

/* React to the current CTS level: stop a running transfer or resume a paused one */
static void async_tx_cts_update(const struct device *dev)
{
	const struct sw_rts_cts_config *cfg = dev->config;
	struct sw_rts_cts_data *data = dev->data;
	bool allow = cts_allows_tx(dev);
	bool do_abort = false;
	const uint8_t *buf = NULL;
	size_t len = 0;

	K_SPINLOCK(&data->lock) {
		if (!allow && data->async.tx_state == TX_RUNNING) {
			data->async.tx_state = TX_STOPPING_CTS;
			do_abort = true;
		} else if (allow && data->async.tx_state == TX_PAUSED) {
			(void)k_work_cancel_delayable(&data->async.tx_timeout_work);
			data->async.tx_state = TX_RUNNING;
			buf = &data->async.tx_buf[data->async.tx_sent];
			len = data->async.tx_len - data->async.tx_sent;
		}
	}

	if (do_abort) {
		/* Fails if the transfer completed meanwhile, UART_TX_DONE follows */
		(void)uart_tx_abort(cfg->uart);
	}

	if (buf != NULL) {
		async_tx_resume(dev, buf, len);
	}
}

static void async_tx_timeout_handler(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct sw_rts_cts_async *async =
		CONTAINER_OF(dwork, struct sw_rts_cts_async, tx_timeout_work);
	struct sw_rts_cts_data *data = CONTAINER_OF(async, struct sw_rts_cts_data, async);
	const struct device *dev = data->dev;
	const uint8_t *buf = NULL;
	size_t sent = 0;

	K_SPINLOCK(&data->lock) {
		if (data->async.tx_state == TX_PAUSED) {
			sent = data->async.tx_sent;
			buf = async_tx_end_locked(dev);
		}
	}

	if (buf != NULL) {
		async_tx_evt(dev, UART_TX_ABORTED, buf, sent);
	}
}

static void async_on_tx_done(const struct device *dev)
{
	struct sw_rts_cts_data *data = dev->data;
	const uint8_t *buf = NULL;
	size_t len = 0;

	K_SPINLOCK(&data->lock) {
		if (data->async.tx_state != TX_IDLE && data->async.tx_state != TX_PAUSED) {
			len = data->async.tx_len;
			buf = async_tx_end_locked(dev);
		}
	}

	if (buf != NULL) {
		async_tx_evt(dev, UART_TX_DONE, buf, len);
	}
}

static void async_on_tx_aborted(const struct device *dev, size_t parent_sent)
{
	struct sw_rts_cts_data *data = dev->data;
	enum uart_event_type type = UART_TX_ABORTED;
	const uint8_t *end_buf = NULL;
	const uint8_t *buf = NULL;
	size_t len = 0;

	K_SPINLOCK(&data->lock) {
		enum sw_rts_cts_tx_state state = data->async.tx_state;

		if (state == TX_IDLE || state == TX_PAUSED) {
			K_SPINLOCK_BREAK;
		}

		data->async.tx_sent += MIN(parent_sent, data->async.tx_len - data->async.tx_sent);
		len = data->async.tx_sent;

		if (len == data->async.tx_len) {
			type = UART_TX_DONE;
			end_buf = async_tx_end_locked(dev);
		} else if (state == TX_STOPPING_USER) {
			end_buf = async_tx_end_locked(dev);
		} else if (cts_allows_tx(dev)) {
			/* CTS came back before the abort completed, or the parent aborted */
			data->async.tx_state = TX_RUNNING;
			buf = &data->async.tx_buf[len];
			len = data->async.tx_len - len;
		} else {
			async_tx_pause_locked(dev);
		}
	}

	if (end_buf != NULL) {
		async_tx_evt(dev, type, end_buf, len);
	} else if (buf != NULL) {
		async_tx_resume(dev, buf, len);
	}
}

static void async_on_rx_buf_request(const struct device *dev)
{
	const struct sw_rts_cts_config *cfg = dev->config;
	struct sw_rts_cts_data *data = dev->data;
	uint8_t *buf;
	size_t len;

	K_SPINLOCK(&data->lock) {
		buf = data->async.rx_pending;
		len = data->async.rx_pending_len;
		data->async.rx_pending = NULL;
	}

	if (buf != NULL && uart_rx_buf_rsp(cfg->uart, buf, len) < 0) {
		LOG_ERR("%s: parent refused the next RX buffer", dev->name);
	}
}

static void async_on_rx_buf_released(const struct device *dev, struct uart_event *evt)
{
	struct sw_rts_cts_data *data = dev->data;
	bool request = false;

	K_SPINLOCK(&data->lock) {
		if (!data->async.rx_en || data->async.rx_stopping) {
			K_SPINLOCK_BREAK;
		}

		/*
		 * The parent moves on to the buffer the consumer provided last, if
		 * any, and stops otherwise. Either way it has no buffer after the
		 * current one.
		 */
		request = data->async.rx_next;
		data->async.rx_next = false;
		data->async.rx_last = true;
		rts_update_locked(dev);
	}

	async_evt(dev, evt);

	if (request) {
		async_simple_evt(dev, UART_RX_BUF_REQUEST);
	}
}

static void async_on_rx_disabled(const struct device *dev, struct uart_event *evt)
{
	struct sw_rts_cts_data *data = dev->data;
	uint8_t *pending;

	K_SPINLOCK(&data->lock) {
		pending = data->async.rx_pending;
		data->async.rx_pending = NULL;
		data->async.rx_en = false;
		data->async.rx_stopping = false;
		data->async.rx_next = false;
		data->async.rx_last = false;
		rts_update_locked(dev);
	}

	if (pending != NULL) {
		/* The parent never got this buffer, release it on its behalf */
		struct uart_event released = {
			.type = UART_RX_BUF_RELEASED,
			.data.rx_buf.buf = pending,
		};

		async_evt(dev, &released);
	}

	async_evt(dev, evt);
}

static void parent_async_cb(const struct device *uart, struct uart_event *evt, void *user_data)
{
	const struct device *dev = user_data;

	ARG_UNUSED(uart);

	/* Left registered with parents that refuse to unregister it */
	if (mode_get(dev) != MODE_ASYNC) {
		return;
	}

	switch (evt->type) {
	case UART_TX_DONE:
		async_on_tx_done(dev);
		break;
	case UART_TX_ABORTED:
		async_on_tx_aborted(dev, evt->data.tx.len);
		break;
	case UART_RX_BUF_REQUEST:
		async_on_rx_buf_request(dev);
		break;
	case UART_RX_BUF_RELEASED:
		async_on_rx_buf_released(dev, evt);
		break;
	case UART_RX_DISABLED:
		async_on_rx_disabled(dev, evt);
		break;
	default:
		/* UART_RX_RDY, UART_RX_STOPPED: the buffers are the consumer's */
		async_evt(dev, evt);
		break;
	}
}

static int sw_rts_cts_callback_set(const struct device *dev, uart_callback_t callback,
				   void *user_data)
{
	struct sw_rts_cts_data *data = dev->data;

	if (!mode_claim(dev, MODE_ASYNC)) {
		return -ENOTSUP;
	}

	K_SPINLOCK(&data->lock) {
		data->async.cb = callback;
		data->async.cb_data = user_data;
	}

	return 0;
}

static int sw_rts_cts_tx(const struct device *dev, const uint8_t *buf, size_t len, int32_t timeout)
{
	struct sw_rts_cts_data *data = dev->data;
	bool start = false;
	int ret = 0;

	if (!mode_claim(dev, MODE_ASYNC)) {
		return -ENOTSUP;
	}

	K_SPINLOCK(&data->lock) {
		if (data->async.tx_state != TX_IDLE) {
			ret = -EBUSY;
			K_SPINLOCK_BREAK;
		}

		data->async.tx_buf = buf;
		data->async.tx_len = len;
		data->async.tx_sent = 0;
		data->async.tx_timeout = timeout;

		if (cts_allows_tx(dev)) {
			data->async.tx_state = TX_RUNNING;
			start = true;
		} else {
			async_tx_pause_locked(dev);
		}
	}

	if (start) {
		ret = async_tx_start(dev, buf, len);
		if (ret < 0) {
			K_SPINLOCK(&data->lock) {
				(void)async_tx_end_locked(dev);
			}
		}
	}

	return ret;
}

static int sw_rts_cts_tx_abort(const struct device *dev)
{
	const struct sw_rts_cts_config *cfg = dev->config;
	struct sw_rts_cts_data *data = dev->data;
	const uint8_t *buf = NULL;
	bool do_abort = false;
	size_t sent = 0;
	int ret = 0;

	if (mode_get(dev) == MODE_IRQ) {
		return -ENOTSUP;
	}

	K_SPINLOCK(&data->lock) {
		switch (data->async.tx_state) {
		case TX_IDLE:
			ret = -EFAULT;
			break;
		case TX_PAUSED:
			sent = data->async.tx_sent;
			buf = async_tx_end_locked(dev);
			break;
		case TX_RUNNING:
			do_abort = true;
			data->async.tx_state = TX_STOPPING_USER;
			break;
		default:
			/* An abort is already in progress */
			data->async.tx_state = TX_STOPPING_USER;
			break;
		}
	}

	if (do_abort) {
		/* Fails if the transfer completed meanwhile, UART_TX_DONE follows */
		(void)uart_tx_abort(cfg->uart);
	}

	if (buf != NULL) {
		async_tx_evt(dev, UART_TX_ABORTED, buf, sent);
	}

	return ret;
}

static int sw_rts_cts_rx_enable(const struct device *dev, uint8_t *buf, size_t len, int32_t timeout)
{
	const struct sw_rts_cts_config *cfg = dev->config;
	struct sw_rts_cts_data *data = dev->data;
	int ret = 0;

	if (!mode_claim(dev, MODE_ASYNC)) {
		return -ENOTSUP;
	}

	K_SPINLOCK(&data->lock) {
		if (data->async.rx_en) {
			ret = -EBUSY;
			K_SPINLOCK_BREAK;
		}

		data->async.rx_en = true;
		data->async.rx_stopping = false;
		data->async.rx_next = false;
		/* RTS stays deasserted until the consumer answers the request below */
		data->async.rx_last = true;
		data->async.rx_pending = NULL;
	}

	if (ret < 0) {
		return ret;
	}

	ret = uart_rx_enable(cfg->uart, buf, len, timeout);

	K_SPINLOCK(&data->lock) {
		if (ret < 0) {
			data->async.rx_en = false;
		}
		rts_update_locked(dev);
	}

	if (ret == 0) {
		async_simple_evt(dev, UART_RX_BUF_REQUEST);
	}

	return ret;
}

static int sw_rts_cts_rx_buf_rsp(const struct device *dev, uint8_t *buf, size_t len)
{
	const struct sw_rts_cts_config *cfg = dev->config;
	struct sw_rts_cts_data *data = dev->data;
	int ret = 0;

	if (mode_get(dev) == MODE_IRQ) {
		return -ENOTSUP;
	}

	K_SPINLOCK(&data->lock) {
		if (!data->async.rx_en || data->async.rx_stopping) {
			ret = -EACCES;
		} else if (data->async.rx_next || data->async.rx_pending != NULL) {
			ret = -EBUSY;
		}
	}

	if (ret < 0) {
		return ret;
	}

	ret = uart_rx_buf_rsp(cfg->uart, buf, len);

	K_SPINLOCK(&data->lock) {
		if (ret == -EBUSY) {
			/* The parent still holds the previous buffer as its next one */
			data->async.rx_pending = buf;
			data->async.rx_pending_len = len;
			ret = 0;
		}

		if (ret == 0) {
			data->async.rx_next = true;
			data->async.rx_last = false;
			rts_update_locked(dev);
		}
	}

	return ret;
}

static int sw_rts_cts_rx_disable(const struct device *dev)
{
	const struct sw_rts_cts_config *cfg = dev->config;
	struct sw_rts_cts_data *data = dev->data;
	int ret = 0;

	if (mode_get(dev) == MODE_IRQ) {
		return -ENOTSUP;
	}

	K_SPINLOCK(&data->lock) {
		if (!data->async.rx_en) {
			ret = -EFAULT;
			K_SPINLOCK_BREAK;
		}

		data->async.rx_stopping = true;
		rts_update_locked(dev);
	}

	if (ret < 0) {
		return ret;
	}

	return uart_rx_disable(cfg->uart);
}
#endif /* CONFIG_UART_ASYNC_API */

#ifdef CONFIG_UART_LINE_CTRL
static int sw_rts_cts_line_ctrl_set(const struct device *dev, uint32_t ctrl, uint32_t val)
{
	const struct sw_rts_cts_config *cfg = dev->config;
	struct sw_rts_cts_data *data = dev->data;
	int ret = 0;

	if (ctrl != UART_LINE_CTRL_RTS) {
		return uart_line_ctrl_set(cfg->uart, ctrl, val);
	}

	if (cfg->rts.port == NULL) {
		return -ENOTSUP;
	}

	K_SPINLOCK(&data->lock) {
		if (data->flow_ctrl) {
			/* RTS belongs to flow control, disable it with uart_configure() first */
			ret = -EBUSY;
			K_SPINLOCK_BREAK;
		}
		rts_set(dev, val != 0);
	}

	return ret;
}

static int sw_rts_cts_line_ctrl_get(const struct device *dev, uint32_t ctrl, uint32_t *val)
{
	const struct sw_rts_cts_config *cfg = dev->config;
	const struct sw_rts_cts_data *data = dev->data;

	if (ctrl != UART_LINE_CTRL_RTS) {
		return uart_line_ctrl_get(cfg->uart, ctrl, val);
	}

	if (cfg->rts.port == NULL) {
		return -ENOTSUP;
	}

	*val = data->rts_asserted ? 1 : 0;

	return 0;
}
#endif /* CONFIG_UART_LINE_CTRL */

static DEVICE_API(uart, sw_rts_cts_api) = {
	.poll_in = sw_rts_cts_poll_in,
	.poll_out = sw_rts_cts_poll_out,
	.err_check = sw_rts_cts_err_check,
#ifdef CONFIG_UART_USE_RUNTIME_CONFIGURE
	.configure = sw_rts_cts_configure,
	.config_get = sw_rts_cts_config_get,
#endif
	.fifo_fill = sw_rts_cts_fifo_fill,
	.fifo_read = sw_rts_cts_fifo_read,
	.irq_tx_enable = sw_rts_cts_irq_tx_enable,
	.irq_tx_disable = sw_rts_cts_irq_tx_disable,
	.irq_tx_ready = sw_rts_cts_irq_tx_ready,
	.irq_rx_enable = sw_rts_cts_irq_rx_enable,
	.irq_rx_disable = sw_rts_cts_irq_rx_disable,
	.irq_tx_complete = sw_rts_cts_irq_tx_complete,
	.irq_rx_ready = sw_rts_cts_irq_rx_ready,
	.irq_err_enable = sw_rts_cts_irq_err_enable,
	.irq_err_disable = sw_rts_cts_irq_err_disable,
	.irq_is_pending = sw_rts_cts_irq_is_pending,
	.irq_update = sw_rts_cts_irq_update,
	.irq_callback_set = sw_rts_cts_irq_callback_set,
#ifdef CONFIG_UART_ASYNC_API
	.callback_set = sw_rts_cts_callback_set,
	.tx = sw_rts_cts_tx,
	.tx_abort = sw_rts_cts_tx_abort,
	.rx_enable = sw_rts_cts_rx_enable,
	.rx_buf_rsp = sw_rts_cts_rx_buf_rsp,
	.rx_disable = sw_rts_cts_rx_disable,
#endif
#ifdef CONFIG_UART_LINE_CTRL
	.line_ctrl_set = sw_rts_cts_line_ctrl_set,
	.line_ctrl_get = sw_rts_cts_line_ctrl_get,
#endif
};

static int parent_disable_hw_flow_ctrl(const struct device *dev)
{
#ifdef CONFIG_UART_USE_RUNTIME_CONFIGURE
	const struct sw_rts_cts_config *cfg = dev->config;
	struct uart_config ucfg;
	int ret;

	ret = uart_config_get(cfg->uart, &ucfg);
	if (ret == -ENOSYS || ret == -ENOTSUP) {
		/* No runtime configuration, devicetree already rules out hw-flow-control */
		return 0;
	}
	if (ret < 0) {
		return ret;
	}

	if (ucfg.flow_ctrl == UART_CFG_FLOW_CTRL_NONE) {
		return 0;
	}

	ucfg.flow_ctrl = UART_CFG_FLOW_CTRL_NONE;

	return uart_configure(cfg->uart, &ucfg);
#else
	ARG_UNUSED(dev);

	return 0;
#endif
}

static int sw_rts_cts_init(const struct device *dev)
{
	const struct sw_rts_cts_config *cfg = dev->config;
	struct sw_rts_cts_data *data = dev->data;
	bool parent_irq;
	bool parent_async = false;
	int ret;

	data->dev = dev;
	if (!rx_direct(dev)) {
		ring_buf_init(&data->rx_rb, cfg->rx_buf_size, cfg->rx_buf);
	}
	k_work_init(&data->kick_work, kick_handler);
#ifdef CONFIG_UART_ASYNC_API
	k_work_init_delayable(&data->async.tx_timeout_work, async_tx_timeout_handler);
#endif

	if (!device_is_ready(cfg->uart)) {
		LOG_ERR("%s: parent UART %s not ready", dev->name, cfg->uart->name);
		return -ENODEV;
	}

	if (cfg->rts.port != NULL) {
		if (!gpio_is_ready_dt(&cfg->rts)) {
			LOG_ERR("%s: RTS GPIO not ready", dev->name);
			return -ENODEV;
		}

		/* Deasserted until the receive path is running */
		ret = gpio_pin_configure_dt(&cfg->rts, GPIO_OUTPUT_INACTIVE);
		if (ret < 0) {
			return ret;
		}
	}

	if (cfg->cts.port != NULL) {
		if (!gpio_is_ready_dt(&cfg->cts)) {
			LOG_ERR("%s: CTS GPIO not ready", dev->name);
			return -ENODEV;
		}

		ret = gpio_pin_configure_dt(&cfg->cts, GPIO_INPUT);
		if (ret < 0) {
			return ret;
		}

		gpio_init_callback(&data->cts_cb, cts_changed, BIT(cfg->cts.pin));
		ret = gpio_add_callback_dt(&cfg->cts, &data->cts_cb);
		if (ret < 0) {
			return ret;
		}

		ret = gpio_pin_interrupt_configure_dt(&cfg->cts, GPIO_INT_EDGE_BOTH);
		if (ret < 0) {
			LOG_ERR("%s: CTS GPIO needs both-edges interrupts (%d)", dev->name, ret);
			return ret;
		}
	}

	ret = parent_disable_hw_flow_ctrl(dev);
	if (ret < 0) {
		LOG_ERR("%s: cannot disable flow control of %s (%d)", dev->name, cfg->uart->name,
			ret);
		return ret;
	}

	parent_irq = DEVICE_API_GET(uart, cfg->uart)->irq_callback_set != NULL;
#ifdef CONFIG_UART_ASYNC_API
	/* Drivers that enable the asynchronous API per instance refuse it elsewhere */
	parent_async = DEVICE_API_GET(uart, cfg->uart)->callback_set != NULL &&
		       uart_callback_set(cfg->uart, parent_async_cb, (void *)dev) == 0;
#endif

	if (!parent_irq && !parent_async) {
		LOG_ERR("%s: %s supports neither the interrupt-driven nor the asynchronous API",
			dev->name, cfg->uart->name);
		return -ENOTSUP;
	}

	K_SPINLOCK(&data->lock) {
		/* RTS stays deasserted while the mode is undecided or asynchronous */
		flow_ctrl_set_locked(dev, true);

		if (!parent_irq) {
			atomic_set(&data->mode, MODE_ASYNC);
		} else if (!parent_async) {
			atomic_set(&data->mode, MODE_IRQ);
		} else {
			/* The consumer's first mode-specific call decides */
		}
	}

	if (mode_get(dev) == MODE_IRQ) {
		ret = irq_start(dev);
	}

	if (ret < 0) {
		LOG_ERR("%s: %s has no interrupt-driven API (%d)", dev->name, cfg->uart->name, ret);
		return ret;
	}

	return 0;
}

#ifdef CONFIG_UART_SW_RTS_CTS_INIT_PRE_KERNEL_1
#define SW_RTS_CTS_INIT_LEVEL PRE_KERNEL_1
#else
#define SW_RTS_CTS_INIT_LEVEL POST_KERNEL
#endif

#define SW_RTS_CTS_RX_BUF_SIZE(n) DT_INST_PROP(n, rx_buf_size)
#define SW_RTS_CTS_RX_HIGH_PCT(n) DT_INST_PROP(n, rx_high_watermark)
#define SW_RTS_CTS_RX_LOW_PCT(n)  DT_INST_PROP(n, rx_low_watermark)

/* Fill levels in bytes, at least one byte for the high watermark */
#define SW_RTS_CTS_RX_HIGH(n) MAX(1, (SW_RTS_CTS_RX_BUF_SIZE(n) * SW_RTS_CTS_RX_HIGH_PCT(n)) / 100)
#define SW_RTS_CTS_RX_LOW(n)  ((SW_RTS_CTS_RX_BUF_SIZE(n) * SW_RTS_CTS_RX_LOW_PCT(n)) / 100)

#define SW_RTS_CTS_NODE_MSG(n, msg) "zephyr,uart-sw-rts-cts " DT_NODE_PATH(DT_DRV_INST(n)) ": " msg

#define SW_RTS_CTS_DEFINE(n)                                                                       \
	BUILD_ASSERT(DT_INST_NODE_HAS_PROP(n, rts_gpios) || DT_INST_NODE_HAS_PROP(n, cts_gpios),   \
		     SW_RTS_CTS_NODE_MSG(n, "needs rts-gpios, cts-gpios or both"));                \
	BUILD_ASSERT(!DT_PROP_OR(DT_INST_PARENT(n), hw_flow_control, 0),                           \
		     SW_RTS_CTS_NODE_MSG(n, "parent must not set hw-flow-control"));               \
	BUILD_ASSERT(SW_RTS_CTS_RX_BUF_SIZE(n) <= 32768,                                           \
		     SW_RTS_CTS_NODE_MSG(n, "rx-buf-size must be at most 32768"));                 \
	BUILD_ASSERT(DT_INST_PROP(n, poll_out_timeout_us) <= 10000000,                             \
		     SW_RTS_CTS_NODE_MSG(n, "poll-out-timeout-us must be at most 10000000"));      \
	BUILD_ASSERT(SW_RTS_CTS_RX_HIGH_PCT(n) >= 1 && SW_RTS_CTS_RX_HIGH_PCT(n) <= 99,            \
		     SW_RTS_CTS_NODE_MSG(n, "rx-high-watermark must be 1 to 99"));                 \
	BUILD_ASSERT(SW_RTS_CTS_RX_LOW_PCT(n) <= 98,                                               \
		     SW_RTS_CTS_NODE_MSG(n, "rx-low-watermark must be 0 to 98"));                  \
	BUILD_ASSERT(SW_RTS_CTS_RX_LOW_PCT(n) < SW_RTS_CTS_RX_HIGH_PCT(n),                         \
		     SW_RTS_CTS_NODE_MSG(n, "rx-low-watermark must be lower than "                 \
					    "rx-high-watermark"));                                 \
	BUILD_ASSERT(SW_RTS_CTS_RX_BUF_SIZE(n) == 0 ||                                             \
			     SW_RTS_CTS_RX_LOW(n) < SW_RTS_CTS_RX_HIGH(n),                         \
		     SW_RTS_CTS_NODE_MSG(n, "rx-low-watermark and rx-high-watermark round to "     \
					    "the same byte count, increase rx-buf-size or "        \
					    "move the watermarks apart"));                         \
                                                                                                   \
	static uint8_t sw_rts_cts_rx_buf_##n[MAX(SW_RTS_CTS_RX_BUF_SIZE(n), 1)];                   \
                                                                                                   \
	static const struct sw_rts_cts_config sw_rts_cts_config_##n = {                            \
		.uart = DEVICE_DT_GET(DT_INST_PARENT(n)),                                          \
		.rts = GPIO_DT_SPEC_INST_GET_OR(n, rts_gpios, {0}),                                \
		.cts = GPIO_DT_SPEC_INST_GET_OR(n, cts_gpios, {0}),                                \
		.rx_buf = sw_rts_cts_rx_buf_##n,                                                   \
		.rx_buf_size = SW_RTS_CTS_RX_BUF_SIZE(n),                                          \
		.rx_high = SW_RTS_CTS_RX_HIGH(n),                                                  \
		.rx_low = SW_RTS_CTS_RX_LOW(n),                                                    \
		.poll_out_timeout_us = DT_INST_PROP(n, poll_out_timeout_us),                       \
	};                                                                                         \
                                                                                                   \
	static struct sw_rts_cts_data sw_rts_cts_data_##n;                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(n, sw_rts_cts_init, NULL, &sw_rts_cts_data_##n,                      \
			      &sw_rts_cts_config_##n, SW_RTS_CTS_INIT_LEVEL,                       \
			      CONFIG_UART_SW_RTS_CTS_INIT_PRIORITY, &sw_rts_cts_api);

DT_INST_FOREACH_STATUS_OKAY(SW_RTS_CTS_DEFINE)

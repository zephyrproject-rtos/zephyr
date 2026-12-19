/*
 * Copyright (c) 2026 Oleksii Mamontov <mamontov1@gmail.com>
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief LIN controller driver for the STM32 USART in LIN mode.
 *
 * One interrupt handler drives the whole frame:
 *
 *  - LBDF: break detected (echo of our own break or another node's break),
 *  - RXNE: every received byte, including the echo of the bytes this node
 *    sends (the LIN transceiver loops TXD back to RXD),
 *  - RTOF: receiver timeout, the bus has been idle for
 *    LIN_STM32_IDLE_TIMEOUT_BITS bit times. Only used to tell when the bus
 *    is idle again (end of a frame not handled by this node, break without
 *    a sync field). A response ends after its last byte, at the next break
 *    or at the timeout given to lin_receive() / lin_read().
 *
 * Commander: break -> sync (0x55) -> PID -> data. Each byte is written only
 * after the echo of the previous one has been received. With
 * LIN_BUS_CONFLICT_DETECTION the echo is compared with the byte sent and a
 * mismatch is reported as LIN_ERR_BUS_COLLISION.
 *
 * Responder: break -> sync -> PID -> LIN_EVT_RX_HEADER, then lin_response()
 * or lin_read() from the event callback.
 *
 * Wakeup: lin_wakeup_send() sends one character with 5 or 8 dominant bits
 * (start bit included) and reports LIN_EVT_TX_WAKEUP on its echo.
 * LIN_EVT_RX_WAKEUP is reported for a dominant pulse while the bus is idle:
 * a byte received outside of a frame, or a break that is not followed by a
 * sync field.
 *
 * A response shorter than expected ends at the next break or at the timeout
 * and is reported as LIN_EVT_RX_DATA with -EAGAIN. The bytes received so far
 * are copied to the message, data.bytes_received and data.checksum hold the
 * data length and the last byte, which is not verified. A bus monitor that
 * does not know the frame lengths can read every response with
 * LIN_MAX_DLEN data bytes and check the checksum itself.
 *
 * Event callbacks are called without the driver lock held, so they may call
 * back into the driver.
 */

#define DT_DRV_COMPAT st_stm32_lin

#include <string.h>

#include <soc.h>
#include <stm32_ll_usart.h>
#include <zephyr/device.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/clock_control/stm32_clock_control.h>
#include <zephyr/drivers/lin.h>
#include <zephyr/drivers/lin/transceiver.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/reset.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/spinlock.h>

LOG_MODULE_REGISTER(lin_stm32, CONFIG_LIN_LOG_LEVEL);

#if !defined(USART_CR2_RTOEN)
#error "LIN STM32 driver requires a USART with receiver timeout (RTO) support"
#endif

#if defined(USART_ISR_RXNE_RXFNE)
#define lin_stm32_rxne(usart)             LL_USART_IsActiveFlag_RXNE_RXFNE(usart)
#define lin_stm32_rxne_irq_enable(usart)  LL_USART_EnableIT_RXNE_RXFNE(usart)
#define lin_stm32_rxne_irq_disable(usart) LL_USART_DisableIT_RXNE_RXFNE(usart)
#else
#define lin_stm32_rxne(usart)             LL_USART_IsActiveFlag_RXNE(usart)
#define lin_stm32_rxne_irq_enable(usart)  LL_USART_EnableIT_RXNE(usart)
#define lin_stm32_rxne_irq_disable(usart) LL_USART_DisableIT_RXNE(usart)
#endif

#define LIN_STM32_MIN_BITRATE 1000U
#define LIN_STM32_MAX_BITRATE 20000U

/* The STM32 USART always sends a 13 bit break field */
#define LIN_STM32_TX_BREAK_LEN 13U

/* Data bytes + checksum */
#define LIN_STM32_BUF_LEN (LIN_MAX_DLEN + 1U)

/* Wakeup echo timeout in bit times (one character plus margin) */
#define LIN_STM32_WAKEUP_TIMEOUT_BITS 20U

/*
 * Bus idle time after which the bus is considered idle again. Longer than
 * the inter-byte space a response may have within TFrame_Maximum
 * (1.4 * (34 + 10 * (8 + 1)) bits for 8 data bytes).
 */
#define LIN_STM32_IDLE_TIMEOUT_BITS 64U

/* Maximum number of events raised by one interrupt */
#define LIN_STM32_MAX_EVENTS 4U

#define LIN_STM32_SYNC_BYTE 0x55U

/*
 * Wakeup pulse, LIN: 250 us to 5 ms dominant. 0x80 is the start bit and 7
 * dominant data bits (8 bits, 417 us at 19200 bit/s). Below 2000 bit/s 0xF0
 * is used, the start bit and 4 dominant data bits (5 bits, 5 ms at 1000 bit/s).
 */
#define LIN_STM32_WAKEUP_BYTE         0x80U
#define LIN_STM32_WAKEUP_BYTE_SLOW    0xF0U
#define LIN_STM32_WAKEUP_SLOW_BITRATE 2000U

enum lin_stm32_state {
	/* Bus idle, a received byte is a wakeup pulse */
	LIN_STM32_IDLE = 0,
	/* Frame done, ignore trailing bytes until the receiver timeout */
	LIN_STM32_SKIP,
	/* Header reception */
	LIN_STM32_WAIT_SYNC,
	LIN_STM32_WAIT_PID,
	LIN_STM32_HEADER_RECEIVED,
	/* Commander header transmission, waiting for the echo */
	LIN_STM32_TX_BREAK,
	LIN_STM32_TX_SYNC,
	LIN_STM32_TX_PID,
	/* Response */
	LIN_STM32_TX_DATA,
	LIN_STM32_RX_DATA,
	/* Wakeup pulse sent, waiting for the echo */
	LIN_STM32_TX_WAKEUP,
};

struct lin_stm32_config {
	struct lin_driver_config common;
	USART_TypeDef *usart;
	const struct device *clock_dev;
	const struct stm32_pclken *pclken;
	size_t pclk_len;
	const struct pinctrl_dev_config *pcfg;
	struct reset_dt_spec reset;
	struct lin_config initial_config;
	void (*irq_config_func)(const struct device *dev);
};

struct lin_stm32_data {
	struct lin_driver_data common;
	const struct device *dev;
	struct k_spinlock lock;
	struct k_work_delayable timeout_work;
	/* Incremented on every frame end, detects a stale timeout work */
	uint32_t frame_seq;
	uint32_t timeout_seq;
	/* Expiry of the armed timeout, a stale work item may run before it */
	k_timepoint_t timeout_deadline;

	enum lin_stm32_state state;
	uint8_t pid;

	/* Bytes to send (data + checksum) or receive buffer */
	uint8_t buf[LIN_STM32_BUF_LEN];
	/* Frame length including the checksum */
	uint8_t len;
	uint8_t idx;
	/* Commander lin_receive(): the response follows the header */
	bool rx_after_header;
	struct lin_msg *rx_msg;
	enum lin_checksum_type rx_cs;

	struct lin_filter filter;
	bool filter_set;

	uint32_t clock_rate;
};

/* Events collected under the lock, delivered after it is released */
struct lin_stm32_events {
	struct lin_event evt[LIN_STM32_MAX_EVENTS];
	uint8_t num;
};

static void lin_stm32_post(struct lin_stm32_events *q, const struct lin_event *evt)
{
	if (q->num < ARRAY_SIZE(q->evt)) {
		q->evt[q->num] = *evt;
		q->num++;
	} else {
		LOG_WRN("event %d dropped", evt->type);
	}
}

static void lin_stm32_post_error(struct lin_stm32_events *q, lin_error_flags_t flags)
{
	struct lin_event evt = {
		.type = LIN_EVT_ERR,
		.status = -EIO,
		.error_flags = flags,
	};

	lin_stm32_post(q, &evt);
}

static void lin_stm32_dispatch(const struct device *dev, const struct lin_stm32_events *q)
{
	struct lin_stm32_data *data = dev->data;

	for (uint8_t i = 0; i < q->num; i++) {
		k_spinlock_key_t key = k_spin_lock(&data->lock);
		lin_event_callback_t cb = data->common.callback;
		void *user_data = data->common.callback_data;

		k_spin_unlock(&data->lock, key);

		if (cb != NULL) {
			cb(dev, &q->evt[i], user_data);
		}
	}
}

static uint8_t lin_stm32_checksum(uint8_t pid, const uint8_t *buf, uint8_t len,
				  enum lin_checksum_type type)
{
	uint16_t sum = (type == LIN_CHECKSUM_ENHANCED) ? pid : 0U;

	for (uint8_t i = 0; i < len; i++) {
		sum += buf[i];
		if (sum > 0xFFU) {
			sum -= 0xFFU;
		}
	}

	return (uint8_t)~sum;
}

static inline bool lin_stm32_is_idle(enum lin_stm32_state state)
{
	return state == LIN_STM32_IDLE || state == LIN_STM32_SKIP;
}

static inline bool lin_stm32_conflict_detection(const struct lin_stm32_data *data)
{
	return (data->common.config.flags & LIN_BUS_CONFLICT_DETECTION) != 0U;
}

static void lin_stm32_rto_arm(USART_TypeDef *usart, bool on)
{
	if (on) {
		LL_USART_ClearFlag_RTO(usart);
		LL_USART_EnableIT_RTO(usart);
	} else {
		LL_USART_DisableIT_RTO(usart);
		LL_USART_ClearFlag_RTO(usart);
	}
}

static void lin_stm32_clear_flags(USART_TypeDef *usart)
{
	LL_USART_ClearFlag_PE(usart);
	LL_USART_ClearFlag_FE(usart);
	LL_USART_ClearFlag_NE(usart);
	LL_USART_ClearFlag_ORE(usart);
	LL_USART_ClearFlag_IDLE(usart);
	LL_USART_ClearFlag_TC(usart);
	LL_USART_ClearFlag_LBD(usart);
	LL_USART_ClearFlag_RTO(usart);
}

/*
 * End of a frame. With @p skip the bytes still arriving (the rest of a
 * response) are ignored until the receiver timeout, otherwise the bus is idle.
 * Called with the lock held.
 */
static void lin_stm32_release(const struct device *dev, bool skip)
{
	const struct lin_stm32_config *cfg = dev->config;
	struct lin_stm32_data *data = dev->data;

	data->state = skip ? LIN_STM32_SKIP : LIN_STM32_IDLE;
	lin_stm32_rto_arm(cfg->usart, skip);
	data->rx_msg = NULL;
	data->rx_after_header = false;
	data->len = 0U;
	data->idx = 0U;
	data->frame_seq++;
	(void)k_work_cancel_delayable(&data->timeout_work);
}

static void lin_stm32_start_timeout(struct lin_stm32_data *data, k_timeout_t timeout)
{
	if (!K_TIMEOUT_EQ(timeout, K_NO_WAIT) && !K_TIMEOUT_EQ(timeout, K_FOREVER)) {
		data->timeout_seq = data->frame_seq;
		data->timeout_deadline = sys_timepoint_calc(timeout);
		(void)k_work_reschedule(&data->timeout_work, timeout);
	}
}

static void lin_stm32_send_byte(const struct device *dev, uint8_t byte)
{
	const struct lin_stm32_config *cfg = dev->config;

	LL_USART_TransmitData8(cfg->usart, byte);
}

/*
 * Response reception finished: byte count reached, next break or timeout.
 *
 * A response shorter than expected is reported with -EAGAIN. The bytes
 * received so far are copied to the message, the last one is taken as the
 * checksum and is not verified.
 */
static void lin_stm32_rx_complete(const struct device *dev, bool timeout,
				  struct lin_stm32_events *q)
{
	struct lin_stm32_data *data = dev->data;
	struct lin_msg *msg = data->rx_msg;
	uint8_t n = data->idx;
	struct lin_event evt = {
		.type = LIN_EVT_RX_DATA,
		.data.pid = data->pid,
	};

	if (timeout || n < data->len) {
		evt.status = -EAGAIN;
		if (n > 0U) {
			evt.data.bytes_received = n - 1U;
			evt.data.checksum = data->buf[n - 1U];
			if (msg != NULL) {
				memcpy(msg->data, data->buf, n - 1U);
			}
		}
		/*
		 * Ignore the rest of a response that is still arriving. After a
		 * timeout with no byte at all the bus is silent: stay idle, so a
		 * wakeup pulse is still detected.
		 */
		lin_stm32_release(dev, !timeout || n > 0U);
		lin_stm32_post(q, &evt);
		return;
	}

	evt.data.bytes_received = data->len - 1U;
	evt.data.checksum = data->buf[data->len - 1U];

	if (msg != NULL) {
		memcpy(msg->data, data->buf, data->len - 1U);
	}

	if (lin_stm32_checksum(data->pid, data->buf, data->len - 1U, data->rx_cs) !=
	    evt.data.checksum) {
		lin_stm32_release(dev, true);
		lin_stm32_post_error(q, LIN_ERR_INVALID_CHECKSUM);
		return;
	}

	evt.status = 0;
	lin_stm32_release(dev, true);
	lin_stm32_post(q, &evt);
}

static void lin_stm32_tx_wakeup_done(const struct device *dev, int status,
				     struct lin_stm32_events *q)
{
	struct lin_event evt = {
		.type = LIN_EVT_TX_WAKEUP,
		.status = status,
	};

	lin_stm32_release(dev, false);
	lin_stm32_post(q, &evt);
}

static void lin_stm32_on_break(const struct device *dev, struct lin_stm32_events *q)
{
	const struct lin_stm32_config *cfg = dev->config;
	struct lin_stm32_data *data = dev->data;

	switch (data->state) {
	case LIN_STM32_TX_BREAK:
		/* Echo of our own break */
		data->state = LIN_STM32_TX_SYNC;
		lin_stm32_send_byte(dev, LIN_STM32_SYNC_BYTE);
		return;

	case LIN_STM32_RX_DATA:
		/* The next header ends the running response */
		lin_stm32_rx_complete(dev, false, q);
		break;

	case LIN_STM32_TX_WAKEUP:
		/* Wakeup pulse stretched by another node into a break */
		lin_stm32_tx_wakeup_done(dev, 0, q);
		break;

	case LIN_STM32_TX_SYNC:
	case LIN_STM32_TX_PID:
	case LIN_STM32_TX_DATA:
		/* Another node started a frame while this node was sending */
		lin_stm32_release(dev, true);
		lin_stm32_post_error(q, LIN_ERR_BUS_COLLISION);
		break;

	default:
		break;
	}

	/* A header follows, or it was a long wakeup pulse (no sync field) */
	data->state = LIN_STM32_WAIT_SYNC;
	lin_stm32_rto_arm(cfg->usart, true);
}

static bool lin_stm32_filter_match(const struct lin_stm32_data *data, uint8_t pid)
{
	if (!data->filter_set) {
		return true;
	}

	if ((pid & data->filter.mask) == (data->filter.primary_pid & data->filter.mask)) {
		return true;
	}

	return data->filter.secondary_pid != 0U &&
	       (pid & data->filter.mask) == (data->filter.secondary_pid & data->filter.mask);
}

/* Byte received without framing error */
static void lin_stm32_on_byte(const struct device *dev, uint8_t byte, struct lin_stm32_events *q)
{
	const struct lin_stm32_config *cfg = dev->config;
	struct lin_stm32_data *data = dev->data;
	bool cd = lin_stm32_conflict_detection(data);
	struct lin_event evt = {0};

	switch (data->state) {
	case LIN_STM32_IDLE:
		/* Dominant pulse on an idle bus: one event, then skip until idle */
		evt.type = LIN_EVT_RX_WAKEUP;
		data->state = LIN_STM32_SKIP;
		lin_stm32_rto_arm(cfg->usart, true);
		lin_stm32_post(q, &evt);
		break;

	case LIN_STM32_WAIT_SYNC:
		if (byte == LIN_STM32_SYNC_BYTE && data->common.config.mode == LIN_MODE_RESPONDER) {
			data->state = LIN_STM32_WAIT_PID;
		} else {
			/* Not a header, or a header of another commander */
			data->state = LIN_STM32_SKIP;
		}
		break;

	case LIN_STM32_WAIT_PID:
		if (!lin_verify_pid(byte)) {
			lin_stm32_release(dev, true);
			lin_stm32_post_error(q, LIN_ERR_PARITY);
			break;
		}

		if (!lin_stm32_filter_match(data, byte)) {
			lin_stm32_release(dev, true);
			break;
		}

		lin_stm32_rto_arm(cfg->usart, false);
		data->pid = byte;
		data->state = LIN_STM32_HEADER_RECEIVED;
		evt.type = LIN_EVT_RX_HEADER;
		evt.header.pid = byte;
		lin_stm32_post(q, &evt);
		break;

	case LIN_STM32_TX_SYNC:
		if (cd && byte != LIN_STM32_SYNC_BYTE) {
			lin_stm32_release(dev, true);
			lin_stm32_post_error(q, LIN_ERR_BUS_COLLISION);
			break;
		}

		data->state = LIN_STM32_TX_PID;
		lin_stm32_send_byte(dev, data->pid);
		break;

	case LIN_STM32_TX_PID:
		if (cd && byte != data->pid) {
			lin_stm32_release(dev, true);
			lin_stm32_post_error(q, LIN_ERR_BUS_COLLISION);
			break;
		}

		evt.type = LIN_EVT_TX_HEADER;
		evt.header.pid = data->pid;

		if (data->rx_after_header) {
			data->state = LIN_STM32_RX_DATA;
			data->idx = 0U;
		} else if (data->len > 0U) {
			data->state = LIN_STM32_TX_DATA;
			data->idx = 0U;
			lin_stm32_send_byte(dev, data->buf[0]);
		} else {
			/* Header only, a responder may answer */
			lin_stm32_release(dev, true);
		}

		lin_stm32_post(q, &evt);
		break;

	case LIN_STM32_TX_DATA:
		if (cd && byte != data->buf[data->idx]) {
			lin_stm32_release(dev, true);
			lin_stm32_post_error(q, LIN_ERR_BUS_COLLISION);
			break;
		}

		data->idx++;
		if (data->idx < data->len) {
			lin_stm32_send_byte(dev, data->buf[data->idx]);
			break;
		}

		evt.type = LIN_EVT_TX_DATA;
		evt.data.pid = data->pid;
		evt.data.bytes_received = data->len - 1U;
		evt.data.checksum = data->buf[data->len - 1U];
		lin_stm32_release(dev, true);
		lin_stm32_post(q, &evt);
		break;

	case LIN_STM32_RX_DATA:
		if (data->idx < LIN_STM32_BUF_LEN) {
			data->buf[data->idx] = byte;
			data->idx++;
		}

		if (data->idx >= data->len) {
			lin_stm32_rx_complete(dev, false, q);
		}
		break;

	case LIN_STM32_TX_WAKEUP:
		lin_stm32_tx_wakeup_done(dev, 0, q);
		break;

	case LIN_STM32_SKIP:
	case LIN_STM32_HEADER_RECEIVED:
	case LIN_STM32_TX_BREAK:
	default:
		/* Response of a frame not handled by this node */
		break;
	}
}

/* Byte received with a framing error */
static void lin_stm32_on_error_byte(const struct device *dev, uint8_t byte,
				    struct lin_stm32_events *q)
{
	struct lin_stm32_data *data = dev->data;

	if (data->state == LIN_STM32_TX_WAKEUP) {
		/* Wakeup echo stretched by another node: still a wakeup */
		lin_stm32_tx_wakeup_done(dev, 0, q);
		return;
	}

	if (byte == 0x00U) {
		/* Start of a break field, LBDF follows */
		return;
	}

	switch (data->state) {
	case LIN_STM32_IDLE:
	case LIN_STM32_SKIP:
	case LIN_STM32_HEADER_RECEIVED:
		break;

	default:
		lin_stm32_release(dev, true);
		lin_stm32_post_error(q, LIN_ERR_FRAMING);
		break;
	}
}

static void lin_stm32_on_rx_timeout(const struct device *dev, struct lin_stm32_events *q)
{
	const struct lin_stm32_config *cfg = dev->config;
	struct lin_stm32_data *data = dev->data;
	struct lin_event evt = {
		.type = LIN_EVT_RX_WAKEUP,
	};

	switch (data->state) {
	case LIN_STM32_WAIT_SYNC:
		/* Break without a header: long wakeup pulse */
		lin_stm32_release(dev, false);
		lin_stm32_post(q, &evt);
		break;

	case LIN_STM32_SKIP:
	case LIN_STM32_WAIT_PID:
		/* End of an ignored response or of an incomplete header */
		lin_stm32_release(dev, false);
		break;

	default:
		lin_stm32_rto_arm(cfg->usart, false);
		break;
	}
}

static void lin_stm32_isr(const struct device *dev)
{
	const struct lin_stm32_config *cfg = dev->config;
	struct lin_stm32_data *data = dev->data;
	USART_TypeDef *usart = cfg->usart;
	struct lin_stm32_events q = {0};
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	if (LL_USART_IsActiveFlag_LBD(usart)) {
		LL_USART_ClearFlag_LBD(usart);
		lin_stm32_on_break(dev, &q);
	}

	if (LL_USART_IsActiveFlag_ORE(usart)) {
		LL_USART_ClearFlag_ORE(usart);
		if (!lin_stm32_is_idle(data->state)) {
			lin_stm32_release(dev, true);
			lin_stm32_post_error(&q, LIN_ERR_OVERRUN);
		}
	}

	if (lin_stm32_rxne(usart)) {
		bool framing = LL_USART_IsActiveFlag_FE(usart);
		bool noise = LL_USART_IsActiveFlag_NE(usart);
		uint8_t byte = LL_USART_ReceiveData8(usart);

		if (noise) {
			/* Majority sampling still gives the right bit, the checksum covers it */
			LL_USART_ClearFlag_NE(usart);
		}

		if (framing) {
			LL_USART_ClearFlag_FE(usart);
			lin_stm32_on_error_byte(dev, byte, &q);
		} else {
			lin_stm32_on_byte(dev, byte, &q);
		}
	}

	/*
	 * Read RTOF here, not before the byte handling: the flag may have been set
	 * by the idle gap before this frame and cleared when the byte handler armed
	 * the timeout.
	 */
	if (LL_USART_IsEnabledIT_RTO(usart) && LL_USART_IsActiveFlag_RTO(usart)) {
		LL_USART_ClearFlag_RTO(usart);
		lin_stm32_on_rx_timeout(dev, &q);
	}

	k_spin_unlock(&data->lock, key);

	lin_stm32_dispatch(dev, &q);
}

static void lin_stm32_timeout_handler(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct lin_stm32_data *data = CONTAINER_OF(dwork, struct lin_stm32_data, timeout_work);
	const struct device *dev = data->dev;
	struct lin_stm32_events q = {0};
	struct lin_event evt = {
		.status = -EAGAIN,
	};
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	if (data->timeout_seq != data->frame_seq ||
	    !sys_timepoint_expired(data->timeout_deadline)) {
		/*
		 * The frame ended before this work ran, or the work belongs to a
		 * previous frame and a new frame was started meanwhile (its own
		 * timeout is rescheduled and runs later).
		 */
		k_spin_unlock(&data->lock, key);
		return;
	}

	switch (data->state) {
	case LIN_STM32_RX_DATA:
		lin_stm32_rx_complete(dev, true, &q);
		break;

	case LIN_STM32_TX_WAKEUP:
		lin_stm32_tx_wakeup_done(dev, -EAGAIN, &q);
		break;

	case LIN_STM32_TX_BREAK:
	case LIN_STM32_TX_SYNC:
	case LIN_STM32_TX_PID:
	case LIN_STM32_TX_DATA:
		/* No echo: bus not powered, short circuit or no transceiver */
		if (data->rx_after_header) {
			evt.type = LIN_EVT_RX_DATA;
			evt.data.pid = data->pid;
		} else if (data->len > 0U) {
			evt.type = LIN_EVT_TX_DATA;
			evt.data.pid = data->pid;
		} else {
			/* Header only */
			evt.type = LIN_EVT_TX_HEADER;
			evt.header.pid = data->pid;
		}
		lin_stm32_release(dev, false);
		lin_stm32_post(&q, &evt);
		break;

	default:
		break;
	}

	k_spin_unlock(&data->lock, key);

	lin_stm32_dispatch(dev, &q);
}

/* ------------------------------------------------------------------------- */
/* Hardware setup                                                            */

static int lin_stm32_set_baudrate(const struct device *dev, uint32_t baudrate)
{
	const struct lin_stm32_config *cfg = dev->config;
	struct lin_stm32_data *data = dev->data;
	USART_TypeDef *usart = cfg->usart;

	if (baudrate < cfg->common.min_bitrate || baudrate > cfg->common.max_bitrate) {
		return -ENOTSUP;
	}

#ifdef USART_PRESC_PRESCALER
	for (uint32_t presc = LL_USART_PRESCALER_DIV1; presc <= LL_USART_PRESCALER_DIV256;
	     presc++) {
		uint32_t brr = __LL_USART_DIV_SAMPLING16(data->clock_rate, presc, baudrate);

		if (brr >= 16U && brr <= 0xFFFFU) {
			LL_USART_SetPrescaler(usart, presc);
			LL_USART_SetBaudRate(usart, data->clock_rate, presc,
					     LL_USART_OVERSAMPLING_16, baudrate);
			return 0;
		}
	}
#else
	uint32_t brr = __LL_USART_DIV_SAMPLING16(data->clock_rate, baudrate);

	if (brr >= 16U && brr <= 0xFFFFU) {
		LL_USART_SetBaudRate(usart, data->clock_rate, LL_USART_OVERSAMPLING_16, baudrate);
		return 0;
	}
#endif

	return -ENOTSUP;
}

static void lin_stm32_hw_setup(const struct device *dev)
{
	const struct lin_stm32_config *cfg = dev->config;
	USART_TypeDef *usart = cfg->usart;

	LL_USART_Disable(usart);
	LL_USART_ConfigCharacter(usart, LL_USART_DATAWIDTH_8B, LL_USART_PARITY_NONE,
				 LL_USART_STOPBITS_1);
	LL_USART_SetOverSampling(usart, LL_USART_OVERSAMPLING_16);
	LL_USART_SetTransferDirection(usart, LL_USART_DIRECTION_TX_RX);
	LL_USART_ConfigLINMode(usart);
	LL_USART_EnableIT_LBD(usart);
	LL_USART_EnableIT_ERROR(usart);
	LL_USART_SetRxTimeout(usart, LIN_STM32_IDLE_TIMEOUT_BITS);
	LL_USART_EnableRxTimeout(usart);
	lin_stm32_clear_flags(usart);
}

/* ------------------------------------------------------------------------- */
/* LIN API                                                                   */

static int lin_stm32_configure(const struct device *dev, const struct lin_config *config)
{
	const struct lin_stm32_config *cfg = dev->config;
	struct lin_stm32_data *data = dev->data;
	uint32_t break_detect;
	int err;

	if (data->common.started) {
		return -EBUSY;
	}

	if ((config->flags & LIN_BUS_AUTO_SYNC) != 0U) {
		LOG_DBG("auto synchronization not supported");
		return -ENOTSUP;
	}

	if (config->mode == LIN_MODE_COMMANDER && config->break_delimiter_len > 1U) {
		/* The USART sends the break with a one bit delimiter */
		return -ENOTSUP;
	}

	if (config->mode == LIN_MODE_COMMANDER) {
		if (config->break_len != LIN_STM32_TX_BREAK_LEN) {
			return -ENOTSUP;
		}
		break_detect = LL_USART_LINBREAK_DETECT_11B;
	} else if (config->mode == LIN_MODE_RESPONDER) {
		/* Break detection threshold */
		if (config->break_len >= 11U) {
			break_detect = LL_USART_LINBREAK_DETECT_11B;
		} else if (config->break_len == 10U) {
			break_detect = LL_USART_LINBREAK_DETECT_10B;
		} else {
			return -ENOTSUP;
		}
	} else {
		return -EINVAL;
	}

	err = lin_stm32_set_baudrate(dev, config->baudrate);
	if (err != 0) {
		return err;
	}

	LL_USART_SetLINBrkDetectionLen(cfg->usart, break_detect);

	data->common.config = *config;

	return 0;
}

static int lin_stm32_get_config(const struct device *dev, struct lin_config *config)
{
	struct lin_stm32_data *data = dev->data;

	*config = data->common.config;

	return 0;
}

static int lin_stm32_start(const struct device *dev)
{
	const struct lin_stm32_config *cfg = dev->config;
	struct lin_stm32_data *data = dev->data;
	const struct device *phy = lin_get_transceiver(dev);
	k_spinlock_key_t key;
	int err;

	if (data->common.started) {
		return -EALREADY;
	}

	if (phy != NULL) {
		err = lin_transceiver_enable(phy, 0);
		if (err != 0) {
			LOG_ERR("failed to enable transceiver (err %d)", err);
			return err;
		}
	}

	key = k_spin_lock(&data->lock);
	lin_stm32_release(dev, false);
	lin_stm32_clear_flags(cfg->usart);
	lin_stm32_rxne_irq_enable(cfg->usart);
	LL_USART_Enable(cfg->usart);
	data->common.started = true;
	k_spin_unlock(&data->lock, key);

	return 0;
}

static int lin_stm32_stop(const struct device *dev)
{
	const struct lin_stm32_config *cfg = dev->config;
	struct lin_stm32_data *data = dev->data;
	const struct device *phy = lin_get_transceiver(dev);
	k_spinlock_key_t key;
	int err;

	if (!data->common.started) {
		return -EALREADY;
	}

	key = k_spin_lock(&data->lock);
	LL_USART_Disable(cfg->usart);
	lin_stm32_rxne_irq_disable(cfg->usart);
	lin_stm32_release(dev, false);
	k_spin_unlock(&data->lock, key);

	if (phy != NULL) {
		err = lin_transceiver_disable(phy);
		if (err != 0) {
			LOG_ERR("failed to disable transceiver (err %d)", err);
			return err;
		}
	}

	data->common.started = false;

	return 0;
}

static int lin_stm32_msg_check(const struct lin_msg *msg, bool allow_empty)
{
	if (msg == NULL || msg->id > LIN_ID_MASK || msg->data_len > LIN_MAX_DLEN) {
		return -EINVAL;
	}

	if (!allow_empty && msg->data_len == 0U) {
		return -EINVAL;
	}

	return 0;
}

/*
 * Commander: start the header (and response) transmission. @p msg is the frame
 * to send, @p rx_msg is NULL for lin_send() or the same frame for lin_receive(),
 * where the response is stored.
 */
static int lin_stm32_header_start(const struct device *dev, const struct lin_msg *msg,
				  struct lin_msg *rx_msg, k_timeout_t timeout)
{
	const struct lin_stm32_config *cfg = dev->config;
	struct lin_stm32_data *data = dev->data;
	k_spinlock_key_t key;

	if (data->common.config.mode != LIN_MODE_COMMANDER) {
		return -EPERM;
	}

	if (!data->common.started) {
		return -ENETDOWN;
	}

	key = k_spin_lock(&data->lock);

	if (!lin_stm32_is_idle(data->state)) {
		k_spin_unlock(&data->lock, key);
		return -EBUSY;
	}

	lin_stm32_release(dev, false);
	data->pid = lin_compute_pid(msg->id);

	if (rx_msg != NULL) {
		data->rx_after_header = true;
		data->rx_msg = rx_msg;
		data->rx_cs = msg->checksum_type;
		data->len = msg->data_len + 1U;
	} else if (msg->data_len > 0U) {
		memcpy(data->buf, msg->data, msg->data_len);
		data->buf[msg->data_len] =
			lin_stm32_checksum(data->pid, msg->data, msg->data_len, msg->checksum_type);
		data->len = msg->data_len + 1U;
	} else {
		/* Header only: data->len stays 0 (set by lin_stm32_release()) */
	}

	data->state = LIN_STM32_TX_BREAK;
	LL_USART_RequestBreakSending(cfg->usart);
	lin_stm32_start_timeout(data, timeout);

	k_spin_unlock(&data->lock, key);

	return 0;
}

static int lin_stm32_send(const struct device *dev, const struct lin_msg *msg, k_timeout_t timeout)
{
	int err = lin_stm32_msg_check(msg, true);

	if (err != 0) {
		return err;
	}

	return lin_stm32_header_start(dev, msg, NULL, timeout);
}

static int lin_stm32_receive(const struct device *dev, struct lin_msg *msg, k_timeout_t timeout)
{
	int err = lin_stm32_msg_check(msg, false);

	if (err != 0) {
		return err;
	}

	return lin_stm32_header_start(dev, msg, msg, timeout);
}

/* Responder: send the response to the header just received */
static int lin_stm32_response(const struct device *dev, const struct lin_msg *msg,
			      k_timeout_t timeout)
{
	struct lin_stm32_data *data = dev->data;
	k_spinlock_key_t key;
	int err = lin_stm32_msg_check(msg, false);

	if (err != 0) {
		return err;
	}

	if (data->common.config.mode != LIN_MODE_RESPONDER) {
		return -EPERM;
	}

	key = k_spin_lock(&data->lock);

	if (data->state != LIN_STM32_HEADER_RECEIVED) {
		k_spin_unlock(&data->lock, key);
		return -EFAULT;
	}

	memcpy(data->buf, msg->data, msg->data_len);
	data->buf[msg->data_len] =
		lin_stm32_checksum(data->pid, msg->data, msg->data_len, msg->checksum_type);
	data->len = msg->data_len + 1U;
	data->idx = 0U;
	data->state = LIN_STM32_TX_DATA;
	lin_stm32_send_byte(dev, data->buf[0]);
	lin_stm32_start_timeout(data, timeout);

	k_spin_unlock(&data->lock, key);

	return 0;
}

/* Responder: receive the response to the header just received */
static int lin_stm32_read(const struct device *dev, struct lin_msg *msg, k_timeout_t timeout)
{
	struct lin_stm32_data *data = dev->data;
	k_spinlock_key_t key;
	int err = lin_stm32_msg_check(msg, false);

	if (err != 0) {
		return err;
	}

	if (data->common.config.mode != LIN_MODE_RESPONDER) {
		return -EPERM;
	}

	key = k_spin_lock(&data->lock);

	if (data->state != LIN_STM32_HEADER_RECEIVED) {
		k_spin_unlock(&data->lock, key);
		return -EFAULT;
	}

	data->rx_msg = msg;
	data->rx_cs = msg->checksum_type;
	data->len = msg->data_len + 1U;
	data->idx = 0U;
	data->state = LIN_STM32_RX_DATA;
	lin_stm32_start_timeout(data, timeout);

	k_spin_unlock(&data->lock, key);

	return 0;
}

static int lin_stm32_wakeup_send(const struct device *dev)
{
	struct lin_stm32_data *data = dev->data;
	uint32_t baudrate = data->common.config.baudrate;
	k_spinlock_key_t key;

	if (!data->common.started) {
		return -ENETDOWN;
	}

	key = k_spin_lock(&data->lock);

	if (!lin_stm32_is_idle(data->state) && data->state != LIN_STM32_WAIT_SYNC) {
		k_spin_unlock(&data->lock, key);
		return -EBUSY;
	}

	lin_stm32_release(dev, false);
	data->state = LIN_STM32_TX_WAKEUP;
	lin_stm32_send_byte(dev, (baudrate < LIN_STM32_WAKEUP_SLOW_BITRATE)
					 ? LIN_STM32_WAKEUP_BYTE_SLOW
					 : LIN_STM32_WAKEUP_BYTE);
	lin_stm32_start_timeout(
		data, K_USEC(LIN_STM32_WAKEUP_TIMEOUT_BITS * USEC_PER_SEC / baudrate + 1000U));

	k_spin_unlock(&data->lock, key);

	return 0;
}

static int lin_stm32_set_event_callback(const struct device *dev, lin_event_callback_t callback,
					void *user_data)
{
	struct lin_stm32_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	data->common.callback = callback;
	data->common.callback_data = user_data;

	k_spin_unlock(&data->lock, key);

	return 0;
}

static int lin_stm32_set_rx_filter(const struct device *dev, const struct lin_filter *filter)
{
	struct lin_stm32_data *data = dev->data;
	k_spinlock_key_t key;

	if (data->common.config.mode != LIN_MODE_RESPONDER) {
		return -EPERM;
	}

	key = k_spin_lock(&data->lock);

	if (filter == NULL) {
		data->filter_set = false;
	} else {
		data->filter = *filter;
		data->filter_set = true;
	}

	k_spin_unlock(&data->lock, key);

	return 0;
}

static DEVICE_API(lin, lin_stm32_api) = {
	.configure = lin_stm32_configure,
	.get_config = lin_stm32_get_config,
	.start = lin_stm32_start,
	.stop = lin_stm32_stop,
	.send = lin_stm32_send,
	.receive = lin_stm32_receive,
	.response = lin_stm32_response,
	.read = lin_stm32_read,
	.wakeup_send = lin_stm32_wakeup_send,
	.set_event_callback = lin_stm32_set_event_callback,
	.set_rx_filter = lin_stm32_set_rx_filter,
};

static int lin_stm32_init(const struct device *dev)
{
	const struct lin_stm32_config *cfg = dev->config;
	struct lin_stm32_data *data = dev->data;
	size_t clk_idx = (cfg->pclk_len > 1U) ? 1U : 0U;
	int err;

	data->dev = dev;
	k_work_init_delayable(&data->timeout_work, lin_stm32_timeout_handler);

	if (!IS_UART_LIN_INSTANCE(cfg->usart)) {
		LOG_ERR("USART instance does not support LIN mode");
		return -ENOTSUP;
	}

	if (!device_is_ready(cfg->clock_dev)) {
		return -ENODEV;
	}

	err = clock_control_on(cfg->clock_dev, (clock_control_subsys_t)&cfg->pclken[0]);
	if (err != 0) {
		LOG_ERR("failed to enable clock (err %d)", err);
		return err;
	}

	if (cfg->pclk_len > 1U) {
		err = clock_control_configure(cfg->clock_dev,
					      (clock_control_subsys_t)&cfg->pclken[1], NULL);
		if (err != 0) {
			LOG_ERR("failed to select clock source (err %d)", err);
			return err;
		}
	}

	err = clock_control_get_rate(cfg->clock_dev, (clock_control_subsys_t)&cfg->pclken[clk_idx],
				     &data->clock_rate);
	if (err != 0) {
		LOG_ERR("failed to get clock rate (err %d)", err);
		return err;
	}

	if (cfg->reset.dev != NULL) {
		(void)reset_line_toggle_dt(&cfg->reset);
	}

	err = pinctrl_apply_state(cfg->pcfg, PINCTRL_STATE_DEFAULT);
	if (err != 0) {
		LOG_ERR("failed to apply pinctrl state (err %d)", err);
		return err;
	}

	lin_stm32_hw_setup(dev);

	err = lin_stm32_configure(dev, &cfg->initial_config);
	if (err != 0) {
		LOG_ERR("initial configuration failed (err %d)", err);
		return err;
	}

	cfg->irq_config_func(dev);

	return 0;
}

#define LIN_STM32_INIT(inst)                                                                       \
	PINCTRL_DT_INST_DEFINE(inst);                                                              \
                                                                                                   \
	static const struct stm32_pclken lin_stm32_pclken_##inst[] = STM32_DT_INST_CLOCKS(inst);   \
                                                                                                   \
	static void lin_stm32_irq_config_##inst(const struct device *dev)                          \
	{                                                                                          \
		IRQ_CONNECT(DT_INST_IRQN(inst), DT_INST_IRQ(inst, priority), lin_stm32_isr,        \
			    DEVICE_DT_INST_GET(inst), 0);                                          \
		irq_enable(DT_INST_IRQN(inst));                                                    \
	}                                                                                          \
                                                                                                   \
	static const struct lin_stm32_config lin_stm32_config_##inst = {                           \
		.common = LIN_DT_DRIVER_CONFIG_INST_GET(inst, LIN_STM32_MIN_BITRATE,               \
							LIN_STM32_MAX_BITRATE),                    \
		.usart = (USART_TypeDef *)DT_INST_REG_ADDR(inst),                                  \
		.clock_dev = DEVICE_DT_GET(STM32_CLOCK_CONTROL_NODE),                              \
		.pclken = lin_stm32_pclken_##inst,                                                 \
		.pclk_len = DT_INST_NUM_CLOCKS(inst),                                              \
		.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(inst),                                      \
		.reset = RESET_DT_SPEC_INST_GET_OR(inst, {0}),                                     \
		.initial_config =                                                                  \
			{                                                                          \
				.mode = DT_INST_PROP(inst, commander) ? LIN_MODE_COMMANDER         \
								      : LIN_MODE_RESPONDER,        \
				.baudrate = DT_INST_PROP(inst, bitrate),                           \
				.break_len = DT_INST_PROP(inst, break_len),                        \
				.break_delimiter_len = DT_INST_PROP(inst, break_delimiter),        \
				.flags = (DT_INST_PROP(inst, auto_sync) ? LIN_BUS_AUTO_SYNC : 0) | \
					 (DT_INST_PROP(inst, conflict_detection)                   \
						  ? LIN_BUS_CONFLICT_DETECTION                     \
						  : 0),                                            \
			},                                                                         \
		.irq_config_func = lin_stm32_irq_config_##inst,                                    \
	};                                                                                         \
                                                                                                   \
	static struct lin_stm32_data lin_stm32_data_##inst;                                        \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(inst, lin_stm32_init, NULL, &lin_stm32_data_##inst,                  \
			      &lin_stm32_config_##inst, POST_KERNEL, CONFIG_LIN_INIT_PRIORITY,     \
			      &lin_stm32_api);

DT_INST_FOREACH_STATUS_OKAY(LIN_STM32_INIT)

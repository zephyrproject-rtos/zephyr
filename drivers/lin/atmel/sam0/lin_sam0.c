/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * LIN controller driver for the Atmel SAM0 SERCOM USART.
 *
 * Break transmission:
 *  - SERCOM revisions with LIN commander support (CTRLB.LINCMD, SAM C2x and
 *    SAM D5x/E5x) generate the break in hardware when CTRLC.BRKLEN supports the
 *    requested length. The sync field and the identifier are still sent by
 *    software: the delay between them is wrong when SAM D5x/E5x send the whole
 *    header (erratum 2.18.26).
 *  - otherwise the break is a 0x00 character sent at a reduced baud rate. Its
 *    start bit and 8 data bits last break_len nominal bit times and its stop
 *    bit(s) make the break delimiter.
 *
 * Break detection:
 *  - with LIN_BUS_AUTO_SYNC the USART runs in auto-baud mode. The hardware
 *    detects the break, measures the sync field and updates BAUD. The data
 *    sheets do not tell if the sync field is also received as a character, so
 *    both cases are accepted: a 0x55 received first is taken as the sync field
 *    until a header is received without it.
 *  - otherwise a break is a 0x00 character with a framing error and the sync
 *    field is received as a normal character.
 *
 * Transmission is paced by the transmit complete interrupt and does not depend
 * on the transceiver looping TXD back to RXD. The echo is only checked when
 * LIN_BUS_CONFLICT_DETECTION is set. The break is then always sent as a
 * character, because the receiver does not get the echo of the sync field that
 * follows a hardware break.
 *
 * The identifier is received in the middle of its stop bit. A response requested
 * right away is started by a kernel timer, once the stop bit is over.
 */

#define DT_DRV_COMPAT atmel_sam0_lin

#include <errno.h>
#include <string.h>

#include <soc.h>
#include <zephyr/device.h>
#include <zephyr/drivers/lin.h>
#include <zephyr/drivers/lin/transceiver.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/minmax.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(lin_sam0, CONFIG_LIN_LOG_LEVEL);

#define LIN_SAM0_MIN_BITRATE 1000U
#define LIN_SAM0_MAX_BITRATE 20000U

#define LIN_SAM0_SYNC_BYTE 0x55U

/* Dominant bits of a 0x00 character: start bit and 8 data bits */
#define LIN_SAM0_BREAK_CHAR_BITS 9U

/* Break field length limits, in nominal bit times */
#define LIN_SAM0_TX_BREAK_LEN_MIN 13U
#define LIN_SAM0_TX_BREAK_LEN_MAX 26U
/* Shortest break the receiver tells apart from a 0x00 character */
#define LIN_SAM0_RX_BREAK_LEN_MIN 10U

/*
 * The wakeup pulse is 250 us to 5 ms dominant. 0x80 gives 8 dominant bits
 * (400 us at 20 kbit/s), 0xF0 gives 5 (5 ms at 1 kbit/s).
 */
#define LIN_SAM0_WAKEUP_BYTE         0x80U
#define LIN_SAM0_WAKEUP_BYTE_SLOW    0xF0U
#define LIN_SAM0_WAKEUP_SLOW_BITRATE 2000U

#define LIN_SAM0_FORM_USART    0x0U
#define LIN_SAM0_FORM_LIN      0x2U
#define LIN_SAM0_FORM_AUTOBAUD 0x4U

/*
 * Break sent by hardware, rest of the header sent by software. Sending the
 * whole header by hardware (0x2) is broken on SAM D5x/E5x, see above.
 */
#define LIN_SAM0_LINCMD_BREAK 0x1U

#ifndef SERCOM_USART_CTRLA_MODE_USART_INT_CLK
#define SERCOM_USART_CTRLA_MODE_USART_INT_CLK SERCOM_USART_CTRLA_MODE(0x1)
#endif

/* SERCOM revision 0x102 has neither fractional baud rates nor auto-baud */
#if defined(SERCOM_USART_INTFLAG_RXBRK)
#define LIN_SAM0_HAS_AUTOBAUD 1
#endif

/* LIN commander support */
#if defined(SERCOM_USART_CTRLB_LINCMD)
#define LIN_SAM0_HAS_HW_BREAK 1
#endif

/*
 * A response is delayed by up to one bit and two ticks. A one byte response at
 * 19200 bit/s must start within 417 us.
 */
#if CONFIG_SYS_CLOCK_TICKS_PER_SEC < 5000
#warning "The system tick is too slow for short LIN responses"
#endif

#define LIN_SAM0_STATUS_ERRORS                                                                     \
	(SERCOM_USART_STATUS_PERR | SERCOM_USART_STATUS_FERR | SERCOM_USART_STATUS_BUFOVF)

enum lin_sam0_state {
	/* No frame in progress; a responder waits for a break */
	LIN_SAM0_IDLE,
	/* Header reception */
	LIN_SAM0_RX_SYNC,
	LIN_SAM0_RX_PID,
	LIN_SAM0_HEADER_RECEIVED,
	/* Header transmission */
	LIN_SAM0_TX_BREAK,
	LIN_SAM0_TX_SYNC,
	LIN_SAM0_TX_PID,
	/* Response */
	LIN_SAM0_TX_RESPONSE_SPACE,
	LIN_SAM0_TX_DATA,
	LIN_SAM0_RX_DATA,
	LIN_SAM0_TX_WAKEUP,
};

struct lin_sam0_config {
	/* Must be first */
	struct lin_driver_config common;
	SercomUsart *regs;
	uint32_t pads;
	volatile uint32_t *mclk;
	uint32_t mclk_mask;
	uint32_t gclk_gen;
	/* Frequency of the generator gclk_gen */
	uint32_t gclk_freq;
	uint16_t gclk_id;
	const struct pinctrl_dev_config *pcfg;
	void (*irq_config_func)(void);
};

struct lin_sam0_data {
	/* Must be first */
	struct lin_driver_data common;
	const struct device *dev;
	struct k_spinlock lock;
	struct k_work_delayable timeout_work;
	/* End of the running transfer, K_FOREVER when there is none */
	k_timepoint_t deadline;
	/* Starts a response after the stop bit of the identifier */
	struct k_timer response_timer;
	/* When the identifier was received, in cycles */
	uint32_t header_time;

	uint16_t baud;
	/* Break sent as a character at a reduced baud rate */
	uint16_t break_baud;
	/* Break sent by hardware, with this CTRLC.BRKLEN value */
	bool hw_break;
	uint8_t brklen;

	enum lin_sam0_state state;
	uint8_t pid;
	/* Data bytes and checksum */
	uint8_t buf[LIN_MAX_DLEN + 1U];
	/* Response length including the checksum, 0 for a header only frame */
	uint8_t len;
	uint8_t idx;
	/* Destination of the response, NULL when transmitting */
	struct lin_msg *rx_msg;
	enum lin_checksum_type rx_checksum_type;

	/* Auto-baud: the sync field is not received as a character */
	bool sync_consumed;

	uint8_t tx_byte;
	bool echo_received;

	struct lin_filter filter;
	bool filter_set;
};

static void lin_sam0_wait_sync(SercomUsart *usart)
{
#if defined(SERCOM_USART_SYNCBUSY_MASK)
	while ((usart->SYNCBUSY.reg & SERCOM_USART_SYNCBUSY_MASK) != 0U) {
	}
#else
	while ((usart->STATUS.reg & SERCOM_USART_STATUS_SYNCBUSY) != 0U) {
	}
#endif
}

static int lin_sam0_calc_baud(uint32_t clock_freq, uint32_t bitrate, uint16_t *baud)
{
#if defined(LIN_SAM0_HAS_AUTOBAUD)
	/* Fractional mode: bitrate = clock / (16 * (BAUD + FP / 8)) */
	uint32_t eighths = DIV_ROUND_CLOSEST(clock_freq, 2U * bitrate);
	uint32_t integer = eighths / 8U;

	if (integer == 0U || integer > SERCOM_USART_BAUD_FRAC_BAUD_Msk) {
		return -ENOTSUP;
	}

	*baud = SERCOM_USART_BAUD_FRAC_BAUD(integer) | SERCOM_USART_BAUD_FRAC_FP(eighths % 8U);
#else
	/* Arithmetic mode: bitrate = clock / 16 * (1 - BAUD / 65536) */
	uint64_t delta = DIV_ROUND_CLOSEST((uint64_t)bitrate << 20, clock_freq);

	if (delta == 0U || delta > UINT16_MAX) {
		return -ENOTSUP;
	}

	*baud = (uint16_t)(65536U - (uint32_t)delta);
#endif

	return 0;
}

/* Get the CTRLC.BRKLEN value of a break field, if the hardware can send it */
static bool lin_sam0_get_brklen(const struct lin_config *config, uint8_t *brklen)
{
	static const uint8_t break_len[] = {13U, 17U, 21U, 26U};

	if (!IS_ENABLED(LIN_SAM0_HAS_HW_BREAK) || config->break_delimiter_len != 1U) {
		return false;
	}

	if ((config->flags & LIN_BUS_CONFLICT_DETECTION) != 0U) {
		/* No echo is received for the sync field behind a hardware break */
		return false;
	}

	ARRAY_FOR_EACH(break_len, i) {
		if (config->break_len == break_len[i]) {
			*brklen = (uint8_t)i;
			return true;
		}
	}

	return false;
}

static bool lin_sam0_auto_sync(const struct lin_sam0_data *data)
{
	return data->common.config.mode == LIN_MODE_RESPONDER &&
	       (data->common.config.flags & LIN_BUS_AUTO_SYNC) != 0U;
}

static bool lin_sam0_conflict_detection(const struct lin_sam0_data *data)
{
	return (data->common.config.flags & LIN_BUS_CONFLICT_DETECTION) != 0U;
}

static void lin_sam0_hw_disable(const struct device *dev)
{
	const struct lin_sam0_config *cfg = dev->config;
	SercomUsart *usart = cfg->regs;

	usart->INTENCLR.reg = SERCOM_USART_INTENCLR_MASK;
	usart->CTRLA.reg &= ~SERCOM_USART_CTRLA_ENABLE;
	lin_sam0_wait_sync(usart);
}

/*
 * (Re)start the USART. BAUD and CTRLB.SBMODE can only be written while it is
 * disabled. This also drops any character being sent or received.
 */
static void lin_sam0_hw_restart(const struct device *dev, uint16_t baud, bool two_stop_bits)
{
	const struct lin_sam0_config *cfg = dev->config;
	const struct lin_sam0_data *data = dev->data;
	SercomUsart *usart = cfg->regs;
	uint32_t ctrla =
		cfg->pads | SERCOM_USART_CTRLA_MODE_USART_INT_CLK | SERCOM_USART_CTRLA_DORD;
	uint32_t ctrlb =
		SERCOM_USART_CTRLB_CHSIZE(0) | SERCOM_USART_CTRLB_RXEN | SERCOM_USART_CTRLB_TXEN;
	uint8_t irqs = SERCOM_USART_INTENSET_RXC;

#if defined(LIN_SAM0_HAS_AUTOBAUD)
	/* 16x oversampling with fractional baud rate generation */
	ctrla |= SERCOM_USART_CTRLA_SAMPR(1);

	if (lin_sam0_auto_sync(data)) {
		ctrla |= SERCOM_USART_CTRLA_FORM(LIN_SAM0_FORM_AUTOBAUD);
		irqs |= SERCOM_USART_INTENSET_RXBRK | SERCOM_USART_INTENSET_ERROR;
	} else {
		ctrla |= SERCOM_USART_CTRLA_FORM(LIN_SAM0_FORM_USART);
	}
#else
	ARG_UNUSED(data);
#endif

#if defined(LIN_SAM0_HAS_HW_BREAK)
	if (data->hw_break) {
		ctrla &= ~SERCOM_USART_CTRLA_FORM_Msk;
		ctrla |= SERCOM_USART_CTRLA_FORM(LIN_SAM0_FORM_LIN);
	}
#endif

	if (two_stop_bits) {
		ctrlb |= SERCOM_USART_CTRLB_SBMODE;
	}

	lin_sam0_hw_disable(dev);

	usart->CTRLA.reg = ctrla;
	lin_sam0_wait_sync(usart);
	usart->CTRLB.reg = ctrlb;
	lin_sam0_wait_sync(usart);
#if defined(LIN_SAM0_HAS_HW_BREAK)
	usart->CTRLC.reg = SERCOM_USART_CTRLC_BRKLEN(data->brklen);
#endif
	usart->BAUD.reg = baud;
	lin_sam0_wait_sync(usart);

	usart->CTRLA.reg = ctrla | SERCOM_USART_CTRLA_ENABLE;
	lin_sam0_wait_sync(usart);

	usart->INTFLAG.reg = SERCOM_USART_INTFLAG_MASK;
	usart->INTENSET.reg = irqs;
}

/*
 * Send one character. Must only be called when the transmitter is idle or is
 * sending a hardware break.
 */
static void lin_sam0_send_byte(const struct device *dev, uint8_t byte)
{
	const struct lin_sam0_config *cfg = dev->config;
	struct lin_sam0_data *data = dev->data;
	SercomUsart *usart = cfg->regs;

	while ((usart->INTFLAG.reg & SERCOM_USART_INTFLAG_DRE) == 0U) {
	}

	data->tx_byte = byte;
	data->echo_received = false;

	usart->INTFLAG.reg = SERCOM_USART_INTFLAG_TXC;
	usart->DATA.reg = byte;
	usart->INTENSET.reg = SERCOM_USART_INTENSET_TXC;
}

/* Send a break generated by the hardware */
static void lin_sam0_send_hw_break(const struct device *dev)
{
#if defined(LIN_SAM0_HAS_HW_BREAK)
	const struct lin_sam0_config *cfg = dev->config;
	SercomUsart *usart = cfg->regs;

	usart->CTRLB.reg = SERCOM_USART_CTRLB_CHSIZE(0) | SERCOM_USART_CTRLB_RXEN |
			   SERCOM_USART_CTRLB_TXEN |
			   SERCOM_USART_CTRLB_LINCMD(LIN_SAM0_LINCMD_BREAK);
	lin_sam0_wait_sync(usart);

	/* The value is ignored, the write starts the break */
	usart->DATA.reg = 0U;
	/* Queue the sync field behind the break as soon as DATA is free */
	usart->INTENSET.reg = SERCOM_USART_INTENSET_DRE;
#else
	ARG_UNUSED(dev);
#endif
}

static uint8_t lin_sam0_checksum(uint8_t pid, const uint8_t *buf, uint8_t len,
				 enum lin_checksum_type type)
{
	uint32_t sum = (type == LIN_CHECKSUM_ENHANCED) ? pid : 0U;

	for (uint8_t i = 0U; i < len; i++) {
		sum += buf[i];
		if (sum > UINT8_MAX) {
			sum -= UINT8_MAX;
		}
	}

	return (uint8_t)~sum;
}

/* End the running transfer. Called with the lock held. */
static void lin_sam0_release(const struct device *dev)
{
	const struct lin_sam0_config *cfg = dev->config;
	struct lin_sam0_data *data = dev->data;

	cfg->regs->INTENCLR.reg = SERCOM_USART_INTENCLR_TXC | SERCOM_USART_INTENCLR_DRE;
	data->state = LIN_SAM0_IDLE;
	data->rx_msg = NULL;
	data->len = 0U;
	data->idx = 0U;
	data->deadline = sys_timepoint_calc(K_FOREVER);
	(void)k_work_cancel_delayable(&data->timeout_work);
	k_timer_stop(&data->response_timer);
}

static void lin_sam0_set_timeout(struct lin_sam0_data *data, k_timeout_t timeout)
{
	if (K_TIMEOUT_EQ(timeout, K_NO_WAIT) || K_TIMEOUT_EQ(timeout, K_FOREVER)) {
		return;
	}

	data->deadline = sys_timepoint_calc(timeout);
	(void)k_work_reschedule(&data->timeout_work, timeout);
}

/* Abort the running transfer and report an error. Called with the lock held. */
static void lin_sam0_fail(const struct device *dev, lin_error_flags_t flags,
			  struct lin_event *event)
{
	struct lin_sam0_data *data = dev->data;

	lin_sam0_release(dev);
	/* Stop transmitting and, with auto-baud, go back to the nominal rate */
	lin_sam0_hw_restart(dev, data->baud, false);

	event->type = LIN_EVT_ERR;
	event->status = -EIO;
	event->error_flags = flags;
}

/* A response ended before all its bytes were received. Called with the lock held. */
static void lin_sam0_rx_incomplete(const struct device *dev, struct lin_event *event)
{
	struct lin_sam0_data *data = dev->data;

	event->type = LIN_EVT_RX_DATA;
	event->status = -EAGAIN;
	event->data.pid = data->pid;
	event->data.bytes_received = data->idx;

	memcpy(data->rx_msg->data, data->buf, min(data->idx, data->rx_msg->data_len));
	lin_sam0_release(dev);
}

static bool lin_sam0_rx_data(const struct device *dev, uint8_t byte, struct lin_event *event)
{
	struct lin_sam0_data *data = dev->data;
	uint8_t data_len = data->len - 1U;

	data->buf[data->idx] = byte;
	data->idx++;
	if (data->idx < data->len) {
		return false;
	}

	if (lin_sam0_checksum(data->pid, data->buf, data_len, data->rx_checksum_type) != byte) {
		lin_sam0_fail(dev, LIN_ERR_INVALID_CHECKSUM, event);
		return true;
	}

	memcpy(data->rx_msg->data, data->buf, data_len);

	event->type = LIN_EVT_RX_DATA;
	event->data.pid = data->pid;
	event->data.bytes_received = data_len;
	event->data.checksum = byte;
	lin_sam0_release(dev);

	return true;
}

static bool lin_sam0_filter_match(const struct lin_sam0_data *data, uint8_t pid)
{
	const struct lin_filter *filter = &data->filter;

	if (!data->filter_set || ((pid ^ filter->primary_pid) & filter->mask) == 0U) {
		return true;
	}

	return filter->secondary_pid != 0U && ((pid ^ filter->secondary_pid) & filter->mask) == 0U;
}

static bool lin_sam0_rx_pid(const struct device *dev, uint8_t pid, struct lin_event *event)
{
	struct lin_sam0_data *data = dev->data;

	if (!lin_verify_pid(pid)) {
		lin_sam0_fail(dev, LIN_ERR_PARITY, event);
		return true;
	}

	if (!lin_sam0_filter_match(data, pid)) {
		data->state = LIN_SAM0_IDLE;
		return false;
	}

	data->pid = pid;
	data->header_time = k_cycle_get_32();
	data->state = LIN_SAM0_HEADER_RECEIVED;
	event->type = LIN_EVT_RX_HEADER;
	event->header.pid = pid;

	return true;
}

/* Break received in responder mode. Called with the lock held. */
static bool lin_sam0_on_break(const struct device *dev, struct lin_event *event)
{
	struct lin_sam0_data *data = dev->data;
	bool notify = true;

	switch (data->state) {
	case LIN_SAM0_RX_DATA:
		lin_sam0_rx_incomplete(dev, event);
		break;
	case LIN_SAM0_TX_RESPONSE_SPACE:
	case LIN_SAM0_TX_DATA:
		/* Do not restart the USART, the sync field is about to be received */
		lin_sam0_release(dev);
		event->type = LIN_EVT_ERR;
		event->status = -EIO;
		event->error_flags = LIN_ERR_BUS_COLLISION;
		break;
	case LIN_SAM0_TX_WAKEUP:
		lin_sam0_release(dev);
		event->type = LIN_EVT_TX_WAKEUP;
		break;
	default:
		notify = false;
		break;
	}

	data->state = LIN_SAM0_RX_SYNC;

	return notify;
}

/* Character received. Called with the lock held. */
static bool lin_sam0_on_byte(const struct device *dev, uint8_t byte, uint16_t status,
			     struct lin_event *event)
{
	struct lin_sam0_data *data = dev->data;
	bool framing_error = (status & SERCOM_USART_STATUS_FERR) != 0U;
	bool auto_sync = lin_sam0_auto_sync(data);

	if (framing_error && byte == 0U && data->common.config.mode == LIN_MODE_RESPONDER) {
		/* With auto-baud the break is reported by INTFLAG.RXBRK */
		return auto_sync ? false : lin_sam0_on_break(dev, event);
	}

	switch (data->state) {
	case LIN_SAM0_RX_SYNC:
		if (auto_sync && byte == 0U) {
			/*
			 * Trailing character of the break: 0x00 is not a valid
			 * PID and framing errors are not reliable with auto-baud.
			 */
			return false;
		}
		if (!framing_error && byte == LIN_SAM0_SYNC_BYTE &&
		    !(auto_sync && data->sync_consumed)) {
			data->state = LIN_SAM0_RX_PID;
			return false;
		}
		if (framing_error || !auto_sync) {
			lin_sam0_fail(dev, LIN_ERR_FRAMING, event);
			return true;
		}
		if (lin_verify_pid(byte)) {
			data->sync_consumed = true;
		}
		return lin_sam0_rx_pid(dev, byte, event);

	case LIN_SAM0_RX_PID:
		if (framing_error) {
			lin_sam0_fail(dev, LIN_ERR_FRAMING, event);
			return true;
		}
		return lin_sam0_rx_pid(dev, byte, event);

	case LIN_SAM0_HEADER_RECEIVED:
		/* The response is sent by another node and nobody reads it */
		data->state = LIN_SAM0_IDLE;
		return false;

	case LIN_SAM0_RX_DATA:
		if ((status & SERCOM_USART_STATUS_BUFOVF) != 0U) {
			lin_sam0_fail(dev, LIN_ERR_OVERRUN, event);
			return true;
		}
		if (framing_error) {
			lin_sam0_fail(dev, LIN_ERR_FRAMING, event);
			return true;
		}
		return lin_sam0_rx_data(dev, byte, event);

	case LIN_SAM0_TX_SYNC:
	case LIN_SAM0_TX_PID:
	case LIN_SAM0_TX_DATA:
		if (data->state == LIN_SAM0_TX_SYNC && byte == 0U) {
			/* Echo of a break sent by hardware */
			return false;
		}
		if (lin_sam0_conflict_detection(data) && (framing_error || byte != data->tx_byte)) {
			lin_sam0_fail(dev, LIN_ERR_BUS_COLLISION, event);
			return true;
		}
		data->echo_received = true;
		return false;

	default:
		return false;
	}
}

/* Character sent, including its stop bit(s). Called with the lock held. */
static bool lin_sam0_on_tx_complete(const struct device *dev, struct lin_event *event)
{
	const struct lin_sam0_config *cfg = dev->config;
	struct lin_sam0_data *data = dev->data;

	if (lin_sam0_conflict_detection(data) && !data->echo_received &&
	    (data->state == LIN_SAM0_TX_SYNC || data->state == LIN_SAM0_TX_PID ||
	     data->state == LIN_SAM0_TX_DATA)) {
		/* RXD is stuck */
		lin_sam0_fail(dev, LIN_ERR_BUS_COLLISION, event);
		return true;
	}

	switch (data->state) {
	case LIN_SAM0_TX_BREAK:
		lin_sam0_hw_restart(dev, data->baud, false);
		data->state = LIN_SAM0_TX_SYNC;
		lin_sam0_send_byte(dev, LIN_SAM0_SYNC_BYTE);
		return false;

	case LIN_SAM0_TX_SYNC:
		data->state = LIN_SAM0_TX_PID;
		lin_sam0_send_byte(dev, data->pid);
		return false;

	case LIN_SAM0_TX_PID:
		event->type = LIN_EVT_TX_HEADER;
		event->header.pid = data->pid;

		if (data->len == 0U) {
			lin_sam0_release(dev);
		} else if (data->rx_msg != NULL) {
			cfg->regs->INTENCLR.reg = SERCOM_USART_INTENCLR_TXC;
			data->state = LIN_SAM0_RX_DATA;
		} else {
			data->state = LIN_SAM0_TX_DATA;
			lin_sam0_send_byte(dev, data->buf[0]);
		}
		return true;

	case LIN_SAM0_TX_DATA:
		data->idx++;
		if (data->idx < data->len) {
			lin_sam0_send_byte(dev, data->buf[data->idx]);
			return false;
		}
		event->type = LIN_EVT_TX_DATA;
		event->data.pid = data->pid;
		event->data.checksum = data->tx_byte;
		lin_sam0_release(dev);
		return true;

	case LIN_SAM0_TX_WAKEUP:
		event->type = LIN_EVT_TX_WAKEUP;
		lin_sam0_release(dev);
		return true;

	default:
		cfg->regs->INTENCLR.reg = SERCOM_USART_INTENCLR_TXC;
		return false;
	}
}

/*
 * Handle one interrupt source. Return true if one was handled, and set *notify
 * if it produced an event. Called with the lock held.
 */
static bool lin_sam0_process(const struct device *dev, struct lin_event *event, bool *notify)
{
	const struct lin_sam0_config *cfg = dev->config;
	struct lin_sam0_data *data = dev->data;
	SercomUsart *usart = cfg->regs;
	uint8_t pending = usart->INTFLAG.reg & usart->INTENSET.reg;

#if defined(LIN_SAM0_HAS_AUTOBAUD)
	if ((pending & SERCOM_USART_INTFLAG_ERROR) != 0U) {
		usart->INTFLAG.reg = SERCOM_USART_INTFLAG_ERROR;

		if ((usart->STATUS.reg & SERCOM_USART_STATUS_ISF) != 0U) {
			usart->STATUS.reg = SERCOM_USART_STATUS_ISF;
			lin_sam0_fail(dev, LIN_ERR_FRAMING, event);
			*notify = true;
		}
		return true;
	}
#endif

	/* Before RXBRK: the first part of a break may be received as a character */
	if ((pending & SERCOM_USART_INTFLAG_RXC) != 0U) {
		/* The error flags belong to the character about to be read */
		uint16_t status = usart->STATUS.reg & LIN_SAM0_STATUS_ERRORS;
		uint8_t byte = (uint8_t)usart->DATA.reg;

		usart->STATUS.reg = status;
		*notify = lin_sam0_on_byte(dev, byte, status, event);
		return true;
	}

#if defined(LIN_SAM0_HAS_AUTOBAUD)
	if ((pending & SERCOM_USART_INTFLAG_RXBRK) != 0U) {
		usart->INTFLAG.reg = SERCOM_USART_INTFLAG_RXBRK;
		*notify = lin_sam0_on_break(dev, event);
		return true;
	}
#endif

	if ((pending & SERCOM_USART_INTFLAG_DRE) != 0U) {
		/* Only enabled while the hardware sends a break */
		usart->INTENCLR.reg = SERCOM_USART_INTENCLR_DRE;
		data->state = LIN_SAM0_TX_SYNC;
		lin_sam0_send_byte(dev, LIN_SAM0_SYNC_BYTE);
		return true;
	}

	if ((pending & SERCOM_USART_INTFLAG_TXC) != 0U) {
		usart->INTFLAG.reg = SERCOM_USART_INTFLAG_TXC;
		*notify = lin_sam0_on_tx_complete(dev, event);
		return true;
	}

	return false;
}

static void lin_sam0_isr(const struct device *dev)
{
	struct lin_sam0_data *data = dev->data;
	bool handled;

	do {
		struct lin_event event = {0};
		bool notify = false;
		k_spinlock_key_t key = k_spin_lock(&data->lock);
		lin_event_callback_t callback = data->common.callback;
		void *user_data = data->common.callback_data;

		handled = lin_sam0_process(dev, &event, &notify);
		k_spin_unlock(&data->lock, key);

		/* Without the lock: the callback may start the response */
		if (notify && callback != NULL) {
			callback(dev, &event, user_data);
		}
	} while (handled);
}

static void lin_sam0_timeout_handler(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct lin_sam0_data *data = CONTAINER_OF(dwork, struct lin_sam0_data, timeout_work);
	const struct device *dev = data->dev;
	struct lin_event event = {0};
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	lin_event_callback_t callback = data->common.callback;
	void *user_data = data->common.callback_data;

	if (!sys_timepoint_expired(data->deadline)) {
		/* The transfer ended, or another one started, before this ran */
		k_spin_unlock(&data->lock, key);
		return;
	}

	if (data->rx_msg != NULL) {
		lin_sam0_rx_incomplete(dev, &event);
	} else {
		event.status = -EAGAIN;
		if (data->len == 0U) {
			event.type = LIN_EVT_TX_HEADER;
			event.header.pid = data->pid;
		} else {
			event.type = LIN_EVT_TX_DATA;
			event.data.pid = data->pid;
		}
		lin_sam0_release(dev);
	}

	/* A character may still be on its way out */
	lin_sam0_hw_restart(dev, data->baud, false);
	k_spin_unlock(&data->lock, key);

	if (callback != NULL) {
		callback(dev, &event, user_data);
	}
}

static int lin_sam0_configure(const struct device *dev, const struct lin_config *config)
{
	const struct lin_sam0_config *cfg = dev->config;
	struct lin_sam0_data *data = dev->data;
	uint16_t break_baud = 0U;
	bool hw_break = false;
	uint8_t brklen = 0U;
	k_spinlock_key_t key;
	uint16_t baud;
	int err;

	if (config == NULL ||
	    (config->mode != LIN_MODE_COMMANDER && config->mode != LIN_MODE_RESPONDER)) {
		return -EINVAL;
	}

	if (config->baudrate < cfg->common.min_bitrate ||
	    config->baudrate > cfg->common.max_bitrate) {
		return -ENOTSUP;
	}

	if ((config->flags & LIN_BUS_AUTO_SYNC) != 0U &&
	    (!IS_ENABLED(LIN_SAM0_HAS_AUTOBAUD) || !IS_ENABLED(CONFIG_LIN_AUTO_SYNCHRONIZATION))) {
		return -ENOTSUP;
	}

	err = lin_sam0_calc_baud(cfg->gclk_freq, config->baudrate, &baud);
	if (err != 0) {
		return err;
	}

	if (config->mode == LIN_MODE_COMMANDER) {
		if (config->break_len < LIN_SAM0_TX_BREAK_LEN_MIN ||
		    config->break_len > LIN_SAM0_TX_BREAK_LEN_MAX ||
		    config->break_delimiter_len < 1U || config->break_delimiter_len > 2U) {
			return -ENOTSUP;
		}

		hw_break = lin_sam0_get_brklen(config, &brklen);
		if (!hw_break) {
			uint32_t break_bitrate = DIV_ROUND_CLOSEST(
				config->baudrate * LIN_SAM0_BREAK_CHAR_BITS, config->break_len);

			err = lin_sam0_calc_baud(cfg->gclk_freq, break_bitrate, &break_baud);
			if (err != 0) {
				return err;
			}
		}
	} else if (config->break_len < LIN_SAM0_RX_BREAK_LEN_MIN) {
		return -ENOTSUP;
	}

	key = k_spin_lock(&data->lock);

	if (data->common.started) {
		k_spin_unlock(&data->lock, key);
		return -EBUSY;
	}

	data->baud = baud;
	data->break_baud = break_baud;
	data->hw_break = hw_break;
	data->brklen = brklen;
	data->filter_set = false;
	data->common.config = *config;

	k_spin_unlock(&data->lock, key);

	return 0;
}

static int lin_sam0_get_config(const struct device *dev, struct lin_config *config)
{
	const struct lin_sam0_data *data = dev->data;

	*config = data->common.config;

	return 0;
}

static int lin_sam0_start(const struct device *dev)
{
	const struct device *phy = lin_get_transceiver(dev);
	struct lin_sam0_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	int err;

	if (data->common.started) {
		k_spin_unlock(&data->lock, key);
		return -EALREADY;
	}

	/* Drive TXD recessive before the transceiver is enabled */
	lin_sam0_release(dev);
	lin_sam0_hw_restart(dev, data->baud, false);
	data->common.started = true;
	k_spin_unlock(&data->lock, key);

	if (phy == NULL) {
		return 0;
	}

	err = lin_transceiver_enable(phy, 0);
	if (err != 0 && err != -EALREADY) {
		LOG_ERR("Failed to enable the transceiver (err %d)", err);

		key = k_spin_lock(&data->lock);
		lin_sam0_release(dev);
		lin_sam0_hw_disable(dev);
		data->common.started = false;
		k_spin_unlock(&data->lock, key);

		return err;
	}

	return 0;
}

static int lin_sam0_stop(const struct device *dev)
{
	const struct device *phy = lin_get_transceiver(dev);
	struct lin_sam0_data *data = dev->data;
	k_spinlock_key_t key;
	int err;

	if (!data->common.started) {
		return -EALREADY;
	}

	/* Release the bus before TXD stops being driven */
	if (phy != NULL) {
		err = lin_transceiver_disable(phy);
		if (err != 0 && err != -EALREADY) {
			LOG_ERR("Failed to disable the transceiver (err %d)", err);
			return err;
		}
	}

	key = k_spin_lock(&data->lock);
	lin_sam0_release(dev);
	lin_sam0_hw_disable(dev);
	data->common.started = false;
	k_spin_unlock(&data->lock, key);

	return 0;
}

static int lin_sam0_check_msg(const struct lin_msg *msg, uint8_t min_len)
{
	if (msg == NULL || msg->id > LIN_ID_MASK || msg->data_len < min_len ||
	    msg->data_len > LIN_MAX_DLEN) {
		return -EINVAL;
	}

	if (msg->checksum_type != LIN_CHECKSUM_CLASSIC &&
	    msg->checksum_type != LIN_CHECKSUM_ENHANCED) {
		return -EINVAL;
	}

	return 0;
}

/* Prepare the response of data->pid. Called with the lock held. */
static void lin_sam0_prepare_tx(struct lin_sam0_data *data, const struct lin_msg *msg)
{
	data->idx = 0U;
	data->rx_msg = NULL;
	data->len = 0U;

	if (msg->data_len > 0U) {
		memcpy(data->buf, msg->data, msg->data_len);
		data->buf[msg->data_len] =
			lin_sam0_checksum(data->pid, msg->data, msg->data_len, msg->checksum_type);
		data->len = msg->data_len + 1U;
	}
}

static void lin_sam0_prepare_rx(struct lin_sam0_data *data, struct lin_msg *msg)
{
	data->idx = 0U;
	data->rx_msg = msg;
	data->rx_checksum_type = msg->checksum_type;
	data->len = msg->data_len + 1U;
}

/* Check that a commander can start a frame. Called with the lock held. */
static int lin_sam0_commander_ready(const struct lin_sam0_data *data)
{
	if (data->common.config.mode != LIN_MODE_COMMANDER) {
		return -EPERM;
	}

	if (!data->common.started) {
		return -ENETDOWN;
	}

	return (data->state == LIN_SAM0_IDLE) ? 0 : -EBUSY;
}

/* Send the header of data->pid. Called with the lock held. */
static void lin_sam0_send_header(const struct device *dev, k_timeout_t timeout)
{
	struct lin_sam0_data *data = dev->data;
	const struct lin_config *config = &data->common.config;
	/* One stop bit of the break character lasts break_len / 9 nominal bits */
	bool two_stop_bits =
		config->break_delimiter_len * LIN_SAM0_BREAK_CHAR_BITS > config->break_len;

	data->state = LIN_SAM0_TX_BREAK;
	if (data->hw_break) {
		lin_sam0_send_hw_break(dev);
	} else {
		lin_sam0_hw_restart(dev, data->break_baud, two_stop_bits);
		lin_sam0_send_byte(dev, 0U);
	}
	lin_sam0_set_timeout(data, timeout);
}

static int lin_sam0_send(const struct device *dev, const struct lin_msg *msg, k_timeout_t timeout)
{
	struct lin_sam0_data *data = dev->data;
	k_spinlock_key_t key;
	int err;

	err = lin_sam0_check_msg(msg, 0U);
	if (err != 0) {
		return err;
	}

	key = k_spin_lock(&data->lock);

	err = lin_sam0_commander_ready(data);
	if (err == 0) {
		data->pid = lin_compute_pid(msg->id);
		lin_sam0_prepare_tx(data, msg);
		lin_sam0_send_header(dev, timeout);
	}

	k_spin_unlock(&data->lock, key);

	return err;
}

static int lin_sam0_receive(const struct device *dev, struct lin_msg *msg, k_timeout_t timeout)
{
	struct lin_sam0_data *data = dev->data;
	k_spinlock_key_t key;
	int err;

	err = lin_sam0_check_msg(msg, 1U);
	if (err != 0) {
		return err;
	}

	key = k_spin_lock(&data->lock);

	err = lin_sam0_commander_ready(data);
	if (err == 0) {
		data->pid = lin_compute_pid(msg->id);
		lin_sam0_prepare_rx(data, msg);
		lin_sam0_send_header(dev, timeout);
	}

	k_spin_unlock(&data->lock, key);

	return err;
}

/* Check that a responder can handle a response. Called with the lock held. */
static int lin_sam0_responder_ready(const struct lin_sam0_data *data)
{
	if (data->common.config.mode != LIN_MODE_RESPONDER) {
		return -EPERM;
	}

	if (!data->common.started) {
		return -ENETDOWN;
	}

	return (data->state == LIN_SAM0_HEADER_RECEIVED) ? 0 : -EFAULT;
}

static void lin_sam0_response_timer_handler(struct k_timer *timer)
{
	struct lin_sam0_data *data = CONTAINER_OF(timer, struct lin_sam0_data, response_timer);
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	/* The response may have been aborted just before this ran */
	if (data->state == LIN_SAM0_TX_RESPONSE_SPACE) {
		data->state = LIN_SAM0_TX_DATA;
		lin_sam0_send_byte(data->dev, data->buf[0]);
	}

	k_spin_unlock(&data->lock, key);
}

static int lin_sam0_response(const struct device *dev, const struct lin_msg *msg,
			     k_timeout_t timeout)
{
	struct lin_sam0_data *data = dev->data;
	uint32_t bit_us;
	k_spinlock_key_t key;
	int err;

	err = lin_sam0_check_msg(msg, 1U);
	if (err != 0) {
		return err;
	}

	key = k_spin_lock(&data->lock);

	err = lin_sam0_responder_ready(data);
	if (err == 0) {
		lin_sam0_prepare_tx(data, msg);
		/* The stop bit lasts half a bit more, leave a margin for the clocks */
		bit_us = DIV_ROUND_UP(USEC_PER_SEC, data->common.config.baudrate);
		if (k_cycle_get_32() - data->header_time < k_us_to_cyc_ceil32(bit_us)) {
			data->state = LIN_SAM0_TX_RESPONSE_SPACE;
			k_timer_start(&data->response_timer, K_USEC(bit_us), K_NO_WAIT);
		} else {
			data->state = LIN_SAM0_TX_DATA;
			lin_sam0_send_byte(dev, data->buf[0]);
		}
		lin_sam0_set_timeout(data, timeout);
	}

	k_spin_unlock(&data->lock, key);

	return err;
}

static int lin_sam0_read(const struct device *dev, struct lin_msg *msg, k_timeout_t timeout)
{
	struct lin_sam0_data *data = dev->data;
	k_spinlock_key_t key;
	int err;

	err = lin_sam0_check_msg(msg, 1U);
	if (err != 0) {
		return err;
	}

	key = k_spin_lock(&data->lock);

	err = lin_sam0_responder_ready(data);
	if (err == 0) {
		lin_sam0_prepare_rx(data, msg);
		data->state = LIN_SAM0_RX_DATA;
		lin_sam0_set_timeout(data, timeout);
	}

	k_spin_unlock(&data->lock, key);

	return err;
}

static int lin_sam0_wakeup_send(const struct device *dev)
{
	struct lin_sam0_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	int err = 0;

	if (!data->common.started) {
		err = -ENETDOWN;
	} else if (data->state != LIN_SAM0_IDLE) {
		err = -EBUSY;
	} else {
		data->state = LIN_SAM0_TX_WAKEUP;
		lin_sam0_send_byte(dev, data->common.config.baudrate < LIN_SAM0_WAKEUP_SLOW_BITRATE
						? LIN_SAM0_WAKEUP_BYTE_SLOW
						: LIN_SAM0_WAKEUP_BYTE);
	}

	k_spin_unlock(&data->lock, key);

	return err;
}

static int lin_sam0_set_event_callback(const struct device *dev, lin_event_callback_t callback,
				       void *user_data)
{
	struct lin_sam0_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	data->common.callback = callback;
	data->common.callback_data = user_data;

	k_spin_unlock(&data->lock, key);

	return 0;
}

static int lin_sam0_set_rx_filter(const struct device *dev, const struct lin_filter *filter)
{
	struct lin_sam0_data *data = dev->data;
	k_spinlock_key_t key;

	if (filter == NULL) {
		return -EINVAL;
	}

	if (data->common.config.mode != LIN_MODE_RESPONDER) {
		return -EPERM;
	}

	key = k_spin_lock(&data->lock);
	data->filter = *filter;
	data->filter_set = true;
	k_spin_unlock(&data->lock, key);

	return 0;
}

static DEVICE_API(lin, lin_sam0_driver_api) = {
	.start = lin_sam0_start,
	.stop = lin_sam0_stop,
	.configure = lin_sam0_configure,
	.get_config = lin_sam0_get_config,
	.set_rx_filter = lin_sam0_set_rx_filter,
	.send = lin_sam0_send,
	.receive = lin_sam0_receive,
	.response = lin_sam0_response,
	.read = lin_sam0_read,
	.wakeup_send = lin_sam0_wakeup_send,
	.set_event_callback = lin_sam0_set_event_callback,
};

static int lin_sam0_init(const struct device *dev)
{
	const struct lin_sam0_config *cfg = dev->config;
	struct lin_sam0_data *data = dev->data;
	const struct lin_config initial_config = data->common.config;
	int err;

	if (cfg->common.phy != NULL && !device_is_ready(cfg->common.phy)) {
		LOG_ERR_DEVICE_NOT_READY(cfg->common.phy);
		return -ENODEV;
	}

	data->dev = dev;
	data->deadline = sys_timepoint_calc(K_FOREVER);
	k_work_init_delayable(&data->timeout_work, lin_sam0_timeout_handler);
	k_timer_init(&data->response_timer, lin_sam0_response_timer_handler, NULL);

	err = lin_sam0_configure(dev, &initial_config);
	if (err != 0) {
		LOG_ERR("Unsupported devicetree configuration (err %d)", err);
		return err;
	}

	*cfg->mclk |= cfg->mclk_mask;

#ifdef MCLK
	GCLK->PCHCTRL[cfg->gclk_id].reg = GCLK_PCHCTRL_CHEN | GCLK_PCHCTRL_GEN(cfg->gclk_gen);
#else
	GCLK->CLKCTRL.reg = GCLK_CLKCTRL_CLKEN | GCLK_CLKCTRL_GEN(cfg->gclk_gen) |
			    GCLK_CLKCTRL_ID(cfg->gclk_id);
#endif

	lin_sam0_hw_disable(dev);

	err = pinctrl_apply_state(cfg->pcfg, PINCTRL_STATE_DEFAULT);
	if (err != 0) {
		return err;
	}

	cfg->irq_config_func();

	return 0;
}

#define LIN_SAM0_IRQ_CONNECT(idx, inst)                                                            \
	IRQ_CONNECT(DT_INST_IRQ_BY_IDX(inst, idx, irq), DT_INST_IRQ_BY_IDX(inst, idx, priority),   \
		    lin_sam0_isr, DEVICE_DT_INST_GET(inst), 0);                                    \
	irq_enable(DT_INST_IRQ_BY_IDX(inst, idx, irq))

#define LIN_SAM0_IRQ_INIT(inst) LISTIFY(DT_INST_NUM_IRQS(inst), LIN_SAM0_IRQ_CONNECT, (;), inst)

/* Generic clock generator selected by atmel,assigned-clocks */
#define LIN_SAM0_GCLK_GEN(inst) ATMEL_SAM0_DT_INST_ASSIGNED_CLOCKS_CELL_BY_NAME(inst, gclk, gen)

/*
 * Frequency of this generator. UTIL_CAT() and CONCAT() cannot be used: the
 * frequency of generator 0 may come from DT_PROP(), which uses UTIL_CAT() too.
 */
#define LIN_SAM0_GCLK_FREQ(inst)                                                                   \
	_CONCAT(_CONCAT(SOC_ATMEL_SAM0_GCLK, LIN_SAM0_GCLK_GEN(inst)), _FREQ_HZ)

#define LIN_SAM0_INITIAL_FLAGS(inst)                                                               \
	((DT_INST_PROP(inst, auto_sync) ? LIN_BUS_AUTO_SYNC : 0U) |                                \
	 (DT_INST_PROP(inst, conflict_detection) ? LIN_BUS_CONFLICT_DETECTION : 0U))

#define LIN_SAM0_INIT(inst)                                                                        \
	PINCTRL_DT_INST_DEFINE(inst);                                                              \
                                                                                                   \
	static void lin_sam0_irq_config_##inst(void)                                               \
	{                                                                                          \
		LIN_SAM0_IRQ_INIT(inst);                                                           \
	}                                                                                          \
                                                                                                   \
	static const struct lin_sam0_config lin_sam0_config_##inst = {                             \
		.common = LIN_DT_DRIVER_CONFIG_INST_GET(inst, LIN_SAM0_MIN_BITRATE,                \
							LIN_SAM0_MAX_BITRATE),                     \
		.regs = (SercomUsart *)DT_INST_REG_ADDR(inst),                                     \
		.pads = (DT_INST_PROP(inst, rxpo) << SERCOM_USART_CTRLA_RXPO_Pos) |                \
			(DT_INST_PROP(inst, txpo) << SERCOM_USART_CTRLA_TXPO_Pos),                 \
		.mclk = ATMEL_SAM0_DT_INST_MCLK_PM_REG_ADDR_OFFSET(inst),                          \
		.mclk_mask = ATMEL_SAM0_DT_INST_MCLK_PM_PERIPH_MASK(inst, bit),                    \
		.gclk_gen = LIN_SAM0_GCLK_GEN(inst),                                               \
		.gclk_freq = LIN_SAM0_GCLK_FREQ(inst),                                             \
		.gclk_id = DT_INST_CLOCKS_CELL_BY_NAME(inst, gclk, id),                            \
		.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(inst),                                      \
		.irq_config_func = lin_sam0_irq_config_##inst,                                     \
	};                                                                                         \
                                                                                                   \
	static struct lin_sam0_data lin_sam0_data_##inst = {                                       \
		.common.config =                                                                   \
			{                                                                          \
				.mode = DT_INST_PROP(inst, commander) ? LIN_MODE_COMMANDER         \
								      : LIN_MODE_RESPONDER,        \
				.baudrate = DT_INST_PROP(inst, bitrate),                           \
				.break_len = DT_INST_PROP(inst, break_len),                        \
				.break_delimiter_len = DT_INST_PROP(inst, break_delimiter),        \
				.flags = LIN_SAM0_INITIAL_FLAGS(inst),                             \
			},                                                                         \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(inst, lin_sam0_init, NULL, &lin_sam0_data_##inst,                    \
			      &lin_sam0_config_##inst, POST_KERNEL, CONFIG_LIN_INIT_PRIORITY,      \
			      &lin_sam0_driver_api);

DT_INST_FOREACH_STATUS_OKAY(LIN_SAM0_INIT)

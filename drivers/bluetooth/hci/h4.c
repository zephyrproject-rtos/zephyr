/* h4.c - H:4 UART based Bluetooth driver */

/*
 * Copyright (c) 2015-2016 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stddef.h>

#include <zephyr/kernel.h>
#include <zephyr/arch/cpu.h>

#include <zephyr/init.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/sys/util.h>
#include <zephyr/sys/byteorder.h>
#include <string.h>

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/drivers/bluetooth.h>
#include <zephyr/drivers/bluetooth/h4.h>

#define LOG_LEVEL CONFIG_BT_HCI_DRIVER_LOG_LEVEL
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(bt_driver);

#include "common/bt_str.h"

#include "../util.h"

#define DT_DRV_COMPAT zephyr_bt_hci_uart

#if defined(CONFIG_BT_H4_STARTUP_SYNC)
#define H4_RESET_COMPLETE_HDR_SIZE \
	(sizeof(struct bt_hci_evt_hdr) + sizeof(struct bt_hci_evt_cmd_complete))
#define H4_RX_HDR_SIZE H4_RESET_COMPLETE_HDR_SIZE
#else
#define H4_RX_HDR_SIZE BT_HCI_ACL_HDR_SIZE
#endif

struct h4_data {
	/* bt_hci_driver_data must be first */
	struct bt_hci_driver_data common;

	struct {
		uint8_t type;
		struct net_buf *buf;
		struct k_fifo fifo;
	} tx;

	struct {
		struct net_buf *buf;
		struct k_fifo   fifo;

		struct k_sem    ready;

		/* Boolean: set by the ISR when it found no buffer for the packet and
		 * stopped receiving. rx_thread owns the RX state until it clears it.
		 */
		atomic_t        deferred;

		/* Boolean: set while the transport is being stopped, for rx_thread
		 * to end itself.
		 */
		atomic_t        stopping;

		/* Byte counts: still to be read of the current header or payload,
		 * and still to be read and dropped.
		 */
		uint16_t        remaining;
		uint16_t        discard;

		bool            have_hdr;
		bool            discardable;

		uint8_t         hdr_len;

		uint8_t         type;
#if defined(CONFIG_BT_H4_STARTUP_SYNC)
		bool            syncing;
		bool            reset_written;
		uint8_t         sync_len;
		uint8_t         sync_buf[1U + H4_RESET_COMPLETE_HDR_SIZE];
#endif
		union {
			struct bt_hci_evt_hdr evt;
			struct bt_hci_acl_hdr acl;
			struct bt_hci_iso_hdr iso;
			struct bt_hci_sco_hdr sco;
			uint8_t hdr[H4_RX_HDR_SIZE];
		};
	} rx;

#if defined(CONFIG_BT_H4_VND_OPEN)
	/* Commands of the vendor extension, sent while opening */
	struct bt_hci_lockstep lockstep;
#endif
};

struct h4_config {
	/* bt_hci_driver_config must be first */
	struct bt_hci_driver_config common;

	const struct device *uart;
	k_thread_stack_t *rx_thread_stack;
	size_t rx_thread_stack_size;
	struct k_thread *rx_thread;
#if defined(CONFIG_BT_H4_STARTUP_SYNC)
	bool startup_sync;
#endif
#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(reset_gpios)
	struct gpio_dt_spec reset;
	uint16_t reset_ms;
#endif /* DT_ANY_INST_HAS_PROP_STATUS_OKAY(reset_gpios) */
#if defined(CONFIG_BT_H4_VND_OPEN)
	struct net_buf_pool *vnd_pool;
#endif
};

static inline void h4_get_type(const struct device *dev)
{
	const struct h4_config *cfg = dev->config;
	struct h4_data *h4 = dev->data;

	/* Get packet type */
	if (uart_fifo_read(cfg->uart, &h4->rx.type, 1) != 1) {
		LOG_WRN("Unable to read H:4 packet type");
		h4->rx.type = BT_HCI_H4_NONE;
		return;
	}

	switch (h4->rx.type) {
	case BT_HCI_H4_EVT:
		h4->rx.remaining = sizeof(h4->rx.evt);
		h4->rx.hdr_len = h4->rx.remaining;
		break;
	case BT_HCI_H4_ACL:
		h4->rx.remaining = sizeof(h4->rx.acl);
		h4->rx.hdr_len = h4->rx.remaining;
		break;
#if defined(CONFIG_BT_VOICE_OVER_HCI)
	case BT_HCI_H4_SCO:
		h4->rx.remaining = sizeof(h4->rx.sco);
		h4->rx.hdr_len = h4->rx.remaining;
		break;
#endif /* CONFIG_BT_VOICE_OVER_HCI */
	case BT_HCI_H4_ISO:
		if (IS_ENABLED(CONFIG_BT_ISO)) {
			h4->rx.remaining = sizeof(h4->rx.iso);
			h4->rx.hdr_len = h4->rx.remaining;
			break;
		}
		__fallthrough;
	default:
		LOG_ERR("Unknown H:4 type 0x%02x", h4->rx.type);
		h4->rx.type = BT_HCI_H4_NONE;
	}
}

static void h4_read_hdr(const struct device *dev)
{
	const struct h4_config *cfg = dev->config;
	struct h4_data *h4 = dev->data;
	int bytes_read = h4->rx.hdr_len - h4->rx.remaining;
	int ret;

	ret = uart_fifo_read(cfg->uart, h4->rx.hdr + bytes_read, h4->rx.remaining);
	if (unlikely(ret < 0)) {
		LOG_ERR("Unable to read from UART (ret %d)", ret);
	} else {
		h4->rx.remaining -= ret;
	}
}

static inline void get_acl_hdr(const struct device *dev)
{
	struct h4_data *h4 = dev->data;

	h4_read_hdr(dev);

	if (!h4->rx.remaining) {
		struct bt_hci_acl_hdr *hdr = &h4->rx.acl;

		h4->rx.remaining = sys_le16_to_cpu(hdr->len);
		LOG_DBG("Got ACL header. Payload %u bytes", h4->rx.remaining);
		h4->rx.have_hdr = true;
	}
}

#if defined(CONFIG_BT_VOICE_OVER_HCI)
static inline void get_sco_hdr(const struct device *dev)
{
	struct h4_data *h4 = dev->data;

	h4_read_hdr(dev);

	if (!h4->rx.remaining) {
		struct bt_hci_sco_hdr *hdr = &h4->rx.sco;

		h4->rx.remaining = hdr->len;
		LOG_DBG("Got SCO header. Payload %u bytes", h4->rx.remaining);
		h4->rx.have_hdr = true;
	}
}
#endif /* CONFIG_BT_VOICE_OVER_HCI */

static inline void get_iso_hdr(const struct device *dev)
{
	struct h4_data *h4 = dev->data;

	h4_read_hdr(dev);

	if (!h4->rx.remaining) {
		struct bt_hci_iso_hdr *hdr = &h4->rx.iso;

		h4->rx.remaining = bt_iso_hdr_len(sys_le16_to_cpu(hdr->len));
		LOG_DBG("Got ISO header. Payload %u bytes", h4->rx.remaining);
		h4->rx.have_hdr = true;
	}
}

static inline void get_evt_hdr(const struct device *dev)
{
	struct h4_data *h4 = dev->data;

	struct bt_hci_evt_hdr *hdr = &h4->rx.evt;

	h4_read_hdr(dev);

	if (h4->rx.hdr_len == sizeof(*hdr) && h4->rx.remaining < sizeof(*hdr)) {
		switch (h4->rx.evt.evt) {
		case BT_HCI_EVT_LE_META_EVENT:
			h4->rx.remaining++;
			h4->rx.hdr_len++;
			break;
#if defined(CONFIG_BT_CLASSIC)
		case BT_HCI_EVT_INQUIRY_RESULT_WITH_RSSI:
		case BT_HCI_EVT_EXTENDED_INQUIRY_RESULT:
			h4->rx.discardable = true;
			break;
#endif
		}
	}

	if (!h4->rx.remaining) {
		if (h4->rx.evt.evt == BT_HCI_EVT_LE_META_EVENT &&
		    (h4->rx.hdr[sizeof(*hdr)] == BT_HCI_EVT_LE_ADVERTISING_REPORT)) {
			LOG_DBG("Marking adv report as discardable");
			h4->rx.discardable = true;
		}

		h4->rx.remaining = hdr->len - (h4->rx.hdr_len - sizeof(*hdr));
		LOG_DBG("Got event header. Payload %u bytes", hdr->len);
		h4->rx.have_hdr = true;
	}
}


static void reset_rx(struct h4_data *h4)
{
	net_buf_drop(&h4->rx.buf);

	h4->rx.type = BT_HCI_H4_NONE;
	h4->rx.remaining = 0U;
	h4->rx.have_hdr = false;
	h4->rx.hdr_len = 0U;
	h4->rx.discardable = false;
}

/* Puts the header into rx.buf, which the caller has just allocated, or
 * discards the packet, leaving rx.buf NULL, if the header and payload do not
 * fit in it.
 */
static void init_rx_buf(struct h4_data *h4)
{
	size_t buf_tailroom = net_buf_tailroom(h4->rx.buf);

	if (buf_tailroom < (h4->rx.remaining + h4->rx.hdr_len)) {
		LOG_ERR("Not enough space in buffer %u/%zu", h4->rx.remaining + h4->rx.hdr_len,
			buf_tailroom);
		h4->rx.discard = h4->rx.remaining;
		reset_rx(h4);
		return;
	}

	(void)net_buf_add_mem(h4->rx.buf, h4->rx.hdr, h4->rx.hdr_len);
}

/* Hands the packet completed in rx.buf to rx_thread */
static void rx_complete(struct h4_data *h4)
{
	struct net_buf *buf = h4->rx.buf;

	h4->rx.buf = NULL;
	reset_rx(h4);

	LOG_DBG("Putting buf %p to rx fifo", buf);
	k_fifo_put(&h4->rx.fifo, buf);
	k_sem_give(&h4->rx.ready);
}

/* Called only once the header is in: the pool depends on the packet type and,
 * for an event, on its code and whether it is discardable.
 */
static struct net_buf *get_rx(struct h4_data *h4, k_timeout_t timeout)
{
	LOG_DBG("type 0x%02x, evt 0x%02x", h4->rx.type, h4->rx.evt.evt);

	switch (h4->rx.type) {
	case BT_HCI_H4_EVT:
		return bt_buf_get_evt(h4->rx.evt.evt, h4->rx.discardable, timeout);
	case BT_HCI_H4_ACL:
		return bt_buf_get_rx(BT_BUF_ACL_IN, timeout);
#if defined(CONFIG_BT_VOICE_OVER_HCI)
	case BT_HCI_H4_SCO:
		return bt_buf_get_rx(BT_BUF_SCO_IN, timeout);
#endif /* CONFIG_BT_VOICE_OVER_HCI */
	case BT_HCI_H4_ISO:
		if (IS_ENABLED(CONFIG_BT_ISO)) {
			return bt_buf_get_rx(BT_BUF_ISO_IN, timeout);
		}
	}

	return NULL;
}

static bool rx_stopping(const struct h4_data *h4)
{
	return atomic_get(&h4->rx.stopping) != 0;
}

/* How long rx_thread waits for a buffer at a time, before it checks whether
 * the transport is being stopped.
 */
#define RX_BUF_WAIT K_MSEC(10)

/* Waits for a buffer for the deferred packet, or returns NULL once the
 * transport is being stopped. A wait for a buffer cannot be ended from outside,
 * so it is cut into periods, with a check before each.
 */
static struct net_buf *get_rx_deferred(struct h4_data *h4)
{
	struct net_buf *buf = NULL;

	while ((buf == NULL) && !rx_stopping(h4)) {
		buf = get_rx(h4, RX_BUF_WAIT);
	}

	return buf;
}

#if defined(CONFIG_BT_H4_VND_OPEN)
/* Responses to the vendor extension's own commands, sent while opening */
static bool vnd_consumed(struct h4_data *h4, struct net_buf *buf)
{
	return bt_hci_lockstep_feed(&h4->lockstep, buf->data, buf->len);
}
#else
static bool vnd_consumed(struct h4_data *h4, struct net_buf *buf)
{
	ARG_UNUSED(h4);
	ARG_UNUSED(buf);

	return false;
}
#endif

static void rx_thread(void *p1, void *p2, void *p3)
{
	const struct device *dev = p1;
	const struct h4_config *cfg = dev->config;
	struct h4_data *h4 = dev->data;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	LOG_DBG("started");

	uart_irq_rx_enable(cfg->uart);

	while (!rx_stopping(h4)) {
		k_sem_take(&h4->rx.ready, K_FOREVER);

		/* Stop delivering once the transport is being stopped */
		while (!rx_stopping(h4)) {
			struct net_buf *buf = k_fifo_get(&h4->rx.fifo, K_NO_WAIT);

			if (buf == NULL) {
				break;
			}

			if (vnd_consumed(h4, buf)) {
				net_buf_unref(buf);
			} else {
				LOG_DBG("Calling bt_hci_recv(%p)", buf);
				bt_hci_recv(dev, buf);
			}

			/* Give other threads a chance to run if the ISR
			 * is receiving data so fast that rx.fifo never
			 * or very rarely goes empty.
			 */
			k_yield();
		}

		/* Only once no packet is queued, as the allocation may have to wait
		 * for the host to free one of them. The ISR queues none while
		 * deferred, and gave rx.ready for any it queued before.
		 */
		if (atomic_get(&h4->rx.deferred) != 0 && k_fifo_is_empty(&h4->rx.fifo)) {
			h4->rx.buf = get_rx_deferred(h4);
			if (h4->rx.buf == NULL) {
				break;
			}

			LOG_DBG("Got rx.buf %p", h4->rx.buf);
			init_rx_buf(h4);
			if (h4->rx.buf != NULL && h4->rx.remaining == 0U) {
				rx_complete(h4);
			}

			(void)atomic_clear(&h4->rx.deferred);
			uart_irq_rx_enable(cfg->uart);
		}
	}
}

static size_t h4_discard(const struct device *uart, size_t len)
{
	uint8_t buf[33];
	int err;

	err = uart_fifo_read(uart, buf, MIN(len, sizeof(buf)));
	if (unlikely(err < 0)) {
		LOG_ERR("Unable to read from UART (err %d)", err);
		return 0;
	}

	return err;
}

static inline void read_payload(const struct device *dev)
{
	const struct h4_config *cfg = dev->config;
	struct h4_data *h4 = dev->data;
	int read;

	if (!h4->rx.buf) {
		h4->rx.buf = get_rx(h4, K_NO_WAIT);
		if (!h4->rx.buf) {
			if (h4->rx.discardable) {
				LOG_WRN("Discarding event 0x%02x", h4->rx.evt.evt);
				h4->rx.discard = h4->rx.remaining;
				reset_rx(h4);
				return;
			}

			LOG_WRN("Failed to allocate, deferring to rx_thread");
			uart_irq_rx_disable(cfg->uart);
			(void)atomic_set(&h4->rx.deferred, 1);
			/*
			 * At this time, HCI UART RX is turned off, which means that no new
			 * received data buffer will be put into the RX FIFO. This will cause
			 * `rx.ready` to not be modified. It will probably remain unchanged and
			 * the count of `rx.ready` will probably be 0.
			 *
			 * Since it is uncertain whether the RX thread is blocked waiting for
			 * `rx.ready`, give a semaphore to try to wake up the RX thread.
			 * Then there will be a renewed attempt at allocating an RX buffer in
			 * the RX thread.
			 */
			k_sem_give(&h4->rx.ready);
			return;
		}

		LOG_DBG("Allocated rx.buf %p", h4->rx.buf);

		init_rx_buf(h4);
		/* init_rx_buf may drop h4->rx.buf */
		if (h4->rx.buf == NULL) {
			return;
		}
	}

	read = uart_fifo_read(cfg->uart, net_buf_tail(h4->rx.buf), h4->rx.remaining);
	if (unlikely(read < 0)) {
		LOG_ERR("Failed to read UART (err %d)", read);
		return;
	}

	net_buf_add(h4->rx.buf, read);
	h4->rx.remaining -= read;

	LOG_DBG("got %d bytes, remaining %u", read, h4->rx.remaining);
	LOG_DBG("Payload (len %u): %s", h4->rx.buf->len,
		bt_hex(h4->rx.buf->data, h4->rx.buf->len));

	if (h4->rx.remaining) {
		return;
	}

	rx_complete(h4);
}

static inline void read_header(const struct device *dev)
{
	struct h4_data *h4 = dev->data;

	switch (h4->rx.type) {
	case BT_HCI_H4_NONE:
		h4_get_type(dev);
		return;
	case BT_HCI_H4_EVT:
		get_evt_hdr(dev);
		break;
	case BT_HCI_H4_ACL:
		get_acl_hdr(dev);
		break;
#if defined(CONFIG_BT_VOICE_OVER_HCI)
	case BT_HCI_H4_SCO:
		get_sco_hdr(dev);
		break;
#endif /* CONFIG_BT_VOICE_OVER_HCI */
	case BT_HCI_H4_ISO:
		if (IS_ENABLED(CONFIG_BT_ISO)) {
			get_iso_hdr(dev);
			break;
		}
		__fallthrough;
	default:
		CODE_UNREACHABLE;
		return;
	}
}

#if defined(CONFIG_BT_H4_STARTUP_SYNC)
static void startup_sync_init(struct h4_data *h4, const struct h4_config *cfg)
{
	/* The no-reset quirk makes the Host skip HCI Reset. */
	h4->rx.syncing = cfg->startup_sync && (cfg->common.quirks & BT_HCI_QUIRK_NO_RESET) == 0U;
	h4->rx.reset_written = false;
	h4->rx.sync_len = 0U;
}

static bool startup_sync_waiting_for_tx(const struct h4_data *h4)
{
	return h4->rx.syncing && !h4->rx.reset_written;
}

static void startup_sync_tx_start(struct h4_data *h4)
{
	if (startup_sync_waiting_for_tx(h4)) {
		const struct net_buf *buf = h4->tx.buf;

		/* Cancel startup sync before sending a non-Reset first packet
		 * so the normal RX path can handle its response.
		 */
		h4->rx.syncing = buf->len == 1U + sizeof(struct bt_hci_cmd_hdr) &&
				 buf->data[0] == BT_HCI_H4_CMD &&
				 sys_get_le16(&buf->data[1]) == BT_HCI_OP_RESET &&
				 buf->data[1U + offsetof(struct bt_hci_cmd_hdr, param_len)] == 0U;
	}
}

static void startup_sync_tx_done(struct h4_data *h4)
{
	if (startup_sync_waiting_for_tx(h4)) {
		h4->rx.reset_written = true;
	}
}

static bool startup_sync_rx(struct h4_data *h4, const struct device *uart)
{
	/* A single RX-ready notification can cover multiple bytes. */
	while (h4->rx.syncing) {
		uint8_t byte;

		if (uart_fifo_read(uart, &byte, 1) != 1) {
			return true;
		}

		/* Discard input until the UART has accepted the full Reset command. */
		if (!h4->rx.reset_written) {
			continue;
		}

		/* Keep a sliding window so the response can start at any byte. */
		if (h4->rx.sync_len == sizeof(h4->rx.sync_buf)) {
			(void)memmove(h4->rx.sync_buf, h4->rx.sync_buf + 1,
				      sizeof(h4->rx.sync_buf) - 1U);
			h4->rx.sync_len--;
		}
		h4->rx.sync_buf[h4->rx.sync_len] = byte;
		h4->rx.sync_len++;

		/* Reset Command Complete: H:4 type, event code, parameter length,
		 * command credits, and opcode (little-endian). Normal RX reads the
		 * status byte.
		 */
		if (h4->rx.sync_len == sizeof(h4->rx.sync_buf) &&
		    h4->rx.sync_buf[0] == BT_HCI_H4_EVT &&
		    h4->rx.sync_buf[1] == BT_HCI_EVT_CMD_COMPLETE &&
		    h4->rx.sync_buf[2] == sizeof(struct bt_hci_evt_cmd_complete) +
					  sizeof(struct bt_hci_evt_cc_status) &&
		    sys_get_le16(&h4->rx.sync_buf[4]) == BT_HCI_OP_RESET) {
			h4->rx.syncing = false;
			h4->rx.type = BT_HCI_H4_EVT;
			(void)memcpy(h4->rx.hdr, h4->rx.sync_buf + 1,
				     H4_RESET_COMPLETE_HDR_SIZE);
			h4->rx.hdr_len = H4_RESET_COMPLETE_HDR_SIZE;
			h4->rx.remaining = sizeof(struct bt_hci_evt_cc_status);
			h4->rx.have_hdr = true;
		}
	}

	return false;
}
#else
static void startup_sync_init(struct h4_data *h4, const struct h4_config *cfg)
{
	ARG_UNUSED(h4);
	ARG_UNUSED(cfg);
}

static bool startup_sync_waiting_for_tx(const struct h4_data *h4)
{
	ARG_UNUSED(h4);

	return false;
}

static void startup_sync_tx_start(struct h4_data *h4)
{
	ARG_UNUSED(h4);
}

static void startup_sync_tx_done(struct h4_data *h4)
{
	ARG_UNUSED(h4);
}

static bool startup_sync_rx(struct h4_data *h4, const struct device *uart)
{
	ARG_UNUSED(h4);
	ARG_UNUSED(uart);

	return false;
}
#endif

static inline void process_tx(const struct device *dev)
{
	const struct h4_config *cfg = dev->config;
	struct h4_data *h4 = dev->data;
	int bytes;

	if (!h4->tx.buf) {
		h4->tx.buf = k_fifo_get(&h4->tx.fifo, K_NO_WAIT);
		if (!h4->tx.buf) {
			LOG_ERR("TX interrupt but no pending buffer!");
			uart_irq_tx_disable(cfg->uart);
			return;
		}

		startup_sync_tx_start(h4);
	}

	bytes = uart_fifo_fill(cfg->uart, h4->tx.buf->data, h4->tx.buf->len);
	if (unlikely(bytes < 0)) {
		LOG_ERR("Unable to write to UART (err %d)", bytes);
	} else {
		net_buf_pull(h4->tx.buf, bytes);
	}

	if (h4->tx.buf->len) {
		return;
	}

	startup_sync_tx_done(h4);

	h4->tx.type = BT_HCI_H4_NONE;
	net_buf_unref(h4->tx.buf);
	h4->tx.buf = k_fifo_get(&h4->tx.fifo, K_NO_WAIT);
	if (!h4->tx.buf) {
		uart_irq_tx_disable(cfg->uart);
	}
}

static inline void process_rx(const struct device *dev)
{
	const struct h4_config *cfg = dev->config;
	struct h4_data *h4 = dev->data;

	/* rx_thread owns the RX state. A TX interrupt gets here too, as
	 * uart_irq_rx_ready() need not depend on the RX interrupt being enabled,
	 * and an RX one if rx_thread enabled RX after the ISR deferred: the
	 * unread data would keep that interrupt pending.
	 */
	if (atomic_get(&h4->rx.deferred) != 0) {
		uart_irq_rx_disable(cfg->uart);

		/* rx_thread may have handed the RX state back on another CPU */
		if (atomic_get(&h4->rx.deferred) == 0) {
			uart_irq_rx_enable(cfg->uart);
		}

		return;
	}

	LOG_DBG("remaining %u discard %u have_hdr %u rx.buf %p len %u",
		h4->rx.remaining, h4->rx.discard, h4->rx.have_hdr, h4->rx.buf,
		h4->rx.buf ? h4->rx.buf->len : 0);

	if (startup_sync_rx(h4, cfg->uart)) {
		return;
	}

	if (h4->rx.discard) {
		h4->rx.discard -= h4_discard(cfg->uart, h4->rx.discard);
		return;
	}

	if (!h4->rx.have_hdr) {
		read_header(dev);

		/* A packet without payload is complete with its header, and no
		 * more data may arrive to complete it later.
		 */
		if (!h4->rx.have_hdr || h4->rx.remaining > 0U) {
			return;
		}
	}

	read_payload(dev);
}

static void bt_uart_isr(const struct device *uart, void *user_data)
{
	struct device *dev = user_data;

	while (true) {
		uart_irq_update(uart);

		if (uart_irq_is_pending(uart) <= 0) {
			break;
		}

		/* Drain pending RX before sending HCI Reset. */
		if (startup_sync_waiting_for_tx(dev->data) && uart_irq_rx_ready(uart)) {
			process_rx(dev);
		}

		if (uart_irq_tx_ready(uart)) {
			process_tx(dev);
		}

		if (uart_irq_rx_ready(uart)) {
			process_rx(dev);
		}
	}
}

static int h4_send(const struct device *dev, struct net_buf *buf)
{
	const struct h4_config *cfg = dev->config;
	struct h4_data *h4 = dev->data;

	LOG_DBG("buf %p type %u len %u", buf, buf->data[0], buf->len);

	k_fifo_put(&h4->tx.fifo, buf);
	uart_irq_tx_enable(cfg->uart);

	return 0;
}

#if defined(CONFIG_BT_H4_VND_OPEN)
static int h4_send_raw(const struct device *dev, const uint8_t *pkt, size_t len)
{
	const struct h4_config *cfg = dev->config;
	struct net_buf *buf;

	/* The pool holds one packet: the previous command has been written to the
	 * UART, and its buffer returned, before its response lets the next one out.
	 */
	buf = net_buf_alloc(cfg->vnd_pool, K_NO_WAIT);
	if (buf == NULL) {
		return -ENOBUFS;
	}

	if (len > net_buf_tailroom(buf)) {
		/* Longer than CONFIG_BT_BUF_CMD_TX_SIZE allows */
		net_buf_unref(buf);
		return -EMSGSIZE;
	}

	net_buf_add_mem(buf, pkt, len);

	return h4_send(dev, buf);
}
#endif /* CONFIG_BT_H4_VND_OPEN */

/* Stops reception and transmission and drops what is queued or half received,
 * so that the next open() starts from a clean transport.
 */
static int h4_stop(const struct device *dev)
{
	const struct h4_config *cfg = dev->config;
	struct h4_data *h4 = dev->data;
	int err;

	/* rx_thread ends itself. Aborting it would lose what it holds, such as a
	 * buffer it has just been handed or a recv callback in progress.
	 */
	(void)atomic_set(&h4->rx.stopping, 1);
	k_sem_give(&h4->rx.ready);

	err = k_thread_join(cfg->rx_thread, K_FOREVER);
	if (err != 0) {
		return err;
	}

	/* Only now, as rx_thread enables RX once it has a buffer for a deferred
	 * packet.
	 */
	uart_irq_rx_disable(cfg->uart);
	uart_irq_tx_disable(cfg->uart);

	reset_rx(h4);
	h4->rx.discard = 0U;
	(void)atomic_clear(&h4->rx.deferred);
	(void)atomic_clear(&h4->rx.stopping);
	net_buf_fifo_purge(&h4->rx.fifo);
	k_sem_reset(&h4->rx.ready);

	net_buf_drop(&h4->tx.buf);
	h4->tx.type = BT_HCI_H4_NONE;
	net_buf_fifo_purge(&h4->tx.fifo);

	return 0;
}

/** Setup the HCI transport, which usually means to reset the Bluetooth IC
  *
  * @param dev The device structure for the bus connecting to the IC
  *
  * @return 0 on success, negative error value on failure
  */
int __weak bt_hci_transport_setup(const struct device *uart)
{
	h4_discard(uart, 32);
	return 0;
}

static int h4_open(const struct device *dev)
{
	const struct h4_config *cfg = dev->config;
	struct h4_data *h4 = dev->data;
	int ret;
	k_tid_t tid;

	LOG_DBG("");

	uart_irq_rx_disable(cfg->uart);
	uart_irq_tx_disable(cfg->uart);

	ret = bt_hci_transport_setup(cfg->uart);
	if (ret < 0) {
		return -EIO;
	}

	uart_irq_callback_user_data_set(cfg->uart, bt_uart_isr, (void *)dev);

#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(reset_gpios)
	if (cfg->reset.port) {
		(void)gpio_pin_configure_dt(&cfg->reset, GPIO_OUTPUT_ACTIVE);
		k_sleep(K_MSEC(cfg->reset_ms));
		gpio_pin_set_dt(&cfg->reset, 0);
	}
#endif

#if defined(CONFIG_BT_H4_VND_OPEN)
	/* Every open() starts a new session with the controller: what it allowed
	 * or sent before does not count, and any reset of it happened above.
	 */
	bt_hci_lockstep_reset(&h4->lockstep);
#endif

	startup_sync_init(h4, cfg);

	tid = k_thread_create(cfg->rx_thread, cfg->rx_thread_stack,
			      cfg->rx_thread_stack_size,
			      rx_thread, (void *)dev, NULL, NULL,
			      K_PRIO_COOP(CONFIG_BT_RX_PRIO),
			      0, K_NO_WAIT);
	k_thread_name_set(tid, "bt_rx_thread");

	/* Active rx_thread at first time */
	k_sem_give(&h4->rx.ready);

#if defined(CONFIG_BT_H4_VND_OPEN)
	ret = bt_h4_vnd_open(dev, cfg->uart, &h4->lockstep);
	if (ret < 0) {
		__maybe_unused int err;

		LOG_ERR("Vendor initialization failed (err %d)", ret);
		/* A failed open() is not followed by close(). This thread is not
		 * rx_thread and is not joined by it, so the stop succeeds.
		 */
		err = h4_stop(dev);
		__ASSERT_NO_MSG(err == 0);
		(void)bt_hci_transport_teardown(cfg->uart);
		return ret;
	}
#endif

	return 0;
}

int __weak bt_hci_transport_teardown(const struct device *dev)
{
	return 0;
}

static int h4_close(const struct device *dev)
{
	const struct h4_config *cfg = dev->config;
	int err;

	LOG_DBG("");

	uart_irq_rx_disable(cfg->uart);
	uart_irq_tx_disable(cfg->uart);

	err = bt_hci_transport_teardown(cfg->uart);
	if (err < 0) {
		return err;
	}

	return h4_stop(dev);
}

#if defined(CONFIG_BT_HCI_SETUP)
static int h4_setup(const struct device *dev, const struct bt_hci_setup_params *params)
{
	const struct h4_config *cfg = dev->config;

	/* Extern bt_h4_vnd_setup function.
	 * This function executes vendor-specific commands sequence to
	 * initialize BT Controller before BT Host executes Reset sequence.
	 * bt_h4_vnd_setup function must be implemented in vendor-specific HCI
	 * extension module if CONFIG_BT_HCI_SETUP is enabled.
	 */
	extern int bt_h4_vnd_setup(const struct device *dev,
				   const struct bt_hci_setup_params *params);

	return bt_h4_vnd_setup(cfg->uart, params);
}
#endif

static int h4_init(const struct device *dev)
{
#if defined(CONFIG_BT_H4_VND_OPEN)
	struct h4_data *h4 = dev->data;

	bt_hci_lockstep_init(&h4->lockstep, dev, h4_send_raw);
#endif

	return 0;
}

static DEVICE_API(bt_hci, h4_driver_api) = {
	.open = h4_open,
	.send = h4_send,
	.close = h4_close,
#if defined(CONFIG_BT_HCI_SETUP)
	.setup = h4_setup,
#endif
};

#if defined(CONFIG_BT_H4_VND_OPEN)
/* One command packet of the vendor extension, of up to CONFIG_BT_BUF_CMD_TX_SIZE
 * parameter bytes: an extension with longer commands needs that option raised.
 */
#define BT_UART_VND_POOL_DEFINE(inst) \
	NET_BUF_POOL_FIXED_DEFINE(vnd_pool_##inst, 1, \
				  BT_HCI_PKT_CMD_SIZE(CONFIG_BT_BUF_CMD_TX_SIZE), 0, NULL)
#define BT_UART_VND_POOL_INIT(inst) .vnd_pool = &vnd_pool_##inst,
#else
#define BT_UART_VND_POOL_DEFINE(inst)
#define BT_UART_VND_POOL_INIT(inst)
#endif

#define BT_UART_DEVICE_INIT(inst) \
	static K_KERNEL_STACK_DEFINE(rx_thread_stack_##inst, CONFIG_BT_DRV_RX_STACK_SIZE); \
	static struct k_thread rx_thread_##inst; \
	BT_UART_VND_POOL_DEFINE(inst); \
	static const struct h4_config h4_config_##inst = { \
		.common = BT_DT_HCI_DRIVER_CONFIG_INST_GET(inst), \
		.uart = DEVICE_DT_GET(DT_INST_PARENT(inst)), \
		.rx_thread_stack = rx_thread_stack_##inst, \
		.rx_thread_stack_size = K_KERNEL_STACK_SIZEOF(rx_thread_stack_##inst), \
		.rx_thread = &rx_thread_##inst, \
		IF_ENABLED(CONFIG_BT_H4_STARTUP_SYNC, \
			   (.startup_sync = DT_INST_PROP(inst, bt_hci_h4_startup_sync),)) \
		COND_CODE_1(DT_ANY_INST_HAS_PROP_STATUS_OKAY(reset_gpios), \
			(.reset = GPIO_DT_SPEC_INST_GET_OR(inst, reset_gpios, {0}), \
			.reset_ms = DT_INST_PROP_OR(inst, reset_assert_duration_ms, 0), \
		), ()) \
		BT_UART_VND_POOL_INIT(inst) \
	}; \
	static struct h4_data h4_data_##inst = { \
		.rx = { \
			.fifo = Z_FIFO_INITIALIZER(h4_data_##inst.rx.fifo), \
			.ready = Z_SEM_INITIALIZER(h4_data_##inst.rx.ready, 0, 1), \
		}, \
		.tx = { \
			.fifo = Z_FIFO_INITIALIZER(h4_data_##inst.tx.fifo), \
		}, \
	}; \
	DEVICE_DT_INST_DEFINE(inst, h4_init, NULL, &h4_data_##inst, &h4_config_##inst, \
			      POST_KERNEL, CONFIG_BT_HCI_INIT_PRIORITY, &h4_driver_api)

DT_INST_FOREACH_STATUS_OKAY(BT_UART_DEVICE_INIT)

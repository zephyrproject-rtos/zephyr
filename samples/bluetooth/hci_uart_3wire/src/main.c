/*
 * Copyright (c) 2024 Xiaomi Corporation
 * Copyright (c) 2015-2016 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/arch/cpu.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>

#include <zephyr/net_buf.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/l2cap.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/buf.h>
#include <zephyr/bluetooth/hci_raw.h>

#define LOG_MODULE_NAME hci_uart_3wire
LOG_MODULE_REGISTER(LOG_MODULE_NAME);

static K_KERNEL_STACK_DEFINE(tx_stack, CONFIG_BT_HCI_TX_STACK_SIZE);
static K_KERNEL_STACK_DEFINE(rx_stack, CONFIG_BT_RX_STACK_SIZE);

static struct k_thread tx_thread_data;
static struct k_thread rx_thread_data;

static struct k_work_delayable ack_work;
static struct k_work_delayable retx_work;
static struct k_work_delayable link_work;

#define HCI_3WIRE_ACK_PKT	0x00
#define HCI_COMMAND_PKT		0x01
#define HCI_ACLDATA_PKT		0x02
#define HCI_SCODATA_PKT		0x03
#define HCI_EVENT_PKT		0x04
#define HCI_ISODATA_PKT		0x05
#define HCI_3WIRE_LINK_PKT	0x0f
#define HCI_VENDOR_PKT		0xff

static bool reliable_packet(uint8_t type)
{
	switch (type) {
	case HCI_COMMAND_PKT:
	case HCI_ACLDATA_PKT:
	case HCI_EVENT_PKT:
	case HCI_ISODATA_PKT:
		return true;
	default:
		return false;
	}
}

/* A reliable packet is resent 250 ms after it was sent, unless it has been acknowledged. An
 * acknowledgment has to reach the peer before the peer's resend time, or the peer resends a packet
 * that was received. Core 6.3 Vol 4 Part D 12.1 recommends acknowledging within 2 x Tmax and
 * resending after 3 x Tmax, Tmax being the time the largest packet takes at the baud rate in use.
 * The sample keeps that 2:3 ratio with fixed times in place of ones derived from the baud rate.
 */
#define H5_TX_ACK_TIMEOUT_MS	250U
#define H5_TX_ACK_TIMEOUT	K_MSEC(H5_TX_ACK_TIMEOUT_MS)
#define H5_RX_ACK_TIMEOUT	K_MSEC(H5_TX_ACK_TIMEOUT_MS * 2U / 3U)

/* Core 6.3 Vol 4 Part D 8.1 suggests four link establishment messages per second */
#define H5_LINK_INTERVAL	K_MSEC(MSEC_PER_SEC / 4U)

#define SLIP_DELIMITER	0xc0
#define SLIP_ESC	0xdb
#define SLIP_ESC_DELIM	0xdc
#define SLIP_ESC_ESC	0xdd

#define H5_RX_ESC	1
#define H5_TX_ACK_PEND	2

#define H5_HDR_SEQ(hdr)		((hdr)[0] & 0x07)
#define H5_HDR_ACK(hdr)		(((hdr)[0] >> 3) & 0x07)
#define H5_HDR_CRC(hdr)		(((hdr)[0] >> 6) & 0x01)
#define H5_HDR_RELIABLE(hdr)	(((hdr)[0] >> 7) & 0x01)
#define H5_HDR_PKT_TYPE(hdr)	((hdr)[1] & 0x0f)
#define H5_HDR_LEN(hdr)		((((hdr)[1] >> 4) & 0x0f) + ((hdr)[2] << 4))

#define H5_SET_SEQ(hdr, seq)	((hdr)[0] |= (seq))
#define H5_SET_ACK(hdr, ack)	((hdr)[0] |= (ack) << 3)
#define H5_SET_RELIABLE(hdr)	((hdr)[0] |= 1 << 7)
#define H5_SET_TYPE(hdr, type)	((hdr)[1] |= type)
#define H5_SET_LEN(hdr, len)	(((hdr)[1] |= ((len) & 0x0f) << 4), \
				 ((hdr)[2] |= (len) >> 4))

/* Core 6.3 Vol 4 Part D 4.7: the four header octets, the checksum included, add up to 0xff
 * modulo 256
 */
static bool h5_hdr_checksum_valid(const uint8_t *hdr)
{
	return ((hdr[0] + hdr[1] + hdr[2] + hdr[3]) & 0xffU) == 0xffU;
}

#define H5_TX_WIN		4U

static struct h5 {
	struct net_buf		*rx_buf;
	bool			rx_esc;

	struct k_fifo		tx_queue;
	struct k_fifo		rx_queue;
	struct k_fifo		unack_queue;

	uint8_t			tx_win;
	uint8_t			tx_ack;
	uint8_t			tx_seq;

	uint8_t			rx_ack;

	enum {
		UNINIT,
		INIT,
		ACTIVE,
	}			link_state;

	enum {
		START,
		HEADER,
		PAYLOAD,
		END,
	}			rx_state;
} h5;

static uint8_t unack_queue_len;
/* tx_seq, unack_queue and unack_queue_len */
static struct k_spinlock tx_lock;
/* Held while a frame is written, and while a link restart resets the queues and state */
static K_MUTEX_DEFINE(tx_mutex);

static const uint8_t sync_req[] = { 0x01, 0x7e };
static const uint8_t sync_rsp[] = { 0x02, 0x7d };
/* Third byte may change */
static const uint8_t conf_req[] = { 0x03, 0xfc };
static uint8_t conf_rsp[3] = { 0x04, 0x7b,};

/* H5 signal buffers pool */
#define MAX_SIG_LEN	3
#define SIGNAL_COUNT	2
#define SIG_BUF_SIZE (BT_BUF_RESERVE + MAX_SIG_LEN)
NET_BUF_POOL_DEFINE(h5_pool, SIGNAL_COUNT, SIG_BUF_SIZE, 0, NULL);

static const struct device *const h5_dev =
	DEVICE_DT_GET(DT_CHOSEN(zephyr_bt_c2h_uart));

static K_FIFO_DEFINE(tx_queue);

static struct k_poll_signal tx_queue_change =
	K_POLL_SIGNAL_INITIALIZER(tx_queue_change);

/* Core 6.3 Vol 4 Part D 8.1: an invalid packet in the Uninitialized state is answered with SYNC */
static void h5_invalid_packet(void)
{
	if (h5.link_state == UNINIT) {
		int err;

		/* Without waiting for the next interval */
		err = k_work_reschedule(&link_work, K_NO_WAIT);
		if (err < 0) {
			LOG_ERR("Unable to send SYNC (err %d)", err);
		}
	}
}

static void h5_reset_rx(void)
{
	if (h5.rx_buf) {
		net_buf_unref(h5.rx_buf);
		h5.rx_buf = NULL;
	}

	h5.rx_esc = false;
	h5.rx_state = START;

	/* Discarded packets are acknowledged too (Core 6.3 Vol 4 Part D 6.5, 6.7) */
	if (h5.link_state == ACTIVE) {
		(void)k_work_schedule(&ack_work, H5_RX_ACK_TIMEOUT);
	} else {
		h5_invalid_packet();
	}
}

/* Returns -EAGAIN after an escape octet: the escaped octet follows */
static int h5_unslip_byte(uint8_t *byte)
{
	if (!h5.rx_esc) {
		if (*byte == SLIP_ESC) {
			h5.rx_esc = true;
			return -EAGAIN;
		}

		return 0;
	}

	h5.rx_esc = false;

	switch (*byte) {
	case SLIP_ESC_DELIM:
		*byte = SLIP_DELIMITER;
		break;
	case SLIP_ESC_ESC:
		*byte = SLIP_ESC;
		break;
	default:
		LOG_ERR("Invalid escape byte %x\n", *byte);
		return -EIO;
	}

	return 0;
}

static void process_unack(void)
{
	k_spinlock_key_t key = k_spin_lock(&tx_lock);
	uint8_t next_seq = h5.tx_seq;
	uint8_t number_removed = unack_queue_len;
	bool acked = false;

	if (!unack_queue_len) {
		k_spin_unlock(&tx_lock, key);
		return;
	}

	LOG_DBG("rx_ack %u tx_ack %u tx_seq %u unack_queue_len %u", h5.rx_ack, h5.tx_ack, h5.tx_seq,
		unack_queue_len);

	while (number_removed > 0U) {
		if (next_seq == h5.rx_ack) {
			/* Next sequence number is the same as last received
			 * ack number
			 */
			break;
		}

		number_removed--;
		/* Similar to (n - 1) % 8 with unsigned conversion */
		next_seq = (next_seq - 1) & 0x07;
	}

	if (next_seq != h5.rx_ack) {
		LOG_ERR("Wrong sequence: rx_ack %u tx_seq %u next_seq %u", h5.rx_ack, h5.tx_seq,
			next_seq);
	}

	LOG_DBG("Need to remove %u packet from the queue", number_removed);

	while (number_removed) {
		struct net_buf *buf = k_fifo_get(&h5.unack_queue, K_NO_WAIT);

		if (!buf) {
			LOG_ERR("Unack queue is empty");
			break;
		}

		/* TODO: print or do something with packet */
		LOG_DBG("Remove buf from the unack_queue");

		net_buf_unref(buf);
		unack_queue_len--;
		number_removed--;

		acked = true;
	}

	k_spin_unlock(&tx_lock, key);

	if (acked) {
		k_poll_signal_raise(&tx_queue_change, 0);
	}
}

static void h5_print_header(const uint8_t *hdr, const char *str)
{
	if (H5_HDR_RELIABLE(hdr)) {
		LOG_DBG("%s REL: seq %u ack %u crc %u type %u len %u", str, H5_HDR_SEQ(hdr),
			H5_HDR_ACK(hdr), H5_HDR_CRC(hdr), H5_HDR_PKT_TYPE(hdr), H5_HDR_LEN(hdr));
	} else {
		LOG_DBG("%s UNREL: ack %u crc %u type %u len %u", str, H5_HDR_ACK(hdr),
			H5_HDR_CRC(hdr), H5_HDR_PKT_TYPE(hdr), H5_HDR_LEN(hdr));
	}
}

static void hexdump(const char *str, const uint8_t *packet, size_t length)
{
	int n = 0;

	if (!length) {
		printk("%s zero-length signal packet\n", str);
		return;
	}

	while (length--) {
		if (n % 16 == 0) {
			printk("%s %08X ", str, n);
		}

		printk("%02X ", *packet++);

		n++;
		if (n % 8 == 0) {
			if (n % 16 == 0) {
				printk("\n");
			} else {
				printk(" ");
			}
		}
	}

	if (n % 16) {
		printk("\n");
	}
}

static uint8_t h5_slip_byte(uint8_t byte)
{
	switch (byte) {
	case SLIP_DELIMITER:
		uart_poll_out(h5_dev, SLIP_ESC);
		uart_poll_out(h5_dev, SLIP_ESC_DELIM);
		return 2;
	case SLIP_ESC:
		uart_poll_out(h5_dev, SLIP_ESC);
		uart_poll_out(h5_dev, SLIP_ESC_ESC);
		return 2;
	default:
		uart_poll_out(h5_dev, byte);
		return 1;
	}
}

static void h5_send(const uint8_t *payload, uint8_t type, int len, uint8_t seq)
{
	__maybe_unused int err;
	uint8_t hdr[4];
	int i;

	/* uart_poll_out() may block, and frames come from several threads */
	err = k_mutex_lock(&tx_mutex, K_FOREVER);
	__ASSERT_NO_MSG(err == 0);

	/* Only link control packets outside the Active state (Core 6.3 Vol 4 Part D 8.1, 8.8.1),
	 * decided under the mutex that a link restart changes the state under
	 */
	if (h5.link_state != ACTIVE && type != HCI_3WIRE_LINK_PKT) {
		err = k_mutex_unlock(&tx_mutex);
		__ASSERT_NO_MSG(err == 0);
		return;
	}

	hexdump("<= ", payload, len);

	(void)memset(hdr, 0, sizeof(hdr));

	/* Cancelled before tx_ack is read, so that an acknowledgment scheduled after the read
	 * is still sent, and not by the pure acknowledgment itself: its work item could not be
	 * submitted again while being cancelled.
	 */
	if (type != HCI_3WIRE_ACK_PKT) {
		(void)k_work_cancel_delayable(&ack_work);
	}

	H5_SET_ACK(hdr, h5.tx_ack);

	if (reliable_packet(type)) {
		H5_SET_RELIABLE(hdr);
		H5_SET_SEQ(hdr, seq);
	}

	H5_SET_TYPE(hdr, type);
	H5_SET_LEN(hdr, len);

	/* Calculate CRC */
	hdr[3] = ~((hdr[0] + hdr[1] + hdr[2]) & 0xff);

	h5_print_header(hdr, "TX: <");

	uart_poll_out(h5_dev, SLIP_DELIMITER);

	for (i = 0; i < 4; i++) {
		h5_slip_byte(hdr[i]);
	}

	for (i = 0; i < len; i++) {
		h5_slip_byte(payload[i]);
	}

	uart_poll_out(h5_dev, SLIP_DELIMITER);

	err = k_mutex_unlock(&tx_mutex);
	__ASSERT_NO_MSG(err == 0);
}

/* Delayed work taking care about retransmitting packets */
static void retx_timeout(struct k_work *work)
{
	ARG_UNUSED(work);

	LOG_DBG("unack_queue_len %u", unack_queue_len);

	if (unack_queue_len) {
		k_spinlock_key_t key = k_spin_lock(&tx_lock);
		struct k_fifo tmp_queue;
		struct net_buf *buf;

		k_fifo_init(&tmp_queue);

		/* Queue to temporary queue */
		while ((buf = k_fifo_get(&h5.tx_queue, K_NO_WAIT))) {
			k_fifo_put(&tmp_queue, buf);
		}

		/* Queue unack packets to the beginning of the queue */
		while ((buf = k_fifo_get(&h5.unack_queue, K_NO_WAIT))) {
			/* include also packet type */
			net_buf_push(buf, sizeof(uint8_t));
			k_fifo_put(&h5.tx_queue, buf);
			h5.tx_seq = (h5.tx_seq - 1) & 0x07;
			unack_queue_len--;
		}

		/* Queue saved packets from temp queue */
		while ((buf = k_fifo_get(&tmp_queue, K_NO_WAIT))) {
			k_fifo_put(&h5.tx_queue, buf);
		}

		k_spin_unlock(&tx_lock, key);
	}

	k_poll_signal_raise(&tx_queue_change, 0);
}

static void ack_timeout(struct k_work *work)
{
	ARG_UNUSED(work);

	LOG_DBG("");

	h5_send(NULL, HCI_3WIRE_ACK_PKT, 0, 0U);
}

/* SYNC and CONFIG are repeated until they are answered (Core 6.3 Vol 4 Part D 8.1, 8.2) */
static void link_timeout(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);

	if (h5.link_state == UNINIT) {
		h5_send(sync_req, HCI_3WIRE_LINK_PKT, sizeof(sync_req), 0U);
	} else if (h5.link_state == INIT) {
		/* The Controller sends CONFIG without a Configuration Field (8.8) */
		h5_send(conf_req, HCI_3WIRE_LINK_PKT, sizeof(conf_req), 0U);
	} else {
		return;
	}

	(void)k_work_schedule(dwork, H5_LINK_INTERVAL);
}

static void h5_process_complete_packet(uint8_t *hdr)
{
	struct net_buf *buf;

	LOG_DBG("");

	/* Sequence numbers start in the Active state, and only link establishment messages, which
	 * are unreliable, are valid before it (Core 6.3 Vol 4 Part D 8.3 to 8.7, 8.8.1)
	 */
	if (h5.link_state != ACTIVE) {
		buf = h5.rx_buf;
		h5.rx_buf = NULL;

		if (H5_HDR_PKT_TYPE(hdr) == HCI_3WIRE_LINK_PKT && H5_HDR_RELIABLE(hdr) == 0U) {
			k_fifo_put(&h5.rx_queue, buf);
		} else {
			net_buf_unref(buf);
			h5_invalid_packet();
		}

		return;
	}

	/* rx_ack should be in every packet */
	h5.rx_ack = H5_HDR_ACK(hdr);

	if (H5_HDR_RELIABLE(hdr) != 0U) {
		/* For reliable packet increment next transmit ack number */
		h5.tx_ack = (h5.tx_ack + 1) % 8;
		/* Submit delayed work to ack the packet */
		k_work_reschedule(&ack_work, H5_RX_ACK_TIMEOUT);
	}

	h5_print_header(hdr, "RX: >");

	process_unack();

	buf = h5.rx_buf;
	h5.rx_buf = NULL;

	switch (H5_HDR_PKT_TYPE(hdr)) {
	case HCI_3WIRE_ACK_PKT:
		net_buf_unref(buf);
		break;
	case HCI_3WIRE_LINK_PKT:
		k_fifo_put(&h5.rx_queue, buf);
		break;
	case HCI_COMMAND_PKT:
	case HCI_ACLDATA_PKT:
	case HCI_ISODATA_PKT:
		hexdump("=> ", buf->data, buf->len);
		k_fifo_put(&tx_queue, buf);
		break;
	}
}

static void bt_uart_isr(const struct device *unused, void *user_data)
{
	static int remaining;
	uint8_t byte, type;
	int ret;
	static uint8_t hdr[4];
	size_t buf_tailroom;

	ARG_UNUSED(unused);
	ARG_UNUSED(user_data);

	while (true) {
		uart_irq_update(h5_dev);

		if (uart_irq_rx_ready(h5_dev) <= 0) {
			break;
		}

		ret = uart_fifo_read(h5_dev, &byte, sizeof(byte));
		if (!ret) {
			continue;
		}

		switch (h5.rx_state) {
		case START:
			if (byte == SLIP_DELIMITER) {
				h5.rx_state = HEADER;
				remaining = sizeof(hdr);
			}
			break;
		case HEADER:
			/* In a case we confuse ending slip delimiter
			 * with starting one.
			 */
			if (byte == SLIP_DELIMITER) {
				if (remaining != (int)sizeof(hdr) || h5.rx_esc) {
					LOG_ERR("Truncated packet header");
					h5_reset_rx();
					h5.rx_state = HEADER;
				}

				remaining = sizeof(hdr);
				h5.rx_esc = false;
				continue;
			}

			ret = h5_unslip_byte(&byte);
			if (ret == -EAGAIN) {
				continue;
			}

			if (ret < 0) {
				h5_reset_rx();
				continue;
			}

			memcpy(&hdr[sizeof(hdr) - remaining], &byte, 1);
			remaining--;

			if (remaining) {
				break;
			}

			if (!h5_hdr_checksum_valid(hdr)) {
				LOG_ERR("Invalid header checksum");
				h5_reset_rx();
				continue;
			}

			/* The CONFIG RESPONSE never selects data integrity checks */
			if (H5_HDR_CRC(hdr) != 0U) {
				LOG_ERR("Unexpected data integrity check");
				h5_reset_rx();
				continue;
			}

			remaining = H5_HDR_LEN(hdr);
			type = H5_HDR_PKT_TYPE(hdr);

			switch (type) {
			case HCI_COMMAND_PKT:
			case HCI_ACLDATA_PKT:
			case HCI_ISODATA_PKT:
				h5.rx_buf = bt_buf_get_tx(bt_buf_type_from_h4(type, BT_BUF_OUT),
							  K_NO_WAIT, NULL, 0);
				if (!h5.rx_buf) {
					LOG_WRN("No available data buffers");
					h5_reset_rx();
					continue;
				}

				h5.rx_state = PAYLOAD;
				break;
			case HCI_3WIRE_LINK_PKT:
			case HCI_3WIRE_ACK_PKT:
				h5.rx_buf = net_buf_alloc(&h5_pool, K_NO_WAIT);
				if (!h5.rx_buf) {
					LOG_WRN("No available signal buffers");
					h5_reset_rx();
					continue;
				}

				h5.rx_state = PAYLOAD;
				break;
			default:
				LOG_ERR("Wrong packet type %u", type);
				h5_reset_rx();
				break;
			}
			if (h5.rx_state == PAYLOAD && remaining == 0) {
				h5.rx_state = END;
			}
			break;
		case PAYLOAD:
			if (byte == SLIP_DELIMITER) {
				LOG_WRN("Unexpected ending delimiter");
				h5_reset_rx();
				continue;
			}

			ret = h5_unslip_byte(&byte);
			if (ret == -EAGAIN) {
				continue;
			}

			if (ret < 0) {
				h5_reset_rx();
				continue;
			}

			buf_tailroom = net_buf_tailroom(h5.rx_buf);
			if (buf_tailroom < sizeof(byte)) {
				LOG_ERR("Not enough space in buffer %zu/%zu", sizeof(byte),
					buf_tailroom);
				h5_reset_rx();
				break;
			}

			net_buf_add_mem(h5.rx_buf, &byte, sizeof(byte));
			remaining--;
			if (!remaining) {
				h5.rx_state = END;
			}
			break;
		case END:
			if (byte != SLIP_DELIMITER) {
				LOG_ERR("Missing ending SLIP_DELIMITER");
				h5_reset_rx();
				break;
			}

			LOG_DBG("Received full packet: type %u", H5_HDR_PKT_TYPE(hdr));

			/* Check when full packet is received, it can be done
			 * when parsing packet header but we need to receive
			 * full packet anyway to clear UART.
			 */
			if (H5_HDR_RELIABLE(hdr) &&
			    H5_HDR_SEQ(hdr) != h5.tx_ack) {
				LOG_ERR("Seq expected %u got %u. Drop packet", h5.tx_ack,
					H5_HDR_SEQ(hdr));
				h5_reset_rx();
				break;
			}

			h5_process_complete_packet(hdr);
			h5.rx_state = START;
			break;
		}
	}
}

static int h5_queue(struct net_buf *buf)
{
	LOG_DBG("buf %p type %u len %u", buf, buf->data[0], buf->len);

	k_fifo_put(&h5.tx_queue, buf);

	return 0;
}

static uint8_t h5_get_type(struct net_buf *buf)
{
	return net_buf_pull_u8(buf);
}

static void process_events(struct k_poll_event *ev, int count)
{
	k_spinlock_key_t key;
	struct net_buf *buf;
	uint8_t type;
	uint8_t seq;
	int err;

	LOG_DBG("count %d", count);

	for (; count; ev++, count--) {
		LOG_DBG("ev->state %u", ev->state);

		switch (ev->state) {
		case K_POLL_STATE_SIGNALED:
			break;
		case K_POLL_STATE_SEM_AVAILABLE:
			/* After this fn is exec'd, `bt_conn_prepare_events()`
			 * will be called once again, and this time buffers will
			 * be available, so the FIFO will be added to the poll
			 * list instead of the ctlr buffers semaphore.
			 */
			break;
		case K_POLL_STATE_FIFO_DATA_AVAILABLE:
			if (ev->tag == 0) {
				/* Wait until a buffer is available */
				buf = k_fifo_get(&tx_queue, K_NO_WAIT);
				/* Emptied by a link restart since k_poll() returned */
				if (buf == NULL) {
					break;
				}

				/* Not passed to the Controller outside the Active state (8.8.1) */
				if (h5.link_state != ACTIVE) {
					net_buf_unref(buf);
					break;
				}

				/* Pass buffer to the stack */
				err = bt_send(buf);
				if (err) {
					LOG_ERR("Unable to send (err %d)", err);
					net_buf_unref(buf);
				}
			} else if (ev->tag == 2) {
				buf = k_fifo_get(&h5.tx_queue, K_NO_WAIT);
				/* Emptied by a link restart while bt_send() above blocked */
				if (buf == NULL) {
					break;
				}

				/* Or queued after it: not sent, and takes no sequence number */
				if (h5.link_state != ACTIVE) {
					net_buf_unref(buf);
					break;
				}

				type = h5_get_type(buf);

				/* Queued before it is sent, as uart_poll_out() may block, with a
				 * reference of its own in case it is acknowledged meanwhile
				 */
				key = k_spin_lock(&tx_lock);
				seq = h5.tx_seq;
				if (reliable_packet(type)) {
					h5.tx_seq = (seq + 1) % 8;
					k_fifo_put(&h5.unack_queue, net_buf_ref(buf));
					unack_queue_len++;
				}

				k_spin_unlock(&tx_lock, key);

				h5_send(buf->data, type, buf->len, seq);
				net_buf_unref(buf);

				if (reliable_packet(type)) {
					(void)k_work_reschedule(&retx_work, H5_TX_ACK_TIMEOUT);
				}
			}
			break;
		case K_POLL_STATE_NOT_READY:
			break;
		default:
			LOG_WRN("Unexpected k_poll event state %u", ev->state);
			break;
		}
	}
}

static void tx_thread(void *p1, void *p2, void *p3)
{
	static struct k_poll_event events[] = {
		K_POLL_EVENT_STATIC_INITIALIZER(K_POLL_TYPE_FIFO_DATA_AVAILABLE,
						K_POLL_MODE_NOTIFY_ONLY,
						&tx_queue, 0),
		K_POLL_EVENT_STATIC_INITIALIZER(K_POLL_TYPE_SIGNAL,
						K_POLL_MODE_NOTIFY_ONLY,
						&tx_queue_change, 1),
		K_POLL_EVENT_STATIC_INITIALIZER(K_POLL_TYPE_FIFO_DATA_AVAILABLE,
						K_POLL_MODE_NOTIFY_ONLY,
						&h5.tx_queue, 2),
	};

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	LOG_DBG("");

	while (true) {
		int err, ev_count = 2;

		events[0].state = K_POLL_STATE_NOT_READY;
		events[1].state = K_POLL_STATE_NOT_READY;
		tx_queue_change.signaled = 0U;

		if (h5.link_state == ACTIVE && unack_queue_len < h5.tx_win) {
			events[2].state = K_POLL_STATE_NOT_READY;
			ev_count++;
		}

		err = k_poll(events, ev_count, K_FOREVER);
		process_events(events, ev_count);

		/* Make sure we don't hog the CPU if there's all the time
		 * some ready events.
		 */
		k_yield();
	}
}

static void rx_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	LOG_DBG("");

	while (true) {
		struct net_buf *buf;
		int err;

		buf = k_fifo_get(&h5.rx_queue, K_FOREVER);

		hexdump("=> ", buf->data, buf->len);

		if (buf->len < sizeof(sync_req)) {
			LOG_ERR("Link control packet too short (len %u)", buf->len);
			h5_invalid_packet();
		} else if (util_eq(buf->data, buf->len, sync_req, sizeof(sync_req))) {
			if (h5.link_state == ACTIVE) {
				/* The Host has reset: link establishment starts over (8.3) */
				k_spinlock_key_t key;

				/* No frame is sent while the queues and the link state change */
				err = k_mutex_lock(&tx_mutex, K_FOREVER);
				__ASSERT_NO_MSG(err == 0);

				/* First, so that the interrupt handler queues nothing for the
				 * Controller once the queues have been emptied
				 */
				h5.link_state = UNINIT;

				net_buf_fifo_purge(&tx_queue);

				key = k_spin_lock(&tx_lock);

				net_buf_fifo_purge(&h5.unack_queue);

				unack_queue_len = 0;

				net_buf_fifo_purge(&h5.tx_queue);

				h5.tx_seq = 0;
				k_spin_unlock(&tx_lock, key);

				h5.rx_ack = 0;
				h5.tx_ack = 0;

				err = k_mutex_unlock(&tx_mutex);
				__ASSERT_NO_MSG(err == 0);

				/* Ends tx_thread() polling for packets to send */
				k_poll_signal_raise(&tx_queue_change, 0);
			}

			h5_send(sync_rsp, HCI_3WIRE_LINK_PKT, sizeof(sync_rsp), 0U);

			/* The sample waits for the Host's SYNC before it sends its own (8.1) */
			if (h5.link_state == UNINIT) {
				err = k_work_schedule(&link_work, K_NO_WAIT);
				if (err < 0) {
					LOG_ERR("Unable to start link establishment (err %d)", err);
				}
			}
		} else if (util_eq(buf->data, buf->len, sync_rsp, sizeof(sync_rsp))) {
			/* Ignored once past the Uninitialized state (8.2, 8.3) */
			if (h5.link_state == UNINIT) {
				h5.link_state = INIT;
				err = k_work_reschedule(&link_work, K_NO_WAIT);
				if (err < 0) {
					LOG_ERR("Unable to send CONFIG (err %d)", err);
				}
			}
		} else if (h5.link_state == UNINIT &&
			   memcmp(buf->data, conf_req, sizeof(conf_req)) == 0) {
			/* Not valid in the Uninitialized state (8.1) */
			h5_invalid_packet();
		} else if (!memcmp(buf->data, conf_req, 2)) {
			if (buf->len > 2) {
				uint8_t tx_win = buf->data[2] & 0x07;

				/* Configuration Field present. The Sliding Window Size is one
				 * to seven (Core 6.3 Vol 4 Part D 8.8.2): a 0 would stop every
				 * reliable packet to the Host, so it is taken as the smallest
				 * valid size.
				 */
				h5.tx_win = MIN(H5_TX_WIN, MAX(tx_win, 1U));
			}

			conf_rsp[2] = h5.tx_win;

			/* The Controller's CONFIG RESPONSE carries the Configuration Field (8.8) */
			h5_send(conf_rsp, HCI_3WIRE_LINK_PKT, sizeof(conf_rsp), 0U);
		} else if (!memcmp(buf->data, conf_rsp, 2)) {
			/* Discarded outside the Initialized state (8.1, 8.3) */
			if (h5.link_state == INIT) {
				LOG_DBG("Finished H5 configuration, tx_win %u", h5.tx_win);

				h5.link_state = ACTIVE;
				/* tx_thread() only polls for packets to send in the Active state */
				k_poll_signal_raise(&tx_queue_change, 0);
			} else {
				h5_invalid_packet();
			}
		} else {
			LOG_ERR("Not handled yet %x %x", buf->data[0], buf->data[1]);
			h5_invalid_packet();
		}

		net_buf_unref(buf);

		/* Make sure we don't hog the CPU if the rx_queue never
		 * gets empty.
		 */
		k_yield();
	}
}

static int hci_uart_init(void)
{
	LOG_DBG("");

	if (!device_is_ready(h5_dev)) {
		LOG_ERR("HCI UART %s is not ready", h5_dev->name);
		return -EINVAL;
	}

	uart_irq_rx_disable(h5_dev);
	uart_irq_tx_disable(h5_dev);

	uart_irq_callback_set(h5_dev, bt_uart_isr);

	uart_irq_rx_enable(h5_dev);

	return 0;
}

int main(void)
{
	/* incoming events and data from the controller */
	static K_FIFO_DEFINE(rx_queue);
	int err;

	LOG_DBG("Start");
	__ASSERT(h5_dev, "UART device is NULL");

	/* Enable the raw interface, this will in turn open the HCI driver */
	bt_enable_raw(&rx_queue);

	/* TX thread */
	k_fifo_init(&h5.tx_queue);
	k_thread_create(&tx_thread_data, tx_stack,
			K_KERNEL_STACK_SIZEOF(tx_stack),
			tx_thread, NULL, NULL, NULL,
			K_PRIO_COOP(CONFIG_BT_HCI_TX_PRIO),
			0, K_NO_WAIT);
	k_thread_name_set(&tx_thread_data, "tx_thread");

	k_fifo_init(&h5.rx_queue);
	k_thread_create(&rx_thread_data, rx_stack,
			K_KERNEL_STACK_SIZEOF(rx_stack),
			rx_thread, NULL, NULL, NULL,
			K_PRIO_COOP(CONFIG_BT_RX_PRIO),
			0, K_NO_WAIT);
	k_thread_name_set(&rx_thread_data, "rx_thread");

	/* Unack queue */
	k_fifo_init(&h5.unack_queue);

	/* Init delayed work */
	k_work_init_delayable(&ack_work, ack_timeout);
	k_work_init_delayable(&retx_work, retx_timeout);
	k_work_init_delayable(&link_work, link_timeout);

	h5.tx_win = H5_TX_WIN;

	/* The interrupt handler uses the queues and work items set up above */
	err = hci_uart_init();
	if (err != 0) {
		return err;
	}

	while (1) {
		struct net_buf *buf;

		buf = k_fifo_get(&rx_queue, K_FOREVER);
		err = h5_queue(buf);
		if (err) {
			LOG_ERR("Failed to send");
		}
	}

	return 0;
}

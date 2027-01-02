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
#include <zephyr/internal/h5.h>
#include <zephyr/arch/cpu.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

#include <zephyr/device.h>
#include <zephyr/init.h>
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

/* FIXME: Correct timeout */
#define H5_RX_ACK_TIMEOUT	K_MSEC(250)
#define H5_TX_ACK_TIMEOUT	K_MSEC(250)

#define H5_HDR_SEQ(hdr)		((hdr)[0] & 0x07)
#define H5_HDR_ACK(hdr)		(((hdr)[0] >> 3) & 0x07)
#define H5_HDR_CRC(hdr)		(((hdr)[0] >> 6) & 0x01)
#define H5_HDR_RELIABLE(hdr)	(((hdr)[0] >> 7) & 0x01)
#define H5_HDR_PKT_TYPE(hdr)	((hdr)[1] & 0x0f)
#define H5_HDR_LEN(hdr)		((((hdr)[1] >> 4) & 0x0f) + ((hdr)[2] << 4))

#define H5_TX_WIN		4

static struct h5 {
	struct net_buf		*rx_buf;
	struct h5_decoder	decoder;
	uint8_t			rx_wire[MAX(BT_BUF_RX_SIZE, BT_BUF_CMD_TX_SIZE) +
				H5_HEADER_SIZE + H5_CRC_SIZE];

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

} h5;

static uint8_t unack_queue_len;

static const uint8_t sync_rsp[] = { 0x02, 0x7d };
/* Third byte may change */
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

static void process_unack(void)
{
	uint8_t next_seq = h5.tx_seq;
	int number_removed;
	bool acked = false;

	if (!unack_queue_len) {
		return;
	}

	LOG_DBG("rx_ack %u tx_ack %u tx_seq %u unack_queue_len %u", h5.rx_ack, h5.tx_ack, h5.tx_seq,
		unack_queue_len);

	number_removed = h5_acked_count(next_seq, unack_queue_len, h5.rx_ack);
	if (number_removed < 0) {
		LOG_ERR("Wrong sequence: rx_ack %u tx_seq %u next_seq %u", h5.rx_ack, h5.tx_seq,
			next_seq);
		return;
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

static int h5_uart_write(void *context, uint8_t byte)
{
	uart_poll_out(context, byte);
	return 0;
}

static void h5_send(const uint8_t *payload, uint8_t type, int len)
{
	struct h5_packet packet = {
		.payload = payload,
		.length = (size_t)len,
		.type = type,
		.acknowledgment = h5.tx_ack,
		.reliable = reliable_packet(type),
	};

	hexdump("<= ", payload, len);

	/* Set ACK for outgoing packet and stop delayed work */
	/* If cancel fails we may ack the same seq number twice, this is OK. */
	(void)k_work_cancel_delayable(&ack_work);

	if (packet.reliable) {
		packet.sequence = h5.tx_seq;
		h5.tx_seq = (h5.tx_seq + 1) % 8;
	}
	(void)h5_write_packet(&packet, h5_uart_write, (void *)h5_dev);
}

/* Delayed work taking care about retransmitting packets */
static void retx_timeout(struct k_work *work)
{
	ARG_UNUSED(work);

	LOG_DBG("unack_queue_len %u", unack_queue_len);

	if (unack_queue_len) {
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
	}

	k_poll_signal_raise(&tx_queue_change, 0);
}

static void ack_timeout(struct k_work *work)
{
	ARG_UNUSED(work);

	LOG_DBG("");

	h5_send(NULL, HCI_3WIRE_ACK_PKT, 0);
}

static void h5_process_complete_packet(uint8_t *hdr)
{
	struct net_buf *buf;

	LOG_DBG("");

	/* rx_ack should be in every packet */
	h5.rx_ack = H5_HDR_ACK(hdr);

	if (H5_HDR_RELIABLE(hdr)) {
		/* For reliable packet increment next transmit ack number */
		h5.tx_ack = (h5.tx_ack + 1) % 8;
		/* Submit delayed work to ack the packet */
		k_work_reschedule(&ack_work, H5_RX_ACK_TIMEOUT);
	}

	h5_print_header(hdr, "RX: >");

	process_unack();

	buf = net_buf_take(&h5.rx_buf);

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

static int h5_receive_packet(void *context, const struct h5_packet *packet)
{
	struct net_buf *buf;
	uint8_t hdr[H5_HEADER_SIZE] = {
		(uint8_t)((packet->reliable ? 0x80U : 0U) |
			  (packet->crc ? 0x40U : 0U) |
			  (packet->acknowledgment << 3U) | packet->sequence),
		(uint8_t)(((packet->length & 0x0fU) << 4U) | packet->type),
		(uint8_t)(packet->length >> 4U),
		0U,
	};

	ARG_UNUSED(context);
	if (packet->reliable && packet->sequence != h5.tx_ack) {
		if (h5_sequence_is_duplicate(h5.tx_ack, packet->sequence)) {
			k_work_reschedule(&ack_work, K_NO_WAIT);
		}
		return -EBADMSG;
	}
	switch (packet->type) {
	case HCI_COMMAND_PKT:
	case HCI_ACLDATA_PKT:
	case HCI_ISODATA_PKT:
		buf = bt_buf_get_tx(bt_buf_type_from_h4(packet->type, BT_BUF_OUT),
				    K_NO_WAIT, NULL, 0);
		break;
	case HCI_3WIRE_LINK_PKT:
	case HCI_3WIRE_ACK_PKT:
		buf = net_buf_alloc(&h5_pool, K_NO_WAIT);
		break;
	default:
		return -EBADMSG;
	}
	if (buf == NULL) {
		return -ENOMEM;
	}
	if (net_buf_tailroom(buf) < packet->length) {
		net_buf_unref(buf);
		return -EMSGSIZE;
	}
	net_buf_add_mem(buf, packet->payload, packet->length);
	h5.rx_buf = buf;
	h5_process_complete_packet(hdr);
	return 0;
}

static void bt_uart_isr(const struct device *unused, void *user_data)
{
	uint8_t byte;

	ARG_UNUSED(unused);
	ARG_UNUSED(user_data);
	while (true) {
		uart_irq_update(h5_dev);
		if (uart_irq_rx_ready(h5_dev) <= 0) {
			break;
		}
		if (uart_fifo_read(h5_dev, &byte, sizeof(byte)) <= 0) {
			continue;
		}
		(void)h5_decoder_feed(&h5.decoder, &byte, 1U, h5_receive_packet, NULL);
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
	struct net_buf *buf;
	uint8_t type;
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
				__ASSERT_NO_MSG(buf);

				/* Pass buffer to the stack */
				err = bt_send(buf);
				if (err) {
					LOG_ERR("Unable to send (err %d)", err);
					net_buf_unref(buf);
				}
			} else if (ev->tag == 2) {
				buf = k_fifo_get(&h5.tx_queue, K_FOREVER);
				__ASSERT_NO_MSG(buf);

				type = h5_get_type(buf);
				h5_send(buf->data, type, buf->len);

				/* buf is dequeued from tx_queue and queued to unack
				 * queue.
				 */
				k_fifo_put(&h5.unack_queue, buf);
				unack_queue_len++;

				k_work_reschedule(&retx_work, H5_TX_ACK_TIMEOUT);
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
		enum h5_link_signal signal;

		buf = k_fifo_get(&h5.rx_queue, K_FOREVER);
		signal = h5_identify_link(buf->data, buf->len);

		hexdump("=> ", buf->data, buf->len);

		if (signal == H5_LINK_SYNC_REQUEST) {
			if (h5.link_state == ACTIVE) {
				net_buf_fifo_purge(&h5.unack_queue);

				unack_queue_len = 0;

				net_buf_fifo_purge(&h5.tx_queue);

				h5_decoder_init(&h5.decoder, h5.rx_wire, sizeof(h5.rx_wire));

				h5.rx_ack = 0;
				h5.link_state = INIT;
				h5.tx_ack = 0;
				h5.tx_seq = 0;
			}

			h5_send(sync_rsp, HCI_3WIRE_LINK_PKT, sizeof(sync_rsp));
		} else if (signal == H5_LINK_CONFIG_REQUEST) {
			if (buf->len > 2) {
				uint8_t tx_win = buf->data[2] & 0x07;

				/* Configuration field present */
				h5.tx_win = MIN(h5.tx_win, tx_win);
			}

			conf_rsp[2] = h5.tx_win;

			/*
			 * The Host sends Config Response messages with a
			 * Configuration Field.
			 */
			h5_send(conf_rsp, HCI_3WIRE_LINK_PKT, sizeof(conf_rsp));

			LOG_DBG("Finished H5 configuration, tx_win %u", h5.tx_win);

			h5.link_state = ACTIVE;
		} else {
			LOG_ERR("Not handled yet %x %x", buf->data[0], buf->data[1]);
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

SYS_INIT(hci_uart_init, APPLICATION, CONFIG_KERNEL_INIT_PRIORITY_DEVICE);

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

	h5.tx_win = H5_TX_WIN;
	h5_decoder_init(&h5.decoder, h5.rx_wire, sizeof(h5.rx_wire));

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

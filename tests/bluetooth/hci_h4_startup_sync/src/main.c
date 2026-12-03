/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/bluetooth/byteorder.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/hci_pkt.h>
#include <zephyr/bluetooth/hci_types.h>
#include <zephyr/drivers/bluetooth.h>
#include <zephyr/drivers/serial/uart_emul.h>
#include <zephyr/kernel.h>
#include <zephyr/net_buf.h>
#include <zephyr/ztest.h>

#define HCI_NODE  DT_CHOSEN(zephyr_bt_hci)
#define WAIT_TIME K_MSEC(100)

BUILD_ASSERT(IS_ENABLED(CONFIG_BT_H4_STARTUP_SYNC));

static const struct device *const hci = DEVICE_DT_GET(HCI_NODE);
static const struct device *const uart = DEVICE_DT_GET(DT_PARENT(HCI_NODE));

static K_FIFO_DEFINE(received);
static K_SEM_DEFINE(tx_ready, 0, 1);

static int recv(const struct device *dev, struct net_buf *buf)
{
	k_fifo_put(&received, buf);
	return 0;
}

static void tx_data_ready(const struct device *dev, size_t size, void *user_data)
{
	if (size >= BT_HCI_PKT_CMD_HDR_SIZE) {
		k_sem_give(&tx_ready);
	}
}

static void send_command(uint16_t opcode)
{
	const uint8_t command[] = {BT_HCI_H4_CMD, BT_BYTES_LIST_LE16(opcode), 0U};
	uint8_t sent[sizeof(command)];
	struct net_buf *buf = bt_hci_cmd_alloc(K_NO_WAIT);

	zassert_not_null(buf);
	zassert_ok(bt_hci_pkt_push_cmd_hdr(&buf->b, opcode));
	zassert_ok(bt_hci_send(hci, buf));

	zassert_ok(k_sem_take(&tx_ready, WAIT_TIME), "Command did not reach the UART");
	zassert_equal(uart_emul_get_tx_data(uart, sent, sizeof(sent)), sizeof(sent));
	zassert_mem_equal(sent, command, sizeof(command));
}

static void expect_event(const uint8_t *event, size_t len)
{
	struct net_buf *buf = k_fifo_get(&received, WAIT_TIME);

	zassert_not_null(buf, "No HCI event received");
	zexpect_equal(buf->len, len);
	zexpect_mem_equal(buf->data, event, MIN(buf->len, len));
	net_buf_unref(buf);
}

/* Check that the driver finds the Reset reply after the tail of an old packet. */
ZTEST(h4_startup_sync, test_reset_complete_after_partial_packet)
{
	/* The old packet's payload tail looks like an ACL header with length 0xffff. */
	const uint8_t stream[] = {
		BT_HCI_H4_ACL, 0x01, 0x20, 0xff, 0xff,
		BT_HCI_H4_EVT, BT_HCI_EVT_CMD_COMPLETE,
		sizeof(struct bt_hci_evt_cmd_complete) + sizeof(struct bt_hci_evt_cc_status),
		1U, BT_BYTES_LIST_LE16(BT_HCI_OP_RESET), BT_HCI_ERR_SUCCESS,
	};
	const size_t event_offset = 1U + sizeof(struct bt_hci_acl_hdr);

	send_command(BT_HCI_OP_RESET);
	zassert_equal(uart_emul_put_rx_data(uart, stream, sizeof(stream)), sizeof(stream));
	expect_event(stream + event_offset, sizeof(stream) - event_offset);
}

/* Check that the driver delivers the reply when LE Rand is the first command. */
ZTEST(h4_startup_sync, test_non_reset_first_command_complete)
{
	const uint8_t event[] = {
		BT_HCI_H4_EVT, BT_HCI_EVT_CMD_COMPLETE,
		sizeof(struct bt_hci_evt_cmd_complete) + sizeof(struct bt_hci_rp_le_rand),
		1U, BT_BYTES_LIST_LE16(BT_HCI_OP_LE_RAND), BT_HCI_ERR_SUCCESS,
		0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,
	};

	send_command(BT_HCI_OP_LE_RAND);
	zassert_equal(uart_emul_put_rx_data(uart, event, sizeof(event)), sizeof(event));
	expect_event(event, sizeof(event));
}

static void open_transport(void *fixture)
{
	uart_emul_callback_tx_data_ready_set(uart, tx_data_ready, NULL);
	zassert_ok(bt_hci_open(hci, recv));
}

static void close_transport(void *fixture)
{
	zassert_ok(bt_hci_close(hci));
	uart_emul_callback_tx_data_ready_set(uart, NULL, NULL);
	k_sem_reset(&tx_ready);
	net_buf_fifo_purge(&received);
	(void)uart_emul_flush_rx_data(uart);
	(void)uart_emul_flush_tx_data(uart);
}

ZTEST_SUITE(h4_startup_sync, NULL, NULL, open_transport, close_transport, NULL);

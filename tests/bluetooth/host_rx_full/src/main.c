/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Silicon Laboratories Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

/* The Bluetooth workqueue waits for the response to an HCI command, while packets that
 * wait for that workqueue have all receive buffers. The driver has one receive thread,
 * which waits for a buffer for each packet.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/bluetooth/addr.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/buf.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/hci_types.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/bluetooth.h>
#include <zephyr/kernel.h>
#include <zephyr/net_buf.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include "common/hci_common_internal.h"
#include "host/hci_core.h"

#define DT_DRV_COMPAT zephyr_bt_hci_test

#define L2CAP_CID_ATT    0x0004U
#define ATT_OP_WRITE_REQ 0x12U
#define ATT_OP_WRITE_RSP 0x13U
#define ATT_OP_WRITE_CMD 0x52U

/* More packets than the Host has receive buffers */
#define PACKET_COUNT (2U * BT_BUF_RX_COUNT)

struct packet {
	uint8_t type;
	uint8_t len;
	uint8_t data[80];
};

/* What the Controller has sent, in order, until the driver has a buffer for it */
K_MSGQ_DEFINE(ctlr_queue, sizeof(struct packet), 200, 4);

/* Responses to commands do not go through the receive thread, and the time they take */
static atomic_t direct_responses;
static atomic_t response_ms;

/* The driver does not wait for a buffer for LE events, and drops what it has none for */
static atomic_t discard_reports;

/* Write Responses that the Controller got for each connection */
static atomic_t write_rsps[CONFIG_BT_MAX_CONN];

/* ACL packets that the Host has reported as completed for each connection */
static atomic_t completed[CONFIG_BT_MAX_CONN];

/* The last HCI Disconnect command: the reason, 0 if there was none, and the handle */
static atomic_t disconnect_reason;
static atomic_t disconnect_handle;

static void ctlr_send(uint8_t type, const void *data, size_t len)
{
	struct packet pkt = {.type = type, .len = (uint8_t)len};

	__ASSERT_NO_MSG(len <= sizeof(pkt.data));
	(void)memcpy(pkt.data, data, len);
	__ASSERT_NO_MSG(k_msgq_num_free_get(&ctlr_queue) > 0U);
	(void)k_msgq_put(&ctlr_queue, &pkt, K_NO_WAIT);
}

static void ctlr_send_evt(uint8_t evt, const void *params, size_t len)
{
	uint8_t data[sizeof(((struct packet *)NULL)->data)] = {evt, (uint8_t)len};

	(void)memcpy(&data[BT_HCI_EVT_HDR_SIZE], params, len);
	ctlr_send(BT_HCI_H4_EVT, data, BT_HCI_EVT_HDR_SIZE + len);
}

static struct net_buf *rx_buf_get(const struct packet *pkt, k_timeout_t timeout)
{
	struct net_buf *buf;

	if (pkt->type == BT_HCI_H4_ACL) {
		buf = bt_buf_get_rx(BT_BUF_ACL_IN, timeout);
	} else if (pkt->data[0] == BT_HCI_EVT_LE_META_EVENT && atomic_get(&discard_reports) != 0) {
		buf = bt_buf_get_evt(pkt->data[0], true, K_NO_WAIT);
	} else {
		buf = bt_buf_get_evt(pkt->data[0], false, timeout);
	}

	if (buf != NULL) {
		(void)net_buf_add_mem(buf, pkt->data, pkt->len);
	}

	return buf;
}

/* Collects packets before it delivers them, up to all buffers, like the ISR and the thread
 * of h4.c
 */
static void rx_thread(void *p1, void *p2, void *p3)
{
	const struct device *dev = p1;
	static struct packet pkt;

	ARGS_UNUSED(p2, p3);

	while (true) {
		struct net_buf *bufs[PACKET_COUNT];
		size_t count = 0U;

		(void)k_msgq_get(&ctlr_queue, &pkt, K_FOREVER);
		bufs[0] = rx_buf_get(&pkt, K_FOREVER);
		if (bufs[0] != NULL) {
			count++;
		}

		while (count < ARRAY_SIZE(bufs) && k_msgq_peek(&ctlr_queue, &pkt) == 0) {
			bufs[count] = rx_buf_get(&pkt, K_NO_WAIT);
			if (bufs[count] == NULL) {
				break;
			}

			(void)k_msgq_get(&ctlr_queue, &pkt, K_NO_WAIT);
			count++;
		}

		for (size_t i = 0U; i < count; i++) {
			bt_hci_recv(dev, bufs[i]);
		}
	}
}

static void cmd_handle(const struct device *dev, struct net_buf *cmd)
{
	struct bt_hci_cmd_hdr *hdr = net_buf_pull_mem(cmd, sizeof(*hdr));
	struct {
		struct bt_hci_evt_cmd_complete cc;
		uint8_t rp[sizeof(struct bt_hci_rp_read_supported_commands)];
	} __packed evt = {.cc.ncmd = 1U, .cc.opcode = hdr->opcode};

	switch (sys_le16_to_cpu(hdr->opcode)) {
	case BT_HCI_OP_READ_LOCAL_FEATURES:
		/* LE supported, BR/EDR not supported */
		evt.rp[offsetof(struct bt_hci_rp_read_local_features, features) + 4U] =
			BIT(5) | BIT(6);
		break;
	case BT_HCI_OP_READ_BD_ADDR:
		(void)memset(&evt.rp[1], 0xa1, BT_ADDR_SIZE);
		break;
	case BT_HCI_OP_LE_READ_BUFFER_SIZE:
		/* 3 packets of 27 octets */
		evt.rp[1] = 27U;
		evt.rp[3] = 3U;
		break;
	case BT_HCI_OP_HOST_NUM_COMPLETED_PACKETS: {
		const struct bt_hci_cp_host_num_completed_packets *cp = (const void *)cmd->data;

		(void)atomic_add(&completed[sys_le16_to_cpu(cp->h[0].handle)],
				 sys_le16_to_cpu(cp->h[0].count));
		/* There is no response to this command */
		return;
	}
	case BT_HCI_OP_DISCONNECT: {
		const struct bt_hci_cp_disconnect *cp = (const void *)cmd->data;
		const struct bt_hci_evt_cmd_status status = {.ncmd = 1U, .opcode = hdr->opcode};
		const struct bt_hci_evt_disconn_complete disconn = {
			.handle = cp->handle,
			.reason = BT_HCI_ERR_LOCALHOST_TERM_CONN,
		};

		(void)atomic_set(&disconnect_handle, sys_le16_to_cpu(cp->handle));
		(void)atomic_set(&disconnect_reason, cp->reason);
		ctlr_send_evt(BT_HCI_EVT_CMD_STATUS, &status, sizeof(status));
		ctlr_send_evt(BT_HCI_EVT_DISCONN_COMPLETE, &disconn, sizeof(disconn));
		return;
	}
	default:
		break;
	}

	if (atomic_get(&direct_responses) != 0) {
		struct net_buf *buf;

		k_sleep(K_MSEC(atomic_get(&response_ms)));
		buf = bt_buf_get_evt(BT_HCI_EVT_CMD_COMPLETE, false, K_FOREVER);
		(void)net_buf_add_u8(buf, BT_HCI_EVT_CMD_COMPLETE);
		(void)net_buf_add_u8(buf, sizeof(evt));
		(void)net_buf_add_mem(buf, &evt, sizeof(evt));
		bt_hci_recv(dev, buf);
	} else {
		ctlr_send_evt(BT_HCI_EVT_CMD_COMPLETE, &evt, sizeof(evt));
	}
}

static void acl_handle(struct net_buf *buf)
{
	struct bt_hci_acl_hdr *hdr = net_buf_pull_mem(buf, sizeof(*hdr));
	const uint16_t handle = bt_acl_handle(sys_le16_to_cpu(hdr->handle));
	struct {
		struct bt_hci_evt_num_completed_packets evt;
		struct bt_hci_handle_count h;
	} __packed ncp = {
		.evt.num_handles = 1U,
		.h.handle = sys_cpu_to_le16(handle),
		.h.count = sys_cpu_to_le16(1U),
	};

	/* After the L2CAP header */
	if (buf->data[4] == ATT_OP_WRITE_RSP) {
		(void)atomic_inc(&write_rsps[handle]);
	}

	ctlr_send_evt(BT_HCI_EVT_NUM_COMPLETED_PACKETS, &ncp, sizeof(ncp));
}

static int driver_open(const struct device *dev)
{
	static K_THREAD_STACK_DEFINE(stack, 2048);
	static struct k_thread thread;

	(void)k_thread_create(&thread, stack, K_THREAD_STACK_SIZEOF(stack), rx_thread, (void *)dev,
			      NULL, NULL, K_PRIO_COOP(CONFIG_BT_DRIVER_RX_HIGH_PRIO), 0, K_NO_WAIT);

	return 0;
}

static int driver_send(const struct device *dev, struct net_buf *buf)
{
	if (net_buf_pull_u8(buf) == BT_HCI_H4_CMD) {
		cmd_handle(dev, buf);
	} else {
		acl_handle(buf);
	}

	net_buf_unref(buf);

	return 0;
}

static DEVICE_API(bt_hci, driver_api) = {
	.open = driver_open,
	.send = driver_send,
};

static struct bt_hci_driver_data driver_data;
static const struct bt_hci_driver_config driver_config = BT_DT_HCI_DRIVER_CONFIG_INST_GET(0);

DEVICE_DT_INST_DEFINE(0, NULL, NULL, &driver_data, &driver_config, POST_KERNEL,
		      CONFIG_KERNEL_INIT_PRIORITY_DEVICE, &driver_api);

/* The next write callback takes 1 second, in which all packets arrive, or does the same
 * and then sends a command
 */
enum {
	CALLBACK_SLEEP = 1,
	CALLBACK_COMMAND,
};

static atomic_t callback_action;
static atomic_t writes;
static int cmd_err;
static int64_t cmd_ms;
static K_SEM_DEFINE(cmd_done_sem, 0, 1);

static void send_command(struct k_work *work)
{
	int64_t start = k_uptime_get();

	ARG_UNUSED(work);

	cmd_err = bt_hci_cmd_send_sync(BT_HCI_OP_LE_RAND, NULL, NULL);
	cmd_ms = k_uptime_delta(&start);
	k_sem_give(&cmd_done_sem);
}

/* Keeps the TX processor of the Host from sending the command */
static void busy_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	k_busy_wait(300U * USEC_PER_MSEC);
}

static K_WORK_DEFINE(busy_work, busy_handler);

static ssize_t write_cb(struct bt_conn *conn, const struct bt_gatt_attr *attr, const void *buf,
			uint16_t len, uint16_t offset, uint8_t flags)
{
	const atomic_val_t action = atomic_clear(&callback_action);

	ARGS_UNUSED(conn, attr, buf, offset, flags);

	(void)atomic_inc(&writes);
	if (action != 0) {
		k_sleep(K_SECONDS(1));
	}

	if (action == CALLBACK_COMMAND) {
		if (atomic_get(&direct_responses) != 0) {
			(void)k_work_submit(&busy_work);
		}

		send_command(NULL);
	}

	return len;
}

BT_GATT_SERVICE_DEFINE(test_svc,
	BT_GATT_PRIMARY_SERVICE(BT_UUID_DECLARE_16(0xfff0)),
	BT_GATT_CHARACTERISTIC(BT_UUID_DECLARE_16(0xfff1),
			       BT_GATT_CHRC_WRITE | BT_GATT_CHRC_WRITE_WITHOUT_RESP,
			       BT_GATT_PERM_WRITE, NULL, write_cb, NULL),
);

static K_SEM_DEFINE(connected_sem, 0, CONFIG_BT_MAX_CONN);

static void connected(struct bt_conn *conn, uint8_t err)
{
	ARGS_UNUSED(conn, err);

	k_sem_give(&connected_sem);
}

BT_CONN_CB_DEFINE(conn_callbacks) = {
	.connected = connected,
};

static void peer_connect(uint16_t handle)
{
	const struct {
		struct bt_hci_evt_le_meta_event meta;
		struct bt_hci_evt_le_conn_complete cc;
	} __packed evt = {
		.meta.subevent = BT_HCI_EVT_LE_CONN_COMPLETE,
		.cc.handle = sys_cpu_to_le16(handle),
		.cc.role = BT_HCI_ROLE_PERIPHERAL,
		.cc.peer_addr.type = BT_ADDR_LE_RANDOM,
		.cc.peer_addr.a.val = {(uint8_t)handle, 0x02, 0x03, 0x04, 0x05, 0xc6},
		.cc.interval = sys_cpu_to_le16(24U),
		.cc.supv_timeout = sys_cpu_to_le16(400U),
	};

	ctlr_send_evt(BT_HCI_EVT_LE_META_EVENT, &evt, sizeof(evt));
}

static void peer_disconnect(uint16_t handle)
{
	const struct bt_hci_evt_disconn_complete evt = {
		.handle = sys_cpu_to_le16(handle),
		.reason = BT_HCI_ERR_REMOTE_USER_TERM_CONN,
	};

	ctlr_send_evt(BT_HCI_EVT_DISCONN_COMPLETE, &evt, sizeof(evt));
}

static void peer_write(uint16_t handle, uint8_t op, unsigned int count)
{
	const uint16_t attr = sys_cpu_to_le16(bt_gatt_attr_get_handle(&test_svc.attrs[2]));
	const struct {
		struct bt_hci_acl_hdr acl;
		uint16_t l2cap_len;
		uint16_t l2cap_cid;
		uint8_t op;
		uint16_t attr;
		uint8_t value;
	} __packed pkt = {
		.acl.handle = sys_cpu_to_le16(bt_acl_handle_pack(handle, BT_ACL_START)),
		.acl.len = sys_cpu_to_le16(8U),
		.l2cap_len = sys_cpu_to_le16(4U),
		.l2cap_cid = sys_cpu_to_le16(L2CAP_CID_ATT),
		.op = op,
		.attr = attr,
	};

	for (unsigned int i = 0U; i < count; i++) {
		ctlr_send(BT_HCI_H4_ACL, &pkt, sizeof(pkt));
	}
}

/* Write Commands in 3 fragments */
static void peer_write_fragments(uint16_t handle, unsigned int count)
{
	const uint16_t attr = sys_cpu_to_le16(bt_gatt_attr_get_handle(&test_svc.attrs[2]));
	const struct {
		struct bt_hci_acl_hdr acl;
		uint16_t l2cap_len;
		uint16_t l2cap_cid;
		uint8_t op;
	} __packed first = {
		.acl.handle = sys_cpu_to_le16(bt_acl_handle_pack(handle, BT_ACL_START)),
		.acl.len = sys_cpu_to_le16(5U),
		.l2cap_len = sys_cpu_to_le16(5U),
		.l2cap_cid = sys_cpu_to_le16(L2CAP_CID_ATT),
		.op = ATT_OP_WRITE_CMD,
	};
	const struct {
		struct bt_hci_acl_hdr acl;
		uint16_t data;
	} __packed next = {
		.acl.handle = sys_cpu_to_le16(bt_acl_handle_pack(handle, BT_ACL_CONT)),
		.acl.len = sys_cpu_to_le16(2U),
		.data = attr,
	};

	for (unsigned int i = 0U; i < count; i++) {
		ctlr_send(BT_HCI_H4_ACL, &first, sizeof(first));
		ctlr_send(BT_HCI_H4_ACL, &next, sizeof(next));
		ctlr_send(BT_HCI_H4_ACL, &next, sizeof(next));
	}
}

static void expect_command_done(void)
{
	zassert_ok(k_sem_take(&cmd_done_sem, K_SECONDS(5)), "The command did not return");
	zassert_ok(cmd_err, "The command returned %d", cmd_err);
	/* The Host handles what is left */
	k_sleep(K_SECONDS(1));
}

static void expect_working(uint16_t handle)
{
	const atomic_val_t rsps = atomic_get(&write_rsps[handle]);

	peer_write(handle, ATT_OP_WRITE_REQ, 1U);
	k_sleep(K_MSEC(100));
	zassert_equal(atomic_get(&write_rsps[handle]), rsps + 1, "No response on handle %u",
		      handle);
}

static void before(void *fixture)
{
	ARG_UNUSED(fixture);

	(void)atomic_clear(&disconnect_reason);
	(void)atomic_clear(&writes);
	for (uint16_t i = 0U; i < CONFIG_BT_MAX_CONN; i++) {
		(void)atomic_clear(&write_rsps[i]);
		(void)atomic_clear(&completed[i]);
		zassert_ok(bt_le_adv_start(BT_LE_ADV_CONN_FAST_1, NULL, 0U, NULL, 0U));
		peer_connect(i);
		zassert_ok(k_sem_take(&connected_sem, K_SECONDS(1)), "No connection");
	}
}

static void after(void *fixture)
{
	ARG_UNUSED(fixture);

	(void)atomic_clear(&direct_responses);
	(void)atomic_clear(&response_ms);
	(void)atomic_clear(&discard_reports);
	atomic_clear_bit(bt_dev.supported_commands, BT_DEV_CMD_SET_CTL_TO_HOST_FLOW);
	for (uint16_t i = 0U; i < CONFIG_BT_MAX_CONN; i++) {
		peer_disconnect(i);
	}

	k_sleep(K_SECONDS(1));
}

static void *setup(void)
{
	zassert_ok(bt_enable(NULL), "Bluetooth init failed");

	return NULL;
}

ZTEST_SUITE(host_rx_full, NULL, setup, before, after, NULL);

/* Write Commands are dropped as needed, and the connections stay */
static ZTEST(host_rx_full, test_write_commands)
{
	(void)atomic_set(&callback_action, CALLBACK_COMMAND);
	peer_write(0U, ATT_OP_WRITE_CMD, PACKET_COUNT);

	expect_command_done();
	zassert_true(atomic_get(&writes) >= PACKET_COUNT / 4U, "Only %ld writes arrived",
		     atomic_get(&writes));
	zassert_equal(atomic_get(&disconnect_reason), 0, "The Host disconnected");
	expect_working(0U);
	expect_working(1U);
}

/* The same in fragments. The driver gets a buffer for the last packet that arrives in the
 * callback, whichever fragment of a Write Command that is.
 */
static ZTEST(host_rx_full, test_fragments)
{
	for (unsigned int i = 1U; i <= 3U; i++) {
		(void)atomic_set(&callback_action, CALLBACK_COMMAND);
		peer_write(0U, ATT_OP_WRITE_CMD, i);
		peer_write_fragments(0U, 2U * PACKET_COUNT);

		expect_command_done();
		zassert_equal(atomic_get(&disconnect_reason), 0, "The Host disconnected");
		expect_working(0U);
	}
}

/* The response does not wait for a buffer, so nothing is dropped, also if it takes some
 * time until the Controller gets the command
 */
static ZTEST(host_rx_full, test_direct_response)
{
	(void)atomic_set(&direct_responses, 1);
	(void)atomic_set(&callback_action, CALLBACK_COMMAND);
	peer_write(0U, ATT_OP_WRITE_CMD, PACKET_COUNT);

	expect_command_done();
	zassert_equal(atomic_get(&writes), PACKET_COUNT, "Only %ld writes arrived",
		      atomic_get(&writes));
}

/* If there is nothing but Write Requests, the connection with the most of them ends. The
 * request of the other one, which is the last to get a buffer, is answered.
 */
static ZTEST(host_rx_full, test_write_requests)
{
	(void)atomic_set(&callback_action, CALLBACK_COMMAND);
	peer_write(0U, ATT_OP_WRITE_REQ, BT_BUF_RX_COUNT - 2U);
	peer_write(1U, ATT_OP_WRITE_REQ, 1U);
	peer_write(0U, ATT_OP_WRITE_REQ, BT_BUF_RX_COUNT);

	expect_command_done();
	zassert_equal(atomic_get(&disconnect_reason), BT_HCI_ERR_REMOTE_LOW_RESOURCES,
		      "Disconnected with reason 0x%02lx", atomic_get(&disconnect_reason));
	zassert_equal(atomic_get(&disconnect_handle), 0, "Disconnected handle %ld",
		      atomic_get(&disconnect_handle));
	zassert_equal(atomic_get(&write_rsps[1]), 1, "The other connection got no response");
	expect_working(1U);
}

/* The same if the Host has yet to handle the event that reports the connection */
static ZTEST(host_rx_full, test_new_connection)
{
	peer_disconnect(1U);
	k_sleep(K_SECONDS(1));
	zassert_ok(bt_le_adv_start(BT_LE_ADV_CONN_FAST_1, NULL, 0U, NULL, 0U));

	(void)atomic_set(&callback_action, CALLBACK_COMMAND);
	peer_write(0U, ATT_OP_WRITE_CMD, 1U);
	peer_connect(1U);
	peer_write(1U, ATT_OP_WRITE_REQ, PACKET_COUNT);

	expect_command_done();
	zassert_ok(k_sem_take(&connected_sem, K_NO_WAIT), "No connection");
	zassert_equal(atomic_get(&disconnect_reason), BT_HCI_ERR_REMOTE_LOW_RESOURCES,
		      "Disconnected with reason 0x%02lx", atomic_get(&disconnect_reason));
	zassert_equal(atomic_get(&disconnect_handle), 1, "Disconnected handle %ld",
		      atomic_get(&disconnect_handle));
	expect_working(0U);
}

/* The system workqueue sends the command, and the Bluetooth workqueue starts to wait for
 * the system workqueue after that, when it handles the next packet
 */
static ZTEST(host_rx_full, test_system_workqueue)
{
	static K_WORK_DEFINE(work, send_command);

	(void)atomic_set(&callback_action, CALLBACK_SLEEP);
	peer_write(0U, ATT_OP_WRITE_CMD, PACKET_COUNT);
	k_sleep(K_MSEC(500));
	(void)k_work_submit(&work);

	expect_command_done();
	zassert_equal(atomic_get(&disconnect_reason), 0, "The Host disconnected");
	expect_working(0U);
}

static void sleep_and_send_command(struct k_work *work)
{
	k_sleep(K_SECONDS(1));
	send_command(work);
}

/* The Bluetooth workqueue waits for the system workqueue before that sends the command */
static ZTEST(host_rx_full, test_busy_system_workqueue)
{
	static K_WORK_DEFINE(work, sleep_and_send_command);

	(void)k_work_submit(&work);
	peer_write(0U, ATT_OP_WRITE_CMD, PACKET_COUNT);

	expect_command_done();
	zassert_equal(atomic_get(&disconnect_reason), 0, "The Host disconnected");
	expect_working(0U);
}

/* The same with fragments. The Bluetooth workqueue has taken the first one, and the rest of
 * that Write Command is on the queue without it.
 */
static ZTEST(host_rx_full, test_fragments_busy_system_workqueue)
{
	static K_WORK_DEFINE(work, sleep_and_send_command);

	(void)k_work_submit(&work);
	peer_write_fragments(0U, 2U * PACKET_COUNT);

	expect_command_done();
	zassert_equal(atomic_get(&disconnect_reason), 0, "The Host disconnected");
	expect_working(0U);
}

#if defined(CONFIG_BT_HCI_ACL_FLOW_CONTROL)
/* No data is dropped with the flow control in effect, as its credit would be lost. All
 * buffers can be in use nevertheless: the Controller has the credits of a connection back
 * when it has sent HCI Disconnection Complete, see Core 7.0 Vol 4 Part E 4.3. The other
 * connection gets them here, and has the most packets on the queue.
 */
static ZTEST(host_rx_full, test_flow_control)
{
	const unsigned int count = BT_BUF_ACL_RX_COUNT_EXTRA + 1U;

	/* What the Host checks before it reports a packet */
	atomic_set_bit(bt_dev.supported_commands, BT_DEV_CMD_SET_CTL_TO_HOST_FLOW);

	(void)atomic_set(&direct_responses, 1);
	(void)atomic_set(&response_ms, 300);
	(void)atomic_set(&callback_action, CALLBACK_COMMAND);
	peer_write(1U, ATT_OP_WRITE_CMD, BT_BUF_HCI_ACL_RX_COUNT - count);
	peer_write(0U, ATT_OP_WRITE_CMD, count);
	peer_disconnect(0U);
	peer_write(1U, ATT_OP_WRITE_CMD, count);

	expect_command_done();
	zassert_equal(atomic_get(&completed[1]), BT_BUF_HCI_ACL_RX_COUNT,
		      "%ld packets were completed", atomic_get(&completed[1]));
	expect_working(1U);
}
#endif /* CONFIG_BT_HCI_ACL_FLOW_CONTROL */

#if defined(CONFIG_BT_EXT_ADV)
static uint8_t last_report;
static size_t num_reports;

static void scan_recv(const struct bt_le_scan_recv_info *info, struct net_buf_simple *buf)
{
	ARG_UNUSED(info);

	last_report = buf->data[0];
	num_reports++;
}

/* Fragments of 1 octet of extended advertising reports */
static void adv_reports(uint8_t ad, uint16_t data_status, unsigned int count)
{
	const struct {
		struct bt_hci_evt_le_meta_event meta;
		struct bt_hci_evt_le_ext_advertising_report report;
		struct bt_hci_evt_le_ext_advertising_info info;
		uint8_t ad;
	} __packed evt = {
		.meta.subevent = BT_HCI_EVT_LE_EXT_ADVERTISING_REPORT,
		.report.num_reports = 1U,
		.info.evt_type = sys_cpu_to_le16(data_status << 5),
		.info.addr.type = BT_ADDR_LE_RANDOM,
		.info.length = sizeof(evt.ad),
		.ad = ad,
	};

	for (unsigned int i = 0U; i < count; i++) {
		ctlr_send_evt(BT_HCI_EVT_LE_META_EVENT, &evt, sizeof(evt));
	}
}

/* Advertising reports are dropped. The end of one whose start was dropped is not taken
 * for a complete one.
 */
static ZTEST(host_rx_full, test_adv_reports)
{
	static struct bt_le_scan_cb scan_cb = {
		.recv = scan_recv,
	};

	(void)bt_le_scan_cb_register(&scan_cb);
	zassert_ok(bt_le_scan_start(BT_LE_SCAN_PASSIVE, NULL), "The scanner did not start");

	(void)atomic_set(&callback_action, CALLBACK_COMMAND);
	peer_write(0U, ATT_OP_WRITE_CMD, 1U);
	adv_reports(1U, BT_HCI_LE_ADV_EVT_TYPE_DATA_STATUS_PARTIAL, PACKET_COUNT);
	expect_command_done();

	adv_reports(2U, BT_HCI_LE_ADV_EVT_TYPE_DATA_STATUS_COMPLETE, 1U);
	adv_reports(3U, BT_HCI_LE_ADV_EVT_TYPE_DATA_STATUS_COMPLETE, 1U);
	k_sleep(K_MSEC(100));
	zassert_equal(num_reports, 1U, "%zu reports were delivered", num_reports);
	zassert_equal(last_report, 3U, "Report %u was delivered", last_report);

	zassert_ok(bt_le_scan_stop(), "The scanner did not stop");
}

/* Reports in buffers that the driver does not wait for: dropping these does not help */
static ZTEST(host_rx_full, test_discardable_reports)
{
	(void)atomic_set(&discard_reports, 1);
	(void)atomic_set(&callback_action, CALLBACK_COMMAND);
	for (unsigned int i = 0U; i < PACKET_COUNT; i++) {
		peer_write(0U, ATT_OP_WRITE_CMD, 1U);
		adv_reports(1U, BT_HCI_LE_ADV_EVT_TYPE_DATA_STATUS_COMPLETE, 1U);
	}

	expect_command_done();
	zassert_true(cmd_ms < 200, "The command took %lld ms", cmd_ms);
	expect_working(0U);
}
#endif /* CONFIG_BT_EXT_ADV */

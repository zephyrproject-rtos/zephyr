/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Silicon Laboratories Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/bluetooth/addr.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/buf.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gap.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/hci_types.h>
#include <zephyr/bluetooth/l2cap.h>
#include <zephyr/bluetooth/services/nus.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/bluetooth.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/logging/log_backend.h>
#include <zephyr/logging/log_ctrl.h>
#include <zephyr/net/buf.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include "host/att_internal.h"
#include "host/conn_internal.h"
#include "host/l2cap_internal.h"

LOG_MODULE_REGISTER(test, LOG_LEVEL_INF);

#define DT_DRV_COMPAT zephyr_bt_hci_test

/* The return parameters of a command that the controller answers with
 * generic_success(): as long as the Host takes, so that it reads zeroes from
 * those of any command
 */
#define GENERIC_RP_SIZE (CONFIG_BT_BUF_EVT_RX_SIZE - sizeof(struct bt_hci_evt_cmd_complete))

/* The ACL data length that the controller reports: each PDU that the Host sends
 * comes in one ACL packet. These are ATT PDUs of the default MTU, which no peer
 * changes.
 */
#define LE_ACL_MAX_LEN (BT_L2CAP_HDR_SIZE + BT_ATT_DEFAULT_LE_MTU)

/* The Write Request that enables notifications: opcode, CCC handle and value */
#define WRITE_REQ_LEN                                                                              \
	(sizeof(struct bt_att_hdr) + sizeof(struct bt_att_write_req) + sizeof(uint16_t))

/* How long to wait for the Host. A wait ends as soon as the threads that it
 * waits for have run, so this only bounds a failed one.
 */
#define WAIT_TIMEOUT K_MSEC(100)

/* A central that has a connection with the Host */
struct test_peer {
	uint16_t handle;
	bool is_connected;
	/* The data packets that the controller has not reported as completed */
	atomic_t unreported_cnt;
	/* The notifications of the log characteristic, and how many there were
	 * when the last line was logged
	 */
	atomic_t notified_cnt;
	atomic_val_t notified_cnt_before;
};

/* The connection handles are the controller's choice, any from 0x0000 to 0x0EFF */
static struct test_peer peers[] = {
	{ .handle = 0x0001U },
	{ .handle = 0x0002U },
};

BUILD_ASSERT(ARRAY_SIZE(peers) <= CONFIG_BT_MAX_CONN, "Each peer needs a connection object");

static uint16_t value_handle;
static uint16_t ccc_handle;

static K_SEM_DEFINE(connected_sem, 0, 1);
static K_SEM_DEFINE(disconnected_sem, 0, 1);
static K_SEM_DEFINE(write_rsp_sem, 0, 1);

/* The driver data: the callback that the Host opened the driver with */
struct test_driver_data {
	bt_hci_recv_t recv;
};

/* The controller gives a packet to the Host */
static void recv_to_host(const struct device *dev, struct net_buf *buf)
{
	const struct test_driver_data *data = dev->data;

	(void)data->recv(dev, buf);
}

static void evt_create(struct net_buf *buf, uint8_t evt, uint8_t len)
{
	struct bt_hci_evt_hdr *hdr;

	hdr = net_buf_add(buf, sizeof(*hdr));
	hdr->evt = evt;
	hdr->len = len;
}

static void *cmd_complete(struct net_buf **buf, uint8_t plen, uint16_t opcode)
{
	struct bt_hci_evt_cmd_complete *cc;

	*buf = bt_buf_get_evt(BT_HCI_EVT_CMD_COMPLETE, false, K_FOREVER);
	evt_create(*buf, BT_HCI_EVT_CMD_COMPLETE, sizeof(*cc) + plen);
	cc = net_buf_add(*buf, sizeof(*cc));
	cc->ncmd = 1U;
	cc->opcode = sys_cpu_to_le16(opcode);

	return net_buf_add(*buf, plen);
}

static void generic_success(struct net_buf **evt, uint16_t opcode)
{
	struct bt_hci_evt_cc_status *rp;

	rp = cmd_complete(evt, GENERIC_RP_SIZE, opcode);
	(void)memset(rp, 0, GENERIC_RP_SIZE);
	rp->status = BT_HCI_ERR_SUCCESS;
}

static void read_local_features(struct net_buf **evt, uint16_t opcode)
{
	struct bt_hci_rp_read_local_features *rp;

	rp = cmd_complete(evt, sizeof(*rp), opcode);
	rp->status = BT_HCI_ERR_SUCCESS;
	(void)memset(rp->features, 0, sizeof(rp->features));
	/* LE supported, BR/EDR not supported */
	rp->features[4] = BIT(5) | BIT(6);
}

static void read_supported_commands(struct net_buf **evt, uint16_t opcode)
{
	struct bt_hci_rp_read_supported_commands *rp;

	rp = cmd_complete(evt, sizeof(*rp), opcode);
	rp->status = BT_HCI_ERR_SUCCESS;
	(void)memset(rp->commands, 0xFF, sizeof(rp->commands));
}

static void read_bd_addr(struct net_buf **evt, uint16_t opcode)
{
	struct bt_hci_rp_read_bd_addr *rp;

	rp = cmd_complete(evt, sizeof(*rp), opcode);
	rp->status = BT_HCI_ERR_SUCCESS;
	rp->bdaddr = (bt_addr_t){ .val = { 0xa1, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6 } };
}

static void le_read_buffer_size(struct net_buf **evt, uint16_t opcode)
{
	struct bt_hci_rp_le_read_buffer_size *rp;

	rp = cmd_complete(evt, sizeof(*rp), opcode);
	rp->status = BT_HCI_ERR_SUCCESS;
	rp->le_max_len = sys_cpu_to_le16(LE_ACL_MAX_LEN);
	rp->le_max_num = CONFIG_BT_BUF_ACL_TX_COUNT;
}

static void le_read_supp_states(struct net_buf **evt, uint16_t opcode)
{
	struct bt_hci_rp_le_read_supp_states *rp;

	rp = cmd_complete(evt, sizeof(*rp), opcode);
	rp->status = BT_HCI_ERR_SUCCESS;
	(void)memset(rp->le_states, 0xFF, sizeof(rp->le_states));
}

/* The controller gets a command from the Host */
static void cmd_from_host(const struct device *dev, struct net_buf *cmd)
{
	struct net_buf *evt = NULL;
	struct bt_hci_cmd_hdr *hdr;
	uint16_t opcode;

	hdr = net_buf_pull_mem(cmd, sizeof(*hdr));
	opcode = sys_le16_to_cpu(hdr->opcode);

	switch (opcode) {
	case BT_HCI_OP_HOST_NUM_COMPLETED_PACKETS:
		/* Has no response */
		return;
	case BT_HCI_OP_READ_LOCAL_FEATURES:
		read_local_features(&evt, opcode);
		break;
	case BT_HCI_OP_READ_SUPPORTED_COMMANDS:
		read_supported_commands(&evt, opcode);
		break;
	case BT_HCI_OP_READ_BD_ADDR:
		read_bd_addr(&evt, opcode);
		break;
	case BT_HCI_OP_LE_READ_BUFFER_SIZE:
		le_read_buffer_size(&evt, opcode);
		break;
	case BT_HCI_OP_LE_READ_SUPP_STATES:
		le_read_supp_states(&evt, opcode);
		break;
	default:
		generic_success(&evt, opcode);
		break;
	}

	recv_to_host(dev, evt);
}

static void completed_handler(struct k_work *work)
{
	const struct device *dev = DEVICE_DT_GET(DT_DRV_INST(0));

	ARG_UNUSED(work);

	ARRAY_FOR_EACH_PTR(peers, peer) {
		struct bt_hci_evt_num_completed_packets *ev;
		struct bt_hci_handle_count *hc;
		struct net_buf *evt;
		atomic_val_t count;

		count = atomic_clear(&peer->unreported_cnt);
		if (count == 0) {
			continue;
		}

		evt = bt_buf_get_evt(BT_HCI_EVT_NUM_COMPLETED_PACKETS, false, K_FOREVER);
		evt_create(evt, BT_HCI_EVT_NUM_COMPLETED_PACKETS, sizeof(*ev) + sizeof(*hc));
		ev = net_buf_add(evt, sizeof(*ev));
		ev->num_handles = 1U;
		hc = net_buf_add(evt, sizeof(*hc));
		hc->handle = sys_cpu_to_le16(peer->handle);
		hc->count = sys_cpu_to_le16((uint16_t)count);

		recv_to_host(dev, evt);
	}
}

static K_WORK_DEFINE(completed_work, completed_handler);

static struct test_peer *peer_get(uint16_t handle)
{
	ARRAY_FOR_EACH_PTR(peers, peer) {
		if (peer->handle == handle) {
			return peer;
		}
	}

	return NULL;
}

/* The controller gets an ACL packet from the Host, and reports it as completed
 * right away
 */
static void acl_from_host(struct net_buf *buf)
{
	struct bt_hci_acl_hdr *hdr;
	struct test_peer *peer;
	uint16_t len;
	uint16_t cid;
	uint8_t op;

	hdr = net_buf_pull_mem(buf, sizeof(*hdr));
	peer = peer_get(bt_acl_handle(sys_le16_to_cpu(hdr->handle)));
	zassert_not_null(peer);
	zassert_true(peer->is_connected);

	(void)atomic_inc(&peer->unreported_cnt);
	zassert_true(k_work_submit(&completed_work) >= 0);

	/* Every PDU fits a single ACL packet */
	len = net_buf_pull_le16(buf);
	cid = net_buf_pull_le16(buf);
	zassert_equal(len, buf->len);

	if (cid != BT_L2CAP_CID_ATT) {
		return;
	}

	op = net_buf_pull_u8(buf);
	if (op == BT_ATT_OP_WRITE_RSP) {
		k_sem_give(&write_rsp_sem);
	} else if (op == BT_ATT_OP_NOTIFY) {
		zassert_equal(net_buf_pull_le16(buf), value_handle);
		(void)atomic_inc(&peer->notified_cnt);
	} else {
		/* The peer has no use for other ATT PDUs */
	}
}

static int driver_open(const struct device *dev, bt_hci_recv_t recv)
{
	struct test_driver_data *data = dev->data;

	data->recv = recv;

	return 0;
}

static int driver_close(const struct device *dev)
{
	struct test_driver_data *data = dev->data;

	data->recv = NULL;

	return 0;
}

static int driver_send(const struct device *dev, struct net_buf *buf)
{
	enum bt_buf_type type = bt_buf_get_type(buf);

	if (type == BT_BUF_CMD) {
		cmd_from_host(dev, buf);
	} else if (type == BT_BUF_ACL_OUT) {
		acl_from_host(buf);
	} else {
		/* The Host sends ISO data only with CONFIG_BT_ISO */
		zassert_unreachable("Buffer type %d", type);
	}

	net_buf_unref(buf);

	return 0;
}

static const struct bt_hci_driver_api driver_api = {
	.open = driver_open,
	.close = driver_close,
	.send = driver_send,
};

#define TEST_DEVICE_INIT(inst)                                                                     \
	static struct test_driver_data driver_data_##inst;                                         \
	DEVICE_DT_INST_DEFINE(inst, NULL, NULL, &driver_data_##inst, NULL, POST_KERNEL,            \
			      CONFIG_KERNEL_INIT_PRIORITY_DEVICE, &driver_api)

DT_INST_FOREACH_STATUS_OKAY(TEST_DEVICE_INIT)

static void connected(struct bt_conn *conn, uint8_t err)
{
	ARG_UNUSED(conn);

	if (err == BT_HCI_ERR_SUCCESS) {
		k_sem_give(&connected_sem);
	}
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(reason);

	k_sem_give(&disconnected_sem);
}

BT_CONN_CB_DEFINE(conn_callbacks) = {
	.connected = connected,
	.disconnected = disconnected,
};

/* The peer connects to the advertising of the Host */
static void connect_peer(struct test_peer *peer)
{
	const struct device *dev = DEVICE_DT_GET(DT_DRV_INST(0));
	/* A static random address, a different one for each peer */
	const bt_addr_le_t addr = {
		.type = BT_ADDR_LE_RANDOM,
		.a.val = { (uint8_t)peer->handle, 0x02U, 0x03U, 0x04U, 0x05U, 0xc6U },
	};
	struct bt_hci_evt_le_conn_complete *evt;
	struct bt_hci_evt_le_meta_event *meta;
	struct net_buf *buf;

	zassert_ok(bt_le_adv_start(BT_LE_ADV_CONN_ONE_TIME, NULL, 0U, NULL, 0U));

	buf = bt_buf_get_evt(BT_HCI_EVT_LE_META_EVENT, false, K_FOREVER);
	evt_create(buf, BT_HCI_EVT_LE_META_EVENT, sizeof(*meta) + sizeof(*evt));
	meta = net_buf_add(buf, sizeof(*meta));
	meta->subevent = BT_HCI_EVT_LE_CONN_COMPLETE;
	evt = net_buf_add(buf, sizeof(*evt));
	(void)memset(evt, 0, sizeof(*evt));
	evt->status = BT_HCI_ERR_SUCCESS;
	evt->handle = sys_cpu_to_le16(peer->handle);
	evt->role = BT_HCI_ROLE_PERIPHERAL;
	bt_addr_le_copy(&evt->peer_addr, &addr);
	/* Parameters that no case depends on */
	evt->interval = sys_cpu_to_le16(BT_GAP_INIT_CONN_INT_MIN);
	/* 4 s, in units of 10 ms */
	evt->supv_timeout = sys_cpu_to_le16(400U);
	peer->is_connected = true;
	recv_to_host(dev, buf);

	zassert_ok(k_sem_take(&connected_sem, WAIT_TIMEOUT), "No connection");
}

/* The peer enables notifications of the log characteristic */
static void subscribe(const struct test_peer *peer)
{
	const struct device *dev = DEVICE_DT_GET(DT_DRV_INST(0));
	struct net_buf *buf;

	buf = bt_buf_get_rx(BT_BUF_ACL_IN, K_FOREVER);
	net_buf_add_le16(buf, bt_acl_handle_pack(peer->handle, BT_ACL_START));
	net_buf_add_le16(buf, BT_L2CAP_HDR_SIZE + WRITE_REQ_LEN);
	net_buf_add_le16(buf, WRITE_REQ_LEN);
	net_buf_add_le16(buf, BT_L2CAP_CID_ATT);
	(void)net_buf_add_u8(buf, BT_ATT_OP_WRITE_REQ);
	net_buf_add_le16(buf, ccc_handle);
	net_buf_add_le16(buf, BT_GATT_CCC_NOTIFY);
	recv_to_host(dev, buf);

	zassert_ok(k_sem_take(&write_rsp_sem, WAIT_TIMEOUT), "No Write Response");
}

static void disconnect_peer(struct test_peer *peer)
{
	const struct device *dev = DEVICE_DT_GET(DT_DRV_INST(0));
	struct bt_hci_evt_disconn_complete *evt;
	struct net_buf *buf;

	/* A controller reports no completed packets for a link that is gone */
	(void)atomic_clear(&peer->unreported_cnt);

	buf = bt_buf_get_evt(BT_HCI_EVT_DISCONN_COMPLETE, false, K_FOREVER);
	evt_create(buf, BT_HCI_EVT_DISCONN_COMPLETE, sizeof(*evt));
	evt = net_buf_add(buf, sizeof(*evt));
	evt->status = BT_HCI_ERR_SUCCESS;
	evt->handle = sys_cpu_to_le16(peer->handle);
	evt->reason = BT_HCI_ERR_REMOTE_USER_TERM_CONN;
	recv_to_host(dev, buf);

	zassert_ok(k_sem_take(&disconnected_sem, WAIT_TIMEOUT), "No disconnection");
	peer->is_connected = false;
}

/* Wait until the logger thread has processed the messages logged so far */
static void flush_log(void)
{
	while (log_buffered_cnt() != 0U) {
		log_thread_trigger();
		k_sleep(K_MSEC(10));
	}
}

/* Log a message and have the backend notify it to the subscribed peers, after
 * the output of what was logged before, ztest's printk() included. When
 * flush_log() returns, the Host's TX work (tx_processor) on the system work
 * queue, which has a higher priority than the logger thread, has sent the
 * notifications.
 */
static void log_line(void)
{
	flush_log();

	ARRAY_FOR_EACH_PTR(peers, peer) {
		peer->notified_cnt_before = atomic_get(&peer->notified_cnt);
	}

	/* Any message will do: the cases check whether a peer gets notifications,
	 * not what they say
	 */
	LOG_INF("line");
	flush_log();
}

/* Whether the peer got notifications since the message of log_line() */
static bool got_line(const struct test_peer *peer)
{
	return atomic_get(&peer->notified_cnt) != peer->notified_cnt_before;
}

static uint8_t find_attr(const struct bt_gatt_attr *attr, uint16_t handle, void *user_data)
{
	const struct bt_gatt_attr **found = user_data;

	ARG_UNUSED(handle);

	*found = attr;

	return BT_GATT_ITER_STOP;
}

static void *setup(void)
{
	const struct bt_gatt_attr *attr;

	zassert_ok(bt_enable(NULL));

	/* The logger thread deactivates the backend (init_ble()) when it starts.
	 * Have it output a line, so that it has started before any case enables
	 * notifications.
	 */
	LOG_INF("Bluetooth enabled");
	flush_log();

	/* The backend notifies its output with the NUS TX characteristic */
	attr = bt_gatt_find_by_uuid(NULL, 0U, BT_UUID_NUS_TX_CHAR);
	zassert_not_null(attr);
	value_handle = bt_gatt_attr_get_handle(attr);

	/* bt_gatt_find_by_uuid() starts at the value of a characteristic
	 * declaration only, so search from the value handle
	 */
	attr = NULL;
	bt_gatt_foreach_attr_type(value_handle, 0xffff, BT_UUID_GATT_CCC, NULL, 1U, find_attr,
				  &attr);
	zassert_not_null(attr);
	ccc_handle = bt_gatt_attr_get_handle(attr);

	return NULL;
}

static void after(void *fixture)
{
	ARG_UNUSED(fixture);

	ARRAY_FOR_EACH_PTR(peers, peer) {
		if (peer->is_connected) {
			disconnect_peer(peer);
		}
	}

	k_sem_reset(&connected_sem);
	k_sem_reset(&disconnected_sem);
	k_sem_reset(&write_rsp_sem);
}

static void teardown(void *fixture)
{
	ARG_UNUSED(fixture);

	zassert_ok(bt_disable());
}

ZTEST_SUITE(log_backend_ble, NULL, setup, NULL, after, teardown);

/* The output goes to each peer that has notifications enabled */
static ZTEST(log_backend_ble, test_subscribed)
{
	connect_peer(&peers[0]);
	subscribe(&peers[0]);
	connect_peer(&peers[1]);

	log_line();
	zassert_true(got_line(&peers[0]));
	zassert_false(got_line(&peers[1]));

	subscribe(&peers[1]);

	log_line();
	zassert_true(got_line(&peers[0]));
	zassert_true(got_line(&peers[1]));
}

/* A disconnection leaves the output to the other subscribed peer */
static ZTEST(log_backend_ble, test_disconnect)
{
	connect_peer(&peers[0]);
	subscribe(&peers[0]);
	connect_peer(&peers[1]);
	subscribe(&peers[1]);

	disconnect_peer(&peers[0]);

	log_line();
	zassert_true(got_line(&peers[1]));
}

/* A line that the logger took for the backend while the last subscribed
 * peer was still connected finds no peer once it is gone
 */
static ZTEST(log_backend_ble, test_disconnect_last)
{
	const struct log_backend *backend = log_backend_get_by_name("log_backend_ble");

	zassert_not_null(backend);

	connect_peer(&peers[0]);
	subscribe(&peers[0]);
	disconnect_peer(&peers[0]);
	zassert_false(log_backend_is_active(backend));

	/* As the backend was when the logger took the line */
	log_backend_activate(backend, NULL);
	log_line();
	log_backend_deactivate(backend);

	zassert_false(got_line(&peers[0]));
}

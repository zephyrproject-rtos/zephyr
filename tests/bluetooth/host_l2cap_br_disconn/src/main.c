/*
 * Copyright (c) 2026 Xiaomi Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/bluetooth/addr.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/buf.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/hci_types.h>
#include <zephyr/bluetooth/l2cap.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/bluetooth.h>
#include <zephyr/kernel.h>
#include <zephyr/net_buf.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include "host/conn_internal.h"
#include "host/hci_core.h"
#include "host/classic/conn_br_internal.h"
#include "host/classic/l2cap_br_internal.h"

#define DT_DRV_COMPAT zephyr_bt_hci_test

/* Large enough for the return parameters of initialization commands that are
 * irrelevant to this test
 */
#define GENERIC_RP_SIZE 64U

#define ACL_MAX_LEN 64U
#define ACL_MAX_NUM 8U

#define TEST_CONN_HANDLE 0x0001U

#define TEST_PSM   0x1001U
/* Channel ID of the channel on the peer */
#define PEER_CID   0x0040U
/* Identifier of the Configuration Request of the peer */
#define PEER_IDENT 0x80U

#define ENC_KEY_SIZE 16U

#define CONTROLLER_STACK_SIZE 1024U

/* How long to wait for the host to do something */
#define WAIT_US        (USEC_PER_SEC)
/* A channel closed locally is released by the next run of its RTX work */
#define LOCAL_CLOSE_US (200U * USEC_PER_MSEC)

/* How the peer answers an L2CAP_CONNECTION_REQ */
enum peer_conn {
	/* Accept the channel and configure it */
	PEER_CONN_ACCEPT,
	/* Do not answer until the test does */
	PEER_CONN_HOLD,
	/* Accept the channel with a Destination CID of 0, which is invalid,
	 * and do not configure it
	 */
	PEER_CONN_ZERO_DCID,
};

static enum peer_conn peer_conn_mode;
/* The last Connection Request of the host */
static uint8_t host_ident;
static uint16_t host_cid;

static atomic_t conn_reqs;
static atomic_t disconn_reqs;
static atomic_t info_rsps;

/* Sends the packets of the peer from its own thread, as the RX thread of a
 * driver does. It has the lowest priority, so that, as with a real peer, the
 * host and the test are done with a request before the response arrives.
 */
static struct k_work_q ctlr_work_q;
static K_THREAD_STACK_DEFINE(ctlr_work_q_stack, CONTROLLER_STACK_SIZE);
static K_FIFO_DEFINE(peer_fifo);

static void peer_handler(struct k_work *work)
{
	struct net_buf *buf;

	ARG_UNUSED(work);

	buf = k_fifo_get(&peer_fifo, K_NO_WAIT);
	while (buf != NULL) {
		bt_hci_recv(DEVICE_DT_GET(DT_DRV_INST(0)), buf);
		buf = k_fifo_get(&peer_fifo, K_NO_WAIT);
	}
}

static K_WORK_DEFINE(peer_work, peer_handler);

/* Delivers the events of the controller from the system work queue, which the
 * driver API allows
 */
static K_FIFO_DEFINE(evt_fifo);

static void evt_handler(struct k_work *work)
{
	struct net_buf *buf;

	ARG_UNUSED(work);

	buf = k_fifo_get(&evt_fifo, K_NO_WAIT);
	while (buf != NULL) {
		bt_hci_recv(DEVICE_DT_GET(DT_DRV_INST(0)), buf);
		buf = k_fifo_get(&evt_fifo, K_NO_WAIT);
	}
}

static K_WORK_DEFINE(evt_work, evt_handler);

static void evt_deliver(struct net_buf *buf)
{
	k_fifo_put(&evt_fifo, buf);
	(void)k_work_submit(&evt_work);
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
	/* BR/EDR and LE supported */
	rp->features[4] = BIT(6);
}

static void read_supported_commands(struct net_buf **evt, uint16_t opcode)
{
	struct bt_hci_rp_read_supported_commands *rp;

	rp = cmd_complete(evt, sizeof(*rp), opcode);
	rp->status = BT_HCI_ERR_SUCCESS;
	(void)memset(rp->commands, 0xff, sizeof(rp->commands));
}

static void read_bd_addr(struct net_buf **evt, uint16_t opcode)
{
	struct bt_hci_rp_read_bd_addr *rp;

	rp = cmd_complete(evt, sizeof(*rp), opcode);
	rp->status = BT_HCI_ERR_SUCCESS;
	rp->bdaddr = (bt_addr_t){.val = {0xa1, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6}};
}

static void read_buffer_size(struct net_buf **evt, uint16_t opcode)
{
	struct bt_hci_rp_read_buffer_size *rp;

	rp = cmd_complete(evt, sizeof(*rp), opcode);
	(void)memset(rp, 0, sizeof(*rp));
	rp->status = BT_HCI_ERR_SUCCESS;
	rp->acl_max_len = sys_cpu_to_le16(ACL_MAX_LEN);
	rp->acl_max_num = sys_cpu_to_le16(ACL_MAX_NUM);
}

static void le_read_buffer_size(struct net_buf **evt, uint16_t opcode)
{
	struct bt_hci_rp_le_read_buffer_size *rp;

	rp = cmd_complete(evt, sizeof(*rp), opcode);
	rp->status = BT_HCI_ERR_SUCCESS;
	/* LE shares the BR/EDR buffers */
	rp->le_max_len = 0U;
	rp->le_max_num = 0U;
}

/* Checked by the host when the link is encrypted */
static void read_encryption_key_size(struct net_buf **evt, uint16_t opcode)
{
	struct bt_hci_rp_read_encryption_key_size *rp;

	rp = cmd_complete(evt, sizeof(*rp), opcode);
	rp->status = BT_HCI_ERR_SUCCESS;
	rp->handle = sys_cpu_to_le16(TEST_CONN_HANDLE);
	rp->key_size = ENC_KEY_SIZE;
}

static void cmd_handle(struct net_buf *cmd)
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
	case BT_HCI_OP_READ_BUFFER_SIZE:
		read_buffer_size(&evt, opcode);
		break;
	case BT_HCI_OP_LE_READ_BUFFER_SIZE:
		le_read_buffer_size(&evt, opcode);
		break;
	case BT_HCI_OP_READ_ENCRYPTION_KEY_SIZE:
		read_encryption_key_size(&evt, opcode);
		break;
	default:
		generic_success(&evt, opcode);
		break;
	}

	evt_deliver(evt);
}

static const struct device *hci_dev(void)
{
	return DEVICE_DT_GET(DT_DRV_INST(0));
}

static struct net_buf *sig_create(uint8_t code, uint8_t ident, const void *data, uint16_t len)
{
	struct bt_l2cap_sig_hdr *sig;
	struct bt_hci_acl_hdr *acl;
	struct bt_l2cap_hdr *l2;
	struct net_buf *buf;

	buf = bt_buf_get_rx(BT_BUF_ACL_IN, K_FOREVER);
	acl = net_buf_add(buf, sizeof(*acl));
	acl->handle = sys_cpu_to_le16(bt_acl_handle_pack(TEST_CONN_HANDLE, BT_ACL_START));
	acl->len = sys_cpu_to_le16(sizeof(*l2) + sizeof(*sig) + len);
	l2 = net_buf_add(buf, sizeof(*l2));
	l2->len = sys_cpu_to_le16(sizeof(*sig) + len);
	l2->cid = sys_cpu_to_le16(BT_L2CAP_CID_BR_SIG);
	sig = net_buf_add(buf, sizeof(*sig));
	sig->code = code;
	sig->ident = ident;
	sig->len = sys_cpu_to_le16(len);
	(void)net_buf_add_mem(buf, data, len);

	return buf;
}

/* Send a signaling packet of the peer to the host */
static void sig_send(uint8_t code, uint8_t ident, const void *data, uint16_t len)
{
	k_fifo_put(&peer_fifo, sig_create(code, ident, data, len));
	(void)k_work_submit_to_queue(&ctlr_work_q, &peer_work);
}

static void info_req_handle(uint8_t ident, struct net_buf *buf)
{
	const struct bt_l2cap_info_req *req = (const void *)buf->data;
	struct bt_l2cap_info_rsp rsp = {
		.type = req->type,
		.result = sys_cpu_to_le16(BT_L2CAP_INFO_NOTSUPP),
	};

	sig_send(BT_L2CAP_INFO_RSP, ident, &rsp, sizeof(rsp));
	(void)atomic_inc(&info_rsps);
}

static void conn_req_handle(uint8_t ident, struct net_buf *buf)
{
	const struct bt_l2cap_conn_req *req = (const void *)buf->data;
	struct bt_l2cap_conn_rsp rsp = {
		.dcid = sys_cpu_to_le16(PEER_CID),
		.scid = req->scid,
		.result = sys_cpu_to_le16(BT_L2CAP_BR_SUCCESS),
		.status = sys_cpu_to_le16(BT_L2CAP_CS_NO_INFO),
	};
	struct bt_l2cap_conf_req conf = {
		.dcid = req->scid,
	};

	host_ident = ident;
	host_cid = sys_le16_to_cpu(req->scid);
	(void)atomic_inc(&conn_reqs);

	switch (peer_conn_mode) {
	case PEER_CONN_HOLD:
		break;
	case PEER_CONN_ZERO_DCID:
		rsp.dcid = 0U;
		sig_send(BT_L2CAP_CONN_RSP, ident, &rsp, sizeof(rsp));
		break;
	case PEER_CONN_ACCEPT:
	default:
		sig_send(BT_L2CAP_CONN_RSP, ident, &rsp, sizeof(rsp));
		sig_send(BT_L2CAP_CONF_REQ, PEER_IDENT, &conf, sizeof(conf));
		break;
	}
}

/* Accept the configuration of the host as is */
static void conf_req_handle(uint8_t ident, struct net_buf *buf)
{
	const struct bt_l2cap_conf_req *req = (const void *)buf->data;
	struct bt_l2cap_conf_rsp rsp = {
		.result = sys_cpu_to_le16(BT_L2CAP_CONF_SUCCESS),
	};

	if (sys_le16_to_cpu(req->dcid) != PEER_CID) {
		return;
	}

	rsp.scid = sys_cpu_to_le16(host_cid);
	sig_send(BT_L2CAP_CONF_RSP, ident, &rsp, sizeof(rsp));
}

static void disconn_req_handle(uint8_t ident, struct net_buf *buf)
{
	const struct bt_l2cap_disconn_req *req = (const void *)buf->data;
	struct bt_l2cap_disconn_rsp rsp = {
		.dcid = req->dcid,
		.scid = req->scid,
	};

	(void)atomic_inc(&disconn_reqs);
	sig_send(BT_L2CAP_DISCONN_RSP, ident, &rsp, sizeof(rsp));
}

/* Answer a signaling packet of the host as the peer would */
static void sig_handle(struct net_buf *buf)
{
	const struct bt_l2cap_sig_hdr *sig;

	if (buf->len < sizeof(*sig)) {
		return;
	}

	sig = net_buf_pull_mem(buf, sizeof(*sig));
	if (sys_le16_to_cpu(sig->len) != buf->len) {
		return;
	}

	switch (sig->code) {
	case BT_L2CAP_INFO_REQ:
		info_req_handle(sig->ident, buf);
		break;
	case BT_L2CAP_CONN_REQ:
		conn_req_handle(sig->ident, buf);
		break;
	case BT_L2CAP_CONF_REQ:
		conf_req_handle(sig->ident, buf);
		break;
	case BT_L2CAP_DISCONN_REQ:
		disconn_req_handle(sig->ident, buf);
		break;
	default:
		break;
	}
}

static void acl_handle(struct net_buf *buf)
{
	struct bt_hci_acl_hdr *hdr;
	struct bt_l2cap_hdr *l2;

	hdr = net_buf_pull_mem(buf, sizeof(*hdr));
	if (bt_acl_flags_pb(bt_acl_flags(sys_le16_to_cpu(hdr->handle))) == BT_ACL_CONT) {
		return;
	}

	if (buf->len < sizeof(*l2)) {
		return;
	}

	l2 = net_buf_pull_mem(buf, sizeof(*l2));
	if ((sys_le16_to_cpu(l2->cid) == BT_L2CAP_CID_BR_SIG) &&
	    (sys_le16_to_cpu(l2->len) == buf->len)) {
		sig_handle(buf);
	}
}

static atomic_t acl_pending;

static void completed_handler(struct k_work *work)
{
	struct bt_hci_evt_num_completed_packets *evt;
	struct bt_hci_handle_count *hc;
	struct net_buf *buf;
	atomic_val_t count;

	ARG_UNUSED(work);

	count = atomic_set(&acl_pending, 0);
	if (count == 0) {
		return;
	}

	buf = bt_buf_get_evt(BT_HCI_EVT_NUM_COMPLETED_PACKETS, false, K_FOREVER);
	evt_create(buf, BT_HCI_EVT_NUM_COMPLETED_PACKETS, sizeof(*evt) + sizeof(*hc));
	evt = net_buf_add(buf, sizeof(*evt));
	evt->num_handles = 1U;
	hc = net_buf_add(buf, sizeof(*hc));
	hc->handle = sys_cpu_to_le16(TEST_CONN_HANDLE);
	hc->count = sys_cpu_to_le16((uint16_t)count);
	evt_deliver(buf);
}

static K_WORK_DEFINE(completed_work, completed_handler);

static int driver_open(const struct device *dev)
{
	ARG_UNUSED(dev);

	return 0;
}

/* Needed for bt_disable() */
static int driver_close(const struct device *dev)
{
	ARG_UNUSED(dev);

	return 0;
}

static int driver_send(const struct device *dev, struct net_buf *buf)
{
	uint8_t type = net_buf_pull_u8(buf);

	ARG_UNUSED(dev);

	if (type == BT_HCI_H4_CMD) {
		cmd_handle(buf);
	} else if (type == BT_HCI_H4_ACL) {
		acl_handle(buf);
		(void)atomic_inc(&acl_pending);
		(void)k_work_submit_to_queue(&ctlr_work_q, &completed_work);
	} else {
		/* No other packet type is sent to this controller */
	}

	net_buf_unref(buf);

	return 0;
}

static DEVICE_API(bt_hci, driver_api) = {
	.open = driver_open,
	.close = driver_close,
	.send = driver_send,
};

#define TEST_DEVICE_INIT(inst)                                                                     \
	static struct bt_hci_driver_data driver_data_##inst = {0};                                 \
	static const struct bt_hci_driver_config driver_config_##inst =                            \
		BT_DT_HCI_DRIVER_CONFIG_INST_GET(inst);                                            \
	DEVICE_DT_INST_DEFINE(inst, NULL, NULL, &driver_data_##inst, &driver_config_##inst,        \
			      POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEVICE, &driver_api)

DT_INST_FOREACH_STATUS_OKAY(TEST_DEVICE_INIT)

static struct bt_conn *test_conn;
static struct bt_l2cap_br_chan test_chan;
static atomic_t chan_connected;
static atomic_t chan_disconnected;

/* Give an HCI event to the host from the calling thread */
static void evt_send(uint8_t evt, const void *params, uint8_t len)
{
	struct net_buf *buf;

	buf = bt_buf_get_evt(evt, false, K_FOREVER);
	evt_create(buf, evt, len);
	(void)net_buf_add_mem(buf, params, len);
	bt_hci_recv(hci_dev(), buf);
}

/* Give a signaling packet of the peer to the host from the calling thread */
static void sig_recv(uint8_t code, uint8_t ident, const void *data, uint16_t len)
{
	bt_hci_recv(hci_dev(), sig_create(code, ident, data, len));
}

static void chan_connected_cb(struct bt_l2cap_chan *chan)
{
	ARG_UNUSED(chan);

	(void)atomic_inc(&chan_connected);
}

static void chan_disconnected_cb(struct bt_l2cap_chan *chan)
{
	ARG_UNUSED(chan);

	(void)atomic_inc(&chan_disconnected);
}

static int chan_recv(struct bt_l2cap_chan *chan, struct net_buf *buf)
{
	ARGS_UNUSED(chan, buf);

	return 0;
}

static const struct bt_l2cap_chan_ops chan_ops = {
	.connected = chan_connected_cb,
	.disconnected = chan_disconnected_cb,
	.recv = chan_recv,
};

/* Wait until the peer holds the Connection Request of the test channel */
static void conn_req_expect(void)
{
	zassert_true(WAIT_FOR(atomic_get(&conn_reqs) == 1, WAIT_US, (void)k_msleep(1)),
		     "No Connection Request");
}

static atomic_t workq_runs;

static void workq_probe_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	(void)atomic_inc(&workq_runs);
}

static K_WORK_DEFINE(workq_probe, workq_probe_handler);

/* Check that the Bluetooth workqueue still runs work */
static void workq_alive_expect(void)
{
	atomic_val_t runs = atomic_get(&workq_runs);

	zassert_true(bt_work_submit(&workq_probe) >= 0, "Submitting failed");
	zassert_true(WAIT_FOR(atomic_get(&workq_runs) > runs, WAIT_US, (void)k_msleep(1)),
		     "Bluetooth workqueue stuck");
}

/* Check that the channel was closed locally right away */
static void local_close_expect(void)
{
	zassert_true(WAIT_FOR(test_chan.state == BT_L2CAP_DISCONNECTED, LOCAL_CLOSE_US,
			      (void)k_msleep(1)),
		     "Channel %s after disconnect", bt_l2cap_chan_state_str(test_chan.state));
	zassert_equal(atomic_get(&chan_disconnected), 1, "disconnected() not called once");
	zassert_equal(atomic_get(&chan_connected), 0, "Channel connected");
	zassert_equal(atomic_get(&disconn_reqs), 0, "Disconnection Request sent");
	workq_alive_expect();
}

static void *setup(void)
{
	k_work_queue_start(&ctlr_work_q, ctlr_work_q_stack,
			   K_THREAD_STACK_SIZEOF(ctlr_work_q_stack),
			   K_LOWEST_APPLICATION_THREAD_PRIO, NULL);

	zassert_ok(bt_enable(NULL), "Bluetooth init failed");

	return NULL;
}

/* Each test gets a new link, since some of them encrypt it */
static void before(void *f)
{
	static const bt_addr_t peer = {.val = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06}};
	struct bt_hci_evt_conn_complete evt = {
		.status = BT_HCI_ERR_SUCCESS,
		.handle = sys_cpu_to_le16(TEST_CONN_HANDLE),
		.link_type = BT_HCI_ACL,
	};

	ARG_UNUSED(f);

	(void)memset(&test_chan, 0, sizeof(test_chan));
	test_chan.chan.ops = &chan_ops;

	peer_conn_mode = PEER_CONN_ACCEPT;
	host_ident = 0U;
	host_cid = 0U;
	(void)atomic_set(&conn_reqs, 0);
	(void)atomic_set(&disconn_reqs, 0);
	(void)atomic_set(&info_rsps, 0);
	(void)atomic_set(&chan_connected, 0);
	(void)atomic_set(&chan_disconnected, 0);

	test_conn = bt_conn_create_br(&peer, BT_BR_CONN_PARAM_DEFAULT);
	zassert_not_null(test_conn, "Connecting failed");

	bt_addr_copy(&evt.bdaddr, &peer);
	evt_send(BT_HCI_EVT_CONN_COMPLETE, &evt, sizeof(evt));

	zassert_true(WAIT_FOR(test_conn->state == BT_CONN_CONNECTED, WAIT_US, (void)k_msleep(1)),
		     "No connection");
	/* The host asks for the features of the peer when connected */
	zassert_true(WAIT_FOR(atomic_get(&info_rsps) > 0, WAIT_US, (void)k_msleep(1)),
		     "No Information Request");
}

static void after(void *f)
{
	struct bt_hci_evt_disconn_complete evt = {
		.status = BT_HCI_ERR_SUCCESS,
		.handle = sys_cpu_to_le16(TEST_CONN_HANDLE),
		.reason = BT_HCI_ERR_REMOTE_USER_TERM_CONN,
	};

	ARG_UNUSED(f);

	evt_send(BT_HCI_EVT_DISCONN_COMPLETE, &evt, sizeof(evt));
	zassert_true(WAIT_FOR(test_conn->state == BT_CONN_DISCONNECTED, WAIT_US, (void)k_msleep(1)),
		     "Not disconnected");
	bt_conn_drop(&test_conn);
}

static void teardown(void *f)
{
	ARG_UNUSED(f);

	zassert_ok(bt_disable(), "Bluetooth disable failed");
}

ZTEST_SUITE(l2cap_br_disconn, NULL, setup, before, after, teardown);

/* A connected channel is disconnected with an L2CAP_DISCONNECTION_REQ */
static ZTEST(l2cap_br_disconn, test_disconnect_connected)
{
	zassert_ok(bt_l2cap_chan_connect(test_conn, &test_chan.chan, TEST_PSM));
	zassert_true(WAIT_FOR(test_chan.state == BT_L2CAP_CONNECTED, WAIT_US, (void)k_msleep(1)),
		     "Channel not connected");

	zassert_ok(bt_l2cap_chan_disconnect(&test_chan.chan));
	zassert_true(WAIT_FOR(test_chan.state == BT_L2CAP_DISCONNECTED, WAIT_US, (void)k_msleep(1)),
		     "Channel not disconnected");
	zassert_equal(atomic_get(&disconn_reqs), 1, "No Disconnection Request");
	zassert_equal(atomic_get(&chan_disconnected), 1, "disconnected() not called once");
}

/* A channel whose Connection Request is not answered yet has no peer channel
 * to disconnect, so it is closed locally. A Connection Response that still
 * arrives is dropped.
 */
static ZTEST(l2cap_br_disconn, test_disconnect_unanswered)
{
	struct bt_l2cap_conn_rsp rsp = {
		.dcid = sys_cpu_to_le16(PEER_CID),
		.result = sys_cpu_to_le16(BT_L2CAP_BR_SUCCESS),
		.status = sys_cpu_to_le16(BT_L2CAP_CS_NO_INFO),
	};

	peer_conn_mode = PEER_CONN_HOLD;

	zassert_ok(bt_l2cap_chan_connect(test_conn, &test_chan.chan, TEST_PSM));
	conn_req_expect();

	zassert_ok(bt_l2cap_chan_disconnect(&test_chan.chan));
	local_close_expect();

	rsp.scid = sys_cpu_to_le16(host_cid);
	sig_send(BT_L2CAP_CONN_RSP, host_ident, &rsp, sizeof(rsp));
	/* Nothing to wait for: give the host time to handle the response */
	(void)k_msleep(50);
	zassert_equal(test_chan.state, BT_L2CAP_DISCONNECTED, "Channel %s",
		      bt_l2cap_chan_state_str(test_chan.state));
	zassert_equal(atomic_get(&chan_connected), 0, "Channel connected");
}

/* The Connection Response is already queued when the channel is closed
 * locally, ahead of the RTX work that releases the channel. It must not stop
 * the release and connect the channel.
 */
static ZTEST(l2cap_br_disconn, test_disconnect_rsp_queued)
{
	struct bt_l2cap_conn_rsp rsp = {
		.dcid = sys_cpu_to_le16(PEER_CID),
		.result = sys_cpu_to_le16(BT_L2CAP_BR_SUCCESS),
		.status = sys_cpu_to_le16(BT_L2CAP_CS_NO_INFO),
	};

	peer_conn_mode = PEER_CONN_HOLD;

	zassert_ok(bt_l2cap_chan_connect(test_conn, &test_chan.chan, TEST_PSM));
	conn_req_expect();

	rsp.scid = sys_cpu_to_le16(host_cid);

	/* Neither the RX work nor the RTX work runs until both are queued */
	k_sched_lock();
	sig_recv(BT_L2CAP_CONN_RSP, host_ident, &rsp, sizeof(rsp));
	zassert_ok(bt_l2cap_chan_disconnect(&test_chan.chan));
	k_sched_unlock();

	local_close_expect();
}

/* The channel waits for security before sending the Connection Request, and
 * the Encryption Change is already queued when the channel is closed locally.
 * The end of the security procedure must not send the Connection Request.
 */
static ZTEST(l2cap_br_disconn, test_disconnect_security_pending)
{
	struct bt_hci_evt_encrypt_change enc = {
		.status = BT_HCI_ERR_SUCCESS,
		.handle = sys_cpu_to_le16(TEST_CONN_HANDLE),
		.encrypt = 0x01U,
	};

	peer_conn_mode = PEER_CONN_HOLD;
	test_chan.required_sec_level = BT_SECURITY_L2;

	zassert_ok(bt_l2cap_chan_connect(test_conn, &test_chan.chan, TEST_PSM));
	zassert_equal(test_chan.state, BT_L2CAP_CONNECTING, "Channel %s",
		      bt_l2cap_chan_state_str(test_chan.state));
	/* Nothing to wait for: give the host time to send a request it should not */
	(void)k_msleep(20);
	zassert_equal(atomic_get(&conn_reqs), 0, "Connection Request sent before security");

	/* Neither the RX work nor the RTX work runs until both are queued */
	k_sched_lock();
	evt_send(BT_HCI_EVT_ENCRYPT_CHANGE, &enc, sizeof(enc));
	zassert_ok(bt_l2cap_chan_disconnect(&test_chan.chan));
	k_sched_unlock();

	local_close_expect();
	/* Nothing to wait for: give the host time to send a request it should not */
	(void)k_msleep(50);
	zassert_equal(atomic_get(&conn_reqs), 0, "Connection Request sent after disconnect");
}

/* A peer accepted the channel with a Destination CID of 0. Disconnecting the
 * channel during the configuration is not a local close: the RTX work then
 * runs once and the channel is released by the disconnection timeout.
 */
static ZTEST(l2cap_br_disconn, test_disconnect_config_zero_dcid)
{
	peer_conn_mode = PEER_CONN_ZERO_DCID;

	zassert_ok(bt_l2cap_chan_connect(test_conn, &test_chan.chan, TEST_PSM));
	zassert_true(WAIT_FOR(test_chan.state == BT_L2CAP_CONFIG, WAIT_US, (void)k_msleep(1)),
		     "Channel not in configuration");
	zassert_equal(test_chan.tx.cid, 0U, "Destination CID 0x%04x", test_chan.tx.cid);

	zassert_ok(bt_l2cap_chan_disconnect(&test_chan.chan));
	zassert_true(WAIT_FOR(test_chan.state == BT_L2CAP_DISCONNECTED, 3U * USEC_PER_SEC,
			      (void)k_msleep(10)),
		     "Channel not disconnected");
	zassert_equal(atomic_get(&chan_disconnected), 1, "disconnected() not called once");
}

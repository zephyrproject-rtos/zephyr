/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Silicon Laboratories Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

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
#include "host/l2cap_internal.h"
#include "host/smp.h"

#define DT_DRV_COMPAT zephyr_bt_hci_test

#define GENERIC_RP_SIZE 64U
#define LE_ACL_MAX_LEN  27U
#define HANDLE          0x0001U

/* Headers of an ACL packet from the controller, after its H:4 packet type */
#define ACL_HDR_OFFSET   1U
#define L2CAP_HDR_OFFSET (ACL_HDR_OFFSET + sizeof(struct bt_hci_acl_hdr))
#define SIG_HDR_OFFSET   (L2CAP_HDR_OFFSET + sizeof(struct bt_l2cap_hdr))

#define DATA        "data"
#define PSM         0x0080U
#define UNKNOWN_PSM 0x0081U
#define PEER_CID    0x0040U
#define PEER_IDENT  0x80U
#define LE_MIN_MTU  23U

/* How long to wait for a PDU that the Host is to send. It sends it without
 * simulated time passing, so this only bounds a failed wait.
 */
#define TX_TIMEOUT K_MSEC(100)

/* One SDU is sent at a time */
NET_BUF_POOL_FIXED_DEFINE(sdu_pool, 1, BT_L2CAP_SDU_CHAN_SEND_RESERVE + sizeof(DATA),
			  CONFIG_BT_CONN_TX_USER_DATA_SIZE, NULL);
/* The PDUs that the Host sent and the test has not taken yet: at most a signalling
 * response and the SDU, which are all that it has to send at once
 */
NET_BUF_POOL_FIXED_DEFINE(sent_pool, 2, LE_ACL_MAX_LEN, 0, NULL);

static struct bt_conn *conn;
static struct bt_l2cap_le_chan chan;

/* The L2CAP PDUs that the Host sent */
static K_FIFO_DEFINE(sent);

/* The controller has one ACL buffer, which it reports free again unless the
 * test holds it, as for a peer that does not acknowledge at the link layer.
 */
static atomic_t unreported;
static bool hold;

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
	rp->le_max_num = 1U;
}

static void le_read_supp_states(struct net_buf **evt, uint16_t opcode)
{
	struct bt_hci_rp_le_read_supp_states *rp;

	rp = cmd_complete(evt, sizeof(*rp), opcode);
	rp->status = BT_HCI_ERR_SUCCESS;
	(void)memset(rp->le_states, 0xFF, sizeof(rp->le_states));
}

static void cmd_handle(const struct device *dev, struct net_buf *cmd)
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

	bt_hci_recv(dev, evt);
}

static void completed_handler(struct k_work *work)
{
	const struct device *dev = DEVICE_DT_GET(DT_DRV_INST(0));
	struct bt_hci_evt_num_completed_packets *ev;
	struct bt_hci_handle_count *hc;
	struct net_buf *evt;
	atomic_val_t count;

	ARG_UNUSED(work);

	count = atomic_clear(&unreported);
	if (count == 0) {
		return;
	}

	evt = bt_buf_get_evt(BT_HCI_EVT_NUM_COMPLETED_PACKETS, false, K_FOREVER);
	evt_create(evt, BT_HCI_EVT_NUM_COMPLETED_PACKETS, sizeof(*ev) + sizeof(*hc));
	ev = net_buf_add(evt, sizeof(*ev));
	ev->num_handles = 1U;
	hc = net_buf_add(evt, sizeof(*hc));
	hc->handle = sys_cpu_to_le16(HANDLE);
	hc->count = sys_cpu_to_le16((uint16_t)count);

	bt_hci_recv(dev, evt);
}

static K_WORK_DEFINE(completed_work, completed_handler);

static void release(void)
{
	hold = false;
	zassert_true(k_work_submit(&completed_work) >= 0);
}

static void acl_handle(struct net_buf *acl)
{
	struct bt_hci_acl_hdr *hdr;
	struct net_buf *pdu;

	/* Every PDU fits a single ACL packet */
	hdr = net_buf_pull_mem(acl, sizeof(*hdr));
	zassert_equal(bt_acl_handle(sys_le16_to_cpu(hdr->handle)), HANDLE);

	pdu = net_buf_alloc(&sent_pool, K_NO_WAIT);
	zassert_not_null(pdu);
	(void)net_buf_add_mem(pdu, acl->data, acl->len);
	k_fifo_put(&sent, pdu);

	(void)atomic_inc(&unreported);
	if (!hold) {
		zassert_true(k_work_submit(&completed_work) >= 0);
	}
}

static int driver_open(const struct device *dev)
{
	ARG_UNUSED(dev);

	return 0;
}

static int driver_send(const struct device *dev, struct net_buf *buf)
{
	uint8_t type = net_buf_pull_u8(buf);

	if (type == BT_HCI_H4_CMD) {
		cmd_handle(dev, buf);
	} else if (type == BT_HCI_H4_ACL) {
		acl_handle(buf);
	}

	net_buf_unref(buf);

	return 0;
}

static DEVICE_API(bt_hci, driver_api) = {
	.open = driver_open,
	.send = driver_send,
};

#define TEST_DEVICE_INIT(inst)                                                                     \
	static struct bt_hci_driver_data driver_data_##inst = {0};                                 \
	static const struct bt_hci_driver_config driver_config_##inst =                            \
		BT_DT_HCI_DRIVER_CONFIG_INST_GET(inst);                                            \
	DEVICE_DT_INST_DEFINE(inst, NULL, NULL, &driver_data_##inst, &driver_config_##inst,        \
			      POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEVICE, &driver_api)

DT_INST_FOREACH_STATUS_OKAY(TEST_DEVICE_INIT)

/* The next L2CAP PDU that the Host sent, with its header pulled */
static struct net_buf *tx(uint16_t cid)
{
	struct bt_l2cap_hdr *hdr;
	struct net_buf *buf;

	buf = k_fifo_get(&sent, TX_TIMEOUT);
	zassert_not_null(buf, "Nothing sent");

	hdr = net_buf_pull_mem(buf, sizeof(*hdr));
	zassert_equal(sys_le16_to_cpu(hdr->cid), cid, "cid 0x%04x", sys_le16_to_cpu(hdr->cid));

	return buf;
}

/* The next PDU must be a signalling command with the given code. Returns its
 * identifier.
 */
static uint8_t tx_sig(uint8_t code)
{
	struct bt_l2cap_sig_hdr *sig;
	struct net_buf *buf;
	uint8_t ident;

	buf = tx(BT_L2CAP_CID_LE_SIG);

	sig = net_buf_pull_mem(buf, sizeof(*sig));
	zassert_equal(sig->code, code, "code 0x%02x", sig->code);
	ident = sig->ident;

	net_buf_unref(buf);

	return ident;
}

static struct net_buf *sig_cmd(uint8_t code, uint8_t ident)
{
	struct bt_l2cap_sig_hdr *sig;
	struct net_buf *buf;

	buf = bt_buf_get_rx(BT_BUF_ACL_IN, K_FOREVER);
	(void)net_buf_add(buf, sizeof(struct bt_hci_acl_hdr) + sizeof(struct bt_l2cap_hdr));

	sig = net_buf_add(buf, sizeof(*sig));
	sig->code = code;
	sig->ident = ident;

	return buf;
}

/* Deliver the PDU, whose payload starts at SIG_HDR_OFFSET, and let the Host
 * handle it, which takes no simulated time
 */
static void recv_pdu(struct net_buf *buf, uint16_t cid)
{
	struct bt_hci_acl_hdr *acl = (void *)&buf->data[ACL_HDR_OFFSET];
	struct bt_l2cap_hdr *hdr = (void *)&buf->data[L2CAP_HDR_OFFSET];

	hdr->len = sys_cpu_to_le16(buf->len - SIG_HDR_OFFSET);
	hdr->cid = sys_cpu_to_le16(cid);
	acl->handle = sys_cpu_to_le16(bt_acl_handle_pack(HANDLE, BT_ACL_START));
	acl->len = sys_cpu_to_le16(buf->len - L2CAP_HDR_OFFSET);

	bt_hci_recv(DEVICE_DT_GET(DT_DRV_INST(0)), buf);
	(void)k_sleep(K_MSEC(1));
}

static void recv_sig(struct net_buf *buf)
{
	struct bt_l2cap_sig_hdr *sig = (void *)&buf->data[SIG_HDR_OFFSET];

	sig->len = sys_cpu_to_le16(buf->len - SIG_HDR_OFFSET - sizeof(*sig));
	recv_pdu(buf, BT_L2CAP_CID_LE_SIG);
}

static void recv_conn_req(uint8_t ident, uint16_t psm, uint16_t scid)
{
	struct net_buf *buf;

	buf = sig_cmd(BT_L2CAP_LE_CONN_REQ, ident);
	net_buf_add_le16(buf, psm);
	net_buf_add_le16(buf, scid);
	net_buf_add_le16(buf, LE_MIN_MTU);
	net_buf_add_le16(buf, LE_MIN_MTU);
	net_buf_add_le16(buf, 1U);
	recv_sig(buf);
}

/* A connection request for a PSM without a server, which the Host refuses */
static void recv_unknown_conn_req(uint8_t ident)
{
	recv_conn_req(ident, UNKNOWN_PSM, PEER_CID + 1U);
}

static int chan_recv(struct bt_l2cap_chan *ch, struct net_buf *buf)
{
	return 0;
}

static const struct bt_l2cap_chan_ops chan_ops = {
	.recv = chan_recv,
};

/* Connect a credit-based channel, to which the peer gives no credits */
static void chan_connect(struct bt_l2cap_le_chan *ch, const struct bt_l2cap_chan_ops *ops,
			 uint16_t peer_cid)
{
	struct net_buf *buf;
	uint8_t ident;

	ch->chan.ops = ops;
	ch->rx.mtu = LE_MIN_MTU;
	zassert_ok(bt_l2cap_chan_connect(conn, &ch->chan, PSM));

	ident = tx_sig(BT_L2CAP_LE_CONN_REQ);
	buf = sig_cmd(BT_L2CAP_LE_CONN_RSP, ident);
	net_buf_add_le16(buf, peer_cid);
	net_buf_add_le16(buf, LE_MIN_MTU);
	net_buf_add_le16(buf, LE_MIN_MTU);
	net_buf_add_le16(buf, 0U);
	net_buf_add_le16(buf, BT_L2CAP_LE_SUCCESS);
	recv_sig(buf);

	zassert_equal(ch->state, BT_L2CAP_CONNECTED);
	zassert_equal(atomic_get(&ch->tx.credits), 0);
}

static void *setup(void)
{
	static const bt_addr_le_t addr = {
		.type = BT_ADDR_LE_PUBLIC,
		.a = { .val = { 0x01, 0x02, 0x03, 0x04, 0x05, 0x06 } },
	};

	zassert_ok(bt_enable(NULL));

	/* As on Connection Complete */
	conn = bt_conn_add_le(BT_ID_DEFAULT, &addr);
	zassert_not_null(conn);
	conn->handle = HANDLE;
	conn->role = BT_HCI_ROLE_PERIPHERAL;
	bt_conn_set_state(conn, BT_CONN_CONNECTED);
	bt_l2cap_connected(conn);

	chan_connect(&chan, &chan_ops, PEER_CID);

	return NULL;
}

ZTEST_SUITE(host_l2cap_le_tx, NULL, setup, NULL, NULL, NULL);

/* A channel without credits does not hold up another channel of the connection */
static ZTEST(host_l2cap_le_tx, test_no_credits)
{
	struct net_buf *buf;

	/* A response takes the controller's buffer until release() */
	hold = true;
	recv_unknown_conn_req(PEER_IDENT);
	zassert_equal(tx_sig(BT_L2CAP_LE_CONN_RSP), PEER_IDENT);

	/* Queued meanwhile: an SDU on the channel without credits, and behind it
	 * a response on the signalling channel
	 */
	buf = net_buf_alloc(&sdu_pool, K_NO_WAIT);
	zassert_not_null(buf);
	net_buf_reserve(buf, BT_L2CAP_SDU_CHAN_SEND_RESERVE);
	(void)net_buf_add_mem(buf, DATA, strlen(DATA));
	zassert_ok(bt_l2cap_chan_send(&chan.chan, buf));

	recv_unknown_conn_req(PEER_IDENT + 1U);

	release();

	zassert_equal(tx_sig(BT_L2CAP_LE_CONN_RSP), PEER_IDENT + 1U);

	/* The SDU follows its credit */
	buf = sig_cmd(BT_L2CAP_LE_CREDITS, PEER_IDENT + 2U);
	net_buf_add_le16(buf, PEER_CID);
	net_buf_add_le16(buf, 1U);
	recv_sig(buf);

	/* A single K-frame: the SDU length, then the SDU */
	buf = tx(PEER_CID);
	zassert_equal(net_buf_pull_le16(buf), strlen(DATA));
	zassert_equal(buf->len, strlen(DATA));
	zassert_mem_equal(buf->data, DATA, strlen(DATA));
	net_buf_unref(buf);
}

/* Given by the status callback once the channel is out of credits */
static K_SEM_DEFINE(paused_sem, 0, 1);
/* What the status callback saw: the credits left and the command's result */
static atomic_val_t paused_credits;
static int paused_err;

/* Out of credits, wait for the Controller, as bt_conn_disconnect() does */
static void chan_status(struct bt_l2cap_chan *ch, atomic_t *status)
{
	if (atomic_test_bit(status, BT_L2CAP_STATUS_OUT)) {
		return;
	}

	paused_credits = atomic_get(&BT_L2CAP_LE_CHAN(ch)->tx.credits);
	paused_err = bt_hci_cmd_send_sync(BT_HCI_OP_READ_LOCAL_VERSION_INFO, NULL, NULL);
	k_sem_give(&paused_sem);
}

/* The status callback of a channel that runs out of credits may wait for the Controller */
static ZTEST(host_l2cap_le_tx, test_status_sync)
{
	static const struct bt_l2cap_chan_ops ops = {
		.recv = chan_recv,
		.status = chan_status,
	};
	static struct bt_l2cap_le_chan status_chan;
	/* Not a CID of the other test */
	const uint16_t peer_cid = PEER_CID + 2U;
	struct net_buf *buf;
	uint8_t ident;

	status_chan.chan.ops = &ops;
	status_chan.rx.mtu = LE_MIN_MTU;
	zassert_ok(bt_l2cap_chan_connect(conn, &status_chan.chan, PSM));

	/* Credit for one K-frame */
	ident = tx_sig(BT_L2CAP_LE_CONN_REQ);
	buf = sig_cmd(BT_L2CAP_LE_CONN_RSP, ident);
	net_buf_add_le16(buf, peer_cid);
	net_buf_add_le16(buf, LE_MIN_MTU);
	net_buf_add_le16(buf, LE_MIN_MTU);
	net_buf_add_le16(buf, 1U);
	net_buf_add_le16(buf, BT_L2CAP_LE_SUCCESS);
	recv_sig(buf);
	zassert_equal(status_chan.state, BT_L2CAP_CONNECTED);

	buf = net_buf_alloc(&sdu_pool, K_NO_WAIT);
	zassert_not_null(buf);
	net_buf_reserve(buf, BT_L2CAP_SDU_CHAN_SEND_RESERVE);
	(void)net_buf_add_mem(buf, DATA, strlen(DATA));
	zassert_ok(bt_l2cap_chan_send(&status_chan.chan, buf));

	zassert_ok(k_sem_take(&paused_sem, TX_TIMEOUT), "The status callback did not return");
	zassert_equal(paused_credits, 0);
	zassert_ok(paused_err);

	buf = tx(peer_cid);
	zassert_equal(net_buf_pull_le16(buf), strlen(DATA));
	zassert_mem_equal(buf->data, DATA, strlen(DATA));
	net_buf_unref(buf);
}

/* Nothing else may follow what a test expected the Host to send */
static void tx_none(void)
{
	zassert_is_null(k_fifo_get(&sent, TX_TIMEOUT), "Unexpected PDU");
}

/* The next PDU must be a Disconnection Request, which the peer accepts. Returns
 * the destination CID of the request.
 */
static uint16_t disconn_accept(void)
{
	struct bt_l2cap_disconn_req *req;
	struct bt_l2cap_sig_hdr *sig;
	uint16_t dcid, scid;
	struct net_buf *buf;
	uint8_t ident;

	buf = tx(BT_L2CAP_CID_LE_SIG);
	sig = net_buf_pull_mem(buf, sizeof(*sig));
	zassert_equal(sig->code, BT_L2CAP_DISCONN_REQ, "code 0x%02x", sig->code);
	ident = sig->ident;
	req = net_buf_pull_mem(buf, sizeof(*req));
	dcid = sys_le16_to_cpu(req->dcid);
	scid = sys_le16_to_cpu(req->scid);
	net_buf_unref(buf);

	buf = sig_cmd(BT_L2CAP_DISCONN_RSP, ident);
	net_buf_add_le16(buf, dcid);
	net_buf_add_le16(buf, scid);
	recv_sig(buf);

	return dcid;
}

/* A channel is disconnected while the Disconnection Request of another one waits
 * for the controller
 */
static ZTEST(host_l2cap_le_tx, test_disconnect_two)
{
	static struct bt_l2cap_le_chan chans[2];
	/* Not CIDs of the other tests */
	const uint16_t peer_cid = PEER_CID + 3U;

	ARRAY_FOR_EACH(chans, i) {
		chan_connect(&chans[i], &chan_ops, peer_cid + i);
	}

	/* A response takes the controller's buffer until release() */
	hold = true;
	recv_unknown_conn_req(PEER_IDENT + 3U);
	zassert_equal(tx_sig(BT_L2CAP_LE_CONN_RSP), PEER_IDENT + 3U);

	ARRAY_FOR_EACH(chans, i) {
		zassert_ok(bt_l2cap_chan_disconnect(&chans[i].chan));
	}

	release();

	ARRAY_FOR_EACH(chans, i) {
		zassert_equal(disconn_accept(), peer_cid + i);
		zassert_equal(chans[i].state, BT_L2CAP_DISCONNECTED);
	}

	tx_none();
}

/* A channel that waits for a security procedure, and what its callbacks saw */
struct sec_chan {
	struct bt_l2cap_le_chan le;
	bool released;
	/* A callback came after the released callback */
	bool used_after_release;
};

static void sec_chan_encrypt_change(struct bt_l2cap_chan *ch, uint8_t hci_status)
{
	struct sec_chan *sec = CONTAINER_OF(ch, struct sec_chan, le.chan);

	ARG_UNUSED(hci_status);

	sec->used_after_release = sec->released;
}

static void sec_chan_released(struct bt_l2cap_chan *ch)
{
	struct sec_chan *sec = CONTAINER_OF(ch, struct sec_chan, le.chan);

	sec->released = true;
}

static const struct bt_l2cap_chan_ops sec_chan_ops = {
	.recv = chan_recv,
	.encrypt_change = sec_chan_encrypt_change,
	.released = sec_chan_released,
};

/* The next PDU must be a Security Request, which the peer answers with Pairing Failed */
static void pairing_refuse(uint8_t reason)
{
	struct net_buf *buf;

	buf = tx(BT_L2CAP_CID_SMP);
	zassert_equal(net_buf_pull_u8(buf), BT_SMP_CMD_SECURITY_REQUEST);
	net_buf_drop(&buf);

	buf = bt_buf_get_rx(BT_BUF_ACL_IN, K_FOREVER);
	(void)net_buf_add(buf, sizeof(struct bt_hci_acl_hdr) + sizeof(struct bt_l2cap_hdr));
	(void)net_buf_add_u8(buf, BT_SMP_CMD_PAIRING_FAIL);
	(void)net_buf_add_u8(buf, reason);
	recv_pdu(buf, BT_L2CAP_CID_SMP);
}

/* A channel that needs a higher security level is released when the pairing
 * fails, and gets no callback after that
 */
static ZTEST(host_l2cap_le_tx, test_security_fail)
{
	static struct sec_chan sec;

	sec.le.chan.ops = &sec_chan_ops;
	sec.le.rx.mtu = LE_MIN_MTU;
	sec.le.required_sec_level = BT_SECURITY_L2;
	zassert_ok(bt_l2cap_chan_connect(conn, &sec.le.chan, PSM));

	pairing_refuse(BT_SMP_ERR_PAIRING_NOTSUPP);

	zassert_true(sec.released);
	zassert_false(sec.used_after_release);

	tx_none();
}

/* Every channel of an enhanced credit based connection request, which the peer
 * refused for insufficient authentication, is released when the pairing fails
 */
static ZTEST(host_l2cap_le_tx, test_security_fail_ecred)
{
	static struct sec_chan secs[2];
	struct bt_l2cap_chan *chans[ARRAY_SIZE(secs) + 1] = {NULL};
	struct net_buf *buf;
	uint8_t ident;

	ARRAY_FOR_EACH(secs, i) {
		secs[i].le.chan.ops = &sec_chan_ops;
		chans[i] = &secs[i].le.chan;
	}

	zassert_ok(bt_l2cap_ecred_chan_connect(conn, chans, PSM));
	ident = tx_sig(BT_L2CAP_ECRED_CONN_REQ);

	buf = sig_cmd(BT_L2CAP_ECRED_CONN_RSP, ident);
	net_buf_add_le16(buf, BT_L2CAP_ECRED_MIN_MTU);
	net_buf_add_le16(buf, BT_L2CAP_ECRED_MIN_MPS);
	net_buf_add_le16(buf, 0U);
	net_buf_add_le16(buf, BT_L2CAP_LE_ERR_AUTHENTICATION);
	ARRAY_FOR_EACH(secs, i) {
		net_buf_add_le16(buf, 0U);
	}
	recv_sig(buf);

	pairing_refuse(BT_SMP_ERR_PAIRING_NOTSUPP);

	ARRAY_FOR_EACH(secs, i) {
		zassert_true(secs[i].released, "Channel %zu", i);
		zassert_false(secs[i].used_after_release, "Channel %zu", i);
	}

	tx_none();
}

static enum bt_security_err security_err;

static void security_changed(struct bt_conn *c, bt_security_t level, enum bt_security_err err)
{
	ARGS_UNUSED(c, level);

	security_err = err;
}

/* A peer that is busy does not allow pairing for now */
static ZTEST(host_l2cap_le_tx, test_security_busy)
{
	static struct bt_conn_cb cb = {
		.security_changed = security_changed,
	};

	zassert_ok(bt_conn_cb_register(&cb));
	zassert_ok(bt_conn_set_security(conn, BT_SECURITY_L2));

	pairing_refuse(BT_SMP_ERR_BUSY);

	zexpect_equal(security_err, BT_SECURITY_ERR_PAIR_NOT_ALLOWED);
	zassert_ok(bt_conn_cb_unregister(&cb));

	tx_none();
}

/* A Pairing Failed with reason zero, which has no meaning, fails the pairing for an unspecified
 * reason
 */
static ZTEST(host_l2cap_le_tx, test_security_fail_reason_zero)
{
	static struct bt_conn_cb cb = {
		.security_changed = security_changed,
	};

	security_err = BT_SECURITY_ERR_SUCCESS;

	zassert_ok(bt_conn_cb_register(&cb));
	zassert_ok(bt_conn_set_security(conn, BT_SECURITY_L2));

	pairing_refuse(0U);

	zexpect_equal(security_err, BT_SECURITY_ERR_UNSPECIFIED);
	zassert_ok(bt_conn_cb_unregister(&cb));

	tx_none();
}

/* A channel that waits for a response to a request of its own keeps the request
 * and its timer when its Disconnection Request finds no buffer
 */
static ZTEST(host_l2cap_le_tx, test_disconnect_reconf_pending)
{
	static struct bt_l2cap_le_chan chans[2];
	struct bt_l2cap_chan *reconf[] = { &chans[1].chan, NULL };
	/* Not CIDs of the other tests */
	const uint16_t peer_cid = PEER_CID + 7U;
	struct net_buf *buf;
	uint8_t ident;

	ARRAY_FOR_EACH(chans, i) {
		chan_connect(&chans[i], &chan_ops, peer_cid + i);
	}

	zassert_ok(bt_l2cap_ecred_chan_reconfigure(reconf, LE_MIN_MTU));
	ident = tx_sig(BT_L2CAP_ECRED_RECONF_REQ);

	/* The Disconnection Request of the first channel waits for the controller */
	hold = true;
	recv_unknown_conn_req(PEER_IDENT + 5U);
	zassert_equal(tx_sig(BT_L2CAP_LE_CONN_RSP), PEER_IDENT + 5U);
	zassert_ok(bt_l2cap_chan_disconnect(&chans[0].chan));

	zassert_equal(bt_l2cap_chan_disconnect(&chans[1].chan), -ENOMEM);
	zassert_equal(chans[1].state, BT_L2CAP_CONNECTED);
	zassert_true(k_work_delayable_is_pending(&chans[1].rtx_work));

	release();
	zassert_equal(disconn_accept(), peer_cid);

	buf = sig_cmd(BT_L2CAP_ECRED_RECONF_RSP, ident);
	net_buf_add_le16(buf, BT_L2CAP_RECONF_SUCCESS);
	recv_sig(buf);

	zassert_ok(bt_l2cap_chan_disconnect(&chans[1].chan));
	zassert_equal(disconn_accept(), peer_cid + 1U);
	zassert_equal(chans[1].state, BT_L2CAP_DISCONNECTED);

	tx_none();
}

/* The pool that the Host allocates its signalling PDUs from, while a test holds all of it */
static struct net_buf *host_pdus[CONFIG_BT_L2CAP_TX_BUF_COUNT];

static void host_pdus_take(void)
{
	ARRAY_FOR_EACH(host_pdus, i) {
		host_pdus[i] = bt_conn_create_pdu_timeout(NULL, 0, K_NO_WAIT);
		zassert_not_null(host_pdus[i]);
	}
}

/* Also gives the rest of the pool, after a test gave some of it back */
static void host_pdus_give(void)
{
	ARRAY_FOR_EACH(host_pdus, i) {
		net_buf_drop(&host_pdus[i]);
	}
}

/* The SDU that test_credits_no_buf receives */
NET_BUF_POOL_FIXED_DEFINE(rx_sdu_pool, 1, LE_MIN_MTU, sizeof(uint16_t), NULL);

static struct net_buf *chan_alloc_buf(struct bt_l2cap_chan *ch)
{
	return net_buf_alloc(&rx_sdu_pool, K_NO_WAIT);
}

/* What the disconnection by chan_shutdown_disconnect() returned */
static int shutdown_disconnect_err;

/* As an application may react to the shutdown */
static void chan_shutdown_disconnect(struct bt_l2cap_chan *ch, atomic_t *status)
{
	if (atomic_test_bit(status, BT_L2CAP_STATUS_SHUTDOWN)) {
		shutdown_disconnect_err = bt_l2cap_chan_disconnect(ch);
	}
}

/* A channel that cannot give the peer credits for the rest of an SDU is
 * disconnected, once also when its status callback disconnects it as well
 */
static ZTEST(host_l2cap_le_tx, test_credits_no_buf)
{
	static const struct bt_l2cap_chan_ops ops = {
		.alloc_buf = chan_alloc_buf,
		.recv = chan_recv,
		.status = chan_shutdown_disconnect,
	};
	static struct bt_l2cap_le_chan sdu_chan;
	/* Not a CID of the other tests */
	const uint16_t peer_cid = PEER_CID + 5U;
	struct net_buf *buf;

	chan_connect(&sdu_chan, &ops, peer_cid);

	/* No buffer is left for an LE Flow Control Credit packet */
	host_pdus_take();

	/* The first K-frame of an SDU that needs more */
	buf = bt_buf_get_rx(BT_BUF_ACL_IN, K_FOREVER);
	(void)net_buf_add(buf, sizeof(struct bt_hci_acl_hdr) + sizeof(struct bt_l2cap_hdr));
	net_buf_add_le16(buf, LE_MIN_MTU);
	(void)net_buf_add_mem(buf, DATA, strlen(DATA));
	recv_pdu(buf, sdu_chan.rx.cid);

	/* Until the Host gives up waiting for a buffer for the credits */
	(void)k_sleep(BT_L2CAP_RTX_TIMEOUT);

	/* The request sent first still holds the disconnect buffer */
	zassert_equal(shutdown_disconnect_err, -ENOMEM);
	zassert_equal(disconn_accept(), peer_cid);
	zassert_equal(sdu_chan.state, BT_L2CAP_DISCONNECTED);

	host_pdus_give();
	tx_none();
}

static K_SEM_DEFINE(released_sem, 0, 1);

static void chan_disconnected(struct bt_l2cap_chan *ch)
{
	k_sem_give(&released_sem);
}

/* A channel whose peer requests the disconnection is released also when the
 * Host has no buffer for the response
 */
static ZTEST(host_l2cap_le_tx, test_disconn_rsp_no_buf)
{
	static const struct bt_l2cap_chan_ops ops = {
		.recv = chan_recv,
		.disconnected = chan_disconnected,
	};
	static struct bt_l2cap_le_chan peer_chan;
	/* Not a CID of the other tests */
	const uint16_t peer_cid = PEER_CID + 6U;
	struct net_buf *buf;

	chan_connect(&peer_chan, &ops, peer_cid);

	host_pdus_take();

	buf = sig_cmd(BT_L2CAP_DISCONN_REQ, PEER_IDENT + 4U);
	net_buf_add_le16(buf, peer_chan.rx.cid);
	net_buf_add_le16(buf, peer_cid);
	recv_sig(buf);

	/* Until the Host gives up waiting for a buffer for the response */
	(void)k_sleep(BT_L2CAP_RTX_TIMEOUT);
	zassert_ok(k_sem_take(&released_sem, K_NO_WAIT), "The channel was not released");
	zassert_equal(peer_chan.state, BT_L2CAP_DISCONNECTED);

	host_pdus_give();
	tx_none();
}

/* The SDU that chan_recv_hold() keeps for the application to complete */
static struct net_buf *held_sdu;

static int chan_recv_hold(struct bt_l2cap_chan *ch, struct net_buf *buf)
{
	held_sdu = buf;

	return -EINPROGRESS;
}

/* A single K-frame, which takes the only credit of the peer */
static void recv_held_sdu(const struct bt_l2cap_le_chan *ch)
{
	struct net_buf *buf;

	buf = bt_buf_get_rx(BT_BUF_ACL_IN, K_FOREVER);
	(void)net_buf_add(buf, sizeof(struct bt_hci_acl_hdr) + sizeof(struct bt_l2cap_hdr));
	net_buf_add_le16(buf, strlen(DATA));
	(void)net_buf_add_mem(buf, DATA, strlen(DATA));
	recv_pdu(buf, ch->rx.cid);
	zassert_not_null(held_sdu, "The SDU was not received");
}

/* As an application completes an SDU on a thread of its own */
static void recv_complete_entry(void *p1, void *p2, void *p3)
{
	int *err = p3;

	*err = bt_l2cap_chan_recv_complete(p1, p2);
}

/* Completes the held SDU on a thread of its own, which runs until it waits for
 * a buffer for the credits, all of which the caller has taken. The thread runs
 * above the priority of this one, so that the yield lets it run until then, and
 * below the Bluetooth RX workqueue, which a free buffer goes to first.
 */
static struct k_thread *recv_complete_start(struct bt_l2cap_chan *ch, int *err)
{
	static K_THREAD_STACK_DEFINE(app_stack, 1024 + CONFIG_TEST_EXTRA_STACK_SIZE);
	static struct k_thread app_thread;

	(void)k_thread_create(&app_thread, app_stack, K_THREAD_STACK_SIZEOF(app_stack),
			      recv_complete_entry, ch, net_buf_take(&held_sdu), err,
			      K_PRIO_COOP(CONFIG_BT_RX_PRIO + 1), 0, K_NO_WAIT);
	k_yield();

	return &app_thread;
}

static K_SEM_DEFINE(shutdown_sem, 0, 1);

static void chan_status_shutdown(struct bt_l2cap_chan *ch, atomic_t *status)
{
	if (atomic_test_bit(status, BT_L2CAP_STATUS_SHUTDOWN)) {
		k_sem_give(&shutdown_sem);
	}
}

/* A channel whose credits from an application thread find no buffer is
 * disconnected, and its shutdown is reported
 */
static ZTEST(host_l2cap_le_tx, test_recv_complete_no_buf)
{
	static const struct bt_l2cap_chan_ops ops = {
		.recv = chan_recv_hold,
		.status = chan_status_shutdown,
	};
	static struct bt_l2cap_le_chan app_chan;
	/* Not a CID of the other tests */
	const uint16_t peer_cid = PEER_CID + 11U;
	struct k_thread *app_thread;
	int app_err = -EINPROGRESS;

	chan_connect(&app_chan, &ops, peer_cid);
	recv_held_sdu(&app_chan);
	host_pdus_take();

	app_thread = recv_complete_start(&app_chan.chan, &app_err);

	/* After BT_L2CAP_RTX_TIMEOUT */
	zassert_ok(k_thread_join(app_thread, K_FOREVER), "Joining the application thread failed");
	zassert_ok(app_err, "bt_l2cap_chan_recv_complete() failed (err %d)", app_err);
	zassert_ok(k_sem_take(&shutdown_sem, TX_TIMEOUT), "The shutdown was not reported");
	zassert_equal(disconn_accept(), peer_cid);
	zassert_equal(app_chan.state, BT_L2CAP_DISCONNECTED);

	host_pdus_give();
	tx_none();
}

/* The channel as chan_released() found it, and whether the status callback ran
 * after that
 */
static struct bt_l2cap_le_chan released_chan;
static bool chan_is_released;
static bool status_after_release;

static void chan_status_released(struct bt_l2cap_chan *ch, atomic_t *status)
{
	if (chan_is_released) {
		status_after_release = true;
	}
}

static void chan_released(struct bt_l2cap_chan *ch)
{
	released_chan = *BT_L2CAP_LE_CHAN(ch);
	chan_is_released = true;
}

/* While an application thread waits in bt_l2cap_chan_recv_complete() for a
 * buffer for the credits, the peer disconnects the channel. The Bluetooth RX
 * workqueue gets the first buffer given back, for its Disconnection Response,
 * and releases the channel. The application thread gets the second buffer, if
 * one is given back, or none. Uses the identifiers ident and ident + 1.
 */
static void recv_complete_released(uint16_t peer_cid, uint8_t ident, size_t bufs_back)
{
	static const struct bt_l2cap_chan_ops ops = {
		.recv = chan_recv_hold,
		.status = chan_status_released,
		.released = chan_released,
	};
	static struct bt_l2cap_le_chan app_chan;
	struct k_thread *app_thread;
	int app_err = -EINPROGRESS;
	struct net_buf *buf;

	(void)memset(&app_chan, 0, sizeof(app_chan));
	chan_is_released = false;
	status_after_release = false;
	chan_connect(&app_chan, &ops, peer_cid);
	recv_held_sdu(&app_chan);

	/* A response takes the controller's buffer until release(): the
	 * Disconnection Response then keeps its buffer in the Host
	 */
	hold = true;
	recv_unknown_conn_req(ident);
	zassert_equal(tx_sig(BT_L2CAP_LE_CONN_RSP), ident);

	host_pdus_take();

	app_thread = recv_complete_start(&app_chan.chan, &app_err);

	buf = sig_cmd(BT_L2CAP_DISCONN_REQ, ident + 1U);
	net_buf_add_le16(buf, app_chan.rx.cid);
	net_buf_add_le16(buf, peer_cid);
	recv_sig(buf);

	for (size_t i = 0U; i < bufs_back; i++) {
		net_buf_drop(&host_pdus[i]);
	}

	/* Without a buffer, after BT_L2CAP_RTX_TIMEOUT */
	zassert_ok(k_thread_join(app_thread, K_FOREVER), "Joining the application thread failed");
	zassert_true(chan_is_released, "The channel was not released");
	zassert_ok(app_err, "bt_l2cap_chan_recv_complete() failed (err %d)", app_err);
	zassert_false(status_after_release, "The status callback ran on the released channel");
	zassert_mem_equal(&app_chan, &released_chan, sizeof(app_chan),
			  "The released channel was written to");

	release();
	zassert_equal(tx_sig(BT_L2CAP_DISCONN_RSP), ident + 1U);

	host_pdus_give();
	tx_none();
}

/* Nothing is written into a channel released while its credits wait for a buffer */
static ZTEST(host_l2cap_le_tx, test_recv_complete_released)
{
	/* Not a CID or identifiers of the other tests */
	recv_complete_released(PEER_CID + 9U, PEER_IDENT + 6U, 2U);
}

/* A channel released while its credits wait in vain for a buffer is not shut down */
static ZTEST(host_l2cap_le_tx, test_recv_complete_released_no_buf)
{
	/* Not a CID or identifiers of the other tests */
	recv_complete_released(PEER_CID + 10U, PEER_IDENT + 8U, 1U);
}

/* The channel that reuse_accept() hands out */
static struct bt_l2cap_le_chan reused_chan;

static int reuse_accept(struct bt_conn *c, struct bt_l2cap_server *server,
			struct bt_l2cap_chan **ch)
{
	*ch = &reused_chan.chan;

	return 0;
}

/* A channel released while its credits wait for a buffer, and connected again
 * at once to a server that hands out the same channel object, gets nothing from
 * the earlier wait
 */
static ZTEST(host_l2cap_le_tx, test_recv_complete_reused)
{
	static const struct bt_l2cap_chan_ops ops = {
		.recv = chan_recv_hold,
	};
	/* Not a PSM, CID or identifiers of the other tests */
	static struct bt_l2cap_server server = {
		.psm = PSM + 2U,
		.accept = reuse_accept,
	};
	const uint16_t peer_cid = PEER_CID + 12U;
	const uint8_t ident = PEER_IDENT + 10U;
	struct k_thread *app_thread;
	int app_err = -EINPROGRESS;
	struct net_buf *buf;

	zassert_ok(bt_l2cap_server_register(&server));
	chan_connect(&reused_chan, &ops, peer_cid);
	recv_held_sdu(&reused_chan);

	/* A response takes the controller's buffer until release(): the
	 * responses below then keep their buffers in the Host
	 */
	hold = true;
	recv_unknown_conn_req(ident);
	zassert_equal(tx_sig(BT_L2CAP_LE_CONN_RSP), ident);

	host_pdus_take();

	app_thread = recv_complete_start(&reused_chan.chan, &app_err);

	buf = sig_cmd(BT_L2CAP_DISCONN_REQ, ident + 1U);
	net_buf_add_le16(buf, reused_chan.rx.cid);
	net_buf_add_le16(buf, peer_cid);
	recv_sig(buf);
	net_buf_drop(&host_pdus[0]);

	recv_conn_req(ident + 2U, server.psm, peer_cid);

	/* The Bluetooth RX workqueue takes the first for the Connection
	 * Response and connects the channel before the application thread
	 * runs with the second
	 */
	net_buf_drop(&host_pdus[1]);
	net_buf_drop(&host_pdus[2]);

	zassert_ok(k_thread_join(app_thread, K_FOREVER), "Joining the application thread failed");
	zassert_ok(app_err, "bt_l2cap_chan_recv_complete() failed (err %d)", app_err);
	zassert_equal(reused_chan.state, BT_L2CAP_CONNECTED);

	release();
	zassert_equal(tx_sig(BT_L2CAP_DISCONN_RSP), ident + 1U);
	zassert_equal(tx_sig(BT_L2CAP_LE_CONN_RSP), ident + 2U);
	tx_none();

	zassert_ok(bt_l2cap_chan_disconnect(&reused_chan.chan));
	zassert_equal(disconn_accept(), peer_cid);
	zassert_ok(bt_l2cap_server_unregister(&server));
	host_pdus_give();
	tx_none();
}

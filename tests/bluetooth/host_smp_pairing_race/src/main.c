/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Silicon Laboratories Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/bluetooth/addr.h>
#include <zephyr/bluetooth/att.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/buf.h>
#include <zephyr/bluetooth/byteorder.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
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

#include "host/att_internal.h"
#include "host/conn_internal.h"
#include "host/hci_core.h"
#include "host/keys.h"
#include "host/l2cap_internal.h"
#include "host/smp.h"

#define DT_DRV_COMPAT zephyr_bt_hci_test

#define GENERIC_RP_SIZE 64U
#define LE_ACL_MAX_LEN  27U
#define HANDLE          0x0001U

/* More than the HCI command pool holds, which has buffers of its own on top of
 * CONFIG_BT_BUF_CMD_TX_COUNT, such as those for Host Number Of Completed
 * Packets.
 */
#define HELD_CMDS_MAX 32U

/* How long to wait for the security starts and for the disconnection to
 * complete. They run with no simulated time passing, so this only bounds a
 * failed wait.
 */
#define RACE_TIMEOUT K_SECONDS(1)

/* A PSM in the dynamic range, which the peer never answers */
#define L2CAP_PSM 0x0080U

/* An attribute of the peer that needs encryption */
#define READ_HANDLE 0x0010U

static const bt_addr_le_t peer_addr = {
	.type = BT_ADDR_LE_PUBLIC,
	.a = { .val = { 0x01, 0x02, 0x03, 0x04, 0x05, 0x06 } },
};

static struct bt_conn *conn;

/* Count of SMP Pairing Request PDUs the Host has sent. */
static atomic_t pairing_reqs;

/* Count of SMP Security Request PDUs the Host has sent. */
static atomic_t security_reqs;

/* Count of SMP Pairing Response PDUs the Host has sent. */
static atomic_t pairing_rsps;

/* Count of LE Start Encryption commands the Host has sent. */
static atomic_t start_enc_cmds;

/* If set, the controller reports the Encryption Change right after its
 * response to LE Start Encryption, with the status in enc_change_status.
 */
static atomic_t enc_change_follows;
static atomic_t enc_change_status;

/* If set, the controller refuses LE Start Encryption */
static atomic_t start_enc_refused;

/* LE Credit Based Connection Requests that the Host sent, and given for each */
static atomic_t le_conn_reqs;
static K_SEM_DEFINE(le_conn_req_sem, 0, 1);

/* How many times the L2CAP channel of a case was released, and told of a change
 * of security
 */
static atomic_t chan_releases;
static atomic_t chan_encrypt_changes;

/* The controller reports its ACL buffers free again as they are used. */
static atomic_t unreported_cnt;

/* Pairing Failed PDUs that the Host sent */
static atomic_t pairing_fails;

/* Given for each Pairing Response or Pairing Failed that the Host sends */
static K_SEM_DEFINE(pairing_answer_sem, 0, 1);

/* Given for each HCI Disconnect command */
static K_SEM_DEFINE(disconnect_cmd_sem, 0, 1);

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

static void cmd_refused(struct net_buf **evt, uint16_t opcode)
{
	struct bt_hci_evt_cc_status *ccst;

	ccst = cmd_complete(evt, sizeof(*ccst), opcode);
	ccst->status = BT_HCI_ERR_CMD_DISALLOWED;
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

static void le_read_local_features(struct net_buf **evt, uint16_t opcode)
{
	struct bt_hci_rp_le_read_local_features *rp;

	rp = cmd_complete(evt, sizeof(*rp), opcode);
	rp->status = BT_HCI_ERR_SUCCESS;
	(void)memset(rp->features, 0, sizeof(rp->features));
	/* LE Encryption */
	rp->features[0] = BIT(0);
}

static void le_read_buffer_size(struct net_buf **evt, uint16_t opcode)
{
	struct bt_hci_rp_le_read_buffer_size *rp;

	rp = cmd_complete(evt, sizeof(*rp), opcode);
	rp->status = BT_HCI_ERR_SUCCESS;
	rp->le_max_len = sys_cpu_to_le16(LE_ACL_MAX_LEN);
	rp->le_max_num = CONFIG_BT_L2CAP_TX_BUF_COUNT;
}

static void le_read_supp_states(struct net_buf **evt, uint16_t opcode)
{
	struct bt_hci_rp_le_read_supp_states *rp;

	rp = cmd_complete(evt, sizeof(*rp), opcode);
	rp->status = BT_HCI_ERR_SUCCESS;
	(void)memset(rp->le_states, 0xFF, sizeof(rp->le_states));
}

static void encrypt_change(const struct device *dev, uint8_t status)
{
	struct bt_hci_evt_encrypt_change *ev;
	struct net_buf *evt;

	evt = bt_buf_get_evt(BT_HCI_EVT_ENCRYPT_CHANGE, false, K_FOREVER);
	evt_create(evt, BT_HCI_EVT_ENCRYPT_CHANGE, sizeof(*ev));
	ev = net_buf_add(evt, sizeof(*ev));
	ev->status = status;
	ev->handle = sys_cpu_to_le16(HANDLE);
	ev->encrypt = (status == BT_HCI_ERR_SUCCESS) ? 1U : 0U;

	(void)bt_hci_recv(dev, evt);
}

static void cmd_handle(const struct device *dev, struct net_buf *cmd)
{
	struct net_buf *evt = NULL;
	struct bt_hci_cmd_hdr *hdr;
	bool enc_change = false;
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
	case BT_HCI_OP_LE_READ_LOCAL_FEATURES:
		le_read_local_features(&evt, opcode);
		break;
	case BT_HCI_OP_LE_READ_BUFFER_SIZE:
		le_read_buffer_size(&evt, opcode);
		break;
	case BT_HCI_OP_LE_READ_SUPP_STATES:
		le_read_supp_states(&evt, opcode);
		break;
	case BT_HCI_OP_DISCONNECT:
		k_sem_give(&disconnect_cmd_sem);
		generic_success(&evt, opcode);
		break;
	case BT_HCI_OP_LE_START_ENCRYPTION:
		/* Unless asked for, the Encryption Change that would follow is
		 * never sent
		 */
		(void)atomic_inc(&start_enc_cmds);
		enc_change = atomic_get(&enc_change_follows) != 0;
		if (atomic_get(&start_enc_refused) != 0) {
			cmd_refused(&evt, opcode);
		} else {
			generic_success(&evt, opcode);
		}
		break;
	default:
		generic_success(&evt, opcode);
		break;
	}

	(void)bt_hci_recv(dev, evt);

	if (enc_change) {
		encrypt_change(dev, (uint8_t)atomic_get(&enc_change_status));
	}
}

static void report_completed(const struct device *dev)
{
	struct bt_hci_evt_num_completed_packets *ev;
	struct bt_hci_handle_count *hc;
	struct net_buf *evt;
	atomic_val_t count;

	count = atomic_clear(&unreported_cnt);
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

	(void)bt_hci_recv(dev, evt);
}

static void acl_handle(const struct device *dev, struct net_buf *acl)
{
	struct bt_hci_acl_hdr *acl_hdr;
	struct bt_l2cap_hdr *l2cap_hdr;

	acl_hdr = net_buf_pull_mem(acl, sizeof(*acl_hdr));
	ARG_UNUSED(acl_hdr);

	if (acl->len >= sizeof(*l2cap_hdr)) {
		l2cap_hdr = net_buf_pull_mem(acl, sizeof(*l2cap_hdr));

		if (sys_le16_to_cpu(l2cap_hdr->cid) == BT_L2CAP_CID_SMP && acl->len >= 1U) {
			if (acl->data[0] == BT_SMP_CMD_PAIRING_REQ) {
				(void)atomic_inc(&pairing_reqs);
			} else if (acl->data[0] == BT_SMP_CMD_SECURITY_REQUEST) {
				(void)atomic_inc(&security_reqs);
			} else if (acl->data[0] == BT_SMP_CMD_PAIRING_RSP) {
				(void)atomic_inc(&pairing_rsps);
				k_sem_give(&pairing_answer_sem);
			} else if (acl->data[0] == BT_SMP_CMD_PAIRING_FAIL) {
				(void)atomic_inc(&pairing_fails);
				k_sem_give(&pairing_answer_sem);
			} else {
				/* Not counted */
			}
		} else if ((sys_le16_to_cpu(l2cap_hdr->cid) == BT_L2CAP_CID_LE_SIG) &&
			   (acl->len >= 1U) && (acl->data[0] == BT_L2CAP_LE_CONN_REQ)) {
			(void)atomic_inc(&le_conn_reqs);
			k_sem_give(&le_conn_req_sem);
		} else {
			/* Not counted */
		}
	}

	(void)atomic_inc(&unreported_cnt);
	report_completed(dev);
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
		acl_handle(dev, buf);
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

static K_SEM_DEFINE(disconnected_sem, 0, 1);
static K_SEM_DEFINE(recycled_sem, 0, 1);

static void disconnected(struct bt_conn *disc_conn, uint8_t reason)
{
	ARG_UNUSED(disc_conn);
	ARG_UNUSED(reason);

	k_sem_give(&disconnected_sem);
}

static void recycled(void)
{
	k_sem_give(&recycled_sem);
}

BT_CONN_CB_DEFINE(conn_cb) = {
	.disconnected = disconnected,
	.recycled = recycled,
};

/* With a display the I/O capability is DisplayOnly, so security level 3 can
 * be reached; level 4 also needs Secure Connections.
 */
static void passkey_display(struct bt_conn *auth_conn, unsigned int passkey)
{
	ARG_UNUSED(auth_conn);
	ARG_UNUSED(passkey);
}

static void auth_cancel(struct bt_conn *auth_conn)
{
	ARG_UNUSED(auth_conn);
}

static const struct bt_conn_auth_cb auth_cb = {
	.passkey_display = passkey_display,
	.cancel = auth_cancel,
};

/* The buffers held to keep a pool empty while the starts run: the L2CAP TX
 * PDUs, to block in the allocation of the Pairing Request, and the HCI
 * commands, to block in the start of encryption.
 */
static struct net_buf *held_pdus[CONFIG_BT_L2CAP_TX_BUF_COUNT];
static size_t held_pdu_count;
static struct net_buf *held_cmds[HELD_CMDS_MAX];
static size_t held_cmd_count;

/* A bond with the peer, for the starts that encrypt with its LTK */
static struct bt_keys *bond;

/* A start of security at @c sec, or, if @c chan is set, the connection of
 * that L2CAP channel with @c sec as its required level, and then of @c chan2 if
 * that is set too
 */
struct start {
	bt_security_t sec;
	struct bt_l2cap_le_chan *chan;
	struct bt_l2cap_le_chan *chan2;
	int rc;
	struct k_sem done;
};

static struct start start1;
static struct start start2;

static K_THREAD_STACK_DEFINE(start1_stack, 2048);
static K_THREAD_STACK_DEFINE(start2_stack, 2048);
static K_THREAD_STACK_DEFINE(releaser_stack, 2048);
static struct k_thread start1_thread;
static struct k_thread start2_thread;
static struct k_thread releaser_thread;
static bool threads_created;

static void start_fn(void *p1, void *p2, void *p3)
{
	struct start *self = p1;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	if (self->chan != NULL) {
		self->chan->required_sec_level = self->sec;
		self->rc = bt_l2cap_chan_connect(conn, &self->chan->chan, L2CAP_PSM);
		if (self->rc == 0 && self->chan2 != NULL) {
			self->chan2->required_sec_level = self->sec;
			self->rc = bt_l2cap_chan_connect(conn, &self->chan2->chan, L2CAP_PSM);
		}
	} else {
		self->rc = bt_conn_set_security(conn, self->sec);
	}

	k_sem_give(&self->done);
}

/* A PDU from the peer on a fixed channel */
static void peer_pdu(uint16_t cid, const uint8_t *pdu, uint16_t len)
{
	struct bt_hci_acl_hdr *acl;
	struct bt_l2cap_hdr *l2cap;
	struct net_buf *buf;

	buf = bt_buf_get_rx(BT_BUF_ACL_IN, K_FOREVER);

	acl = net_buf_add(buf, sizeof(*acl));
	acl->handle = sys_cpu_to_le16(bt_acl_handle_pack(HANDLE, BT_ACL_START));
	acl->len = sys_cpu_to_le16(sizeof(*l2cap) + len);

	l2cap = net_buf_add(buf, sizeof(*l2cap));
	l2cap->len = sys_cpu_to_le16(len);
	l2cap->cid = sys_cpu_to_le16(cid);

	(void)net_buf_add_mem(buf, pdu, len);

	(void)bt_hci_recv(DEVICE_DT_GET(DT_DRV_INST(0)), buf);
}

/* An SMP PDU from the peer: its code and its parameters */
static void peer_smp_pdu(const uint8_t *pdu, uint16_t len)
{
	peer_pdu(BT_L2CAP_CID_SMP, pdu, len);
}

static void release_held(void)
{
	for (size_t i = 0; i < held_pdu_count; i++) {
		net_buf_unref(held_pdus[i]);
		held_pdus[i] = NULL;
	}

	held_pdu_count = 0;

	for (size_t i = 0; i < held_cmd_count; i++) {
		net_buf_unref(held_cmds[i]);
		held_cmds[i] = NULL;
	}

	held_cmd_count = 0;
}

static void peer_disconnect(void)
{
	struct bt_hci_evt_disconn_complete *evt;
	struct net_buf *buf;

	buf = bt_buf_get_evt(BT_HCI_EVT_DISCONN_COMPLETE, false, K_FOREVER);
	evt_create(buf, BT_HCI_EVT_DISCONN_COMPLETE, sizeof(*evt));
	evt = net_buf_add(buf, sizeof(*evt));
	evt->status = BT_HCI_ERR_SUCCESS;
	evt->handle = sys_cpu_to_le16(HANDLE);
	evt->reason = BT_HCI_ERR_REMOTE_USER_TERM_CONN;

	(void)bt_hci_recv(DEVICE_DT_GET(DT_DRV_INST(0)), buf);
}

/* The central starts encryption: LE Long Term Key Request, with the rand and
 * EDIV of a Secure Connections key
 */
static void peer_ltk_request(void)
{
	struct bt_hci_evt_le_meta_event *meta;
	struct bt_hci_evt_le_ltk_request *evt;
	struct net_buf *buf;

	buf = bt_buf_get_evt(BT_HCI_EVT_LE_META_EVENT, false, K_FOREVER);
	evt_create(buf, BT_HCI_EVT_LE_META_EVENT, sizeof(*meta) + sizeof(*evt));
	meta = net_buf_add(buf, sizeof(*meta));
	meta->subevent = BT_HCI_EVT_LE_LTK_REQUEST;
	evt = net_buf_add(buf, sizeof(*evt));
	evt->handle = sys_cpu_to_le16(HANDLE);
	(void)memset(evt->rand, 0, sizeof(evt->rand));
	(void)memset(evt->ediv, 0, sizeof(evt->ediv));

	(void)bt_hci_recv(DEVICE_DT_GET(DT_DRV_INST(0)), buf);
}

/* A Pairing Request of the peer, which has no input and no output: Just Works,
 * without bonding
 */
static const uint8_t peer_pairing_req[] = {
	BT_SMP_CMD_PAIRING_REQ, BT_SMP_IO_NO_INPUT_OUTPUT, BT_SMP_OOB_NOT_PRESENT,
	BT_SMP_AUTH_SC, BT_SMP_MAX_ENC_KEY_SIZE, 0U, 0U,
};

static const uint8_t security_req[] = {BT_SMP_CMD_SECURITY_REQUEST, BT_SMP_AUTH_SC};

/* What the peer does while the first start is blocked */
enum peer_action {
	/* A Security Request, which is allowed before pairing and of no
	 * concern to a start that is under way
	 */
	PEER_SECURITY_REQ,
	/* A Pairing Failed, then a Security Request */
	PEER_PAIRING_FAILED,
	/* A Pairing Request, to a peripheral */
	PEER_PAIRING_REQ,
	/* A disconnection */
	PEER_DISCONNECT,
	/* An encryption with the bond, to a peripheral */
	PEER_ENCRYPT,
	/* An encryption with the bond that the controller reports only once
	 * the first start has gone on, to a peripheral
	 */
	PEER_ENCRYPT_LATE,
	/* An encryption that fails, to a peripheral */
	PEER_ENCRYPT_FAILED,
	/* An ATT error: the read of READ_HANDLE needs encryption */
	PEER_ATT_ERROR,
};

/* Runs only once both starts are blocked (or done), being the lowest priority.
 * Releasing the buffers lets the blocked start go on. Before that the peer
 * acts as @p p1 says. Its Security Request asks for Secure Connections,
 * without which a Host that only pairs that way refuses it. Its Pairing
 * Request is peer_pairing_req.
 */
static void releaser_fn(void *p1, void *p2, void *p3)
{
	static const uint8_t pairing_failed[] = {BT_SMP_CMD_PAIRING_FAIL, BT_SMP_ERR_UNSPECIFIED};
	static const uint8_t att_error[] = {
		BT_ATT_OP_ERROR_RSP,
		BT_ATT_OP_READ_REQ,
		BT_BYTES_LIST_LE16(READ_HANDLE),
		BT_ATT_ERR_INSUFFICIENT_ENCRYPTION,
	};

	const struct device *dev = DEVICE_DT_GET(DT_DRV_INST(0));
	enum peer_action action = (enum peer_action)POINTER_TO_UINT(p1);

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	switch (action) {
	case PEER_PAIRING_FAILED:
		peer_smp_pdu(pairing_failed, sizeof(pairing_failed));
		peer_smp_pdu(security_req, sizeof(security_req));
		break;
	case PEER_PAIRING_REQ:
		peer_smp_pdu(peer_pairing_req, sizeof(peer_pairing_req));
		break;
	case PEER_DISCONNECT:
		peer_disconnect();
		zassert_ok(k_sem_take(&disconnected_sem, RACE_TIMEOUT), "No disconnection");
		break;
	case PEER_ENCRYPT:
		peer_ltk_request();
		encrypt_change(dev, BT_HCI_ERR_SUCCESS);
		break;
	case PEER_ENCRYPT_LATE:
		peer_ltk_request();
		break;
	case PEER_ENCRYPT_FAILED:
		peer_ltk_request();
		encrypt_change(dev, BT_HCI_ERR_PIN_OR_KEY_MISSING);
		break;
	case PEER_ATT_ERROR:
		peer_pdu(BT_L2CAP_CID_ATT, att_error, sizeof(att_error));
		break;
	default:
		peer_smp_pdu(security_req, sizeof(security_req));
		break;
	}

	release_held();

	if (action == PEER_ENCRYPT_LATE) {
		encrypt_change(dev, BT_HCI_ERR_SUCCESS);
	}
}

/* Empty the L2CAP TX PDU pool, so that a Pairing Request blocks in
 * smp_create_pdu() until the releaser frees the buffers.
 */
static void hold_pdus(void)
{
	struct net_buf *buf;

	while (held_pdu_count < ARRAY_SIZE(held_pdus)) {
		buf = bt_l2cap_create_pdu(NULL, 0);
		zassert_not_null(buf, "Could not drain the TX pool");
		held_pdus[held_pdu_count] = buf;
		held_pdu_count++;
	}
}

/* Empty the HCI command pool, so that the start of encryption blocks in
 * bt_hci_cmd_alloc() until the releaser frees the buffers.
 */
static void hold_cmds(void)
{
	struct net_buf *buf;

	while (held_cmd_count < ARRAY_SIZE(held_cmds)) {
		buf = bt_hci_cmd_alloc(K_NO_WAIT);
		if (buf == NULL) {
			break;
		}

		held_cmds[held_cmd_count] = buf;
		held_cmd_count++;
	}

	zassert_true(held_cmd_count > 0U && held_cmd_count < ARRAY_SIZE(held_cmds),
		     "Could not drain the command pool (%zu held)", held_cmd_count);
}

static void add_bond(bool authenticated)
{
	bond = bt_keys_get_addr(BT_ID_DEFAULT, &peer_addr);
	zassert_not_null(bond);

	bond->keys = BT_KEYS_LTK_P256;
	bond->flags = authenticated ? BT_KEYS_AUTHENTICATED : 0U;
	bond->enc_size = BT_SMP_MAX_ENC_KEY_SIZE;
}

/* The first start runs until it blocks, then the second one, then the
 * releaser, in which the peer acts as @p action says.
 */
static void race(bt_security_t sec1, bt_security_t sec2, enum peer_action action)
{
	start1.sec = sec1;
	start2.sec = sec2;

	threads_created = true;
	(void)k_thread_create(&start1_thread, start1_stack, K_THREAD_STACK_SIZEOF(start1_stack),
			      start_fn, &start1, NULL, NULL, K_PRIO_PREEMPT(5), 0, K_NO_WAIT);
	(void)k_thread_create(&start2_thread, start2_stack, K_THREAD_STACK_SIZEOF(start2_stack),
			      start_fn, &start2, NULL, NULL, K_PRIO_PREEMPT(6), 0, K_NO_WAIT);
	(void)k_thread_create(&releaser_thread, releaser_stack,
			      K_THREAD_STACK_SIZEOF(releaser_stack), releaser_fn,
			      UINT_TO_POINTER((unsigned int)action), NULL, NULL, K_PRIO_PREEMPT(7),
			      0, K_NO_WAIT);

	zassert_ok(k_sem_take(&start1.done, RACE_TIMEOUT), "The first start did not finish");
	zassert_ok(k_sem_take(&start2.done, RACE_TIMEOUT), "The second start did not finish");
	zassert_ok(k_thread_join(&releaser_thread, RACE_TIMEOUT), "The releaser did not finish");
}

/* One start on its own, in a preemptible thread as in race(), so that the work
 * it submits runs before it finishes.
 */
static void start_alone(struct k_thread *thread, k_thread_stack_t *stack, size_t stack_size,
			struct start *st, bt_security_t sec)
{
	int err;

	st->sec = sec;

	(void)k_thread_create(thread, stack, stack_size, start_fn, st, NULL, NULL,
			      K_PRIO_PREEMPT(5), 0, K_NO_WAIT);

	err = k_sem_take(&st->done, RACE_TIMEOUT);
	if (err != 0) {
		k_thread_abort(thread);
	}

	zassert_ok(err, "The start did not finish");
	zassert_ok(k_thread_join(thread, RACE_TIMEOUT), "The start thread did not end");
}

/* Shared by the two suites, of which either can run first */
static void *setup(void)
{
	static bool enabled;

	if (!enabled) {
		zassert_ok(bt_enable(NULL));
		zassert_ok(bt_conn_auth_cb_register(&auth_cb));
		enabled = true;
	}

	return NULL;
}

/* As on Connection Complete, in @p role */
static void connect(uint8_t role)
{

	(void)atomic_clear(&pairing_reqs);
	(void)atomic_clear(&security_reqs);
	(void)atomic_clear(&pairing_rsps);
	(void)atomic_clear(&start_enc_cmds);
	(void)atomic_clear(&enc_change_follows);
	(void)atomic_clear(&enc_change_status);
	(void)atomic_clear(&start_enc_refused);
	(void)atomic_clear(&le_conn_reqs);
	k_sem_reset(&le_conn_req_sem);
	(void)atomic_clear(&chan_releases);
	(void)atomic_clear(&chan_encrypt_changes);
	start1.chan = NULL;
	start2.chan = NULL;
	start2.chan2 = NULL;
	(void)atomic_clear(&pairing_fails);
	k_sem_reset(&pairing_answer_sem);
	k_sem_reset(&disconnect_cmd_sem);
	k_sem_init(&start1.done, 0, 1);
	k_sem_init(&start2.done, 0, 1);
	k_sem_reset(&disconnected_sem);
	k_sem_reset(&recycled_sem);

	conn = bt_conn_add_le(BT_ID_DEFAULT, &peer_addr);
	zassert_not_null(conn);
	conn->handle = HANDLE;
	conn->role = role;
	bt_conn_set_state(conn, BT_CONN_CONNECTED);
	bt_l2cap_connected(conn);
}

static void before(void *fixture)
{
	ARG_UNUSED(fixture);

	connect(BT_HCI_ROLE_CENTRAL);
}

static void before_peripheral(void *fixture)
{
	ARG_UNUSED(fixture);

	connect(BT_HCI_ROLE_PERIPHERAL);
}

/* Whatever a failed case left behind: the threads, the buffers, the
 * connection with its SMP context, the bond.
 */
static void after(void *fixture)
{
	ARG_UNUSED(fixture);

	if (threads_created) {
		k_thread_abort(&start1_thread);
		k_thread_abort(&start2_thread);
		k_thread_abort(&releaser_thread);
		threads_created = false;
	}

	release_held();

	if (conn != NULL) {
		peer_disconnect();
		zassert_ok(k_sem_take(&disconnected_sem, RACE_TIMEOUT), "No disconnection");
		bt_conn_unref(conn);
		conn = NULL;
		zassert_ok(k_sem_take(&recycled_sem, RACE_TIMEOUT), "Connection not recycled");
	}

	if (bond != NULL) {
		bt_keys_clear(bond);
		bond = NULL;
	}
}

ZTEST_SUITE(host_smp_pairing_race, NULL, setup, before, after, NULL);
ZTEST_SUITE(host_smp_pairing_race_peripheral, NULL, setup, before_peripheral, after, NULL);

/* Two application threads start pairing on the same connection at the same
 * time. smp_send_pairing_req() allocates the Pairing Request with a call that
 * blocks while the TX pool is empty, so a second start meanwhile must be
 * refused before it initializes the context and sends its own request. The
 * Host must send only one.
 */
ZTEST(host_smp_pairing_race, test_concurrent_pairing_start)
{
	hold_pdus();

	race(BT_SECURITY_L2 | BT_SECURITY_FORCE_PAIR, BT_SECURITY_L2 | BT_SECURITY_FORCE_PAIR,
	     PEER_SECURITY_REQ);

	zassert_equal(atomic_get(&pairing_reqs), 1,
		      "Host sent %ld Pairing Requests for concurrent security starts",
		      (long)atomic_get(&pairing_reqs));
	zassert_ok(start1.rc, "The first start gave %d", start1.rc);
	zassert_equal(start2.rc, -EBUSY, "The second start gave %d", start2.rc);

	/* Neither the refused start nor the peer has touched the first one */
	zassert_equal(conn->required_sec_level, BT_SECURITY_L2, "Required level %d",
		      conn->required_sec_level);
	zassert_true(atomic_test_bit(conn->flags, BT_CONN_FORCE_PAIR), "Force pair was lost");
}

/* With a bond whose LTK is good enough, a second start that does not force
 * pairing encrypts instead of pairing. It must not do so while a forced
 * pairing start waits for its buffer.
 */
ZTEST(host_smp_pairing_race, test_encryption_during_pairing_start)
{
	add_bond(true);
	hold_pdus();

	race(BT_SECURITY_L2 | BT_SECURITY_FORCE_PAIR, BT_SECURITY_L3, PEER_SECURITY_REQ);

	zassert_ok(start1.rc, "The first start gave %d", start1.rc);
	zassert_equal(start2.rc, -EBUSY, "The second start gave %d", start2.rc);
	zassert_equal(atomic_get(&start_enc_cmds), 0,
		      "Host started encryption %ld times during pairing",
		      (long)atomic_get(&start_enc_cmds));
	zassert_equal(atomic_get(&pairing_reqs), 1, "Host sent %ld Pairing Requests",
		      (long)atomic_get(&pairing_reqs));

	zassert_equal(conn->required_sec_level, BT_SECURITY_L2, "Required level %d",
		      conn->required_sec_level);
	zassert_true(atomic_test_bit(conn->flags, BT_CONN_FORCE_PAIR), "Force pair was lost");
}

/* A second start asks for a level that cannot be reached: without Secure
 * Connections, level 4. It must be refused as a second start, not fail its
 * own checks, which lowers the required level of the first one.
 */
ZTEST(host_smp_pairing_race, test_unreachable_level_during_pairing_start)
{
	hold_pdus();

	race(BT_SECURITY_L3 | BT_SECURITY_FORCE_PAIR, BT_SECURITY_L4 | BT_SECURITY_FORCE_PAIR,
	     PEER_SECURITY_REQ);

	zassert_ok(start1.rc, "The first start gave %d", start1.rc);
	zassert_equal(start2.rc, -EBUSY, "The second start gave %d", start2.rc);
	zassert_equal(atomic_get(&pairing_reqs), 1, "Host sent %ld Pairing Requests",
		      (long)atomic_get(&pairing_reqs));

	zassert_equal(conn->required_sec_level, BT_SECURITY_L3, "Required level %d",
		      conn->required_sec_level);
	zassert_true(atomic_test_bit(conn->flags, BT_CONN_FORCE_PAIR), "Force pair was lost");
}

/* The other way round: the first start encrypts with the bond and blocks in
 * the command, the second forces pairing. Neither it nor the peer's Security
 * Request may start anything while the first one is under way.
 */
ZTEST(host_smp_pairing_race, test_pairing_during_encryption_start)
{
	add_bond(false);
	hold_cmds();

	race(BT_SECURITY_L2, BT_SECURITY_L2 | BT_SECURITY_FORCE_PAIR, PEER_SECURITY_REQ);

	zassert_ok(start1.rc, "The first start gave %d", start1.rc);
	zassert_equal(start2.rc, -EBUSY, "The second start gave %d", start2.rc);
	zassert_equal(atomic_get(&pairing_reqs), 0,
		      "Host sent %ld Pairing Requests during the start of encryption",
		      (long)atomic_get(&pairing_reqs));
	zassert_equal(atomic_get(&start_enc_cmds), 1, "Host started encryption %ld times",
		      (long)atomic_get(&start_enc_cmds));

	zassert_equal(conn->required_sec_level, BT_SECURITY_L2, "Required level %d",
		      conn->required_sec_level);
	zassert_false(atomic_test_bit(conn->flags, BT_CONN_FORCE_PAIR),
		      "Force pair of the refused start was kept");
}

/* The peer sends a Pairing Failed while the Pairing Request of a start waits
 * for its buffer, and a Security Request after it. The peer has no pairing to
 * fail yet. Handling the Pairing Failed resets the context that the start has
 * initialized and lowers the required level. The Host must ignore both PDUs
 * and send one Pairing Request.
 */
ZTEST(host_smp_pairing_race, test_pairing_failed_during_pairing_start)
{
	hold_pdus();

	race(BT_SECURITY_L2 | BT_SECURITY_FORCE_PAIR, BT_SECURITY_L2 | BT_SECURITY_FORCE_PAIR,
	     PEER_PAIRING_FAILED);

	zassert_equal(atomic_get(&pairing_reqs), 1,
		      "Host sent %ld Pairing Requests around a Pairing Failed",
		      (long)atomic_get(&pairing_reqs));
	zassert_ok(start1.rc, "The first start gave %d", start1.rc);
	zassert_equal(start2.rc, -EBUSY, "The second start gave %d", start2.rc);

	zassert_equal(conn->required_sec_level, BT_SECURITY_L2, "Required level %d",
		      conn->required_sec_level);
	zassert_true(atomic_test_bit(conn->flags, BT_CONN_FORCE_PAIR), "Force pair was lost");
}

/* The first start waits for the buffer of its Security
 * Request, and a second one asks for a level that cannot be reached (without
 * Secure Connections, level 4). It must be refused as a second start, not
 * fail its own checks, which lowers the required level of the first one.
 */
ZTEST(host_smp_pairing_race_peripheral, test_unreachable_level_during_security_request)
{
	hold_pdus();

	race(BT_SECURITY_L2, BT_SECURITY_L4, PEER_SECURITY_REQ);

	zassert_ok(start1.rc, "The first start gave %d", start1.rc);
	zassert_equal(start2.rc, -EBUSY, "The second start gave %d", start2.rc);
	zassert_equal(atomic_get(&security_reqs), 1, "Host sent %ld Security Requests",
		      (long)atomic_get(&security_reqs));

	zassert_equal(conn->required_sec_level, BT_SECURITY_L2, "Required level %d",
		      conn->required_sec_level);
}

/* The peer sends a Pairing Failed while the Security
 * Request of a start waits for its buffer. The peer has nothing to fail yet,
 * and handling the PDU lowers the required level that the Security Request
 * is then built from. The Host must ignore it.
 */
ZTEST(host_smp_pairing_race_peripheral, test_pairing_failed_during_security_request)
{
	hold_pdus();

	race(BT_SECURITY_L2, BT_SECURITY_L2, PEER_PAIRING_FAILED);

	zassert_ok(start1.rc, "The first start gave %d", start1.rc);
	zassert_equal(atomic_get(&security_reqs), 1, "Host sent %ld Security Requests",
		      (long)atomic_get(&security_reqs));

	zassert_equal(conn->required_sec_level, BT_SECURITY_L2, "Required level %d",
		      conn->required_sec_level);
}

/* The peer starts pairing while the Security Request of a start waits for its
 * buffer. The pairing takes the start over: the Host must answer the peer's
 * Pairing Request and drop the Security Request, which is needless now,
 * instead of initializing the context under the peer's pairing.
 */
ZTEST(host_smp_pairing_race_peripheral, test_pairing_request_during_security_request)
{
	hold_pdus();

	race(BT_SECURITY_L2, BT_SECURITY_L2 | BT_SECURITY_FORCE_PAIR, PEER_PAIRING_REQ);

	zassert_ok(start1.rc, "The first start gave %d", start1.rc);
	zassert_equal(start2.rc, -EBUSY, "The second start gave %d", start2.rc);
	zassert_equal(atomic_get(&pairing_rsps), 1, "Host sent %ld Pairing Responses",
		      (long)atomic_get(&pairing_rsps));
	zassert_equal(atomic_get(&security_reqs), 0, "Host sent %ld Security Requests",
		      (long)atomic_get(&security_reqs));
}

/* A start encrypts with the bond, and the controller reports the Encryption
 * Change before the thread of the start runs again after the command. The
 * encryption must not be left pending, which would refuse every later start.
 */
ZTEST(host_smp_pairing_race, test_early_encryption_change)
{
	add_bond(false);
	(void)atomic_set(&enc_change_follows, 1);

	start_alone(&start1_thread, start1_stack, K_THREAD_STACK_SIZEOF(start1_stack), &start1,
		    BT_SECURITY_L2);
	zassert_ok(start1.rc, "The start gave %d", start1.rc);
	zassert_true(conn->encrypt != 0U, "The link was not encrypted");

	start_alone(&start2_thread, start2_stack, K_THREAD_STACK_SIZEOF(start2_stack), &start2,
		    BT_SECURITY_L2 | BT_SECURITY_FORCE_PAIR);
	zassert_ok(start2.rc, "The next start gave %d", start2.rc);
	zassert_equal(atomic_get(&pairing_reqs), 1, "Host sent %ld Pairing Requests",
		      (long)atomic_get(&pairing_reqs));
}

static int chan_recv(struct bt_l2cap_chan *chan, struct net_buf *buf)
{
	ARG_UNUSED(chan);
	ARG_UNUSED(buf);

	return 0;
}

static void chan_released(struct bt_l2cap_chan *chan)
{
	ARG_UNUSED(chan);

	(void)atomic_inc(&chan_releases);
}

static void chan_encrypt_change(struct bt_l2cap_chan *chan, uint8_t hci_status)
{
	ARG_UNUSED(chan);
	ARG_UNUSED(hci_status);

	(void)atomic_inc(&chan_encrypt_changes);
}

/* A channel of the case, unconnected */
static struct bt_l2cap_le_chan *l2cap_chan_init(void)
{
	static const struct bt_l2cap_chan_ops ops = {
		.recv = chan_recv,
		.released = chan_released,
		.encrypt_change = chan_encrypt_change,
	};
	static struct bt_l2cap_le_chan chan;

	(void)memset(&chan, 0, sizeof(chan));
	chan.chan.ops = &ops;

	return &chan;
}

/* A thread connects an L2CAP channel that needs encryption, which it starts
 * with the bond, and the controller reports the Encryption Change with
 * @p status before that thread runs again after the command.
 */
static void l2cap_connect_early_encryption_change(uint8_t status)
{
	start1.chan = l2cap_chan_init();

	add_bond(false);
	(void)atomic_set(&enc_change_follows, 1);
	(void)atomic_set(&enc_change_status, status);

	start_alone(&start1_thread, start1_stack, K_THREAD_STACK_SIZEOF(start1_stack), &start1,
		    BT_SECURITY_L2);
}

/* The channel must not wait for the Encryption Change that has been handled:
 * with the level reached, it sends its connection request at once.
 */
ZTEST(host_smp_pairing_race, test_l2cap_early_encryption_change)
{
	l2cap_connect_early_encryption_change(BT_HCI_ERR_SUCCESS);

	zassert_ok(start1.rc, "The connect gave %d", start1.rc);
	zassert_equal(atomic_get(&le_conn_reqs), 1, "Host sent %ld connection requests",
		      (long)atomic_get(&le_conn_reqs));
}

/* As above, with an encryption that fails: the channel must fail at once
 * instead of waiting.
 */
ZTEST(host_smp_pairing_race, test_l2cap_early_encryption_failure)
{
	l2cap_connect_early_encryption_change(BT_HCI_ERR_PIN_OR_KEY_MISSING);

	zassert_equal(start1.rc, -EACCES, "The connect gave %d", start1.rc);
	zassert_equal(atomic_get(&chan_releases), 1, "The channel was released %ld times",
		      (long)atomic_get(&chan_releases));
	zassert_equal(atomic_get(&le_conn_reqs), 0, "Host sent %ld connection requests",
		      (long)atomic_get(&le_conn_reqs));
}

/* A channel that needs encryption is connected on a connection of the
 * non-paired security model while its encryption with a Transient Application
 * Key is under way. The channel must wait for the Encryption Change, and then
 * send its connection request.
 */
ZTEST(host_smp_pairing_race, test_l2cap_tak_encryption_pending)
{
	static const uint8_t tak[BT_CONN_LE_TAK_SIZE] = {0x01U};

	zassert_ok(bt_conn_le_non_paired_set(conn));
	zassert_ok(bt_conn_le_tak_set(conn, tak));

	start1.chan = l2cap_chan_init();
	start_alone(&start1_thread, start1_stack, K_THREAD_STACK_SIZEOF(start1_stack), &start1,
		    BT_SECURITY_L2);
	zassert_ok(start1.rc, "The connect gave %d", start1.rc);
	zassert_equal(atomic_get(&le_conn_reqs), 0, "Host sent %ld connection requests",
		      (long)atomic_get(&le_conn_reqs));

	encrypt_change(DEVICE_DT_GET(DT_DRV_INST(0)), BT_HCI_ERR_SUCCESS);
	zassert_ok(k_sem_take(&le_conn_req_sem, RACE_TIMEOUT),
		   "No connection request after the encryption");
}

/* The application turns to a Transient Application Key when the level that it
 * wants cannot be reached, all in one callback. What the Host does about the
 * start that failed runs after the callback, and must leave a channel alone that
 * waits for the encryption with the key.
 */
static int tak_connect_rc;
static K_SEM_DEFINE(tak_connect_sem, 0, 1);

static void tak_connect(struct k_work *work)
{
	static const uint8_t tak[BT_CONN_LE_TAK_SIZE] = {0x01U};

	ARG_UNUSED(work);

	zexpect_not_ok(bt_conn_set_security(conn, BT_SECURITY_L4), "The level was reached");
	zexpect_ok(bt_conn_le_non_paired_set(conn));
	zexpect_ok(bt_conn_le_tak_set(conn, tak));
	tak_connect_rc = bt_l2cap_chan_connect(conn, &start1.chan->chan, 0x0080U);
	k_sem_give(&tak_connect_sem);
}

ZTEST(host_smp_pairing_race, test_l2cap_tak_after_start_that_failed)
{
	static K_WORK_DEFINE(work, tak_connect);

	/* The level can be reached with Secure Connections */
	if (!IS_ENABLED(CONFIG_BT_SMP_LEGACY_PAIR_ONLY)) {
		ztest_test_skip();
	}

	start1.chan = l2cap_chan_init();
	start1.chan->required_sec_level = BT_SECURITY_L2;
	k_sem_reset(&tak_connect_sem);

	zassert_true(bt_work_submit(&work) >= 0);
	zassert_ok(k_sem_take(&tak_connect_sem, RACE_TIMEOUT), "The callback did not return");
	zassert_ok(tak_connect_rc, "The connect gave %d", tak_connect_rc);
	k_sleep(K_MSEC(10));
	zassert_equal(atomic_get(&chan_releases), 0, "The waiting channel was failed");

	encrypt_change(DEVICE_DT_GET(DT_DRV_INST(0)), BT_HCI_ERR_SUCCESS);
	zassert_ok(k_sem_take(&le_conn_req_sem, RACE_TIMEOUT),
		   "No connection request after the encryption");
}

/* A channel that needs encryption is connected while the start of another
 * thread is under way, and the controller refuses that start. No event follows
 * a start that fails, but the channel, which waits for its outcome, must be
 * told of it.
 */
ZTEST(host_smp_pairing_race, test_l2cap_waiting_for_start_that_fails)
{
	start2.chan = l2cap_chan_init();
	(void)atomic_set(&start_enc_refused, 1);
	add_bond(false);
	hold_cmds();

	race(BT_SECURITY_L2, BT_SECURITY_L2, PEER_SECURITY_REQ);

	zassert_equal(start1.rc, -EACCES, "The start gave %d", start1.rc);
	zassert_ok(start2.rc, "The connect gave %d", start2.rc);
	k_sleep(RACE_TIMEOUT);
	zassert_equal(atomic_get(&chan_releases), 1, "The channel was released %ld times",
		      (long)atomic_get(&chan_releases));
}

/* An ATT request that needs encryption waits in the same way, with its timer
 * stopped, and must end with an error.
 */
static K_SEM_DEFINE(read_sem, 0, 1);

static uint8_t read_func(struct bt_conn *read_conn, uint8_t err,
			 struct bt_gatt_read_params *params, const void *data, uint16_t length)
{
	ARG_UNUSED(read_conn);
	ARG_UNUSED(params);
	ARG_UNUSED(data);
	ARG_UNUSED(length);

	zexpect_equal(err, BT_ATT_ERR_AUTHENTICATION, "The read gave 0x%02x", err);
	k_sem_give(&read_sem);

	return BT_GATT_ITER_STOP;
}

static void read_start(void)
{
	static struct bt_gatt_read_params params;

	params = (struct bt_gatt_read_params){
		.func = read_func,
		.handle_count = 1U,
		.single.handle = READ_HANDLE,
	};
	k_sem_reset(&read_sem);
	zassert_ok(bt_gatt_read(conn, &params));
}

ZTEST(host_smp_pairing_race, test_att_waiting_for_start_that_fails)
{
	read_start();
	(void)atomic_set(&start_enc_refused, 1);
	add_bond(false);
	hold_cmds();

	race(BT_SECURITY_L2, BT_SECURITY_L2, PEER_ATT_ERROR);

	zassert_equal(start1.rc, -EACCES, "The start gave %d", start1.rc);
	zassert_ok(k_sem_take(&read_sem, RACE_TIMEOUT), "The read still waits");
}

static void chan_released_restart(struct bt_l2cap_chan *chan)
{
	chan_released(chan);
	(void)atomic_clear(&start_enc_refused);
	add_bond(false);
	zexpect_ok(bt_conn_set_security(conn, BT_SECURITY_L2));
}

/* Two channels that need @p sec wait for a start that fails, and the callback of
 * the first one starts security again, for level 2.
 */
static void restart_after_failed_start(bt_security_t sec, enum peer_action action)
{
	static const struct bt_l2cap_chan_ops ops = {
		.recv = chan_recv,
		.released = chan_released_restart,
	};
	static struct bt_l2cap_le_chan chan;

	(void)memset(&chan, 0, sizeof(chan));
	chan.chan.ops = &ops;
	start2.chan = &chan;
	start2.chan2 = l2cap_chan_init();
	(void)atomic_set(&start_enc_refused, 1);
	add_bond(sec > BT_SECURITY_L2);
	hold_cmds();

	race(sec, sec, action);

	zassert_equal(start1.rc, -EACCES, "The start gave %d", start1.rc);
	zassert_ok(start2.rc, "The connects gave %d", start2.rc);
	k_sleep(K_MSEC(10));
	zexpect_equal(atomic_get(&chan_releases), 1, "%ld channels were released",
		      (long)atomic_get(&chan_releases));
}

/* The second channel, and a read that waits too, must then wait for the outcome of
 * the new start.
 */
ZTEST(host_smp_pairing_race, test_restart_after_start_that_fails)
{
	read_start();
	restart_after_failed_start(BT_SECURITY_L2, PEER_ATT_ERROR);
	zexpect_not_ok(k_sem_take(&read_sem, K_NO_WAIT), "The read does not wait");

	encrypt_change(DEVICE_DT_GET(DT_DRV_INST(0)), BT_HCI_ERR_PIN_OR_KEY_MISSING);
	zassert_ok(k_sem_take(&read_sem, RACE_TIMEOUT), "The read still waits");
	zassert_equal(atomic_get(&chan_releases), 2, "%ld channels were released",
		      (long)atomic_get(&chan_releases));
}

/* The new start succeeds, but for a lower level than the second channel needs: the
 * channel must be released, without a connection request.
 */
ZTEST(host_smp_pairing_race, test_restart_for_lower_level_after_start_that_fails)
{
	restart_after_failed_start(BT_SECURITY_L3, PEER_SECURITY_REQ);

	encrypt_change(DEVICE_DT_GET(DT_DRV_INST(0)), BT_HCI_ERR_SUCCESS);
	k_sleep(K_MSEC(10));
	zassert_equal(conn->sec_level, BT_SECURITY_L2, "The level is %d", conn->sec_level);
	zassert_equal(atomic_get(&le_conn_reqs), 0, "Host sent %ld connection requests",
		      (long)atomic_get(&le_conn_reqs));
	zassert_equal(atomic_get(&chan_releases), 2, "%ld channels were released",
		      (long)atomic_get(&chan_releases));
}

/* The peer sends a Security Request during a start that then fails, which the
 * Host ignores. It must act on the next one.
 */
ZTEST(host_smp_pairing_race, test_security_request_after_start_that_fails)
{
	(void)atomic_set(&start_enc_refused, 1);
	add_bond(false);
	hold_cmds();

	race(BT_SECURITY_L2, BT_SECURITY_L2, PEER_SECURITY_REQ);

	zassert_equal(start1.rc, -EACCES, "The start gave %d", start1.rc);
	zassert_equal(atomic_get(&start_enc_cmds), 1, "Host started encryption %ld times",
		      (long)atomic_get(&start_enc_cmds));

	(void)atomic_clear(&start_enc_refused);
	peer_smp_pdu(security_req, sizeof(security_req));
	k_sleep(K_MSEC(10));
	zassert_equal(atomic_get(&start_enc_cmds), 2, "The Security Request was ignored");
}

/* A start that the controller refuses changes no security: a channel that does
 * not wait for it must not be told of a change, as it is for an encryption that
 * fails.
 */
ZTEST(host_smp_pairing_race, test_l2cap_not_waiting_for_start_that_fails)
{
	struct bt_l2cap_le_chan *chan = l2cap_chan_init();

	zassert_ok(bt_l2cap_chan_connect(conn, &chan->chan, L2CAP_PSM));

	(void)atomic_set(&start_enc_refused, 1);
	add_bond(false);
	zassert_equal(bt_conn_set_security(conn, BT_SECURITY_L2), -EACCES);
	k_sleep(RACE_TIMEOUT);
	zassert_equal(atomic_get(&chan_encrypt_changes), 0, "The channel was told of a change");

	encrypt_change(DEVICE_DT_GET(DT_DRV_INST(0)), BT_HCI_ERR_PIN_OR_KEY_MISSING);
	k_sleep(RACE_TIMEOUT);
	zassert_equal(atomic_get(&chan_encrypt_changes), 1, "The channel was told %ld times",
		      (long)atomic_get(&chan_encrypt_changes));
}

/* The connection is lost while the connect of an L2CAP channel is blocked. The
 * disconnection releases the channel, and the connect that then fails must not
 * release it again.
 */
static void l2cap_connect_lost(void)
{
	start1.chan = l2cap_chan_init();
	hold_pdus();

	race(BT_SECURITY_L2, BT_SECURITY_L2, PEER_DISCONNECT);

	zassert_equal(start1.rc, -ECONNRESET, "The connect gave %d", start1.rc);
	zassert_equal(atomic_get(&chan_releases), 1, "The channel was released %ld times",
		      (long)atomic_get(&chan_releases));

	bt_conn_unref(conn);
	conn = NULL;
	zassert_ok(k_sem_take(&recycled_sem, RACE_TIMEOUT), "Connection not recycled");
}

/* It is blocked in the start of the pairing that the channel needs, which
 * waits for the buffer of its Pairing Request.
 */
ZTEST(host_smp_pairing_race, test_l2cap_disconnection_during_pairing_start)
{
	l2cap_connect_lost();
}

/* The encryption has completed before the start returned, and the connect
 * waits for the buffer of its connection request.
 */
ZTEST(host_smp_pairing_race, test_l2cap_disconnection_after_early_encryption_change)
{
	add_bond(false);
	(void)atomic_set(&enc_change_follows, 1);
	(void)atomic_set(&enc_change_status, BT_HCI_ERR_SUCCESS);

	l2cap_connect_lost();

	zassert_equal(atomic_get(&start_enc_cmds), 1, "Host sent %ld LE Start Encryption",
		      (long)atomic_get(&start_enc_cmds));
}

/* The connection is lost while the Pairing Request of a start waits for its
 * buffer. The start must end without using the context of the connection,
 * and the context must be free for the next connection afterwards.
 */
ZTEST(host_smp_pairing_race, test_disconnection_during_pairing_start)
{
	hold_pdus();

	race(BT_SECURITY_L2 | BT_SECURITY_FORCE_PAIR, BT_SECURITY_L2 | BT_SECURITY_FORCE_PAIR,
	     PEER_DISCONNECT);

	zassert_equal(start1.rc, -ENOTCONN, "The first start gave %d", start1.rc);
	zassert_equal(start2.rc, -EBUSY, "The second start gave %d", start2.rc);
	zassert_equal(atomic_get(&pairing_reqs), 0, "Host sent %ld Pairing Requests",
		      (long)atomic_get(&pairing_reqs));

	bt_conn_unref(conn);
	conn = NULL;
	zassert_ok(k_sem_take(&recycled_sem, RACE_TIMEOUT), "Connection not recycled");

	before(NULL);
	zassert_not_null(bt_l2cap_le_lookup_rx_cid(conn, BT_L2CAP_CID_SMP),
			 "The next connection got no SMP context");
}

/* The peer encrypts the link with the bond, at the level asked for, while
 * the Security Request waits for its buffer. The request is needless and must
 * not be sent: a central that ignores it would leave every later start
 * refused, a forced one too.
 */
ZTEST(host_smp_pairing_race_peripheral, test_encryption_reaching_level_during_security_request)
{
	add_bond(false);
	hold_pdus();

	race(BT_SECURITY_L2, BT_SECURITY_L2, PEER_ENCRYPT);

	zassert_ok(start1.rc, "The first start gave %d", start1.rc);
	zassert_equal(atomic_get(&security_reqs), 0, "Host sent %ld Security Requests",
		      (long)atomic_get(&security_reqs));

	zassert_ok(k_thread_join(&start2_thread, RACE_TIMEOUT), "The second start did not end");
	start_alone(&start2_thread, start2_stack, K_THREAD_STACK_SIZEOF(start2_stack), &start2,
		    BT_SECURITY_L2 | BT_SECURITY_FORCE_PAIR);
	zassert_ok(start2.rc, "The forced start gave %d", start2.rc);
	zassert_equal(atomic_get(&security_reqs), 1, "Host sent %ld Security Requests",
		      (long)atomic_get(&security_reqs));
}

/* The peer starts encrypting with an unauthenticated bond while a start of
 * level 3 waits for its buffer. The encryption takes the start over, and the
 * Host must judge it against level 3: it disconnects when the link ends up
 * at level 2.
 */
ZTEST(host_smp_pairing_race_peripheral, test_encryption_below_level_during_security_request)
{
	add_bond(false);
	hold_pdus();

	race(BT_SECURITY_L3, BT_SECURITY_L3, PEER_ENCRYPT_LATE);

	zassert_ok(start1.rc, "The first start gave %d", start1.rc);
	zassert_equal(atomic_get(&security_reqs), 0, "Host sent %ld Security Requests",
		      (long)atomic_get(&security_reqs));
	zassert_ok(k_sem_take(&disconnect_cmd_sem, RACE_TIMEOUT),
		   "Host accepted level %d for level 3", conn->sec_level);
}

/* An encryption of the peer fails while a start of level 3 waits for its
 * buffer, which resets the required level of the connection. The start must
 * still hold the peer to level 3: a pairing that answers its Security Request
 * with Just Works is refused.
 */
ZTEST(host_smp_pairing_race_peripheral, test_failed_encryption_during_security_request)
{
	hold_pdus();

	race(BT_SECURITY_L3, BT_SECURITY_L3, PEER_ENCRYPT_FAILED);

	zassert_ok(start1.rc, "The first start gave %d", start1.rc);
	zassert_equal(atomic_get(&security_reqs), 1, "Host sent %ld Security Requests",
		      (long)atomic_get(&security_reqs));

	peer_smp_pdu(peer_pairing_req, sizeof(peer_pairing_req));
	zassert_ok(k_sem_take(&pairing_answer_sem, RACE_TIMEOUT), "The Host did not answer");
	zassert_equal(atomic_get(&pairing_fails), 1, "Host paired with Just Works for level 3");
}

/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Silicon Laboratories Inc.
 * SPDX-FileCopyrightText: Copyright 2026 NXP
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/bluetooth/addr.h>
#include <zephyr/bluetooth/classic/l2cap_br.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/l2cap.h>
#include <zephyr/kernel.h>
#include <zephyr/net_buf.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/slist.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include "host/conn_internal.h"
#include "host/hci_core.h"
#include "host/keys.h"
#include "host/classic/l2cap_br_internal.h"

#define SIG_CID      0x0001U
#define CONNLESS_CID 0x0002U
#define ECHO_REQ     0x08U
#define ECHO_RSP     0x09U
#define CONNLESS_PSM 0x1001U
#define MAX_CALLS    2
#define MAX_DATA     8
#define LIFETIME_PSM 0x1003U
#define SECURITY_PSM 0x1005U

/* What one callback invocation saw */
struct seen {
	uint8_t ident;
	uint16_t len;
	uint8_t data[MAX_DATA];
};

/* Calls seen by each of two registered callbacks */
struct cb_log {
	struct seen calls[MAX_CALLS];
	size_t count;
};

static struct cb_log echo_log[2];
static struct cb_log echo_rsp_log[2];
static struct cb_log connless_log[2];
static struct bt_conn *conn;
static struct bt_l2cap_br_chan *allocated_chan;
static size_t disconnected_count;
static size_t disconnected_at_release;
static uint32_t release_work_busy;
static uint32_t disconnected_work_busy;
static bool disconnected_without_conn;
static struct k_work_q lifetime_workq;
static struct k_work_q host_workq;
K_THREAD_STACK_DEFINE(lifetime_stack, 2048);
K_THREAD_STACK_DEFINE(host_stack, CONFIG_BT_RX_STACK_SIZE);
K_SEM_DEFINE(lifetime_released, 0, 1);
K_SEM_DEFINE(delete_queue_blocked, 0, 1);
K_SEM_DEFINE(delete_queue_unblock, 0, 1);
K_SEM_DEFINE(auth_command_sent, 0, 1);
K_SEM_DEFINE(auth_command_reply, 0, 1);
static size_t auth_command_count;
static int security_request_result;

/* Hold the command response while another channel joins the security request. */
int bt_hci_cmd_send_sync(uint16_t opcode, struct net_buf *buf, struct net_buf **rsp)
{
	zassert_equal(opcode, BT_HCI_OP_AUTH_REQUESTED);
	zassert_not_null(buf);
	zassert_is_null(rsp);
	auth_command_count++;
	k_sem_give(&auth_command_sent);
	zassert_ok(k_sem_take(&auth_command_reply, K_SECONDS(1)));
	net_buf_unref(buf);

	return -EACCES;
}

static void request_security(struct k_work *work)
{
	ARG_UNUSED(work);

	security_request_result = bt_conn_set_security(conn, BT_SECURITY_L2);
}

static K_WORK_DEFINE(security_request, request_security);

/* Execute real host work without requiring bt_enable() and a controller. */
int bt_work_submit(struct k_work *work)
{
	return k_work_submit_to_queue(&host_workq, work);
}

int bt_work_schedule(struct k_work_delayable *work, k_timeout_t delay)
{
	return k_work_schedule_for_queue(&host_workq, work, delay);
}

int bt_work_reschedule(struct k_work_delayable *work, k_timeout_t delay)
{
	return k_work_reschedule_for_queue(&host_workq, work, delay);
}

static void block_delete_queue(struct k_work *work)
{
	ARG_UNUSED(work);

	k_sem_give(&delete_queue_blocked);
	k_sem_take(&delete_queue_unblock, K_FOREVER);
}

static K_WORK_DEFINE(delete_queue_blocker, block_delete_queue);

static uint32_t channel_work_busy(struct bt_l2cap_br_chan *chan)
{
	uint32_t busy =
		k_work_busy_get(&chan->rtx_work.work) | k_work_busy_get(&chan->retry_work.work);

#if defined(CONFIG_BT_L2CAP_RET_FC)
	busy |= k_work_busy_get(&chan->ret_work.work) | k_work_busy_get(&chan->monitor_work.work);
#endif
	return busy;
}

static void allocated_chan_disconnected(struct bt_l2cap_chan *chan)
{
	struct bt_l2cap_br_chan *br_chan = CONTAINER_OF(chan, struct bt_l2cap_br_chan, chan);

	disconnected_work_busy = channel_work_busy(br_chan);
	disconnected_without_conn = chan->conn == NULL;
	disconnected_count++;
}

static void allocated_chan_released(struct bt_l2cap_chan *chan)
{
	struct bt_l2cap_br_chan *br_chan = CONTAINER_OF(chan, struct bt_l2cap_br_chan, chan);

	release_work_busy = channel_work_busy(br_chan);
	disconnected_at_release = disconnected_count;
	if (release_work_busy == 0) {
		k_free(br_chan);
	}
	k_sem_give(&lifetime_released);
}

static const struct bt_l2cap_chan_ops allocated_ops = {
	.disconnected = allocated_chan_disconnected,
	.released = allocated_chan_released,
};

static struct bt_l2cap_br_chan security_chan;
static size_t security_disconnected;
static size_t security_released;

K_SEM_DEFINE(channel_released, 0, 1);

static void security_chan_disconnected(struct bt_l2cap_chan *chan)
{
	ARG_UNUSED(chan);

	security_disconnected++;
}

static void security_chan_released(struct bt_l2cap_chan *chan)
{
	ARG_UNUSED(chan);

	zassert_false(k_work_busy_get(&security_chan.rtx_work.work) & K_WORK_RUNNING);
	security_released++;
	k_sem_give(&channel_released);
}

static const struct bt_l2cap_chan_ops security_ops = {
	.disconnected = security_chan_disconnected,
	.released = security_chan_released,
};

static int security_accept(struct bt_conn *acl, struct bt_l2cap_server *server,
			   struct bt_l2cap_chan **chan)
{
	ARG_UNUSED(acl);
	ARG_UNUSED(server);

	*chan = &security_chan.chan;
	return 0;
}

static struct bt_l2cap_server security_server = {
	.psm = SECURITY_PSM,
	.sec_level = BT_SECURITY_L3,
	.accept = security_accept,
};

NET_BUF_POOL_FIXED_DEFINE(pdu_pool, 1, 32, 0, NULL);
NET_BUF_POOL_FIXED_DEFINE(tx_pool, 1, BT_L2CAP_BR_ECHO_REQ_RESERVE + MAX_DATA,
			  CONFIG_BT_CONN_TX_USER_DATA_SIZE, NULL);

/* Records the data and then consumes it, as a callback parsing it would */
static void record(struct cb_log *rec, uint8_t ident, struct net_buf *buf)
{
	struct seen *s;

	zassert_true(rec->count < ARRAY_SIZE(rec->calls), "Too many calls");
	zassert_true(buf->len <= sizeof(s->data));

	s = &rec->calls[rec->count++];
	s->ident = ident;
	s->len = buf->len;
	memcpy(s->data, buf->data, buf->len);

	(void)net_buf_pull(buf, buf->len);
}

static void check(const struct cb_log *rec, size_t call, uint8_t ident, const char *data)
{
	const struct seen *s = &rec->calls[call];

	zassert_equal(s->ident, ident, "call %zu: ident %u", call, s->ident);
	zassert_equal(s->len, strlen(data), "call %zu: len %u", call, s->len);
	zassert_mem_equal(s->data, data, strlen(data), "call %zu: data", call);
}

static void echo_req_0(struct bt_conn *acl, uint8_t ident, struct net_buf *buf)
{
	record(&echo_log[0], ident, buf);
}

static void echo_req_1(struct bt_conn *acl, uint8_t ident, struct net_buf *buf)
{
	record(&echo_log[1], ident, buf);
}

static void echo_rsp_0(struct bt_conn *acl, struct net_buf *buf)
{
	record(&echo_rsp_log[0], 0, buf);
}

static void echo_rsp_1(struct bt_conn *acl, struct net_buf *buf)
{
	record(&echo_rsp_log[1], 0, buf);
}

static struct bt_l2cap_br_echo_cb echo_cb[] = {
	{ .req = echo_req_0, .rsp = echo_rsp_0 },
	{ .req = echo_req_1, .rsp = echo_rsp_1 },
};

static void connless_recv_0(struct bt_conn *acl, uint16_t psm, struct net_buf *buf)
{
	zassert_equal(psm, CONNLESS_PSM);
	record(&connless_log[0], 0, buf);
}

static void connless_recv_1(struct bt_conn *acl, uint16_t psm, struct net_buf *buf)
{
	zassert_equal(psm, CONNLESS_PSM);
	record(&connless_log[1], 0, buf);
}

/* One callback for all PSMs and one for CONNLESS_PSM, so both get the frame */
static struct bt_l2cap_br_connless_cb connless_cb[] = {
	{ .psm = 0, .sec_level = BT_SECURITY_L0, .recv = connless_recv_0 },
	{ .psm = CONNLESS_PSM, .sec_level = BT_SECURITY_L0, .recv = connless_recv_1 },
};

static struct net_buf *l2cap_pdu(uint16_t cid)
{
	struct net_buf *buf;

	buf = net_buf_alloc(&pdu_pool, K_NO_WAIT);
	zassert_not_null(buf);

	/* Length, filled in by send_pdu() */
	net_buf_add_le16(buf, 0U);
	net_buf_add_le16(buf, cid);

	return buf;
}

static void send_pdu(struct net_buf *buf)
{
	sys_put_le16(buf->len - 4U, buf->data);
	bt_l2cap_br_recv(conn, buf);
}

static void add_sig_cmd(struct net_buf *buf, uint8_t code, uint8_t ident, const char *data)
{
	net_buf_add_u8(buf, code);
	net_buf_add_u8(buf, ident);
	net_buf_add_le16(buf, strlen(data));
	net_buf_add_mem(buf, data, strlen(data));
}

static struct bt_l2cap_br_chan *sig_chan(void)
{
	struct bt_l2cap_chan *sig = bt_l2cap_br_lookup_rx_cid(conn, SIG_CID);

	zassert_not_null(sig);

	return CONTAINER_OF(sig, struct bt_l2cap_br_chan, chan);
}

static void clear_sig_pdus(void)
{
	sys_snode_t *node;

	while ((node = sys_slist_get(&sig_chan()->_pdu_tx_queue)) != NULL) {
		net_buf_unref(CONTAINER_OF(node, struct net_buf, node));
	}
}

/* Send an Echo Request and return its identifier, taken from the queued PDU */
static uint8_t send_echo_req(void)
{
	struct net_buf *buf;
	int err;

	buf = net_buf_alloc(&tx_pool, K_NO_WAIT);
	zassert_not_null(buf);
	net_buf_reserve(buf, BT_L2CAP_BR_ECHO_REQ_RESERVE);

	err = bt_l2cap_br_echo_req(conn, buf);
	zassert_equal(err, 0, "err %d", err);
	zassert_equal_ptr(sys_slist_peek_tail(&sig_chan()->_pdu_tx_queue), &buf->node);

	/* L2CAP header, then the signaling header code and identifier */
	return buf->data[5];
}

static void *setup(void)
{
	static const bt_addr_t addr = { .val = { 0x01, 0x02, 0x03, 0x04, 0x05, 0x06 } };

	ARRAY_FOR_EACH_PTR(echo_cb, cb) {
		zassert_ok(bt_l2cap_br_echo_cb_register(cb));
	}

	ARRAY_FOR_EACH_PTR(connless_cb, cb) {
		zassert_ok(bt_l2cap_br_connless_register(cb));
	}

	k_work_queue_start(&host_workq, host_stack, K_THREAD_STACK_SIZEOF(host_stack),
			   K_PRIO_COOP(CONFIG_BT_RX_PRIO), NULL);
	k_thread_suspend(host_workq.thread_id);
	zassert_ok(bt_l2cap_br_server_register(&security_server));

	conn = bt_conn_add_br(&addr);
	zassert_not_null(conn);

	bt_l2cap_br_connected(conn);
	k_work_queue_start(&lifetime_workq, lifetime_stack, K_THREAD_STACK_SIZEOF(lifetime_stack),
			   K_PRIO_PREEMPT(1), NULL);

	return NULL;
}

static void before(void *fixture)
{
	ARG_UNUSED(fixture);

	clear_sig_pdus();
	memset(echo_log, 0, sizeof(echo_log));
	memset(echo_rsp_log, 0, sizeof(echo_rsp_log));
	memset(connless_log, 0, sizeof(connless_log));
	allocated_chan = NULL;
	disconnected_count = 0;
	disconnected_at_release = 0;
	release_work_busy = 0;
	disconnected_work_busy = 0;
	disconnected_without_conn = false;
	k_sem_reset(&lifetime_released);
	k_sem_reset(&auth_command_sent);
	k_sem_reset(&auth_command_reply);
	auth_command_count = 0;
	security_request_result = 0;
	memset(&security_chan, 0, sizeof(security_chan));
	security_chan.chan.ops = &security_ops;
	security_chan.required_sec_level = BT_SECURITY_L2;
	security_disconnected = 0;
	security_released = 0;
	k_sem_reset(&channel_released);
	conn->state = BT_CONN_CONNECTED;
	conn->sec_level = BT_SECURITY_L1;
	conn->required_sec_level = BT_SECURITY_L1;
	conn->encrypt = 0;
	memset(conn->br.features, 0, sizeof(conn->br.features));
	conn->br.link_key = NULL;
	atomic_set_bit(conn->flags, BT_CONN_BR_FEATURES_DONE);
	atomic_clear_bit(conn->flags, BT_CONN_BR_PAIRING);
	atomic_clear_bit(conn->flags, BT_CONN_BR_PAIRING_INITIATOR);
	atomic_clear_bit(conn->flags, BT_CONN_BR_GENERAL_BONDING);
}

/* Release the PDUs queued for sending, as there is no controller */
static void after(void *fixture)
{
	ARG_UNUSED(fixture);

	if (security_chan.chan.conn != NULL) {
		bt_l2cap_chan_remove(conn, &security_chan.chan);
		bt_l2cap_br_chan_del(&security_chan.chan);
	}

	clear_sig_pdus();
}

ZTEST_SUITE(l2cap_br_sig, NULL, setup, before, after, NULL);

static struct bt_l2cap_br_chan *allocate_channel(void)
{
	struct bt_l2cap_br_chan *chan = k_calloc(1, sizeof(*chan));

	zassert_not_null(chan);
	chan->chan.ops = &allocated_ops;
	chan->required_sec_level = BT_SECURITY_L1;
	return chan;
}

static void check_workqueue_release(void)
{
	k_thread_resume(host_workq.thread_id);
	zassert_ok(k_sem_take(&lifetime_released, K_SECONDS(1)));
	zassert_true(k_work_queue_drain(&lifetime_workq, false) >= 0);
	zassert_true(k_work_queue_drain(&host_workq, false) >= 0);
	k_thread_suspend(host_workq.thread_id);
	if (release_work_busy != 0) {
		/* A failing baseline must not free storage until the queue has drained. */
		k_free(allocated_chan);
	}
	allocated_chan = NULL;
	zassert_equal(release_work_busy, 0, "released() called with embedded work still busy");
	zassert_equal(disconnected_count, 1);
	zassert_equal(disconnected_at_release, 1);
	zassert_equal(disconnected_work_busy, 0);
	zassert_false(disconnected_without_conn);
}

static void check_rtx_channel_release(k_timeout_t delay)
{
	allocated_chan = allocate_channel();
	zassert_ok(bt_l2cap_br_chan_connect(conn, &allocated_chan->chan, LIFETIME_PSM));
	zassert_true(k_work_reschedule_for_queue(&host_workq, &allocated_chan->rtx_work, delay) >=
		     0);
	check_workqueue_release();
}

ZTEST(l2cap_br_sig, test_rtx_workqueue_channel_freed)
{
	check_rtx_channel_release(K_MSEC(1));
}

ZTEST(l2cap_br_sig, test_rtx_immediate_workqueue_channel_freed)
{
	check_rtx_channel_release(K_NO_WAIT);
}

static void delete_channel_work(struct k_work *work)
{
	ARG_UNUSED(work);

	/* Model channel deletion without depending on the pending-security fixes. */
	bt_l2cap_chan_remove(conn, &allocated_chan->chan);
	bt_l2cap_br_chan_del(&allocated_chan->chan);
}

ZTEST(l2cap_br_sig, test_retry_workqueue_channel_freed)
{
	allocated_chan = allocate_channel();
	zassert_ok(bt_l2cap_br_chan_connect(conn, &allocated_chan->chan, LIFETIME_PSM));
	k_work_init_delayable(&allocated_chan->retry_work, delete_channel_work);
	zassert_true(k_work_reschedule_for_queue(&host_workq, &allocated_chan->retry_work,
						 K_NO_WAIT) >= 0);
	check_workqueue_release();
}

#if defined(CONFIG_BT_L2CAP_RET_FC)
ZTEST(l2cap_br_sig, test_retransmission_workqueue_channel_freed)
{
	allocated_chan = allocate_channel();
	zassert_ok(bt_l2cap_br_chan_connect(conn, &allocated_chan->chan, LIFETIME_PSM));
	k_work_init_delayable(&allocated_chan->ret_work, delete_channel_work);
	zassert_true(k_work_reschedule_for_queue(&host_workq, &allocated_chan->ret_work,
						 K_NO_WAIT) >= 0);
	check_workqueue_release();
}

ZTEST(l2cap_br_sig, test_monitor_workqueue_channel_freed)
{
	allocated_chan = allocate_channel();
	zassert_ok(bt_l2cap_br_chan_connect(conn, &allocated_chan->chan, LIFETIME_PSM));
	k_work_init_delayable(&allocated_chan->monitor_work, delete_channel_work);
	zassert_true(k_work_reschedule_for_queue(&host_workq, &allocated_chan->monitor_work,
						 K_NO_WAIT) >= 0);
	check_workqueue_release();
}
#endif

ZTEST(l2cap_br_sig, test_security_failure_synchronous_release)
{
	struct bt_keys_link_key link_key = {
		.flags = BT_LINK_KEY_AUTHENTICATED,
	};

	allocated_chan = allocate_channel();
	allocated_chan->required_sec_level = BT_SECURITY_L3;
	/* Applications initialize public fields, not host-private work and flags. */
	memset(&allocated_chan->rtx_work, 0xa5, sizeof(allocated_chan->rtx_work));
	memset(&allocated_chan->retry_work, 0xa5, sizeof(allocated_chan->retry_work));
	memset(allocated_chan->flags, 0xa5, sizeof(allocated_chan->flags));
#if defined(CONFIG_BT_L2CAP_RET_FC)
	memset(&allocated_chan->ret_work, 0xa5, sizeof(allocated_chan->ret_work));
	memset(&allocated_chan->monitor_work, 0xa5, sizeof(allocated_chan->monitor_work));
#endif
	conn->encrypt = 1;
	conn->sec_level = BT_SECURITY_L2;
	conn->br.link_key = &link_key;
	zassert_equal(bt_l2cap_br_chan_connect(conn, &allocated_chan->chan, LIFETIME_PSM), -EIO);
	zassert_equal(k_sem_count_get(&lifetime_released), 1U,
		      "released() did not run before connect returned");

	conn->br.link_key = NULL;
	check_workqueue_release();
}

ZTEST(l2cap_br_sig, test_rtx_teardown_retains_acl_reference)
{
	struct bt_l2cap_br_chan *chan;
	struct net_buf *buf;
	struct k_work_sync sync = {0};
	atomic_val_t ref, ref_after;
	bool connection_retained, retry_idle, resources_clean;
	size_t disconnected;

	zassert_true(bt_work_submit(&delete_queue_blocker) >= 0);
	k_thread_resume(host_workq.thread_id);
	zassert_ok(k_sem_take(&delete_queue_blocked, K_SECONDS(1)));

	allocated_chan = allocate_channel();
	chan = allocated_chan;
	zassert_ok(bt_l2cap_br_chan_connect(conn, &chan->chan, LIFETIME_PSM));
	buf = net_buf_alloc(&tx_pool, K_NO_WAIT);
	zassert_not_null(buf);
	sys_slist_append(&chan->_pdu_tx_queue, &buf->node);
	sys_slist_append(&conn->l2cap_data_ready, &chan->_pdu_ready);
	atomic_set(&chan->_pdu_ready_lock, 1);
	ref = atomic_get(&conn->ref);
	zassert_true(k_work_reschedule_for_queue(&lifetime_workq, &chan->retry_work,
						 K_SECONDS(10)) >= 0);
	zassert_true(k_work_reschedule_for_queue(&lifetime_workq, &chan->rtx_work, K_MSEC(1)) >= 0);
	k_work_flush_delayable(&chan->rtx_work, &sync);

	/* Inspect the detached channel while final teardown is blocked. */
	connection_retained = chan->chan.conn == conn;
	retry_idle = k_work_delayable_busy_get(&chan->retry_work) == 0;
	resources_clean =
		sys_slist_is_empty(&chan->_pdu_tx_queue) && atomic_get(&chan->_pdu_ready_lock) == 0;
	disconnected = disconnected_count;
	ref_after = atomic_get(&conn->ref);

	k_sem_give(&delete_queue_unblock);
	check_workqueue_release();
	zassert_true(connection_retained, "Deferred channel lost its ACL connection");
	zassert_true(retry_idle, "Sibling retry work survived deletion");
	zassert_true(resources_clean, "Connection-owned TX resources survived deletion");
	zassert_equal(disconnected, 0, "disconnected() ran before final teardown");
	zassert_equal(ref_after, ref + 1, "Deferred teardown did not retain an ACL reference");
	zassert_equal(atomic_get(&conn->ref), ref, "Deferred teardown leaked an ACL reference");
}

static void connect_during_peer_pairing(void)
{
	struct bt_hci_evt_io_capa_resp *evt;
	struct net_buf *buf = net_buf_alloc(&pdu_pool, K_NO_WAIT);

	zassert_not_null(buf);
	conn->br.features[1][0] |= BIT(0);
	evt = net_buf_add(buf, sizeof(*evt));
	bt_addr_copy(&evt->bdaddr, &conn->br.dst);
	evt->capability = BT_IO_NO_INPUT_OUTPUT;
	evt->oob_data = 0;
	evt->authentication = BT_HCI_NO_BONDING;
	bt_hci_io_capa_resp(buf);
	net_buf_unref(buf);
	zassert_true(atomic_test_bit(conn->flags, BT_CONN_BR_PAIRING));

	zassert_ok(bt_l2cap_br_chan_connect(conn, &security_chan.chan, SECURITY_PSM));
	zassert_equal(security_chan.state, BT_L2CAP_CONNECTING);
	zassert_true(sys_slist_is_empty(&sig_chan()->_pdu_tx_queue));
	zassert_equal(conn->required_sec_level, BT_SECURITY_L1);
	zassert_false(atomic_test_bit(conn->flags, BT_CONN_BR_GENERAL_BONDING));
}

static void check_security_conn_req(void)
{
	struct net_buf *buf = SYS_SLIST_PEEK_HEAD_CONTAINER(&sig_chan()->_pdu_tx_queue, buf,
							 node);

	zassert_not_null(buf);
	zassert_equal(sys_slist_len(&sig_chan()->_pdu_tx_queue), 1);
	zassert_equal(buf->data[4], BT_L2CAP_CONN_REQ);
	zassert_equal(sys_get_le16(&buf->data[8]), SECURITY_PSM);
	zassert_equal(sys_get_le16(&buf->data[10]), security_chan.rx.cid);
}

static void complete_peer_pairing(void)
{
	struct bt_hci_evt_ssp_complete *evt;
	struct net_buf *buf = net_buf_alloc(&pdu_pool, K_NO_WAIT);

	zassert_not_null(buf);
	evt = net_buf_add(buf, sizeof(*evt));
	evt->status = BT_HCI_ERR_SUCCESS;
	bt_addr_copy(&evt->bdaddr, &conn->br.dst);
	bt_hci_ssp_complete(buf);
	net_buf_unref(buf);

	zassert_false(atomic_test_bit(conn->flags, BT_CONN_BR_PAIRING));
}

static void drain_host_work(void)
{
	k_thread_resume(host_workq.thread_id);
	zassert_true(k_work_queue_drain(&host_workq, false) >= 0);
	k_thread_suspend(host_workq.thread_id);
}

static void run_signaling_retry(void)
{
	zassert_true(bt_work_reschedule(&sig_chan()->retry_work, K_NO_WAIT) >= 0);
	drain_host_work();
}

ZTEST(l2cap_br_sig, test_connect_during_peer_pairing)
{
	connect_during_peer_pairing();

	conn->encrypt = 1;
	conn->sec_level = BT_SECURITY_L2;
	bt_conn_security_changed(conn, 0, BT_SECURITY_ERR_SUCCESS);
	check_security_conn_req();

	bt_conn_security_changed(conn, 0, BT_SECURITY_ERR_SUCCESS);
	check_security_conn_req();
}

ZTEST(l2cap_br_sig, test_peer_pairing_signaling_retry)
{
	connect_during_peer_pairing();

	run_signaling_retry();
	complete_peer_pairing();
	run_signaling_retry();
	zassert_equal_ptr(security_chan.chan.conn, conn);
	zassert_equal(security_chan.state, BT_L2CAP_CONNECTING);
	zassert_equal(security_released, 0);
	zassert_true(sys_slist_is_empty(&sig_chan()->_pdu_tx_queue));

	conn->encrypt = 1;
	conn->sec_level = BT_SECURITY_L2;
	bt_conn_security_changed(conn, 0, BT_SECURITY_ERR_SUCCESS);
	check_security_conn_req();

	run_signaling_retry();
	bt_conn_security_changed(conn, 0, BT_SECURITY_ERR_SUCCESS);
	check_security_conn_req();
}

ZTEST(l2cap_br_sig, test_peer_pairing_unrelated_security_request)
{
	connect_during_peer_pairing();

	zassert_equal(bt_conn_set_security(conn, BT_SECURITY_L2), -EBUSY);
	zassert_equal(conn->required_sec_level, BT_SECURITY_L1);
	zassert_equal(auth_command_count, 0);

	complete_peer_pairing();
	run_signaling_retry();
	zassert_equal_ptr(security_chan.chan.conn, conn);
	zassert_equal(security_released, 0);
	zassert_true(sys_slist_is_empty(&sig_chan()->_pdu_tx_queue));

	conn->encrypt = 1;
	conn->sec_level = BT_SECURITY_L2;
	bt_conn_security_changed(conn, 0, BT_SECURITY_ERR_SUCCESS);
	check_security_conn_req();
}

static void check_security_channel_closed(void)
{
	zassert_is_null(security_chan.chan.conn);
	zassert_equal(security_chan.state, BT_L2CAP_DISCONNECTED);
	zassert_equal(security_disconnected, 1);
	zassert_equal(security_released, 1);
	zassert_equal(conn->state, BT_CONN_CONNECTED);
	zassert_true(sys_slist_is_empty(&sig_chan()->_pdu_tx_queue));
}

ZTEST(l2cap_br_sig, test_connect_during_peer_pairing_failure)
{
	connect_during_peer_pairing();

	bt_conn_security_changed(conn, BT_HCI_ERR_AUTH_FAIL, BT_SECURITY_ERR_AUTH_FAIL);
	check_security_channel_closed();

	bt_conn_security_changed(conn, BT_HCI_ERR_AUTH_FAIL, BT_SECURITY_ERR_AUTH_FAIL);
	zassert_equal(security_disconnected, 1);
	zassert_equal(security_released, 1);
}

ZTEST(l2cap_br_sig, test_peer_pairing_retry_then_security_failure)
{
	connect_during_peer_pairing();
	complete_peer_pairing();
	run_signaling_retry();
	zassert_equal(security_released, 0);

	bt_conn_security_changed(conn, BT_HCI_ERR_AUTH_FAIL, BT_SECURITY_ERR_AUTH_FAIL);
	check_security_channel_closed();
}

ZTEST(l2cap_br_sig, test_security_not_started_releases_waiter)
{
	struct k_work_sync sync;

	zassert_true(k_work_submit_to_queue(&lifetime_workq, &security_request) >= 0);
	zassert_ok(k_sem_take(&auth_command_sent, K_SECONDS(1)));
	zassert_equal(conn->required_sec_level, BT_SECURITY_L2);
	zassert_false(atomic_test_bit(conn->flags, BT_CONN_BR_PAIRING));

	zassert_ok(bt_l2cap_br_chan_connect(conn, &security_chan.chan, SECURITY_PSM));
	zassert_equal(security_chan.state, BT_L2CAP_CONNECTING);
	zassert_equal(auth_command_count, 1);
	zassert_true(sys_slist_is_empty(&sig_chan()->_pdu_tx_queue));

	k_sem_give(&auth_command_reply);
	(void)k_work_flush(&security_request, &sync);
	zassert_equal(security_request_result, -EACCES);
	zassert_equal(conn->required_sec_level, BT_SECURITY_L1);
	drain_host_work();
	check_security_channel_closed();
}

ZTEST(l2cap_br_sig, test_peer_pairing_insufficient_security)
{
	security_chan.required_sec_level = BT_SECURITY_L3;
	connect_during_peer_pairing();
	complete_peer_pairing();
	run_signaling_retry();
	zassert_equal(security_released, 0);

	conn->encrypt = 1;
	conn->sec_level = BT_SECURITY_L2;
	bt_conn_security_changed(conn, 0, BT_SECURITY_ERR_SUCCESS);
	check_security_channel_closed();
}

ZTEST(l2cap_br_sig, test_pairing_security_already_sufficient)
{
	conn->encrypt = 1;
	conn->sec_level = BT_SECURITY_L2;
	atomic_set_bit(conn->flags, BT_CONN_BR_PAIRING);

	zassert_ok(bt_l2cap_br_chan_connect(conn, &security_chan.chan, SECURITY_PSM));
	check_security_conn_req();
	zassert_false(atomic_test_bit(conn->flags, BT_CONN_BR_GENERAL_BONDING));
}

ZTEST(l2cap_br_sig, test_pairing_without_encryption_change_times_out)
{
	k_ticks_t expires, remaining;

	connect_during_peer_pairing();
	complete_peer_pairing();

	zassert_equal(security_chan.state, BT_L2CAP_CONNECTING);
	zassert_true(sys_slist_is_empty(&sig_chan()->_pdu_tx_queue));
	remaining = k_work_delayable_remaining_get(&security_chan.rtx_work);
	zassert_within(remaining, k_ms_to_ticks_ceil32(40000), k_ms_to_ticks_ceil32(100));
	expires = k_work_delayable_expires_get(&security_chan.rtx_work);

	for (size_t i = 0; i < 3; i++) {
		k_sleep(K_MSEC(10));
		run_signaling_retry();
		zassert_equal(security_released, 0);
		zassert_equal(k_work_delayable_expires_get(&security_chan.rtx_work), expires);
	}
	remaining = k_work_delayable_remaining_get(&security_chan.rtx_work);

	/* Exercise deferred deletion across two real workqueues. */
	zassert_true(k_work_reschedule_for_queue(&lifetime_workq, &security_chan.rtx_work,
						K_TICKS(remaining)) >= 0);
	k_thread_resume(host_workq.thread_id);
	zassert_ok(k_sem_take(&channel_released, K_SECONDS(41)));
	zassert_true(k_work_queue_drain(&lifetime_workq, false) >= 0);
	zassert_true(k_work_queue_drain(&host_workq, false) >= 0);
	k_thread_suspend(host_workq.thread_id);
	check_security_channel_closed();
}

static void receive_connection_during_peer_pairing(void)
{
	struct net_buf *buf = l2cap_pdu(SIG_CID);

	conn->encrypt = 1;
	conn->sec_level = BT_SECURITY_L2;
	conn->required_sec_level = BT_SECURITY_L2;
	conn->br.features[1][0] |= BIT(0);
	atomic_set_bit(conn->flags, BT_CONN_BR_PAIRING);
	net_buf_add_u8(buf, BT_L2CAP_CONN_REQ);
	net_buf_add_u8(buf, 1);
	net_buf_add_le16(buf, sizeof(struct bt_l2cap_conn_req));
	net_buf_add_le16(buf, SECURITY_PSM);
	net_buf_add_le16(buf, 0x0040);
	send_pdu(buf);

	buf = SYS_SLIST_PEEK_HEAD_CONTAINER(&sig_chan()->_pdu_tx_queue, buf, node);
	zassert_not_null(buf);
	zassert_equal(buf->data[4], BT_L2CAP_CONN_RSP);
	zassert_equal(sys_get_le16(&buf->data[12]), BT_L2CAP_BR_PENDING);
	zassert_equal(sys_get_le16(&buf->data[14]), BT_L2CAP_CS_AUTHEN_PEND);
	zassert_equal_ptr(security_chan.chan.conn, conn);
	zassert_equal(conn->required_sec_level, BT_SECURITY_L2);
	zassert_false(atomic_test_bit(conn->flags, BT_CONN_BR_GENERAL_BONDING));
}

ZTEST(l2cap_br_sig, test_incoming_channel_during_peer_pairing)
{
	receive_connection_during_peer_pairing();

	conn->sec_level = BT_SECURITY_L3;
	bt_conn_security_changed(conn, 0, BT_SECURITY_ERR_SUCCESS);
	zassert_equal(security_chan.state, BT_L2CAP_CONFIG);
	zassert_equal(security_released, 0);
}

static size_t hold_response_buffers(struct net_buf **held, size_t capacity)
{
	struct net_buf_pool *pool;
	struct net_buf *pending;
	size_t count = 0;

	pending = SYS_SLIST_PEEK_HEAD_CONTAINER(&sig_chan()->_pdu_tx_queue, pending, node);
	pool = net_buf_pool_get(pending->pool_id);
	while (count < CONFIG_BT_L2CAP_SIG_TX_BUF_COUNT &&
	       (held[count] = net_buf_alloc(pool, K_NO_WAIT))) {
		count++;
	}
	while (count < capacity &&
	       (held[count] = bt_l2cap_create_pdu_timeout(NULL, 0, K_NO_WAIT))) {
		count++;
	}

	return count;
}

ZTEST(l2cap_br_sig, test_incoming_pairing_keeps_deadline_while_response_waits_for_buffer)
{
	struct net_buf *held[CONFIG_BT_L2CAP_SIG_TX_BUF_COUNT + CONFIG_BT_L2CAP_TX_BUF_COUNT];
	k_ticks_t expires;
	size_t count;

	receive_connection_during_peer_pairing();
	count = hold_response_buffers(held, ARRAY_SIZE(held));
	expires = k_work_delayable_expires_get(&security_chan.rtx_work);
	conn->sec_level = BT_SECURITY_L3;
	bt_conn_security_changed(conn, 0, BT_SECURITY_ERR_SUCCESS);
	while (count > 0) {
		net_buf_unref(held[--count]);
	}

	zassert_equal(security_chan.state, BT_L2CAP_CONNECTING);
	zassert_true(k_work_delayable_is_pending(&security_chan.rtx_work));
	zassert_equal(k_work_delayable_expires_get(&security_chan.rtx_work), expires);
	zassert_equal(sys_slist_len(&sig_chan()->_pdu_tx_queue), 1);

	zassert_true(bt_work_reschedule(&security_chan.retry_work, K_NO_WAIT) >= 0);
	drain_host_work();
	zassert_equal(security_chan.state, BT_L2CAP_CONFIG);
	zassert_equal(security_released, 0);
}

ZTEST(l2cap_br_sig, test_incoming_pairing_without_encryption_change_times_out)
{
	struct net_buf *buf;
	k_ticks_t remaining;

	receive_connection_during_peer_pairing();
	complete_peer_pairing();
	run_signaling_retry();
	zassert_equal(security_chan.state, BT_L2CAP_CONNECTING);

	remaining = k_work_delayable_remaining_get(&security_chan.rtx_work);
	zassert_within(remaining, k_ms_to_ticks_ceil32(40000), k_ms_to_ticks_ceil32(100));
	k_thread_resume(host_workq.thread_id);
	zassert_ok(k_sem_take(&channel_released, K_SECONDS(41)));
	zassert_true(k_work_queue_drain(&host_workq, false) >= 0);
	k_thread_suspend(host_workq.thread_id);

	zassert_equal(sys_slist_len(&sig_chan()->_pdu_tx_queue), 2);
	buf = SYS_SLIST_PEEK_TAIL_CONTAINER(&sig_chan()->_pdu_tx_queue, buf, node);
	zassert_equal(buf->data[4], BT_L2CAP_CONN_RSP);
	zassert_equal(buf->data[5], 1);
	zassert_equal(sys_get_le16(&buf->data[10]), 0x0040);
	zassert_equal(sys_get_le16(&buf->data[12]), BT_L2CAP_BR_ERR_SEC_BLOCK);
	zassert_is_null(security_chan.chan.conn);
	zassert_equal(security_disconnected, 1);
	zassert_equal(security_released, 1);
	zassert_equal(conn->state, BT_CONN_CONNECTED);
}

ZTEST(l2cap_br_sig, test_incoming_pairing_timeout_with_no_response_buffers)
{
	struct net_buf *held[CONFIG_BT_L2CAP_SIG_TX_BUF_COUNT + CONFIG_BT_L2CAP_TX_BUF_COUNT];
	size_t count;
	int err;

	receive_connection_during_peer_pairing();
	count = hold_response_buffers(held, ARRAY_SIZE(held));

	zassert_true(bt_work_reschedule(&security_chan.rtx_work, K_NO_WAIT) >= 0);
	k_thread_resume(host_workq.thread_id);
	err = k_sem_take(&channel_released, K_SECONDS(1));
	k_thread_suspend(host_workq.thread_id);
	while (count > 0) {
		net_buf_unref(held[--count]);
	}

	zassert_ok(err, "Channel must be released before response buffers become available");
	zassert_equal(sys_slist_len(&sig_chan()->_pdu_tx_queue), 1);
	zassert_equal(security_disconnected, 1);
	zassert_equal(security_released, 1);
	zassert_equal(conn->state, BT_CONN_CONNECTED);
}

/* Each Echo Request callback sees exactly the data of that request, although
 * another request follows in the same signaling packet and the other callback
 * consumes the data.
 */
ZTEST(l2cap_br_sig, test_echo_req)
{
	struct net_buf *buf = l2cap_pdu(SIG_CID);

	add_sig_cmd(buf, ECHO_REQ, 1, "abc");
	add_sig_cmd(buf, ECHO_REQ, 2, "xy");
	send_pdu(buf);

	ARRAY_FOR_EACH_PTR(echo_log, rec) {
		zassert_equal(rec->count, 2);
		check(rec, 0, 1, "abc");
		check(rec, 1, 2, "xy");
	}
}

/* Each Echo Response callback sees exactly the data of the response */
ZTEST(l2cap_br_sig, test_echo_rsp)
{
	struct net_buf *buf;
	uint8_t ident;

	ident = send_echo_req();

	buf = l2cap_pdu(SIG_CID);
	add_sig_cmd(buf, ECHO_RSP, ident, "pq");
	add_sig_cmd(buf, ECHO_REQ, (uint8_t)(ident + 1U), "z");
	send_pdu(buf);

	ARRAY_FOR_EACH_PTR(echo_rsp_log, rec) {
		zassert_equal(rec->count, 1);
		check(rec, 0, 0, "pq");
	}
}

/* Each connectionless callback sees the whole data, although the other one consumes it */
ZTEST(l2cap_br_sig, test_connless_recv)
{
	struct net_buf *buf = l2cap_pdu(CONNLESS_CID);

	net_buf_add_le16(buf, CONNLESS_PSM);
	net_buf_add_mem(buf, "hello", strlen("hello"));
	send_pdu(buf);

	ARRAY_FOR_EACH_PTR(connless_log, rec) {
		zassert_equal(rec->count, 1);
		check(rec, 0, 0, "hello");
	}
}

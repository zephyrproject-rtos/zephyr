/*
 * Copyright (c) 2026 Jose M. Requena Plens
 * SPDX-License-Identifier: Apache-2.0
 */

/* bt_iso_big_terminate() for a broadcaster, against the shared fake controller: LE BIG Terminate
 * follows the command and ends the BIG, and a BIG that is still being created is not terminated.
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/gap.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/hci_types.h>
#include <zephyr/bluetooth/iso.h>
#include <zephyr/kernel.h>
#include <zephyr/net_buf.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include <fake_hci.h>

#include "common.h"

/* Queue LE BIG Terminate right after the response to LE Terminate BIG, so that the host handles
 * it before a caller of a lower priority than the RX workqueue resumes
 */
static bool ctlr_term_evt_with_rsp;

/* The advertising set of the BIG */
static struct bt_le_ext_adv *adv;

static void big_complete_evt(uint8_t status)
{
	struct bt_hci_evt_le_big_complete *evt;
	const uint8_t len =
		(status == BT_HCI_ERR_SUCCESS) ? sizeof(*evt) + sizeof(uint16_t) : sizeof(*evt);
	struct net_buf *buf;

	buf = fake_hci_le_meta_evt(BT_HCI_EVT_LE_BIG_COMPLETE, len);
	evt = net_buf_add(buf, len);
	(void)memset(evt, 0, len);
	evt->status = status;
	evt->big_handle = BIG_HANDLE;

	if (status == BT_HCI_ERR_SUCCESS) {
		sys_put_le24(BT_HCI_LE_TRANSPORT_LATENCY_BIG_MIN, evt->latency);
		evt->phy = BT_HCI_LE_PHY_2M;
		evt->nse = 1U;
		evt->bn = 1U;
		evt->irc = 1U;
		evt->max_pdu = sys_cpu_to_le16(ISO_SDU_SIZE);
		evt->iso_interval = sys_cpu_to_le16(BT_ISO_ISO_INTERVAL_MIN);
		evt->num_bis = 1U;
		evt->handle[0] = sys_cpu_to_le16(BIS_HANDLE);
	}

	fake_hci_recv(buf);
}

/* The controller creates its pending BIG, or fails to */
static void ctlr_big_complete(uint8_t status)
{
	zassert_equal(ctlr.big, CTLR_BIG_PENDING, "No pending BIG in the controller");
	ctlr.big = (status == BT_HCI_ERR_SUCCESS) ? CTLR_BIG_ESTABLISHED : CTLR_BIG_NONE;

	big_complete_evt(status);
}

static void big_terminate_evt(uint8_t reason, bool queue)
{
	struct bt_hci_evt_le_big_terminate *evt;
	struct net_buf *buf;

	buf = fake_hci_le_meta_evt(BT_HCI_EVT_LE_BIG_TERMINATE, sizeof(*evt));
	evt = net_buf_add(buf, sizeof(*evt));
	evt->big_handle = BIG_HANDLE;
	evt->reason = reason;

	if (queue) {
		ctlr_queue(buf);
	} else {
		fake_hci_recv(buf);
	}
}

/* LE Terminate BIG is answered with a Command Status, and LE BIG Terminate follows: when the test
 * sends it, or with the response if ctlr_term_evt_with_rsp is set. The controller does not
 * terminate a BIG that it has not created yet.
 */
static void le_terminate_big(uint16_t opcode, struct net_buf *buf)
{
	const struct bt_hci_cp_le_terminate_big *cp = (const void *)buf->data;

	zassert_equal(cp->big_handle, BIG_HANDLE, "Terminating BIG handle %u", cp->big_handle);
	ctlr.term_count++;

	if (ctlr.term_status != BT_HCI_ERR_SUCCESS) {
		fake_hci_cmd_status(opcode, ctlr.term_status);
	} else if (ctlr.big != CTLR_BIG_ESTABLISHED) {
		fake_hci_cmd_status(opcode, BT_HCI_ERR_CMD_DISALLOWED);
	} else {
		ctlr.big = CTLR_BIG_NONE;
		ctlr.big_terminated = ctlr.big_count;
		fake_hci_cmd_status(opcode, BT_HCI_ERR_SUCCESS);

		if (ctlr_term_evt_with_rsp) {
			big_terminate_evt(BT_HCI_ERR_LOCALHOST_TERM_CONN, true);
		}
	}
}

bool broadcaster_ctlr_cmd(uint16_t opcode, struct net_buf *buf)
{
	switch (opcode) {
	case BT_HCI_OP_LE_CREATE_BIG:
		ctlr_big_create(opcode, buf);
		return true;
	case BT_HCI_OP_LE_TERMINATE_BIG:
		le_terminate_big(opcode, buf);
		return true;
	default:
		return false;
	}
}

/* The controller has sent the ISO data packets that it had received on the BIS */
static void ctlr_iso_completed(uint16_t count)
{
	struct bt_hci_evt_num_completed_packets *evt;
	const uint8_t len = sizeof(*evt) + sizeof(evt->h[0]);
	struct net_buf *buf;

	buf = fake_hci_evt(BT_HCI_EVT_NUM_COMPLETED_PACKETS, len);
	evt = net_buf_add(buf, len);
	evt->num_handles = 1U;
	evt->h[0].handle = sys_cpu_to_le16(BIS_HANDLE);
	evt->h[0].count = sys_cpu_to_le16(count);
	fake_hci_recv(buf);
}

static int big_create(void)
{
	struct bt_iso_chan *channels[] = {&bis};
	struct bt_iso_big_create_param param = {
		.bis_channels = channels,
		.num_bis = ARRAY_SIZE(channels),
		.interval = 10000U,
		.latency = 10U,
		.packing = BT_ISO_PACKING_SEQUENTIAL,
		.framing = BT_ISO_FRAMING_UNFRAMED,
	};

	return bt_iso_big_create(adv, &param, &big);
}

static void big_create_pending(void)
{
	zassert_ok(bt_le_ext_adv_create(BT_LE_EXT_ADV_NCONN, NULL, &adv),
		   "Creating the advertising set failed");
	zassert_ok(bt_le_per_adv_set_param(adv, BT_LE_PER_ADV_DEFAULT),
		   "Setting the PA parameters failed");
	zassert_ok(big_create(), "Creating the BIG failed");
	zassert_equal(ctlr.big, CTLR_BIG_PENDING, "BIG not pending in the controller");
	zassert_equal(bis.state, BT_ISO_STATE_CONNECTING, "BIS in state %u", bis.state);
}

static void big_created(void)
{
	big_create_pending();
	ctlr_big_complete(BT_HCI_ERR_SUCCESS);
	k_sleep(SETTLE);
	zassert_equal(reported.connected_count, 1U, "BIG not created");
	zassert_equal(reported.started_count, 1U, "BIG started %u times", reported.started_count);
}

/* Terminate the BIG that the test leaves created */
static void big_terminate_created(void)
{
	const unsigned int count = reported.stopped_count;

	zassert_equal(ctlr.big, CTLR_BIG_ESTABLISHED, "No BIG in the controller");
	zassert_ok(bt_iso_big_terminate(big), "Terminating the BIG failed");
	zassert_equal(reported.stopped_count, count, "BIG stopped before the event");

	big_terminate_evt(BT_HCI_ERR_LOCALHOST_TERM_CONN, false);
	zassert_equal(reported.stopped_count, count + 1U, "BIG stopped %u times",
		      reported.stopped_count - count);
	zassert_equal(reported.stopped_reason, BT_HCI_ERR_LOCALHOST_TERM_CONN,
		      "BIG stopped with 0x%02x", reported.stopped_reason);
	zassert_equal(bis.state, BT_ISO_STATE_DISCONNECTED, "BIS in state %u", bis.state);
}

static void *setup(void)
{
	common_setup();

	return NULL;
}

static void before(void *fixture)
{
	ARG_UNUSED(fixture);

	ctlr_term_evt_with_rsp = false;
	common_before();
}

static void after(void *fixture)
{
	ARG_UNUSED(fixture);

	common_after();
	adv = NULL;
}

ZTEST_SUITE(iso_big_term_broadcaster, NULL, setup, before, after, NULL);

/* LE BIG Terminate follows the command and stops the BIG. Until then the BIS is disconnecting,
 * and a second call returns -EALREADY.
 */
static ZTEST(iso_big_term_broadcaster, test_created)
{
	big_created();

	zassert_ok(bt_iso_big_terminate(big), "Terminating the BIG failed");
	zassert_equal(bis.state, BT_ISO_STATE_DISCONNECTING, "BIS in state %u", bis.state);
	zassert_equal(bt_iso_big_terminate(big), -EALREADY, "Second termination not refused");
	zassert_equal(reported.stopped_count, 0U, "BIG stopped before the event");

	big_terminate_evt(BT_HCI_ERR_LOCALHOST_TERM_CONN, false);
	zassert_equal(reported.stopped_count, 1U, "BIG stopped %u times", reported.stopped_count);
	zassert_equal(reported.stopped_reason, BT_HCI_ERR_LOCALHOST_TERM_CONN,
		      "BIG stopped with 0x%02x", reported.stopped_reason);
	zassert_equal(reported.disconnected_count, 1U, "BIS disconnected %u times",
		      reported.disconnected_count);
	zassert_equal(reported.disconnected_reason, BT_HCI_ERR_LOCALHOST_TERM_CONN,
		      "BIS disconnected with 0x%02x", reported.disconnected_reason);
	zassert_equal(bis.state, BT_ISO_STATE_DISCONNECTED, "BIS in state %u", bis.state);
	zassert_equal(ctlr.term_count, 1U, "LE Terminate BIG sent %u times", ctlr.term_count);
	zassert_equal(ctlr.big_terminated, 1U, "BIG not terminated in the controller");
}

/* A termination that the controller refuses restores the state of the BIS, and a later one sends
 * the command again
 */
static ZTEST(iso_big_term_broadcaster, test_refused)
{
	big_created();

	ctlr.term_status = BT_HCI_ERR_CMD_DISALLOWED;
	zassert_equal(bt_iso_big_terminate(big), -EACCES, "Refused termination did not fail");
	zassert_equal(bis.state, BT_ISO_STATE_CONNECTED, "BIS left in state %u", bis.state);
	zassert_equal(reported.stopped_count, 0U, "BIG stopped %u times", reported.stopped_count);

	ctlr.term_status = BT_HCI_ERR_SUCCESS;
	big_terminate_created();
	zassert_equal(ctlr.term_count, 2U, "LE Terminate BIG sent %u times", ctlr.term_count);
}

/* The BIS sends an SDU that the controller does not have a buffer for while the termination
 * waits for the command buffer, and the controller then refuses the termination. The SDU is sent
 * once the BIS is connected again.
 */
NET_BUF_POOL_FIXED_DEFINE(sdu_pool, 2, BT_ISO_SDU_BUF_SIZE(ISO_SDU_SIZE),
			  CONFIG_BT_CONN_TX_USER_DATA_SIZE, NULL);

static void send_sdu(uint16_t seq_num)
{
	struct net_buf *buf;

	buf = net_buf_alloc(&sdu_pool, K_NO_WAIT);
	zassert_not_null(buf, "No SDU buffer");
	net_buf_reserve(buf, BT_ISO_CHAN_SEND_RESERVE);
	/* With its header, the SDU fits in one ISO data packet */
	(void)memset(net_buf_add(buf, ISO_SDU_SIZE / 2U), 0, ISO_SDU_SIZE / 2U);
	zassert_ok(bt_iso_chan_send(&bis, buf, seq_num), "Sending SDU %u failed", seq_num);
}

static ZTEST(iso_big_term_broadcaster, test_refused_queued_sdu)
{
	big_created();

	/* The controller has one ISO buffer, which the first SDU takes */
	send_sdu(0U);
	send_sdu(1U);
	k_sleep(SETTLE);
	zassert_equal(ctlr.iso_count, 1U, "Controller got %u ISO data packets", ctlr.iso_count);

	ctlr_hold();
	term_start(CALLER_PREEMPT);
	k_sleep(SETTLE);
	zassert_equal(term_err, -EINPROGRESS, "bt_iso_big_terminate() did not wait (err %d)",
		      term_err);
	zassert_equal(bis.state, BT_ISO_STATE_DISCONNECTING, "BIS in state %u", bis.state);

	/* The buffer is free, and the disconnecting BIS does not send */
	ctlr_iso_completed(1U);
	k_sleep(SETTLE);
	zassert_equal(ctlr.iso_count, 1U, "Controller got %u ISO data packets", ctlr.iso_count);

	ctlr.term_status = BT_HCI_ERR_CMD_DISALLOWED;
	ctlr_release();
	zassert_equal(term_join(), -EACCES, "Refused termination returned %d", term_err);
	zassert_equal(bis.state, BT_ISO_STATE_CONNECTED, "BIS left in state %u", bis.state);
	k_sleep(SETTLE);
	zassert_equal(ctlr.iso_count, 2U, "Controller got %u ISO data packets", ctlr.iso_count);

	ctlr.term_status = BT_HCI_ERR_SUCCESS;
	big_terminate_created();
}

/* A BIG that the controller is still creating is not terminated: the call returns -EBUSY and
 * sends no command, and the BIG is created as if the call had not been made.
 */
static ZTEST(iso_big_term_broadcaster, test_pending)
{
	big_create_pending();

	zassert_equal(bt_iso_big_terminate(big), -EBUSY, "Pending BIG not refused");
	zassert_equal(ctlr.term_count, 0U, "LE Terminate BIG sent %u times", ctlr.term_count);
	zassert_equal(bis.state, BT_ISO_STATE_CONNECTING, "BIS in state %u", bis.state);

	ctlr_big_complete(BT_HCI_ERR_SUCCESS);
	k_sleep(SETTLE);
	zassert_equal(reported.connected_count, 1U, "BIS connected %u times",
		      reported.connected_count);
	zassert_equal(reported.started_count, 1U, "BIG started %u times", reported.started_count);
	zassert_equal(bis.state, BT_ISO_STATE_CONNECTED, "BIS in state %u", bis.state);
	zassert_equal(reported.stopped_count, 0U, "BIG stopped %u times", reported.stopped_count);

	big_terminate_created();
	zassert_equal(ctlr.term_count, 1U, "LE Terminate BIG sent %u times", ctlr.term_count);
}

/* As above, with a BIG that the controller then fails to create: it stops once, with the status
 * of LE Create BIG Complete, and was never started.
 */
static ZTEST(iso_big_term_broadcaster, test_pending_then_failed)
{
	big_create_pending();

	zassert_equal(bt_iso_big_terminate(big), -EBUSY, "Pending BIG not refused");

	ctlr_big_complete(BT_HCI_ERR_UNSUPP_FEATURE_PARAM_VAL);
	k_sleep(SETTLE);
	zassert_equal(reported.connected_count, 0U, "BIS connected %u times",
		      reported.connected_count);
	zassert_equal(reported.started_count, 0U, "BIG started %u times", reported.started_count);
	zassert_equal(reported.stopped_count, 1U, "BIG stopped %u times", reported.stopped_count);
	zassert_equal(reported.stopped_reason, BT_HCI_ERR_UNSUPP_FEATURE_PARAM_VAL,
		      "BIG stopped with 0x%02x", reported.stopped_reason);
	zassert_equal(ctlr.term_count, 0U, "LE Terminate BIG sent %u times", ctlr.term_count);

	/* The BIG handle is free again */
	zassert_ok(big_create(), "Creating the BIG again failed");
	ctlr_big_complete(BT_HCI_ERR_SUCCESS);
	k_sleep(SETTLE);
	zassert_equal(reported.connected_count, 1U, "BIG not created");
	big_terminate_created();
}

/* LE Create BIG Complete is being handled, and the connected callback of the BIS blocks, as it
 * does in bt_iso_setup_data_path(). A call from another thread meanwhile returns -EBUSY and sends
 * no command, so that the BIS is left connected once the callback returns.
 */
static ZTEST(iso_big_term_broadcaster, test_connected_blocked)
{
	big_create_pending();

	connected_block();
	ctlr_big_complete(BT_HCI_ERR_SUCCESS);
	connected_wait_blocked();

	zassert_equal(bt_iso_big_terminate(big), -EBUSY, "BIG being reported created not refused");
	zassert_equal(ctlr.term_count, 0U, "LE Terminate BIG sent %u times", ctlr.term_count);

	connected_unblock();
	k_sleep(SETTLE);
	zassert_equal(reported.connected_count, 1U, "BIS connected %u times",
		      reported.connected_count);
	zassert_equal(reported.started_count, 1U, "BIG started %u times", reported.started_count);
	zassert_equal(bis.state, BT_ISO_STATE_CONNECTED, "BIS in state %u", bis.state);
	zassert_equal(reported.stopped_count, 0U, "BIG stopped %u times", reported.stopped_count);

	big_terminate_created();
	zassert_equal(ctlr.term_count, 1U, "LE Terminate BIG sent %u times", ctlr.term_count);
}

/* LE BIG Terminate comes with the response, and a BIG is created from the stopped callback, which
 * takes the BIG handle and the BIG of the one that stopped. Whether the caller resumes after that
 * (a caller of a lower priority than the RX workqueue) or before, it leaves the new BIG alone.
 */
static void stopped_with_rsp(int prio)
{
	big_created();
	ctlr_term_evt_with_rsp = true;
	on_stopped = big_create;

	term_start(prio);
	zassert_ok(term_join(), "Terminating the BIG failed");
	k_sleep(SETTLE);

	zassert_equal(reported.stopped_count, 1U, "BIG stopped %u times", reported.stopped_count);
	zassert_equal(reported.stopped_reason, BT_HCI_ERR_LOCALHOST_TERM_CONN,
		      "BIG stopped with 0x%02x", reported.stopped_reason);
	zassert_equal(ctlr.term_count, 1U, "LE Terminate BIG sent %u times", ctlr.term_count);

	zassert_ok(on_stopped_err, "Creating a BIG from the stopped callback failed (err %d)",
		   on_stopped_err);
	zassert_equal(ctlr.big_count, 2U, "Controller created %u BIGs", ctlr.big_count);
	zassert_equal(ctlr.big, CTLR_BIG_PENDING, "New BIG not pending in the controller");
	zassert_equal(bis.state, BT_ISO_STATE_CONNECTING, "BIS of the new BIG in state %u",
		      bis.state);
	/* The new BIG is being created, and not being terminated */
	zassert_equal(bt_iso_big_terminate(big), -EBUSY, "New BIG not pending in the host");

	ctlr_term_evt_with_rsp = false;
	ctlr_big_complete(BT_HCI_ERR_SUCCESS);
	k_sleep(SETTLE);
	zassert_equal(reported.connected_count, 2U, "New BIG not created");
	zassert_equal(bis.state, BT_ISO_STATE_CONNECTED, "BIS of the new BIG in state %u",
		      bis.state);

	big_terminate_created();
	zassert_equal(reported.stopped_count, 2U, "BIG stopped %u times", reported.stopped_count);
}

static ZTEST(iso_big_term_broadcaster, test_stopped_with_rsp_preempt)
{
	stopped_with_rsp(CALLER_PREEMPT);
}

static ZTEST(iso_big_term_broadcaster, test_stopped_with_rsp_coop)
{
	stopped_with_rsp(CALLER_COOP);
}

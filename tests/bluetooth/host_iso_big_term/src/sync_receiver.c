/*
 * Copyright (c) 2026 Jose M. Requena Plens
 * SPDX-License-Identifier: Apache-2.0
 */

/* bt_iso_big_terminate() for a sync receiver, against the shared fake controller, with the events
 * that end a BIG sync sent at chosen points of the termination: before and after the caller
 * resumes from the command, and while the caller waits for a command buffer.
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/bluetooth/addr.h>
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

#define PA_SYNC_HANDLE 0x0001U
#define PA_SID         0x01U

/* Establish a pending BIG sync before the terminate command ends it, and send its event before
 * the response (handled before the response) or only queue it (handled after the response).
 */
static bool ctlr_sync_before_term;
static bool ctlr_sync_evt_handled_first;
/* Have the event that cancels a pending BIG sync handled before the response, as when the
 * response reaches the host late
 */
static bool ctlr_cancel_evt_first;
/* Lose the established BIG sync before the terminate command, with LE BIG Sync Lost handled
 * after the response
 */
static bool ctlr_lose_before_term;

static void big_sync_established_evt(uint8_t status, bool queue)
{
	struct bt_hci_evt_le_big_sync_established *evt;
	const uint8_t len =
		(status == BT_HCI_ERR_SUCCESS) ? sizeof(*evt) + sizeof(uint16_t) : sizeof(*evt);
	struct net_buf *buf;

	buf = fake_hci_le_meta_evt(BT_HCI_EVT_LE_BIG_SYNC_ESTABLISHED, len);
	evt = net_buf_add(buf, len);
	(void)memset(evt, 0, len);
	evt->status = status;
	evt->big_handle = BIG_HANDLE;

	if (status == BT_HCI_ERR_SUCCESS) {
		evt->nse = 1U;
		evt->bn = 1U;
		evt->irc = 1U;
		evt->max_pdu = sys_cpu_to_le16(ISO_SDU_SIZE);
		evt->iso_interval = sys_cpu_to_le16(BT_ISO_ISO_INTERVAL_MIN);
		evt->num_bis = 1U;
		evt->handle[0] = sys_cpu_to_le16(BIS_HANDLE);
	}

	if (queue) {
		ctlr_queue(buf);
	} else {
		fake_hci_recv(buf);
	}
}

/* The controller establishes its pending BIG sync */
static void ctlr_big_establish(void)
{
	zassert_equal(ctlr.big, CTLR_BIG_PENDING, "No pending BIG sync in the controller");
	ctlr.big = CTLR_BIG_ESTABLISHED;

	big_sync_established_evt(BT_HCI_ERR_SUCCESS, false);
}

static void big_sync_lost_evt(uint8_t reason, bool queue)
{
	struct bt_hci_evt_le_big_sync_lost *evt;
	struct net_buf *buf;

	buf = fake_hci_le_meta_evt(BT_HCI_EVT_LE_BIG_SYNC_LOST, sizeof(*evt));
	evt = net_buf_add(buf, sizeof(*evt));
	evt->big_handle = BIG_HANDLE;
	evt->reason = reason;

	if (queue) {
		ctlr_queue(buf);
	} else {
		fake_hci_recv(buf);
	}
}

/* The controller loses its BIG sync */
static void ctlr_big_lose(uint8_t reason)
{
	zassert_equal(ctlr.big, CTLR_BIG_ESTABLISHED, "No BIG sync in the controller");
	ctlr.big = CTLR_BIG_NONE;

	big_sync_lost_evt(reason, false);
}

/* The response comes after an LE BIG Sync Established event of a BIG sync that the controller
 * established before it got the command, and before the one of a BIG sync that it cancels, unless
 * ctlr_cancel_evt_first is set.
 */
static void le_big_terminate_sync(uint16_t opcode, struct net_buf *buf)
{
	const struct bt_hci_cp_le_big_terminate_sync *cp = (const void *)buf->data;
	struct bt_hci_rp_le_big_terminate_sync *rp;
	struct net_buf *evt;
	bool cancelled;

	zassert_equal(cp->big_handle, BIG_HANDLE, "Terminating BIG handle %u", cp->big_handle);
	ctlr.term_count++;

	if (ctlr.big == CTLR_BIG_ESTABLISHED && ctlr_lose_before_term) {
		ctlr.big = CTLR_BIG_NONE;
		big_sync_lost_evt(BT_HCI_ERR_CONN_TIMEOUT, true);
	}

	if (ctlr.big == CTLR_BIG_PENDING && ctlr_sync_before_term) {
		ctlr.big = CTLR_BIG_ESTABLISHED;
		big_sync_established_evt(BT_HCI_ERR_SUCCESS, !ctlr_sync_evt_handled_first);
	}

	cancelled = (ctlr.big == CTLR_BIG_PENDING);

	evt = fake_hci_cmd_complete(opcode, sizeof(*rp));
	rp = net_buf_add(evt, sizeof(*rp));
	rp->big_handle = cp->big_handle;
	if (ctlr.term_status != BT_HCI_ERR_SUCCESS) {
		rp->status = ctlr.term_status;
		cancelled = false;
	} else if (ctlr.big == CTLR_BIG_NONE) {
		rp->status = BT_HCI_ERR_UNKNOWN_ADV_IDENTIFIER;
	} else {
		rp->status = BT_HCI_ERR_SUCCESS;
		ctlr.big = CTLR_BIG_NONE;
		ctlr.big_terminated = ctlr.big_count;
	}

	if (cancelled && ctlr_cancel_evt_first) {
		big_sync_established_evt(BT_HCI_ERR_OP_CANCELLED_BY_HOST, false);
		cancelled = false;
	}

	fake_hci_recv(evt);

	if (cancelled) {
		big_sync_established_evt(BT_HCI_ERR_OP_CANCELLED_BY_HOST, false);
	}
}

bool sync_receiver_ctlr_cmd(uint16_t opcode, struct net_buf *buf)
{
	switch (opcode) {
	case BT_HCI_OP_LE_BIG_CREATE_SYNC:
		ctlr_big_create(opcode, buf);
		return true;
	case BT_HCI_OP_LE_BIG_TERMINATE_SYNC:
		le_big_terminate_sync(opcode, buf);
		return true;
	default:
		return false;
	}
}

static struct bt_le_per_adv_sync *pa_sync;
static K_SEM_DEFINE(pa_synced_sem, 0, 1);

static void pa_synced(struct bt_le_per_adv_sync *sync, struct bt_le_per_adv_sync_synced_info *info)
{
	ARGS_UNUSED(sync, info);

	k_sem_give(&pa_synced_sem);
}

static struct bt_le_per_adv_sync_cb pa_sync_cb = {
	.synced = pa_synced,
};

static void sync_pa(void)
{
	struct bt_le_per_adv_sync_param param = {
		.sid = PA_SID,
		.timeout = BT_GAP_PER_ADV_MAX_TIMEOUT,
	};
	struct bt_hci_evt_le_per_adv_sync_established *evt;
	struct net_buf *buf;

	bt_addr_le_copy(&param.addr, &fake_hci_peer_addr);
	zassert_ok(bt_le_per_adv_sync_create(&param, &pa_sync), "Creating the PA sync failed");

	buf = fake_hci_le_meta_evt(BT_HCI_EVT_LE_PER_ADV_SYNC_ESTABLISHED, sizeof(*evt));
	evt = net_buf_add(buf, sizeof(*evt));
	(void)memset(evt, 0, sizeof(*evt));
	evt->status = BT_HCI_ERR_SUCCESS;
	evt->handle = sys_cpu_to_le16(PA_SYNC_HANDLE);
	evt->sid = PA_SID;
	bt_addr_le_copy(&evt->adv_addr, &fake_hci_peer_addr);
	evt->phy = BT_HCI_LE_PHY_1M;
	evt->interval = sys_cpu_to_le16(BT_GAP_PER_ADV_MIN_INTERVAL);
	fake_hci_recv(buf);

	zassert_ok(k_sem_take(&pa_synced_sem, TEST_TIMEOUT), "No PA sync");
}

static struct bt_iso_big_sync_param big_sync_param(struct bt_iso_chan **channels)
{
	return (struct bt_iso_big_sync_param){
		.bis_channels = channels,
		.num_bis = 1U,
		.bis_bitfield = BT_ISO_BIS_INDEX_BIT(1),
		.mse = BT_ISO_SYNC_MSE_ANY,
		.sync_timeout = BT_ISO_SYNC_TIMEOUT_MIN,
	};
}

static int big_sync(void)
{
	struct bt_iso_chan *channels[] = {&bis};
	struct bt_iso_big_sync_param param = big_sync_param(channels);

	return bt_iso_big_sync(pa_sync, &param, &big);
}

static void big_sync_pending(void)
{
	zassert_ok(big_sync(), "Creating the BIG sync failed");
	zassert_equal(ctlr.big, CTLR_BIG_PENDING, "BIG sync not pending in the controller");
}

static void big_sync_established(void)
{
	const unsigned int count = reported.connected_count;

	big_sync_pending();
	ctlr_big_establish();
	k_sleep(SETTLE);
	zassert_equal(reported.connected_count, count + 1U, "BIG sync not established");
}

/* Terminate the BIG sync that the test leaves established */
static void big_terminate_established(void)
{
	const unsigned int count = reported.stopped_count;

	zassert_equal(ctlr.big, CTLR_BIG_ESTABLISHED, "No BIG sync in the controller");
	zassert_ok(bt_iso_big_terminate(big), "Terminating the BIG sync failed");
	zassert_equal(reported.stopped_count, count + 1U, "BIG stopped %u times",
		      reported.stopped_count - count);
	zassert_equal(reported.stopped_reason, BT_HCI_ERR_LOCALHOST_TERM_CONN,
		      "BIG stopped with 0x%02x", reported.stopped_reason);
	zassert_equal(ctlr.big, CTLR_BIG_NONE, "BIG sync left in the controller");
}

/* Called once from the next allocation of a connection, such as the one of a BIS */
static void (*on_conn_new)(void);

struct bt_conn *__real_bt_conn_new(struct bt_conn *conns, size_t size);

struct bt_conn *__wrap_bt_conn_new(struct bt_conn *conns, size_t size)
{
	if (on_conn_new != NULL) {
		void (*func)(void) = on_conn_new;

		on_conn_new = NULL;
		func();
	}

	return __real_bt_conn_new(conns, size);
}

static K_THREAD_STACK_DEFINE(other_sync_stack, 2048);
static struct k_thread other_sync_thread;
static bool other_sync_started;
static int other_sync_err;

static void other_sync_entry(void *p1, void *p2, void *p3)
{
	struct bt_iso_chan other_bis = {
		.ops = bis.ops,
		.qos = bis.qos,
	};
	struct bt_iso_chan *channels[] = {&other_bis};
	struct bt_iso_big_sync_param param = big_sync_param(channels);
	struct bt_iso_big *other_big;

	ARGS_UNUSED(p1, p2, p3);

	other_sync_err = bt_iso_big_sync(pa_sync, &param, &other_big);
}

static void other_sync_start(void)
{
	other_sync_started = true;
	(void)k_thread_create(&other_sync_thread, other_sync_stack,
			      K_THREAD_STACK_SIZEOF(other_sync_stack), other_sync_entry, NULL, NULL,
			      NULL, CALLER_COOP, 0, K_NO_WAIT);
	k_sleep(SETTLE);
}

/* Ends what a failed test may have left behind */
static void other_sync_clean_up(void)
{
	on_conn_new = NULL;

	if (other_sync_started) {
		if (k_thread_join(&other_sync_thread, TEST_TIMEOUT) != 0) {
			k_thread_abort(&other_sync_thread);
		}
		other_sync_started = false;
	}
}

static void *setup(void)
{
	static bool registered;

	common_setup();

	/* With CONFIG_ZTEST_REPEAT the suite is set up more than once */
	if (!registered) {
		zassert_ok(bt_le_per_adv_sync_cb_register(&pa_sync_cb),
			   "Registering the PA callbacks failed");
		registered = true;
	}

	return NULL;
}

/* Each test starts from a new PA sync */
static void before(void *fixture)
{
	ARG_UNUSED(fixture);

	ctlr_sync_before_term = false;
	ctlr_sync_evt_handled_first = false;
	ctlr_cancel_evt_first = false;
	ctlr_lose_before_term = false;

	common_before();
	sync_pa();
}

static void after(void *fixture)
{
	ARG_UNUSED(fixture);

	other_sync_clean_up();
	common_after();
	pa_sync = NULL;
}

ZTEST_SUITE(iso_big_term_sync_receiver, NULL, setup, before, after, NULL);

/* No event follows the termination of an established BIG sync */
static ZTEST(iso_big_term_sync_receiver, test_established)
{
	big_sync_established();
	big_terminate_established();

	zassert_equal(reported.disconnected_count, 1U, "BIS disconnected %u times",
		      reported.disconnected_count);
	zassert_equal(reported.disconnected_reason, BT_HCI_ERR_LOCALHOST_TERM_CONN,
		      "BIS disconnected with 0x%02x", reported.disconnected_reason);
	zassert_equal(ctlr.big_terminated, 1U, "BIG sync not terminated in the controller");
}

/* A termination that the controller refuses leaves the BIG sync established, and a later one
 * sends the command again
 */
static ZTEST(iso_big_term_sync_receiver, test_refused)
{
	big_sync_established();

	ctlr.term_status = BT_HCI_ERR_CMD_DISALLOWED;
	zassert_equal(bt_iso_big_terminate(big), -EACCES, "Refused termination did not fail");
	zassert_equal(reported.stopped_count, 0U, "BIG stopped %u times", reported.stopped_count);
	zassert_equal(ctlr.term_count, 1U, "Command sent %u times", ctlr.term_count);
	zassert_equal(bis.state, BT_ISO_STATE_CONNECTED, "BIS left in state %u", bis.state);

	ctlr.term_status = BT_HCI_ERR_SUCCESS;
	big_terminate_established();
	zassert_equal(ctlr.term_count, 2U, "Command sent %u times", ctlr.term_count);
	zassert_equal(reported.disconnected_count, 1U, "BIS disconnected %u times",
		      reported.disconnected_count);
}

/* A termination of a pending BIG sync that the controller refuses leaves it pending, with its
 * BIS connecting, and the controller can still establish it
 */
static ZTEST(iso_big_term_sync_receiver, test_pending_refused)
{
	big_sync_pending();

	ctlr.term_status = BT_HCI_ERR_CMD_DISALLOWED;
	zassert_equal(bt_iso_big_terminate(big), -EACCES, "Refused termination did not fail");
	zassert_equal(bis.state, BT_ISO_STATE_CONNECTING, "BIS left in state %u", bis.state);
	zassert_equal(reported.stopped_count, 0U, "BIG stopped %u times", reported.stopped_count);

	ctlr.term_status = BT_HCI_ERR_SUCCESS;
	ctlr_big_establish();
	k_sleep(SETTLE);
	zassert_equal(reported.connected_count, 1U, "BIG sync not established");
	zassert_equal(reported.started_count, 1U, "BIG started %u times", reported.started_count);
	zassert_equal(bis.state, BT_ISO_STATE_CONNECTED, "BIS in state %u", bis.state);

	big_terminate_established();
	zassert_equal(ctlr.term_count, 2U, "Command sent %u times", ctlr.term_count);
}

/* The controller cancels a pending BIG sync with an LE BIG Sync Established event that follows
 * the response. The BIG stops once, when that event has been handled, and a BIG sync created
 * from the stopped callback, which takes the same BIG handle, is not affected by the end of the
 * first one, nor by the caller that resumes after it.
 */
static void cancel_pending(int prio)
{
	big_sync_pending();
	on_stopped = big_sync;

	term_start(prio, NULL);
	zassert_ok(term_join(), "Terminating the pending BIG sync failed");
	k_sleep(SETTLE);

	zassert_equal(ctlr.big_terminated, 1U, "BIG sync not cancelled in the controller");
	zassert_equal(reported.stopped_count, 1U, "BIG stopped %u times", reported.stopped_count);
	zassert_equal(reported.stopped_reason, BT_HCI_ERR_OP_CANCELLED_BY_HOST,
		      "BIG stopped with 0x%02x", reported.stopped_reason);
	zassert_equal(reported.disconnected_count, 1U, "BIS disconnected %u times",
		      reported.disconnected_count);
	zassert_equal(reported.disconnected_reason, BT_HCI_ERR_OP_CANCELLED_BY_HOST,
		      "BIS disconnected with 0x%02x", reported.disconnected_reason);
	zassert_equal(reported.connected_count, 0U, "Cancelled BIS connected");
	zassert_equal(reported.started_count, 0U, "Cancelled BIG started");

	zassert_ok(on_stopped_err, "Creating a BIG sync from the stopped callback failed");
	zassert_equal(ctlr.big, CTLR_BIG_PENDING, "New BIG sync not pending in the controller");
	zassert_equal(bis.state, BT_ISO_STATE_CONNECTING, "BIS of the new BIG sync in state %u",
		      bis.state);
	ctlr_big_establish();
	k_sleep(SETTLE);
	zassert_equal(reported.connected_count, 1U, "New BIG sync not established");
	zassert_equal(reported.stopped_count, 1U, "BIG stopped %u times", reported.stopped_count);

	big_terminate_established();
}

static ZTEST(iso_big_term_sync_receiver, test_cancel_pending_preempt)
{
	cancel_pending(CALLER_PREEMPT);
}

static ZTEST(iso_big_term_sync_receiver, test_cancel_pending_coop)
{
	cancel_pending(CALLER_COOP);
}

/* A second call while the cancelled BIG sync waits for its event */
static ZTEST(iso_big_term_sync_receiver, test_cancel_pending_twice)
{
	const struct term_opts opts = {.again = true};

	big_sync_pending();

	/* The caller does not let the RX workqueue run between the two calls */
	term_start(CALLER_COOP, &opts);
	zassert_ok(term_join(), "Terminating the pending BIG sync failed");
	zassert_equal(term_again_err, -EALREADY, "Terminating it again returned %d",
		      term_again_err);
	k_sleep(SETTLE);

	zassert_equal(ctlr.term_count, 1U, "LE BIG Terminate Sync sent %u times", ctlr.term_count);
	zassert_equal(reported.stopped_count, 1U, "BIG stopped %u times", reported.stopped_count);
	zassert_equal(reported.stopped_reason, BT_HCI_ERR_OP_CANCELLED_BY_HOST,
		      "BIG stopped with 0x%02x", reported.stopped_reason);
}

/* The event that cancels the pending BIG sync is handled before the response. The BIG stops
 * once, and as that event follows the command in the controller, a BIG sync created from the
 * stopped callback can take the BIG handle again, also before the caller has resumed.
 */
static ZTEST(iso_big_term_sync_receiver, test_cancel_evt_before_rsp)
{
	big_sync_pending();
	on_stopped = big_sync;
	ctlr_cancel_evt_first = true;

	term_start(CALLER_PREEMPT, NULL);
	zassert_ok(term_join(), "Terminating the pending BIG sync failed");
	k_sleep(SETTLE);

	zassert_equal(ctlr.big_terminated, 1U, "BIG sync not cancelled in the controller");
	zassert_equal(reported.stopped_count, 1U, "BIG stopped %u times", reported.stopped_count);
	zassert_equal(reported.stopped_reason, BT_HCI_ERR_OP_CANCELLED_BY_HOST,
		      "BIG stopped with 0x%02x", reported.stopped_reason);
	zassert_ok(on_stopped_err, "Creating a BIG sync from the stopped callback failed (err %d)",
		   on_stopped_err);

	/* The caller has left the new BIG sync alone */
	zassert_equal(ctlr.big, CTLR_BIG_PENDING, "New BIG sync not pending in the controller");
	zassert_equal(bis.state, BT_ISO_STATE_CONNECTING, "BIS of the new BIG sync in state %u",
		      bis.state);
	ctlr_big_establish();
	k_sleep(SETTLE);
	zassert_equal(reported.connected_count, 1U, "New BIG sync not established");

	big_terminate_established();
	zassert_equal(reported.stopped_count, 2U, "BIG stopped %u times", reported.stopped_count);
}

/* The controller established the BIG sync before it got the command, which then terminates it
 * with no other event. Whether its LE BIG Sync Established event is handled before the response,
 * or after it and before or after the caller resumes, the BIG sync is never reported started,
 * and stops once as cancelled.
 */
static void synced_before_term(int prio, bool evt_first)
{
	big_sync_pending();
	ctlr_sync_before_term = true;
	ctlr_sync_evt_handled_first = evt_first;

	term_start(prio, NULL);
	zassert_ok(term_join(), "Terminating the BIG sync failed");
	k_sleep(SETTLE);

	zassert_equal(ctlr.big_terminated, 1U, "BIG sync not terminated in the controller");
	zassert_equal(ctlr.big, CTLR_BIG_NONE, "BIG sync left in the controller");
	zassert_equal(reported.connected_count, 0U, "BIS connected %u times",
		      reported.connected_count);
	zassert_equal(reported.started_count, 0U, "BIG started %u times", reported.started_count);
	zassert_equal(reported.stopped_count, 1U, "BIG stopped %u times", reported.stopped_count);
	zassert_equal(reported.stopped_reason, BT_HCI_ERR_OP_CANCELLED_BY_HOST,
		      "BIG stopped with 0x%02x", reported.stopped_reason);
	zassert_equal(reported.disconnected_count, 1U, "BIS disconnected %u times",
		      reported.disconnected_count);

	/* The BIG handle is free again */
	ctlr_sync_before_term = false;
	big_sync_established();
	big_terminate_established();
}

static ZTEST(iso_big_term_sync_receiver, test_synced_before_term_evt_first)
{
	synced_before_term(CALLER_PREEMPT, true);
}

static ZTEST(iso_big_term_sync_receiver, test_synced_before_term_preempt)
{
	synced_before_term(CALLER_PREEMPT, false);
}

static ZTEST(iso_big_term_sync_receiver, test_synced_before_term_coop)
{
	synced_before_term(CALLER_COOP, false);
}

/* The caller of a cancelled BIG sync resumes late, as a thread of a low priority can: after the
 * event that follows its command has stopped the BIG, after a BIG sync created from the stopped
 * callback has taken the same BIG and has been established, and while another thread is
 * terminating that one and waits for the command buffer. The first caller leaves the BIG of the
 * second one alone, which then stops once, when its command has completed.
 */
static K_SEM_DEFINE(resynced_sem, 0, 1);

static int big_sync_and_signal(void)
{
	const int err = big_sync();

	k_sem_give(&resynced_sem);

	return err;
}

static ZTEST(iso_big_term_sync_receiver, test_caller_resumes_while_new_big_is_terminated)
{
	k_sem_reset(&resynced_sem);
	big_sync_pending();
	on_stopped = big_sync_and_signal;

	/* The test runs again as soon as the BIG has stopped, ahead of the caller */
	term_start(CALLER_LOW, NULL);
	zassert_ok(k_sem_take(&resynced_sem, TEST_TIMEOUT), "BIG not stopped");
	zassert_equal(term_err, -EINPROGRESS, "First caller resumed (err %d)", term_err);
	zassert_ok(on_stopped_err, "Creating a BIG sync from the stopped callback failed (err %d)",
		   on_stopped_err);
	zassert_equal(reported.stopped_count, 1U, "BIG stopped %u times", reported.stopped_count);

	ctlr_big_establish();
	zassert_equal(reported.connected_count, 1U, "New BIG sync not established");

	ctlr_hold();
	term_other_start(CALLER_PREEMPT);
	zassert_equal(term_err, -EINPROGRESS, "First caller resumed (err %d)", term_err);

	/* The second caller waits for the command buffer, and then the first one resumes */
	k_sleep(SETTLE);
	zassert_ok(term_join(), "Terminating the pending BIG sync failed");
	zassert_equal(term_other_err, -EINPROGRESS, "bt_iso_big_terminate() did not wait (err %d)",
		      term_other_err);
	zassert_equal(ctlr.term_count, 1U, "LE BIG Terminate Sync sent %u times", ctlr.term_count);
	zassert_equal(reported.stopped_count, 1U, "BIG stopped %u times", reported.stopped_count);

	ctlr_release();
	zassert_ok(term_other_join(), "Terminating the new BIG sync failed");
	zassert_equal(ctlr.term_count, 2U, "LE BIG Terminate Sync sent %u times", ctlr.term_count);
	zassert_equal(ctlr.big_terminated, 2U, "New BIG sync not terminated in the controller");
	zassert_equal(reported.stopped_count, 2U, "BIG stopped %u times", reported.stopped_count);
	zassert_equal(reported.stopped_reason, BT_HCI_ERR_LOCALHOST_TERM_CONN,
		      "BIG stopped with 0x%02x", reported.stopped_reason);

	/* The BIG is free again */
	big_sync_established();
	big_terminate_established();
}

/* A BIG sync with the PA sync of an established one is refused without asking the controller, and
 * created once the first one has been terminated. The channel of the second one is not in use.
 */
static ZTEST(iso_big_term_sync_receiver, test_second_big_sync_refused)
{
	struct bt_iso_chan other_bis = {
		.ops = bis.ops,
		.qos = bis.qos,
	};
	struct bt_iso_chan *channels[] = {&other_bis};
	struct bt_iso_big_sync_param param = big_sync_param(channels);
	struct bt_iso_big *other_big;

	big_sync_established();

	zassert_equal(bt_iso_big_sync(pa_sync, &param, &other_big), -EALREADY,
		      "Second BIG sync not refused");
	zassert_equal(ctlr.big_count, 1U, "BIG sync created %u times", ctlr.big_count);
	zassert_equal(reported.stopped_count, 0U, "BIG stopped %u times", reported.stopped_count);

	big_terminate_established();
	big_sync_established();
	big_terminate_established();
}

/* Another thread creates a BIG sync with a PA sync while bt_iso_big_sync() is allocating the BIS of
 * the first one with it. The second one is refused for the PA sync, and not because the host has no
 * other BIG.
 */
static ZTEST(iso_big_term_sync_receiver, test_second_big_sync_from_other_thread_refused)
{
	other_sync_err = -EINPROGRESS;
	on_conn_new = other_sync_start;

	big_sync_established();
	zassert_is_null(on_conn_new, "Second BIG sync not tried");

	zassert_ok(k_thread_join(&other_sync_thread, TEST_TIMEOUT), "bt_iso_big_sync() stuck");
	other_sync_started = false;
	zassert_equal(other_sync_err, -EALREADY, "Second BIG sync not refused (err %d)",
		      other_sync_err);
	zassert_equal(ctlr.big_count, 1U, "BIG sync created %u times", ctlr.big_count);

	big_terminate_established();
}

/* The PA sync is deleted and its object used for another PA sync, while the BIG sync created with
 * the first one stays established. The new PA sync is not taken for the one of that BIG sync: a
 * BIG sync with it fails only because the host has no other BIG.
 */
static ZTEST(iso_big_term_sync_receiver, test_pa_sync_object_reused)
{
	struct bt_iso_chan other_bis = {
		.ops = bis.ops,
		.qos = bis.qos,
	};
	struct bt_iso_chan *channels[] = {&other_bis};
	struct bt_iso_big_sync_param param = big_sync_param(channels);
	struct bt_le_per_adv_sync *const first_pa_sync = pa_sync;
	struct bt_iso_big *other_big;

	big_sync_established();

	zassert_ok(bt_le_per_adv_sync_delete(pa_sync), "Deleting the PA sync failed");
	sync_pa();
	zassert_equal_ptr(pa_sync, first_pa_sync, "The PA sync has another object");

	zassert_equal(bt_iso_big_sync(pa_sync, &param, &other_big), -ENOMEM,
		      "BIG sync refused for the PA sync");

	big_terminate_established();
	big_sync_established();
	big_terminate_established();
}

/* The BIG sync is lost while the caller waits for the command buffer, after it has read the BIG
 * handle. The event stops the BIG and releases its BIS, but the BIG stays allocated until the
 * command with its handle has completed, so that the command cannot terminate a BIG sync created
 * meanwhile, such as from the stopped callback.
 */
static ZTEST(iso_big_term_sync_receiver, test_lost_while_waiting_for_cmd_buf)
{
	big_sync_established();
	on_stopped = big_sync;

	ctlr_hold();
	term_start(CALLER_PREEMPT, NULL);
	k_sleep(SETTLE);
	zassert_equal(term_err, -EINPROGRESS, "bt_iso_big_terminate() did not wait (err %d)",
		      term_err);
	zassert_equal(ctlr.term_count, 0U, "LE BIG Terminate Sync sent before the held command");

	ctlr_big_lose(BT_HCI_ERR_CONN_TIMEOUT);
	k_sleep(SETTLE);

	zassert_equal(reported.stopped_count, 1U, "BIG stopped %u times", reported.stopped_count);
	zassert_equal(reported.stopped_reason, BT_HCI_ERR_CONN_TIMEOUT, "BIG stopped with 0x%02x",
		      reported.stopped_reason);
	zassert_equal(reported.disconnected_count, 1U, "BIS disconnected %u times",
		      reported.disconnected_count);
	zassert_equal(reported.disconnected_reason, BT_HCI_ERR_CONN_TIMEOUT,
		      "BIS disconnected with 0x%02x", reported.disconnected_reason);
	/* The BIG is kept for the pending command, and the PA sync with it */
	zassert_equal(on_stopped_err, -EALREADY,
		      "Creating a BIG sync from the stopped callback: %d", on_stopped_err);
	zassert_equal(ctlr.big_count, 1U, "BIG sync created %u times", ctlr.big_count);
	/* The BIS is released by the event, not when the caller resumes */
	zassert_is_null(bis.iso, "BIS still holds its connection");
	/* The BIG has ended: it cannot be terminated again */
	zassert_equal(bt_iso_big_terminate(big), -EINVAL, "Ended BIG terminated again");
	/* An event that the controller shall not send for it does not stop it again, nor prevent
	 * the caller from freeing it
	 */
	big_sync_established_evt(BT_HCI_ERR_OP_CANCELLED_BY_HOST, false);
	k_sleep(SETTLE);
	zassert_equal(reported.stopped_count, 1U, "BIG stopped %u times", reported.stopped_count);

	ctlr_release();
	zassert_equal(term_join(), -EIO, "Terminating a lost BIG sync returned %d", term_err);
	k_sleep(SETTLE);

	zassert_equal(ctlr.term_count, 1U, "LE BIG Terminate Sync sent %u times", ctlr.term_count);
	zassert_equal(ctlr.big_count, 1U, "BIG sync created %u times", ctlr.big_count);
	zassert_equal(ctlr.big_terminated, 0U, "BIG sync %u terminated in the controller",
		      ctlr.big_terminated);
	zassert_equal(reported.stopped_count, 1U, "BIG stopped %u times", reported.stopped_count);

	/* The BIG is free once bt_iso_big_terminate() has returned */
	big_sync_established();
	big_terminate_established();
}

/* The caller resumes from its command while LE BIG Sync Lost is being handled and the
 * disconnected callback of the BIS blocks. The event is ending the BIG and frees it: the caller
 * neither restores the BIS when its command has failed, nor stops the BIG sync a second time when
 * it has succeeded.
 */
static void lost_blocked_while_cmd_completes(bool cmd_fails)
{
	big_sync_established();
	on_stopped = big_sync;

	ctlr_hold();
	term_start(CALLER_PREEMPT, NULL);
	k_sleep(SETTLE);
	zassert_equal(term_err, -EINPROGRESS, "bt_iso_big_terminate() did not wait (err %d)",
		      term_err);

	disconnected_block();
	if (cmd_fails) {
		ctlr_big_lose(BT_HCI_ERR_CONN_TIMEOUT);
	} else {
		/* A controller that still has the BIG sync when it gets the command */
		big_sync_lost_evt(BT_HCI_ERR_CONN_TIMEOUT, false);
	}
	disconnected_wait_blocked();

	ctlr_release();
	zassert_equal(term_join(), cmd_fails ? -EIO : 0, "bt_iso_big_terminate() returned %d",
		      term_err);
	zassert_equal(ctlr.term_count, 1U, "LE BIG Terminate Sync sent %u times", ctlr.term_count);
	zassert_equal(ctlr.big, CTLR_BIG_NONE, "BIG sync left in the controller");

	/* The event is still ending the BIG */
	zassert_equal(bis.state, BT_ISO_STATE_DISCONNECTED, "BIS in state %u", bis.state);
	zassert_equal(reported.disconnected_count, 1U, "BIS disconnected %u times",
		      reported.disconnected_count);
	zassert_equal(reported.stopped_count, 0U, "BIG stopped %u times", reported.stopped_count);
	zassert_equal(bt_iso_big_terminate(big), -EBUSY, "BIG being ended not refused");

	disconnected_unblock();
	k_sleep(SETTLE);

	zassert_equal(reported.disconnected_count, 1U, "BIS disconnected %u times",
		      reported.disconnected_count);
	zassert_equal(reported.disconnected_reason, BT_HCI_ERR_CONN_TIMEOUT,
		      "BIS disconnected with 0x%02x", reported.disconnected_reason);
	zassert_equal(reported.stopped_count, 1U, "BIG stopped %u times", reported.stopped_count);
	zassert_equal(reported.stopped_reason, BT_HCI_ERR_CONN_TIMEOUT, "BIG stopped with 0x%02x",
		      reported.stopped_reason);
	zassert_equal(ctlr.term_count, 1U, "LE BIG Terminate Sync sent %u times", ctlr.term_count);

	/* The caller had returned, so that the event freed the BIG before the stopped callback,
	 * and the BIG sync created from it is the only one
	 */
	zassert_ok(on_stopped_err, "Creating a BIG sync from the stopped callback failed (err %d)",
		   on_stopped_err);
	zassert_equal(ctlr.big_count, 2U, "BIG sync created %u times", ctlr.big_count);
	ctlr_big_establish();
	k_sleep(SETTLE);
	zassert_equal(reported.connected_count, 2U, "New BIG sync not established");
	zassert_equal(bis.state, BT_ISO_STATE_CONNECTED, "BIS in state %u", bis.state);
	big_terminate_established();
}

static ZTEST(iso_big_term_sync_receiver, test_lost_blocked_while_cmd_fails)
{
	lost_blocked_while_cmd_completes(true);
}

static ZTEST(iso_big_term_sync_receiver, test_lost_blocked_while_cmd_succeeds)
{
	lost_blocked_while_cmd_completes(false);
}

/* The controller establishes the pending BIG sync while the caller waits for the command buffer,
 * and the BIG sync stops as cancelled. The controller then loses the BIG sync before it gets the
 * command, whose LE BIG Sync Lost does not stop it again.
 */
static ZTEST(iso_big_term_sync_receiver, test_synced_then_lost_while_waiting_for_cmd_buf)
{
	big_sync_pending();
	on_stopped = big_sync;

	ctlr_hold();
	term_start(CALLER_PREEMPT, NULL);
	k_sleep(SETTLE);
	zassert_equal(term_err, -EINPROGRESS, "bt_iso_big_terminate() did not wait (err %d)",
		      term_err);

	ctlr_big_establish();
	k_sleep(SETTLE);
	zassert_equal(reported.connected_count, 0U, "BIS connected %u times",
		      reported.connected_count);
	zassert_equal(reported.started_count, 0U, "BIG started %u times", reported.started_count);
	zassert_equal(reported.stopped_count, 1U, "BIG stopped %u times", reported.stopped_count);
	zassert_equal(reported.stopped_reason, BT_HCI_ERR_OP_CANCELLED_BY_HOST,
		      "BIG stopped with 0x%02x", reported.stopped_reason);
	/* The BIG is kept for the pending command, and the PA sync with it */
	zassert_equal(on_stopped_err, -EALREADY,
		      "Creating a BIG sync from the stopped callback: %d", on_stopped_err);
	zassert_equal(ctlr.big_count, 1U, "BIG sync created %u times", ctlr.big_count);

	ctlr_big_lose(BT_HCI_ERR_CONN_TIMEOUT);
	k_sleep(SETTLE);
	zassert_equal(reported.stopped_count, 1U, "BIG stopped %u times", reported.stopped_count);
	zassert_equal(reported.stopped_reason, BT_HCI_ERR_OP_CANCELLED_BY_HOST,
		      "BIG stopped with 0x%02x", reported.stopped_reason);

	ctlr_release();
	zassert_equal(term_join(), -EIO, "Terminating a lost BIG sync returned %d", term_err);
	k_sleep(SETTLE);
	zassert_equal(ctlr.term_count, 1U, "LE BIG Terminate Sync sent %u times", ctlr.term_count);
	zassert_equal(reported.stopped_count, 1U, "BIG stopped %u times", reported.stopped_count);

	big_sync_established();
	big_terminate_established();
}

/* As above, but the controller loses the BIG sync just before it gets the command, and its LE BIG
 * Sync Lost is handled after the response, when the caller has created another BIG sync with the
 * BIG handle. That event does not stop the new BIG sync, which the controller has not established.
 */
static ZTEST(iso_big_term_sync_receiver, test_synced_then_lost_handled_after_rsp)
{
	const struct term_opts opts = {.after = big_sync};

	big_sync_pending();

	ctlr_hold();
	term_start(CALLER_COOP, &opts);
	k_sleep(SETTLE);
	zassert_equal(term_err, -EINPROGRESS, "bt_iso_big_terminate() did not wait (err %d)",
		      term_err);

	ctlr_big_establish();
	k_sleep(SETTLE);
	zassert_equal(reported.stopped_count, 1U, "BIG stopped %u times", reported.stopped_count);
	zassert_equal(reported.stopped_reason, BT_HCI_ERR_OP_CANCELLED_BY_HOST,
		      "BIG stopped with 0x%02x", reported.stopped_reason);

	ctlr_lose_before_term = true;
	ctlr_release();
	zassert_equal(term_join(), -EIO, "Terminating a lost BIG sync returned %d", term_err);
	ctlr_lose_before_term = false;
	zassert_ok(term_after_err, "Creating a BIG sync after the call failed (err %d)",
		   term_after_err);
	k_sleep(SETTLE);

	zassert_equal(reported.stopped_count, 1U, "BIG stopped %u times", reported.stopped_count);
	zassert_equal(ctlr.big, CTLR_BIG_PENDING, "New BIG sync not pending in the controller");
	ctlr_big_establish();
	k_sleep(SETTLE);
	zassert_equal(reported.connected_count, 1U, "New BIG sync not established");

	big_terminate_established();
}

/* Bluetooth is disabled while the caller waits for the command buffer. bt_iso_reset() stops the
 * BIG, the command fails, and the BIG is free again after the next bt_enable().
 */
static ZTEST(iso_big_term_sync_receiver, test_disable_while_waiting_for_cmd_buf)
{
	big_sync_established();

	ctlr_hold();
	term_start(CALLER_PREEMPT, NULL);
	k_sleep(SETTLE);
	zassert_equal(term_err, -EINPROGRESS, "bt_iso_big_terminate() did not wait (err %d)",
		      term_err);

	zassert_ok(bt_disable(), "Bluetooth disable failed");
	ctlr_hold_failed();

	zassert_not_equal(term_join(), 0, "Terminating while disabling did not fail");
	zassert_equal(ctlr.term_count, 0U, "LE BIG Terminate Sync sent %u times", ctlr.term_count);
	zassert_equal(reported.stopped_count, 1U, "BIG stopped %u times", reported.stopped_count);
	zassert_equal(reported.stopped_reason, BT_HCI_ERR_UNSPECIFIED, "BIG stopped with 0x%02x",
		      reported.stopped_reason);

	/* The controller of the test keeps no BIG across the disable */
	ctlr.big = CTLR_BIG_NONE;
	zassert_ok(bt_enable(NULL), "Bluetooth init failed");
	sync_pa();
	big_sync_established();
	big_terminate_established();
}

/* The BIG sync is lost while the caller waits for the command buffer, and Bluetooth is then
 * disabled. The BIG, which is kept for the caller, has stopped already: bt_iso_reset() does not
 * stop it again.
 */
static ZTEST(iso_big_term_sync_receiver, test_lost_then_disable_while_waiting_for_cmd_buf)
{
	big_sync_established();

	ctlr_hold();
	term_start(CALLER_PREEMPT, NULL);
	k_sleep(SETTLE);
	zassert_equal(term_err, -EINPROGRESS, "bt_iso_big_terminate() did not wait (err %d)",
		      term_err);

	ctlr_big_lose(BT_HCI_ERR_CONN_TIMEOUT);
	k_sleep(SETTLE);
	zassert_equal(reported.stopped_count, 1U, "BIG stopped %u times", reported.stopped_count);

	zassert_ok(bt_disable(), "Bluetooth disable failed");
	ctlr_hold_failed();

	zassert_not_equal(term_join(), 0, "Terminating while disabling did not fail");
	zassert_equal(ctlr.term_count, 0U, "LE BIG Terminate Sync sent %u times", ctlr.term_count);
	zassert_equal(reported.stopped_count, 1U, "BIG stopped %u times", reported.stopped_count);
	zassert_equal(reported.stopped_reason, BT_HCI_ERR_CONN_TIMEOUT, "BIG stopped with 0x%02x",
		      reported.stopped_reason);
	zassert_equal(reported.disconnected_count, 1U, "BIS disconnected %u times",
		      reported.disconnected_count);

	zassert_ok(bt_enable(NULL), "Bluetooth init failed");
	sync_pa();
	big_sync_established();
	big_terminate_established();
}

/* Disabling Bluetooth does not report a BIG that is not in use as stopped */
static ZTEST(iso_big_term_sync_receiver, test_disable_without_big)
{
	big_sync_established();
	big_terminate_established();

	zassert_ok(bt_disable(), "Bluetooth disable failed");
	zassert_equal(reported.stopped_count, 1U, "BIG stopped %u times", reported.stopped_count);
	zassert_equal(reported.disconnected_count, 1U, "BIS disconnected %u times",
		      reported.disconnected_count);

	zassert_ok(bt_enable(NULL), "Bluetooth init failed");
}

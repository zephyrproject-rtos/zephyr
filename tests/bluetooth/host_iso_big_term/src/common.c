/*
 * Copyright (c) 2026 Jose M. Requena Plens
 * SPDX-License-Identifier: Apache-2.0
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
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/bluetooth.h>
#include <zephyr/kernel.h>
#include <zephyr/net_buf.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include <fake_hci.h>

#include "common.h"

/* A command that the controller answers only when the test releases it */
#define HELD_OPCODE BT_OP(BT_OGF_VS, 0x0001)

struct fake_ctlr ctlr;
struct host_reports reported;

struct bt_iso_big *big;

int (*on_stopped)(void);
int on_stopped_err;

static K_SEM_DEFINE(ctlr_held_sem, 0, 1);

void ctlr_queue(struct net_buf *buf)
{
	bt_hci_recv(DEVICE_DT_GET(DT_CHOSEN(zephyr_bt_hci)), buf);
}

static void le_read_buffer_size_v2(uint16_t opcode)
{
	struct bt_hci_rp_le_read_buffer_size_v2 *rp;
	struct net_buf *buf;

	buf = fake_hci_cmd_complete(opcode, sizeof(*rp));
	rp = net_buf_add(buf, sizeof(*rp));
	rp->status = BT_HCI_ERR_SUCCESS;
	rp->acl_max_len = sys_cpu_to_le16(BT_GAP_DATA_LEN_DEFAULT);
	rp->acl_max_num = 1U;
	rp->iso_max_len = sys_cpu_to_le16(ISO_SDU_SIZE);
	rp->iso_max_num = 1U;
	fake_hci_recv(buf);
}

void ctlr_big_create(uint16_t opcode, struct net_buf *buf)
{
	/* The BIG handle comes first in both commands */
	const uint8_t big_handle = buf->data[0];

	zassert_equal(big_handle, BIG_HANDLE, "BIG created with BIG handle %u", big_handle);

	if (ctlr.big != CTLR_BIG_NONE) {
		fake_hci_cmd_status(opcode, BT_HCI_ERR_CMD_DISALLOWED);
		return;
	}

	ctlr.big = CTLR_BIG_PENDING;
	ctlr.big_count++;
	fake_hci_cmd_status(opcode, BT_HCI_ERR_SUCCESS);
}

static void iso_cb(struct net_buf *buf)
{
	ARG_UNUSED(buf);

	ctlr.iso_count++;
}

static bool cmd_cb(uint16_t opcode, struct net_buf *buf)
{
	switch (opcode) {
	case HELD_OPCODE:
		/* Answered by ctlr_release() */
		k_sem_give(&ctlr_held_sem);
		return true;
	case BT_HCI_OP_LE_READ_BUFFER_SIZE_V2:
		le_read_buffer_size_v2(opcode);
		return true;
	default:
		return broadcaster_ctlr_cmd(opcode, buf) || sync_receiver_ctlr_cmd(opcode, buf);
	}
}

static const struct fake_hci_cb ctlr_cb = {
	.cmd = cmd_cb,
	.iso = iso_cb,
};

/* A thread sends the held command, which takes the only command buffer until the controller
 * answers it.
 */
static K_THREAD_STACK_DEFINE(hold_stack, 2048);
static struct k_thread hold_thread;
static bool holding;
static int hold_err;

static void hold_entry(void *p1, void *p2, void *p3)
{
	ARGS_UNUSED(p1, p2, p3);

	hold_err = bt_hci_cmd_send_sync(HELD_OPCODE, NULL, NULL);
}

void ctlr_hold(void)
{
	hold_err = -EINPROGRESS;
	holding = true;
	(void)k_thread_create(&hold_thread, hold_stack, K_THREAD_STACK_SIZEOF(hold_stack),
			      hold_entry, NULL, NULL, NULL, K_PRIO_PREEMPT(2), 0, K_NO_WAIT);
	zassert_ok(k_sem_take(&ctlr_held_sem, TEST_TIMEOUT), "Held command not sent");
}

static void held_cmd_complete(void)
{
	struct bt_hci_evt_cc_status *rp;
	struct net_buf *buf;

	buf = fake_hci_cmd_complete(HELD_OPCODE, sizeof(*rp));
	rp = net_buf_add(buf, sizeof(*rp));
	rp->status = BT_HCI_ERR_SUCCESS;
	fake_hci_recv(buf);
}

void ctlr_release(void)
{
	holding = false;
	held_cmd_complete();

	zassert_ok(k_thread_join(&hold_thread, TEST_TIMEOUT), "Held command not completed");
	zassert_ok(hold_err, "Held command failed (err %d)", hold_err);
}

void ctlr_hold_failed(void)
{
	holding = false;
	zassert_ok(k_thread_join(&hold_thread, TEST_TIMEOUT), "Held command not completed");
	zassert_not_equal(hold_err, 0, "Held command completed");
}

static bool block_connected;
static K_SEM_DEFINE(connected_blocked_sem, 0, 1);
static K_SEM_DEFINE(connected_unblock_sem, 0, 1);

void connected_block(void)
{
	block_connected = true;
}

void connected_wait_blocked(void)
{
	zassert_ok(k_sem_take(&connected_blocked_sem, TEST_TIMEOUT),
		   "Connected callback not called");
}

void connected_unblock(void)
{
	k_sem_give(&connected_unblock_sem);
}

static void iso_connected(struct bt_iso_chan *chan)
{
	ARG_UNUSED(chan);

	reported.connected_count++;

	if (block_connected) {
		block_connected = false;
		k_sem_give(&connected_blocked_sem);
		/* A test that fails before it unblocks the callback does not stop the others */
		(void)k_sem_take(&connected_unblock_sem, TEST_TIMEOUT);
	}
}

static bool block_disconnected;
static K_SEM_DEFINE(disconnected_blocked_sem, 0, 1);
static K_SEM_DEFINE(disconnected_unblock_sem, 0, 1);

void disconnected_block(void)
{
	block_disconnected = true;
}

void disconnected_wait_blocked(void)
{
	zassert_ok(k_sem_take(&disconnected_blocked_sem, TEST_TIMEOUT),
		   "Disconnected callback not called");
}

void disconnected_unblock(void)
{
	k_sem_give(&disconnected_unblock_sem);
}

static void iso_disconnected(struct bt_iso_chan *chan, uint8_t reason)
{
	ARG_UNUSED(chan);

	reported.disconnected_count++;
	reported.disconnected_reason = reason;

	if (block_disconnected) {
		block_disconnected = false;
		k_sem_give(&disconnected_blocked_sem);
		/* A test that fails before it unblocks the callback does not stop the others */
		(void)k_sem_take(&disconnected_unblock_sem, TEST_TIMEOUT);
	}
}

static struct bt_iso_chan_ops iso_ops = {
	.connected = iso_connected,
	.disconnected = iso_disconnected,
};

static struct bt_iso_chan_io_qos iso_rx_qos;
static struct bt_iso_chan_io_qos iso_tx_qos = {
	.sdu = ISO_SDU_SIZE,
	.phy = BT_GAP_LE_PHY_2M,
	.rtn = 1U,
};

static struct bt_iso_chan_qos iso_qos = {
	.rx = &iso_rx_qos,
	.tx = &iso_tx_qos,
};

struct bt_iso_chan bis = {
	.ops = &iso_ops,
	.qos = &iso_qos,
};

static void big_started(struct bt_iso_big *started_big)
{
	ARG_UNUSED(started_big);

	reported.started_count++;
}

static void big_stopped(struct bt_iso_big *stopped_big, uint8_t reason)
{
	ARG_UNUSED(stopped_big);

	reported.stopped_count++;
	reported.stopped_reason = reason;

	if (on_stopped != NULL) {
		int (*func)(void) = on_stopped;

		on_stopped = NULL;
		on_stopped_err = func();
	}
}

static struct bt_iso_big_cb big_cb = {
	.started = big_started,
	.stopped = big_stopped,
};

static K_THREAD_STACK_DEFINE(term_stack, 2048);
static struct k_thread term_thread;
static bool term_started;
static struct term_opts term_cur_opts;

int term_err;
int term_again_err;
int term_after_err;

static void term_entry(void *p1, void *p2, void *p3)
{
	ARGS_UNUSED(p1, p2, p3);

	term_err = bt_iso_big_terminate(big);

	if (term_cur_opts.again) {
		term_again_err = bt_iso_big_terminate(big);
	}

	if (term_cur_opts.after != NULL) {
		term_after_err = term_cur_opts.after();
	}
}

void term_start(int prio, const struct term_opts *opts)
{
	term_cur_opts = (opts != NULL) ? *opts : (struct term_opts){0};
	term_err = -EINPROGRESS;
	term_again_err = -EINPROGRESS;
	term_after_err = -EINPROGRESS;
	term_started = true;
	(void)k_thread_create(&term_thread, term_stack, K_THREAD_STACK_SIZEOF(term_stack),
			      term_entry, NULL, NULL, NULL, prio, 0, K_NO_WAIT);
}

int term_join(void)
{
	zassert_ok(k_thread_join(&term_thread, TEST_TIMEOUT), "bt_iso_big_terminate() stuck");
	term_started = false;

	return term_err;
}

static K_THREAD_STACK_DEFINE(term_other_stack, 2048);
static struct k_thread term_other_thread;
static bool term_other_started;

int term_other_err;

static void term_other_entry(void *p1, void *p2, void *p3)
{
	ARGS_UNUSED(p1, p2, p3);

	term_other_err = bt_iso_big_terminate(big);
}

void term_other_start(int prio)
{
	term_other_err = -EINPROGRESS;
	term_other_started = true;
	(void)k_thread_create(&term_other_thread, term_other_stack,
			      K_THREAD_STACK_SIZEOF(term_other_stack), term_other_entry, NULL, NULL,
			      NULL, prio, 0, K_NO_WAIT);
}

int term_other_join(void)
{
	zassert_ok(k_thread_join(&term_other_thread, TEST_TIMEOUT), "bt_iso_big_terminate() stuck");
	term_other_started = false;

	return term_other_err;
}

void common_setup(void)
{
	/* A public address, from the documentation range */
	const bt_addr_t bd_addr = {.val = {0x01U, 0x53U, 0x00U, 0x5EU, 0x00U, 0x00U}};
	static bool done;

	/* Once for the suites of both roles */
	if (done) {
		return;
	}

	done = true;

	bt_addr_copy(&fake_hci.bd_addr, &bd_addr);
	sys_put_le64(BIT64(BT_LE_FEAT_BIT_EXT_ADV) | BIT64(BT_LE_FEAT_BIT_PER_ADV) |
			     BIT64(BT_LE_FEAT_BIT_ISO_BROADCASTER) |
			     BIT64(BT_LE_FEAT_BIT_SYNC_RECEIVER) |
			     BIT64(BT_LE_FEAT_BIT_ISO_CHANNELS),
		     fake_hci.le_features);
	fake_hci_cb_set(&ctlr_cb);

	zassert_ok(bt_iso_big_register_cb(&big_cb), "Registering the BIG callbacks failed");
}

/* Each test starts from no BIG */
void common_before(void)
{
	(void)memset(&ctlr, 0, sizeof(ctlr));
	ctlr.term_status = BT_HCI_ERR_SUCCESS;
	k_sem_reset(&ctlr_held_sem);

	(void)memset(&reported, 0, sizeof(reported));
	on_stopped = NULL;
	on_stopped_err = -EINPROGRESS;

	block_connected = false;
	k_sem_reset(&connected_blocked_sem);
	k_sem_reset(&connected_unblock_sem);
	block_disconnected = false;
	k_sem_reset(&disconnected_blocked_sem);
	k_sem_reset(&disconnected_unblock_sem);

	zassert_ok(bt_enable(NULL), "Bluetooth init failed");
}

/* Ends what a failed test may have left behind: a blocked callback, the held command, and the
 * callers that wait for the command buffer and complete their command once they get it.
 */
void common_after(void)
{
	int err;

	on_stopped = NULL;
	block_connected = false;
	connected_unblock();
	block_disconnected = false;
	disconnected_unblock();

	if (holding) {
		holding = false;
		held_cmd_complete();
		if (k_thread_join(&hold_thread, TEST_TIMEOUT) != 0) {
			k_thread_abort(&hold_thread);
		}
	}

	if (term_started) {
		if (k_thread_join(&term_thread, TEST_TIMEOUT) != 0) {
			k_thread_abort(&term_thread);
		}
		term_started = false;
	}

	if (term_other_started) {
		if (k_thread_join(&term_other_thread, TEST_TIMEOUT) != 0) {
			k_thread_abort(&term_other_thread);
		}
		term_other_started = false;
	}

	/* A test that failed after it had disabled Bluetooth does not stop the others */
	err = bt_disable();
	zassert_true(err == 0 || err == -EALREADY, "Bluetooth disable failed (err %d)", err);
}

/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Silicon Laboratories Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

/* The Host's asynchronous HCI command operations: how a result gets back to
 * the caller, what a cancel does in each state, and that nothing a caller
 * does with a result can hold up the commands of others.
 */

#include <errno.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/buf.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/kernel.h>
#include <zephyr/net_buf.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include "future.h"
#include "hci_cmd_op.h"
#include "hci_core.h"

#include "driver.h"

/* Stack of a thread that sends commands, logging included */
#define SENDER_STACK_SIZE 2048U

/* The operation that most cases send, with its future */
static struct bt_hci_cmd_op_fut req;

static int encode_refusal;
static unsigned int encode_count;

/* For a test that has something to do while the encoder runs */
static K_SEM_DEFINE(encode_sem, 0, 1);
static K_SEM_DEFINE(encode_gate, 0, 1);
static bool is_encode_gated;

static int encode(struct net_buf *buf, struct bt_hci_cmd_op *encoded)
{
	ARG_UNUSED(encoded);

	encode_count++;
	/* The thread may have the lock, so it must not be aborted */
	zexpect_equal_ptr(bt_dev.lock.owner, k_current_get(), "Encoding without the host lock");

	if (is_encode_gated) {
		is_encode_gated = false;
		k_sem_give(&encode_sem);
		/* Ended by the test, or by the reset of the gate in after() */
		(void)k_sem_take(&encode_gate, K_FOREVER);
	}

	if (encode_refusal != 0) {
		return encode_refusal;
	}

	/* One parameter byte, of any value */
	(void)net_buf_add_u8(buf, 0x5aU);

	return 0;
}

static void op_cb(struct bt_hci_cmd_op *completed, int result);

/* The test command with a parameter byte, and without one. A send that is
 * waited for does not use the callback.
 */
static const struct bt_hci_cmd_desc param_cmd = {
	.opcode = TEST_OPCODE,
	.encode = encode,
	.done = op_cb,
};

static const struct bt_hci_cmd_desc plain_cmd = {
	.opcode = TEST_OPCODE,
	.done = op_cb,
};

/* More than the callbacks that any test has outstanding at once */
#define CB_SEM_MAX 10U

static K_SEM_DEFINE(cb_sem, 0, CB_SEM_MAX);
static K_SEM_DEFINE(cb_gate, 0, 1);
static unsigned int cb_count;
static int cb_result;
static bool is_cb_gated;

static void op_cb(struct bt_hci_cmd_op *completed, int result)
{
	ARG_UNUSED(completed);

	cb_count++;
	cb_result = result;
	k_sem_give(&cb_sem);

	if (is_cb_gated) {
		is_cb_gated = false;
		/* Ended by the test, or by the reset of the gate in after() */
		(void)k_sem_take(&cb_gate, K_FOREVER);
	}
}

/* The work item of a test that sends from the system workqueue, and its end */
static struct k_work syswq_work;
static K_SEM_DEFINE(work_done, 0, 1);

/* The queue of a sender that is to block on the command pool */
static K_THREAD_STACK_DEFINE(alloc_stack, SENDER_STACK_SIZE);
static struct k_work_q alloc_queue;

static void *setup(void)
{
	static bool is_started;

	/* Runs again with CONFIG_ZTEST_REPEAT */
	if (is_started) {
		return NULL;
	}

	is_started = true;

	/* Preemptible, below the cooperative test thread: a sender runs
	 * while the test waits.
	 */
	k_work_queue_init(&alloc_queue);
	k_work_queue_start(&alloc_queue, alloc_stack, K_THREAD_STACK_SIZEOF(alloc_stack),
			   K_PRIO_PREEMPT(1), NULL);

	return NULL;
}

static void before(void *fixture)
{
	ARG_UNUSED(fixture);

	test_driver_reset();
	zassert_ok(bt_enable(NULL), "Bluetooth init failed");
}

static void after(void *fixture)
{
	ARG_UNUSED(fixture);

	/* Lets go of a callback or an encoder that a failed test left waiting */
	is_encode_gated = false;
	is_cb_gated = false;
	k_sem_reset(&encode_gate);
	k_sem_reset(&cb_gate);

	test_cmd_bufs_release();

	/* The disable completes whatever the senders still wait for. A test
	 * that failed in the middle of a recovery left Bluetooth disabled.
	 */
	if (bt_is_ready()) {
		test_driver_release();
		zassert_ok(bt_disable(), "Bluetooth disable failed");
	}

	test_workq_flush(&k_sys_work_q);
	test_workq_flush(&alloc_queue);

	test_bt_workq_flush();
	test_cmd_pool_check();

	encode_refusal = 0;
	encode_count = 0U;
	cb_count = 0U;
	k_sem_reset(&encode_sem);
	k_sem_reset(&cb_sem);
	k_sem_reset(&work_done);
}

ZTEST_SUITE(cmd_op, test_with_reset, setup, before, after, NULL);

/* The reset of bt_disable() would not get past a command that is outstanding */
ZTEST_SUITE(cmd_op_no_reset, test_without_reset, setup, before, after, NULL);

static void recover(void)
{
	zassert_ok(bt_disable(), "Bluetooth disable failed");
	test_driver_reset();
	zassert_ok(bt_enable(NULL), "Bluetooth init failed");
}

/* An object whose command has return parameters, as its owner has it: the
 * operation with its future, and what the handler of the return parameters
 * keeps and finds.
 */
struct keep_obj {
	struct bt_hci_cmd_op_fut cmd;
	/* The most that the handler takes: it refuses longer return parameters */
	uint16_t max;
	unsigned int count;
	uint16_t len;
	uint8_t rp[16];
	bool is_pending;
};

static int keep_rsp(struct bt_hci_cmd_op *op, struct net_buf *rp)
{
	struct keep_obj *obj = CONTAINER_OF(op, struct keep_obj, cmd.op);

	obj->count++;
	obj->len = rp->len;
	obj->is_pending = bt_hci_cmd_op_is_pending(op);

	if (rp->len > obj->max) {
		return -EMSGSIZE;
	}

	(void)memcpy(obj->rp, rp->data, rp->len);

	return 0;
}

static const struct bt_hci_cmd_desc keep_cmd = {
	.opcode = TEST_OPCODE,
	.encode = encode,
	.rsp = keep_rsp,
	.done = op_cb,
};

/* The handler of the return parameters gets them, the status first, before
 * the operation is handed back, and only from a controller that responded with
 * success. Return parameters that it refuses fail the operation.
 */
#define KEEP_RP_LEN 8U

static ZTEST(cmd_op, test_return_parameters)
{
	static struct keep_obj obj;

	obj.max = sizeof(obj.rp);
	test_cmd.rp_len = KEEP_RP_LEN;

	zassert_ok(bt_hci_cmd_send_async(&obj.cmd, &keep_cmd), "Sending the operation failed");
	zassert_ok(bt_future_wait(&obj.cmd.fut, TEST_TIMEOUT), "The future was not resolved");
	zassert_equal(obj.cmd.fut.result, 0, "The result is %d", obj.cmd.fut.result);
	zassert_equal(obj.count, 1U, "The handler ran %u times", obj.count);
	zassert_true(obj.is_pending, "The handler ran after the hand-back");
	zassert_equal(obj.len, 1U + KEEP_RP_LEN, "The handler got %u bytes", obj.len);
	zassert_equal(obj.rp[0], BT_HCI_ERR_SUCCESS, "The status does not come first");

	/* The test controller counts the return parameters up from zero */
	zassert_equal(obj.rp[KEEP_RP_LEN], KEEP_RP_LEN - 1U, "Wrong last parameter byte");

	/* More return parameters than the handler can use */
	obj.max = KEEP_RP_LEN / 2U;
	zassert_ok(bt_hci_cmd_send_async(&obj.cmd, &keep_cmd), "Sending the operation failed");
	zassert_ok(bt_future_wait(&obj.cmd.fut, TEST_TIMEOUT), "The future was not resolved");
	zassert_equal(obj.cmd.fut.result, -EMSGSIZE, "The result is %d", obj.cmd.fut.result);
	zassert_equal(bt_hci_cmd_op_status(&obj.cmd.op), BT_HCI_ERR_SUCCESS,
		      "The status of the controller was lost");

	/* The controller responds, but not with success */
	obj.count = 0U;
	test_cmd.status = BT_HCI_ERR_INVALID_PARAM;
	zassert_ok(bt_hci_cmd_send_async(&obj.cmd, &keep_cmd), "Sending the operation failed");
	zassert_ok(bt_future_wait(&obj.cmd.fut, TEST_TIMEOUT), "The future was not resolved");
	zassert_equal(obj.cmd.fut.result, BT_HCI_ERR_INVALID_PARAM, "The result is %d",
		      obj.cmd.fut.result);
	zassert_equal(obj.count, 0U, "The handler got the response to a failed command");
	zassert_equal(bt_hci_cmd_op_status(&obj.cmd.op), BT_HCI_ERR_INVALID_PARAM,
		      "The status of the controller was lost");

	/* A command whose description has no handler */
	test_cmd.status = BT_HCI_ERR_SUCCESS;
	zassert_ok(bt_hci_cmd_send_async(&req, &param_cmd), "Sending the operation failed");
	zassert_ok(bt_future_wait(&req.fut, TEST_TIMEOUT), "The future was not resolved");
	zassert_equal(req.fut.result, 0, "The result is %d", req.fut.result);
}

/* A blocked callback holds up the callbacks behind it, but not the commands */
static ZTEST(cmd_op, test_callback_blocked)
{
	static struct bt_hci_cmd_op second;
	unsigned int buf_count;

	is_cb_gated = true;
	zassert_ok(bt_hci_cmd_send_cb(&req.op, &param_cmd), "Sending the operation failed");
	zassert_ok(k_sem_take(&cb_sem, TEST_TIMEOUT), "The callback did not run");

	zassert_ok(bt_hci_cmd_send_cb(&second, &plain_cmd), "Sending the operation failed");

	buf_count = test_cmd_bufs_hold();
	test_cmd_bufs_release();

	for (unsigned int i = 0U; i < buf_count + 1U; i++) {
		zassert_ok(bt_hci_cmd_send_sync(TEST_OPCODE, NULL, NULL),
			   "A synchronous command failed behind a blocked callback");
	}

	zassert_equal(cb_count, 1U, "The second callback ran past the blocked one");
	zassert_equal(bt_hci_cmd_op_cancel(&second), -EINPROGRESS,
		      "A completed operation could be canceled");

	k_sem_give(&cb_gate);
	zassert_ok(k_sem_take(&cb_sem, TEST_TIMEOUT), "The second callback did not run");
	zassert_equal(cb_count, 2U, "The callback ran %u times", cb_count);
}

/* A call that fails changes nothing */
static ZTEST(cmd_op, test_busy)
{
	/* Pending for the calls below, as no time passes until the wait */
	test_cmd.delay = K_MSEC(100);
	zassert_ok(bt_hci_cmd_send_async(&req, &param_cmd), "Sending the operation failed");
	zassert_equal(bt_hci_cmd_send_async(&req, &param_cmd), -EBUSY,
		      "A pending operation was accepted again");
	zassert_equal(bt_hci_cmd_send_cb(&req.op, &param_cmd), -EBUSY,
		      "A pending operation was accepted again");

	zassert_ok(bt_future_wait(&req.fut, TEST_TIMEOUT), "The future was not resolved");
	zassert_equal(req.fut.result, 0, "The result is %d", req.fut.result);
	zassert_equal(cb_count, 0U, "The refused send got a callback");
	zassert_equal(test_cmd.count, 1U, "The controller got %u commands", test_cmd.count);
}

/* A cancel in each state of an operation */
static ZTEST(cmd_op, test_cancel)
{
	static struct bt_hci_cmd_op_fut outstanding;
	unsigned int buf_count;

	zassert_equal(bt_hci_cmd_op_cancel(&req.op), -EALREADY, "An idle operation was canceled");

	/* Queued: no command buffer to be had */
	buf_count = test_cmd_bufs_hold();
	zassert_ok(bt_hci_cmd_send_cb(&req.op, &param_cmd), "Sending the operation failed");
	test_settle();
	zassert_equal(encode_count, 0U, "The operation got a buffer");
	zassert_ok(bt_hci_cmd_op_cancel(&req.op), "Canceling a queued operation failed");
	zassert_false(bt_hci_cmd_op_is_pending(&req.op), "The canceled operation is pending");
	test_cmd_bufs_release();
	test_settle();
	zassert_equal(test_cmd.count, 0U, "A canceled command reached the controller");
	zassert_equal(cb_count, 0U, "A canceled operation got its callback");

	/* Encoded, but the controller takes no command: the TX processor
	 * gives the operations their buffers before it sends a command
	 */
	test_cmd.delay = K_FOREVER;
	zassert_ok(bt_hci_cmd_send_async(&outstanding, &plain_cmd), "Sending the operation failed");
	zassert_ok(bt_hci_cmd_send_async(&req, &param_cmd), "Sending the operation failed");
	zassert_ok(test_cmd_wait(&test_cmd, 1U), "The first command was not sent");
	zassert_equal(encode_count, 1U, "The operation got no buffer");

	/* With the controller */
	zassert_equal(bt_hci_cmd_op_cancel(&outstanding.op), -EINPROGRESS,
		      "A command that is with the controller was canceled");

	zassert_ok(bt_hci_cmd_op_cancel(&req.op), "Canceling an encoded operation failed");
	zassert_true(bt_future_is_done(&req.fut),
		     "The future of a canceled operation is unresolved");
	zassert_equal(req.fut.result, -ECANCELED, "The result is %d", req.fut.result);

	test_cmd.delay = K_NO_WAIT;
	test_cmd_respond(&test_cmd);
	zassert_ok(bt_future_wait(&outstanding.fut, TEST_TIMEOUT), "The future was not resolved");
	zassert_equal(outstanding.fut.result, 0, "The result is %d", outstanding.fut.result);
	test_settle();
	zassert_equal(test_cmd.count, 1U, "A canceled command reached the controller");

	/* The buffer of the canceled operation is free again, and so is the credit */
	zassert_equal(test_cmd_bufs_hold(), buf_count, "A command buffer is missing");
	test_cmd_bufs_release();
	zassert_ok(bt_hci_cmd_send_sync(TEST_OPCODE, NULL, NULL), "The command credit is missing");
}

/* A cancel that comes while the encoder runs is too late to get the operation
 * back, as the encoder may be using it, and early enough to keep the command
 * from the controller: the operation completes as canceled.
 */
static ZTEST(cmd_op, test_cancel_while_encoding)
{
	is_encode_gated = true;
	zassert_ok(bt_hci_cmd_send_async(&req, &param_cmd), "Sending the operation failed");
	zassert_ok(k_sem_take(&encode_sem, TEST_TIMEOUT), "The encoder did not run");

	zassert_equal(bt_hci_cmd_op_cancel(&req.op), -EINPROGRESS,
		      "An operation was handed back under its encoder");
	zassert_true(bt_hci_cmd_op_is_pending(&req.op), "The operation is not pending");
	zassert_false(bt_future_is_done(&req.fut), "The future was resolved under the encoder");

	k_sem_give(&encode_gate);
	zassert_ok(bt_future_wait(&req.fut, TEST_TIMEOUT), "The future was not resolved");
	zassert_equal(req.fut.result, -ECANCELED, "The result is %d", req.fut.result);
	zassert_equal(test_cmd.count, 0U, "A canceled command reached the controller");

	/* The same with a callback, which is told */
	is_encode_gated = true;
	zassert_ok(bt_hci_cmd_send_cb(&req.op, &param_cmd), "Sending the operation failed");
	zassert_ok(k_sem_take(&encode_sem, TEST_TIMEOUT), "The encoder did not run");
	zassert_equal(bt_hci_cmd_op_cancel(&req.op), -EINPROGRESS,
		      "An operation was handed back under its encoder");
	k_sem_give(&encode_gate);
	zassert_ok(k_sem_take(&cb_sem, TEST_TIMEOUT), "The callback was not invoked");
	zassert_equal(cb_result, -ECANCELED, "The result is %d", cb_result);
	zassert_equal(test_cmd.count, 0U, "A canceled command reached the controller");

	zassert_ok(bt_hci_cmd_send_sync(TEST_OPCODE, NULL, NULL),
		   "The command buffer of the canceled operation was not released");
}

/* What the next owner of the memory of the object might write into it */
#define RELEASED_BYTE 0xa5U

static void release_cb(struct bt_hci_cmd_op *completed, int result)
{
	struct keep_obj *obj = CONTAINER_OF(completed, struct keep_obj, cmd.op);

	ARG_UNUSED(result);

	(void)memset(obj, RELEASED_BYTE, sizeof(*obj));
	k_sem_give(&cb_sem);
}

/* Once its callback is invoked, an operation is not touched by the engine any
 * more, nor is what the handler of its return parameters keeps: the callback
 * may release the object that they are in.
 */
static ZTEST(cmd_op, test_callback_releases_object)
{
	static const struct bt_hci_cmd_desc release_cmd = {
		.opcode = TEST_OPCODE,
		.encode = encode,
		.rsp = keep_rsp,
		.done = release_cb,
	};
	static struct keep_obj released;
	const uint8_t *bytes = (const uint8_t *)&released;

	(void)memset(&released, 0, sizeof(released));
	released.max = sizeof(released.rp);
	test_cmd.rp_len = KEEP_RP_LEN;
	zassert_ok(bt_hci_cmd_send_cb(&released.cmd.op, &release_cmd),
		   "Sending the operation failed");
	zassert_ok(k_sem_take(&cb_sem, TEST_TIMEOUT), "The callback did not run");

	/* The workqueue that ran the callback has returned from it */
	test_bt_workq_flush();

	for (size_t i = 0U; i < sizeof(released); i++) {
		zassert_equal(bytes[i], RELEASED_BYTE, "Byte %zu of the object was written", i);
	}
}

/* The controller takes the command credit back before anything has used it:
 * what wakes up a synchronous sender does not let it send, and its command is
 * sent when the next credit comes. Where the TX processor shares the system
 * workqueue, nothing else would send it.
 */
static int credit_err;

static void credit_sender_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	credit_err = bt_hci_cmd_send_sync(TEST_OPCODE, NULL, NULL);
	k_sem_give(&work_done);
}

static ZTEST(cmd_op, test_sender_on_system_workqueue_credit_revoked)
{
	/* Taken back at once: the Host handles the event in this call */
	test_credit_revoke();

	k_work_init(&syswq_work, credit_sender_handler);
	zassert_true(k_work_submit(&syswq_work) >= 0, "Starting the sender failed");
	test_settle();
	zassert_equal(test_cmd.count, 0U, "The command was sent without a credit");

	test_credit_grant();
	zassert_ok(k_sem_take(&work_done, TEST_TIMEOUT), "The sender did not finish");
	zassert_ok(credit_err, "The synchronous command failed");
	zassert_equal(test_cmd.count, 1U, "The controller got %u commands", test_cmd.count);
}

/* A function that sends an operation from its stack and waits for it, as a
 * synchronous sender of the same command would be written.
 */
static int send_sync(void)
{
	struct bt_hci_cmd_op_fut local = { 0 };
	int err;

	err = bt_hci_cmd_send_async(&local, &param_cmd);
	if (err != 0) {
		return err;
	}

	return bt_hci_cmd_op_wait(&local.op);
}

/* The wait returns what bt_hci_cmd_send_sync() returns for the same response
 * of the controller, and for a command that the driver did not take.
 */
static ZTEST(cmd_op, test_wait_returns_errno)
{
	static const struct {
		uint8_t status;
		int err;
	} responses[] = {
		{ BT_HCI_ERR_SUCCESS, 0 },
		{ BT_HCI_ERR_CONN_LIMIT_EXCEEDED, -ECONNREFUSED },
		{ BT_HCI_ERR_INSUFFICIENT_RESOURCES, -ENOMEM },
		{ BT_HCI_ERR_INVALID_PARAM, -EINVAL },
		{ BT_HCI_ERR_CMD_DISALLOWED, -EACCES },
		{ BT_HCI_ERR_UNKNOWN_CONN_ID, -EIO },
	};
	int err;

	ARRAY_FOR_EACH_PTR(responses, rsp) {
		test_cmd.status = rsp->status;

		err = send_sync();
		zassert_equal(err, rsp->err, "Status 0x%02x gave %d", rsp->status, err);

		err = bt_hci_cmd_send_sync(TEST_OPCODE, NULL, NULL);
		zassert_equal(err, rsp->err, "The synchronous command gave %d", err);
	}

	test_cmd.status = BT_HCI_ERR_SUCCESS;
	test_cmd.send_err = -ENODEV;

	err = send_sync();
	zassert_equal(err, -EIO, "A failed send gave %d", err);

	err = bt_hci_cmd_send_sync(TEST_OPCODE, NULL, NULL);
	zassert_equal(err, -EIO, "The synchronous command gave %d", err);
}

/* A command that its encoder refuses is not sent, which the waiter is told */
static ZTEST(cmd_op, test_wait_refused_by_encoder)
{
	int err;

	encode_refusal = -ENOTCONN;

	err = send_sync();
	zassert_equal(err, -ECANCELED, "The refused command gave %d", err);
	zassert_equal(test_cmd.count, 0U, "The controller got the command");
}

/* Only an operation with a future can be waited for */
static ZTEST(cmd_op, test_wait_needs_future)
{
	zassert_ok(bt_hci_cmd_send_cb(&req.op, &param_cmd), "Sending the operation failed");
	zassert_equal(bt_hci_cmd_op_wait(&req.op), -EINVAL, "A callback was waited for");
	zassert_ok(k_sem_take(&cb_sem, TEST_TIMEOUT), "The callback did not run");
}

static int waiter_err;

static void waiter_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	waiter_err = send_sync();
	k_sem_give(&work_done);
}

/* The wait works on the system workqueue too, where the TX processor runs in
 * one scenario of this suite: the waiter then gives the operation its buffer
 * and sends the command by itself. Nothing is free for it at first: the
 * controller has a command, and the pool has no buffer.
 */
static ZTEST(cmd_op, test_wait_on_system_workqueue)
{
	test_cmd.delay = K_FOREVER;
	zassert_ok(bt_hci_cmd_send_async(&req, &plain_cmd), "Sending the operation failed");
	zassert_ok(test_cmd_wait(&test_cmd, 1U), "The first command was not sent");

	(void)test_cmd_bufs_hold();
	k_work_init(&syswq_work, waiter_handler);
	zassert_true(k_work_submit(&syswq_work) >= 0, "Starting the waiter failed");
	test_settle();
	zassert_equal(k_sem_count_get(&work_done), 0U, "The waiter returned early");
	zassert_equal(test_cmd.count, 1U, "The controller got %u commands", test_cmd.count);

	/* The waiter gets the buffer of the command that got the response */
	test_cmd.delay = K_NO_WAIT;
	test_cmd_respond(&test_cmd);

	zassert_ok(k_sem_take(&work_done, TEST_TIMEOUT), "The waiter did not return");
	zassert_ok(waiter_err, "The waiter got %d", waiter_err);
	zassert_ok(bt_future_wait(&req.fut, K_NO_WAIT), "The first operation did not complete");
	zassert_equal(test_cmd.count, 2U, "The controller got %u commands", test_cmd.count);
	zassert_equal(test_cmd_plen[1], 1U, "The command of the waiter had %u parameter bytes",
		      test_cmd_plen[1]);
}

static struct bt_hci_cmd_op_fut ops[3];

static void ops_in_every_state(void)
{
	static struct bt_hci_cmd_op cb_held_op;

	/* One whose callback cannot run yet, behind a blocked one */
	is_cb_gated = true;
	zassert_ok(bt_hci_cmd_send_cb(&req.op, &param_cmd), "Sending the operation failed");
	zassert_ok(k_sem_take(&cb_sem, TEST_TIMEOUT), "The callback did not run");
	zassert_ok(bt_hci_cmd_send_cb(&cb_held_op, &plain_cmd), "Sending the operation failed");
	zassert_ok(test_rsp_wait(&test_cmd, 2U), "The second operation got no response");

	/* One with the controller, one encoded behind it, one without a buffer:
	 * the TX processor gives the operations their buffers before it sends
	 * a command
	 */
	test_cmd.delay = K_FOREVER;

	zassert_ok(bt_hci_cmd_send_async(&ops[0], &plain_cmd), "Sending the operation failed");
	zassert_ok(bt_hci_cmd_send_async(&ops[1], &param_cmd), "Sending the operation failed");
	zassert_ok(test_cmd_wait(&test_cmd, 3U), "The third command was not sent");
	zassert_equal(encode_count, 2U, "The second operation got no buffer");
	(void)test_cmd_bufs_hold();
	zassert_ok(bt_hci_cmd_send_async(&ops[2], &plain_cmd), "Sending the operation failed");
}

/* The one that had completed keeps its result */
static void completed_op_check(void)
{
	zassert_equal(cb_count, 1U, "The callback ran %u times", cb_count);
	k_sem_give(&cb_gate);
	zassert_ok(k_sem_take(&cb_sem, TEST_TIMEOUT), "The pending callback did not run");
	zassert_equal(cb_count, 2U, "The callback ran %u times", cb_count);
	zassert_equal(cb_result, 0, "The completed one gave %d", cb_result);
}

/* When the controller stops responding, every operation is handed back once,
 * whatever state it is in: with the controller, encoded, queued, or waiting
 * for its callback to run.
 */
static ZTEST(cmd_op, test_deadline_hands_back_all)
{
	ops_in_every_state();

	zassert_ok(bt_future_wait(&ops[0].fut, TEST_PAST_DEADLINE), "The future was not resolved");
	zassert_equal(ops[0].fut.result, -ETIMEDOUT, "The sent one gave %d", ops[0].fut.result);
	zassert_true(bt_future_is_done(&ops[1].fut), "The encoded one was not handed back");
	zassert_equal(ops[1].fut.result, -EHOSTDOWN, "The encoded one gave %d", ops[1].fut.result);
	zassert_true(bt_future_is_done(&ops[2].fut), "The queued one was not handed back");
	zassert_equal(ops[2].fut.result, -EHOSTDOWN, "The queued one gave %d", ops[2].fut.result);
	zassert_equal(test_cmd.count, 3U, "The controller got %u commands", test_cmd.count);

	completed_op_check();

	ARRAY_FOR_EACH(ops, i) {
		zassert_false(bt_hci_cmd_op_is_pending(&ops[i].op), "Operation %zu is pending", i);
	}

	zassert_equal(bt_hci_cmd_send_async(&ops[0], &plain_cmd), -EHOSTDOWN,
		      "An operation was accepted after the deadline");

	test_cmd_bufs_release();
	recover();
}

/* A command buffer that is freed goes to an operation that waits for one, not
 * to a thread that is blocked on the command pool.
 */
static int alloc_err;

static void alloc_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	/* A command without parameters */
	alloc_err = bt_hci_cmd_send_sync(TEST_OPCODE, NULL, NULL);

	k_sem_give(&work_done);
}

static K_WORK_DEFINE(alloc_work, alloc_handler);

/* Each round checks the count of the pool after a buffer has changed hands */
#define HANDOVER_ROUNDS 5U

static ZTEST(cmd_op, test_freed_buffer_goes_to_operation)
{
	for (unsigned int round = 0U; round < HANDOVER_ROUNDS; round++) {
		test_driver_reset();
		(void)test_cmd_bufs_hold();

		/* A sender that blocks on the pool, then an operation, which
		 * has one parameter byte.
		 */
		zassert_true(k_work_submit_to_queue(&alloc_queue, &alloc_work) >= 0,
			     "Starting the sender failed");
		test_settle();
		zassert_ok(bt_hci_cmd_send_async(&req, &param_cmd), "Sending the operation failed");
		test_settle();
		zassert_equal(test_cmd.count, 0U, "A command was sent without a buffer");

		net_buf_drop(&test_cmd_bufs[0]);

		zassert_ok(bt_future_wait(&req.fut, TEST_TIMEOUT),
			   "The operation did not complete");
		zassert_equal(test_cmd_plen[0], 1U, "The blocked sender got the freed buffer");

		test_cmd_bufs_release();
		zassert_ok(k_sem_take(&work_done, TEST_TIMEOUT),
			   "The blocked sender did not finish");
		zassert_ok(alloc_err, "The blocked sender got %d", alloc_err);
		zassert_equal(test_cmd.count, 2U, "The controller got %u commands",
			      test_cmd.count);

		/* A buffer that changed hands is still one buffer to the pool */
		test_cmd_pool_check();
	}
}

/* Nor do operations that keep coming starve a thread that is blocked on the
 * pool: the freed buffers alternate between the two. Three operations send
 * themselves again from their callbacks, so that an operation waits for a
 * buffer whenever one is freed.
 */
#define CHURN_OPS    3U
#define CHURN_ROUNDS 20U

/* Bound of the wait for the churn, which takes about 1.2 s: two ticks for each
 * of its 61 commands
 */
#define CHURN_TIMEOUT K_SECONDS(5)

static unsigned int churn_left;
static unsigned int churn_pending;
static unsigned int churn_failures;

/* Sends its operation again with churn_cmd, which names it */
static void churn_cb(struct bt_hci_cmd_op *completed, int result);

static const struct bt_hci_cmd_desc churn_cmd = {
	.opcode = TEST_OPCODE,
	.encode = encode,
	.done = churn_cb,
};

/* Counts its failures for the test to check, as it runs on the Bluetooth
 * workqueue
 */
static void churn_cb(struct bt_hci_cmd_op *completed, int result)
{
	if (result != 0) {
		churn_failures++;
	}

	if (churn_left > 0U) {
		churn_left--;
		if (bt_hci_cmd_send_cb(completed, &churn_cmd) == 0) {
			return;
		}

		churn_failures++;
	}

	churn_pending--;
	if (churn_pending == 0U) {
		k_sem_give(&cb_sem);
	}
}

static ZTEST(cmd_op, test_sender_not_starved_by_operations)
{
	static struct bt_hci_cmd_op churn[CHURN_OPS];
	bool is_sender_early = false;

	/* Each response comes a moment after its command, by when the
	 * callbacks of the others have sent their operations again
	 */
	test_cmd.delay = K_MSEC(1);

	/* A sender that blocks on the pool, then the operations */
	(void)test_cmd_bufs_hold();
	zassert_true(k_work_submit_to_queue(&alloc_queue, &alloc_work) >= 0,
		     "Starting the sender failed");
	test_settle();

	churn_left = CHURN_OPS * (CHURN_ROUNDS - 1U);
	churn_pending = CHURN_OPS;
	churn_failures = 0U;
	ARRAY_FOR_EACH(churn, i) {
		zassert_ok(bt_hci_cmd_send_cb(&churn[i], &churn_cmd),
			   "Sending operation %zu failed", i);
	}

	/* One buffer for all of them */
	net_buf_drop(&test_cmd_bufs[0]);

	zassert_ok(k_sem_take(&work_done, CHURN_TIMEOUT), "The sender never got a buffer");
	zassert_ok(alloc_err, "The sender got %d", alloc_err);
	zassert_ok(k_sem_take(&cb_sem, CHURN_TIMEOUT), "The operations did not all complete");
	zassert_equal(churn_failures, 0U, "The operations failed %u times", churn_failures);

	/* The command of the sender, the one without parameters, went out among
	 * the first commands rather than after the operations had all finished.
	 */
	ARRAY_FOR_EACH(test_cmd_plen, i) {
		if (test_cmd_plen[i] == 0U) {
			is_sender_early = true;
		}
	}

	zassert_true(is_sender_early, "The sender waited for the operations: lengths %u %u %u %u",
		     test_cmd_plen[0], test_cmd_plen[1], test_cmd_plen[2], test_cmd_plen[3]);
	zassert_equal(test_cmd.count, CHURN_OPS * CHURN_ROUNDS + 1U,
		      "The controller got %u commands", test_cmd.count);

	test_cmd_bufs_release();
	test_cmd_pool_check();
}

/* bt_disable() hands every operation back once, whatever state it is in: with
 * the controller, encoded, queued, or waiting for its callback to run.
 */
static ZTEST(cmd_op_no_reset, test_disable_hands_back_all)
{
	ops_in_every_state();
	test_settle();
	zassert_equal(test_cmd.count, 3U, "The controller got %u commands", test_cmd.count);

	zassert_ok(bt_disable(), "Bluetooth disable failed");

	ARRAY_FOR_EACH(ops, i) {
		zassert_true(bt_future_is_done(&ops[i].fut),
			     "Operation %zu was not handed back", i);
		zassert_equal(ops[i].fut.result, -EHOSTDOWN, "Operation %zu gave %d", i,
			      ops[i].fut.result);
		zassert_false(bt_hci_cmd_op_is_pending(&ops[i].op), "Operation %zu is pending", i);
	}

	zassert_equal(test_cmd.count, 3U, "The controller got %u commands", test_cmd.count);

	completed_op_check();

	test_cmd_bufs_release();
	test_driver_reset();
	zassert_ok(bt_enable(NULL), "Bluetooth init failed");
	zassert_ok(bt_hci_cmd_send_sync(TEST_OPCODE, NULL, NULL), "The next command failed");
	test_cmd_pool_check();
}

/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Silicon Laboratories Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

/* The HCI command deadline: what the Host does with a command that gets no
 * response, with a controller that stops granting command credits, and with
 * a driver that fails to send a command.
 */

#include <errno.h>
#include <stdint.h>

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/kernel.h>
#include <zephyr/net_buf.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include "hci_core.h"

#include "driver.h"

/* A command sent from a work item, on whichever queue the test picks */
struct work_sender {
	struct k_work_delayable work;
	struct k_sem done;
	int err;
	int64_t done_time;
};

static void sender_handler(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct work_sender *sender = CONTAINER_OF(dwork, struct work_sender, work);

	sender->err = bt_hci_cmd_send_sync(TEST_OPCODE, NULL, NULL);
	sender->done_time = k_uptime_get();
	k_sem_give(&sender->done);
}

static struct work_sender sender;

static void *setup(void)
{
	k_work_init_delayable(&sender.work, sender_handler);
	(void)k_sem_init(&sender.done, 0U, 1U);

	return NULL;
}

static void before(void *fixture)
{
	ARG_UNUSED(fixture);

	test_driver_reset();
	zassert_ok(bt_enable(NULL), "Bluetooth init failed");

	test_reset_count = 0U;
	test_close_count = 0U;
}

static void after(void *fixture)
{
	struct k_work_sync sync;

	ARG_UNUSED(fixture);

	test_cmd_bufs_release();

	/* The disable completes whatever the work items still wait for. A
	 * test that failed in the middle of a recovery left Bluetooth disabled.
	 */
	if (bt_is_ready()) {
		test_driver_release();
		zassert_ok(bt_disable(), "Bluetooth disable failed");
	}

	test_bt_workq_flush();
	test_cmd_pool_check();
	(void)k_work_cancel_delayable_sync(&sender.work, &sync);

	k_sem_reset(&sender.done);
}

ZTEST_SUITE(cmd_deadline, test_with_reset, setup, before, after, NULL);

/* Out of the state in which no command is accepted: bt_disable(), which must
 * not try to reset a controller that does not respond, and bt_enable().
 */
static void recover(void)
{
	zassert_ok(bt_disable(), "Bluetooth disable failed");
	zassert_equal(test_reset_count, 0U, "bt_disable() sent a reset");
	zassert_equal(test_close_count, 1U, "close() was called %u times", test_close_count);

	test_driver_reset();
	zassert_ok(bt_enable(NULL), "Bluetooth init failed");
	zassert_equal(test_reset_count, 1U, "bt_enable() sent %u resets", test_reset_count);
}

/* A command that gets no response ends with the deadline, and so does the one
 * queued behind it, whose sender is the system workqueue: the queue that
 * transmits commands when there is no TX processor thread. After that nothing
 * is accepted, a response that still arrives completes nothing, and a disable
 * and enable cycle brings Bluetooth back.
 */
static ZTEST(cmd_deadline, test_no_response)
{
	int64_t start = k_uptime_get();
	int64_t waited;
	int err;

	test_cmd.delay = K_FOREVER;

	/* The second command is queued while the first one waits for its
	 * response: a second into that wait, the first one has long reached
	 * the controller.
	 */
	zassert_equal(k_work_schedule(&sender.work, K_SECONDS(1)), 1,
		      "Scheduling the sender failed");

	err = bt_hci_cmd_send_sync(TEST_OPCODE, NULL, NULL);
	waited = k_uptime_get() - start;
	zassert_equal(err, -ETIMEDOUT, "The command gave %d (!= %d)", err, -ETIMEDOUT);
	zassert_within(waited, TEST_DEADLINE_MS, TEST_DEADLINE_SLACK_MS,
		       "The command took %lld ms", waited);

	zassert_ok(k_sem_take(&sender.done, TEST_TIMEOUT), "The queued command never returned");
	zassert_equal(sender.err, -EHOSTDOWN, "The queued command gave %d (!= %d)", sender.err,
		      -EHOSTDOWN);
	zassert_within(sender.done_time - start, TEST_DEADLINE_MS, TEST_DEADLINE_SLACK_MS,
		       "The queued command returned after %lld ms", sender.done_time - start);
	zassert_equal(test_cmd.count, 1U, "The controller got %u commands", test_cmd.count);

	/* Nothing is accepted any more */
	err = bt_hci_cmd_send_sync(TEST_OPCODE, NULL, NULL);
	zassert_equal(err, -EHOSTDOWN, "A further command gave %d (!= %d)", err, -EHOSTDOWN);
	err = bt_hci_cmd_send(TEST_OPCODE, NULL);
	zassert_equal(err, -EHOSTDOWN, "A further command gave %d (!= %d)", err, -EHOSTDOWN);
	zassert_equal(test_cmd.count, 1U, "The controller got %u commands", test_cmd.count);

	/* The late response has nothing to complete, and its credit nothing to
	 * send
	 */
	test_cmd_respond(&test_cmd);
	test_settle();
	zassert_equal(test_cmd.count, 1U, "The controller got %u commands", test_cmd.count);

	recover();

	zassert_ok(bt_hci_cmd_send_sync(TEST_OPCODE, NULL, NULL),
		   "The command failed after the recovery");
	zassert_equal(test_cmd.count, 1U, "The controller got %u commands", test_cmd.count);
}

/* A controller that responds with no command credit, and grants none later,
 * lets the queue behind that command stand still. The deadline covers that
 * too.
 */
static ZTEST(cmd_deadline, test_no_credit)
{
	int64_t start;
	int64_t waited;
	int err;

	test_cmd.ncmd = 0U;
	zassert_ok(bt_hci_cmd_send_sync(TEST_OPCODE, NULL, NULL), "The first command failed");

	start = k_uptime_get();
	err = bt_hci_cmd_send_sync(TEST_OPCODE, NULL, NULL);
	waited = k_uptime_get() - start;
	zassert_equal(err, -EHOSTDOWN, "The command gave %d (!= %d)", err, -EHOSTDOWN);
	zassert_within(waited, TEST_DEADLINE_MS, TEST_DEADLINE_SLACK_MS,
		       "The command took %lld ms", waited);
	zassert_equal(test_cmd.count, 1U, "The controller got %u commands", test_cmd.count);

	recover();
}

/* The deadline of a command whose response comes just in time must not end
 * the command that follows it.
 */
static ZTEST(cmd_deadline, test_response_just_in_time)
{
	test_cmd.delay = K_MSEC(TEST_DEADLINE_MS - TEST_DEADLINE_SLACK_MS);
	zassert_ok(bt_hci_cmd_send_sync(TEST_OPCODE, NULL, NULL), "The slow command failed");

	/* Longer than what was left of the deadline of the first command */
	test_cmd.delay = K_MSEC(2U * TEST_DEADLINE_SLACK_MS);
	zassert_ok(bt_hci_cmd_send_sync(TEST_OPCODE, NULL, NULL),
		   "The command after the slow one failed");
	zassert_equal(test_cmd.count, 2U, "The controller got %u commands", test_cmd.count);
}

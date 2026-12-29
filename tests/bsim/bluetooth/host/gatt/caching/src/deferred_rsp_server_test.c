/*
 * Copyright (c) 2026 Xiaomi Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stddef.h>
#include <string.h>

#include <zephyr/bluetooth/att.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/kernel.h>

#include "host/att_internal.h"

#include "babblekit/flags.h"
#include "babblekit/sync.h"
#include "babblekit/testcase.h"
#include "deferred_rsp.h"

/* The deferred responses come from the system work queue, after the method
 * that deferred the request has returned
 */
#define RESPOND_DELAY K_MSEC(10)
/* Time for the response to a write to be sent and its buffer freed, which the
 * host gives no event for
 */
#define RSP_SENT_TIME K_MSEC(300)
/* STAGE_PREP_EXEC keeps the prepared value deferred while the Execute Write
 * the client sends on the other bearer arrives
 */
#define PREP_HOLD_TIME K_MSEC(200)

DEFINE_FLAG_STATIC(flag_is_connected);
DEFINE_FLAG_STATIC(flag_is_encrypted);
DEFINE_FLAG_STATIC(flag_test_done);
DEFINE_FLAG_STATIC(flag_limit_exec_held);

static struct bt_conn *g_conn;

static void schedule_work(struct k_work_delayable *dwork, k_timeout_t delay)
{
	int err;

	err = k_work_schedule(dwork, delay);
	if (err < 0) {
		TEST_FAIL("Unable to schedule work (err %d)", err);
	}
}

static const uint8_t write_data[WRITE_SIZE] = WRITE_DATA;

static uint8_t chrc_value[VALUE_SIZE];
static uint8_t chrc2_value[VALUE2_SIZE];
static uint8_t sync_value[SYNC_VALUE_SIZE];
static uint8_t fill_value[FILL_VALUE_SIZE];

/* Non-deferred value written by its own method, prepared alongside a deferred
 * one so an Execute Write queue holds both (STAGE_EXEC_MIXED).
 */
static uint8_t mixed_value[WRITE_SIZE];

static void fill_values(void)
{
	for (size_t i = 0U; i < sizeof(chrc_value); i++) {
		chrc_value[i] = (uint8_t)i;
	}

	for (size_t i = 0U; i < sizeof(chrc2_value); i++) {
		chrc2_value[i] = (uint8_t)(0x80U + i);
	}

	for (size_t i = 0U; i < sizeof(sync_value); i++) {
		sync_value[i] = (uint8_t)(0xf0U + i);
	}

	for (size_t i = 0U; i < sizeof(fill_value); i++) {
		fill_value[i] = (uint8_t)(0x40U + i);
	}
}

static enum test_stage stage;
static bool command_seen;
static bool command_only_seen;
static bool execute_seen;
static bool mixed_seen;
static bool use_eatt;

/* Values of the Execute Write in STAGE_EXEC and STAGE_EXEC_ERR seen so far */
static uint8_t exec_cnt;

/* Set from the call for one value of an Execute Write until it is responded to */
static bool exec_pending;

/* What bt_gatt_cb.execute_write_ended reported in the current stage */
static uint8_t ended_cnt;
static enum bt_gatt_execute_write_outcome ended_outcome;
static uint8_t ended_err;

/* Set while a Prepare Write is deferred, so that an Execute Write applying its
 * value before the application has accepted it is caught
 */
static bool prep_deferred;

/* STAGE_PREP_LIMIT holds the first value of its Execute Write until the client
 * has prepared on the other bearer
 */
static uint32_t limit_exec_id;
static bool limit_exec_released;

static uint32_t pending_id;
static const uint8_t *pending_value;
static uint16_t pending_len;
static uint8_t pending_err;
static bool pending_is_read;

static void respond_work_handler(struct k_work *work)
{
	/* Responding to one value of a Read Multiple can ask for the next one
	 * before returning, which overwrites the pending state
	 */
	uint32_t id = pending_id;
	const uint8_t *value = pending_value;
	uint16_t len = pending_len;
	uint8_t att_err = pending_err;
	bool is_read = pending_is_read;
	int err;

	if (att_err != 0U) {
		exec_pending = false;
		err = bt_gatt_deferred_error_rsp(id, BT_GATT_ERR(att_err));
	} else if (is_read) {
		err = bt_gatt_deferred_rsp(id, value, len);
	} else {
		/* Accepted, so an Execute Write may now apply the value */
		prep_deferred = false;
		exec_pending = false;
		err = bt_gatt_deferred_rsp(id, NULL, 0U);
	}

	if (err != 0) {
		TEST_FAIL("Deferred response failed (err %d)", err);

		return;
	}

	/* The request is done, so it cannot be responded to again */
	err = bt_gatt_deferred_error_rsp(id, BT_GATT_ERR(TEST_DEFERRED_ERR));
	if (err != -EINVAL) {
		TEST_FAIL("Stale request id accepted (err %d)", err);
	}
}

static K_WORK_DELAYABLE_DEFINE(respond_work, respond_work_handler);

/* STAGE_BEARERS defers a read on every bearer before responding to any of them */
static uint32_t bearer_id[BEARER_SLOTS];
static uint16_t bearer_offset[BEARER_SLOTS];

static void bearer_work_handler(struct k_work *work)
{
	/* Responded to in reverse order: each response has to reach its own bearer */
	for (uint8_t i = BEARER_SLOTS; i > 0U; i--) {
		uint16_t offset = bearer_offset[i - 1];
		int err;

		err = bt_gatt_deferred_rsp(bearer_id[i - 1], &chrc_value[offset],
					   sizeof(chrc_value) - offset);
		if (err != 0) {
			TEST_FAIL("Deferred response %u failed (err %d)", i - 1, err);

			return;
		}

		/* That request is done, so it cannot be responded to again */
		err = bt_gatt_deferred_error_rsp(bearer_id[i - 1], BT_GATT_ERR(TEST_DEFERRED_ERR));
		if (err != -EINVAL) {
			TEST_FAIL("Stale request id %u accepted (err %d)", i - 1, err);

			return;
		}
	}
}

static K_WORK_DELAYABLE_DEFINE(bearer_work, bearer_work_handler);

/* STAGE_PREP_REORDER defers a Prepare Write on every bearer before accepting
 * any of them, so that the host holds more than one unaccepted prepare of the
 * same handle at once, each numbered on arrival.
 */
static uint32_t prep_id[PREP_SLOTS];
static bool reorder_exec_seen;

static void prep_reorder_work_handler(struct k_work *work)
{
	/* Accepted in reverse arrival order: the value that arrived last is
	 * accepted first. The queue must still execute in arrival order, so
	 * the fragment at offset 0 is applied before the one after it.
	 */
	for (uint8_t i = PREP_SLOTS; i > 0U; i--) {
		int err;

		err = bt_gatt_deferred_rsp(prep_id[i - 1], NULL, 0U);
		if (err != 0) {
			TEST_FAIL("Prepare accept %u failed (err %d)", i - 1, err);

			return;
		}

		/* That request is done, so it cannot be responded to again */
		err = bt_gatt_deferred_error_rsp(prep_id[i - 1], BT_GATT_ERR(TEST_DEFERRED_ERR));
		if (err != -EINVAL) {
			TEST_FAIL("Stale prepare id %u accepted (err %d)", i - 1, err);

			return;
		}
	}

	/* Both accepted, so the Execute Write may now apply their values */
	prep_deferred = false;
}

static K_WORK_DELAYABLE_DEFINE(prep_reorder_work, prep_reorder_work_handler);

/* STAGE_PREP_MIXED holds the deferred prepare until the non-deferred one of the stage has
 * arrived on the other bearer, STAGE_PREP_POOL until the client has had the next prepare refused
 */
static uint32_t waiting_prep_id;
/* STAGE_PREP_MIXED writes of the Execute Write, in the order they happened */
static uint8_t prep_mixed_writes;

static void waiting_prep_work_handler(struct k_work *work)
{
	int err;

	prep_deferred = false;
	err = bt_gatt_deferred_rsp(waiting_prep_id, NULL, 0U);
	if (err != 0) {
		TEST_FAIL("Accepting the waiting prepare failed (err %d)", err);
	}
}

static K_WORK_DELAYABLE_DEFINE(waiting_prep_work, waiting_prep_work_handler);

/* More than att_pool holds in this image */
#define HOLD_MAX 16U

/* STAGE_MULT_SYNC leaves a single ATT buffer free, which the response of a
 * non-deferred Read Multiple takes, so it must not need another one, and which
 * a deferred read waiting for its response leaves free
 */
static struct net_buf *held[HOLD_MAX];
static size_t held_cnt;

static void hold_work_handler(struct k_work *work)
{
	struct net_buf *buf;

	/* This runs on the system work queue, where the allocation never waits */
	while (held_cnt < ARRAY_SIZE(held)) {
		buf = bt_att_create_pdu(g_conn, BT_ATT_OP_NOTIFY, 0, BT_ATT_CHAN_OPT_NONE);
		if (buf == NULL) {
			break;
		}

		held[held_cnt] = buf;
		held_cnt++;
	}

	if ((held_cnt == 0U) || (held_cnt == ARRAY_SIZE(held))) {
		TEST_FAIL("Holding %zu ATT buffers", held_cnt);

		return;
	}

	held_cnt--;
	net_buf_unref(held[held_cnt]);
	/* The client reads once the buffers are taken */
	bk_sync_send();
}

static K_WORK_DELAYABLE_DEFINE(hold_work, hold_work_handler);

static void release_held(void)
{
	while (held_cnt > 0U) {
		held_cnt--;
		net_buf_unref(held[held_cnt]);
	}
}

/* Responds to the read deferred in STAGE_MULT_SYNC once the buffer left free
 * is found free
 */
static void spare_work_handler(struct k_work *work)
{
	struct net_buf *buf;

	/* This runs on the system work queue, where the allocation never waits */
	buf = bt_att_create_pdu(g_conn, BT_ATT_OP_NOTIFY, 0, BT_ATT_CHAN_OPT_NONE);
	if (buf == NULL) {
		TEST_FAIL("The deferred read holds an ATT buffer");

		return;
	}

	net_buf_unref(buf);
	schedule_work(&respond_work, K_NO_WAIT);
}

static K_WORK_DELAYABLE_DEFINE(spare_work, spare_work_handler);

static int read_deferred_chrc(struct bt_conn *conn, uint32_t id, const struct bt_gatt_attr *attr,
			      uint16_t offset, uint16_t max_len)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(attr);

	printk("deferred read offset %u max_len %u\n", offset, max_len);

	if (offset > sizeof(chrc_value)) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_OFFSET);
	}

	if (stage == STAGE_BEARERS) {
		static uint8_t bearer_cnt;

		if (bearer_cnt >= BEARER_SLOTS) {
			TEST_FAIL("More than %u requests deferred at once", BEARER_SLOTS);

			return BT_GATT_ERR(BT_ATT_ERR_UNLIKELY);
		}

		bearer_id[bearer_cnt] = id;
		bearer_offset[bearer_cnt] = offset;
		bearer_cnt++;

		/* Held until every bearer has one, which only works if the
		 * host keeps the deferred state per bearer.
		 */
		if (bearer_cnt == BEARER_SLOTS) {
			schedule_work(&bearer_work, RESPOND_DELAY);
		}

		return 0;
	}

	if (stage == STAGE_MULT_INLINE_ERR) {
		/* Responded to from inside the callback */
		if (bt_gatt_deferred_error_rsp(id, BT_GATT_ERR(TEST_DEFERRED_ERR)) != 0) {
			TEST_FAIL("Inline response failed");

			return BT_GATT_ERR(BT_ATT_ERR_UNLIKELY);
		}

		return 0;
	}

	if (stage == STAGE_READ) {
		/* Not BT_GATT_ERR() of an ATT error, and the request stays open */
		if ((bt_gatt_deferred_error_rsp(id, TEST_DEFERRED_ERR) != -EINVAL) ||
		    (bt_gatt_deferred_error_rsp(id, 0) != -EINVAL) ||
		    (bt_gatt_deferred_error_rsp(id, -0x100) != -EINVAL)) {
			TEST_FAIL("An invalid error code was accepted");

			return BT_GATT_ERR(BT_ATT_ERR_UNLIKELY);
		}
	}

	pending_id = id;
	pending_value = &chrc_value[offset];
	pending_len = sizeof(chrc_value) - offset;
	pending_is_read = true;
	pending_err = (stage == STAGE_ERROR || stage == STAGE_MULT_ERROR) ? TEST_DEFERRED_ERR : 0U;

	if ((stage == STAGE_PIPELINE) || (stage == STAGE_PREP0)) {
		if (stage == STAGE_PREP0) {
			/* The client sends its next request once this one is deferred */
			bk_sync_send();
		}

		/* No response: the bearer goes away first */
		return 0;
	}

	if (stage == STAGE_MULT_SYNC) {
		schedule_work(&spare_work, RESPOND_DELAY);

		return 0;
	}

	schedule_work(&respond_work, RESPOND_DELAY);

	return 0;
}

static int read_deferred_chrc2(struct bt_conn *conn, uint32_t id, const struct bt_gatt_attr *attr,
			       uint16_t offset, uint16_t max_len)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(attr);

	printk("deferred read 2 offset %u max_len %u\n", offset, max_len);

	if (offset > sizeof(chrc2_value)) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_OFFSET);
	}

	pending_id = id;
	pending_value = &chrc2_value[offset];
	pending_len = sizeof(chrc2_value) - offset;
	pending_is_read = true;
	pending_err = 0U;

	schedule_work(&respond_work, RESPOND_DELAY);

	return 0;
}

static ssize_t read_sync_chrc(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
			      uint16_t len, uint16_t offset)
{
	return bt_gatt_attr_read(conn, attr, buf, len, offset, sync_value, sizeof(sync_value));
}

static ssize_t read_fill_chrc(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
			      uint16_t len, uint16_t offset)
{
	return bt_gatt_attr_read(conn, attr, buf, len, offset, fill_value, sizeof(fill_value));
}

/* One value of an Execute Write, after the previous one has been responded to */
static int exec_value(uint32_t id, const struct bt_gatt_attr *attr, const void *buf, uint16_t len,
		      uint16_t offset)
{
	/* STAGE_PREP_LIMIT holds its first value only */
	static bool limit_exec_held;
	const struct bt_uuid *expected = TEST_DEFERRED_CHRC_UUID;

	if ((stage == STAGE_PREP_ERR) || (stage == STAGE_PREP_NOW_ERR)) {
		TEST_FAIL("A rejected prepare was written");

		return BT_GATT_ERR(BT_ATT_ERR_UNLIKELY);
	}

	if (exec_pending) {
		TEST_FAIL("Next execute write value before the previous was responded to");

		return BT_GATT_ERR(BT_ATT_ERR_UNLIKELY);
	}

	if ((offset != 0U) || (len != WRITE_SIZE)) {
		TEST_FAIL("Unexpected execute write len %u offset %u", len, offset);

		return BT_GATT_ERR(BT_ATT_ERR_UNLIKELY);
	}

	if ((stage == STAGE_PREP_LIMIT) && !limit_exec_held) {
		/* The value left to write counts against the limit meanwhile */
		limit_exec_id = id;
		limit_exec_held = true;
		exec_pending = true;
		/* The client prepares on the other bearer once this is held */
		bk_sync_send();
		SET_FLAG(flag_limit_exec_held);

		return 0;
	}

	pending_id = id;
	pending_is_read = false;
	pending_err = 0U;

	if (stage == STAGE_PIPELINE_EATT) {
		/* No response: the bearer goes away first */
		return 0;
	}

	if (stage == STAGE_EXEC_EMPTY) {
		TEST_FAIL("A value survived the failed execute write");

		return BT_GATT_ERR(BT_ATT_ERR_UNLIKELY);
	}

	if ((stage == STAGE_EXEC) || (stage == STAGE_EXEC_ERR) || (stage == STAGE_EXEC_NOPREP)) {
		/* In the order the client prepared them */
		if (stage == STAGE_EXEC_NOPREP) {
			expected = TEST_DEFERRED3_CHRC_UUID;
		} else if (exec_cnt == 1U) {
			expected = TEST_DEFERRED2_CHRC_UUID;
		}

		if ((exec_cnt > 1U) || (bt_uuid_cmp(attr->uuid, expected) != 0)) {
			TEST_FAIL("Execute write value %u is for the wrong attribute", exec_cnt);

			return BT_GATT_ERR(BT_ATT_ERR_UNLIKELY);
		}

		if ((stage == STAGE_EXEC_ERR) && (exec_cnt == 1U)) {
			TEST_FAIL("A value after the failed one was written");

			return BT_GATT_ERR(BT_ATT_ERR_UNLIKELY);
		}

		if (memcmp(buf, write_data, len) != 0) {
			TEST_FAIL("Execute write value %u is not what the client sent", exec_cnt);

			return BT_GATT_ERR(BT_ATT_ERR_UNLIKELY);
		}

		if (stage == STAGE_EXEC_ERR) {
			/* The first value fails, so the second one is discarded */
			pending_err = TEST_DEFERRED_ERR;
		}

		exec_cnt++;
	}

	execute_seen = true;
	exec_pending = true;
	schedule_work(&respond_work, RESPOND_DELAY);

	return 0;
}

static void write_cmd_deferred_chrc(struct bt_conn *conn, const struct bt_gatt_attr *attr,
				    const void *buf, uint16_t len)
{
	ARG_UNUSED(attr);
	ARG_UNUSED(buf);
	ARG_UNUSED(len);

	if (conn != g_conn) {
		TEST_FAIL("Write Command for an unknown connection");

		return;
	}

	command_seen = true;
}

static void write_cmd_only_chrc(struct bt_conn *conn, const struct bt_gatt_attr *attr,
				const void *buf, uint16_t len)
{
	ARG_UNUSED(attr);

	if ((conn != g_conn) || (len != WRITE_SIZE) || (memcmp(buf, write_data, len) != 0)) {
		TEST_FAIL("Write Command of %u is not what the client sent", len);

		return;
	}

	command_only_seen = true;
}

static int write_no_authorize_prepare_chrc(struct bt_conn *conn, uint32_t id,
					   const struct bt_gatt_attr *attr, const void *buf,
					   uint16_t len, uint16_t offset,
					   enum bt_gatt_attr_write_flag flags)
{
	ARG_UNUSED(attr);

	/* Only its prepares are refused: a Write Request reaches it */
	if ((conn != g_conn) || (flags != 0U) || (offset != 0U) || (len != WRITE_SIZE) ||
	    (memcmp(buf, write_data, len) != 0)) {
		TEST_FAIL("Write of %u at %u, flags 0x%02x, is not the Write Request sent", len,
			  offset, flags);

		return BT_GATT_ERR(BT_ATT_ERR_UNLIKELY);
	}

	pending_id = id;
	pending_is_read = false;
	pending_err = 0U;
	schedule_work(&respond_work, RESPOND_DELAY);

	return 0;
}

/* Whether a prepared value is the one the client sent: prepare_deferred() on
 * the client sends a byte pattern per fragment, the other prepares WRITE_DATA
 */
static bool prep_value_is_sent(const void *buf, uint16_t len, uint16_t offset)
{
	uint8_t expected[WRITE_SIZE];

	if (len != WRITE_SIZE) {
		return false;
	}

	if ((stage == STAGE_PREP_REORDER) || (stage == STAGE_PREP_MIXED) ||
	    (stage == STAGE_PREP_POOL)) {
		uint8_t first;

		if (offset == 0U) {
			first = REORDER_FIRST_BYTE;
		} else if (offset == WRITE_SIZE) {
			first = REORDER_SECOND_BYTE;
		} else {
			return false;
		}

		for (uint16_t i = 0U; i < WRITE_SIZE; i++) {
			expected[i] = (uint8_t)(first + i);
		}
	} else {
		if (offset != 0U) {
			return false;
		}

		(void)memcpy(expected, write_data, sizeof(expected));
	}

	return memcmp(buf, expected, sizeof(expected)) == 0;
}

__maybe_unused static int authorize_prepare_deferred_chrc(struct bt_conn *conn, uint32_t id,
							  const struct bt_gatt_attr *attr,
							  const void *buf, uint16_t len,
							  uint16_t offset)
{
	static uint8_t prep_cnt;

	printk("deferred prepare offset %u id %u\n", offset, id);

	if (conn != g_conn) {
		TEST_FAIL("Prepare for an unknown connection");

		return BT_GATT_ERR(BT_ATT_ERR_UNLIKELY);
	}

	if (bt_uuid_cmp(attr->uuid, TEST_DEFERRED3_CHRC_UUID) == 0) {
		TEST_FAIL("Asked about a prepare without BT_GATT_PERM_PREPARE_WRITE");

		return BT_GATT_ERR(BT_ATT_ERR_UNLIKELY);
	}

	if (!prep_value_is_sent(buf, len, offset)) {
		TEST_FAIL("Prepare of %u at %u is not what the client sent", len, offset);

		return BT_GATT_ERR(BT_ATT_ERR_UNLIKELY);
	}

	if (stage == STAGE_PREP_NOW_ERR) {
		return BT_GATT_ERR(TEST_DEFERRED_ERR);
	}

	prep_deferred = true;

	if ((stage == STAGE_PREP_MIXED) || (stage == STAGE_PREP_POOL)) {
		waiting_prep_id = id;
		/* The client sends its next request once this one is deferred */
		bk_sync_send();

		return 0;
	}

	if (stage == STAGE_PREP_REORDER) {
		if (prep_cnt >= PREP_SLOTS) {
			TEST_FAIL("More than %u prepares deferred at once", PREP_SLOTS);

			return BT_GATT_ERR(BT_ATT_ERR_UNLIKELY);
		}

		prep_id[prep_cnt] = id;
		prep_cnt++;

		/* Held until both bearers have one, so the host carries
		 * two unaccepted prepares of this handle at the same
		 * time, then accepted in reverse arrival order.
		 */
		if (prep_cnt == PREP_SLOTS) {
			schedule_work(&prep_reorder_work, RESPOND_DELAY);
		} else {
			/* The client sends its next request once this one is deferred */
			bk_sync_send();
		}

		return 0;
	}

	pending_id = id;
	pending_is_read = false;
	pending_err = 0U;
	if (stage == STAGE_PREP_ERR) {
		pending_err = TEST_DEFERRED_ERR;
	}

	schedule_work(&respond_work,
		      (stage == STAGE_PREP_EXEC) ? PREP_HOLD_TIME : RESPOND_DELAY);
	if (stage == STAGE_PREP_EXEC) {
		/* The client sends its next request once this one is deferred */
		bk_sync_send();
	}

	return 0;
}

static int write_deferred_chrc(struct bt_conn *conn, uint32_t id, const struct bt_gatt_attr *attr,
			       const void *buf, uint16_t len, uint16_t offset,
			       enum bt_gatt_attr_write_flag flags)
{
	printk("deferred write len %u offset %u flags 0x%02x id %u\n", len, offset, flags, id);

	if (conn != g_conn) {
		TEST_FAIL("Write for an unknown connection");

		return BT_GATT_ERR(BT_ATT_ERR_UNLIKELY);
	}

	if (id == BT_GATT_DEFERRED_REQ_ID_NONE) {
		/* An Execute Write that also holds a non-deferred value is not
		 * deferred: write before returning.
		 */
		if ((flags & BT_GATT_WRITE_FLAG_EXECUTE) == 0U) {
			TEST_FAIL("A request with a response has no id");

			return BT_GATT_ERR(BT_ATT_ERR_UNLIKELY);
		}

		if (bt_gatt_deferred_rsp(id, NULL, 0U) != -EINVAL) {
			TEST_FAIL("A non-deferred Execute Write can be responded to");

			return BT_GATT_ERR(BT_ATT_ERR_UNLIKELY);
		}

		if (stage == STAGE_EXEC_MIXED_ERR) {
			return BT_GATT_ERR(TEST_DEFERRED_ERR);
		}

		if ((offset != 0U) || (len != WRITE_SIZE)) {
			TEST_FAIL("Mixed execute write len %u offset %u", len, offset);

			return BT_GATT_ERR(BT_ATT_ERR_UNLIKELY);
		}

		if (stage == STAGE_PREP_MIXED) {
			prep_mixed_writes++;
		}

		/* Write the deferred value of the mixed Execute into its own
		 * store, so the shared chrc_value stays as the other stages
		 * expect it.
		 */
		(void)memcpy(mixed_value, buf, len);
		mixed_seen = true;

		return 0;
	}

	if ((flags & BT_GATT_WRITE_FLAG_EXECUTE) != 0U) {
		if (prep_deferred) {
			TEST_FAIL("Execute write applied an unaccepted prepare");

			return BT_GATT_ERR(BT_ATT_ERR_UNLIKELY);
		}

		if (stage == STAGE_PREP_REORDER) {
			const uint8_t *value = buf;

			/* One reassembled write of both fragments, in the order
			 * the client sent them, whatever order they were accepted in.
			 */
			if ((offset != 0U) || (len != (2U * WRITE_SIZE))) {
				TEST_FAIL("Reordered execute len %u offset %u", len, offset);

				return BT_GATT_ERR(BT_ATT_ERR_UNLIKELY);
			}

			for (uint16_t i = 0U; i < WRITE_SIZE; i++) {
				if ((value[i] != (uint8_t)(REORDER_FIRST_BYTE + i)) ||
				    (value[WRITE_SIZE + i] !=
				     (uint8_t)(REORDER_SECOND_BYTE + i))) {
					TEST_FAIL("Reordered execute byte %u is 0x%02x 0x%02x", i,
						  value[i], value[WRITE_SIZE + i]);

					return BT_GATT_ERR(BT_ATT_ERR_UNLIKELY);
				}
			}

			reorder_exec_seen = true;
			pending_id = id;
			pending_is_read = false;
			pending_err = 0U;
			schedule_work(&respond_work, RESPOND_DELAY);

			return 0;
		}

		return exec_value(id, attr, buf, len, offset);
	}

	/* A Write Request */
	if (stage == STAGE_WRITE_NOW_ERR) {
		return BT_GATT_ERR(TEST_DEFERRED_ERR);
	}

	if ((offset != 0U) || (len != WRITE_SIZE) || (memcmp(buf, write_data, len) != 0)) {
		TEST_FAIL("Write of %u at %u is not what the client sent", len, offset);

		return BT_GATT_ERR(BT_ATT_ERR_UNLIKELY);
	}

	pending_id = id;
	pending_is_read = false;
	pending_err = 0U;
	if (stage == STAGE_WRITE_ERR) {
		pending_err = TEST_DEFERRED_ERR;
	}

	schedule_work(&respond_work, RESPOND_DELAY);

	return 0;
}

static ssize_t write_syncprep_chrc(struct bt_conn *conn, const struct bt_gatt_attr *attr,
				   const void *buf, uint16_t len, uint16_t offset, uint8_t flags)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(attr);

	if ((flags & BT_GATT_WRITE_FLAG_PREPARE) != 0U) {
		if (stage == STAGE_PREP_MIXED) {
			schedule_work(&waiting_prep_work, RESPOND_DELAY);
		}

		/* Only queued now; the value is written on the Execute Write */
		return 0;
	}

	if (stage == STAGE_PREP_LIMIT) {
		TEST_FAIL("A cancelled value was written");

		return BT_GATT_ERR(BT_ATT_ERR_UNLIKELY);
	}

	if ((stage == STAGE_PREP_MIXED) && (prep_mixed_writes != 1U)) {
		TEST_FAIL("Non-deferred value written before the deferred one that arrived first");

		return BT_GATT_ERR(BT_ATT_ERR_UNLIKELY);
	}

	if (stage == STAGE_PREP_MIXED) {
		prep_mixed_writes++;
	}

	if (offset != 0U) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_OFFSET);
	}

	if (len != sizeof(mixed_value)) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
	}

	/* The host writes this non-deferred value itself, so there is nothing
	 * to defer even when it shares an Execute Write with a deferred one.
	 */
	(void)memcpy(mixed_value, buf, len);

	return len;
}

static void execute_write_ended(struct bt_conn *conn, enum bt_gatt_execute_write_outcome outcome,
				uint8_t att_err)
{
	ARG_UNUSED(conn);

	ended_cnt++;
	ended_outcome = outcome;
	ended_err = att_err;
}

/* Checks what execute_write_ended reported in a stage with a deferred Execute Write */
static void check_execute_ended(void)
{
	enum bt_gatt_execute_write_outcome want = BT_GATT_EXECUTE_WRITE_WRITTEN;
	uint8_t want_err = 0U;

	switch (stage) {
	case STAGE_EXEC:
	case STAGE_EXEC_NOPREP:
		break;
	case STAGE_EXEC_ERR:
		/* The application rejected the first value */
		want = BT_GATT_EXECUTE_WRITE_FAILED;
		want_err = TEST_DEFERRED_ERR;
		break;
	case STAGE_PIPELINE_EATT:
		/* The enhanced bearer closed, so no response was sent */
		want = BT_GATT_EXECUTE_WRITE_FAILED;
		break;
	default:
		return;
	}

	if ((ended_cnt != 1U) || (ended_outcome != want) || (ended_err != want_err)) {
		TEST_FAIL("Stage %u: execute_write_ended called %u times, outcome %d, error 0x%02x",
			  stage, ended_cnt, ended_outcome, ended_err);
	}
}

static ssize_t write_cp_chrc(struct bt_conn *conn, const struct bt_gatt_attr *attr, const void *buf,
			     uint16_t len, uint16_t offset, uint8_t flags)
{
	const uint8_t *value = buf;
	int err;

	if (len != 1U) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
	}

	if (((stage == STAGE_EXEC) && (exec_cnt != 2U)) ||
	    ((stage == STAGE_EXEC_ERR) && (exec_cnt != 1U)) ||
	    ((stage == STAGE_EXEC_NOPREP) && (exec_cnt != 1U))) {
		TEST_FAIL("Execute write of stage %u wrote %u values", stage, exec_cnt);

		return BT_GATT_ERR(BT_ATT_ERR_UNLIKELY);
	}

	check_execute_ended();
	ended_cnt = 0U;

	stage = value[0];
	exec_cnt = 0U;
	/* A rejected prepare stays unaccepted */
	prep_deferred = false;
	printk("stage %u\n", stage);

	release_held();
	if (stage == STAGE_MULT_SYNC) {
		/* Once the response to this write has been sent */
		schedule_work(&hold_work, RSP_SENT_TIME);
	}

	if ((stage == STAGE_PIPELINE) && use_eatt) {
		/* Only the enhanced bearer went, and its request with it */
		err = bt_gatt_deferred_rsp(pending_id, chrc_value, sizeof(chrc_value));
		if ((bt_eatt_count(conn) != 0U) || (err != -EINVAL)) {
			TEST_FAIL("%u enhanced bearers, late rsp %d", bt_eatt_count(conn), err);
		}
	}

	return len;
}

BT_GATT_SERVICE_DEFINE(test_deferred_svc, BT_GATT_PRIMARY_SERVICE(TEST_DEFERRED_SERVICE_UUID),
		       BT_GATT_DEFERRED_CHARACTERISTIC(TEST_DEFERRED_CHRC_UUID,
						       BT_GATT_CHRC_READ | BT_GATT_CHRC_WRITE,
						       BT_GATT_PERM_READ | BT_GATT_PERM_WRITE |
							       BT_GATT_PERM_PREPARE_WRITE,
						       read_deferred_chrc, write_deferred_chrc,
						       write_cmd_deferred_chrc,
						       authorize_prepare_deferred_chrc, NULL),
		       BT_GATT_CHARACTERISTIC(TEST_CP_CHRC_UUID, BT_GATT_CHRC_WRITE,
					      BT_GATT_PERM_WRITE, NULL, write_cp_chrc, NULL),
		       BT_GATT_DEFERRED_CHARACTERISTIC(TEST_DEFERRED2_CHRC_UUID,
						       BT_GATT_CHRC_READ | BT_GATT_CHRC_WRITE,
						       BT_GATT_PERM_READ | BT_GATT_PERM_WRITE |
							       BT_GATT_PERM_PREPARE_WRITE,
						       read_deferred_chrc2, write_deferred_chrc,
						       write_cmd_deferred_chrc,
						       authorize_prepare_deferred_chrc, NULL),
		       BT_GATT_CHARACTERISTIC(TEST_SYNC_CHRC_UUID, BT_GATT_CHRC_READ,
					      BT_GATT_PERM_READ, read_sync_chrc, NULL, NULL),
		       BT_GATT_CHARACTERISTIC(TEST_SYNCPREP_CHRC_UUID, BT_GATT_CHRC_WRITE,
					      BT_GATT_PERM_WRITE | BT_GATT_PERM_PREPARE_WRITE,
					      NULL, write_syncprep_chrc, NULL),
		       BT_GATT_CHARACTERISTIC(TEST_FILL_CHRC_UUID, BT_GATT_CHRC_READ,
					      BT_GATT_PERM_READ, read_fill_chrc, NULL, NULL),
		       BT_GATT_DEFERRED_CHARACTERISTIC(TEST_DEFERRED3_CHRC_UUID, BT_GATT_CHRC_WRITE,
						       BT_GATT_PERM_WRITE, NULL,
						       write_deferred_chrc, NULL,
						       authorize_prepare_deferred_chrc, NULL),
		       BT_GATT_DEFERRED_CHARACTERISTIC(TEST_CMD_ONLY_CHRC_UUID,
						       BT_GATT_CHRC_WRITE_WITHOUT_RESP,
						       BT_GATT_PERM_WRITE, NULL, NULL,
						       write_cmd_only_chrc, NULL, NULL),
		       BT_GATT_DEFERRED_CHARACTERISTIC(TEST_NO_AUTHORIZE_PREPARE_CHRC_UUID,
						       BT_GATT_CHRC_WRITE,
						       BT_GATT_PERM_WRITE |
							       BT_GATT_PERM_PREPARE_WRITE,
						       NULL, write_no_authorize_prepare_chrc, NULL,
						       NULL, NULL));

/* STAGE_UNREGISTER: the deferred methods of this service try to unregister it
 * from the system work queue while they run, which has to fail
 */
static struct bt_gatt_service *unreg_svc;
static K_SEM_DEFINE(unreg_sem, 0, 1);
static int unreg_err;

static void unreg_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	unreg_err = bt_gatt_service_unregister(unreg_svc);
	k_sem_give(&unreg_sem);
}

static K_WORK_DEFINE(unreg_work, unreg_work_handler);

/* Responds from the method itself, once another thread has failed to
 * unregister the service
 */
static int try_unregister(uint32_t id, const void *data, uint16_t len)
{
	int err;

	err = k_work_submit(&unreg_work);
	if (err < 0) {
		TEST_FAIL("Unable to submit work (err %d)", err);

		return BT_GATT_ERR(BT_ATT_ERR_UNLIKELY);
	}

	err = k_sem_take(&unreg_sem, K_FOREVER);
	if (err != 0) {
		TEST_FAIL("Waiting for the unregistration failed (err %d)", err);

		return BT_GATT_ERR(BT_ATT_ERR_UNLIKELY);
	}

	if (unreg_err != -EBUSY) {
		TEST_FAIL("Unregistering while a deferred method ran returned %d", unreg_err);

		return BT_GATT_ERR(BT_ATT_ERR_UNLIKELY);
	}

	err = bt_gatt_deferred_rsp(id, data, len);
	if (err != 0) {
		TEST_FAIL("Deferred response failed (err %d)", err);

		return BT_GATT_ERR(BT_ATT_ERR_UNLIKELY);
	}

	return 0;
}

static int read_unreg_chrc(struct bt_conn *conn, uint32_t id, const struct bt_gatt_attr *attr,
			   uint16_t offset, uint16_t max_len)
{
	static const uint8_t value = 1U;

	ARG_UNUSED(conn);
	ARG_UNUSED(attr);
	ARG_UNUSED(offset);
	ARG_UNUSED(max_len);

	return try_unregister(id, &value, sizeof(value));
}

/* The client writes and prepares write_data at offset 0 */
static bool unreg_value_is_sent(const void *buf, uint16_t len, uint16_t offset)
{
	return (offset == 0U) && (len == sizeof(write_data)) && (memcmp(buf, write_data, len) == 0);
}

static int write_unreg_chrc(struct bt_conn *conn, uint32_t id, const struct bt_gatt_attr *attr,
			    const void *buf, uint16_t len, uint16_t offset,
			    enum bt_gatt_attr_write_flag flags)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(attr);
	ARG_UNUSED(flags);

	if (!unreg_value_is_sent(buf, len, offset)) {
		TEST_FAIL("Write of %u at %u is not what the client sent", len, offset);

		return BT_GATT_ERR(BT_ATT_ERR_UNLIKELY);
	}

	return try_unregister(id, NULL, 0U);
}

__maybe_unused static int authorize_unreg_chrc(struct bt_conn *conn, uint32_t id,
					       const struct bt_gatt_attr *attr, const void *buf,
					       uint16_t len, uint16_t offset)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(attr);

	if (!unreg_value_is_sent(buf, len, offset)) {
		TEST_FAIL("Prepare of %u at %u is not what the client sent", len, offset);

		return BT_GATT_ERR(BT_ATT_ERR_UNLIKELY);
	}

	return try_unregister(id, NULL, 0U);
}

static struct bt_gatt_attr unreg_attrs[] = {
	BT_GATT_PRIMARY_SERVICE(TEST_UNREG_SERVICE_UUID),
	BT_GATT_DEFERRED_CHARACTERISTIC(TEST_UNREG_CHRC_UUID,
					BT_GATT_CHRC_READ | BT_GATT_CHRC_WRITE,
					BT_GATT_PERM_READ | BT_GATT_PERM_WRITE |
						BT_GATT_PERM_PREPARE_WRITE,
					read_unreg_chrc, write_unreg_chrc, NULL,
					authorize_unreg_chrc, NULL),
};

static struct bt_gatt_service unreg_service = BT_GATT_SERVICE(unreg_attrs);

static void connected(struct bt_conn *conn, uint8_t err)
{
	if (err != 0) {
		TEST_FAIL("Failed to connect to %s (%u)", bt_conn_dst_str(conn), err);

		return;
	}

	g_conn = bt_conn_ref(conn);

	SET_FLAG(flag_is_connected);
}

static void security_changed(struct bt_conn *conn, bt_security_t level,
			     enum bt_security_err security_err)
{
	if (security_err == BT_SECURITY_ERR_SUCCESS && level > BT_SECURITY_L1) {
		SET_FLAG(flag_is_encrypted);
	}
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
	int err;

	printk("Disconnected: %s (reason 0x%02x)\n", bt_conn_dst_str(conn), reason);

	bt_conn_drop(&g_conn);

	if (stage == STAGE_PREP0) {
		/* The enhanced bearer was dropped for the pipelined prepare;
		 * the client ends the test by dropping the connection
		 */
		SET_FLAG(flag_test_done);

		return;
	}

	if (stage == STAGE_PREP_LIMIT) {
		/* The client ends the test by dropping the connection */
		if (!limit_exec_released) {
			TEST_FAIL("The held execute write value was never released");

			return;
		}

		SET_FLAG(flag_test_done);

		return;
	}

	if (stage != STAGE_PIPELINE) {
		TEST_FAIL("Disconnected in stage %u", stage);

		return;
	}

	/* The bearer the request arrived on is gone */
	err = bt_gatt_deferred_rsp(pending_id, chrc_value, sizeof(chrc_value));
	if (err != -EINVAL) {
		TEST_FAIL("Deferred response accepted after disconnect (err %d)", err);

		return;
	}

	if (!command_seen) {
		TEST_FAIL("Write command was never seen");

		return;
	}

	if (!command_only_seen) {
		TEST_FAIL("Write command of the command-only attribute was never seen");

		return;
	}

	if (!execute_seen) {
		TEST_FAIL("Execute write was never seen");

		return;
	}

	if (!mixed_seen) {
		TEST_FAIL("Mixed execute write was never seen");

		return;
	}

	if (use_eatt && !reorder_exec_seen) {
		TEST_FAIL("Reordered execute write was never seen");

		return;
	}

	if (use_eatt && (prep_mixed_writes != 2U)) {
		TEST_FAIL("Mixed prepares wrote %u values", prep_mixed_writes);

		return;
	}

	SET_FLAG(flag_test_done);
}

/* The prepare-limit image holds the first value of the Execute Write until the client is
 * done preparing on the other bearer
 */
static void release_limit_exec(void)
{
	int err;

	WAIT_FOR_FLAG(flag_limit_exec_held);
	bk_sync_wait();

	limit_exec_released = true;
	exec_pending = false;
	err = bt_gatt_deferred_rsp(limit_exec_id, NULL, 0U);
	if (err != 0) {
		TEST_FAIL("Releasing the held execute write value failed (err %d)", err);
	}
}

/* In the EATT test, STAGE_PREP_POOL accepts its deferred prepare once the client
 * has had the next prepare refused
 */
static void accept_pool_prep(void)
{
	bk_sync_wait();

	schedule_work(&waiting_prep_work, K_NO_WAIT);
}

static void test_main_common(bool connect_eatt, bool prep_limit)
{
	static struct bt_gatt_cb gatt_callbacks = {
		.execute_write_ended = execute_write_ended,
	};
	static struct bt_conn_cb conn_callbacks = {
		.connected = connected,
		.disconnected = disconnected,
		.security_changed = security_changed,
	};
	const struct bt_data ad[] = {
		BT_DATA_BYTES(BT_DATA_FLAGS, (BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR)),
		BT_DATA(BT_DATA_NAME_COMPLETE, CONFIG_BT_DEVICE_NAME,
			sizeof(CONFIG_BT_DEVICE_NAME) - 1),
	};
	int err;

	TEST_ASSERT(bk_sync_init() == 0, "Failed to open backchannel");

	fill_values();
	use_eatt = connect_eatt;

	err = bt_conn_cb_register(&conn_callbacks);
	if (err != 0) {
		TEST_FAIL("Registering the connection callbacks failed (err %d)", err);

		return;
	}

	bt_gatt_cb_register(&gatt_callbacks);

	err = bt_enable(NULL);
	if (err != 0) {
		TEST_FAIL("Bluetooth init failed (err %d)", err);

		return;
	}

	unreg_svc = &unreg_service;
	err = bt_gatt_service_register(unreg_svc);
	if (err != 0) {
		TEST_FAIL("Registering the service failed (err %d)", err);

		return;
	}

	err = bt_le_adv_start(BT_LE_ADV_CONN_FAST_1, ad, ARRAY_SIZE(ad), NULL, 0);
	if (err != 0) {
		TEST_FAIL("Advertising failed to start (err %d)", err);

		return;
	}

	if (connect_eatt) {
		WAIT_FOR_FLAG(flag_is_connected);
		WAIT_FOR_FLAG(flag_is_encrypted);

		err = bt_eatt_connect(g_conn, CONFIG_BT_EATT_MAX);
		if (err != 0) {
			TEST_FAIL("Failed to connect EATT channels (err %d)", err);

			return;
		}
	}

	if (prep_limit) {
		release_limit_exec();
	} else if (connect_eatt) {
		accept_pool_prep();
	}

	WAIT_FOR_FLAG(flag_test_done);

	TEST_PASS("GATT server passed");
}

static void test_main_eatt(void)
{
	test_main_common(true, false);
}

static void test_main_no_eatt(void)
{
	test_main_common(false, false);
}

static void test_main_prep_limit(void)
{
	test_main_common(true, true);
}

static const struct bst_test_instance test_deferred_server[] = {
	{
		.test_id = "gatt_server_deferred_eatt",
		.test_main_f = test_main_eatt,
	},
	{
		.test_id = "gatt_server_deferred_no_eatt",
		.test_main_f = test_main_no_eatt,
	},
	{
		/* Prepare-count-0 image: a deferred read, then a pipelined
		 * Prepare Write whose handler is compiled out
		 */
		.test_id = "gatt_server_prep0",
		.test_main_f = test_main_no_eatt,
	},
	{
		/* Prepare-limit image: an Execute Write held on the unenhanced
		 * bearer while the client prepares on the enhanced one
		 */
		.test_id = "gatt_server_prep_limit",
		.test_main_f = test_main_prep_limit,
	},
	BSTEST_END_MARKER,
};

struct bst_test_list *test_gatt_deferred_server_install(struct bst_test_list *tests)
{
	return bst_add_tests(tests, test_deferred_server);
}

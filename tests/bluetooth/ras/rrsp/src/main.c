/*
 * Copyright (c) 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Unit tests of the RAS server (subsys/bluetooth/services/ras/rrsp.c): Control Point
 * responses and the ranging data buffer overwrite and drop paths.
 */

#include <errno.h>
#include <string.h>

#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/services/ras.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/net_buf.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/iterable_sections.h>
#include <zephyr/ztest.h>

#include "ras_internal.h"
#include "kernel_mocks.h"
#include "mocks.h"

#define REASON_REMOTE_USER_TERM 0x13

/* Lets the server work items run */
static void settle(void)
{
	mock_kernel_advance_ms(10);
}

static const struct bt_gatt_attr *ras_attr(uint16_t uuid)
{
	STRUCT_SECTION_FOREACH(bt_gatt_service_static, svc) {
		for (size_t i = 0; i < svc->attr_count; i++) {
			const struct bt_gatt_attr *a = &svc->attrs[i];

			if (a->uuid->type == BT_UUID_TYPE_16 && BT_UUID_16(a->uuid)->val == uuid) {
				return a;
			}
		}
	}

	zassert_unreachable("attribute 0x%04x not found", uuid);

	return NULL;
}

static void conn_event(uint8_t ci, bool connected)
{
	STRUCT_SECTION_FOREACH(bt_conn_cb, cb) {
		if (connected && cb->connected != NULL) {
			cb->connected(&mock_conns[ci], 0);
		} else if (!connected && cb->disconnected != NULL) {
			cb->disconnected(&mock_conns[ci], REASON_REMOTE_USER_TERM);
		}
	}
}

/*
 * Pass one subevent of procedure @p proc to the server, with @p nsteps mode-0 steps of 3 data
 * octets each.
 */
static int subevent(uint8_t ci, uint16_t proc, uint8_t nsteps, bool last)
{
	static uint8_t steps[16 * 6];
	struct net_buf_simple sb = {
		.data = steps,
		.len = (uint16_t)(nsteps * 6U),
		.size = sizeof(steps),
		.__buf = steps,
	};
	struct bt_conn_le_cs_subevent_result r = {0};

	zassert_true(nsteps <= 16U);

	for (unsigned int i = 0; i < nsteps; i++) {
		uint8_t *s = &steps[i * 6U];

		s[0] = 0x00;
		s[1] = 0x02;
		s[2] = 3;
		s[3] = (uint8_t)proc;
		s[4] = (uint8_t)i;
		s[5] = 0x5A;
	}

	r.header.procedure_counter = proc;
	r.header.num_steps_reported = nsteps;
	r.header.procedure_done_status =
		last ? BT_CONN_LE_CS_PROCEDURE_COMPLETE : BT_CONN_LE_CS_PROCEDURE_INCOMPLETE;
	r.header.subevent_done_status = BT_CONN_LE_CS_SUBEVENT_COMPLETE;
	r.step_data_buf = (nsteps > 0U) ? &sb : NULL;

	/* Deliver it as the Host does for a real LE CS Subevent Result event */
	STRUCT_SECTION_FOREACH(bt_conn_cb, cb) {
		if (cb->le_cs_subevent_data_available != NULL) {
			cb->le_cs_subevent_data_available(&mock_conns[ci], &r);
		}
	}

	return 0;
}

static void procedure(uint8_t ci, uint16_t proc)
{
	zassert_ok(subevent(ci, proc, 1, true));
	settle();
}

static void cp_write(uint8_t ci, uint8_t op, uint16_t counter)
{
	const struct bt_gatt_attr *cp = ras_attr(BT_UUID_RAS_CP_VAL);
	uint8_t buf[3] = {op};
	ssize_t ret;

	sys_put_le16(counter, &buf[1]);
	ret = cp->write(&mock_conns[ci], cp, buf, sizeof(buf), 0, 0);
	zassert_equal(ret, sizeof(buf), "Control Point write failed (%d)", (int)ret);
}

/* Number of transmissions on @p ci to characteristic @p uuid, starting at log entry @p from */
static size_t tx_count(size_t from, uint8_t ci, uint16_t uuid)
{
	size_t n = 0;

	for (size_t i = from; i < mock_tx_count; i++) {
		n += (mock_tx_log[i].ci == ci && mock_tx_log[i].uuid == uuid) ? 1U : 0U;
	}

	return n;
}

/* Last transmission on @p ci to characteristic @p uuid, starting at log entry @p from */
static const struct mock_tx *tx_last(size_t from, uint8_t ci, uint16_t uuid)
{
	const struct mock_tx *t = NULL;

	for (size_t i = from; i < mock_tx_count; i++) {
		if (mock_tx_log[i].ci == ci && mock_tx_log[i].uuid == uuid) {
			t = &mock_tx_log[i];
		}
	}

	zassert_not_null(t, "nothing sent to 0x%04x on connection %u", uuid, ci);

	return t;
}

static void expect_rsp_code(size_t from, uint8_t ci, uint8_t code)
{
	const struct mock_tx *t = tx_last(from, ci, BT_UUID_RAS_CP_VAL);

	zassert_false(t->notify, "Control Point must be indicated");
	zassert_equal(t->len, 2);
	zassert_equal(t->data[0], RAS_CP_RSP_CODE);
	zassert_equal(t->data[1], code, "Response Code 0x%02x, expected 0x%02x", t->data[1], code);
}

/* True if any Control Point indication since log entry @p from is Response Code @p code */
static bool tx_has_rsp_code(size_t from, uint8_t ci, uint8_t code)
{
	for (size_t i = from; i < mock_tx_count; i++) {
		const struct mock_tx *t = &mock_tx_log[i];

		if (t->ci == ci && t->uuid == BT_UUID_RAS_CP_VAL && t->len == 2U &&
		    t->data[0] == RAS_CP_RSP_CODE && t->data[1] == code) {
			return true;
		}
	}

	return false;
}

static void expect_counter(size_t from, uint8_t ci, uint16_t uuid, uint16_t counter)
{
	const struct mock_tx *t = tx_last(from, ci, uuid);

	zassert_equal(t->len, 2);
	zassert_equal(sys_get_le16(t->data), counter, "counter %u, expected %u",
		      sys_get_le16(t->data), counter);
}

static uint16_t read_counter(uint8_t ci, uint16_t uuid)
{
	const struct bt_gatt_attr *a = ras_attr(uuid);
	uint8_t v[2];

	zassert_equal(a->read(&mock_conns[ci], a, v, sizeof(v), 0), sizeof(v));

	return sys_get_le16(v);
}

/* Get, then expect the segments and Complete Ranging Data Response, then ACK */
static void get_and_ack(uint8_t ci, uint16_t counter)
{
	size_t from = mock_tx_count;
	const struct mock_tx *t;

	cp_write(ci, RAS_CP_GET_RANGING_DATA, counter);
	settle();

	zassert_true(tx_count(from, ci, BT_UUID_RAS_ONDEMAND_RD_VAL) > 0U, "no segment sent");
	t = tx_last(from, ci, BT_UUID_RAS_CP_VAL);
	zassert_equal(t->len, RAS_CP_COMPLETE_LEN);
	zassert_equal(t->data[0], RAS_CP_RSP_COMPLETE_RANGING_DATA);
	zassert_equal(sys_get_le16(&t->data[1]), counter);

	from = mock_tx_count;
	cp_write(ci, RAS_CP_ACK_RANGING_DATA, counter);
	settle();
	expect_rsp_code(from, ci, RAS_RSP_SUCCESS);
}

static void *setup(void)
{
	zassert_ok(uut_init());

	return NULL;
}

static void before(void *f)
{
	ARG_UNUSED(f);

	conn_event(0, false);
	conn_event(1, false);
	settle();
	mock_kernel_reset();
	mock_reset();
	conn_event(0, true);
	conn_event(1, true);
	mock_subscribe_all(0);
	mock_subscribe_all(1);
}

static void after(void *f)
{
	ARG_UNUSED(f);

	conn_event(0, false);
	conn_event(1, false);
	settle();
}

/* Get Ranging Data for a procedure still being received: Procedure Not Completed */
ZTEST(ras_rrsp, test_get_procedure_being_built)
{
	size_t from;

	zassert_ok(subevent(0, 5, 1, false));
	settle();
	zassert_equal(tx_count(0, 0, BT_UUID_RAS_RD_READY_VAL), 0U, "Ready before completion");

	from = mock_tx_count;
	cp_write(0, RAS_CP_GET_RANGING_DATA, 5);
	settle();
	expect_rsp_code(from, 0, RAS_RSP_PROCEDURE_NOT_COMPLETED);
	zassert_equal(tx_count(from, 0, BT_UUID_RAS_ONDEMAND_RD_VAL), 0U);

	/* The rest of the procedure is still accepted and served */
	from = mock_tx_count;
	zassert_ok(subevent(0, 5, 1, true));
	settle();
	expect_counter(from, 0, BT_UUID_RAS_RD_READY_VAL, 5);
	get_and_ack(0, 5);
}

/* A subevent of an older procedure does not replace the procedure being built */
ZTEST(ras_rrsp, test_stale_subevent_ignored)
{
	size_t from;

	zassert_ok(subevent(0, 6, 1, false));
	settle();

	/* The controller reports a late subevent of procedure 5, it is dropped without error */
	from = mock_tx_count;
	zassert_ok(subevent(0, 5, 1, true));
	settle();
	zassert_equal(tx_count(from, 0, BT_UUID_RAS_RD_READY_VAL), 0U, "Ready for stale procedure");

	/* Procedure 6 is still being built and completes normally */
	from = mock_tx_count;
	zassert_ok(subevent(0, 6, 1, true));
	settle();
	expect_counter(from, 0, BT_UUID_RAS_RD_READY_VAL, 6);
	get_and_ack(0, 6);

	/* Nothing was stored for procedure 5 */
	from = mock_tx_count;
	cp_write(0, RAS_CP_GET_RANGING_DATA, 5);
	settle();
	expect_rsp_code(from, 0, RAS_RSP_NO_RECORDS_FOUND);
}

/* The older-than test wraps at 16 bits: counter 0 is newer than counter 0xFFFF */
ZTEST(ras_rrsp, test_stale_subevent_counter_wrap)
{
	size_t from;

	zassert_ok(subevent(0, 0xFFFF, 1, false));
	settle();

	/* Counter 0xFFFE is older than 0xFFFF and is dropped */
	zassert_ok(subevent(0, 0xFFFE, 1, true));
	settle();

	/* Counter 0 is newer than 0xFFFF: the incomplete procedure is replaced */
	from = mock_tx_count;
	zassert_ok(subevent(0, 0, 1, true));
	settle();
	expect_counter(from, 0, BT_UUID_RAS_RD_READY_VAL, 0);
	get_and_ack(0, 0);
}

/* Every RAS attribute that is read, written or sent needs LE Secure Connections */
ZTEST(ras_rrsp, test_perm_lesc)
{
	size_t checked = 0;

	STRUCT_SECTION_FOREACH(bt_gatt_service_static, svc) {
		for (size_t i = 0; i < svc->attr_count; i++) {
			const struct bt_gatt_attr *a = &svc->attrs[i];
			uint16_t perm = a->perm;

			/* Service and characteristic declarations are always readable */
			if (a->uuid->type == BT_UUID_TYPE_16 &&
			    (BT_UUID_16(a->uuid)->val == BT_UUID_GATT_PRIMARY_VAL ||
			     BT_UUID_16(a->uuid)->val == BT_UUID_GATT_CHRC_VAL)) {
				continue;
			}

			if ((perm & (BT_GATT_PERM_READ | BT_GATT_PERM_READ_ENCRYPT)) != 0U) {
				zassert_true((perm & BT_GATT_PERM_READ_LESC) != 0U,
					     "attribute %zu read without LESC", i);
				checked++;
			}

			if ((perm & (BT_GATT_PERM_WRITE | BT_GATT_PERM_WRITE_ENCRYPT)) != 0U) {
				zassert_true((perm & BT_GATT_PERM_WRITE_LESC) != 0U,
					     "attribute %zu written without LESC", i);
				checked++;
			}
		}
	}

	/* Features, On-demand, Control Point, Ready, Overwritten, 4 CCCs read and write */
	zassert_equal(checked, 13U, "%zu permissions checked", checked);
}

/* Get and ACK for a counter that is not stored: No Records Found */
ZTEST(ras_rrsp, test_get_ack_unknown_counter)
{
	size_t from = mock_tx_count;

	cp_write(0, RAS_CP_GET_RANGING_DATA, 7);
	settle();
	expect_rsp_code(from, 0, RAS_RSP_NO_RECORDS_FOUND);

	from = mock_tx_count;
	cp_write(0, RAS_CP_ACK_RANGING_DATA, 7);
	settle();
	expect_rsp_code(from, 0, RAS_RSP_NO_RECORDS_FOUND);
}

/* A counter above 12 bits matches no record, even if its low 12 bits are stored */
ZTEST(ras_rrsp, test_get_ack_counter_above_12_bits)
{
	size_t from;

	procedure(0, 5);

	from = mock_tx_count;
	cp_write(0, RAS_CP_GET_RANGING_DATA, 0x1005);
	settle();
	expect_rsp_code(from, 0, RAS_RSP_NO_RECORDS_FOUND);
	zassert_equal(tx_count(from, 0, BT_UUID_RAS_ONDEMAND_RD_VAL), 0U);

	from = mock_tx_count;
	cp_write(0, RAS_CP_ACK_RANGING_DATA, 0x1005);
	settle();
	expect_rsp_code(from, 0, RAS_RSP_NO_RECORDS_FOUND);

	/* Counter 5 is still stored */
	get_and_ack(0, 5);
}

/* Unsubscribing during a transfer: Procedure Not Completed, the data stays stored */
ZTEST(ras_rrsp, test_unsubscribe_during_transfer)
{
	size_t from;

	/* 4 + 8 + 8 * 4 = 44 octets, three segments with ATT_MTU 23 */
	zassert_ok(subevent(0, 9, 8, true));
	settle();

	mock_mtu = 23;
	mock_hold(0, true);
	from = mock_tx_count;
	cp_write(0, RAS_CP_GET_RANGING_DATA, 9);
	settle();
	zassert_equal(tx_count(from, 0, BT_UUID_RAS_ONDEMAND_RD_VAL), 1U);

	mock_set_subscription(0, BT_UUID_RAS_ONDEMAND_RD_VAL, 0);
	mock_hold(0, false);
	mock_release(0);
	settle();

	expect_rsp_code(from, 0, RAS_RSP_PROCEDURE_NOT_COMPLETED);
	zassert_equal(tx_count(from, 0, BT_UUID_RAS_ONDEMAND_RD_VAL), 1U);

	mock_subscribe_all(0);
	get_and_ack(0, 9);
}

/* A full pool overwrites the oldest procedure of the same connection */
ZTEST(ras_rrsp, test_overwrite_own_oldest)
{
	size_t from;

	procedure(0, 1);
	procedure(0, 2);
	procedure(0, 3);
	zassert_equal(tx_count(0, 0, BT_UUID_RAS_RD_OVERWRITTEN_VAL), 0U);

	from = mock_tx_count;
	procedure(0, 4);
	expect_counter(from, 0, BT_UUID_RAS_RD_OVERWRITTEN_VAL, 1);
	expect_counter(from, 0, BT_UUID_RAS_RD_READY_VAL, 4);
	zassert_equal(tx_count(from, 1, BT_UUID_RAS_RD_OVERWRITTEN_VAL), 0U);
	zassert_equal(read_counter(0, BT_UUID_RAS_RD_OVERWRITTEN_VAL), 1);

	from = mock_tx_count;
	cp_write(0, RAS_CP_GET_RANGING_DATA, 1);
	settle();
	expect_rsp_code(from, 0, RAS_RSP_NO_RECORDS_FOUND);

	get_and_ack(0, 2);
	get_and_ack(0, 3);
	get_and_ack(0, 4);
}

/* A connection with no stored data overwrites an older procedure of another connection */
ZTEST(ras_rrsp, test_overwrite_other_older)
{
	size_t from;

	procedure(0, 1);
	procedure(0, 2);
	procedure(0, 3);

	from = mock_tx_count;
	procedure(1, 10);
	expect_counter(from, 0, BT_UUID_RAS_RD_OVERWRITTEN_VAL, 1);
	expect_counter(from, 1, BT_UUID_RAS_RD_READY_VAL, 10);
	zassert_equal(tx_count(from, 1, BT_UUID_RAS_RD_OVERWRITTEN_VAL), 0U);

	get_and_ack(1, 10);
	get_and_ack(0, 2);
	get_and_ack(0, 3);
}

/*
 * The most recent procedure of a connection is never overwritten by another connection: when
 * every other buffer is being built or sent, the new procedure is dropped.
 */
ZTEST(ras_rrsp, test_drop_keeps_newest_of_other)
{
	size_t from;

	/* Connection 0: counter 1 being sent, counter 2 stored, counter 3 being built */
	zassert_ok(subevent(0, 1, 8, true));
	settle();
	mock_mtu = 23;
	mock_hold(0, true);
	cp_write(0, RAS_CP_GET_RANGING_DATA, 1);
	settle();

	zassert_ok(subevent(0, 2, 1, true));
	zassert_ok(subevent(0, 3, 1, false));

	/* Connection 1 finds no buffer it may take */
	from = mock_tx_count;
	zassert_ok(subevent(1, 10, 1, true));
	settle();
	zassert_equal(tx_count(from, 1, BT_UUID_RAS_RD_READY_VAL), 0U);

	/* The rest of the dropped procedure is ignored */
	zassert_ok(subevent(1, 10, 1, true));
	settle();
	zassert_equal(tx_count(from, 1, BT_UUID_RAS_RD_READY_VAL), 0U);

	/* Nothing of connection 0 was overwritten */
	mock_hold(0, false);
	mock_release(0);
	settle();
	zassert_equal(tx_count(0, 0, BT_UUID_RAS_RD_OVERWRITTEN_VAL), 0U);

	from = mock_tx_count;
	cp_write(0, RAS_CP_ACK_RANGING_DATA, 1);
	settle();
	expect_rsp_code(from, 0, RAS_RSP_SUCCESS);
	get_and_ack(0, 2);
}

/* A procedure larger than one buffer is dropped without Ranging Data Ready */
ZTEST(ras_rrsp, test_drop_too_large)
{
	size_t from = mock_tx_count;

	/* 4 + 16 * (8 + 16 * 4) = 1156 octets, more than CONFIG_BT_RAS_RRSP_BUF_SIZE */
	for (unsigned int i = 0; i < 16U; i++) {
		zassert_ok(subevent(0, 20, 16, i == 15U));
	}

	settle();
	zassert_equal(tx_count(from, 0, BT_UUID_RAS_RD_READY_VAL), 0U);

	from = mock_tx_count;
	cp_write(0, RAS_CP_GET_RANGING_DATA, 20);
	settle();
	expect_rsp_code(from, 0, RAS_RSP_NO_RECORDS_FOUND);

	/* The next procedure is stored normally */
	procedure(0, 21);
	get_and_ack(0, 21);
}

/* Get, then expect the segments and Complete Ranging Data Response, without the ACK */
static void get_only(uint8_t ci, uint16_t counter)
{
	size_t from = mock_tx_count;
	const struct mock_tx *t;

	cp_write(ci, RAS_CP_GET_RANGING_DATA, counter);
	settle();

	zassert_true(tx_count(from, ci, BT_UUID_RAS_ONDEMAND_RD_VAL) > 0U, "no segment sent");
	t = tx_last(from, ci, BT_UUID_RAS_CP_VAL);
	zassert_equal(t->data[0], RAS_CP_RSP_COMPLETE_RANGING_DATA);
	zassert_equal(sys_get_le16(&t->data[1]), counter);
}

/* The procedure lasts until ACK Ranging Data: other Op Codes get Server Busy */
ZTEST(ras_rrsp, test_busy_until_ack)
{
	size_t from;

	procedure(0, 1);
	procedure(0, 2);
	get_only(0, 1);

	/* Get of the same and of another counter before the ACK */
	from = mock_tx_count;
	cp_write(0, RAS_CP_GET_RANGING_DATA, 1);
	settle();
	expect_rsp_code(from, 0, RAS_RSP_SERVER_BUSY);
	zassert_equal(tx_count(from, 0, BT_UUID_RAS_ONDEMAND_RD_VAL), 0U);

	from = mock_tx_count;
	cp_write(0, RAS_CP_GET_RANGING_DATA, 2);
	settle();
	expect_rsp_code(from, 0, RAS_RSP_SERVER_BUSY);

	/* ACK of another stored counter is busy too, counter 2 is kept */
	from = mock_tx_count;
	cp_write(0, RAS_CP_ACK_RANGING_DATA, 2);
	settle();
	expect_rsp_code(from, 0, RAS_RSP_SERVER_BUSY);

	/* The awaited ACK still ends the procedure */
	from = mock_tx_count;
	cp_write(0, RAS_CP_ACK_RANGING_DATA, 1);
	settle();
	expect_rsp_code(from, 0, RAS_RSP_SUCCESS);

	from = mock_tx_count;
	cp_write(0, RAS_CP_GET_RANGING_DATA, 1);
	settle();
	expect_rsp_code(from, 0, RAS_RSP_NO_RECORDS_FOUND);

	get_and_ack(0, 2);
}

/* An ACK of a counter that is not stored gets No Records Found while the ACK is awaited */
ZTEST(ras_rrsp, test_ack_unknown_during_ack_wait)
{
	size_t from;

	procedure(0, 1);
	get_only(0, 1);

	from = mock_tx_count;
	cp_write(0, RAS_CP_ACK_RANGING_DATA, 0x0FFF);
	settle();
	expect_rsp_code(from, 0, RAS_RSP_NO_RECORDS_FOUND);

	from = mock_tx_count;
	cp_write(0, RAS_CP_ACK_RANGING_DATA, 1);
	settle();
	expect_rsp_code(from, 0, RAS_RSP_SUCCESS);
}

/* During the transfer, an ACK of another stored counter is busy and keeps it */
ZTEST(ras_rrsp, test_ack_other_during_transfer)
{
	size_t from;

	zassert_ok(subevent(0, 1, 8, true));
	procedure(0, 2);
	mock_mtu = 23;
	mock_hold(0, true);
	cp_write(0, RAS_CP_GET_RANGING_DATA, 1);
	settle();

	from = mock_tx_count;
	cp_write(0, RAS_CP_ACK_RANGING_DATA, 2);
	mock_hold(0, false);
	mock_release(0);
	settle();
	zassert_true(tx_has_rsp_code(from, 0, RAS_RSP_SERVER_BUSY));

	cp_write(0, RAS_CP_ACK_RANGING_DATA, 1);
	settle();
	get_and_ack(0, 2);
}

/* During the transfer, an ACK of an unknown counter is busy too, not No Records Found */
ZTEST(ras_rrsp, test_ack_unknown_during_transfer)
{
	size_t from;

	zassert_ok(subevent(0, 1, 8, true));
	mock_mtu = 23;
	mock_hold(0, true);
	cp_write(0, RAS_CP_GET_RANGING_DATA, 1);
	settle();

	from = mock_tx_count;
	cp_write(0, RAS_CP_ACK_RANGING_DATA, 0x0FFF);
	mock_hold(0, false);
	mock_release(0);
	settle();
	zassert_true(tx_has_rsp_code(from, 0, RAS_RSP_SERVER_BUSY));
	zassert_false(tx_has_rsp_code(from, 0, RAS_RSP_NO_RECORDS_FOUND));

	cp_write(0, RAS_CP_ACK_RANGING_DATA, 1);
	settle();
}

/* Index of the last On-demand segment sent since log entry @p from */
static uint8_t last_seg_idx(size_t from)
{
	const struct mock_tx *t = tx_last(from, 0, BT_UUID_RAS_ONDEMAND_RD_VAL);

	return (t->data[0] >> RAS_SEG_IDX_SHIFT) & RAS_SEG_IDX_MASK;
}

/* The counter restarts at the first segment of a newer procedure and continues otherwise */
ZTEST(ras_rrsp, test_rolling_segment_counter_continues)
{
	size_t from;

	/* Counter 1: three segments with ATT_MTU 23, counter 2: one segment */
	zassert_ok(subevent(0, 1, 8, true));
	procedure(0, 2);
	mock_mtu = 23;

	/* The newer procedure is sent first: indexes restart at 0 */
	from = mock_tx_count;
	get_and_ack(0, 2);
	zassert_equal(last_seg_idx(from), 0);

	/* An older procedure continues the counter: indexes 1, 2, 3 */
	from = mock_tx_count;
	get_and_ack(0, 1);
	zassert_equal(tx_count(from, 0, BT_UUID_RAS_ONDEMAND_RD_VAL), 3U);
	zassert_equal(last_seg_idx(from), 3);

	/* A newer procedure restarts the counter */
	procedure(0, 3);
	from = mock_tx_count;
	get_and_ack(0, 3);
	zassert_equal(last_seg_idx(from), 0);
}

/* A procedure that starts during a transfer does not break the ongoing counter */
ZTEST(ras_rrsp, test_rolling_segment_counter_new_procedure_during_transfer)
{
	size_t from;

	zassert_ok(subevent(0, 1, 8, true));
	mock_mtu = 23;
	mock_hold(0, true);
	from = mock_tx_count;
	cp_write(0, RAS_CP_GET_RANGING_DATA, 1);
	settle();

	procedure(0, 2);
	mock_hold(0, false);
	mock_release(0);
	settle();
	zassert_equal(last_seg_idx(from), 2);

	cp_write(0, RAS_CP_ACK_RANGING_DATA, 1);
	settle();

	/* The first segment of the new procedure restarts the counter */
	from = mock_tx_count;
	get_and_ack(0, 2);
	zassert_equal(last_seg_idx(from), 0);
}

#if defined(CONFIG_BT_RAS_FEAT_ABORT)
/* Abort is accepted while the ACK is awaited, the data stays available */
ZTEST(ras_rrsp, test_abort_during_ack_wait)
{
	const struct bt_gatt_attr *cp = ras_attr(BT_UUID_RAS_CP_VAL);
	uint8_t op = RAS_CP_ABORT_OPERATION;
	size_t from;

	procedure(0, 1);
	procedure(0, 2);
	get_only(0, 1);

	from = mock_tx_count;
	zassert_equal(cp->write(&mock_conns[0], cp, &op, sizeof(op), 0, 0), sizeof(op));
	settle();
	expect_rsp_code(from, 0, RAS_RSP_SUCCESS);

	get_and_ack(0, 1);
	get_and_ack(0, 2);
}
#endif

ZTEST_SUITE(ras_rrsp, NULL, setup, before, after, NULL);

/*
 * Copyright (c) 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Ranging Service (RAS v1.0) server, Ranging Responder (RRSP) role, on-demand ranging data.
 *
 * The local CS subevent results of each procedure are written to a ranging data buffer. When the
 * procedure is complete the server indicates Ranging Data Ready. On Get Ranging Data it sends the
 * body as On-demand Ranging Data segments, then Complete Ranging Data Response, and frees the
 * buffer on ACK Ranging Data or after CONFIG_BT_RAS_RRSP_ACK_TIMEOUT_MS.
 *
 * The buffers are shared by all connections. When none is free, a new procedure overwrites the
 * oldest stored procedure of its own connection, or else the oldest procedure of another
 * connection that has more than one stored, and Ranging Data Overwritten is indicated to the
 * owner. A procedure being built or transferred and the most recent procedure of each connection
 * are never overwritten. If no buffer can be taken, the new procedure is dropped.
 *
 * All GATT transmissions of a connection go through one delayable work item. Only one
 * notification or indication is in flight per connection; its completion callback schedules the
 * next one. When the stack has no buffer the work item is rescheduled, it never waits.
 */

#include <errno.h>
#include <string.h>

#include <zephyr/bluetooth/att.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/cs.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/l2cap.h>
#include <zephyr/bluetooth/services/ras.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include "ras_internal.h"

LOG_MODULE_REGISTER(bt_ras_rrsp, CONFIG_BT_RAS_LOG_LEVEL);

/* Delay before a transmission is retried when the stack is out of buffers */
#define RRSP_RETRY_MS 5

/* Largest segment: ATT_MTU - 3, and the ATT_MTU is limited by the L2CAP TX MTU */
#define RRSP_SEG_BUF_LEN CONFIG_BT_L2CAP_TX_MTU

/*
 * No Selected TX Power set by the application. 0x7F is the "not available" value for the
 * Ranging Header Selected TX Power, so it cannot be confused with a real 0 dBm setting.
 */
#define RRSP_TX_POWER_UNSET 0x7F

/*
 * Depth of the Control Point response FIFO. Two slots are enough: a malformed command rejected
 * while a transfer completes needs its Invalid Parameter response queued next to the Complete
 * Ranging Data Response.
 */
#define RRSP_CP_RSP_QUEUE 2

/*
 * RAS Features bitmap, built from the compiled options. Only Abort is implemented; Real-time,
 * Retrieve Lost Segments and Filter stay unset until their code is added.
 */
#define RRSP_FEATURES (IS_ENABLED(CONFIG_BT_RAS_FEAT_ABORT) ? RAS_FEAT_ABORT : 0U)

/*
 * Buffer states:
 *
 *   FREE     -> BUILDING  first subevent of a new procedure
 *   BUILDING -> READY     last subevent, Ranging Data Ready
 *   BUILDING -> FREE      procedure does not fit, a new procedure starts, disconnection
 *   READY    -> SENDING   Get Ranging Data
 *   SENDING  -> SENT      last segment sent, Complete Ranging Data Response
 *   SENDING  -> READY     transfer interrupted, Procedure Not Completed
 *   SENT     -> FREE      ACK Ranging Data, ACK timeout
 *   SENT     -> READY     Abort Operation
 *   READY, SENT -> FREE   overwritten, Ranging Data Overwritten
 *   any      -> FREE      disconnection
 *
 * The Get Ranging Data procedure lasts until ACK Ranging Data. While a buffer is SENDING or
 * SENT, every Op Code except Abort Operation gets Server Busy.
 */
enum rrsp_buf_state {
	RRSP_BUF_FREE,
	/* Subevents of the procedure are being appended */
	RRSP_BUF_BUILDING,
	/* Procedure complete, announced with Ranging Data Ready */
	RRSP_BUF_READY,
	/* Segments are being sent */
	RRSP_BUF_SENDING,
	/* Complete Ranging Data Response sent, waiting for ACK Ranging Data */
	RRSP_BUF_SENT,
};

struct rrsp_buf {
	enum rrsp_buf_state state;
	/* Connection index of the owner */
	uint8_t ci;
	uint8_t subevents;
	/* 12-bit Ranging Counter */
	uint16_t counter;
	/* Age, the oldest buffer is overwritten first */
	uint32_t seq;
	struct ras_body_writer w;
	uint8_t data[CONFIG_BT_RAS_RRSP_BUF_SIZE];
};

struct rrsp_conn {
	struct bt_conn *conn;
	int8_t tx_power;

	/* Buffer being built, -1 if none, and its 16-bit CS Procedure_Counter */
	int8_t build;
	uint16_t build_proc;
	/* Rest of a procedure that could not be stored is ignored */
	bool drop_valid;
	uint16_t drop_proc;

	/* Transfer: buffer being sent, -1 if none */
	int8_t xfer;
	uint16_t xfer_pos;
	uint16_t xfer_nseg;
	uint16_t xfer_mtu;
	/* Rolling Segment Counter, and the age of the last procedure whose segments were sent */
	uint8_t seg_counter;
	uint32_t seg_last_seq;
	/* Buffer waiting for ACK Ranging Data, -1 if none */
	int8_t ack_buf;

	/* Values of Ranging Data Ready and Ranging Data Overwritten */
	uint16_t last_ready;
	uint16_t last_overwritten;
	bool ready_pending;
	bool overwritten_pending;
	/*
	 * Pending Control Point indications, FIFO. A malformed command must be answered with
	 * Invalid Parameter while a Complete Ranging Data Response for the ongoing transfer is
	 * already queued, so more than one response can be outstanding.
	 */
	struct {
		uint8_t data[RAS_CP_COMPLETE_LEN];
		uint8_t len;
	} cp_rsp[RRSP_CP_RSP_QUEUE];
	uint8_t cp_rsp_head;
	uint8_t cp_rsp_count;

	/* A notification or an indication is in flight */
	bool in_flight;
	struct bt_gatt_indicate_params ind;
	struct bt_gatt_notify_params ntf;
	uint8_t ind_data[sizeof(uint16_t)];

	struct k_work_delayable tx_work;
	struct k_work_delayable ack_work;
};

static struct rrsp_buf bufs[CONFIG_BT_RAS_RRSP_NUM_BUFFERS];
static struct rrsp_conn conns[CONFIG_BT_MAX_CONN];
static uint32_t buf_seq;
static uint8_t seg_buf[RRSP_SEG_BUF_LEN];
static K_MUTEX_DEFINE(rrsp_lock);

/* GATT database */

static ssize_t read_features(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
			     uint16_t len, uint16_t offset);
static ssize_t read_ready(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
			  uint16_t len, uint16_t offset);
static ssize_t read_overwritten(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
				uint16_t len, uint16_t offset);
static ssize_t write_cp(struct bt_conn *conn, const struct bt_gatt_attr *attr, const void *buf,
			uint16_t len, uint16_t offset, uint8_t flags);
static ssize_t ccc_write_data(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			      uint16_t value);
static ssize_t ccc_write_ind_only(struct bt_conn *conn, const struct bt_gatt_attr *attr,
				  uint16_t value);

/* Encrypted link with keys from LE Secure Connections pairing */
#define RAS_PERM_READ  (BT_GATT_PERM_READ_ENCRYPT | BT_GATT_PERM_READ_LESC)
#define RAS_PERM_WRITE (BT_GATT_PERM_WRITE_ENCRYPT | BT_GATT_PERM_WRITE_LESC)
#define RAS_PERM_CCC   (RAS_PERM_READ | RAS_PERM_WRITE)

BT_GATT_SERVICE_DEFINE(
	ras_svc, BT_GATT_PRIMARY_SERVICE(BT_UUID_RAS),
	BT_GATT_CHARACTERISTIC(BT_UUID_RAS_FEATURES, BT_GATT_CHRC_READ, RAS_PERM_READ,
			       read_features, NULL, NULL),
	BT_GATT_CHARACTERISTIC(BT_UUID_RAS_ONDEMAND_RD, BT_GATT_CHRC_NOTIFY | BT_GATT_CHRC_INDICATE,
			       RAS_PERM_READ, NULL, NULL, NULL),
	BT_GATT_CCC_WITH_WRITE_CB(NULL, ccc_write_data, RAS_PERM_CCC),
	BT_GATT_CHARACTERISTIC(BT_UUID_RAS_CP,
			       BT_GATT_CHRC_WRITE_WITHOUT_RESP | BT_GATT_CHRC_INDICATE,
			       RAS_PERM_WRITE, NULL, write_cp, NULL),
	BT_GATT_CCC_WITH_WRITE_CB(NULL, ccc_write_ind_only, RAS_PERM_CCC),
	BT_GATT_CHARACTERISTIC(BT_UUID_RAS_RD_READY,
			       BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY | BT_GATT_CHRC_INDICATE,
			       RAS_PERM_READ, read_ready, NULL, NULL),
	BT_GATT_CCC_WITH_WRITE_CB(NULL, ccc_write_data, RAS_PERM_CCC),
	BT_GATT_CHARACTERISTIC(BT_UUID_RAS_RD_OVERWRITTEN,
			       BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY | BT_GATT_CHRC_INDICATE,
			       RAS_PERM_READ, read_overwritten, NULL, NULL),
	BT_GATT_CCC_WITH_WRITE_CB(NULL, ccc_write_data, RAS_PERM_CCC));

/* Attribute indexes of the characteristic values in ras_svc */
#define ATTR_ONDEMAND_VAL    4
#define ATTR_CP_VAL          7
#define ATTR_READY_VAL       10
#define ATTR_OVERWRITTEN_VAL 13

#define ATTR(i) (&ras_svc.attrs[(i)])

/* Helpers, called with rrsp_lock held */

static struct rrsp_conn *conn_get(struct bt_conn *conn)
{
	uint8_t ci = bt_conn_index(conn);

	if (ci >= ARRAY_SIZE(conns) || conns[ci].conn != conn) {
		return NULL;
	}

	return &conns[ci];
}

static void kick(struct rrsp_conn *s)
{
	(void)k_work_reschedule(&s->tx_work, K_NO_WAIT);
}

static void queue_cp_rsp(struct rrsp_conn *s, const uint8_t *data, size_t len)
{
	uint8_t slot;

	if (s->cp_rsp_count >= RRSP_CP_RSP_QUEUE) {
		LOG_WRN("Control Point response 0x%02x dropped, queue full", data[0]);
		return;
	}

	slot = (uint8_t)((s->cp_rsp_head + s->cp_rsp_count) % RRSP_CP_RSP_QUEUE);
	memcpy(s->cp_rsp[slot].data, data, len);
	s->cp_rsp[slot].len = (uint8_t)len;
	s->cp_rsp_count++;
	kick(s);
}

static void queue_rsp_code(struct rrsp_conn *s, enum ras_rsp_code code)
{
	uint8_t o[RAS_CP_RSP_CODE_LEN];

	queue_cp_rsp(s, o, ras_cp_encode_response(code, o));
}

static int find_buf(uint8_t ci, uint16_t counter)
{
	for (int i = 0; i < ARRAY_SIZE(bufs); i++) {
		const struct rrsp_buf *b = &bufs[i];

		if (b->ci == ci && b->counter == counter &&
		    (b->state == RRSP_BUF_READY || b->state == RRSP_BUF_SENDING ||
		     b->state == RRSP_BUF_SENT)) {
			return i;
		}
	}

	return -1;
}

static bool buf_stored(const struct rrsp_buf *b)
{
	return b->state == RRSP_BUF_READY || b->state == RRSP_BUF_SENDING ||
	       b->state == RRSP_BUF_SENT;
}

/* True if no other stored procedure of the same connection is more recent */
static bool buf_newest_of_owner(int idx)
{
	const struct rrsp_buf *b = &bufs[idx];

	for (int i = 0; i < ARRAY_SIZE(bufs); i++) {
		if (i != idx && bufs[i].ci == b->ci && buf_stored(&bufs[i]) &&
		    bufs[i].seq > b->seq) {
			return false;
		}
	}

	return true;
}

static int alloc_buf(uint8_t ci)
{
	int own = -1;
	int other = -1;
	int victim;

	for (int i = 0; i < ARRAY_SIZE(bufs); i++) {
		if (bufs[i].state == RRSP_BUF_FREE) {
			return i;
		}
	}

	/*
	 * When memory runs out, the oldest Ranging Data is deleted, but the most recent Ranging
	 * Data of every connected client is retained. Overwrite the oldest procedure of this
	 * connection first, else the oldest procedure of another connection that is not its most
	 * recent one. A procedure being built or sent is never overwritten.
	 */
	for (int i = 0; i < ARRAY_SIZE(bufs); i++) {
		const struct rrsp_buf *b = &bufs[i];

		if (b->state != RRSP_BUF_READY && b->state != RRSP_BUF_SENT) {
			continue;
		}

		if (b->ci == ci) {
			if (own < 0 || b->seq < bufs[own].seq) {
				own = i;
			}
		} else if (!buf_newest_of_owner(i) && (other < 0 || b->seq < bufs[other].seq)) {
			other = i;
		}
	}

	victim = (own >= 0) ? own : other;
	if (victim >= 0) {
		struct rrsp_buf *b = &bufs[victim];
		struct rrsp_conn *owner = &conns[b->ci];

		if (owner->ack_buf == victim) {
			owner->ack_buf = -1;
			(void)k_work_cancel_delayable(&owner->ack_work);
		}

		/* The owner is told with Ranging Data Overwritten */
		LOG_DBG("ranging counter %u overwritten", b->counter);
		b->state = RRSP_BUF_FREE;
		owner->last_overwritten = b->counter;
		owner->overwritten_pending = true;
		kick(owner);
	}

	return victim;
}

static void conn_reset(struct rrsp_conn *s)
{
	uint8_t ci = (uint8_t)ARRAY_INDEX(conns, s);

	for (int i = 0; i < ARRAY_SIZE(bufs); i++) {
		if (bufs[i].ci == ci) {
			bufs[i].state = RRSP_BUF_FREE;
		}
	}

	s->tx_power = RRSP_TX_POWER_UNSET;
	s->build = -1;
	s->drop_valid = false;
	s->xfer = -1;
	s->seg_counter = 0;
	s->seg_last_seq = 0;
	s->ack_buf = -1;
	s->last_ready = 0;
	s->last_overwritten = 0;
	s->ready_pending = false;
	s->overwritten_pending = false;
	s->cp_rsp_head = 0;
	s->cp_rsp_count = 0;
	s->in_flight = false;
}

/* GATT callbacks */

static ssize_t read_features(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
			     uint16_t len, uint16_t offset)
{
	uint8_t v[sizeof(uint32_t)];

	sys_put_le32(RRSP_FEATURES, v);

	return bt_gatt_attr_read(conn, attr, buf, len, offset, v, sizeof(v));
}

static ssize_t read_counter(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
			    uint16_t len, uint16_t offset, bool ready)
{
	uint8_t v[sizeof(uint16_t)];
	struct rrsp_conn *s;
	uint16_t counter = 0;

	k_mutex_lock(&rrsp_lock, K_FOREVER);
	s = conn_get(conn);
	if (s != NULL) {
		counter = ready ? s->last_ready : s->last_overwritten;
	}
	k_mutex_unlock(&rrsp_lock);

	sys_put_le16(counter, v);

	return bt_gatt_attr_read(conn, attr, buf, len, offset, v, sizeof(v));
}

static ssize_t read_ready(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
			  uint16_t len, uint16_t offset)
{
	return read_counter(conn, attr, buf, len, offset, true);
}

static ssize_t read_overwritten(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
				uint16_t len, uint16_t offset)
{
	return read_counter(conn, attr, buf, len, offset, false);
}

static ssize_t ccc_write_data(struct bt_conn *conn, const struct bt_gatt_attr *attr, uint16_t value)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(attr);

	if ((value & ~(BT_GATT_CCC_NOTIFY | BT_GATT_CCC_INDICATE)) != 0U) {
		return BT_GATT_ERR(RAS_ATT_ERR_WRITE_REQUEST_REJECTED);
	}

	return sizeof(value);
}

static ssize_t ccc_write_ind_only(struct bt_conn *conn, const struct bt_gatt_attr *attr,
				  uint16_t value)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(attr);

	/* The host rejects the notify bit first, this only guards the remaining bits */
	if ((value & ~BT_GATT_CCC_INDICATE) != 0U) {
		return BT_GATT_ERR(RAS_ATT_ERR_WRITE_REQUEST_REJECTED);
	}

	return sizeof(value);
}

static void handle_get(struct rrsp_conn *s, uint8_t ci, uint16_t counter)
{
	uint16_t att_mtu;
	int idx;

	/* A transfer is ongoing, or its ACK Ranging Data is still awaited */
	if (s->xfer >= 0 || s->ack_buf >= 0) {
		queue_rsp_code(s, RAS_RSP_SERVER_BUSY);
		return;
	}

	/* Only 12-bit Ranging Counters are announced, a larger value matches no record */
	if (counter > RAS_RANGING_COUNTER_MASK) {
		queue_rsp_code(s, RAS_RSP_NO_RECORDS_FOUND);
		return;
	}

	/* The procedure is still being received from the controller */
	if (s->build >= 0 && bufs[s->build].counter == counter) {
		queue_rsp_code(s, RAS_RSP_PROCEDURE_NOT_COMPLETED);
		return;
	}

	idx = find_buf(ci, counter);
	if (idx < 0) {
		queue_rsp_code(s, RAS_RSP_NO_RECORDS_FOUND);
		return;
	}

	att_mtu = bt_gatt_get_mtu(s->conn);
	/* The Host does not expose the smallest bearer ATT_MTU (RAP 3.1.2). An EATT bearer MTU is
	 * at least BT_L2CAP_ECRED_MIN_MTU, so this bound is safe but can be smaller.
	 */
	if (IS_ENABLED(CONFIG_BT_EATT) && bt_eatt_count(s->conn) > 0U) {
		att_mtu = MIN(bt_gatt_get_uatt_mtu(s->conn), BT_L2CAP_ECRED_MIN_MTU);
	}

	s->xfer_mtu = MIN(att_mtu, RRSP_SEG_BUF_LEN + 3U);
	s->xfer_nseg = (uint16_t)ras_seg_count(bufs[idx].w.len, s->xfer_mtu);
	if (s->xfer_nseg == 0U) {
		queue_rsp_code(s, RAS_RSP_PROCEDURE_NOT_COMPLETED);
		return;
	}

	bufs[idx].state = RRSP_BUF_SENDING;
	s->xfer = (int8_t)idx;
	s->xfer_pos = 0;
	LOG_DBG("Get %u: %u bytes in %u segments", counter, bufs[idx].w.len, s->xfer_nseg);
	kick(s);
}

static void handle_ack(struct rrsp_conn *s, uint8_t ci, uint16_t counter)
{
	int idx = -1;

	if (counter <= RAS_RANGING_COUNTER_MASK) {
		idx = find_buf(ci, counter);
	}

	if (s->xfer >= 0) {
		/* Any Op Code except Abort gets Server Busy, whatever the counter */
		queue_rsp_code(s, RAS_RSP_SERVER_BUSY);
	} else if (idx < 0) {
		queue_rsp_code(s, RAS_RSP_NO_RECORDS_FOUND);
	} else if (s->ack_buf >= 0 && s->ack_buf != idx) {
		/* Only the ACK of the awaited Ranging Counter is accepted */
		queue_rsp_code(s, RAS_RSP_SERVER_BUSY);
	} else {
		/* The data is deleted once acknowledged */
		bufs[idx].state = RRSP_BUF_FREE;
		if (s->ack_buf == idx) {
			s->ack_buf = -1;
			(void)k_work_cancel_delayable(&s->ack_work);
		}

		queue_rsp_code(s, RAS_RSP_SUCCESS);
	}
}

static void handle_abort(struct rrsp_conn *s)
{
	/*
	 * Stop the Control Point processes and flush the pending segments of the aborted Ranging
	 * Counter only. Other stored procedures stay available for retrieval.
	 */
	if (s->xfer >= 0) {
		bufs[s->xfer].state = RRSP_BUF_FREE;
		s->xfer = -1;
	}

	if (s->ack_buf >= 0) {
		/* Keep the data, it can be retrieved again */
		bufs[s->ack_buf].state = RRSP_BUF_READY;
		s->ack_buf = -1;
		(void)k_work_cancel_delayable(&s->ack_work);
	}

	queue_rsp_code(s, RAS_RSP_SUCCESS);
}

static ssize_t write_cp(struct bt_conn *conn, const struct bt_gatt_attr *attr, const void *buf,
			uint16_t len, uint16_t offset, uint8_t flags)
{
	struct ras_cp_cmd cmd;
	enum ras_rsp_code rc;
	struct rrsp_conn *s;

	ARG_UNUSED(attr);

	if ((flags & BT_GATT_WRITE_FLAG_PREPARE) != 0U) {
		return 0;
	}

	if (offset != 0U) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_OFFSET);
	}

	/* The Control Point indications must be enabled */
	if (!bt_gatt_is_subscribed(conn, ATTR(ATTR_CP_VAL), BT_GATT_CCC_INDICATE)) {
		return BT_GATT_ERR(RAS_ATT_ERR_CCC_IMPROPERLY_CONFIGURED);
	}

	rc = ras_cp_parse(buf, len, &cmd);

	if (rc == RAS_RSP_SUCCESS && cmd.op == RAS_CP_GET_RANGING_DATA &&
	    !bt_gatt_is_subscribed(conn, ATTR(ATTR_ONDEMAND_VAL),
				   BT_GATT_CCC_NOTIFY | BT_GATT_CCC_INDICATE)) {
		return BT_GATT_ERR(RAS_ATT_ERR_CCC_IMPROPERLY_CONFIGURED);
	}

	k_mutex_lock(&rrsp_lock, K_FOREVER);
	s = conn_get(conn);
	if (s == NULL) {
		k_mutex_unlock(&rrsp_lock);
		return BT_GATT_ERR(BT_ATT_ERR_UNLIKELY);
	}

	if (rc != RAS_RSP_SUCCESS) {
		LOG_DBG("Control Point opcode 0x%02x rejected (0x%02x)", cmd.op, rc);
		queue_rsp_code(s, rc);
	} else if (cmd.op == RAS_CP_GET_RANGING_DATA) {
		handle_get(s, bt_conn_index(conn), cmd.ranging_counter);
	} else if (cmd.op == RAS_CP_ABORT_OPERATION) {
		/* Abort is answered only when the feature is advertised */
		if (IS_ENABLED(CONFIG_BT_RAS_FEAT_ABORT)) {
			handle_abort(s);
		} else {
			queue_rsp_code(s, RAS_RSP_OP_CODE_NOT_SUPPORTED);
		}
	} else {
		handle_ack(s, bt_conn_index(conn), cmd.ranging_counter);
	}
	k_mutex_unlock(&rrsp_lock);

	return len;
}

/* Transmission */

static void notify_done(struct bt_conn *conn, void *user_data)
{
	struct rrsp_conn *s = user_data;

	ARG_UNUSED(conn);

	k_mutex_lock(&rrsp_lock, K_FOREVER);
	s->in_flight = false;
	if (s->conn != NULL) {
		kick(s);
	}
	k_mutex_unlock(&rrsp_lock);
}

static void indicate_done(struct bt_conn *conn, struct bt_gatt_indicate_params *params, uint8_t err)
{
	struct rrsp_conn *s = CONTAINER_OF(params, struct rrsp_conn, ind);

	ARG_UNUSED(conn);

	if (err != 0U) {
		LOG_WRN("indication failed (ATT error 0x%02x)", err);
	}

	notify_done(conn, s);
}

static int tx_start(struct rrsp_conn *s, struct bt_conn *conn, const struct bt_gatt_attr *attr,
		    const uint8_t *data, uint16_t len, bool notify)
{
	int err;

	s->in_flight = true;

	if (notify) {
		memset(&s->ntf, 0, sizeof(s->ntf));
		s->ntf.attr = attr;
		s->ntf.data = data;
		s->ntf.len = len;
		s->ntf.func = notify_done;
		s->ntf.user_data = s;
		err = bt_gatt_notify_cb(conn, &s->ntf);
	} else {
		memset(&s->ind, 0, sizeof(s->ind));
		s->ind.attr = attr;
		s->ind.data = data;
		s->ind.len = len;
		s->ind.func = indicate_done;
		err = bt_gatt_indicate(conn, &s->ind);
	}

	if (err != 0) {
		s->in_flight = false;
	}

	return err;
}

/* Returns true if the stack is out of buffers and the item must be retried later */
static bool tx_retry(struct rrsp_conn *s, int err, const char *what)
{
	if (err == -ENOMEM || err == -EAGAIN) {
		(void)k_work_reschedule(&s->tx_work, K_MSEC(RRSP_RETRY_MS));
		return true;
	}

	if (err != 0) {
		LOG_WRN("%s not sent (%d)", what, err);
	}

	return false;
}

static void xfer_finish(struct rrsp_conn *s)
{
	uint8_t o[RAS_CP_COMPLETE_LEN];
	struct rrsp_buf *b = &bufs[s->xfer];

	b->state = RRSP_BUF_SENT;
	s->ack_buf = s->xfer;
	s->xfer = -1;
	(void)k_work_reschedule(&s->ack_work, K_MSEC(CONFIG_BT_RAS_RRSP_ACK_TIMEOUT_MS));
	queue_cp_rsp(s, o, ras_cp_encode_complete(b->counter, o));
}

static void xfer_abort(struct rrsp_conn *s)
{
	bufs[s->xfer].state = RRSP_BUF_READY;
	s->xfer = -1;
	queue_rsp_code(s, RAS_RSP_PROCEDURE_NOT_COMPLETED);
}

/* Starts at most one transmission. Returns true when the work item is done for now. */
static bool tx_next(struct rrsp_conn *s, struct bt_conn *conn)
{
	int err;

	if (s->cp_rsp_count != 0U) {
		uint8_t head = s->cp_rsp_head;

		if (!bt_gatt_is_subscribed(conn, ATTR(ATTR_CP_VAL), BT_GATT_CCC_INDICATE)) {
			s->cp_rsp_head = 0;
			s->cp_rsp_count = 0;
			return false;
		}

		err = tx_start(s, conn, ATTR(ATTR_CP_VAL), s->cp_rsp[head].data,
			       s->cp_rsp[head].len, false);
		if (tx_retry(s, err, "Control Point indication")) {
			return true;
		}

		s->cp_rsp_head = (uint8_t)((head + 1U) % RRSP_CP_RSP_QUEUE);
		s->cp_rsp_count--;
		return err == 0;
	}

	if (s->ready_pending || s->overwritten_pending) {
		bool ready = s->ready_pending;
		uint16_t idx = ready ? ATTR_READY_VAL : ATTR_OVERWRITTEN_VAL;
		bool indicate = bt_gatt_is_subscribed(conn, ATTR(idx), BT_GATT_CCC_INDICATE);
		/* Indications take precedence when both are enabled */
		bool notify =
			!indicate && bt_gatt_is_subscribed(conn, ATTR(idx), BT_GATT_CCC_NOTIFY);

		if (!notify && !indicate) {
			err = 0;
		} else {
			sys_put_le16(ready ? s->last_ready : s->last_overwritten, s->ind_data);
			err = tx_start(s, conn, ATTR(idx), s->ind_data, sizeof(s->ind_data),
				       notify);
			if (tx_retry(s, err, ready ? "Data Ready" : "Data Overwritten")) {
				return true;
			}
		}

		if (ready) {
			s->ready_pending = false;
		} else {
			s->overwritten_pending = false;
		}

		return s->in_flight;
	}

	if (s->xfer >= 0) {
		struct rrsp_buf *b = &bufs[s->xfer];
		bool notify =
			bt_gatt_is_subscribed(conn, ATTR(ATTR_ONDEMAND_VAL), BT_GATT_CCC_NOTIFY);
		bool indicate =
			bt_gatt_is_subscribed(conn, ATTR(ATTR_ONDEMAND_VAL), BT_GATT_CCC_INDICATE);
		size_t n;

		if (s->xfer_pos >= s->xfer_nseg) {
			xfer_finish(s);
			return false;
		}

		if (!notify && !indicate) {
			xfer_abort(s);
			return false;
		}

		/* Restart the counter at the first segment of a newer procedure only */
		if (s->xfer_pos == 0U && b->seq > s->seg_last_seq) {
			s->seg_counter = 0;
			s->seg_last_seq = b->seq;
		}

		n = ras_seg_build(b->data, b->w.len, s->xfer_mtu, s->xfer_pos, s->seg_counter,
				  seg_buf, sizeof(seg_buf));
		if (n == 0U) {
			xfer_abort(s);
			return false;
		}

		err = tx_start(s, conn, ATTR(ATTR_ONDEMAND_VAL), seg_buf, (uint16_t)n, notify);
		if (tx_retry(s, err, "segment")) {
			return true;
		}

		if (err != 0) {
			xfer_abort(s);
			return false;
		}

		s->xfer_pos++;
		s->seg_counter = (uint8_t)((s->seg_counter + 1U) & RAS_SEG_IDX_MASK);
		return true;
	}

	return true;
}

static void tx_work_handler(struct k_work *work)
{
	struct k_work_delayable *dw = k_work_delayable_from_work(work);
	struct rrsp_conn *s = CONTAINER_OF(dw, struct rrsp_conn, tx_work);

	k_mutex_lock(&rrsp_lock, K_FOREVER);
	if (s->conn != NULL) {
		struct bt_conn *conn = bt_conn_ref(s->conn);

		if (conn != NULL) {
			while (!s->in_flight && !tx_next(s, conn)) {
			}

			bt_conn_unref(conn);
		}
	}
	k_mutex_unlock(&rrsp_lock);
}

static void ack_work_handler(struct k_work *work)
{
	struct k_work_delayable *dw = k_work_delayable_from_work(work);
	struct rrsp_conn *s = CONTAINER_OF(dw, struct rrsp_conn, ack_work);

	k_mutex_lock(&rrsp_lock, K_FOREVER);
	if (s->ack_buf >= 0 && bufs[s->ack_buf].state == RRSP_BUF_SENT) {
		LOG_WRN("no ACK for ranging counter %u, data deleted", bufs[s->ack_buf].counter);
		bufs[s->ack_buf].state = RRSP_BUF_FREE;
	}
	s->ack_buf = -1;
	k_mutex_unlock(&rrsp_lock);
}

/* Connection events */

static void rrsp_connected(struct bt_conn *conn, uint8_t err)
{
	uint8_t ci = bt_conn_index(conn);

	if (err != 0U || ci >= ARRAY_SIZE(conns)) {
		return;
	}

	k_mutex_lock(&rrsp_lock, K_FOREVER);
	if (conns[ci].conn == NULL) {
		conn_reset(&conns[ci]);
		conns[ci].conn = bt_conn_ref(conn);
	}
	k_mutex_unlock(&rrsp_lock);
}

static void rrsp_disconnected(struct bt_conn *conn, uint8_t reason)
{
	struct rrsp_conn *s;

	ARG_UNUSED(reason);

	k_mutex_lock(&rrsp_lock, K_FOREVER);
	s = conn_get(conn);
	if (s != NULL) {
		(void)k_work_cancel_delayable(&s->tx_work);
		(void)k_work_cancel_delayable(&s->ack_work);
		/*
		 * Pending segments are flushed and the procedure fails. The stored ranging data
		 * of the connection is discarded as well.
		 */
		conn_reset(s);
		bt_conn_unref(s->conn);
		s->conn = NULL;
	}
	k_mutex_unlock(&rrsp_lock);
}

/* CS results */

static int append_subevent(struct rrsp_buf *b, const struct bt_conn_le_cs_subevent_result *r)
{
	struct ras_subevent_header sh = {
		.start_acl_conn_event = r->header.start_acl_conn_event,
		.freq_compensation = r->header.frequency_compensation,
		.ranging_done_status = (uint8_t)r->header.procedure_done_status & 0x0FU,
		.subevent_done_status = (uint8_t)r->header.subevent_done_status & 0x0FU,
		.ranging_abort_reason =
			ras_abort_reason_sanitize((uint8_t)r->header.procedure_abort_reason),
		.subevent_abort_reason =
			ras_abort_reason_sanitize((uint8_t)r->header.subevent_abort_reason),
		.reference_power_level = r->header.reference_power_level,
		.num_steps_reported = r->header.num_steps_reported,
	};
	const uint8_t *p;
	size_t left;

	if (b->subevents >= RAS_MAX_SUBEVENTS) {
		return -ENOMEM;
	}

	if (ras_bw_subevent_header(&b->w, &sh) != 0) {
		return -ENOMEM;
	}

	b->subevents++;

	if (sh.num_steps_reported == 0U) {
		return 0;
	}

	if (r->step_data_buf == NULL) {
		return -EINVAL;
	}

	/*
	 * HCI step format: mode, channel, data length, data. RAS keeps the mode and the data,
	 * the channel and the length follow from the CS configuration. The buffer is read in
	 * place so the application can still parse it.
	 */
	p = r->step_data_buf->data;
	left = r->step_data_buf->len;

	for (unsigned int i = 0; i < sh.num_steps_reported; i++) {
		uint8_t mode;
		uint8_t dl;

		if (left < 3U || left < 3U + p[2]) {
			return -EINVAL;
		}

		mode = p[0] & RAS_STEP_MODE_MASK;
		dl = p[2];
		if (dl == 0U) {
			mode |= RAS_STEP_ABORTED_BIT;
		}

		if (ras_bw_step(&b->w, mode, &p[3], dl) != 0) {
			return -ENOMEM;
		}

		p += 3U + dl;
		left -= 3U + dl;
	}

	return 0;
}

static int start_procedure(struct rrsp_conn *s, uint8_t ci,
			   const struct bt_conn_le_cs_subevent_result *r)
{
	struct ras_ranging_header rh = {
		.ranging_counter = r->header.procedure_counter & RAS_RANGING_COUNTER_MASK,
		.config_id = r->header.config_id & 0x03U,
		.selected_tx_power = s->tx_power,
		/* Erratum 26610: formerly the Antenna Paths Mask, sent as 0 */
		.previously_used = 0,
	};
	struct rrsp_buf *b;
	int idx;

	if (s->build >= 0) {
		LOG_WRN("procedure %u incomplete, discarded", s->build_proc);
		bufs[s->build].state = RRSP_BUF_FREE;
		s->build = -1;
	}

	idx = alloc_buf(ci);
	if (idx < 0) {
		return -ENOMEM;
	}

	b = &bufs[idx];
	b->state = RRSP_BUF_BUILDING;
	b->ci = ci;
	b->subevents = 0;
	b->counter = rh.ranging_counter;
	b->seq = ++buf_seq;
	ras_bw_init(&b->w, b->data, sizeof(b->data));
	(void)ras_bw_ranging_header(&b->w, &rh);

	s->build = (int8_t)idx;
	s->build_proc = r->header.procedure_counter;

	return 0;
}

/* True if Procedure_Counter a is newer than b, modulo 2^16 */
static bool proc_is_newer(uint16_t a, uint16_t b)
{
	uint16_t diff = (uint16_t)(a - b);

	return (diff != 0U) && (diff < 0x8000U);
}

static void rrsp_cs_subevent(struct bt_conn *conn, struct bt_conn_le_cs_subevent_result *result)
{
	struct rrsp_conn *s;
	uint16_t proc;
	uint8_t ci;
	int err;

	if (result == NULL) {
		return;
	}

	ci = bt_conn_index(conn);
	proc = result->header.procedure_counter;

	k_mutex_lock(&rrsp_lock, K_FOREVER);
	s = conn_get(conn);
	if (s == NULL) {
		goto unlock;
	}

	if (s->drop_valid && s->drop_proc == proc) {
		goto unlock;
	}

	/* A subevent of an older procedure must not replace the procedure being built */
	if (s->build >= 0 && proc_is_newer(s->build_proc, proc)) {
		LOG_WRN("subevent of procedure %u dropped, procedure %u is ongoing", proc,
			s->build_proc);
		goto unlock;
	}

	s->drop_valid = false;

	if (s->build < 0 || s->build_proc != proc) {
		err = start_procedure(s, ci, result);
		if (err != 0) {
			LOG_WRN("procedure %u dropped, no free buffer", proc);
			goto drop;
		}
	}

	err = append_subevent(&bufs[s->build], result);
	if (err != 0) {
		LOG_WRN("procedure %u dropped (%d)", proc, err);
		bufs[s->build].state = RRSP_BUF_FREE;
		s->build = -1;
		goto drop;
	}

	if (result->header.procedure_done_status != BT_CONN_LE_CS_PROCEDURE_INCOMPLETE) {
		struct rrsp_buf *b = &bufs[s->build];

		b->state = RRSP_BUF_READY;
		s->build = -1;
		s->last_ready = b->counter;
		s->ready_pending = true;
		LOG_DBG("ranging counter %u ready, %u bytes", b->counter, b->w.len);
		kick(s);
	}

	goto unlock;

drop:
	s->drop_valid = true;
	s->drop_proc = proc;
unlock:
	k_mutex_unlock(&rrsp_lock);
}

static void rrsp_cs_proc_enable(struct bt_conn *conn, uint8_t status,
				struct bt_conn_le_cs_procedure_enable_complete *params)
{
	struct rrsp_conn *s;

	if (status != 0U || params == NULL) {
		return;
	}

	/* The Selected TX Power of the procedure goes to the Ranging Header */
	k_mutex_lock(&rrsp_lock, K_FOREVER);
	s = conn_get(conn);
	if (s != NULL) {
		s->tx_power = params->selected_tx_power;
	}
	k_mutex_unlock(&rrsp_lock);
}

BT_CONN_CB_DEFINE(bt_ras_rrsp_conn_cb) = {
	.connected = rrsp_connected,
	.disconnected = rrsp_disconnected,
	.le_cs_procedure_enable_complete = rrsp_cs_proc_enable,
	.le_cs_subevent_data_available = rrsp_cs_subevent,
};

static int bt_ras_rrsp_init(void)
{
	for (int i = 0; i < ARRAY_SIZE(conns); i++) {
		k_work_init_delayable(&conns[i].tx_work, tx_work_handler);
		k_work_init_delayable(&conns[i].ack_work, ack_work_handler);
		conn_reset(&conns[i]);
	}

	return 0;
}

SYS_INIT(bt_ras_rrsp_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);

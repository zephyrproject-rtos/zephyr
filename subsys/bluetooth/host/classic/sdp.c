/** @file
 *  @brief Service Discovery Protocol handling.
 */

/*
 * Copyright (c) 2016 Intel Corporation
 * Copyright 2024-2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <sys/types.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/spinlock.h>

#include <zephyr/bluetooth/buf.h>
#include <zephyr/bluetooth/classic/sdp.h>

#include <common/bt_str.h>
#include <common/assert.h>

#include <host/hci_core.h>
#include <host/conn_internal.h>
#include "l2cap_br_internal.h"
#include "sdp_internal.h"

#define LOG_LEVEL CONFIG_BT_SDP_LOG_LEVEL
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(bt_sdp);

#define SDP_PSM 0x0001

#define SDP_CHAN(_ch) CONTAINER_OF(_ch, struct bt_sdp, chan.chan)

#define SDP_DATA_MTU 200

#define SDP_MTU (SDP_DATA_MTU + sizeof(struct bt_sdp_hdr))

#define MAX_NUM_ATT_ID_FILTER 10

#define MAX_NUM_SSP_UUID 12

#define SDP_SERVICE_HANDLE_BASE 0x10000

#define SDP_DATA_ELEM_NEST_LEVEL_MAX 5

/* Size of Cont state length */
#define SDP_CONT_STATE_LEN_SIZE 1

/* 1 byte for the no. of services searched till this response */
/* 2 bytes for the total no. of matching records */
#define SDP_SS_CONT_STATE_SIZE 3

/* 1 byte for the no. of attributes searched till this response */
/* 4 bytes for the index of current attribute searched till this response */
#define SDP_SA_CONT_STATE_SIZE 5

/* 1 byte for the no. of services searched till this response */
/* 1 byte for the no. of attributes searched till this response */
/* 4 bytes for the index of current attribute searched till this response */
#define SDP_SSA_CONT_STATE_SIZE 6

#define SDP_INVALID 0xff

/* SDP record handle size */
#define SDP_RECORD_HANDLE_SIZE 4

struct bt_sdp {
	struct bt_l2cap_br_chan chan;
	struct net_buf *rsp_buf;
	struct net_buf *recv_pending;
	struct net_buf_simple_state recv_state;
};

static sys_slist_t sdp_db = SYS_SLIST_STATIC_INIT(&sdp_db);

static struct bt_sdp bt_sdp_pool[CONFIG_BT_MAX_CONN];

static void sdp_destroy(struct net_buf *buf);

/* Pool for outgoing SDP packets */
NET_BUF_POOL_FIXED_DEFINE(sdp_pool, CONFIG_BT_MAX_CONN, BT_L2CAP_BUF_SIZE(SDP_MTU),
			  CONFIG_BT_CONN_TX_USER_DATA_SIZE, sdp_destroy);

#define SDP_CLIENT_CHAN(_ch) CONTAINER_OF(_ch, struct bt_sdp_client, chan.chan)

#define SDP_CLIENT_MTU 64

/*
 * Largest encoded AttributeIDList a request PDU can carry. The PDU parameters have to fit in
 * SDP_DATA_MTU together with a ServiceSearchPattern holding a 128-bit UUID (2-byte sequence
 * header, 1-byte UUID header, 16-byte UUID), the 2-byte MaximumAttributeByteCount and a
 * ContinuationState of the maximum length (1-byte length, BT_SDP_MAX_PDU_CSTATE_LEN bytes of
 * state). A ServiceAttribute request carries a 4-byte ServiceRecordHandle instead of the search
 * pattern, so the bound holds for it as well. The resulting size is documented at
 * bt_sdp_attribute_id_list::count.
 */
#define SDP_CLIENT_ATTR_ID_LIST_MAX_LEN                                                            \
	(SDP_DATA_MTU - (2 + 1 + BT_UUID_SIZE_128) - 2 - (1 + BT_SDP_MAX_PDU_CSTATE_LEN))

#define SDP_SA_MAX_ATTR_BYTE_COUNT 0xffff
#define SDP_SA_MIN_ATTR_BYTE_COUNT 0x0007

#define SDP_SA_ATTR_BYTE_IN_RANGE(count) \
	((count) >= SDP_SA_MIN_ATTR_BYTE_COUNT && (count) <= SDP_SA_MAX_ATTR_BYTE_COUNT)

#define SDP_SSA_MAX_ATTR_BYTE_COUNT 0xffff
#define SDP_SSA_MIN_ATTR_BYTE_COUNT 0x0007

#define SDP_SSA_ATTR_BYTE_IN_RANGE(count) \
	((count) >= SDP_SSA_MIN_ATTR_BYTE_COUNT && (count) <= SDP_SSA_MAX_ATTR_BYTE_COUNT)

enum sdp_client_state {
	SDP_CLIENT_DISCONNECTED,
	SDP_CLIENT_CONNECTING,
	SDP_CLIENT_CONNECTED,
	SDP_CLIENT_DISCONNECTING,
};

/* SDP client flags */
enum {
	SDP_CLIENT_FLAG_WAIT_FOR_TX_BUF = 0, /* Wait for TX buffer availability */
};

struct bt_sdp_client {
	/* L2CAP channel for SDP client */
	struct bt_l2cap_br_chan              chan;
	/* list of waiting to be resolved UUID params */
	struct k_queue                       reqs_pending;
	/* UUID params holder being now resolved */
	const struct bt_sdp_discover_params *param;
	/* required SDP transaction ID */
	uint16_t                             tid;
	/* PDU continuation state object */
	struct bt_sdp_pdu_cstate             cstate;
	/* buffer for collecting record data */
	struct net_buf                      *rec_buf;
	/* The total length of response */
	uint32_t                             total_len;
	/* Received data length */
	uint32_t                             recv_len;
	/* client state */
	enum sdp_client_state                state;
	/* flags */
	atomic_t                             flags[1];
};

static struct bt_sdp_client bt_sdp_client_pool[CONFIG_BT_MAX_CONN];

enum {
	BT_SDP_ITER_STOP,
	BT_SDP_ITER_CONTINUE,
};

struct search_state {
	uint16_t att_list_size;
	uint8_t  current_svc;
	uint8_t  last_att;
	uint32_t last_att_index;
	bool     pkt_full;
};

struct select_attrs_data {
	struct bt_sdp_record        *rec;
	struct net_buf              *rsp_buf;
	struct bt_sdp               *sdp;
	struct bt_sdp_data_elem_seq *seq;
	struct search_state         *state;
	uint32_t                       *filter;
	uint16_t                        max_att_len;
	uint16_t                        att_list_len;
	uint8_t                         cont_state_size;
	size_t                          num_filters;
	bool                         new_service;
};

/* @typedef bt_sdp_attr_func_t
 *  @brief SDP attribute iterator callback.
 *
 *  @param attr Attribute found.
 *  @param att_idx Index of the found attribute in the attribute database.
 *  @param user_data Data given.
 *
 *  @return BT_SDP_ITER_CONTINUE if should continue to the next attribute
 *  or BT_SDP_ITER_STOP to stop.
 */
typedef uint8_t (*bt_sdp_attr_func_t)(struct bt_sdp_attribute *attr,
				   uint8_t att_idx, void *user_data);

/* @typedef bt_sdp_svc_func_t
 * @brief SDP service record iterator callback.
 *
 * @param rec Service record found.
 * @param user_data Data given.
 *
 * @return BT_SDP_ITER_CONTINUE if should continue to the next service record
 *  or BT_SDP_ITER_STOP to stop.
 */
typedef uint8_t (*bt_sdp_svc_func_t)(struct bt_sdp_record *rec,
				  void *user_data);

static int sdp_client_new_session(struct bt_conn *conn, struct bt_sdp_client *session);

/* @brief Callback for SDP connection
 *
 *  Gets called when an SDP connection is established
 *
 *  @param chan L2CAP channel
 *
 *  @return None
 */
static void bt_sdp_connected(struct bt_l2cap_chan *chan)
{
	struct bt_l2cap_br_chan *ch = CONTAINER_OF(chan,
						   struct bt_l2cap_br_chan,
						   chan);

	struct bt_sdp *sdp __unused = CONTAINER_OF(ch, struct bt_sdp, chan);

	LOG_DBG("chan %p cid 0x%04x", ch, ch->tx.cid);
}

/** @brief Callback for SDP disconnection
 *
 *  Gets called when an SDP connection is terminated
 *
 *  @param chan L2CAP channel
 *
 *  @return None
 */
static void bt_sdp_disconnected(struct bt_l2cap_chan *chan)
{
	struct bt_l2cap_br_chan *ch = CONTAINER_OF(chan, struct bt_l2cap_br_chan, chan);
	struct bt_sdp *sdp = CONTAINER_OF(ch, struct bt_sdp, chan);

	LOG_DBG("chan %p cid 0x%04x", ch, ch->tx.cid);

	net_buf_drop(&sdp->rsp_buf);
	net_buf_drop(&sdp->recv_pending);
}

/* @brief Allocates a net buffer for SDP service
 *
 *  Allocates a net buffer without waiting for SDP service and returns the buffer
 *
 *  @param None
 *
 *  @return Pointer to the net_buf buffer
 */
static struct net_buf *sdp_svc_create_pdu(void)
{
	return bt_l2cap_create_pdu_timeout(&sdp_pool, sizeof(struct bt_sdp_hdr), K_NO_WAIT);
}

/* @brief Allocates a net buffer for SDP Client
 *
 *  Allocates a net buffer without waiting for SDP Client and returns the buffer
 *
 *  @param None
 *
 *  @return Pointer to the net_buf buffer
 */
static struct net_buf *sdp_client_create_pdu(void)
{
	return bt_l2cap_create_pdu_timeout(&sdp_pool, sizeof(struct bt_sdp_hdr), K_NO_WAIT);
}

/* @brief Sends out an SDP PDU
 *
 *  Sends out an SDP PDU after adding the relevant header
 *
 *  @param chan L2CAP channel
 *  @param buf Buffer to be sent out
 *  @param op Opcode to be used in the packet header
 *  @param tid Transaction ID to be used in the packet header
 *
 *  @return None
 */
static int bt_sdp_send(struct bt_l2cap_chan *chan, struct net_buf *buf,
		       uint8_t op, uint16_t tid)
{
	struct bt_sdp_hdr *hdr;
	uint16_t param_len = buf->len;
	int err;

	hdr = net_buf_push(buf, sizeof(struct bt_sdp_hdr));
	hdr->op_code = op;
	hdr->tid = sys_cpu_to_be16(tid);
	hdr->param_len = sys_cpu_to_be16(param_len);

	err = bt_l2cap_chan_send(chan, buf);
	if (err < 0) {
		net_buf_unref(buf);
	}

	return err;
}

/* @brief Sends an error response PDU
 *
 *  Creates and sends an error response PDU
 *
 *  @param sdp SDP service instance
 *  @param err Error code to be sent in the packet
 *  @param tid Transaction ID to be used in the packet header
 *
 *  @return None
 */
static void send_err_rsp(struct bt_sdp *sdp, uint16_t err, uint16_t tid)
{
	struct net_buf *buf;

	LOG_DBG("tid %u, error %u", tid, err);

	buf = net_buf_take(&sdp->rsp_buf);
	if (buf == NULL) {
		LOG_ERR("No valid response buffer");
		return;
	}

	net_buf_add_be16(buf, err);

	bt_sdp_send(&sdp->chan.chan, buf, BT_SDP_ERROR_RSP, tid);
}

/* @brief Parses data elements
 *
 * Parses the first data element from a buffer and splits it into type, size,
 * data. Used for parsing incoming requests. Net buf is advanced to the data
 * part of the element.
 *
 * @param buf Buffer to be advanced
 * @param data_elem Pointer to the parsed data element structure
 *
 * @return 0 for success, or relevant error code
 */
static uint16_t parse_data_elem(struct net_buf_simple *buf,
				struct bt_sdp_data_elem *data_elem)
{
	uint8_t size_field_len = 0U; /* Space used to accommodate the size */

	if (buf->len < 1) {
		LOG_WRN("Malformed packet");
		return BT_SDP_INVALID_SYNTAX;
	}

	data_elem->type = net_buf_simple_pull_u8(buf);

	switch (data_elem->type & BT_SDP_TYPE_DESC_MASK) {
	case BT_SDP_UINT8:
	case BT_SDP_INT8:
	case BT_SDP_UUID_UNSPEC:
	case BT_SDP_BOOL:
		data_elem->data_size = BIT(data_elem->type &
					   BT_SDP_SIZE_DESC_MASK);
		break;
	case BT_SDP_TEXT_STR_UNSPEC:
	case BT_SDP_SEQ_UNSPEC:
	case BT_SDP_ALT_UNSPEC:
	case BT_SDP_URL_STR_UNSPEC:
		size_field_len = BIT((data_elem->type & BT_SDP_SIZE_DESC_MASK) -
				     BT_SDP_SIZE_INDEX_OFFSET);
		if (buf->len < size_field_len) {
			LOG_WRN("Malformed packet");
			return BT_SDP_INVALID_SYNTAX;
		}
		switch (size_field_len) {
		case 1:
			data_elem->data_size = net_buf_simple_pull_u8(buf);
			break;
		case 2:
			data_elem->data_size = net_buf_simple_pull_be16(buf);
			break;
		case 4:
			data_elem->data_size = net_buf_simple_pull_be32(buf);
			break;
		default:
			LOG_WRN("Invalid size in remote request");
			return BT_SDP_INVALID_SYNTAX;
		}
		break;
	default:
		LOG_WRN("Invalid type in remote request");
		return BT_SDP_INVALID_SYNTAX;
	}

	if (buf->len < data_elem->data_size) {
		LOG_WRN("Malformed packet");
		return BT_SDP_INVALID_SYNTAX;
	}

	data_elem->total_size = data_elem->data_size + size_field_len + 1;
	data_elem->data = buf->data;

	return 0;
}

/* @brief Searches for an UUID within an attribute
 *
 * Searches for an UUID within an attribute. If the attribute has data element
 * sequences, it recursively searches within them as well. On finding a match
 * with the UUID, it sets the found flag.
 *
 * @param elem Attribute to be used as the search space (haystack)
 * @param uuid UUID to be looked for (needle)
 * @param found Flag set to true if the UUID is found (to be returned)
 * @param nest_level Used to limit the extent of recursion into nested data
 *  elements, to avoid potential stack overflows
 *
 * @return Size of the last data element that has been searched
 *  (used in recursion)
 */
static uint32_t search_uuid(struct bt_sdp_data_elem *elem, struct bt_uuid *uuid,
			 bool *found, uint8_t nest_level)
{
	const uint8_t *cur_elem;
	uint32_t seq_size, size;
	union {
		struct bt_uuid uuid;
		struct bt_uuid_16 u16;
		struct bt_uuid_32 u32;
		struct bt_uuid_128 u128;
	} u;

	if (*found) {
		return 0;
	}

	/* Limit recursion depth to avoid stack overflows */
	if (nest_level == SDP_DATA_ELEM_NEST_LEVEL_MAX) {
		return 0;
	}

	seq_size = elem->data_size;
	cur_elem = elem->data;

	if ((elem->type & BT_SDP_TYPE_DESC_MASK) == BT_SDP_UUID_UNSPEC) {
		if (seq_size == 2U) {
			u.uuid.type = BT_UUID_TYPE_16;
			u.u16.val = *((uint16_t *)cur_elem);
			if (!bt_uuid_cmp(&u.uuid, uuid)) {
				*found = true;
			}
		} else if (seq_size == 4U) {
			u.uuid.type = BT_UUID_TYPE_32;
			u.u32.val = *((uint32_t *)cur_elem);
			if (!bt_uuid_cmp(&u.uuid, uuid)) {
				*found = true;
			}
		} else if (seq_size == 16U) {
			u.uuid.type = BT_UUID_TYPE_128;
			memcpy(u.u128.val, cur_elem, seq_size);
			if (!bt_uuid_cmp(&u.uuid, uuid)) {
				*found = true;
			}
		} else {
			LOG_WRN("Invalid UUID size in local database");
			BT_ASSERT(0);
		}
	}

	if ((elem->type & BT_SDP_TYPE_DESC_MASK) == BT_SDP_SEQ_UNSPEC ||
	    (elem->type & BT_SDP_TYPE_DESC_MASK) == BT_SDP_ALT_UNSPEC) {
		do {
			/* Recursively parse data elements */
			size = search_uuid((struct bt_sdp_data_elem *)cur_elem,
					   uuid, found, nest_level + 1);
			if (*found) {
				return 0;
			}
			cur_elem += sizeof(struct bt_sdp_data_elem);
			seq_size -= size;
		} while (seq_size);
	}

	return elem->total_size;
}

/* @brief SDP service record iterator.
 *
 * Iterate over service records from a starting point.
 *
 * @param func Callback function.
 * @param user_data Data to pass to the callback.
 *
 * @return Pointer to the record where the iterator stopped, or NULL if all
 *  records are covered
 */
static struct bt_sdp_record *bt_sdp_foreach_svc(bt_sdp_svc_func_t func, void *user_data)
{
	struct bt_sdp_record *rec, *next;

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&sdp_db, rec, next, node) {
		if (func(rec, user_data) == BT_SDP_ITER_STOP) {
			break;
		}
	}
	return rec;
}

/* @brief Parse service search pattern
 *
 * Parse service search pattern
 *
 * @param buf Request net buf
 * @param ssp Service search pattern buffer
 *
 * @return 0 for success, or relevant error code
 */
static uint16_t parse_service_search_pattern(struct net_buf *buf, struct net_buf_simple *ssp)
{
	struct net_buf_simple_state state;
	struct bt_sdp_data_elem data_elem;
	uint16_t res;
	uint8_t uuid_count = 0U;

	res = parse_data_elem(&buf->b, &data_elem);
	if (res != 0) {
		return res;
	}

	if (((data_elem.type & BT_SDP_TYPE_DESC_MASK) != BT_SDP_SEQ_UNSPEC) &&
	    ((data_elem.type & BT_SDP_TYPE_DESC_MASK) != BT_SDP_ALT_UNSPEC)) {
		LOG_WRN("Invalid type %x in service search pattern", data_elem.type);
		return BT_SDP_INVALID_SYNTAX;
	}

	if (buf->len < data_elem.data_size) {
		LOG_WRN("Malformed packet");
		return BT_SDP_INVALID_SYNTAX;
	}

	net_buf_simple_init_with_data(ssp, net_buf_pull_mem(buf, data_elem.data_size),
				      data_elem.data_size);

	net_buf_simple_save(ssp, &state);
	/* Check the service search pattern is valid or not */
	while (ssp->len > 0) {
		res = parse_data_elem(ssp, &data_elem);
		if (res != 0) {
			return res;
		}

		if ((data_elem.type & BT_SDP_TYPE_DESC_MASK) != BT_SDP_UUID_UNSPEC) {
			LOG_WRN("Invalid type %u in service search pattern", data_elem.type);
			return BT_SDP_INVALID_SYNTAX;
		}

		if (ssp->len < data_elem.data_size) {
			LOG_WRN("Malformed packet");
			return BT_SDP_INVALID_SYNTAX;
		}

		if (!((data_elem.data_size == BT_UUID_SIZE_16) ||
		      (data_elem.data_size == BT_UUID_SIZE_32) ||
		      (data_elem.data_size == BT_UUID_SIZE_128))) {
			LOG_WRN("INvalid UUID size");
			return BT_SDP_INVALID_SYNTAX;
		}

		net_buf_simple_pull(ssp, data_elem.data_size);
		uuid_count++;

		if (uuid_count > MAX_NUM_SSP_UUID) {
			LOG_WRN("Too many UUIDs in ssp %u> %u", uuid_count, MAX_NUM_SSP_UUID);
			return BT_SDP_INVALID_SYNTAX;
		}
	}
	net_buf_simple_restore(ssp, &state);

	return 0;
}

/* @brief Match service search pattern in the specific SDP record
 *
 * Match service search pattern in the specific SDP record
 *
 * @param buf Service search pattern
 * @param record SDP record to match against
 *
 * @return true if matched, false for no match
 */
static bool service_search_pattern_matched(struct net_buf_simple *buf, struct bt_sdp_record *record)
{
	struct net_buf_simple_state state;
	struct bt_sdp_data_elem data_elem;
	uint16_t res;
	union {
		struct bt_uuid uuid;
		struct bt_uuid_16 u16;
		struct bt_uuid_32 u32;
		struct bt_uuid_128 u128;
	} u;
	bool found = false;

	net_buf_simple_save(buf, &state);

	while (buf->len > 0) {
		res = parse_data_elem(buf, &data_elem);
		if (res != 0) {
			break;
		}

		if ((data_elem.type & BT_SDP_TYPE_DESC_MASK) != BT_SDP_UUID_UNSPEC) {
			LOG_WRN("Invalid type %u in service search pattern", data_elem.type);
			break;
		}

		if (buf->len < data_elem.data_size) {
			LOG_WRN("Malformed packet");
			break;
		}

		if (data_elem.data_size == BT_UUID_SIZE_16) {
			u.uuid.type = BT_UUID_TYPE_16;
			u.u16.val = net_buf_simple_pull_be16(buf);
		} else if (data_elem.data_size == BT_UUID_SIZE_32) {
			u.uuid.type = BT_UUID_TYPE_32;
			u.u32.val = net_buf_simple_pull_be32(buf);
		} else if (data_elem.data_size == BT_UUID_SIZE_128) {
			u.uuid.type = BT_UUID_TYPE_128;
			/* Change big endian to little endian */
			sys_memcpy_swap(u.u128.val, buf->data, data_elem.data_size);
			net_buf_simple_pull(buf, data_elem.data_size);
		} else {
			LOG_WRN("Invalid UUID len %u in service search pattern",
				data_elem.data_size);
			net_buf_simple_pull(buf, data_elem.data_size);
			continue;
		}

		for (size_t index = 0; index < record->attr_count; index++) {
			struct bt_sdp_attribute *attr;

			attr = &record->attrs[index];

			(void)search_uuid(&attr->val, &u.uuid, &found, 1);
			if (found) {
				goto matched;
			}
		}
	}

matched:
	net_buf_simple_restore(buf, &state);

	return found;
}

/* @brief Handler for Service Search Request
 *
 * Parses, processes and responds to a Service Search Request
 *
 * @param sdp Pointer to the SDP structure
 * @param buf Request net buf
 * @param tid Transaction ID
 *
 * @return 0 for success, or relevant error code
 */
static uint16_t sdp_svc_search_req(struct bt_sdp *sdp, struct net_buf *buf, uint16_t tid)
{
	struct bt_sdp_svc_rsp *rsp;
	struct net_buf *resp_buf;
	struct bt_sdp_record *record, *next;
	uint16_t max_rec_count, total_recs = 0U, res;
	uint8_t cont_state_size;
	uint8_t cont_recs = 0U;
	uint8_t matched_recs = 0U;
	uint8_t current_recs = 0U;
	bool pkt_full = false;
	struct net_buf_simple ssp;

	res = parse_service_search_pattern(buf, &ssp);
	if (res) {
		/* Error in parsing */
		return res;
	}

	if (buf->len < (sizeof(max_rec_count) + sizeof(cont_state_size))) {
		LOG_WRN("Malformed packet");
		return BT_SDP_INVALID_SYNTAX;
	}

	max_rec_count = net_buf_pull_be16(buf);
	cont_state_size = net_buf_pull_u8(buf);

	/* We send out only SDP_SS_CONT_STATE_SIZE bytes continuation state in
	 * responses, so expect only SDP_SS_CONT_STATE_SIZE bytes in requests
	 */
	if (cont_state_size) {
		if (cont_state_size != SDP_SS_CONT_STATE_SIZE) {
			LOG_WRN("Invalid cont state size %u", cont_state_size);
			return BT_SDP_INVALID_CSTATE;
		}

		if (buf->len < cont_state_size) {
			LOG_WRN("Malformed packet");
			return BT_SDP_INVALID_SYNTAX;
		}

		cont_recs = net_buf_pull_u8(buf);
		/* We include total_recs in the continuation state. We calculate
		 * it once and preserve it across all the partial responses
		 */
		total_recs = net_buf_pull_be16(buf);
	}

	LOG_DBG("max_rec_count %u, cont_recs %u", max_rec_count, cont_recs);

	resp_buf = net_buf_take(&sdp->rsp_buf);
	__ASSERT(resp_buf != NULL, "response buffer is NULL");
	rsp = net_buf_add(resp_buf, sizeof(*rsp));

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&sdp_db, record, next, node) {
		uint16_t require_len;

		if (!service_search_pattern_matched(&ssp, record)) {
			continue;
		}

		matched_recs++;

		/* Calculate total recs only if it is first packet */
		if (!cont_state_size) {
			total_recs++;
		} else if (matched_recs > total_recs) {
			LOG_WRN("Reached total records %u > %u", matched_recs, total_recs);
			break;
		}

		if (matched_recs > max_rec_count) {
			LOG_WRN("Reached MAX record count %u > %u", matched_recs, max_rec_count);
			break;
		}

		if (matched_recs < cont_recs) {
			continue;
		}

		if (pkt_full) {
			continue;
		}

		require_len = sizeof(record->handle) + sizeof(cont_state_size) +
			      SDP_SS_CONT_STATE_SIZE + sizeof(struct bt_sdp_hdr);
		if ((MIN(SDP_MTU, sdp->chan.tx.mtu) - resp_buf->len) < require_len) {
			pkt_full = true;
		}

		if (pkt_full) {
			/* Packet exhausted: Add continuation state and break */
			LOG_DBG("Packet full, num_services_covered %u", current_recs);
			net_buf_add_u8(resp_buf, SDP_SS_CONT_STATE_SIZE);
			net_buf_add_u8(resp_buf, matched_recs);

			/* If it is the first packet of a partial response,
			 * continue dry-running to calculate total_recs.
			 * Else break
			 */
			if (cont_state_size) {
				break;
			}

			continue;
		}

		/* Add Service Record Handle */
		net_buf_add_be32(resp_buf, record->handle);
		current_recs++;
	}

	/* If packet is not exhausted, add 0 continuation state.
	 * Else, add total records count for continuation state.
	 */
	if (!pkt_full) {
		net_buf_add_u8(resp_buf, 0);
	} else {
		net_buf_add_be16(resp_buf, total_recs);
	}

	rsp->total_recs = sys_cpu_to_be16(total_recs);
	rsp->current_recs = sys_cpu_to_be16(current_recs);

	LOG_DBG("Sending response, len %u", resp_buf->len);
	bt_sdp_send(&sdp->chan.chan, resp_buf, BT_SDP_SVC_SEARCH_RSP, tid);

	return 0;
}

/* @brief Copies an attribute into an outgoing buffer
 *
 * This function handles partial copying of attributes into a response buffer
 * with careful management of offsets, indices, and remaining space.
 *
 * @param buf Destination network buffer for attribute data
 * @param data Source attribute data
 * @param length Total length of attribute data
 * @param offset Current offset in the attribute data
 * @param index Current index tracking progress
 * @param space Remaining available space in the buffer
 *
 * @return Number of bytes copied or 0 if no bytes copied
 */
static uint16_t copy_attribute_from_buf(struct net_buf *buf, const uint8_t *data, uint32_t length,
					uint32_t *offset, uint32_t *index, uint16_t *space)
{
	uint32_t end;
	uint32_t start = *offset;
	uint16_t len;

	end = start + length;
	*offset = end;

	/* Copied data range is start ~ end */
	if (*index < start) {
		len = MIN(length, *space);
		net_buf_add_mem(buf, data, len);
		*space -= len;
		*index += len;
		return len;
	}

	/* Copied data range is *index ~ end */
	if (*index < end) {
		len = end - *index;
		len = MIN(len, *space);
		net_buf_add_mem(buf, &data[*index - start], len);
		*space -= len;
		*index += len;
		return len;
	}

	return 0;
}

/* @brief Copies an attribute into an outgoing buffer
 *
 *  Copies an attribute into a buffer. Recursively calls itself for complex
 *  attributes.
 *
 *  @param elem Attribute to be copied to the buffer
 *  @param buf Buffer where the attribute is to be copied
 *  @param offset Pointer to the current offset in the attribute
 *  @param index Pointer to the current index for partial copying
 *  @param space Pointer to the remaining buffer space
 *  @param nest_level Current nesting level of the attribute
 *
 *  @return Size of the last data element that has been searched
 *  (used in recursion)
 */
static uint32_t copy_attribute(const struct bt_sdp_data_elem *elem, struct net_buf *buf,
			       uint32_t *offset, uint32_t *index, uint16_t *space,
			       uint8_t nest_level)
{
	const struct bt_sdp_data_elem *sub_elem;
	uint32_t size, seq_size, total_size;
	uint16_t copy_len = 0;
	uint32_t total_len = 0;

	NET_BUF_SIMPLE_DEFINE(attr_buf, 21); /* 1 + 4 + 16 bytes */

	/* Limit recursion depth to avoid stack overflows */
	if (nest_level == SDP_DATA_ELEM_NEST_LEVEL_MAX) {
		return 0;
	}

	if (*space == 0) {
		return 0;
	}

	seq_size = elem->data_size;
	total_size = elem->total_size;
	sub_elem = (const struct bt_sdp_data_elem *)elem->data;

	__ASSERT(!((nest_level == 1) && (*index >= total_size)), "Invalid attr index %u >= %u",
		 *index, total_size);

	/* Copy the header */
	net_buf_simple_reset(&attr_buf);

	net_buf_simple_add_u8(&attr_buf, elem->type);

	switch (total_size - (seq_size + 1U)) {
	case 1:
		net_buf_simple_add_u8(&attr_buf, elem->data_size);
		break;
	case 2:
		net_buf_simple_add_be16(&attr_buf, elem->data_size);
		break;
	case 4:
		net_buf_simple_add_be32(&attr_buf, elem->data_size);
		break;
	}

	/* Recursively parse (till the last element is not another data element)
	 * and then fill the elements
	 */
	if ((elem->type & BT_SDP_TYPE_DESC_MASK) == BT_SDP_SEQ_UNSPEC ||
	    (elem->type & BT_SDP_TYPE_DESC_MASK) == BT_SDP_ALT_UNSPEC) {
		copy_len = copy_attribute_from_buf(buf, attr_buf.data, attr_buf.len, offset,
						   index, space);
		total_len += copy_len;
		if (*space == 0) {
			goto exit;
		}

		do {
			size = copy_attribute(sub_elem, buf, offset, index, space, nest_level + 1);
			total_len += size;
			if (*space == 0) {
				goto exit;
			}

			__ASSERT(seq_size >= sub_elem->total_size, "Invalid sequence size %u < %u",
				 seq_size, sub_elem->total_size);
			seq_size -= sub_elem->total_size;
			sub_elem++;
		} while (seq_size);
	} else if ((elem->type & BT_SDP_TYPE_DESC_MASK) == BT_SDP_UINT8 ||
		   (elem->type & BT_SDP_TYPE_DESC_MASK) == BT_SDP_INT8 ||
		   (elem->type & BT_SDP_TYPE_DESC_MASK) == BT_SDP_UUID_UNSPEC) {
		if (seq_size == 1U) {
			net_buf_simple_add_u8(&attr_buf, *((const uint8_t *)elem->data));
		} else if (seq_size == 2U) {
			net_buf_simple_add_be16(&attr_buf, *((const uint16_t *)elem->data));
		} else if (seq_size == 4U) {
			net_buf_simple_add_be32(&attr_buf, *((const uint32_t *)elem->data));
		} else if (seq_size == 8U) {
			net_buf_simple_add_be64(&attr_buf, *((const uint64_t *)elem->data));
		} else {
			__ASSERT(seq_size == 0x10, "Invalid sequence size");

			uint8_t val[seq_size];

			sys_memcpy_swap(val, elem->data, sizeof(val));
			net_buf_simple_add_mem(&attr_buf, val, seq_size);
		}

		copy_len = copy_attribute_from_buf(buf, attr_buf.data, attr_buf.len, offset,
						   index, space);
		total_len += copy_len;
		if (*space == 0) {
			goto exit;
		}
	} else {
		copy_len = copy_attribute_from_buf(buf, attr_buf.data, attr_buf.len, offset,
						   index, space);
		total_len += copy_len;
		if (*space == 0) {
			goto exit;
		}

		copy_len = copy_attribute_from_buf(buf, (const uint8_t *)elem->data,
						   elem->data_size, offset, index, space);
		total_len += copy_len;
		if (*space == 0) {
			goto exit;
		}
	}

exit:
	if ((nest_level == 1) && (*index >= total_size)) {
		/* Reset index to zero */
		*index = 0;
	}
	return total_len;
}

/* @brief SDP attribute iterator.
 *
 *  Iterate over attributes of a service record from a starting index.
 *
 *  @param record Service record whose attributes are to be iterated over.
 *  @param idx Index in the attribute list from where to start.
 *  @param func Callback function.
 *  @param user_data Data to pass to the callback.
 *
 *  @return Index of the attribute where the iterator stopped
 */
static uint8_t bt_sdp_foreach_attr(struct bt_sdp_record *record, uint8_t idx,
				bt_sdp_attr_func_t func, void *user_data)
{
	for (; idx < record->attr_count; idx++) {
		if (func(&record->attrs[idx], idx, user_data) ==
		    BT_SDP_ITER_STOP) {
			break;
		}
	}

	return idx;
}

/* @brief Check if an attribute matches a range, and include it in the response
 *
 *  Checks if an attribute matches a given attribute ID or range, and if so,
 *  includes it in the response packet
 *
 *  @param attr The current attribute
 *  @param att_idx Index of the current attribute in the database
 *  @param user_data Pointer to the structure containing response packet, byte
 *   count, states, etc
 *
 *  @return BT_SDP_ITER_CONTINUE if should continue to the next attribute
 *   or BT_SDP_ITER_STOP to stop.
 */
static uint8_t select_attrs(struct bt_sdp_attribute *attr, uint8_t att_idx,
			 void *user_data)
{
	struct select_attrs_data *sad = user_data;
	uint16_t att_id_lower, att_id_upper, att_id_cur, space;
	uint32_t attr_size = 0, seq_size;
	uint32_t attr_data_index;
	size_t idx_filter;
	uint32_t offset = 0;
	uint32_t copy_len;
	uint32_t required_len;

	for (idx_filter = 0U; idx_filter < sad->num_filters; idx_filter++) {

		att_id_lower = (sad->filter[idx_filter] >> 16);
		att_id_upper = (sad->filter[idx_filter]);
		att_id_cur = attr->id;

		/* Check for range values */
		if (att_id_lower != 0xffff &&
		    (!IN_RANGE(att_id_cur, att_id_lower, att_id_upper))) {
			continue;
		}

		/* Check for match values */
		if (att_id_lower == 0xffff && att_id_cur != att_id_upper) {
			continue;
		}

		/* Attribute ID matches */

		/* 3 bytes for Attribute ID */
		attr_size = 3 + attr->val.total_size;

		/* If this is the first attribute of the service, then we need
		 * to account for the space required to add the per-service
		 * data element sequence header as well.
		 */
		if ((sad->state->last_att_index == 0) && (sad->state->last_att == 0) &&
		    sad->new_service) {
			/* 3 bytes for Per-Service Data Elem Seq declaration */
			seq_size = attr_size + 3;
		} else {
			seq_size = attr_size;
		}

		if (sad->rsp_buf) {
			space = MIN(SDP_MTU, sad->sdp->chan.tx.mtu) - sad->rsp_buf->len -
				sizeof(struct bt_sdp_hdr);
			space = MIN(space, sad->max_att_len);

			if ((!sad->state->pkt_full) && (space <= sad->cont_state_size)) {
				/* Packet exhausted */
				sad->state->pkt_full = true;
			} else {
				space -= sad->cont_state_size;
			}
		}

		/* Keep filling data only if packet is not exhausted */
		if (!sad->state->pkt_full && sad->rsp_buf) {
			attr_data_index = sad->state->last_att_index;
			required_len = 0;

			/* Add Per-Service Data Element Seq declaration once
			 * only when we are starting from the first attribute
			 */
			if (!sad->seq &&
			    (sad->state->last_att_index == 0) && (sad->state->last_att == 0)) {
				required_len += sizeof(*sad->seq);
			}

			if (attr_data_index == 0) {
				required_len += sizeof(uint8_t) + sizeof(uint16_t);
			}

			if (space <= required_len) {
				/* Packet exhausted */
				sad->state->pkt_full = true;
				goto out;
			}

			/* Add Per-Service Data Element Seq declaration once
			 * only when we are starting from the first attribute
			 */
			if (!sad->seq &&
			    (sad->state->last_att_index == 0) && (sad->state->last_att == 0)) {
				sad->seq = net_buf_add(sad->rsp_buf,
						       sizeof(*sad->seq));
				sad->seq->type = BT_SDP_SEQ16;
				sad->seq->size = 0U;
				space -= sizeof(*sad->seq);

				sad->max_att_len -= sizeof(*sad->seq);
				sad->att_list_len += sizeof(*sad->seq);
			}

			if (attr_data_index == 0) {
				/* Add attribute ID */
				net_buf_add_u8(sad->rsp_buf, BT_SDP_UINT16);
				net_buf_add_be16(sad->rsp_buf, att_id_cur);
				space -= sizeof(uint8_t) + sizeof(uint16_t);

				sad->max_att_len -= sizeof(uint8_t) + sizeof(uint16_t);
				sad->att_list_len += sizeof(uint8_t) + sizeof(uint16_t);
			}

			/* Add attribute value */
			copy_len = copy_attribute(&attr->val, sad->rsp_buf, &offset,
						   &attr_data_index, &space, 1);
			sad->max_att_len -= copy_len;
			sad->att_list_len += copy_len;
			sad->state->last_att = att_idx;
			sad->state->last_att_index = attr_data_index;
			sad->state->current_svc = sad->rec->index;

			if (attr_data_index == 0) {
				/* It means the all data of attribute is copied.
				 * The att index needs to be incremented.
				 */
				sad->state->last_att++;
			}

			if (space == 0) {
				/* Packet exhausted */
				sad->state->pkt_full = true;
				goto out;
			}
		}

out:
		if (sad->seq) {
			/* Keep adding the sequence size if this packet contains
			 * the Per-Service Data Element Seq declaration header
			 */
			sad->seq->size += attr_size;
		}

		/* Calculate the total sequence size */
		sad->state->att_list_size += seq_size;

		sad->new_service = false;
		break;
	}

	return BT_SDP_ITER_CONTINUE;
}

/* @brief Creates attribute list in the given buffer
 *
 *  Populates the attribute list of a service record in the buffer. To be used
 *  for responding to Service Attribute and Service Search Attribute requests
 *
 *  @param sdp Pointer to the SDP structure
 *  @param record Service record whose attributes are to be included in the
 *   response
 *  @param filter Attribute values/ranges to be used as a filter
 *  @param num_filters Number of elements in the attribute filter
 *  @param max_att_len Maximum size of attributes to be included in the response
 *  @param cont_state_size No. of additional continuation state bytes to keep
 *   space for in the packet. This will vary based on the type of the request
 *  @param state State of the overall search
 *  @param rsp_buf Response buffer which is filled in
 *
 *  @return len Length of the attribute list created
 */
static uint16_t create_attr_list(struct bt_sdp *sdp, struct bt_sdp_record *record,
				 uint32_t *filter, size_t num_filters, uint16_t max_att_len,
				 uint8_t cont_state_size, struct search_state *state,
				 struct net_buf *rsp_buf)
{
	struct select_attrs_data sad;
	__maybe_unused uint8_t idx_att;

	sad.num_filters = num_filters;
	sad.rec = record;
	sad.rsp_buf = rsp_buf;
	sad.sdp = sdp;
	sad.max_att_len = max_att_len;
	sad.cont_state_size = cont_state_size;
	sad.seq = NULL;
	sad.filter = filter;
	sad.state = state;
	sad.att_list_len = 0U;
	sad.new_service = true;

	idx_att = bt_sdp_foreach_attr(sad.rec, state->last_att, select_attrs, &sad);

	if (sad.seq) {
		sad.seq->size = sys_cpu_to_be16(sad.seq->size);
	}

	return sad.att_list_len;
}

/* @brief Extracts the attribute search list from a buffer
 *
 *  Parses a buffer to extract the attribute search list (list of attribute IDs
 *  and ranges) which are to be used to filter attributes.
 *
 *  @param buf Buffer to be parsed for extracting the attribute search list
 *  @param filter Empty list of 4byte filters that are filled in. For attribute
 *   IDs, the lower 2 bytes contain the ID and the upper 2 bytes are set to
 *   0xFFFF. For attribute ranges, the lower 2bytes indicate the start ID and
 *   the upper 2bytes indicate the end ID
 *  @param max_filters Max element slots of filter to be filled in
 *  @param num_filters No. of filter elements filled in (to be returned)
 *
 *  @return 0 for success, or relevant error code
 */
static uint16_t get_att_search_list(struct net_buf *buf, uint32_t *filter, size_t max_filters,
				    size_t *num_filters)
{
	struct bt_sdp_data_elem data_elem;
	uint16_t res;
	uint32_t size;

	*num_filters = 0U;
	res = parse_data_elem(&buf->b, &data_elem);
	if (res) {
		return res;
	}

	size = data_elem.data_size;

	while (size) {
		if (*num_filters >= max_filters) {
			LOG_WRN("Exceeded maximum array length %zu of %p", max_filters, filter);
			return 0;
		}

		res = parse_data_elem(&buf->b, &data_elem);
		if (res) {
			return res;
		}

		if ((data_elem.type & BT_SDP_TYPE_DESC_MASK) != BT_SDP_UINT8) {
			LOG_WRN("Invalid type %u in attribute ID list", data_elem.type);
			return BT_SDP_INVALID_SYNTAX;
		}

		if (buf->len < data_elem.data_size) {
			LOG_WRN("Malformed packet");
			return BT_SDP_INVALID_SYNTAX;
		}

		/* This is an attribute ID */
		if (data_elem.data_size == 2U) {
			filter[(*num_filters)++] = 0xffff0000 |
							net_buf_pull_be16(buf);
		}

		/* This is an attribute ID range */
		if (data_elem.data_size == 4U) {
			filter[(*num_filters)++] = net_buf_pull_be32(buf);
		}

		size -= data_elem.total_size;
	}

	return 0;
}

/* @brief Check if a given handle matches that of the current service
 *
 *  Checks if a given handle matches that of the current service
 *
 *  @param rec The current service record
 *  @param user_data Pointer to the service record handle to be matched
 *
 *  @return BT_SDP_ITER_CONTINUE if should continue to the next record
 *   or BT_SDP_ITER_STOP to stop.
 */
static uint8_t find_handle(struct bt_sdp_record *rec, void *user_data)
{
	uint32_t *svc_rec_hdl = user_data;

	if (rec->handle == *svc_rec_hdl) {
		return BT_SDP_ITER_STOP;
	}

	return BT_SDP_ITER_CONTINUE;
}

/* @brief Handler for Service Attribute Request
 *
 *  Parses, processes and responds to a Service Attribute Request
 *
 *  @param sdp Pointer to the SDP structure
 *  @param buf Request buffer
 *  @param tid Transaction ID
 *
 *  @return 0 for success, or relevant error code
 */
static uint16_t sdp_svc_att_req(struct bt_sdp *sdp, struct net_buf *buf, uint16_t tid)
{
	uint32_t filter[MAX_NUM_ATT_ID_FILTER];
	struct search_state state = {
		.current_svc = SDP_INVALID,
		.last_att = 0,
		.last_att_index = 0,
		.pkt_full = false
	};
	struct bt_sdp_record *record;
	struct bt_sdp_att_rsp *rsp;
	struct net_buf *rsp_buf;
	uint32_t svc_rec_hdl;
	uint16_t max_att_len, res, att_list_len;
	size_t num_filters;
	uint8_t cont_state_size;

	if (buf->len < 6) {
		LOG_WRN("Malformed packet");
		return BT_SDP_INVALID_SYNTAX;
	}

	svc_rec_hdl = net_buf_pull_be32(buf);
	max_att_len = net_buf_pull_be16(buf);
	if (!SDP_SA_ATTR_BYTE_IN_RANGE(max_att_len)) {
		LOG_WRN("Invalid max attribute length %u", max_att_len);
		return BT_SDP_INVALID_SYNTAX;
	}

	/* Set up the filters */
	res = get_att_search_list(buf, filter, ARRAY_SIZE(filter), &num_filters);
	if (res) {
		/* Error in parsing */
		return res;
	}

	if (buf->len < 1) {
		LOG_WRN("Malformed packet");
		return BT_SDP_INVALID_SYNTAX;
	}

	cont_state_size = net_buf_pull_u8(buf);

	/* We only send out 1 byte continuation state in responses,
	 * so expect only 1 byte in requests
	 */
	if (cont_state_size) {
		if (cont_state_size != SDP_SA_CONT_STATE_SIZE) {
			LOG_WRN("Invalid cont state size %u", cont_state_size);
			return BT_SDP_INVALID_CSTATE;
		}

		if (buf->len < cont_state_size) {
			LOG_WRN("Malformed packet");
			return BT_SDP_INVALID_SYNTAX;
		}

		state.last_att = net_buf_pull_u8(buf);
		state.last_att_index = net_buf_pull_be32(buf);
	}

	LOG_DBG("svc_rec_hdl %u, max_att_len 0x%04x, cont_state %u %u", svc_rec_hdl, max_att_len,
		state.last_att, state.last_att_index);

	/* Find the service */
	record = bt_sdp_foreach_svc(find_handle, &svc_rec_hdl);

	if (!record) {
		LOG_WRN("Handle %u not found", svc_rec_hdl);
		return BT_SDP_INVALID_RECORD_HANDLE;
	}

	/* For partial responses, restore the search state */
	if (cont_state_size) {
		state.current_svc = record->index;
	}

	rsp_buf = net_buf_take(&sdp->rsp_buf);
	__ASSERT(rsp_buf != NULL, "response buffer is NULL");
	rsp = net_buf_add(rsp_buf, sizeof(*rsp));

	/* cont_state_size should include 1 byte header */
	att_list_len = create_attr_list(sdp, record, filter, num_filters, max_att_len,
					SDP_SA_CONT_STATE_SIZE + 1, &state, rsp_buf);

	if (!att_list_len) {
		/* For empty responses, add an empty data element sequence */
		net_buf_add_u8(rsp_buf, BT_SDP_SEQ8);
		net_buf_add_u8(rsp_buf, 0);
		att_list_len = 2U;
	}

	if (state.current_svc != record->index) {
		/* It is a corner case that the remaining free space of the responding is empty,
		 * and all attributes are sent, clear state.pkt_full to avoid further processing.
		 */
		state.pkt_full = false;
	}

	/* Add continuation state */
	if (state.pkt_full) {
		LOG_DBG("Packet full, state.last_att %u", state.last_att);
		net_buf_add_u8(rsp_buf, SDP_SA_CONT_STATE_SIZE);
		net_buf_add_u8(rsp_buf, state.last_att);
		net_buf_add_be32(rsp_buf, state.last_att_index);
	} else {
		net_buf_add_u8(rsp_buf, 0);
	}

	rsp->att_list_len = sys_cpu_to_be16(att_list_len);

	LOG_DBG("Sending response, len %u", rsp_buf->len);
	bt_sdp_send(&sdp->chan.chan, rsp_buf, BT_SDP_SVC_ATTR_RSP, tid);

	return 0;
}

/* @brief Handler for Service Search Attribute Request
 *
 *  Parses, processes and responds to a Service Search Attribute Request
 *
 *  @param sdp Pointer to the SDP structure
 *  @param buf Request buffer
 *  @param tid Transaction ID
 *
 *  @return 0 for success, or relevant error code
 */
static uint16_t sdp_svc_search_att_req(struct bt_sdp *sdp, struct net_buf *buf, uint16_t tid)
{
	uint32_t filter[MAX_NUM_ATT_ID_FILTER];
	struct search_state state = {
		.att_list_size = 0,
		.current_svc = SDP_INVALID,
		.last_att = 0,
		.last_att_index = 0,
		.pkt_full = false
	};
	struct net_buf *rsp_buf, *rsp_buf_cpy;
	struct bt_sdp_record *record, *next;
	struct bt_sdp_att_rsp *rsp;
	struct bt_sdp_data_elem_seq *seq = NULL;
	uint16_t max_att_len, res, att_list_len = 0U;
	uint16_t sending_len;
	size_t num_filters;
	uint8_t cont_state_size, next_svc = 0U;
	bool dry_run = false;
	struct net_buf_simple ssp;
	struct net_buf_simple_state rsp_state;

	res = parse_service_search_pattern(buf, &ssp);
	if (res) {
		/* Error in parsing */
		return res;
	}

	if (buf->len < sizeof(max_att_len)) {
		LOG_WRN("Malformed packet - Maximum Attribute Byte Count");
		return BT_SDP_INVALID_SYNTAX;
	}

	max_att_len = net_buf_pull_be16(buf);
	if (!SDP_SSA_ATTR_BYTE_IN_RANGE(max_att_len)) {
		LOG_WRN("Invalid max attribute length %u", max_att_len);
		return BT_SDP_INVALID_SYNTAX;
	}

	if (max_att_len < sizeof(*seq)) {
		LOG_WRN("Invalid maximum attribute byte count %u < %zu", max_att_len, sizeof(*seq));
		return BT_SDP_INVALID_SYNTAX;
	}

	/* Set up the filters */
	res = get_att_search_list(buf, filter, ARRAY_SIZE(filter), &num_filters);
	if (res) {
		/* Error in parsing */
		return res;
	}

	if (buf->len < sizeof(cont_state_size)) {
		LOG_WRN("Malformed packet - Continuation State");
		return BT_SDP_INVALID_SYNTAX;
	}

	cont_state_size = net_buf_pull_u8(buf);

	/* We only send out 2 bytes continuation state in responses,
	 * so expect only 2 bytes in requests
	 */
	if (cont_state_size) {
		if (cont_state_size != SDP_SSA_CONT_STATE_SIZE) {
			LOG_WRN("Invalid cont state size %u", cont_state_size);
			return BT_SDP_INVALID_CSTATE;
		}

		if (buf->len < cont_state_size) {
			LOG_WRN("Malformed packet - Continuation State Size");
			return BT_SDP_INVALID_SYNTAX;
		}

		state.current_svc = net_buf_pull_u8(buf);
		state.last_att = net_buf_pull_u8(buf);
		state.last_att_index = net_buf_pull_be32(buf);
		next_svc = state.current_svc;
	}

	LOG_DBG("max_att_len 0x%04x, cont_state %u %u %u", max_att_len, next_svc,
		state.last_att, state.last_att_index);

	rsp_buf = net_buf_take(&sdp->rsp_buf);
	__ASSERT(rsp_buf != NULL, "response buffer is NULL");
	net_buf_simple_save(&rsp_buf->b, &rsp_state);

	rsp = net_buf_add(rsp_buf, sizeof(*rsp));

	/* Add headers only if this is not a partial response */
	if (!cont_state_size) {
		seq = net_buf_add(rsp_buf, sizeof(*seq));
		seq->type = BT_SDP_SEQ16;
		seq->size = 0U;

		/* 3 bytes for Outer Data Element Sequence declaration */
		att_list_len = sizeof(*seq);
		max_att_len -= sizeof(*seq);
	}

	rsp_buf_cpy = rsp_buf;

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&sdp_db, record, next, node) {
		if (!service_search_pattern_matched(&ssp, record)) {
			continue;
		}

		if (record->index < next_svc) {
			continue;
		}

		/* reset the `state.last_att` and `state.last_att_index`
		 * if the index of current record is not same with `state.current_svc`.
		 */
		if (state.current_svc != record->index) {
			state.current_svc = record->index;
			state.last_att = 0;
			state.last_att_index = 0;
		}

		sending_len = create_attr_list(sdp, record, filter, num_filters, max_att_len,
					       SDP_SSA_CONT_STATE_SIZE + 1, &state, rsp_buf_cpy);
		att_list_len += sending_len;

		if (max_att_len < sending_len) {
			LOG_ERR("Att len exceeds %u < %u", max_att_len, sending_len);
			net_buf_simple_restore(&rsp_buf->b, &rsp_state);
			sdp->rsp_buf = net_buf_take(&rsp_buf);
			return BT_SDP_INVALID_SYNTAX;
		}
		max_att_len -= sending_len;

		/* Check if packet is full and not dry run */
		if (state.pkt_full && !dry_run) {
			LOG_DBG("Packet full, state.last_att %u", state.last_att);

			dry_run = true;

			/* Add continuation state */
			net_buf_add_u8(rsp_buf, SDP_SSA_CONT_STATE_SIZE);
			net_buf_add_u8(rsp_buf, state.current_svc);
			net_buf_add_u8(rsp_buf, state.last_att);
			net_buf_add_be32(rsp_buf, state.last_att_index);

			/* Break if it's not a partial response, else dry-run
			 * Dry run: Look for other services that match
			 */
			if (cont_state_size) {
				break;
			}

			rsp_buf_cpy = NULL;
		}

		if (dry_run) {
			/* Reset the state.last_att and state.last_att_index to calculate all
			 * sequence size
			 */
			state.last_att = 0;
			state.last_att_index = 0;
		}
	}

	if (!dry_run) {
		if (!att_list_len) {
			/* For empty responses, add an empty data elem seq */
			net_buf_add_u8(rsp_buf, BT_SDP_SEQ8);
			net_buf_add_u8(rsp_buf, 0);
			att_list_len = 2U;
		}
		/* Search exhausted */
		net_buf_add_u8(rsp_buf, 0);
	}

	rsp->att_list_len = sys_cpu_to_be16(att_list_len);
	if (seq) {
		seq->size = sys_cpu_to_be16(state.att_list_size);
	}

	LOG_DBG("Sending response, len %u", rsp_buf->len);
	bt_sdp_send(&sdp->chan.chan, rsp_buf, BT_SDP_SVC_SEARCH_ATTR_RSP, tid);

	return 0;
}

static const struct {
	uint8_t  op_code;
	uint16_t  (*func)(struct bt_sdp *sdp, struct net_buf *buf, uint16_t tid);
} handlers[] = {
	{ BT_SDP_SVC_SEARCH_REQ, sdp_svc_search_req },
	{ BT_SDP_SVC_ATTR_REQ, sdp_svc_att_req },
	{ BT_SDP_SVC_SEARCH_ATTR_REQ, sdp_svc_search_att_req },
};

/* @brief Callback for SDP data receive
 *
 *  Gets called when an SDP PDU is received. Calls the corresponding handler
 *  based on the op code of the PDU.
 *
 *  @param chan L2CAP channel
 *  @param buf Received PDU
 *
 *  @return None
 */
static int bt_sdp_recv(struct bt_l2cap_chan *chan, struct net_buf *buf)
{
	struct bt_l2cap_br_chan *ch = CONTAINER_OF(chan,
			struct bt_l2cap_br_chan, chan);
	struct bt_sdp *sdp = CONTAINER_OF(ch, struct bt_sdp, chan);
	struct bt_sdp_hdr *hdr;
	uint16_t err = BT_SDP_INVALID_SYNTAX;
	size_t i;

	LOG_DBG("chan %p, ch %p, cid 0x%04x", chan, ch, ch->tx.cid);

	BT_ASSERT(sdp);

	if (buf->len < sizeof(*hdr)) {
		LOG_ERR("Too small SDP PDU received");
		return 0;
	}

	if (sdp->recv_pending != NULL) {
		LOG_WRN("Last SDP request is not completed, drop it");
		net_buf_drop(&sdp->recv_pending);
	}

	/* Take the reference of receiving buffer. Only release it after the progress is done. */
	sdp->recv_pending = net_buf_ref(buf);
	net_buf_simple_save(&buf->b, &sdp->recv_state);

	net_buf_drop(&sdp->rsp_buf);
	sdp->rsp_buf = sdp_svc_create_pdu();
	if (sdp->rsp_buf == NULL) {
		LOG_WRN("No net buffers available");
		return 0;
	}

	hdr = net_buf_pull_mem(buf, sizeof(*hdr));
	LOG_DBG("Received SDP code 0x%02x len %u", hdr->op_code, buf->len);

	if (sys_cpu_to_be16(hdr->param_len) != buf->len) {
		err = BT_SDP_INVALID_PDU_SIZE;
	} else {
		for (i = 0; i < ARRAY_SIZE(handlers); i++) {
			if (hdr->op_code != handlers[i].op_code) {
				continue;
			}

			err = handlers[i].func(sdp, buf, sys_be16_to_cpu(hdr->tid));
			break;
		}
	}

	if (err != 0) {
		LOG_WRN("SDP error 0x%02x", err);
		send_err_rsp(sdp, err, sys_be16_to_cpu(hdr->tid));
	}

	net_buf_drop(&sdp->rsp_buf);
	net_buf_drop(&sdp->recv_pending);
	return 0;
}

static void sdp_svc_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	ARRAY_FOR_EACH(bt_sdp_pool, i) {
		struct bt_sdp *sdp = &bt_sdp_pool[i];
		struct net_buf *buf;

		buf = net_buf_take(&sdp->recv_pending);
		if (buf == NULL) {
			continue;
		}

		if (sdp->chan.chan.conn == NULL) {
			net_buf_unref(buf);
			continue;
		}

		net_buf_simple_restore(&buf->b, &sdp->recv_state);
		(void)bt_sdp_recv(&sdp->chan.chan, buf);
		net_buf_unref(buf);
	}
}

static K_WORK_DEFINE(sdp_svc_worker, sdp_svc_work_handler);

/* @brief Callback for SDP connection accept
 *
 *  Gets called when an incoming SDP connection needs to be authorized.
 *  Registers the L2CAP callbacks and allocates an SDP context to the connection
 *
 *  @param conn BT connection object
 *  @param chan L2CAP channel structure (to be returned)
 *
 *  @return 0 for success, or relevant error code
 */
static int bt_sdp_accept(struct bt_conn *conn, struct bt_l2cap_server *server,
			 struct bt_l2cap_chan **chan)
{
	static const struct bt_l2cap_chan_ops ops = {
		.connected = bt_sdp_connected,
		.disconnected = bt_sdp_disconnected,
		.recv = bt_sdp_recv,
	};
	int i;

	LOG_DBG("conn %p", conn);

	for (i = 0; i < ARRAY_SIZE(bt_sdp_pool); i++) {
		struct bt_sdp *sdp = &bt_sdp_pool[i];

		if (sdp->chan.chan.conn) {
			continue;
		}

		sdp->chan.chan.ops = &ops;
		sdp->chan.rx.mtu = SDP_MTU;

		*chan = &sdp->chan.chan;

		return 0;
	}

	LOG_ERR("No available SDP context for conn %p", conn);

	return -ENOMEM;
}

void bt_sdp_init(void)
{
	__maybe_unused int err;

	static bool initialized;
	static struct bt_l2cap_server server = {
		.psm = SDP_PSM,
		.accept = bt_sdp_accept,
		.sec_level = BT_SECURITY_L0,
	};

	if (initialized) {
		return;
	}

	err = bt_l2cap_br_server_register(&server);
	if ((err != 0) && (err != -EEXIST)) {
		LOG_ERR("Failed to register SDP L2CAP server (error %d)", err);
		return;
	}

	ARRAY_FOR_EACH(bt_sdp_client_pool, i) {
		k_queue_init(&bt_sdp_client_pool[i].reqs_pending);
	}

	initialized = true;
}

int bt_sdp_register_service(struct bt_sdp_record *service)
{
	uint8_t index = 0;

	if (!service) {
		LOG_ERR("No service record specified");
		return 0;
	}

	if (sys_slist_find(&sdp_db, &service->node, NULL)) {
		LOG_ERR("Service already registered");
		return -EEXIST;
	}

	if (!sys_slist_is_empty(&sdp_db)) {
		struct bt_sdp_record *last;

		last = CONTAINER_OF(sys_slist_peek_tail(&sdp_db), struct bt_sdp_record, node);
		index = last->index + 1;

		if (last->index > index) {
			LOG_ERR("Registered record is full");
			return -EOVERFLOW;
		}
	}

	service->index = index;
	service->handle = SDP_SERVICE_HANDLE_BASE + index;
	*((uint32_t *)(service->attrs[0].val.data)) = service->handle;

	sys_slist_append(&sdp_db, &service->node);

	LOG_DBG("Service registered at %u", service->handle);

	return 0;
}

int bt_sdp_unregister_service(struct bt_sdp_record *service)
{
	if (service == NULL) {
		return -EINVAL;
	}

	ARRAY_FOR_EACH(bt_sdp_pool, i) {
		if (bt_sdp_pool[i].chan.chan.conn != NULL) {
			LOG_WRN("Active SDP channel exists on conn %p",
				(void *)bt_sdp_pool[i].chan.chan.conn);
			return -EBUSY;
		}
	}

	if (!sys_slist_find_and_remove(&sdp_db, &service->node)) {
		return -ENOENT;
	}

	LOG_DBG("Service unregistered at %u", service->handle);

	return 0;
}

static void sdp_client_req_cleanup(struct bt_sdp_client *session)
{
	/* Clean current TID */
	session->tid = 0U;
	/* Invalidate cached param in context */
	session->param = NULL;
	/* Reset continuation state in current context */
	memset(&session->cstate, 0, sizeof(session->cstate));
	/* Release RX buffer */
	net_buf_drop(&session->rec_buf);
	/* Clear total length */
	session->total_len = 0U;
	/* Clear received length */
	session->recv_len = 0U;
	/* Clear flags */
	atomic_clear(session->flags);
}

static void sdp_client_cleanup(struct bt_sdp_client *session)
{
	sdp_client_req_cleanup(session);
	session->state = SDP_CLIENT_DISCONNECTED;
}

static int sdp_client_discover(struct bt_sdp_client *session);

static int sdp_client_disconnect(struct bt_sdp_client *session)
{
	struct bt_l2cap_chan *chan = &session->chan.chan;
	int err;
	enum sdp_client_state state;


	if (session->state == SDP_CLIENT_DISCONNECTING ||
	    session->state == SDP_CLIENT_DISCONNECTED) {
		return 0;
	}

	state = session->state;
	session->state = SDP_CLIENT_DISCONNECTING;
	err = bt_l2cap_chan_disconnect(chan);
	if (err != 0) {
		session->state = state;
		LOG_ERR("Failed to send l2cap disconnect req on session %p (%d)", session, err);
	}

	return err;
}

static void sdp_client_params_iterator(struct bt_sdp_client *session)
{
	LOG_DBG("");

	/* Cleanup current SDP discovery state */
	sdp_client_req_cleanup(session);

	/* Check if there's valid next pending request */
	if (k_queue_peek_head(&session->reqs_pending) != NULL) {
		sdp_client_discover(session);
		return;
	}

	/* No pending requests, disconnect channel */
	(void)sdp_client_disconnect(session);
}

static int sdp_client_get_total(struct bt_sdp_client *session, struct net_buf *buf, uint16_t *total,
				uint16_t *removed)
{
	struct net_buf_simple_state state;
	int err;
	uint8_t seq;
	uint32_t len;

	*total = 0;
	*removed = 0;

	/*
	 * Pull value of total octets of all attributes available to be
	 * collected when response gets completed for given UUID. Such info can
	 * be get from the very first response frame after initial SSA request
	 * was sent. For subsequent calls related to the same SSA request input
	 * buf and in/out function parameters stays neutral.
	 */
	if (session->cstate.length != 0U) {
		return 0;
	}

	net_buf_simple_save(&buf->b, &state);

	if (buf->len < sizeof(seq)) {
		LOG_WRN("Buffer size %u too small for sequence type", buf->len);
		err = -EMSGSIZE;
		goto failed;
	}

	seq = net_buf_pull_u8(buf);
	if (((seq & BT_SDP_TYPE_DESC_MASK) != BT_SDP_SEQ_UNSPEC) ||
	    ((seq & BT_SDP_SIZE_DESC_MASK) < BT_SDP_SIZE_INDEX_OFFSET)) {
		LOG_WRN("Sequence type 0x%02x not valid", seq);
		err = -EINVAL;
		goto failed;
	}

	if (buf->len < BIT((seq & BT_SDP_SIZE_DESC_MASK) - BT_SDP_SIZE_INDEX_OFFSET)) {
		LOG_WRN("Malformed packet");
		err = -EMSGSIZE;
		goto failed;
	}

	switch (seq) {
	case BT_SDP_SEQ8:
		*total = net_buf_pull_u8(buf);
		break;
	case BT_SDP_SEQ16:
		*total = net_buf_pull_be16(buf);
		break;
	case BT_SDP_SEQ32:
		len = net_buf_pull_be32(buf);
		if (len > UINT16_MAX) {
			LOG_WRN("Sequence length exceeds uint16_t max");
			err = -E2BIG;
			goto failed;
		}
		*total = len;
		break;
	default:
		LOG_ERR("seq has been checked, should not reach here");
		CODE_UNREACHABLE;
	}

	*removed = state.len - buf->len;
	LOG_DBG("Total %u octets of all attributes", *total);
	return 0;

failed:
	net_buf_simple_restore(&buf->b, &state);
	return err;
}

enum rec_len_state {
	REC_LEN_OK,
	REC_LEN_INCOMPLETE,
	REC_LEN_MALFORMED,
};

static uint16_t get_ss_record_len(struct net_buf *buf, enum rec_len_state *rec_state)
{
	if (buf->len >= SDP_RECORD_HANDLE_SIZE) {
		*rec_state = REC_LEN_OK;
		return SDP_RECORD_HANDLE_SIZE;
	}

	LOG_WRN("Invalid service record handle length");
	*rec_state = REC_LEN_INCOMPLETE;
	return 0;
}

static uint16_t get_ssa_record_len(struct net_buf *buf, enum rec_len_state *rec_state)
{
	uint32_t len_32b;
	uint16_t len = 0U;
	uint8_t seq;

	if (buf->len < sizeof(uint8_t)) {
		*rec_state = REC_LEN_INCOMPLETE;
		return 0U;
	}
	seq = net_buf_pull_u8(buf);

	switch (seq) {
	case BT_SDP_SEQ8:
		if (buf->len < sizeof(uint8_t)) {
			*rec_state = REC_LEN_INCOMPLETE;
			return 0U;
		}
		len = net_buf_pull_u8(buf);
		break;
	case BT_SDP_SEQ16:
		if (buf->len < sizeof(uint16_t)) {
			*rec_state = REC_LEN_INCOMPLETE;
			return 0U;
		}
		len = net_buf_pull_be16(buf);
		break;
	case BT_SDP_SEQ32:
		if (buf->len < sizeof(uint32_t)) {
			*rec_state = REC_LEN_INCOMPLETE;
			return 0U;
		}
		len_32b = net_buf_pull_be32(buf);
		if (len_32b > UINT16_MAX) {
			LOG_WRN("SDP length (%u) exceeds 16-bit max", len_32b);
			*rec_state = REC_LEN_MALFORMED;
			return 0U;
		}
		len = (uint16_t)len_32b;
		break;
	default:
		LOG_WRN("Sequence type 0x%02x not handled", seq);
		*rec_state = REC_LEN_MALFORMED;
		return 0U;
	}

	*rec_state = REC_LEN_OK;
	return len;
}

static uint16_t get_record_len(struct bt_sdp_client *session, enum rec_len_state *rec_state)
{
	struct net_buf *buf;
	uint16_t len;

	buf = session->rec_buf;

	if (!session->param) {
		*rec_state = REC_LEN_OK;
		return buf->len;
	}

	switch (session->param->type) {
	case BT_SDP_DISCOVER_SERVICE_SEARCH:
		len = get_ss_record_len(buf, rec_state);
		break;
	case BT_SDP_DISCOVER_SERVICE_SEARCH_ATTR:
		len = get_ssa_record_len(buf, rec_state);
		break;
	case BT_SDP_DISCOVER_SERVICE_ATTR:
	default:
		*rec_state = REC_LEN_OK;
		len = buf->len;
		break;
	}

	LOG_DBG("Record len %u", len);

	return len;
}

enum uuid_state {
	UUID_NOT_RESOLVED,
	UUID_RESOLVED,
	UUID_PARTIAL_RESOLVED,
};

static void sdp_client_notify_failure(struct bt_conn *conn, struct bt_sdp_client *session)
{
	struct bt_sdp_client_result result = {
		.resp_buf = NULL,
		.next_record_hint = false,
	};

	session->param->func(conn, &result, session->param);
}

static int sdp_client_notify_result(struct bt_conn *conn, struct bt_sdp_client *session,
				    enum uuid_state state)
{
	struct bt_sdp_client_result result;
	enum rec_len_state rec_state;
	uint16_t rec_len;
	uint8_t user_ret;

	if ((state == UUID_NOT_RESOLVED) || (session->rec_buf->len == 0U)) {
		sdp_client_notify_failure(conn, session);
		return 0;
	}

	while (session->rec_buf->len) {
		struct net_buf_simple_state buf_state;
		bool incomplete;

		net_buf_simple_save(&session->rec_buf->b, &buf_state);
		rec_len = get_record_len(session, &rec_state);

		if (rec_state == REC_LEN_MALFORMED) {
			if (state == UUID_PARTIAL_RESOLVED) {
				return -EINVAL;
			}
			sdp_client_notify_failure(conn, session);
			return 0;
		}

		incomplete = rec_state == REC_LEN_INCOMPLETE || session->rec_buf->len < rec_len;

		if (incomplete && state != UUID_PARTIAL_RESOLVED) {
			LOG_WRN("Truncated SDP record (%u < %u)", session->rec_buf->len, rec_len);
			sdp_client_notify_failure(conn, session);
			return 0;
		}

		/* tell the user about multi record resolution */
		if (!incomplete && session->rec_buf->len > rec_len) {
			result.next_record_hint = true;
		} else {
			if (state == UUID_PARTIAL_RESOLVED) {
				struct net_buf *buf;
				uint8_t *src, *dst;
				uint16_t len;

				net_buf_simple_restore(&session->rec_buf->b, &buf_state);
				/* Partial resolution, continue processing */
				src = session->rec_buf->data;
				len = session->rec_buf->len;

				/* The allocated buffer is full. Try to allocate a new buffer from
				 * the same pool. Use allocated buffer to continue the SDP
				 * discovery if the new buffer allocated. Otherwise, use the
				 * current allocated to continue the SDP discovery.
				 */
				buf = net_buf_alloc(session->param->pool, K_NO_WAIT);
				if (buf != NULL) {
					if (net_buf_tailroom(buf) < len) {
						goto no_more_space;
					}

					net_buf_add_mem(buf, src, len);
					if (net_buf_tailroom(buf) <=
					    net_buf_tailroom(session->rec_buf)) {
						goto no_more_space;
					}

					net_buf_unref(session->rec_buf);
					session->rec_buf = buf;
					LOG_DBG("Continue discovery with new buf %p", buf);
					return 0;

no_more_space:
					LOG_ERR("Allocated buffer has not more space for the next "
						"SDP discover. Need to increase date size of the "
						"receiving pool.");
					net_buf_unref(buf);
					return -ENOMEM;
				}

				net_buf_reset(session->rec_buf);
				dst = net_buf_add(session->rec_buf, len);
				if (dst == src) {
					LOG_ERR("No more buffer space for SDP discover. Need to "
						"increase buffer size of the receiving pool.");
					return -ENOMEM;
				}

				memmove(dst, src, len);
				LOG_DBG("Continue discovery with current buf");
				return 0;
			}
			result.next_record_hint = false;
		}

		/* save the original session buffer */
		net_buf_simple_save(&session->rec_buf->b, &buf_state);
		/* initialize internal result buffer instead of memcpy */
		result.resp_buf = session->rec_buf;
		/*
		 * Set user internal result buffer length as same as record
		 * length to fake user. User will see the individual record
		 * length as rec_len instead of whole session rec_buf length.
		 */
		result.resp_buf->len = rec_len;

		user_ret = session->param->func(conn, &result, session->param);

		/* restore original session buffer */
		net_buf_simple_restore(&session->rec_buf->b, &buf_state);
		/*
		 * sync session buffer data length with next record chunk not
		 * send to user so far
		 */
		net_buf_pull(session->rec_buf, rec_len);
		if (user_ret == BT_SDP_DISCOVER_UUID_STOP) {
			return -ECANCELED;
		}
	}

	return 0;
}

static int sdp_client_ssa_sa_notify(struct bt_conn *conn, struct bt_sdp_client *session)
{
	return sdp_client_notify_result(conn, session, UUID_PARTIAL_RESOLVED);
}

#define GET_PARAM(__node) \
	CONTAINER_OF(__node, struct bt_sdp_discover_params, _node)

static void sdp_client_req_not_resolved(struct bt_conn *conn, struct bt_sdp_client *session)
{
	if (session->param != NULL) {
		sdp_client_notify_result(conn, session, UUID_NOT_RESOLVED);
		session->param = NULL;
	}
}

static struct k_spinlock sdp_client_lock;

static void sdp_client_reqs_pending_not_resolved(struct bt_conn *conn,
						 struct bt_sdp_client *session)
{
	void *node;
	k_spinlock_key_t key;

	key = k_spin_lock(&sdp_client_lock);
	node = k_queue_get(&session->reqs_pending, K_NO_WAIT);
	while (node != NULL) {
		session->param = GET_PARAM(node);
		k_spin_unlock(&sdp_client_lock, key);
		sdp_client_req_not_resolved(conn, session);
		bt_conn_unref(conn);

		key = k_spin_lock(&sdp_client_lock);
		node = k_queue_get(&session->reqs_pending, K_NO_WAIT);
	}
	k_spin_unlock(&sdp_client_lock, key);
}

static void sdp_client_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	ARRAY_FOR_EACH(bt_sdp_client_pool, i) {
		struct bt_sdp_client *session = &bt_sdp_client_pool[i];
		struct bt_conn *conn = bt_conn_lookup_index(i);
		int err;

		/* The check should remain in the first position */
		if (conn == NULL) {
			continue;
		}

		/* The check should remain in the second position */
		if (conn->state != BT_CONN_CONNECTED) {
			goto failed;
		}

		if (session->state == SDP_CLIENT_DISCONNECTING) {
			bt_conn_unref(conn);
			continue;
		}

		/* There are two cases for this condition:
		 * Case 1: It is for the case that the session is failed to disconnect,
		 * Case 2: Avoid to call sdp_client_params_iterator() in the function
		 *         sdp_client_discover().
		 */
		if (session->state == SDP_CLIENT_CONNECTED && session->param == NULL) {
			/* Get next request and start resolving it */
			sdp_client_params_iterator(session);
			bt_conn_unref(conn);
			continue;
		}

		/* Retry the SDP discovery request */
		if (session->state == SDP_CLIENT_CONNECTED &&
		    atomic_test_and_clear_bit(session->flags, SDP_CLIENT_FLAG_WAIT_FOR_TX_BUF)) {
			sdp_client_discover(session);
			bt_conn_unref(conn);
			continue;
		}

		if (k_queue_peek_head(&session->reqs_pending) == NULL) {
			bt_conn_unref(conn);
			continue;
		}

		if (session->state == SDP_CLIENT_DISCONNECTED) {
			err = sdp_client_new_session(conn, session);
			if (err != 0) {
				LOG_ERR("Failed to create sdp session (%d)", err);
				goto failed;
			}
		}

		bt_conn_unref(conn);
		continue;

failed:
		sdp_client_req_not_resolved(conn, session);
		sdp_client_reqs_pending_not_resolved(conn, session);
		sdp_client_cleanup(session);
		bt_conn_unref(conn);
	}
}

static K_WORK_DEFINE(sdp_client_worker, sdp_client_work_handler);

static void sdp_destroy(struct net_buf *buf)
{
	net_buf_destroy(buf);

	bt_work_submit(&sdp_svc_worker);
	bt_work_submit(&sdp_client_worker);
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
	size_t index;
	struct bt_sdp_client *session;

	index = bt_conn_index(conn);
	__ASSERT(index < ARRAY_SIZE(bt_sdp_client_pool), "Invalid connection index %zu", index);

	session = &bt_sdp_client_pool[index];

	sdp_client_req_not_resolved(conn, session);
	sdp_client_reqs_pending_not_resolved(conn, session);
	sdp_client_cleanup(session);
}

BT_CONN_CB_DEFINE(sdp_client_conn_callbacks) = {
	.disconnected = disconnected,
};

/* ServiceSearch PDU, ref to BT Core 5.4, Vol 3, part B, 4.5.1 */
static int sdp_client_ss_search(struct bt_sdp_client *session,
				const struct bt_sdp_discover_params *param)
{
	struct net_buf *buf;
	uint8_t uuid128[BT_UUID_SIZE_128];

	buf = sdp_client_create_pdu();
	if (buf == NULL) {
		LOG_WRN("No net buffers available");
		return -ENOBUFS;
	}

	/* BT_SDP_SEQ8 means length of sequence is on additional next byte */
	net_buf_add_u8(buf, BT_SDP_SEQ8);

	switch (param->uuid->type) {
	case BT_UUID_TYPE_16:
		/* Seq length */
		net_buf_add_u8(buf, sizeof(uint8_t) + BT_UUID_SIZE_16);
		/* Seq type */
		net_buf_add_u8(buf, BT_SDP_UUID16);
		/* Seq value */
		net_buf_add_be16(buf, BT_UUID_16(param->uuid)->val);
		break;
	case BT_UUID_TYPE_32:
		net_buf_add_u8(buf, sizeof(uint8_t) + BT_UUID_SIZE_32);
		net_buf_add_u8(buf, BT_SDP_UUID32);
		net_buf_add_be32(buf, BT_UUID_32(param->uuid)->val);
		break;
	case BT_UUID_TYPE_128:
		net_buf_add_u8(buf, sizeof(uint8_t) + BT_UUID_SIZE_128);
		net_buf_add_u8(buf, BT_SDP_UUID128);
		sys_memcpy_swap(uuid128, BT_UUID_128(param->uuid)->val, sizeof(uuid128));
		net_buf_add_mem(buf, uuid128, sizeof(uuid128));
		break;
	default:
		LOG_ERR("Unknown UUID type %u", param->uuid->type);
		net_buf_unref(buf);
		return -EINVAL;
	}

	/* Set maximum number of service record handles */
	net_buf_add_be16(buf, net_buf_tailroom(session->rec_buf) / SDP_RECORD_HANDLE_SIZE);
	/*
	 * Update and validate PDU ContinuationState. Initial SSA Request has
	 * zero length continuation state since no interaction has place with
	 * server so far, otherwise use the original state taken from remote's
	 * last response PDU that is cached by SDP client context.
	 */
	if (session->cstate.length == 0U) {
		net_buf_add_u8(buf, 0x00);
	} else {
		net_buf_add_u8(buf, session->cstate.length);
		net_buf_add_mem(buf, session->cstate.data, session->cstate.length);
	}

	session->tid++;

	return bt_sdp_send(&session->chan.chan, buf, BT_SDP_SVC_SEARCH_REQ, session->tid);
}

/* Encoded size of the AttributeIDList elements, excluding the sequence header */
static size_t sdp_client_get_attribute_id_list_len(const struct bt_sdp_attribute_id_list *ids)
{
	size_t len = 0;

	if (ids == NULL || ids->count == 0) {
		return sizeof(uint8_t) + sizeof(uint32_t);
	}

	for (size_t i = 0; i < ids->count; i++) {
		if (ids->ranges[i].beginning == ids->ranges[i].ending) {
			len += sizeof(uint8_t) + sizeof(uint16_t);
		} else {
			len += sizeof(uint8_t) + sizeof(uint32_t);
		}
	}

	return len;
}

/* Size of the sequence header of an AttributeIDList with @p len bytes of elements */
static size_t sdp_client_get_attribute_id_list_hdr_len(size_t len)
{
	if (len > UINT8_MAX) {
		return sizeof(uint8_t) + sizeof(uint16_t);
	}

	return sizeof(uint8_t) + sizeof(uint8_t);
}

/*
 * Add the AttributeIDList to the PDU. @p len is the size of its elements as returned by
 * sdp_client_get_attribute_id_list_len(), which the caller has checked against the tailroom.
 */
static void sdp_client_add_attribute_id(struct net_buf *buf,
					const struct bt_sdp_attribute_id_list *ids, size_t len)
{
	/*
	 * Sequence definition where data is sequence of elements and where
	 * additional next byte points the size of elements within
	 */
	if (len > UINT8_MAX) {
		net_buf_add_u8(buf, BT_SDP_SEQ16);
		net_buf_add_be16(buf, len);
	} else {
		net_buf_add_u8(buf, BT_SDP_SEQ8);
		net_buf_add_u8(buf, len);
	}

	if (ids == NULL || ids->count == 0) {
		/* Data element definition for two following 16bits range elements */
		net_buf_add_u8(buf, BT_SDP_UINT32);
		/* Get all attributes. It enables filter out wanted only attributes */
		net_buf_add_be16(buf, 0x0000);
		net_buf_add_be16(buf, 0xffff);
		return;
	}

	for (size_t i = 0; i < ids->count; i++) {
		if (ids->ranges[i].beginning == ids->ranges[i].ending) {
			/* Data element definition for one following 16bits range elements */
			net_buf_add_u8(buf, BT_SDP_UINT16);
			/* Get all attributes. It enables filter out wanted only attributes */
			net_buf_add_be16(buf, ids->ranges[i].beginning);
		} else {
			/* Data element definition for two following 16bits range elements */
			net_buf_add_u8(buf, BT_SDP_UINT32);
			/* Get all attributes. It enables filter out wanted only attributes */
			net_buf_add_be16(buf, ids->ranges[i].beginning);
			net_buf_add_be16(buf, ids->ranges[i].ending);
		}
	}
}

/* Size of the AttributeIDList and the ContinuationState of the next request */
static size_t sdp_client_get_total_len(const struct bt_sdp_client *session, size_t ids_len)
{
	return sdp_client_get_attribute_id_list_hdr_len(ids_len) + ids_len +
	       sizeof(session->cstate.length) + session->cstate.length;
}

/* ServiceAttribute PDU, ref to BT Core 5.4, Vol 3, part B, 4.6.1 */
static int sdp_client_sa_search(struct bt_sdp_client *session,
				const struct bt_sdp_discover_params *param)
{
	struct net_buf *buf;
	uint16_t len;
	size_t ids_len;

	len = net_buf_tailroom(session->rec_buf);
	if (!SDP_SA_ATTR_BYTE_IN_RANGE(len)) {
		LOG_WRN("No more space to start next SDP discovery");
		return -ENOMEM;
	}

	buf = sdp_client_create_pdu();
	if (buf == NULL) {
		LOG_WRN("No net buffers available");
		return -ENOBUFS;
	}

	/* Add service record handle  */
	net_buf_add_be32(buf, param->handle);

	/* Set attribute max bytes count to be returned from server */
	net_buf_add_be16(buf, len);

	/* Check the tailroom of the buffer */
	ids_len = sdp_client_get_attribute_id_list_len(param->ids);
	if (sdp_client_get_total_len(session, ids_len) > net_buf_tailroom(buf)) {
		LOG_ERR("No space to add attribute ID");
		net_buf_unref(buf);
		return -ENOMEM;
	}

	/* Add attribute ID List */
	sdp_client_add_attribute_id(buf, param->ids, ids_len);

	/*
	 * Update and validate PDU ContinuationState. Initial SSA Request has
	 * zero length continuation state since no interaction has place with
	 * server so far, otherwise use the original state taken from remote's
	 * last response PDU that is cached by SDP client context.
	 */
	if (session->cstate.length == 0U) {
		net_buf_add_u8(buf, 0x00);
	} else {
		net_buf_add_u8(buf, session->cstate.length);
		net_buf_add_mem(buf, session->cstate.data, session->cstate.length);
	}

	session->tid++;

	return bt_sdp_send(&session->chan.chan, buf, BT_SDP_SVC_ATTR_REQ, session->tid);
}

/* ServiceSearchAttribute PDU, ref to BT Core 4.2, Vol 3, part B, 4.7.1 */
static int sdp_client_ssa_search(struct bt_sdp_client *session,
				 const struct bt_sdp_discover_params *param)
{
	struct net_buf *buf;
	uint8_t uuid128[BT_UUID_SIZE_128];
	uint16_t len;
	size_t ids_len;

	len = net_buf_tailroom(session->rec_buf);
	if (!SDP_SSA_ATTR_BYTE_IN_RANGE(len)) {
		int err;

		LOG_WRN("No more space to start next SDP discovery");

		if (session->rec_buf->len == 0) {
			return -ENOMEM;
		}

		/* Notify current received data */
		err = sdp_client_ssa_sa_notify(session->chan.chan.conn, session);
		if (err != 0) {
			LOG_ERR("Failed to notify received data: %d", err);
			return err;
		}

		len = net_buf_tailroom(session->rec_buf);
		if (!SDP_SSA_ATTR_BYTE_IN_RANGE(len)) {
			LOG_WRN("No more space of buffer for SDP discovery");
			return -ENOMEM;
		}
	}

	buf = sdp_client_create_pdu();
	if (buf == NULL) {
		LOG_WRN("No net buffers available");
		return -ENOBUFS;
	}

	/* BT_SDP_SEQ8 means length of sequence is on additional next byte */
	net_buf_add_u8(buf, BT_SDP_SEQ8);

	switch (param->uuid->type) {
	case BT_UUID_TYPE_16:
		/* Seq length */
		net_buf_add_u8(buf, sizeof(uint8_t) + BT_UUID_SIZE_16);
		/* Seq type */
		net_buf_add_u8(buf, BT_SDP_UUID16);
		/* Seq value */
		net_buf_add_be16(buf, BT_UUID_16(param->uuid)->val);
		break;
	case BT_UUID_TYPE_32:
		net_buf_add_u8(buf, sizeof(uint8_t) + BT_UUID_SIZE_32);
		net_buf_add_u8(buf, BT_SDP_UUID32);
		net_buf_add_be32(buf, BT_UUID_32(param->uuid)->val);
		break;
	case BT_UUID_TYPE_128:
		net_buf_add_u8(buf, sizeof(uint8_t) + BT_UUID_SIZE_128);
		net_buf_add_u8(buf, BT_SDP_UUID128);
		sys_memcpy_swap(uuid128, BT_UUID_128(param->uuid)->val, sizeof(uuid128));
		net_buf_add_mem(buf, uuid128, sizeof(uuid128));
		break;
	default:
		LOG_ERR("Unknown UUID type %u", param->uuid->type);
		net_buf_unref(buf);
		return -EINVAL;
	}

	/* Set attribute max bytes count to be returned from server */
	net_buf_add_be16(buf, len);

	/* Check the tailroom of the buffer */
	ids_len = sdp_client_get_attribute_id_list_len(param->ids);
	if (sdp_client_get_total_len(session, ids_len) > net_buf_tailroom(buf)) {
		LOG_ERR("No space to add attribute ID");
		net_buf_unref(buf);
		return -ENOMEM;
	}

	/* Add attribute ID List */
	sdp_client_add_attribute_id(buf, param->ids, ids_len);

	/*
	 * Update and validate PDU ContinuationState. Initial SSA Request has
	 * zero length continuation state since no interaction has place with
	 * server so far, otherwise use the original state taken from remote's
	 * last response PDU that is cached by SDP client context.
	 */
	if (session->cstate.length == 0U) {
		net_buf_add_u8(buf, 0x00);
	} else {
		net_buf_add_u8(buf, session->cstate.length);
		net_buf_add_mem(buf, session->cstate.data,
				session->cstate.length);
	}

	session->tid++;

	return bt_sdp_send(&session->chan.chan, buf, BT_SDP_SVC_SEARCH_ATTR_REQ,
			   session->tid);
}

static void sdp_client_get_pending_req(struct bt_sdp_client *session)
{
	void *node;
	k_spinlock_key_t key;

	key = k_spin_lock(&sdp_client_lock);
	node = k_queue_get(&session->reqs_pending, K_NO_WAIT);
	if (node != NULL) {
		session->param = GET_PARAM(node);
	}
	k_spin_unlock(&sdp_client_lock, key);

	if (node != NULL) {
		bt_conn_unref(session->chan.chan.conn);
	}
}

static int sdp_client_discover(struct bt_sdp_client *session)
{
	int err;

	/*
	 * Select proper user params, if session->param is invalid it means
	 * getting new UUID from top of to be resolved params list. Otherwise
	 * the context is in a middle of partial SDP PDU responses and cached
	 * value from context can be used.
	 */
	if (session->param == NULL) {
		sdp_client_get_pending_req(session);
	}

	if (session->param == NULL) {
		/* No pending requests, disconnect channel */
		return sdp_client_disconnect(session);
	}

	if (session->rec_buf == NULL) {
		session->rec_buf = net_buf_alloc(session->param->pool, K_NO_WAIT);
	}

	if (session->rec_buf == NULL) {
		LOG_WRN("Unable to allocate a receive buffer");

		/* Notify the result */
		sdp_client_req_not_resolved(session->chan.chan.conn, session);
		/* Cleanup current SDP discovery state */
		sdp_client_req_cleanup(session);
		/* Trigger client worker to start the next SDP discovery procedure */
		bt_work_submit(&sdp_client_worker);
		return 0;
	}

	switch (session->param->type) {
	case BT_SDP_DISCOVER_SERVICE_SEARCH:
		err = sdp_client_ss_search(session, session->param);
		break;
	case BT_SDP_DISCOVER_SERVICE_ATTR:
		err = sdp_client_sa_search(session, session->param);
		break;
	case BT_SDP_DISCOVER_SERVICE_SEARCH_ATTR:
		err = sdp_client_ssa_search(session, session->param);
		break;
	default:
		err = -EINVAL;
		break;
	}

	if (err == -ENOBUFS) {
		atomic_set_bit(session->flags, SDP_CLIENT_FLAG_WAIT_FOR_TX_BUF);
		return 0;
	}

	if (err != 0) {
		/* Notify the result */
		sdp_client_req_not_resolved(session->chan.chan.conn, session);
		/* Cleanup current SDP discovery state */
		sdp_client_req_cleanup(session);
		/* Trigger client worker to start the next SDP discovery procedure */
		bt_work_submit(&sdp_client_worker);
	}

	return 0;
}

/* What a request looks for: a record handle shares its storage with the UUID */
static const char *sdp_client_req_str(const struct bt_sdp_discover_params *param)
{
	uint32_t handle;

	if (param->type != BT_SDP_DISCOVER_SERVICE_ATTR) {
		return bt_uuid_str(param->uuid);
	}

	handle = sys_cpu_to_be32(param->handle);

	return bt_hex(&handle, sizeof(handle));
}

static int sdp_client_receive_ss(struct bt_sdp_client *session, struct net_buf *buf)
{
	struct bt_sdp_pdu_cstate *cstate;
	uint16_t current_count;
	uint16_t total_count;
	uint32_t record_len;
	uint32_t received_count;

	/* Check the buffer len for the total_count field */
	if (buf->len < sizeof(total_count)) {
		LOG_ERR("Invalid frame payload length");
		return -EINVAL;
	}

	/* Get total service record count. */
	total_count = net_buf_pull_be16(buf);

	/* Check the buffer len for the current_count field */
	if (buf->len < sizeof(current_count)) {
		LOG_ERR("Invalid frame payload length");
		return -EINVAL;
	}

	/* Get current service record count. */
	current_count = net_buf_pull_be16(buf);
	/* Check valid of current service record count */
	if (current_count > total_count) {
		LOG_ERR("Invalid current service record count");
		return -EINVAL;
	}

	received_count = session->rec_buf->len / SDP_RECORD_HANDLE_SIZE;
	if ((received_count + current_count) > total_count) {
		LOG_ERR("Excess data received");
		return -EINVAL;
	}

	record_len = current_count * SDP_RECORD_HANDLE_SIZE;
	if (record_len >= buf->len) {
		LOG_ERR("Invalid packet");
		return -EINVAL;
	}

	/* Get PDU continuation state */
	cstate = (struct bt_sdp_pdu_cstate *)(buf->data + record_len);

	if (cstate->length > BT_SDP_MAX_PDU_CSTATE_LEN) {
		LOG_ERR("Invalid SDP PDU Continuation State length %u", cstate->length);
		return -EINVAL;
	}

	if ((record_len + SDP_CONT_STATE_LEN_SIZE + cstate->length) > buf->len) {
		LOG_ERR("Invalid payload length");
		return -EINVAL;
	}

	/*
	 * No record found for given UUID. The check catches case when
	 * current response frame has Continuation State shortest and
	 * valid and this is the first response frame as well.
	 */
	if (!current_count && cstate->length == 0U && session->cstate.length == 0U) {
		LOG_WRN("Record for 0x%s not found", sdp_client_req_str(session->param));
		return -EINVAL;
	}

	if (record_len > net_buf_tailroom(session->rec_buf)) {
		LOG_WRN("Not enough room for getting records data");
		return -EINVAL;
	}

	net_buf_add_mem(session->rec_buf, buf->data, record_len);
	net_buf_pull(buf, record_len);

	/* check if current response says there's next portion to be fetched */
	if (cstate->length) {
		/* Cache original Continuation State in context */
		memcpy(&session->cstate, cstate, sizeof(struct bt_sdp_pdu_cstate));

		net_buf_pull(buf, cstate->length + sizeof(cstate->length));

		/*
		 * Request for next portion of attributes data.
		 * All failure case are handled internally in the function.
		 * Ignore the return value.
		 */
		(void)sdp_client_discover(session);

		return 0;
	}

	net_buf_pull(buf, sizeof(cstate->length));

	LOG_DBG("0x%s resolved", sdp_client_req_str(session->param));
	sdp_client_notify_result(session->chan.chan.conn, session, UUID_RESOLVED);
	/* Get next UUID and start resolving it */
	sdp_client_params_iterator(session);

	return 0;
}

static int sdp_client_receive_ssa_sa(struct bt_sdp_client *session, struct net_buf *buf)
{
	struct bt_sdp_pdu_cstate *cstate;
	uint16_t frame_len;
	uint16_t total;
	uint16_t removed;
	int err;

	/* Check the buffer len for the frame_len field */
	if (buf->len < sizeof(frame_len)) {
		LOG_ERR("Invalid frame payload length");
		return -EINVAL;
	}

	/* Get number of attributes in this frame. */
	frame_len = net_buf_pull_be16(buf);
	/* Check valid buf len for attribute list and cont state */
	if (buf->len < frame_len + SDP_CONT_STATE_LEN_SIZE) {
		LOG_ERR("Invalid frame payload length");
		return -EINVAL;
	}
	/* Check valid range of attributes length */
	if ((session->cstate.length == 0) && (frame_len < 2)) {
		LOG_ERR("Invalid attributes data length");
		return -EINVAL;
	}

	/* Get PDU continuation state */
	cstate = (struct bt_sdp_pdu_cstate *)(buf->data + frame_len);

	if (cstate->length > BT_SDP_MAX_PDU_CSTATE_LEN) {
		LOG_ERR("Invalid SDP PDU Continuation State length %u", cstate->length);
		return -EINVAL;
	}

	if ((frame_len + SDP_CONT_STATE_LEN_SIZE + cstate->length) > buf->len) {
		LOG_ERR("Invalid frame payload length");
		return -EINVAL;
	}

	/* No more data found for given UUID and Continuation State length is not zero.
	 * It means the remaining tailroom of the RX buffer is not enough to store the data.
	 * Try to notify the received data, and request the next portion of data by sending a
	 * continuation request.
	 */
	if (frame_len == 0 && cstate->length != 0) {
		/* Notify current received data */
		err = sdp_client_ssa_sa_notify(session->chan.chan.conn, session);
		if (err != 0) {
			LOG_ERR("Failed to notify received data: %d", err);
			return err;
		}
	}

	/*
	 * No record found for given UUID. The check catches case when
	 * current response frame has Continuation State shortest and
	 * valid and this is the first response frame as well.
	 */
	if (frame_len == 2U && cstate->length == 0U && session->cstate.length == 0U) {
		LOG_WRN("Record for 0x%s not found", sdp_client_req_str(session->param));
		return -EINVAL;
	}

	/* Get total value of all attributes to be collected */
	err = sdp_client_get_total(session, buf, &total, &removed);
	if (err != 0) {
		LOG_ERR("Failed to get total value: %d", err);
		return err;
	}

	if (frame_len < removed) {
		LOG_ERR("Invalid frame length");
		return -EINVAL;
	}

	frame_len -= removed;

	/*
	 * If total is not 0, there are two valid cases,
	 * Case 1, the continuation state length is 0, the frame_len should equal total,
	 * Case 2, the continuation state length is not 0, it means there are more data will be
	 * received. So the frame_len is less than total.
	 */
	if (total && (frame_len > total)) {
		LOG_ERR("Invalid attribute lists");
		return -EINVAL;
	}

	if (session->cstate.length == 0U) {
		session->total_len = total;
	}

	session->recv_len += frame_len;

	if (frame_len > net_buf_tailroom(session->rec_buf)) {
		LOG_WRN("Not enough room for getting records data");
		return -EINVAL;
	}

	net_buf_add_mem(session->rec_buf, buf->data, frame_len);
	net_buf_pull(buf, frame_len);

	/* check if current response says there's next portion to be fetched */
	if (cstate->length) {
		/* Cache original Continuation State in context */
		memcpy(&session->cstate, cstate, sizeof(struct bt_sdp_pdu_cstate));

		net_buf_pull(buf, cstate->length + sizeof(cstate->length));

		/*
		 * Request for next portion of attributes data.
		 * All failure case are handled internally in the function.
		 * Ignore the return value.
		 */
		(void)sdp_client_discover(session);

		return 0;
	}

	if (session->total_len && (session->recv_len != session->total_len)) {
		LOG_WRN("The received len %d is mismatched with total len %d", session->recv_len,
			session->total_len);
		return -EINVAL;
	}

	net_buf_pull(buf, sizeof(cstate->length));

	LOG_DBG("0x%s resolved", sdp_client_req_str(session->param));
	sdp_client_notify_result(session->chan.chan.conn, session, UUID_RESOLVED);
	/* Get next UUID and start resolving it */
	sdp_client_params_iterator(session);

	return 0;
}

static int sdp_client_receive(struct bt_l2cap_chan *chan, struct net_buf *buf)
{
	struct bt_sdp_client *session = SDP_CLIENT_CHAN(chan);
	struct bt_sdp_hdr *hdr;
	uint16_t len, tid;
	int err = -EINVAL;

	LOG_DBG("session %p buf %p", session, buf);

	if (buf->len < sizeof(*hdr)) {
		LOG_ERR("Too small SDP PDU");
		return 0;
	}

	hdr = net_buf_pull_mem(buf, sizeof(*hdr));
	len = sys_be16_to_cpu(hdr->param_len);
	tid = sys_be16_to_cpu(hdr->tid);

	LOG_DBG("SDP PDU tid %u len %u", tid, len);

	if (buf->len != len) {
		LOG_ERR("SDP PDU length mismatch (%u != %u)", buf->len, len);
		return 0;
	}

	if (tid != session->tid) {
		LOG_ERR("Mismatch transaction ID value in SDP PDU");
		return 0;
	}

	if (session->param == NULL) {
		LOG_WRN("No request in progress");
		return 0;
	}

	switch (hdr->op_code) {
	case BT_SDP_SVC_SEARCH_RSP:
		err = sdp_client_receive_ss(session, buf);
		break;
	case BT_SDP_SVC_ATTR_RSP:
	case BT_SDP_SVC_SEARCH_ATTR_RSP:
		err = sdp_client_receive_ssa_sa(session, buf);
		break;
	case BT_SDP_ERROR_RSP:
		LOG_INF("Invalid SDP request");
		break;
	default:
		LOG_DBG("PDU 0x%0x response not handled", hdr->op_code);
		break;
	}

	if (err < 0) {
		sdp_client_req_not_resolved(session->chan.chan.conn, session);
		sdp_client_params_iterator(session);
	}

	return 0;
}

static void sdp_client_connected(struct bt_l2cap_chan *chan)
{
	struct bt_sdp_client *session = SDP_CLIENT_CHAN(chan);

	LOG_DBG("session %p chan %p connected", session, chan);

	session->state = SDP_CLIENT_CONNECTED;

	sdp_client_discover(session);
}

static void sdp_client_disconnected(struct bt_l2cap_chan *chan)
{
	struct bt_sdp_client *session = SDP_CLIENT_CHAN(chan);

	LOG_DBG("session %p chan %p disconnected", session, chan);

	/* The channel was for the first pending request. Connecting again for it could fail the
	 * same way, without end.
	 */
	if (session->state == SDP_CLIENT_CONNECTING) {
		sdp_client_get_pending_req(session);
	}

	sdp_client_req_not_resolved(chan->conn, session);
	sdp_client_cleanup(session);

	/* Check if there is any pending request in fifo */
	bt_work_submit(&sdp_client_worker);
}

static int sdp_client_chan_connect(struct bt_conn *conn, struct bt_sdp_client *session)
{
	return bt_l2cap_br_chan_connect(conn, &session->chan.chan, SDP_PSM);
}

static int sdp_client_new_session(struct bt_conn *conn, struct bt_sdp_client *session)
{
	int err;
	static const struct bt_l2cap_chan_ops sdp_client_chan_ops = {
		.connected = sdp_client_connected,
		.disconnected = sdp_client_disconnected,
		.recv = sdp_client_receive,
	};

	session->chan.chan.ops = &sdp_client_chan_ops;
	session->chan.rx.mtu = SDP_CLIENT_MTU;

	err = sdp_client_chan_connect(conn, session);
	if (err != 0) {
		LOG_ERR("Cannot connect %d", err);
		return err;
	}

	session->state = SDP_CLIENT_CONNECTING;
	return err;
}

int bt_sdp_discover(struct bt_conn *conn, struct bt_sdp_discover_params *params)
{
	struct bt_sdp_client *session;
	struct bt_conn *acl;
	size_t index;
	size_t ids_len;

	if (conn == NULL || conn->state != BT_CONN_CONNECTED ||
	    !bt_conn_is_type(conn, BT_CONN_TYPE_BR)) {
		return -ENOTCONN;
	}

	if (params == NULL || params->uuid == NULL || params->func == NULL ||
	    params->pool == NULL ||
	    (params->ids != NULL && params->ids->count != 0 && params->ids->ranges == NULL)) {
		LOG_WRN("Invalid user params");
		return -EINVAL;
	}

	if (params->ids != NULL) {
		for (index = 0; index < params->ids->count; index++) {
			struct bt_sdp_attribute_id_range *range;

			range = &params->ids->ranges[index];
			if (range->beginning <= range->ending) {
				continue;
			}

			LOG_WRN("Invalid range %u > %u", range->beginning, range->ending);
			return -EINVAL;
		}
	}

	ids_len = sdp_client_get_attribute_id_list_len(params->ids);
	if (sdp_client_get_attribute_id_list_hdr_len(ids_len) + ids_len >
	    SDP_CLIENT_ATTR_ID_LIST_MAX_LEN) {
		LOG_WRN("Attribute ID list of %zu bytes does not fit in a request PDU", ids_len);
		return -EINVAL;
	}

	acl = bt_conn_ref(conn);
	if (acl == NULL) {
		LOG_ERR("Invalid connection");
		return -ENOTCONN;
	}

	index = (size_t)bt_conn_index(acl);
	__ASSERT(index < ARRAY_SIZE(bt_sdp_client_pool), "ACL CONN index is out of bounds");

	session = &bt_sdp_client_pool[index];

	k_queue_append(&session->reqs_pending, &params->_node);

	bt_work_submit(&sdp_client_worker);
	return 0;
}

int bt_sdp_discover_cancel(struct bt_conn *conn,
			   struct bt_sdp_discover_params *params)
{
	struct bt_sdp_client *session;
	size_t index;
	k_spinlock_key_t key;
	bool found;

	if (conn == NULL || params == NULL) {
		LOG_WRN("Invalid user params");
		return -EINVAL;
	}

	index = (size_t)bt_conn_index(conn);
	__ASSERT(index < ARRAY_SIZE(bt_sdp_client_pool), "ACL CONN index is out of bounds");

	session = &bt_sdp_client_pool[index];

	key = k_spin_lock(&sdp_client_lock);
	if (session->param == params) {
		/* The request is being resolved: a request PDU is out and its
		 * response may already be under processing, so it is too late
		 * to keep the callback from being called.
		 */
		k_spin_unlock(&sdp_client_lock, key);
		return -EINPROGRESS;
	}

	found = k_queue_remove(&session->reqs_pending, &params->_node);
	k_spin_unlock(&sdp_client_lock, key);

	if (!found) {
		return -ESRCH;
	}

	bt_conn_unref(conn);
	return 0;
}

/* Helper getting length of data determined by DTD for integers */
static int sdp_pass_value_u16(struct bt_sdp_attr_value *value, uint16_t *param)
{
	if (value->type != BT_SDP_ATTR_VALUE_TYPE_UINT) {
		LOG_WRN("Mismatched type %u != %u", value->type, BT_SDP_ATTR_VALUE_TYPE_UINT);
		return -EINVAL;
	}

	switch (value->uint.size) {
	case sizeof(uint8_t):
		*param = value->uint.u8;
		break;
	case sizeof(uint16_t):
		*param = value->uint.u16;
		break;
	default:
		LOG_WRN("Mismatched size %u != %zu", value->uint.size, sizeof(*param));
		return -EINVAL;
	}

	return 0;
}

int bt_sdp_get_proto_param(const struct net_buf *buf, uint16_t proto, uint16_t *param)
{
	struct bt_sdp_attribute attr;
	struct bt_sdp_attr_value value;
	int err;

	if ((buf == NULL) || (param == NULL)) {
		LOG_ERR("Invalid parameter");
		return -EINVAL;
	}

	if ((proto != BT_SDP_PROTO_RFCOMM) && (proto != BT_SDP_PROTO_L2CAP) &&
	    (proto != BT_SDP_PROTO_AVDTP)) {
		LOG_ERR("Invalid protocol specifier");
		return -EINVAL;
	}

	err = bt_sdp_get_attr(buf, BT_SDP_ATTR_PROTO_DESC_LIST, &attr);
	if (err < 0) {
		LOG_WRN("Attribute 0x%04x not found, err %d", BT_SDP_ATTR_PROTO_DESC_LIST, err);
		return err;
	}

	err = bt_sdp_attr_read(&attr, BT_UUID_DECLARE_16(proto), &value);
	if (err < 0) {
		LOG_WRN("Protocol specifier 0x%04x not found, err %d", proto, err);
		return err;
	}

	return sdp_pass_value_u16(&value, param);
}

int bt_sdp_get_addl_proto_param(const struct net_buf *buf, uint16_t proto, uint8_t index,
				uint16_t *param)
{
	struct bt_sdp_attribute attr;
	struct bt_sdp_attr_value value;
	ssize_t count;
	int err;

	if ((buf == NULL) || (param == NULL)) {
		LOG_ERR("Invalid parameter");
		return -EINVAL;
	}

	if ((proto != BT_SDP_PROTO_RFCOMM) && (proto != BT_SDP_PROTO_L2CAP) &&
	    (proto != BT_SDP_PROTO_AVDTP)) {
		LOG_ERR("Invalid protocol specifier");
		return -EINVAL;
	}

	err = bt_sdp_get_attr(buf, BT_SDP_ATTR_ADD_PROTO_DESC_LIST, &attr);
	if (err < 0) {
		LOG_WRN("Attribute 0x%04x not found, err %d", BT_SDP_ATTR_PROTO_DESC_LIST, err);
		return err;
	}

	count = bt_sdp_attr_addl_proto_count(&attr);
	if (count <= 0) {
		LOG_ERR("No attribute value");
		return -EINVAL;
	}

	if (index >= count) {
		LOG_ERR("Index out of range 0 ~ %zd", count - 1);
		return -EINVAL;
	}

	err = bt_sdp_attr_addl_proto_read(&attr, index, BT_UUID_DECLARE_16(proto), &value);
	if (err < 0) {
		LOG_WRN("Protocol specifier 0x%04x not found, err %d", proto, err);
		return err;
	}

	return sdp_pass_value_u16(&value, param);
}

int bt_sdp_get_profile_version(const struct net_buf *buf, uint16_t profile, uint16_t *version)
{
	struct bt_sdp_attribute attr;
	struct bt_sdp_attr_value value;
	int err;

	if ((buf == NULL) || (version == NULL)) {
		LOG_ERR("Invalid parameter");
		return -EINVAL;
	}

	err = bt_sdp_get_attr(buf, BT_SDP_ATTR_PROFILE_DESC_LIST, &attr);
	if (err < 0) {
		LOG_WRN("Attribute 0x%04x not found, err %d", BT_SDP_ATTR_PROFILE_DESC_LIST, err);
		return err;
	}

	err = bt_sdp_attr_read(&attr, BT_UUID_DECLARE_16(profile), &value);
	if (err < 0) {
		LOG_WRN("Profile 0x%04x not found, err %d", profile, err);
		return err;
	}

	return sdp_pass_value_u16(&value, version);
}

int bt_sdp_get_features(const struct net_buf *buf, uint16_t *features)
{
	struct bt_sdp_attribute attr;
	struct bt_sdp_attr_value value;
	int err;

	if ((buf == NULL) || (features == NULL)) {
		LOG_ERR("Invalid parameter");
		return -EINVAL;
	}

	err = bt_sdp_get_attr(buf, BT_SDP_ATTR_SUPPORTED_FEATURES, &attr);
	if (err < 0) {
		LOG_WRN("Attribute 0x%04x not found, err %d", BT_SDP_ATTR_SUPPORTED_FEATURES, err);
		return err;
	}

	err = bt_sdp_attr_read(&attr, NULL, &value);
	if (err < 0) {
		LOG_WRN("Attribute has not value, err %d", err);
		return err;
	}

	return sdp_pass_value_u16(&value, features);
}

int bt_sdp_get_vendor_id(const struct net_buf *buf, uint16_t *vendor_id)
{
	struct bt_sdp_attribute attr;
	struct bt_sdp_attr_value value;
	int err;

	if ((buf == NULL) || (vendor_id == NULL)) {
		LOG_ERR("Invalid parameter");
		return -EINVAL;
	}

	err = bt_sdp_get_attr(buf, BT_SDP_ATTR_VENDOR_ID, &attr);
	if (err < 0) {
		LOG_WRN("Attribute 0x%04x not found, err %d", BT_SDP_ATTR_VENDOR_ID, err);
		return err;
	}

	err = bt_sdp_attr_read(&attr, NULL, &value);
	if (err < 0) {
		LOG_WRN("Attribute has not value, err %d", err);
		return err;
	}

	return sdp_pass_value_u16(&value, vendor_id);
}

int bt_sdp_get_product_id(const struct net_buf *buf, uint16_t *product_id)
{
	struct bt_sdp_attribute attr;
	struct bt_sdp_attr_value value;
	int err;

	if ((buf == NULL) || (product_id == NULL)) {
		LOG_ERR("Invalid parameter");
		return -EINVAL;
	}

	err = bt_sdp_get_attr(buf, BT_SDP_ATTR_PRODUCT_ID, &attr);
	if (err < 0) {
		LOG_WRN("Attribute 0x%04x not found, err %d", BT_SDP_ATTR_PRODUCT_ID, err);
		return err;
	}

	err = bt_sdp_attr_read(&attr, NULL, &value);
	if (err < 0) {
		LOG_WRN("Attribute has not value, err %d", err);
		return err;
	}

	return sdp_pass_value_u16(&value, product_id);
}

static bool sdp_attr_has_len_field(uint8_t type)
{
	switch (type & BT_SDP_TYPE_DESC_MASK) {
	case BT_SDP_TEXT_STR_UNSPEC:
	case BT_SDP_SEQ_UNSPEC:
	case BT_SDP_ALT_UNSPEC:
	case BT_SDP_URL_STR_UNSPEC:
		return true;
	default:
		break;
	}

	return false;
}

static int sdp_attr_pull_len(uint8_t size, struct net_buf_simple *buf, uint32_t *len)
{
	switch (size) {
	case sizeof(uint8_t):
		*len = net_buf_simple_pull_u8(buf);
		break;
	case sizeof(uint16_t):
		*len = net_buf_simple_pull_be16(buf);
		break;
	case sizeof(uint32_t):
		*len = net_buf_simple_pull_be32(buf);
		break;
	default:
		LOG_WRN("Invalid size %u for sequence", size);
		return -EINVAL;
	}

	return 0;
}

static int sdp_attr_get_len(uint8_t type, struct net_buf_simple *buf, uint32_t *len)
{
	if (sdp_attr_has_len_field(type)) {
		int err;
		uint8_t size = BIT((type & BT_SDP_SIZE_DESC_MASK) - BT_SDP_SIZE_INDEX_OFFSET);

		if (buf->len < size) {
			LOG_WRN("Malformed packet");
			return -EBADMSG;
		}

		err = sdp_attr_pull_len(size, buf, len);
		if (err != 0) {
			return err;
		}
	} else {
		*len = BIT(type & BT_SDP_SIZE_DESC_MASK);
	}

	if (buf->len < *len) {
		LOG_WRN("Invalid packet %u < %u", buf->len, *len);
		return -EBADMSG;
	}

	return 0;
}

static int bt_sdp_parse_attribute(struct net_buf_simple *buf, struct bt_sdp_attribute *attr)
{
	uint8_t type;
	uint32_t len;
	int err;
	uint8_t *src;

	if (buf->len < (sizeof(uint8_t) + sizeof(attr->id) + sizeof(type))) {
		LOG_WRN("Malformed packet");
		return -EBADMSG;
	}

	if (net_buf_simple_pull_u8(buf) != BT_SDP_UINT16) {
		LOG_WRN("Invalid attribute");
		return -EINVAL;
	}

	/* Parse attribute ID */
	attr->id = net_buf_simple_pull_be16(buf);

	attr->val.data = buf->data;
	src = buf->data;

	type = net_buf_simple_pull_u8(buf);
	err = sdp_attr_get_len(type, buf, &len);
	if (err != 0) {
		LOG_WRN("Failed to parse attr %u (err %u)", attr->id, err);
		return -EINVAL;
	}

	net_buf_simple_pull(buf, len);

	attr->val.total_size = buf->data - src;
	attr->val.data_size = attr->val.total_size;

	return 0;
}

int bt_sdp_record_parse(const struct net_buf *buf,
			bool (*func)(const struct bt_sdp_attribute *attr, void *user_data),
			void *user_data)
{
	struct net_buf_simple sbuf;
	struct bt_sdp_attribute attr;
	int err = -ENODATA;
	bool stop;

	if ((buf == NULL) || (func == NULL)) {
		return -EINVAL;
	}

	net_buf_simple_init_with_data(&sbuf, buf->data, buf->len);
	while (sbuf.len > 0) {
		err = bt_sdp_parse_attribute(&sbuf, &attr);
		if (err != 0) {
			break;
		}

		stop = !func(&attr, user_data);
		if (stop) {
			break;
		}
	}

	return err;
}

struct bt_sdp_has_attr_data {
	uint16_t attr_id;
	bool found;
};

static bool bt_sdp_has_attr_func(const struct bt_sdp_attribute *attr, void *user_data)
{
	struct bt_sdp_has_attr_data *data;

	data = (struct bt_sdp_has_attr_data *)user_data;
	if (attr->id == data->attr_id) {
		data->found = true;
		return false;
	}

	return true;
}

bool bt_sdp_has_attr(const struct net_buf *buf, uint16_t attr_id)
{
	struct bt_sdp_has_attr_data data;
	int err;

	if (buf == NULL) {
		return false;
	}

	data.attr_id = attr_id;
	data.found = false;

	err = bt_sdp_record_parse(buf, bt_sdp_has_attr_func, &data);
	if (err != 0) {
		return false;
	}

	return data.found;
}

struct bt_sdp_get_attr_data {
	struct bt_sdp_attribute *attr;
	uint16_t attr_id;
	bool found;
};

static bool bt_sdp_get_attr_func(const struct bt_sdp_attribute *attr, void *user_data)
{
	struct bt_sdp_get_attr_data *data;

	data = (struct bt_sdp_get_attr_data *)user_data;

	if (attr->id != data->attr_id) {
		return true;
	}

	*data->attr = *attr;
	data->found = true;
	LOG_DBG("Stop iteration after finding the target attribute");
	return false;
}

int bt_sdp_get_attr(const struct net_buf *buf, uint16_t attr_id, struct bt_sdp_attribute *attr)
{
	struct bt_sdp_get_attr_data data;
	int err;

	if ((buf == NULL) || (attr == NULL)) {
		return -EINVAL;
	}

	data.attr = attr;
	data.attr_id = attr_id;
	data.found = false;

	err = bt_sdp_record_parse(buf, bt_sdp_get_attr_func, &data);
	if (err != 0) {
		return err;
	}

	if (!data.found) {
		LOG_WRN("Attribute %u not found", attr_id);
		return -ENODATA;
	}

	return 0;
}

static bool sdp_attr_is_seq(uint8_t type)
{
	switch (type & BT_SDP_TYPE_DESC_MASK) {
	case BT_SDP_SEQ_UNSPEC:
	case BT_SDP_ALT_UNSPEC:
		return true;
	default:
		break;
	}

	return false;
}

static int sdp_attr_get_uint(uint8_t size, struct net_buf_simple *buf,
			     struct bt_sdp_attr_value_uint *uint)
{
	switch (size) {
	case sizeof(uint8_t):
		uint->u8 = net_buf_simple_pull_u8(buf);
		break;
	case sizeof(uint16_t):
		uint->u16 = net_buf_simple_pull_be16(buf);
		break;
	case sizeof(uint32_t):
		uint->u32 = net_buf_simple_pull_be32(buf);
		break;
	case sizeof(uint64_t):
		uint->u64 = net_buf_simple_pull_be64(buf);
		break;
	case BIT(BT_SDP_UINT128 & BT_SDP_SIZE_DESC_MASK):
		memcpy(uint->u128, net_buf_simple_pull_mem(buf, size), size);
		break;
	default:
		LOG_WRN("Invalid size %u", size);
		return -EINVAL;
	}

	uint->size = size;
	return 0;
}

static int sdp_attr_get_sint(uint8_t size, struct net_buf_simple *buf,
			     struct bt_sdp_attr_value_int *sint)
{
	switch (size) {
	case sizeof(int8_t):
		sint->s8 = (int8_t)net_buf_simple_pull_u8(buf);
		break;
	case sizeof(int16_t):
		sint->s16 = (int16_t)net_buf_simple_pull_be16(buf);
		break;
	case sizeof(int32_t):
		sint->s32 = (int32_t)net_buf_simple_pull_be32(buf);
		break;
	case sizeof(int64_t):
		sint->s64 = (int64_t)net_buf_simple_pull_be64(buf);
		break;
	case BIT(BT_SDP_INT128 & BT_SDP_SIZE_DESC_MASK):
		memcpy(sint->s128, net_buf_simple_pull_mem(buf, size), size);
		break;
	default:
		LOG_WRN("Invalid size %u", size);
		return -EINVAL;
	}

	sint->size = size;
	return 0;
}

union sdp_attr_uuid {
	struct bt_uuid u;
	struct bt_uuid_16 u16;
	struct bt_uuid_32 u32;
	struct bt_uuid_128 u128;
};

static int sdp_attr_get_uuid(uint8_t size, struct net_buf_simple *buf, union sdp_attr_uuid *u)
{
	switch (size) {
	case sizeof(uint16_t):
		u->u.type = BT_UUID_TYPE_16;
		u->u16.val = net_buf_simple_pull_be16(buf);
		break;
	case sizeof(uint32_t):
		u->u.type = BT_UUID_TYPE_32;
		u->u32.val = net_buf_simple_pull_be32(buf);
		break;
	case BT_UUID_SIZE_128:
		u->u.type = BT_UUID_TYPE_128;
		sys_memcpy_swap(u->u128.val, net_buf_simple_pull_mem(buf, size), size);
		break;
	default:
		LOG_WRN("Invalid size %u for sequence", size);
		return -EINVAL;
	}
	return 0;
}

static int sdp_attr_val_parse(uint8_t type, uint32_t len, struct net_buf_simple *buf,
			      struct bt_sdp_attr_value_pair *pair, union sdp_attr_uuid *u,
			      struct bt_sdp_attr_value *v)
{
	int err = 0;

	switch (type & BT_SDP_TYPE_DESC_MASK) {
	case BT_SDP_UINT8:
		v->type = BT_SDP_ATTR_VALUE_TYPE_UINT;
		err = sdp_attr_get_uint(len, buf, &v->uint);
		pair->value = v;
		break;
	case BT_SDP_INT8:
		v->type = BT_SDP_ATTR_VALUE_TYPE_SINT;
		err = sdp_attr_get_sint(len, buf, &v->sint);
		pair->value = v;
		break;
	case BT_SDP_UUID_UNSPEC:
		if (pair->uuid != NULL) {
			LOG_WRN("Unsupported case: ATTR Value is a UUID");
			return -ENOTSUP;
		}
		v->type = BT_SDP_ATTR_VALUE_TYPE_NONE;
		pair->uuid = &u->u;
		err = sdp_attr_get_uuid(len, buf, u);
		break;
	case BT_SDP_BOOL:
		v->type = BT_SDP_ATTR_VALUE_TYPE_BOOL;
		v->value = net_buf_simple_pull_u8(buf) > 0 ? true : false;
		pair->value = v;
		break;
	case BT_SDP_TEXT_STR_UNSPEC:
		v->type = BT_SDP_ATTR_VALUE_TYPE_TEXT;
		v->text.len = len;
		v->text.text = net_buf_simple_pull_mem(buf, len);
		pair->value = v;
		break;
	case BT_SDP_URL_STR_UNSPEC:
		v->type = BT_SDP_ATTR_VALUE_TYPE_URL;
		v->url.len = len;
		v->url.url = net_buf_simple_pull_mem(buf, len);
		pair->value = v;
		break;
	case BT_SDP_DATA_NIL:
		pair->value = NULL;
		break;
	default:
		LOG_WRN("Unsupported type %u", type);
		err = -ENOTSUP;
		break;
	}

	return err;
}

static int sdp_attr_parse(struct net_buf_simple *buf,
			  bool (*func)(const struct bt_sdp_attr_value_pair *value, void *user_data),
			  void *user_data, uint8_t nest_level)
{
	struct bt_sdp_attr_value_pair value;
	union sdp_attr_uuid u;
	struct bt_sdp_attr_value v;
	struct net_buf_simple vbuf;
	uint32_t len;
	int err;
	uint8_t type;

	if (buf->len < sizeof(uint8_t)) {
		return 0;
	}

	type = net_buf_simple_pull_u8(buf);

	err = sdp_attr_get_len(type, buf, &len);
	if (err != 0) {
		return err;
	}

	if (len == 0) {
		LOG_DBG("No valid data found");
		return 0;
	}

	if (nest_level == SDP_DATA_ELEM_NEST_LEVEL_MAX) {
		LOG_WRN("Exceed max nesting level (%u). Ignore ATTR data (len %u)",
			SDP_DATA_ELEM_NEST_LEVEL_MAX, len);
		net_buf_simple_pull_mem(buf, len);
		return 0;
	}

	/* The following is a data ele sequence, so recursively parse */
	if (sdp_attr_is_seq(type) && (buf->len > 0) && sdp_attr_is_seq(buf->data[0])) {
		LOG_DBG("Recursively parse");

		return sdp_attr_parse(buf, func, user_data, nest_level + 1);
	}

	net_buf_simple_init_with_data(&vbuf, net_buf_simple_pull_mem(buf, len), len);

	if (sdp_attr_is_seq(type)) {
		type = net_buf_simple_pull_u8(&vbuf);

		err = sdp_attr_get_len(type, &vbuf, &len);
		if (err != 0) {
			return err;
		}
	}

	while (vbuf.len > 0) {
		memset(&value, 0, sizeof(value));

		err = sdp_attr_val_parse(type, len, &vbuf, &value, &u, &v);
		if (err != 0) {
			return err;
		}

		if ((value.uuid != NULL) && (vbuf.len > 0)) {
			type = vbuf.data[0];

			/* If the next data is also UUID, parse it in the next sequence. */
			if ((type & BT_SDP_TYPE_DESC_MASK) == BT_SDP_UUID_UNSPEC) {
				goto out;
			}

			type = net_buf_simple_pull_u8(&vbuf);

			err = sdp_attr_get_len(type, &vbuf, &len);
			if (err != 0) {
				return err;
			}

			err = sdp_attr_val_parse(type, len, &vbuf, &value, &u, &v);
			if (err != 0) {
				return err;
			}
		}

out:
		if (!func(&value, user_data)) {
			return -ECANCELED;
		}

		if ((vbuf.len > 0) && sdp_attr_is_seq(vbuf.data[0])) {
			LOG_DBG("Recursively parse if the following data is a sequence");

			err = sdp_attr_parse(&vbuf, func, user_data, nest_level + 1);
			if (err != 0) {
				return err;
			}
		}

		if (vbuf.len < sizeof(uint8_t)) {
			break;
		}

		type = net_buf_simple_pull_u8(&vbuf);

		err = sdp_attr_get_len(type, &vbuf, &len);
		if (err != 0) {
			return err;
		}
	}

	return 0;
}

int bt_sdp_attr_value_parse(const struct bt_sdp_attribute *attr,
			    bool (*func)(const struct bt_sdp_attr_value_pair *value,
					 void *user_data),
			    void *user_data)
{
	struct net_buf_simple buf;

	if ((attr == NULL) || (func == NULL) || (attr->val.data_size != attr->val.total_size)) {
		return -EINVAL;
	}

	net_buf_simple_init_with_data(&buf, (uint8_t *)attr->val.data, attr->val.data_size);

	while (buf.len > 0) {
		int err;

		err = sdp_attr_parse(&buf, func, user_data, 1);
		if (err == -ECANCELED) {
			/* Stopped by upper layer */
			return 0;
		}

		if (err != 0) {
			return err;
		}
	}

	return 0;
}

struct bt_sdp_attr_has_uuid_data {
	const struct bt_uuid *uuid;
	bool found;
};

static bool sdp_attr_has_uuid_cb(const struct bt_sdp_attr_value_pair *value, void *user_data)
{
	struct bt_sdp_attr_has_uuid_data *data;

	data = (struct bt_sdp_attr_has_uuid_data *)user_data;
	if (value->uuid == NULL) {
		return true;
	}

	if (bt_uuid_cmp(value->uuid, data->uuid) != 0) {
		return true;
	}

	data->found = true;
	return false;
}

bool bt_sdp_attr_has_uuid(const struct bt_sdp_attribute *attr, const struct bt_uuid *uuid)
{
	struct bt_sdp_attr_has_uuid_data data;
	int err;

	if ((attr == NULL) || (uuid == NULL) || (attr->val.data_size != attr->val.total_size)) {
		return false;
	}

	data.uuid = uuid;
	data.found = false;

	err = bt_sdp_attr_value_parse(attr, sdp_attr_has_uuid_cb, &data);
	if (err != 0) {
		LOG_WRN("Reported error %d", err);
	}
	return data.found;
}

struct bt_sdp_attr_read_data {
	const struct bt_uuid *uuid;
	struct bt_sdp_attr_value *value;
	bool read;
};

static bool sdp_attr_read_cb(const struct bt_sdp_attr_value_pair *value, void *user_data)
{
	struct bt_sdp_attr_read_data *data;

	data = (struct bt_sdp_attr_read_data *)user_data;
	if (data->uuid == NULL) {
		goto found;
	}

	if (value->uuid == NULL) {
		return true;
	}

	if (bt_uuid_cmp(value->uuid, data->uuid) != 0) {
		return true;
	}

found:
	if (value->value == NULL) {
		data->value->type = BT_SDP_ATTR_VALUE_TYPE_NONE;
		data->read = false;
	} else {
		*data->value = *value->value;
		data->read = true;
	}
	return false;
}

int bt_sdp_attr_read(const struct bt_sdp_attribute *attr, const struct bt_uuid *uuid,
		     struct bt_sdp_attr_value *value)
{
	struct bt_sdp_attr_read_data data;
	int err;

	if ((attr == NULL) || (value == NULL) || (attr->val.data_size != attr->val.total_size)) {
		return -EINVAL;
	}

	data.uuid = uuid;
	data.value = value;
	data.read = false;

	err = bt_sdp_attr_value_parse(attr, sdp_attr_read_cb, &data);
	if (err != 0) {
		LOG_WRN("Reported error %d", err);
	}

	if (data.read == true) {
		return 0;
	}

	return -ENOENT;
}

static int bt_sdp_parse_addl_proto(struct net_buf_simple *buf, struct bt_sdp_attribute *attr)
{
	uint8_t type;
	uint32_t len;
	int err;
	uint8_t *src;

	if (!sdp_attr_is_seq(buf->data[0])) {
		LOG_DBG("Invalid protocol sequence");
		return -EINVAL;
	}

	attr->id = BT_SDP_ATTR_PROTO_DESC_LIST;

	attr->val.data = buf->data;
	src = buf->data;

	type = net_buf_simple_pull_u8(buf);
	err = sdp_attr_get_len(type, buf, &len);
	if (err != 0) {
		LOG_WRN("Failed to parse attr %u (err %u)", BT_SDP_ATTR_ADD_PROTO_DESC_LIST, err);
		return -EINVAL;
	}

	net_buf_simple_pull(buf, len);

	attr->val.total_size = buf->data - src;
	attr->val.data_size = attr->val.total_size;

	return 0;
}

static int bt_sdp_attr_addl_proto_pre_parse(struct net_buf_simple *buf)
{
	uint8_t type;
	uint32_t len;
	int err;
	struct net_buf_simple_state state;

	if (buf->len < sizeof(type)) {
		LOG_WRN("No attribute value");
		return -EINVAL;
	}

	if (!sdp_attr_is_seq(buf->data[0])) {
		LOG_DBG("Invalid protocol sequence");
		return -EINVAL;
	}

	net_buf_simple_save(buf, &state);

	type = net_buf_simple_pull_u8(buf);
	err = sdp_attr_get_len(type, buf, &len);
	if (err != 0) {
		LOG_WRN("Failed to parse attr %u (err %u)", BT_SDP_ATTR_ADD_PROTO_DESC_LIST, err);
		return -EINVAL;
	}

	if ((buf->len == 0) || !sdp_attr_is_seq(buf->data[0])) {
		LOG_DBG("Only one protocol descriptor");
		net_buf_simple_restore(buf, &state);
	}

	return 0;
}

int bt_sdp_attr_addl_proto_parse(const struct bt_sdp_attribute *attr,
				 bool (*func)(const struct bt_sdp_attribute *attr, void *user_data),
				 void *user_data)
{
	struct net_buf_simple sbuf;
	struct bt_sdp_attribute sattr;
	int err;
	bool stop;

	if ((attr == NULL) || (func == NULL) || (attr->val.data_size != attr->val.total_size)) {
		return -EINVAL;
	}

	if (attr->id != BT_SDP_ATTR_ADD_PROTO_DESC_LIST) {
		LOG_ERR("Unsupported ATTR ID %u != %u", attr->id, BT_SDP_ATTR_ADD_PROTO_DESC_LIST);
		return -ENOTSUP;
	}

	net_buf_simple_init_with_data(&sbuf, (uint8_t *)attr->val.data, attr->val.data_size);

	err = bt_sdp_attr_addl_proto_pre_parse(&sbuf);
	if (err != 0) {
		return err;
	}

	while (sbuf.len > 0) {
		err = bt_sdp_parse_addl_proto(&sbuf, &sattr);
		if (err != 0) {
			break;
		}

		stop = !func(&sattr, user_data);
		if (stop) {
			break;
		}
	}

	return err;
}

struct bt_sdp_attr_addl_proto_count_data {
	uint16_t count;
};

static bool sdp_attr_addl_proto_count_cb(const struct bt_sdp_attribute *attr, void *user_data)
{
	struct bt_sdp_attr_addl_proto_count_data *data;

	data = (struct bt_sdp_attr_addl_proto_count_data *)user_data;

	data->count++;

	return true;
}

ssize_t bt_sdp_attr_addl_proto_count(const struct bt_sdp_attribute *attr)
{
	struct bt_sdp_attr_addl_proto_count_data data;
	int err;

	if ((attr == NULL) || (attr->val.data_size != attr->val.total_size)) {
		return -EINVAL;
	}

	if (attr->id != BT_SDP_ATTR_ADD_PROTO_DESC_LIST) {
		LOG_ERR("Unsupported ATTR ID %u != %u", attr->id, BT_SDP_ATTR_ADD_PROTO_DESC_LIST);
		return -ENOTSUP;
	}

	data.count = 0;

	err = bt_sdp_attr_addl_proto_parse(attr, sdp_attr_addl_proto_count_cb, &data);
	if (err < 0) {
		return (ssize_t)err;
	}

	return (ssize_t)data.count;
}

struct bt_sdp_attr_addl_proto_read_data {
	const struct bt_uuid *uuid;
	struct bt_sdp_attr_value *value;
	uint16_t target_index;
	uint16_t current_index;
	bool read;
};

static bool bt_sdp_attr_addl_proto_read_cb(const struct bt_sdp_attribute *attr, void *user_data)
{
	struct bt_sdp_attr_addl_proto_read_data *data;
	int err;

	data = (struct bt_sdp_attr_addl_proto_read_data *)user_data;

	if (data->current_index != data->target_index) {
		data->current_index++;
		return true;
	}

	err = bt_sdp_attr_read(attr, data->uuid, data->value);
	if (err == 0) {
		data->read = true;
	}
	return false;
}

int bt_sdp_attr_addl_proto_read(const struct bt_sdp_attribute *attr, uint16_t index,
				const struct bt_uuid *uuid, struct bt_sdp_attr_value *value)
{
	struct bt_sdp_attr_addl_proto_read_data data;
	int err;

	if ((attr == NULL) || (value == NULL) || (attr->val.data_size != attr->val.total_size)) {
		return -EINVAL;
	}

	if (attr->id != BT_SDP_ATTR_ADD_PROTO_DESC_LIST) {
		LOG_ERR("Unsupported ATTR ID %u != %u", attr->id, BT_SDP_ATTR_ADD_PROTO_DESC_LIST);
		return -ENOTSUP;
	}

	data.current_index = 0;
	data.target_index = index;
	data.read = false;
	data.uuid = uuid;
	data.value = value;

	err = bt_sdp_attr_addl_proto_parse(attr, bt_sdp_attr_addl_proto_read_cb, &data);
	if (err != 0) {
		LOG_WRN("Reported error %d", err);
	}

	if (data.read == true) {
		return 0;
	}

	return -ENOENT;
}

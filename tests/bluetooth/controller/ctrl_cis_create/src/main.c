/*
 * Copyright (c) 2022 Demant
 * SPDX-FileCopyrightText: Copyright (c) 2026 Nordic Semiconductor ASA
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/types.h>
#include <zephyr/ztest.h>

#include <zephyr/fff.h>

DEFINE_FFF_GLOBALS;

#include <zephyr/bluetooth/hci.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/slist.h>
#include <zephyr/sys/util.h>
#include "hal/ccm.h"

#include "util/util.h"
#include "util/mem.h"
#include "util/memq.h"
#include "util/dbuf.h"

#include "pdu_df.h"
#include "lll/pdu_vendor.h"
#include "pdu.h"
#include "ll.h"
#include "ll_settings.h"

#include "lll.h"
#include "lll/lll_df_types.h"
#include "lll_conn_iso.h"
#include "lll_conn.h"

#include "ull_tx_queue.h"

#include "isoal.h"
#include "ull_iso_types.h"
#include "ull_conn_types.h"
#include "ull_conn_iso_types.h"
#include "ull_conn_iso_internal.h"
#include "ull_llcp.h"
#include "ull_conn_internal.h"
#include "ull_internal.h"
#include "ull_llcp_internal.h"

#include "helper_pdu.h"
#include "helper_util.h"

#include <zephyr/bluetooth/iso.h>

#define SUB_INTERVAL_MIN 400

static struct ll_conn conn;

static struct ll_conn_iso_group cig_mock = { 0 };
static struct ll_conn_iso_stream cis_mock = { .established = 1, .group = &cig_mock };

/* struct ll_conn_iso_stream *ll_conn_iso_stream_get(uint16_t handle); */
FAKE_VALUE_FUNC(struct ll_conn_iso_stream *, ll_conn_iso_stream_get, uint16_t);

static void cis_create_setup(void *data)
{
	test_setup(&conn);

	RESET_FAKE(ll_conn_iso_stream_get);
}

static bool is_instant_reached(struct ll_conn *llconn, uint16_t instant)
{
	return ((event_counter(llconn) - instant) & 0xFFFF) <= 0x7FFF;
}

#define MAX_xDU 160
static struct pdu_data_llctrl_cis_req remote_cis_req = {
	.cig_id           =   0x01,
	.cis_id           =   0x02,
	.c_phy            =   0x01,
	.p_phy            =   0x01,
	.c_max_sdu_packed =   { MAX_xDU, 0 },
	.p_max_sdu        =   { MAX_xDU, 0 },
	.c_max_pdu        =   MAX_xDU,
	.p_max_pdu        =   MAX_xDU,
	.nse              =   2,
	.p_bn             =   1,
	.c_bn             =   1,
	.c_ft             =   1,
	.p_ft             =   1,
	.iso_interval     =   6,
	.conn_event_count =   12,
	.c_sdu_interval   =   { 0, 0x02, 0}, /* 512 us */
	.p_sdu_interval   =   { 0, 0x02, 0}, /* 512 us */
	.sub_interval     =   { 0x90, 0x01, 0x00}, /* 400 us */
	.cis_offset_min   =   { 0, 0x02, 0}, /* 512 us */
	.cis_offset_max   =   { 0, 0x02, 0}  /* 512 us */
};

static struct pdu_data_llctrl_cis_ind remote_cis_ind = {
	.aa = { 0, 0, 0, 0},
	.cig_sync_delay = { 0, 0, 0},
	.cis_offset = { 0, 0, 0},
	.cis_sync_delay = { 0, 0, 0},
	.conn_event_count = 12
};

static struct pdu_data_llctrl_cis_req local_cis_req = {
	.cig_id           =   0x00,
	.cis_id           =   0x02,
	.c_phy            =   0x01,
	.p_phy            =   0x01,
	.c_max_sdu_packed =   { MAX_xDU, 0 },
	.p_max_sdu        =   { MAX_xDU, 0 },
	.c_max_pdu        =   MAX_xDU,
	.p_max_pdu        =   MAX_xDU,
	.nse              =   2,
	.p_bn             =   1,
	.c_bn             =   1,
	.c_ft             =   1,
	.p_ft             =   1,
	.iso_interval     =   6,
	.conn_event_count =   0,
	.c_sdu_interval   =   { 0, 0, 0},
	.p_sdu_interval   =   { 0, 0, 0},
	.sub_interval     =   { 0, 0, 0},
	.cis_offset_min   =   { 0, 0, 0},
	.cis_offset_max   =   { 0, 0, 0}
};

static struct pdu_data_llctrl_cis_ind local_cis_ind = {
	.aa = { 0, 0, 0, 0},
	.cig_sync_delay = { 0, 0, 0},
	.cis_offset = { 0, 0, 0},
	.cis_sync_delay = { 0, 0, 0},
	.conn_event_count = 0
};

#define ERROR_CODE 0x17
/*
 * Central-initiated CIS Create procedure.
 * Central requests CIS, peripheral Host rejects.
 *
 * +-----+                    +-------+                    +-----+
 * | UT  |                    | LL_S  |                    | LT  |
 * +-----+                    +-------+                    +-----+
 *    |                           |                           |
 *    |                           |   LL_CIS_REQ              |
 *    |                           |<--------------------------|
 *    |                           |                           |
 *    |      LE CIS Request       |                           |
 *    |<--------------------------|                           |
 *    | LE CIS Request            |                           |
 *    | Accept                    |                           |
 *    |-------------------------->|                           |
 *    |                           |                           |
 *    |                           | LL_CIS_RSP                |
 *    |                           |-------------------------->|
 *    |                           |                           |
 *    |                           |   LL_CIS_IND              |
 *    |                           |<--------------------------|
 *    |                           |                           |
 *    ~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~
 *    |                           |                           |
 *    |      LE CIS ESTABLISHED   |                           |
 *    |<--------------------------|                           |
 */
ZTEST(cis_create, test_cc_create_periph_rem_host_accept)
{
	struct node_tx *tx;
	struct node_rx_pdu *ntf;
	struct node_rx_conn_iso_req cis_req = {
		.cig_id = 0x01,
		.cis_handle = 0x00,
		.cis_id = 0x02
	};
	struct pdu_data_llctrl_cis_rsp local_cis_rsp = {
		.cis_offset_max = { 0, 0x02, 0},
		.cis_offset_min = { 0, 0x02, 0},
		.conn_event_count = 12
	};
	struct node_rx_conn_iso_estab cis_estab = {
		.cis_handle = 0x00,
		.status = 0x00
	};

	/* Prepare mocked call to ll_conn_iso_stream_get() */
	ll_conn_iso_stream_get_fake.return_val = &cis_mock;

	/* Role */
	test_set_role(&conn, BT_HCI_ROLE_PERIPHERAL);

	/* Connect */
	ull_cp_state_set(&conn, ULL_CP_CONNECTED);

	/* Prepare */
	event_prepare(&conn);

	/* Rx */
	lt_tx(LL_CIS_REQ, &conn, &remote_cis_req);

	/* Done */
	event_done(&conn);

	/* There should be exactly one host notification */
	ut_rx_node(NODE_CIS_REQUEST, &ntf, &cis_req);
	ut_rx_q_is_empty();

	/* Release Ntf */
	release_ntf(ntf);

	/* Accept request */
	ull_cp_cc_accept(&conn, 0U);

	/* Prepare */
	event_prepare(&conn);

	/* Tx Queue should have one LL Control PDU */
	lt_rx(LL_CIS_RSP, &conn, &tx, &local_cis_rsp);
	lt_rx_q_is_empty(&conn);

	/* Done */
	event_done(&conn);

	/* Prepare */
	event_prepare(&conn);

	/* Release Tx */
	ull_cp_release_tx(&conn, tx);

	/* Rx */
	lt_tx(LL_CIS_IND, &conn, &remote_cis_ind);

	/* Done */
	event_done(&conn);

	/* */
	while (!is_instant_reached(&conn, remote_cis_ind.conn_event_count)) {
		/* Prepare */
		event_prepare(&conn);

		/* Tx Queue should NOT have a LL Control PDU */
		lt_rx_q_is_empty(&conn);

		/* Done */
		event_done(&conn);

		/* There should NOT be a host notification */
		ut_rx_q_is_empty();
	}

	/* Prepare */
	event_prepare(&conn);

	/* Done */
	event_done(&conn);

	/* Emulate CIS becoming established */
	ull_cp_cc_established(&conn, 0);

	/* Prepare */
	event_prepare(&conn);

	/* Tx Queue should NOT have a LL Control PDU */
	lt_rx_q_is_empty(&conn);

	/* Done */
	event_done(&conn);

	/* Prepare */
	event_prepare(&conn);

	/* There should be exactly one host notification */
	ut_rx_node(NODE_CIS_ESTABLISHED, &ntf, &cis_estab);
	ut_rx_q_is_empty();

	/* Done */
	event_done(&conn);

	/* NODE_CIS_ESTABLISHED carry extra information in header rx footer param field */
	zassert_equal_ptr(ntf->rx_ftr.param, &cis_mock);

	zassert_equal(llcp_ctx_buffers_free(), test_ctx_buffers_cnt(),
		      "Free CTX buffers %d", llcp_ctx_buffers_free());
}

/*
 * Central-initiated CIS Create procedure.
 * Central requests CIS, peripheral Host rejects.
 *
 * +-----+                    +-------+                    +-----+
 * | UT  |                    | LL_S  |                    | LT  |
 * +-----+                    +-------+                    +-----+
 *    |                           |                           |
 *    |                           |   LL_CIS_REQ              |
 *    |                           |<--------------------------|
 *    |                           |                           |
 *    |      LE CIS Request       |                           |
 *    |<--------------------------|                           |
 *    | LE CIS Request            |                           |
 *    | Decline                   |                           |
 *    |-------------------------->|                           |
 *    |                           |                           |
 *    |                           | LL_REJECT_EXT_IND         |
 *    |                           |-------------------------->|
 *    |                           |                           |
 */
ZTEST(cis_create, test_cc_create_periph_rem_host_reject)
{
	struct node_tx *tx;
	struct node_rx_pdu *ntf;
	struct node_rx_conn_iso_req cis_req = {
		.cig_id = 0x01,
		.cis_handle = 0x00,
		.cis_id = 0x02
	};
	struct pdu_data_llctrl_reject_ext_ind local_reject = {
		.error_code = ERROR_CODE,
		.reject_opcode = PDU_DATA_LLCTRL_TYPE_CIS_REQ
	};

	/* Role */
	test_set_role(&conn, BT_HCI_ROLE_PERIPHERAL);

	/* Connect */
	ull_cp_state_set(&conn, ULL_CP_CONNECTED);

	/* Prepare */
	event_prepare(&conn);

	/* Rx */
	lt_tx(LL_CIS_REQ, &conn, &remote_cis_req);

	/* Done */
	event_done(&conn);

	/* There should be exactly one host notification */
	ut_rx_node(NODE_CIS_REQUEST, &ntf, &cis_req);
	ut_rx_q_is_empty();

	/* Release Ntf */
	release_ntf(ntf);

	/* Decline request */
	ull_cp_cc_reject(&conn, ERROR_CODE);

	/* Prepare */
	event_prepare(&conn);

	/* Tx Queue should have one LL Control PDU */
	lt_rx(LL_REJECT_EXT_IND, &conn, &tx, &local_reject);
	lt_rx_q_is_empty(&conn);

	/* Done */
	event_done(&conn);

	zassert_equal(llcp_ctx_buffers_free(), test_ctx_buffers_cnt(),
		      "Free CTX buffers %d", llcp_ctx_buffers_free());
}

/*
 * Central-initiated CIS Create procedure.
 * Central requests CIS, ask peripheral host peripheral Host fails to reply
 *
 * +-----+                    +-------+                    +-----+
 * | UT  |                    | LL_S  |                    | LT  |
 * +-----+                    +-------+                    +-----+
 *    |                           |                           |
 *    |                           |   LL_CIS_REQ              |
 *    |                           |<--------------------------|
 *    |                           |                           |
 *    |      LE CIS Request       |                           |
 *    |<--------------------------|                           |
 *    |                           |                           |
 *
 *
 *			Let time pass ......
 *
 *
 *    |                           |                           |
 *    |                           | LL_REJECT_EXT_IND (to)    |
 *    |                           |-------------------------->|
 *    |                           |                           |
 */
ZTEST(cis_create, test_cc_create_periph_rem_host_accept_to)
{
	struct ll_conn_iso_stream reused_cis = { .group = &cig_mock };
	memq_link_t *reserved_link;
	struct node_tx *tx;
	struct node_rx_pdu *ntf;
	struct node_rx_conn_iso_req cis_req = {
		.cig_id = 0x01,
		.cis_handle = 0x00,
		.cis_id = 0x02
	};
	struct pdu_data_llctrl_reject_ext_ind local_reject = {
		.error_code = BT_HCI_ERR_CONN_ACCEPT_TIMEOUT,
		.reject_opcode = PDU_DATA_LLCTRL_TYPE_CIS_REQ
	};
	struct node_rx_conn_iso_estab cis_estab = {
		.cis_handle = 0x00,
		.status = BT_HCI_ERR_CONN_ACCEPT_TIMEOUT
	};

	/* Role */
	test_set_role(&conn, BT_HCI_ROLE_PERIPHERAL);

	/* Connect */
	ull_cp_state_set(&conn, ULL_CP_CONNECTED);

	/* Prepare */
	event_prepare(&conn);

	/* Rx */
	lt_tx(LL_CIS_REQ, &conn, &remote_cis_req);

	/* Done */
	event_done(&conn);

	/* There should be exactly one host notification */
	ut_rx_node(NODE_CIS_REQUEST, &ntf, &cis_req);
	ut_rx_q_is_empty();

	/* Release Ntf */
	release_ntf(ntf);

	/* Emulate that time passes real fast re. timeout */
	conn.connect_accept_to = 0;

	/* Prepare */
	event_prepare(&conn);

	/* Done */
	event_done(&conn);

	/* Prepare */
	event_prepare(&conn);

	/* Tx Queue should now have one LL Control PDU */
	lt_rx(LL_REJECT_EXT_IND, &conn, &tx, &local_reject);
	lt_rx_q_is_empty(&conn);

	/* Done */
	event_done(&conn);

	/* There should be exactly one host notification */
	ut_rx_node(NODE_CIS_ESTABLISHED, &ntf, &cis_estab);
	ut_rx_q_is_empty();

	/* A delayed peripheral notification must not release a reused slot's reservation. */
	reserved_link = ll_rx_link_alloc();
	zassert_not_null(reserved_link);
	reused_cis.node_rx_estab.rx.hdr.link = reserved_link;
	ntf->rx_ftr.param = &reused_cis;
	release_ntf(ntf);
	zassert_equal_ptr(reused_cis.node_rx_estab.rx.hdr.link, reserved_link);
	ll_rx_link_release(reserved_link);

	zassert_equal(llcp_ctx_buffers_free(), test_ctx_buffers_cnt(),
		      "Free CTX buffers %d", llcp_ctx_buffers_free());
}

/*
 * Central-initiated CIS Create procedure.
 * Central requests CIS w. invalid PHY param, peripheral Host rejects.
 *
 * +-----+          +-------+                       +-----+
 * | UT  |          | LL_S  |                       | LT  |
 * +-----+          +-------+                       +-----+
 *    |                 |                               |
 *    |                 |  LL_CIS_REQ  (w. invalid PHY) |
 *    |                 |<------------------------------|
 *    |                 |                               |
 *    |                 |                               |
 *    |                 |                               |
 *    |                 |                               |
 *    |                 |                               |
 *    |                 |                               |
 *    |                 | LL_REJECT_EXT_IND             |
 *    |                 |------------------------------>|
 *    |                 |                               |
 */
ZTEST(cis_create, test_cc_create_periph_rem_invalid_phy)
{
	static struct pdu_data_llctrl_cis_req remote_cis_req_invalid_phy = {
		.cig_id           =   0x01,
		.cis_id           =   0x02,
		.c_phy            =   0x03,
		.p_phy            =   0x01,
		.c_max_sdu_packed =   { MAX_xDU, 0 },
		.p_max_sdu        =   { MAX_xDU, 0 },
		.c_max_pdu        =   MAX_xDU,
		.p_max_pdu        =   MAX_xDU,
		.nse              =   2,
		.p_bn             =   1,
		.c_bn             =   1,
		.c_ft             =   1,
		.p_ft             =   1,
		.iso_interval     =   6,
		.conn_event_count =   12,
		.c_sdu_interval   =   { 0, 0, 0},
		.p_sdu_interval   =   { 0, 0, 0},
		.sub_interval     =   { 0, 0, 0},
		.cis_offset_min   =   { 0, 0, 0},
		.cis_offset_max   =   { 0, 0, 0}
	};
	struct node_tx *tx;
	struct pdu_data_llctrl_reject_ext_ind local_reject = {
		.error_code = BT_HCI_ERR_UNSUPP_FEATURE_PARAM_VAL,
		.reject_opcode = PDU_DATA_LLCTRL_TYPE_CIS_REQ
	};

	/* Role */
	test_set_role(&conn, BT_HCI_ROLE_PERIPHERAL);

	/* Connect */
	ull_cp_state_set(&conn, ULL_CP_CONNECTED);

	/* Prepare */
	event_prepare(&conn);

	/* Rx */
	lt_tx(LL_CIS_REQ, &conn, &remote_cis_req_invalid_phy);

	/* Done */
	event_done(&conn);

	/* Prepare */
	event_prepare(&conn);

	/* Tx Queue should have one LL Control PDU */
	lt_rx(LL_REJECT_EXT_IND, &conn, &tx, &local_reject);
	lt_rx_q_is_empty(&conn);

	/* Done */
	event_done(&conn);

	zassert_equal(llcp_ctx_buffers_free(), test_ctx_buffers_cnt(),
		      "Free CTX buffers %d", llcp_ctx_buffers_free());
}

static void rx_remote_cis_req_invalid_param(struct pdu_data_llctrl_cis_req *req)
{
	struct node_tx *tx;
	struct pdu_data_llctrl_reject_ext_ind local_reject = {
		.error_code = BT_HCI_ERR_INVALID_LL_PARAM,
		.reject_opcode = PDU_DATA_LLCTRL_TYPE_CIS_REQ
	};

	test_setup(&conn);

	/* Role */
	test_set_role(&conn, BT_HCI_ROLE_PERIPHERAL);

	/* Connect */
	ull_cp_state_set(&conn, ULL_CP_CONNECTED);

	/* Prepare */
	event_prepare(&conn);

	/* Rx */
	lt_tx(LL_CIS_REQ, &conn, req);

	/* Done */
	event_done(&conn);

	/* Prepare */
	event_prepare(&conn);

	/* Tx Queue should have one LL Control PDU */
	lt_rx(LL_REJECT_EXT_IND, &conn, &tx, &local_reject);
	lt_rx_q_is_empty(&conn);

	/* Done */
	event_done(&conn);

	zassert_equal(llcp_ctx_buffers_free(), test_ctx_buffers_cnt(),
		      "Free CTX buffers %d", llcp_ctx_buffers_free());
}

/*
 * Central-initiated CIS Create procedure.
 * Central requests CIS w. invalid param, peripheral Host rejects.
 *
 * +-----+          +-------+                       +-----+
 * | UT  |          | LL_S  |                       | LT  |
 * +-----+          +-------+                       +-----+
 *    |                 |                               |
 *    |                 |   LL_CIS_REQ  (invalid param) |
 *    |                 |<------------------------------|
 *    |                 |                               |
 *    |                 |                               |
 *    |                 |                               |
 *    |                 |                               |
 *    |                 |                               |
 *    |                 |                               |
 *    |                 | LL_REJECT_EXT_IND             |
 *    |                 |------------------------------>|
 *    |                 |                               |
 */
ZTEST(cis_create, test_cc_create_periph_rem_invalid_param)
{
	struct pdu_data_llctrl_cis_req remote_cis_req_invalid_param = remote_cis_req;

	/* Rx with c_sdu_interval < 255 */
	sys_put_le24(BT_HCI_ISO_SDU_INTERVAL_MIN-1, remote_cis_req_invalid_param.c_sdu_interval);
	rx_remote_cis_req_invalid_param(&remote_cis_req_invalid_param);

	/* Restore to valid params */
	remote_cis_req_invalid_param = remote_cis_req;

	/* Rx with p_sdu_interval < 255 */
	sys_put_le24(BT_HCI_ISO_SDU_INTERVAL_MIN-1, remote_cis_req_invalid_param.p_sdu_interval);
	rx_remote_cis_req_invalid_param(&remote_cis_req_invalid_param);

	/* Restore to valid params */
	remote_cis_req_invalid_param = remote_cis_req;

	/* Rx with c_max_pdu > 251 */
	remote_cis_req_invalid_param.c_max_pdu = sys_cpu_to_le16(BT_ISO_PDU_MAX + 1);
	rx_remote_cis_req_invalid_param(&remote_cis_req_invalid_param);

	/* Restore to valid params */
	remote_cis_req_invalid_param = remote_cis_req;

	/* Rx with p_max_pdu > 251 */
	remote_cis_req_invalid_param.p_max_pdu = sys_cpu_to_le16(BT_ISO_PDU_MAX + 1);
	rx_remote_cis_req_invalid_param(&remote_cis_req_invalid_param);

	/* Restore to valid params */
	remote_cis_req_invalid_param = remote_cis_req;

	/* Rx with nse == 0 */
	remote_cis_req_invalid_param.nse = 0;
	rx_remote_cis_req_invalid_param(&remote_cis_req_invalid_param);

	/* Restore to valid params */
	remote_cis_req_invalid_param = remote_cis_req;

	/* Rx with nse > 31 */
	remote_cis_req_invalid_param.nse = BT_ISO_NSE_MAX + 1;
	rx_remote_cis_req_invalid_param(&remote_cis_req_invalid_param);

	/* Restore to valid params */
	remote_cis_req_invalid_param = remote_cis_req;

	/* Rx with sub_interval > 0 && nse == 1 */
	remote_cis_req_invalid_param.nse = 1;
	rx_remote_cis_req_invalid_param(&remote_cis_req_invalid_param);

	/* Restore to valid params */
	remote_cis_req_invalid_param = remote_cis_req;

	/* Rx with sub_interval < 400 && nse > 1 */
	sys_put_le24(SUB_INTERVAL_MIN - 1, remote_cis_req_invalid_param.sub_interval);
	rx_remote_cis_req_invalid_param(&remote_cis_req_invalid_param);

	/* Restore to valid params */
	remote_cis_req_invalid_param = remote_cis_req;

	/* Rx with sub_interval >= iso_interval */
	sys_put_le24(sys_le16_to_cpu(remote_cis_req_invalid_param.iso_interval) * CONN_INT_UNIT_US,
				     remote_cis_req_invalid_param.sub_interval);
	rx_remote_cis_req_invalid_param(&remote_cis_req_invalid_param);

	/* Restore to valid params */
	remote_cis_req_invalid_param = remote_cis_req;


	/* Rx with c_bn == 0 && c_max_pdu > 0 */
	remote_cis_req_invalid_param.c_bn = 0;
	rx_remote_cis_req_invalid_param(&remote_cis_req_invalid_param);

	/* Restore to valid params */
	remote_cis_req_invalid_param = remote_cis_req;

	/* Rx with p_bn == 0 && p_max_pdu > 0 */
	remote_cis_req_invalid_param.p_bn = 0;
	rx_remote_cis_req_invalid_param(&remote_cis_req_invalid_param);

	/* Restore to valid params */
	remote_cis_req_invalid_param = remote_cis_req;

	/* Rx with c_ft == 0 */
	remote_cis_req_invalid_param.c_ft = 0;
	rx_remote_cis_req_invalid_param(&remote_cis_req_invalid_param);

	/* Restore to valid params */
	remote_cis_req_invalid_param = remote_cis_req;

	/* Rx with p_ft == 0 */
	remote_cis_req_invalid_param.p_ft = 0;
	rx_remote_cis_req_invalid_param(&remote_cis_req_invalid_param);

	/* Restore to valid params */
	remote_cis_req_invalid_param = remote_cis_req;

	/* Rx with iso_interval < 4 */
	remote_cis_req_invalid_param.iso_interval = sys_cpu_to_le16(BT_HCI_ISO_INTERVAL_MIN - 1);
	rx_remote_cis_req_invalid_param(&remote_cis_req_invalid_param);

	/* Restore to valid params */
	remote_cis_req_invalid_param = remote_cis_req;

	/* Rx with iso_interval > 3200 */
	remote_cis_req_invalid_param.iso_interval = sys_cpu_to_le16(BT_HCI_ISO_INTERVAL_MAX + 1);
	rx_remote_cis_req_invalid_param(&remote_cis_req_invalid_param);

	/* Restore to valid params */
	remote_cis_req_invalid_param = remote_cis_req;

	/* Rx with cis_offset_min < 500 */
	sys_put_le24(PDU_CIS_OFFSET_MIN_US - 1, remote_cis_req_invalid_param.cis_offset_min);
	rx_remote_cis_req_invalid_param(&remote_cis_req_invalid_param);

	/* Restore to valid params */
	remote_cis_req_invalid_param = remote_cis_req;

	/* Rx with cis_offset_max < cis_offset_min */
	sys_put_le24(0x01FF, remote_cis_req_invalid_param.cis_offset_max);
	rx_remote_cis_req_invalid_param(&remote_cis_req_invalid_param);

	/* Restore to valid params */
	remote_cis_req_invalid_param = remote_cis_req;

	/* Rx with cis_offset_max >= conn_interval */
	sys_put_le24(conn.lll.interval * CONN_INT_UNIT_US,
		     remote_cis_req_invalid_param.cis_offset_max);
	rx_remote_cis_req_invalid_param(&remote_cis_req_invalid_param);
}

/*
 * Central-initiated CIS Create procedure.
 * Host requests CIS, LL replies with 'remote feature unsupported'
 *
 * +-----+                    +-------+                    +-----+
 * | UT  |                    | LL_C  |                    | LT  |
 * +-----+                    +-------+                    +-----+
 *    |                           |                           |
 *    | LE CIS Create             |                           |
 *    |-------------------------->|                           |
 *    |                           |                           |
 *    |                           | (FEAT unsupported)        |
 *    |                           |                           |
 *    |                           |                           |
 *    |    LE CIS ESTABLISHED     |                           |
 *    |    (rem feat unsupported) |                           |
 *    |<--------------------------|                           |
 */
ZTEST(cis_create, test_cc_create_central_rem_unsupported)
{
	struct ll_conn_iso_stream *cis;
	struct node_rx_pdu *ntf;
	uint8_t err;

	struct node_rx_conn_iso_estab cis_estab = {
		.cis_handle = 0x00,
		.status = BT_HCI_ERR_UNSUPP_REMOTE_FEATURE
	};

	/* Prepare mocked call to ll_conn_iso_stream_get() */
	ll_conn_iso_stream_get_fake.return_val = &cis_mock;

	/* Role */
	test_set_role(&conn, BT_HCI_ROLE_CENTRAL);

	/* Connect */
	ull_cp_state_set(&conn, ULL_CP_CONNECTED);
	conn.llcp.fex.valid = 1;

	cis = ll_conn_iso_stream_get(LL_CIS_HANDLE_BASE);
	cis->lll.acl_handle = conn.lll.handle;

	err = ull_cp_cis_create(&conn, cis);
	zassert_equal(err, BT_HCI_ERR_SUCCESS);

	/* Prepare */
	event_prepare(&conn);

	/* Done */
	event_done(&conn);

	/* Prepare */
	event_prepare(&conn);

	/* There should be exactly one host notification
	 * with status BT_HCI_ERR_UNSUPP_REMOTE_FEATURE
	 */
	ut_rx_node(NODE_CIS_ESTABLISHED, &ntf, &cis_estab);
	ut_rx_q_is_empty();

	/* Done */
	event_done(&conn);

	zassert_equal(llcp_ctx_buffers_free(), test_ctx_buffers_cnt(),
		      "Free CTX buffers %d", llcp_ctx_buffers_free());
}

/*
 * Central-initiated CIS Create procedure.
 * Central requests CIS, peripheral accepts
 *
 * +-----+                    +-------+                    +-----+
 * | UT  |                    | LL_C  |                    | LT  |
 * +-----+                    +-------+                    +-----+
 *    |                           |                           |
 *    | LE CIS Create             |                           |
 *    |-------------------------->|                           |
 *    |                           |   LL_CIS_REQ              |
 *    |                           |-------------------------->|
 *    |                           |                           |
 *    |                           | LL_CIS_RSP                |
 *    |                           |<--------------------------|
 *    |                           |                           |
 *    |                           |                           |
 *    |                           |   LL_CIS_IND              |
 *    |                           |-------------------------->|
 *    |                           |                           |
 *    |                           |                           |
 *    |                           |                           |
 *    |                           |                           |
 *    ~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~
 *    |                           |                           |
 *    |      LE CIS ESTABLISHED   |                           |
 *    |<--------------------------|                           |
 */
ZTEST(cis_create, test_cc_create_central_rem_accept)
{
	struct pdu_data_llctrl_cis_rsp remote_cis_rsp = {
		.cis_offset_max = { 0, 0, 0},
		.cis_offset_min = { 0, 0, 0},
		.conn_event_count = 13
	};
	struct node_rx_conn_iso_estab cis_estab = {
		.cis_handle = 0x00,
		.status = BT_HCI_ERR_SUCCESS
	};
	struct ll_conn_iso_stream *cis;
	struct node_rx_pdu *ntf;
	struct node_tx *tx;
	uint8_t err;

	/* Prepare mocked call to ll_conn_iso_stream_get() */
	ll_conn_iso_stream_get_fake.return_val = &cis_mock;

	/* Role */
	test_set_role(&conn, BT_HCI_ROLE_CENTRAL);

	/* Connect */
	ull_cp_state_set(&conn, ULL_CP_CONNECTED);
	conn.llcp.fex.valid = 1;
	conn.llcp.fex.features_peer |= BIT64(BT_LE_FEAT_BIT_CIS_PERIPHERAL);

	/* Setup default CIS/CIG parameters */
	cis = ll_conn_iso_stream_get(LL_CIS_HANDLE_BASE);
	cis->lll.acl_handle = conn.lll.handle;
	cis->group->cig_id = local_cis_req.cig_id;
	cis->cis_id = local_cis_req.cis_id;
	cis->lll.tx.phy = local_cis_req.c_phy;
	cis->lll.rx.phy = local_cis_req.p_phy;
	cis->group->c_sdu_interval = 0;
	cis->group->p_sdu_interval = 0;
	cis->lll.tx.max_pdu = MAX_xDU;
	cis->lll.rx.max_pdu = MAX_xDU;
	cis->c_max_sdu = MAX_xDU;
	cis->p_max_sdu = MAX_xDU;
	cis->group->iso_interval = local_cis_req.iso_interval;
	cis->framed = 0;
	cis->lll.nse = local_cis_req.nse;
	cis->lll.sub_interval = 0;
	cis->lll.tx.bn = local_cis_req.c_bn;
	cis->lll.rx.bn = local_cis_req.p_bn;
	cis->lll.tx.ft = local_cis_req.c_ft;
	cis->lll.rx.ft = local_cis_req.p_ft;

	err = ull_cp_cis_create(&conn, cis);
	zassert_equal(err, BT_HCI_ERR_SUCCESS);

	/* Prepare */
	event_prepare(&conn);

	/* Tx Queue should have one LL Control PDU */
	lt_rx(LL_CIS_REQ, &conn, &tx, &local_cis_req);
	lt_rx_q_is_empty(&conn);

	/* Done */
	event_done(&conn);

	/* Prepare */
	event_prepare(&conn);

	/* Rx */
	lt_tx(LL_CIS_RSP, &conn, &remote_cis_rsp);

	/* Done */
	event_done(&conn);

	/* Prepare */
	event_prepare(&conn);

	/* Tx Queue should have one LL Control PDU */
	lt_rx(LL_CIS_IND, &conn, &tx, &local_cis_ind);
	lt_rx_q_is_empty(&conn);

	/* Done */
	event_done(&conn);

	/* */
	while (!is_instant_reached(&conn, remote_cis_rsp.conn_event_count)) {
		/* Prepare */
		event_prepare(&conn);

		/* Tx Queue should NOT have a LL Control PDU */
		lt_rx_q_is_empty(&conn);

		/* Done */
		event_done(&conn);

		/* There should NOT be a host notification */
		ut_rx_q_is_empty();
	}

	/* Prepare */
	event_prepare(&conn);

	/* Done */
	event_done(&conn);

	/* Emulate CIS becoming established */
	ull_cp_cc_established(&conn, 0);

	/* Prepare */
	event_prepare(&conn);

	/* Tx Queue should NOT have a LL Control PDU */
	lt_rx_q_is_empty(&conn);

	/* Done */
	event_done(&conn);

	/* Prepare */
	event_prepare(&conn);

	/* There should be exactly one host notification */
	ut_rx_node(NODE_CIS_ESTABLISHED, &ntf, &cis_estab);
	ut_rx_q_is_empty();

	/* Done */
	event_done(&conn);

	zassert_equal(llcp_ctx_buffers_free(), test_ctx_buffers_cnt(),
		      "Free CTX buffers %d", llcp_ctx_buffers_free());
}

/*
 * Central-initiated CIS Create procedure.
 * Central requests CIS, peripheral rejects with 'unsupported remote feature'
 *
 * +-----+                    +-------+                    +-----+
 * | UT  |                    | LL_C  |                    | LT  |
 * +-----+                    +-------+                    +-----+
 *    |                           |                           |
 *    | LE CIS Create             |                           |
 *    |-------------------------->|                           |
 *    |                           |   LL_CIS_REQ              |
 *    |                           |-------------------------->|
 *    |                           |                           |
 *    |                           | LL_REJECT_EXT_IND         |
 *    |                           | (unsupported remote feat) |
 *    |                           |<--------------------------|
 *    |                           |                           |
 *    |                           |                           |
 *    |                           |                           |
 *    |                           |                           |
 *    ~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~
 *    |                           |                           |
 *    |      LE CIS ESTABLISHED   |                           |
 *    |<--------------------------|                           |
 */
ZTEST(cis_create, test_cc_create_central_rem_reject)
{
	struct node_rx_conn_iso_estab cis_estab = {
		.cis_handle = 0x00,
		.status = BT_HCI_ERR_UNSUPP_REMOTE_FEATURE
	};
	struct pdu_data_llctrl_reject_ext_ind remote_reject = {
		.error_code = BT_HCI_ERR_UNSUPP_REMOTE_FEATURE,
		.reject_opcode = PDU_DATA_LLCTRL_TYPE_CIS_REQ
	};
	struct ll_conn_iso_stream *cis;
	struct node_rx_pdu *ntf;
	struct node_tx *tx;
	uint8_t err;

	/* Prepare mocked call to ll_conn_iso_stream_get() */
	ll_conn_iso_stream_get_fake.return_val = &cis_mock;

	/* Role */
	test_set_role(&conn, BT_HCI_ROLE_CENTRAL);

	/* Connect */
	ull_cp_state_set(&conn, ULL_CP_CONNECTED);
	conn.llcp.fex.valid = 1;
	conn.llcp.fex.features_peer |= BIT64(BT_LE_FEAT_BIT_CIS_PERIPHERAL);

	/* Setup default CIS/CIG parameters */
	cis = ll_conn_iso_stream_get(LL_CIS_HANDLE_BASE);
	cis->lll.acl_handle = conn.lll.handle;
	cis->group->cig_id = local_cis_req.cig_id;
	cis->cis_id = local_cis_req.cis_id;
	cis->lll.tx.phy = local_cis_req.c_phy;
	cis->lll.rx.phy = local_cis_req.p_phy;
	cis->group->c_sdu_interval = 0;
	cis->group->p_sdu_interval = 0;
	cis->lll.tx.max_pdu = MAX_xDU;
	cis->lll.rx.max_pdu = MAX_xDU;
	cis->c_max_sdu = MAX_xDU;
	cis->p_max_sdu = MAX_xDU;
	cis->group->iso_interval = local_cis_req.iso_interval;
	cis->framed = 0;
	cis->lll.nse = local_cis_req.nse;
	cis->lll.sub_interval = 0;
	cis->lll.tx.bn = local_cis_req.c_bn;
	cis->lll.rx.bn = local_cis_req.p_bn;
	cis->lll.tx.ft = local_cis_req.c_ft;
	cis->lll.rx.ft = local_cis_req.p_ft;

	err = ull_cp_cis_create(&conn, cis);
	zassert_equal(err, BT_HCI_ERR_SUCCESS);

	/* Prepare */
	event_prepare(&conn);

	/* Tx Queue should have one LL Control PDU */
	lt_rx(LL_CIS_REQ, &conn, &tx, &local_cis_req);
	lt_rx_q_is_empty(&conn);

	/* Done */
	event_done(&conn);

	/* Prepare */
	event_prepare(&conn);

	/* Rx */
	lt_tx(LL_REJECT_EXT_IND, &conn, &remote_reject);

	/* Done */
	event_done(&conn);

	/* Prepare */
	event_prepare(&conn);

	/* There should be exactly one host notification */
	ut_rx_node(NODE_CIS_ESTABLISHED, &ntf, &cis_estab);
	ut_rx_q_is_empty();

	zassert_equal(conn.llcp.fex.features_peer & BIT64(BT_LE_FEAT_BIT_CIS_PERIPHERAL), 0);

	/* Done */
	event_done(&conn);

	zassert_equal(llcp_ctx_buffers_free(), test_ctx_buffers_cnt(),
		      "Free CTX buffers %d", llcp_ctx_buffers_free());
}


/*
 * Central-initiated CIS Create procedure.
 * Peripheral has notified its Host of the CIS request, and thereby retains an
 * RX node for the later CIS Established notification. Before the Host replies,
 * and thus before the retained RX node is consumed, an unexpected LL Control
 * PDU is received.
 *
 * The unexpected PDU is routed to the active remote procedure, which takes the
 * invalid PDU path and completes the procedure. The retained RX node must be
 * released, and the reference cleared, before the procedure is completed.
 * Otherwise the retained node reference is leaked and llcp_rr_check_done()
 * asserts.
 *
 * +-----+                    +-------+                    +-----+
 * | UT  |                    | LL_S  |                    | LT  |
 * +-----+                    +-------+                    +-----+
 *    |                           |                           |
 *    |                           |   LL_CIS_REQ              |
 *    |                           |<--------------------------|
 *    |                           |                           |
 *    |      LE CIS Request       |                           |
 *    |<--------------------------|                           |
 *    |                           |                           |
 *    |                           |      LL_<UNEXPECTED_PDU>  |
 *    |                           |<--------------------------|
 *    |                           |                           |
 *    ~~~~~~~~~~~~~~~~~~ TERMINATE CONNECTION ~~~~~~~~~~~~~~~~~
 *    |                           |                           |
 */
ZTEST(cis_create, test_cc_create_periph_rem_unexpected_pdu_awaiting_reply)
{
	struct node_rx_conn_iso_req cis_req = {
		.cig_id = 0x01,
		.cis_handle = 0x00,
		.cis_id = 0x02
	};
	struct pdu_data_llctrl_version_ind remote_version_ind = {
		.version_number = 0x55,
		.company_id = 0xABCD,
		.sub_version_number = 0x1234,
	};
	struct node_rx_pdu *ntf;

	/* Prepare mocked call to ll_conn_iso_stream_get() */
	ll_conn_iso_stream_get_fake.return_val = &cis_mock;

	/* Role */
	test_set_role(&conn, BT_HCI_ROLE_PERIPHERAL);

	/* Connect */
	ull_cp_state_set(&conn, ULL_CP_CONNECTED);

	/* Prepare */
	event_prepare(&conn);

	/* Rx, the CIS request is passed on to the Host and an RX node is
	 * retained for the later CIS Established notification
	 */
	lt_tx(LL_CIS_REQ, &conn, &remote_cis_req);

	/* Done */
	event_done(&conn);

	/* There should be exactly one host notification */
	ut_rx_node(NODE_CIS_REQUEST, &ntf, &cis_req);
	ut_rx_q_is_empty();

	/* Release Ntf */
	release_ntf(ntf);

	/* Prepare */
	event_prepare(&conn);

	/* Rx, unexpected LL Control PDU while awaiting the Host reply and thus
	 * before the retained RX node has been consumed
	 */
	lt_tx(LL_VERSION_IND, &conn, &remote_version_ind);

	/* Done */
	event_done(&conn);

	/* Termination 'triggered' */
	zassert_equal(conn.llcp_terminate.reason_final, BT_HCI_ERR_LMP_PDU_NOT_ALLOWED,
		      "Terminate reason %d", conn.llcp_terminate.reason_final);

	/* Clear termination flag for subsequent test cycle */
	conn.llcp_terminate.reason_final = 0;

	/* All contexts should have been released */
	zassert_equal(llcp_ctx_buffers_free(), test_ctx_buffers_cnt(),
		      "Free CTX buffers %d", llcp_ctx_buffers_free());
}

/*
 * Central-initiated CIS Create procedure.
 * The Central retains an RX node for the CIS Established notification while
 * awaiting the LL_CIS_RSP. Before the response is received, and thus before the
 * retained RX node is consumed, an unexpected LL Control PDU is received.
 *
 * The unexpected PDU is routed to the active local procedure, which takes the
 * invalid PDU path and completes the procedure. The retained RX node must
 * deliver the failure notification and release the reserved fallback link.
 *
 * +-----+                    +-------+                    +-----+
 * | UT  |                    | LL_C  |                    | LT  |
 * +-----+                    +-------+                    +-----+
 *    |                           |                           |
 *    | LE CIS Create             |                           |
 *    |-------------------------->|                           |
 *    |                           |   LL_CIS_REQ              |
 *    |                           |-------------------------->|
 *    |                           |                           |
 *    |                           |      LL_<UNEXPECTED_PDU>  |
 *    |                           |<--------------------------|
 *    |                           |                           |
 *    ~~~~~~~~~~~~~~~~~~ TERMINATE CONNECTION ~~~~~~~~~~~~~~~~~
 *    |                           |                           |
 */
ZTEST(cis_create, test_cc_create_central_unexpected_pdu_awaiting_rsp)
{
	struct node_rx_conn_iso_estab cis_estab = {
		.status = BT_HCI_ERR_CONN_FAIL_TO_ESTAB,
	};
	struct pdu_data_llctrl_unknown_rsp unknown_rsp = {
		.type = PDU_DATA_LLCTRL_TYPE_CIS_REQ
	};
	struct ll_conn_iso_stream *cis;
	struct node_rx_pdu *ntf;
	struct node_tx *tx;
	uint8_t err;

	/* Prepare mocked call to ll_conn_iso_stream_get() */
	ll_conn_iso_stream_get_fake.return_val = &cis_mock;

	/* Role */
	test_set_role(&conn, BT_HCI_ROLE_CENTRAL);

	/* Connect */
	ull_cp_state_set(&conn, ULL_CP_CONNECTED);
	conn.llcp.fex.valid = 1;
	conn.llcp.fex.features_peer |= BIT64(BT_LE_FEAT_BIT_CIS_PERIPHERAL);

	/* Setup default CIS/CIG parameters */
	cis = ll_conn_iso_stream_get(LL_CIS_HANDLE_BASE);
	cis_estab.cis_handle = cis->lll.handle;
	cis->lll.acl_handle = conn.lll.handle;
	cis->group->cig_id = local_cis_req.cig_id;
	cis->cis_id = local_cis_req.cis_id;
	cis->lll.tx.phy = local_cis_req.c_phy;
	cis->lll.rx.phy = local_cis_req.p_phy;
	cis->group->c_sdu_interval = 0;
	cis->group->p_sdu_interval = 0;
	cis->lll.tx.max_pdu = MAX_xDU;
	cis->lll.rx.max_pdu = MAX_xDU;
	cis->c_max_sdu = MAX_xDU;
	cis->p_max_sdu = MAX_xDU;
	cis->group->iso_interval = local_cis_req.iso_interval;
	cis->framed = 0;
	cis->lll.nse = local_cis_req.nse;
	cis->lll.sub_interval = 0;
	cis->lll.tx.bn = local_cis_req.c_bn;
	cis->lll.rx.bn = local_cis_req.p_bn;
	cis->lll.tx.ft = local_cis_req.c_ft;
	cis->lll.rx.ft = local_cis_req.p_ft;

	cis->node_rx_estab.rx.hdr.link = ll_rx_link_alloc();
	zassert_not_null(cis->node_rx_estab.rx.hdr.link);
	err = ull_cp_cis_create(&conn, cis);
	zassert_equal(err, BT_HCI_ERR_SUCCESS);

	/* Prepare */
	event_prepare(&conn);

	/* Tx Queue should have one LL Control PDU */
	lt_rx(LL_CIS_REQ, &conn, &tx, &local_cis_req);
	lt_rx_q_is_empty(&conn);

	/* Done */
	event_done(&conn);

	/* Release Tx */
	ull_cp_release_tx(&conn, tx);

	/* Prepare */
	event_prepare(&conn);

	/* Rx, unexpected LL Control PDU while awaiting the LL_CIS_RSP and thus
	 * before the retained RX node has been consumed
	 */
	lt_tx(LL_UNKNOWN_RSP, &conn, &unknown_rsp);

	/* Done */
	event_done(&conn);

	/* Termination 'triggered' */
	zassert_equal(conn.llcp_terminate.reason_final, BT_HCI_ERR_LMP_PDU_NOT_ALLOWED,
		      "Terminate reason %d", conn.llcp_terminate.reason_final);

	ut_rx_node(NODE_CIS_ESTABLISHED, &ntf, &cis_estab);
	release_ntf(ntf);
	zassert_is_null(cis->node_rx_estab.rx.hdr.link);
	ut_rx_q_is_empty();

	/* Clear termination flag for subsequent test cycle */
	conn.llcp_terminate.reason_final = 0;

	/* All contexts should have been released */
	zassert_equal(llcp_ctx_buffers_free(), test_ctx_buffers_cnt(),
		      "Free CTX buffers %d", llcp_ctx_buffers_free());
}

ZTEST(cis_create, test_cc_create_central_disconnect_queued)
{
	struct ll_conn_iso_stream active_cis = { .group = &cig_mock };
	struct ll_conn_iso_stream queued_cis = { .group = &cig_mock };
	struct ll_conn_iso_stream *streams[] = { &active_cis, &queued_cis };
	struct node_rx_conn_iso_estab cis_estab = {
		.cis_handle = LL_CIS_HANDLE_BASE,
		.status = BT_HCI_ERR_CONN_FAIL_TO_ESTAB,
	};
	struct node_rx_pdu *retained;
	struct node_rx_pdu *held = NULL;
	struct node_rx_pdu *ntf;
	memq_link_t *held_links = NULL;
	memq_link_t *link;
	struct proc_ctx *ctx;
	uint8_t held_count = 0U;

	ll_conn_iso_stream_get_fake.return_val = &queued_cis;
	test_set_role(&conn, BT_HCI_ROLE_CENTRAL);
	ull_cp_state_set(&conn, ULL_CP_CONNECTED);
	conn.llcp.fex.valid = 1U;
	conn.llcp.fex.features_peer |= BIT64(BT_LE_FEAT_BIT_CIS_PERIPHERAL);

	active_cis.lll.handle = LL_CIS_HANDLE_BASE;
	active_cis.lll.acl_handle = conn.lll.handle;
	active_cis.node_rx_estab.rx.hdr.link = ll_rx_link_alloc();
	zassert_not_null(active_cis.node_rx_estab.rx.hdr.link);
	zassert_equal(ull_cp_cis_create(&conn, &active_cis), BT_HCI_ERR_SUCCESS);
	event_prepare(&conn);
	event_done(&conn);

	ctx = llcp_lr_peek(&conn);
	zassert_not_null(ctx);
	retained = ctx->node_ref.rx;
	zassert_not_null(retained);

	queued_cis.lll.handle = LL_CIS_HANDLE_BASE + 1U;
	queued_cis.lll.acl_handle = conn.lll.handle;
	queued_cis.node_rx_estab.rx.hdr.link = ll_rx_link_alloc();
	zassert_not_null(queued_cis.node_rx_estab.rx.hdr.link);
	zassert_equal(ull_cp_cis_create(&conn, &queued_cis), BT_HCI_ERR_SUCCESS);
	ctx = llcp_lr_peek_cc(&conn, queued_cis.lll.handle);
	zassert_not_null(ctx);
	zassert_is_null(ctx->node_ref.rx);

	/* Exhaust pool notifications: flushing the queued procedure must not allocate one. */
	while (ll_pdu_rx_alloc_peek(1U) != NULL) {
		ntf = ll_pdu_rx_alloc();
		zassert_not_null(ntf);
		ntf->rx_ftr.param = held;
		held = ntf;
		held_count++;
	}

	/* Flushing must use the reserved link even when the shared pool is empty. */
	link = ll_rx_link_alloc();
	while (link != NULL) {
		link->next = held_links;
		held_links = link;
		link = ll_rx_link_alloc();
	}

	SET_RETURN_SEQ(ll_conn_iso_stream_get, streams, ARRAY_SIZE(streams));
	ull_cp_state_set(&conn, ULL_CP_DISCONNECTED);

	while (held_links != NULL) {
		link = held_links;
		held_links = link->next;
		ll_rx_link_release(link);
	}

	ut_rx_node(NODE_CIS_ESTABLISHED, &ntf, &cis_estab);
	zassert_equal_ptr(ntf, retained);
	release_ntf(ntf);
	zassert_is_null(active_cis.node_rx_estab.rx.hdr.link);

	cis_estab.cis_handle = queued_cis.lll.handle;
	ut_rx_node(NODE_CIS_ESTABLISHED, &ntf, &cis_estab);
	zassert_equal_ptr(ntf, &queued_cis.node_rx_estab.rx);
	zassert_is_null(queued_cis.node_rx_estab.rx.hdr.link);
	release_ntf(ntf);
	zassert_equal(queued_cis.node_rx_estab.rx.hdr.type, NODE_RX_TYPE_NONE);
	ut_rx_q_is_empty();
	zassert_equal(llcp_ctx_buffers_free(), test_ctx_buffers_cnt());

	/* Reuse the same reserved node after its notification has been consumed. */
	ull_cp_state_set(&conn, ULL_CP_CONNECTED);
	queued_cis.node_rx_estab.rx.hdr.link = ll_rx_link_alloc();
	zassert_not_null(queued_cis.node_rx_estab.rx.hdr.link);
	zassert_equal(ull_cp_cis_create(&conn, &queued_cis), BT_HCI_ERR_SUCCESS);
	ull_cp_state_set(&conn, ULL_CP_DISCONNECTED);
	ut_rx_node(NODE_CIS_ESTABLISHED, &ntf, &cis_estab);
	zassert_equal_ptr(ntf, &queued_cis.node_rx_estab.rx);
	release_ntf(ntf);
	ut_rx_q_is_empty();
	zassert_equal(llcp_ctx_buffers_free(), test_ctx_buffers_cnt());

	while (held != NULL) {
		ntf = held;
		held = ntf->rx_ftr.param;
		ll_rx_link_release(ntf->hdr.link);
		ntf->hdr.type = NODE_RX_TYPE_DC_PDU;
		release_ntf(ntf);
	}

	zassert_true(llcp_ntf_alloc_num_available(held_count + 1U));
	zassert_false(llcp_ntf_alloc_num_available(held_count + 2U));
}

ZTEST(cis_create, test_cc_cancelled_queued_still_pending)
{
	struct ll_conn_iso_stream cis = { .group = &cig_mock };
	struct node_rx_conn_iso_estab cis_estab = {
		.cis_handle = LL_CIS_HANDLE_BASE,
		.status = BT_HCI_ERR_OP_CANCELLED_BY_HOST,
	};
	struct node_rx_pdu *ntf;
	memq_link_t *terminate_link;

	ll_conn_iso_stream_get_fake.return_val = &cis;
	test_set_role(&conn, BT_HCI_ROLE_CENTRAL);
	ull_cp_state_set(&conn, ULL_CP_CONNECTED);
	conn.llcp.fex.valid = 1U;
	conn.llcp.fex.features_peer |= BIT64(BT_LE_FEAT_BIT_CIS_PERIPHERAL);

	terminate_link = ll_rx_link_alloc();
	zassert_not_null(terminate_link);
	cis.node_rx_terminate.rx.hdr.link = terminate_link;

	/* Hold CIS Create behind a different procedure. */
	zassert_equal(ull_cp_version_exchange(&conn), BT_HCI_ERR_SUCCESS);
	cis.lll.handle = LL_CIS_HANDLE_BASE;
	cis.lll.acl_handle = conn.lll.handle;
	cis.node_rx_estab.rx.hdr.link = ll_rx_link_alloc();
	zassert_not_null(cis.node_rx_estab.rx.hdr.link);
	zassert_equal(ull_cp_cis_create(&conn, &cis), BT_HCI_ERR_SUCCESS);
	zassert_true(ull_lp_cc_is_pending(&conn, &cis));
	zassert_true(ull_lp_cc_is_enqueued(&conn, &cis));

	zassert_true(ull_cp_cc_cancel(&conn, &cis));
	zassert_false(ull_lp_cc_is_active(&conn));
	zassert_false(ull_lp_cc_is_enqueued(&conn, &cis));
	zassert_true(ull_lp_cc_is_pending(&conn, &cis));
	zassert_equal(cis.node_rx_estab.rx.hdr.type, NODE_RX_TYPE_NONE);

	/* Termination node pending delivery, as enqueued by ll_terminate_ind_send() */
	cis.node_rx_terminate.rx.hdr.type = NODE_RX_TYPE_TERMINATE;

	ull_cp_state_set(&conn, ULL_CP_DISCONNECTED);
	zassert_false(ull_lp_cc_is_pending(&conn, &cis));
	zassert_is_null(cis.node_rx_estab.rx.hdr.link);
	ut_rx_node(NODE_CIS_ESTABLISHED, &ntf, &cis_estab);
	zassert_equal_ptr(ntf, &cis.node_rx_estab.rx);
	release_ntf(ntf);
	zassert_equal(cis.node_rx_estab.rx.hdr.type, NODE_RX_TYPE_NONE);
	ut_rx_q_is_empty();

	/* The termination node and its link are left untouched */
	zassert_equal(cis.node_rx_terminate.rx.hdr.type, NODE_RX_TYPE_TERMINATE);
	zassert_equal_ptr(cis.node_rx_terminate.rx.hdr.link, terminate_link);
	ll_rx_link_release(terminate_link);
	zassert_equal(llcp_ctx_buffers_free(), test_ctx_buffers_cnt());
}

ZTEST_SUITE(cis_create, NULL, NULL, cis_create_setup, NULL, NULL);

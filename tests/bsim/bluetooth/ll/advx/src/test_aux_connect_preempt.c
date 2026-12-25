/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Silicon Laboratories Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/bluetooth/addr.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/hci_vs.h>
#include <zephyr/kernel.h>
#include <zephyr/net_buf.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include "subsys/bluetooth/controller/hal/ccm.h"
#include "subsys/bluetooth/controller/util/memq.h"
#include "subsys/bluetooth/controller/util/mayfly.h"
#include "subsys/bluetooth/controller/ticker/ticker.h"
#include "subsys/bluetooth/controller/ll_sw/nordic/hal/nrf5/radio/radio.h"
#include "subsys/bluetooth/controller/ll_sw/nordic/hal/nrf5/ticker.h"
#include "subsys/bluetooth/controller/ll_sw/pdu_df.h"
#include "subsys/bluetooth/controller/ll_sw/nordic/lll/pdu_vendor.h"
#include "subsys/bluetooth/controller/ll_sw/pdu.h"
#include "subsys/bluetooth/controller/ll_sw/lll.h"
#include "subsys/bluetooth/controller/ll_sw/lll_clock.h"
#include "subsys/bluetooth/controller/ll_sw/nordic/lll/lll_internal.h"
#include "subsys/bluetooth/controller/hci/hci_internal.h"

#include "babblekit/testcase.h"
#include "bstests.h"

/* In round 1, right after the peripheral's Controller has accepted the
 * AUX_CONNECT_REQ, the test prepares an event of its own whose preempt timeout
 * has already passed, so that it preempts the auxiliary event before the
 * AUX_CONNECT_RSP. That prepare has to be cancelled and the AUX_CONNECT_RSP has
 * to establish the connection, as in round 0. In round 2 the same prepare, made
 * while no event runs, has to run.
 */
#define ROUNDS         3U
#define ROUND_MS       200U
#define FIRST_ROUND_MS 100U
#define ADV_DELAY_MS   10U
#define ADV_INTERVAL   0x0020 /* 20 ms */
#define SCAN_INTERVAL  0x0060 /* 60 ms */
#define CREATE_TIMEOUT 10U    /* 100 ms */
#define CONN_INTERVAL  0x0006 /* 7.5 ms */
#define WAIT_MS        150U

/* Far enough back for any preempt timeout of the Controller to have passed */
#define PREPARE_BACK_US 10000U

static const bt_addr_le_t peripheral_addr = {
	.type = BT_ADDR_LE_RANDOM,
	.a.val = {0x02, 0x00, 0x00, 0x00, 0x00, 0xc0},
};

static K_SEM_DEFINE(connected_sem, 0, 1);
static K_SEM_DEFINE(disconnected_sem, 0, 1);
static uint8_t disconnected_reason;
static uint32_t connected_cycles;
static uint8_t connected_err;

static struct ull_hdr preemptor_ull;
static struct lll_hdr preemptor_lll = {
	.parent = &preemptor_ull,
};
static struct lll_prepare_param preemptor_prepare_param;
static uint32_t volatile preemptor_cancelled;
static uint32_t volatile preemptor_ran;
static uint32_t volatile rsp_count;
static int volatile preemptor_err;
static bool volatile preemptor_armed;

/* The resolvable private address of the sample data of the random address hash
 * function ah (Core 7.0 Vol 3 Part H Appendix D.7), 70:81:94:0D:FB:AA, which
 * resolves with the local IRK that central_rl_add() gives the Controller of the
 * central, and an address with another hash, which does not
 */
static const bt_addr_t tgta_rpa = {
	.val = {0xaa, 0xfb, 0x0d, 0x94, 0x81, 0x70},
};
static const bt_addr_t tgta_rpa_other = {
	.val = {0xab, 0xfb, 0x0d, 0x94, 0x81, 0x70},
};

/* The rounds of the TargetA test: the Own_Address_Type that the central
 * initiates with, the TargetA that the peripheral sends in its AUX_CONNECT_RSP,
 * and whether the central has to accept that AUX_CONNECT_RSP. With NULL the
 * TargetA stays the InitA of the AUX_CONNECT_REQ, which the Controller of the
 * peripheral sets. An advertiser that has resolved the InitA should send a new
 * resolvable private address instead (Core 7.0 Vol 6 Part B 6.2.4). In the last
 * round the InitA is the identity address of the central, which a directed
 * advertiser should not send back (Core 7.0 Vol 6 Part B 6.2.2): the central
 * does not tell the response of an undirected advertiser from that of a
 * directed one.
 */
static const struct {
	uint8_t own_addr_type;
	const bt_addr_t *tgta;
	bool accepted;
} tgta_rounds[] = {
	{
		.own_addr_type = BT_HCI_OWN_ADDR_RPA_OR_RANDOM,
		.tgta = NULL,
		.accepted = true,
	},
	{
		.own_addr_type = BT_HCI_OWN_ADDR_RPA_OR_RANDOM,
		.tgta = &tgta_rpa,
		.accepted = true,
	},
	{
		.own_addr_type = BT_HCI_OWN_ADDR_RPA_OR_RANDOM,
		.tgta = &tgta_rpa_other,
		.accepted = false,
	},
	{
		.own_addr_type = BT_HCI_OWN_ADDR_RANDOM,
		.tgta = &tgta_rpa,
		.accepted = true,
	},
};

static const bt_addr_t *volatile rsp_tgta;

/* The Local_Resolvable_Private_Address of the last LE Enhanced Connection
 * Complete event that the Controller of a central has sent to its Host
 */
static K_SEM_DEFINE(central_conn_sem, 0, 1);
static bt_addr_t central_local_rpa;

static void connected(struct bt_conn *conn, uint8_t err)
{
	connected_cycles = k_cycle_get_32();
	connected_err = err;
	k_sem_give(&connected_sem);
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
	disconnected_reason = reason;
	k_sem_give(&disconnected_sem);
}

static void round_wait(uint32_t round)
{
	/* Both devices start each round at the same time, however long the last one took */
	(void)k_sleep(K_TIMEOUT_ABS_MS(FIRST_ROUND_MS + (round * ROUND_MS)));
}

static int preemptor_prepare_cb(struct lll_prepare_param *prepare_param)
{
	preemptor_ran++;

	/* End the event at once, as an event that finds itself stopped does */
	lll_abort_cb(NULL, prepare_param->param);

	return 0;
}

static void preemptor_abort_cb(struct lll_prepare_param *prepare_param, void *param)
{
	if (prepare_param != NULL) {
		preemptor_cancelled++;
	}

	lll_abort_cb(prepare_param, param);
}

static void preemptor_prepare(void *param)
{
	int err;

	err = lll_hfclock_on();
	if (err < 0) {
		preemptor_err = err;

		return;
	}

	/* Taken back by the done event, as for the prepare of a role */
	preemptor_ull.ref++;

	/* With its preempt timeout passed, lll.c asks the current event at once */
	preemptor_prepare_param.ticks_at_expire =
		(ticker_ticks_now_get() - HAL_TICKER_US_TO_TICKS(PREPARE_BACK_US)) &
		HAL_TICKER_CNTR_MASK;
	preemptor_prepare_param.param = &preemptor_lll;

	err = lll_prepare(lll_is_abort_cb, preemptor_abort_cb, preemptor_prepare_cb, 0,
			  &preemptor_prepare_param);
	if ((err != 0) && (err != -EINPROGRESS)) {
		preemptor_err = err;
	}
}

static memq_link_t preemptor_link;
static struct mayfly preemptor_mfy = {0, 0, &preemptor_link, NULL, preemptor_prepare};

/* The function of the radio HAL in radio.c, which CMakeLists.txt compiles under
 * this name, so that the Controller calls radio_pkt_tx_set() below
 */
void real_radio_pkt_tx_set(void *tx_packet);

void radio_pkt_tx_set(void *tx_packet)
{
	struct pdu_adv *pdu = tx_packet;

	/* The radio ISR of an accepted AUX_CONNECT_REQ sets up the AUX_CONNECT_RSP:
	 * prepare the preemptor right after that ISR, from the same context.
	 */
	if (pdu->type == PDU_ADV_TYPE_AUX_CONNECT_RSP) {
		rsp_count++;

		if (rsp_tgta != NULL) {
			(void)memcpy(&pdu->adv_ext_ind.ext_hdr.data[TGTA_OFFSET], rsp_tgta->val,
				     BDADDR_SIZE);
		}

		if (preemptor_armed) {
			uint32_t ret;

			preemptor_armed = false;

			ret = mayfly_enqueue(TICKER_USER_ID_LLL, TICKER_USER_ID_LLL, 1U,
					     &preemptor_mfy);
			if (ret != 0U) {
				preemptor_err = -EBUSY;
			}
		}
	}

	real_radio_pkt_tx_set(tx_packet);
}

/* The function of the HCI of the Controller in hci.c, which CMakeLists.txt
 * compiles under this name, so that the Controller calls hci_evt_encode() below
 */
void real_hci_evt_encode(struct node_rx_pdu *node_rx, struct net_buf *buf);

void hci_evt_encode(struct node_rx_pdu *node_rx, struct net_buf *buf)
{
	const struct bt_hci_evt_le_enh_conn_complete *evt;
	const struct bt_hci_evt_le_meta_event *meta;
	const struct bt_hci_evt_hdr *hdr;
	const uint16_t start = buf->len;

	real_hci_evt_encode(node_rx, buf);

	if (buf->len != (start + sizeof(*hdr) + sizeof(*meta) + sizeof(*evt))) {
		return;
	}

	hdr = (const void *)&buf->data[start];
	meta = (const void *)hdr->data;
	evt = (const void *)meta->data;

	/* The Host does not report a connection that it did not create, so the
	 * central of the TargetA test takes the event of the connection from here
	 */
	if ((hdr->evt == BT_HCI_EVT_LE_META_EVENT) &&
	    (meta->subevent == BT_HCI_EVT_LE_ENH_CONN_COMPLETE) &&
	    (evt->status == BT_HCI_ERR_SUCCESS) && (evt->role == BT_HCI_ROLE_CENTRAL)) {
		bt_addr_copy(&central_local_rpa, &evt->local_rpa);
		k_sem_give(&central_conn_sem);
	}
}

static void test_central_aux_connect_preempt_main(void)
{
	const struct bt_conn_le_create_param create_param = {
		.options = BT_CONN_LE_OPT_NONE,
		.interval = SCAN_INTERVAL,
		.window = SCAN_INTERVAL,
		.timeout = CREATE_TIMEOUT,
	};
	static struct bt_conn_cb conn_callbacks = {
		.connected = connected,
		.disconnected = disconnected,
	};
	int err;

	TEST_START("central_aux_connect_preempt");

	err = bt_conn_cb_register(&conn_callbacks);
	TEST_ASSERT(err == 0, "Callback registration failed (err %d)", err);

	err = bt_enable(NULL);
	TEST_ASSERT(err == 0, "Bluetooth init failed (err %d)", err);

	for (uint32_t round = 0U; round < ROUNDS; round++) {
		struct bt_conn *conn = NULL;

		round_wait(round);

		err = bt_conn_le_create(&peripheral_addr, &create_param,
					BT_LE_CONN_PARAM(CONN_INTERVAL, CONN_INTERVAL, 0, 100),
					&conn);
		TEST_ASSERT(err == 0, "Round %u: create failed (err %d)", round, err);

		err = k_sem_take(&connected_sem, K_MSEC(WAIT_MS));
		TEST_ASSERT((err == 0) && (connected_err == 0U), "Round %u: not connected", round);

		err = bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
		TEST_ASSERT(err == 0, "Round %u: disconnect failed (err %d)", round, err);

		/* Only a connection that the peripheral has as well ends by the
		 * termination.
		 */
		err = k_sem_take(&disconnected_sem, K_MSEC(WAIT_MS));
		TEST_ASSERT((err == 0) && (disconnected_reason == BT_HCI_ERR_LOCALHOST_TERM_CONN),
			    "Round %u: disconnected with reason 0x%02x", round,
			    disconnected_reason);

		bt_conn_drop(&conn);
	}

	TEST_PASS_AND_EXIT("central_aux_connect_preempt");
}

static struct bt_le_ext_adv *peripheral_init(void)
{
	static struct bt_conn_cb conn_callbacks = {
		.connected = connected,
		.disconnected = disconnected,
	};
	const struct bt_le_adv_param adv_param = {
		.id = BT_ID_DEFAULT,
		.options = BT_LE_ADV_OPT_CONN | BT_LE_ADV_OPT_EXT_ADV | BT_LE_ADV_OPT_USE_IDENTITY,
		.interval_min = ADV_INTERVAL,
		.interval_max = ADV_INTERVAL,
	};
	bt_addr_le_t addr = peripheral_addr;
	struct bt_le_ext_adv *adv;
	int err;

	err = bt_conn_cb_register(&conn_callbacks);
	TEST_ASSERT(err == 0, "Callback registration failed (err %d)", err);

	err = bt_id_create(&addr, NULL);
	TEST_ASSERT(err == BT_ID_DEFAULT, "Identity creation failed (err %d)", err);

	err = bt_enable(NULL);
	TEST_ASSERT(err == 0, "Bluetooth init failed (err %d)", err);

	err = bt_le_ext_adv_create(&adv_param, NULL, &adv);
	TEST_ASSERT(err == 0, "Advertising set creation failed (err %d)", err);

	return adv;
}

static void test_peripheral_aux_connect_preempt_main(void)
{
	uint32_t connected_us = 0U;
	struct bt_le_ext_adv *adv;
	int err;

	TEST_START("peripheral_aux_connect_preempt");

	adv = peripheral_init();

	for (uint32_t round = 0U; round < ROUNDS; round++) {
		uint32_t start_cycles;
		k_timeout_t timeout;
		uint32_t at_us;

		round_wait(round);

		/* Start after the central initiates, so that it connects in the first
		 * advertising event, the one that round 0 measures.
		 */
		(void)k_sleep(K_MSEC(ADV_DELAY_MS));

		if (round == 1U) {
			preemptor_armed = true;
		} else if (round == 2U) {
			uint32_t ret;

			ret = mayfly_enqueue(TICKER_USER_ID_THREAD, TICKER_USER_ID_LLL, 0U,
					     &preemptor_mfy);
			TEST_ASSERT(ret == 0U, "Round 2: prepare not enqueued (ret %u)", ret);

			/* Let the LLL run the prepare, which ends its event at once */
			(void)k_sleep(K_MSEC(1));

			TEST_ASSERT(preemptor_ran == 1U, "Round 2: a later prepare did not run");
		}

		k_sem_reset(&connected_sem);
		rsp_count = 0U;

		err = bt_le_ext_adv_start(adv, BT_LE_EXT_ADV_START_DEFAULT);
		TEST_ASSERT(err == 0, "Round %u: advertising failed to start (err %d)", round, err);

		start_cycles = k_cycle_get_32();

		/* After round 0, fail before a second AUX_CONNECT_RSP could come, an
		 * advertising interval later.
		 */
		timeout = (round == 0U) ? K_MSEC(WAIT_MS) : K_USEC(connected_us + 10000U);

		err = k_sem_take(&connected_sem, timeout);

		if (round == 1U) {
			TEST_ASSERT((preemptor_cancelled == 1U) && (preemptor_ran == 0U),
				    "Round 1: preempting prepare cancelled %u, run %u",
				    preemptor_cancelled, preemptor_ran);
		}

		TEST_ASSERT((err == 0) && (connected_err == 0U), "Round %u: not connected", round);

		/* The connection came with the AUX_CONNECT_RSP that the preemptor met */
		if (round == 1U) {
			TEST_ASSERT(rsp_count == 1U, "Round 1: connected after %u AUX_CONNECT_RSP",
				    rsp_count);
		}

		at_us = k_cyc_to_us_floor32(connected_cycles - start_cycles);
		if (round == 0U) {
			connected_us = at_us;
		}

		TEST_PRINT("Round %u: connected %u us after the start, %u AUX_CONNECT_RSP", round,
			   at_us, rsp_count);

		/* The central ends the simulation after the last round */
		if (round < (ROUNDS - 1U)) {
			err = k_sem_take(&disconnected_sem, K_MSEC(WAIT_MS));
			TEST_ASSERT(err == 0, "Round %u: not disconnected", round);
		}
	}

	TEST_ASSERT(preemptor_err == 0, "Preempting prepare failed (err %d)", preemptor_err);
	TEST_ASSERT(preemptor_ull.ref == 0U, "Preempting prepare left %u references",
		    preemptor_ull.ref);

	TEST_PASS("peripheral_aux_connect_preempt");
}

/* The central initiates through HCI, because the Host adds resolving list
 * entries only for bonded peers and initiates from a resolvable private address
 * only with CONFIG_BT_PRIVACY
 */
static void central_rl_add(void)
{
	/* The IRK of the sample data of the random address hash function ah
	 * (Core 7.0 Vol 3 Part H Appendix D.7) in HCI octet order. The Controller
	 * generates the InitA of Own_Address_Type 0x03 from it.
	 */
	static const uint8_t central_irk[16] = {
		0x9b, 0x7d, 0x39, 0x0a, 0xa6, 0x10, 0x10, 0x34,
		0x05, 0xad, 0xc8, 0x57, 0xa3, 0x34, 0x02, 0xec,
	};
	struct bt_hci_cp_le_add_dev_to_rl *entry;
	struct net_buf *buf;
	int err;

	buf = bt_hci_cmd_alloc(K_FOREVER);
	TEST_ASSERT(buf != NULL, "No HCI command buffer");

	entry = net_buf_add(buf, sizeof(*entry));
	bt_addr_le_copy(&entry->peer_id_addr, &peripheral_addr);
	(void)memset(entry->peer_irk, 0, sizeof(entry->peer_irk));
	(void)memcpy(entry->local_irk, central_irk, sizeof(entry->local_irk));

	err = bt_hci_cmd_send_sync(BT_HCI_OP_LE_ADD_DEV_TO_RL, buf, NULL);
	TEST_ASSERT(err == 0, "Resolving list add failed (err %d)", err);

	buf = bt_hci_cmd_alloc(K_FOREVER);
	TEST_ASSERT(buf != NULL, "No HCI command buffer");

	(void)net_buf_add_u8(buf, BT_HCI_ADDR_RES_ENABLE);

	err = bt_hci_cmd_send_sync(BT_HCI_OP_LE_SET_ADDR_RES_ENABLE, buf, NULL);
	TEST_ASSERT(err == 0, "Address resolution enable failed (err %d)", err);
}

static void central_create_conn(uint8_t own_addr_type)
{
	struct bt_hci_cp_le_ext_create_conn *cp;
	struct bt_hci_ext_conn_phy *phy;
	struct net_buf *buf;
	int err;

	buf = bt_hci_cmd_alloc(K_FOREVER);
	TEST_ASSERT(buf != NULL, "No HCI command buffer");

	cp = net_buf_add(buf, sizeof(*cp));
	cp->filter_policy = BT_HCI_LE_CREATE_CONN_FP_NO_FILTER;
	cp->own_addr_type = own_addr_type;
	bt_addr_le_copy(&cp->peer_addr, &peripheral_addr);
	cp->phys = BT_HCI_LE_EXT_SCAN_PHY_1M;

	phy = net_buf_add(buf, sizeof(*phy));
	(void)memset(phy, 0, sizeof(*phy));
	phy->scan_interval = sys_cpu_to_le16(SCAN_INTERVAL);
	phy->scan_window = sys_cpu_to_le16(SCAN_INTERVAL);
	phy->conn_interval_min = sys_cpu_to_le16(CONN_INTERVAL);
	phy->conn_interval_max = sys_cpu_to_le16(CONN_INTERVAL);
	phy->supervision_timeout = sys_cpu_to_le16(100U);

	err = bt_hci_cmd_send_sync(BT_HCI_OP_LE_EXT_CREATE_CONN, buf, NULL);
	TEST_ASSERT(err == 0, "Create connection failed (err %d)", err);
}

static void test_central_aux_connect_rsp_tgta_main(void)
{
	int err;

	TEST_START("central_aux_connect_rsp_tgta");

	err = bt_enable(NULL);
	TEST_ASSERT(err == 0, "Bluetooth init failed (err %d)", err);

	central_rl_add();

	for (uint32_t round = 0U; round < ARRAY_SIZE(tgta_rounds); round++) {
		const bt_addr_t *tgta = tgta_rounds[round].tgta;
		bool reported;

		round_wait(round);

		central_create_conn(tgta_rounds[round].own_addr_type);

		/* The Controller reports a connection only for an AUX_CONNECT_RSP
		 * that it has accepted, and the peripheral sends its response well
		 * within WAIT_MS. The Host terminates the connection, because the
		 * Host did not create it.
		 */
		reported = (k_sem_take(&central_conn_sem, K_MSEC(WAIT_MS)) == 0);
		TEST_ASSERT(reported == tgta_rounds[round].accepted, "Round %u: connection %s",
			    round, reported ? "reported" : "missing");

		if (!reported) {
			/* The Controller is still initiating */
			err = bt_hci_cmd_send_sync(BT_HCI_OP_LE_CREATE_CONN_CANCEL, NULL, NULL);
			TEST_ASSERT(err == 0, "Round %u: cancel failed (err %d)", round, err);
		} else if (tgta_rounds[round].own_addr_type != BT_HCI_OWN_ADDR_RPA_OR_RANDOM) {
			/* The Controller has not generated the InitA */
			TEST_ASSERT(bt_addr_eq(&central_local_rpa, BT_ADDR_ANY),
				    "Round %u: local RPA %s", round,
				    bt_addr_str(&central_local_rpa));
		} else if (tgta != NULL) {
			/* The event reports the local address of the most recent
			 * packet on air (Core 7.0 Vol 4 Part E 7.7.65.10), which is
			 * the TargetA of the AUX_CONNECT_RSP
			 */
			TEST_ASSERT(bt_addr_eq(&central_local_rpa, tgta), "Round %u: local RPA %s",
				    round, bt_addr_str(&central_local_rpa));
		} else {
			TEST_ASSERT(BT_ADDR_IS_RPA(&central_local_rpa), "Round %u: local RPA %s",
				    round, bt_addr_str(&central_local_rpa));
		}
	}

	/* The peripheral ends the simulation: after a connection that its Host
	 * has terminated the central is idle, and an idle device is ahead of the
	 * peripheral, which still checks its disconnection, in simulated time.
	 */
	TEST_PASS("central_aux_connect_rsp_tgta");
}

static void test_peripheral_aux_connect_rsp_tgta_main(void)
{
	struct bt_le_ext_adv *adv;
	int err;

	TEST_START("peripheral_aux_connect_rsp_tgta");

	adv = peripheral_init();

	for (uint32_t round = 0U; round < ARRAY_SIZE(tgta_rounds); round++) {
		uint8_t reason;

		round_wait(round);

		rsp_tgta = tgta_rounds[round].tgta;

		err = bt_le_ext_adv_start(adv, BT_LE_EXT_ADV_START_DEFAULT);
		TEST_ASSERT(err == 0, "Round %u: advertising failed to start (err %d)", round, err);

		/* The peripheral is connected once it has sent the AUX_CONNECT_RSP */
		err = k_sem_take(&connected_sem, K_MSEC(WAIT_MS));
		TEST_ASSERT((err == 0) && (connected_err == 0U), "Round %u: not connected", round);

		/* The Host of the central terminates a connection that its Controller
		 * has accepted. Without that, the connection of the peripheral fails
		 * to be established.
		 */
		reason = tgta_rounds[round].accepted ? BT_HCI_ERR_REMOTE_USER_TERM_CONN
						     : BT_HCI_ERR_CONN_FAIL_TO_ESTAB;

		err = k_sem_take(&disconnected_sem, K_MSEC(WAIT_MS));
		TEST_ASSERT((err == 0) && (disconnected_reason == reason),
			    "Round %u: disconnected with reason 0x%02x", round,
			    disconnected_reason);
	}

	/* The central accepts the AUX_CONNECT_RSP of the last round, and has made
	 * its checks at the time of that connection, before its termination
	 * reached the peripheral
	 */
	TEST_PASS_AND_EXIT("peripheral_aux_connect_rsp_tgta");
}

static const struct bst_test_instance test_aux_connect_preempt[] = {
	{
		.test_id = "central_aux_connect_preempt",
		.test_descr = "Initiates once per round, expects a connection on both sides.",
		.test_main_f = test_central_aux_connect_preempt_main,
	},
	{
		.test_id = "peripheral_aux_connect_preempt",
		.test_descr = "Advertises once per round, preempts the AUX_CONNECT_RSP in round 1.",
		.test_main_f = test_peripheral_aux_connect_preempt_main,
	},
	{
		.test_id = "central_aux_connect_rsp_tgta",
		.test_descr = "Initiates once per round, expects a connection in some rounds.",
		.test_main_f = test_central_aux_connect_rsp_tgta_main,
	},
	{
		.test_id = "peripheral_aux_connect_rsp_tgta",
		.test_descr = "Advertises once per round, sets the TargetA of the AUX_CONNECT_RSP.",
		.test_main_f = test_peripheral_aux_connect_rsp_tgta_main,
	},
	BSTEST_END_MARKER,
};

struct bst_test_list *test_aux_connect_preempt_install(struct bst_test_list *tests)
{
	return bst_add_tests(tests, test_aux_connect_preempt);
}

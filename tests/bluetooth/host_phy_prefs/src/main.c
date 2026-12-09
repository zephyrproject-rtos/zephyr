/*
 * Copyright (c) 2026 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Check the PHY preferences that the Host sends to the Controller, using a stub HCI driver. */

#include <errno.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/ztest.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/buf.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gap.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/drivers/bluetooth.h>
#include <zephyr/sys/byteorder.h>

#include "host/conn_internal.h"
#include "host/hci_core.h"

#define TEST_CONN_HANDLE 0x0042U

/* The last LE Set Default PHY command that the Host sent */
static struct bt_hci_cp_le_set_default_phy last_set_default_phy;
static uint32_t set_default_phy_count;

/* The last LE Set PHY command that the Host sent */
static struct bt_hci_cp_le_set_phy last_set_phy;
static uint32_t set_phy_count;

struct cmd_handler {
	uint16_t opcode;
	uint8_t len;
	void (*handler)(struct net_buf *buf, struct net_buf **evt, uint8_t len, uint16_t opcode);
};

static void *cmd_complete(struct net_buf **buf, uint8_t plen, uint16_t opcode)
{
	struct bt_hci_evt_cmd_complete *cc;
	struct bt_hci_evt_hdr *hdr;

	*buf = bt_buf_get_evt(BT_HCI_EVT_CMD_COMPLETE, false, K_FOREVER);
	hdr = net_buf_add(*buf, sizeof(*hdr));
	hdr->evt = BT_HCI_EVT_CMD_COMPLETE;
	hdr->len = sizeof(*cc) + plen;
	cc = net_buf_add(*buf, sizeof(*cc));
	cc->ncmd = 1U;
	cc->opcode = sys_cpu_to_le16(opcode);

	return net_buf_add(*buf, plen);
}

static void generic_success(struct net_buf *buf, struct net_buf **evt, uint8_t len,
			    uint16_t opcode)
{
	struct bt_hci_evt_cc_status *ccst = cmd_complete(evt, len, opcode);

	ARG_UNUSED(buf);

	(void)memset(ccst, 0U, len);
	ccst->status = BT_HCI_ERR_SUCCESS;
}

static void set_default_phy(struct net_buf *buf, struct net_buf **evt, uint8_t len,
			    uint16_t opcode)
{
	(void)memcpy(&last_set_default_phy, buf->data, sizeof(last_set_default_phy));
	set_default_phy_count++;
	generic_success(buf, evt, len, opcode);
}

static void set_phy(struct net_buf *buf, struct net_buf **evt, uint8_t len, uint16_t opcode)
{
	struct bt_hci_evt_cmd_status *cs;
	struct bt_hci_evt_hdr *hdr;

	ARG_UNUSED(len);

	(void)memcpy(&last_set_phy, buf->data, sizeof(last_set_phy));
	set_phy_count++;

	*evt = bt_buf_get_evt(BT_HCI_EVT_CMD_STATUS, false, K_FOREVER);
	hdr = net_buf_add(*evt, sizeof(*hdr));
	hdr->evt = BT_HCI_EVT_CMD_STATUS;
	hdr->len = sizeof(*cs);
	cs = net_buf_add(*evt, sizeof(*cs));
	cs->status = BT_HCI_ERR_SUCCESS;
	cs->ncmd = 1U;
	cs->opcode = sys_cpu_to_le16(opcode);
}

/* Everything is supported, so that the Host initializes without any special handling. */
static void read_supported_commands(struct net_buf *buf, struct net_buf **evt, uint8_t len,
				    uint16_t opcode)
{
	struct bt_hci_rp_read_supported_commands *rp = cmd_complete(evt, sizeof(*rp), opcode);

	ARG_UNUSED(buf);
	ARG_UNUSED(len);

	(void)memset(&rp->commands[0], 0xFFU, sizeof(rp->commands));
	rp->status = BT_HCI_ERR_SUCCESS;
}

static void read_local_features(struct net_buf *buf, struct net_buf **evt, uint8_t len,
				uint16_t opcode)
{
	struct bt_hci_rp_read_local_features *rp = cmd_complete(evt, sizeof(*rp), opcode);

	ARG_UNUSED(buf);
	ARG_UNUSED(len);

	(void)memset(&rp->features[0], 0xFFU, sizeof(rp->features));
	rp->status = BT_HCI_ERR_SUCCESS;
}

static void le_read_local_features(struct net_buf *buf, struct net_buf **evt, uint8_t len,
				   uint16_t opcode)
{
	struct bt_hci_rp_le_read_local_features *rp = cmd_complete(evt, sizeof(*rp), opcode);

	ARG_UNUSED(buf);
	ARG_UNUSED(len);

	(void)memset(&rp->features[0], 0xFFU, sizeof(rp->features));
	rp->status = BT_HCI_ERR_SUCCESS;
}

static void le_read_supp_states(struct net_buf *buf, struct net_buf **evt, uint8_t len,
				uint16_t opcode)
{
	struct bt_hci_rp_le_read_supp_states *rp = cmd_complete(evt, sizeof(*rp), opcode);

	ARG_UNUSED(buf);
	ARG_UNUSED(len);

	(void)memset(&rp->le_states, 0xFFU, sizeof(rp->le_states));
	rp->status = BT_HCI_ERR_SUCCESS;
}

static void le_read_buffer_size(struct net_buf *buf, struct net_buf **evt, uint8_t len,
				uint16_t opcode)
{
	struct bt_hci_rp_le_read_buffer_size *rp = cmd_complete(evt, sizeof(*rp), opcode);

	ARG_UNUSED(buf);
	ARG_UNUSED(len);

	rp->status = BT_HCI_ERR_SUCCESS;
	rp->le_max_len = sys_cpu_to_le16(27U);
	rp->le_max_num = 4U;
}

static const struct cmd_handler cmds[] = {
	{BT_HCI_OP_LE_READ_BUFFER_SIZE, sizeof(struct bt_hci_rp_le_read_buffer_size),
	 le_read_buffer_size},
	{BT_HCI_OP_READ_LOCAL_VERSION_INFO, sizeof(struct bt_hci_rp_read_local_version_info),
	 generic_success},
	{BT_HCI_OP_READ_SUPPORTED_COMMANDS, sizeof(struct bt_hci_rp_read_supported_commands),
	 read_supported_commands},
	{BT_HCI_OP_READ_LOCAL_FEATURES, sizeof(struct bt_hci_rp_read_local_features),
	 read_local_features},
	{BT_HCI_OP_HOST_BUFFER_SIZE, sizeof(struct bt_hci_evt_cc_status), generic_success},
	{BT_HCI_OP_SET_CTL_TO_HOST_FLOW, sizeof(struct bt_hci_evt_cc_status), generic_success},
	{BT_HCI_OP_READ_BD_ADDR, sizeof(struct bt_hci_rp_read_bd_addr), generic_success},
	{BT_HCI_OP_SET_EVENT_MASK, sizeof(struct bt_hci_evt_cc_status), generic_success},
	{BT_HCI_OP_LE_SET_EVENT_MASK, sizeof(struct bt_hci_evt_cc_status), generic_success},
	{BT_HCI_OP_LE_READ_LOCAL_FEATURES, sizeof(struct bt_hci_rp_le_read_local_features),
	 le_read_local_features},
	{BT_HCI_OP_LE_READ_SUPP_STATES, sizeof(struct bt_hci_rp_le_read_supp_states),
	 le_read_supp_states},
	{BT_HCI_OP_LE_RAND, sizeof(struct bt_hci_rp_le_rand), generic_success},
	{BT_HCI_OP_LE_SET_RANDOM_ADDRESS, sizeof(struct bt_hci_cp_le_set_random_address),
	 generic_success},
	{BT_HCI_OP_LE_READ_MAX_ADV_DATA_LEN, sizeof(struct bt_hci_rp_le_read_max_adv_data_len),
	 generic_success},
	{BT_HCI_OP_LE_SET_DEFAULT_PHY, sizeof(struct bt_hci_evt_cc_status), set_default_phy},
	{BT_HCI_OP_LE_SET_PHY, 0U, set_phy},
};

static int driver_open(const struct device *dev)
{
	ARG_UNUSED(dev);
	return 0;
}

static int driver_close(const struct device *dev)
{
	ARG_UNUSED(dev);
	return 0;
}

static int driver_send(const struct device *dev, struct net_buf *buf)
{
	struct net_buf *evt = NULL;
	struct bt_hci_cmd_hdr *chdr;
	uint16_t opcode;
	bool handled = false;
	uint8_t type = net_buf_pull_u8(buf);

	zassert_equal(type, BT_HCI_H4_CMD, "Expected command buffer, got %u", type);

	chdr = net_buf_pull_mem(buf, sizeof(*chdr));
	opcode = sys_le16_to_cpu(chdr->opcode);

	for (size_t i = 0U; i < ARRAY_SIZE(cmds); i++) {
		if (cmds[i].opcode == opcode) {
			cmds[i].handler(buf, &evt, cmds[i].len, opcode);
			handled = true;
			break;
		}
	}

	zassert_true(handled, "Unexpected HCI command 0x%04x", opcode);

	net_buf_unref(buf);
	bt_hci_recv(dev, evt);

	return 0;
}

static DEVICE_API(bt_hci, driver_api) = {
	.open = driver_open,
	.close = driver_close,
	.send = driver_send,
};

#define DT_DRV_COMPAT zephyr_bt_hci_test

#define TEST_DEVICE_INIT(inst)                                                          \
	static struct bt_hci_driver_data driver_data_##inst = {};                           \
	static const struct bt_hci_driver_config driver_config_##inst =                     \
		BT_DT_HCI_DRIVER_CONFIG_INST_GET(inst);                                         \
	DEVICE_DT_INST_DEFINE(inst, NULL, NULL, &driver_data_##inst, &driver_config_##inst, \
			      POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEVICE, &driver_api)

DT_INST_FOREACH_STATUS_OKAY(TEST_DEVICE_INIT)

static void set_le_features(bool phy_2m, bool phy_coded)
{
	(void)memset(bt_dev.le.features, 0U, sizeof(bt_dev.le.features));

	if (phy_2m) {
		bt_dev.le.features[BT_LE_FEAT_BIT_PHY_2M >> 3] |= BIT(BT_LE_FEAT_BIT_PHY_2M & 7);
	}

	if (phy_coded) {
		bt_dev.le.features[BT_LE_FEAT_BIT_PHY_CODED >> 3] |=
			BIT(BT_LE_FEAT_BIT_PHY_CODED & 7);
	}
}

/* Aliases to keep the case table compact. */
#define V70  BT_HCI_VERSION_7_0
#define V63  BT_HCI_VERSION_6_3
/* GAP preference bits (inputs to the public API) */
#define NONE BT_GAP_LE_PHY_NONE
#define G1   BT_GAP_LE_PHY_1M
#define G2   BT_GAP_LE_PHY_2M
#define GC   BT_GAP_LE_PHY_CODED
#define GS2  BT_GAP_LE_PHY_CODED_S2
#define GS8  BT_GAP_LE_PHY_CODED_S8
#define GHDT BT_GAP_LE_PHY_HDT
/* HCI preference bits (expected command parameters) */
#define H1   BT_HCI_LE_PHY_PREFER_1M
#define H2   BT_HCI_LE_PHY_PREFER_2M
#define HC   BT_HCI_LE_PHY_PREFER_CODED
#define HTX  BT_HCI_LE_PHY_TX_ANY
#define HRX  BT_HCI_LE_PHY_RX_ANY
#define GFSK (H1 | H2 | HC)

struct phy_prefs_case {
	const char *desc;
	uint8_t version;   /* bt_dev.hci_version */
	bool phy_2m;       /* Controller supports LE 2M */
	bool phy_coded;    /* Controller supports LE Coded */
	uint8_t tx_pref;   /* TX preference passed to the public API (BT_GAP_LE_PHY_*) */
	uint8_t rx_pref;   /* RX preference passed to the public API (BT_GAP_LE_PHY_*) */
	int err;           /* expected return value */
	uint8_t all_phys;  /* expected All_PHYs in the command (on success) */
	uint8_t tx_phys;   /* expected TX_PHYs in the command (on success) */
	uint8_t rx_phys;   /* expected RX_PHYs in the command (on success) */
};

static const struct phy_prefs_case test_cases[] = {
	/* v7.0: no preference in both directions is replaced with the supported GFSK PHYs, so
	 * that the Controller can not move the link to the HDT PHY.
	 */
	{"v7.0 no pref, 1M/2M/Coded",    V70, true,  true,  NONE, NONE, 0, 0, GFSK,    GFSK},
	{"v7.0 no pref, 1M only",        V70, false, false, NONE, NONE, 0, 0, H1,      H1},
	{"v7.0 no pref, 1M+2M",          V70, true,  false, NONE, NONE, 0, 0, H1 | H2, H1 | H2},
	{"v7.0 no pref, 1M+Coded",       V70, false, true,  NONE, NONE, 0, 0, H1 | HC, H1 | HC},
	/* v7.0: a preference in one direction keeps the link on a GFSK PHY, so "no preference" in
	 * the other direction is left unchanged.
	 */
	{"v7.0 tx 2M, rx no pref",       V70, true,  true,  G2,   NONE,    0, HRX, H2, 0},
	{"v7.0 tx no pref, rx 1M+Coded", V70, true,  true,  NONE, G1 | GC, 0, HTX, 0,  H1 | HC},
	{"v7.0 both explicit 1M/2M",     V70, true,  true,  G1,   G2,      0, 0,   H1, H2},
	/* v7.0: non-GFSK preference bits are rejected, not dropped. */
	{"v7.0 reject HDT tx",           V70, true,  true,  GHDT,      NONE, -EINVAL, 0, 0, 0},
	{"v7.0 reject 1M|HDT tx",        V70, true,  true,  G1 | GHDT, G1,   -EINVAL, 0, 0, 0},
	{"v7.0 reject Coded_S2 rx",      V70, true,  true,  NONE,      GS2,  -EINVAL, 0, 0, 0},
	{"v7.0 reject Coded_S8 rx",      V70, true,  true,  G2,        GS8,  -EINVAL, 0, 0, 0},
	/* Before v7.0 the Controller can not support HDT, so "no preference" is sent unchanged. */
	{"v6.3 no pref unchanged",       V63, true,  true,  NONE, NONE, 0,       HTX | HRX, 0, 0},
	{"v6.3 tx no pref, rx 2M",       V63, true,  true,  NONE, G2,   0,       HTX,       0, H2},
	{"v6.3 reject HDT tx",           V63, true,  true,  GHDT, NONE, -EINVAL, 0,         0, 0},
};

static void prepare_case(const struct phy_prefs_case *tc)
{
	set_le_features(tc->phy_2m, tc->phy_coded);
	bt_dev.hci_version = tc->version;

	(void)memset(&last_set_default_phy, 0xAAU, sizeof(last_set_default_phy));
	(void)memset(&last_set_phy, 0xAAU, sizeof(last_set_phy));
	set_default_phy_count = 0U;
	set_phy_count = 0U;
}

static void *setup(void)
{
	zassert_ok(bt_enable(NULL), "bt_enable failed");

	return NULL;
}

static void teardown(void *f)
{
	ARG_UNUSED(f);

	zassert_ok(bt_disable(), "bt_disable failed");
}

ZTEST_SUITE(host_phy_prefs, NULL, setup, NULL, NULL, teardown);

/* bt_conn_le_set_default_phy() sends LE Set Default PHY. */
static ZTEST(host_phy_prefs, test_set_default_phy)
{
	ARRAY_FOR_EACH_PTR(test_cases, tc) {
		int err;

		prepare_case(tc);

		err = bt_conn_le_set_default_phy(tc->tx_pref, tc->rx_pref);
		zassert_equal(err, tc->err, "%s: got %d, expected %d", tc->desc, err, tc->err);

		if (tc->err != 0) {
			zassert_equal(set_default_phy_count, 0U, "%s: command sent on error",
				      tc->desc);
			continue;
		}

		zassert_equal(set_default_phy_count, 1U, "%s", tc->desc);
		zassert_equal(last_set_default_phy.all_phys, tc->all_phys, "%s: all_phys",
			      tc->desc);
		zassert_equal(last_set_default_phy.tx_phys, tc->tx_phys, "%s: tx_phys", tc->desc);
		zassert_equal(last_set_default_phy.rx_phys, tc->rx_phys, "%s: rx_phys", tc->desc);
	}
}

/* bt_conn_le_phy_update() sends LE Set PHY with the same preferences. */
static ZTEST(host_phy_prefs, test_conn_le_phy_update)
{
	struct bt_conn conn = {
		.type = BT_CONN_TYPE_LE,
		.handle = TEST_CONN_HANDLE,
	};

	ARRAY_FOR_EACH_PTR(test_cases, tc) {
		struct bt_conn_le_phy_param param = {
			.options = BT_CONN_LE_PHY_OPT_NONE,
			.pref_tx_phy = tc->tx_pref,
			.pref_rx_phy = tc->rx_pref,
		};
		int err;

		prepare_case(tc);

		err = bt_conn_le_phy_update(&conn, &param);
		zassert_equal(err, tc->err, "%s: got %d, expected %d", tc->desc, err, tc->err);

		if (tc->err != 0) {
			zassert_equal(set_phy_count, 0U, "%s: command sent on error", tc->desc);
			continue;
		}

		zassert_equal(set_phy_count, 1U, "%s", tc->desc);
		zassert_equal(sys_le16_to_cpu(last_set_phy.handle), TEST_CONN_HANDLE, "%s: handle",
			      tc->desc);
		zassert_equal(last_set_phy.all_phys, tc->all_phys, "%s: all_phys", tc->desc);
		zassert_equal(last_set_phy.tx_phys, tc->tx_phys, "%s: tx_phys", tc->desc);
		zassert_equal(last_set_phy.rx_phys, tc->rx_phys, "%s: rx_phys", tc->desc);
	}
}

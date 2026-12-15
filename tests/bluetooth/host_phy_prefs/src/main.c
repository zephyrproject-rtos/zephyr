/*
 * Copyright (c) 2026 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Check the PHY preferences that the Host sends to the fake HCI controller. */

#include <errno.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/ztest.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gap.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/net_buf.h>
#include <zephyr/sys/byteorder.h>

#include <fake_hci.h>

#include "host/conn_internal.h"
#include "host/hci_core.h"

#define TEST_CONN_HANDLE 0x0042U

/* The last LE Set Default PHY command that the Host sent */
static struct bt_hci_cp_le_set_default_phy last_set_default_phy;
static uint32_t set_default_phy_count;

/* The last LE Set PHY command that the Host sent */
static struct bt_hci_cp_le_set_phy last_set_phy;
static uint32_t set_phy_count;

static bool cmd_cb(uint16_t opcode, struct net_buf *buf)
{
	switch (opcode) {
	case BT_HCI_OP_LE_SET_DEFAULT_PHY:
		zassert_equal(buf->len, sizeof(last_set_default_phy), "LE Set Default PHY length");
		(void)memcpy(&last_set_default_phy, buf->data, sizeof(last_set_default_phy));
		set_default_phy_count++;
		/* The fake controller answers with Command Complete */
		return false;
	case BT_HCI_OP_LE_SET_PHY:
		zassert_equal(buf->len, sizeof(last_set_phy), "LE Set PHY length");
		(void)memcpy(&last_set_phy, buf->data, sizeof(last_set_phy));
		set_phy_count++;
		/* The command is not answered with Command Complete */
		fake_hci_cmd_status(opcode, BT_HCI_ERR_SUCCESS);
		return true;
	default:
		return false;
	}
}

static const struct fake_hci_cb test_cb = {
	.cmd = cmd_cb,
};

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
	fake_hci_cb_set(&test_cb);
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

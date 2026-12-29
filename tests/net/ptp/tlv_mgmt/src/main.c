/*
 * Copyright (c) 2026 Powersoft S.p.A.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#include <zephyr/net/net_ip.h>
#include <zephyr/ztest.h>

#include "ds.h"
#include "tlv.h"

/* Bytes after the TLV that the parser must not touch */
#define GUARD_LEN  16
#define GUARD_BYTE 0xa5

/* MANAGEMENT TLV with a CLOCK_DESCRIPTION, as received (network byte order) */
static const uint8_t clock_desc_tlv[] = {
	0x00, 0x01,                         /* tlvType: MANAGEMENT */
	0x00, 0x2c,                         /* lengthField: 44 */
	0x00, 0x01,                         /* managementId: CLOCK_DESCRIPTION */
	0x80, 0x00,                         /* clockType: ordinary clock */
	0x03, 'p',  'h',  'y',              /* physicalLayerProtocol */
	0x00, 0x06,                         /* physicalAddressLength */
	0x00, 0x11, 0x22, 0x33, 0x44, 0x55, /* physicalAddress */
	0x00, 0x01, 0x00, 0x04,             /* protocolAddress: UDP/IPv4, 4 bytes */
	192,  168,  1,    10,               /* protocolAddress: address */
	0x00, 0x04, 0x9f, 0x00,             /* manufacturerIdentity, reserved */
	0x03, 'p',  'r',  'd',              /* productDescription */
	0x01, '1',                          /* revisionData */
	0x03, 'u',  's',  'r',              /* userDescription */
	0x00, 0x1b, 0x19, 0x00, 0x01, 0x00, /* profileIdentity */
};

/* MANAGEMENT TLV with a USER_DESCRIPTION, as received */
static const uint8_t user_desc_tlv[] = {
	0x00, 0x01,           /* tlvType: MANAGEMENT */
	0x00, 0x06,           /* lengthField: 6 */
	0x00, 0x02,           /* managementId: USER_DESCRIPTION */
	0x03, 'a',  'b', 'c', /* userDescription */
};

static uint8_t rx_buf[64 + GUARD_LEN] __aligned(4);

/* What msg.c does before it hands a TLV to ptp_tlv_post_recv() */
static struct ptp_tlv_container *receive_tlv(const uint8_t *wire, size_t len)
{
	struct ptp_tlv_container *container = ptp_tlv_alloc();

	zassert_not_null(container, "no TLV container");
	zassert_true(len + GUARD_LEN <= sizeof(rx_buf), "test TLV too long");

	memset(rx_buf, GUARD_BYTE, sizeof(rx_buf));
	memcpy(rx_buf, wire, len);

	container->tlv = (struct ptp_tlv *)rx_buf;
	container->tlv->type = net_ntohs(container->tlv->type);
	container->tlv->length = net_ntohs(container->tlv->length);

	return container;
}

static void assert_guard_intact(size_t len)
{
	for (size_t i = len; i < sizeof(rx_buf); i++) {
		zassert_equal(rx_buf[i], GUARD_BYTE, "byte %zu after the TLV was written", i - len);
	}
}

/*
 * The parsed fields are kept in the container that holds the TLV, and point into the
 * received bytes. The received bytes change only where they are converted to host order.
 */
ZTEST(ptp_tlv_mgmt, test_clock_description_is_parsed_into_container)
{
	struct ptp_tlv_container *container = receive_tlv(clock_desc_tlv, sizeof(clock_desc_tlv));
	struct ptp_tlv_mgmt_clock_desc *desc = &container->clock_desc;
	int ret = ptp_tlv_post_recv(&container->tlv);

	zassert_equal(ret, 0, "parse failed with %d", ret);

	zassert_equal_ptr(desc->type, &rx_buf[6], "clockType not in the received TLV");
	zassert_equal(*desc->type, 0x8000, "clockType 0x%04x", *desc->type);
	zassert_equal_ptr(desc->phy_protocol, &rx_buf[8], "physicalLayerProtocol");
	zassert_equal(desc->phy_protocol->length, 3, "physicalLayerProtocol length");
	zassert_equal(*desc->phy_addr_len, 6, "physicalAddressLength %u", *desc->phy_addr_len);
	zassert_equal_ptr(desc->phy_addr, &rx_buf[14], "physicalAddress");
	zassert_equal(desc->protocol_addr->protocol, 1, "networkProtocol");
	zassert_equal(desc->protocol_addr->addr_len, 4, "addressLength");
	zassert_equal_ptr(desc->manufacturer_id, &rx_buf[28], "manufacturerIdentity");
	zassert_equal(desc->product_desc->length, 3, "productDescription length");
	zassert_equal(desc->revision_data->length, 1, "revisionData length");
	zassert_mem_equal(desc->user_desc->text, "usr", 3, "userDescription");
	zassert_equal_ptr(desc->profile_id, &rx_buf[42], "profileIdentity");

	/* Text fields are not converted, so they must be exactly as received */
	zassert_mem_equal(&rx_buf[8], &clock_desc_tlv[8], 4, "physicalLayerProtocol changed");
	zassert_mem_equal(&rx_buf[28], &clock_desc_tlv[28], 20, "trailing fields changed");
	assert_guard_intact(sizeof(clock_desc_tlv));

	ptp_tlv_free(container);
}

/* A received CLOCK_DESCRIPTION goes back to the same bytes when it is sent on */
ZTEST(ptp_tlv_mgmt, test_clock_description_round_trip)
{
	struct ptp_tlv_container *container = receive_tlv(clock_desc_tlv, sizeof(clock_desc_tlv));
	int ret = ptp_tlv_post_recv(&container->tlv);

	zassert_equal(ret, 0, "parse failed with %d", ret);

	ptp_tlv_pre_send(&container->tlv);

	zassert_mem_equal(rx_buf, clock_desc_tlv, sizeof(clock_desc_tlv),
			  "TLV differs from the received one after pre_send");
	assert_guard_intact(sizeof(clock_desc_tlv));

	ptp_tlv_free(container);
}

ZTEST(ptp_tlv_mgmt, test_user_description_is_parsed_into_container)
{
	struct ptp_tlv_container *container = receive_tlv(user_desc_tlv, sizeof(user_desc_tlv));
	int ret = ptp_tlv_post_recv(&container->tlv);

	zassert_equal(ret, 0, "parse failed with %d", ret);
	zassert_equal_ptr(container->clock_desc.user_desc, &rx_buf[6], "userDescription");
	zassert_equal(container->clock_desc.user_desc->length, 3, "userDescription length");
	assert_guard_intact(sizeof(user_desc_tlv));

	ptp_tlv_free(container);
}

ZTEST(ptp_tlv_mgmt, test_management_error_status_without_display_data_round_trip)
{
	static const uint8_t mgmt_err_tlv[] = {
		0x00, 0x02,             /* tlvType: MANAGEMENT_ERROR_STATUS */
		0x00, 0x08,             /* lengthField: 8 (no displayData) */
		0x00, 0x06,             /* managementErrorId: NOT_SUPPORTED */
		0x00, 0x01,             /* managementId: CLOCK_DESCRIPTION */
		0x00, 0x00, 0x00, 0x00, /* reserved */
	};
	struct ptp_tlv_container *container = receive_tlv(mgmt_err_tlv, sizeof(mgmt_err_tlv));
	struct ptp_tlv_mgmt_err *mgmt_err;
	int ret = ptp_tlv_post_recv(&container->tlv);

	zassert_equal(ret, 0, "parse failed with %d", ret);
	mgmt_err = (struct ptp_tlv_mgmt_err *)container->tlv;
	zassert_equal(mgmt_err->err_id, PTP_MGMT_ERR_NOT_SUPPORTED,
		      "unexpected managementErrorId 0x%04x", mgmt_err->err_id);
	zassert_equal(mgmt_err->id, PTP_MGMT_CLOCK_DESCRIPTION, "unexpected managementId 0x%04x",
		      mgmt_err->id);
	assert_guard_intact(sizeof(mgmt_err_tlv));

	ptp_tlv_pre_send(&container->tlv);

	zassert_mem_equal(rx_buf, mgmt_err_tlv, sizeof(mgmt_err_tlv),
			  "TLV differs from the received one after pre_send");
	assert_guard_intact(sizeof(mgmt_err_tlv));

	ptp_tlv_free(container);
}

ZTEST(ptp_tlv_mgmt, test_management_error_status_short_tlv_is_rejected)
{
	static const uint8_t short_mgmt_err_tlv[] = {
		0x00, 0x02, /* tlvType: MANAGEMENT_ERROR_STATUS */
		0x00, 0x06, /* lengthField: 6 (shorter than fixed fields) */
		0x00, 0x06, /* managementErrorId */
		0x00, 0x01, /* managementId */
		0x00, 0x00, /* truncated reserved */
	};
	struct ptp_tlv_container *container =
		receive_tlv(short_mgmt_err_tlv, sizeof(short_mgmt_err_tlv));
	int ret = ptp_tlv_post_recv(&container->tlv);

	zassert_equal(ret, -EBADMSG, "short management error TLV should be rejected");
	assert_guard_intact(sizeof(short_mgmt_err_tlv));

	ptp_tlv_free(container);
}

/* Send a data set, given in host byte order, and compare the bytes with the expected ones */
static void assert_data_set_sent(enum ptp_mgmt_id id, const void *data, const uint8_t *wire,
				 size_t len)
{
	struct ptp_tlv_container *container = ptp_tlv_alloc();
	struct ptp_tlv_mgmt *mgmt = (struct ptp_tlv_mgmt *)rx_buf;

	zassert_not_null(container, "no TLV container");
	zassert_true(sizeof(*mgmt) + len + GUARD_LEN <= sizeof(rx_buf), "test TLV too long");

	memset(rx_buf, GUARD_BYTE, sizeof(rx_buf));
	mgmt->type = PTP_TLV_TYPE_MANAGEMENT;
	mgmt->length = sizeof(mgmt->id) + len;
	mgmt->id = id;
	memcpy(mgmt->data, data, len);
	container->tlv = (struct ptp_tlv *)rx_buf;

	ptp_tlv_pre_send(&container->tlv);

	zassert_mem_equal(mgmt->data, wire, len, "wrong bytes for management ID 0x%04x", id);
	assert_guard_intact(sizeof(*mgmt) + len);

	ptp_tlv_free(container);
}

ZTEST(ptp_tlv_mgmt, test_current_data_set_is_sent_in_network_order)
{
	static const uint8_t wire[] = {
		0x12, 0x34,                                     /* stepsRemoved */
		0xfe, 0xfd, 0xfc, 0xfb, 0xfa, 0xf9, 0xf8, 0xf8, /* offsetFromTT */
		0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, /* meanDelay */
	};
	const struct ptp_tlv_current_ds data = {
		.steps_rm = 0x1234,
		.offset_from_tt = -0x0102030405060708LL,
		.mean_delay = 0x1112131415161718LL,
	};

	BUILD_ASSERT(sizeof(data) == sizeof(wire));
	assert_data_set_sent(PTP_MGMT_CURRENT_DATA_SET, &data, wire, sizeof(wire));
}

ZTEST(ptp_tlv_mgmt, test_parent_data_set_is_sent_in_network_order)
{
	static const uint8_t wire[] = {
		1,    2,    3,    4,    5, 6, 7, 8, /* parentPortIdentity: clockIdentity */
		0x01, 0x02,                         /* parentPortIdentity: portNumber */
		0,    0,                            /* parentStats, reserved */
		0xab, 0xcd,                         /* observedParentOffsetScaledLogVariance */
		0x7f, 0x01, 0x02, 0x03,             /* observedParentClockPhaseChangeRate */
		100,                                /* grandmasterPriority1 */
		6,    0x21, 0x4e, 0x5d,             /* grandmasterClockQuality */
		101,                                /* grandmasterPriority2 */
		8,    7,    6,    5,    4, 3, 2, 1, /* grandmasterIdentity */
	};
	const struct ptp_tlv_parent_ds data = {
		.port_id = {.clk_id = {{1, 2, 3, 4, 5, 6, 7, 8}}, .port_number = 0x0102},
		.obsreved_parent_offset_scaled_log_variance = 0xabcd,
		.obsreved_parent_clk_phase_change_rate = 0x7f010203,
		.gm_priority1 = 100,
		.gm_clk_quality = {.cls = 6,
				   .accuracy = 0x21,
				   .offset_scaled_log_variance = 0x4e5d},
		.gm_priority2 = 101,
		.gm_id = {{8, 7, 6, 5, 4, 3, 2, 1}},
	};

	BUILD_ASSERT(sizeof(data) == sizeof(wire));
	assert_data_set_sent(PTP_MGMT_PARENT_DATA_SET, &data, wire, sizeof(wire));
}

ZTEST(ptp_tlv_mgmt, test_port_data_set_is_sent_in_network_order)
{
	static const uint8_t wire[] = {
		1,    2,    3,    4,    5,    6,    7,    8,    /* clockIdentity */
		0x01, 0x02,                                     /* portNumber */
		9,                                              /* portState */
		0xff,                                           /* logMinDelayReqInterval */
		0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, /* meanLinkDelay */
		1,                                              /* logAnnounceInterval */
		3,                                              /* announceReceiptTimeout */
		0xfe,                                           /* logSyncInterval */
		2,                                              /* delayMechanism */
		0xfd,                                           /* logMinPdelayReqInterval */
		0x12,                                           /* versionNumber */
	};
	const struct ptp_tlv_port_ds data = {
		.id = {.clk_id = {{1, 2, 3, 4, 5, 6, 7, 8}}, .port_number = 0x0102},
		.state = 9,
		.log_min_delay_req_interval = -1,
		.mean_link_delay = 0x1112131415161718LL,
		.log_announce_interval = 1,
		.announce_receipt_timeout = 3,
		.log_sync_interval = -2,
		.delay_mechanism = PTP_DM_P2P,
		.log_min_pdelay_req_interval = -3,
		.version = 0x12,
	};

	BUILD_ASSERT(sizeof(data) == sizeof(wire));
	assert_data_set_sent(PTP_MGMT_PORT_DATA_SET, &data, wire, sizeof(wire));
}

ZTEST_SUITE(ptp_tlv_mgmt, NULL, NULL, NULL, NULL, NULL);

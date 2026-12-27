/*
 * Copyright (c) 2026 Embeint Inc
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "network_server.h"
#include "test_common.h"
#include "region/test_region.h"

#include <zephyr/drivers/lora/lora_fake.h>
#include <zephyr/lorawan/lorawan.h>
#include <zephyr/ztest.h>

/* TxParamSetupReq and TxParamSetupAns (LoRaWAN L2 1.0.4 section 5.8) */
#define TX_PARAM_SETUP_CID 0x09U
#define TX_PARAM_DL_DWELL  BIT(5)
#define TX_PARAM_UL_DWELL  BIT(4)

/* MaxEIRP indices */
#define MAX_EIRP_8_DBM  0U
#define MAX_EIRP_16_DBM 5U
#define MAX_EIRP_36_DBM 15U

static const uint8_t tx_param_setup_ans[] = {TX_PARAM_SETUP_CID};

static void skip_without_tx_param_setup(void)
{
	if (!test_region_get()->has_tx_param_setup) {
		ztest_test_skip();
	}
}

/* Deliver a TxParamSetupReq in RX1 of an unconfirmed uplink */
static void send_tx_param_setup_req(uint8_t param)
{
	const uint8_t req[] = {TX_PARAM_SETUP_CID, param};

	network_server_prepare_mac_command_downlink(1U, req, sizeof(req), APP_PORT, app_payload,
						    sizeof(app_payload));
}

static void send_uplink(void)
{
	zassert_ok(
		lorawan_send(APP_PORT, app_payload, sizeof(app_payload), LORAWAN_MSG_UNCONFIRMED));
	zassert_equal(fake_lora_send_async_fake.call_count, 1U);
}

/* Prepare an uplink that receives no downlink and carries TxParamSetupAns */
static void prepare_answer_uplink(void)
{
	network_server_prepare_uplink_no_response(LORAWAN_MSG_UNCONFIRMED, APP_PORT, app_payload,
						  sizeof(app_payload));
	network_server_expect_uplink_fopts(tx_param_setup_ans, sizeof(tx_param_setup_ans));
}

ZTEST(lorawan_native_tx_param_setup, test_ignored_without_dwell_time)
{
	if (test_region_get()->has_tx_param_setup) {
		ztest_test_skip();
	}

	prepare_send_test();
	send_tx_param_setup_req(TX_PARAM_DL_DWELL | TX_PARAM_UL_DWELL | MAX_EIRP_8_DBM);
	send_uplink();

	/* Nothing changes and nothing is answered */
	network_server_prepare_uplink_no_response(LORAWAN_MSG_UNCONFIRMED, APP_PORT, app_payload,
						  sizeof(app_payload));
	send_uplink();
	zassert_equal(lorawan_get_min_datarate(), LORAWAN_DR_0);
}

ZTEST(lorawan_native_tx_param_setup, test_answer_until_downlink)
{
	skip_without_tx_param_setup();
	prepare_send_test();
	send_tx_param_setup_req(MAX_EIRP_16_DBM);
	send_uplink();

	/* The answer repeats while no downlink arrives */
	prepare_answer_uplink();
	send_uplink();

	network_server_prepare_downlink(1U, APP_PORT, app_payload, sizeof(app_payload));
	network_server_expect_uplink_fopts(tx_param_setup_ans, sizeof(tx_param_setup_ans));
	send_uplink();

	/* The downlink ends it */
	network_server_prepare_uplink_no_response(LORAWAN_MSG_UNCONFIRMED, APP_PORT, app_payload,
						  sizeof(app_payload));
	send_uplink();
}

ZTEST(lorawan_native_tx_param_setup, test_uplink_dwell_time)
{
	const struct test_region *region = test_region_get();
	uint8_t payload[UINT8_MAX] = {0};
	uint8_t max_next_payload;
	uint8_t max_payload;

	skip_without_tx_param_setup();
	prepare_send_test();
	zassert_equal(lorawan_get_min_datarate(), LORAWAN_DR_0);
	send_tx_param_setup_req(TX_PARAM_UL_DWELL | MAX_EIRP_16_DBM);
	send_uplink();

	/* The limit raises the minimum and current datarate */
	zassert_equal(lorawan_get_min_datarate(), region->ul_dwell_min_datarate);
	zassert_equal(lorawan_set_datarate(region->ul_dwell_min_datarate - 1), -EINVAL);

	/* and lowers the payload limit, with the pending answer in FOpts */
	lorawan_get_payload_sizes(&max_next_payload, &max_payload);
	zassert_equal(max_payload, region->ul_dwell_min_datarate_max_payload);
	zassert_equal(max_next_payload, max_payload - sizeof(tx_param_setup_ans));
	zassert_equal(lorawan_send(APP_PORT, payload, max_payload, LORAWAN_MSG_UNCONFIRMED),
		      -EMSGSIZE);

	prepare_answer_uplink();
	network_server_expect_uplink_datarate(region->ul_dwell_min_datarate);
	send_uplink();
}

ZTEST(lorawan_native_tx_param_setup, test_downlink_dwell_time)
{
	skip_without_tx_param_setup();
	prepare_send_test();

	/* DR2 with the RX1DROffset of 1 puts RX1 below DR2 without the limit */
	zassert_ok(lorawan_set_datarate(LORAWAN_DR_2));
	send_tx_param_setup_req(TX_PARAM_DL_DWELL | MAX_EIRP_16_DBM);
	network_server_expect_uplink_datarate(LORAWAN_DR_2);
	send_uplink();

	prepare_answer_uplink();
	network_server_expect_uplink_datarate(LORAWAN_DR_2);
	network_server_expect_dl_dwell_time(true);
	send_uplink();
	zassert_equal(fake_lora_recv_fake.call_count, 2U);
}

ZTEST(lorawan_native_tx_param_setup, test_max_eirp)
{
	skip_without_tx_param_setup();
	prepare_send_test();
	send_tx_param_setup_req(MAX_EIRP_8_DBM);
	send_uplink();

	/* A lower MaxEIRP lowers the TX power */
	send_tx_param_setup_req(MAX_EIRP_36_DBM);
	network_server_expect_uplink_fopts(tx_param_setup_ans, sizeof(tx_param_setup_ans));
	network_server_expect_tx_power(8);
	send_uplink();

	/* A MaxEIRP above the band's maximum leaves the band's maximum */
	prepare_answer_uplink();
	send_uplink();
}

ZTEST(lorawan_native_tx_param_setup, test_rejoin_restores_defaults)
{
	skip_without_tx_param_setup();
	prepare_send_test();
	send_tx_param_setup_req(TX_PARAM_DL_DWELL | TX_PARAM_UL_DWELL | MAX_EIRP_8_DBM);
	send_uplink();

	/* The new session starts without limits and without an answer pending */
	run_successful_join(1U);
	zassert_equal(lorawan_get_min_datarate(), LORAWAN_DR_0);
	zassert_ok(lorawan_set_datarate(LORAWAN_DR_0));

	network_server_prepare_uplink_no_response(LORAWAN_MSG_UNCONFIRMED, APP_PORT, app_payload,
						  sizeof(app_payload));
	send_uplink();
}

ZTEST_SUITE(lorawan_native_tx_param_setup, NULL, NULL, lorawan_native_before,
	    lorawan_native_after, NULL);

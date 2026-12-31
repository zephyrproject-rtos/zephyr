/*
 * Copyright (c) 2026 RAKwireless Technology Limited
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/sys/byteorder.h>
#include <zephyr/ztest.h>

#include "lorawan.h"
#include "mac/mac_commands.h"
#include "region/region.h"

/* TxParamSetupReq, and the answer it is owed */
#define CID_TX_PARAM_SETUP	0x09
#define TX_PARAM_DL_DWELL	BIT(5)
#define TX_PARAM_UL_DWELL	BIT(4)

#define CID_LINK_CHECK		0x02
#define CID_DEVICE_TIME		0x0d
#define CID_LINK_ADR		0x03
#define CID_DEV_STATUS		0x06

/* RadioStatus holds the SNR in six signed bits, so it spans -32 to 31 */
#define DEV_STATUS_SNR_MASK	0x3f
#define DEV_STATUS_SNR_MIN	0x20
#define DEV_STATUS_SNR_MAX	0x1f
#define DEV_STATUS_NO_BATTERY	0xff
#define DEV_STATUS_STUB_BATTERY	142

/* LinkADRAns status bits */
#define LINK_ADR_ANS_CH_MASK	BIT(0)
#define LINK_ADR_ANS_DR		BIT(1)
#define LINK_ADR_ANS_POWER	BIT(2)
#define LINK_ADR_ANS_OK		(LINK_ADR_ANS_CH_MASK | LINK_ADR_ANS_DR | LINK_ADR_ANS_POWER)

/* DataRate, TXPower and NbTrans all take this to mean "leave it alone" */
#define LINK_ADR_KEEP		0x0f

/* The TS001 5.9 worked example, Friday 12 February 2016 at 14:24:31 UTC */
#define DEVICE_TIME_GPS_S	1139322288U

/*
 * A region that caps the dwell time, and one that does not. Their presence
 * decides whether the command is taken; the floored pair below also gives
 * the lookups an answer, so the datarate floor is visible.
 */
static int stub_tx_params(uint8_t dr, uint8_t tx_power_idx, struct lwan_dr_params *p,
			  int8_t *power_dbm)
{
	ARG_UNUSED(dr);
	ARG_UNUSED(tx_power_idx);
	ARG_UNUSED(p);
	ARG_UNUSED(power_dbm);

	return 0;
}

static int stub_rx1_params(uint32_t tx_freq, uint8_t tx_dr, uint8_t offset, uint32_t *rx1_freq,
			   struct lwan_dr_params *p)
{
	ARG_UNUSED(tx_freq);
	ARG_UNUSED(tx_dr);
	ARG_UNUSED(offset);
	ARG_UNUSED(rx1_freq);
	ARG_UNUSED(p);

	return 0;
}

static const struct lwan_region_ops capped_ops = {
	.get_tx_params = stub_tx_params,
	.get_rx1_params = stub_rx1_params,
	.get_dwell_tx_params = stub_tx_params,
	.get_dwell_rx1_params = stub_rx1_params,
};

static const struct lwan_region_ops uncapped_ops = {
	.get_tx_params = stub_tx_params,
	.get_rx1_params = stub_rx1_params,
};

/* A band whose TXPower ladder starts at 30 dBm and steps 2 dB per index */
#define EIRP_REGION_MAX_DBM 30

static int eirp_tx_params(uint8_t dr, uint8_t tx_power_idx, struct lwan_dr_params *p,
			  int8_t *power_dbm)
{
	ARG_UNUSED(dr);
	ARG_UNUSED(p);

	*power_dbm = EIRP_REGION_MAX_DBM - (int8_t)(2 * tx_power_idx);
	return 0;
}

static const struct lwan_region_ops eirp_ops = {
	.max_eirp_dbm = EIRP_REGION_MAX_DBM,
	.get_tx_params = eirp_tx_params,
	.get_rx1_params = stub_rx1_params,
	.get_dwell_tx_params = eirp_tx_params,
	.get_dwell_rx1_params = stub_rx1_params,
};

/* Datarate the floored region refuses below while the cap is in force */
#define FLOORED_DWELL_MIN_DR 2

static int floored_dwell_tx_params(uint8_t dr, uint8_t tx_power_idx, struct lwan_dr_params *p,
				   int8_t *power_dbm)
{
	if (dr < FLOORED_DWELL_MIN_DR) {
		return -EINVAL;
	}

	return stub_tx_params(dr, tx_power_idx, p, power_dbm);
}

static const struct lwan_region_ops floored_ops = {
	.get_tx_params = stub_tx_params,
	.get_rx1_params = stub_rx1_params,
	.get_dwell_tx_params = floored_dwell_tx_params,
	.get_dwell_rx1_params = stub_rx1_params,
};

/*
 * A band the ADR tests drive: six uplink datarates, a power ladder of
 * eight steps and four channels a LinkADRReq can switch on and off. Its
 * mask control values stand for the dynamic plan, where zero addresses
 * the first sixteen channels and anything above one is reserved.
 */
#define ADR_REGION_DR_COUNT	6
#define ADR_REGION_MAX_POWER	7
#define ADR_REGION_CHANNELS	4

static int adr_apply_channel_mask(struct lwan_channel *ch, size_t count, uint8_t ch_mask_cntl,
				  uint16_t ch_mask)
{
	if (ch_mask_cntl != 0) {
		return -EINVAL;
	}

	if ((ch_mask & GENMASK(count - 1, 0)) == 0) {
		return -EINVAL;
	}

	for (size_t i = 0; i < count; i++) {
		ch[i].enabled = (ch_mask & BIT(i)) != 0;
	}

	return 0;
}

static const struct lwan_region_ops adr_ops = {
	.ul_dr_count = ADR_REGION_DR_COUNT,
	.max_tx_power_idx = ADR_REGION_MAX_POWER,
	.get_tx_params = stub_tx_params,
	.get_rx1_params = stub_rx1_params,
	.apply_adr_channel_mask = adr_apply_channel_mask,
};

static struct lwan_ctx ctx;

static void feed(uint8_t param)
{
	uint8_t fopts[] = {CID_TX_PARAM_SETUP, param};

	(void)mac_cmd_process_dl_fopts(&ctx, fopts, sizeof(fopts), 0);
}

static void feed_device_time(uint32_t seconds, uint8_t frac)
{
	uint8_t fopts[] = {CID_DEVICE_TIME, 0, 0, 0, 0, frac};

	sys_put_le32(seconds, &fopts[1]);

	(void)mac_cmd_process_dl_fopts(&ctx, fopts, sizeof(fopts), 0);
}

/* Fill one LinkADRReq into @p out, which holds five bytes */
static void put_link_adr(uint8_t *out, uint8_t dr, uint8_t power, uint16_t ch_mask,
			 uint8_t ch_mask_cntl, uint8_t nb_trans)
{
	out[0] = CID_LINK_ADR;
	out[1] = (uint8_t)((dr << 4) | power);
	sys_put_le16(ch_mask, &out[2]);
	out[4] = (uint8_t)((ch_mask_cntl << 4) | nb_trans);
}

static void feed_link_adr(uint8_t dr, uint8_t power, uint16_t ch_mask, uint8_t ch_mask_cntl,
			  uint8_t nb_trans)
{
	uint8_t fopts[5];

	put_link_adr(fopts, dr, power, ch_mask, ch_mask_cntl, nb_trans);

	(void)mac_cmd_process_dl_fopts(&ctx, fopts, sizeof(fopts), 0);
}

static unsigned int dr_changed_calls;
static enum lorawan_datarate dr_changed_last;

static void stub_dr_changed(enum lorawan_datarate dr)
{
	dr_changed_calls++;
	dr_changed_last = dr;
}

static void feed_dev_status(int8_t snr)
{
	uint8_t fopts[] = {CID_DEV_STATUS};

	(void)mac_cmd_process_dl_fopts(&ctx, fopts, sizeof(fopts), snr);
}

static uint8_t stub_battery_level(void)
{
	return DEV_STATUS_STUB_BATTERY;
}

/* Put the context on the ADR band with every channel switched on */
static void use_adr_region(void)
{
	ctx.region = &adr_ops;
	ctx.channel_count = ADR_REGION_CHANNELS;

	for (size_t i = 0; i < ADR_REGION_CHANNELS; i++) {
		ctx.channels[i].enabled = true;
		ctx.channels[i].min_dr = 0;
		ctx.channels[i].max_dr = ADR_REGION_DR_COUNT - 1;
	}

	ctx.mac.adr_enabled = true;
}

static void before(void *unused)
{
	ARG_UNUSED(unused);

	memset(&ctx, 0, sizeof(ctx));
	ctx.region = &capped_ops;
	ctx.mac.nb_trans = 1;
	dr_changed_calls = 0;
	dr_changed_last = LORAWAN_DR_0;
	/* The registrations outlive the context, so clear them too. */
	lorawan_register_dr_changed_callback(NULL);
	mac_cmd_set_battery_level_cb(NULL);
}

ZTEST(lorawan_native_mac, test_tx_param_setup_sets_dwell)
{
	feed(TX_PARAM_UL_DWELL | TX_PARAM_DL_DWELL | 5U);

	zassert_true(ctx.mac.ul_dwell_time);
	zassert_true(ctx.mac.dl_dwell_time);
	zassert_equal(ctx.mac.max_eirp_dbm, 16);
	zassert_true(ctx.mac.tx_param_setup_ans_pending);
}

ZTEST(lorawan_native_mac, test_tx_param_setup_clears_dwell)
{
	feed(TX_PARAM_UL_DWELL | TX_PARAM_DL_DWELL | 5U);
	feed(0U);

	zassert_false(ctx.mac.ul_dwell_time);
	zassert_false(ctx.mac.dl_dwell_time);
}

ZTEST(lorawan_native_mac, test_tx_param_setup_eirp_table)
{
	/* The index reaches both ends of the TS001 MaxEIRP table. */
	feed(0U);
	zassert_equal(ctx.mac.max_eirp_dbm, 8);

	feed(15U);
	zassert_equal(ctx.mac.max_eirp_dbm, 36);
}

ZTEST(lorawan_native_mac, test_tx_param_setup_uplink_only_dwell)
{
	feed(TX_PARAM_UL_DWELL | 5U);

	zassert_true(ctx.mac.ul_dwell_time);
	zassert_false(ctx.mac.dl_dwell_time);
}

ZTEST(lorawan_native_mac, test_uncapped_region_ignores_the_command)
{
	ctx.region = &uncapped_ops;

	feed(TX_PARAM_UL_DWELL | TX_PARAM_DL_DWELL | 15U);

	zassert_false(ctx.mac.ul_dwell_time);
	zassert_false(ctx.mac.dl_dwell_time);
	zassert_equal(ctx.mac.max_eirp_dbm, 0);
	zassert_false(ctx.mac.tx_param_setup_ans_pending, "an unanswered command was answered");
}

ZTEST(lorawan_native_mac, test_answer_rides_the_next_uplink)
{
	uint8_t fopts[LWAN_MAX_FOPTS_LEN];
	size_t len;

	feed(TX_PARAM_UL_DWELL | 5U);
	zassert_equal(mac_cmd_next_ul_fopts_len(&ctx), 1);

	len = mac_cmd_build_ul_fopts(&ctx, fopts, sizeof(fopts));
	zassert_equal(len, 1);
	zassert_equal(fopts[0], CID_TX_PARAM_SETUP);
}

ZTEST(lorawan_native_mac, test_answer_survives_a_failed_uplink)
{
	uint8_t fopts[LWAN_MAX_FOPTS_LEN];

	feed(TX_PARAM_UL_DWELL | 5U);
	(void)mac_cmd_build_ul_fopts(&ctx, fopts, sizeof(fopts));

	/* No commit: the transmission failed, so the answer is still owed. */
	zassert_true(ctx.mac.tx_param_setup_ans_pending);
	zassert_equal(mac_cmd_next_ul_fopts_len(&ctx), 1);
}

/* TS001 5.8: the answer rides every uplink until a Class A downlink arrives. */
ZTEST(lorawan_native_mac, test_answer_repeats_until_a_downlink)
{
	uint8_t fopts[LWAN_MAX_FOPTS_LEN];

	feed(TX_PARAM_UL_DWELL | 5U);

	for (int i = 0; i < 3; i++) {
		zassert_equal(mac_cmd_build_ul_fopts(&ctx, fopts, sizeof(fopts)), 1,
			      "uplink %d", i);
		zassert_equal(fopts[0], CID_TX_PARAM_SETUP, "uplink %d", i);
		mac_cmd_commit_ul_fopts(&ctx);
		zassert_true(ctx.mac.tx_param_setup_ans_pending, "uplink %d", i);
		zassert_equal(mac_cmd_next_ul_fopts_len(&ctx), 1, "uplink %d", i);
	}

	mac_cmd_dl_received(&ctx);

	zassert_false(ctx.mac.tx_param_setup_ans_pending);
	zassert_equal(mac_cmd_next_ul_fopts_len(&ctx), 0);
	zassert_equal(mac_cmd_build_ul_fopts(&ctx, fopts, sizeof(fopts)), 0);
}

/*
 * The downlink that carries the request is not the one that acknowledges
 * the answer, so an answer is still owed after it.
 */
ZTEST(lorawan_native_mac, test_a_request_outlives_its_own_downlink)
{
	mac_cmd_dl_received(&ctx);
	feed(TX_PARAM_UL_DWELL | 5U);

	zassert_true(ctx.mac.tx_param_setup_ans_pending);
}

/*
 * TS001 5.8: the device uses the lower of the band's maximum EIRP and the
 * one the command named, and the TXPower index counts down from that, so a
 * lowered ceiling moves the whole ladder rather than trimming its bottom.
 */
ZTEST(lorawan_native_mac, test_max_eirp_moves_the_whole_power_ladder)
{
	struct lwan_dr_params p;
	int8_t power;

	ctx.region = &eirp_ops;

	/* Coded value 7 is 20 dBm, below the band's 30. */
	feed(7U);

	for (uint8_t idx = 0; idx <= 7; idx++) {
		zassert_ok(lwan_region_tx_params(&ctx, 0, idx, &p, &power), "index %u", idx);
		zassert_equal(power, 20 - 2 * idx, "index %u", idx);
	}
}

/* A ceiling at or above the band's own leaves the ladder alone. */
ZTEST(lorawan_native_mac, test_max_eirp_above_the_band_changes_nothing)
{
	struct lwan_dr_params p;
	int8_t power;

	ctx.region = &eirp_ops;

	/* Coded value 13 is 30 dBm, the band's own maximum. */
	feed(13U);

	zassert_ok(lwan_region_tx_params(&ctx, 0, 3, &p, &power));
	zassert_equal(power, EIRP_REGION_MAX_DBM - 6);
}

ZTEST(lorawan_native_mac, test_answer_goes_out_before_a_request)
{
	uint8_t fopts[LWAN_MAX_FOPTS_LEN];
	size_t len;

	ctx.mac.link_check_pending = true;
	feed(TX_PARAM_UL_DWELL | 5U);

	len = mac_cmd_build_ul_fopts(&ctx, fopts, sizeof(fopts));
	zassert_equal(len, 2);
	zassert_equal(fopts[0], CID_TX_PARAM_SETUP, "the answer did not go first");
}

ZTEST(lorawan_native_mac, test_min_datarate_follows_the_dwell_time)
{
	ctx.region = &floored_ops;

	zassert_equal(lwan_region_min_dr(&ctx), 0,
		      "no cap in force, DR0 carries a payload");

	ctx.mac.ul_dwell_time = true;
	zassert_equal(lwan_region_min_dr(&ctx), FLOORED_DWELL_MIN_DR,
		      "the cap leaves DR0 and DR1 without a payload");
}

ZTEST(lorawan_native_mac, test_min_datarate_of_an_uncapped_region)
{
	ctx.region = &uncapped_ops;
	ctx.mac.ul_dwell_time = true;

	/* No dwell lookup to route to, so the plain one answers. */
	zassert_equal(lwan_region_min_dr(&ctx), 0);
}

ZTEST(lorawan_native_mac, test_a_dwell_cap_raises_the_datarate)
{
	ctx.region = &floored_ops;
	ctx.current_dr = LORAWAN_DR_0;

	feed(TX_PARAM_UL_DWELL);

	zassert_equal(ctx.current_dr, FLOORED_DWELL_MIN_DR,
		      "a session on DR0 cannot transmit under the cap");
}

ZTEST(lorawan_native_mac, test_lifting_a_dwell_cap_leaves_the_datarate)
{
	ctx.region = &floored_ops;
	ctx.current_dr = LORAWAN_DR_5;

	feed(0);

	zassert_equal(ctx.current_dr, LORAWAN_DR_5,
		      "lifting the cap only widens the choice");
}

ZTEST(lorawan_native_mac, test_device_time_is_unset_before_an_answer)
{
	uint32_t gps_time = 0;

	zassert_equal(mac_cmd_device_time_get(&ctx, &gps_time), -EAGAIN);
}

ZTEST(lorawan_native_mac, test_device_time_ans_sets_the_clock)
{
	uint32_t gps_time = 0;

	ctx.mac.ul_tx_done_ms = k_uptime_get();

	feed_device_time(DEVICE_TIME_GPS_S, 0);

	zassert_ok(mac_cmd_device_time_get(&ctx, &gps_time));
	zassert_equal(gps_time, DEVICE_TIME_GPS_S);
}

/*
 * TS001 5.9: the answer times the end of the uplink that carried the
 * request, so the clock reads that instant plus everything elapsed since,
 * the 1/256 s fraction included.  Backdating the uplink by 600 ms carries
 * the 128/256 s fraction over the next second while leaving a whole-second
 * answer below it.
 */
ZTEST(lorawan_native_mac, test_device_time_counts_from_the_uplink)
{
	uint32_t gps_time = 0;

	ctx.mac.ul_tx_done_ms = k_uptime_get() - 600;

	feed_device_time(DEVICE_TIME_GPS_S, 0);
	zassert_ok(mac_cmd_device_time_get(&ctx, &gps_time));
	zassert_equal(gps_time, DEVICE_TIME_GPS_S);

	feed_device_time(DEVICE_TIME_GPS_S, 128);
	zassert_ok(mac_cmd_device_time_get(&ctx, &gps_time));
	zassert_equal(gps_time, DEVICE_TIME_GPS_S + 1U);
}

/* The payload is one byte short of the five the command carries. */
ZTEST(lorawan_native_mac, test_a_truncated_device_time_ans_is_dropped)
{
	uint8_t fopts[] = {CID_DEVICE_TIME, 0, 0, 0, 0};

	zassert_equal(mac_cmd_process_dl_fopts(&ctx, fopts, sizeof(fopts), 0), 0);

	zassert_false(ctx.mac.device_time_valid);
}

/* Only the answer contributes a downlink flag of its own. */
ZTEST(lorawan_native_mac, test_the_answer_reports_the_time_update)
{
	uint8_t time_ans[] = {CID_DEVICE_TIME, 0, 0, 0, 0, 0};
	uint8_t tx_param[] = {CID_TX_PARAM_SETUP, TX_PARAM_UL_DWELL | 5U};

	zassert_equal(mac_cmd_process_dl_fopts(&ctx, time_ans, sizeof(time_ans), 0),
		      LORAWAN_TIME_UPDATED);
	zassert_equal(mac_cmd_process_dl_fopts(&ctx, tx_param, sizeof(tx_param), 0), 0);
}

ZTEST(lorawan_native_mac, test_device_time_req_rides_the_next_uplink)
{
	uint8_t fopts[LWAN_MAX_FOPTS_LEN];

	ctx.mac.device_time_pending = true;
	zassert_equal(mac_cmd_next_ul_fopts_len(&ctx), 1);

	zassert_equal(mac_cmd_build_ul_fopts(&ctx, fopts, sizeof(fopts)), 1);
	zassert_equal(fopts[0], CID_DEVICE_TIME);

	mac_cmd_commit_ul_fopts(&ctx);

	zassert_false(ctx.mac.device_time_pending);
	zassert_equal(mac_cmd_next_ul_fopts_len(&ctx), 0);
}

ZTEST(lorawan_native_mac, test_device_time_req_survives_a_failed_uplink)
{
	uint8_t fopts[LWAN_MAX_FOPTS_LEN];

	ctx.mac.device_time_pending = true;
	(void)mac_cmd_build_ul_fopts(&ctx, fopts, sizeof(fopts));

	/* No commit: the transmission failed, so the request is still queued. */
	zassert_true(ctx.mac.device_time_pending);
	zassert_equal(mac_cmd_next_ul_fopts_len(&ctx), 1);
}

ZTEST(lorawan_native_mac, test_an_answer_and_both_requests_share_one_uplink)
{
	uint8_t fopts[LWAN_MAX_FOPTS_LEN];

	ctx.mac.link_check_pending = true;
	ctx.mac.device_time_pending = true;
	feed(TX_PARAM_UL_DWELL | 5U);

	zassert_equal(mac_cmd_build_ul_fopts(&ctx, fopts, sizeof(fopts)), 3);
	zassert_equal(fopts[0], CID_TX_PARAM_SETUP, "the answer did not go first");
	zassert_equal(fopts[1], CID_LINK_CHECK);
	zassert_equal(fopts[2], CID_DEVICE_TIME);
}

ZTEST(lorawan_native_mac, test_link_adr_takes_datarate_power_and_nb_trans)
{
	use_adr_region();

	feed_link_adr(4, 3, 0x0005, 0, 2);

	zassert_equal(ctx.current_dr, 4);
	zassert_equal(ctx.mac.tx_power_idx, 3);
	zassert_equal(ctx.mac.nb_trans, 2);
	zassert_true(ctx.channels[0].enabled);
	zassert_false(ctx.channels[1].enabled);
	zassert_true(ctx.channels[2].enabled);
	zassert_false(ctx.channels[3].enabled);
}

ZTEST(lorawan_native_mac, test_link_adr_leaves_the_fields_marked_keep)
{
	use_adr_region();
	ctx.current_dr = 2;
	ctx.mac.tx_power_idx = 5;

	feed_link_adr(LINK_ADR_KEEP, LINK_ADR_KEEP, 0x000f, 0, 3);

	zassert_equal(ctx.current_dr, 2);
	zassert_equal(ctx.mac.tx_power_idx, 5);
	zassert_equal(ctx.mac.nb_trans, 3);
}

ZTEST(lorawan_native_mac, test_link_adr_reads_zero_redundancy_as_one)
{
	use_adr_region();
	ctx.mac.nb_trans = 4;

	feed_link_adr(1, 1, 0x000f, 0, 0);

	zassert_equal(ctx.mac.nb_trans, 1);
}

ZTEST(lorawan_native_mac, test_link_adr_refuses_a_datarate_the_region_lacks)
{
	uint8_t fopts[LWAN_MAX_FOPTS_LEN];

	use_adr_region();
	ctx.current_dr = 1;

	feed_link_adr(ADR_REGION_DR_COUNT, 2, 0x000f, 0, 2);

	zassert_equal(ctx.current_dr, 1, "the datarate moved on a refused request");
	zassert_equal(ctx.mac.tx_power_idx, 0);
	zassert_equal(ctx.mac.nb_trans, 1);

	zassert_equal(mac_cmd_build_ul_fopts(&ctx, fopts, sizeof(fopts)), 2);
	zassert_equal(fopts[0], CID_LINK_ADR);
	zassert_equal(fopts[1], LINK_ADR_ANS_OK & ~LINK_ADR_ANS_DR);
}

ZTEST(lorawan_native_mac, test_link_adr_refuses_a_power_above_the_ladder)
{
	uint8_t fopts[LWAN_MAX_FOPTS_LEN];

	use_adr_region();

	feed_link_adr(2, ADR_REGION_MAX_POWER + 1, 0x000f, 0, 1);

	zassert_equal(ctx.mac.tx_power_idx, 0);
	zassert_equal(ctx.current_dr, 0);

	zassert_equal(mac_cmd_build_ul_fopts(&ctx, fopts, sizeof(fopts)), 2);
	zassert_equal(fopts[1], LINK_ADR_ANS_OK & ~LINK_ADR_ANS_POWER);
}

ZTEST(lorawan_native_mac, test_link_adr_refuses_a_reserved_mask_control)
{
	uint8_t fopts[LWAN_MAX_FOPTS_LEN];

	use_adr_region();

	feed_link_adr(2, 2, 0x000f, 7, 1);

	zassert_equal(mac_cmd_build_ul_fopts(&ctx, fopts, sizeof(fopts)), 2);
	zassert_equal(fopts[1], LINK_ADR_ANS_OK & ~LINK_ADR_ANS_CH_MASK);
}

ZTEST(lorawan_native_mac, test_a_refused_block_puts_the_channels_back)
{
	uint8_t fopts[2 * 5];

	use_adr_region();

	/* The first request lands, the second names a reserved control */
	put_link_adr(&fopts[0], 2, 2, 0x0003, 0, 1);
	put_link_adr(&fopts[5], 2, 2, 0x000f, 7, 1);

	(void)mac_cmd_process_dl_fopts(&ctx, fopts, sizeof(fopts), 0);

	for (size_t i = 0; i < ADR_REGION_CHANNELS; i++) {
		zassert_true(ctx.channels[i].enabled, "channel %zu stayed off", i);
	}
}

ZTEST(lorawan_native_mac, test_a_block_takes_the_last_datarate_and_every_mask)
{
	uint8_t fopts[2 * 5];

	use_adr_region();

	put_link_adr(&fopts[0], 1, 1, 0x0003, 0, 1);
	put_link_adr(&fopts[5], 5, 4, 0x0009, 0, 3);

	(void)mac_cmd_process_dl_fopts(&ctx, fopts, sizeof(fopts), 0);

	zassert_equal(ctx.current_dr, 5);
	zassert_equal(ctx.mac.tx_power_idx, 4);
	zassert_equal(ctx.mac.nb_trans, 3);
	zassert_true(ctx.channels[0].enabled);
	zassert_false(ctx.channels[1].enabled);
	zassert_false(ctx.channels[2].enabled);
	zassert_true(ctx.channels[3].enabled);
}

ZTEST(lorawan_native_mac, test_link_adr_reports_a_new_datarate)
{
	use_adr_region();
	lorawan_register_dr_changed_callback(stub_dr_changed);
	ctx.current_dr = 1;

	feed_link_adr(4, 3, 0x000f, 0, 1);

	zassert_equal(dr_changed_calls, 1);
	zassert_equal(dr_changed_last, 4);
}

ZTEST(lorawan_native_mac, test_link_adr_stays_quiet_on_the_same_datarate)
{
	use_adr_region();
	lorawan_register_dr_changed_callback(stub_dr_changed);
	ctx.current_dr = 4;

	feed_link_adr(4, 3, 0x000f, 0, 1);
	feed_link_adr(LINK_ADR_KEEP, 2, 0x000f, 0, 1);

	zassert_equal(dr_changed_calls, 0);
}

ZTEST(lorawan_native_mac, test_link_adr_stays_quiet_on_a_rejected_block)
{
	use_adr_region();
	lorawan_register_dr_changed_callback(stub_dr_changed);
	ctx.current_dr = 1;

	feed_link_adr(ADR_REGION_DR_COUNT, 2, 0x000f, 0, 1);

	zassert_equal(dr_changed_calls, 0);
	zassert_equal(ctx.current_dr, 1);
}

ZTEST(lorawan_native_mac, test_a_block_answers_once_per_request)
{
	uint8_t fopts[3 * 5];
	uint8_t ul[LWAN_MAX_FOPTS_LEN];

	use_adr_region();

	for (size_t i = 0; i < 3; i++) {
		put_link_adr(&fopts[i * 5], 2, 2, 0x000f, 0, 1);
	}

	(void)mac_cmd_process_dl_fopts(&ctx, fopts, sizeof(fopts), 0);

	zassert_equal(mac_cmd_build_ul_fopts(&ctx, ul, sizeof(ul)), 6);
	for (size_t i = 0; i < 3; i++) {
		zassert_equal(ul[i * 2], CID_LINK_ADR);
		zassert_equal(ul[i * 2 + 1], LINK_ADR_ANS_OK);
	}
}

ZTEST(lorawan_native_mac, test_a_second_block_in_one_frame_is_dropped)
{
	uint8_t fopts[2 * 5 + 3];
	uint8_t ul[LWAN_MAX_FOPTS_LEN];

	use_adr_region();

	/* A block, a command between, then a block the device must ignore */
	put_link_adr(&fopts[0], 2, 2, 0x000f, 0, 1);
	fopts[5] = CID_LINK_CHECK;
	fopts[6] = 0;
	fopts[7] = 0;
	put_link_adr(&fopts[8], 5, 5, 0x0001, 0, 2);

	(void)mac_cmd_process_dl_fopts(&ctx, fopts, sizeof(fopts), 0);

	zassert_equal(ctx.current_dr, 2, "the dropped block was applied");
	zassert_equal(ctx.mac.nb_trans, 1);

	/* One answer only, for the block that was taken */
	zassert_equal(mac_cmd_build_ul_fopts(&ctx, ul, sizeof(ul)), 2);
	zassert_equal(ul[0], CID_LINK_ADR);
}

ZTEST(lorawan_native_mac, test_with_adr_off_only_the_channel_mask_moves)
{
	use_adr_region();
	ctx.mac.adr_enabled = false;
	ctx.current_dr = 3;
	ctx.mac.tx_power_idx = 1;
	ctx.mac.nb_trans = 2;

	feed_link_adr(5, 4, 0x0001, 0, 3);

	zassert_equal(ctx.current_dr, 3);
	zassert_equal(ctx.mac.tx_power_idx, 1);
	zassert_equal(ctx.mac.nb_trans, 2);
	zassert_true(ctx.channels[0].enabled);
	zassert_false(ctx.channels[1].enabled);
}

ZTEST(lorawan_native_mac, test_the_link_adr_answer_survives_a_failed_uplink)
{
	uint8_t fopts[LWAN_MAX_FOPTS_LEN];

	use_adr_region();

	feed_link_adr(2, 2, 0x000f, 0, 1);

	zassert_equal(mac_cmd_build_ul_fopts(&ctx, fopts, sizeof(fopts)), 2);

	/* No commit, so the frame never went out and the answer is still owed */
	zassert_equal(mac_cmd_build_ul_fopts(&ctx, fopts, sizeof(fopts)), 2);

	mac_cmd_commit_ul_fopts(&ctx);

	zassert_equal(mac_cmd_build_ul_fopts(&ctx, fopts, sizeof(fopts)), 0);
}

ZTEST(lorawan_native_mac, test_a_truncated_link_adr_req_is_dropped)
{
	uint8_t fopts[] = {CID_LINK_ADR, 0x21, 0x0f};
	uint8_t ul[LWAN_MAX_FOPTS_LEN];

	use_adr_region();

	(void)mac_cmd_process_dl_fopts(&ctx, fopts, sizeof(fopts), 0);

	zassert_equal(ctx.current_dr, 0);
	zassert_equal(mac_cmd_build_ul_fopts(&ctx, ul, sizeof(ul)), 0);
}

/*
 * TS001 5.5: the answer carries the battery level the application reports
 * and the ratio of the frame that asked for it.
 */
ZTEST(lorawan_native_mac, test_dev_status_answers_with_battery_and_snr)
{
	uint8_t fopts[LWAN_MAX_FOPTS_LEN];

	mac_cmd_set_battery_level_cb(stub_battery_level);
	feed_dev_status(7);

	zassert_true(ctx.mac.dev_status_ans_pending);
	zassert_equal(mac_cmd_next_ul_fopts_len(&ctx), 3);
	zassert_equal(mac_cmd_build_ul_fopts(&ctx, fopts, sizeof(fopts)), 3);
	zassert_equal(fopts[0], CID_DEV_STATUS);
	zassert_equal(fopts[1], DEV_STATUS_STUB_BATTERY);
	zassert_equal(fopts[2], 7);
}

/* The public API promises 255 when the application registers no callback. */
ZTEST(lorawan_native_mac, test_dev_status_reports_no_battery_without_a_callback)
{
	uint8_t fopts[LWAN_MAX_FOPTS_LEN];

	feed_dev_status(0);

	zassert_equal(mac_cmd_build_ul_fopts(&ctx, fopts, sizeof(fopts)), 3);
	zassert_equal(fopts[1], DEV_STATUS_NO_BATTERY);
}

/*
 * A link outside the range the field can hold reports the nearest value
 * it can rather than wrapping into the wrong sign.
 */
ZTEST(lorawan_native_mac, test_dev_status_clamps_the_snr_to_six_bits)
{
	uint8_t fopts[LWAN_MAX_FOPTS_LEN];

	feed_dev_status(40);
	zassert_equal(mac_cmd_build_ul_fopts(&ctx, fopts, sizeof(fopts)), 3);
	zassert_equal(fopts[2], DEV_STATUS_SNR_MAX);
	mac_cmd_commit_ul_fopts(&ctx);

	feed_dev_status(-40);
	zassert_equal(mac_cmd_build_ul_fopts(&ctx, fopts, sizeof(fopts)), 3);
	zassert_equal(fopts[2], DEV_STATUS_SNR_MIN);
}

/* A negative ratio fills the field in two's complement, leaving RFU clear. */
ZTEST(lorawan_native_mac, test_dev_status_reports_a_negative_snr)
{
	uint8_t fopts[LWAN_MAX_FOPTS_LEN];

	feed_dev_status(-1);

	zassert_equal(mac_cmd_build_ul_fopts(&ctx, fopts, sizeof(fopts)), 3);
	zassert_equal(fopts[2], DEV_STATUS_SNR_MASK);
}

/*
 * The command leaves the downlink parameters alone, so unlike a
 * TxParamSetupAns the answer goes out once.
 */
ZTEST(lorawan_native_mac, test_dev_status_answers_once)
{
	uint8_t fopts[LWAN_MAX_FOPTS_LEN];

	feed_dev_status(3);

	zassert_equal(mac_cmd_build_ul_fopts(&ctx, fopts, sizeof(fopts)), 3);
	mac_cmd_commit_ul_fopts(&ctx);

	zassert_false(ctx.mac.dev_status_ans_pending);
	zassert_equal(mac_cmd_next_ul_fopts_len(&ctx), 0);
	zassert_equal(mac_cmd_build_ul_fopts(&ctx, fopts, sizeof(fopts)), 0);
}

/*
 * Only the answers that steer the downlink are dropped when a downlink
 * arrives, so one still owed rides the next uplink.
 */
ZTEST(lorawan_native_mac, test_dev_status_is_not_cleared_by_a_downlink)
{
	feed_dev_status(3);
	mac_cmd_dl_received(&ctx);

	zassert_true(ctx.mac.dev_status_ans_pending);
}

/* A frame that never left the radio leaves the answer owed. */
ZTEST(lorawan_native_mac, test_dev_status_survives_a_failed_uplink)
{
	uint8_t fopts[LWAN_MAX_FOPTS_LEN];

	feed_dev_status(3);

	zassert_equal(mac_cmd_build_ul_fopts(&ctx, fopts, sizeof(fopts)), 3);
	zassert_true(ctx.mac.dev_status_ans_pending);
	zassert_equal(mac_cmd_build_ul_fopts(&ctx, fopts, sizeof(fopts)), 3);
	zassert_equal(fopts[2], 3);
}

/*
 * The answer reports the ratio of the frame that asked, so a downlink
 * arriving afterwards without a request of its own must not move it.
 */
ZTEST(lorawan_native_mac, test_dev_status_keeps_the_snr_of_the_frame_that_asked)
{
	uint8_t tx_param[] = {CID_TX_PARAM_SETUP, TX_PARAM_UL_DWELL | 5U};
	uint8_t fopts[LWAN_MAX_FOPTS_LEN];

	feed_dev_status(9);
	(void)mac_cmd_process_dl_fopts(&ctx, tx_param, sizeof(tx_param), -20);

	zassert_equal(mac_cmd_build_ul_fopts(&ctx, fopts, sizeof(fopts)), 4);
	zassert_equal(fopts[0], CID_TX_PARAM_SETUP);
	zassert_equal(fopts[1], CID_DEV_STATUS);
	zassert_equal(fopts[3], 9);
}

/* FOpts truncates at a whole command, so a buffer too small drops it. */
ZTEST(lorawan_native_mac, test_dev_status_is_dropped_when_fopts_is_full)
{
	uint8_t fopts[LWAN_MAX_FOPTS_LEN];

	feed_dev_status(5);

	zassert_equal(mac_cmd_build_ul_fopts(&ctx, fopts, 2), 0);
	zassert_true(ctx.mac.dev_status_ans_pending);
	zassert_equal(mac_cmd_build_ul_fopts(&ctx, fopts, 3), 3);
}

ZTEST_SUITE(lorawan_native_mac, NULL, NULL, before, NULL, NULL);

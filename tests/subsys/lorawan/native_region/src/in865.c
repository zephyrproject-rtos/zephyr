/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 RAKwireless Technology Limited
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>
#include <zephyr/sys/byteorder.h>
#include <string.h>

#include "region.h"

/* Channels the IN865 plan brings up on its own (RP002-1.0.5, Table 89) */
#define IN865_FREQ_CH0 865062500U
#define IN865_FREQ_CH1 865402500U
#define IN865_FREQ_CH2 865985000U

#define IN865_RX2_FREQ 866550000U

#define IN865_DEFAULT_CH_COUNT  3
#define IN865_DR_COUNT          6
#define IN865_JOIN_DR           0
#define IN865_MAX_RX1_DR_OFFSET 7
#define IN865_MAX_TX_POWER_IDX  14
#define IN865_MAX_EIRP_DBM      29

#define CH_MASK_CNTL_ALL_ON 6
#define CH_MASK_CNTL_BANKS  5

#define CFLIST_CH_COUNT      5
#define IN865_TOTAL_CH_COUNT (IN865_DEFAULT_CH_COUNT + CFLIST_CH_COUNT)

/* Operator channels above the defaults, inside the 865 to 868 MHz plan */
#define CFLIST_BASE_HZ 867100000U
#define CFLIST_STEP_HZ 200000U

/*
 * RX1 downlink datarate per uplink datarate and RX1DROffset (Table 98).
 * Offsets 6 and 7 raise the downlink datarate, so this is not a subtraction.
 * The DR7 cell is one 3.12.7 tells a device without DR7 not to use.
 */
#define IN865_RX1_DR7 7

/* clang-format off */
static const uint8_t in865_rx1_dr[IN865_DR_COUNT][IN865_MAX_RX1_DR_OFFSET + 1] = {
	[0] = { 0, 0, 0, 0, 0, 0, 1, 2 },
	[1] = { 1, 0, 0, 0, 0, 0, 2, 3 },
	[2] = { 2, 1, 0, 0, 0, 0, 3, 4 },
	[3] = { 3, 2, 1, 0, 0, 0, 4, 5 },
	[4] = { 4, 3, 2, 1, 0, 0, 5, 5 },
	[5] = { 5, 4, 3, 2, 1, 0, 5, IN865_RX1_DR7 },
};
/* clang-format on */

static const struct lwan_region_ops *in865;
static struct lwan_channel ch[CONFIG_LORAWAN_NATIVE_MAX_CHANNELS];
static size_t ch_count;

static void reset_channels(void)
{
	memset(ch, 0, sizeof(ch));
	ch_count = ARRAY_SIZE(ch);
	zassert_ok(in865->get_default_channels(ch, &ch_count));
}

static size_t enabled_count(void)
{
	size_t n = 0;

	for (size_t i = 0; i < ARRAY_SIZE(ch); i++) {
		if (ch[i].enabled) {
			n++;
		}
	}

	return n;
}

/*
 * Fill every CFList slot so that a mask can be aimed at a channel that is
 * not a join channel.
 */
static void add_cflist_channels(void)
{
	uint8_t cflist[16] = {0};

	for (int i = 0; i < CFLIST_CH_COUNT; i++) {
		sys_put_le24((CFLIST_BASE_HZ + i * CFLIST_STEP_HZ) / 100, &cflist[i * 3]);
	}

	zassert_ok(in865->apply_cflist(cflist, ch, &ch_count));
}

ZTEST(lorawan_in865_region, test_region_is_available)
{
	zassert_not_null(in865, "IN865 is enabled but the dispatcher has no ops");
}

ZTEST(lorawan_in865_region, test_channel_table_holds_the_spec_minimum)
{
	/* RP002-1.0.5 3.12.2: the device stores at least 24 channels. */
	zassert_true(CONFIG_LORAWAN_NATIVE_MAX_CHANNELS >= 24, "the table holds %d channels",
		     CONFIG_LORAWAN_NATIVE_MAX_CHANNELS);
}

ZTEST(lorawan_in865_region, test_default_channels)
{
	static const uint32_t expect[IN865_DEFAULT_CH_COUNT] = {
		IN865_FREQ_CH0,
		IN865_FREQ_CH1,
		IN865_FREQ_CH2,
	};

	reset_channels();

	zassert_equal(ch_count, IN865_DEFAULT_CH_COUNT);

	for (int i = 0; i < IN865_DEFAULT_CH_COUNT; i++) {
		zassert_equal(ch[i].frequency, expect[i], "channel %d is %u Hz", i,
			      ch[i].frequency);
		zassert_true(ch[i].enabled);
		zassert_equal(ch[i].min_dr, 0);
		zassert_equal(ch[i].max_dr, 5, "Table 89 carries DR0 to DR5");
	}
}

ZTEST(lorawan_in865_region, test_default_channels_needs_room)
{
	size_t count = IN865_DEFAULT_CH_COUNT - 1;

	zassert_equal(in865->get_default_channels(ch, &count), -ENOMEM);
}

ZTEST(lorawan_in865_region, test_datarates)
{
	struct lwan_dr_params p;
	int8_t power;

	for (uint8_t dr = 0; dr < IN865_DR_COUNT; dr++) {
		zassert_ok(lwan_region_validate_dr(in865, dr));
		zassert_ok(in865->get_tx_params(dr, 0, &p, &power));
		zassert_equal(p.bw, BW_125_KHZ, "every IN865 datarate is 125 kHz (Table 91)");
	}

	/*
	 * DR6 is RFU in this band, DR7 is 50 kbps FSK and DR12/DR13 are
	 * SF6/SF5; none are described here, so nothing above DR5 is accepted.
	 */
	for (uint8_t dr = IN865_DR_COUNT; dr < 16; dr++) {
		zassert_equal(lwan_region_validate_dr(in865, dr), -EINVAL, "DR%u accepted", dr);
	}

	zassert_ok(in865->get_tx_params(0, 0, &p, &power));
	zassert_equal(p.sf, SF_12);
	zassert_equal(p.max_payload, 51);

	/* Table 96 holds the payload at 51 bytes through DR2. */
	zassert_ok(in865->get_tx_params(2, 0, &p, &power));
	zassert_equal(p.sf, SF_10);
	zassert_equal(p.max_payload, 51);

	zassert_ok(in865->get_tx_params(3, 0, &p, &power));
	zassert_equal(p.sf, SF_9);
	zassert_equal(p.max_payload, 115);

	zassert_ok(in865->get_tx_params(5, 0, &p, &power));
	zassert_equal(p.sf, SF_7);
	zassert_equal(p.max_payload, 222);

	zassert_equal(in865->get_tx_params(IN865_DR_COUNT, 0, &p, &power), -EINVAL);
}

ZTEST(lorawan_in865_region, test_tx_power)
{
	struct lwan_dr_params p;
	int8_t power;

	/*
	 * Index 0 is MaxEIRP and each step drops 2 dB (Table 94). 3.12.3 puts
	 * MaxEIRP at 29.2 dBm, which the region describes as 29 dBm so that
	 * rounding keeps the device inside the limit.
	 */
	for (uint8_t idx = 0; idx <= IN865_MAX_TX_POWER_IDX; idx++) {
		zassert_ok(lwan_region_validate_tx_power(in865, idx));
		zassert_ok(in865->get_tx_params(0, idx, &p, &power));
		zassert_equal(power, IN865_MAX_EIRP_DBM - 2 * idx, "index %u", idx);
	}

	/* Index 15 is defined in TS001 rather than by the band. */
	zassert_equal(lwan_region_validate_tx_power(in865, 15), -EINVAL);
}

ZTEST(lorawan_in865_region, test_no_dwell_time)
{
	/* 3.12.3: the band has no dwell time and takes no TxParamSetupReq. */
	zassert_is_null(in865->get_dwell_tx_params);
	zassert_is_null(in865->get_dwell_rx1_params);
	zassert_false(in865->default_ul_dwell_time);
}

ZTEST(lorawan_in865_region, test_no_listen_before_talk)
{
	/* The band holds to a duty cycle instead (Table 89). */
	zassert_is_null(in865->get_lbt_params);
	zassert_equal(in865->max_lbt_retries, 0);
	zassert_is_null(in865->clamp_tx_power, "one EIRP limit covers the band");
}

ZTEST(lorawan_in865_region, test_receive_windows)
{
	struct lwan_dr_params p;
	uint32_t freq;

	/* RX1 sits on the channel the uplink went out on (3.12.7). */
	zassert_ok(in865->get_rx1_params(IN865_FREQ_CH1, 5, 0, &freq, &p));
	zassert_equal(freq, IN865_FREQ_CH1);
	zassert_equal(p.sf, SF_7);

	for (uint8_t dr = 0; dr < IN865_DR_COUNT; dr++) {
		for (uint8_t off = 0; off <= IN865_MAX_RX1_DR_OFFSET; off++) {
			uint8_t expect = in865_rx1_dr[dr][off];
			struct lwan_dr_params want;

			if (expect >= IN865_DR_COUNT) {
				/* DR7 is not carried, so the window is refused. */
				zassert_equal(
					in865->get_rx1_params(IN865_FREQ_CH0, dr, off, &freq, &p),
					-EINVAL, "DR%u offset %u took DR%u", dr, off, expect);
				continue;
			}

			zassert_ok(in865->get_rx1_params(IN865_FREQ_CH0, dr, off, &freq, &p),
				   "DR%u offset %u", dr, off);
			zassert_ok(lwan_region_rx2_params(in865, expect, &freq, &want));
			zassert_equal(p.sf, want.sf, "DR%u offset %u", dr, off);
			zassert_equal(p.bw, want.bw, "DR%u offset %u", dr, off);
		}
	}

	/* Offsets 6 and 7 raise the downlink datarate above the uplink one. */
	zassert_ok(in865->get_rx1_params(IN865_FREQ_CH0, 0, 6, &freq, &p));
	zassert_equal(p.sf, SF_11, "DR0 at offset 6 answers on DR1");
	zassert_ok(in865->get_rx1_params(IN865_FREQ_CH0, 0, 7, &freq, &p));
	zassert_equal(p.sf, SF_10, "DR0 at offset 7 answers on DR2");

	zassert_equal(
		in865->get_rx1_params(IN865_FREQ_CH0, 0, IN865_MAX_RX1_DR_OFFSET + 1, &freq, &p),
		-EINVAL);
	zassert_equal(in865->get_rx1_params(IN865_FREQ_CH1, IN865_DR_COUNT, 0, &freq, &p), -EINVAL);
}

ZTEST(lorawan_in865_region, test_rx2_defaults_to_dr2)
{
	struct lwan_dr_params p;
	uint32_t freq;

	/* 3.12.7: RX2 is fixed at 866.55 MHz and DR2. */
	zassert_equal(in865->default_rx2_dr, 2);

	zassert_ok(lwan_region_rx2_params(in865, in865->default_rx2_dr, &freq, &p));
	zassert_equal(freq, IN865_RX2_FREQ);
	zassert_equal(p.sf, SF_10, "DR2 is SF10/125 kHz");

	zassert_equal(lwan_region_rx2_params(in865, IN865_DR_COUNT, &freq, &p), -EINVAL);
}

ZTEST(lorawan_in865_region, test_downlink_settings)
{
	zassert_ok(lwan_region_validate_dl_settings(in865, 0, 0));
	zassert_ok(lwan_region_validate_dl_settings(in865, IN865_MAX_RX1_DR_OFFSET,
						    IN865_DR_COUNT - 1));

	zassert_equal(lwan_region_validate_dl_settings(in865, IN865_MAX_RX1_DR_OFFSET + 1, 0),
		      -EINVAL);
	zassert_equal(lwan_region_validate_dl_settings(in865, 0, IN865_DR_COUNT), -EINVAL);
}

ZTEST(lorawan_in865_region, test_cflist_adds_channels)
{
	reset_channels();
	add_cflist_channels();

	zassert_equal(ch_count, IN865_TOTAL_CH_COUNT);
	for (int i = 0; i < CFLIST_CH_COUNT; i++) {
		zassert_equal(ch[IN865_DEFAULT_CH_COUNT + i].frequency,
			      CFLIST_BASE_HZ + i * CFLIST_STEP_HZ);
		zassert_true(ch[IN865_DEFAULT_CH_COUNT + i].enabled);
	}
}

ZTEST(lorawan_in865_region, test_cflist_rejects_out_of_band)
{
	uint8_t cflist[16] = {0};

	reset_channels();
	add_cflist_channels();

	sys_put_le24(864900000U / 100, &cflist[0]);
	sys_put_le24(868100000U / 100, &cflist[3]);
	sys_put_le24(CFLIST_BASE_HZ / 100, &cflist[6]);

	zassert_ok(in865->apply_cflist(cflist, ch, &ch_count));
	zassert_false(ch[3].enabled, "864.9 MHz is outside the plan");
	zassert_equal(ch[3].frequency, 0);
	zassert_false(ch[4].enabled, "868.1 MHz is outside the plan");
	zassert_equal(ch[4].frequency, 0);
	zassert_equal(ch[5].frequency, CFLIST_BASE_HZ);
	zassert_true(ch[5].enabled, "an in-band entry is still applied");
}

ZTEST(lorawan_in865_region, test_cflist_accepts_plan_edges)
{
	uint8_t cflist[16] = {0};

	reset_channels();

	/* The first and last frequencies the plan carries (3.12.2). */
	sys_put_le24(865000000U / 100, &cflist[0]);
	sys_put_le24(868000000U / 100, &cflist[3]);

	zassert_ok(in865->apply_cflist(cflist, ch, &ch_count));
	zassert_equal(ch[3].frequency, 865000000U);
	zassert_true(ch[3].enabled);
	zassert_equal(ch[4].frequency, 868000000U);
	zassert_true(ch[4].enabled);
}

ZTEST(lorawan_in865_region, test_cflist_clears_slots_it_omits)
{
	uint8_t cflist[16] = {0};

	reset_channels();
	add_cflist_channels();

	/* Join again against a list that names no channel at all. */
	zassert_ok(in865->apply_cflist(cflist, ch, &ch_count));

	for (int i = 0; i < CFLIST_CH_COUNT; i++) {
		zassert_false(ch[IN865_DEFAULT_CH_COUNT + i].enabled, "slot %d stayed on", i);
		zassert_equal(ch[IN865_DEFAULT_CH_COUNT + i].frequency, 0, "slot %d kept %u Hz", i,
			      ch[IN865_DEFAULT_CH_COUNT + i].frequency);
	}
	zassert_equal(enabled_count(), IN865_DEFAULT_CH_COUNT);

	/* A channel the network dropped must not come back with ChMaskCntl=6. */
	zassert_ok(in865->apply_adr_channel_mask(ch, ch_count, CH_MASK_CNTL_ALL_ON, 0xffff));
	zassert_equal(enabled_count(), IN865_DEFAULT_CH_COUNT);
}

ZTEST(lorawan_in865_region, test_cflist_ignores_other_types)
{
	uint8_t cflist[16] = {0};

	reset_channels();

	/*
	 * 3.12.4 also allows a type 1 list, read against the 800 MHz fixed
	 * channel list, but 3.3.1 words that as a MAY for the dynamic plan
	 * regions and the backend does not offer it.
	 */
	cflist[15] = 1;

	zassert_ok(in865->apply_cflist(cflist, ch, &ch_count));
	zassert_equal(ch_count, IN865_DEFAULT_CH_COUNT, "a type 1 list is left alone");
}

ZTEST(lorawan_in865_region, test_adr_mask_direct)
{
	reset_channels();
	add_cflist_channels();

	/* Keep the three defaults and one added channel. */
	zassert_ok(in865->apply_adr_channel_mask(ch, ch_count, 0, 0x000F));
	zassert_equal(enabled_count(), 4);
	zassert_true(ch[3].enabled);
	zassert_false(ch[4].enabled);
}

ZTEST(lorawan_in865_region, test_adr_mask_all_on)
{
	reset_channels();
	add_cflist_channels();

	zassert_ok(in865->apply_adr_channel_mask(ch, ch_count, 0, 0x0007));
	zassert_equal(enabled_count(), IN865_DEFAULT_CH_COUNT);

	/* The mask is ignored for this control value (Table 95). */
	zassert_ok(in865->apply_adr_channel_mask(ch, ch_count, CH_MASK_CNTL_ALL_ON, 0x0000));
	zassert_equal(enabled_count(), IN865_TOTAL_CH_COUNT);
}

ZTEST(lorawan_in865_region, test_adr_mask_protects_join_channels)
{
	reset_channels();
	add_cflist_channels();

	/* Turning off a default channel would strand the device. */
	zassert_equal(in865->apply_adr_channel_mask(ch, ch_count, 0, 0x00F8), -EINVAL);
	zassert_equal(enabled_count(), IN865_TOTAL_CH_COUNT, "a rejected mask changes nothing");

	/* Bank 0 holds all three of them, so clearing it is refused as well. */
	zassert_equal(in865->apply_adr_channel_mask(ch, ch_count, CH_MASK_CNTL_BANKS, 0x0002),
		      -EINVAL);
	zassert_equal(enabled_count(), IN865_TOTAL_CH_COUNT);
}

ZTEST(lorawan_in865_region, test_adr_mask_rejects_silence)
{
	reset_channels();
	add_cflist_channels();

	zassert_equal(in865->apply_adr_channel_mask(ch, ch_count, 0, 0x0000), -EINVAL);
	zassert_equal(enabled_count(), IN865_TOTAL_CH_COUNT);
}

ZTEST(lorawan_in865_region, test_adr_mask_banks)
{
	reset_channels();
	add_cflist_channels();

	/* Bank 0 covers channels 0 to 7, which is every channel here. */
	zassert_ok(in865->apply_adr_channel_mask(ch, ch_count, CH_MASK_CNTL_BANKS, 0x0001));
	zassert_equal(enabled_count(), IN865_TOTAL_CH_COUNT);

	/* The six bits above the ten bank bits are RFU. */
	zassert_equal(in865->apply_adr_channel_mask(ch, ch_count, CH_MASK_CNTL_BANKS, 0x0400),
		      -EINVAL);

	/* Bank 2 is channels 16 to 23, none of which this plan has. */
	zassert_equal(in865->apply_adr_channel_mask(ch, ch_count, CH_MASK_CNTL_BANKS, 0x0005),
		      -EINVAL);
	zassert_equal(enabled_count(), IN865_TOTAL_CH_COUNT);
}

ZTEST(lorawan_in865_region, test_adr_mask_rejects_undefined_channel)
{
	reset_channels();

	/* Bit 15 names a channel the three defaults do not reach. */
	zassert_equal(in865->apply_adr_channel_mask(ch, ch_count, 0, 0x8007), -EINVAL);
	zassert_equal(enabled_count(), IN865_DEFAULT_CH_COUNT);
}

ZTEST(lorawan_in865_region, test_adr_mask_rejects_block_past_the_table)
{
	reset_channels();
	add_cflist_channels();

	/* Block 1 is channels 16 to 31, none of which this plan has. */
	zassert_equal(in865->apply_adr_channel_mask(ch, ch_count, 1, 0xFFFF), -EINVAL);
	zassert_equal(enabled_count(), IN865_TOTAL_CH_COUNT);
}

ZTEST(lorawan_in865_region, test_adr_mask_rejects_reserved_control)
{
	reset_channels();

	zassert_equal(in865->apply_adr_channel_mask(ch, ch_count, 7, 0xFFFF), -EINVAL);
}

ZTEST(lorawan_in865_region, test_channel_selection)
{
	uint32_t freq;
	int32_t delay_ms;
	uint8_t dr;
	bool saw_cflist = false;

	reset_channels();
	add_cflist_channels();

	/*
	 * A join may only go out on one of the three default channels.
	 * Table 90 opens them to DR0 through DR5 and the region takes the
	 * slowest.
	 */
	for (int i = 0; i < 20; i++) {
		zassert_ok(in865->select_join_channel(ch, ch_count, &freq, &dr, &delay_ms));
		zassert_true(freq == IN865_FREQ_CH0 || freq == IN865_FREQ_CH1 ||
				     freq == IN865_FREQ_CH2,
			     "join left the default channels: %u Hz", freq);
		zassert_equal(dr, IN865_JOIN_DR);
	}

	/*
	 * Data may leave on a default channel or on one the CFList added.
	 * One draw can be either, so the run has to show that a CFList
	 * channel is actually reachable.
	 */
	for (int i = 0; i < 20; i++) {
		bool on_cflist;

		zassert_ok(in865->select_data_channel(ch, ch_count, 5, &freq, &delay_ms));
		on_cflist = (freq >= CFLIST_BASE_HZ);
		zassert_true(freq == IN865_FREQ_CH0 || freq == IN865_FREQ_CH1 ||
				     freq == IN865_FREQ_CH2 || on_cflist,
			     "DR5 left the plan: %u Hz", freq);
		saw_cflist = saw_cflist || on_cflist;
	}

	zassert_true(saw_cflist, "DR5 never selected a CFList channel");
}

ZTEST(lorawan_in865_region, test_channel_selection_skips_undefined_slots)
{
	uint32_t freq;
	int32_t delay_ms;

	reset_channels();

	/*
	 * A channel mask set from the application enables slots by index
	 * without reading the frequency, so a slot the CFList left empty can
	 * arrive here enabled, carrying a zeroed datarate range that DR0
	 * falls inside. Selecting it would put the radio on 0 Hz.
	 */
	ch_count = IN865_DEFAULT_CH_COUNT + 1;
	for (int i = 0; i < IN865_DEFAULT_CH_COUNT; i++) {
		ch[i].enabled = false;
	}
	ch[IN865_DEFAULT_CH_COUNT].enabled = true;

	zassert_equal(ch[IN865_DEFAULT_CH_COUNT].frequency, 0, "the slot under test carries one");
	zassert_equal(in865->select_data_channel(ch, ch_count, 0, &freq, &delay_ms), -ENOENT);
}

ZTEST(lorawan_in865_region, test_channel_selection_without_channels)
{
	uint32_t freq;
	int32_t delay_ms;
	uint8_t dr;

	memset(ch, 0, sizeof(ch));

	zassert_equal(in865->select_join_channel(ch, ARRAY_SIZE(ch), &freq, &dr, &delay_ms),
		      -ENOENT);
	zassert_equal(in865->select_data_channel(ch, ARRAY_SIZE(ch), 0, &freq, &delay_ms), -ENOENT);
}

ZTEST(lorawan_in865_region, test_duty_cycle_holds_the_band_off)
{
	uint32_t freq;
	int32_t delay_ms = 0;
	uint8_t dr = 0xff;

	zassert_ok(lorawan_set_region(LORAWAN_REGION_IN865));
	reset_channels();

	/*
	 * Table 89 caps an end-device at 2.5% of the band, so a second of
	 * airtime owes 39 seconds of silence across every channel. That is a
	 * shorter wait than the 1% bands of EU868, AS923 and RU864.
	 */
	in865->record_tx(IN865_FREQ_CH0, 1000);

	zassert_equal(in865->select_data_channel(ch, ch_count, 0, &freq, &delay_ms), -ENOBUFS);
	zassert_true(delay_ms > 38000 && delay_ms <= 39001, "waiting %d ms", delay_ms);

	zassert_equal(in865->select_data_channel(ch, ch_count, 0, &freq, &delay_ms), -ENOBUFS,
		      "the off-time covers the other default channels too");

	zassert_equal(in865->select_join_channel(ch, ch_count, &freq, &dr, &delay_ms), -ENOBUFS);
	zassert_equal(dr, IN865_JOIN_DR, "join still reports DR0");

	lorawan_stop();
	zassert_ok(in865->select_data_channel(ch, ch_count, 0, &freq, &delay_ms));
}

static void *suite_setup(void)
{
	in865 = lwan_region_get(LORAWAN_REGION_IN865);
	zassume_not_null(in865);

	return NULL;
}

/* Zero airtime leaves no off-time, clearing what an earlier test recorded. */
static void open_the_band(void *fixture)
{
	ARG_UNUSED(fixture);

	in865->record_tx(IN865_FREQ_CH0, 0);
}

ZTEST_SUITE(lorawan_in865_region, NULL, suite_setup, open_the_band, NULL, NULL);

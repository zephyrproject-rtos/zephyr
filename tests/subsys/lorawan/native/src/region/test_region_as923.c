/*
 * Copyright (c) 2026 Embeint Inc
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "test_region.h"

#include <zephyr/sys/util.h>

/*
 * RX timeouts are the airtime of a maximum size frame at each datarate plus
 * 100 ms. DR2 carries 115 bytes in AS923 (RP002-1.0.5 Table 72), against 51
 * in EU868.
 */
static const struct test_region_datarate as923_datarates[] = {
	[LORAWAN_DR_0] = {SF_12, BW_125_KHZ, 2893U}, [LORAWAN_DR_1] = {SF_11, BW_125_KHZ, 1661U},
	[LORAWAN_DR_2] = {SF_10, BW_125_KHZ, 1331U}, [LORAWAN_DR_3] = {SF_9, BW_125_KHZ, 777U},
	[LORAWAN_DR_4] = {SF_8, BW_125_KHZ, 756U},   [LORAWAN_DR_5] = {SF_7, BW_125_KHZ, 469U},
	[LORAWAN_DR_6] = {SF_7, BW_250_KHZ, 284U},
};

static const uint32_t cflist_frequencies[] = {
	923600000U, 923800000U, 924000000U, 924200000U, 924400000U,
};

static bool is_default_channel(uint32_t frequency)
{
	return frequency == 923200000U || frequency == 923400000U;
}

/*
 * RP002-1.0.5 Tables 74 and 75. Offsets 0 to 5 step down from the uplink
 * datarate, 6 and 7 step up. The downlink dwell time limit raises the floor
 * to DR2.
 */
static enum lorawan_datarate rx1_datarate(enum lorawan_datarate uplink, uint8_t offset,
					  bool dl_dwell_time)
{
	enum lorawan_datarate dr_floor = dl_dwell_time ? LORAWAN_DR_2 : LORAWAN_DR_0;
	int dr = (offset <= 5U) ? (int)uplink - (int)offset : (int)uplink + (int)offset - 5;

	return (enum lorawan_datarate)CLAMP(dr, (int)dr_floor, (int)LORAWAN_DR_7);
}

const struct test_region *test_region_get(void)
{
	static const struct test_region region = {
		.id = LORAWAN_REGION_AS923,
		.datarates = as923_datarates,
		.datarate_count = ARRAY_SIZE(as923_datarates),
		.join_datarate = LORAWAN_DR_2,
		.rx1_dr_offset = 1U,
		.max_rx1_dr_offset = 7U,
		.rx1_datarate = rx1_datarate,
		.rx2_datarate = LORAWAN_DR_2,
		.test_datarate = LORAWAN_DR_5,
		.rx2_frequency = 923200000U,
		.is_default_channel = is_default_channel,
		.has_1_0_x_vector = true,
		.cflist_frequencies = cflist_frequencies,
		.cflist_frequency_count = ARRAY_SIZE(cflist_frequencies),
		.cflist_first_channel_idx = 2U,
		/* 23 byte join request at DR2 (SF10/125 kHz, CR 4/5, 8 symbol
		 * preamble, explicit header, CRC):
		 * 12.25 + 33 symbols of 8.192 ms = 370.688 ms.
		 */
		.join_airtime_ms = 371U,
		.has_tx_param_setup = true,
		.ul_dwell_min_datarate = LORAWAN_DR_2,
		.ul_dwell_min_datarate_max_payload = 11U,
	};

	return &region;
}

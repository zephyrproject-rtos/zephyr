/*
 * Copyright (c) 2026 Embeint Inc
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef TESTS_SUBSYS_LORAWAN_NATIVE_REGION_TEST_REGION_H_
#define TESTS_SUBSYS_LORAWAN_NATIVE_REGION_TEST_REGION_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/drivers/lora.h>
#include <zephyr/lorawan/lorawan.h>

struct test_region_datarate {
	enum lora_datarate spreading_factor;
	enum lora_signal_bandwidth bandwidth;
	uint32_t max_frame_airtime_ms;
};

struct test_region {
	enum lorawan_region id;
	const struct test_region_datarate *datarates;
	size_t datarate_count;
	/** Datarate of join requests */
	enum lorawan_datarate join_datarate;
	/** RX1DROffset the network sets in the join accept */
	uint8_t rx1_dr_offset;
	/** Largest RX1DROffset the region accepts */
	uint8_t max_rx1_dr_offset;
	/** RX1 datarate for an uplink datarate, offset and downlink dwell time limit */
	enum lorawan_datarate (*rx1_datarate)(enum lorawan_datarate uplink, uint8_t offset,
					      bool dl_dwell_time);
	enum lorawan_datarate rx2_datarate;
	enum lorawan_datarate test_datarate;
	uint32_t rx2_frequency;
	bool (*is_default_channel)(uint32_t frequency);
	bool has_1_0_x_vector;
	const uint32_t *cflist_frequencies;
	size_t cflist_frequency_count;
	uint16_t cflist_first_channel_idx;
	/** Time on air of a join request at the region's join datarate, rounded to ms */
	uint32_t join_airtime_ms;
	/** Region applies and answers TxParamSetupReq */
	bool has_tx_param_setup;
	/** Lowest uplink datarate while the uplink dwell time limit applies */
	enum lorawan_datarate ul_dwell_min_datarate;
	/** Maximum payload of ul_dwell_min_datarate while the uplink dwell time limit applies */
	uint8_t ul_dwell_min_datarate_max_payload;
};

/** @brief Get parameters for the region exercised by this test instance. */
const struct test_region *test_region_get(void);

#endif /* TESTS_SUBSYS_LORAWAN_NATIVE_REGION_TEST_REGION_H_ */

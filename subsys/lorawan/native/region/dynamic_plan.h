/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 RAKwireless Technology Limited
 * SPDX-License-Identifier: Apache-2.0
 *
 * Helpers shared by the dynamic channel plan regions of LoRaWAN Regional
 * Parameters RP002-1.0.5, section 2.2.1.
 */

#ifndef SUBSYS_LORAWAN_NATIVE_REGION_DYNAMIC_PLAN_H_
#define SUBSYS_LORAWAN_NATIVE_REGION_DYNAMIC_PLAN_H_

#include <stddef.h>
#include <stdint.h>

#include "region.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief What a dynamic channel plan region needs from the shared helpers.
 *
 * A dynamic plan names its default channels in the region and learns the
 * rest from a CFList, so the shared code needs to know where the default
 * channels end and what a learned channel may carry.
 */
struct lwan_dynamic_plan {
	/** Channels the region defines before any CFList arrives. */
	uint8_t default_ch_count;

	/** Highest datarate a channel a CFList names carries. */
	uint8_t ch_max_dr;

	/**
	 * Lowest frequency the plan covers, in Hz, or 0 where the region
	 * takes whatever the network names.
	 */
	uint32_t freq_min;

	/** Highest frequency the plan covers, in Hz. Unused when @ref freq_min is 0. */
	uint32_t freq_max;
};

/**
 * @brief Apply a type 0 CFList to the channel table.
 *
 * RP002-1.0.5 3.3.1 gives the dynamic plan regions a CFList of five
 * frequencies in units of 100 Hz, which fill the slots above the region's
 * default channels. A zero frequency, or one outside the plan, clears the
 * slot rather than leaving an earlier session's channel behind.
 *
 * A CFList of another type is left unapplied, which is what 3.3.1 asks of
 * a region that does not implement it.
 *
 * @param plan Plan description.
 * @param cflist CFList from the Join-Accept, LWAN_CFLIST_SIZE bytes.
 * @param ch Channel array to update.
 * @param count In, the current channel count. Out, the updated count.
 * @retval 0 Always.
 */
int lwan_dynamic_apply_cflist(const struct lwan_dynamic_plan *plan,
			      const uint8_t cflist[LWAN_CFLIST_SIZE], struct lwan_channel *ch,
			      size_t *count);

/**
 * @brief Count the channels a LinkADRReq would leave enabled.
 *
 * Reads the request's bits for the span it covers and the channel's own
 * state everywhere else, without committing anything, so a request that
 * would leave the device nothing to transmit on can be turned down before
 * the table is touched.
 *
 * @param ch Channel array.
 * @param count Number of entries in @p ch.
 * @param first First channel the mask covers.
 * @param span Number of channels the mask covers.
 * @param ch_mask ChMask from the request.
 * @return Number of channels that would be enabled.
 */
uint8_t lwan_dynamic_count_enabled(const struct lwan_channel *ch, size_t count, size_t first,
				   size_t span, uint16_t ch_mask);

#ifdef __cplusplus
}
#endif

#endif /* SUBSYS_LORAWAN_NATIVE_REGION_DYNAMIC_PLAN_H_ */

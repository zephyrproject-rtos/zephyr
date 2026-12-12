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
 * @brief Off-time state of a band tracked as a whole.
 *
 * A region whose regulator caps the duty cycle of the band rather than of
 * each sub-band keeps one off-time for all of its channels. The region ops
 * see no context, so the region owns the state and hands it to the helpers.
 */
struct lwan_band_duty_cycle {
	/** Uptime in ms before which no channel of the band may transmit. */
	int64_t available_at;

	/** Reciprocal of the duty cycle, 100 for 1%. */
	uint16_t cycle_inv;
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

/**
 * @brief Apply a LinkADRReq channel mask under the block and bank encoding.
 *
 * RP002-1.0.5 gives several dynamic plan regions the same ChMaskCntl meaning
 * (AS923 Table 71, IN865 Table 95, RU864 Table 106): values 0 to 4 point the
 * mask at a block of 16 channels, value 5 has the ten low bits each switch a
 * bank of 8, value 6 turns every defined channel on and value 7 is reserved.
 *
 * The request is validated whole before anything is written, so a mask that
 * names a channel the device has not defined, that would silence the device,
 * or that would drop one of the region's default channels leaves the table
 * untouched. The default channels are the only way back to the network.
 *
 * @param plan Plan description.
 * @param ch Channel array to update.
 * @param count Number of entries in @p ch.
 * @param ch_mask_cntl ChMaskCntl from the request.
 * @param ch_mask ChMask from the request.
 * @retval 0 The mask was applied.
 * @retval -EINVAL The request is one the device cannot adopt.
 */
int lwan_dynamic_apply_block_bank_mask(const struct lwan_dynamic_plan *plan,
				       struct lwan_channel *ch, size_t count, uint8_t ch_mask_cntl,
				       uint16_t ch_mask);

/**
 * @brief Draw a random channel the given datarate can go out on.
 *
 * Collects the enabled channels below @p limit that carry @p dr and draws
 * one at random, which is what RP002-1.0.5 2.2.1 asks of a dynamic plan.
 * A band with an off-time is checked only once a channel has been found,
 * so a request the plan can never serve is told apart from one that has
 * only to wait.
 *
 * @param ch Channel array.
 * @param count Number of entries in @p ch.
 * @param limit Channels at or above this index are left out of the draw.
 * @param dr Datarate the frame goes out on.
 * @param band Band off-time, or NULL for a region without one.
 * @param freq Output, the chosen frequency.
 * @param delay_ms Output, how long to wait. Written only on -ENOBUFS.
 * @retval 0 A channel was chosen.
 * @retval -ENOENT No channel carries the datarate.
 * @retval -ENOBUFS The band is closed until @p delay_ms have passed.
 */
int lwan_dynamic_select_channel(const struct lwan_channel *ch, size_t count, size_t limit,
				uint8_t dr, struct lwan_band_duty_cycle *band, uint32_t *freq,
				int32_t *delay_ms);

/**
 * @brief Close the band for the off-time its duty cycle asks for.
 *
 * @param band Band off-time.
 * @param airtime_ms Time on air of the frame just sent.
 */
void lwan_dynamic_record_tx(struct lwan_band_duty_cycle *band, uint32_t airtime_ms);

#ifdef __cplusplus
}
#endif

#endif /* SUBSYS_LORAWAN_NATIVE_REGION_DYNAMIC_PLAN_H_ */

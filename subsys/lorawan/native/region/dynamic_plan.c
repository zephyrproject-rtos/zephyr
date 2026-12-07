/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 RAKwireless Technology Limited
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>

#include "dynamic_plan.h"
#include <lorawan.h>

LOG_MODULE_REGISTER(lorawan_native_dynamic_plan, CONFIG_LORAWAN_LOG_LEVEL);

int lwan_dynamic_apply_cflist(const struct lwan_dynamic_plan *plan,
			      const uint8_t cflist[LWAN_CFLIST_SIZE], struct lwan_channel *ch,
			      size_t *count)
{
	size_t cflist_end;

	if (cflist[LWAN_CFLIST_TYPE_OFFSET] != LWAN_CFLIST_TYPE_FREQ) {
		LOG_WRN("Unsupported CFList type: %u", cflist[LWAN_CFLIST_TYPE_OFFSET]);
		return 0;
	}

	for (size_t i = 0; i < LWAN_CFLIST_ENTRIES; i++) {
		size_t idx = plan->default_ch_count + i;
		uint32_t freq;

		if (idx >= LWAN_MAX_CHANNELS) {
			break;
		}

		freq = sys_get_le24(&cflist[i * 3]) * LWAN_CFLIST_FREQ_STEP_HZ;

		if (freq != 0 && plan->freq_min != 0 &&
		    (freq < plan->freq_min || freq > plan->freq_max)) {
			LOG_WRN("CFList frequency %u Hz outside the plan", freq);
			freq = 0;
		}

		/*
		 * Clear the whole descriptor rather than only the enabled
		 * flag: a stale frequency from an earlier session would make
		 * the ADR channel mask treat the slot as a channel the
		 * network knows about.
		 */
		if (freq == 0) {
			ch[idx] = (struct lwan_channel){0};
			continue;
		}

		ch[idx] = (struct lwan_channel){
			.frequency = freq,
			.min_dr = 0,
			.max_dr = plan->ch_max_dr,
			.enabled = true,
		};
	}

	/* Cover every CFList slot, so a cleared one is visible to the caller. */
	cflist_end = MIN(plan->default_ch_count + LWAN_CFLIST_ENTRIES, LWAN_MAX_CHANNELS);
	if (*count < cflist_end) {
		*count = cflist_end;
	}

	return 0;
}

uint8_t lwan_dynamic_count_enabled(const struct lwan_channel *ch, size_t count, size_t first,
				   size_t span, uint16_t ch_mask)
{
	uint8_t enabled = 0;

	for (size_t i = 0; i < count; i++) {
		bool on;

		if (ch[i].frequency == 0) {
			continue;
		}

		if (i >= first && i < first + span) {
			on = (ch_mask & BIT(i - first)) != 0;
		} else {
			on = ch[i].enabled;
		}

		if (on) {
			enabled++;
		}
	}

	return enabled;
}

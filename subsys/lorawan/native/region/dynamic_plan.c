/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 RAKwireless Technology Limited
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/random/random.h>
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

/*
 * ChMaskCntl values the block and bank encoding defines, and the geometry
 * they address. Five blocks of 16 reach the 80 channels the encoding can
 * name, and the bank form switches 8 at a time through ten bits.
 */
#define BLOCK_BANK_CNTL_BLOCK_MAX 4
#define BLOCK_BANK_CNTL_BANKS     5
#define BLOCK_BANK_CNTL_ALL_ON    6

#define BLOCK_BANK_BLOCK_SIZE 16
#define BLOCK_BANK_BANK_SIZE  8
#define BLOCK_BANK_BANK_COUNT 10

static int apply_bank_mask(const struct lwan_dynamic_plan *plan, struct lwan_channel *ch,
			   size_t count, uint16_t ch_mask)
{
	uint16_t banks_present = 0;
	uint8_t enabled = 0;

	/* The 6 bits above the ten bank bits are RFU and must be clear. */
	if ((ch_mask >> BLOCK_BANK_BANK_COUNT) != 0) {
		return -EINVAL;
	}

	for (size_t i = 0; i < count; i++) {
		size_t bank = i / BLOCK_BANK_BANK_SIZE;

		if (ch[i].frequency == 0 || bank >= BLOCK_BANK_BANK_COUNT) {
			continue;
		}
		banks_present |= BIT(bank);
		if ((ch_mask & BIT(bank)) != 0) {
			enabled++;
		}
	}

	/* A bank the device has no channel in is a yet undefined one. */
	if ((ch_mask & ~banks_present) != 0) {
		return -EINVAL;
	}

	for (size_t i = 0; i < MIN(count, (size_t)plan->default_ch_count); i++) {
		if ((ch_mask & BIT(i / BLOCK_BANK_BANK_SIZE)) == 0) {
			return -EINVAL;
		}
	}

	if (enabled == 0) {
		return -EINVAL;
	}

	for (size_t i = 0; i < count; i++) {
		size_t bank = i / BLOCK_BANK_BANK_SIZE;

		if (ch[i].frequency == 0 || bank >= BLOCK_BANK_BANK_COUNT) {
			continue;
		}
		ch[i].enabled = (ch_mask & BIT(bank)) != 0;
	}

	return 0;
}

static int apply_block_mask(const struct lwan_dynamic_plan *plan, struct lwan_channel *ch,
			    size_t count, uint8_t ch_mask_cntl, uint16_t ch_mask)
{
	size_t first = (size_t)ch_mask_cntl * BLOCK_BANK_BLOCK_SIZE;
	size_t span;

	if (first >= count) {
		/* The block addresses channels this device does not have. */
		return -EINVAL;
	}

	span = MIN((size_t)BLOCK_BANK_BLOCK_SIZE, count - first);

	/* A mask that turns on a channel the device does not have is invalid. */
	for (size_t i = 0; i < BLOCK_BANK_BLOCK_SIZE; i++) {
		if ((ch_mask & BIT(i)) == 0) {
			continue;
		}
		if (i >= span || ch[first + i].frequency == 0) {
			return -EINVAL;
		}
	}

	for (size_t i = 0; i < MIN(count, (size_t)plan->default_ch_count); i++) {
		if (i < first || i >= first + span) {
			continue;
		}
		if ((ch_mask & BIT(i - first)) == 0) {
			return -EINVAL;
		}
	}

	/*
	 * Count what the request would leave enabled before touching ch[]:
	 * a request that silences the device has to be rejected whole.
	 */
	if (lwan_dynamic_count_enabled(ch, count, first, span, ch_mask) == 0) {
		return -EINVAL;
	}

	/* Validated, commit. */
	for (size_t i = 0; i < span; i++) {
		if (ch[first + i].frequency == 0) {
			continue;
		}
		ch[first + i].enabled = (ch_mask & BIT(i)) != 0;
	}

	return 0;
}

int lwan_dynamic_apply_block_bank_mask(const struct lwan_dynamic_plan *plan,
				       struct lwan_channel *ch, size_t count, uint8_t ch_mask_cntl,
				       uint16_t ch_mask)
{
	if (ch_mask_cntl == BLOCK_BANK_CNTL_ALL_ON) {
		for (size_t i = 0; i < count; i++) {
			if (ch[i].frequency != 0) {
				ch[i].enabled = true;
			}
		}
		return 0;
	}

	if (ch_mask_cntl == BLOCK_BANK_CNTL_BANKS) {
		return apply_bank_mask(plan, ch, count, ch_mask);
	}

	if (ch_mask_cntl > BLOCK_BANK_CNTL_BLOCK_MAX) {
		return -EINVAL;
	}

	return apply_block_mask(plan, ch, count, ch_mask_cntl, ch_mask);
}

int lwan_dynamic_select_channel(const struct lwan_channel *ch, size_t count, size_t limit,
				uint8_t dr, struct lwan_band_duty_cycle *band, uint32_t *freq,
				int32_t *delay_ms)
{
	uint8_t candidates[LWAN_MAX_CHANNELS];
	uint8_t candidate_count = 0;

	__ASSERT_NO_MSG(count <= LWAN_MAX_CHANNELS);

	for (size_t i = 0; i < MIN(count, limit); i++) {
		if (!ch[i].enabled || ch[i].frequency == 0 || dr < ch[i].min_dr ||
		    dr > ch[i].max_dr) {
			continue;
		}

		candidates[candidate_count++] = (uint8_t)i;
	}

	if (candidate_count == 0) {
		return -ENOENT;
	}

	if (band != NULL && band->available_at > k_uptime_get()) {
		int64_t wait = band->available_at - k_uptime_get() + 1;

		*delay_ms = (wait > 0) ? (int32_t)wait : 1;
		return -ENOBUFS;
	}

	*freq = ch[candidates[sys_rand8_get() % candidate_count]].frequency;

	return 0;
}

void lwan_dynamic_record_tx(struct lwan_band_duty_cycle *band, uint32_t airtime_ms)
{
	uint32_t off_time = airtime_ms * (band->cycle_inv - 1);

	band->available_at = k_uptime_get() + (int64_t)off_time;

	LOG_DBG("Band off-time %u ms (airtime %u ms, dc 1/%u)", off_time, airtime_ms,
		band->cycle_inv);
}

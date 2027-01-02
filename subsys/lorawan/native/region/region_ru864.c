/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 RAKwireless Technology Limited
 * SPDX-License-Identifier: Apache-2.0
 *
 * RU864-870 regional parameters from LoRaWAN Regional Parameters RP002-1.0.5,
 * section 3.13
 * https://resources.lora-alliance.org/technical-specifications/rp002-1-0-5-regional-parameters
 */

#include <zephyr/kernel.h>

#include "dynamic_plan.h"
#include <lorawan.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(lorawan_native_ru864, CONFIG_LORAWAN_LOG_LEVEL);

/* Default channels (Table 100) */
#define RU864_FREQ_CH0 KHZ(868900)
#define RU864_FREQ_CH1 KHZ(869100)

/* Ends of the channel plan (3.13) */
#define RU864_FREQ_MIN KHZ(864000) /* 864 MHz */
#define RU864_FREQ_MAX KHZ(870000) /* 870 MHz */

/* RX2 defaults (3.13.7): 869.1 MHz at DR0, the fallback lwan_region_ops holds */
#define RU864_RX2_FREQ KHZ(869100)

/* Max EIRP (3.13.3) */
#define RU864_MAX_EIRP_DBM 16

/*
 * TXPower table (Table 105): index 0 = MaxEIRP (16 dBm), step -2 dB per
 * index, up to index 7 = 2 dBm. Indices 8 to 14 are RFU.
 */
#define RU864_MAX_TX_POWER_IDX 7

/* Mandatory default channels (Table 100) */
#define RU864_DEFAULT_CH_COUNT 2

/*
 * Join-Requests go out on the two default channels, which Table 101 opens to
 * DR0 through DR5. DR0 is the slowest and so reaches furthest, and the band
 * carries no dwell time (3.13.3) to argue for anything faster.
 */
#define RU864_JOIN_DR 0

/*
 * Datarate table: DR0..DR6 (Table 102).
 *
 * DR0 to DR5 are the certification minimum 3.13.3 requires; DR6 is the one
 * further datarate the backend can describe. DR7 is 50 kbps FSK and DR12 and
 * DR13 are SF6 and SF5, none of which this region carries; validate_dr()
 * rejects them. The maximum payloads are the N values of Tables 107 and 108.
 */
static const struct lwan_dr_params ru864_dr_table[] = {
	[0] = {.sf = SF_12, .bw = BW_125_KHZ, .max_payload = 51},
	[1] = {.sf = SF_11, .bw = BW_125_KHZ, .max_payload = 51},
	[2] = {.sf = SF_10, .bw = BW_125_KHZ, .max_payload = 51},
	[3] = {.sf = SF_9, .bw = BW_125_KHZ, .max_payload = 115},
	[4] = {.sf = SF_8, .bw = BW_125_KHZ, .max_payload = LWAN_MAX_REGION_PAYLOAD},
	[5] = {.sf = SF_7, .bw = BW_125_KHZ, .max_payload = LWAN_MAX_REGION_PAYLOAD},
	[6] = {.sf = SF_7, .bw = BW_250_KHZ, .max_payload = LWAN_MAX_REGION_PAYLOAD},
};

#define RU864_DR_COUNT ARRAY_SIZE(ru864_dr_table)

/*
 * RX1 takes the uplink channel and the uplink datarate lowered by the offset
 * (Table 109). Across DR0 to DR7 that table is plain subtraction clamped at
 * DR0, so it needs no array; the DR12 and DR13 rows that break the pattern
 * belong to datarates this region does not carry. 3.13.7 reserves offsets 6
 * and 7 and tells the device not to accept them.
 */
#define RU864_MAX_RX1_DR_OFFSET 5

/*
 * The default channels carry a duty cycle below 1% (Table 100). The band is
 * tracked as a whole rather than per sub-band: RP002 draws no sub-band map
 * for RU864, and the limit the regulator places on an operator-added channel
 * is not something the device is told.
 */
#define RU864_DUTY_CYCLE_INV 100

static struct lwan_band_duty_cycle ru864_band = {
	.cycle_inv = RU864_DUTY_CYCLE_INV,
};

#if defined(CONFIG_ZTEST)
static void ru864_reset(void)
{
	ru864_band.available_at = 0;
}
#endif /* CONFIG_ZTEST */

static int ru864_get_default_channels(struct lwan_channel *ch, size_t *count)
{
	if (*count < RU864_DEFAULT_CH_COUNT) {
		return -ENOMEM;
	}

	ch[0] = (struct lwan_channel){
		.frequency = RU864_FREQ_CH0,
		.min_dr = 0,
		.max_dr = 5,
		.enabled = true,
	};
	ch[1] = (struct lwan_channel){
		.frequency = RU864_FREQ_CH1,
		.min_dr = 0,
		.max_dr = 5,
		.enabled = true,
	};

	*count = RU864_DEFAULT_CH_COUNT;
	return 0;
}

static int ru864_get_tx_params(uint8_t dr, uint8_t tx_power_idx, struct lwan_dr_params *p,
			       int8_t *power_dbm)
{
	uint8_t idx;

	if (dr >= RU864_DR_COUNT) {
		return -EINVAL;
	}

	/* An index past the table steps the power down no further than its end. */
	idx = MIN(tx_power_idx, RU864_MAX_TX_POWER_IDX);

	*p = ru864_dr_table[dr];
	*power_dbm = RU864_MAX_EIRP_DBM - (int8_t)(2 * idx);
	return 0;
}

static int ru864_get_rx1_params(uint32_t tx_freq, uint8_t tx_dr, uint8_t offset, uint32_t *rx1_freq,
				struct lwan_dr_params *p)
{
	uint8_t rx1_dr;

	if (tx_dr >= RU864_DR_COUNT || offset > RU864_MAX_RX1_DR_OFFSET) {
		return -EINVAL;
	}

	/* RX1 uses the channel the uplink went out on (3.13.7). */
	*rx1_freq = tx_freq;

	rx1_dr = (tx_dr > offset) ? (tx_dr - offset) : 0;

	*p = ru864_dr_table[rx1_dr];
	return 0;
}

/*
 * 3.13.4 lets the band take a type 1 CFList as well, read against the 800 MHz
 * fixed channel list of 3.3.1.1. 3.3.1 words that as a MAY for the dynamic
 * channel plan regions and no region in this backend offers it yet, so the
 * shared helper leaves a type 1 list unapplied rather than half-applied.
 */
static const struct lwan_dynamic_plan ru864_plan = {
	.default_ch_count = RU864_DEFAULT_CH_COUNT,
	.ch_max_dr = 5,
	.freq_min = RU864_FREQ_MIN,
	.freq_max = RU864_FREQ_MAX,
};

static int ru864_apply_cflist(const uint8_t cflist[LWAN_CFLIST_SIZE], struct lwan_channel *ch,
			      size_t *count)
{
	return lwan_dynamic_apply_cflist(&ru864_plan, cflist, ch, count);
}

static int ru864_apply_adr_channel_mask(struct lwan_channel *ch, size_t count, uint8_t ch_mask_cntl,
					uint16_t ch_mask)
{
	return lwan_dynamic_apply_block_bank_mask(&ru864_plan, ch, count, ch_mask_cntl, ch_mask);
}

static int ru864_select_data_channel(const struct lwan_channel *ch, size_t count, uint8_t dr,
				     uint32_t *freq, int32_t *delay_ms)
{
	return lwan_dynamic_select_channel(ch, count, LWAN_MAX_CHANNELS, dr, &ru864_band, freq,
					   delay_ms);
}

static int ru864_select_join_channel(const struct lwan_channel *ch, size_t count, uint32_t *freq,
				     uint8_t *dr, int32_t *delay_ms)
{
	int ret;

	/* Only the two default channels carry a Join-Request (Table 101). */
	ret = lwan_dynamic_select_channel(ch, count, RU864_DEFAULT_CH_COUNT, RU864_JOIN_DR,
					  &ru864_band, freq, delay_ms);
	if (ret != 0 && ret != -ENOBUFS) {
		return ret;
	}

	*dr = RU864_JOIN_DR;

	return ret;
}

static void ru864_record_tx(uint32_t freq, uint32_t airtime_ms)
{
	ARG_UNUSED(freq);

	lwan_dynamic_record_tx(&ru864_band, airtime_ms);
}

const struct lwan_region_ops ru864_ops = {
	.ul_dr_count = RU864_DR_COUNT,
	.max_tx_power_idx = RU864_MAX_TX_POWER_IDX,
	.max_rx1_dr_offset = RU864_MAX_RX1_DR_OFFSET,
	.rx2_freq = RU864_RX2_FREQ,
	.dl_dr_table = ru864_dr_table,
	.dl_dr_count = RU864_DR_COUNT,
	.get_default_channels = ru864_get_default_channels,
	.get_tx_params = ru864_get_tx_params,
	.get_rx1_params = ru864_get_rx1_params,
	.apply_cflist = ru864_apply_cflist,
	.apply_adr_channel_mask = ru864_apply_adr_channel_mask,
	.select_join_channel = ru864_select_join_channel,
	.select_data_channel = ru864_select_data_channel,
	.record_tx = ru864_record_tx,
#if defined(CONFIG_ZTEST)
	.reset = ru864_reset,
#endif /* CONFIG_ZTEST */
};

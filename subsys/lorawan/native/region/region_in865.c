/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 RAKwireless Technology Limited
 * SPDX-License-Identifier: Apache-2.0
 *
 * IN865 regional parameters from LoRaWAN Regional Parameters RP002-1.0.5,
 * section 3.12
 * https://resources.lora-alliance.org/technical-specifications/rp002-1-0-5-regional-parameters
 */

#include <zephyr/kernel.h>

#include "dynamic_plan.h"
#include <lorawan.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(lorawan_native_in865, CONFIG_LORAWAN_LOG_LEVEL);

/*
 * Default channels (Table 89). Two of the three sit on a 2.5 kHz grid that
 * KHZ() cannot express, so all three are written in Hz to keep one form.
 */
#define IN865_FREQ_CH0 865062500
#define IN865_FREQ_CH1 865402500
#define IN865_FREQ_CH2 865985000

/* Ends of the channel plan (3.12.2) */
#define IN865_FREQ_MIN KHZ(865000) /* 865 MHz */
#define IN865_FREQ_MAX KHZ(868000) /* 868 MHz */

/* RX2 defaults (3.12.7): 866.55 MHz at DR2 */
#define IN865_RX2_FREQ KHZ(866550)
#define IN865_RX2_DR   2 /* DR2 = SF10/125kHz */

/*
 * Max EIRP (3.12.3) is 29.2 dBm. The field is whole dBm, so the band is
 * described as 29 dBm; rounding down keeps the device inside the limit.
 */
#define IN865_MAX_EIRP_DBM 29

/*
 * TXPower table (Table 94): index 0 = MaxEIRP, step -2 dB per index, up to
 * index 14 = MaxEIRP - 28 dB. Index 15 is defined in TS001.
 */
#define IN865_MAX_TX_POWER_IDX 14

/* Mandatory default channels (Table 89) */
#define IN865_DEFAULT_CH_COUNT 3

/*
 * Join-Requests go out on the three default channels, which Table 90 opens to
 * DR0 through DR5. DR0 is the slowest and so reaches furthest, and the band
 * carries no dwell time (3.12.3) to argue for anything faster.
 */
#define IN865_JOIN_DR 0

/*
 * Datarate table: DR0..DR5 (Table 91).
 *
 * DR0 to DR5 are the certification minimum 3.12.3 requires. DR6 is RFU in
 * this band, DR7 is 50 kbps FSK and DR12 and DR13 are SF6 and SF5, none of
 * which this region carries; validate_dr() rejects them. The maximum payloads
 * are the N values of Tables 96 and 97.
 */
static const struct lwan_dr_params in865_dr_table[] = {
	[0] = {.sf = SF_12, .bw = BW_125_KHZ, .max_payload = 51},
	[1] = {.sf = SF_11, .bw = BW_125_KHZ, .max_payload = 51},
	[2] = {.sf = SF_10, .bw = BW_125_KHZ, .max_payload = 51},
	[3] = {.sf = SF_9, .bw = BW_125_KHZ, .max_payload = 115},
	[4] = {.sf = SF_8, .bw = BW_125_KHZ, .max_payload = LWAN_MAX_REGION_PAYLOAD},
	[5] = {.sf = SF_7, .bw = BW_125_KHZ, .max_payload = LWAN_MAX_REGION_PAYLOAD},
};

#define IN865_DR_COUNT ARRAY_SIZE(in865_dr_table)

/*
 * RX1 downlink datarate (Table 98), indexed by uplink datarate then by
 * RX1DROffset.
 *
 * Offsets 0 to 5 are a subtraction clamped at DR0, but 6 and 7 raise the
 * downlink datarate above the uplink one, so the mapping needs the table.
 * Rows stop at DR5 because that is the fastest uplink this region offers, and
 * the DR7 cell is the combination 3.12.7 tells a device without DR7 not to
 * use.
 */
#define IN865_MAX_RX1_DR_OFFSET 7

/* clang-format off */
static const uint8_t in865_rx1_dr[IN865_DR_COUNT][IN865_MAX_RX1_DR_OFFSET + 1] = {
	[0] = { 0, 0, 0, 0, 0, 0, 1, 2 },
	[1] = { 1, 0, 0, 0, 0, 0, 2, 3 },
	[2] = { 2, 1, 0, 0, 0, 0, 3, 4 },
	[3] = { 3, 2, 1, 0, 0, 0, 4, 5 },
	[4] = { 4, 3, 2, 1, 0, 0, 5, 5 },
	[5] = { 5, 4, 3, 2, 1, 0, 5, 7 },
};
/* clang-format on */

/*
 * Table 89 caps an end-device at 2.5% of the band, against the 10% it allows
 * a gateway. The band is tracked as a whole rather than per sub-band: RP002
 * draws no sub-band map for IN865, and the limit the regulator places on an
 * operator-added channel is not something the device is told.
 */
#define IN865_DUTY_CYCLE_INV 40

static struct lwan_band_duty_cycle in865_band = {
	.cycle_inv = IN865_DUTY_CYCLE_INV,
};

#if defined(CONFIG_ZTEST)
static void in865_reset(void)
{
	in865_band.available_at = 0;
}
#endif /* CONFIG_ZTEST */

static int in865_get_default_channels(struct lwan_channel *ch, size_t *count)
{
	static const uint32_t freq[IN865_DEFAULT_CH_COUNT] = {
		IN865_FREQ_CH0,
		IN865_FREQ_CH1,
		IN865_FREQ_CH2,
	};

	if (*count < IN865_DEFAULT_CH_COUNT) {
		return -ENOMEM;
	}

	for (size_t i = 0; i < IN865_DEFAULT_CH_COUNT; i++) {
		ch[i] = (struct lwan_channel){
			.frequency = freq[i],
			.min_dr = 0,
			.max_dr = 5,
			.enabled = true,
		};
	}

	*count = IN865_DEFAULT_CH_COUNT;
	return 0;
}

static int in865_get_tx_params(uint8_t dr, uint8_t tx_power_idx, struct lwan_dr_params *p,
			       int8_t *power_dbm)
{
	uint8_t idx;

	if (dr >= IN865_DR_COUNT) {
		return -EINVAL;
	}

	/* An index past the table steps the power down no further than its end. */
	idx = MIN(tx_power_idx, IN865_MAX_TX_POWER_IDX);

	*p = in865_dr_table[dr];
	*power_dbm = IN865_MAX_EIRP_DBM - (int8_t)(2 * idx);
	return 0;
}

static int in865_get_rx1_params(uint32_t tx_freq, uint8_t tx_dr, uint8_t offset, uint32_t *rx1_freq,
				struct lwan_dr_params *p)
{
	uint8_t rx1_dr;

	if (tx_dr >= IN865_DR_COUNT || offset > IN865_MAX_RX1_DR_OFFSET) {
		return -EINVAL;
	}

	/* RX1 uses the channel the uplink went out on (3.12.7). */
	*rx1_freq = tx_freq;

	rx1_dr = in865_rx1_dr[tx_dr][offset];

	/*
	 * The table reaches DR7, which this region does not carry. Refusing
	 * the window is better than listening on the wrong datarate; 3.12.7
	 * puts the duty of avoiding the combination on the network.
	 */
	if (rx1_dr >= IN865_DR_COUNT) {
		LOG_WRN("RX1 DR%u unsupported (uplink DR%u, offset %u)", rx1_dr, tx_dr, offset);
		return -EINVAL;
	}

	*p = in865_dr_table[rx1_dr];
	return 0;
}

/*
 * 3.12.4 lets the band take a type 1 CFList as well, read against the 800 MHz
 * fixed channel list of 3.3.1.1. 3.3.1 words that as a MAY for the dynamic
 * channel plan regions and no region in this backend offers it yet, so the
 * shared helper leaves a type 1 list unapplied rather than half-applied.
 */
static const struct lwan_dynamic_plan in865_plan = {
	.default_ch_count = IN865_DEFAULT_CH_COUNT,
	.ch_max_dr = 5,
	.freq_min = IN865_FREQ_MIN,
	.freq_max = IN865_FREQ_MAX,
};

static int in865_apply_cflist(const uint8_t cflist[LWAN_CFLIST_SIZE], struct lwan_channel *ch,
			      size_t *count)
{
	return lwan_dynamic_apply_cflist(&in865_plan, cflist, ch, count);
}

/* ChMaskCntl encoding (Table 95) is the shared block and bank one. */
static int in865_apply_adr_channel_mask(struct lwan_channel *ch, size_t count, uint8_t ch_mask_cntl,
					uint16_t ch_mask)
{
	return lwan_dynamic_apply_block_bank_mask(&in865_plan, ch, count, ch_mask_cntl, ch_mask);
}

static int in865_select_data_channel(const struct lwan_channel *ch, size_t count, uint8_t dr,
				     uint32_t *freq, int32_t *delay_ms)
{
	return lwan_dynamic_select_channel(ch, count, LWAN_MAX_CHANNELS, dr, &in865_band, freq,
					   delay_ms);
}

static int in865_select_join_channel(const struct lwan_channel *ch, size_t count, uint32_t *freq,
				     uint8_t *dr, int32_t *delay_ms)
{
	int ret;

	/* Only the three default channels carry a Join-Request (Table 90). */
	ret = lwan_dynamic_select_channel(ch, count, IN865_DEFAULT_CH_COUNT, IN865_JOIN_DR,
					  &in865_band, freq, delay_ms);
	if (ret != 0 && ret != -ENOBUFS) {
		return ret;
	}

	*dr = IN865_JOIN_DR;

	return ret;
}

static void in865_record_tx(uint32_t freq, uint32_t airtime_ms)
{
	ARG_UNUSED(freq);

	lwan_dynamic_record_tx(&in865_band, airtime_ms);
}

const struct lwan_region_ops in865_ops = {
	.default_rx2_dr = IN865_RX2_DR,
	.ul_dr_count = IN865_DR_COUNT,
	.max_tx_power_idx = IN865_MAX_TX_POWER_IDX,
	.max_rx1_dr_offset = IN865_MAX_RX1_DR_OFFSET,
	.rx2_freq = IN865_RX2_FREQ,
	.dl_dr_table = in865_dr_table,
	.dl_dr_count = IN865_DR_COUNT,
	.get_default_channels = in865_get_default_channels,
	.get_tx_params = in865_get_tx_params,
	.get_rx1_params = in865_get_rx1_params,
	.apply_cflist = in865_apply_cflist,
	.apply_adr_channel_mask = in865_apply_adr_channel_mask,
	.select_join_channel = in865_select_join_channel,
	.select_data_channel = in865_select_data_channel,
	.record_tx = in865_record_tx,
#if defined(CONFIG_ZTEST)
	.reset = in865_reset,
#endif /* CONFIG_ZTEST */
};

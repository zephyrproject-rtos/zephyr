/*
 * Copyright (c) 2026 Carlo Caione <ccaione@baylibre.com>
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef SUBSYS_LORAWAN_NATIVE_REGION_REGION_H_
#define SUBSYS_LORAWAN_NATIVE_REGION_REGION_H_

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#include <zephyr/drivers/lora.h>
#include <zephyr/lorawan/lorawan.h>
#include <zephyr/sys/util.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Join-Accept CFList (RP002-1.0.5, 3.3.1): five entries and a type octet in
 * 16 bytes. Type 0 lists frequencies and belongs to the dynamic channel plan
 * regions; type 1 lists channel masks and belongs to the fixed plan ones,
 * which 3.3.1 forbids from accepting type 0.
 */
#define LWAN_CFLIST_SIZE        16
#define LWAN_CFLIST_TYPE_OFFSET 15
#define LWAN_CFLIST_ENTRIES     5

#define LWAN_CFLIST_TYPE_FREQ    0
#define LWAN_CFLIST_FREQ_STEP_HZ 100

#define LWAN_CFLIST_TYPE_CH_MASK 1

/* Application payload ceiling at datarates that allow the largest frames. */
#define LWAN_MAX_REGION_PAYLOAD (IS_ENABLED(CONFIG_LORAWAN_NATIVE_REPEATER_COMPATIBLE) ? 222 : 242)

struct lwan_channel {
	/* Frequency in Hz */
	uint32_t frequency;
	/* Lowest datarate index allowed on this channel */
	uint8_t min_dr;
	/* Highest datarate index allowed on this channel */
	uint8_t max_dr;
	/* Channel enabled for TX selection */
	bool enabled;
};

struct lwan_dr_params {
	/* LoRa spreading factor */
	enum lora_datarate sf;
	/* LoRa bandwidth */
	enum lora_signal_bandwidth bw;
	/* Maximum application payload in bytes */
	uint8_t max_payload;
};

struct lwan_region_ops {
	/**
	 * @brief Datarate the RX2 window uses until a Join-Accept names one.
	 *
	 * The network picks the RX2 datarate in the Join-Accept, but the
	 * window that receives the Join-Accept itself opens before that, on
	 * whatever the region calls its default. Leaving the field out means
	 * DR0, which is the default the regions that want DR0 already have.
	 */
	uint8_t default_rx2_dr;

	/**
	 * @brief Maximum EIRP the band allows, in dBm.
	 *
	 * The TXPower index counts down from this, so a TxParamSetupReq that
	 * lowers it moves the whole ladder rather than trimming its bottom.
	 * Only a region that takes that command needs the field; leaving it
	 * out means the command cannot reach it.
	 */
	int8_t max_eirp_dbm;

	/**
	 * @brief Uplink dwell time limit the region boots under.
	 *
	 * A band whose regulator caps how long a device may hold the channel
	 * tells the device to assume the cap is in force from boot until a
	 * TxParamSetupReq says otherwise. Leaving the field out means no cap,
	 * which is what the bands without one want.
	 */
	bool default_ul_dwell_time;

	/**
	 * @brief Number of uplink datarates the region defines.
	 *
	 * Datarates DR0 to this count minus one are the ones the region
	 * implements, so a datarate the network names outside the range is
	 * one the device cannot transmit on.
	 */
	uint8_t ul_dr_count;

	/**
	 * @brief Highest TXPower index the region's power table defines.
	 */
	uint8_t max_tx_power_idx;

	/**
	 * @brief Highest RX1DROffset the region allows.
	 */
	uint8_t max_rx1_dr_offset;

	/**
	 * @brief Frequency the RX2 window opens on.
	 */
	uint32_t rx2_freq;

	/**
	 * @brief Downlink datarates, indexed from @ref dl_dr_base.
	 *
	 * A band that numbers its downlink datarates in a space of their own
	 * starts the table above DR0. A band that shares one space with the
	 * uplink points this at the same table and leaves the base at 0.
	 */
	const struct lwan_dr_params *dl_dr_table;

	/** @brief Datarate the first entry of @ref dl_dr_table stands for. */
	uint8_t dl_dr_base;

	/** @brief Number of entries in @ref dl_dr_table. */
	uint8_t dl_dr_count;

	/**
	 * @brief Get the default channels for this region.
	 *
	 * @param ch Output channel array.
	 * @param count In: max entries; Out: number of channels written.
	 * @return 0 on success, negative errno on failure.
	 */
	int (*get_default_channels)(struct lwan_channel *ch, size_t *count);

	/**
	 * @brief Get TX parameters for a given datarate and power index.
	 *
	 * The @p tx_power_idx parameter selects a region-specific power
	 * level (typically updated by LinkADRReq); pass 0 for the region's
	 * maximum EIRP.  Callers must ensure @p tx_power_idx is valid via
	 * @ref lwan_region_validate_tx_power before calling this;
	 * out-of-range values
	 * are clamped silently rather than rejected.
	 *
	 * @param dr Datarate index.
	 * @param tx_power_idx TX power index (0 = region maximum EIRP).
	 * @param p Output: SF/BW/max_payload parameters.
	 * @param power_dbm Output: TX power in dBm for this (dr, idx).
	 * @return 0 on success, negative errno on failure.
	 */
	int (*get_tx_params)(uint8_t dr, uint8_t tx_power_idx,
			     struct lwan_dr_params *p, int8_t *power_dbm);

	/**
	 * @brief Get RX1 window parameters.
	 *
	 * @param tx_freq TX frequency used.
	 * @param tx_dr TX datarate index.
	 * @param offset RX1 DR offset from join accept.
	 * @param rx1_freq Output: RX1 frequency.
	 * @param p Output: RX1 datarate parameters.
	 * @return 0 on success, negative errno on failure.
	 */
	int (*get_rx1_params)(uint32_t tx_freq, uint8_t tx_dr,
			      uint8_t offset, uint32_t *rx1_freq,
			      struct lwan_dr_params *p);

	/**
	 * @brief Apply a CFList from join accept.
	 *
	 * @param cflist CFList from the Join-Accept, LWAN_CFLIST_SIZE bytes.
	 * @param ch Channel array to update.
	 * @param count In: current count; Out: updated count.
	 * @return 0 on success, negative errno on failure.
	 */
	int (*apply_cflist)(const uint8_t cflist[LWAN_CFLIST_SIZE], struct lwan_channel *ch,
			    size_t *count);

	/**
	 * @brief Validate and apply a ChMaskCntl + ChMask from a LinkADRReq.
	 *
	 * Validates the (@p ch_mask_cntl, @p ch_mask) pair against the
	 * region's rules (reserved control values, default-channel
	 * protection, non-empty result) and, only on success, commits the
	 * new enabled set to @p ch in place.  On failure @p ch is left
	 * untouched.  The meaning of @p ch_mask_cntl is region-specific.
	 *
	 * @param ch Channel array (modified in place on success).
	 * @param count Number of entries in @p ch.
	 * @param ch_mask_cntl ChMaskCntl field from the Redundancy byte (0..7).
	 * @param ch_mask 16-bit channel mask from the LinkADRReq.
	 * @return 0 on success, -EINVAL if the request is rejected.
	 */
	int (*apply_adr_channel_mask)(struct lwan_channel *ch, size_t count,
				      uint8_t ch_mask_cntl, uint16_t ch_mask);

	/**
	 * @brief Select a random channel for join request TX.
	 *
	 * @param ch Channel array.
	 * @param count Number of channels.
	 * @param freq Output: selected frequency.
	 * @param dr Output (on success or -ENOBUFS): datarate index the
	 *           join request will use.
	 * @param delay_ms Output (only on -ENOBUFS): ms until the earliest
	 *                 matching channel opens.  Not touched on success
	 *                 or -ENOENT.
	 * @return 0 on success, -ENOENT if no enabled channel exists,
	 *         -ENOBUFS if channels exist but all are duty-cycle-blocked.
	 */
	int (*select_join_channel)(const struct lwan_channel *ch,
				   size_t count, uint32_t *freq,
				   uint8_t *dr, int32_t *delay_ms);

	/**
	 * @brief Select a random channel for data TX at the given datarate.
	 *
	 * Picks a random enabled channel whose DR range includes the
	 * requested datarate.
	 *
	 * @param ch Channel array.
	 * @param count Number of channels.
	 * @param dr Desired datarate index.
	 * @param freq Output: selected frequency.
	 * @param delay_ms Output (only on -ENOBUFS): ms until the earliest
	 *                 matching channel opens.  Not touched on success
	 *                 or -ENOENT.
	 * @return 0 on success, -ENOENT if no channel supports the DR,
	 *         -ENOBUFS if channels match the DR but all are
	 *         duty-cycle-blocked.
	 */
	int (*select_data_channel)(const struct lwan_channel *ch,
				    size_t count, uint8_t dr,
				    uint32_t *freq, int32_t *delay_ms);

	/**
	 * @brief Cap the TX power for one channel.
	 *
	 * A plan whose EIRP limit is not the same across its whole
	 * frequency range needs the cap applied per channel, which
	 * get_tx_params() cannot do because it never sees the channel.
	 * Left NULL where one limit covers the plan.
	 *
	 * @param freq Frequency the stack is about to transmit on.
	 * @param power_dbm TX power, lowered in place where the channel
	 *                  calls for it.
	 */
	void (*clamp_tx_power)(uint32_t freq, int8_t *power_dbm);

	/**
	 * @brief Get the listen-before-talk parameters for a channel.
	 *
	 * A region that keeps the air clear with LBT rather than a duty
	 * cycle reports the RSSI the channel has to stay under and how long
	 * to listen before deciding. Left NULL by the regions that do not
	 * work that way.
	 *
	 * @param freq Frequency the stack is about to transmit on.
	 * @param bandwidth_hz Output: how wide a slice around the channel to
	 *                     measure, which is usually wider than the
	 *                     channel itself.
	 * @param threshold_dbm Output: the channel counts as busy at or
	 *                      above this RSSI.
	 * @param scan_time_ms Output: how long to listen.
	 * @return 0 when LBT applies to this channel, -ENOTSUP when it does
	 *         not.
	 */
	int (*get_lbt_params)(uint32_t freq, uint32_t *bandwidth_hz, int16_t *threshold_dbm,
			      uint32_t *scan_time_ms);

	/**
	 * @brief How many further channels to draw when one is busy.
	 *
	 * Selection draws at random, so each retry is a fresh draw. Only
	 * read where get_lbt_params() is set; zero there means the first
	 * busy channel ends the attempt.
	 */
	uint8_t max_lbt_retries;

	/**
	 * @brief Record a completed TX for duty cycle tracking.
	 *
	 * @param freq TX frequency in Hz.
	 * @param airtime_ms On-air time in milliseconds.
	 */
	void (*record_tx)(uint32_t freq, uint32_t airtime_ms);

	/**
	 * @brief Get TX parameters while an uplink dwell time limit applies.
	 *
	 * Only a region that caps how long a device may hold the channel
	 * has these, and only such a region takes a TxParamSetupReq. The
	 * rest leave both dwell ops out, and the command goes unanswered
	 * the way an unimplemented one does.
	 *
	 * Arguments and return match @ref get_tx_params. A datarate whose
	 * frame cannot fit the limit is refused.
	 */
	int (*get_dwell_tx_params)(uint8_t dr, uint8_t tx_power_idx,
				   struct lwan_dr_params *p, int8_t *power_dbm);

	/**
	 * @brief Get RX1 parameters while a downlink dwell time limit applies.
	 *
	 * Arguments and return match @ref get_rx1_params.
	 */
	int (*get_dwell_rx1_params)(uint32_t tx_freq, uint8_t tx_dr,
				    uint8_t offset, uint32_t *rx1_freq,
				    struct lwan_dr_params *p);

#if defined(CONFIG_ZTEST)
	/** Reset region state to its boot-time defaults. */
	void (*reset)(void);
#endif /* CONFIG_ZTEST */
};

struct lwan_ctx;

/**
 * @brief Validate a datarate index for a region.
 *
 * Checks a datarate the network named, in a LinkADRReq for instance,
 * before the stack commits to it.
 *
 * @param ops Region operations.
 * @param dr Datarate index, 0 to 15 from the wire.
 * @retval 0 The region defines the datarate.
 * @retval -EINVAL The region does not define it.
 */
int lwan_region_validate_dr(const struct lwan_region_ops *ops, uint8_t dr);

/**
 * @brief Validate a TXPower index for a region.
 *
 * The index is region-specific and each region maps it to a dBm value.
 *
 * @param ops Region operations.
 * @param tx_power_idx TXPower index, 0 to 15 from the wire.
 * @retval 0 The region's power table defines the index.
 * @retval -EINVAL The index is above the table.
 */
int lwan_region_validate_tx_power(const struct lwan_region_ops *ops, uint8_t tx_power_idx);

/**
 * @brief Validate the DLSettings byte of a Join-Accept.
 *
 * @param ops Region operations.
 * @param rx1_dr_offset RX1 datarate offset, 0 to 7 from the wire.
 * @param rx2_datarate RX2 datarate index, 0 to 15 from the wire.
 * @retval 0 Both fields are in range for the region.
 * @retval -EINVAL Either field is out of range.
 */
int lwan_region_validate_dl_settings(const struct lwan_region_ops *ops, uint8_t rx1_dr_offset,
				     uint8_t rx2_datarate);

/**
 * @brief Get the RX2 window parameters for a downlink datarate.
 *
 * @param ops Region operations.
 * @param dr RX2 datarate index.
 * @param freq Output, the RX2 frequency.
 * @param p Output, the RX2 datarate parameters.
 * @retval 0 On success.
 * @retval -EINVAL The region does not define the datarate.
 */
int lwan_region_rx2_params(const struct lwan_region_ops *ops, uint8_t dr, uint32_t *freq,
			   struct lwan_dr_params *p);

/**
 * @brief Get TX parameters for the dwell time the session is under.
 *
 * Routes to @ref lwan_region_ops.get_dwell_tx_params while an uplink
 * dwell time limit is in force, and to @ref lwan_region_ops.get_tx_params
 * otherwise.
 */
int lwan_region_tx_params(const struct lwan_ctx *ctx, uint8_t dr,
			  uint8_t tx_power_idx, struct lwan_dr_params *p,
			  int8_t *power_dbm);

/**
 * @brief Get RX1 parameters for the dwell time the session is under.
 *
 * Routes to @ref lwan_region_ops.get_dwell_rx1_params while a downlink
 * dwell time limit is in force, and to @ref lwan_region_ops.get_rx1_params
 * otherwise.
 */
int lwan_region_rx1_params(const struct lwan_ctx *ctx, uint32_t tx_freq,
			   uint8_t tx_dr, uint8_t offset, uint32_t *rx1_freq,
			   struct lwan_dr_params *p);

/**
 * @brief Lowest datarate the region accepts for an uplink right now.
 *
 * A band that caps how long a device may hold the channel leaves its
 * slowest datarates without a payload while that cap is in force, so the
 * floor moves with the dwell time a TxParamSetupReq set. The lookup walks
 * up from DR0 and returns the first datarate the region takes.
 *
 * @param ctx LoRaWAN context.
 * @return Lowest usable datarate, or DR0 if the region takes none.
 */
uint8_t lwan_region_min_dr(const struct lwan_ctx *ctx);

/* Returns NULL if the region is not supported by this backend */
const struct lwan_region_ops *lwan_region_get(enum lorawan_region region);

#ifdef __cplusplus
}
#endif

#endif /* SUBSYS_LORAWAN_NATIVE_REGION_REGION_H_ */

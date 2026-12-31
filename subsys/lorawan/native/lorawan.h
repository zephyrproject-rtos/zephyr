/*
 * Copyright (c) 2026 Carlo Caione <ccaione@baylibre.com>
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef SUBSYS_LORAWAN_NATIVE_LORAWAN_H_
#define SUBSYS_LORAWAN_NATIVE_LORAWAN_H_

#include <zephyr/spinlock.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/slist.h>
#include <zephyr/lorawan/lorawan.h>
#include <psa/crypto.h>

#include "region/region.h"

#ifdef __cplusplus
extern "C" {
#endif

enum lwan_flag {
	LWAN_FLAG_STARTED,
	LWAN_FLAG_JOINED,
	LWAN_FLAG_COUNT,
};

#define LWAN_MAX_CHANNELS	CONFIG_LORAWAN_NATIVE_MAX_CHANNELS

struct lwan_session {
	/* Device address assigned during join */
	uint32_t dev_addr;
	/* AppSKey for payload encrypt/decrypt (FPort > 0) */
	psa_key_id_t app_s_key;
	/* FNwkSIntKey for MIC computation (CMAC) */
	psa_key_id_t fnwk_s_int_cmac;
	/* FNwkSIntKey for payload encrypt/decrypt (FPort 0, ECB) */
	psa_key_id_t fnwk_s_int_ecb;
	/* RX1 datarate offset from DLSettings */
	uint8_t rx1_dr_offset;
	/* RX2 datarate index from DLSettings */
	uint8_t rx2_datarate;
	/* RX delay in seconds; 0 means 1 second per spec */
	uint8_t rx_delay;
	/* Uplink frame counter */
	uint32_t fcnt_up;
	/* Downlink frame counter */
	uint32_t fcnt_down;
};

/*
 * MAC-layer state driven by LoRaWAN MAC commands and the ADR algorithm.
 * Separate from @ref lwan_session because it survives re-joins and is
 * mutated from the network side (LinkADRReq etc.) as well as from the
 * application (lorawan_enable_adr).
 */
struct lwan_mac_state {
	/* Opt-in to network-managed DR/power: sets FCtrl.ADR on uplinks */
	bool adr_enabled;
	/* Current TX power index (0 = region max; set by LinkADRReq) */
	uint8_t tx_power_idx;
	/* Times an unconfirmed uplink repeats, as the Redundancy field of a
	 * LinkADRReq last set it. One until a request says otherwise.
	 */
	uint8_t nb_trans;

	/* Dwell time limits in force, as last set by TxParamSetupReq.
	 * Regions that cap neither leave both clear.
	 */
	bool ul_dwell_time;
	bool dl_dwell_time;
	/* EIRP ceiling a TxParamSetupReq imposed, in dBm; 0 until one does,
	 * which the command cannot ask for since its table starts at 8 dBm.
	 */
	int8_t max_eirp_dbm;

	/* UL: a TxParamSetupAns is owed and rides every uplink until a
	 * Class A downlink arrives (TS001 5.8)
	 */
	bool tx_param_setup_ans_pending;

	/* UL: a DevStatusAns is owed for a DevStatusReq, carrying the battery
	 * level and the SNR of the downlink that asked for it (TS001 5.5).
	 * The command leaves the downlink parameters alone, so unlike the
	 * TxParamSetupAns the answer goes out once.
	 */
	bool dev_status_ans_pending;
	int8_t dev_status_snr;
	/* UL: whether the last build call put it in the frame */
	bool ul_built_dev_status_ans;

	/* UL: LinkADRAns bytes still owed, one for each LinkADRReq in the
	 * block the network sent, all carrying link_adr_ans_status
	 */
	uint8_t link_adr_ans_pending;
	uint8_t link_adr_ans_status;
	/* UL: how many of them the last build call put in the frame */
	uint8_t ul_built_link_adr_ans;

	/* UL: a LinkCheckReq is queued and should ride on the next uplink */
	bool link_check_pending;
	/* UL: snapshot recorded by mac_cmd_build_ul_fopts() so a successful
	 * TX (commit) can drop the request while a failed TX (no commit)
	 * leaves it queued for a retry
	 */
	bool ul_built_link_check_req;

	/* DL: most-recent LinkCheckAns payload awaiting delivery to the
	 * registered application callback on the system workqueue
	 */
	bool link_check_ans_valid;
	uint8_t link_check_margin;
	uint8_t link_check_gw_cnt;

	/* UL: a DeviceTimeReq is queued and should ride on the next uplink */
	bool device_time_pending;
	/* UL: snapshot recorded by mac_cmd_build_ul_fopts(), the same role
	 * ul_built_link_check_req plays for the link check
	 */
	bool ul_built_device_time_req;
	/* Uptime at which the last uplink left the radio, the instant a
	 * DeviceTimeAns puts a network time on (TS001 5.9)
	 */
	int64_t ul_tx_done_ms;

	/* DL: GPS time at boot in milliseconds, as placed by the last
	 * DeviceTimeAns; the clock is unsynchronized until one arrives.
	 * Published state, so both are written and read under
	 * lwan_ctx.published_lock.
	 */
	bool device_time_valid;
	int64_t gps_time_at_boot_ms;
};

struct lwan_ctx {
	/* Current session keys and counters */
	struct lwan_session session;
	/* MAC-layer state (driven by MAC commands / ADR) */
	struct lwan_mac_state mac;
	/* Region-specific operations (channel plan, DR tables) */
	const struct lwan_region_ops *region;
	/* Configured channel list */
	struct lwan_channel channels[LWAN_MAX_CHANNELS];
	/* Number of active channels */
	size_t channel_count;
	/* Current uplink datarate */
	enum lorawan_datarate current_dr;
	/* State flags (started, joined) */
	ATOMIC_DEFINE(flags, LWAN_FLAG_COUNT);
	/* Max retries for confirmed uplinks */
	uint8_t conf_tries;
	/* Pending action bitmask (e.g. ACK to send) */
	uint8_t pending;
	/* Registered downlink callbacks */
	sys_slist_t dl_callbacks;
	/* Guards the state a public getter reads on the caller's thread
	 * while the engine thread writes it.  The engine publishes under it
	 * and a getter takes its snapshot under it, so a reader never sees a
	 * half-written 64-bit value or fields from two different updates.
	 */
	struct k_spinlock published_lock;
};

/**
 * @brief Report the datarate now in use to the application.
 *
 * @param dr Datarate the session has moved to.
 */
void lwan_notify_dr_changed(enum lorawan_datarate dr);

#ifdef __cplusplus
}
#endif

#endif /* SUBSYS_LORAWAN_NATIVE_LORAWAN_H_ */

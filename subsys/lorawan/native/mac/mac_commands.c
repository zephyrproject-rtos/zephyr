/*
 * Copyright (c) 2026 Carlo Caione <ccaione@baylibre.com>
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>

#include <lorawan.h>
#include "mac_commands.h"

#include <zephyr/logging/log.h>
LOG_MODULE_DECLARE(lorawan_native_mac, CONFIG_LORAWAN_LOG_LEVEL);

/* LinkCheckReq on-the-wire length: CID only, no payload */
#define MAC_CMD_LINK_CHECK_REQ_LEN	1
#define MAC_CMD_TX_PARAM_SETUP_ANS_LEN	1
/* DeviceTimeReq is a request with no payload either */
#define MAC_CMD_DEVICE_TIME_REQ_LEN	1
/* LinkADRReq carries four payload bytes, its answer a status byte */
#define MAC_CMD_LINK_ADR_REQ_LEN	5
#define MAC_CMD_LINK_ADR_ANS_LEN	2
/* DevStatusReq has no payload, its answer two bytes behind the CID */
#define MAC_CMD_DEV_STATUS_ANS_LEN	3

/* DataRate, TXPower and NbTrans all take this value to mean "leave the
 * parameter where it is" (TS001 5.2).
 */
#define MAC_CMD_LINK_ADR_KEEP		0x0fU

#define MAC_CMD_LINK_ADR_CH_MASK_CNTL(x)	(((x) >> 4) & 0x07U)
#define MAC_CMD_LINK_ADR_NB_TRANS(x)		((x) & 0x0fU)
#define MAC_CMD_LINK_ADR_DR(x)			(((x) >> 4) & 0x0fU)
#define MAC_CMD_LINK_ADR_TX_POWER(x)		((x) & 0x0fU)

#define MAC_CMD_LINK_ADR_ANS_CH_MASK	BIT(0)
#define MAC_CMD_LINK_ADR_ANS_DR		BIT(1)
#define MAC_CMD_LINK_ADR_ANS_POWER	BIT(2)
#define MAC_CMD_LINK_ADR_ANS_OK		(MAC_CMD_LINK_ADR_ANS_CH_MASK |	\
					 MAC_CMD_LINK_ADR_ANS_DR |	\
					 MAC_CMD_LINK_ADR_ANS_POWER)

/*
 * A block applies its channel masks one after another, so a request that
 * fails partway has to put back the set the device started on. Only the
 * enabled flags move, and those fit in a bitmap far smaller than a copy
 * of the channel array.
 */
#define MAC_CMD_CH_BITMAP_LEN	DIV_ROUND_UP(LWAN_MAX_CHANNELS, 8)

/* The DeviceTimeAns fractional second counts in 1/256 s increments */
#define MAC_CMD_DEVICE_TIME_FRAC_HZ	256

/* RadioStatus holds the SNR as a signed six-bit field (TS001 5.5) */
#define MAC_CMD_DEV_STATUS_SNR_MASK	0x3fU
#define MAC_CMD_DEV_STATUS_SNR_MIN	(-32)
#define MAC_CMD_DEV_STATUS_SNR_MAX	31
/* Battery level the answer reports when the application supplies none */
#define MAC_CMD_DEV_STATUS_NO_BATTERY	0xffU

/* Downlink command payload lengths in bytes, excluding the CID */
struct mac_dl_cmd_info {
	uint8_t cid;
	uint8_t payload_len;
};

static const struct mac_dl_cmd_info dl_cmd_table[] = {
	{ MAC_CMD_RESET,		1 },
	{ MAC_CMD_LINK_CHECK,		2 },	/* Margin + GwCnt */
	{ MAC_CMD_LINK_ADR,		4 },
	{ MAC_CMD_DUTY_CYCLE,		1 },
	{ MAC_CMD_RX_PARAM_SETUP,	4 },
	{ MAC_CMD_DEV_STATUS,		0 },
	{ MAC_CMD_NEW_CHANNEL,		5 },
	{ MAC_CMD_RX_TIMING_SETUP,	1 },
	{ MAC_CMD_TX_PARAM_SETUP,	1 },
	{ MAC_CMD_DL_CHANNEL,		4 },
	{ MAC_CMD_REKEY,		1 },
	{ MAC_CMD_ADR_PARAM_SETUP,	1 },
	{ MAC_CMD_DEVICE_TIME,		5 },
	{ MAC_CMD_FORCE_REJOIN,		2 },
	{ MAC_CMD_REJOIN_PARAM,		1 },
	{ MAC_CMD_PING_SLOT_INFO,	0 },	/* PingSlotInfoAns is empty */
	{ MAC_CMD_PING_SLOT_CHAN,	4 },
	{ MAC_CMD_BEACON_TIMING,	3 },
	{ MAC_CMD_BEACON_FREQ,		3 },
	{ MAC_CMD_DEVICE_MODE,		1 },
};

static lorawan_link_check_ans_cb_t link_check_cb;
static lorawan_battery_level_cb_t battery_level_cb;

void mac_cmd_set_link_check_cb(lorawan_link_check_ans_cb_t cb)
{
	link_check_cb = cb;
}

void mac_cmd_set_battery_level_cb(lorawan_battery_level_cb_t cb)
{
	battery_level_cb = cb;
}

static void mac_cmd_handle_link_check_ans(struct lwan_ctx *ctx,
					  uint8_t margin, uint8_t gw_cnt)
{
	ctx->mac.link_check_margin = margin;
	ctx->mac.link_check_gw_cnt = gw_cnt;
	ctx->mac.link_check_ans_valid = true;

	LOG_INF("LinkCheckAns: margin=%u dB, gateways=%u", margin, gw_cnt);
}

void mac_cmd_deliver_link_check_ans(struct lwan_ctx *ctx)
{
	uint8_t margin;
	uint8_t gw_cnt;

	if (!ctx->mac.link_check_ans_valid) {
		return;
	}

	margin = ctx->mac.link_check_margin;
	gw_cnt = ctx->mac.link_check_gw_cnt;
	ctx->mac.link_check_ans_valid = false;

	if (link_check_cb != NULL) {
		link_check_cb(margin, gw_cnt);
	}
}

bool mac_cmd_has_pending_delivery(struct lwan_ctx *ctx)
{
	return ctx->mac.link_check_ans_valid;
}

/*
 * TS001 5.9: the answer carries the GPS time at the end of the uplink that
 * requested it, as seconds since the GPS epoch followed by a fractional
 * second in 1/256 s increments, both little endian.  Anchoring it to the
 * uptime of that transmission turns it into an offset the clock can be read
 * from later.
 */
static void mac_cmd_handle_device_time_ans(struct lwan_ctx *ctx, const uint8_t *payload)
{
	uint32_t seconds = sys_get_le32(payload);
	uint8_t frac = payload[4];
	int64_t gps_ms;

	gps_ms = (int64_t)seconds * (int64_t)MSEC_PER_SEC +
		 ((int64_t)frac * (int64_t)MSEC_PER_SEC) / MAC_CMD_DEVICE_TIME_FRAC_HZ;

	K_SPINLOCK(&ctx->published_lock) {
		ctx->mac.gps_time_at_boot_ms = gps_ms - ctx->mac.ul_tx_done_ms;
		ctx->mac.device_time_valid = true;
	}

	LOG_INF("DeviceTimeAns: %u s since the GPS epoch plus %u/256 s", seconds, frac);
}

int mac_cmd_device_time_get(struct lwan_ctx *ctx, uint32_t *gps_time)
{
	int64_t now = k_uptime_get();
	int64_t offset_ms = 0;
	int64_t gps_s;
	bool valid = false;

	/* k_uptime_get() takes a kernel lock of its own, so it is read
	 * before this one rather than inside it.
	 */
	K_SPINLOCK(&ctx->published_lock) {
		valid = ctx->mac.device_time_valid;
		offset_ms = ctx->mac.gps_time_at_boot_ms;
	}

	if (!valid) {
		return -EAGAIN;
	}

	gps_s = (offset_ms + now) / (int64_t)MSEC_PER_SEC;

	*gps_time = (uint32_t)gps_s;

	return 0;
}

static void mac_cmd_save_channels(const struct lwan_ctx *ctx, uint8_t *saved)
{
	memset(saved, 0, MAC_CMD_CH_BITMAP_LEN);

	for (size_t i = 0; i < ctx->channel_count; i++) {
		if (ctx->channels[i].enabled) {
			saved[i / 8] |= BIT(i % 8);
		}
	}
}

static void mac_cmd_restore_channels(struct lwan_ctx *ctx, const uint8_t *saved)
{
	for (size_t i = 0; i < ctx->channel_count; i++) {
		ctx->channels[i].enabled = (saved[i / 8] & BIT(i % 8)) != 0U;
	}
}

/*
 * A datarate the network names has to be one the region defines, one the
 * device can still raise a frame on under the dwell time in force, and one
 * that at least one channel left enabled by this very block accepts.
 */
static bool mac_cmd_link_adr_dr_ok(const struct lwan_ctx *ctx, uint8_t dr)
{
	struct lwan_dr_params p;
	int8_t power;

	if (dr >= ctx->region->ul_dr_count) {
		return false;
	}

	if (lwan_region_tx_params(ctx, dr, ctx->mac.tx_power_idx, &p, &power) != 0) {
		return false;
	}

	for (size_t i = 0; i < ctx->channel_count; i++) {
		const struct lwan_channel *ch = &ctx->channels[i];

		if (ch->enabled && dr >= ch->min_dr && dr <= ch->max_dr) {
			return true;
		}
	}

	return false;
}

/*
 * TS001 5.2: LinkADRReqs that follow one another form a single block. The
 * channel masks apply in order, only the last request's DataRate, TXPower
 * and Redundancy count, and the device answers with one LinkADRAns per
 * request, all carrying the same status. Nothing is committed unless all
 * three status bits survive, so a rejected block leaves the device exactly
 * where it was. A second block in the same frame is dropped unanswered.
 *
 * @return Number of bytes the block occupies.
 */
static size_t mac_cmd_handle_link_adr_block(struct lwan_ctx *ctx, const uint8_t *buf,
					    size_t len, bool skip)
{
	uint8_t saved[MAC_CMD_CH_BITMAP_LEN];
	uint8_t status = MAC_CMD_LINK_ADR_ANS_OK;
	uint8_t dr = MAC_CMD_LINK_ADR_KEEP;
	uint8_t tx_power = MAC_CMD_LINK_ADR_KEEP;
	uint8_t nb_trans = 0;
	size_t count = 0;
	size_t pos = 0;

	while (pos + MAC_CMD_LINK_ADR_REQ_LEN <= len && buf[pos] == MAC_CMD_LINK_ADR) {
		pos += MAC_CMD_LINK_ADR_REQ_LEN;
		count++;
	}

	if (count == 0) {
		/* The first request is cut short, so the rest cannot be read
		 * and returning zero here would spin the caller's loop.
		 */
		LOG_WRN("Truncated DL MAC command 0x%02X", MAC_CMD_LINK_ADR);
		return len;
	}

	if (skip) {
		LOG_DBG("LinkADRReq: second block in one frame, dropped");
		return pos;
	}

	if (ctx->region->apply_adr_channel_mask == NULL) {
		LOG_WRN("LinkADRReq: region takes no channel mask");
		ctx->mac.link_adr_ans_status = 0;
		ctx->mac.link_adr_ans_pending = (uint8_t)count;
		return pos;
	}

	mac_cmd_save_channels(ctx, saved);

	for (size_t i = 0; i < count; i++) {
		const uint8_t *req = &buf[i * MAC_CMD_LINK_ADR_REQ_LEN];

		dr = MAC_CMD_LINK_ADR_DR(req[1]);
		tx_power = MAC_CMD_LINK_ADR_TX_POWER(req[1]);
		nb_trans = MAC_CMD_LINK_ADR_NB_TRANS(req[4]);

		if (ctx->region->apply_adr_channel_mask(ctx->channels, ctx->channel_count,
							MAC_CMD_LINK_ADR_CH_MASK_CNTL(req[4]),
							sys_get_le16(&req[2])) != 0) {
			status &= ~MAC_CMD_LINK_ADR_ANS_CH_MASK;
			break;
		}
	}

	/*
	 * With ADR off the device still takes the channel mask the network
	 * hands it, but keeps the datarate, power and repetition count the
	 * application chose.
	 */
	if (!ctx->mac.adr_enabled) {
		dr = MAC_CMD_LINK_ADR_KEEP;
		tx_power = MAC_CMD_LINK_ADR_KEEP;
		nb_trans = ctx->mac.nb_trans;
	}

	if ((status & MAC_CMD_LINK_ADR_ANS_CH_MASK) != 0U) {
		if (dr != MAC_CMD_LINK_ADR_KEEP && !mac_cmd_link_adr_dr_ok(ctx, dr)) {
			status &= ~MAC_CMD_LINK_ADR_ANS_DR;
		}

		if (tx_power != MAC_CMD_LINK_ADR_KEEP &&
		    lwan_region_validate_tx_power(ctx->region, tx_power) != 0) {
			status &= ~MAC_CMD_LINK_ADR_ANS_POWER;
		}
	}

	if (status != MAC_CMD_LINK_ADR_ANS_OK) {
		mac_cmd_restore_channels(ctx, saved);
		LOG_WRN("LinkADRReq rejected: status 0x%02x", status);
	} else {
		bool dr_changed = false;

		if (dr != MAC_CMD_LINK_ADR_KEEP &&
		    (enum lorawan_datarate)dr != ctx->current_dr) {
			ctx->current_dr = (enum lorawan_datarate)dr;
			dr_changed = true;
		}

		if (tx_power != MAC_CMD_LINK_ADR_KEEP) {
			ctx->mac.tx_power_idx = tx_power;
		}

		/* Redundancy of zero asks for the default of one */
		ctx->mac.nb_trans = (nb_trans == 0U) ? 1U : nb_trans;

		LOG_INF("LinkADRReq: DR%u power_idx=%u nb_trans=%u",
			(uint8_t)ctx->current_dr, ctx->mac.tx_power_idx, ctx->mac.nb_trans);

		if (dr_changed) {
			lwan_notify_dr_changed(ctx->current_dr);
		}
	}

	ctx->mac.link_adr_ans_status = status;
	ctx->mac.link_adr_ans_pending = (uint8_t)count;

	return pos;
}

static const struct mac_dl_cmd_info *mac_cmd_dl_info(uint8_t cid)
{
	for (size_t i = 0; i < ARRAY_SIZE(dl_cmd_table); i++) {
		if (dl_cmd_table[i].cid == cid) {
			return &dl_cmd_table[i];
		}
	}

	return NULL;
}

/*
 * EIRP a TxParamSetupReq's MaxEIRP index stands for, in dBm
 * (LoRaWAN TS001 MaxEIRP table).
 */
static const int8_t mac_cmd_max_eirp_dbm[] = {
	8, 10, 12, 13, 14, 16, 18, 20, 21, 24, 26, 27, 29, 30, 33, 36,
};

#define MAC_CMD_TX_PARAM_DL_DWELL	BIT(5)
#define MAC_CMD_TX_PARAM_UL_DWELL	BIT(4)
#define MAC_CMD_TX_PARAM_EIRP_MASK	0x0fU

static void mac_cmd_handle_tx_param_setup(struct lwan_ctx *ctx, uint8_t param)
{
	uint8_t min_dr;

	if (ctx->region->get_dwell_tx_params == NULL) {
		/* The region caps nothing, so it does not take this command
		 * and does not answer it either.
		 */
		LOG_DBG("TxParamSetupReq ignored, region has no dwell time");
		return;
	}

	ctx->mac.dl_dwell_time = (param & MAC_CMD_TX_PARAM_DL_DWELL) != 0U;
	ctx->mac.ul_dwell_time = (param & MAC_CMD_TX_PARAM_UL_DWELL) != 0U;
	ctx->mac.max_eirp_dbm = mac_cmd_max_eirp_dbm[param & MAC_CMD_TX_PARAM_EIRP_MASK];
	ctx->mac.tx_param_setup_ans_pending = true;

	/*
	 * Taking the cap on leaves the slowest datarates without a payload,
	 * so a session sitting on one of them has to move up before the next
	 * uplink. Taking the cap off only widens the choice.
	 */
	min_dr = lwan_region_min_dr(ctx);
	if ((uint8_t)ctx->current_dr < min_dr) {
		LOG_INF("Datarate raised to DR%u by the dwell time limit", min_dr);
		ctx->current_dr = (enum lorawan_datarate)min_dr;
	}

	LOG_INF("TxParamSetup: ul_dwell=%u dl_dwell=%u max_eirp=%d dBm",
		ctx->mac.ul_dwell_time, ctx->mac.dl_dwell_time, ctx->mac.max_eirp_dbm);
}

/*
 * The answer reports the ratio of the frame that asked, so a later
 * downlink carrying no request must not move it.
 */
static void mac_cmd_handle_dev_status_req(struct lwan_ctx *ctx, int8_t snr)
{
	ctx->mac.dev_status_snr = CLAMP(snr, MAC_CMD_DEV_STATUS_SNR_MIN,
					MAC_CMD_DEV_STATUS_SNR_MAX);
	ctx->mac.dev_status_ans_pending = true;

	LOG_INF("DevStatusReq: snr=%d dB", ctx->mac.dev_status_snr);
}

uint8_t mac_cmd_process_dl_fopts(struct lwan_ctx *ctx, const uint8_t *fopts, size_t fopts_len,
				 int8_t snr)
{
	bool adr_block_seen = false;
	uint8_t dl_flags = 0;
	size_t pos = 0;

	while (pos < fopts_len) {
		uint8_t cid = fopts[pos];
		const struct mac_dl_cmd_info *info = mac_cmd_dl_info(cid);

		if (cid == MAC_CMD_LINK_ADR) {
			pos += mac_cmd_handle_link_adr_block(ctx, &fopts[pos], fopts_len - pos,
							     adr_block_seen);
			adr_block_seen = true;
			continue;
		}

		if (info == NULL) {
			/* Unknown CID: length unknown, cannot parse further */
			LOG_WRN("Unknown DL MAC command 0x%02X, dropping %zu byte(s)",
				cid, fopts_len - pos);
			return dl_flags;
		}

		if (pos + 1 + info->payload_len > fopts_len) {
			LOG_WRN("Truncated DL MAC command 0x%02X", cid);
			return dl_flags;
		}

		switch (cid) {
		case MAC_CMD_LINK_CHECK:
			mac_cmd_handle_link_check_ans(ctx, fopts[pos + 1],
						      fopts[pos + 2]);
			break;
		case MAC_CMD_TX_PARAM_SETUP:
			mac_cmd_handle_tx_param_setup(ctx, fopts[pos + 1]);
			break;
		case MAC_CMD_DEV_STATUS:
			mac_cmd_handle_dev_status_req(ctx, snr);
			break;
		case MAC_CMD_DEVICE_TIME:
			mac_cmd_handle_device_time_ans(ctx, &fopts[pos + 1]);
			dl_flags |= LORAWAN_TIME_UPDATED;
			break;
		default:
			LOG_DBG("Unhandled DL MAC command 0x%02X", cid);
			break;
		}

		pos += 1 + info->payload_len;
	}

	return dl_flags;
}

size_t mac_cmd_next_ul_fopts_len(const struct lwan_ctx *ctx)
{
	size_t pos = 0;

	for (uint8_t i = 0; i < ctx->mac.link_adr_ans_pending; i++) {
		if (pos + MAC_CMD_LINK_ADR_ANS_LEN > LWAN_MAX_FOPTS_LEN) {
			break;
		}
		pos += MAC_CMD_LINK_ADR_ANS_LEN;
	}

	if (ctx->mac.tx_param_setup_ans_pending &&
	    pos + MAC_CMD_TX_PARAM_SETUP_ANS_LEN <= LWAN_MAX_FOPTS_LEN) {
		pos += MAC_CMD_TX_PARAM_SETUP_ANS_LEN;
	}

	if (ctx->mac.dev_status_ans_pending &&
	    pos + MAC_CMD_DEV_STATUS_ANS_LEN <= LWAN_MAX_FOPTS_LEN) {
		pos += MAC_CMD_DEV_STATUS_ANS_LEN;
	}

	if (ctx->mac.link_check_pending &&
	    pos + MAC_CMD_LINK_CHECK_REQ_LEN <= LWAN_MAX_FOPTS_LEN) {
		pos += MAC_CMD_LINK_CHECK_REQ_LEN;
	}

	if (ctx->mac.device_time_pending &&
	    pos + MAC_CMD_DEVICE_TIME_REQ_LEN <= LWAN_MAX_FOPTS_LEN) {
		pos += MAC_CMD_DEVICE_TIME_REQ_LEN;
	}

	return pos;
}

uint8_t mac_cmd_next_payload_size(const struct lwan_ctx *ctx,
				  uint8_t max_payload)
{
	size_t fopts_len = mac_cmd_next_ul_fopts_len(ctx);

	if (fopts_len >= max_payload) {
		return 0;
	}

	return (uint8_t)(max_payload - fopts_len);
}

size_t mac_cmd_build_ul_fopts(struct lwan_ctx *ctx,
			      uint8_t *buf, size_t max_len)
{
	size_t pos = 0;

	/* Reset the snapshot: the previous frame's emit state is now stale. */
	ctx->mac.ul_built_link_check_req = false;
	ctx->mac.ul_built_device_time_req = false;
	ctx->mac.ul_built_link_adr_ans = 0;
	ctx->mac.ul_built_dev_status_ans = false;

	/* An answer the server is waiting for goes out ahead of a request. */
	for (uint8_t i = 0; i < ctx->mac.link_adr_ans_pending; i++) {
		if (pos + MAC_CMD_LINK_ADR_ANS_LEN > max_len) {
			break;
		}
		buf[pos++] = MAC_CMD_LINK_ADR;
		buf[pos++] = ctx->mac.link_adr_ans_status;
		ctx->mac.ul_built_link_adr_ans++;
	}

	if (ctx->mac.tx_param_setup_ans_pending &&
	    pos + MAC_CMD_TX_PARAM_SETUP_ANS_LEN <= max_len) {
		buf[pos++] = MAC_CMD_TX_PARAM_SETUP;
	}

	if (ctx->mac.dev_status_ans_pending && pos + MAC_CMD_DEV_STATUS_ANS_LEN <= max_len) {
		buf[pos++] = MAC_CMD_DEV_STATUS;
		buf[pos++] = battery_level_cb != NULL ? battery_level_cb()
						      : MAC_CMD_DEV_STATUS_NO_BATTERY;
		buf[pos++] = (uint8_t)ctx->mac.dev_status_snr & MAC_CMD_DEV_STATUS_SNR_MASK;
		ctx->mac.ul_built_dev_status_ans = true;
	}

	if (ctx->mac.link_check_pending &&
	    pos + MAC_CMD_LINK_CHECK_REQ_LEN <= max_len) {
		buf[pos++] = MAC_CMD_LINK_CHECK;
		ctx->mac.ul_built_link_check_req = true;
	}

	if (ctx->mac.device_time_pending && pos + MAC_CMD_DEVICE_TIME_REQ_LEN <= max_len) {
		buf[pos++] = MAC_CMD_DEVICE_TIME;
		ctx->mac.ul_built_device_time_req = true;
	}

	return pos;
}

void mac_cmd_commit_ul_fopts(struct lwan_ctx *ctx)
{
	if (ctx->mac.ul_built_link_adr_ans > 0) {
		ctx->mac.link_adr_ans_pending -= ctx->mac.ul_built_link_adr_ans;
		ctx->mac.ul_built_link_adr_ans = 0;
	}

	if (ctx->mac.ul_built_dev_status_ans) {
		ctx->mac.dev_status_ans_pending = false;
		ctx->mac.ul_built_dev_status_ans = false;
	}

	if (ctx->mac.ul_built_link_check_req) {
		ctx->mac.link_check_pending = false;
		ctx->mac.ul_built_link_check_req = false;
	}

	if (ctx->mac.ul_built_device_time_req) {
		ctx->mac.device_time_pending = false;
		ctx->mac.ul_built_device_time_req = false;
	}
}

void mac_cmd_dl_received(struct lwan_ctx *ctx)
{
	/*
	 * TS001 5.8: a TXParamSetupAns rides every uplink until a Class A
	 * downlink arrives, so that a lost uplink cannot leave the network
	 * guessing which parameters the device is on.
	 */
	ctx->mac.tx_param_setup_ans_pending = false;
}

/*
 * Copyright (c) 2026 Carlo Caione <ccaione@baylibre.com>
 * SPDX-License-Identifier: Apache-2.0
 *
 * LoRaWAN Class A TX/RX timing
 *
 * The device transmits an uplink and opens two short receive windows
 * at fixed delays from the end of TX.  If no downlink is received in
 * RX1 the device tries RX2 on a different frequency/datarate.
 *
 *            TX done
 *            |
 *            |<--- rx1_delay_ms --->|<-- RX2_DELAY_OFFSET_MS -->|
 *            |                      |                            |
 *            v                      v                            v
 *  +---------+                +-----+-----+                +-----+-----+
 *  |   TX    |                |    RX1    |                |    RX2    |
 *  +---------+                +-----+-----+                +-----+-----+
 *                             ^                            ^
 *                             |                            |
 *                       wake up early by             wake up early by
 *                       RX_WINDOW_MARGIN_MS          RX_WINDOW_MARGIN_MS
 *
 * rx1_delay_ms is set per transaction:
 *   - Join accept:  5000 ms  (JOIN_ACCEPT_DELAY1_MS in join.c)
 *   - Data frames:  rx_delay from join accept (default 1000 ms)
 *
 * Each RX window reserves the airtime of a maximum-size frame at its
 * datarate, with a margin on either side for timing error and radio setup.
 */

#include <zephyr/kernel.h>
#include <zephyr/lorawan/packets.h>

#include "mac_internal.h"
#include <radio.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(lorawan_native_mac, CONFIG_LORAWAN_LOG_LEVEL);

/* Allow for radio setup and scheduling latency independently of clock error. */
#define RX_RADIO_MARGIN_MS	30U
#define RX_WINDOW_MARGIN_MS	(RX_RADIO_MARGIN_MS + (uint32_t)CONFIG_LORAWAN_SYSTEM_MAX_RX_ERROR)

/* PHY frame overhead: MHDR(1) + FHDR(7) + FPort(1) + MIC(4) */
#define PHY_OVERHEAD		13

static int mac_try_rx_window(struct lwan_ctx *ctx,
			     const struct mac_tx_params *params,
			     uint32_t delay_ms, uint32_t rx_freq,
			     const struct lwan_dr_params *rx_dr,
			     int64_t tx_done, const char *win_name)
{
	uint8_t rx_buf[MAX_RX_BUF_SIZE];
	int64_t wake_at = tx_done + delay_ms - RX_WINDOW_MARGIN_MS;
	uint32_t timeout;
	int64_t elapsed;
	int16_t rssi;
	int8_t snr;
	int rx_ret;

	k_sleep(K_TIMEOUT_ABS_MS(wake_at));

	elapsed = k_uptime_get() - tx_done;
	LOG_INF("%s at TX+%lld ms: freq=%u sf=%u bw=%u",
		win_name, elapsed, rx_freq, rx_dr->sf, rx_dr->bw);

	timeout = radio_airtime_params(rx_dr->sf, rx_dr->bw,
				       rx_dr->max_payload + PHY_OVERHEAD);
	timeout += 2U * RX_WINDOW_MARGIN_MS;

	rx_ret = radio_rx(rx_freq, rx_dr, timeout,
			  rx_buf, sizeof(rx_buf), &rssi, &snr);

	if (rx_ret < 0) {
		return rx_ret;
	}

	if (rx_ret > 0 &&
	    params->rx_handler(ctx, rx_buf, rx_ret, rssi, snr,
			       params->user_data) == MAC_RX_DONE) {
		LOG_INF("Response received in %s", win_name);
		return 0;
	}

	return -EAGAIN;
}

int mac_lbt_check(struct lwan_ctx *ctx, uint32_t freq, uint8_t dr_idx)
{
	const struct lwan_region_ops *region = ctx->region;
	uint32_t bandwidth_hz;
	uint32_t scan_time_ms;
	int16_t threshold_dbm;
	int ret;

	ARG_UNUSED(dr_idx);

	if (region->get_lbt_params == NULL) {
		return 0;
	}

	ret = region->get_lbt_params(freq, &bandwidth_hz, &threshold_dbm, &scan_time_ms);
	if (ret == -ENOTSUP) {
		return 0;
	}
	if (ret != 0) {
		return ret;
	}

	return radio_lbt(freq, bandwidth_hz, threshold_dbm, scan_time_ms);
}

int mac_do_tx_rx(struct lwan_ctx *ctx, const struct mac_tx_params *params)
{
	const struct lwan_region_ops *region = ctx->region;
	struct lwan_dr_params tx_dr;
	struct lwan_dr_params rx_dr;
	uint32_t rx_freq;
	int8_t tx_power;
	int64_t tx_done_time;
	int ret;

	ret = lwan_region_tx_params(ctx, params->tx_dr_idx, ctx->mac.tx_power_idx,
				    &tx_dr, &tx_power);
	if (ret != 0) {
		return ret;
	}

	if (region->clamp_tx_power != NULL) {
		region->clamp_tx_power(params->tx_freq, &tx_power);
	}

	LOG_INF("TX: freq=%u dr=%u power=%d", params->tx_freq, params->tx_dr_idx,
		tx_power);

	ret = radio_tx(params->frame, params->frame_len, params->tx_freq, &tx_dr, tx_power);
	if (ret != 0) {
		LOG_ERR("TX failed: %d", ret);
		return ret;
	}

	tx_done_time = k_uptime_get();
	ctx->mac.ul_tx_done_ms = tx_done_time;

	if (IS_ENABLED(CONFIG_LORAWAN_NATIVE_DUTY_CYCLE)) {
		uint32_t airtime = radio_airtime(params->frame_len);

		region->record_tx(params->tx_freq, airtime);
	}

	if (params->post_tx != NULL) {
		params->post_tx(ctx, params->user_data);
	}

	/* --- RX1 window --- */
	ret = lwan_region_rx1_params(ctx, params->tx_freq, params->tx_dr_idx,
				     ctx->session.rx1_dr_offset,
				     &rx_freq, &rx_dr);
	if (ret != 0) {
		return ret;
	}

	ret = mac_try_rx_window(ctx, params, params->rx1_delay_ms, rx_freq,
				&rx_dr, tx_done_time, "RX1");
	if (ret == 0) {
		return 0;
	}
	if (ret != -EAGAIN) {
		return ret;
	}

	/* --- RX2 window --- */
	ret = lwan_region_rx2_params(region, ctx->session.rx2_datarate, &rx_freq, &rx_dr);
	if (ret != 0) {
		return ret;
	}

	ret = mac_try_rx_window(ctx, params,
				params->rx1_delay_ms + RX2_DELAY_OFFSET_MS,
				rx_freq, &rx_dr, tx_done_time, "RX2");
	if (ret == 0) {
		return 0;
	}
	if (ret != -EAGAIN) {
		return ret;
	}

	return -ETIMEDOUT;
}

static void mac_do_set_datarate(struct lwan_ctx *ctx,
				const struct lwan_req *req)
{
	const struct lwan_set_datarate_req *dr_req = req->data;
	struct lwan_dr_params p;
	int8_t power;
	int ret;

	if (ctx->mac.adr_enabled) {
		engine_signal_result(req, -EINVAL);
		return;
	}

	if (ctx->region == NULL ||
	    lwan_region_tx_params(ctx, (uint8_t)dr_req->dr,
				  ctx->mac.tx_power_idx, &p, &power) != 0) {
		ret = -EINVAL;
	} else {
		ctx->current_dr = dr_req->dr;
		ret = 0;
	}

	engine_signal_result(req, ret);
}

static void mac_do_enable_adr(struct lwan_ctx *ctx,
			      const struct lwan_req *req)
{
	const struct lwan_enable_adr_req *adr_req = req->data;

	ctx->mac.adr_enabled = adr_req->enable;
	engine_signal_result(req, 0);
}

static void mac_do_set_conf_msg_tries(struct lwan_ctx *ctx,
				      const struct lwan_req *req)
{
	const struct lwan_set_conf_msg_tries_req *tries_req = req->data;

	ctx->conf_tries = tries_req->tries;
	engine_signal_result(req, 0);
}

static void mac_do_set_channels_mask(struct lwan_ctx *ctx,
				     const struct lwan_req *req)
{
	const struct lwan_set_channels_mask_req *mask_req = req->data;
	size_t min_words = DIV_ROUND_UP(ctx->channel_count, 16);
	int ret = 0;

	if (mask_req->channels_mask_size < min_words) {
		ret = -EINVAL;
		goto signal_result;
	}

	for (size_t i = 0; i < ctx->channel_count; i++) {
		uint16_t word = mask_req->channels_mask[i / 16];
		bool enabled = ctx->channels[i].frequency != 0 &&
			       (word & BIT(i % 16)) != 0;

		ctx->channels[i].enabled = enabled;
	}

signal_result:
	engine_signal_result(req, ret);
}

/* Trigger an empty unconfirmed uplink so a queued MAC command goes out now
 * rather than waiting for the next application send.  mac_do_send() signals
 * @p req itself.
 */
static void mac_force_empty_uplink(struct lwan_ctx *ctx, const struct lwan_req *req)
{
	struct lwan_send_req send_req = {
		.data = NULL,
		.len = 0,
		.port = 0,
		.type = LORAWAN_MSG_UNCONFIRMED,
	};
	struct lwan_req send_msg = {
		.type = LWAN_REQ_SEND,
		.data = &send_req,
		.done = req->done,
		.result = req->result,
	};

	mac_do_send(ctx, &send_msg);
}

static void mac_do_link_check(struct lwan_ctx *ctx,
			      const struct lwan_req *req)
{
	const struct lwan_link_check_req *lc_req = req->data;

	/* LinkCheckReq rides in the FOpts of the next uplink */
	ctx->mac.link_check_pending = true;

	if (!lc_req->force_request) {
		engine_signal_result(req, 0);
		return;
	}

	mac_force_empty_uplink(ctx, req);
}

static void mac_do_device_time(struct lwan_ctx *ctx, const struct lwan_req *req)
{
	const struct lwan_device_time_req *dt_req = req->data;

	/* DeviceTimeReq rides in the FOpts of the next uplink */
	ctx->mac.device_time_pending = true;

	if (!dt_req->force_request) {
		engine_signal_result(req, 0);
		return;
	}

	mac_force_empty_uplink(ctx, req);
}

static void mac_do_join_airtime(struct lwan_ctx *ctx,
				const struct lwan_req *req)
{
	struct lwan_dr_params tx_dr;
	uint32_t tx_freq;
	int32_t delay_ms;
	uint8_t tx_dr_idx;
	int8_t tx_power;
	int ret;

	/* Determine the datarate of the join request. The datarate is still reported when
	 * every join channel is currently duty-cycle blocked.
	 */
	ret = ctx->region->select_join_channel(ctx->channels, ctx->channel_count, &tx_freq,
					       &tx_dr_idx, &delay_ms);
	if ((ret != 0) && (ret != -ENOBUFS)) {
		engine_signal_result(req, ret);
		return;
	}

	/* Get the transmit parameters */
	ret = ctx->region->get_tx_params(tx_dr_idx, ctx->mac.tx_power_idx, &tx_dr, &tx_power);
	if (ret == 0) {
		/* Get the airtime for the join request packet */
		ret = radio_airtime_params(tx_dr.sf, tx_dr.bw,
					   sizeof(struct lorawan_pkt_join_request));
	}

	engine_signal_result(req, ret);
}

void mac_process_req(struct lwan_ctx *ctx, const struct lwan_req *req)
{
	switch (req->type) {
	case LWAN_REQ_JOIN:
		mac_do_join(ctx, req);
		break;
	case LWAN_REQ_SEND:
		mac_do_send(ctx, req);
		break;
	case LWAN_REQ_SET_DATARATE:
		mac_do_set_datarate(ctx, req);
		break;
	case LWAN_REQ_ENABLE_ADR:
		mac_do_enable_adr(ctx, req);
		break;
	case LWAN_REQ_SET_CONF_MSG_TRIES:
		mac_do_set_conf_msg_tries(ctx, req);
		break;
	case LWAN_REQ_SET_CHANNELS_MASK:
		mac_do_set_channels_mask(ctx, req);
		break;
	case LWAN_REQ_LINK_CHECK:
		mac_do_link_check(ctx, req);
		break;
	case LWAN_REQ_DEVICE_TIME:
		mac_do_device_time(ctx, req);
		break;
	case LWAN_REQ_JOIN_AIRTIME:
		mac_do_join_airtime(ctx, req);
		break;
	default:
		LOG_WRN("Unknown request type: %d", req->type);
		engine_signal_result(req, -ENOTSUP);
		break;
	}
}

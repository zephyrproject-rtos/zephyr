/*
 * Copyright (c) 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Pairing of the local HCI step data with the peer steps of a RAS Ranging Data Body.
 *
 * A RAS step has no channel and no length (RAS Table 3.8). The peer step length follows from the
 * step mode, the CS role of the peer, the RTT type and the number of antenna paths. Both sides run
 * the same steps in the same order, so the n-th peer step gets the channel of the n-th local step.
 */

#include <errno.h>

#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/cs.h>
#include <zephyr/bluetooth/services/ras.h>
#include <zephyr/net_buf.h>

#include "ras_internal.h"

/* HCI step header: mode, channel, data length */
#define HCI_STEP_HDR_LEN 3

struct pair_ctx {
	struct net_buf_simple *local;
	bt_ras_step_pair_cb cb;
	void *user_data;
};

static int pair_step(void *user_data, unsigned int subevent_idx,
		     const struct ras_subevent_header *sh, uint8_t mode, bool aborted,
		     const uint8_t *data, size_t len)
{
	struct pair_ctx *ctx = user_data;
	struct bt_le_cs_subevent_step local;
	struct bt_le_cs_subevent_step peer;

	ARG_UNUSED(subevent_idx);
	ARG_UNUSED(sh);

	if (ctx->local->len < HCI_STEP_HDR_LEN) {
		/* More peer steps than local steps */
		return -EBADMSG;
	}

	local.mode = net_buf_simple_pull_u8(ctx->local);
	local.channel = net_buf_simple_pull_u8(ctx->local);
	local.data_len = net_buf_simple_pull_u8(ctx->local);

	if (local.data_len > ctx->local->len) {
		return -EINVAL;
	}

	local.data = net_buf_simple_pull_mem(ctx->local, local.data_len);

	/* The local step is consumed above, so the next pair stays aligned */
	if (aborted) {
		return 0;
	}

	if ((local.mode & RAS_STEP_MODE_MASK) != mode) {
		return -EBADMSG;
	}

	if (local.data_len == 0U) {
		return -EBADMSG;
	}

	peer.mode = mode;
	peer.channel = local.channel;
	peer.data_len = (uint8_t)len;
	peer.data = data;

	return ctx->cb(&local, &peer, ctx->user_data) ? 0 : -ECANCELED;
}

int bt_rreq_step_pair(struct net_buf_simple *local_hci_steps, const uint8_t *peer_body,
		      size_t peer_len, const struct bt_ras_step_ctx *ctx, bt_ras_step_pair_cb cb,
		      void *user_data)
{
	struct ras_step_layout layout;
	struct pair_ctx pc;
	bool aborted;
	int err;

	if (local_hci_steps == NULL || peer_body == NULL || ctx == NULL || cb == NULL ||
	    ctx->n_ap < 1U || ctx->n_ap > RAS_MAX_ANTENNA_PATHS) {
		return -EINVAL;
	}

	layout.producer_is_initiator = ctx->peer_role == BT_CONN_LE_CS_ROLE_INITIATOR;
	/* Packet_PCT1/PCT2 need a sounding RTT type and the peer subfeature */
	layout.rtt_sounding = ctx->peer_pbr_sounding &&
			      (ctx->rtt_type == BT_CONN_LE_CS_RTT_TYPE_32_BIT_SOUNDING ||
			       ctx->rtt_type == BT_CONN_LE_CS_RTT_TYPE_96_BIT_SOUNDING);
	layout.n_ap = ctx->n_ap;

	/* Reject a malformed body before any step is reported or local data consumed */
	err = ras_body_check(peer_body, peer_len, &layout, &aborted);
	if (err != 0) {
		return -EINVAL;
	}

	if (aborted) {
		return -ENODATA;
	}

	pc.local = local_hci_steps;
	pc.cb = cb;
	pc.user_data = user_data;

	err = ras_body_walk(peer_body, peer_len, &layout, NULL, pair_step, &pc);
	if (err != 0) {
		return err;
	}

	/* More local steps than peer steps */
	if (local_hci_steps->len >= HCI_STEP_HDR_LEN) {
		return -EBADMSG;
	}

	return 0;
}

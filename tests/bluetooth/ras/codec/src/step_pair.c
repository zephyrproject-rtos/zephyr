/*
 * Copyright (c) 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Unit tests of bt_rreq_step_pair() (subsys/bluetooth/services/ras/ras_step_pair.c).
 *
 * The local steps are built in HCI format (mode, channel, length, data) and the peer steps as a
 * RAS Ranging Data Body, with the step lengths of Core v6.0 Vol 4 Part E 7.7.65.44.
 */

#include <errno.h>
#include <string.h>

#include <zephyr/bluetooth/services/ras.h>
#include <zephyr/net_buf.h>
#include <zephyr/ztest.h>

#include "ras_internal.h"

#define MAX_PAIRS 16

struct pair_rec {
	unsigned int n;
	unsigned int stop_after;
	uint8_t local_mode[MAX_PAIRS];
	uint8_t peer_mode[MAX_PAIRS];
	uint8_t local_ch[MAX_PAIRS];
	uint8_t peer_ch[MAX_PAIRS];
	uint8_t local_len[MAX_PAIRS];
	uint8_t peer_len[MAX_PAIRS];
	uint8_t peer_first[MAX_PAIRS];
};

static bool rec_cb(const struct bt_le_cs_subevent_step *local,
		   const struct bt_le_cs_subevent_step *peer, void *user_data)
{
	struct pair_rec *r = user_data;

	if (r->n < MAX_PAIRS) {
		r->local_mode[r->n] = local->mode;
		r->peer_mode[r->n] = peer->mode;
		r->local_ch[r->n] = local->channel;
		r->peer_ch[r->n] = peer->channel;
		r->local_len[r->n] = local->data_len;
		r->peer_len[r->n] = peer->data_len;
		r->peer_first[r->n] = peer->data[0];
	}

	r->n++;

	return r->stop_after == 0U || r->n < r->stop_after;
}

/* Local step data in HCI format */
static uint8_t local_raw[512];
static size_t local_raw_len;

static void local_add(uint8_t mode, uint8_t channel, uint8_t len)
{
	local_raw[local_raw_len++] = mode;
	local_raw[local_raw_len++] = channel;
	local_raw[local_raw_len++] = len;
	memset(&local_raw[local_raw_len], 0x11 * (mode + 1), len);
	local_raw_len += len;
}

/* Peer Ranging Data Body */
static uint8_t peer_body[512];
static struct ras_body_writer peer_w;

static void peer_begin(uint8_t num_steps)
{
	struct ras_ranging_header rh = {.ranging_counter = 7};
	struct ras_subevent_header sh = {.num_steps_reported = num_steps};

	ras_bw_init(&peer_w, peer_body, sizeof(peer_body));
	zassert_ok(ras_bw_ranging_header(&peer_w, &rh));
	zassert_ok(ras_bw_subevent_header(&peer_w, &sh));
}

static void peer_add(uint8_t mode_byte, uint8_t len, uint8_t fill)
{
	uint8_t data[64];

	memset(data, fill, sizeof(data));
	zassert_ok(ras_bw_step(&peer_w, mode_byte, data, len));
}

static void local_buf(struct net_buf_simple *buf)
{
	net_buf_simple_init_with_data(buf, local_raw, local_raw_len);
}

/*
 * Local initiator and peer reflector, n_ap = 1, RTT AA only:
 *   mode 0: initiator 5 bytes, reflector 3 bytes
 *   mode 2: 1 + 4 * (n_ap + 1) = 9 bytes on both sides
 */
static void build_init_refl(void)
{
	local_raw_len = 0;
	local_add(0, 10, 5);
	local_add(2, 20, 9);
	local_add(2, 30, 9);

	peer_begin(3);
	peer_add(0, 3, 0xA0);
	peer_add(2, 9, 0xA1);
	peer_add(2, 9, 0xA2);
}

static const struct bt_ras_step_ctx refl_ctx = {
	.peer_role = BT_CONN_LE_CS_ROLE_REFLECTOR,
	.rtt_type = BT_CONN_LE_CS_RTT_TYPE_AA_ONLY,
	.n_ap = 1,
};

ZTEST(ras_step_pair, test_pairs)
{
	struct net_buf_simple buf;
	struct pair_rec r = {0};

	build_init_refl();
	local_buf(&buf);

	zassert_ok(bt_rreq_step_pair(&buf, peer_body, peer_w.len, &refl_ctx, rec_cb, &r));
	zassert_equal(r.n, 3);
	/* The peer step gets the local channel and the length derived from the peer role */
	zassert_true(r.local_ch[0] == 10 && r.peer_ch[0] == 10);
	zassert_true(r.local_ch[2] == 30 && r.peer_ch[2] == 30);
	zassert_true(r.local_len[0] == 5 && r.peer_len[0] == 3);
	zassert_true(r.local_len[1] == 9 && r.peer_len[1] == 9);
	zassert_true(r.peer_mode[1] == 2 && r.local_mode[1] == 2);
	zassert_true(r.peer_first[0] == 0xA0 && r.peer_first[2] == 0xA2);
	/* The local buffer is consumed */
	zassert_equal(buf.len, 0);
}

ZTEST(ras_step_pair, test_peer_initiator_sounding)
{
	struct net_buf_simple buf;
	struct pair_rec r = {0};
	const struct bt_ras_step_ctx ctx = {
		.peer_role = BT_CONN_LE_CS_ROLE_INITIATOR,
		.rtt_type = BT_CONN_LE_CS_RTT_TYPE_32_BIT_SOUNDING,
		.peer_pbr_sounding = true,
		.n_ap = 2,
	};

	/* Local reflector: mode 0 3 bytes, mode 1 14 bytes, mode 3 14 + 1 + 4 * 3 = 27 bytes */
	local_raw_len = 0;
	local_add(0, 2, 3);
	local_add(1, 4, 14);
	local_add(3, 6, 27);

	/* Peer initiator: mode 0 5 bytes, same mode 1 and 3 lengths */
	peer_begin(3);
	peer_add(0, 5, 0xB0);
	peer_add(1, 14, 0xB1);
	peer_add(3, 27, 0xB3);
	local_buf(&buf);

	zassert_ok(bt_rreq_step_pair(&buf, peer_body, peer_w.len, &ctx, rec_cb, &r));
	zassert_equal(r.n, 3);
	zassert_true(r.peer_len[0] == 5 && r.peer_len[1] == 14 && r.peer_len[2] == 27);
	zassert_true(r.peer_ch[1] == 4 && r.peer_ch[2] == 6);
}

/* Sounding RTT type, but the peer cannot do PBR from it: no Packet_PCT1/PCT2 */
ZTEST(ras_step_pair, test_peer_sounding_without_pbr)
{
	struct net_buf_simple buf;
	struct pair_rec r = {0};
	const struct bt_ras_step_ctx ctx = {
		.peer_role = BT_CONN_LE_CS_ROLE_INITIATOR,
		.rtt_type = BT_CONN_LE_CS_RTT_TYPE_96_BIT_SOUNDING,
		.n_ap = 1,
	};

	/* Mode 1 6 bytes, mode 3 6 + 1 + 4 * 2 = 15 bytes */
	local_raw_len = 0;
	local_add(1, 4, 6);
	local_add(3, 6, 15);

	peer_begin(2);
	peer_add(1, 6, 0xC1);
	peer_add(3, 15, 0xC3);
	local_buf(&buf);

	zassert_ok(bt_rreq_step_pair(&buf, peer_body, peer_w.len, &ctx, rec_cb, &r));
	zassert_equal(r.n, 2);
	zassert_true(r.peer_len[0] == 6 && r.peer_len[1] == 15);
	zassert_true(r.peer_first[0] == 0xC1 && r.peer_first[1] == 0xC3);
}

ZTEST(ras_step_pair, test_mode_mismatch)
{
	struct net_buf_simple buf;
	struct pair_rec r = {0};

	local_raw_len = 0;
	local_add(0, 10, 5);
	local_add(1, 20, 6);

	peer_begin(2);
	peer_add(0, 3, 0);
	peer_add(2, 9, 0);
	local_buf(&buf);

	zassert_equal(bt_rreq_step_pair(&buf, peer_body, peer_w.len, &refl_ctx, rec_cb, &r),
		      -EBADMSG);
	zassert_equal(r.n, 1);
}

ZTEST(ras_step_pair, test_count_mismatch)
{
	struct net_buf_simple buf;
	struct pair_rec r = {0};

	/* More peer steps than local steps */
	build_init_refl();
	local_raw_len = 3 + 5 + 3 + 9;
	local_buf(&buf);
	zassert_equal(bt_rreq_step_pair(&buf, peer_body, peer_w.len, &refl_ctx, rec_cb, &r),
		      -EBADMSG);

	/* More local steps than peer steps */
	build_init_refl();
	local_add(2, 40, 9);
	local_buf(&buf);
	r.n = 0;
	zassert_equal(bt_rreq_step_pair(&buf, peer_body, peer_w.len, &refl_ctx, rec_cb, &r),
		      -EBADMSG);
	zassert_equal(r.n, 3);
}

ZTEST(ras_step_pair, test_aborted_step)
{
	struct net_buf_simple buf;
	struct pair_rec r = {0};

	local_raw_len = 0;
	local_add(0, 10, 5);
	local_add(2, 20, 9);

	peer_begin(2);
	peer_add(0, 3, 0);
	peer_add(2 | RAS_STEP_ABORTED_BIT, 9, 0);
	local_buf(&buf);

	/* The aborted step is skipped and its local step is consumed */
	zassert_ok(bt_rreq_step_pair(&buf, peer_body, peer_w.len, &refl_ctx, rec_cb, &r));
	zassert_equal(r.n, 1);
	zassert_equal(buf.len, 0);
}

ZTEST(ras_step_pair, test_aborted_step_keeps_alignment)
{
	struct net_buf_simple buf;
	struct pair_rec r = {0};

	local_raw_len = 0;
	local_add(0, 10, 5);
	local_add(2, 20, 9);
	local_add(2, 30, 9);

	peer_begin(3);
	peer_add(0, 3, 0xA0);
	peer_add(2 | RAS_STEP_ABORTED_BIT, 9, 0);
	peer_add(2, 9, 0xC2);
	local_buf(&buf);

	/* The step after the aborted one is paired with its own local step */
	zassert_ok(bt_rreq_step_pair(&buf, peer_body, peer_w.len, &refl_ctx, rec_cb, &r));
	zassert_equal(r.n, 2);
	zassert_equal(r.local_ch[0], 10);
	zassert_equal(r.local_ch[1], 30);
	zassert_equal(r.peer_ch[1], 30);
	zassert_equal(r.peer_first[1], 0xC2);
	zassert_equal(buf.len, 0);
}

ZTEST(ras_step_pair, test_aborted_step_mode_mismatch)
{
	struct net_buf_simple buf;
	struct pair_rec r = {0};

	local_raw_len = 0;
	local_add(0, 10, 5);
	local_add(1, 20, 6);

	peer_begin(2);
	peer_add(0, 3, 0);
	peer_add(RAS_STEP_ABORTED_BIT, 9, 0);
	local_buf(&buf);

	/* Bits 0-6 of an aborted step are not valid, so the mode is not compared */
	zassert_ok(bt_rreq_step_pair(&buf, peer_body, peer_w.len, &refl_ctx, rec_cb, &r));
	zassert_equal(r.n, 1);
	zassert_equal(buf.len, 0);
}

ZTEST(ras_step_pair, test_aborted_procedure)
{
	struct net_buf_simple buf;
	struct pair_rec r = {0};
	struct ras_ranging_header rh = {.ranging_counter = 7};
	struct ras_subevent_header sh = {.ranging_done_status = RAS_RANGING_DONE_ABORTED,
					 .subevent_done_status = RAS_SUBEVENT_DONE_ABORTED};

	local_raw_len = 0;
	local_add(0, 10, 5);
	local_buf(&buf);

	ras_bw_init(&peer_w, peer_body, sizeof(peer_body));
	zassert_ok(ras_bw_ranging_header(&peer_w, &rh));
	zassert_ok(ras_bw_subevent_header(&peer_w, &sh));

	/* An aborted procedure is reported before any step is paired or local data consumed */
	zassert_equal(bt_rreq_step_pair(&buf, peer_body, peer_w.len, &refl_ctx, rec_cb, &r),
		      -ENODATA);
	zassert_equal(r.n, 0);
	zassert_equal(buf.len, local_raw_len);
}

ZTEST(ras_step_pair, test_malformed)
{
	struct net_buf_simple buf;
	struct pair_rec r = {0};
	struct bt_ras_step_ctx bad = refl_ctx;

	build_init_refl();
	local_buf(&buf);

	/* A truncated body is rejected before any step is reported or local data consumed */
	zassert_equal(bt_rreq_step_pair(&buf, peer_body, peer_w.len - 1, &refl_ctx, rec_cb, &r),
		      -EINVAL);
	zassert_equal(r.n, 0);
	zassert_equal(buf.len, local_raw_len);

	/* The wrong peer role gives the wrong mode 0 length */
	bad.peer_role = BT_CONN_LE_CS_ROLE_INITIATOR;
	zassert_equal(bt_rreq_step_pair(&buf, peer_body, peer_w.len, &bad, rec_cb, &r), -EINVAL);

	bad = refl_ctx;
	bad.n_ap = 0;
	zassert_equal(bt_rreq_step_pair(&buf, peer_body, peer_w.len, &bad, rec_cb, &r), -EINVAL);
	zassert_equal(bt_rreq_step_pair(NULL, peer_body, peer_w.len, &refl_ctx, rec_cb, &r),
		      -EINVAL);
	zassert_equal(bt_rreq_step_pair(&buf, peer_body, peer_w.len, &refl_ctx, NULL, &r), -EINVAL);
}

ZTEST(ras_step_pair, test_cancel)
{
	struct net_buf_simple buf;
	struct pair_rec r = {.stop_after = 2};

	build_init_refl();
	local_buf(&buf);

	zassert_equal(bt_rreq_step_pair(&buf, peer_body, peer_w.len, &refl_ctx, rec_cb, &r),
		      -ECANCELED);
	zassert_equal(r.n, 2);
}

ZTEST_SUITE(ras_step_pair, NULL, NULL, NULL, NULL, NULL);

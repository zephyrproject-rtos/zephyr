/*
 * Copyright (c) 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Unit tests of the RAS codec (subsys/bluetooth/services/ras/ras_codec.c).
 */

#include <errno.h>
#include <string.h>

#include <zephyr/bluetooth/services/ras.h>
#include <zephyr/ztest.h>

#include "ras_internal.h"

struct walk_acc {
	unsigned int n;
	unsigned int aborted;
	unsigned int mode_count[4];
};

static int walk_cb(void *user_data, unsigned int sub, const struct ras_subevent_header *sh,
		   uint8_t mode, bool aborted, const uint8_t *data, size_t len)
{
	struct walk_acc *a = user_data;

	ARG_UNUSED(sub);
	ARG_UNUSED(sh);
	ARG_UNUSED(data);
	ARG_UNUSED(len);

	a->n++;
	if (aborted) {
		a->aborted++;
	}

	a->mode_count[mode]++;

	return 0;
}

ZTEST(ras_codec, test_headers)
{
	uint8_t b[64];
	struct ras_body_writer w;
	struct ras_ranging_header rh = {
		.ranging_counter = 0xABC,
		.config_id = 2,
		.selected_tx_power = -12,
		.previously_used = 0x03,
	};
	struct ras_ranging_header rp;
	struct ras_subevent_header sh = {
		.start_acl_conn_event = 0x1234,
		.freq_compensation = 0x8001,
		.ranging_done_status = 1,
		.subevent_done_status = 0xF,
		.ranging_abort_reason = 0,
		.subevent_abort_reason = 2,
		.reference_power_level = -40,
		.num_steps_reported = 7,
	};
	struct ras_subevent_header sp;

	ras_bw_init(&w, b, sizeof(b));
	zassert_ok(ras_bw_ranging_header(&w, &rh));
	zassert_equal(w.len, 4);
	/* counter | config id << 12, little endian: 0x2ABC -> BC 2A */
	/* Octet 3 is always sent as 0 regardless of previously_used */
	zassert_true(b[0] == 0xBC && b[1] == 0x2A && b[2] == (uint8_t)-12 && b[3] == 0x00);
	zassert_ok(ras_parse_ranging_header(b, w.len, &rp));
	zassert_true(rp.ranging_counter == 0xABC && rp.config_id == 2 &&
		     rp.selected_tx_power == -12 && rp.previously_used == 0);

	rh.config_id = 4;
	zassert_equal(ras_bw_ranging_header(&w, &rh), -EINVAL);
	rh.config_id = 0;
	rh.ranging_counter = 0x1000;
	zassert_equal(ras_bw_ranging_header(&w, &rh), -EINVAL);

	ras_bw_init(&w, b, sizeof(b));
	zassert_true(ras_bw_subevent_header(&w, &sh) == 0 && w.len == 8);
	zassert_true(b[0] == 0x34 && b[1] == 0x12 && b[2] == 0x01 && b[3] == 0x80);
	zassert_true(b[4] == 0xF1 && b[5] == 0x20 && b[6] == (uint8_t)-40 && b[7] == 7);
	zassert_ok(ras_parse_subevent_header(b, w.len, &sp));
	zassert_mem_equal(&sp, &sh, sizeof(sp));
	zassert_equal(ras_parse_subevent_header(b, 7, &sp), -EINVAL);
}

/* Octet 3 of the Ranging Header is ignored on receive, whatever the peer sends */
ZTEST(ras_codec, test_header_octet3_ignored)
{
	uint8_t b[RAS_RANGING_HEADER_LEN] = {0xBC, 0x2A, 0xF4, 0xFF};
	struct ras_ranging_header rp;

	zassert_ok(ras_parse_ranging_header(b, sizeof(b), &rp));
	zassert_equal(rp.previously_used, 0);
	zassert_true(rp.ranging_counter == 0xABC && rp.config_id == 2 &&
		     rp.selected_tx_power == -12);
}

/* Configuration ID outside 0..3 is rejected on receive */
ZTEST(ras_codec, test_header_config_id_range)
{
	uint8_t b[RAS_RANGING_HEADER_LEN] = {0xBC, 0x3A, 0x00, 0x00};
	struct ras_ranging_header rp;

	/* Configuration ID 3, the highest valid value */
	zassert_ok(ras_parse_ranging_header(b, sizeof(b), &rp));
	zassert_true(rp.ranging_counter == 0xABC && rp.config_id == 3);

	/* Configuration ID 4 and 15 */
	b[1] = 0x4A;
	zassert_equal(ras_parse_ranging_header(b, sizeof(b), &rp), -EINVAL);
	b[1] = 0xFA;
	zassert_equal(ras_parse_ranging_header(b, sizeof(b), &rp), -EINVAL);
}

ZTEST(ras_codec, test_step_len)
{
	struct ras_step_layout i = {
		.producer_is_initiator = true, .rtt_sounding = false, .n_ap = 1};
	struct ras_step_layout r = {
		.producer_is_initiator = false, .rtt_sounding = true, .n_ap = 1};
	struct ras_step_layout bad = {.n_ap = 0};

	zassert_equal(ras_step_data_len(&i, 0), 5);
	zassert_equal(ras_step_data_len(&r, 0), 3);
	zassert_equal(ras_step_data_len(&i, 1), 6);
	zassert_equal(ras_step_data_len(&r, 1), 14);
	zassert_equal(ras_step_data_len(&i, 2), 1 + 4 * 2);
	zassert_equal(ras_step_data_len(&i, 3), 6 + 1 + 4 * 2);
	zassert_equal(ras_step_data_len(&r, 3), 14 + 1 + 4 * 2);
	/* New check: the antenna path count is validated */
	zassert_equal(ras_step_data_len(&bad, 2), -EINVAL);
}

static size_t build_body(uint8_t *b, size_t cap, bool initiator, uint8_t n_ap)
{
	struct ras_body_writer w;
	struct ras_ranging_header rh = {.ranging_counter = 5};
	struct ras_step_layout l = {.producer_is_initiator = initiator, .n_ap = n_ap};
	uint8_t data[64];

	memset(data, 0xA5, sizeof(data));
	ras_bw_init(&w, b, cap);
	(void)ras_bw_ranging_header(&w, &rh);

	for (int s = 0; s < 2; s++) {
		struct ras_subevent_header sh = {
			.start_acl_conn_event = (uint16_t)(10 + s),
			.num_steps_reported = (uint8_t)(s == 0 ? 6 : 5),
		};

		(void)ras_bw_subevent_header(&w, &sh);
		for (unsigned int k = 0; k < sh.num_steps_reported; k++) {
			uint8_t mode = (k == 0) ? 0 : 2;
			uint8_t mb = mode;

			if (s == 1 && k == 4) {
				mb |= RAS_STEP_ABORTED_BIT;
			}

			(void)ras_bw_step(&w, mb, data, (size_t)ras_step_data_len(&l, mode));
		}
	}

	return w.overflow ? 0 : w.len;
}

ZTEST(ras_codec, test_walk)
{
	uint8_t b[512];
	struct ras_step_layout l = {.producer_is_initiator = false, .n_ap = 1};
	size_t n = build_body(b, sizeof(b), false, 1);
	struct walk_acc a = {0};
	struct ras_ranging_header rh;

	zassert_true(n > 0);
	zassert_ok(ras_body_walk(b, n, &l, &rh, walk_cb, &a));
	zassert_equal(rh.ranging_counter, 5);
	zassert_true(a.n == 11 && a.aborted == 1 && a.mode_count[0] == 2 && a.mode_count[2] == 9);
	/* A truncated body is rejected */
	zassert_equal(ras_body_walk(b, n - 1, &l, NULL, walk_cb, &a), -EINVAL);
	/* The wrong producer role gives wrong step lengths, so the body is malformed */
	l.producer_is_initiator = true;
	zassert_equal(ras_body_walk(b, n, &l, NULL, NULL, NULL), -EINVAL);
}

ZTEST(ras_codec, test_overflow)
{
	uint8_t b[10];
	struct ras_body_writer w;
	struct ras_ranging_header rh = {0};
	struct ras_subevent_header sh = {0};

	ras_bw_init(&w, b, sizeof(b));
	zassert_ok(ras_bw_ranging_header(&w, &rh));
	zassert_equal(ras_bw_subevent_header(&w, &sh), -ENOMEM);
	zassert_true(w.overflow);
	zassert_equal(ras_bw_step(&w, 0, b, 1), -ENOMEM);
}

static void seg_roundtrip(uint16_t mtu, size_t body_len, uint8_t start_idx, int drop_pos, bool dup)
{
	static uint8_t body[2048];
	static uint8_t out[2048];
	uint8_t seg[300];
	struct ras_reasm r;
	size_t n;

	for (size_t i = 0; i < body_len; i++) {
		body[i] = (uint8_t)(i * 7 + 3);
	}

	n = ras_seg_count(body_len, mtu);
	zassert_equal(n, (body_len + mtu - 5) / (mtu - 4));
	ras_reasm_init(&r, out, sizeof(out));

	for (size_t p = 0; p < n; p++) {
		uint8_t idx = (uint8_t)((start_idx + p) & 63);
		size_t sl = ras_seg_build(body, body_len, mtu, p, idx, seg, sizeof(seg));

		zassert_true(sl > 1 && sl <= (size_t)mtu - 3);
		zassert_equal((seg[0] & RAS_SEG_FIRST) != 0, p == 0);
		zassert_equal((seg[0] & RAS_SEG_LAST) != 0, p == n - 1);
		zassert_equal((seg[0] >> 2) & 63, idx);

		if ((int)p == drop_pos) {
			continue;
		}

		zassert_ok(ras_reasm_add(&r, seg, sl));
		if (dup) {
			/* A repeated first segment restarts the transfer */
			zassert_equal(ras_reasm_add(&r, seg, sl), (p == 0) ? 0 : -EALREADY);
		}
	}

	if (drop_pos >= 0) {
		uint8_t f, l;
		size_t sl;

		zassert_true(!ras_reasm_complete(&r) || (size_t)drop_pos >= n);
		if ((size_t)drop_pos < n - 1) {
			zassert_true(ras_reasm_first_missing_run(&r, &f, &l));
			zassert_true(f == ((start_idx + drop_pos) & 63) && l == f);
			sl = ras_seg_build(body, body_len, mtu, (size_t)drop_pos, f, seg,
					   sizeof(seg));
			zassert_ok(ras_reasm_add(&r, seg, sl));
		} else {
			/* Without the last segment the expected count is unknown */
			zassert_equal(ras_reasm_expected(&r), 0);
			sl = ras_seg_build(body, body_len, mtu, (size_t)drop_pos,
					   (uint8_t)((start_idx + drop_pos) & 63), seg,
					   sizeof(seg));
			zassert_ok(ras_reasm_add(&r, seg, sl));
		}
	}

	zassert_true(ras_reasm_complete(&r));
	zassert_equal(ras_reasm_expected(&r), n);
	zassert_equal(ras_reasm_body_len(&r), body_len);
	zassert_mem_equal(out, body, body_len);
}

ZTEST(ras_codec, test_segmentation)
{
	/* MTU 247 and 23, rolling counter wrap, dropped middle and last segments, duplicates */
	seg_roundtrip(247, 1500, 0, -1, false);
	seg_roundtrip(247, 1500, 60, -1, true);
	seg_roundtrip(247, 1500, 62, 2, false);
	seg_roundtrip(247, 1500, 3, 6, false);
	seg_roundtrip(23, 400, 55, 8, false);
	seg_roundtrip(23, 400, 0, 20, false);
	seg_roundtrip(247, 100, 17, -1, false);
}

/* Send the segments listed in seq[] */
static int reasm_send(struct ras_reasm *r, const uint8_t *body, size_t body_len, uint16_t mtu,
		      const int *seq, size_t nseq)
{
	uint8_t seg[300];
	int err = 0;

	for (size_t i = 0; i < nseq; i++) {
		size_t p = (size_t)seq[i];
		size_t sl =
			ras_seg_build(body, body_len, mtu, p, (uint8_t)(p & 63), seg, sizeof(seg));
		int e = ras_reasm_add(r, seg, sl);

		if (e != 0 && err == 0) {
			err = e;
		}
	}

	return err;
}

ZTEST(ras_codec, test_reasm_many_segments)
{
	static uint8_t body[5632];
	static uint8_t out[5632];
	static int seq[300];
	struct ras_reasm r;
	uint8_t f, l;
	size_t n;

	for (size_t i = 0; i < sizeof(body); i++) {
		body[i] = (uint8_t)(i * 7 + 3);
	}

	/* 5632 bytes at MTU 23 and 247 */
	for (int k = 0; k < 2; k++) {
		uint16_t mtu = (k == 0) ? 23 : 247;

		n = ras_seg_count(sizeof(body), mtu);
		for (size_t i = 0; i < n; i++) {
			seq[i] = (int)i;
		}
		ras_reasm_init(&r, out, sizeof(out));
		zassert_ok(reasm_send(&r, body, sizeof(body), mtu, seq, n));
		zassert_true(ras_reasm_complete(&r));
		zassert_equal(ras_reasm_expected(&r), n);
		zassert_equal(ras_reasm_body_len(&r), sizeof(body));
		zassert_mem_equal(out, body, sizeof(body));
	}

	/* One segment lost, then resent */
	n = 70;
	for (size_t i = 0, j = 0; i < n; i++) {
		if (i != 10) {
			seq[j++] = (int)i;
		}
	}
	ras_reasm_init(&r, out, sizeof(out));
	zassert_ok(reasm_send(&r, body, 1325, 23, seq, n - 1));
	zassert_false(ras_reasm_complete(&r));
	/* No length for a body with a gap */
	zassert_equal(ras_reasm_body_len(&r), 0);
	zassert_true(ras_reasm_first_missing_run(&r, &f, &l));
	zassert_true(f == 10 && l == 10);
	seq[0] = 10;
	zassert_ok(reasm_send(&r, body, 1325, 23, seq, 1));
	zassert_true(ras_reasm_complete(&r));
	zassert_mem_equal(out, body, 1325);

	/* Resend 63 segments behind the last one */
	n = 297;
	for (size_t i = 0, j = 0; i < n; i++) {
		if (i != 233) {
			seq[j++] = (int)i;
		}
	}
	ras_reasm_init(&r, out, sizeof(out));
	zassert_ok(reasm_send(&r, body, sizeof(body), 23, seq, n - 1));
	zassert_false(ras_reasm_complete(&r));
	seq[0] = 233;
	zassert_ok(reasm_send(&r, body, sizeof(body), 23, seq, 1));
	zassert_true(ras_reasm_complete(&r));
	zassert_mem_equal(out, body, sizeof(body));

	/* Two segments swapped */
	n = ras_seg_count(400, 23);
	for (size_t i = 0; i < n; i++) {
		seq[i] = (i == 3) ? 4 : (i == 4) ? 3 : (int)i;
	}
	ras_reasm_init(&r, out, sizeof(out));
	zassert_ok(reasm_send(&r, body, 400, 23, seq, n));
	zassert_true(ras_reasm_complete(&r));
	zassert_mem_equal(out, body, 400);

	/* 54 segments lost in a row */
	n = 120;
	for (size_t i = 0, j = 0; i < n; i++) {
		if (i < 30 || i >= 84) {
			seq[j++] = (int)i;
		}
	}
	ras_reasm_init(&r, out, sizeof(out));
	zassert_ok(reasm_send(&r, body, 120 * 19, 23, seq, n - 54));
	zassert_false(ras_reasm_complete(&r));
	zassert_true(ras_reasm_first_missing_run(&r, &f, &l));
	zassert_true(f == 30 && l == (83 & 63));

	/* Lost: two in a row, one single and the last; resent after close */
	n = 30;
	for (size_t i = 0, j = 0; i < n; i++) {
		if (i != 4 && i != 5 && i != 12 && i != 29) {
			seq[j++] = (int)i;
		}
	}
	ras_reasm_init(&r, out, sizeof(out));
	zassert_ok(reasm_send(&r, body, 30 * 19, 23, seq, n - 4));
	ras_reasm_close(&r);
	zassert_false(ras_reasm_complete(&r));
	zassert_true(ras_reasm_first_missing_run(&r, &f, &l));
	zassert_true(f == 4 && l == 5);
	seq[0] = 12;
	zassert_ok(reasm_send(&r, body, 30 * 19, 23, seq, 1));
	seq[0] = 4;
	seq[1] = 5;
	zassert_ok(reasm_send(&r, body, 30 * 19, 23, seq, 2));
	zassert_false(ras_reasm_complete(&r));
	/* Only the tail is missing: from the newest segment to all remaining */
	zassert_true(ras_reasm_first_missing_run(&r, &f, &l));
	zassert_true(f == 28 && l == RAS_SEG_IDX_REMAINING);
	seq[0] = 28;
	seq[1] = 29;
	zassert_equal(reasm_send(&r, body, 30 * 19, 23, seq, 2), -EALREADY);
	zassert_true(ras_reasm_complete(&r));
	zassert_mem_equal(out, body, 30 * 19);
}

ZTEST(ras_codec, test_reasm_errors)
{
	uint8_t out[64];
	uint8_t seg[32];
	struct ras_reasm r;

	/* Segments of 19 bytes of payload, as sent at MTU 23 */
	ras_reasm_init(&r, out, sizeof(out));
	/* A middle segment before the first one is dropped */
	seg[0] = (uint8_t)(3 << 2);
	memset(&seg[1], 0, 19);
	zassert_equal(ras_reasm_add(&r, seg, 20), -EAGAIN);
	/* A middle segment shorter than the first one is rejected */
	seg[0] = RAS_SEG_FIRST;
	zassert_ok(ras_reasm_add(&r, seg, 20));
	seg[0] = (uint8_t)(1 << 2);
	zassert_equal(ras_reasm_add(&r, seg, 10), -EINVAL);
	/* Empty segment and header-only segment */
	zassert_equal(ras_reasm_add(&r, seg, 0), -EINVAL);
	zassert_equal(ras_reasm_add(&r, seg, 1), -EINVAL);
	/* Reassembly buffer overflow */
	ras_reasm_init(&r, out, 20);
	seg[0] = RAS_SEG_FIRST;
	zassert_ok(ras_reasm_add(&r, seg, 20));
	seg[0] = (uint8_t)(1 << 2);
	zassert_equal(ras_reasm_add(&r, seg, 20), -ENOMEM);
	/* A new first segment restarts the transfer */
	seg[0] = RAS_SEG_FIRST | RAS_SEG_LAST | (uint8_t)(9 << 2);
	zassert_ok(ras_reasm_add(&r, seg, 6));
	zassert_true(ras_reasm_complete(&r) && ras_reasm_body_len(&r) == 5);
	/* MTU too small for the server side */
	zassert_equal(ras_seg_count(100, 4), 0);
}

ZTEST(ras_codec, test_cp)
{
	struct ras_cp_cmd c;
	uint8_t o[8];
	uint8_t get[] = {0x00, 0x34, 0x02};
	uint8_t ack[] = {0x01, 0x34, 0x02};
	uint8_t rl[] = {0x02, 1, 0, 10, 0xFF};
	uint8_t ab[] = {0x03};
	uint8_t ab2[] = {0x03, 0x00};
	uint8_t flt[] = {0x04, 0xFF, 0x3F};
	uint8_t bad[] = {0x7E, 0, 0};

	zassert_equal(ras_cp_parse(get, 3, &c), RAS_RSP_SUCCESS);
	zassert_true(c.op == 0 && c.ranging_counter == 0x234);
	zassert_equal(ras_cp_parse(get, 2, &c), RAS_RSP_INVALID_PARAMETER);
	zassert_equal(ras_cp_parse(get, 4, &c), RAS_RSP_INVALID_PARAMETER);
	zassert_equal(ras_cp_parse(ack, 3, &c), RAS_RSP_SUCCESS);
	zassert_true(c.op == 1 && c.ranging_counter == 0x234);
	zassert_equal(ras_cp_parse(ab, 0, &c), RAS_RSP_INVALID_PARAMETER);
	zassert_equal(ras_cp_parse(bad, 3, &c), RAS_RSP_OP_CODE_NOT_SUPPORTED);
	/* Abort is answered only when the feature is enabled */
	if (IS_ENABLED(CONFIG_BT_RAS_FEAT_ABORT)) {
		zassert_equal(ras_cp_parse(ab, 1, &c), RAS_RSP_SUCCESS);
		zassert_true(c.op == RAS_CP_ABORT_OPERATION);
		zassert_equal(ras_cp_parse(ab2, 2, &c), RAS_RSP_INVALID_PARAMETER);
	} else {
		zassert_equal(ras_cp_parse(ab, 1, &c), RAS_RSP_OP_CODE_NOT_SUPPORTED);
	}
	/* Retrieve Lost Segments and Set Filter are not supported */
	zassert_equal(ras_cp_parse(rl, 5, &c), RAS_RSP_OP_CODE_NOT_SUPPORTED);
	zassert_equal(ras_cp_parse(flt, 3, &c), RAS_RSP_OP_CODE_NOT_SUPPORTED);

	zassert_true(ras_cp_encode_complete(0x0102, o) == 3 && o[0] == 0 && o[1] == 2 && o[2] == 1);
	zassert_true(ras_cp_encode_response(RAS_RSP_NO_RECORDS_FOUND, o) == 2 && o[0] == 2 &&
		     o[1] == 8);
	zassert_true(ras_cp_encode_get(9, o) == 3 && o[0] == 0);
	zassert_true(ras_cp_encode_ack(9, o) == 3 && o[0] == 1);
}

/* Malformed bodies: ras_body_walk() reports -EINVAL */
static size_t mk_body(uint8_t *b, size_t cap, unsigned int nsteps, unsigned int announced)
{
	struct ras_body_writer w;
	struct ras_ranging_header rh = {.ranging_counter = 5};
	struct ras_subevent_header sh = {.start_acl_conn_event = 1,
					 .num_steps_reported = (uint8_t)announced};
	uint8_t d0[5] = {0};
	uint8_t d2[9] = {0};

	ras_bw_init(&w, b, cap);
	(void)ras_bw_ranging_header(&w, &rh);
	(void)ras_bw_subevent_header(&w, &sh);
	(void)ras_bw_step(&w, 0, d0, sizeof(d0));
	for (unsigned int i = 1; i < nsteps; i++) {
		(void)ras_bw_step(&w, 2, d2, sizeof(d2));
	}

	return w.len;
}

ZTEST(ras_codec, test_body_check)
{
	uint8_t b[256];
	struct ras_step_layout l = {.producer_is_initiator = true, .n_ap = 1};
	struct walk_acc a = {0};
	size_t n = mk_body(b, sizeof(b), 4, 4);

	zassert_ok(ras_body_walk(b, n, &l, NULL, walk_cb, &a));
	zassert_equal(a.n, 4);
	/* Shorter than the Ranging Header */
	zassert_equal(ras_body_walk(b, 3, &l, NULL, NULL, NULL), -EINVAL);
	/* Subevent Header truncated */
	zassert_equal(ras_body_walk(b, 8, &l, NULL, NULL, NULL), -EINVAL);
	/* Cut inside the data of the third step */
	zassert_equal(ras_body_walk(b, n - 12, &l, NULL, NULL, NULL), -EINVAL);
	/* Body ends at a step boundary but more steps are announced */
	n = mk_body(b, sizeof(b), 3, 4);
	zassert_equal(ras_body_walk(b, n, &l, NULL, NULL, NULL), -EINVAL);

	zassert_true(
		ras_abort_reason_sanitize(0x0) == 0x0 && ras_abort_reason_sanitize(0x2) == 0x2 &&
		ras_abort_reason_sanitize(0x3) == 0x3 && ras_abort_reason_sanitize(0xF) == 0xF);
	zassert_true(ras_abort_reason_sanitize(0xB) == 0xF &&
		     ras_abort_reason_sanitize(0x4) == 0xF &&
		     ras_abort_reason_sanitize(0x1B) == 0xF);
}

/* At most 160 steps per CS subevent */
ZTEST(ras_codec, test_steps_per_subevent_limit)
{
	/* Header + subevent header + one byte per aborted step, plus one over the limit */
	uint8_t b[RAS_RANGING_HEADER_LEN + RAS_SUBEVENT_HEADER_LEN + RAS_MAX_STEPS_PER_SUBEVENT +
		  1];
	struct ras_body_writer w;
	struct ras_step_layout l = {.producer_is_initiator = true, .n_ap = 1};
	struct ras_ranging_header rh = {.ranging_counter = 5};
	struct ras_subevent_header sh = {.start_acl_conn_event = 1};
	const unsigned int max = RAS_MAX_STEPS_PER_SUBEVENT;

	/* Aborted steps are one byte each, so the body is complete at both boundaries */
	for (unsigned int n = max; n <= max + 1U; n++) {
		sh.num_steps_reported = (uint8_t)n;
		ras_bw_init(&w, b, sizeof(b));
		zassert_ok(ras_bw_ranging_header(&w, &rh));
		zassert_ok(ras_bw_subevent_header(&w, &sh));
		for (unsigned int i = 0; i < n; i++) {
			zassert_ok(ras_bw_step(&w, RAS_STEP_ABORTED_BIT, NULL, 0));
		}

		zassert_equal(ras_body_walk(b, w.len, &l, NULL, NULL, NULL),
			      (n > RAS_MAX_STEPS_PER_SUBEVENT) ? -EINVAL : 0);
	}
}

/* At most 256 CS steps across the whole procedure */
ZTEST(ras_codec, test_steps_per_procedure_limit)
{
	static uint8_t b[512];
	struct ras_body_writer w;
	struct ras_step_layout l = {.producer_is_initiator = true, .n_ap = 1};
	struct ras_ranging_header rh = {.ranging_counter = 5};

	/* Three subevents of 100 aborted steps = 300 > 256 */
	ras_bw_init(&w, b, sizeof(b));
	zassert_ok(ras_bw_ranging_header(&w, &rh));
	for (unsigned int s = 0; s < 3; s++) {
		struct ras_subevent_header sh = {.start_acl_conn_event = (uint16_t)s,
						 .num_steps_reported = 100};

		zassert_ok(ras_bw_subevent_header(&w, &sh));
		for (unsigned int i = 0; i < 100; i++) {
			zassert_ok(ras_bw_step(&w, RAS_STEP_ABORTED_BIT, NULL, 0));
		}
	}

	zassert_equal(ras_body_walk(b, w.len, &l, NULL, NULL, NULL), -EINVAL);
}

static size_t body_with_status(uint8_t *buf, size_t cap, uint8_t ranging_done,
			       uint8_t subevent_done)
{
	struct ras_body_writer w;
	struct ras_ranging_header rh = {.ranging_counter = 5};
	struct ras_subevent_header sh = {
		.ranging_done_status = ranging_done,
		.subevent_done_status = subevent_done,
	};

	ras_bw_init(&w, buf, cap);
	zassert_ok(ras_bw_ranging_header(&w, &rh));
	zassert_ok(ras_bw_subevent_header(&w, &sh));

	return w.len;
}

ZTEST(ras_codec, test_body_check_aborted)
{
	struct ras_step_layout l = {.producer_is_initiator = true, .n_ap = 1};
	uint8_t b[16];
	size_t len;
	bool aborted;

	len = body_with_status(b, sizeof(b), RAS_RANGING_DONE_COMPLETE, RAS_SUBEVENT_DONE_COMPLETE);
	zassert_ok(ras_body_check(b, len, &l, &aborted));
	zassert_false(aborted);

	len = body_with_status(b, sizeof(b), RAS_RANGING_DONE_PARTIAL, RAS_SUBEVENT_DONE_COMPLETE);
	zassert_ok(ras_body_check(b, len, &l, &aborted));
	zassert_false(aborted);

	len = body_with_status(b, sizeof(b), RAS_RANGING_DONE_ABORTED, RAS_SUBEVENT_DONE_COMPLETE);
	zassert_ok(ras_body_check(b, len, &l, &aborted));
	zassert_true(aborted);

	len = body_with_status(b, sizeof(b), RAS_RANGING_DONE_COMPLETE, RAS_SUBEVENT_DONE_ABORTED);
	zassert_ok(ras_body_check(b, len, &l, &aborted));
	zassert_true(aborted);

	len = body_with_status(b, sizeof(b), RAS_RANGING_DONE_ABORTED, RAS_SUBEVENT_DONE_ABORTED);
	zassert_ok(ras_body_check(b, len, &l, &aborted));
	zassert_true(aborted);
}

ZTEST(ras_codec, test_body_check_second_subevent_aborted)
{
	struct ras_step_layout l = {.producer_is_initiator = true, .n_ap = 1};
	struct ras_ranging_header rh = {.ranging_counter = 5};
	struct ras_subevent_header ok = {.ranging_done_status = RAS_RANGING_DONE_PARTIAL};
	struct ras_subevent_header ab = {.ranging_done_status = RAS_RANGING_DONE_COMPLETE,
					 .subevent_done_status = RAS_SUBEVENT_DONE_ABORTED};
	struct ras_body_writer w;
	uint8_t b[32];
	bool aborted;

	ras_bw_init(&w, b, sizeof(b));
	zassert_ok(ras_bw_ranging_header(&w, &rh));
	zassert_ok(ras_bw_subevent_header(&w, &ok));
	zassert_ok(ras_bw_subevent_header(&w, &ab));

	zassert_ok(ras_body_check(b, w.len, &l, &aborted));
	zassert_true(aborted);
}

ZTEST(ras_codec, test_body_check_malformed)
{
	struct ras_step_layout l = {.producer_is_initiator = true, .n_ap = 1};
	uint8_t b[16];
	size_t len =
		body_with_status(b, sizeof(b), RAS_RANGING_DONE_ABORTED, RAS_SUBEVENT_DONE_ABORTED);
	bool aborted = true;

	/* Shorter than the Ranging Header */
	zassert_equal(ras_body_check(b, RAS_RANGING_HEADER_LEN - 1U, &l, &aborted), -EINVAL);
	/* One byte short of a full Subevent Header */
	zassert_equal(ras_body_check(b, len - 1U, &l, &aborted), -EINVAL);
}

ZTEST_SUITE(ras_codec, NULL, NULL, NULL, NULL, NULL);

/*
 * Copyright (c) 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Ranging Service (RAS v1.0) wire-format codec: Ranging Data Body writer and parser,
 * step lengths, segmentation, reassembly and Control Point.
 *
 * This file has no GATT or kernel dependency so it can be unit tested on its own.
 */

#include <errno.h>
#include <string.h>

#include <zephyr/sys/byteorder.h>

#include "ras_internal.h"

#define SEG_IDX_RANGE (RAS_SEG_IDX_MASK + 1U)
/* Out-of-order window */
#define SEG_REORDER   8U

/* Body writer */

void ras_bw_init(struct ras_body_writer *w, uint8_t *buf, size_t cap)
{
	w->buf = buf;
	w->cap = cap;
	w->len = 0;
	w->overflow = false;
}

static int bw_reserve(struct ras_body_writer *w, size_t n)
{
	if (w->overflow || (w->len + n) > w->cap) {
		w->overflow = true;
		return -ENOMEM;
	}

	return 0;
}

int ras_bw_ranging_header(struct ras_body_writer *w, const struct ras_ranging_header *h)
{
	if (h->config_id > 3U || h->ranging_counter > RAS_RANGING_COUNTER_MASK) {
		return -EINVAL;
	}

	if (bw_reserve(w, RAS_RANGING_HEADER_LEN) != 0) {
		return -ENOMEM;
	}

	/* Ranging Counter (12 bits) | Configuration ID (4 bits), little endian */
	sys_put_le16(h->ranging_counter | ((uint16_t)h->config_id << 12), &w->buf[w->len]);
	w->buf[w->len + 2] = (uint8_t)h->selected_tx_power;
	/* Octet 3 Previously used/RFU, send 0 */
	w->buf[w->len + 3] = 0U;
	w->len += RAS_RANGING_HEADER_LEN;

	return 0;
}

int ras_bw_subevent_header(struct ras_body_writer *w, const struct ras_subevent_header *h)
{
	uint8_t *p;

	if (bw_reserve(w, RAS_SUBEVENT_HEADER_LEN) != 0) {
		return -ENOMEM;
	}

	p = &w->buf[w->len];
	sys_put_le16(h->start_acl_conn_event, &p[0]);
	sys_put_le16(h->freq_compensation, &p[2]);
	/* The field listed first occupies the low nibble */
	p[4] = (h->ranging_done_status & 0x0FU) | ((h->subevent_done_status & 0x0FU) << 4);
	p[5] = (h->ranging_abort_reason & 0x0FU) | ((h->subevent_abort_reason & 0x0FU) << 4);
	p[6] = (uint8_t)h->reference_power_level;
	p[7] = h->num_steps_reported;
	w->len += RAS_SUBEVENT_HEADER_LEN;

	return 0;
}

int ras_bw_step(struct ras_body_writer *w, uint8_t step_mode_byte, const uint8_t *data,
		size_t data_len)
{
	/* An aborted step carries no data */
	if ((step_mode_byte & RAS_STEP_ABORTED_BIT) != 0U) {
		data_len = 0;
	}

	if (bw_reserve(w, 1 + data_len) != 0) {
		return -ENOMEM;
	}

	w->buf[w->len++] = step_mode_byte;
	if (data_len > 0) {
		memcpy(&w->buf[w->len], data, data_len);
		w->len += data_len;
	}

	return 0;
}

/* Body parser */

int ras_parse_ranging_header(const uint8_t *body, size_t len, struct ras_ranging_header *h)
{
	uint16_t v;

	if (len < RAS_RANGING_HEADER_LEN) {
		return -EINVAL;
	}

	v = sys_get_le16(body);
	h->ranging_counter = v & RAS_RANGING_COUNTER_MASK;
	h->config_id = (uint8_t)(v >> 12);

	/* Configuration ID range is 0 to 3 */
	if (h->config_id > 3U) {
		return -EINVAL;
	}

	h->selected_tx_power = (int8_t)body[2];
	/* Octet 3 is "Previously used" (bits 0-3) and RFU (bits 4-7): ignore it */
	h->previously_used = 0U;

	return 0;
}

int ras_parse_subevent_header(const uint8_t *p, size_t len, struct ras_subevent_header *h)
{
	if (len < RAS_SUBEVENT_HEADER_LEN) {
		return -EINVAL;
	}

	h->start_acl_conn_event = sys_get_le16(&p[0]);
	h->freq_compensation = sys_get_le16(&p[2]);
	h->ranging_done_status = p[4] & 0x0FU;
	h->subevent_done_status = p[4] >> 4;
	h->ranging_abort_reason = p[5] & 0x0FU;
	h->subevent_abort_reason = p[5] >> 4;
	h->reference_power_level = (int8_t)p[6];
	h->num_steps_reported = p[7];

	return 0;
}

uint8_t ras_abort_reason_sanitize(uint8_t reason)
{
	/* Valid values are 0x0-0x3 and 0xF; map every reserved value to 0xF */
	reason &= 0x0FU;

	return (reason <= 0x3U) ? reason : 0x0FU;
}

bool ras_subevent_header_valid(const struct ras_subevent_header *h)
{
	bool rd = h->ranging_done_status == RAS_RANGING_DONE_COMPLETE ||
		  h->ranging_done_status == RAS_RANGING_DONE_PARTIAL ||
		  h->ranging_done_status == RAS_RANGING_DONE_ABORTED;
	bool sd = h->subevent_done_status == RAS_SUBEVENT_DONE_COMPLETE ||
		  h->subevent_done_status == RAS_SUBEVENT_DONE_ABORTED;
	bool ra = h->ranging_abort_reason <= 0x3U || h->ranging_abort_reason == 0xFU;
	bool sa = h->subevent_abort_reason <= 0x3U || h->subevent_abort_reason == 0xFU;
	/* At most 160 steps per CS subevent */
	bool ns = h->num_steps_reported <= RAS_MAX_STEPS_PER_SUBEVENT;

	return rd && sd && ra && sa && ns;
}

/*
 * Step data lengths:
 *   mode 0: initiator 5 bytes, reflector 3 bytes
 *   mode 1: 6 bytes, 14 bytes with a sounding-sequence RTT (Packet_PCT1, Packet_PCT2)
 *   mode 2: 1 byte antenna permutation index + (n_ap + 1) * 4 bytes tone info
 *   mode 3: mode 1 part + 1 byte antenna permutation index + (n_ap + 1) * 4 bytes tone info
 */
int ras_step_data_len(const struct ras_step_layout *layout, uint8_t mode)
{
	size_t tones;
	size_t mode1_len;

	if (layout->n_ap < 1U || layout->n_ap > RAS_MAX_ANTENNA_PATHS) {
		return -EINVAL;
	}

	tones = (size_t)layout->n_ap + 1U;
	mode1_len = layout->rtt_sounding ? 14U : 6U;

	switch (mode & RAS_STEP_MODE_MASK) {
	case 0:
		return layout->producer_is_initiator ? 5 : 3;
	case 1:
		return (int)mode1_len;
	case 2:
		return (int)(1U + 4U * tones);
	default:
		return (int)(mode1_len + 1U + 4U * tones);
	}
}

static int body_walk(const uint8_t *body, size_t len, const struct ras_step_layout *layout,
		     struct ras_ranging_header *rh, ras_step_cb cb, void *user_data,
		     bool *aborted_out)
{
	struct ras_ranging_header local_rh;
	size_t off = RAS_RANGING_HEADER_LEN;
	unsigned int sub = 0;
	unsigned int total_steps = 0;

	if (rh == NULL) {
		rh = &local_rh;
	}

	if (aborted_out != NULL) {
		*aborted_out = false;
	}

	if (ras_parse_ranging_header(body, len, rh) != 0) {
		return -EINVAL;
	}

	while (off < len) {
		struct ras_subevent_header sh;

		if (sub >= RAS_MAX_SUBEVENTS ||
		    ras_parse_subevent_header(&body[off], len - off, &sh) != 0 ||
		    !ras_subevent_header_valid(&sh)) {
			return -EINVAL;
		}

		if (aborted_out != NULL && (sh.ranging_done_status == RAS_RANGING_DONE_ABORTED ||
					    sh.subevent_done_status == RAS_SUBEVENT_DONE_ABORTED)) {
			*aborted_out = true;
		}

		/* At most 256 CS steps across the whole procedure */
		total_steps += sh.num_steps_reported;
		if (total_steps > RAS_MAX_STEPS) {
			return -EINVAL;
		}

		off += RAS_SUBEVENT_HEADER_LEN;

		for (unsigned int i = 0; i < sh.num_steps_reported; i++) {
			uint8_t mode_byte;
			bool aborted;
			int data_len;

			if (off >= len) {
				return -EINVAL;
			}

			mode_byte = body[off++];
			aborted = (mode_byte & RAS_STEP_ABORTED_BIT) != 0U;
			data_len = aborted ? 0 : ras_step_data_len(layout, mode_byte);

			if (data_len < 0 || (off + (size_t)data_len) > len) {
				return -EINVAL;
			}

			if (cb != NULL) {
				int err = cb(user_data, sub, &sh, mode_byte & RAS_STEP_MODE_MASK,
					     aborted, &body[off], (size_t)data_len);

				if (err != 0) {
					return err;
				}
			}

			off += (size_t)data_len;
		}

		sub++;
	}

	return 0;
}

int ras_body_walk(const uint8_t *body, size_t len, const struct ras_step_layout *layout,
		  struct ras_ranging_header *rh, ras_step_cb cb, void *user_data)
{
	return body_walk(body, len, layout, rh, cb, user_data, NULL);
}

int ras_body_check(const uint8_t *body, size_t len, const struct ras_step_layout *layout,
		   bool *aborted)
{
	return body_walk(body, len, layout, NULL, NULL, NULL, aborted);
}

/* Segmentation */

size_t ras_seg_count(size_t body_len, uint16_t att_mtu)
{
	size_t payload;

	if (att_mtu <= RAS_SEG_OVERHEAD || body_len == 0) {
		return 0;
	}

	payload = (size_t)att_mtu - RAS_SEG_OVERHEAD;

	return DIV_ROUND_UP(body_len, payload);
}

size_t ras_seg_build(const uint8_t *body, size_t body_len, uint16_t att_mtu, size_t pos,
		     uint8_t rolling_idx, uint8_t *out, size_t out_cap)
{
	size_t count = ras_seg_count(body_len, att_mtu);
	size_t payload;
	size_t start;
	size_t chunk;
	uint8_t hdr;

	if (count == 0 || pos >= count) {
		return 0;
	}

	payload = (size_t)att_mtu - RAS_SEG_OVERHEAD;
	start = pos * payload;
	chunk = MIN(body_len - start, payload);

	if (out_cap < (RAS_SEG_HDR_LEN + chunk)) {
		return 0;
	}

	hdr = (uint8_t)((rolling_idx & RAS_SEG_IDX_MASK) << RAS_SEG_IDX_SHIFT);
	if (pos == 0) {
		hdr |= RAS_SEG_FIRST;
	}

	if (pos == count - 1U) {
		hdr |= RAS_SEG_LAST;
	}

	out[0] = hdr;
	memcpy(&out[RAS_SEG_HDR_LEN], &body[start], chunk);

	return RAS_SEG_HDR_LEN + chunk;
}

/* Reassembly */

void ras_reasm_reset(struct ras_reasm *r)
{
	uint8_t *buf = r->buf;
	size_t cap = r->cap;

	memset(r, 0, sizeof(*r));
	r->buf = buf;
	r->cap = cap;
}

void ras_reasm_init(struct ras_reasm *r, uint8_t *buf, size_t cap)
{
	ras_reasm_reset(r);
	r->buf = buf;
	r->cap = cap;
}

static unsigned int seg_dist(uint8_t from, uint8_t to)
{
	return (unsigned int)((to - from) & RAS_SEG_IDX_MASK);
}

static bool seg_seen(const struct ras_reasm *r, unsigned int n)
{
	return (r->seen[n / 32U] & BIT(n % 32U)) != 0U;
}

int ras_reasm_add(struct ras_reasm *r, const uint8_t *seg, size_t seg_len)
{
	uint8_t hdr;
	bool is_first;
	bool is_last;
	uint8_t seg_idx;
	size_t data_len;
	unsigned int ahead;
	unsigned int behind;
	unsigned int seg_num;

	if (seg_len <= RAS_SEG_HDR_LEN) {
		return -EINVAL;
	}

	hdr = seg[0];
	is_first = (hdr & RAS_SEG_FIRST) != 0U;
	is_last = (hdr & RAS_SEG_LAST) != 0U;
	seg_idx = (hdr >> RAS_SEG_IDX_SHIFT) & RAS_SEG_IDX_MASK;
	data_len = seg_len - RAS_SEG_HDR_LEN;

	if (is_first) {
		/* A new first segment restarts the transfer */
		ras_reasm_reset(r);
		r->have_first = true;
		r->first_idx = seg_idx;
		r->top_idx = seg_idx;
		/* The payload of the first segment sets the segment size of the transfer */
		r->seg_payload = (uint16_t)data_len;
	} else if (!r->have_first) {
		return -EAGAIN;
	}

	/* Map the 6-bit index to a segment number, relative to the newest segment */
	ahead = seg_dist(r->top_idx, seg_idx);
	behind = SEG_IDX_RANGE - ahead;
	if (ahead == 0U) {
		seg_num = r->top_seg;
	} else if (behind <= r->top_seg &&
		   (r->have_last ||
		    (r->closed ? !seg_seen(r, r->top_seg - behind) : behind <= SEG_REORDER))) {
		seg_num = r->top_seg - behind;
	} else if (!r->have_last) {
		seg_num = r->top_seg + ahead;
	} else {
		return -EINVAL;
	}

	if (is_last && seg_num < r->top_seg) {
		return -EINVAL;
	}

	if (seg_num >= RAS_REASM_MAX_SEGS) {
		return -ENOMEM;
	}

	/* Only the last segment may be shorter than ATT_MTU - 4 */
	if (data_len > r->seg_payload || (!is_last && data_len != r->seg_payload)) {
		return -EINVAL;
	}

	if (((size_t)seg_num * r->seg_payload + data_len) > r->cap) {
		return -ENOMEM;
	}

	if (seg_seen(r, seg_num)) {
		return -EALREADY;
	}

	memcpy(&r->buf[(size_t)seg_num * r->seg_payload], &seg[RAS_SEG_HDR_LEN], data_len);
	r->seen[seg_num / 32U] |= BIT(seg_num % 32U);

	if (seg_num > r->top_seg) {
		r->top_seg = (uint16_t)seg_num;
		r->top_idx = seg_idx;
	}

	if (is_last) {
		r->have_last = true;
		r->last_seg = (uint16_t)seg_num;
		r->last_len = data_len;
	}

	return 0;
}

void ras_reasm_close(struct ras_reasm *r)
{
	r->closed = true;
}

unsigned int ras_reasm_expected(const struct ras_reasm *r)
{
	if (!r->have_first || !r->have_last) {
		return 0;
	}

	return (unsigned int)r->last_seg + 1U;
}

bool ras_reasm_complete(const struct ras_reasm *r)
{
	unsigned int n = ras_reasm_expected(r);

	if (n == 0) {
		return false;
	}

	for (unsigned int i = 0; i < n; i++) {
		if (!seg_seen(r, i)) {
			return false;
		}
	}

	return true;
}

bool ras_reasm_first_missing_run(const struct ras_reasm *r, uint8_t *first, uint8_t *last)
{
	unsigned int n = ras_reasm_expected(r);
	unsigned int i = 0;
	unsigned int j;

	if (!r->have_first) {
		return false;
	}

	/* Last segment not received: search up to the newest one */
	if (n == 0U) {
		n = (unsigned int)r->top_seg + 1U;
	}

	while (i < n && seg_seen(r, i)) {
		i++;
	}

	if (i >= n) {
		if (r->have_last) {
			return false;
		}

		/* Only the tail is missing: from the newest segment to the end */
		*first = r->top_idx;
		*last = RAS_SEG_IDX_REMAINING;
		return true;
	}

	j = i;
	while ((j + 1U) < n && !seg_seen(r, j + 1U)) {
		j++;
	}

	*first = (uint8_t)((r->first_idx + i) & RAS_SEG_IDX_MASK);
	*last = (uint8_t)((r->first_idx + j) & RAS_SEG_IDX_MASK);

	return true;
}

size_t ras_reasm_body_len(const struct ras_reasm *r)
{
	unsigned int n = ras_reasm_expected(r);

	if (n == 0 || !ras_reasm_complete(r)) {
		return 0;
	}

	return (size_t)(n - 1U) * r->seg_payload + r->last_len;
}

/* Control Point */

enum ras_rsp_code ras_cp_parse(const uint8_t *data, size_t len, struct ras_cp_cmd *cmd)
{
	memset(cmd, 0, sizeof(*cmd));

	if (len < 1) {
		return RAS_RSP_INVALID_PARAMETER;
	}

	cmd->op = data[0];

	switch (data[0]) {
	case RAS_CP_GET_RANGING_DATA:
	case RAS_CP_ACK_RANGING_DATA:
		/* A command with the wrong length is an invalid parameter */
		if (len != RAS_CP_GET_LEN) {
			return RAS_RSP_INVALID_PARAMETER;
		}

		cmd->ranging_counter = sys_get_le16(&data[1]);
		return RAS_RSP_SUCCESS;
	case RAS_CP_ABORT_OPERATION:
		if (!IS_ENABLED(CONFIG_BT_RAS_FEAT_ABORT)) {
			return RAS_RSP_OP_CODE_NOT_SUPPORTED;
		}

		/* Abort Operation carries no parameters */
		if (len != RAS_CP_ABORT_LEN) {
			return RAS_RSP_INVALID_PARAMETER;
		}

		return RAS_RSP_SUCCESS;
	default:
		return RAS_RSP_OP_CODE_NOT_SUPPORTED;
	}
}

size_t ras_cp_encode_complete(uint16_t counter, uint8_t *out)
{
	out[0] = RAS_CP_RSP_COMPLETE_RANGING_DATA;
	sys_put_le16(counter, &out[1]);

	return RAS_CP_COMPLETE_LEN;
}

size_t ras_cp_encode_response(enum ras_rsp_code code, uint8_t *out)
{
	out[0] = RAS_CP_RSP_CODE;
	out[1] = (uint8_t)code;

	return RAS_CP_RSP_CODE_LEN;
}

size_t ras_cp_encode_get(uint16_t counter, uint8_t *out)
{
	out[0] = RAS_CP_GET_RANGING_DATA;
	sys_put_le16(counter, &out[1]);

	return RAS_CP_GET_LEN;
}

size_t ras_cp_encode_ack(uint16_t counter, uint8_t *out)
{
	out[0] = RAS_CP_ACK_RANGING_DATA;
	sys_put_le16(counter, &out[1]);

	return RAS_CP_ACK_LEN;
}

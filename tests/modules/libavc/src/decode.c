/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/* Decoder side of the libavc integration test, through the ivd API */

#include <stdlib.h>
#include <string.h>

#include <zephyr/ztest.h>

#include <libavc/ih264_typedefs.h>
#include <libavc/iv.h>
#include <libavc/ivd.h>
#include <libavc/ih264d.h>

#include "decode.h"

static iv_obj_t *dec;
static uint32_t dec_width;
static size_t dec_bytes;
static uint8_t *out_buf;
static ivd_out_bufdesc_t out_desc;

/* The decoder gets all its memory through these callbacks */
static void *dec_alloc(void *ctx, WORD32 alignment, WORD32 size)
{
	size_t align = MAX((size_t)alignment, sizeof(void *));
	void *p = aligned_alloc(align, ROUND_UP((size_t)size, align));

	ARG_UNUSED(ctx);
	if (p != NULL) {
		dec_bytes += size;
	} else {
		TC_PRINT("decoder allocation of %d bytes failed after %zu bytes\n", size,
			 dec_bytes);
	}
	return p;
}

static void dec_free(void *ctx, void *buf)
{
	ARG_UNUSED(ctx);
	free(buf);
}

static void dec_set_mode(IVD_VIDEO_DECODE_MODE_T mode, uint32_t stride)
{
	ih264d_ctl_set_config_ip_t ip = {0};
	ih264d_ctl_set_config_op_t op = {0};
	ivd_ctl_set_config_ip_t *cip = &ip.s_ivd_ctl_set_config_ip_t;

	cip->u4_size = sizeof(ip);
	cip->e_cmd = IVD_CMD_VIDEO_CTL;
	cip->e_sub_cmd = IVD_CMD_CTL_SETPARAMS;
	cip->e_vid_dec_mode = mode;
	cip->u4_disp_wd = stride;
	cip->e_frm_skip_mode = IVD_SKIP_NONE;
	cip->e_frm_out_mode = IVD_DISPLAY_FRAME_OUT;
	op.s_ivd_ctl_set_config_op_t.u4_size = sizeof(op);
	zassert_equal(ih264d_api_function(dec, &ip, &op), IV_SUCCESS, "set params 0x%x",
		      op.s_ivd_ctl_set_config_op_t.u4_error_code);
}

size_t dec_create(uint32_t width, uint32_t height)
{
	ih264d_create_ip_t ip = {0};
	ih264d_create_op_t op = {0};
	ih264d_ctl_set_num_cores_ip_t cores_ip = {0};
	ih264d_ctl_set_num_cores_op_t cores_op = {0};
	ih264d_ctl_set_processor_ip_t proc_ip = {0};
	ih264d_ctl_set_processor_op_t proc_op = {0};

	dec_bytes = 0;
	dec_width = width;
	ip.s_ivd_create_ip_t.u4_size = sizeof(ip);
	ip.s_ivd_create_ip_t.e_cmd = IVD_CMD_CREATE;
	ip.s_ivd_create_ip_t.u4_share_disp_buf = 0;
	ip.s_ivd_create_ip_t.e_output_format = IV_YUV_420SP_UV;
	ip.s_ivd_create_ip_t.pf_aligned_alloc = dec_alloc;
	ip.s_ivd_create_ip_t.pf_aligned_free = dec_free;
	ip.s_ivd_create_ip_t.pv_mem_ctxt = NULL;
	ip.u4_enable_frame_info = 0;
	ip.u4_keep_threads_active = 0;
	op.s_ivd_create_op_t.u4_size = sizeof(op);
	zassert_equal(ih264d_api_function(NULL, &ip, &op), IV_SUCCESS, "create 0x%x",
		      op.s_ivd_create_op_t.u4_error_code);

	dec = op.s_ivd_create_op_t.pv_handle;
	dec->pv_fxns = ih264d_api_function;
	dec->u4_size = sizeof(iv_obj_t);

	cores_ip.u4_size = sizeof(cores_ip);
	cores_ip.e_cmd = IVD_CMD_VIDEO_CTL;
	cores_ip.e_sub_cmd = (IVD_CONTROL_API_COMMAND_TYPE_T)IH264D_CMD_CTL_SET_NUM_CORES;
	cores_ip.u4_num_cores = 1;
	cores_op.u4_size = sizeof(cores_op);
	zassert_equal(ih264d_api_function(dec, &cores_ip, &cores_op), IV_SUCCESS);

	proc_ip.u4_size = sizeof(proc_ip);
	proc_ip.e_cmd = IVD_CMD_VIDEO_CTL;
	proc_ip.e_sub_cmd = (IVD_CONTROL_API_COMMAND_TYPE_T)IH264D_CMD_CTL_SET_PROCESSOR;
	proc_ip.u4_arch = ARCH_NA;
	proc_ip.u4_soc = SOC_GENERIC;
	proc_op.u4_size = sizeof(proc_op);
	zassert_equal(ih264d_api_function(dec, &proc_ip, &proc_op), IV_SUCCESS);

	dec_set_mode(IVD_DECODE_HEADER, width);

	/* NV12 output into a buffer owned by the test */
	out_buf = malloc(width * height * 3 / 2);
	zassert_not_null(out_buf);
	out_desc.u4_num_bufs = 2;
	out_desc.pu1_bufs[0] = out_buf;
	out_desc.pu1_bufs[1] = out_buf + width * height;
	out_desc.u4_min_out_buf_size[0] = width * height;
	out_desc.u4_min_out_buf_size[1] = width * height / 2;

	return dec_bytes;
}

/* One decode call; returns the bytes consumed */
static uint32_t dec_call(const uint8_t *data, size_t len, uint32_t ts, dec_picture_cb cb,
			 bool *output, IV_API_CALL_STATUS_T *status)
{
	ih264d_video_decode_ip_t ip = {0};
	ih264d_video_decode_op_t op = {0};
	ivd_video_decode_ip_t *dip = &ip.s_ivd_video_decode_ip_t;
	ivd_video_decode_op_t *dop = &op.s_ivd_video_decode_op_t;

	dip->u4_size = sizeof(ip);
	dip->e_cmd = IVD_CMD_VIDEO_DECODE;
	dip->u4_ts = ts;
	dip->pv_stream_buffer = (void *)data;
	dip->u4_num_Bytes = len;
	dip->s_out_buffer = out_desc;
	dop->u4_size = sizeof(op);

	*status = ih264d_api_function(dec, &ip, &op);
	*output = dop->u4_output_present;
	if (dop->u4_output_present && cb != NULL) {
		const iv_yuv_buf_t *b = &dop->s_disp_frm_buf;

		cb(dop->u4_ts, b->pv_y_buf, b->u4_y_strd, b->pv_u_buf, b->u4_u_strd, b->u4_y_wd,
		   b->u4_y_ht);
	}
	return dop->u4_num_bytes_consumed;
}

size_t dec_allocated(void)
{
	return dec_bytes;
}

void dec_header(const uint8_t *data, size_t len)
{
	IV_API_CALL_STATUS_T status;
	bool output;
	uint32_t used;

	used = dec_call(data, len, 0, NULL, &output, &status);
	zassert_equal(status, IV_SUCCESS, "header decode failed");
	zassert_equal(used, len, "header: %u of %zu bytes used", used, len);
	zassert_false(output);

	dec_set_mode(IVD_DECODE_FRAME, dec_width);
}

int dec_frame(const uint8_t *data, size_t len, uint32_t ts, dec_picture_cb cb)
{
	IV_API_CALL_STATUS_T status;
	int pictures = 0;
	bool output;

	while (len > 0) {
		uint32_t used = dec_call(data, len, ts, cb, &output, &status);

		zassert_equal(status, IV_SUCCESS, "decode of frame %u failed", ts);
		zassert_true(used > 0 && used <= len, "frame %u: %u bytes used", ts, used);
		pictures += output;
		data += used;
		len -= used;
	}
	return pictures;
}

int dec_flush(dec_picture_cb cb)
{
	ivd_ctl_flush_ip_t ip = {0};
	ivd_ctl_flush_op_t op = {0};
	IV_API_CALL_STATUS_T status;
	int pictures = 0;
	bool output;

	ip.u4_size = sizeof(ip);
	ip.e_cmd = IVD_CMD_VIDEO_CTL;
	ip.e_sub_cmd = IVD_CMD_CTL_FLUSH;
	op.u4_size = sizeof(op);
	zassert_equal(ih264d_api_function(dec, &ip, &op), IV_SUCCESS);

	do {
		(void)dec_call(NULL, 0, 0, cb, &output, &status);
		pictures += output;
	} while (output);

	return pictures;
}

void dec_destroy(void)
{
	ih264d_delete_ip_t ip = {0};
	ih264d_delete_op_t op = {0};

	ip.s_ivd_delete_ip_t.u4_size = sizeof(ip);
	ip.s_ivd_delete_ip_t.e_cmd = IVD_CMD_DELETE;
	op.s_ivd_delete_op_t.u4_size = sizeof(op);
	zassert_equal(ih264d_api_function(dec, &ip, &op), IV_SUCCESS);

	free(out_buf);
	out_buf = NULL;
	dec = NULL;
}

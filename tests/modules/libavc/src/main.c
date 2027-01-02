/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Integration test of libavc with Zephyr: encode a short synthetic QCIF NV12
 * sequence through the ive2 API and check the structure of the bitstream. With
 * the decoder enabled, also decode the stream frame by frame and compare every
 * picture with its source. This is not a functional test of libavc.
 */

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include <zephyr/kernel/obj_core.h>
#include <zephyr/ztest.h>

/* The encoder (iv2.h) and decoder (iv.h) headers define the same types
 * differently, so the decoder side lives in decode.c.
 */
#include <libavc/ih264_typedefs.h>
#include <libavc/iv2.h>
#include <libavc/ive2.h>
#include <libavc/ih264e.h>

#include "decode.h"

#define WIDTH   176
#define HEIGHT  144
#define FPS     15
#define BITRATE 128000
#define FRAMES  30
#define GOP     10

#define NAL_TYPE(b) ((b) & 0x1f)
#define NAL_SLICE   1
#define NAL_IDR     5
#define NAL_SPS     7
#define NAL_PPS     8

static uint8_t frame[WIDTH * HEIGHT * 3 / 2];
static uint8_t out[WIDTH * HEIGHT * 2];

static iv_mem_rec_t *mem_recs;
static uint32_t num_mem_recs;
static iv_obj_t *enc;

struct nal_count {
	int sps, pps, idr, slice, other;
};

static void count_nals(const uint8_t *p, size_t len, struct nal_count *c)
{
	for (size_t i = 0; i + 4 < len; i++) {
		if (p[i] != 0 || p[i + 1] != 0 || p[i + 2] != 1) {
			continue;
		}
		switch (NAL_TYPE(p[i + 3])) {
		case NAL_SPS:
			c->sps++;
			break;
		case NAL_PPS:
			c->pps++;
			break;
		case NAL_IDR:
			c->idr++;
			break;
		case NAL_SLICE:
			c->slice++;
			break;
		default:
			c->other++;
			break;
		}
		i += 3;
	}
}

/* Every ih264e control structure starts with u4_size, e_cmd, e_sub_cmd */
#define CTL(type, sub, ...)                                                                        \
	do {                                                                                       \
		ih264e_##type##_ip_t ip = {0};                                                     \
		ih264e_##type##_op_t op = {0};                                                     \
                                                                                                   \
		ip.s_ive_ip.u4_size = sizeof(ip);                                                  \
		ip.s_ive_ip.e_cmd = IVE_CMD_VIDEO_CTL;                                             \
		ip.s_ive_ip.e_sub_cmd = sub;                                                       \
		__VA_ARGS__;                                                                       \
		op.s_ive_op.u4_size = sizeof(op);                                                  \
		zassert_equal(ih264e_api_function(enc, &ip, &op), IV_SUCCESS, #sub " 0x%x",        \
			      op.s_ive_op.u4_error_code);                                          \
	} while (0)

static size_t encoder_create(void)
{
	ih264e_num_mem_rec_ip_t num_ip = {0};
	ih264e_num_mem_rec_op_t num_op = {0};
	ih264e_fill_mem_rec_ip_t fill_ip = {0};
	ih264e_fill_mem_rec_op_t fill_op = {0};
	ih264e_init_ip_t init_ip = {0};
	ih264e_init_op_t init_op = {0};
	size_t total = 0;

	num_ip.s_ive_ip.u4_size = sizeof(num_ip);
	num_ip.s_ive_ip.e_cmd = IV_CMD_GET_NUM_MEM_REC;
	num_op.s_ive_op.u4_size = sizeof(num_op);
	zassert_equal(ih264e_api_function(NULL, &num_ip, &num_op), IV_SUCCESS);
	num_mem_recs = num_op.s_ive_op.u4_num_mem_rec;

	mem_recs = calloc(num_mem_recs, sizeof(*mem_recs));
	zassert_not_null(mem_recs);
	for (uint32_t i = 0; i < num_mem_recs; i++) {
		mem_recs[i].u4_size = sizeof(iv_mem_rec_t);
	}

	fill_ip.s_ive_ip.u4_size = sizeof(fill_ip);
	fill_ip.s_ive_ip.e_cmd = IV_CMD_FILL_NUM_MEM_REC;
	fill_ip.s_ive_ip.ps_mem_rec = mem_recs;
	fill_ip.s_ive_ip.u4_num_mem_rec = num_mem_recs;
	fill_ip.s_ive_ip.u4_max_wd = WIDTH;
	fill_ip.s_ive_ip.u4_max_ht = HEIGHT;
	fill_ip.s_ive_ip.u4_max_level = 40;
	fill_ip.s_ive_ip.e_color_format = IV_YUV_420SP_UV;
	fill_ip.s_ive_ip.u4_max_ref_cnt = 1;
	fill_ip.s_ive_ip.u4_max_reorder_cnt = 0;
	fill_ip.s_ive_ip.u4_max_srch_rng_x = 256;
	fill_ip.s_ive_ip.u4_max_srch_rng_y = 256;
	fill_op.s_ive_op.u4_size = sizeof(fill_op);
	zassert_equal(ih264e_api_function(NULL, &fill_ip, &fill_op), IV_SUCCESS, "0x%x",
		      fill_op.s_ive_op.u4_error_code);

	for (uint32_t i = 0; i < num_mem_recs; i++) {
		uint32_t align = MAX(mem_recs[i].u4_mem_alignment, sizeof(void *));
		size_t size = ROUND_UP(mem_recs[i].u4_mem_size, align);

		mem_recs[i].pv_base = aligned_alloc(align, size);
		zassert_not_null(mem_recs[i].pv_base, "record %u: %u bytes", i,
				 mem_recs[i].u4_mem_size);
		total += mem_recs[i].u4_mem_size;
	}

	enc = mem_recs[0].pv_base;
	enc->u4_size = sizeof(iv_obj_t);
	enc->pv_fxns = ih264e_api_function;

	init_ip.s_ive_ip.u4_size = sizeof(init_ip);
	init_ip.s_ive_ip.e_cmd = IV_CMD_INIT;
	init_ip.s_ive_ip.u4_num_mem_rec = num_mem_recs;
	init_ip.s_ive_ip.ps_mem_rec = mem_recs;
	init_ip.s_ive_ip.u4_max_wd = WIDTH;
	init_ip.s_ive_ip.u4_max_ht = HEIGHT;
	init_ip.s_ive_ip.u4_max_ref_cnt = 1;
	init_ip.s_ive_ip.u4_max_reorder_cnt = 0;
	init_ip.s_ive_ip.u4_max_level = 40;
	init_ip.s_ive_ip.e_inp_color_fmt = IV_YUV_420SP_UV;
	init_ip.s_ive_ip.u4_enable_recon = 0;
	init_ip.s_ive_ip.e_recon_color_fmt = IV_YUV_420P;
	init_ip.s_ive_ip.e_rc_mode = IVE_RC_CBR_NON_LOW_DELAY;
	init_ip.s_ive_ip.u4_max_framerate = FPS * 1000; /* ticks */
	init_ip.s_ive_ip.u4_max_bitrate = BITRATE * 2;
	init_ip.s_ive_ip.u4_num_bframes = 0;
	init_ip.s_ive_ip.e_content_type = IV_PROGRESSIVE;
	init_ip.s_ive_ip.u4_max_srch_rng_x = 256;
	init_ip.s_ive_ip.u4_max_srch_rng_y = 256;
	init_ip.s_ive_ip.e_slice_mode = IVE_SLICE_MODE_NONE;
	init_ip.s_ive_ip.u4_slice_param = 0;
	init_ip.s_ive_ip.e_arch = ARCH_NA;
	init_ip.s_ive_ip.e_soc = SOC_GENERIC;
	init_op.s_ive_op.u4_size = sizeof(init_op);
	zassert_equal(ih264e_api_function(enc, &init_ip, &init_op), IV_SUCCESS, "0x%x",
		      init_op.s_ive_op.u4_error_code);

	CTL(ctl_set_num_cores, IVE_CMD_CTL_SET_NUM_CORES, ip.s_ive_ip.u4_num_cores = 1);
	CTL(ctl_set_dimensions, IVE_CMD_CTL_SET_DIMENSIONS, ip.s_ive_ip.u4_wd = WIDTH;
	    ip.s_ive_ip.u4_ht = HEIGHT);
	CTL(ctl_set_frame_rate, IVE_CMD_CTL_SET_FRAMERATE, ip.s_ive_ip.u4_src_frame_rate = FPS;
	    ip.s_ive_ip.u4_tgt_frame_rate = FPS);
	CTL(ctl_set_ipe_params, IVE_CMD_CTL_SET_IPE_PARAMS, ip.s_ive_ip.u4_enable_intra_4x4 = 1;
	    ip.s_ive_ip.u4_enc_speed_preset = IVE_FASTEST);
	CTL(ctl_set_bitrate, IVE_CMD_CTL_SET_BITRATE, ip.s_ive_ip.u4_target_bitrate = BITRATE);
	CTL(ctl_set_qp, IVE_CMD_CTL_SET_QP, ip.s_ive_ip.u4_i_qp = 28; ip.s_ive_ip.u4_p_qp = 28;
	    ip.s_ive_ip.u4_b_qp = 28; ip.s_ive_ip.u4_i_qp_min = 10; ip.s_ive_ip.u4_i_qp_max = 51;
	    ip.s_ive_ip.u4_p_qp_min = 10; ip.s_ive_ip.u4_p_qp_max = 51;
	    ip.s_ive_ip.u4_b_qp_min = 10; ip.s_ive_ip.u4_b_qp_max = 51);
	CTL(ctl_set_vbv_params, IVE_CMD_CTL_SET_VBV_PARAMS, ip.s_ive_ip.u4_vbv_buffer_delay = 1000);
	CTL(ctl_set_me_params, IVE_CMD_CTL_SET_ME_PARAMS, ip.s_ive_ip.u4_me_speed_preset = 100;
	    ip.s_ive_ip.u4_enable_hpel = 1; ip.s_ive_ip.u4_enable_qpel = 1;
	    ip.s_ive_ip.u4_srch_rng_x = 16; ip.s_ive_ip.u4_srch_rng_y = 16);
	CTL(ctl_set_gop_params, IVE_CMD_CTL_SET_GOP_PARAMS, ip.s_ive_ip.u4_i_frm_interval = GOP;
	    ip.s_ive_ip.u4_idr_frm_interval = GOP);
	CTL(ctl_set_profile_params, IVE_CMD_CTL_SET_PROFILE_PARAMS,
	    ip.s_ive_ip.e_profile = IV_PROFILE_BASE;
	    ip.s_ive_ip.u4_entropy_coding_mode = 0);

	return total;
}

static void encoder_destroy(void)
{
	/* Destroys the mutexes libavc created */
	ih264e_retrieve_mem_rec_ip_t ip = {0};
	ih264e_retrieve_mem_rec_op_t op = {0};

	ip.s_ive_ip.u4_size = sizeof(ip);
	ip.s_ive_ip.e_cmd = IV_CMD_RETRIEVE_MEMREC;
	ip.s_ive_ip.ps_mem_rec = mem_recs;
	op.s_ive_op.u4_size = sizeof(op);
	zassert_equal(ih264e_api_function(enc, &ip, &op), IV_SUCCESS);

	for (uint32_t i = 0; i < num_mem_recs; i++) {
		free(mem_recs[i].pv_base);
	}
	free(mem_recs);
	mem_recs = NULL;
	enc = NULL;
}

/* Encode one call; in header mode inp is NULL */
static size_t encode(const uint8_t *inp, uint32_t ts, bool is_last)
{
	ih264e_video_encode_ip_t ip = {0};
	ih264e_video_encode_op_t op = {0};
	iv_raw_buf_t *in = &ip.s_ive_ip.s_inp_buf;

	ip.s_ive_ip.u4_size = sizeof(ip);
	ip.s_ive_ip.e_cmd = IVE_CMD_VIDEO_ENCODE;
	ip.s_ive_ip.s_out_buf.pv_buf = out;
	ip.s_ive_ip.s_out_buf.u4_bufsize = sizeof(out);
	ip.s_ive_ip.u4_timestamp_low = ts;
	ip.s_ive_ip.u4_is_last = is_last;
	in->u4_size = sizeof(*in);
	in->e_color_fmt = IV_YUV_420SP_UV;
	if (inp != NULL) {
		in->apv_bufs[0] = (void *)inp;
		in->apv_bufs[1] = (void *)(inp + WIDTH * HEIGHT);
		in->au4_wd[0] = WIDTH;
		in->au4_ht[0] = HEIGHT;
		in->au4_strd[0] = WIDTH;
		in->au4_wd[1] = WIDTH;
		in->au4_ht[1] = HEIGHT / 2;
		in->au4_strd[1] = WIDTH;
	}
	op.s_ive_op.u4_size = sizeof(op);
	zassert_equal(ih264e_api_function(enc, &ip, &op), IV_SUCCESS, "encoding failed: 0x%x",
		      op.s_ive_op.u4_error_code);

	return op.s_ive_op.output_present ? op.s_ive_op.s_out_buf.u4_bytes : 0;
}

static void fill_frame(uint8_t *dst, int n)
{
	for (int j = 0; j < HEIGHT; j++) {
		for (int i = 0; i < WIDTH; i++) {
			dst[j * WIDTH + i] = (uint8_t)(i + j + 2 * n);
		}
	}
	for (int i = 0; i < WIDTH * HEIGHT / 2; i += 2) {
		dst[WIDTH * HEIGHT + i] = 128 + n;
		dst[WIDTH * HEIGHT + i + 1] = 128 - n;
	}
}

static int count_object(struct k_obj_core *obj_core, void *data)
{
	ARG_UNUSED(obj_core);
	(*(int *)data)++;
	return 0;
}

/*
 * Mutexes and condition variables registered with the kernel. libavc keeps its
 * own in the memory it was given, so they must be gone once it's destroyed.
 */
static int kernel_objects(void)
{
	int n = 0;

	k_obj_type_walk_locked(k_obj_type_find(K_OBJ_TYPE_MUTEX_ID), count_object, &n);
	k_obj_type_walk_locked(k_obj_type_find(K_OBJ_TYPE_CONDVAR_ID), count_object, &n);
	return n;
}

ZTEST(libavc, test_encode)
{
	struct nal_count hdr = {0}, c = {0};
	size_t mem, len, bytes = 0;
	int idr_frames = 0;
	int objs_start, objs_created, objs_peak;

	objs_start = kernel_objects();
	mem = encoder_create();
	objs_created = kernel_objects();

	CTL(ctl_set_enc_mode, IVE_CMD_CTL_SET_ENC_MODE,
	    ip.s_ive_ip.e_enc_mode = IVE_ENC_MODE_HEADER);
	len = encode(NULL, 0, false);
	count_nals(out, len, &hdr);
	zassert_true(hdr.sps == 1 && hdr.pps == 1 && hdr.idr + hdr.slice == 0,
		     "header: sps %d pps %d slices %d", hdr.sps, hdr.pps, hdr.idr + hdr.slice);

	CTL(ctl_set_enc_mode, IVE_CMD_CTL_SET_ENC_MODE,
	    ip.s_ive_ip.e_enc_mode = IVE_ENC_MODE_PICTURE);
	for (int n = 0; n < FRAMES; n++) {
		struct nal_count f = {0};

		fill_frame(frame, n);
		len = encode(frame, n * 1000 / FPS, false);
		zassert_true(len > 0, "frame %d: no output", n);
		count_nals(out, len, &f);
		zassert_equal(f.idr + f.slice, 1, "frame %d: %d slices", n, f.idr + f.slice);
		idr_frames += f.idr;
		c.sps += f.sps;
		c.pps += f.pps;
		c.idr += f.idr;
		c.slice += f.slice;
		c.other += f.other;
		bytes += len;
		if (n == 0) {
			zassert_equal(f.idr, 1, "first frame not IDR");
		}
	}

	objs_peak = kernel_objects();
	encoder_destroy();

	size_t unused = 0;

	(void)k_thread_stack_space_get(k_current_get(), &unused);
	TC_PRINT("stack used %zu of %u bytes\n", (size_t)CONFIG_ZTEST_STACK_SIZE - unused,
		 CONFIG_ZTEST_STACK_SIZE);
	TC_PRINT("memory requested %zu bytes; %d frames: %zu bytes, %d IDR, sps %d pps %d "
		 "slice %d other %d\n",
		 mem, FRAMES, bytes, idr_frames, c.sps, c.pps, c.slice, c.other);

	TC_PRINT("encoder kernel objects: %d after creation, %d after encoding\n",
		 objs_created - objs_start, objs_peak - objs_start);

	zassert_equal(kernel_objects(), objs_start, "kernel objects leaked");
	zassert_equal(idr_frames, FRAMES / GOP, "one IDR per GOP expected");
	zassert_true(bytes < (size_t)BITRATE / 8 * FRAMES / FPS * 4, "stream too large");
}

#ifdef CONFIG_LIBAVC_DECODER

/* Lowest acceptable PSNR of any decoded picture, in dB */
#define MIN_PSNR 35.0

static struct {
	int pictures;
	uint64_t sse_y, sse_uv;
	double min_psnr_y;
} rt;

static double psnr(uint64_t sse, size_t samples)
{
	if (sse == 0) {
		return 99.0;
	}
	return 10.0 * log10(255.0 * 255.0 * (double)samples / (double)sse);
}

/* Compares every decoded picture with its regenerated source */
static void on_picture(uint32_t ts, const uint8_t *y, uint32_t y_stride, const uint8_t *uv,
		       uint32_t uv_stride, uint32_t width, uint32_t height)
{
	static uint8_t ref[WIDTH * HEIGHT * 3 / 2];
	uint64_t sse_y = 0, sse_uv = 0;

	zassert_equal(width, WIDTH);
	zassert_equal(height, HEIGHT);
	/* No B-frames, so display order is decoding order */
	zassert_equal(ts, rt.pictures, "picture %d has timestamp %u", rt.pictures, ts);

	fill_frame(ref, ts);
	for (int j = 0; j < HEIGHT; j++) {
		for (int i = 0; i < WIDTH; i++) {
			int d = y[j * y_stride + i] - ref[j * WIDTH + i];

			sse_y += d * d;
		}
	}
	for (int j = 0; j < HEIGHT / 2; j++) {
		for (int i = 0; i < WIDTH; i++) {
			int d = uv[j * uv_stride + i] - ref[WIDTH * HEIGHT + j * WIDTH + i];

			sse_uv += d * d;
		}
	}

	rt.min_psnr_y = MIN(rt.min_psnr_y, psnr(sse_y, WIDTH * HEIGHT));
	rt.sse_y += sse_y;
	rt.sse_uv += sse_uv;
	rt.pictures++;
}

ZTEST(libavc, test_roundtrip)
{
	int objs_start, objs_enc, objs_dec, objs_peak, objs_end;
	size_t enc_mem, dec_mem, dec_total, len, bytes = 0;
	double psnr_y, psnr_uv;

	rt.pictures = 0;
	rt.sse_y = 0;
	rt.sse_uv = 0;
	rt.min_psnr_y = 99.0;

	objs_start = kernel_objects();
	enc_mem = encoder_create();
	objs_enc = kernel_objects();
	dec_mem = dec_create(WIDTH, HEIGHT);
	objs_dec = kernel_objects();

	CTL(ctl_set_enc_mode, IVE_CMD_CTL_SET_ENC_MODE,
	    ip.s_ive_ip.e_enc_mode = IVE_ENC_MODE_HEADER);
	len = encode(NULL, 0, false);
	dec_header(out, len);

	CTL(ctl_set_enc_mode, IVE_CMD_CTL_SET_ENC_MODE,
	    ip.s_ive_ip.e_enc_mode = IVE_ENC_MODE_PICTURE);
	for (int n = 0; n < FRAMES; n++) {
		fill_frame(frame, n);
		len = encode(frame, n * 1000 / FPS, false);
		zassert_true(len > 0, "frame %d: no output", n);
		bytes += len;
		(void)dec_frame(out, len, n, on_picture);
	}
	(void)dec_flush(on_picture);
	objs_peak = kernel_objects();
	dec_total = dec_allocated();

	dec_destroy();
	encoder_destroy();
	objs_end = kernel_objects();

	psnr_y = psnr(rt.sse_y, (size_t)WIDTH * HEIGHT * rt.pictures);
	psnr_uv = psnr(rt.sse_uv, (size_t)WIDTH * HEIGHT / 2 * rt.pictures);
	TC_PRINT("encoder %zu bytes; decoder %zu bytes when created, %zu in total\n", enc_mem,
		 dec_mem, dec_total);
	TC_PRINT("kernel objects: %d after creating the encoder, %d with the decoder, %d at peak\n",
		 objs_enc - objs_start, objs_dec - objs_start, objs_peak - objs_start);
	TC_PRINT("%d of %d pictures, %zu bytes; PSNR Y %d.%02d dB (min %d.%02d), UV %d.%02d dB\n",
		 rt.pictures, FRAMES, bytes, (int)psnr_y, (int)(psnr_y * 100) % 100,
		 (int)rt.min_psnr_y, (int)(rt.min_psnr_y * 100) % 100, (int)psnr_uv,
		 (int)(psnr_uv * 100) % 100);

	zassert_equal(rt.pictures, FRAMES, "%d of %d pictures decoded", rt.pictures, FRAMES);
	zassert_true(rt.min_psnr_y >= MIN_PSNR, "lowest luma PSNR too low");
	zassert_true(psnr_uv >= MIN_PSNR, "chroma PSNR too low");
	zassert_equal(objs_end, objs_start, "kernel objects leaked");
}

#else

ZTEST(libavc, test_roundtrip)
{
	ztest_test_skip();
}

#endif /* CONFIG_LIBAVC_DECODER */

ZTEST_SUITE(libavc, NULL, NULL, NULL, NULL, NULL);

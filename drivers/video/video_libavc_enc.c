/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Software H.264 encoder based on libavc (https://github.com/ittiam-systems/libavc), exposed
 * as a memory-to-memory video device. Frames are encoded synchronously from video_enqueue(),
 * once both an input and an output buffer are queued. libavc reads YUV420, NV12 and UYVY
 * directly, so these input buffers are not copied; YUYV is byte-swapped to UYVY first.
 */

#define DT_DRV_COMPAT zephyr_video_libavc_enc

#include <errno.h>
#include <stddef.h>
#include <string.h>

#include <libavc/ih264_typedefs.h>
#include <libavc/iv2.h>
#include <libavc/ive2.h>
#include <libavc/ih264e.h>

#include <zephyr/device.h>
#include <zephyr/drivers/video.h>
#include <zephyr/video/controls.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>
#include <zephyr/video/video.h>

#include "video_common.h"
#include "video_libavc_mem.h"
#include "video_sw_m2m.h"

LOG_MODULE_REGISTER(video_libavc_enc, CONFIG_VIDEO_LOG_LEVEL);

#define DEFAULT_WIDTH    320
#define DEFAULT_HEIGHT   240
#define DEFAULT_FPS      30
#define DEFAULT_GOP_SIZE 30
#define DEFAULT_BITRATE  2000000
#define DEFAULT_QP       28
#define MAX_BITRATE      240000000
#define MAX_SEARCH_RANGE 256
#define SEARCH_RANGE     16
#define MAX_HEADER_SIZE  128

#define NAL_TYPE(b) ((b) & 0x1f)
#define NAL_SPS     7

/* level_idc of each video_h264_level value supported by libavc, 1.0 to 5.1 */
static const uint8_t level_idc[] = {10, 9, 11, 12, 13, 20, 21, 22, 30, 31, 32, 40, 41, 42, 50, 51};

enum libavc_enc_ctrl_idx {
	LIBAVC_CTRL_GOP_SIZE,
	LIBAVC_CTRL_BITRATE_MODE,
	LIBAVC_CTRL_BITRATE,
	LIBAVC_CTRL_FRAME_RC_ENABLE,
	LIBAVC_CTRL_HEADER_MODE,
	LIBAVC_CTRL_FORCE_KEY_FRAME,
	LIBAVC_CTRL_I_FRAME_QP,
	LIBAVC_CTRL_P_FRAME_QP,
	LIBAVC_CTRL_MIN_QP,
	LIBAVC_CTRL_MAX_QP,
	LIBAVC_CTRL_LEVEL,
	LIBAVC_CTRL_PROFILE,
	LIBAVC_CTRL_PREPEND_SPSPPS,
	LIBAVC_CTRL_COUNT,
};

struct libavc_enc_data {
	/* Must be first, see video_sw_m2m.h */
	struct video_sw_m2m m2m;
	struct video_ctrl ctrls[LIBAVC_CTRL_COUNT];
	iv_obj_t *enc;
	iv_mem_rec_t *mem_recs;
	uint32_t num_mem_recs;
	/* UYVY copy of YUYV input frames */
	uint8_t *uyvy;
	/* Latest SPS and PPS, for VIDEO_CID_CODEC_PREPEND_SPSPPS_TO_IDR */
	uint8_t header[MAX_HEADER_SIZE];
	size_t header_len;
	bool started;
};

BUILD_ASSERT(offsetof(struct libavc_enc_data, m2m) == 0);

#define LIBAVC_ENC_FORMAT_CAP(fmt)                                                                 \
	{                                                                                          \
		.pixelformat = fmt,                                                                \
		.width_min = 16,                                                                   \
		.width_max = 1920,                                                                 \
		.height_min = 16,                                                                  \
		.height_max = 1088,                                                                \
		.width_step = 16,                                                                  \
		.height_step = 16,                                                                 \
	}

static const struct video_format_cap in_fmts[] = {
	LIBAVC_ENC_FORMAT_CAP(VIDEO_PIX_FMT_YUV420),
	LIBAVC_ENC_FORMAT_CAP(VIDEO_PIX_FMT_NV12),
	LIBAVC_ENC_FORMAT_CAP(VIDEO_PIX_FMT_UYVY),
	LIBAVC_ENC_FORMAT_CAP(VIDEO_PIX_FMT_YUYV),
	{0},
};

static const struct video_format_cap out_fmts[] = {
	LIBAVC_ENC_FORMAT_CAP(VIDEO_PIX_FMT_H264),
	{0},
};

static IV_COLOR_FORMAT_T libavc_enc_color_fmt(uint32_t pixelformat)
{
	switch (pixelformat) {
	case VIDEO_PIX_FMT_YUV420:
		return IV_YUV_420P;
	case VIDEO_PIX_FMT_UYVY:
	case VIDEO_PIX_FMT_YUYV:
		/* libavc's interleaved 4:2:2 is UYVY */
		return IV_YUV_422ILE;
	default:
		return IV_YUV_420SP_UV;
	}
}

/* Upper bound of an encoded frame: a raw (I_PCM) macroblock plus headers */
static uint32_t libavc_enc_max_size(const struct video_format *fmt)
{
	uint32_t mbs = DIV_ROUND_UP(fmt->width, 16) * DIV_ROUND_UP(fmt->height, 16);

	return mbs * 400 + 1024;
}

/* Called by the m2m helper with the lock held, once the format matched the caps */
static int libavc_enc_set_fmt(const struct device *dev, struct video_format *fmt)
{
	struct libavc_enc_data *data = dev->data;

	if (data->started) {
		return -EBUSY;
	}

	if (fmt->type == VIDEO_BUF_TYPE_INPUT) {
		if (fmt->pixelformat == VIDEO_PIX_FMT_YUYV ||
		    fmt->pixelformat == VIDEO_PIX_FMT_UYVY) {
			fmt->pitch = fmt->width * 2;
			fmt->size = fmt->pitch * fmt->height;
		} else {
			fmt->pitch = fmt->width;
			fmt->size = fmt->width * fmt->height * 3 / 2;
		}
	} else {
		fmt->pitch = 0;
		fmt->size = libavc_enc_max_size(fmt);
	}

	return 0;
}

static void libavc_enc_release(struct libavc_enc_data *data)
{
	if (data->enc != NULL) {
		/* Destroys the mutexes libavc created; needed before freeing its memory */
		ih264e_retrieve_mem_rec_ip_t ip = {0};
		ih264e_retrieve_mem_rec_op_t op = {0};

		ip.s_ive_ip.u4_size = sizeof(ip);
		ip.s_ive_ip.e_cmd = IV_CMD_RETRIEVE_MEMREC;
		ip.s_ive_ip.ps_mem_rec = data->mem_recs;
		op.s_ive_op.u4_size = sizeof(op);
		if (ih264e_api_function(data->enc, &ip, &op) != IV_SUCCESS) {
			LOG_WRN("Retrieving memory records failed: 0x%x",
				op.s_ive_op.u4_error_code);
		}
	}

	if (data->mem_recs != NULL) {
		for (uint32_t i = 0; i < data->num_mem_recs; i++) {
			video_libavc_mem_free(data->mem_recs[i].pv_base);
		}
		video_libavc_mem_free(data->mem_recs);
	}
	data->mem_recs = NULL;
	data->num_mem_recs = 0;
	data->enc = NULL;
	video_libavc_mem_free(data->uyvy);
	data->uyvy = NULL;
	data->started = false;
}

/*
 * Every ih264e control structure starts with u4_size, e_cmd and e_sub_cmd. Each call queues
 * one configuration set until the next frame, see CONFIG_LIBAVC_ENC_MAX_CONFIG_SETS.
 */
#define LIBAVC_CTL(enc, type, sub, ...)                                                            \
	({                                                                                         \
		ih264e_##type##_ip_t ip = {0};                                                     \
		ih264e_##type##_op_t op = {0};                                                     \
		int _ret = 0;                                                                      \
                                                                                                   \
		ip.s_ive_ip.u4_size = sizeof(ip);                                                  \
		ip.s_ive_ip.e_cmd = IVE_CMD_VIDEO_CTL;                                             \
		ip.s_ive_ip.e_sub_cmd = sub;                                                       \
		/* Apply to the next encoded frame, whatever its timestamp */                      \
		ip.s_ive_ip.u4_timestamp_low = UINT32_MAX;                                         \
		ip.s_ive_ip.u4_timestamp_high = UINT32_MAX;                                        \
		__VA_ARGS__;                                                                       \
		op.s_ive_op.u4_size = sizeof(op);                                                  \
		if (ih264e_api_function(enc, &ip, &op) != IV_SUCCESS) {                            \
			LOG_ERR(#sub " failed: 0x%x", op.s_ive_op.u4_error_code);                  \
			_ret = -EIO;                                                               \
		}                                                                                  \
		_ret;                                                                              \
	})

static IVE_RC_MODE_T libavc_enc_rc_mode(const struct libavc_enc_data *data)
{
	if (!data->ctrls[LIBAVC_CTRL_FRAME_RC_ENABLE].val) {
		return IVE_RC_NONE;
	}

	return data->ctrls[LIBAVC_CTRL_BITRATE_MODE].val == VIDEO_CODEC_BITRATE_MODE_CBR
		       ? IVE_RC_CBR_NON_LOW_DELAY
		       : IVE_RC_STORAGE;
}

static int libavc_enc_apply_bitrate(struct libavc_enc_data *data)
{
	return LIBAVC_CTL(data->enc, ctl_set_bitrate, IVE_CMD_CTL_SET_BITRATE,
			  ip.s_ive_ip.u4_target_bitrate = data->ctrls[LIBAVC_CTRL_BITRATE].val);
}

static int libavc_enc_apply_qp(struct libavc_enc_data *data)
{
	uint32_t i_qp = data->ctrls[LIBAVC_CTRL_I_FRAME_QP].val;
	uint32_t p_qp = data->ctrls[LIBAVC_CTRL_P_FRAME_QP].val;
	uint32_t min_qp = data->ctrls[LIBAVC_CTRL_MIN_QP].val;
	uint32_t max_qp = data->ctrls[LIBAVC_CTRL_MAX_QP].val;

	return LIBAVC_CTL(data->enc, ctl_set_qp, IVE_CMD_CTL_SET_QP, ip.s_ive_ip.u4_i_qp = i_qp;
			  ip.s_ive_ip.u4_p_qp = p_qp; ip.s_ive_ip.u4_b_qp = p_qp;
			  ip.s_ive_ip.u4_i_qp_min = min_qp; ip.s_ive_ip.u4_i_qp_max = max_qp;
			  ip.s_ive_ip.u4_p_qp_min = min_qp; ip.s_ive_ip.u4_p_qp_max = max_qp;
			  ip.s_ive_ip.u4_b_qp_min = min_qp; ip.s_ive_ip.u4_b_qp_max = max_qp);
}

static int libavc_enc_apply_gop(struct libavc_enc_data *data)
{
	/* GOP size 0: only the first frame is an IDR frame */
	uint32_t gop = data->ctrls[LIBAVC_CTRL_GOP_SIZE].val;

	if (gop == 0) {
		gop = INT32_MAX;
	}

	return LIBAVC_CTL(data->enc, ctl_set_gop_params, IVE_CMD_CTL_SET_GOP_PARAMS,
			  ip.s_ive_ip.u4_i_frm_interval = gop;
			  ip.s_ive_ip.u4_idr_frm_interval = gop);
}

static int libavc_enc_force_idr(struct libavc_enc_data *data)
{
	return LIBAVC_CTL(data->enc, ctl_set_frame_type, IVE_CMD_CTL_SET_FRAMETYPE,
			  ip.s_ive_ip.e_frame_type = IV_IDR_FRAME);
}

/* Ask libavc for its memory records and allocate them */
static int libavc_enc_alloc(struct libavc_enc_data *data, IV_COLOR_FORMAT_T color_fmt)
{
	ih264e_num_mem_rec_ip_t num_ip = {0};
	ih264e_num_mem_rec_op_t num_op = {0};
	ih264e_fill_mem_rec_ip_t fill_ip = {0};
	ih264e_fill_mem_rec_op_t fill_op = {0};
	size_t total = 0;

	num_ip.s_ive_ip.u4_size = sizeof(num_ip);
	num_ip.s_ive_ip.e_cmd = IV_CMD_GET_NUM_MEM_REC;
	num_op.s_ive_op.u4_size = sizeof(num_op);
	if (ih264e_api_function(NULL, &num_ip, &num_op) != IV_SUCCESS) {
		return -EIO;
	}

	data->num_mem_recs = num_op.s_ive_op.u4_num_mem_rec;
	data->mem_recs = video_libavc_mem_alloc(sizeof(void *),
						data->num_mem_recs * sizeof(*data->mem_recs));
	if (data->mem_recs == NULL) {
		return -ENOMEM;
	}
	memset(data->mem_recs, 0, data->num_mem_recs * sizeof(*data->mem_recs));
	for (uint32_t i = 0; i < data->num_mem_recs; i++) {
		data->mem_recs[i].u4_size = sizeof(iv_mem_rec_t);
	}

	fill_ip.s_ive_ip.u4_size = sizeof(fill_ip);
	fill_ip.s_ive_ip.e_cmd = IV_CMD_FILL_NUM_MEM_REC;
	fill_ip.s_ive_ip.ps_mem_rec = data->mem_recs;
	fill_ip.s_ive_ip.u4_num_mem_rec = data->num_mem_recs;
	fill_ip.s_ive_ip.u4_max_wd = data->m2m.out_fmt.width;
	fill_ip.s_ive_ip.u4_max_ht = data->m2m.out_fmt.height;
	fill_ip.s_ive_ip.u4_max_level = level_idc[data->ctrls[LIBAVC_CTRL_LEVEL].val];
	fill_ip.s_ive_ip.e_color_format = color_fmt;
	fill_ip.s_ive_ip.u4_max_ref_cnt = 1;
	fill_ip.s_ive_ip.u4_max_reorder_cnt = 0;
	fill_ip.s_ive_ip.u4_max_srch_rng_x = MAX_SEARCH_RANGE;
	fill_ip.s_ive_ip.u4_max_srch_rng_y = MAX_SEARCH_RANGE;
	fill_op.s_ive_op.u4_size = sizeof(fill_op);
	if (ih264e_api_function(NULL, &fill_ip, &fill_op) != IV_SUCCESS) {
		LOG_ERR("Filling memory records failed: 0x%x", fill_op.s_ive_op.u4_error_code);
		return -EIO;
	}

	for (uint32_t i = 0; i < data->num_mem_recs; i++) {
		iv_mem_rec_t *rec = &data->mem_recs[i];
		size_t align = MAX(rec->u4_mem_alignment, sizeof(void *));

		rec->pv_base = video_libavc_mem_alloc(align, rec->u4_mem_size);
		if (rec->pv_base == NULL) {
			LOG_ERR("Out of memory allocating %u bytes", rec->u4_mem_size);
			return -ENOMEM;
		}
		total += rec->u4_mem_size;
	}

	LOG_DBG("Encoder memory: %u records, %zu bytes", data->num_mem_recs, total);

	return 0;
}

static int libavc_enc_create(struct libavc_enc_data *data)
{
	IV_COLOR_FORMAT_T color_fmt = libavc_enc_color_fmt(data->m2m.in_fmt.pixelformat);
	uint32_t fps = MAX(data->m2m.frmival.denominator / data->m2m.frmival.numerator, 1);
	struct video_ctrl *c = data->ctrls;
	bool main_profile = c[LIBAVC_CTRL_PROFILE].val == VIDEO_H264_PROFILE_MAIN;
	ih264e_init_ip_t init_ip = {0};
	ih264e_init_op_t init_op = {0};
	iv_obj_t *enc;
	int ret;

	ret = libavc_enc_alloc(data, color_fmt);
	if (ret < 0) {
		return ret;
	}

	enc = data->mem_recs[0].pv_base;
	enc->u4_size = sizeof(iv_obj_t);
	enc->pv_fxns = ih264e_api_function;

	init_ip.s_ive_ip.u4_size = sizeof(init_ip);
	init_ip.s_ive_ip.e_cmd = IV_CMD_INIT;
	init_ip.s_ive_ip.u4_num_mem_rec = data->num_mem_recs;
	init_ip.s_ive_ip.ps_mem_rec = data->mem_recs;
	init_ip.s_ive_ip.u4_max_wd = data->m2m.out_fmt.width;
	init_ip.s_ive_ip.u4_max_ht = data->m2m.out_fmt.height;
	init_ip.s_ive_ip.u4_max_ref_cnt = 1;
	init_ip.s_ive_ip.u4_max_reorder_cnt = 0;
	init_ip.s_ive_ip.u4_max_level = level_idc[c[LIBAVC_CTRL_LEVEL].val];
	init_ip.s_ive_ip.e_inp_color_fmt = color_fmt;
	init_ip.s_ive_ip.u4_enable_recon = 0;
	init_ip.s_ive_ip.e_recon_color_fmt = IV_YUV_420P;
	init_ip.s_ive_ip.e_rc_mode = libavc_enc_rc_mode(data);
	init_ip.s_ive_ip.u4_max_framerate = fps * 1000; /* in ticks of 1/1000 s */
	init_ip.s_ive_ip.u4_max_bitrate =
		MIN((uint64_t)c[LIBAVC_CTRL_BITRATE].val * 2, MAX_BITRATE);
	init_ip.s_ive_ip.u4_num_bframes = 0;
	init_ip.s_ive_ip.e_content_type = IV_PROGRESSIVE;
	init_ip.s_ive_ip.u4_max_srch_rng_x = MAX_SEARCH_RANGE;
	init_ip.s_ive_ip.u4_max_srch_rng_y = MAX_SEARCH_RANGE;
	init_ip.s_ive_ip.e_slice_mode = IVE_SLICE_MODE_NONE;
	init_ip.s_ive_ip.e_arch = ARCH_NA;
	init_ip.s_ive_ip.e_soc = SOC_GENERIC;
	init_op.s_ive_op.u4_size = sizeof(init_op);
	if (ih264e_api_function(enc, &init_ip, &init_op) != IV_SUCCESS) {
		LOG_ERR("Encoder initialization failed: 0x%x", init_op.s_ive_op.u4_error_code);
		return -EIO;
	}
	data->enc = enc;

	if (data->m2m.in_fmt.pixelformat == VIDEO_PIX_FMT_YUYV) {
		size_t size = data->m2m.in_fmt.width * data->m2m.in_fmt.height * 2;

		data->uyvy = video_libavc_mem_alloc(sizeof(void *), size);
		if (data->uyvy == NULL) {
			return -ENOMEM;
		}
	}

	ret = LIBAVC_CTL(data->enc, ctl_set_num_cores, IVE_CMD_CTL_SET_NUM_CORES,
			 ip.s_ive_ip.u4_num_cores = 1);
	if (ret != 0) {
		return ret;
	}

	ret = LIBAVC_CTL(data->enc, ctl_set_dimensions, IVE_CMD_CTL_SET_DIMENSIONS,
			 ip.s_ive_ip.u4_wd = data->m2m.out_fmt.width;
			 ip.s_ive_ip.u4_ht = data->m2m.out_fmt.height);
	if (ret != 0) {
		return ret;
	}

	ret = LIBAVC_CTL(data->enc, ctl_set_frame_rate, IVE_CMD_CTL_SET_FRAMERATE,
			 ip.s_ive_ip.u4_src_frame_rate = fps;
			 ip.s_ive_ip.u4_tgt_frame_rate = fps);
	if (ret != 0) {
		return ret;
	}

	ret = LIBAVC_CTL(data->enc, ctl_set_ipe_params, IVE_CMD_CTL_SET_IPE_PARAMS,
			 ip.s_ive_ip.u4_enable_intra_4x4 = 1;
			 ip.s_ive_ip.u4_enc_speed_preset = IVE_FASTEST);
	if (ret != 0) {
		return ret;
	}

	ret = libavc_enc_apply_bitrate(data);
	if (ret != 0) {
		return ret;
	}

	ret = libavc_enc_apply_qp(data);
	if (ret != 0) {
		return ret;
	}

	ret = LIBAVC_CTL(data->enc, ctl_set_vbv_params, IVE_CMD_CTL_SET_VBV_PARAMS,
			 ip.s_ive_ip.u4_vbv_buffer_delay = 1000);
	if (ret != 0) {
		return ret;
	}

	ret = LIBAVC_CTL(data->enc, ctl_set_me_params, IVE_CMD_CTL_SET_ME_PARAMS,
			 ip.s_ive_ip.u4_me_speed_preset = 100;
			 ip.s_ive_ip.u4_enable_hpel = 1; ip.s_ive_ip.u4_enable_qpel = 1;
			 ip.s_ive_ip.u4_srch_rng_x = SEARCH_RANGE;
			 ip.s_ive_ip.u4_srch_rng_y = SEARCH_RANGE);
	if (ret != 0) {
		return ret;
	}

	ret = libavc_enc_apply_gop(data);
	if (ret != 0) {
		return ret;
	}

	ret = LIBAVC_CTL(data->enc, ctl_set_profile_params, IVE_CMD_CTL_SET_PROFILE_PARAMS,
			 ip.s_ive_ip.e_profile = main_profile ? IV_PROFILE_MAIN : IV_PROFILE_BASE;
			 ip.s_ive_ip.u4_entropy_coding_mode = main_profile ? 1 : 0);

	return ret;
}

/* Find whether an Annex B stream contains a NAL unit of the given type */
static bool libavc_enc_has_nal(const uint8_t *p, size_t len, uint8_t type)
{
	for (size_t i = 0; i + 3 < len; i++) {
		if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1 && NAL_TYPE(p[i + 3]) == type) {
			return true;
		}
	}

	return false;
}

/*
 * One encode call writing at offset in the output buffer; in header mode in is NULL.
 * Returns the number of bytes written, or a negative error.
 */
static int libavc_enc_call(struct libavc_enc_data *data, struct video_buffer *in,
			   struct video_buffer *out, size_t offset, bool *idr)
{
	ih264e_video_encode_ip_t ip = {0};
	ih264e_video_encode_op_t op = {0};
	iv_raw_buf_t *raw = &ip.s_ive_ip.s_inp_buf;
	uint32_t w = data->m2m.in_fmt.width;
	uint32_t h = data->m2m.in_fmt.height;

	ip.s_ive_ip.u4_size = sizeof(ip);
	ip.s_ive_ip.e_cmd = IVE_CMD_VIDEO_ENCODE;
	ip.s_ive_ip.s_out_buf.pv_buf = out->buffer + offset;
	ip.s_ive_ip.s_out_buf.u4_bufsize = out->size - offset;

	raw->u4_size = sizeof(*raw);
	raw->e_color_fmt = libavc_enc_color_fmt(data->m2m.in_fmt.pixelformat);
	if (in != NULL) {
		uint8_t *buf = in->buffer;
		uint32_t pitch = data->m2m.in_fmt.pitch;

		if (data->uyvy != NULL) {
			/* YUYV to UYVY: swap the bytes of each pair */
			for (uint32_t row = 0; row < h; row++) {
				const uint8_t *src = buf + row * pitch;
				uint8_t *dst = data->uyvy + row * w * 2;

				for (uint32_t i = 0; i < w * 2; i += 2) {
					dst[i] = src[i + 1];
					dst[i + 1] = src[i];
				}
			}
			buf = data->uyvy;
			pitch = w * 2;
		}

		ip.s_ive_ip.u4_timestamp_low = in->timestamp;
		raw->apv_bufs[0] = buf;
		raw->au4_wd[0] = (raw->e_color_fmt == IV_YUV_422ILE) ? w * 2 : w;
		raw->au4_ht[0] = h;
		raw->au4_strd[0] = pitch;
		if (raw->e_color_fmt == IV_YUV_420SP_UV) {
			raw->apv_bufs[1] = buf + w * h;
			raw->au4_wd[1] = w;
			raw->au4_ht[1] = h / 2;
			raw->au4_strd[1] = w;
		} else if (raw->e_color_fmt == IV_YUV_420P) {
			raw->apv_bufs[1] = buf + w * h;
			raw->apv_bufs[2] = buf + w * h + w * h / 4;
			raw->au4_wd[1] = raw->au4_wd[2] = w / 2;
			raw->au4_ht[1] = raw->au4_ht[2] = h / 2;
			raw->au4_strd[1] = raw->au4_strd[2] = w / 2;
		}
	}

	op.s_ive_op.u4_size = sizeof(op);
	if (ih264e_api_function(data->enc, &ip, &op) != IV_SUCCESS) {
		LOG_ERR("Encoding failed: 0x%x", op.s_ive_op.u4_error_code);
		return -EIO;
	}

	if (idr != NULL) {
		*idr = op.s_ive_op.u4_encoded_frame_type == IV_IDR_FRAME;
	}

	return op.s_ive_op.output_present ? op.s_ive_op.s_out_buf.u4_bytes : 0;
}

static int libavc_enc_set_mode(struct libavc_enc_data *data, IVE_ENC_MODE_T mode)
{
	return LIBAVC_CTL(data->enc, ctl_set_enc_mode, IVE_CMD_CTL_SET_ENC_MODE,
			  ip.s_ive_ip.e_enc_mode = mode);
}

/* Encode one frame at offset, prepending the SPS and PPS to IDR frames if requested */
static int libavc_enc_frame(struct libavc_enc_data *data, struct video_buffer *in,
			    struct video_buffer *out, size_t offset)
{
	uint8_t *frame = out->buffer + offset;
	bool idr = false;
	int len;

	if (in->bytesused < data->m2m.in_fmt.size) {
		LOG_ERR("Input buffer has %u bytes, expected %u", in->bytesused,
			data->m2m.in_fmt.size);
		return -EINVAL;
	}

	len = libavc_enc_call(data, in, out, offset, &idr);
	if (len < 0) {
		return len;
	}

	if (libavc_enc_has_nal(frame, len, NAL_SPS)) {
		/* libavc emitted a new header itself; nothing to prepend */
		idr = false;
	}

	if (idr && data->ctrls[LIBAVC_CTRL_PREPEND_SPSPPS].val) {
		if (offset + data->header_len + len > out->size) {
			LOG_ERR("Output buffer of %u bytes is too small", out->size);
			return -ENOSPC;
		}
		memmove(frame + data->header_len, frame, len);
		memcpy(frame, data->header, data->header_len);
		len += data->header_len;
	}

	out->bytesused = offset + len;
	out->timestamp = in->timestamp;

	LOG_DBG("%s frame, %u bytes", idr ? "IDR" : "non-IDR", out->bytesused);

	return 0;
}

/*
 * Create the encoder and write the stream header (SPS and PPS) into the output buffer. With
 * VIDEO_CODEC_HEADER_MODE_JOINED_WITH_1ST_FRAME, the first frame follows in the same buffer.
 * Returns 1 if the input buffer was consumed.
 */
static int libavc_enc_start(struct libavc_enc_data *data, struct video_buffer *in,
			    struct video_buffer *out)
{
	bool joined = data->ctrls[LIBAVC_CTRL_HEADER_MODE].val ==
		      VIDEO_CODEC_HEADER_MODE_JOINED_WITH_1ST_FRAME;
	int len;
	int ret;

	if (data->m2m.in_fmt.width != data->m2m.out_fmt.width ||
	    data->m2m.in_fmt.height != data->m2m.out_fmt.height) {
		LOG_ERR("Input %ux%u and output %ux%u sizes differ", data->m2m.in_fmt.width,
			data->m2m.in_fmt.height, data->m2m.out_fmt.width, data->m2m.out_fmt.height);
		return -EINVAL;
	}

	libavc_enc_release(data);

	ret = libavc_enc_create(data);
	if (ret < 0) {
		goto err;
	}

	ret = libavc_enc_set_mode(data, IVE_ENC_MODE_HEADER);
	if (ret < 0) {
		goto err;
	}

	len = libavc_enc_call(data, NULL, out, 0, NULL);
	if (len < 0 || len > sizeof(data->header)) {
		ret = len < 0 ? len : -ENOSPC;
		goto err;
	}
	memcpy(data->header, out->buffer, len);
	data->header_len = len;
	out->bytesused = len;
	out->timestamp = in->timestamp;

	ret = libavc_enc_set_mode(data, IVE_ENC_MODE_PICTURE);
	if (ret < 0) {
		goto err;
	}

	data->started = true;

	if (joined) {
		ret = libavc_enc_frame(data, in, out, len);
		if (ret < 0) {
			goto err;
		}
		return 1;
	}

	return 0;

err:
	libavc_enc_release(data);
	return ret;
}

/* Called by the m2m helper with the lock held, once an input and an output buffer are queued */
static int libavc_enc_process(const struct device *dev, struct video_buffer *in,
			      struct video_buffer *out)
{
	struct libavc_enc_data *data = dev->data;
	int ret;

	if (!data->started) {
		/* The first output buffer carries the SPS and PPS */
		ret = libavc_enc_start(data, in, out);
	} else {
		ret = libavc_enc_frame(data, in, out, 0);
	}

	return MIN(ret, 0);
}

/* Free the encoder memory; the next output buffer starts a new stream */
static void libavc_enc_stop(const struct device *dev)
{
	libavc_enc_release(dev->data);
}

static const struct video_sw_m2m_ops libavc_enc_m2m_ops = {
	.process = libavc_enc_process,
	.set_fmt = libavc_enc_set_fmt,
	.stop = libavc_enc_stop,
};

static int libavc_enc_set_ctrl(const struct device *dev, uint32_t id)
{
	struct libavc_enc_data *data = dev->data;
	struct video_ctrl *c = data->ctrls;
	int ret = 0;

	k_mutex_lock(&data->m2m.lock, K_FOREVER);

	switch (id) {
	case VIDEO_CID_CODEC_BITRATE_MODE:
	case VIDEO_CID_CODEC_FRAME_RC_ENABLE:
	case VIDEO_CID_CODEC_HEADER_MODE:
	case VIDEO_CID_H264_LEVEL:
	case VIDEO_CID_H264_PROFILE:
	case VIDEO_CID_CODEC_PREPEND_SPSPPS_TO_IDR:
		/* Applied when the stream starts */
		ret = data->m2m.streaming ? -EBUSY : 0;
		break;
	case VIDEO_CID_CODEC_BITRATE:
		ret = data->started ? libavc_enc_apply_bitrate(data) : 0;
		break;
	case VIDEO_CID_CODEC_GOP_SIZE:
		ret = data->started ? libavc_enc_apply_gop(data) : 0;
		break;
	case VIDEO_CID_H264_I_FRAME_QP:
	case VIDEO_CID_H264_P_FRAME_QP:
	case VIDEO_CID_H264_MIN_QP:
	case VIDEO_CID_H264_MAX_QP:
		if (c[LIBAVC_CTRL_MIN_QP].val > c[LIBAVC_CTRL_MAX_QP].val) {
			ret = -EINVAL;
			break;
		}
		ret = data->started ? libavc_enc_apply_qp(data) : 0;
		break;
	case VIDEO_CID_CODEC_FORCE_KEY_FRAME:
		/* The first frame of a stream is an IDR frame anyway */
		ret = data->started ? libavc_enc_force_idr(data) : 0;
		break;
	default:
		ret = -ENOTSUP;
		break;
	}

	k_mutex_unlock(&data->m2m.lock);

	return ret;
}

static DEVICE_API(video, libavc_enc_driver_api) = {
	.set_format = video_sw_m2m_set_fmt,
	.get_format = video_sw_m2m_get_fmt,
	.get_caps = video_sw_m2m_get_caps,
	.set_frmival = video_sw_m2m_set_frmival,
	.get_frmival = video_sw_m2m_get_frmival,
	.enum_frmival = video_sw_m2m_enum_frmival,
	.set_stream = video_sw_m2m_set_stream,
	.enqueue = video_sw_m2m_enqueue,
	.dequeue = video_sw_m2m_dequeue,
	.flush = video_sw_m2m_flush,
	.set_ctrl = libavc_enc_set_ctrl,
};

/* Copied into each instance at init, as the controls hold per-device state */
static const struct video_ctrl libavc_enc_ctrls[LIBAVC_CTRL_COUNT] = {
	[LIBAVC_CTRL_GOP_SIZE] = {.id = VIDEO_CID_CODEC_GOP_SIZE,
				  .range = {.max = INT32_MAX, .def = DEFAULT_GOP_SIZE}},
	[LIBAVC_CTRL_BITRATE_MODE] = {.id = VIDEO_CID_CODEC_BITRATE_MODE,
				      .range = {.max = VIDEO_CODEC_BITRATE_MODE_CBR,
						.def = VIDEO_CODEC_BITRATE_MODE_CBR}},
	[LIBAVC_CTRL_BITRATE] = {.id = VIDEO_CID_CODEC_BITRATE,
				 .range = {.min = 1000,
					   .max = MAX_BITRATE,
					   .def = DEFAULT_BITRATE}},
	[LIBAVC_CTRL_FRAME_RC_ENABLE] = {.id = VIDEO_CID_CODEC_FRAME_RC_ENABLE,
					 .range = {.def = 1}},
	[LIBAVC_CTRL_HEADER_MODE] = {.id = VIDEO_CID_CODEC_HEADER_MODE},
	[LIBAVC_CTRL_FORCE_KEY_FRAME] = {.id = VIDEO_CID_CODEC_FORCE_KEY_FRAME},
	[LIBAVC_CTRL_I_FRAME_QP] = {.id = VIDEO_CID_H264_I_FRAME_QP,
				    .range = {.max = 51, .def = DEFAULT_QP}},
	[LIBAVC_CTRL_P_FRAME_QP] = {.id = VIDEO_CID_H264_P_FRAME_QP,
				    .range = {.max = 51, .def = DEFAULT_QP}},
	[LIBAVC_CTRL_MIN_QP] = {.id = VIDEO_CID_H264_MIN_QP,
				.range = {.min = 1, .max = 51, .def = 10}},
	[LIBAVC_CTRL_MAX_QP] = {.id = VIDEO_CID_H264_MAX_QP,
				.range = {.min = 1, .max = 51, .def = 51}},
	[LIBAVC_CTRL_LEVEL] = {.id = VIDEO_CID_H264_LEVEL,
			       .range = {.max = ARRAY_SIZE(level_idc) - 1,
					 .def = VIDEO_H264_LEVEL_4_0}},
	[LIBAVC_CTRL_PROFILE] = {.id = VIDEO_CID_H264_PROFILE,
				 .range = {.max = VIDEO_H264_PROFILE_MAIN,
					   .def = VIDEO_H264_PROFILE_CONSTRAINED_BASELINE}},
	[LIBAVC_CTRL_PREPEND_SPSPPS] = {.id = VIDEO_CID_CODEC_PREPEND_SPSPPS_TO_IDR},
};

static int libavc_enc_init(const struct device *dev)
{
	struct libavc_enc_data *data = dev->data;
	struct video_format fmt = {
		.type = VIDEO_BUF_TYPE_INPUT,
		.pixelformat = VIDEO_PIX_FMT_NV12,
		.width = DEFAULT_WIDTH,
		.height = DEFAULT_HEIGHT,
	};
	int ret;

	video_libavc_mem_init();
	video_sw_m2m_init(dev, &libavc_enc_m2m_ops, in_fmts, out_fmts);
	data->m2m.frmival = (struct video_frmival){.numerator = 1, .denominator = DEFAULT_FPS};

	memcpy(data->ctrls, libavc_enc_ctrls, sizeof(data->ctrls));
	ret = video_register_ctrls(data->ctrls, ARRAY_SIZE(data->ctrls), dev);
	if (ret < 0) {
		return ret;
	}

	ret = video_sw_m2m_set_fmt(dev, &fmt);
	if (ret < 0) {
		return ret;
	}

	fmt.type = VIDEO_BUF_TYPE_OUTPUT;
	fmt.pixelformat = VIDEO_PIX_FMT_H264;

	return video_sw_m2m_set_fmt(dev, &fmt);
}

#define LIBAVC_ENC_DEFINE(n)                                                                       \
	static struct libavc_enc_data libavc_enc_data_##n;                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(n, libavc_enc_init, NULL, &libavc_enc_data_##n, NULL, POST_KERNEL,   \
			      CONFIG_VIDEO_INIT_PRIORITY, &libavc_enc_driver_api);                 \
                                                                                                   \
	VIDEO_DEVICE_DEFINE(libavc_enc_##n, DEVICE_DT_INST_GET(n), NULL);

DT_INST_FOREACH_STATUS_OKAY(LIBAVC_ENC_DEFINE)

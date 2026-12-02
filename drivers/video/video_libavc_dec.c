/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Software H.264 decoder based on libavc (https://github.com/ittiam-systems/libavc), exposed
 * as a memory-to-memory video device. Each input buffer holds one access unit in Annex B
 * format, the first one starting with the SPS and PPS. Pictures are decoded synchronously from
 * video_enqueue() into the output buffer, in decoding order, as NV12 or YUV420.
 *
 * The video API can't report a resolution change to the application, so the output format
 * set by the application must match the stream, which is checked once the SPS is parsed.
 */

#define DT_DRV_COMPAT zephyr_video_libavc_dec

#include <errno.h>
#include <stddef.h>
#include <string.h>

#include <libavc/ih264_typedefs.h>
#include <libavc/iv.h>
#include <libavc/ivd.h>
#include <libavc/ih264d.h>

#include <zephyr/device.h>
#include <zephyr/drivers/video.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

#include "video_common.h"
#include "video_libavc_mem.h"
#include "video_sw_m2m.h"

LOG_MODULE_REGISTER(video_libavc_dec, CONFIG_VIDEO_LOG_LEVEL);

#define DEFAULT_WIDTH  320
#define DEFAULT_HEIGHT 240
#define DEFAULT_FPS    30

struct libavc_dec_data {
	/* Must be first, see video_sw_m2m.h */
	struct video_sw_m2m m2m;
	iv_obj_t *dec;
	/* Bytes allocated by the decoder since it was created */
	size_t mem_size;
	/* The SPS and PPS are parsed and the stream matches the output format */
	bool header_decoded;
};

BUILD_ASSERT(offsetof(struct libavc_dec_data, m2m) == 0);

#define LIBAVC_DEC_FORMAT_CAP(fmt)                                                                 \
	{                                                                                          \
		.pixelformat = fmt,                                                                \
		.width_min = 16,                                                                   \
		.width_max = 1920,                                                                 \
		.height_min = 16,                                                                  \
		.height_max = 1088,                                                                \
		.width_step = 2,                                                                   \
		.height_step = 2,                                                                  \
	}

static const struct video_format_cap in_fmts[] = {
	LIBAVC_DEC_FORMAT_CAP(VIDEO_PIX_FMT_H264),
	{0},
};

static const struct video_format_cap out_fmts[] = {
	LIBAVC_DEC_FORMAT_CAP(VIDEO_PIX_FMT_NV12),
	LIBAVC_DEC_FORMAT_CAP(VIDEO_PIX_FMT_YUV420),
	{0},
};

/* Upper bound of an access unit: a raw (I_PCM) macroblock plus headers */
static uint32_t libavc_dec_max_au_size(const struct video_format *fmt)
{
	uint32_t mbs = DIV_ROUND_UP(fmt->width, 16) * DIV_ROUND_UP(fmt->height, 16);

	return mbs * 400 + 1024;
}

/* Called by the m2m helper with the lock held, once the format matched the caps */
static int libavc_dec_set_fmt(const struct device *dev, struct video_format *fmt)
{
	struct libavc_dec_data *data = dev->data;

	if (data->dec != NULL) {
		return -EBUSY;
	}

	if (fmt->type == VIDEO_BUF_TYPE_INPUT) {
		/* Only sizes the input buffers; the stream sets the resolution */
		fmt->pitch = 0;
		fmt->size = libavc_dec_max_au_size(fmt);
	} else {
		fmt->pitch = fmt->width;
		fmt->size = fmt->width * fmt->height * 3 / 2;
	}

	return 0;
}

/* The decoder gets all its memory through these callbacks */
static void *libavc_dec_alloc(void *ctx, WORD32 alignment, WORD32 size)
{
	struct libavc_dec_data *data = ctx;
	size_t align = MAX((size_t)alignment, sizeof(void *));
	void *ptr = video_libavc_mem_alloc(align, size);

	if (ptr == NULL) {
		LOG_ERR("Out of memory allocating %d bytes, after %zu bytes", size, data->mem_size);
		return NULL;
	}

	data->mem_size += size;

	return ptr;
}

static void libavc_dec_free(void *ctx, void *ptr)
{
	ARG_UNUSED(ctx);

	video_libavc_mem_free(ptr);
}

static void libavc_dec_release(struct libavc_dec_data *data)
{
	if (data->dec != NULL) {
		ih264d_delete_ip_t ip = {0};
		ih264d_delete_op_t op = {0};

		LOG_DBG("Decoder memory: %zu bytes in total", data->mem_size);

		/* Frees all the decoder memory, including the handle */
		ip.s_ivd_delete_ip_t.u4_size = sizeof(ip);
		ip.s_ivd_delete_ip_t.e_cmd = IVD_CMD_DELETE;
		op.s_ivd_delete_op_t.u4_size = sizeof(op);
		if (ih264d_api_function(data->dec, &ip, &op) != IV_SUCCESS) {
			LOG_WRN("Deleting the decoder failed: 0x%x",
				op.s_ivd_delete_op_t.u4_error_code);
		}
	}

	data->dec = NULL;
	data->mem_size = 0;
	data->header_decoded = false;
}

static int libavc_dec_set_mode(struct libavc_dec_data *data, IVD_VIDEO_DECODE_MODE_T mode)
{
	ih264d_ctl_set_config_ip_t ip = {0};
	ih264d_ctl_set_config_op_t op = {0};
	ivd_ctl_set_config_ip_t *cip = &ip.s_ivd_ctl_set_config_ip_t;

	cip->u4_size = sizeof(ip);
	cip->e_cmd = IVD_CMD_VIDEO_CTL;
	cip->e_sub_cmd = IVD_CMD_CTL_SETPARAMS;
	cip->e_vid_dec_mode = mode;
	/* Stride of the output luma plane */
	cip->u4_disp_wd = data->m2m.out_fmt.pitch;
	cip->e_frm_skip_mode = IVD_SKIP_NONE;
	/* Output every picture once decoded, without waiting for reordering */
	cip->e_frm_out_mode = IVD_DECODE_FRAME_OUT;
	op.s_ivd_ctl_set_config_op_t.u4_size = sizeof(op);
	if (ih264d_api_function(data->dec, &ip, &op) != IV_SUCCESS) {
		LOG_ERR("Setting the decode mode failed: 0x%x",
			op.s_ivd_ctl_set_config_op_t.u4_error_code);
		return -EIO;
	}

	return 0;
}

static int libavc_dec_create(struct libavc_dec_data *data)
{
	bool nv12 = data->m2m.out_fmt.pixelformat == VIDEO_PIX_FMT_NV12;
	ih264d_create_ip_t ip = {0};
	ih264d_create_op_t op = {0};
	ih264d_ctl_set_num_cores_ip_t cores_ip = {0};
	ih264d_ctl_set_num_cores_op_t cores_op = {0};
	ih264d_ctl_set_processor_ip_t proc_ip = {0};
	ih264d_ctl_set_processor_op_t proc_op = {0};

	data->mem_size = 0;

	ip.s_ivd_create_ip_t.u4_size = sizeof(ip);
	ip.s_ivd_create_ip_t.e_cmd = IVD_CMD_CREATE;
	/* Decode into the decoder's own buffers, converted into each output buffer */
	ip.s_ivd_create_ip_t.u4_share_disp_buf = 0;
	ip.s_ivd_create_ip_t.e_output_format = nv12 ? IV_YUV_420SP_UV : IV_YUV_420P;
	ip.s_ivd_create_ip_t.pf_aligned_alloc = libavc_dec_alloc;
	ip.s_ivd_create_ip_t.pf_aligned_free = libavc_dec_free;
	ip.s_ivd_create_ip_t.pv_mem_ctxt = data;
	op.s_ivd_create_op_t.u4_size = sizeof(op);
	if (ih264d_api_function(NULL, &ip, &op) != IV_SUCCESS) {
		/* The decoder freed what it allocated */
		LOG_ERR("Decoder creation failed: 0x%x", op.s_ivd_create_op_t.u4_error_code);
		return -ENOMEM;
	}

	data->dec = op.s_ivd_create_op_t.pv_handle;
	data->dec->pv_fxns = ih264d_api_function;
	data->dec->u4_size = sizeof(iv_obj_t);

	LOG_DBG("Decoder memory: %zu bytes at creation", data->mem_size);

	cores_ip.u4_size = sizeof(cores_ip);
	cores_ip.e_cmd = IVD_CMD_VIDEO_CTL;
	cores_ip.e_sub_cmd = (IVD_CONTROL_API_COMMAND_TYPE_T)IH264D_CMD_CTL_SET_NUM_CORES;
	cores_ip.u4_num_cores = 1;
	cores_op.u4_size = sizeof(cores_op);
	if (ih264d_api_function(data->dec, &cores_ip, &cores_op) != IV_SUCCESS) {
		LOG_ERR("Setting the number of cores failed: 0x%x", cores_op.u4_error_code);
		return -EIO;
	}

	proc_ip.u4_size = sizeof(proc_ip);
	proc_ip.e_cmd = IVD_CMD_VIDEO_CTL;
	proc_ip.e_sub_cmd = (IVD_CONTROL_API_COMMAND_TYPE_T)IH264D_CMD_CTL_SET_PROCESSOR;
	proc_ip.u4_arch = ARCH_NA;
	proc_ip.u4_soc = SOC_GENERIC;
	proc_op.u4_size = sizeof(proc_op);
	if (ih264d_api_function(data->dec, &proc_ip, &proc_op) != IV_SUCCESS) {
		LOG_ERR("Setting the processor failed: 0x%x", proc_op.u4_error_code);
		return -EIO;
	}

	return libavc_dec_set_mode(data, IVD_DECODE_HEADER);
}

/* One decode call on the given bytes, writing a picture, if any, into the output buffer */
static IV_API_CALL_STATUS_T libavc_dec_call(struct libavc_dec_data *data, const uint8_t *buf,
					    size_t len, struct video_buffer *in,
					    struct video_buffer *out, ivd_video_decode_op_t *dop)
{
	const struct video_format *fmt = &data->m2m.out_fmt;
	uint32_t luma = fmt->pitch * fmt->height;
	ih264d_video_decode_ip_t ip = {0};
	ih264d_video_decode_op_t op = {0};
	ivd_video_decode_ip_t *dip = &ip.s_ivd_video_decode_ip_t;
	ivd_out_bufdesc_t *desc = &dip->s_out_buffer;
	IV_API_CALL_STATUS_T status;

	dip->u4_size = sizeof(ip);
	dip->e_cmd = IVD_CMD_VIDEO_DECODE;
	dip->u4_ts = in->timestamp;
	dip->pv_stream_buffer = (void *)buf;
	dip->u4_num_Bytes = len;

	desc->pu1_bufs[0] = out->buffer;
	desc->u4_min_out_buf_size[0] = luma;
	desc->pu1_bufs[1] = out->buffer + luma;
	if (fmt->pixelformat == VIDEO_PIX_FMT_NV12) {
		desc->u4_num_bufs = 2;
		desc->u4_min_out_buf_size[1] = luma / 2;
	} else {
		desc->u4_num_bufs = 3;
		desc->u4_min_out_buf_size[1] = luma / 4;
		desc->pu1_bufs[2] = out->buffer + luma + luma / 4;
		desc->u4_min_out_buf_size[2] = luma / 4;
	}

	op.s_ivd_video_decode_op_t.u4_size = sizeof(op);
	status = ih264d_api_function(data->dec, &ip, &op);
	*dop = op.s_ivd_video_decode_op_t;

	return status;
}

/*
 * Parse the SPS and PPS at the start of the first access unit and check the stream against the
 * output format. Returns the number of bytes used, or a negative error.
 */
static int libavc_dec_header(struct libavc_dec_data *data, struct video_buffer *in,
			     struct video_buffer *out)
{
	const struct video_format *fmt = &data->m2m.out_fmt;
	ivd_video_decode_op_t dop;
	int ret;

	if (libavc_dec_call(data, in->buffer, in->bytesused, in, out, &dop) != IV_SUCCESS) {
		if ((dop.u4_error_code & BIT(IVD_INSUFFICIENTDATA)) != 0) {
			LOG_ERR("No SPS and PPS at the start of the stream");
		} else {
			LOG_ERR("Parsing the stream header failed: 0x%x", dop.u4_error_code);
		}
		return -EINVAL;
	}

	if (dop.u4_pic_wd != fmt->width || dop.u4_pic_ht != fmt->height) {
		LOG_ERR("Stream is %ux%u but the output format is %ux%u", dop.u4_pic_wd,
			dop.u4_pic_ht, fmt->width, fmt->height);
		return -EINVAL;
	}

	ret = libavc_dec_set_mode(data, IVD_DECODE_FRAME);
	if (ret < 0) {
		return ret;
	}

	data->header_decoded = true;
	LOG_DBG("Stream header: %ux%u, %u bytes", fmt->width, fmt->height,
		dop.u4_num_bytes_consumed);

	return dop.u4_num_bytes_consumed;
}

/* Called by the m2m helper with the lock held, once an input and an output buffer are queued */
static int libavc_dec_process(const struct device *dev, struct video_buffer *in,
			      struct video_buffer *out)
{
	struct libavc_dec_data *data = dev->data;
	const struct video_format *fmt = &data->m2m.out_fmt;
	ivd_video_decode_op_t dop;
	size_t offset = 0;
	int ret;

	if (out->size < fmt->size) {
		LOG_ERR("Output buffer of %u bytes is too small, expected %u", out->size,
			fmt->size);
		return -ENOSPC;
	}

	if (data->dec == NULL) {
		ret = libavc_dec_create(data);
		if (ret < 0) {
			goto err;
		}
	}

	if (!data->header_decoded) {
		ret = libavc_dec_header(data, in, out);
		if (ret < 0) {
			goto err;
		}
		offset = ret;
	}

	while (offset < in->bytesused) {
		IV_API_CALL_STATUS_T status;

		status = libavc_dec_call(data, in->buffer + offset, in->bytesused - offset, in, out,
					 &dop);

		if (dop.u4_output_present) {
			if (dop.u4_pic_wd != fmt->width || dop.u4_pic_ht != fmt->height) {
				LOG_ERR("Stream changed to %ux%u, the output format is %ux%u",
					dop.u4_pic_wd, dop.u4_pic_ht, fmt->width, fmt->height);
				return -EINVAL;
			}
			if (status != IV_SUCCESS) {
				LOG_WRN("Picture decoded with errors: 0x%x", dop.u4_error_code);
			}
			if (offset + dop.u4_num_bytes_consumed < in->bytesused) {
				LOG_DBG("%u bytes ignored after the picture",
					in->bytesused - offset - dop.u4_num_bytes_consumed);
			}
			out->bytesused = fmt->size;
			out->timestamp = in->timestamp;
			return 0;
		}

		if (status != IV_SUCCESS || dop.u4_num_bytes_consumed == 0) {
			LOG_ERR("Decoding failed: 0x%x", dop.u4_error_code);
			return -EIO;
		}

		offset += dop.u4_num_bytes_consumed;
	}

	/* No picture, for instance an input buffer with only the SPS and PPS */
	return VIDEO_SW_M2M_KEEP_OUTPUT;

err:
	libavc_dec_release(data);
	return ret;
}

/* Free the decoder memory; the next input buffer starts a new stream */
static void libavc_dec_stop(const struct device *dev)
{
	libavc_dec_release(dev->data);
}

static const struct video_sw_m2m_ops libavc_dec_m2m_ops = {
	.process = libavc_dec_process,
	.set_fmt = libavc_dec_set_fmt,
	.stop = libavc_dec_stop,
};

static DEVICE_API(video, libavc_dec_driver_api) = {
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
};

static int libavc_dec_init(const struct device *dev)
{
	struct libavc_dec_data *data = dev->data;
	struct video_format fmt = {
		.type = VIDEO_BUF_TYPE_INPUT,
		.pixelformat = VIDEO_PIX_FMT_H264,
		.width = DEFAULT_WIDTH,
		.height = DEFAULT_HEIGHT,
	};
	int ret;

	video_libavc_mem_init();
	video_sw_m2m_init(dev, &libavc_dec_m2m_ops, in_fmts, out_fmts);
	data->m2m.frmival = (struct video_frmival){.numerator = 1, .denominator = DEFAULT_FPS};

	ret = video_sw_m2m_set_fmt(dev, &fmt);
	if (ret < 0) {
		return ret;
	}

	fmt.type = VIDEO_BUF_TYPE_OUTPUT;
	fmt.pixelformat = VIDEO_PIX_FMT_NV12;

	return video_sw_m2m_set_fmt(dev, &fmt);
}

#define LIBAVC_DEC_DEFINE(n)                                                                       \
	static struct libavc_dec_data libavc_dec_data_##n;                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(n, libavc_dec_init, NULL, &libavc_dec_data_##n, NULL, POST_KERNEL,   \
			      CONFIG_VIDEO_INIT_PRIORITY, &libavc_dec_driver_api);                 \
                                                                                                   \
	VIDEO_DEVICE_DEFINE(libavc_dec_##n, DEVICE_DT_INST_GET(n), NULL);

DT_INST_FOREACH_STATUS_OKAY(LIBAVC_DEC_DEFINE)

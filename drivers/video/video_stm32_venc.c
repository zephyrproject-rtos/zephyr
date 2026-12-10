/*
 * Copyright (c) 2025 STMicroelectronics.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT st_stm32_venc

#include <errno.h>
#include <stdlib.h>
#include <stm32_ll_rcc.h>

#include <zephyr/cache.h>
#include <zephyr/drivers/video.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/clock_control/stm32_clock_control.h>
#include <zephyr/drivers/reset.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>
#include <zephyr/video/controls.h>
#include <zephyr/video/video.h>

#include "video_common.h"
#if defined(CONFIG_VIDEO_STM32_VENC_SMH_ALLOC)
#include <zephyr/multi_heap/shared_multi_heap.h>

#define EWL_HEAP_ALIGNED_ALLOC(size)\
	shared_multi_heap_aligned_alloc(CONFIG_VIDEO_BUFFER_SMH_ATTRIBUTE, CHUNK_ALIGN, (size))
#define EWL_HEAP_ALIGNED_FREE(block) shared_multi_heap_free(block)
#endif

#include <ewl.h>
#include <h264encapi.h>
#include <reg_offset_v7.h>

LOG_MODULE_REGISTER(stm32_venc, CONFIG_VIDEO_LOG_LEVEL);

#define VENC_DEFAULT_WIDTH               320
#define VENC_DEFAULT_HEIGHT              240
#define VENC_DEFAULT_IN_FMT              VIDEO_PIX_FMT_NV12
#define VENC_DEFAULT_OUT_FMT             VIDEO_PIX_FMT_H264
#define VENC_DEFAULT_FRAMERATE           30
#define VENC_DEFAULT_GOP_SIZE            30
#define VENC_MAX_GOP_SIZE                300
#define VENC_MAX_FRAMERATE               BIT_MASK(20)
#define VENC_MIN_BITRATE                 10000
#define VENC_MAX_BITRATE                 60000000
#define VENC_DEFAULT_BITRATE             1000000
#define VENC_DEFAULT_QP                  25
#define VENC_DEFAULT_MIN_QP              10
#define VENC_MAX_QP                      51
#define VENC_ESTIMATED_COMPRESSION_RATIO 10

#define ALIGNMENT_INCR 8UL

/*
 * A buffer the hardware writes must not share a data cache line with other data.
 * Every allocation from the heap is aligned on it.
 */
#if defined(CONFIG_DCACHE)
#define CHUNK_ALIGN MAX(ALIGNMENT_INCR, CONFIG_DCACHE_LINE_SIZE)
#else
#define CHUNK_ALIGN ALIGNMENT_INCR
#endif

#define EWL_TIMEOUT 100UL

#define MEM_CHUNKS 32

#define NUM_SLICES_READY_MASK GENMASK(23, 16)
#define LOW_LATENCY_HW_ITF_EN 29

#if defined(CONFIG_VIDEO_STM32_VENC_HEAP_ALLOC)
#if !defined(CONFIG_VIDEO_STM32_VENC_HEAP_ZEPHYR_REGION)
#define VENC_HEAP_REGION_NAME __noinit_named(kheap_buf_venc_pool)
#else
#define VENC_HEAP_REGION_NAME Z_GENERIC_SECTION(CONFIG_VIDEO_STM32_VENC_HEAP_ZEPHYR_REGION_NAME)
#endif

/*
 * The k_heap is manually initialized instead of using directly Z_HEAP_DEFINE_IN_SECT
 * since the section might not be yet accessible from the beginning, making it impossible
 * to initialize it if done via Z_HEAP_DEFINE_IN_SECT
 */
static char VENC_HEAP_REGION_NAME __aligned(8)
	venc_pool_mem[MAX(CONFIG_VIDEO_STM32_VENC_HEAP_SIZE, Z_HEAP_MIN_SIZE)];
static struct k_heap venc_pool;

#define EWL_HEAP_ALIGNED_ALLOC(size)	\
	k_heap_aligned_alloc(&venc_pool, CHUNK_ALIGN, (size), K_NO_WAIT)
#define EWL_HEAP_ALIGNED_FREE(block) k_heap_free(&venc_pool, block)
#endif

typedef void (*irq_config_func_t)(const struct device *dev);

struct stm32_venc_config {
	mm_reg_t reg;
	const struct stm32_pclken pclken;
	const struct reset_dt_spec reset;
	irq_config_func_t irq_config;
};

struct stm32_venc_ewl {
	uint32_t client_type;
	uint32_t *chunks[MEM_CHUNKS];
	uint32_t *aligned_chunks[MEM_CHUNKS];
	/* Bytes of each chunk the CPU uses too, 0 when only the hardware uses it */
	uint32_t chunk_cpu_sizes[MEM_CHUNKS];
	/* Output buffer of the frame being encoded */
	const struct video_buffer *out_vbuf;
	const struct stm32_venc_config *config;
	struct k_sem complete;
	uint32_t irq_status;

	/* Stats counters (for debugging) */
	uint32_t irq_cnt;
	uint32_t irq_fuse_cnt;
	uint32_t mem_cnt;
};

static struct stm32_venc_ewl ewl_instance;

static const H264EncLevel stm32_venc_levels[VIDEO_H264_LEVEL_5_1 + 1] = {
	[VIDEO_H264_LEVEL_1_0] = H264ENC_LEVEL_1,   [VIDEO_H264_LEVEL_1B] = H264ENC_LEVEL_1_b,
	[VIDEO_H264_LEVEL_1_1] = H264ENC_LEVEL_1_1, [VIDEO_H264_LEVEL_1_2] = H264ENC_LEVEL_1_2,
	[VIDEO_H264_LEVEL_1_3] = H264ENC_LEVEL_1_3, [VIDEO_H264_LEVEL_2_0] = H264ENC_LEVEL_2,
	[VIDEO_H264_LEVEL_2_1] = H264ENC_LEVEL_2_1, [VIDEO_H264_LEVEL_2_2] = H264ENC_LEVEL_2_2,
	[VIDEO_H264_LEVEL_3_0] = H264ENC_LEVEL_3,   [VIDEO_H264_LEVEL_3_1] = H264ENC_LEVEL_3_1,
	[VIDEO_H264_LEVEL_3_2] = H264ENC_LEVEL_3_2, [VIDEO_H264_LEVEL_4_0] = H264ENC_LEVEL_4,
	[VIDEO_H264_LEVEL_4_1] = H264ENC_LEVEL_4_1, [VIDEO_H264_LEVEL_4_2] = H264ENC_LEVEL_4_2,
	[VIDEO_H264_LEVEL_5_0] = H264ENC_LEVEL_5,   [VIDEO_H264_LEVEL_5_1] = H264ENC_LEVEL_5_1,
};

static const char *const stm32_venc_header_mode[] = {
	"Separate Buffer",
	NULL,
};

enum stm32_venc_ctrl_idx {
	VENC_CTRL_GOP_SIZE,
	VENC_CTRL_BITRATE_MODE,
	VENC_CTRL_BITRATE,
	VENC_CTRL_FRAME_RC_ENABLE,
	VENC_CTRL_HEADER_MODE,
	VENC_CTRL_MB_RC_ENABLE,
	VENC_CTRL_FORCE_KEY_FRAME,
	VENC_CTRL_I_QP,
	VENC_CTRL_P_QP,
	VENC_CTRL_MIN_QP,
	VENC_CTRL_MAX_QP,
	VENC_CTRL_H264_LEVEL,
	VENC_CTRL_H264_PROFILE,
	VENC_CTRL_PREPEND_SPSPPS,
	VENC_CTRL_COUNT,
};

struct stm32_venc_data {
	const struct device *dev;
	struct k_mutex lock;
	struct video_ctrl ctrls[VENC_CTRL_COUNT];
	struct video_format in_fmt;
	struct video_format out_fmt;
	struct video_frmival frmival;
	struct k_fifo in_fifo_in;
	struct k_fifo in_fifo_out;
	struct k_fifo out_fifo_in;
	struct k_fifo out_fifo_out;
	struct video_buffer *vbuf;
	H264EncInst encoder;
	uint32_t frame_nb;
	uint32_t gop_idx;
	bool streaming;
	bool resync;
};

static H264EncPictureType to_h264pixfmt(uint32_t pixelformat)
{
	switch (pixelformat) {
	case VIDEO_PIX_FMT_NV12:
		return H264ENC_YUV420_SEMIPLANAR;
	case VIDEO_PIX_FMT_RGB565:
		return H264ENC_RGB565;
	default:
		__ASSERT_NO_MSG(false);
		return H264ENC_YUV420_SEMIPLANAR;
	}
}

u32 EWLReadAsicID(void)
{
	const struct stm32_venc_config *config = ewl_instance.config;

	return sys_read32(config->reg + BASE_HEncASIC);
}

EWLHwConfig_t EWLReadAsicConfig(void)
{
	const struct stm32_venc_config *config = ewl_instance.config;
	EWLHwConfig_t cfg_info;
	uint32_t cfgval, cfgval2;

	cfgval = sys_read32(config->reg + BASE_HEncSynth);
	cfgval2 = sys_read32(config->reg + BASE_HEncSynth1);

	cfg_info = EWLBuildHwConfig(cfgval, cfgval2);

	LOG_DBG("maxEncodedWidth   = %d", cfg_info.maxEncodedWidth);
	LOG_DBG("h264Enabled       = %d", cfg_info.h264Enabled);
	LOG_DBG("jpegEnabled       = %d", cfg_info.jpegEnabled);
	LOG_DBG("vp8Enabled        = %d", cfg_info.vp8Enabled);
	LOG_DBG("vsEnabled         = %d", cfg_info.vsEnabled);
	LOG_DBG("rgbEnabled        = %d", cfg_info.rgbEnabled);
	LOG_DBG("searchAreaSmall   = %d", cfg_info.searchAreaSmall);
	LOG_DBG("scalingEnabled    = %d", cfg_info.scalingEnabled);
	LOG_DBG("address64bits     = %d", cfg_info.addr64Support);
	LOG_DBG("denoiseEnabled    = %d", cfg_info.dnfSupport);
	LOG_DBG("rfcEnabled        = %d", cfg_info.rfcSupport);
	LOG_DBG("instanctEnabled   = %d", cfg_info.instantSupport);
	LOG_DBG("busType           = %d", cfg_info.busType);
	LOG_DBG("synthesisLanguage = %d", cfg_info.synthesisLanguage);
	LOG_DBG("busWidth          = %d", cfg_info.busWidth * 32);

	return cfg_info;
}

const void *EWLInit(EWLInitParam_t *param)
{
	__ASSERT_NO_MSG(param != NULL);
	__ASSERT_NO_MSG(param->clientType == EWL_CLIENT_TYPE_H264_ENC);

	/* sync */
	k_sem_init(&ewl_instance.complete, 0, 1);

	/* set client type */
	ewl_instance.client_type = param->clientType;
	ewl_instance.irq_cnt = 0;
	ewl_instance.irq_fuse_cnt = 0;

	return (void *)&ewl_instance;
}

i32 EWLRelease(const void *inst)
{
	ARG_UNUSED(inst);

	return EWL_OK;
}

void EWLWriteReg(const void *instance, uint32_t offset, uint32_t val)
{
	struct stm32_venc_ewl *inst = (struct stm32_venc_ewl *)instance;
	const struct stm32_venc_config *config = inst->config;

	sys_write32(val, config->reg + offset);
}

void EWLEnableHW(const void *instance, uint32_t offset, uint32_t val)
{
	struct stm32_venc_ewl *inst = (struct stm32_venc_ewl *)instance;
	const struct stm32_venc_config *config = inst->config;

	/*
	 * The library writes with the CPU into the output buffer and into its own buffers,
	 * which the hardware then reads and writes: write these out of the data cache before
	 * the hardware starts, and keep nothing of the output buffer in it.
	 */
	if (inst->out_vbuf != NULL) {
		sys_cache_data_flush_and_invd_range(inst->out_vbuf->buffer,
						    inst->out_vbuf->size);
	}
	for (uint32_t i = 0; i < MEM_CHUNKS; i++) {
		if (inst->chunks[i] != NULL) {
			sys_cache_data_flush_range(inst->aligned_chunks[i],
						   inst->chunk_cpu_sizes[i]);
		}
	}

	sys_write32(val, config->reg + offset);
}

void EWLDisableHW(const void *instance, uint32_t offset, uint32_t val)
{
	struct stm32_venc_ewl *inst = (struct stm32_venc_ewl *)instance;
	const struct stm32_venc_config *config = inst->config;

	sys_write32(val, config->reg + offset);
}

uint32_t EWLReadReg(const void *instance, uint32_t offset)
{
	struct stm32_venc_ewl *inst = (struct stm32_venc_ewl *)instance;
	const struct stm32_venc_config *config = inst->config;

	return sys_read32(config->reg + offset);
}

void EWLFreeRefFrm(const void *instance, EWLLinearMem_t *info)
{
	EWLFreeLinear(instance, info);
}

static i32 stm32_venc_ewl_malloc(const void *instance, uint32_t size, EWLLinearMem_t *info,
				 bool cpu_uses)
{
	struct stm32_venc_ewl *inst = (struct stm32_venc_ewl *)instance;

	__ASSERT_NO_MSG(inst != NULL);
	__ASSERT_NO_MSG(info != NULL);

	/* align size */
	uint32_t size_aligned = ROUND_UP(size, CHUNK_ALIGN);

	info->size = size_aligned;

	/* The table outlives the encoder sessions: take the first free slot, never append. */
	uint32_t slot;

	for (slot = 0; slot < MEM_CHUNKS; slot++) {
		if (inst->chunks[slot] == NULL) {
			break;
		}
	}
	if (slot == MEM_CHUNKS) {
		LOG_ERR("no free chunk slot for %8d bytes", size_aligned);
		return EWL_ERROR;
	}

	/* allocate */
	inst->chunks[slot] = (uint32_t *)EWL_HEAP_ALIGNED_ALLOC(size_aligned);
	if (inst->chunks[slot] == NULL) {
		LOG_DBG("unable to allocate %8d bytes", size_aligned);
		return EWL_ERROR;
	}

	/* align given allocated buffer */
	inst->aligned_chunks[slot] =
		(uint32_t *)ROUND_UP((uint32_t)inst->chunks[slot], ALIGNMENT_INCR);
	/* put the aligned pointer in the return structure */
	info->virtualAddress = inst->aligned_chunks[slot];
	if (info->virtualAddress == NULL) {
		LOG_DBG("unable to get chunk for %8d bytes", size_aligned);
		EWL_HEAP_ALIGNED_FREE(inst->chunks[slot]);
		inst->chunks[slot] = NULL;
		inst->aligned_chunks[slot] = NULL;
		return EWL_ERROR;
	}

	/*
	 * Nothing the last user of this memory left in the data cache may be written back
	 * once the hardware uses it. A buffer the CPU never uses needs nothing more.
	 */
	sys_cache_data_flush_and_invd_range(inst->aligned_chunks[slot], size_aligned);
	inst->chunk_cpu_sizes[slot] = cpu_uses ? size_aligned : 0;

	/* bus address is the same as virtual address because no MMU */
	info->busAddress = (ptr_t)info->virtualAddress;

	inst->mem_cnt += size;
	LOG_DBG("allocated %8d bytes --> %p / 0x%x. Total : %d", size_aligned,
		(void *)info->virtualAddress, info->busAddress, inst->mem_cnt);

	return EWL_OK;
}

i32 EWLMallocLinear(const void *instance, uint32_t size, EWLLinearMem_t *info)
{
	return stm32_venc_ewl_malloc(instance, size, info, true);
}

i32 EWLMallocRefFrm(const void *instance, uint32_t size, EWLLinearMem_t *info)
{
	return stm32_venc_ewl_malloc(instance, size, info, false);
}

void EWLFreeLinear(const void *instance, EWLLinearMem_t *info)
{
	struct stm32_venc_ewl *inst = (struct stm32_venc_ewl *)instance;

	__ASSERT_NO_MSG(inst != NULL);
	__ASSERT_NO_MSG(info != NULL);

	/* find the live slot of the aligned buffer and give the slot back */
	for (uint32_t i = 0; i < MEM_CHUNKS; i++) {
		if (inst->chunks[i] != NULL && inst->aligned_chunks[i] == info->virtualAddress) {
			EWL_HEAP_ALIGNED_FREE(inst->chunks[i]);
			inst->chunks[i] = NULL;
			inst->aligned_chunks[i] = NULL;
			break;
		}
	}
	info->virtualAddress = NULL;
	info->busAddress = 0;
	info->size = 0;
}

i32 EWLReserveHw(const void *inst)
{
	__ASSERT_NO_MSG(inst != NULL);

	return EWL_OK;
}

void EWLReleaseHw(const void *inst)
{
	__ASSERT_NO_MSG(inst != NULL);
}

void *EWLmalloc(uint32_t n)
{
	struct stm32_venc_ewl *inst = &ewl_instance;
	void *p = NULL;

	p = EWL_HEAP_ALIGNED_ALLOC(n);
	if (p == NULL) {
		LOG_ERR("alloc failed for size=%d", n);
		return NULL;
	}

	inst->mem_cnt += n;
	LOG_DBG("%8d bytes --> %p, total : %d", n, p, inst->mem_cnt);

	return p;
}

void EWLfree(void *p)
{
	if (p != NULL) {
		EWL_HEAP_ALIGNED_FREE(p);
	}
}

void *EWLcalloc(uint32_t n, uint32_t s)
{
	void *p = EWLmalloc(n * s);

	if (p != NULL) {
		EWLmemset(p, 0, n * s);
	}

	return p;
}

void *EWLmemcpy(void *d, const void *s, uint32_t n)
{
	return memcpy(d, s, (size_t)n);
}

void *EWLmemset(void *d, i32 c, uint32_t n)
{
	return memset(d, c, (size_t)n);
}

int EWLmemcmp(const void *s1, const void *s2, uint32_t n)
{
	return memcmp(s1, s2, n);
}

i32 EWLWaitHwRdy(const void *instance, uint32_t *slices_ready)
{
	struct stm32_venc_ewl *inst = (struct stm32_venc_ewl *)instance;
	const struct stm32_venc_config *config = inst->config;
	uint32_t start = sys_clock_tick_get_32();

	__ASSERT_NO_MSG(inst != NULL);

	if (k_sem_take(&inst->complete, K_MSEC(EWL_TIMEOUT))) {
		uint32_t irq_status = sys_read32(config->reg + BASE_HEncIRQ);

		LOG_ERR("timeout, status=0x%x", irq_status);
		return EWL_HW_WAIT_TIMEOUT;
	}

	LOG_DBG("encoding = %d ms", k_ticks_to_ms_ceil32(sys_clock_tick_get_32() - start));

	/* The hardware wrote the library's buffers: drop what the data cache holds of them */
	for (uint32_t i = 0; i < MEM_CHUNKS; i++) {
		if (inst->chunks[i] != NULL) {
			sys_cache_data_invd_range(inst->aligned_chunks[i],
						  inst->chunk_cpu_sizes[i]);
		}
	}

	/* get the number of completed slices from ASIC registers. */
	if (slices_ready != NULL) {
		*slices_ready = FIELD_GET(NUM_SLICES_READY_MASK,
					  sys_read32(config->reg + BASE_HEncControl7));
		LOG_DBG("slices=%d", *slices_ready);
	}

	return EWL_OK;
}

void EWLassert(bool expr, const char *str_expr, const char *file, unsigned int line)
{
	__ASSERT(expr, "ASSERTION FAIL [%s] @ %s:%d", str_expr, file, line);
}

/* Set CONFIG_VC8000NANOE_LOG_LEVEL_DBG to enable library tracing */
void EWLtrace(const char *s)
{
	printk("%s\n", s);
}

void EWLtraceparam(const char *fmt, const char *param, unsigned int val)
{
	printk(fmt, param, val);
}

static int stm32_venc_enable_clock(const struct device *dev)
{
	const struct stm32_venc_config *config = dev->config;
	const struct device *clk = DEVICE_DT_GET(STM32_CLOCK_CONTROL_NODE);

	if (clock_control_on(clk, (clock_control_subsys_t)&config->pclken) != 0) {
		return -EIO;
	}

#if defined(CONFIG_SOC_SERIES_STM32N6X)
	/*
	 * Workaround for erratum "Unable to enable VENC clock independently":
	 * the APB5 clock must be explicitly enabled in addition to VENCEN bit.
	 * Refer to the STM32N6xxxx device Errata Sheet for details (ES0620).
	 */
	LL_BUS_EnableClock(LL_APB5);
	LL_BUS_EnableClockLowPower(LL_APB5);
#endif

	return 0;
}

/*
 * The encoder codes Y'CbCr input as it is, so the stream has the colorimetry of the input. It
 * converts RGB input to full range Y'CbCr with the BT.601 matrix, which encoder_prepare() selects
 * (H264ENC_RGBTOYUV_BT601 scales neither Y' nor CbCr).
 */
static void stm32_venc_set_out_colorimetry(struct stm32_venc_data *data)
{
	const struct video_format *in = &data->in_fmt;
	struct video_format *out = &data->out_fmt;

	out->colorspace = in->colorspace;
	out->xfer_func = in->xfer_func;

	if (VIDEO_FMT_IS_RGB(in->pixelformat)) {
		out->ycbcr_enc = VIDEO_YCBCR_ENC_601;
		out->quantization = VIDEO_QUANTIZATION_FULL_RANGE;
	} else {
		out->ycbcr_enc = in->ycbcr_enc;
		out->quantization = in->quantization;
	}
}

static bool stm32_venc_full_range(const struct video_format *out)
{
	enum video_quantization quantization = out->quantization;

	if (quantization == VIDEO_QUANTIZATION_DEFAULT) {
		quantization =
			VIDEO_MAP_QUANTIZATION_DEFAULT(false, out->colorspace, out->ycbcr_enc);
	}

	return quantization == VIDEO_QUANTIZATION_FULL_RANGE;
}

static int stm32_venc_set_fmt(const struct device *dev, struct video_format *fmt)
{
	struct stm32_venc_data *data = dev->data;

	if (fmt->type == VIDEO_BUF_TYPE_INPUT) {
		if ((fmt->pixelformat != VIDEO_PIX_FMT_NV12) &&
		    (fmt->pixelformat != VIDEO_PIX_FMT_RGB565)) {
			LOG_ERR("invalid input pixel format");
			return -EINVAL;
		}

		fmt->pitch = fmt->width * video_bits_per_pixel(fmt->pixelformat) / BITS_PER_BYTE;
		data->in_fmt = *fmt;
		stm32_venc_set_out_colorimetry(data);
	} else {
		if (fmt->pixelformat != VIDEO_PIX_FMT_H264) {
			LOG_ERR("invalid output pixel format");
			return -EINVAL;
		}

		fmt->size = ROUND_UP(fmt->width * fmt->height / VENC_ESTIMATED_COMPRESSION_RATIO,
				     ALIGNMENT_INCR);

		data->out_fmt = *fmt;
		/* The colorimetry of the stream comes from the input */
		stm32_venc_set_out_colorimetry(data);
		*fmt = data->out_fmt;
	}

	return 0;
}

static int stm32_venc_get_fmt(const struct device *dev, struct video_format *fmt)
{
	struct stm32_venc_data *data = dev->data;

	if (fmt->type == VIDEO_BUF_TYPE_INPUT) {
		*fmt = data->in_fmt;
	} else {
		*fmt = data->out_fmt;
	}

	return 0;
}

static int stm32_venc_apply_rate_ctrl(struct stm32_venc_data *data, bool reset_qp)
{
	const struct video_ctrl *c = data->ctrls;
	H264EncRateCtrl rc = {0};
	H264EncRet h264ret;

	h264ret = H264EncGetRateCtrl(data->encoder, &rc);
	if (h264ret != H264ENC_OK) {
		LOG_ERR("H264EncGetRateCtrl error=%d", h264ret);
		return -EIO;
	}

	rc.mbRc = c[VENC_CTRL_MB_RC_ENABLE].val;
	rc.pictureSkip = 0;
	rc.gopLen = c[VENC_CTRL_GOP_SIZE].val > 0 ? c[VENC_CTRL_GOP_SIZE].val : VENC_MAX_GOP_SIZE;

	if (c[VENC_CTRL_FRAME_RC_ENABLE].val != 0) {
		rc.pictureRc = 1;
		rc.hrd = (c[VENC_CTRL_BITRATE_MODE].val == VIDEO_CODEC_BITRATE_MODE_CBR) ? 1 : 0;
		rc.bitPerSecond = c[VENC_CTRL_BITRATE].val;
		rc.fixedIntraQp = 0;
		rc.qpMin = c[VENC_CTRL_MIN_QP].val;
		rc.qpMax = c[VENC_CTRL_MAX_QP].val;
		rc.qpHdr = reset_qp ? -1
				    : CLAMP(rc.qpHdr, c[VENC_CTRL_MIN_QP].val,
					    c[VENC_CTRL_MAX_QP].val);
	} else {
		rc.pictureRc = 0;
		rc.hrd = 0;
		rc.qpHdr = c[VENC_CTRL_P_QP].val;
		rc.fixedIntraQp = c[VENC_CTRL_I_QP].val;
		rc.qpMin = 0;
		rc.qpMax = VENC_MAX_QP;
	}

	h264ret = H264EncSetRateCtrl(data->encoder, &rc);
	if (h264ret == H264ENC_INVALID_STATUS) {
		return -EBUSY;
	}
	if (h264ret == H264ENC_INVALID_ARGUMENT) {
		return -EINVAL;
	}
	if (h264ret != H264ENC_OK) {
		LOG_ERR("H264EncSetRateCtrl error=%d", h264ret);
		return -EIO;
	}

	return 0;
}

static int encoder_prepare(struct stm32_venc_data *data)
{
	const struct video_ctrl *c = data->ctrls;
	H264EncRet h264ret;
	H264EncConfig cfg = {0};
	H264EncPreProcessingCfg preproc_cfg = {0};
	H264EncCodingCtrl codingctrl_cfg = {0};
	struct stm32_venc_ewl *inst = &ewl_instance;
	int ret;

	data->frame_nb = 0;
	data->gop_idx = 0;
	inst->irq_cnt = 0;
	inst->irq_fuse_cnt = 0;

	/* set config to 1 reference frame */
	cfg.refFrameAmount = 1;
	/* frame rate */
	cfg.frameRateDenom = data->frmival.numerator;
	cfg.frameRateNum = data->frmival.denominator;
	/* image resolution */
	cfg.width = data->out_fmt.width;
	cfg.height = data->out_fmt.height;
	/* stream type */
	cfg.streamType = H264ENC_BYTE_STREAM;

	/* encoding level */
	cfg.level = stm32_venc_levels[c[VENC_CTRL_H264_LEVEL].val];
	cfg.svctLevel = 0;
	cfg.viewMode = H264ENC_BASE_VIEW_SINGLE_BUFFER;

	h264ret = H264EncInit(&cfg, &data->encoder);
	if (h264ret != H264ENC_OK) {
		LOG_ERR("H264EncInit error=%d", h264ret);
		return -EIO;
	}

	/* set format conversion for preprocessing */
	h264ret = H264EncGetPreProcessing(data->encoder, &preproc_cfg);
	if (h264ret != H264ENC_OK) {
		LOG_ERR("H264EncGetPreProcessing error=%d", h264ret);
		ret = -EIO;
		goto err;
	}
	preproc_cfg.inputType = to_h264pixfmt(data->in_fmt.pixelformat);
	/* The library default, set explicitly: stm32_venc_set_out_colorimetry() reports it */
	preproc_cfg.colorConversion.type = H264ENC_RGBTOYUV_BT601;
	h264ret = H264EncSetPreProcessing(data->encoder, &preproc_cfg);
	if (h264ret != H264ENC_OK) {
		LOG_ERR("H264EncSetPreProcessing error=%d", h264ret);
		ret = -EIO;
		goto err;
	}

	/* setup coding ctrl */
	h264ret = H264EncGetCodingCtrl(data->encoder, &codingctrl_cfg);
	if (h264ret != H264ENC_OK) {
		LOG_ERR("H264EncGetCodingCtrl error=%d", h264ret);
		ret = -EIO;
		goto err;
	}

	codingctrl_cfg.idrHeader = c[VENC_CTRL_PREPEND_SPSPPS].val;
	/* Signaled in the VUI as video_full_range_flag */
	codingctrl_cfg.videoFullRange = stm32_venc_full_range(&data->out_fmt) ? 1U : 0U;
	switch (c[VENC_CTRL_H264_PROFILE].val) {
	case VIDEO_H264_PROFILE_CONSTRAINED_BASELINE:
		codingctrl_cfg.enableCabac = 0;
		codingctrl_cfg.transform8x8Mode = 0;
		break;
	case VIDEO_H264_PROFILE_MAIN:
		codingctrl_cfg.enableCabac = 1;
		codingctrl_cfg.transform8x8Mode = 0;
		break;
	case VIDEO_H264_PROFILE_HIGH:
		codingctrl_cfg.enableCabac = 1;
		codingctrl_cfg.transform8x8Mode = 2;
		break;
	default:
		ret = -ENOTSUP;
		goto err;
	}

	h264ret = H264EncSetCodingCtrl(data->encoder, &codingctrl_cfg);
	if (h264ret != H264ENC_OK) {
		LOG_ERR("H264EncSetCodingCtrl error=%d", h264ret);
		ret = -EIO;
		goto err;
	}

	ret = stm32_venc_apply_rate_ctrl(data, true);
	if (ret < 0) {
		goto err;
	}

	return 0;

err:
	H264EncRelease(data->encoder);
	data->encoder = NULL;
	return ret;
}

static int encoder_end(struct stm32_venc_data *data)
{
	struct stm32_venc_ewl *inst = &ewl_instance;
	H264EncIn enc_in = {0};
	H264EncOut enc_out = {0};

	if (data->encoder != NULL) {
		H264EncStrmEnd(data->encoder, &enc_in, &enc_out);
		H264EncRelease(data->encoder);
		data->encoder = NULL;
		inst->mem_cnt = 0;
	}

	return 0;
}

/* Create the encoder and start a stream, its header in @output; on failure leave no encoder */
static int encoder_start(struct stm32_venc_data *data, struct video_buffer *output)
{
	H264EncRet h264ret;
	H264EncIn enc_in = {0};
	H264EncOut enc_out = {0};
	int ret;

	ret = encoder_prepare(data);
	if (ret < 0) {
		goto error;
	}

	enc_in.pOutBuf = (uint32_t *)output->buffer;
	enc_in.busOutBuf = (uint32_t)enc_in.pOutBuf;
	enc_in.outBufSize = output->size;

	/* create stream */
	h264ret = H264EncStrmStart(data->encoder, &enc_in, &enc_out);
	if (h264ret != H264ENC_OK) {
		LOG_ERR("H264EncStrmStart error=%d", h264ret);
		ret = -EIO;
		goto error;
	}

	output->bytesused = enc_out.streamSize;
	LOG_DBG("SPS/PPS generated, size= %d", output->bytesused);

	data->resync = true;

	return 0;

error:
	encoder_end(data);

	return ret;
}

static int encode_frame(struct stm32_venc_data *data)
{
	int ret = 0;
	H264EncRet h264ret = H264ENC_FRAME_READY;
	struct video_buffer *input;
	struct video_buffer *output;
	H264EncIn enc_in = {0};
	H264EncOut enc_out = {0};
	struct stm32_venc_ewl *inst = &ewl_instance;

	uint32_t gop;
	bool is_idr;

	if (k_fifo_is_empty(&data->in_fifo_in) || k_fifo_is_empty(&data->out_fifo_in)) {
		/* Encoding deferred to next buffer queueing */
		return 0;
	}

	input = k_fifo_get(&data->in_fifo_in, K_NO_WAIT);
	output = k_fifo_get(&data->out_fifo_in, K_NO_WAIT);

	if (data->encoder == NULL) {
		ret = encoder_start(data, output);

		/*
		 * Output buffer is now filled with SPS/PPS header, return it to application.
		 * Input buffer is dropped to not introduce latency.
		 */
		goto out;
	}

	gop = (uint32_t)data->ctrls[VENC_CTRL_GOP_SIZE].val;
	is_idr = data->frame_nb == 0 || data->resync || (gop > 0 && data->gop_idx >= gop);

	enc_in.timeIncrement = (data->frame_nb == 0) ? 0U : data->frmival.numerator;

	if (is_idr) {
		/* if frame is the first or resync needed: set as intra coded */
		enc_in.codingType = H264ENC_INTRA_FRAME;
		data->resync = false;
		data->gop_idx = 0;

		LOG_DBG("frames=%d irq=%d fuse=%d", data->frame_nb, inst->irq_cnt,
			inst->irq_fuse_cnt);
	} else {
		/* if there was a frame previously, set as predicted */
		enc_in.codingType = H264ENC_PREDICTED_FRAME;
	}

	enc_in.ipf = H264ENC_REFERENCE_AND_REFRESH;
	enc_in.ltrf = H264ENC_REFERENCE;

	/* set input buffers to structures */
	enc_in.busLuma = (ptr_t)input->buffer;
	enc_in.busChromaU = (ptr_t)enc_in.busLuma + data->in_fmt.width * data->in_fmt.height;

	enc_in.pOutBuf = (uint32_t *)output->buffer;
	enc_in.busOutBuf = (uint32_t)enc_in.pOutBuf;
	enc_in.outBufSize = output->size;
	enc_out.streamSize = 0;

	/* The hardware reads the frame: write out what the application left in the data cache */
	sys_cache_data_flush_range(input->buffer, input->bytesused);

	ewl_instance.out_vbuf = output;
	h264ret = H264EncStrmEncode(data->encoder, &enc_in, &enc_out, NULL, NULL, NULL);
	ewl_instance.out_vbuf = NULL;
	output->bytesused = enc_out.streamSize;

	/*
	 * The hardware wrote the coded frame: drop what the data cache holds of it, after
	 * writing out what the library appended with the CPU.
	 */
	if (enc_out.streamSize != 0) {
		sys_cache_data_flush_and_invd_range(output->buffer, enc_out.streamSize);
	}
	LOG_DBG("output=%p, enc_out.streamSize=%d", output, enc_out.streamSize);

	switch (h264ret) {
	case H264ENC_FRAME_READY:
		/* save stream */
		if (enc_out.streamSize == 0) {
			/* Nothing encoded */
			data->resync = true;
			goto out;
		}
		output->bytesused = enc_out.streamSize;
		break;
	case H264ENC_OUTPUT_BUFFER_OVERFLOW:
		/*
		 * The coded frame did not fit in the output buffer and the library discarded it;
		 * with its single reference buffer it codes the next frame intra. Ask for that too
		 * and hand the output buffer back empty, as when nothing was coded, so the caller
		 * still gets one output per input.
		 */
		LOG_WRN_RATELIMIT("frame %u exceeds the %u-byte output buffer: frame dropped",
				  data->frame_nb, output->size);
		data->resync = true;
		output->bytesused = 0;
		goto out;
	case H264ENC_FUSE_ERROR:
		LOG_ERR("H264EncStrmEncode error=%d", h264ret);

		LOG_ERR("DCMIPP and VENC desync at frame %d, restart the video", data->frame_nb);
		encoder_end(data);

		ret = encoder_start(data, output);
		goto out;
	default:
		LOG_ERR("H264EncStrmEncode error=%d", h264ret);
		LOG_ERR("error encoding frame %d", data->frame_nb);

		encoder_end(data);

		(void)encoder_start(data, output);

		ret = -EIO;
		goto out;
	}

	data->frame_nb++;
	data->gop_idx++;

out:
	k_fifo_put(&data->in_fifo_out, input);
	k_fifo_put(&data->out_fifo_out, output);

	return ret;
}

static int stm32_venc_set_stream(const struct device *dev, bool enable, enum video_buf_type type)
{
	struct stm32_venc_data *data = dev->data;
	struct stm32_venc_ewl *inst = &ewl_instance;

	ARG_UNUSED(type);

	k_mutex_lock(&data->lock, K_FOREVER);

	data->streaming = enable;
	if (!enable) {
		/* Stop VENC */
		encoder_end(data);
		LOG_DBG("frames=%d irq=%d fuse=%d", data->frame_nb, inst->irq_cnt,
			inst->irq_fuse_cnt);
	}

	k_mutex_unlock(&data->lock);

	return 0;
}

static int stm32_venc_enqueue(const struct device *dev, struct video_buffer *vbuf)
{
	struct stm32_venc_data *data = dev->data;
	int ret = 0;

	k_mutex_lock(&data->lock, K_FOREVER);

	if (vbuf->type == VIDEO_BUF_TYPE_INPUT) {
		k_fifo_put(&data->in_fifo_in, vbuf);
	} else {
		k_fifo_put(&data->out_fifo_in, vbuf);
	}

	ret = encode_frame(data);

	k_mutex_unlock(&data->lock);
	return ret;
}

static int stm32_venc_dequeue(const struct device *dev, struct video_buffer **vbuf,
			      k_timeout_t timeout)
{
	struct stm32_venc_data *data = dev->data;
	int ret = 0;

	k_mutex_lock(&data->lock, K_FOREVER);

	if ((*vbuf)->type == VIDEO_BUF_TYPE_INPUT) {
		*vbuf = k_fifo_get(&data->in_fifo_out, timeout);
	} else {
		*vbuf = k_fifo_get(&data->out_fifo_out, timeout);
	}

	if (*vbuf == NULL) {
		ret = -EAGAIN;
		goto out;
	}

out:
	k_mutex_unlock(&data->lock);
	return ret;
}

ISR_DIRECT_DECLARE(stm32_venc_isr)
{
	struct stm32_venc_ewl *inst = &ewl_instance;
	const struct stm32_venc_config *config = inst->config;
	uint32_t hw_handshake_status =
		IS_BIT_SET(sys_read32(config->reg + BASE_HEncInstantInput), LOW_LATENCY_HW_ITF_EN);
	uint32_t irq_status = sys_read32(config->reg + BASE_HEncIRQ);

	inst->irq_status = irq_status;
	inst->irq_cnt++;

	if (hw_handshake_status == 0 && (irq_status & ASIC_STATUS_FUSE) != 0) {
		sys_write32(ASIC_STATUS_FUSE | ASIC_IRQ_LINE, config->reg + BASE_HEncIRQ);
		/* read back the IRQ status to update its value */
		irq_status = sys_read32(config->reg + BASE_HEncIRQ);
		inst->irq_fuse_cnt++;
	}

	if (irq_status != 0U) {
		/* status flag is raised,
		 * clear the ones that the IRQ needs to clear
		 * and signal to EWLWaitHwRdy
		 */
		sys_write32(ASIC_STATUS_SLICE_READY | ASIC_IRQ_LINE, config->reg + BASE_HEncIRQ);

		k_sem_give(&inst->complete);
	}

	return 0;
}

#define VENC_FORMAT_CAP(pixfmt)                \
	{                                      \
		.pixelformat = pixfmt,         \
		.width_min = 48,               \
		.width_max = 1920,             \
		.height_min = 48,              \
		.height_max = 1088,            \
		.width_step = 16,              \
		.height_step = 16,             \
	}

static const struct video_format_cap in_fmts[] = {
	VENC_FORMAT_CAP(VIDEO_PIX_FMT_NV12),
	VENC_FORMAT_CAP(VIDEO_PIX_FMT_RGB565),
	{0},
};

static const struct video_format_cap out_fmts[] = {
	VENC_FORMAT_CAP(VIDEO_PIX_FMT_H264),
	{0},
};

static int stm32_venc_get_caps(const struct device *dev, struct video_caps *caps)
{
	if (caps->type == VIDEO_BUF_TYPE_INPUT) {
		caps->format_caps = in_fmts;
	} else {
		caps->format_caps = out_fmts;
	}

	/* VENC produces full frames */
	caps->min_vbuf_count = 1;

	return 0;
}

static int stm32_venc_set_frmival(const struct device *dev, struct video_frmival *frmival)
{
	struct stm32_venc_data *data = dev->data;
	uint32_t num, den, gcd;

	if (frmival->numerator == 0 || frmival->denominator == 0) {
		return -EINVAL;
	}

	gcd = sys_gcd(frmival->numerator, frmival->denominator);
	num = frmival->numerator / gcd;
	den = frmival->denominator / gcd;

	if (num > den && !(num == 1001 && den == 1000)) {
		num = 1;
		den = 1;
	} else if (den > VENC_MAX_FRAMERATE) {
		num = MAX(1U, (uint32_t)DIV_ROUND_CLOSEST((uint64_t)num * VENC_MAX_FRAMERATE, den));
		den = VENC_MAX_FRAMERATE;
		gcd = sys_gcd(num, den);
		num /= gcd;
		den /= gcd;
	} else {
		/* Already within the supported range */
	}

	k_mutex_lock(&data->lock, K_FOREVER);
	if (data->streaming) {
		k_mutex_unlock(&data->lock);
		return -EBUSY;
	}

	frmival->numerator = num;
	frmival->denominator = den;
	data->frmival = *frmival;
	k_mutex_unlock(&data->lock);

	return 0;
}

static int stm32_venc_get_frmival(const struct device *dev, struct video_frmival *frmival)
{
	struct stm32_venc_data *data = dev->data;

	k_mutex_lock(&data->lock, K_FOREVER);
	*frmival = data->frmival;
	k_mutex_unlock(&data->lock);

	return 0;
}

static int stm32_venc_enum_frmival(const struct device *dev, struct video_frmival_enum *fie)
{
	const struct video_format_cap *caps;
	size_t idx;
	int ret;

	ARG_UNUSED(dev);

	if (fie->format == NULL) {
		return -EINVAL;
	}

	if (fie->index >= 1) {
		return -EINVAL;
	}

	caps = (fie->format->type == VIDEO_BUF_TYPE_INPUT) ? in_fmts : out_fmts;
	ret = video_format_caps_index(caps, fie->format, &idx);
	if (ret < 0) {
		return ret;
	}

	fie->type = VIDEO_FRMIVAL_TYPE_STEPWISE;
	fie->stepwise.min.numerator = 1;
	fie->stepwise.min.denominator = VENC_MAX_FRAMERATE;
	fie->stepwise.max.numerator = 1;
	fie->stepwise.max.denominator = 1;
	fie->stepwise.step.numerator = 1;
	fie->stepwise.step.denominator = VENC_MAX_FRAMERATE;

	return 0;
}

static int stm32_venc_set_ctrl(const struct device *dev, uint32_t id)
{
	struct stm32_venc_data *data = dev->data;
	struct video_ctrl *c = data->ctrls;
	int ret = 0;

	k_mutex_lock(&data->lock, K_FOREVER);

	switch (id) {
	case VIDEO_CID_CODEC_FORCE_KEY_FRAME:
		data->resync = true;
		break;
	case VIDEO_CID_H264_PROFILE:
		if (c[VENC_CTRL_H264_PROFILE].val != VIDEO_H264_PROFILE_CONSTRAINED_BASELINE &&
		    c[VENC_CTRL_H264_PROFILE].val != VIDEO_H264_PROFILE_MAIN &&
		    c[VENC_CTRL_H264_PROFILE].val != VIDEO_H264_PROFILE_HIGH) {
			ret = -ENOTSUP;
			break;
		}
		if (data->streaming) {
			ret = -EBUSY;
		}
		break;
	case VIDEO_CID_CODEC_BITRATE_MODE:
	case VIDEO_CID_CODEC_FRAME_RC_ENABLE:
	case VIDEO_CID_CODEC_MB_RC_ENABLE:
	case VIDEO_CID_CODEC_HEADER_MODE:
	case VIDEO_CID_H264_LEVEL:
	case VIDEO_CID_CODEC_PREPEND_SPSPPS_TO_IDR:
		if (data->streaming) {
			ret = -EBUSY;
		}
		break;
	case VIDEO_CID_H264_MIN_QP:
	case VIDEO_CID_H264_MAX_QP:
		if (c[VENC_CTRL_MIN_QP].val > c[VENC_CTRL_MAX_QP].val) {
			ret = -EINVAL;
			break;
		}
		__fallthrough;
	case VIDEO_CID_CODEC_GOP_SIZE:
	case VIDEO_CID_CODEC_BITRATE:
	case VIDEO_CID_H264_I_FRAME_QP:
	case VIDEO_CID_H264_P_FRAME_QP:
		if (!data->streaming) {
			break;
		}
		if (c[VENC_CTRL_FRAME_RC_ENABLE].val != 0 &&
		    c[VENC_CTRL_BITRATE_MODE].val == VIDEO_CODEC_BITRATE_MODE_CBR) {
			ret = -EBUSY;
			break;
		}
		if (data->encoder != NULL) {
			ret = stm32_venc_apply_rate_ctrl(data, id == VIDEO_CID_CODEC_BITRATE);
		}
		break;
	default:
		ret = -ENOTSUP;
		break;
	}

	k_mutex_unlock(&data->lock);

	return ret;
}

static DEVICE_API(video, stm32_venc_driver_api) = {
	.set_format = stm32_venc_set_fmt,
	.get_format = stm32_venc_get_fmt,
	.set_stream = stm32_venc_set_stream,
	.enqueue = stm32_venc_enqueue,
	.dequeue = stm32_venc_dequeue,
	.get_caps = stm32_venc_get_caps,
	.set_ctrl = stm32_venc_set_ctrl,
	.set_frmival = stm32_venc_set_frmival,
	.get_frmival = stm32_venc_get_frmival,
	.enum_frmival = stm32_venc_enum_frmival,
};

static void stm32_venc_irq_config_func(const struct device *dev)
{
	IRQ_DIRECT_CONNECT(DT_INST_IRQN(0), DT_INST_IRQ(0, priority), stm32_venc_isr, 0);
	irq_enable(DT_INST_IRQN(0));
}

static struct stm32_venc_data stm32_venc_data_0 = {
	.ctrls[VENC_CTRL_GOP_SIZE] = {.id = VIDEO_CID_CODEC_GOP_SIZE,
				      .range = {.max = VENC_MAX_GOP_SIZE,
						.def = VENC_DEFAULT_GOP_SIZE}},
	.ctrls[VENC_CTRL_BITRATE_MODE] = {.id = VIDEO_CID_CODEC_BITRATE_MODE,
					  .range = {.max = VIDEO_CODEC_BITRATE_MODE_CBR,
						    .def = VIDEO_CODEC_BITRATE_MODE_VBR}},
	.ctrls[VENC_CTRL_BITRATE] = {.id = VIDEO_CID_CODEC_BITRATE,
				     .range = {.min = VENC_MIN_BITRATE,
					       .max = VENC_MAX_BITRATE,
					       .def = VENC_DEFAULT_BITRATE}},
	.ctrls[VENC_CTRL_FRAME_RC_ENABLE] = {.id = VIDEO_CID_CODEC_FRAME_RC_ENABLE},
	.ctrls[VENC_CTRL_HEADER_MODE] = {.id = VIDEO_CID_CODEC_HEADER_MODE,
					 .menu = stm32_venc_header_mode},
	.ctrls[VENC_CTRL_MB_RC_ENABLE] = {.id = VIDEO_CID_CODEC_MB_RC_ENABLE},
	.ctrls[VENC_CTRL_FORCE_KEY_FRAME] = {.id = VIDEO_CID_CODEC_FORCE_KEY_FRAME},
	.ctrls[VENC_CTRL_I_QP] = {.id = VIDEO_CID_H264_I_FRAME_QP,
				  .range = {.min = 1, .max = VENC_MAX_QP, .def = VENC_DEFAULT_QP}},
	.ctrls[VENC_CTRL_P_QP] = {.id = VIDEO_CID_H264_P_FRAME_QP,
				  .range = {.max = VENC_MAX_QP, .def = VENC_DEFAULT_QP}},
	.ctrls[VENC_CTRL_MIN_QP] = {.id = VIDEO_CID_H264_MIN_QP,
				    .range = {.max = VENC_MAX_QP, .def = VENC_DEFAULT_MIN_QP}},
	.ctrls[VENC_CTRL_MAX_QP] = {.id = VIDEO_CID_H264_MAX_QP,
				    .range = {.max = VENC_MAX_QP, .def = VENC_MAX_QP}},
	.ctrls[VENC_CTRL_H264_LEVEL] = {.id = VIDEO_CID_H264_LEVEL,
					.range = {.max = VIDEO_H264_LEVEL_5_1,
						  .def = VIDEO_H264_LEVEL_4_0}},
	.ctrls[VENC_CTRL_H264_PROFILE] = {.id = VIDEO_CID_H264_PROFILE,
					  .range = {.max = VIDEO_H264_PROFILE_HIGH,
						    .def = VIDEO_H264_PROFILE_MAIN}},
	.ctrls[VENC_CTRL_PREPEND_SPSPPS] = {.id = VIDEO_CID_CODEC_PREPEND_SPSPPS_TO_IDR},
};

static const struct stm32_venc_config stm32_venc_config_0 = {
	.reg = DT_INST_REG_ADDR(0),
	.pclken = STM32_DT_INST_CLOCK_INFO(0),
	.reset = RESET_DT_SPEC_INST_GET_BY_IDX(0, 0),
	.irq_config = stm32_venc_irq_config_func,
};

static int stm32_venc_init(const struct device *dev)
{
	const struct stm32_venc_config *config = dev->config;
	struct stm32_venc_data *data = dev->data;
	int err;

#if defined(CONFIG_VIDEO_STM32_VENC_HEAP_ALLOC)
	/* Initialize the VENC internal buffers dedicated HEAP */
	k_heap_init(&venc_pool, venc_pool_mem,
		    MAX(CONFIG_VIDEO_STM32_VENC_HEAP_SIZE, Z_HEAP_MIN_SIZE));
#endif

	/* Enable VENC clock */
	err = stm32_venc_enable_clock(dev);
	if (err < 0) {
		LOG_ERR("clock enabling failed.");
		return err;
	}

	/* Reset VENC */
	if (!device_is_ready(config->reset.dev)) {
		LOG_ERR("reset controller not ready");
		return -ENODEV;
	}
	reset_line_toggle_dt(&config->reset);

	data->dev = dev;
	k_mutex_init(&data->lock);
	k_fifo_init(&data->in_fifo_in);
	k_fifo_init(&data->in_fifo_out);
	k_fifo_init(&data->out_fifo_in);
	k_fifo_init(&data->out_fifo_out);

	/* Run IRQ init */
	config->irq_config(dev);

	LOG_DBG("CPU frequency    : %d", HAL_RCC_GetCpuClockFreq() / 1000000);
	LOG_DBG("sysclk frequency : %d", HAL_RCC_GetSysClockFreq() / 1000000);
	LOG_DBG("pclk5 frequency  : %d", HAL_RCC_GetPCLK5Freq() / 1000000);

	/* default input */
	data->in_fmt.width = VENC_DEFAULT_WIDTH;
	data->in_fmt.height = VENC_DEFAULT_HEIGHT;
	data->in_fmt.pixelformat = VENC_DEFAULT_IN_FMT;
	data->in_fmt.pitch = data->in_fmt.width;

	/* default output */
	data->out_fmt.width = VENC_DEFAULT_WIDTH;
	data->out_fmt.height = VENC_DEFAULT_HEIGHT;
	data->out_fmt.pixelformat = VENC_DEFAULT_OUT_FMT;

	/* default frame interval */
	data->frmival.numerator = 1;
	data->frmival.denominator = VENC_DEFAULT_FRAMERATE;

	/* store config for register accesses */
	ewl_instance.config = config;

	err = video_register_ctrls(data->ctrls, ARRAY_SIZE(data->ctrls), dev);
	if (err < 0) {
		LOG_ERR("failed to register controls: %d", err);
		return err;
	}

	LOG_DBG("%s inited", dev->name);

	return 0;
}

DEVICE_DT_INST_DEFINE(0, &stm32_venc_init, NULL, &stm32_venc_data_0, &stm32_venc_config_0,
		      POST_KERNEL, CONFIG_VIDEO_INIT_PRIORITY, &stm32_venc_driver_api);

VIDEO_DEVICE_DEFINE(stm32_venc_0, DEVICE_DT_INST_GET(0), NULL);

/*
 * Copyright (c) 2023-2024 Analog Devices, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT adi_max32_adc

#include <errno.h>
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/adc.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/clock_control/adi_max32_clock_control.h>
#include <zephyr/sys/util.h>
#include <zephyr/sys/byteorder.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(adc_max32, CONFIG_ADC_LOG_LEVEL);

#include <wrap_max32_adc.h>

#define ADC_CONTEXT_USES_KERNEL_TIMER
#include "adc_context.h"

#include "adc_common.h"

/* reference voltage for the ADC */
#define MAX32_ADC_VREF_MV DT_INST_PROP(0, vref_mv)

#define ADC_MAX32_INT_FIFO_LVL_MSK      BIT(7)
#define ADC_MAX32_SAMPLE_SIZE           2

enum adc_max32_fifo_format {
	ADC_MAX32_DATA_STATUS_FIFO,
	ADC_MAX32_DATA_ONLY_FIFO,
	ADC_MAX32_RAW_DATA_ONLY_FIFO,
};

struct max32_adc_config {
	uint8_t channel_count;
	mxc_adc_regs_t *regs;
	int clock_divider;
	int track_count;
	int idle_count;
	const struct pinctrl_dev_config *pctrl;
	const struct device *clock;
	struct max32_perclk perclk;
	void (*irq_func)(void);
};

struct max32_adc_data {
	const struct device *dev;
	struct adc_context ctx;
	uint16_t *buffer;
	uint16_t *repeat_buffer;
	uint32_t channels;
	uint32_t sample_channels;
	const uint8_t resolution;
#ifdef CONFIG_ADC_MAX32_STREAM
	/* Read waiting for the next FIFO level interrupt */
	struct rtio_iodev_sqe *sqe;
	/* Protects sqe and streaming */
	struct k_spinlock lock;
	/* Converting continuously; holds the context lock */
	bool streaming;
	uint8_t stream_channel;
#endif /* CONFIG_ADC_MAX32_STREAM */
};


#ifdef CONFIG_ADC_MAX32_STREAM
/** MAX32 qscale modes */
enum max32_qscale_modes {
	MAX32_12B_MODE = 0,
};

struct adc_max32_fifo_config {
	enum adc_max32_fifo_format fifo_format;
	uint16_t fifo_samples;
};

/* Stream buffer: this header, then sample_count 16-bit codes */
struct adc_max32_fifo_data {
	uint64_t timestamp;
	uint16_t vref_mv;
	uint8_t channel;
	uint8_t sample_count;
} __attribute__((__packed__));
#endif /* CONFIG_ADC_MAX32_STREAM */

#ifdef CONFIG_ADC_ASYNC
static void adc_complete_cb(void *req, int error)
{
	ARG_UNUSED(req);
	ARG_UNUSED(error);
}
#endif /* CONFIG_ADC_ASYNC */

static void adc_max32_start_channel(const struct device *dev)
{
	struct max32_adc_data *data = dev->data;
	int ret = 0;

#if defined(CONFIG_ADC_ASYNC)
	if (data->ctx.asynchronous) {
		ret = Wrap_MXC_ADC_StartConversionAsync(&data->sample_channels, adc_complete_cb);
		if (ret < 0) {
			LOG_ERR("Error starting conversion (%d)", ret);
		}
	} else {
#endif /* CONFIG_ADC_ASYNC */
		while (data->sample_channels) {
			ret = Wrap_MXC_ADC_StartConversion(&data->sample_channels);
			if (ret < 0) {
				LOG_ERR("Error starting conversion (%d)", ret);
				return;
			}
			Wrap_MXC_ADC_GetData(&data->buffer);
		}

		Wrap_MXC_ADC_DisableConversion();
		adc_context_on_sampling_done(&data->ctx, dev);
#if defined(CONFIG_ADC_ASYNC)
	}
#endif /* CONFIG_ADC_ASYNC */
}

static void adc_context_start_sampling(struct adc_context *ctx)
{
	struct max32_adc_data *data = CONTAINER_OF(ctx, struct max32_adc_data, ctx);

	data->sample_channels = ctx->sequence.channels;
	data->repeat_buffer = data->buffer;

	adc_max32_start_channel(data->dev);
}

static void adc_context_update_buffer_pointer(struct adc_context *ctx, bool repeat_sampling)
{
	struct max32_adc_data *data = CONTAINER_OF(ctx, struct max32_adc_data, ctx);

	if (repeat_sampling) {
		data->buffer = data->repeat_buffer;
	}
}

static int start_read(const struct device *dev, const struct adc_sequence *seq)
{
	struct max32_adc_data *data = dev->data;
	int ret = 0;

	if (seq->resolution != data->resolution) {
		LOG_ERR("Unsupported resolution (%d)", seq->resolution);
		return -ENOTSUP;
	}
	if (seq->channels == 0) {
		return -EINVAL;
	}
	if ((data->channels & seq->channels) != seq->channels) {
		return -EINVAL;
	}

	ret = adc_sequence_validate_buffer(seq, POPCOUNT(seq->channels), sizeof(uint16_t));
	if (ret < 0) {
		return ret;
	}

	ret = Wrap_MXC_ADC_AverageConfig(seq->oversampling);
	if (ret != 0) {
		return -EINVAL;
	}

	data->buffer = seq->buffer;
	adc_context_start_read(&data->ctx, seq);

	return adc_context_wait_for_completion(&data->ctx);
}

static int adc_max32_read(const struct device *dev, const struct adc_sequence *seq)
{
	struct max32_adc_data *data = dev->data;
	int ret;

	adc_context_lock(&data->ctx, false, NULL);
	ret = start_read(dev, seq);
	adc_context_release(&data->ctx, ret);

	return ret;
}

#ifdef CONFIG_ADC_MAX32_STREAM
static int adc_max32_check_stream(const struct device *dev, const struct adc_sequence *seq)
{
	struct max32_adc_data *data = dev->data;

	if (seq == NULL || seq->channels == 0) {
		return -EINVAL;
	}
	if (seq->resolution != data->resolution) {
		LOG_ERR("Unsupported resolution (%d)", seq->resolution);
		return -ENOTSUP;
	}
	if ((data->channels & seq->channels) != seq->channels) {
		return -EINVAL;
	}
	/* The capture header describes one channel */
	if (POPCOUNT(seq->channels) != 1) {
		LOG_ERR("Streams one channel only");
		return -ENOTSUP;
	}

	return 0;
}

/* Called with the context lock held */
static int adc_max32_stream_start(const struct device *dev, const struct adc_sequence *seq)
{
	struct max32_adc_data *data = dev->data;

	if (Wrap_MXC_ADC_AverageConfig(seq->oversampling) != 0) {
		return -EINVAL;
	}

	data->stream_channel = find_lsb_set(seq->channels) - 1;
	data->sample_channels = seq->channels;
	if (Wrap_MXC_ADC_StartConversionAsyncStream(&data->sample_channels, adc_complete_cb) != 0) {
		return -EINVAL;
	}

	return 0;
}

/* Stop converting and release the context; ISR-safe */
static void adc_max32_stream_stop(const struct device *dev)
{
	const struct max32_adc_config *config = dev->config;
	struct max32_adc_data *data = dev->data;

	Wrap_MXC_ADC_DisableConversion();
	/* Disables interrupts and frees the HAL lock, if still in continuous mode */
	MXC_ADC_Free();
	config->regs->ctrl1 &= ~MXC_F_ADC_CTRL1_CNV_MODE;
	config->regs->fifodmactrl |= MXC_F_ADC_FIFODMACTRL_FLUSH;
	MXC_ADC_ClearFlags(0xFFFFFFFFU);
	adc_context_release(&data->ctx, 0);
}

void adc_max32_submit_stream(const struct device *dev, struct rtio_iodev_sqe *iodev_sqe)
{
	struct max32_adc_data *data = dev->data;
	const struct adc_read_config *read_cfg = iodev_sqe->sqe.iodev->data;
	k_spinlock_key_t key;
	bool running;
	int rc;

	rc = adc_max32_check_stream(dev, read_cfg->sequence);
	if (rc < 0) {
		rtio_iodev_sqe_err(iodev_sqe, rc);
		return;
	}

	key = k_spin_lock(&data->lock);
	if (data->sqe != NULL) {
		k_spin_unlock(&data->lock, key);
		rtio_iodev_sqe_err(iodev_sqe, -EBUSY);
		return;
	}
	data->sqe = iodev_sqe;
	running = data->streaming;
	k_spin_unlock(&data->lock, key);

	/* A multishot re-arms from the ISR while still converting */
	if (running) {
		return;
	}

	adc_context_lock(&data->ctx, false, NULL);

	/* Set before conversion starts so the first interrupt takes the stream path */
	key = k_spin_lock(&data->lock);
	data->streaming = true;
	k_spin_unlock(&data->lock, key);

	rc = adc_max32_stream_start(dev, read_cfg->sequence);
	if (rc < 0) {
		key = k_spin_lock(&data->lock);
		data->streaming = false;
		data->sqe = NULL;
		k_spin_unlock(&data->lock, key);

		LOG_ERR("Error starting conversion (%d)", rc);
		adc_context_release(&data->ctx, rc);
		rtio_iodev_sqe_err(iodev_sqe, rc);
	}
}

static const uint32_t adc_max32_resolution[] = {
	[MAX32_12B_MODE] = 12,
};

static int adc_max32_decoder_get_frame_count(const uint8_t *buffer, uint32_t channel,
			   uint16_t *frame_count)
{
	const struct adc_max32_fifo_data *hdr = (const struct adc_max32_fifo_data *)buffer;

	if (channel != hdr->channel) {
		return -ENOTSUP;
	}

	*frame_count = hdr->sample_count;

	return 0;
}

static int adc_max32_decoder_get_size_info(struct adc_dt_spec adc_spec, uint32_t channel,
					   size_t *base_size, size_t *frame_size)
{
	ARG_UNUSED(adc_spec);
	ARG_UNUSED(channel);

	*base_size = sizeof(struct adc_data);
	*frame_size = sizeof(struct adc_sample_data);

	return 0;
}

static int adc_max32_decoder_decode(const uint8_t *buffer, uint32_t channel, uint32_t *fit,
			  uint16_t max_count, void *data_out)
{
	const struct adc_max32_fifo_data *hdr = (const struct adc_max32_fifo_data *)buffer;
	const uint8_t *codes = buffer + sizeof(*hdr);
	struct adc_data *data = (struct adc_data *)data_out;
	uint64_t den = UINT64_C(1000) << adc_max32_resolution[MAX32_12B_MODE];
	uint16_t count = 0;

	if (channel != hdr->channel) {
		return -ENOTSUP;
	}

	if (*fit >= hdr->sample_count) {
		return 0;
	}

	data->header.base_timestamp_ns = hdr->timestamp;
	/* 32 because __builtin_clz takes a 32-bit unsigned int */
	data->shift = 32 - __builtin_clz(hdr->vref_mv);

	while (count < max_count && *fit < hdr->sample_count) {
		uint64_t num = ((uint64_t)sys_get_le16(codes + *fit * ADC_MAX32_SAMPLE_SIZE) *
				hdr->vref_mv) << (31 - data->shift);

		/* 125 KSPS - this can be calculated from
		 * cnt and idle dts parameters but it is hardcoded for now
		 */
		data->readings[count].timestamp_delta = *fit * (UINT32_C(1000000000) / 62500);
		data->readings[count].value = (q31_t)((num + den / 2) / den);
		(*fit)++;
		count++;
	}

	data->header.reading_count = count;

	return count;
}
#endif /* CONFIG_ADC_MAX32_STREAM */

#ifdef CONFIG_ADC_ASYNC
static int adc_max32_read_async(const struct device *dev, const struct adc_sequence *seq,
				struct k_poll_signal *async)
{
	struct max32_adc_data *data = dev->data;
	int ret;

	adc_context_lock(&data->ctx, true, async);
	ret = start_read(dev, seq);
	adc_context_release(&data->ctx, ret);

	return ret;
}
#endif /* CONFIG_ADC_ASYNC */

static int adc_max32_channel_setup(const struct device *dev, const struct adc_channel_cfg *cfg)
{
	const struct max32_adc_config *conf = dev->config;
	struct max32_adc_data *data = dev->data;
	wrap_mxc_adc_scale_t wrap_mxc_scale;
	uint8_t adc_reference;
	int ret = 0;

	if (cfg->channel_id >= conf->channel_count) {
		LOG_ERR("Invalid channel (%u)", cfg->channel_id);
		return -EINVAL;
	}

	if (cfg->acquisition_time != ADC_ACQ_TIME_DEFAULT) {
		LOG_ERR("Invalid channel acquisition time");
		return -EINVAL;
	}

	if (cfg->differential) {
		LOG_ERR("Differential sampling not supported");
		return -ENOTSUP;
	}

	switch (cfg->reference) {
	case ADC_REF_INTERNAL:
		adc_reference = ADI_MAX32_ADC_REF_INTERNAL;
		break;
	case ADC_REF_VDD_1_2:
		adc_reference = ADI_MAX32_ADC_REF_VDD_1_2;
		break;
	case ADC_REF_EXTERNAL0:
		adc_reference = ADI_MAX32_ADC_REF_EXT0;
		break;
	default:
		return -ENOTSUP;
	}
	ret = Wrap_MXC_ADC_ReferenceSelect(adc_reference);
	if (ret != 0) {
		LOG_ERR("Reference is not supported.");
		return -ENOTSUP;
	}

	switch (cfg->gain) {
	case ADC_GAIN_1_6:
		wrap_mxc_scale = WRAP_MXC_ADC_SCALE_6;
		break;
	case ADC_GAIN_1_4:
		wrap_mxc_scale = WRAP_MXC_ADC_SCALE_4;
		break;
	case ADC_GAIN_1_3:
		wrap_mxc_scale = WRAP_MXC_ADC_SCALE_3;
		break;
	case ADC_GAIN_1_2:
		wrap_mxc_scale = WRAP_MXC_ADC_SCALE_2;
		break;
	case ADC_GAIN_1:
		wrap_mxc_scale = WRAP_MXC_ADC_SCALE_1;
		break;
	case ADC_GAIN_2:
		wrap_mxc_scale = WRAP_MXC_ADC_SCALE_2X;
		break;
	default:
		return -ENOTSUP;
	}
	ret = Wrap_MXC_ADC_SetExtScale(wrap_mxc_scale);
	if (ret != 0) {
		LOG_ERR("Gain value is not supported.");
		return -ENOTSUP;
	}

	data->channels |= BIT(cfg->channel_id);
	return 0;
}

static int adc_max32_get_hal_clock(uint8_t clk_src)
{
	/* HAL clock selectors: 0 system clock, 1 external, 2 IBRO, 3 ERFO */
	switch (clk_src) {
	case ADI_MAX32_PRPH_CLK_SRC_SYSCLK:
	case ADI_MAX32_PRPH_CLK_SRC_PCLK:
		return 0;
	case ADI_MAX32_PRPH_CLK_SRC_EXTCLK:
		return 1;
	case ADI_MAX32_PRPH_CLK_SRC_IBRO:
		return 2;
	case ADI_MAX32_PRPH_CLK_SRC_ERFO:
		return 3;
	default:
		return -EINVAL;
	}
}

static int adc_max32_init(const struct device *dev)
{
	const struct max32_adc_config *config = dev->config;
	struct max32_adc_data *data = dev->data;
	uint32_t ret;
	int hal_clock = adc_max32_get_hal_clock(config->perclk.clk_src);

	if (hal_clock < 0) {
		return hal_clock;
	}

	wrap_mxc_adc_req_t req = {
		.clock = hal_clock,
		.clkdiv = config->clock_divider,
		.cal = 1, /* Initial calibration enabled. */
		.ref = 1, /* Reference set to internal reference until user define it. */
		.trackCount = config->track_count,
		.idleCount = config->idle_count};

	/* Enable clock */
	ret = clock_control_on(config->clock, (clock_control_subsys_t)&config->perclk);
	if (ret) {
		return ret;
	}

	ret = Wrap_MXC_ADC_Init(&req);
	if (ret) {
		return -EINVAL;
	}

	ret = pinctrl_apply_state(config->pctrl, PINCTRL_STATE_DEFAULT);
	if (ret) {
		return ret;
	}

	config->irq_func();
	data->dev = dev;

	adc_context_unlock_unconditionally(&data->ctx);

	return 0;
}

#ifdef CONFIG_ADC_MAX32_STREAM
/* Pop as many codes as fit in len; the rest stay in the FIFO */
static uint8_t adc_max32_drain(uint8_t *codes, size_t len)
{
	const mxc_adc_regs_t *adc = MXC_ADC;
	uint32_t level = (adc->status & MXC_F_ADC_STATUS_FIFO_LEVEL) >>
			 MXC_F_ADC_STATUS_FIFO_LEVEL_POS;
	uint32_t count = MIN(level, len / ADC_MAX32_SAMPLE_SIZE);

	for (uint32_t i = 0; i < count; i++) {
		sys_put_le16(adc->data & MXC_F_ADC_DATA_DATA, codes + i * ADC_MAX32_SAMPLE_SIZE);
	}

	return count;
}

static void adc_max32_stream_isr(const struct device *dev)
{
	struct max32_adc_data *const data = dev->data;
	struct rtio_iodev_sqe *iodev_sqe;
	struct adc_max32_fifo_data *hdr;
	k_spinlock_key_t key;
	uint32_t level;
	uint32_t buf_len;
	uint8_t *buf;
	bool stop;

	level = MIN(MXC_ADC_FIFO_Level(), MAX_ADC_FIFO_LEN);

	key = k_spin_lock(&data->lock);
	iodev_sqe = data->sqe;
	data->sqe = NULL;
	k_spin_unlock(&data->lock, key);

	if (iodev_sqe == NULL ||
	    rtio_sqe_rx_buf(iodev_sqe, sizeof(*hdr) + level * ADC_MAX32_SAMPLE_SIZE,
			    sizeof(*hdr) + MAX_ADC_FIFO_LEN * ADC_MAX32_SAMPLE_SIZE,
			    &buf, &buf_len) != 0) {
		key = k_spin_lock(&data->lock);
		data->streaming = false;
		k_spin_unlock(&data->lock, key);
		adc_max32_stream_stop(dev);
		if (iodev_sqe != NULL) {
			rtio_iodev_sqe_err(iodev_sqe, -ENOMEM);
		}
		return;
	}

	hdr = (struct adc_max32_fifo_data *)buf;
	*hdr = (struct adc_max32_fifo_data){
		.timestamp = k_ticks_to_ns_floor64(k_uptime_ticks()),
		.vref_mv = MAX32_ADC_VREF_MV,
		.channel = data->stream_channel,
	};
	/* The FIFO kept filling while the buffer was allocated */
	hdr->sample_count = adc_max32_drain(buf + sizeof(*hdr), buf_len - sizeof(*hdr));

	/* A multishot re-arms here, through adc_max32_submit_stream() */
	rtio_iodev_sqe_ok(iodev_sqe, 0);

	key = k_spin_lock(&data->lock);
	stop = data->sqe == NULL;
	if (stop) {
		data->streaming = false;
	}
	k_spin_unlock(&data->lock, key);

	if (stop) {
		adc_max32_stream_stop(dev);
	}
}
#endif /* CONFIG_ADC_MAX32_STREAM */

static void adc_max32_isr(const struct device *dev)
{
	struct max32_adc_data *const data = dev->data;
	uint32_t flags = MXC_ADC_GetFlags();

#ifdef CONFIG_ADC_MAX32_STREAM
	if (data->streaming) {
		MXC_ADC_ClearFlags(flags);
		if ((flags & MXC_F_ADC_INTFL_FIFO_LVL) != 0U) {
			adc_max32_stream_isr(dev);
		}
		return;
	}
#endif /* CONFIG_ADC_MAX32_STREAM */

	MXC_ADC_Handler();
	MXC_ADC_ClearFlags(flags);

	if (flags & WRAP_MXC_F_ADC_CONV_DONE_IF) {
		Wrap_MXC_ADC_GetData(&data->buffer);

		if (data->sample_channels != 0) {
			adc_max32_start_channel(dev);
		} else {
			Wrap_MXC_ADC_DisableConversion();
			adc_context_on_sampling_done(&data->ctx, dev);
		}
	}
}

#ifdef CONFIG_ADC_MAX32_STREAM
ADC_DECODER_API_DT_DEFINE() = {
	.get_frame_count = adc_max32_decoder_get_frame_count,
	.get_size_info = adc_max32_decoder_get_size_info,
	.decode = adc_max32_decoder_decode,
};

int adc_max32_get_decoder(const struct device *dev, const struct adc_decoder_api **api)
{
	ARG_UNUSED(dev);
	*api = &ADC_DECODER_NAME();

	return 0;
}
#endif /* CONFIG_ADC_MAX32_STREAM */

static DEVICE_API(adc, adc_max32_driver_api) = {
	.channel_setup = adc_max32_channel_setup,
	.read = adc_max32_read,
#ifdef CONFIG_ADC_ASYNC
	.read_async = adc_max32_read_async,
#endif /* CONFIG_ADC_ASYNC */
	.ref_internal = MAX32_ADC_VREF_MV,
#ifdef CONFIG_ADC_MAX32_STREAM
	.submit = adc_max32_submit_stream,
	.get_decoder = adc_max32_get_decoder,
#endif /* CONFIG_ADC_MAX32_STREAM */
};

#define MAX32_ADC_INIT(_num)                                                                       \
	PINCTRL_DT_INST_DEFINE(_num);                                                              \
	static void max32_adc_irq_init_##_num(void)                                                \
	{                                                                                          \
		IRQ_CONNECT(DT_INST_IRQN(_num), DT_INST_IRQ(_num, priority), adc_max32_isr,        \
			    DEVICE_DT_INST_GET(_num), 0);                                          \
		irq_enable(DT_INST_IRQN(_num));                                                    \
	};                                                                                         \
	static const struct max32_adc_config max32_adc_config_##_num = {                           \
		.channel_count = DT_INST_PROP(_num, channel_count),                                \
		.regs = (mxc_adc_regs_t *)DT_INST_REG_ADDR(_num),                                  \
		.pctrl = PINCTRL_DT_INST_DEV_CONFIG_GET(_num),                                     \
		.clock = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(_num)),                                 \
		.clock_divider = DT_INST_PROP_OR(_num, clock_divider, 1),                          \
		.track_count = DT_INST_PROP_OR(_num, track_count, 0),                              \
		.idle_count = DT_INST_PROP_OR(_num, idle_count, 0),                                \
		.perclk.bus = DT_INST_CLOCKS_CELL(_num, offset),                                   \
		.perclk.bit = DT_INST_CLOCKS_CELL(_num, bit),                                      \
		.perclk.clk_src =                                                                  \
			DT_INST_PROP_OR(_num, clock_source, ADI_MAX32_PRPH_CLK_SRC_PCLK),          \
		.irq_func = max32_adc_irq_init_##_num,                                             \
	};                                                                                         \
	static struct max32_adc_data max32_adc_data_##_num = {                                     \
		ADC_CONTEXT_INIT_TIMER(max32_adc_data_##_num, ctx),                                \
		ADC_CONTEXT_INIT_LOCK(max32_adc_data_##_num, ctx),                                 \
		ADC_CONTEXT_INIT_SYNC(max32_adc_data_##_num, ctx),                                 \
		.resolution = DT_INST_PROP(_num, resolution),                                      \
	};                                                                                         \
	DEVICE_DT_INST_DEFINE(_num, adc_max32_init, NULL, &max32_adc_data_##_num,                  \
			      &max32_adc_config_##_num, POST_KERNEL, CONFIG_ADC_INIT_PRIORITY,     \
			      &adc_max32_driver_api);

DT_INST_FOREACH_STATUS_OKAY(MAX32_ADC_INIT)

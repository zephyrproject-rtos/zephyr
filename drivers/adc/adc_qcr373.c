/*
 * Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT qcom_qcr373_adc

#include <errno.h>
#include <string.h>

#include <zephyr/arch/common/sys_io.h>
#include <zephyr/drivers/adc.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/syscon.h>
#include <zephyr/dt-bindings/adc/qcr373-adc.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#ifdef CONFIG_ADC_STREAM
#include <zephyr/rtio/rtio.h>
#endif
#include <zephyr/spinlock.h>
#include <zephyr/sys/math_extras.h>
#include <zephyr/sys/util.h>

#include <bflb_soc.h>
#include <glb_reg.h>

#define ADC_CONTEXT_USES_KERNEL_TIMER
#include "adc_context.h"

LOG_MODULE_REGISTER(adc_qcr373, CONFIG_ADC_LOG_LEVEL);

#define ADC_CMD1                    0x00U
#define ADC_CMD2                    0x04U
#define ADC_CMD1_VBAT_ENABLE        BIT(2)
#define ADC_CMD1_INTERNAL_NEG       GENMASK(8, 4)
#define ADC_CMD1_INTERNAL_POS       GENMASK(16, 12)
#define ADC_CMD2_MODE               GENMASK(1, 0)
#define ADC_CMD2_CLOCK_DIV           GENMASK(18, 16)
#define ADC_CLOCK_DIV_20            5U
#define ADC_XCLK_DIV                2U

#define ADC_CFG1                    0x00U
#define ADC_CFG2                    0x04U
#define ADC_CTRL                    0x08U
#define ADC_OFFSET                  0x0cU
#define ADC_ADC0_RAW                0x30U
#define ADC_ADC1_RAW                0x28U
#define ADC_CFG1_DIFFERENTIAL       BIT(1)
#define ADC_CFG1_NEG_GROUND         BIT(2)
#define ADC_CFG1_VREF_TRIM          GENMASK(9, 4)
#define ADC_CFG1_CHOP               GENMASK(13, 12)
#define ADC_CFG1_PGA_ENABLE         BIT(16)
#define ADC_CFG1_PGA_GAIN           GENMASK(22, 20)
#define ADC_CFG1_PGA_COMMON_MODE    GENMASK(25, 24)
#define ADC_CFG2_ENABLE             BIT(0)
#define ADC_CFG2_START              BIT(1)
#define ADC_CFG2_RESET              BIT(2)
#define ADC_CFG2_SAMPLE_DELAY       GENMASK(14, 12)
#define ADC_CFG2_EXTERNAL_POS       GENMASK(19, 16)
#define ADC_CFG2_EXTERNAL_NEG       GENMASK(23, 20)
#define ADC_CTRL_RESOLUTION         GENMASK(3, 1)
#define ADC_CTRL_CONVERSION_DELAY   GENMASK(31, 24)
#define ADC_RAW_ADC0_SETUP          BIT(18)
#define ADC_RAW_ADC1_SETUP          BIT(16)

#define ADC_FIFO1_CONFIG            0x00U
#define ADC_FIFO1_MASK              0x08U
#define ADC_FIFO1_CLEAR             0x0cU
#define ADC_FIFO1_DATA              0x10U
#define ADC_FIFO2_ENABLE            0x30U
#define ADC_FIFO2_CONFIG            0x34U
#define ADC_FIFO2_MASK              0x3cU
#define ADC_FIFO2_CLEAR             0x40U
#define ADC_FIFO2_DATA              0x44U
#define ADC_FIFO2_ENABLE_MASK       BIT(31)
#define ADC_FIFO_FLUSH              BIT(1)
#define ADC_FIFO_COUNT              GENMASK(9, 4)
#define ADC_FIFO_CLEAR_INJECTED     GENMASK(15, 12)
#define ADC_FIFO1_INTERRUPTS        GENMASK(19, 0)
#define ADC_FIFO2_INTERRUPTS        GENMASK(14, 0)
#define ADC_FIFO_ERROR_CLEAR        (BIT(14) | BIT(13) | BIT(11) | BIT(10) | BIT(8) | \
				     BIT(7) | BIT(5) | BIT(4) | BIT(2) | BIT(1))
#define ADC_FIFO1_DONE_CLEAR        GENMASK(19, 15)
#define ADC_FIFO_SAMPLE             GENMASK(15, 0)

#define ADC_HW_INPUT_DISCONNECTED   4U
#define ADC_HW_INPUT_VBAT_DIV       14U
#define ADC_HW_INPUT_GND            31U
#define ADC_HW_EXTERNAL_DISABLED    15U
#define ADC_EXTERNAL_INPUTS        12U
#define ADC_CHANNELS              (QCR373_ADC_INPUT_GND + 1U)
#define ADC_EFFECTIVE_VREF_MV      1800U
#define ADC_START_DELAY_US        100U
#define ADC_TIMEOUT_US            10000U
#define ADC_CALIBRATION_SAMPLES   8U
#define ADC_MAX_OVERSAMPLING      4U

#define ADC_VREF_TRIM_DEFAULT     32U
#define EFUSE_CONTROL              0x800U
#define EFUSE_AUTOLOAD_DONE        BIT(1)
#define EFUSE_BUSY                BIT(2)
#define EFUSE_ADC0_TRIM            0xd4U
#define EFUSE_ADC0_TRIM_VALUE     GENMASK(29, 24)
#define EFUSE_ADC0_TRIM_VALID     BIT(30)
#define EFUSE_ADC0_TRIM_PARITY    BIT(31)
#define EFUSE_ADC1_TRIM            0xd8U
#define EFUSE_ADC1_TRIM_VALUE     GENMASK(15, 10)
#define EFUSE_ADC1_TRIM_VALID     BIT(16)
#define EFUSE_ADC1_TRIM_PARITY    BIT(17)
#define EFUSE_READY_TIMEOUT_US    1000U

struct qcr373_adc_config {
	uintptr_t converter;
	uintptr_t fifo;
	uintptr_t common;
	const struct device *clock;
	const struct device *efuse;
	clock_control_subsys_t clock_subsys;
	const struct pinctrl_dev_config *pinctrl;
	bool second_converter;
};

struct qcr373_adc_channel {
	enum adc_gain gain;
	uint8_t positive;
	uint8_t negative;
	bool differential;
};

#ifdef CONFIG_ADC_STREAM
/* A shift of 2 represents the full VBAT range (3.6 V) in Q31. */
#define ADC_STREAM_SHIFT          2
#define ADC_STREAM_INTERVAL_US    10000U
#define ADC_STREAM_FIFO_PERIOD_US 50000U
#define ADC_STREAM_FIFO_DEPTH     4U

struct qcr373_adc_stream_header {
	uint64_t timestamp_ns[ADC_STREAM_FIFO_DEPTH];
	uint32_t channels;
	uint8_t channel_count;
	uint8_t frame_count;
	uint8_t watermark;
	bool fifo;
};

struct qcr373_adc_stream_batch {
	struct qcr373_adc_stream_header header;
	q31_t values[ADC_STREAM_FIFO_DEPTH * ADC_CHANNELS];
};
#endif

struct qcr373_adc_data {
	struct adc_context ctx;
	struct k_work work;
	const struct device *dev;
	struct qcr373_adc_channel channels[ADC_CHANNELS];
	uint32_t configured;
	uint8_t *buffer;
	uint8_t *repeat_buffer;
	int32_t ground_offset;
	bool calibrate;
#ifdef CONFIG_ADC_STREAM
	struct k_work_delayable stream_work;
	atomic_ptr_t stream_sqe;
	struct qcr373_adc_stream_batch stream_batch;
	uint32_t stream_interval_us;
	uint8_t stream_target;
#endif
};

static struct k_work_q qcr373_adc_workqueue;
static K_KERNEL_STACK_DEFINE(qcr373_adc_stack, CONFIG_ADC_QCR373_WORKQUEUE_STACK_SIZE);

static int qcr373_adc_start_workqueue(void)
{
	k_work_queue_start(&qcr373_adc_workqueue, qcr373_adc_stack,
			   K_KERNEL_STACK_SIZEOF(qcr373_adc_stack), K_PRIO_PREEMPT(0), NULL);
	return 0;
}

SYS_INIT(qcr373_adc_start_workqueue, POST_KERNEL, CONFIG_ADC_INIT_PRIORITY);

static bool qcr373_adc_is_internal(uint8_t input)
{
	return input >= ADC_EXTERNAL_INPUTS;
}

static uint8_t qcr373_adc_internal_select(uint8_t input)
{
	switch (input) {
	case QCR373_ADC_INPUT_VBAT_DIV:
		return ADC_HW_INPUT_VBAT_DIV;
	case QCR373_ADC_INPUT_GND:
		return ADC_HW_INPUT_GND;
	default:
		return ADC_HW_INPUT_DISCONNECTED;
	}
}

static int qcr373_adc_channel_setup(const struct device *dev, const struct adc_channel_cfg *cfg)
{
	const struct qcr373_adc_config *config = dev->config;
	struct qcr373_adc_data *data = dev->data;
	const bool vbat = cfg->input_positive == QCR373_ADC_INPUT_VBAT_DIV;

	if (cfg->channel_id >= ADC_CHANNELS || cfg->input_positive >= ADC_CHANNELS) {
		return -EINVAL;
	}

	if ((cfg->gain != ADC_GAIN_1 && !(vbat && cfg->gain == ADC_GAIN_1_2)) ||
	    cfg->reference != ADC_REF_INTERNAL ||
	    cfg->acquisition_time != ADC_ACQ_TIME_DEFAULT) {
		return -ENOTSUP;
	}

	if (qcr373_adc_is_internal(cfg->input_positive) &&
	    (config->second_converter || cfg->differential ||
	     (!vbat && cfg->input_positive != QCR373_ADC_INPUT_GND))) {
		return -ENOTSUP;
	}

	if (cfg->differential && cfg->input_negative >= ADC_EXTERNAL_INPUTS) {
		return -EINVAL;
	}

	k_sem_take(&data->ctx.lock, K_FOREVER);
	data->channels[cfg->channel_id] = (struct qcr373_adc_channel) {
		.gain = cfg->gain,
		.positive = cfg->input_positive,
		.negative = cfg->input_negative,
		.differential = cfg->differential,
	};
	data->configured |= BIT(cfg->channel_id);
	k_sem_give(&data->ctx.lock);

	return 0;
}

static int qcr373_adc_get_sample(const struct qcr373_adc_config *config,
				 const struct qcr373_adc_channel *channel,
				 uint8_t resolution, uint16_t *sample)
{
	const bool internal = qcr373_adc_is_internal(channel->positive);
	const bool vbat = channel->positive == QCR373_ADC_INPUT_VBAT_DIV;
	const uintptr_t converter = config->converter;
	const uintptr_t fifo_cfg = config->fifo +
		(config->second_converter ? ADC_FIFO2_CONFIG : ADC_FIFO1_CONFIG);
	const uintptr_t fifo_data = config->fifo +
		(config->second_converter ? ADC_FIFO2_DATA : ADC_FIFO1_DATA);
	uint32_t cfg1 = sys_read32(converter + ADC_CFG1);
	uint32_t cfg2 = sys_read32(converter + ADC_CFG2);
	uint32_t positive = internal ? ADC_HW_EXTERNAL_DISABLED : channel->positive;
	uint32_t negative = channel->differential ? channel->negative : ADC_HW_EXTERNAL_DISABLED;
	uint32_t cmd1 = 0U;
	bool ready;

	/* Resolution codes for 12, 14 and 16 bits are 0, 2 and 4 respectively. */
	sys_write32(FIELD_PREP(ADC_CTRL_RESOLUTION, resolution - 12U) |
		    FIELD_PREP(ADC_CTRL_CONVERSION_DELAY, 1U), converter + ADC_CTRL);

	cfg1 &= ~(ADC_CFG1_DIFFERENTIAL | ADC_CFG1_NEG_GROUND | ADC_CFG1_CHOP);
	cfg1 |= channel->differential ? ADC_CFG1_DIFFERENTIAL : ADC_CFG1_NEG_GROUND;
	cfg1 |= FIELD_PREP(ADC_CFG1_CHOP, resolution == 12U ? 1U : 2U);
	sys_write32(cfg1, converter + ADC_CFG1);

	if (!config->second_converter) {
		const uint8_t pos = qcr373_adc_internal_select(channel->positive);
		const uint8_t neg = (channel->differential || vbat) ?
			ADC_HW_INPUT_DISCONNECTED : ADC_HW_INPUT_GND;

		cmd1 = sys_read32(config->common + ADC_CMD1);
		cmd1 &= ~(ADC_CMD1_VBAT_ENABLE | ADC_CMD1_INTERNAL_POS | ADC_CMD1_INTERNAL_NEG);
		cmd1 |= FIELD_PREP(ADC_CMD1_INTERNAL_POS, pos) |
			FIELD_PREP(ADC_CMD1_INTERNAL_NEG, neg);
		if (vbat) {
			cmd1 |= ADC_CMD1_VBAT_ENABLE;
		}
		sys_write32(cmd1, config->common + ADC_CMD1);
	}

	cfg2 &= ~(ADC_CFG2_START | ADC_CFG2_EXTERNAL_POS | ADC_CFG2_EXTERNAL_NEG);
	cfg2 |= FIELD_PREP(ADC_CFG2_EXTERNAL_POS, positive) |
		FIELD_PREP(ADC_CFG2_EXTERNAL_NEG, negative);
	sys_write32(cfg2, converter + ADC_CFG2);
	sys_write32(ADC_FIFO_FLUSH, fifo_cfg);
	k_busy_wait(ADC_START_DELAY_US);
	sys_write32(cfg2 | ADC_CFG2_START, converter + ADC_CFG2);

	ready = WAIT_FOR((sys_read32(fifo_cfg) & ADC_FIFO_COUNT) != 0U,
			 ADC_TIMEOUT_US, k_busy_wait(1));
	if (ready) {
		*sample = FIELD_GET(ADC_FIFO_SAMPLE, sys_read32(fifo_data));
	}

	sys_write32(cfg2, converter + ADC_CFG2);
	if ((cmd1 & ADC_CMD1_VBAT_ENABLE) != 0U) {
		sys_write32(cmd1 & ~ADC_CMD1_VBAT_ENABLE, config->common + ADC_CMD1);
	}

	return ready ? 0 : -ETIMEDOUT;
}

static int qcr373_adc_calibrate(const struct qcr373_adc_config *config,
			       struct qcr373_adc_data *data, uint8_t resolution)
{
	const struct qcr373_adc_channel ground = { .positive = QCR373_ADC_INPUT_GND };
	uint32_t sum = 0U;
	uint16_t sample;
	int ret;

	for (uint8_t i = 0U; i < ADC_CALIBRATION_SAMPLES; ++i) {
		ret = qcr373_adc_get_sample(config, &ground, resolution, &sample);
		if (ret != 0) {
			return ret;
		}
		sum += sample;
	}

	data->ground_offset = DIV_ROUND_CLOSEST(sum, ADC_CALIBRATION_SAMPLES);
	return 0;
}

static int qcr373_adc_sample_channel(const struct qcr373_adc_config *config,
				    const struct qcr373_adc_channel *channel,
				    const struct adc_sequence *sequence,
				    int32_t ground_offset, int32_t *sample)
{
	const uint32_t count = BIT(sequence->oversampling);
	const uint8_t shift = 16U - sequence->resolution;
	int32_t sum = 0;
	int32_t value;
	uint16_t raw;
	int ret;

	for (uint32_t i = 0U; i < count; ++i) {
		ret = qcr373_adc_get_sample(config, channel, sequence->resolution, &raw);
		if (ret != 0) {
			return ret;
		}
		sum += channel->differential ? (int32_t)(int16_t)raw : (int32_t)raw;
	}

	value = sum / (int32_t)count;
	if (!channel->differential) {
		value = MAX(value - ground_offset, 0);
	}

	*sample = value >> shift;

	return 0;
}

static void qcr373_adc_work_handler(struct k_work *work)
{
	struct qcr373_adc_data *data = CONTAINER_OF(work, struct qcr373_adc_data, work);
	const struct qcr373_adc_config *config = data->dev->config;
	uint32_t channels = data->ctx.sequence.channels;
	int ret = 0;

	if (data->calibrate) {
		data->calibrate = false;
		ret = qcr373_adc_calibrate(config, data, data->ctx.sequence.resolution);
	}

	while (ret == 0 && channels != 0U) {
		uint8_t id = u32_count_trailing_zeros(channels);

		int32_t sample;
		uint16_t raw;

		ret = qcr373_adc_sample_channel(config, &data->channels[id], &data->ctx.sequence,
					data->ground_offset, &sample);
		if (ret == 0) {
			raw = (uint16_t)sample;
			memcpy(data->buffer, &raw, sizeof(raw));
			data->buffer += sizeof(raw);
		}
		channels &= ~BIT(id);
	}

	if (ret != 0) {
		adc_context_disable_timer(&data->ctx);
		adc_context_complete(&data->ctx, ret);
		return;
	}

	adc_context_on_sampling_done(&data->ctx, data->dev);
}

static void adc_context_start_sampling(struct adc_context *ctx)
{
	struct qcr373_adc_data *data = CONTAINER_OF(ctx, struct qcr373_adc_data, ctx);
	int ret;

	data->repeat_buffer = data->buffer;
	ret = k_work_submit_to_queue(&qcr373_adc_workqueue, &data->work);
	if (ret < 0) {
		adc_context_disable_timer(ctx);
		adc_context_complete(ctx, ret);
	}
}

static void adc_context_update_buffer_pointer(struct adc_context *ctx, bool repeat_sampling)
{
	struct qcr373_adc_data *data = CONTAINER_OF(ctx, struct qcr373_adc_data, ctx);

	if (repeat_sampling) {
		data->buffer = data->repeat_buffer;
	}
}

static bool qcr373_adc_sequence_supported(const struct adc_sequence *sequence)
{
	return (sequence->resolution == 12U || sequence->resolution == 14U ||
		sequence->resolution == 16U) && sequence->oversampling <= ADC_MAX_OVERSAMPLING;
}

static int qcr373_adc_start_read(const struct device *dev, const struct adc_sequence *sequence,
				bool async, struct k_poll_signal *signal)
{
	const struct qcr373_adc_config *config = dev->config;
	struct qcr373_adc_data *data = dev->data;
	const uint32_t channels = sequence->channels;
	size_t bytes;
	int ret;

	if (channels == 0U || sequence->buffer == NULL) {
		return -EINVAL;
	}

	if (!qcr373_adc_sequence_supported(sequence)) {
		return -ENOTSUP;
	}

	bytes = POPCOUNT(channels) * sizeof(uint16_t);
	if (sequence->options != NULL) {
		bytes *= 1U + sequence->options->extra_samplings;
	}
	if (sequence->buffer_size < bytes) {
		return -ENOMEM;
	}

	adc_context_lock(&data->ctx, async, signal);
	if ((channels & ~data->configured) != 0U) {
		ret = -EINVAL;
	} else {
		data->buffer = sequence->buffer;
		data->ground_offset = 0;
		data->calibrate = sequence->calibrate && !config->second_converter;
		adc_context_start_read(&data->ctx, sequence);
		ret = adc_context_wait_for_completion(&data->ctx);
	}
	adc_context_release(&data->ctx, ret);

	return ret;
}

static int qcr373_adc_read(const struct device *dev, const struct adc_sequence *sequence)
{
	return qcr373_adc_start_read(dev, sequence, false, NULL);
}

#ifdef CONFIG_ADC_ASYNC
static int qcr373_adc_read_async(const struct device *dev, const struct adc_sequence *sequence,
				struct k_poll_signal *signal)
{
	return qcr373_adc_start_read(dev, sequence, true, signal);
}
#endif

#ifdef CONFIG_ADC_STREAM
static int qcr373_adc_stream_read(struct qcr373_adc_data *data, const struct adc_read_config *cfg)
{
	const struct qcr373_adc_config *config = data->dev->config;
	const struct adc_sequence *sequence = cfg->sequence;
	struct qcr373_adc_stream_batch *batch = &data->stream_batch;
	struct qcr373_adc_stream_header *header = &batch->header;
	q31_t *values = &batch->values[header->frame_count * header->channel_count];
	uint32_t channels = header->channels;
	int ret;

	if ((channels & ~data->configured) != 0U) {
		return -EINVAL;
	}

	header->timestamp_ns[header->frame_count] = k_ticks_to_ns_floor64(k_uptime_ticks());

	for (size_t i = 0; i < header->channel_count; i++) {
		/* FIFO samples are stored in the channel order requested by the I/O device. */
		uint8_t id = header->fifo ? cfg->adc_spec[i].channel_id :
					    u32_count_trailing_zeros(channels);
		const struct qcr373_adc_channel *channel = &data->channels[id];
		uint8_t bits = sequence->resolution - (channel->differential ? 1U : 0U);
		int32_t sample;
		int64_t scaled;

		ret = qcr373_adc_sample_channel(config, channel, sequence, 0, &sample);
		if (ret != 0) {
			return ret;
		}

		scaled = (int64_t)sample * ADC_EFFECTIVE_VREF_MV *
			 (INT64_C(1) << (31 - ADC_STREAM_SHIFT));
		ret = adc_gain_invert_64(channel->gain, &scaled);
		if (ret != 0) {
			return ret;
		}
		values[i] = scaled / ((int64_t)1000 * BIT(bits));
		channels &= ~BIT(id);
	}

	header->frame_count++;
	return 0;
}

static void qcr373_adc_stream_work(struct k_work *work)
{
	struct qcr373_adc_data *data =
		CONTAINER_OF(k_work_delayable_from_work(work), struct qcr373_adc_data, stream_work);
	struct rtio_iodev_sqe *sqe = atomic_ptr_get(&data->stream_sqe);
	const struct adc_read_config *cfg = sqe->sqe.iodev->data;
	struct qcr373_adc_stream_batch *batch = &data->stream_batch;
	const struct qcr373_adc_stream_header *header = &batch->header;
	int ret;

	if (rtio_iodev_sqe_is_canceled(sqe)) {
		ret = -ECANCELED;
	} else if (k_sem_take(&data->ctx.lock, K_NO_WAIT) != 0) {
		ret = k_work_schedule_for_queue(&qcr373_adc_workqueue, &data->stream_work,
						K_TICKS(1));
		if (ret >= 0) {
			return;
		}
	} else {
		ret = qcr373_adc_stream_read(data, cfg);
		k_sem_give(&data->ctx.lock);
		if (ret == 0 && header->frame_count < data->stream_target) {
			ret = k_work_schedule_for_queue(&qcr373_adc_workqueue, &data->stream_work,
							K_USEC(data->stream_interval_us));
			if (ret >= 0) {
				return;
			}
		}
	}

	if (ret == 0) {
		uint32_t len = offsetof(struct qcr373_adc_stream_batch, values) +
			       header->frame_count * header->channel_count * sizeof(q31_t);
		uint32_t buf_len;
		uint8_t *buf;

		ret = rtio_sqe_rx_buf(sqe, len, len, &buf, &buf_len);
		if (ret == 0) {
			memcpy(buf, batch, len);
		}
	}

	/* A successful completion can immediately submit the same SQE again. */
	atomic_ptr_set(&data->stream_sqe, NULL);
	if (ret == 0 && !rtio_iodev_sqe_is_canceled(sqe)) {
		rtio_iodev_sqe_ok(sqe, 0);
	} else {
		rtio_iodev_sqe_err(sqe, ret == 0 ? -ECANCELED : ret);
	}
}

static int qcr373_adc_stream_triggers(const struct adc_read_config *cfg, uint32_t *triggers)
{
	uint32_t mask = 0U;

	if (cfg->triggers == NULL || cfg->trigger_cnt == 0U) {
		return -EINVAL;
	}

	for (size_t i = 0; i < cfg->trigger_cnt; i++) {
		const struct adc_stream_trigger *trigger = &cfg->triggers[i];

		if (trigger->opt != ADC_STREAM_DATA_INCLUDE ||
		    (uint32_t)trigger->trigger >= ADC_TRIG_COMMON_COUNT) {
			return -ENOTSUP;
		}

		mask |= BIT(trigger->trigger);
	}

	if ((mask & BIT(ADC_TRIG_DATA_READY)) != 0U && mask != BIT(ADC_TRIG_DATA_READY)) {
		return -ENOTSUP;
	}

	*triggers = mask;
	return 0;
}

static bool qcr373_adc_fifo_channels_valid(const struct adc_read_config *cfg)
{
	uint32_t channels = 0U;

	if (cfg->adc_spec == NULL || cfg->adc_spec_cnt != POPCOUNT(cfg->sequence->channels)) {
		return false;
	}

	for (size_t i = 0; i < cfg->adc_spec_cnt; i++) {
		const struct adc_dt_spec *spec = &cfg->adc_spec[i];

		if (spec->dev != cfg->adc || spec->channel_id >= ADC_CHANNELS) {
			return false;
		}
		channels |= BIT(spec->channel_id);
	}

	return channels == cfg->sequence->channels;
}

static void qcr373_adc_submit(const struct device *dev, struct rtio_iodev_sqe *sqe)
{
	struct qcr373_adc_data *data = dev->data;
	const struct adc_read_config *cfg = sqe->sqe.iodev->data;
	const struct adc_sequence *sequence = cfg->sequence;
	uint32_t triggers;
	uint16_t watermark = cfg->fifo_watermark_lvl;
	bool fifo;
	int ret;

	if (!cfg->is_streaming || (sqe->sqe.flags & RTIO_SQE_MULTISHOT) == 0U) {
		rtio_iodev_sqe_err(sqe, -ENOTSUP);
		return;
	}

	if (sequence == NULL || sequence->channels == 0U ||
	    (sequence->channels & ~BIT_MASK(ADC_CHANNELS)) != 0U) {
		rtio_iodev_sqe_err(sqe, -EINVAL);
		return;
	}

	if (!qcr373_adc_sequence_supported(sequence) || sequence->calibrate ||
	    (sequence->options != NULL && (sequence->options->callback != NULL ||
					  sequence->options->extra_samplings != 0U))) {
		rtio_iodev_sqe_err(sqe, -ENOTSUP);
		return;
	}

	ret = qcr373_adc_stream_triggers(cfg, &triggers);
	if (ret != 0) {
		rtio_iodev_sqe_err(sqe, ret);
		return;
	}

	fifo = triggers != BIT(ADC_TRIG_DATA_READY);
	if (fifo && (watermark > ADC_STREAM_FIFO_DEPTH || !qcr373_adc_fifo_channels_valid(cfg))) {
		rtio_iodev_sqe_err(sqe, -EINVAL);
		return;
	}

	if (!atomic_ptr_cas(&data->stream_sqe, NULL, sqe)) {
		rtio_iodev_sqe_err(sqe, -EBUSY);
		return;
	}

	if (watermark == 0U) {
		watermark = ADC_STREAM_FIFO_DEPTH;
	}
	data->stream_batch.header = (struct qcr373_adc_stream_header){
		.channels = sequence->channels,
		.channel_count = POPCOUNT(sequence->channels),
		.watermark = fifo ? watermark : 0U,
		.fifo = fifo,
	};

	/* Buffer complete scans in software and deliver them at the first requested threshold. */
	data->stream_target = 1U;
	if (fifo) {
		data->stream_target = (triggers & BIT(ADC_TRIG_FIFO_WATERMARK)) != 0U ?
					      watermark : ADC_STREAM_FIFO_DEPTH;
	}
	data->stream_interval_us = fifo ? ADC_STREAM_FIFO_PERIOD_US : ADC_STREAM_INTERVAL_US;
	if (sequence->options != NULL && sequence->options->interval_us != 0U) {
		data->stream_interval_us = sequence->options->interval_us;
	}
	ret = k_work_schedule_for_queue(&qcr373_adc_workqueue, &data->stream_work,
					K_USEC(data->stream_interval_us));
	if (ret < 0) {
		atomic_ptr_set(&data->stream_sqe, NULL);
		rtio_iodev_sqe_err(sqe, ret);
	}
}

static int qcr373_adc_stream_slot(const struct qcr373_adc_stream_header *header, uint32_t channel)
{
	/* FIFO consumers address channels by their position in the I/O device channel list. */
	if (header->fifo) {
		return channel < header->channel_count ? (int)channel : -ENOTSUP;
	}
	if (channel >= ADC_CHANNELS || (header->channels & BIT(channel)) == 0U) {
		return -ENOTSUP;
	}

	return POPCOUNT(header->channels & (BIT(channel) - 1U));
}

static int qcr373_adc_frame_count(const uint8_t *buffer, uint32_t channel, uint16_t *count)
{
	struct qcr373_adc_stream_header header;
	int slot;

	memcpy(&header, buffer, sizeof(header));
	slot = qcr373_adc_stream_slot(&header, channel);
	if (slot < 0) {
		return slot;
	}

	*count = header.frame_count;
	return 0;
}

static int qcr373_adc_decode(const uint8_t *buffer, uint32_t channel, uint32_t *fit,
			     uint16_t max_count, void *out)
{
	struct adc_data *data = out;
	struct adc_sample_data *readings = data->readings;
	struct qcr373_adc_stream_header header;
	uint16_t count = 0U;
	uint64_t timestamp;
	int slot;

	memcpy(&header, buffer, sizeof(header));
	if (*fit >= header.frame_count || max_count == 0U) {
		return 0;
	}
	slot = qcr373_adc_stream_slot(&header, channel);
	if (slot < 0) {
		return slot;
	}

	timestamp = header.timestamp_ns[*fit];
	while (count < max_count && *fit < header.frame_count) {
		size_t index = *fit * header.channel_count + (size_t)slot;
		uint64_t delta = header.timestamp_ns[*fit] - timestamp;

		if (delta > UINT32_MAX) {
			break;
		}
		readings[count].timestamp_delta = (uint32_t)delta;
		memcpy(&readings[count].value,
		       buffer + offsetof(struct qcr373_adc_stream_batch, values) +
			       index * sizeof(q31_t),
		       sizeof(q31_t));
		(*fit)++;
		count++;
	}

	data->header.base_timestamp_ns = timestamp;
	data->header.reading_count = count;
	data->shift = ADC_STREAM_SHIFT;
	return count;
}

static bool qcr373_adc_has_trigger(const uint8_t *buffer, enum adc_trigger_type trigger)
{
	struct qcr373_adc_stream_header header;

	memcpy(&header, buffer, sizeof(header));
	switch (trigger) {
	case ADC_TRIG_DATA_READY:
		return !header.fifo;
	case ADC_TRIG_FIFO_WATERMARK:
		return header.fifo && header.frame_count >= header.watermark;
	case ADC_TRIG_FIFO_FULL:
		return header.fifo && header.frame_count == ADC_STREAM_FIFO_DEPTH;
	default:
		return false;
	}
}

static int qcr373_adc_size_info(struct adc_dt_spec spec, uint32_t channel, size_t *base_size,
				size_t *frame_size)
{
	ARG_UNUSED(spec);
	if (channel >= ADC_CHANNELS) {
		return -ENOTSUP;
	}

	*base_size = sizeof(struct adc_data);
	*frame_size = sizeof(struct adc_sample_data);
	return 0;
}

static int qcr373_adc_get_decoder(const struct device *dev, const struct adc_decoder_api **api)
{
	static const struct adc_decoder_api decoder = {
		.get_frame_count = qcr373_adc_frame_count,
		.get_size_info = qcr373_adc_size_info,
		.decode = qcr373_adc_decode,
		.has_trigger = qcr373_adc_has_trigger,
	};

	ARG_UNUSED(dev);
	*api = &decoder;
	return 0;
}
#endif /* CONFIG_ADC_STREAM */

static uint32_t qcr373_adc_vref_trim(const struct device *dev)
{
	const struct qcr373_adc_config *config = dev->config;
	const bool second = config->second_converter;
	const uint32_t value_mask = second ? EFUSE_ADC1_TRIM_VALUE : EFUSE_ADC0_TRIM_VALUE;
	const uint32_t valid_mask = second ? EFUSE_ADC1_TRIM_VALID : EFUSE_ADC0_TRIM_VALID;
	const uint32_t parity_mask = second ? EFUSE_ADC1_TRIM_PARITY : EFUSE_ADC0_TRIM_PARITY;
	const uint32_t offset = second ? EFUSE_ADC1_TRIM : EFUSE_ADC0_TRIM;
	uintptr_t efuse;
	uint32_t word;
	uint32_t trim;

	if (!device_is_ready(config->efuse) || syscon_get_base(config->efuse, &efuse) != 0) {
		LOG_DBG("%s: eFuse unavailable, using default VREF trim", dev->name);
		return ADC_VREF_TRIM_DEFAULT;
	}

	/* Read the factory data from the shadow registers after autoload. */
	if (!WAIT_FOR((sys_read32(efuse + EFUSE_CONTROL) & (EFUSE_AUTOLOAD_DONE | EFUSE_BUSY)) ==
		      EFUSE_AUTOLOAD_DONE, EFUSE_READY_TIMEOUT_US, k_busy_wait(1))) {
		LOG_DBG("%s: eFuse autoload incomplete, using default VREF trim", dev->name);
		return ADC_VREF_TRIM_DEFAULT;
	}

	word = sys_read32(efuse + offset);
	trim = FIELD_GET(value_mask, word);
	if ((word & valid_mask) == 0U ||
	    ((POPCOUNT(trim) & 1U) != (uint32_t)((word & parity_mask) != 0U))) {
		LOG_DBG("%s: invalid factory VREF trim, using default", dev->name);
		return ADC_VREF_TRIM_DEFAULT;
	}

	LOG_DBG("%s: applying factory VREF trim %u", dev->name, trim);
	return trim;
}

static void qcr373_adc_init_clock(void)
{
	static struct k_spinlock lock;
	static bool initialized;
	const uintptr_t clock = GLB_BASE + GLB_ADC_CFG0_OFFSET;
	k_spinlock_key_t key = k_spin_lock(&lock);

	/* The two converters share this clock. Configure it on first use. */
	if (!initialized) {
		uint32_t val = sys_read32(clock) & ~GLB_GPADC_32M_DIV_EN_MSK;

		sys_write32(val, clock);
		val = (val & ~GLB_GPADC_32M_CLK_DIV_MSK) | GLB_GPADC_32M_CLK_SEL_MSK |
		      FIELD_PREP(GLB_GPADC_32M_CLK_DIV_MSK, ADC_XCLK_DIV - 1U);
		sys_write32(val, clock);
		initialized = true;
	}

	k_spin_unlock(&lock, key);
}

static int qcr373_adc_init(const struct device *dev)
{
	const struct qcr373_adc_config *config = dev->config;
	struct qcr373_adc_data *data = dev->data;
	const uintptr_t converter = config->converter;
	const uintptr_t fifo = config->fifo;
	uint32_t vref_trim;
	uint32_t val;
	int ret;

	if (!device_is_ready(config->clock)) {
		return -ENODEV;
	}

	if (config->pinctrl != NULL) {
		ret = pinctrl_apply_state(config->pinctrl, PINCTRL_STATE_DEFAULT);
		if (ret != 0) {
			return ret;
		}
	}

	qcr373_adc_init_clock();
	ret = clock_control_on(config->clock, config->clock_subsys);
	if (ret != 0) {
		return ret;
	}

	vref_trim = qcr373_adc_vref_trim(dev);

	/* Both converters run independently, with one FIFO per converter. */
	val = sys_read32(config->common + ADC_CMD2) & ~(ADC_CMD2_MODE | ADC_CMD2_CLOCK_DIV);
	sys_write32(val | FIELD_PREP(ADC_CMD2_CLOCK_DIV, ADC_CLOCK_DIV_20),
		    config->common + ADC_CMD2);

	sys_write32(ADC_CFG2_ENABLE | ADC_CFG2_RESET, converter + ADC_CFG2);
	k_busy_wait(2);
	sys_write32(ADC_CFG2_ENABLE | FIELD_PREP(ADC_CFG2_SAMPLE_DELAY, 2U) |
		    ADC_CFG2_EXTERNAL_POS | ADC_CFG2_EXTERNAL_NEG, converter + ADC_CFG2);
	sys_write32(ADC_CFG1_PGA_ENABLE | ADC_CFG1_NEG_GROUND |
		    FIELD_PREP(ADC_CFG1_PGA_GAIN, 1U) |
		    FIELD_PREP(ADC_CFG1_PGA_COMMON_MODE, 3U) |
		    FIELD_PREP(ADC_CFG1_VREF_TRIM, vref_trim), converter + ADC_CFG1);
	sys_write32(0U, converter + ADC_OFFSET);

	if (config->second_converter) {
		sys_write32(sys_read32(fifo + ADC_FIFO2_ENABLE) | ADC_FIFO2_ENABLE_MASK,
			    fifo + ADC_FIFO2_ENABLE);
		sys_write32(sys_read32(converter + ADC_ADC1_RAW) | ADC_RAW_ADC1_SETUP,
			    converter + ADC_ADC1_RAW);
		sys_write32(ADC_FIFO2_INTERRUPTS, fifo + ADC_FIFO2_MASK);
		sys_write32(ADC_FIFO_ERROR_CLEAR, fifo + ADC_FIFO2_CLEAR);
		sys_write32(ADC_FIFO_FLUSH | ADC_FIFO_CLEAR_INJECTED, fifo + ADC_FIFO2_CONFIG);
	} else {
		sys_write32(sys_read32(converter + ADC_ADC0_RAW) | ADC_RAW_ADC0_SETUP,
			    converter + ADC_ADC0_RAW);
		sys_write32(ADC_FIFO1_INTERRUPTS, fifo + ADC_FIFO1_MASK);
		sys_write32(ADC_FIFO_ERROR_CLEAR | ADC_FIFO1_DONE_CLEAR, fifo + ADC_FIFO1_CLEAR);
		sys_write32(ADC_FIFO_FLUSH | ADC_FIFO_CLEAR_INJECTED, fifo + ADC_FIFO1_CONFIG);
	}

	data->dev = dev;
	k_work_init(&data->work, qcr373_adc_work_handler);
#ifdef CONFIG_ADC_STREAM
	k_work_init_delayable(&data->stream_work, qcr373_adc_stream_work);
#endif
	adc_context_unlock_unconditionally(&data->ctx);

	return 0;
}

static DEVICE_API(adc, qcr373_adc_api) = {
	.channel_setup = qcr373_adc_channel_setup,
	.read = qcr373_adc_read,
#ifdef CONFIG_ADC_ASYNC
	.read_async = qcr373_adc_read_async,
#endif
#ifdef CONFIG_ADC_STREAM
	.submit = qcr373_adc_submit,
	.get_decoder = qcr373_adc_get_decoder,
#endif
	.ref_internal = ADC_EFFECTIVE_VREF_MV,
};

#define QCR373_ADC_HAS_PINCTRL(n) DT_INST_NODE_HAS_PROP(n, pinctrl_0)

#define QCR373_ADC_DEFINE(n)                                                                  \
	IF_ENABLED(QCR373_ADC_HAS_PINCTRL(n), (PINCTRL_DT_INST_DEFINE(n);))                   \
	static struct qcr373_adc_data qcr373_adc_data_##n = {                                 \
		ADC_CONTEXT_INIT_TIMER(qcr373_adc_data_##n, ctx),                             \
		ADC_CONTEXT_INIT_LOCK(qcr373_adc_data_##n, ctx),                              \
		ADC_CONTEXT_INIT_SYNC(qcr373_adc_data_##n, ctx),                              \
	};                                                                                    \
	static const struct qcr373_adc_config qcr373_adc_config_##n = {                       \
		.converter = DT_INST_REG_ADDR_BY_NAME(n, converter),                          \
		.fifo = DT_INST_REG_ADDR_BY_NAME(n, fifo),                                    \
		.common = DT_INST_REG_ADDR_BY_NAME(n, common),                                \
		.clock = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(n)),                               \
		.efuse = DEVICE_DT_GET(DT_INST_PHANDLE(n, qcom_efuse)),                       \
		.clock_subsys = (clock_control_subsys_t)DT_INST_CLOCKS_CELL(n, id),           \
		.second_converter = DT_INST_PROP(n, qcom_converter_id) == 1,                  \
		.pinctrl = COND_CODE_1(QCR373_ADC_HAS_PINCTRL(n),                             \
				     (PINCTRL_DT_INST_DEV_CONFIG_GET(n)), (NULL)),            \
	};                                                                                    \
	DEVICE_DT_INST_DEFINE(n, qcr373_adc_init, NULL, &qcr373_adc_data_##n,                 \
			      &qcr373_adc_config_##n, POST_KERNEL, CONFIG_ADC_INIT_PRIORITY,  \
			      &qcr373_adc_api);

DT_INST_FOREACH_STATUS_OKAY(QCR373_ADC_DEFINE)

/**
 * @file
 *
 * @brief Emulated ADC driver
 */

/*
 * Copyright 2021 Google LLC
 * Copyright (c) 2026 Testo SE & Co. KGaA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT zephyr_adc_emul

#include <zephyr/drivers/adc.h>
#include <zephyr/drivers/adc/adc_emul.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(adc_emul, CONFIG_ADC_LOG_LEVEL);

#define ADC_CONTEXT_USES_KERNEL_TIMER
#include "adc_context.h"

#ifdef CONFIG_ADC_EMUL_STREAM
#include <zephyr/rtio/rtio.h>
#endif

#define ADC_EMUL_MAX_RESOLUTION 32

/* Samples up to this resolution are stored as 16-bit values, wider ones as 32-bit values */
#define ADC_EMUL_MAX_16BIT_RESOLUTION 16

enum adc_emul_input_source {
	ADC_EMUL_CONST_VALUE,
	ADC_EMUL_CUSTOM_FUNC,
	ADC_EMUL_CONST_RAW_VALUE,
	ADC_EMUL_CUSTOM_FUNC_RAW_VALUE,
};

/**
 * @brief Channel of emulated ADC config
 *
 * This structure contains configuration of one channel of emulated ADC.
 */
struct adc_emul_chan_cfg {
	/** Pointer to function used to obtain input mV or raw input value */
	adc_emul_value_func func;
	/** Pointer to data that are passed to @a func on call */
	void *func_data;
	/** Constant mV input value or raw input value */
	uint32_t const_value;
	/** Gain used on output value */
	enum adc_gain gain;
	/** Reference source */
	enum adc_reference ref;
	/** Input source which is used to obtain input value */
	enum adc_emul_input_source input;
	/** Differential channel: samples wider than 16 bit are sign-extended */
	bool differential;
};

/**
 * @brief Emulated ADC config
 *
 * This structure contains constant data for given instance of emulated ADC.
 */
struct adc_emul_config {
	/** Number of supported channels */
	uint8_t num_channels;
#ifdef CONFIG_ADC_EMUL_STREAM
	/** Time between streamed samples */
	uint32_t sample_period_us;
	/** Samples per channel completing a FIFO trigger */
	uint16_t fifo_depth;
#endif
};

/**
 * @brief Emulated ADC data
 *
 * This structure contains data structures used by a emulated ADC.
 */
struct adc_emul_data {
	/** Structure that handle state of ongoing read operation */
	struct adc_context ctx;
	/** Pointer to ADC emulator own device structure */
	const struct device *dev;
	/** Pointer to memory where next sample will be written */
	uint8_t *buf;
	/** Pointer to where will be data stored in case of repeated sampling */
	uint8_t *repeat_buf;
	/** Mask with channels that will be sampled */
	uint32_t channels;
	/** Mask created from requested resolution in read operation */
	uint32_t res_mask;
	/** Resolution requested in read operation */
	uint8_t resolution;
	/** Reference voltage for ADC_REF_VDD_1 source */
	uint16_t ref_vdd;
	/** Reference voltage for ADC_REF_EXTERNAL0 source */
	uint16_t ref_ext0;
	/** Reference voltage for ADC_REF_EXTERNAL1 source */
	uint16_t ref_ext1;
	/** Reference voltage for ADC_REF_INTERNAL source */
	uint16_t ref_int;
	/** Array of each channel configuration */
	struct adc_emul_chan_cfg *chan_cfg;
	/** Structure used for acquisition thread */
	struct k_thread thread;
	/** Semaphore used to control acquisition thread */
	struct k_sem sem;
	/** Mutex used to control access to channels config and ref voltages */
	struct k_mutex cfg_mtx;

	/** Stack for acquisition thread */
	K_KERNEL_STACK_MEMBER(stack,
			CONFIG_ADC_EMUL_ACQUISITION_THREAD_STACK_SIZE);

#ifdef CONFIG_ADC_EMUL_STREAM
	/** Delivers @a stream_sqe */
	struct k_work_delayable stream_work;
	/** Protects @a stream_sqe and @a stream_reads */
	struct k_spinlock stream_lock;
	/** Stream read being sampled, if any */
	struct rtio_iodev_sqe *stream_sqe;
	/** Stream reads waiting behind @a stream_sqe, oldest first */
	struct mpsc stream_reads;
#endif
};

int adc_emul_const_value_set(const struct device *dev, unsigned int chan,
			     uint32_t value)
{
	const struct adc_emul_config *config = dev->config;
	struct adc_emul_data *data = dev->data;
	struct adc_emul_chan_cfg *chan_cfg;

	if (chan >= config->num_channels) {
		LOG_ERR("unsupported channel %d", chan);
		return -EINVAL;
	}

	chan_cfg = &data->chan_cfg[chan];

	k_mutex_lock(&data->cfg_mtx, K_FOREVER);

	chan_cfg->input = ADC_EMUL_CONST_VALUE;
	chan_cfg->const_value = value;

	k_mutex_unlock(&data->cfg_mtx);

	return 0;
}

int adc_emul_const_raw_value_set(const struct device *dev, unsigned int chan, uint32_t raw_value)
{
	const struct adc_emul_config *config = dev->config;
	struct adc_emul_data *data = dev->data;
	struct adc_emul_chan_cfg *chan_cfg;

	if (chan >= config->num_channels) {
		LOG_ERR("unsupported channel %d", chan);
		return -EINVAL;
	}

	chan_cfg = &data->chan_cfg[chan];

	k_mutex_lock(&data->cfg_mtx, K_FOREVER);

	chan_cfg->input = ADC_EMUL_CONST_RAW_VALUE;
	chan_cfg->const_value = raw_value;

	k_mutex_unlock(&data->cfg_mtx);

	return 0;
}

int adc_emul_value_func_set(const struct device *dev, unsigned int chan, adc_emul_value_func func,
			    void *func_data)
{
	const struct adc_emul_config *config = dev->config;
	struct adc_emul_data *data = dev->data;
	struct adc_emul_chan_cfg *chan_cfg;

	if (chan >= config->num_channels) {
		LOG_ERR("unsupported channel %d", chan);
		return -EINVAL;
	}

	chan_cfg = &data->chan_cfg[chan];

	k_mutex_lock(&data->cfg_mtx, K_FOREVER);

	chan_cfg->func = func;
	chan_cfg->func_data = func_data;
	chan_cfg->input = ADC_EMUL_CUSTOM_FUNC;

	k_mutex_unlock(&data->cfg_mtx);

	return 0;
}

int adc_emul_raw_value_func_set(const struct device *dev, unsigned int chan,
				adc_emul_value_func func, void *func_data)
{
	const struct adc_emul_config *config = dev->config;
	struct adc_emul_data *data = dev->data;
	struct adc_emul_chan_cfg *chan_cfg;

	if (chan >= config->num_channels) {
		LOG_ERR("unsupported channel %d", chan);
		return -EINVAL;
	}

	chan_cfg = &data->chan_cfg[chan];

	k_mutex_lock(&data->cfg_mtx, K_FOREVER);

	chan_cfg->func = func;
	chan_cfg->func_data = func_data;
	chan_cfg->input = ADC_EMUL_CUSTOM_FUNC_RAW_VALUE;

	k_mutex_unlock(&data->cfg_mtx);

	return 0;
}

int adc_emul_ref_voltage_set(const struct device *dev, enum adc_reference ref,
			     uint16_t value)
{
	struct adc_emul_data *data = dev->data;
	int err = 0;

	k_mutex_lock(&data->cfg_mtx, K_FOREVER);

	switch (ref) {
	case ADC_REF_VDD_1:
		data->ref_vdd = value;
		break;
	case ADC_REF_INTERNAL:
		data->ref_int = value;
		break;
	case ADC_REF_EXTERNAL0:
		data->ref_ext0 = value;
		break;
	case ADC_REF_EXTERNAL1:
		data->ref_ext1 = value;
		break;
	default:
		err = -EINVAL;
	}

	k_mutex_unlock(&data->cfg_mtx);

	return err;
}

static int adc_emul_ref_get(const struct device *dev, enum adc_reference ref,
			    uint16_t *vref_mv)
{
	struct adc_emul_data *data = dev->data;
	uint16_t voltage;
	bool supported = true;

	k_mutex_lock(&data->cfg_mtx, K_FOREVER);

	switch (ref) {
	case ADC_REF_VDD_1:
		voltage = data->ref_vdd;
		break;
	case ADC_REF_VDD_1_2:
		voltage = data->ref_vdd / 2;
		break;
	case ADC_REF_VDD_1_3:
		voltage = data->ref_vdd / 3;
		break;
	case ADC_REF_VDD_1_4:
		voltage = data->ref_vdd / 4;
		break;
	case ADC_REF_INTERNAL:
		voltage = data->ref_int;
		break;
	case ADC_REF_EXTERNAL0:
		voltage = data->ref_ext0;
		break;
	case ADC_REF_EXTERNAL1:
		voltage = data->ref_ext1;
		break;
	default:
		supported = false;
		voltage = 0;
		break;
	}

	k_mutex_unlock(&data->cfg_mtx);

	if (!supported) {
		return -ENOTSUP;
	}

	if (voltage == 0U) {
		return -ENODATA;
	}

	*vref_mv = voltage;
	return 0;
}

/**
 * @brief Convert @p ref to reference voltage value in mV
 *
 * @param data Internal data of ADC emulator
 * @param ref Select which reference source should be used
 *
 * @return Reference voltage in mV
 * @return 0 on error
 */
static uint16_t adc_emul_get_ref_voltage(struct adc_emul_data *data,
					 enum adc_reference ref)
{
	uint16_t voltage;
	int err = adc_emul_ref_get(data->dev, ref, &voltage);

	return err == 0 ? voltage : 0;
}

static int adc_emul_channel_setup(const struct device *dev,
				  const struct adc_channel_cfg *channel_cfg)
{
	const struct adc_emul_config *config = dev->config;
	struct adc_emul_chan_cfg *emul_chan_cfg;
	struct adc_emul_data *data = dev->data;

	if (channel_cfg->channel_id >= config->num_channels) {
		LOG_ERR("unsupported channel id '%d'", channel_cfg->channel_id);
		return -ENOTSUP;
	}

	if (adc_emul_get_ref_voltage(data, channel_cfg->reference) == 0) {
		LOG_ERR("unsupported channel reference '%d'",
			channel_cfg->reference);
		return -ENOTSUP;
	}

	if (channel_cfg->differential) {
		LOG_WRN("differential mode requested; samples are provided as raw codes");
	}

	emul_chan_cfg = &data->chan_cfg[channel_cfg->channel_id];

	k_mutex_lock(&data->cfg_mtx, K_FOREVER);

	emul_chan_cfg->gain = channel_cfg->gain;
	emul_chan_cfg->ref = channel_cfg->reference;
	emul_chan_cfg->differential = channel_cfg->differential;

	k_mutex_unlock(&data->cfg_mtx);

	return 0;
}

/**
 * @brief Get the size of one sample in a sequence buffer
 *
 * @param resolution Resolution of the sample
 *
 * @return 2 bytes for resolutions up to 16 bit, 4 bytes above
 */
static size_t adc_emul_sample_size(uint8_t resolution)
{
	return resolution > ADC_EMUL_MAX_16BIT_RESOLUTION ? sizeof(uint32_t) : sizeof(uint16_t);
}

/**
 * @brief Create the mask of the largest raw value of @p resolution
 *
 * @param resolution Resolution in bits, 1 to 32
 *
 * @return Mask with the @p resolution lowest bits set
 */
static uint32_t adc_emul_res_mask(uint8_t resolution)
{
	return (uint32_t)BIT64_MASK(resolution);
}

/**
 * @brief Write one sample with the size given by @p resolution
 *
 * @param buf Where to write the sample
 * @param resolution Resolution of the sample
 * @param value Sample value
 *
 * @return Pointer behind the written sample
 */
static uint8_t *adc_emul_put_sample(uint8_t *buf, uint8_t resolution, uint32_t value)
{
	if (resolution > ADC_EMUL_MAX_16BIT_RESOLUTION) {
		*(uint32_t *)buf = value;
		return buf + sizeof(uint32_t);
	}

	*(uint16_t *)buf = (uint16_t)value;
	return buf + sizeof(uint16_t);
}

/**
 * @brief Check if buffer in @p sequence is big enough to hold all ADC samples
 *
 * @param dev ADC emulator device
 * @param sequence ADC sequence description
 *
 * @return 0 on success
 * @return -ENOMEM if buffer is not big enough
 */
static int adc_emul_check_buffer_size(const struct device *dev,
					 const struct adc_sequence *sequence)
{
	const struct adc_emul_config *config = dev->config;
	uint8_t channels = 0;
	size_t needed;
	uint32_t mask;

	for (mask = BIT(config->num_channels - 1); mask != 0; mask >>= 1) {
		if (mask & sequence->channels) {
			channels++;
		}
	}

	needed = channels * adc_emul_sample_size(sequence->resolution);
	if (sequence->options) {
		needed *= (1 + sequence->options->extra_samplings);
	}

	if (sequence->buffer_size < needed) {
		return -ENOMEM;
	}

	return 0;
}

/**
 * @brief Check that a sequence's resolution and channels are supported
 *
 * @param dev ADC emulator device
 * @param sequence ADC sequence description
 *
 * @return 0 on success
 * @return -ENOTSUP if requested resolution or channel is out side of supported
 *         range
 */
static int adc_emul_check_sequence(const struct device *dev,
				   const struct adc_sequence *sequence)
{
	const struct adc_emul_config *config = dev->config;

	if (sequence->resolution > ADC_EMUL_MAX_RESOLUTION ||
	    sequence->resolution == 0) {
		LOG_ERR("unsupported resolution %d", sequence->resolution);
		return -ENOTSUP;
	}

	if (find_msb_set(sequence->channels) > config->num_channels) {
		LOG_ERR("unsupported channels in mask: 0x%08x",
			sequence->channels);
		return -ENOTSUP;
	}

	return 0;
}

/**
 * @brief Start processing read request
 *
 * @param dev ADC emulator device
 * @param sequence ADC sequence description
 *
 * @return 0 on success
 * @return -ENOTSUP if requested resolution or channel is out side of supported
 *         range
 * @return -ENOMEM if buffer is not big enough
 *         (see @ref adc_emul_check_buffer_size)
 * @return other error code returned by adc_context_wait_for_completion
 */
static int adc_emul_start_read(const struct device *dev,
			       const struct adc_sequence *sequence)
{
	struct adc_emul_data *data = dev->data;
	int err;

	err = adc_emul_check_sequence(dev, sequence);
	if (err != 0) {
		return err;
	}

	err = adc_emul_check_buffer_size(dev, sequence);
	if (err) {
		LOG_ERR("buffer size too small");
		return err;
	}

	data->res_mask = adc_emul_res_mask(sequence->resolution);
	data->resolution = sequence->resolution;
	data->buf = sequence->buffer;
	adc_context_start_read(&data->ctx, sequence);

	return adc_context_wait_for_completion(&data->ctx);
}

static int adc_emul_read_common(const struct device *dev,
			       const struct adc_sequence *sequence,
			       bool is_async,
			       struct k_poll_signal *async)
{
	struct adc_emul_data *data = dev->data;
	int err;

	adc_context_lock(&data->ctx, is_async, async);
	err = adc_emul_start_read(dev, sequence);
	adc_context_release(&data->ctx, err);

	return err;
}

#ifdef CONFIG_ADC_ASYNC
static int adc_emul_read_async(const struct device *dev,
			       const struct adc_sequence *sequence,
			       struct k_poll_signal *async)
{
	return adc_emul_read_common(dev, sequence, true, async);
}
#endif

static int adc_emul_read(const struct device *dev,
			 const struct adc_sequence *sequence)
{
	return adc_emul_read_common(dev, sequence, false, NULL);
}

static void adc_context_start_sampling(struct adc_context *ctx)
{
	struct adc_emul_data *data = CONTAINER_OF(ctx, struct adc_emul_data,
						  ctx);

	data->channels = ctx->sequence.channels;
	data->repeat_buf = data->buf;

	k_sem_give(&data->sem);
}

static void adc_context_update_buffer_pointer(struct adc_context *ctx,
					      bool repeat_sampling)
{
	struct adc_emul_data *data = CONTAINER_OF(ctx, struct adc_emul_data,
						  ctx);

	if (repeat_sampling) {
		data->buf = data->repeat_buf;
	}
}

/**
 * @brief Convert input voltage of ADC @p chan to raw output value
 *
 * @param data Internal data of ADC emulator
 * @param chan ADC channel to sample
 * @param res_mask Largest raw value, raw inputs are trimmed to it
 * @param full_scale Raw value of an input at the reference voltage, mV inputs
 *                   are scaled and trimmed to it
 * @param result Raw output value
 *
 * @return 0 on success
 * @return -EINVAL if failed to get reference voltage or unknown input is
 *         selected
 * @return other error code returned by custom function
 */
static int adc_emul_get_chan_value(struct adc_emul_data *data, unsigned int chan, uint32_t res_mask,
				   uint32_t full_scale, uint32_t *result)
{
	struct adc_emul_chan_cfg *chan_cfg = &data->chan_cfg[chan];
	uint32_t input_mV;
	uint32_t ref_v;
	uint32_t limit = res_mask;
	uint64_t temp; /* Temporary 64 bit value prevent overflows */
	int err = 0;

	k_mutex_lock(&data->cfg_mtx, K_FOREVER);

	/* Get input voltage */
	switch (chan_cfg->input) {
	case ADC_EMUL_CONST_VALUE:
		input_mV = chan_cfg->const_value;
		break;

	case ADC_EMUL_CUSTOM_FUNC:
		err = chan_cfg->func(data->dev, chan, chan_cfg->func_data,
				     &input_mV);
		if (err) {
			LOG_ERR("failed to read channel %d (err %d)",
				chan, err);
			goto out;
		}
		break;

	case ADC_EMUL_CONST_RAW_VALUE:
		temp = chan_cfg->const_value;
		goto check_bound_and_out;

	case ADC_EMUL_CUSTOM_FUNC_RAW_VALUE:
		err = chan_cfg->func(data->dev, chan, chan_cfg->func_data, &input_mV);
		if (err) {
			LOG_ERR("failed to read channel %d (err %d)", chan, err);
			goto out;
		}
		temp = input_mV;
		goto check_bound_and_out;

	default:
		LOG_ERR("unknown input source %d", chan_cfg->input);
		err = -EINVAL;
		goto out;
	}

	/* Get reference voltage and apply inverted gain */
	ref_v = adc_emul_get_ref_voltage(data, chan_cfg->ref);
	err = adc_gain_invert(chan_cfg->gain, &ref_v);
	if (ref_v == 0 || err) {
		LOG_ERR("failed to get ref voltage (channel %d)", chan);
		err = -EINVAL;
		goto out;
	}

	/* Calculate output value */
	temp = (uint64_t)input_mV * full_scale / ref_v;
	limit = full_scale;

check_bound_and_out:
	/* If output value is greater than resolution, it has to be trimmed */
	if (temp > limit) {
		temp = limit;
	}

	*result = temp;

out:
	k_mutex_unlock(&data->cfg_mtx);

	return err;
}

/**
 * @brief Main function of thread which is used to collect samples from
 *        emulated ADC. When adc_context_start_sampling give semaphore,
 *        for each requested channel value function is called. Returned
 *        mV value is converted to output using reference voltage, gain
 *        and requested resolution.
 *
 * @param data Internal data of ADC emulator
 *
 * @return This thread should not end
 */
static void adc_emul_acquisition_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	struct adc_emul_data *data = p1;
	int err;

	while (true) {
		k_sem_take(&data->sem, K_FOREVER);

		err = 0;

		while (data->channels) {
			uint32_t result = 0;
			unsigned int chan = find_lsb_set(data->channels) - 1;
			/* Drivers of wide ADCs return differential samples as signed values */
			bool is_signed = data->chan_cfg[chan].differential &&
					 data->resolution > ADC_EMUL_MAX_16BIT_RESOLUTION;
			/* The positive range of a signed sample is one bit smaller */
			uint32_t full_scale = is_signed ? data->res_mask >> 1 : data->res_mask;

			LOG_DBG("reading channel %d", chan);

			err = adc_emul_get_chan_value(data, chan, data->res_mask, full_scale,
						      &result);
			if (err) {
				adc_context_complete(&data->ctx, err);
				break;
			}

			LOG_DBG("read channel %d, result = %u", chan, result);

			if (is_signed) {
				result = (uint32_t)sign_extend(result, data->resolution - 1);
			}

			data->buf = adc_emul_put_sample(data->buf, data->resolution, result);
			WRITE_BIT(data->channels, chan, 0);
		}

		if (!err) {
			adc_context_on_sampling_done(&data->ctx, data->dev);
		}
	}
}

#ifdef CONFIG_ADC_EMUL_STREAM

/* Stream buffer: header, vref_mv[num_channels], then frame_count frames of
 * num_channels raw codes in ascending channel order. Codes are uint16_t up to
 * 16-bit resolution and uint32_t above.
 */
struct adc_emul_stream_header {
	uint64_t timestamp_ns;
	uint32_t period_ns;
	uint32_t channels;
	uint16_t frame_count;
	uint8_t num_channels;
	uint8_t resolution;
	int16_t trigger;
	uint16_t reserved;
};

static const uint32_t *adc_emul_stream_vrefs(const struct adc_emul_stream_header *hdr)
{
	return (const uint32_t *)(hdr + 1);
}

static const void *adc_emul_stream_codes(const struct adc_emul_stream_header *hdr)
{
	return adc_emul_stream_vrefs(hdr) + hdr->num_channels;
}

static uint32_t adc_emul_stream_code(const struct adc_emul_stream_header *hdr, uint32_t idx)
{
	const void *codes = adc_emul_stream_codes(hdr);

	if (hdr->resolution > ADC_EMUL_MAX_16BIT_RESOLUTION) {
		return ((const uint32_t *)codes)[idx];
	}

	return ((const uint16_t *)codes)[idx];
}

/* Returns the trigger a read completes on and, through @p opt, its data option */
static int adc_emul_stream_trigger(const struct adc_read_config *read_cfg,
				   enum adc_stream_data_opt *opt)
{
	enum adc_stream_data_opt drdy_opt = ADC_STREAM_DATA_INCLUDE;

	*opt = ADC_STREAM_DATA_INCLUDE;
	if (!read_cfg->is_streaming) {
		return -1;
	}

	for (size_t i = 0; i < read_cfg->trigger_cnt; i++) {
		enum adc_trigger_type trigger = read_cfg->triggers[i].trigger;

		if (trigger == ADC_TRIG_FIFO_WATERMARK || trigger == ADC_TRIG_FIFO_FULL) {
			*opt = read_cfg->triggers[i].opt;
			return trigger;
		}

		if (trigger == ADC_TRIG_DATA_READY) {
			drdy_opt = read_cfg->triggers[i].opt;
		}
	}

	*opt = drdy_opt;

	return ADC_TRIG_DATA_READY;
}

static uint16_t adc_emul_stream_frames(const struct device *dev, int trigger)
{
	const struct adc_emul_config *config = dev->config;

	return (trigger == ADC_TRIG_FIFO_WATERMARK || trigger == ADC_TRIG_FIFO_FULL)
		       ? config->fifo_depth
		       : 1;
}

/* Called with stream_lock held */
static void adc_emul_stream_start(struct adc_emul_data *data, struct rtio_iodev_sqe *iodev_sqe)
{
	const struct adc_emul_config *config = data->dev->config;
	const struct adc_read_config *read_cfg;
	enum adc_stream_data_opt opt;
	uint16_t frames;

	data->stream_sqe = iodev_sqe;
	if (iodev_sqe == NULL) {
		return;
	}

	read_cfg = iodev_sqe->sqe.iodev->data;
	frames = adc_emul_stream_frames(data->dev, adc_emul_stream_trigger(read_cfg, &opt));
	(void)k_work_schedule(&data->stream_work,
			      K_USEC((uint64_t)config->sample_period_us * frames));
}

static void adc_emul_submit(const struct device *dev, struct rtio_iodev_sqe *iodev_sqe)
{
	const struct adc_read_config *read_cfg = iodev_sqe->sqe.iodev->data;
	struct adc_emul_data *data = dev->data;
	k_spinlock_key_t key;
	int err;

	if (read_cfg->sequence == NULL || read_cfg->sequence->channels == 0) {
		rtio_iodev_sqe_err(iodev_sqe, -EINVAL);
		return;
	}

	err = adc_emul_check_sequence(dev, read_cfg->sequence);
	if (err != 0) {
		rtio_iodev_sqe_err(iodev_sqe, err);
		return;
	}

	/* Reads, multishot or not, are served in submission order and complete
	 * later, never from here: a multishot re-arms inside its completion.
	 */
	key = k_spin_lock(&data->stream_lock);
	if (data->stream_sqe == NULL) {
		adc_emul_stream_start(data, iodev_sqe);
	} else {
		mpsc_push(&data->stream_reads, &iodev_sqe->q);
	}
	k_spin_unlock(&data->stream_lock, key);
}

static void adc_emul_stream_work(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct adc_emul_data *data = CONTAINER_OF(dwork, struct adc_emul_data, stream_work);
	const struct adc_emul_config *config = data->dev->config;
	const struct adc_read_config *read_cfg;
	const struct adc_sequence *seq;
	struct adc_emul_stream_header *hdr;
	struct rtio_iodev_sqe *iodev_sqe;
	uint8_t *codes;
	uint32_t *vrefs;
	k_spinlock_key_t key;
	uint32_t buf_len;
	uint32_t size;
	enum adc_stream_data_opt opt;
	uint8_t *buf;
	uint16_t frames;
	uint8_t num;
	int trigger;
	int err;

	/* Start the next read first, so that a multishot re-arm queues behind it */
	key = k_spin_lock(&data->stream_lock);
	iodev_sqe = data->stream_sqe;
	if (iodev_sqe != NULL) {
		struct mpsc_node *next = mpsc_pop(&data->stream_reads);

		adc_emul_stream_start(
			data, next == NULL ? NULL : CONTAINER_OF(next, struct rtio_iodev_sqe, q));
	}
	k_spin_unlock(&data->stream_lock, key);

	if (iodev_sqe == NULL) {
		return;
	}

	if (rtio_iodev_sqe_is_canceled(iodev_sqe)) {
		rtio_iodev_sqe_err(iodev_sqe, -ECANCELED);
		return;
	}

	read_cfg = iodev_sqe->sqe.iodev->data;
	seq = read_cfg->sequence;
	trigger = adc_emul_stream_trigger(read_cfg, &opt);
	num = POPCOUNT(seq->channels);

	/* There is no FIFO to keep samples in: NOP and DROP report the trigger alone */
	frames = (opt == ADC_STREAM_DATA_INCLUDE) ? adc_emul_stream_frames(data->dev, trigger) : 0;

	size = sizeof(*hdr) + num * sizeof(*vrefs) +
	       frames * num * adc_emul_sample_size(seq->resolution);
	err = rtio_sqe_rx_buf(iodev_sqe, size, size, &buf, &buf_len);
	if (err != 0) {
		LOG_WRN("no stream buffer: %d", err);
		rtio_iodev_sqe_err(iodev_sqe, -ENOMEM);
		return;
	}

	hdr = (struct adc_emul_stream_header *)buf;
	*hdr = (struct adc_emul_stream_header){
		.period_ns = config->sample_period_us * NSEC_PER_USEC,
		.channels = seq->channels,
		.frame_count = frames,
		.num_channels = num,
		.resolution = seq->resolution,
		.trigger = trigger,
	};
	vrefs = (uint32_t *)adc_emul_stream_vrefs(hdr);
	codes = (uint8_t *)adc_emul_stream_codes(hdr);

	for (uint8_t i = 0, chan = 0; i < num; chan++) {
		uint32_t ref_mv;

		if ((seq->channels & BIT(chan)) == 0U) {
			continue;
		}

		ref_mv = adc_emul_get_ref_voltage(data, data->chan_cfg[chan].ref);
		(void)adc_gain_invert(data->chan_cfg[chan].gain, &ref_mv);
		vrefs[i++] = ref_mv;
	}

	for (uint16_t f = 0; f < hdr->frame_count; f++) {
		for (uint8_t chan = 0; chan < config->num_channels; chan++) {
			const uint32_t res_mask = adc_emul_res_mask(seq->resolution);
			uint32_t code;

			if ((seq->channels & BIT(chan)) == 0U) {
				continue;
			}

			err = adc_emul_get_chan_value(data, chan, res_mask, res_mask, &code);
			if (err != 0) {
				rtio_iodev_sqe_err(iodev_sqe, err);
				return;
			}

			codes = adc_emul_put_sample(codes, seq->resolution, code);
		}
	}

	/* Samples were taken one period apart, ending now */
	hdr->timestamp_ns = k_ticks_to_ns_floor64(k_uptime_ticks());
	if (frames > 0) {
		hdr->timestamp_ns -= (uint64_t)(frames - 1) * hdr->period_ns;
	}

	rtio_iodev_sqe_ok(iodev_sqe, 0);
}

static int adc_emul_stream_chan_pos(const struct adc_emul_stream_header *hdr, uint32_t channel)
{
	if (channel >= 32U || (hdr->channels & BIT(channel)) == 0U) {
		return -ENOTSUP;
	}

	return POPCOUNT(hdr->channels & BIT_MASK(channel));
}

static int adc_emul_decoder_get_frame_count(const uint8_t *buffer, uint32_t channel,
					    uint16_t *frame_count)
{
	const struct adc_emul_stream_header *hdr = (const void *)buffer;
	int pos = adc_emul_stream_chan_pos(hdr, channel);

	if (pos < 0) {
		return pos;
	}

	*frame_count = hdr->frame_count;

	return 0;
}

static int adc_emul_decoder_get_size_info(struct adc_dt_spec adc_spec, uint32_t channel,
					  size_t *base_size, size_t *frame_size)
{
	ARG_UNUSED(adc_spec);
	ARG_UNUSED(channel);

	*base_size = sizeof(struct adc_data);
	*frame_size = sizeof(struct adc_sample_data);

	return 0;
}

static int adc_emul_decoder_decode(const uint8_t *buffer, uint32_t channel, uint32_t *fit,
				   uint16_t max_count, void *data_out)
{
	const struct adc_emul_stream_header *hdr = (const void *)buffer;
	struct adc_data *out = data_out;
	int pos = adc_emul_stream_chan_pos(hdr, channel);
	uint32_t vref_mv;
	uint64_t den;
	int8_t shift;
	int8_t scale_exp;
	uint16_t n;

	if (pos < 0) {
		return pos;
	}

	if (*fit >= hdr->frame_count) {
		return 0;
	}

	/* volts = value * 2^(shift - 31), with |volts| < 2^shift, and
	 * volts = code * vref_mv / (1000 * 2^resolution), so
	 * value = code * vref_mv * 2^scale_exp / 1000 with scale_exp = 31 - shift - resolution.
	 * A negative scale_exp, for wide codes, goes into the divisor to stay in 64 bit.
	 */
	vref_mv = adc_emul_stream_vrefs(hdr)[pos];
	shift = (int8_t)(32 - __builtin_clz(MAX(DIV_ROUND_UP(vref_mv, 1000), 1)));
	scale_exp = (int8_t)(31 - shift - hdr->resolution);
	den = (uint64_t)1000 << MAX(-scale_exp, 0);

	out->header.base_timestamp_ns = hdr->timestamp_ns + (uint64_t)*fit * hdr->period_ns;
	out->shift = shift;

	for (n = 0; n < max_count && *fit < hdr->frame_count; n++, (*fit)++) {
		uint32_t code = adc_emul_stream_code(hdr, *fit * hdr->num_channels + pos);
		uint64_t num = ((uint64_t)code * vref_mv) << MAX(scale_exp, 0);

		out->readings[n].timestamp_delta = n * hdr->period_ns;
		out->readings[n].value = (q31_t)((num + den / 2) / den);
	}

	out->header.reading_count = n;

	return n;
}

static bool adc_emul_decoder_has_trigger(const uint8_t *buffer, enum adc_trigger_type trigger)
{
	const struct adc_emul_stream_header *hdr = (const void *)buffer;

	return hdr->trigger == (int16_t)trigger;
}

ADC_DECODER_API_DT_DEFINE() = {
	.get_frame_count = adc_emul_decoder_get_frame_count,
	.get_size_info = adc_emul_decoder_get_size_info,
	.decode = adc_emul_decoder_decode,
	.has_trigger = adc_emul_decoder_has_trigger,
};

static int adc_emul_get_decoder(const struct device *dev, const struct adc_decoder_api **api)
{
	ARG_UNUSED(dev);

	*api = &ADC_DECODER_NAME();

	return 0;
}

#endif /* CONFIG_ADC_EMUL_STREAM */

/**
 * @brief Function called on init for each ADC emulator device. It setups all
 *        channels to return constant 0 mV and create acquisition thread.
 *
 * @param dev ADC emulator device
 *
 * @return 0 on success
 */
static int adc_emul_init(const struct device *dev)
{
	const struct adc_emul_config *config = dev->config;
	struct adc_emul_data *data = dev->data;
	int chan;

	data->dev = dev;

	k_sem_init(&data->sem, 0, 1);
	k_mutex_init(&data->cfg_mtx);

	for (chan = 0; chan < config->num_channels; chan++) {
		struct adc_emul_chan_cfg *chan_cfg = &data->chan_cfg[chan];

		chan_cfg->func = NULL;
		chan_cfg->func_data = NULL;
		chan_cfg->input = ADC_EMUL_CONST_VALUE;
		chan_cfg->const_value = 0;
	}

	k_thread_create(&data->thread, data->stack,
			CONFIG_ADC_EMUL_ACQUISITION_THREAD_STACK_SIZE,
			adc_emul_acquisition_thread,
			data, NULL, NULL,
			CONFIG_ADC_EMUL_ACQUISITION_THREAD_PRIO,
			0, K_NO_WAIT);

	adc_context_unlock_unconditionally(&data->ctx);

#ifdef CONFIG_ADC_EMUL_STREAM
	k_work_init_delayable(&data->stream_work, adc_emul_stream_work);
	mpsc_init(&data->stream_reads);
#endif

	return 0;
}

#define ADC_EMUL_INIT(_num)						\
	static DEVICE_API(adc, adc_emul_api_##_num) = {			\
		.channel_setup = adc_emul_channel_setup,		\
		.read = adc_emul_read,					\
		.ref_internal = DT_INST_PROP(_num, ref_internal_mv),	\
		.ref_get = adc_emul_ref_get,				\
		IF_ENABLED(CONFIG_ADC_ASYNC,				\
			(.read_async = adc_emul_read_async,))		\
		IF_ENABLED(CONFIG_ADC_EMUL_STREAM,			\
			(.submit = adc_emul_submit,			\
			 .get_decoder = adc_emul_get_decoder,))		\
	};								\
									\
	static struct adc_emul_chan_cfg					\
		adc_emul_ch_cfg_##_num[DT_INST_PROP(_num, nchannels)];	\
									\
	static const struct adc_emul_config adc_emul_config_##_num = {	\
		.num_channels = DT_INST_PROP(_num, nchannels),		\
		IF_ENABLED(CONFIG_ADC_EMUL_STREAM,			\
			(.sample_period_us =				\
				DT_INST_PROP(_num, sample_period_us),	\
			 .fifo_depth = DT_INST_PROP(_num, fifo_depth),))	\
	};								\
									\
	static struct adc_emul_data adc_emul_data_##_num = {		\
		ADC_CONTEXT_INIT_TIMER(adc_emul_data_##_num, ctx),	\
		ADC_CONTEXT_INIT_LOCK(adc_emul_data_##_num, ctx),	\
		ADC_CONTEXT_INIT_SYNC(adc_emul_data_##_num, ctx),	\
		.chan_cfg = adc_emul_ch_cfg_##_num,			\
		.ref_vdd = DT_INST_PROP(_num, ref_vdd_mv),		\
		.ref_ext0 = DT_INST_PROP(_num, ref_external0_mv),	\
		.ref_ext1 = DT_INST_PROP(_num, ref_external1_mv),	\
		.ref_int = DT_INST_PROP(_num, ref_internal_mv),		\
	};								\
									\
	DEVICE_DT_INST_DEFINE(_num, adc_emul_init, NULL,		\
			      &adc_emul_data_##_num,			\
			      &adc_emul_config_##_num, POST_KERNEL,	\
			      CONFIG_ADC_INIT_PRIORITY,			\
			      &adc_emul_api_##_num);

DT_INST_FOREACH_STATUS_OKAY(ADC_EMUL_INIT)

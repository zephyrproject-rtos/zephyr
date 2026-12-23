/*
 * Copyright (c) 2026 Analog Devices, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/adc.h>
#include <zephyr/drivers/adc/adc_emul.h>
#include <zephyr/kernel.h>
#include <zephyr/rtio/rtio.h>
#include <zephyr/ztest.h>

#define ADC_NODE	DT_INST(0, zephyr_adc_emul)
#define REF_MV		DT_PROP(ADC_NODE, ref_internal_mv)
#define FIFO_DEPTH	DT_PROP(ADC_NODE, fifo_depth)
#define PERIOD_US	DT_PROP(ADC_NODE, sample_period_us)
#define RESOLUTION	10
#define BLOCK_SIZE	128
#define NUM_BLOCKS	4

static const struct device *const adc_dev = DEVICE_DT_GET(ADC_NODE);

static const struct adc_dt_spec specs[] = {
	{ .dev = DEVICE_DT_GET(ADC_NODE), .channel_id = 0 },
	{ .dev = DEVICE_DT_GET(ADC_NODE), .channel_id = 1 },
};

static struct adc_sequence seq = {
	.channels = BIT(0) | BIT(1),
	.resolution = RESOLUTION,
};

#define STREAM_IODEV(name, trig, data_opt, streaming)					\
	static const struct adc_stream_trigger name##_triggers[] = {			\
		{ .trigger = trig, .opt = data_opt },					\
	};										\
	static struct adc_read_config name##_cfg = {					\
		.adc = DEVICE_DT_GET(ADC_NODE),						\
		.is_streaming = streaming,						\
		.adc_spec = specs,							\
		.adc_spec_cnt = ARRAY_SIZE(specs),					\
		.triggers = name##_triggers,						\
		.trigger_cnt = ARRAY_SIZE(name##_triggers),				\
		.sequence = &seq,							\
	};										\
	RTIO_IODEV_DEFINE(name, &__adc_iodev_api, &name##_cfg)

STREAM_IODEV(fifo_iodev, ADC_TRIG_FIFO_WATERMARK, ADC_STREAM_DATA_INCLUDE, true);
STREAM_IODEV(drdy_iodev, ADC_TRIG_DATA_READY, ADC_STREAM_DATA_INCLUDE, true);
STREAM_IODEV(fifo_drop_iodev, ADC_TRIG_FIFO_WATERMARK, ADC_STREAM_DATA_DROP, true);
STREAM_IODEV(drdy_nop_iodev, ADC_TRIG_DATA_READY, ADC_STREAM_DATA_NOP, true);

RTIO_DEFINE_WITH_MEMPOOL(ctx, 4, NUM_BLOCKS + 1, NUM_BLOCKS, BLOCK_SIZE, sizeof(void *));

static uint32_t ramp[2];
static uint8_t resolution;

static uint32_t res_mask(void)
{
	return (uint32_t)BIT64_MASK(resolution);
}

/* Each read of a channel returns the next code */
static int ramp_func(const struct device *dev, unsigned int chan, void *data, uint32_t *result)
{
	*result = ramp[chan]++ & res_mask();

	return 0;
}

static const struct adc_decoder_api *decoder(void)
{
	const struct adc_decoder_api *api;

	zassert_ok(adc_get_decoder(adc_dev, &api));
	zassert_not_null(api);

	return api;
}

static struct rtio_cqe *wait_cqe(void)
{
	struct rtio_cqe *cqe = NULL;

	for (int i = 0; i < 1000 && cqe == NULL; i++) {
		cqe = rtio_cqe_consume(&ctx);
		if (cqe == NULL) {
			k_msleep(1);
		}
	}

	zassert_not_null(cqe, "no completion");

	return cqe;
}

/* Take one completion; returns its result and the buffer, if any */
static int take(uint8_t **buf, uint32_t *len)
{
	struct rtio_cqe *cqe = wait_cqe();
	int result = cqe->result;

	*buf = NULL;
	if (result >= 0) {
		zassert_ok(rtio_cqe_get_mempool_buffer(&ctx, cqe, buf, len));
	}
	rtio_cqe_release(&ctx, cqe);

	return result;
}

static void drain(void)
{
	struct rtio_cqe *cqe;
	uint8_t *buf;
	uint32_t len;

	while ((cqe = rtio_cqe_consume(&ctx)) != NULL) {
		if (cqe->result >= 0 &&
		    rtio_cqe_get_mempool_buffer(&ctx, cqe, &buf, &len) == 0) {
			rtio_release_buffer(&ctx, buf, len);
		}
		rtio_cqe_release(&ctx, cqe);
	}
}

/* Cancel a multishot and wait for its terminal completion */
static void stop(rtio_sqe_handle_t handle)
{
	uint8_t *buf;
	uint32_t len;
	int ret;

	zassert_ok(rtio_sqe_cancel(&ctx, handle));
	do {
		ret = take(&buf, &len);
		if (buf != NULL) {
			rtio_release_buffer(&ctx, buf, len);
		}
	} while (ret >= 0);

	zassert_equal(ret, -ECANCELED);
}

static int32_t expected_uv(uint32_t code)
{
	return (int32_t)(((uint64_t)code * REF_MV * 1000 + BIT64(resolution - 1)) >> resolution);
}

static int32_t to_uv(q31_t value, int8_t shift)
{
	int64_t uv = (int64_t)value * 1000000;

	return (int32_t)((uv + BIT64(30 - shift)) >> (31 - shift));
}

/* Check one capture: @p frames ramp codes per channel, starting at @p first */
static void check_capture(const uint8_t *buf, uint16_t frames, const uint32_t first[2])
{
	const struct adc_decoder_api *api = decoder();
	uint64_t prev_ts = 0;

	for (int c = 0; c < 2; c++) {
		uint16_t count;
		uint32_t fit = 0;

		zassert_ok(api->get_frame_count(buf, c, &count));
		zassert_equal(count, frames);

		for (uint16_t f = 0; f < frames; f++) {
			struct adc_data data;
			uint32_t code = (first[c] + f) & res_mask();

			zassert_equal(api->decode(buf, c, &fit, 1, &data), 1);
			zassert_equal(fit, f + 1);
			zassert_within(to_uv(data.readings[0].value, data.shift),
				       expected_uv(code), 1, "frame %u chan %d", f, c);
			if (f > 0) {
				zassert_equal(data.header.base_timestamp_ns - prev_ts,
					      PERIOD_US * NSEC_PER_USEC);
			}
			prev_ts = data.header.base_timestamp_ns;
		}

		struct adc_data data;

		zassert_equal(api->decode(buf, c, &fit, 1, &data), 0, "past the end");
	}
}

static void before(void *f)
{
	ARG_UNUSED(f);

	ramp[0] = 0;
	ramp[1] = 100;
	for (int c = 0; c < 2; c++) {
		struct adc_channel_cfg cfg = {
			.gain = ADC_GAIN_1,
			.reference = ADC_REF_INTERNAL,
			.acquisition_time = ADC_ACQ_TIME_DEFAULT,
			.channel_id = c,
		};

		zassert_ok(adc_channel_setup(adc_dev, &cfg));
		zassert_ok(adc_emul_raw_value_func_set(adc_dev, c, ramp_func, NULL));
	}
	seq.channels = BIT(0) | BIT(1);
	resolution = RESOLUTION;
	seq.resolution = resolution;
	drain();
}

ZTEST(adc_emul_stream, test_fifo_multishot)
{
	rtio_sqe_handle_t handle;
	uint32_t first[2] = {0, 100};
	uint8_t *buf;
	uint32_t len;

	zassert_ok(adc_stream(&fifo_iodev, &ctx, NULL, &handle));

	for (int i = 0; i < 3; i++) {
		zassert_ok(take(&buf, &len));
		zassert_true(decoder()->has_trigger(buf, ADC_TRIG_FIFO_WATERMARK));
		zassert_false(decoder()->has_trigger(buf, ADC_TRIG_DATA_READY));
		check_capture(buf, FIFO_DEPTH, first);
		rtio_release_buffer(&ctx, buf, len);
		first[0] += FIFO_DEPTH;
		first[1] += FIFO_DEPTH;
	}

	stop(handle);
}

ZTEST(adc_emul_stream, test_data_ready_one_frame)
{
	rtio_sqe_handle_t handle;
	uint32_t first[2] = {0, 100};
	uint8_t *buf;
	uint32_t len;

	zassert_ok(adc_stream(&drdy_iodev, &ctx, NULL, &handle));
	zassert_ok(take(&buf, &len));
	zassert_true(decoder()->has_trigger(buf, ADC_TRIG_DATA_READY));
	check_capture(buf, 1, first);
	rtio_release_buffer(&ctx, buf, len);
	stop(handle);
}

/* NOP and DROP complete on the trigger without samples */
static void check_no_data(struct rtio_iodev *iodev, enum adc_trigger_type trigger)
{
	const struct adc_decoder_api *api = decoder();
	rtio_sqe_handle_t handle;
	struct adc_data data;
	uint32_t fit = 0;
	uint16_t count;
	uint8_t *buf;
	uint32_t len;

	zassert_ok(adc_stream(iodev, &ctx, NULL, &handle));
	zassert_ok(take(&buf, &len));
	zassert_true(api->has_trigger(buf, trigger));
	for (int c = 0; c < 2; c++) {
		zassert_ok(api->get_frame_count(buf, c, &count));
		zassert_equal(count, 0);
		zassert_equal(api->decode(buf, c, &fit, 1, &data), 0);
	}
	rtio_release_buffer(&ctx, buf, len);
	stop(handle);

	/* No channel was sampled */
	zassert_equal(ramp[0], 0);
	zassert_equal(ramp[1], 100);
}

ZTEST(adc_emul_stream, test_fifo_drop)
{
	check_no_data(&fifo_drop_iodev, ADC_TRIG_FIFO_WATERMARK);
}

ZTEST(adc_emul_stream, test_data_ready_nop)
{
	check_no_data(&drdy_nop_iodev, ADC_TRIG_DATA_READY);
}

ZTEST(adc_emul_stream, test_single_read)
{
	struct rtio_sqe *sqe = rtio_sqe_acquire(&ctx);
	uint32_t first[2] = {0, 100};
	uint8_t *buf;
	uint32_t len;

	zassert_not_null(sqe);
	rtio_sqe_prep_read_with_pool(sqe, &fifo_iodev, RTIO_PRIO_NORM, NULL);
	rtio_submit(&ctx, 0);

	zassert_ok(take(&buf, &len));
	check_capture(buf, FIFO_DEPTH, first);
	rtio_release_buffer(&ctx, buf, len);

	/* No re-arm */
	k_usleep(4 * FIFO_DEPTH * PERIOD_US);
	zassert_is_null(rtio_cqe_consume(&ctx));
}

ZTEST(adc_emul_stream, test_channel_subset)
{
	const struct adc_decoder_api *api = decoder();
	rtio_sqe_handle_t handle;
	struct adc_data data;
	uint32_t fit = 0;
	uint16_t count;
	uint8_t *buf;
	uint32_t len;

	seq.channels = BIT(1);
	zassert_ok(adc_stream(&fifo_iodev, &ctx, NULL, &handle));
	zassert_ok(take(&buf, &len));

	zassert_equal(api->get_frame_count(buf, 0, &count), -ENOTSUP);
	zassert_equal(api->decode(buf, 0, &fit, 1, &data), -ENOTSUP);
	zassert_ok(api->get_frame_count(buf, 1, &count));
	zassert_equal(api->decode(buf, 1, &fit, 1, &data), 1);
	zassert_within(to_uv(data.readings[0].value, data.shift), expected_uv(100), 1);
	/* Channel 0 was not sampled */
	zassert_equal(ramp[0], 0);

	rtio_release_buffer(&ctx, buf, len);
	stop(handle);
}

ZTEST(adc_emul_stream, test_decode_many)
{
	const struct adc_decoder_api *api = decoder();
	rtio_sqe_handle_t handle;
	size_t base, frame;
	uint32_t fit = 0;
	uint8_t *buf;
	uint32_t len;

	zassert_ok(api->get_size_info(specs[0], 0, &base, &frame));
	zassert_equal(base, sizeof(struct adc_data));
	zassert_equal(frame, sizeof(struct adc_sample_data));

	uint8_t out_buf[sizeof(struct adc_data) +
			(FIFO_DEPTH - 1) * sizeof(struct adc_sample_data)] __aligned(8);
	struct adc_data *out = (struct adc_data *)out_buf;

	zassert_ok(adc_stream(&fifo_iodev, &ctx, NULL, &handle));
	zassert_ok(take(&buf, &len));

	zassert_equal(api->decode(buf, 0, &fit, FIFO_DEPTH, out), FIFO_DEPTH);
	zassert_equal(out->header.reading_count, FIFO_DEPTH);
	for (int f = 0; f < FIFO_DEPTH; f++) {
		zassert_within(to_uv(out->readings[f].value, out->shift), expected_uv(f), 1);
		zassert_equal(out->readings[f].timestamp_delta, f * PERIOD_US * NSEC_PER_USEC);
	}

	rtio_release_buffer(&ctx, buf, len);
	stop(handle);
}

ZTEST(adc_emul_stream, test_cancel_restart)
{
	rtio_sqe_handle_t handle;
	uint8_t *buf;
	uint32_t len;

	for (int i = 0; i < 5; i++) {
		zassert_ok(adc_stream(&fifo_iodev, &ctx, NULL, &handle));
		zassert_ok(take(&buf, &len));
		rtio_release_buffer(&ctx, buf, len);
		stop(handle);
	}
}

ZTEST(adc_emul_stream, test_mempool_full_ends_stream)
{
	rtio_sqe_handle_t handle;
	uint8_t *held[NUM_BLOCKS];
	uint32_t held_len[NUM_BLOCKS];
	uint8_t *buf;
	uint32_t len;
	int n = 0;
	int ret;

	zassert_ok(adc_stream(&fifo_iodev, &ctx, NULL, &handle));

	/* Hold every buffer; the stream must end, not hang */
	while ((ret = take(&buf, &len)) >= 0) {
		zassert_true(n < NUM_BLOCKS, "stream outlived its mempool");
		held[n] = buf;
		held_len[n++] = len;
	}

	zassert_equal(ret, -ENOMEM);
	for (int i = 0; i < n; i++) {
		rtio_release_buffer(&ctx, held[i], held_len[i]);
	}

	/* And it can restart */
	zassert_ok(adc_stream(&fifo_iodev, &ctx, NULL, &handle));
	zassert_ok(take(&buf, &len));
	rtio_release_buffer(&ctx, buf, len);
	stop(handle);
}

/* Take one completion, which must carry @p userdata */
static void take_from(void *userdata, uint8_t **buf, uint32_t *len)
{
	struct rtio_cqe *cqe = wait_cqe();

	zassert_equal(cqe->userdata, userdata);
	zassert_ok(cqe->result);
	zassert_ok(rtio_cqe_get_mempool_buffer(&ctx, cqe, buf, len));
	rtio_cqe_release(&ctx, cqe);
}

ZTEST(adc_emul_stream, test_second_submit_queues)
{
	rtio_sqe_handle_t handle;
	uint32_t first[2] = {0, 100};
	struct rtio_sqe *sqe;
	uint8_t *buf;
	uint32_t len;

	zassert_ok(adc_stream(&fifo_iodev, &ctx, NULL, &handle));

	sqe = rtio_sqe_acquire(&ctx);
	zassert_not_null(sqe);
	rtio_sqe_prep_read_with_pool(sqe, &drdy_iodev, RTIO_PRIO_NORM, (void *)1);
	rtio_submit(&ctx, 0);

	/* The stream, then the read queued behind it, then the stream re-armed */
	take_from(NULL, &buf, &len);
	check_capture(buf, FIFO_DEPTH, first);
	rtio_release_buffer(&ctx, buf, len);
	first[0] += FIFO_DEPTH;
	first[1] += FIFO_DEPTH;

	take_from((void *)1, &buf, &len);
	check_capture(buf, 1, first);
	rtio_release_buffer(&ctx, buf, len);
	first[0]++;
	first[1]++;

	take_from(NULL, &buf, &len);
	check_capture(buf, FIFO_DEPTH, first);
	rtio_release_buffer(&ctx, buf, len);

	stop(handle);
}

ZTEST(adc_emul_stream, test_queued_read_cancel)
{
	rtio_sqe_handle_t stream_handle;
	rtio_sqe_handle_t handle;
	struct rtio_sqe *sqe;
	struct rtio_cqe *cqe;
	uint8_t *buf;
	uint32_t len;

	zassert_ok(adc_stream(&fifo_iodev, &ctx, NULL, &stream_handle));

	sqe = rtio_sqe_acquire(&ctx);
	zassert_not_null(sqe);
	rtio_sqe_prep_read_with_pool(sqe, &drdy_iodev, RTIO_PRIO_NORM, (void *)1);
	handle = rtio_sqe_handle(&ctx, sqe);
	rtio_submit(&ctx, 0);
	zassert_ok(rtio_sqe_cancel(&ctx, handle));

	take_from(NULL, &buf, &len);
	rtio_release_buffer(&ctx, buf, len);

	cqe = wait_cqe();
	zassert_equal(cqe->userdata, (void *)1);
	zassert_equal(cqe->result, -ECANCELED);
	rtio_cqe_release(&ctx, cqe);

	stop(stream_handle);
}

/* Codes above 16 bit take 32 bit in the stream; check them up to full scale */
static void check_wide(uint8_t res)
{
	rtio_sqe_handle_t handle;
	uint32_t first[2];
	uint8_t *buf;
	uint32_t len;

	resolution = res;
	seq.resolution = res;
	/* Channel 0 wraps from full scale to 0, channel 1 starts at half scale */
	ramp[0] = res_mask() - 1;
	ramp[1] = (uint32_t)BIT64(res - 1);
	first[0] = ramp[0];
	first[1] = ramp[1];

	zassert_ok(adc_stream(&fifo_iodev, &ctx, NULL, &handle));
	zassert_ok(take(&buf, &len));
	check_capture(buf, FIFO_DEPTH, first);
	rtio_release_buffer(&ctx, buf, len);
	stop(handle);
}

ZTEST(adc_emul_stream, test_24bit)
{
	check_wide(24);
}

ZTEST(adc_emul_stream, test_32bit)
{
	check_wide(32);
}

ZTEST(adc_emul_stream, test_bad_sequence)
{
	uint8_t *buf;
	uint32_t len;

	seq.resolution = 0;
	zassert_ok(adc_stream(&fifo_iodev, &ctx, NULL, NULL));
	zassert_equal(take(&buf, &len), -ENOTSUP);

	seq.resolution = resolution;
	seq.channels = 0;
	zassert_ok(adc_stream(&fifo_iodev, &ctx, NULL, NULL));
	zassert_equal(take(&buf, &len), -EINVAL);
}

ZTEST_SUITE(adc_emul_stream, NULL, NULL, before, NULL, NULL);

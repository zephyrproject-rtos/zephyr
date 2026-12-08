/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Checks the zephyr,videodec device by decoding images produced by the zephyr,videoenc device
 * from synthesized frames, and comparing the result with the source frames. No camera, test
 * image or host tool is needed.
 */

#include <stdlib.h>

#include <zephyr/cache.h>
#include <zephyr/device.h>
#include <zephyr/drivers/video.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/video/video.h>
#include <zephyr/ztest.h>

LOG_MODULE_REGISTER(test_video_jpeg_decoder, LOG_LEVEL_INF);

#define WIDTH      64
#define HEIGHT     48
/* Not a multiple of the MCU size, so the last MCU row and column are partial */
#define ODD_WIDTH  70
#define ODD_HEIGHT 50
#define MAX_WIDTH  80
#define MAX_HEIGHT 64
#define MAX_PIXELS (MAX_WIDTH * MAX_HEIGHT)
#define JPEG_SIZE  (MAX_PIXELS * 2 + 1024)

/*
 * Largest mean and largest absolute difference with the source, per 8-bit component. RGB565
 * frames also lose the low bits of each component.
 */
#define MAX_MEAN_DIFF_YUV 2
#define MAX_DIFF_YUV      8
#define MAX_MEAN_DIFF_RGB 6
#define MAX_DIFF_RGB      32

static const struct device *const enc = DEVICE_DT_GET(DT_CHOSEN(zephyr_videoenc));
static const struct device *const dec = DEVICE_DT_GET(DT_CHOSEN(zephyr_videodec));

static struct video_buffer *src_buf;
static struct video_buffer *jpeg_buf;
static struct video_buffer *out_buf;
static uint32_t width;
static uint32_t height;

/* Decoded frame to compare other output formats against */
static uint8_t ref[MAX_PIXELS * 2];

static void sync_buf(struct video_buffer *vbuf)
{
	(void)sys_cache_data_flush_and_invd_range(vbuf->buffer, vbuf->size);
}

/* Smooth pictures, which a high quality JPEG image keeps close to the source */
static uint8_t src_y(uint32_t x, uint32_t y)
{
	return (uint8_t)(32U + x * 128U / width + y * 64U / height);
}

static uint8_t src_u(uint32_t x, uint32_t y)
{
	return (uint8_t)(96U + x * 64U / width);
}

static uint8_t src_v(uint32_t x, uint32_t y)
{
	return (uint8_t)(160U - y * 64U / height);
}

static uint16_t src_rgb565(uint32_t x, uint32_t y)
{
	uint16_t r = (uint16_t)(4U + x * 24U / width);
	uint16_t g = (uint16_t)(8U + y * 48U / height);
	uint16_t b = (uint16_t)(24U - (x + y) * 16U / (width + height));

	return (uint16_t)((r << 11) | (g << 5) | b);
}

static void fill_source(uint32_t pixfmt)
{
	uint8_t *p = src_buf->buffer;
	uint32_t w = width;
	uint32_t h = height;

	if (pixfmt == VIDEO_PIX_FMT_RGB565) {
		for (uint32_t y = 0; y < h; y++) {
			for (uint32_t x = 0; x < w; x++) {
				sys_put_le16(src_rgb565(x, y), &p[(y * w + x) * 2U]);
			}
		}
		src_buf->bytesused = w * h * 2U;
	} else {
		for (uint32_t y = 0; y < h; y++) {
			for (uint32_t x = 0; x < w; x++) {
				p[y * w + x] = src_y(x, y);
			}
		}
		for (uint32_t y = 0; y < h / 2U; y++) {
			for (uint32_t x = 0; x < w / 2U; x++) {
				p[w * h + y * w + 2U * x] = src_u(2U * x, 2U * y);
				p[w * h + y * w + 2U * x + 1U] = src_v(2U * x, 2U * y);
			}
		}
		src_buf->bytesused = w * h * 3U / 2U;
	}
	sync_buf(src_buf);
}

/* Encode a synthesized NV12 or RGB565 frame into jpeg_buf */
static void encode(uint32_t pixfmt, uint32_t w, uint32_t h)
{
	struct video_format fmt = {
		.type = VIDEO_BUF_TYPE_INPUT,
		.pixelformat = pixfmt,
		.width = w,
		.height = h,
	};
	struct video_control ctrl = {.id = VIDEO_CID_JPEG_COMPRESSION_QUALITY, .val = 100};
	struct video_buffer *vbuf;

	width = w;
	height = h;

	zassert_ok(video_set_format(enc, &fmt));
	fmt.type = VIDEO_BUF_TYPE_OUTPUT;
	fmt.pixelformat = VIDEO_PIX_FMT_JPEG;
	zassert_ok(video_set_format(enc, &fmt));
	zassert_ok(video_set_ctrl(enc, &ctrl));

	fill_source(pixfmt);
	sync_buf(jpeg_buf);

	jpeg_buf->type = VIDEO_BUF_TYPE_OUTPUT;
	zassert_ok(video_enqueue(enc, jpeg_buf));
	src_buf->type = VIDEO_BUF_TYPE_INPUT;
	zassert_ok(video_enqueue(enc, src_buf));

	vbuf = &(struct video_buffer){.type = VIDEO_BUF_TYPE_OUTPUT};
	zassert_ok(video_dequeue(enc, &vbuf, K_SECONDS(1)));
	zassert_equal_ptr(vbuf, jpeg_buf);
	vbuf = &(struct video_buffer){.type = VIDEO_BUF_TYPE_INPUT};
	zassert_ok(video_dequeue(enc, &vbuf, K_SECONDS(1)));
	zassert_equal_ptr(vbuf, src_buf);

	sync_buf(jpeg_buf);
	zassert_true(jpeg_buf->bytesused > 0U, "no JPEG image");
}

/* Set the decoder input size and output format */
static void configure(uint32_t pixfmt, uint32_t w, uint32_t h)
{
	struct video_format fmt = {.type = VIDEO_BUF_TYPE_INPUT};

	/* An odd size needs an RGB565 output format before the input format is set */
	if (pixfmt != VIDEO_PIX_FMT_NV12 && pixfmt != VIDEO_PIX_FMT_YUV420) {
		zassert_ok(video_get_format(dec, &fmt));
		fmt.type = VIDEO_BUF_TYPE_OUTPUT;
		fmt.pixelformat = pixfmt;
		zassert_ok(video_set_format(dec, &fmt));
	}

	fmt = (struct video_format){
		.type = VIDEO_BUF_TYPE_INPUT,
		.pixelformat = VIDEO_PIX_FMT_JPEG,
		.width = w,
		.height = h,
	};
	zassert_ok(video_set_format(dec, &fmt), "input %ux%u", w, h);

	fmt.type = VIDEO_BUF_TYPE_OUTPUT;
	fmt.pixelformat = pixfmt;
	zassert_ok(video_set_format(dec, &fmt), "output %s %ux%u", VIDEO_FOURCC_TO_STR(pixfmt), w,
		   h);
	zassert_true(fmt.size <= out_buf->size);
}

/* Decode jpeg_buf into out_buf, check that both buffers are returned and return the result */
static int decode(uint64_t timestamp)
{
	struct video_buffer *vbuf;
	int ret;

	jpeg_buf->timestamp = timestamp;
	out_buf->timestamp = 0;
	out_buf->bytesused = 1;
	sync_buf(out_buf);

	out_buf->type = VIDEO_BUF_TYPE_OUTPUT;
	zassert_ok(video_enqueue(dec, out_buf));
	jpeg_buf->type = VIDEO_BUF_TYPE_INPUT;
	ret = video_enqueue(dec, jpeg_buf);

	vbuf = &(struct video_buffer){.type = VIDEO_BUF_TYPE_OUTPUT};
	zassert_ok(video_dequeue(dec, &vbuf, K_SECONDS(1)), "no output");
	zassert_equal_ptr(vbuf, out_buf);
	vbuf = &(struct video_buffer){.type = VIDEO_BUF_TYPE_INPUT};
	zassert_ok(video_dequeue(dec, &vbuf, K_SECONDS(1)), "input not returned");
	zassert_equal_ptr(vbuf, jpeg_buf);

	sync_buf(out_buf);
	if (ret < 0) {
		zassert_equal(out_buf->bytesused, 0U, "failed frame has %u bytes",
			      out_buf->bytesused);
	}

	return ret;
}

/* Decode jpeg_buf and check the size and timestamp of the frame */
static void decode_ok(uint32_t pixfmt)
{
	struct video_format fmt = {.type = VIDEO_BUF_TYPE_OUTPUT};
	uint64_t timestamp = 1000U + pixfmt;

	zassert_ok(decode(timestamp), "%s", VIDEO_FOURCC_TO_STR(pixfmt));

	zassert_ok(video_get_format(dec, &fmt));
	zassert_equal(fmt.pixelformat, pixfmt);
	zassert_equal(out_buf->bytesused, fmt.size, "%u bytes, expected %u", out_buf->bytesused,
		      fmt.size);
	zassert_equal(out_buf->timestamp, timestamp, "timestamp not copied from the input");
}

static void check_diff(const char *what, uint32_t sum, uint32_t max, uint32_t n, uint32_t max_mean,
		       uint32_t max_diff)
{
	LOG_INF("%ux%u %s: mean difference %u.%02u, largest %u", width, height, what, sum / n,
		(sum % n) * 100U / n, max);
	zassert_true(sum <= max_mean * n, "%s: mean difference %u/%u", what, sum, n);
	zassert_true(max <= max_diff, "%s: difference %u", what, max);
}

/* Compare a decoded planar YUV 4:2:0 frame with the source */
static void check_yuv(const uint8_t *py, const uint8_t *pu, const uint8_t *pv, uint32_t uv_step)
{
	uint32_t w = width;
	uint32_t h = height;
	uint32_t sum = 0;
	uint32_t max = 0;

	for (uint32_t y = 0; y < h; y++) {
		for (uint32_t x = 0; x < w; x++) {
			uint32_t d = abs((int)py[y * w + x] - (int)src_y(x, y));

			sum += d;
			max = MAX(max, d);
		}
	}
	check_diff("Y", sum, max, w * h, MAX_MEAN_DIFF_YUV, MAX_DIFF_YUV);

	sum = 0;
	max = 0;
	for (uint32_t y = 0; y < h / 2U; y++) {
		for (uint32_t x = 0; x < w / 2U; x++) {
			uint32_t i = y * (w / 2U) * uv_step + x * uv_step;
			uint32_t du = abs((int)pu[i] - (int)src_u(2U * x, 2U * y));
			uint32_t dv = abs((int)pv[i] - (int)src_v(2U * x, 2U * y));

			sum += du + dv;
			max = MAX(max, MAX(du, dv));
		}
	}
	check_diff("UV", sum, max, w * h / 2U, MAX_MEAN_DIFF_YUV, MAX_DIFF_YUV);
}

/* Compare a decoded RGB565 frame with the source, with each component scaled to 8 bits */
static void check_rgb565(const uint8_t *p)
{
	uint32_t sum = 0;
	uint32_t max = 0;

	for (uint32_t y = 0; y < height; y++) {
		for (uint32_t x = 0; x < width; x++) {
			uint16_t a = sys_get_le16(&p[(y * width + x) * 2U]);
			uint16_t b = src_rgb565(x, y);
			uint32_t dr = abs((int)(a >> 11) - (int)(b >> 11)) * 8U;
			uint32_t dg = abs((int)((a >> 5) & 0x3fU) - (int)((b >> 5) & 0x3fU)) * 4U;
			uint32_t db = abs((int)(a & 0x1fU) - (int)(b & 0x1fU)) * 8U;

			sum += dr + dg + db;
			max = MAX(max, MAX(dr, MAX(dg, db)));
		}
	}
	check_diff("RGB", sum, max, width * height * 3U, MAX_MEAN_DIFF_RGB, MAX_DIFF_RGB);
}

static void stream_start(const struct device *dev)
{
	zassert_ok(video_stream_start(dev, VIDEO_BUF_TYPE_INPUT));
	zassert_ok(video_stream_start(dev, VIDEO_BUF_TYPE_OUTPUT));
}

static void stream_stop(const struct device *dev)
{
	(void)video_stream_stop(dev, VIDEO_BUF_TYPE_OUTPUT);
	(void)video_stream_stop(dev, VIDEO_BUF_TYPE_INPUT);
}

static void *jpeg_setup(void)
{
	zassert_true(device_is_ready(enc), "%s not ready", enc->name);
	zassert_true(device_is_ready(dec), "%s not ready", dec->name);

	src_buf = video_buffer_aligned_alloc(MAX_PIXELS * 2, CONFIG_VIDEO_BUFFER_POOL_ALIGN,
					     K_NO_WAIT);
	zassert_not_null(src_buf);

	jpeg_buf = video_buffer_aligned_alloc(JPEG_SIZE, CONFIG_VIDEO_BUFFER_POOL_ALIGN, K_NO_WAIT);
	zassert_not_null(jpeg_buf);

	out_buf = video_buffer_aligned_alloc(MAX_PIXELS * 2, CONFIG_VIDEO_BUFFER_POOL_ALIGN,
					     K_NO_WAIT);
	zassert_not_null(out_buf);

	return NULL;
}

static void jpeg_before(void *fixture)
{
	ARG_UNUSED(fixture);

	stream_start(enc);
	stream_start(dec);
}

static void jpeg_after(void *fixture)
{
	ARG_UNUSED(fixture);

	stream_stop(dec);
	stream_stop(enc);
}

/* An NV12 frame decodes back to NV12 and YUV420 frames close to the source */
ZTEST(video_jpeg_decoder, test_decode_yuv)
{
	static const uint16_t sizes[][2] = {{WIDTH, HEIGHT}, {ODD_WIDTH, ODD_HEIGHT}};
	const uint8_t *p = out_buf->buffer;

	ARRAY_FOR_EACH(sizes, i) {
		uint32_t w = sizes[i][0];
		uint32_t h = sizes[i][1];

		encode(VIDEO_PIX_FMT_NV12, w, h);
		LOG_INF("%ux%u NV12: %u bytes of JPEG", w, h, jpeg_buf->bytesused);

		configure(VIDEO_PIX_FMT_NV12, w, h);
		decode_ok(VIDEO_PIX_FMT_NV12);
		check_yuv(p, &p[w * h], &p[w * h + 1U], 2U);
		memcpy(ref, p, w * h * 3U / 2U);

		configure(VIDEO_PIX_FMT_YUV420, w, h);
		decode_ok(VIDEO_PIX_FMT_YUV420);
		check_yuv(p, &p[w * h], &p[w * h * 5U / 4U], 1U);

		/* Both formats carry the same samples */
		zassert_mem_equal(p, ref, w * h, "luma differs from NV12");
		for (uint32_t j = 0; j < w * h / 4U; j++) {
			zassert_equal(p[w * h + j], ref[w * h + 2U * j], "Cb %u differs", j);
			zassert_equal(p[w * h * 5U / 4U + j], ref[w * h + 2U * j + 1U],
				      "Cr %u differs", j);
		}
	}
}

/* An RGB565 frame decodes back to RGB565 frames close to the source, in either byte order */
ZTEST(video_jpeg_decoder, test_decode_rgb565)
{
	static const uint16_t sizes[][2] = {{WIDTH, HEIGHT}, {ODD_WIDTH, ODD_HEIGHT}};
	const uint8_t *p = out_buf->buffer;

	ARRAY_FOR_EACH(sizes, i) {
		uint32_t w = sizes[i][0];
		uint32_t h = sizes[i][1];

		encode(VIDEO_PIX_FMT_RGB565, w, h);
		LOG_INF("%ux%u RGB565: %u bytes of JPEG", w, h, jpeg_buf->bytesused);

		configure(VIDEO_PIX_FMT_RGB565, w, h);
		decode_ok(VIDEO_PIX_FMT_RGB565);
		check_rgb565(p);
		memcpy(ref, p, w * h * 2U);

		configure(VIDEO_PIX_FMT_RGB565X, w, h);
		decode_ok(VIDEO_PIX_FMT_RGB565X);
		for (uint32_t j = 0; j < w * h; j++) {
			zassert_equal(sys_get_be16(&p[j * 2U]), sys_get_le16(&ref[j * 2U]),
				      "pixel %u differs from RGB565", j);
		}
	}
}

/* Each image is decoded with the timestamp of its input buffer, across stream restarts */
ZTEST(video_jpeg_decoder, test_consecutive_images)
{
	encode(VIDEO_PIX_FMT_NV12, WIDTH, HEIGHT);
	configure(VIDEO_PIX_FMT_NV12, WIDTH, HEIGHT);

	for (uint64_t n = 1; n <= 5U; n++) {
		zassert_ok(decode(n * 33333U));
		zassert_equal(out_buf->timestamp, n * 33333U);
	}

	stream_stop(dec);
	stream_start(dec);
	zassert_ok(decode(42));
	zassert_equal(out_buf->timestamp, 42);
}

/* Data that is not a JPEG image fails the frame, and the decoder keeps working */
ZTEST(video_jpeg_decoder, test_invalid_image)
{
	uint8_t *p = jpeg_buf->buffer;
	int ret;

	encode(VIDEO_PIX_FMT_NV12, WIDTH, HEIGHT);
	configure(VIDEO_PIX_FMT_NV12, WIDTH, HEIGHT);

	/* No start of image marker */
	p[1] = 0x00;
	sync_buf(jpeg_buf);
	ret = decode(1);
	zassert_true(ret < 0, "image without SOI decoded");
	LOG_INF("no SOI: %d", ret);

	/* Headers cut short */
	encode(VIDEO_PIX_FMT_NV12, WIDTH, HEIGHT);
	jpeg_buf->bytesused = 20;
	ret = decode(2);
	zassert_true(ret < 0, "truncated headers decoded");
	LOG_INF("truncated headers: %d", ret);

	/* No data */
	jpeg_buf->bytesused = 0;
	zassert_equal(decode(3), -EINVAL);

	encode(VIDEO_PIX_FMT_NV12, WIDTH, HEIGHT);
	zassert_ok(decode(4));
}

/* An image of another size than the formats is not decoded */
ZTEST(video_jpeg_decoder, test_size_mismatch)
{
	encode(VIDEO_PIX_FMT_NV12, WIDTH, HEIGHT);

	configure(VIDEO_PIX_FMT_NV12, WIDTH / 2, HEIGHT / 2);
	zassert_equal(decode(1), -EINVAL);

	configure(VIDEO_PIX_FMT_RGB565, WIDTH + 2, HEIGHT);
	zassert_equal(decode(2), -EINVAL);

	configure(VIDEO_PIX_FMT_NV12, WIDTH, HEIGHT);
	zassert_ok(decode(3));
}

ZTEST(video_jpeg_decoder, test_formats)
{
	struct video_format fmt = {
		.type = VIDEO_BUF_TYPE_INPUT,
		.pixelformat = VIDEO_PIX_FMT_JPEG,
		.width = ODD_WIDTH,
		.height = ODD_HEIGHT,
	};

	configure(VIDEO_PIX_FMT_NV12, WIDTH, HEIGHT);

	/* The input size applies to the output, which keeps its pixel format */
	zassert_ok(video_set_format(dec, &fmt));
	fmt.type = VIDEO_BUF_TYPE_OUTPUT;
	zassert_ok(video_get_format(dec, &fmt));
	zassert_equal(fmt.pixelformat, VIDEO_PIX_FMT_NV12);
	zassert_equal(fmt.width, ODD_WIDTH);
	zassert_equal(fmt.height, ODD_HEIGHT);
	zassert_equal(fmt.pitch, ODD_WIDTH);
	zassert_equal(fmt.size, ODD_WIDTH * ODD_HEIGHT * 3 / 2);

	/* No scaling */
	fmt.width = ODD_WIDTH / 2;
	zassert_equal(video_set_format(dec, &fmt), -EINVAL);

	/* Unsupported pixel formats */
	fmt.width = ODD_WIDTH;
	fmt.pixelformat = VIDEO_PIX_FMT_JPEG;
	zassert_equal(video_set_format(dec, &fmt), -EINVAL);
	fmt.type = VIDEO_BUF_TYPE_INPUT;
	fmt.pixelformat = VIDEO_PIX_FMT_NV12;
	zassert_equal(video_set_format(dec, &fmt), -EINVAL);

	/* The chroma planes need an even size, RGB565 does not */
	configure(VIDEO_PIX_FMT_RGB565, WIDTH - 1, HEIGHT - 1);
	fmt.type = VIDEO_BUF_TYPE_OUTPUT;
	fmt.pixelformat = VIDEO_PIX_FMT_YUV420;
	fmt.width = WIDTH - 1;
	fmt.height = HEIGHT - 1;
	zassert_equal(video_set_format(dec, &fmt), -EINVAL);
	fmt.pixelformat = VIDEO_PIX_FMT_RGB565;
	zassert_ok(video_set_format(dec, &fmt));
	zassert_equal(fmt.pitch, (WIDTH - 1) * 2);

	/* An odd input size is rejected while the output is YUV, and nothing changes */
	configure(VIDEO_PIX_FMT_NV12, WIDTH, HEIGHT);
	fmt.type = VIDEO_BUF_TYPE_INPUT;
	fmt.pixelformat = VIDEO_PIX_FMT_JPEG;
	zassert_equal(video_set_format(dec, &fmt), -EINVAL);
	fmt.type = VIDEO_BUF_TYPE_OUTPUT;
	zassert_ok(video_get_format(dec, &fmt));
	zassert_equal(fmt.pixelformat, VIDEO_PIX_FMT_NV12);
	zassert_equal(fmt.width, WIDTH);
	zassert_equal(fmt.height, HEIGHT);
}

ZTEST(video_jpeg_decoder, test_frame_interval)
{
	struct video_frmival frmival = {.numerator = 1, .denominator = 15};

	zassert_ok(video_set_frmival(dec, &frmival));
	frmival = (struct video_frmival){0};
	zassert_ok(video_get_frmival(dec, &frmival));
	zassert_equal(frmival.numerator, 1);
	zassert_equal(frmival.denominator, 15);

	frmival.denominator = 0;
	zassert_equal(video_set_frmival(dec, &frmival), -EINVAL);
}

/* A buffer waiting for the other one is not processed, and is returned when the stream stops */
ZTEST(video_jpeg_decoder, test_stop_returns_queued_buffers)
{
	static const enum video_buf_type types[] = {VIDEO_BUF_TYPE_OUTPUT, VIDEO_BUF_TYPE_INPUT};
	struct video_buffer *vbuf;

	encode(VIDEO_PIX_FMT_NV12, WIDTH, HEIGHT);
	configure(VIDEO_PIX_FMT_NV12, WIDTH, HEIGHT);

	ARRAY_FOR_EACH(types, i) {
		struct video_buffer *queued =
			(types[i] == VIDEO_BUF_TYPE_INPUT) ? jpeg_buf : out_buf;

		queued->type = types[i];
		if (types[i] == VIDEO_BUF_TYPE_OUTPUT) {
			queued->bytesused = 1;
		}
		zassert_ok(video_enqueue(dec, queued));

		vbuf = &(struct video_buffer){.type = types[i]};
		zassert_equal(video_dequeue(dec, &vbuf, K_NO_WAIT), -EAGAIN);

		stream_stop(dec);

		vbuf = &(struct video_buffer){.type = types[i]};
		zassert_ok(video_dequeue(dec, &vbuf, K_NO_WAIT), "buffer not returned on stop");
		zassert_equal_ptr(vbuf, queued);
		if (types[i] == VIDEO_BUF_TYPE_OUTPUT) {
			zassert_equal(vbuf->bytesused, 0U, "returned output buffer is not empty");
		}

		stream_start(dec);
	}

	/* The input buffer still holds the image */
	zassert_ok(decode(1));
}

ZTEST_SUITE(video_jpeg_decoder, NULL, jpeg_setup, jpeg_before, jpeg_after, NULL);

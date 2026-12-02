/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Decodes with the zephyr,videodec device an H.264 stream produced by the zephyr,videoenc
 * device from synthesized frames, and compares the decoded pictures with the source.
 */

#include <stdlib.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/video.h>
#include <zephyr/kernel.h>
#include <zephyr/video/controls.h>
#include <zephyr/video/video.h>
#include <zephyr/ztest.h>

#define WIDTH  176
#define HEIGHT 144
#define FRAMES 40

/* Resolution of the output format that doesn't match the stream */
#define OTHER_WIDTH  320
#define OTHER_HEIGHT 240

/* Highest acceptable mean absolute difference between source and decoded samples */
#define MAX_MAD 3

static const struct device *const enc = DEVICE_DT_GET(DT_CHOSEN(zephyr_videoenc));
static const struct device *const dec = DEVICE_DT_GET(DT_CHOSEN(zephyr_videodec));

/* Encoder input */
static struct video_buffer *raw_buf;
/* Encoder output and decoder input */
static struct video_buffer *bs_buf;
/* Decoder output */
static struct video_buffer *pic_buf;
/* Whether pic_buf is queued to the decoder */
static bool pic_queued;

static uint8_t luma_sample(uint32_t x, uint32_t y, uint32_t n)
{
	return (uint8_t)(x + y + 4 * n);
}

/* Chroma gradients in different directions, to tell the planes apart */
static uint8_t cb_sample(uint32_t x, uint32_t y)
{
	ARG_UNUSED(y);

	return 64 + x;
}

static uint8_t cr_sample(uint32_t x, uint32_t y)
{
	ARG_UNUSED(x);

	return 192 - y;
}

/* Write frame n in NV12 into the encoder input buffer */
static void fill_frame(uint32_t n)
{
	uint8_t *p = raw_buf->buffer;
	uint8_t *uv = p + WIDTH * HEIGHT;

	for (uint32_t y = 0; y < HEIGHT; y++) {
		for (uint32_t x = 0; x < WIDTH; x++) {
			p[y * WIDTH + x] = luma_sample(x, y, n);
		}
	}

	for (uint32_t y = 0; y < HEIGHT / 2; y++) {
		for (uint32_t x = 0; x < WIDTH / 2; x++) {
			uv[y * WIDTH + 2 * x] = cb_sample(x, y);
			uv[y * WIDTH + 2 * x + 1] = cr_sample(x, y);
		}
	}

	raw_buf->bytesused = WIDTH * HEIGHT * 3 / 2;
	raw_buf->timestamp = n;
}

/* Encode frame n into bs_buf */
static void encode(uint32_t n)
{
	struct video_buffer *vbuf;

	fill_frame(n);

	bs_buf->type = VIDEO_BUF_TYPE_OUTPUT;
	zassert_ok(video_enqueue(enc, bs_buf));
	raw_buf->type = VIDEO_BUF_TYPE_INPUT;
	zassert_ok(video_enqueue(enc, raw_buf));

	vbuf = &(struct video_buffer){.type = VIDEO_BUF_TYPE_OUTPUT};
	zassert_ok(video_dequeue(enc, &vbuf, K_SECONDS(1)), "frame %u: no output", n);
	zassert_equal_ptr(vbuf, bs_buf);

	vbuf = &(struct video_buffer){.type = VIDEO_BUF_TYPE_INPUT};
	zassert_ok(video_dequeue(enc, &vbuf, K_SECONDS(1)), "frame %u: input not returned", n);
	zassert_equal_ptr(vbuf, raw_buf);

	zassert_true(bs_buf->bytesused > 0, "frame %u: empty output", n);
}

/*
 * Decode bs_buf into pic_buf. Returns the video_enqueue() result, and whether the output
 * buffer was returned.
 */
static int decode(bool *picture)
{
	struct video_buffer *vbuf;
	int ret;

	if (!pic_queued) {
		pic_buf->type = VIDEO_BUF_TYPE_OUTPUT;
		pic_buf->bytesused = 0;
		zassert_ok(video_enqueue(dec, pic_buf));
		pic_queued = true;
	}

	bs_buf->type = VIDEO_BUF_TYPE_INPUT;
	ret = video_enqueue(dec, bs_buf);

	vbuf = &(struct video_buffer){.type = VIDEO_BUF_TYPE_INPUT};
	zassert_ok(video_dequeue(dec, &vbuf, K_SECONDS(1)), "input not returned");
	zassert_equal_ptr(vbuf, bs_buf);

	vbuf = &(struct video_buffer){.type = VIDEO_BUF_TYPE_OUTPUT};
	*picture = video_dequeue(dec, &vbuf, K_NO_WAIT) == 0;
	if (*picture) {
		zassert_equal_ptr(vbuf, pic_buf);
		pic_queued = false;
	}

	return ret;
}

/* Mean absolute difference between the decoded luma and chroma and those of frame n */
static void compare(uint32_t n, uint32_t pixfmt, uint32_t *luma_mad, uint32_t *chroma_mad)
{
	const uint8_t *y_plane = pic_buf->buffer;
	const uint8_t *c_plane = y_plane + WIDTH * HEIGHT;
	uint64_t luma_sad = 0;
	uint64_t chroma_sad = 0;

	for (uint32_t y = 0; y < HEIGHT; y++) {
		for (uint32_t x = 0; x < WIDTH; x++) {
			luma_sad += abs(y_plane[y * WIDTH + x] - luma_sample(x, y, n));
		}
	}

	for (uint32_t y = 0; y < HEIGHT / 2; y++) {
		for (uint32_t x = 0; x < WIDTH / 2; x++) {
			uint8_t cb;
			uint8_t cr;

			if (pixfmt == VIDEO_PIX_FMT_NV12) {
				cb = c_plane[y * WIDTH + 2 * x];
				cr = c_plane[y * WIDTH + 2 * x + 1];
			} else {
				cb = c_plane[y * WIDTH / 2 + x];
				cr = c_plane[WIDTH * HEIGHT / 4 + y * WIDTH / 2 + x];
			}
			chroma_sad += abs(cb - cb_sample(x, y)) + abs(cr - cr_sample(x, y));
		}
	}

	*luma_mad = luma_sad / (WIDTH * HEIGHT);
	*chroma_mad = chroma_sad / (WIDTH * HEIGHT / 2);
}

static void set_fmt(const struct device *dev, enum video_buf_type type, uint32_t pixfmt,
		    uint32_t width, uint32_t height)
{
	struct video_format fmt = {
		.type = type,
		.pixelformat = pixfmt,
		.width = width,
		.height = height,
	};

	zassert_ok(video_set_format(dev, &fmt));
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

/* Set the decoder output format, then start both devices */
static void start(uint32_t pixfmt, uint32_t width, uint32_t height)
{
	set_fmt(dec, VIDEO_BUF_TYPE_INPUT, VIDEO_PIX_FMT_H264, width, height);
	set_fmt(dec, VIDEO_BUF_TYPE_OUTPUT, pixfmt, width, height);
	stream_start(enc);
	stream_start(dec);
}

/* Encode and decode frames, starting with the stream header in its own buffer */
static void roundtrip(uint32_t pixfmt, uint32_t frames)
{
	struct video_format fmt = {.type = VIDEO_BUF_TYPE_OUTPUT};
	uint32_t worst_luma = 0;
	uint32_t worst_chroma = 0;
	uint32_t pictures = 0;
	bool picture;

	start(pixfmt, WIDTH, HEIGHT);

	zassert_ok(video_get_format(dec, &fmt));
	zassert_equal(fmt.pitch, WIDTH);
	zassert_equal(fmt.size, WIDTH * HEIGHT * 3 / 2);

	/* The first encoder output only holds the SPS and PPS */
	encode(0);
	zassert_ok(decode(&picture));
	zassert_false(picture, "picture output for the stream header");

	for (uint32_t n = 1; n < frames; n++) {
		uint32_t luma_mad;
		uint32_t chroma_mad;

		encode(n);
		zassert_ok(decode(&picture), "frame %u", n);
		zassert_true(picture, "frame %u: no picture", n);
		zassert_equal(pic_buf->bytesused, fmt.size, "frame %u", n);
		zassert_equal(pic_buf->timestamp, n, "frame %u: timestamp %u", n,
			      pic_buf->timestamp);

		compare(n, pixfmt, &luma_mad, &chroma_mad);
		worst_luma = MAX(worst_luma, luma_mad);
		worst_chroma = MAX(worst_chroma, chroma_mad);
		pictures++;
	}

	TC_PRINT("%s: %u pictures, worst mean absolute difference: luma %u, chroma %u\n",
		 VIDEO_FOURCC_TO_STR(pixfmt), pictures, worst_luma, worst_chroma);

	zassert_equal(pictures, frames - 1);
	zassert_true(worst_luma <= MAX_MAD, "luma differs by %u", worst_luma);
	zassert_true(worst_chroma <= MAX_MAD, "chroma differs by %u", worst_chroma);
}

static void *decoder_setup(void)
{
	struct video_format fmt = {
		.type = VIDEO_BUF_TYPE_OUTPUT,
		.pixelformat = VIDEO_PIX_FMT_H264,
		.width = WIDTH,
		.height = HEIGHT,
	};
	size_t bs_size;

	zassert_true(device_is_ready(enc), "%s not ready", enc->name);
	zassert_true(device_is_ready(dec), "%s not ready", dec->name);

	zassert_ok(video_set_format(enc, &fmt));
	bs_size = MAX(fmt.size, WIDTH * HEIGHT);
	set_fmt(enc, VIDEO_BUF_TYPE_INPUT, VIDEO_PIX_FMT_NV12, WIDTH, HEIGHT);

	raw_buf = video_buffer_aligned_alloc(WIDTH * HEIGHT * 3 / 2, CONFIG_VIDEO_BUFFER_POOL_ALIGN,
					     K_NO_WAIT);
	zassert_not_null(raw_buf);
	bs_buf = video_buffer_aligned_alloc(bs_size, CONFIG_VIDEO_BUFFER_POOL_ALIGN, K_NO_WAIT);
	zassert_not_null(bs_buf);
	/* Large enough for the mismatching output format too */
	pic_buf = video_buffer_aligned_alloc(OTHER_WIDTH * OTHER_HEIGHT * 3 / 2,
					     CONFIG_VIDEO_BUFFER_POOL_ALIGN, K_NO_WAIT);
	zassert_not_null(pic_buf);

	return NULL;
}

static void decoder_after(void *fixture)
{
	ARG_UNUSED(fixture);

	struct video_control ctrl = {
		.id = VIDEO_CID_CODEC_HEADER_MODE,
		.val = VIDEO_CODEC_HEADER_MODE_SEPARATE,
	};

	stream_stop(dec);
	stream_stop(enc);
	(void)video_set_ctrl(enc, &ctrl);
	zassert_false(pic_queued, "output buffer left queued");
}

ZTEST(video_decoder, test_nv12)
{
	roundtrip(VIDEO_PIX_FMT_NV12, FRAMES);
}

ZTEST(video_decoder, test_yuv420)
{
	roundtrip(VIDEO_PIX_FMT_YUV420, FRAMES / 4);
}

/* The first access unit carries the SPS and PPS and an IDR picture */
ZTEST(video_decoder, test_header_joined)
{
	struct video_control ctrl = {
		.id = VIDEO_CID_CODEC_HEADER_MODE,
		.val = VIDEO_CODEC_HEADER_MODE_JOINED_WITH_1ST_FRAME,
	};
	uint32_t luma_mad;
	uint32_t chroma_mad;
	bool picture;

	zassert_ok(video_set_ctrl(enc, &ctrl));
	start(VIDEO_PIX_FMT_NV12, WIDTH, HEIGHT);

	for (uint32_t n = 0; n < 3; n++) {
		encode(n);
		zassert_ok(decode(&picture), "frame %u", n);
		zassert_true(picture, "frame %u: no picture", n);
		compare(n, VIDEO_PIX_FMT_NV12, &luma_mad, &chroma_mad);
		zassert_true(luma_mad <= MAX_MAD, "frame %u: luma differs by %u", n, luma_mad);
		zassert_true(chroma_mad <= MAX_MAD, "frame %u: chroma differs by %u", n,
			     chroma_mad);
	}
}

/* The output format must match the stream resolution */
ZTEST(video_decoder, test_resolution_mismatch)
{
	bool picture;

	start(VIDEO_PIX_FMT_NV12, OTHER_WIDTH, OTHER_HEIGHT);

	encode(0);
	zassert_equal(decode(&picture), -EINVAL);
	zassert_true(picture, "output buffer not returned");
	zassert_equal(pic_buf->bytesused, 0);
}

/* The first access unit must start with the SPS and PPS */
ZTEST(video_decoder, test_missing_header)
{
	bool picture;

	start(VIDEO_PIX_FMT_NV12, WIDTH, HEIGHT);

	/* Drop the stream header, keep the first picture */
	encode(0);
	encode(1);
	zassert_equal(decode(&picture), -EINVAL);
	zassert_true(picture, "output buffer not returned");
	zassert_equal(pic_buf->bytesused, 0);
}

/* A stopped stream restarts from a new stream header */
ZTEST(video_decoder, test_restart)
{
	roundtrip(VIDEO_PIX_FMT_NV12, 3);
	stream_stop(dec);
	stream_stop(enc);
	roundtrip(VIDEO_PIX_FMT_NV12, 3);
}

/* Stopping the stream returns the output buffer left queued after the stream header */
ZTEST(video_decoder, test_stop_returns_buffers)
{
	struct video_buffer *vbuf = &(struct video_buffer){.type = VIDEO_BUF_TYPE_OUTPUT};
	bool picture;

	start(VIDEO_PIX_FMT_NV12, WIDTH, HEIGHT);

	encode(0);
	zassert_ok(decode(&picture));
	zassert_false(picture, "picture output for the stream header");
	zassert_true(pic_queued);

	/* Nothing is in progress, so a flush without cancel returns nothing */
	zassert_ok(video_driver_flush(dec, false));
	zassert_equal(video_dequeue(dec, &vbuf, K_NO_WAIT), -EAGAIN,
		      "output returned by a flush without cancel");

	/* video_stream_stop() flushes with cancel */
	stream_stop(dec);

	vbuf = &(struct video_buffer){.type = VIDEO_BUF_TYPE_OUTPUT};
	zassert_ok(video_dequeue(dec, &vbuf, K_NO_WAIT));
	zassert_equal_ptr(vbuf, pic_buf);
	zassert_equal(pic_buf->bytesused, 0);
	pic_queued = false;
}

ZTEST_SUITE(video_decoder, NULL, decoder_setup, NULL, decoder_after, NULL);

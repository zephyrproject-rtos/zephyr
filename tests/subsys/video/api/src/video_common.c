/*
 * Copyright (c) 2024 tinyVision.ai Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/video.h>
#include <zephyr/sys/util.h>
#include <zephyr/video/video.h>
#include <zephyr/ztest.h>

#include "video_common.h"

enum {
	RGB565,
	YUYV_A,
	YUYV_B,
};

static const struct video_format_cap fmts[] = {
	[RGB565] = {.pixelformat = VIDEO_PIX_FMT_RGB565,
		    .width_min  = 1280, .width_max  = 1280, .width_step  = 50,
		    .height_min = 720,  .height_max = 720,  .height_step = 50},
	[YUYV_A] = {.pixelformat = VIDEO_PIX_FMT_YUYV,
		    .width_min  = 100,  .width_max  = 1000, .width_step  = 50,
		    .height_min = 100,  .height_max = 1000, .height_step = 50},
	[YUYV_B] = {.pixelformat = VIDEO_PIX_FMT_YUYV,
		    .width_min  = 1920, .width_max  = 1920, .width_step  = 0,
		    .height_min = 1080, .height_max = 1080, .height_step = 0},
	{0},
};

ZTEST(video_common, test_video_format_caps_index)
{
	struct video_format fmt = {0};
	size_t idx;
	int ret;

	fmt.pixelformat = VIDEO_PIX_FMT_YUYV;

	fmt.width = 100;
	fmt.height = 100;
	ret = video_format_caps_index(fmts, &fmt, &idx);
	zassert_ok(ret, "expecting minimum value to match");
	zassert_equal(idx, YUYV_A);

	fmt.width = 1000;
	fmt.height = 1000;
	ret = video_format_caps_index(fmts, &fmt, &idx);
	zassert_ok(ret, "expecting maximum value to match");
	zassert_equal(idx, YUYV_A);

	fmt.width = 1920;
	fmt.height = 1080;
	ret = video_format_caps_index(fmts, &fmt, &idx);
	zassert_ok(ret, "expecting exact match to work");
	zassert_equal(idx, YUYV_B);

	fmt.width = 1001;
	fmt.height = 1000;
	ret = video_format_caps_index(fmts, &fmt, &idx);
	zassert_not_ok(ret, "expecting 1 above maximum width to mismatch");

	fmt.width = 1000;
	fmt.height = 1001;
	ret = video_format_caps_index(fmts, &fmt, &idx);
	zassert_not_ok(ret, "expecting 1 above maximum height to mismatch");

	fmt.width = 1280;
	fmt.height = 720;
	ret = video_format_caps_index(fmts, &fmt, &idx);
	zassert_not_ok(ret);
	zassert_not_ok(ret, "expecting wrong format to mismatch");

	fmt.pixelformat = VIDEO_PIX_FMT_RGB565;

	fmt.width = 1000;
	fmt.height = 1000;
	ret = video_format_caps_index(fmts, &fmt, &idx);
	zassert_not_ok(ret, "expecting wrong format to mismatch");

	fmt.width = 1280;
	fmt.height = 720;
	ret = video_format_caps_index(fmts, &fmt, &idx);
	zassert_ok(ret, "expecting exact match to work");
	zassert_equal(idx, RGB565);
}

ZTEST(video_common, test_video_frmival_nsec)
{
	zassert_equal(
		video_frmival_nsec(&(struct video_frmival){.numerator = 1, .denominator = 15}),
		66666666);

	zassert_equal(
		video_frmival_nsec(&(struct video_frmival){.numerator = 1, .denominator = 30}),
		33333333);

	zassert_equal(
		video_frmival_nsec(&(struct video_frmival){.numerator = 5, .denominator = 1}),
		5000000000);

	zassert_equal(
		video_frmival_nsec(&(struct video_frmival){.numerator = 1, .denominator = 1750000}),
		571);
}

ZTEST(video_common, test_video_closest_frmival_stepwise)
{
	struct video_frmival_stepwise stepwise;
	struct video_frmival desired;
	struct video_frmival expected;
	struct video_frmival match;
	int ret;

	stepwise.min.numerator = 1;
	stepwise.min.denominator = 30;
	stepwise.max.numerator = 30;
	stepwise.max.denominator = 30;
	stepwise.step.numerator = 1;
	stepwise.step.denominator = 30;

	desired.numerator = 1;
	desired.denominator = 1;
	ret = video_closest_frmival_stepwise(&stepwise, &desired, &match);
	zassert_ok(ret, "expecting video_closest_frmival_stepwise to work");
	zassert_equal(video_frmival_nsec(&match), video_frmival_nsec(&desired), "1 / 1");

	desired.numerator = 3;
	desired.denominator = 30;
	ret = video_closest_frmival_stepwise(&stepwise, &desired, &match);
	zassert_ok(ret, "expecting video_closest_frmival_stepwise to work");
	zassert_equal(video_frmival_nsec(&match), video_frmival_nsec(&desired), "3 / 30");

	desired.numerator = 7;
	desired.denominator = 80;
	expected.numerator = 3;
	expected.denominator = 30;
	ret = video_closest_frmival_stepwise(&stepwise, &desired, &match);
	zassert_ok(ret, "expecting video_closest_frmival_stepwise to work");
	zassert_equal(video_frmival_nsec(&match), video_frmival_nsec(&expected), "7 / 80");

	desired.numerator = 1;
	desired.denominator = 120;
	ret = video_closest_frmival_stepwise(&stepwise, &desired, &match);
	zassert_ok(ret, "expecting video_closest_frmival_stepwise to work");
	zassert_equal(video_frmival_nsec(&match), video_frmival_nsec(&stepwise.min), "1 / 120");

	desired.numerator = 100;
	desired.denominator = 1;
	ret = video_closest_frmival_stepwise(&stepwise, &desired, &match);
	zassert_ok(ret, "expecting video_closest_frmival_stepwise to work");
	zassert_equal(video_frmival_nsec(&match), video_frmival_nsec(&stepwise.max), "100 / 1");

	/* The product of all denominators does not fit in 32 bits */
	stepwise.min.numerator = 1;
	stepwise.min.denominator = 60;
	stepwise.max.numerator = UINT32_MAX;
	stepwise.max.denominator = 1;
	stepwise.step.numerator = 1;
	stepwise.step.denominator = 1000;

	desired.numerator = 16667;
	desired.denominator = USEC_PER_SEC;
	ret = video_closest_frmival_stepwise(&stepwise, &desired, &match);
	zassert_ok(ret, "expecting video_closest_frmival_stepwise to work");
	zassert_equal(video_frmival_nsec(&match), video_frmival_nsec(&stepwise.min),
		      "16667 / 1000000");

	desired.numerator = 33333;
	desired.denominator = USEC_PER_SEC;
	expected.numerator = 101;
	expected.denominator = 3000;
	ret = video_closest_frmival_stepwise(&stepwise, &desired, &match);
	zassert_ok(ret, "expecting video_closest_frmival_stepwise to work");
	zassert_equal(video_frmival_nsec(&match), video_frmival_nsec(&expected), "33333 / 1000000");
}

ZTEST(video_common, test_video_buffer_release_null)
{
	int ret;

	ret = video_buffer_release(NULL);
	zassert_equal(ret, -EINVAL, "expecting -EINVAL when releasing a NULL buffer");
}

ZTEST(video_common, test_video_buffer_alloc_release)
{
	struct video_buffer *vbuf;
	int ret;

	vbuf = video_buffer_alloc(64, K_NO_WAIT);
	zassert_not_null(vbuf, "expecting buffer allocation to succeed");

	ret = video_buffer_release(vbuf);
	zassert_ok(ret, "expecting buffer release to succeed");

	ret = video_buffer_release(vbuf);
	zassert_equal(ret, -EINVAL, "expecting -EINVAL when releasing a buffer twice");
}

ZTEST(video_common, test_video_buffer_release_bad_index)
{
	struct video_buffer vbuf = {.index = CONFIG_VIDEO_BUFFER_POOL_NUM_MAX};
	int ret;

	ret = video_buffer_release(&vbuf);
	zassert_equal(ret, -EINVAL, "expecting -EINVAL for an out-of-range buffer index");
}

ZTEST(video_common, test_video_link_freq_to_bitmap)
{
	static const int64_t drv_freqs[] = {MHZ(400), MHZ(200), MHZ(100)};
	static const uint32_t dt_some[] = {MHZ(100), MHZ(300), MHZ(400)};
	static const uint32_t dt_none[] = {MHZ(300)};
	uint32_t bitmap = 0;
	int ret;

	ret = video_link_freq_to_bitmap(NULL, 0, drv_freqs, ARRAY_SIZE(drv_freqs), &bitmap);
	zassert_ok(ret, "expecting no restriction without devicetree frequencies");
	zassert_equal(bitmap, BIT_MASK(ARRAY_SIZE(drv_freqs)), "expecting every frequency allowed");

	ret = video_link_freq_to_bitmap(dt_some, ARRAY_SIZE(dt_some), drv_freqs,
					ARRAY_SIZE(drv_freqs), &bitmap);
	zassert_ok(ret, "expecting a match with two of the devicetree frequencies");
	zassert_equal(bitmap, BIT(0) | BIT(2), "expecting 400 MHz and 100 MHz allowed");

	ret = video_link_freq_to_bitmap(dt_none, ARRAY_SIZE(dt_none), drv_freqs,
					ARRAY_SIZE(drv_freqs), &bitmap);
	zassert_equal(ret, -ENOENT, "expecting -ENOENT when no frequency is supported");

	ret = video_link_freq_to_bitmap(dt_some, ARRAY_SIZE(dt_some), drv_freqs, 33, &bitmap);
	zassert_equal(ret, -EINVAL, "expecting -EINVAL for more frequencies than bits");

	ret = video_link_freq_to_bitmap(NULL, 1, drv_freqs, ARRAY_SIZE(drv_freqs), &bitmap);
	zassert_equal(ret, -EINVAL, "expecting -EINVAL for a missing devicetree array");
}

ZTEST_SUITE(video_common, NULL, NULL, NULL, NULL, NULL);

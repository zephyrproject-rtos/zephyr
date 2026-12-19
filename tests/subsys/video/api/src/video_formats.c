/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>
#include <zephyr/video/video.h>

ZTEST(video_formats, test_video_formats)
{
	zassert(VIDEO_FMT_IS_GRAYSCALE(VIDEO_PIX_FMT_GREY), "is GRAYSCALE");
	zassert(VIDEO_FMT_IS_GRAYSCALE(VIDEO_PIX_FMT_Y14), "is GRAYSCALE");
	zassert(VIDEO_FMT_IS_GRAYSCALE(VIDEO_PIX_FMT_Y14P), "is GRAYSCALE");
	zassert(!VIDEO_FMT_IS_GRAYSCALE(VIDEO_PIX_FMT_RGB24), "is not GRAYSCALE");

	zassert(VIDEO_FMT_IS_BAYER(VIDEO_PIX_FMT_SRGGB8), "is BAYER");
	zassert(VIDEO_FMT_IS_BAYER(VIDEO_PIX_FMT_SBGGR8P16), "is BAYER");
	zassert(VIDEO_FMT_IS_BAYER(VIDEO_PIX_FMT_SGRBG12P), "is BAYER");
	zassert(!VIDEO_FMT_IS_BAYER(VIDEO_PIX_FMT_NV12), "is not BAYER");

	zassert(VIDEO_FMT_IS_RGB(VIDEO_PIX_FMT_RGB24), "is RGB");
	zassert(VIDEO_FMT_IS_RGB(VIDEO_PIX_FMT_ABGR32), "is RGB");
	zassert(VIDEO_FMT_IS_RGB(VIDEO_PIX_FMT_RGB565), "is RGB");
	zassert(!VIDEO_FMT_IS_RGB(VIDEO_PIX_FMT_XYUV32), "is not RGB");

	zassert(VIDEO_FMT_IS_YUV(VIDEO_PIX_FMT_YUYV), "is YUV");
	zassert(VIDEO_FMT_IS_YUV(VIDEO_PIX_FMT_NV42), "is YUV");
	zassert(VIDEO_FMT_IS_YUV(VIDEO_PIX_FMT_YUV420), "is YUV");
	zassert(!VIDEO_FMT_IS_YUV(VIDEO_PIX_FMT_BGRA32), "is not YUV");

	zassert(VIDEO_FMT_IS_MIPI_PACKED(VIDEO_PIX_FMT_Y12P), "is MIPI_PACKED");
	zassert(VIDEO_FMT_IS_MIPI_PACKED(VIDEO_PIX_FMT_SBGGR12P), "is MIPI_PACKED");
	zassert(VIDEO_FMT_IS_MIPI_PACKED(VIDEO_PIX_FMT_SGBRG10P), "is MIPI_PACKED");
	zassert(!VIDEO_FMT_IS_MIPI_PACKED(VIDEO_PIX_FMT_Y12), "is not MIPI_PACKED");

	zassert(VIDEO_FMT_IS_PADDED(VIDEO_PIX_FMT_Y8P16), "is PADDED");
	zassert(VIDEO_FMT_IS_PADDED(VIDEO_PIX_FMT_SRGGB8P16), "is PADDED");
	zassert(!VIDEO_FMT_IS_PADDED(VIDEO_PIX_FMT_GREY), "is not PADDED");

	zassert(VIDEO_FMT_IS_SEMI_PLANAR(VIDEO_PIX_FMT_NV61), "is SEMI_PLANAR");
	zassert(VIDEO_FMT_IS_SEMI_PLANAR(VIDEO_PIX_FMT_NV16), "is SEMI_PLANAR");
	zassert(VIDEO_FMT_IS_SEMI_PLANAR(VIDEO_PIX_FMT_NV12), "is SEMI_PLANAR");
	zassert(!VIDEO_FMT_IS_SEMI_PLANAR(VIDEO_PIX_FMT_YUV420), "is not SEMI_PLANAR");

	zassert(VIDEO_FMT_IS_FULL_PLANAR(VIDEO_PIX_FMT_YUV420), "is FULLY_PLANAR");
	zassert(VIDEO_FMT_IS_FULL_PLANAR(VIDEO_PIX_FMT_YVU420), "is FULLY_PLANAR");
	zassert(!VIDEO_FMT_IS_FULL_PLANAR(VIDEO_PIX_FMT_NV12), "is not FULLY_PLANAR");
}

/* The defaults that Linux documents for each colorspace in enum v4l2_xfer_func,
 * enum v4l2_ycbcr_encoding and enum v4l2_quantization
 */
ZTEST(video_formats, test_video_colorimetry_defaults)
{
	static const struct {
		enum video_colorspace colorspace;
		enum video_xfer_func xfer_func;
		enum video_ycbcr_encoding ycbcr_enc;
		enum video_quantization yuv_quantization;
	} defaults[] = {
		{VIDEO_COLORSPACE_SMPTE170M, VIDEO_XFER_FUNC_709, VIDEO_YCBCR_ENC_601,
		 VIDEO_QUANTIZATION_LIM_RANGE},
		{VIDEO_COLORSPACE_SMPTE240M, VIDEO_XFER_FUNC_SMPTE240M, VIDEO_YCBCR_ENC_SMPTE240M,
		 VIDEO_QUANTIZATION_LIM_RANGE},
		{VIDEO_COLORSPACE_REC709, VIDEO_XFER_FUNC_709, VIDEO_YCBCR_ENC_709,
		 VIDEO_QUANTIZATION_LIM_RANGE},
		{VIDEO_COLORSPACE_470_SYSTEM_M, VIDEO_XFER_FUNC_709, VIDEO_YCBCR_ENC_601,
		 VIDEO_QUANTIZATION_LIM_RANGE},
		{VIDEO_COLORSPACE_470_SYSTEM_BG, VIDEO_XFER_FUNC_709, VIDEO_YCBCR_ENC_601,
		 VIDEO_QUANTIZATION_LIM_RANGE},
		{VIDEO_COLORSPACE_JPEG, VIDEO_XFER_FUNC_SRGB, VIDEO_YCBCR_ENC_601,
		 VIDEO_QUANTIZATION_FULL_RANGE},
		{VIDEO_COLORSPACE_SRGB, VIDEO_XFER_FUNC_SRGB, VIDEO_YCBCR_ENC_601,
		 VIDEO_QUANTIZATION_LIM_RANGE},
		{VIDEO_COLORSPACE_OPRGB, VIDEO_XFER_FUNC_OPRGB, VIDEO_YCBCR_ENC_601,
		 VIDEO_QUANTIZATION_LIM_RANGE},
		{VIDEO_COLORSPACE_BT2020, VIDEO_XFER_FUNC_709, VIDEO_YCBCR_ENC_BT2020,
		 VIDEO_QUANTIZATION_LIM_RANGE},
		{VIDEO_COLORSPACE_RAW, VIDEO_XFER_FUNC_NONE, VIDEO_YCBCR_ENC_601,
		 VIDEO_QUANTIZATION_LIM_RANGE},
		{VIDEO_COLORSPACE_DCI_P3, VIDEO_XFER_FUNC_DCI_P3, VIDEO_YCBCR_ENC_709,
		 VIDEO_QUANTIZATION_LIM_RANGE},
	};
	struct video_format fmt = {0};

	/* A zero-initialized format keeps the colorimetry of its pixel format */
	zassert_equal(fmt.colorspace, VIDEO_COLORSPACE_DEFAULT);
	zassert_equal(fmt.xfer_func, VIDEO_XFER_FUNC_DEFAULT);
	zassert_equal(fmt.ycbcr_enc, VIDEO_YCBCR_ENC_DEFAULT);
	zassert_equal(fmt.quantization, VIDEO_QUANTIZATION_DEFAULT);

	for (size_t i = 0; i < ARRAY_SIZE(defaults); i++) {
		enum video_colorspace cs = defaults[i].colorspace;

		zassert_equal(VIDEO_MAP_XFER_FUNC_DEFAULT(cs), defaults[i].xfer_func,
			      "colorspace %d: transfer function", cs);
		zassert_equal(VIDEO_MAP_YCBCR_ENC_DEFAULT(cs), defaults[i].ycbcr_enc,
			      "colorspace %d: Y'CbCr encoding", cs);
		zassert_equal(VIDEO_MAP_QUANTIZATION_DEFAULT(false, cs, defaults[i].ycbcr_enc),
			      defaults[i].yuv_quantization, "colorspace %d: Y'CbCr quantization",
			      cs);
		zassert_equal(VIDEO_MAP_QUANTIZATION_DEFAULT(true, cs, defaults[i].ycbcr_enc),
			      VIDEO_QUANTIZATION_FULL_RANGE, "colorspace %d: R'G'B' quantization",
			      cs);
	}

	zassert_equal(VIDEO_MAP_COLORSPACE_DEFAULT(true, false), VIDEO_COLORSPACE_SMPTE170M);
	zassert_equal(VIDEO_MAP_COLORSPACE_DEFAULT(false, true), VIDEO_COLORSPACE_REC709);
	zassert_equal(VIDEO_MAP_COLORSPACE_DEFAULT(false, false), VIDEO_COLORSPACE_SRGB);
}

ZTEST_SUITE(video_formats, NULL, NULL, NULL, NULL, NULL);

/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>
#include <zephyr/pixel/formats.h>

/* Test all macros provided by pixel_format_helpers */
ZTEST(pixel_formats, test_pixel_formats)
{
	zassert(PIX_FMT_IS_GRAYSCALE(PIX_FMT_GREY), "is GRAYSCALE");
	zassert(!PIX_FMT_IS_GRAYSCALE(PIX_FMT_RGB565), "is not GRAYSCALE");

	zassert(PIX_FMT_IS_BAYER(PIX_FMT_SBGGR8), "is BAYER");
	zassert(!PIX_FMT_IS_BAYER(PIX_FMT_GREY), "is not BAYER");

	zassert(PIX_FMT_IS_BAYER_BGGR(PIX_FMT_SBGGR8), "is BAYER BGGR");
	zassert(!PIX_FMT_IS_BAYER_BGGR(PIX_FMT_SRGGB8), "is not BAYER BGGR");

	zassert(PIX_FMT_IS_BAYER_GBRG(PIX_FMT_SGBRG8), "is BAYER GBRG");
	zassert(!PIX_FMT_IS_BAYER_GBRG(PIX_FMT_SBGGR8), "is not BAYER GBRG");

	zassert(PIX_FMT_IS_BAYER_GRBG(PIX_FMT_SGRBG8), "is BAYER GRBG");
	zassert(!PIX_FMT_IS_BAYER_GRBG(PIX_FMT_SBGGR8), "is not BAYER GRBG");

	zassert(PIX_FMT_IS_BAYER_RGGB(PIX_FMT_SRGGB8), "is BAYER RGGB");
	zassert(!PIX_FMT_IS_BAYER_RGGB(PIX_FMT_SBGGR8), "is not BAYER RGGB");

	zassert(PIX_FMT_IS_RGB(PIX_FMT_RGB24), "is RGB");
	zassert(!PIX_FMT_IS_RGB(PIX_FMT_XYUV32), "is not RGB");

	zassert(PIX_FMT_IS_YUV(PIX_FMT_YUYV), "is YUV");
	zassert(!PIX_FMT_IS_YUV(PIX_FMT_BGRA32), "is not YUV");

	zassert(PIX_FMT_IS_INDEXED(PIX_FMT_I4), "is INDEXED");
	zassert(!PIX_FMT_IS_INDEXED(PIX_FMT_BGRA32), "is not INDEXED");

	zassert(PIX_FMT_IS_COMPRESSED(PIX_FMT_H264), "is COMPRESSED");
	zassert(!PIX_FMT_IS_COMPRESSED(PIX_FMT_BGRA32), "is not COMPRESSED");

	zassert(PIX_FMT_IS_MIPI_PACKED(PIX_FMT_Y12P), "is MIPI_PACKED");
	zassert(!PIX_FMT_IS_MIPI_PACKED(PIX_FMT_Y12), "is not MIPI_PACKED");

	zassert(PIX_FMT_IS_PADDED(PIX_FMT_Y8P16), "is PADDED");
	zassert(!PIX_FMT_IS_PADDED(PIX_FMT_GREY), "is not PADDED");

	zassert(PIX_FMT_IS_SEMI_PLANAR(PIX_FMT_NV61), "is SEMI_PLANAR");
	zassert(!PIX_FMT_IS_SEMI_PLANAR(PIX_FMT_YUV420), "is not SEMI_PLANAR");

	zassert(PIX_FMT_IS_FULL_PLANAR(PIX_FMT_YUV420), "is FULL_PLANAR");
	zassert(!PIX_FMT_IS_FULL_PLANAR(PIX_FMT_NV12), "is not FULL_PLANAR");
}

/* Test usage of the PIX_FMT_BITS_PER_PIXEL macro */
ZTEST(pixel_formats, test_pixel_formats_const_bpp)
{
	zassert(PIX_FMT_BITS_PER_PIXEL(PIX_FMT_RGB565) == 16U, "RGB565 format is 16 bpp");
}

/* Test usage of the pix_fmt_bits_per_pixel function */
ZTEST(pixel_formats, test_pixel_formats_bpp)
{
	zassert(pix_fmt_bits_per_pixel(PIX_FMT_RGB565) == 16U, "RGB565 is 16 bpp");
	zassert(pix_fmt_bits_per_pixel(PIX_FMT_JPEG) == 0U, "JPEG bpp is 0");
	zassert(pix_fmt_bits_per_pixel(0) == 0U, "Invalid format bpp is 0");
}

ZTEST_SUITE(pixel_formats, NULL, NULL, NULL, NULL, NULL);

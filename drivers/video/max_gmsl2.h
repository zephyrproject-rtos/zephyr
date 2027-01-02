/*
 * Copyright (c) 2026 Charles Dias
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Shared by the MAX96717 serializer and MAX96724 deserializer drivers. The two ends of a GMSL2
 * link must agree on the formats it carries, and their pattern generators are the same block,
 * with the same frame sizes and timings.
 */

#ifndef ZEPHYR_DRIVERS_VIDEO_MAX_GMSL2_H_
#define ZEPHYR_DRIVERS_VIDEO_MAX_GMSL2_H_

#include <errno.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/video.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include "video_common.h"

/* How long a device may stay silent after power-up or a reset, and how often it is polled. */
#define MAX_GMSL2_PROBE_TIMEOUT_MS  1000
#define MAX_GMSL2_PROBE_INTERVAL_MS 5

/*
 * Checkerboard tiles are 80 pixels by 48 lines whatever the frame size, which makes 10 by 10
 * tiles at the default 800x480. Colour A is blue, colour B is red, as in Figure 22 of the
 * MAX96724 user guide (p. 57).
 */
#define MAX_GMSL2_VPG_CHKR_RPT_A 80U
#define MAX_GMSL2_VPG_CHKR_RPT_B 80U
#define MAX_GMSL2_VPG_CHKR_ALT   48U
#define MAX_GMSL2_VPG_CHKR_A_R   0x00U
#define MAX_GMSL2_VPG_CHKR_A_G   0x00U
#define MAX_GMSL2_VPG_CHKR_A_B   0xFFU
#define MAX_GMSL2_VPG_CHKR_B_R   0xFFU
#define MAX_GMSL2_VPG_CHKR_B_G   0x00U
#define MAX_GMSL2_VPG_CHKR_B_B   0x00U

/*
 * The pattern generator runs from a 25 MHz pixel clock with a fixed blanking, so its frame rate
 * follows the frame size:
 *
 *   htotal = width + hfp + hsync + hbp = width + 30
 *   vtotal = height + vfp + vsync + vbp = height + 22
 *   frame rate = 25 MHz / (htotal * vtotal)
 *
 * That is 60 Hz at the default 800x480, 74 Hz at the smallest frame and 4.9 Hz at the largest.
 */
#define MAX_GMSL2_VPG_HFP   4U
#define MAX_GMSL2_VPG_HSYNC 20U
#define MAX_GMSL2_VPG_HBP   6U
#define MAX_GMSL2_VPG_VFP   2U
#define MAX_GMSL2_VPG_VSYNC 10U
#define MAX_GMSL2_VPG_VBP   10U

#define MAX_GMSL2_VPG_HBLANK (MAX_GMSL2_VPG_HFP + MAX_GMSL2_VPG_HSYNC + MAX_GMSL2_VPG_HBP)
#define MAX_GMSL2_VPG_VBLANK (MAX_GMSL2_VPG_VFP + MAX_GMSL2_VPG_VSYNC + MAX_GMSL2_VPG_VBP)

/*
 * Frame sizes of the pattern generator, from VGA to 5 MP. Wider frames are left out: in the
 * deserializer, lines of more than 2700 pixels at 24 bits per pixel need the double mode of
 * the line memory (ERRB_PKT_DBL_MODE), which stays off. Smaller ones are left out because
 * nothing else limits the frame rate: 320x240 would run at 273 Hz.
 */
#define MAX_GMSL2_VPG_WIDTH_MIN      640U
#define MAX_GMSL2_VPG_WIDTH_MAX      2592U
#define MAX_GMSL2_VPG_WIDTH_DEFAULT  800U
#define MAX_GMSL2_VPG_HEIGHT_MIN     480U
#define MAX_GMSL2_VPG_HEIGHT_MAX     1944U
#define MAX_GMSL2_VPG_HEIGHT_DEFAULT 480U

/* Longest line and frame, blanking included. */
#define MAX_GMSL2_VPG_HTOTAL_MAX (MAX_GMSL2_VPG_WIDTH_MAX + MAX_GMSL2_VPG_HBLANK)
#define MAX_GMSL2_VPG_VTOTAL_MAX (MAX_GMSL2_VPG_HEIGHT_MAX + MAX_GMSL2_VPG_VBLANK)

/* The timing registers count the pixels of a frame in 24 bits, its lines and columns in 16. */
BUILD_ASSERT((MAX_GMSL2_VPG_HTOTAL_MAX * MAX_GMSL2_VPG_VTOTAL_MAX) <= 0xFFFFFFU &&
		     MAX_GMSL2_VPG_HTOTAL_MAX <= 0xFFFFU && MAX_GMSL2_VPG_VTOTAL_MAX <= 0xFFFFU,
	     "The largest pattern frame does not fit the timing registers");

/* Format capability of the pattern generator: RGB888 at any size in its range. */
#define MAX_GMSL2_VPG_FORMAT_CAP                                                                   \
	{                                                                                          \
		.pixelformat = VIDEO_PIX_FMT_RGB24,                                                \
		.width_min = MAX_GMSL2_VPG_WIDTH_MIN,                                              \
		.width_max = MAX_GMSL2_VPG_WIDTH_MAX,                                              \
		.width_step = 1,                                                                   \
		.height_min = MAX_GMSL2_VPG_HEIGHT_MIN,                                            \
		.height_max = MAX_GMSL2_VPG_HEIGHT_MAX,                                            \
		.height_step = 1,                                                                  \
	}

/* Format of the pattern generator until another one is set. */
#define MAX_GMSL2_VPG_FORMAT_DEFAULT                                                               \
	{                                                                                          \
		.type = VIDEO_BUF_TYPE_OUTPUT,                                                     \
		.pixelformat = VIDEO_PIX_FMT_RGB24,                                                \
		.width = MAX_GMSL2_VPG_WIDTH_DEFAULT,                                              \
		.height = MAX_GMSL2_VPG_HEIGHT_DEFAULT,                                            \
		.pitch = MAX_GMSL2_VPG_WIDTH_DEFAULT * 3U,                                         \
		.size = MAX_GMSL2_VPG_WIDTH_DEFAULT * 3U * MAX_GMSL2_VPG_HEIGHT_DEFAULT,           \
	}

/* Number of timing registers of the pattern generator, VS_DLY_2 to DE_CNT_0. */
#define MAX_GMSL2_VPG_NUM_TIMING_REGS 27

/*
 * CSI-2 data type of a pixel format the link carries in pixel mode. Returns -ENOTSUP for a
 * format it does not carry.
 */
static inline int max_gmsl2_pixfmt_to_csi2_dt(uint32_t pixelformat, uint8_t *dt)
{
	static const struct {
		uint32_t pixelformat;
		uint8_t csi2_dt;
	} fmts[] = {
		/* RGB */
		{VIDEO_PIX_FMT_RGB565, VIDEO_MIPI_CSI2_DT_RGB565},
		{VIDEO_PIX_FMT_RGB24, VIDEO_MIPI_CSI2_DT_RGB888},
		/* RAW8 Bayer */
		{VIDEO_PIX_FMT_SBGGR8, VIDEO_MIPI_CSI2_DT_RAW8},
		{VIDEO_PIX_FMT_SGBRG8, VIDEO_MIPI_CSI2_DT_RAW8},
		{VIDEO_PIX_FMT_SGRBG8, VIDEO_MIPI_CSI2_DT_RAW8},
		{VIDEO_PIX_FMT_SRGGB8, VIDEO_MIPI_CSI2_DT_RAW8},
		/* RAW10 Bayer, packed and unpacked */
		{VIDEO_PIX_FMT_SBGGR10P, VIDEO_MIPI_CSI2_DT_RAW10},
		{VIDEO_PIX_FMT_SGBRG10P, VIDEO_MIPI_CSI2_DT_RAW10},
		{VIDEO_PIX_FMT_SGRBG10P, VIDEO_MIPI_CSI2_DT_RAW10},
		{VIDEO_PIX_FMT_SRGGB10P, VIDEO_MIPI_CSI2_DT_RAW10},
		{VIDEO_PIX_FMT_SBGGR10, VIDEO_MIPI_CSI2_DT_RAW10},
		{VIDEO_PIX_FMT_SGBRG10, VIDEO_MIPI_CSI2_DT_RAW10},
		{VIDEO_PIX_FMT_SGRBG10, VIDEO_MIPI_CSI2_DT_RAW10},
		{VIDEO_PIX_FMT_SRGGB10, VIDEO_MIPI_CSI2_DT_RAW10},
	};

	for (size_t i = 0; i < ARRAY_SIZE(fmts); i++) {
		if (fmts[i].pixelformat == pixelformat) {
			*dt = fmts[i].csi2_dt;
			return 0;
		}
	}

	return -ENOTSUP;
}

/*
 * Wait for a device to answer, with raw reads that neither retry nor log: after power-up and
 * after a reset the device stays silent for a while, which is expected. The register polled must
 * never read 0. Returns the time the device took to answer, in milliseconds, or -ENODEV when it
 * stayed silent for MAX_GMSL2_PROBE_TIMEOUT_MS.
 */
static inline int max_gmsl2_poll_device(const struct i2c_dt_spec *i2c, uint32_t cci_reg)
{
	const uint16_t addr = cci_reg & VIDEO_REG_ADDR_MASK;
	const uint8_t reg[] = {addr >> 8, addr & 0xFF};
	uint8_t val;

	for (int ms = 0; ms < MAX_GMSL2_PROBE_TIMEOUT_MS; ms += MAX_GMSL2_PROBE_INTERVAL_MS) {
		if (i2c_write_read_dt(i2c, reg, sizeof(reg), &val, sizeof(val)) == 0 && val != 0) {
			return ms;
		}

		k_msleep(MAX_GMSL2_PROBE_INTERVAL_MS);
	}

	return -ENODEV;
}

/*
 * Values of the timing registers for a frame of width by height pixels. Both devices lay the
 * registers out the same way, each field most significant byte first. The horizontal fields
 * and the VS ones count pixel clocks, HS_CNT and DE_CNT count lines.
 */
static inline void max_gmsl2_vpg_timings(uint32_t width, uint32_t height,
					 uint8_t regs[MAX_GMSL2_VPG_NUM_TIMING_REGS])
{
	const uint32_t htotal = width + MAX_GMSL2_VPG_HBLANK;

	/* VS_DLY */
	sys_put_be24(0, &regs[0]);
	/* VS_HIGH */
	sys_put_be24(MAX_GMSL2_VPG_VSYNC * htotal, &regs[3]);
	/* VS_LOW */
	sys_put_be24((height + MAX_GMSL2_VPG_VFP + MAX_GMSL2_VPG_VBP) * htotal, &regs[6]);
	/* V2H */
	sys_put_be24(0, &regs[9]);
	/* HS_HIGH */
	sys_put_be16(MAX_GMSL2_VPG_HSYNC, &regs[12]);
	/* HS_LOW */
	sys_put_be16(width + MAX_GMSL2_VPG_HFP + MAX_GMSL2_VPG_HBP, &regs[14]);
	/* HS_CNT */
	sys_put_be16(height + MAX_GMSL2_VPG_VBLANK, &regs[16]);
	/* V2D */
	sys_put_be24((MAX_GMSL2_VPG_VSYNC + MAX_GMSL2_VPG_VBP) * htotal + MAX_GMSL2_VPG_HSYNC +
			     MAX_GMSL2_VPG_HBP,
		     &regs[18]);
	/* DE_HIGH */
	sys_put_be16(width, &regs[21]);
	/* DE_LOW */
	sys_put_be16(MAX_GMSL2_VPG_HBLANK, &regs[23]);
	/* DE_CNT */
	sys_put_be16(height, &regs[25]);
}

/*
 * Program the timings of a frame of width by height pixels. vs_dly_reg is the device's first
 * timing register, VS_DLY_2; the others follow it.
 */
static inline int max_gmsl2_vpg_write_timings(const struct i2c_dt_spec *i2c, uint32_t vs_dly_reg,
					      uint32_t width, uint32_t height)
{
	uint8_t regs[MAX_GMSL2_VPG_NUM_TIMING_REGS];
	int ret;

	max_gmsl2_vpg_timings(width, height, regs);

	for (size_t i = 0; i < ARRAY_SIZE(regs); i++) {
		ret = video_write_cci_reg(i2c, vs_dly_reg + i, regs[i]);
		if (ret < 0) {
			return ret;
		}
	}

	return 0;
}

/*
 * Lane map of a CSI-2 port with hw_lanes lanes, 2 bits per logical lane, lane 0 first. The
 * logical lanes take their physical lanes from data_lanes, which is 1-based as the data-lanes
 * property; lanes the port does not use take the remaining physical lanes. Returns -EINVAL when
 * data_lanes names a lane the port does not have, or the same lane twice.
 */
static inline int max_gmsl2_lane_map(const uint8_t *data_lanes, uint8_t num_lanes, uint8_t hw_lanes,
				     uint8_t *map)
{
	uint8_t used = 0;

	*map = 0;

	for (uint8_t i = 0; i < hw_lanes; i++) {
		uint8_t lane = 0;

		if (i < num_lanes) {
			lane = data_lanes[i] - 1;
		} else {
			while ((used & BIT(lane)) != 0) {
				lane++;
			}
		}

		if (lane >= hw_lanes || (used & BIT(lane)) != 0) {
			return -EINVAL;
		}

		*map |= lane << (2 * i);
		used |= BIT(lane);
	}

	return 0;
}

#endif /* ZEPHYR_DRIVERS_VIDEO_MAX_GMSL2_H_ */

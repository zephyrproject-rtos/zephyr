/**
 * Copyright (c) 2023 Arducam Technology Co., Ltd. <www.arducam.com>
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT arducam_mega

#include <zephyr/device.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/video/video.h>
#include <zephyr/drivers/video.h>
#include <zephyr/logging/log.h>
#include <zephyr/drivers/video/arducam_mega.h>

#include "video_common.h"

LOG_MODULE_REGISTER(mega_camera, CONFIG_VIDEO_LOG_LEVEL);

/* Configure camera contrast level */
enum mega_contrast_level {
	MEGA_CONTRAST_LEVEL_NEGATIVE_3 = 6,
	MEGA_CONTRAST_LEVEL_NEGATIVE_2 = 4,
	MEGA_CONTRAST_LEVEL_NEGATIVE_1 = 2,
	MEGA_CONTRAST_LEVEL_DEFAULT = 0,
	MEGA_CONTRAST_LEVEL_1 = 1,
	MEGA_CONTRAST_LEVEL_2 = 3,
	MEGA_CONTRAST_LEVEL_3 = 5,
};

/* Configure camera EV level */
enum mega_ev_level {
	MEGA_EV_LEVEL_NEGATIVE_3 = 6,
	MEGA_EV_LEVEL_NEGATIVE_2 = 4,
	MEGA_EV_LEVEL_NEGATIVE_1 = 2,
	MEGA_EV_LEVEL_DEFAULT = 0,
	MEGA_EV_LEVEL_1 = 1,
	MEGA_EV_LEVEL_2 = 3,
	MEGA_EV_LEVEL_3 = 5,
};

/* Configure camera saturation level */
enum mega_saturation_level {
	MEGA_SATURATION_LEVEL_NEGATIVE_3 = 6,
	MEGA_SATURATION_LEVEL_NEGATIVE_2 = 4,
	MEGA_SATURATION_LEVEL_NEGATIVE_1 = 2,
	MEGA_SATURATION_LEVEL_DEFAULT = 0,
	MEGA_SATURATION_LEVEL_1 = 1,
	MEGA_SATURATION_LEVEL_2 = 3,
	MEGA_SATURATION_LEVEL_3 = 5,
};

/* Configure camera brightness level */
enum mega_brightness_level {
	MEGA_BRIGHTNESS_LEVEL_NEGATIVE_4 = 8,
	MEGA_BRIGHTNESS_LEVEL_NEGATIVE_3 = 6,
	MEGA_BRIGHTNESS_LEVEL_NEGATIVE_2 = 4,
	MEGA_BRIGHTNESS_LEVEL_NEGATIVE_1 = 2,
	MEGA_BRIGHTNESS_LEVEL_DEFAULT = 0,
	MEGA_BRIGHTNESS_LEVEL_1 = 1,
	MEGA_BRIGHTNESS_LEVEL_2 = 3,
	MEGA_BRIGHTNESS_LEVEL_3 = 5,
	MEGA_BRIGHTNESS_LEVEL_4 = 7,
};

/* Configure camera Sharpness level */
enum mega_sharpness_level {
	MEGA_SHARPNESS_LEVEL_AUTO = 0,
	MEGA_SHARPNESS_LEVEL_1,
	MEGA_SHARPNESS_LEVEL_2,
	MEGA_SHARPNESS_LEVEL_3,
	MEGA_SHARPNESS_LEVEL_4,
	MEGA_SHARPNESS_LEVEL_5,
	MEGA_SHARPNESS_LEVEL_6,
	MEGA_SHARPNESS_LEVEL_7,
	MEGA_SHARPNESS_LEVEL_8,
};

/* Configure camera auto focus level */
enum mega_auto_focus_level {
	MEGA_AUTO_FOCUS_ON = 0,
	MEGA_AUTO_FOCUS_SINGLE,
	MEGA_AUTO_FOCUS_CONT,
	MEGA_AUTO_FOCUS_PAUSE,
	MEGA_AUTO_FOCUS_OFF,
};

/* Configure special effects */
enum mega_color_fx {
	MEGA_COLOR_FX_NONE = 0,
	MEGA_COLOR_FX_BLUEISH,
	MEGA_COLOR_FX_REDISH,
	MEGA_COLOR_FX_BW,
	MEGA_COLOR_FX_SEPIA,
	MEGA_COLOR_FX_NEGATIVE,
	MEGA_COLOR_FX_GRASS_GREEN,
	MEGA_COLOR_FX_OVER_EXPOSURE,
	MEGA_COLOR_FX_SOLARIZE,
};

/* Configure white balance mode */
enum mega_white_balance {
	MEGA_WHITE_BALANCE_MODE_DEFAULT = 0,
	MEGA_WHITE_BALANCE_MODE_SUNNY,
	MEGA_WHITE_BALANCE_MODE_OFFICE,
	MEGA_WHITE_BALANCE_MODE_CLOUDY,
	MEGA_WHITE_BALANCE_MODE_HOME,
};

/* Configure JPEG image quality */
enum mega_image_quality {
	HIGH_QUALITY = 0,
	DEFAULT_QUALITY = 1,
	LOW_QUALITY = 2,
};

enum {
	ARDUCAM_SENSOR_5MP_1 = 0x81,
	ARDUCAM_SENSOR_3MP_1 = 0x82,
	ARDUCAM_SENSOR_5MP_2 = 0x83, /* 2592x1936 */
	ARDUCAM_SENSOR_3MP_2 = 0x84,
};

/* Configure camera pixel format */
enum mega_pixelformat {
	MEGA_PIXELFORMAT_JPG = 0X01,
	MEGA_PIXELFORMAT_RGB565 = 0X02,
	MEGA_PIXELFORMAT_YUV = 0X03,
};

/* Configure camera available features */
enum mega_features {
	MEGA_HAS_DEFAULT = 0,
	MEGA_HAS_SHARPNESS = 1 << 0,
	MEGA_HAS_FOCUS = 1 << 1,
	MEGA_HAS_COLORFX = 1 << 2,
};

#define ARDUCHIP_FIFO   0x04 /* FIFO and I2C control */
#define ARDUCHIP_FIFO_2 0x07 /* FIFO and I2C control */

#define FIFO_CLEAR_ID_MASK 0x01
#define FIFO_START_MASK    0x02

#define ARDUCHIP_TRIG 0x44 /* Trigger source */
#define VSYNC_MASK    0x01
#define SHUTTER_MASK  0x02
#define CAP_DONE_MASK 0x04

#define FIFO_SIZE1 0x45 /* Camera write FIFO size[7:0] for burst to read */
#define FIFO_SIZE2 0x46 /* Camera write FIFO size[15:8] */
#define FIFO_SIZE3 0x47 /* Camera write FIFO size[18:16] */

#define BURST_FIFO_READ  0x3C /* Burst FIFO read operation */
#define SINGLE_FIFO_READ 0x3D /* Single FIFO read operation */

/* DSP register bank FF=0x00*/
#define CAM_REG_POWER_CONTROL                 0X02
#define CAM_REG_SENSOR_RESET                  0X07
#define CAM_REG_FORMAT                        0X20
#define CAM_REG_CAPTURE_RESOLUTION            0X21
#define CAM_REG_BRIGHTNESS_CONTROL            0X22
#define CAM_REG_CONTRAST_CONTROL              0X23
#define CAM_REG_SATURATION_CONTROL            0X24
#define CAM_REG_EV_CONTROL                    0X25
#define CAM_REG_WHITEBALANCE_CONTROL          0X26
#define CAM_REG_COLOR_EFFECT_CONTROL          0X27
#define CAM_REG_SHARPNESS_CONTROL             0X28
#define CAM_REG_AUTO_FOCUS_CONTROL            0X29
#define CAM_REG_IMAGE_QUALITY                 0x2A
#define CAM_REG_EXPOSURE_GAIN_WHITEBAL_ENABLE 0X30
#define CAM_REG_MANUAL_GAIN_BIT_9_8           0X31
#define CAM_REG_MANUAL_GAIN_BIT_7_0           0X32
#define CAM_REG_MANUAL_EXPOSURE_BIT_19_16     0X33
#define CAM_REG_MANUAL_EXPOSURE_BIT_15_8      0X34
#define CAM_REG_MANUAL_EXPOSURE_BIT_7_0       0X35
#define CAM_REG_BURST_FIFO_READ_OPERATION     0X3C
#define CAM_REG_SINGLE_FIFO_READ_OPERATION    0X3D
#define CAM_REG_SENSOR_ID                     0x40
#define CAM_REG_YEAR_SDK                      0x41
#define CAM_REG_MONTH_SDK                     0x42
#define CAM_REG_DAY_SDK                       0x43
#define CAM_REG_SENSOR_STATE                  0x44
#define CAM_REG_FPGA_VERSION_NUMBER           0x49
#define CAM_REG_DEBUG_DEVICE_ADDRESS          0X0A
#define CAM_REG_DEBUG_REGISTER_HIGH           0X0B
#define CAM_REG_DEBUG_REGISTER_LOW            0X0C
#define CAM_REG_DEBUG_REGISTER_VALUE          0X0D

#define SENSOR_STATE_IDLE   (1 << 1)
#define SENSOR_RESET_ENABLE (1 << 6)

#define CTR_WHITEBALANCE 0X02
#define CTR_EXPOSURE     0X01
#define CTR_GAIN         0X00

#define AC_STACK_SIZE 4096
#define AC_PRIORITY   5

#define ARDUCAM_MEGA_CAPTURE_TRIES 200

K_KERNEL_STACK_DEFINE(ac_stack_area, AC_STACK_SIZE);

struct k_work_q ac_work_q;

struct arducam_mega_config {
	struct spi_dt_spec bus;
};

enum arducam_mega_ctrl_idx {
	MEGA_CTRL_RESET,
	MEGA_CTRL_BRIGHTNESS,
	MEGA_CTRL_CONTRAST,
	MEGA_CTRL_SATURATION,
	MEGA_CTRL_EV,
	MEGA_CTRL_WHITEBAL,
	MEGA_CTRL_QUALITY,
	MEGA_CTRL_LOWPOWER,
	MEGA_CTRL_WHITEBALAUTO,
	MEGA_CTRL_EXP_AUTO,
	MEGA_CTRL_EXPOSURE,
	MEGA_CTRL_GAIN,
	MEGA_CTRL_GAIN_AUTO,
	/* Read only registers */
	MEGA_CTRL_LINKFREQ,
	/* Optional controls, registered depending on the sensor features */
	MEGA_CTRL_COLORFX,
	MEGA_CTRL_SHARPNESS,
	MEGA_CTRL_FOCUS_AUTO,
	MEGA_CTRL_COUNT,
};

/* The mandatory controls are the ones before the first optional control */
#define MEGA_CTRL_MANDATORY_COUNT MEGA_CTRL_COLORFX

struct arducam_mega_data {
	struct video_ctrl ctrls[MEGA_CTRL_COUNT];
	struct video_format fmt;

	const struct device *dev;
	struct k_fifo fifo_in;
	struct k_fifo fifo_out;
	struct k_work buf_work;
	struct k_timer stream_schedule_timer;
	struct k_poll_signal *signal;
	uint8_t fifo_first_read;
	uint32_t fifo_length;
	uint8_t stream_on;
	uint32_t features;
	uint32_t camera_id;
};

#define ARDUCAM_MEGA_VIDEO_FORMAT_CAP(width, height, format)                                       \
	{.pixelformat = (format),                                                                  \
	 .width_min = (width),                                                                     \
	 .width_max = (width),                                                                     \
	 .height_min = (height),                                                                   \
	 .height_max = (height),                                                                   \
	 .width_step = 0,                                                                          \
	 .height_step = 0}

static struct video_format_cap fmts[] = {
	ARDUCAM_MEGA_VIDEO_FORMAT_CAP(96, 96, VIDEO_PIX_FMT_RGB565),
	ARDUCAM_MEGA_VIDEO_FORMAT_CAP(128, 128, VIDEO_PIX_FMT_RGB565),
	ARDUCAM_MEGA_VIDEO_FORMAT_CAP(320, 240, VIDEO_PIX_FMT_RGB565),
	ARDUCAM_MEGA_VIDEO_FORMAT_CAP(320, 320, VIDEO_PIX_FMT_RGB565),
	ARDUCAM_MEGA_VIDEO_FORMAT_CAP(640, 480, VIDEO_PIX_FMT_RGB565),
	ARDUCAM_MEGA_VIDEO_FORMAT_CAP(1280, 720, VIDEO_PIX_FMT_RGB565),
	ARDUCAM_MEGA_VIDEO_FORMAT_CAP(1600, 1200, VIDEO_PIX_FMT_RGB565),
	ARDUCAM_MEGA_VIDEO_FORMAT_CAP(1920, 1080, VIDEO_PIX_FMT_RGB565),
	{0},
	ARDUCAM_MEGA_VIDEO_FORMAT_CAP(96, 96, VIDEO_PIX_FMT_JPEG),
	ARDUCAM_MEGA_VIDEO_FORMAT_CAP(128, 128, VIDEO_PIX_FMT_JPEG),
	ARDUCAM_MEGA_VIDEO_FORMAT_CAP(320, 240, VIDEO_PIX_FMT_JPEG),
	ARDUCAM_MEGA_VIDEO_FORMAT_CAP(320, 320, VIDEO_PIX_FMT_JPEG),
	ARDUCAM_MEGA_VIDEO_FORMAT_CAP(640, 480, VIDEO_PIX_FMT_JPEG),
	ARDUCAM_MEGA_VIDEO_FORMAT_CAP(1280, 720, VIDEO_PIX_FMT_JPEG),
	ARDUCAM_MEGA_VIDEO_FORMAT_CAP(1600, 1200, VIDEO_PIX_FMT_JPEG),
	ARDUCAM_MEGA_VIDEO_FORMAT_CAP(1920, 1080, VIDEO_PIX_FMT_JPEG),
	{0},
	ARDUCAM_MEGA_VIDEO_FORMAT_CAP(96, 96, VIDEO_PIX_FMT_YUYV),
	ARDUCAM_MEGA_VIDEO_FORMAT_CAP(128, 128, VIDEO_PIX_FMT_YUYV),
	ARDUCAM_MEGA_VIDEO_FORMAT_CAP(320, 240, VIDEO_PIX_FMT_YUYV),
	ARDUCAM_MEGA_VIDEO_FORMAT_CAP(320, 320, VIDEO_PIX_FMT_YUYV),
	ARDUCAM_MEGA_VIDEO_FORMAT_CAP(640, 480, VIDEO_PIX_FMT_YUYV),
	ARDUCAM_MEGA_VIDEO_FORMAT_CAP(1280, 720, VIDEO_PIX_FMT_YUYV),
	ARDUCAM_MEGA_VIDEO_FORMAT_CAP(1600, 1200, VIDEO_PIX_FMT_YUYV),
	ARDUCAM_MEGA_VIDEO_FORMAT_CAP(1920, 1080, VIDEO_PIX_FMT_YUYV),
	{0},
	{0},
};

enum mega_resolution {
	MEGA_RESOLUTION_QQVGA = 0x00,
	MEGA_RESOLUTION_QVGA = 0x01,
	MEGA_RESOLUTION_VGA = 0x02,
	MEGA_RESOLUTION_SVGA = 0x03,
	MEGA_RESOLUTION_HD = 0x04,
	MEGA_RESOLUTION_SXGAM = 0x05,
	MEGA_RESOLUTION_UXGA = 0x06,
	MEGA_RESOLUTION_FHD = 0x07,
	MEGA_RESOLUTION_QXGA = 0x08,
	MEGA_RESOLUTION_WQXGA2 = 0x09,
	MEGA_RESOLUTION_96X96 = 0x0a,
	MEGA_RESOLUTION_128X128 = 0x0b,
	MEGA_RESOLUTION_320X320 = 0x0c,
	MEGA_RESOLUTION_12 = 0x0d,
	MEGA_RESOLUTION_13 = 0x0e,
	MEGA_RESOLUTION_14 = 0x0f,
	MEGA_RESOLUTION_15 = 0x10,
	MEGA_RESOLUTION_NONE,
};

#define SUPPORT_RESOLUTION_NUM 9

static int arducam_mega_write_reg(const struct spi_dt_spec *spec, uint8_t reg_addr, uint8_t value)
{
	int ret = 0;

	reg_addr |= 0x80;

	struct spi_buf tx_buf[2] = {
		{.buf = &reg_addr, .len = 1},
		{.buf = &value, .len = 1},
	};

	struct spi_buf_set tx_bufs = {.buffers = tx_buf, .count = 2};

	for (int tries = 3;; tries--) {
		ret = spi_write_dt(spec, &tx_bufs);
		if (ret < 0 && tries == 0) {
			LOG_ERR("failed to write 0x%x to 0x%x", value, reg_addr);
			return ret;
		}

		if (ret == 0) {
			break;
		}

		/* If writing failed wait 5ms before next attempt */
		k_msleep(5);
	}

	return 0;
}

static int arducam_mega_read_reg(const struct spi_dt_spec *spec, uint8_t reg_addr, uint32_t *val)
{
	uint8_t value;
	int ret = 0;

	reg_addr &= 0x7F;

	struct spi_buf tx_buf[] = {
		{.buf = &reg_addr, .len = 1},
	};

	struct spi_buf_set tx_bufs = {.buffers = tx_buf, .count = 1};

	struct spi_buf rx_buf[] = {
		{.buf = &value, .len = 1},
		{.buf = &value, .len = 1},
		{.buf = &value, .len = 1},
	};

	struct spi_buf_set rx_bufs = {.buffers = rx_buf, .count = 3};

	for (int tries = 3;; tries--) {
		ret = spi_transceive_dt(spec, &tx_bufs, &rx_bufs);
		if (ret < 0 && tries == 0) {
			LOG_ERR("failed to read 0x%x register", reg_addr);
			return ret;
		}

		if (ret >= 0) {
			break;
		}

		/* If reading failed wait 5ms before next attempt */
		k_msleep(5);
	}
	*val = value;

	return 0;
}

static int arducam_mega_read_block(const struct spi_dt_spec *spec, uint8_t *img_buff,
				   uint32_t img_len, uint8_t first)
{
	uint8_t cmd_fifo_read[] = {BURST_FIFO_READ, 0x00};
	uint8_t buf_len = first == 0 ? 1 : 2;

	struct spi_buf tx_buf[] = {
		{.buf = cmd_fifo_read, .len = buf_len},
	};

	struct spi_buf_set tx_bufs = {.buffers = tx_buf, .count = 1};

	struct spi_buf rx_buf[2] = {
		{.buf = cmd_fifo_read, .len = buf_len},
		{.buf = img_buff, .len = img_len},
	};
	struct spi_buf_set rx_bufs = {.buffers = rx_buf, .count = 2};

	return spi_transceive_dt(spec, &tx_bufs, &rx_bufs);
}

static int arducam_mega_await_bus_idle(const struct spi_dt_spec *spec, int tries)
{
	uint32_t reg_data;
	int ret = 0;

	for (; tries > 0; tries--) {
		ret = arducam_mega_read_reg(spec, CAM_REG_SENSOR_STATE, &reg_data);
		if (ret < 0) {
			return ret;
		}

		if ((reg_data & 0x03) == SENSOR_STATE_IDLE) {
			return 0;
		}

		k_msleep(2);
	}

	return 0;
}

static int arducam_mega_write_reg_wait(const struct spi_dt_spec *bus, uint16_t reg, uint8_t value,
				       uint32_t idle_timeout_ms)
{
	int ret = 0;

	ret = arducam_mega_await_bus_idle(bus, idle_timeout_ms);
	if (ret < 0) {
		LOG_ERR("Bus idle wait failed before writing register 0x%04x", reg);
		return ret;
	}

	ret = arducam_mega_write_reg(bus, reg, value);
	if (ret < 0) {
		LOG_ERR("Failed to write register 0x%04x)", reg);
	}

	return ret;
}

static enum mega_ev_level arducam_mega_get_ev_level(int value)
{
	static const enum mega_ev_level ev_level_map[] = {
		MEGA_EV_LEVEL_NEGATIVE_3, MEGA_EV_LEVEL_NEGATIVE_2, MEGA_EV_LEVEL_NEGATIVE_1,
		MEGA_EV_LEVEL_DEFAULT,    MEGA_EV_LEVEL_1,          MEGA_EV_LEVEL_2,
		MEGA_EV_LEVEL_3,
	};

	int index = value + 3;

	if (index >= 0 && index < ARRAY_SIZE(ev_level_map) / sizeof(ev_level_map[0])) {
		return ev_level_map[index];
	} else {
		return MEGA_EV_LEVEL_DEFAULT;
	}
}

static int arducam_mega_set_brightness(const struct device *dev, enum mega_brightness_level level)
{
	const struct arducam_mega_config *cfg = dev->config;

	return arducam_mega_write_reg_wait(&cfg->bus, CAM_REG_BRIGHTNESS_CONTROL, level, 3);
}

static int arducam_mega_set_saturation(const struct device *dev, enum mega_saturation_level level)
{
	const struct arducam_mega_config *cfg = dev->config;

	return arducam_mega_write_reg_wait(&cfg->bus, CAM_REG_SATURATION_CONTROL, level, 3);
}

static int arducam_mega_set_contrast(const struct device *dev, enum mega_contrast_level level)
{
	const struct arducam_mega_config *cfg = dev->config;

	return arducam_mega_write_reg_wait(&cfg->bus, CAM_REG_CONTRAST_CONTROL, level, 3);
}

static int arducam_mega_set_ev(const struct device *dev, int level)
{
	const struct arducam_mega_config *cfg = dev->config;

	return arducam_mega_write_reg_wait(&cfg->bus, CAM_REG_EV_CONTROL,
					   arducam_mega_get_ev_level(level), 3);
}

static int arducam_mega_set_sharpness(const struct device *dev, enum mega_sharpness_level level)
{
	const struct arducam_mega_config *cfg = dev->config;

	return arducam_mega_write_reg_wait(&cfg->bus, CAM_REG_SHARPNESS_CONTROL, level, 3);
}

static int arducam_mega_set_auto_focus(const struct device *dev, enum mega_auto_focus_level level)
{
	const struct arducam_mega_config *cfg = dev->config;

	return arducam_mega_write_reg_wait(&cfg->bus, CAM_REG_AUTO_FOCUS_CONTROL, level, 3);
}

static int arducam_mega_set_special_effects(const struct device *dev, enum video_colorfx effect)
{
	const struct arducam_mega_config *cfg = dev->config;
	static const struct {
		enum video_colorfx video_fx;
		enum mega_color_fx mega_fx;
	} fx_map[] = {
		{VIDEO_COLORFX_NONE, MEGA_COLOR_FX_NONE},
		{VIDEO_COLORFX_BW, MEGA_COLOR_FX_BW},
		{VIDEO_COLORFX_SEPIA, MEGA_COLOR_FX_SEPIA},
		{VIDEO_COLORFX_NEGATIVE, MEGA_COLOR_FX_NEGATIVE},
		{VIDEO_COLORFX_SKY_BLUE, MEGA_COLOR_FX_BLUEISH},
		{VIDEO_COLORFX_GRASS_GREEN, MEGA_COLOR_FX_GRASS_GREEN},
		{VIDEO_COLORFX_VIVID, MEGA_COLOR_FX_OVER_EXPOSURE},
	};

	uint8_t mega_effect = MEGA_COLOR_FX_NONE;
	bool supported = false;

	for (size_t i = 0; i < ARRAY_SIZE(fx_map); ++i) {
		if (fx_map[i].video_fx == effect) {
			mega_effect = fx_map[i].mega_fx;
			supported = true;
			break;
		}
	}

	if (!supported) {
		LOG_ERR("Unsupported color effect: %d", effect);
		return -ENOTSUP;
	}

	return arducam_mega_write_reg_wait(&cfg->bus, CAM_REG_COLOR_EFFECT_CONTROL, mega_effect, 3);
}

static int arducam_mega_set_output_format(const struct device *dev, int output_format)
{
	const struct arducam_mega_config *cfg = dev->config;
	uint8_t format_val;
	int ret = 0;

	switch (output_format) {
	case VIDEO_PIX_FMT_JPEG:
		format_val = MEGA_PIXELFORMAT_JPG;
		break;
	case VIDEO_PIX_FMT_RGB565:
		format_val = MEGA_PIXELFORMAT_RGB565;
		break;
	case VIDEO_PIX_FMT_YUYV:
		format_val = MEGA_PIXELFORMAT_YUV;
		break;
	default:
		LOG_ERR("Image format not supported");
		return -ENOTSUP;
	}

	ret = arducam_mega_write_reg_wait(&cfg->bus, CAM_REG_FORMAT, format_val, 3);
	if (ret < 0) {
		return ret;
	}

	ret = arducam_mega_await_bus_idle(&cfg->bus, 30);
	if (ret < 0) {
		LOG_ERR("Bus idle wait failed after setting output format");
	}

	return ret;
}

static int arducam_mega_set_jpeg_quality(const struct device *dev, enum mega_image_quality qc)
{
	const struct arducam_mega_config *cfg = dev->config;
	struct arducam_mega_data *drv_data = dev->data;

	LOG_DBG("JPEG quality level: %d", qc);

	if (drv_data->fmt.pixelformat != VIDEO_PIX_FMT_JPEG) {
		LOG_ERR("Image format does not support setting JPEG quality");
		return -ENOTSUP;
	}

	return arducam_mega_write_reg_wait(&cfg->bus, CAM_REG_IMAGE_QUALITY, qc, 3);
}

static int arducam_mega_set_white_bal_enable(const struct device *dev, int enable)
{
	const struct arducam_mega_config *cfg = dev->config;
	int ret = 0;
	uint8_t reg = CTR_WHITEBALANCE;

	if (enable) {
		reg |= 0x80;
	}

	ret = arducam_mega_write_reg_wait(&cfg->bus, CAM_REG_EXPOSURE_GAIN_WHITEBAL_ENABLE, reg, 3);
	if (ret < 0) {
		return ret;
	}

	ret = arducam_mega_await_bus_idle(&cfg->bus, 10);
	if (ret < 0) {
		LOG_ERR("Bus idle wait failed after setting white balance");
	}

	return ret;
}

static int arducam_mega_set_white_bal(const struct device *dev, enum mega_white_balance level)
{
	const struct arducam_mega_config *cfg = dev->config;

	return arducam_mega_write_reg_wait(&cfg->bus, CAM_REG_WHITEBALANCE_CONTROL, level, 3);
}

static int arducam_mega_set_gain_enable(const struct device *dev, int enable)
{
	const struct arducam_mega_config *cfg = dev->config;
	int ret = 0;
	uint8_t reg = CTR_GAIN;

	if (enable) {
		reg |= 0x80;
	}

	ret = arducam_mega_write_reg_wait(&cfg->bus, CAM_REG_EXPOSURE_GAIN_WHITEBAL_ENABLE, reg, 3);
	if (ret < 0) {
		return ret;
	}

	ret = arducam_mega_await_bus_idle(&cfg->bus, 10);
	if (ret < 0) {
		LOG_ERR("Bus idle wait failed after setting gain enable");
	}

	return ret;
}

static int arducam_mega_set_lowpower_enable(const struct device *dev, int enable)
{
	const struct arducam_mega_config *cfg = dev->config;
	const struct arducam_mega_data *drv_data = dev->data;

	if (drv_data->camera_id == ARDUCAM_SENSOR_5MP_2 ||
	    drv_data->camera_id == ARDUCAM_SENSOR_3MP_2) {
		enable = !enable;
	}

	uint8_t reg_val = enable ? 0x07 : 0x05;

	return arducam_mega_write_reg_wait(&cfg->bus, CAM_REG_POWER_CONTROL, reg_val, 3);
}

static int arducam_mega_set_gain(const struct device *dev, uint16_t value)
{
	const struct arducam_mega_config *cfg = dev->config;
	int ret = 0;

	ret = arducam_mega_write_reg_wait(&cfg->bus, CAM_REG_MANUAL_GAIN_BIT_9_8,
					  (value >> 8) & 0xFF, 3);
	if (ret < 0) {
		return ret;
	}

	ret = arducam_mega_write_reg_wait(&cfg->bus, CAM_REG_MANUAL_GAIN_BIT_7_0, value & 0xFF, 10);
	if (ret < 0) {
		return ret;
	}

	ret = arducam_mega_await_bus_idle(&cfg->bus, 10);
	if (ret < 0) {
		LOG_ERR("Bus idle wait failed after setting gain");
	}

	return ret;
}

static int arducam_mega_set_exposure_enable(const struct device *dev, int enable)
{
	const struct arducam_mega_config *cfg = dev->config;
	int ret = 0;
	uint8_t reg = CTR_EXPOSURE;

	if (enable) {
		reg |= 0x80;
	}

	ret = arducam_mega_write_reg_wait(&cfg->bus, CAM_REG_EXPOSURE_GAIN_WHITEBAL_ENABLE, reg, 3);
	if (ret < 0) {
		return ret;
	}

	ret = arducam_mega_await_bus_idle(&cfg->bus, 10);
	if (ret < 0) {
		LOG_ERR("Bus idle wait failed after setting exposure enable");
	}

	return ret;
}

static int arducam_mega_set_exposure(const struct device *dev, uint32_t value)
{
	const struct arducam_mega_config *cfg = dev->config;
	int ret = 0;

	ret = arducam_mega_write_reg_wait(&cfg->bus, CAM_REG_MANUAL_EXPOSURE_BIT_19_16,
					  (value >> 16) & 0xFF, 3);
	if (ret < 0) {
		return ret;
	}

	ret = arducam_mega_write_reg_wait(&cfg->bus, CAM_REG_MANUAL_EXPOSURE_BIT_15_8,
					  (value >> 8) & 0xFF, 10);
	if (ret < 0) {
		return ret;
	}

	ret = arducam_mega_write_reg_wait(&cfg->bus, CAM_REG_MANUAL_EXPOSURE_BIT_7_0, value & 0xFF,
					  10);
	if (ret < 0) {
		return ret;
	}

	ret = arducam_mega_await_bus_idle(&cfg->bus, 10);
	if (ret < 0) {
		LOG_ERR("Bus idle wait failed after setting exposure");
	}

	return ret;
}

static int arducam_mega_set_resolution(const struct device *dev, enum mega_resolution resolution)
{
	const struct arducam_mega_config *cfg = dev->config;
	int ret = 0;

	ret = arducam_mega_write_reg_wait(&cfg->bus, CAM_REG_CAPTURE_RESOLUTION, resolution, 10);
	if (ret < 0) {
		return ret;
	}

	ret = arducam_mega_await_bus_idle(&cfg->bus, 10);
	if (ret < 0) {
		LOG_ERR("Bus idle wait failed after setting resolution");
	}

	return ret;
}

static int arducam_mega_check_connection(const struct device *dev)
{
	uint32_t cam_id;
	const struct arducam_mega_config *cfg = dev->config;
	struct arducam_mega_data *drv_data = dev->data;
	int ret = 0;

	ret = arducam_mega_await_bus_idle(&cfg->bus, 255);
	if (ret < 0) {
		LOG_ERR("Bus idle wait failed during connection check");
		return ret;
	}

	ret = arducam_mega_read_reg(&cfg->bus, CAM_REG_SENSOR_ID, &cam_id);
	if (ret < 0) {
		LOG_ERR("Failed to read sensor ID");
		return ret;
	}
	if (!(cam_id & 0x87)) {
		LOG_ERR("arducam mega not detected, 0x%x\n", cam_id);
		return -ENODEV;
	}
	drv_data->features = MEGA_HAS_DEFAULT;

	switch (cam_id) {
	case ARDUCAM_SENSOR_5MP_1:
		fmts[8] = (struct video_format_cap)ARDUCAM_MEGA_VIDEO_FORMAT_CAP(
			2592, 1944, VIDEO_PIX_FMT_RGB565);
		fmts[17] = (struct video_format_cap)ARDUCAM_MEGA_VIDEO_FORMAT_CAP(
			2592, 1944, VIDEO_PIX_FMT_JPEG);
		fmts[26] = (struct video_format_cap)ARDUCAM_MEGA_VIDEO_FORMAT_CAP(
			2592, 1944, VIDEO_PIX_FMT_YUYV);
		drv_data->features |= MEGA_HAS_FOCUS | MEGA_HAS_COLORFX;
		break;
	case ARDUCAM_SENSOR_3MP_1:
	case ARDUCAM_SENSOR_3MP_2:
		fmts[8] = (struct video_format_cap)ARDUCAM_MEGA_VIDEO_FORMAT_CAP(
			2048, 1536, VIDEO_PIX_FMT_RGB565);
		fmts[17] = (struct video_format_cap)ARDUCAM_MEGA_VIDEO_FORMAT_CAP(
			2048, 1536, VIDEO_PIX_FMT_JPEG);
		fmts[26] = (struct video_format_cap)ARDUCAM_MEGA_VIDEO_FORMAT_CAP(
			2048, 1536, VIDEO_PIX_FMT_YUYV);
		drv_data->features |= MEGA_HAS_SHARPNESS | MEGA_HAS_COLORFX;
		break;
	case ARDUCAM_SENSOR_5MP_2:
		fmts[8] = (struct video_format_cap)ARDUCAM_MEGA_VIDEO_FORMAT_CAP(
			2592, 1936, VIDEO_PIX_FMT_RGB565);
		fmts[17] = (struct video_format_cap)ARDUCAM_MEGA_VIDEO_FORMAT_CAP(
			2592, 1936, VIDEO_PIX_FMT_JPEG);
		fmts[26] = (struct video_format_cap)ARDUCAM_MEGA_VIDEO_FORMAT_CAP(
			2592, 1936, VIDEO_PIX_FMT_YUYV);
		drv_data->features |= MEGA_HAS_FOCUS | MEGA_HAS_COLORFX;
		break;
	default:
		return -ENODEV;
	}
	drv_data->camera_id = cam_id;

	return ret;
}

static int arducam_mega_set_fmt(const struct device *dev, struct video_format *fmt)
{
	struct arducam_mega_data *drv_data = dev->data;
	int ret = 0;
	int i = 0;

	if (!memcmp(&drv_data->fmt, fmt, sizeof(drv_data->fmt))) {
		/* nothing to do */
		return 0;
	}

	ret = video_estimate_fmt_size(fmt);
	if (ret < 0) {
		return ret;
	}

	drv_data->fmt = *fmt;

	ret = video_format_caps_index(fmts, fmt, &i);
	if (ret < 0) {
		LOG_ERR("Unsupported pixel format or resolution %s %ux%u",
			VIDEO_FOURCC_TO_STR(fmt->pixelformat), fmt->width, fmt->height);
		return ret;
	}
	ret = arducam_mega_set_output_format(dev, fmt->pixelformat);
	if (ret < 0) {
		return ret;
	}

	/* The camera takes the JPEG quality in JPEG mode only: the control's value now */
	if (fmt->pixelformat == VIDEO_PIX_FMT_JPEG) {
		ret = arducam_mega_set_jpeg_quality(dev, drv_data->ctrls[MEGA_CTRL_QUALITY].val);
		if (ret < 0) {
			return ret;
		}
	}

	ret = arducam_mega_set_resolution(dev, i % SUPPORT_RESOLUTION_NUM);
	if (ret < 0) {
		return ret;
	}

	return 0;
}

static int arducam_mega_get_fmt(const struct device *dev, struct video_format *fmt)
{
	struct arducam_mega_data *drv_data = dev->data;

	*fmt = drv_data->fmt;

	return 0;
}

static void arducam_mega_stream_schedule(struct k_timer *timer)
{
	struct arducam_mega_data *drv_data = timer->user_data;

	k_work_submit_to_queue(&ac_work_q, &drv_data->buf_work);
}

static int arducam_mega_stream_start(const struct device *dev, bool enable,
				     enum video_buf_type type)
{
	struct arducam_mega_data *drv_data = dev->data;

	if (drv_data->stream_on) {
		return 0;
	}

	if (enable) {
		drv_data->stream_on = 1;
		drv_data->fifo_length = 0;
		k_timer_start(&drv_data->stream_schedule_timer, K_MSEC(30), K_MSEC(30));
	} else {
		drv_data->stream_on = 0;
		k_timer_stop(&drv_data->stream_schedule_timer);
	}

	return 0;
}

static int arducam_mega_stream_stop(const struct device *dev)
{
	struct arducam_mega_data *drv_data = dev->data;

	drv_data->stream_on = 0;

	k_timer_stop(&drv_data->stream_schedule_timer);

	return 0;
}

static int arducam_mega_flush(const struct device *dev, bool cancel)
{
	struct arducam_mega_data *drv_data = dev->data;
	struct video_buffer *vbuf;

	/* Clear fifo cache */
	while (!k_fifo_is_empty(&drv_data->fifo_out)) {
		vbuf = k_fifo_get(&drv_data->fifo_out, K_USEC(10));
		if (vbuf != NULL) {
			k_fifo_put(&drv_data->fifo_in, vbuf);
		}
	}
	return 0;
}

static int arducam_mega_soft_reset(const struct device *dev)
{
	const struct arducam_mega_config *cfg = dev->config;
	struct arducam_mega_data *drv_data = dev->data;
	int ret = 0;

	if (drv_data->stream_on) {
		arducam_mega_stream_stop(dev);
	}
	/* Initiate system reset */
	ret = arducam_mega_write_reg(&cfg->bus, CAM_REG_SENSOR_RESET, SENSOR_RESET_ENABLE);
	if (ret < 0) {
		LOG_ERR("Failed to reset the sensor (%d)", ret);
		return ret;
	}

	k_msleep(1000);

	return ret;
}

static int arducam_mega_capture(const struct device *dev, uint32_t *length)
{
	const struct arducam_mega_config *cfg = dev->config;
	struct arducam_mega_data *drv_data = dev->data;
	int ret = 0;
	uint32_t reg_data;

	arducam_mega_write_reg(&cfg->bus, ARDUCHIP_FIFO, FIFO_CLEAR_ID_MASK);
	arducam_mega_write_reg(&cfg->bus, ARDUCHIP_FIFO, FIFO_START_MASK);

	for (int tries = ARDUCAM_MEGA_CAPTURE_TRIES; tries > 0; tries--) {
		ret = arducam_mega_read_reg(&cfg->bus, ARDUCHIP_TRIG, &reg_data);
		if (ret < 0) {
			LOG_ERR("Capture timeout!");
			return ret;
		}

		if (reg_data & CAP_DONE_MASK) {
			break;
		}

		k_msleep(2);
	}

	ret = arducam_mega_read_reg(&cfg->bus, FIFO_SIZE1, &reg_data);
	if (ret < 0) {
		LOG_ERR("Failed to reset the fifo1 size (%d)", ret);
		return ret;
	}
	drv_data->fifo_length = reg_data;
	ret = arducam_mega_read_reg(&cfg->bus, FIFO_SIZE2, &reg_data);
	if (ret < 0) {
		LOG_ERR("Failed to reset the fifo2 size (%d)", ret);
		return ret;
	}
	drv_data->fifo_length |= reg_data << 8;
	ret = arducam_mega_read_reg(&cfg->bus, FIFO_SIZE3, &reg_data);
	if (ret < 0) {
		LOG_ERR("Failed to reset the fifo3 size (%d)", ret);
		return ret;
	}
	drv_data->fifo_length |= reg_data << 16;

	drv_data->fifo_first_read = 1;
	*length = drv_data->fifo_length;
	return 0;
}

static int arducam_mega_fifo_read(const struct device *dev, struct video_buffer *buf)
{
	int ret = 0;
	int32_t rlen;
	const struct arducam_mega_config *cfg = dev->config;
	struct arducam_mega_data *drv_data = dev->data;

	rlen = buf->size > drv_data->fifo_length ? drv_data->fifo_length : buf->size;

	LOG_DBG("read fifo :%u. - fifo_length %u", buf->size, drv_data->fifo_length);

	ret = arducam_mega_read_block(&cfg->bus, buf->buffer, rlen, drv_data->fifo_first_read);
	if (ret < 0) {
		LOG_ERR("Failed to read block (%d)", ret);
		return ret;
	}

	drv_data->fifo_length -= rlen;
	buf->bytesused = rlen;
	if (drv_data->fifo_first_read) {
		drv_data->fifo_first_read = 0;
	}

	return 0;
}

static void arducam_mega_buffer_work(struct k_work *work)
{
	struct k_work *dwork = work;
	struct arducam_mega_data *drv_data =
		CONTAINER_OF(dwork, struct arducam_mega_data, buf_work);
	static uint32_t f_timestamp, f_length;
	struct video_buffer *vbuf;
	int ret = 0;

	vbuf = k_fifo_get(&drv_data->fifo_in, K_NO_WAIT);
	if (vbuf == NULL) {
		k_work_submit_to_queue(&ac_work_q, &drv_data->buf_work);
		return;
	}

	if (drv_data->fifo_length == 0) {
		arducam_mega_capture(drv_data->dev, &f_length);
		f_timestamp = k_uptime_get_32();
	}

	ret = arducam_mega_fifo_read(drv_data->dev, vbuf);
	if (ret < 0) {
		LOG_ERR("failed to read a buffer (%d)", ret);
		return;
	}

	if (drv_data->fifo_length != 0) {
		k_work_submit_to_queue(&ac_work_q, &drv_data->buf_work);
	}

	vbuf->timestamp = f_timestamp;
	k_fifo_put(&drv_data->fifo_out, vbuf);
}

static int arducam_mega_enqueue(const struct device *dev, struct video_buffer *vbuf)
{
	struct arducam_mega_data *data = dev->data;

	k_fifo_put(&data->fifo_in, vbuf);

	LOG_DBG("enqueue buffer %p", vbuf->buffer);

	return 0;
}

static int arducam_mega_dequeue(const struct device *dev, struct video_buffer **vbuf,
				k_timeout_t timeout)
{
	struct arducam_mega_data *data = dev->data;

	*vbuf = k_fifo_get(&data->fifo_out, timeout);
	if (*vbuf == NULL) {
		return -EAGAIN;
	}

	LOG_DBG("dequeue buffer %p", (*vbuf)->buffer);

	return 0;
}

static int arducam_mega_get_caps(const struct device *dev, struct video_caps *caps)
{
	/* Arducam in capture mode needs only one buffer allocated before starting */
	caps->min_vbuf_count = 1;
	caps->format_caps = fmts;
	return 0;
}

static int arducam_mega_set_ctrl(const struct device *dev, uint32_t id)
{
	struct arducam_mega_data *drv_data = dev->data;
	struct video_ctrl *ctrls = drv_data->ctrls;
	int ret = 0;

	switch (id) {
	case VIDEO_CID_EXPOSURE_AUTO:
		return arducam_mega_set_exposure_enable(
			dev, ctrls[MEGA_CTRL_EXP_AUTO].val == VIDEO_EXPOSURE_AUTO);
	case VIDEO_CID_EXPOSURE:
		return arducam_mega_set_exposure(dev, ctrls[MEGA_CTRL_EXPOSURE].val);
	case VIDEO_CID_AUTOGAIN:
		return arducam_mega_set_gain_enable(dev, ctrls[MEGA_CTRL_GAIN_AUTO].val);
	case VIDEO_CID_GAIN:
		return arducam_mega_set_gain(dev, ctrls[MEGA_CTRL_GAIN].val);
	case VIDEO_CID_BRIGHTNESS:
		return arducam_mega_set_brightness(dev, ctrls[MEGA_CTRL_BRIGHTNESS].val);
	case VIDEO_CID_SATURATION:
		return arducam_mega_set_saturation(dev, ctrls[MEGA_CTRL_SATURATION].val);
	case VIDEO_CID_AUTO_WHITE_BALANCE:
		return arducam_mega_set_white_bal_enable(dev, ctrls[MEGA_CTRL_WHITEBALAUTO].val);
	case VIDEO_CID_WHITE_BALANCE_TEMPERATURE:
		return arducam_mega_set_white_bal(dev, ctrls[MEGA_CTRL_WHITEBAL].val);
	case VIDEO_CID_CONTRAST:
		return arducam_mega_set_contrast(dev, ctrls[MEGA_CTRL_CONTRAST].val);
	case VIDEO_CID_JPEG_COMPRESSION_QUALITY:
		return arducam_mega_set_jpeg_quality(dev, ctrls[MEGA_CTRL_QUALITY].val);
	case VIDEO_CID_AUTO_EXPOSURE_BIAS:
		return arducam_mega_set_ev(dev, ctrls[MEGA_CTRL_EV].val);
	case VIDEO_CID_SHARPNESS:
		return arducam_mega_set_sharpness(dev, ctrls[MEGA_CTRL_SHARPNESS].val);
	case VIDEO_CID_FOCUS_AUTO:
		return arducam_mega_set_auto_focus(dev, ctrls[MEGA_CTRL_FOCUS_AUTO].val);
	case VIDEO_CID_COLORFX:
		return arducam_mega_set_special_effects(dev, ctrls[MEGA_CTRL_COLORFX].val);
	case VIDEO_CID_ARDUCAM_LOWPOWER:
		return arducam_mega_set_lowpower_enable(dev, ctrls[MEGA_CTRL_LOWPOWER].val);
	case VIDEO_CID_ARDUCAM_RESET: {
		ctrls[MEGA_CTRL_RESET].val = 0;
		ret = arducam_mega_soft_reset(dev);
		if (ret < 0) {
			return ret;
		}
		return arducam_mega_check_connection(dev);
	}
	default:
		return -ENOTSUP;
	}
}

static DEVICE_API(video, arducam_mega_driver_api) = {
	.set_format = arducam_mega_set_fmt,
	.get_format = arducam_mega_get_fmt,
	.set_ctrl = arducam_mega_set_ctrl,
	.get_caps = arducam_mega_get_caps,
	.set_stream = arducam_mega_stream_start,
	.flush = arducam_mega_flush,
	.enqueue = arducam_mega_enqueue,
	.dequeue = arducam_mega_dequeue,
};

#define ARDUCAM_MEGA_640_480_LINK_FREQ      120000000
#define ARDUCAM_MEGA_640_480_LINK_FREQ_ID   0
#define ARDUCAM_MEGA_1600_1200_LINK_FREQ    240000000
#define ARDUCAM_MEGA_1600_1200_LINK_FREQ_ID 1
const int64_t arducam_mega_link_frequency[] = {
	ARDUCAM_MEGA_640_480_LINK_FREQ,
	ARDUCAM_MEGA_1600_1200_LINK_FREQ,
};

static int arducam_mega_init_controls(const struct device *dev)
{
	struct arducam_mega_data *drv_data = dev->data;
	struct video_ctrl *ctrls = drv_data->ctrls;
	int ret;

	ret = video_register_ctrls(ctrls, MEGA_CTRL_MANDATORY_COUNT, dev);
	if (ret < 0) {
		return ret;
	}

	if (drv_data->features & MEGA_HAS_COLORFX) {
		ret = video_register_ctrl(&ctrls[MEGA_CTRL_COLORFX], dev);
		if (ret < 0) {
			return ret;
		}
	}

	if (drv_data->features & MEGA_HAS_SHARPNESS) {
		ret = video_register_ctrl(&ctrls[MEGA_CTRL_SHARPNESS], dev);
		if (ret < 0) {
			return ret;
		}
	}

	if (drv_data->features & MEGA_HAS_FOCUS) {
		ret = video_register_ctrl(&ctrls[MEGA_CTRL_FOCUS_AUTO], dev);
		if (ret < 0) {
			return ret;
		}
	}

	return 0;
}

/*
 * The camera starts with its own settings, unknown to the control framework,
 * which skips a value equal to the one it has cached: write the controls'
 * values, so that the camera and the framework agree. The manual exposure and
 * gain apply in manual mode only, the JPEG quality in JPEG mode only
 * (arducam_mega_set_fmt()).
 */
static int arducam_mega_write_ctrls(const struct device *dev)
{
	static const uint32_t ids[] = {
		VIDEO_CID_BRIGHTNESS,
		VIDEO_CID_CONTRAST,
		VIDEO_CID_SATURATION,
		VIDEO_CID_AUTO_EXPOSURE_BIAS,
		VIDEO_CID_WHITE_BALANCE_TEMPERATURE,
		VIDEO_CID_AUTO_WHITE_BALANCE,
		VIDEO_CID_AUTOGAIN,
		VIDEO_CID_EXPOSURE_AUTO,
	};
	struct arducam_mega_data *drv_data = dev->data;
	int ret;

	for (size_t i = 0; i < ARRAY_SIZE(ids); i++) {
		ret = arducam_mega_set_ctrl(dev, ids[i]);
		if (ret < 0) {
			return ret;
		}
	}

	if (drv_data->features & MEGA_HAS_SHARPNESS) {
		ret = arducam_mega_set_ctrl(dev, VIDEO_CID_SHARPNESS);
		if (ret < 0) {
			return ret;
		}
	}

	if (drv_data->features & MEGA_HAS_COLORFX) {
		ret = arducam_mega_set_ctrl(dev, VIDEO_CID_COLORFX);
		if (ret < 0) {
			return ret;
		}
	}

	return 0;
}

/* Unlink the registered controls, so that they can be registered again */
static void arducam_mega_unregister_controls(const struct device *dev)
{
	struct arducam_mega_data *drv_data = dev->data;

	for (size_t i = 0; i < ARRAY_SIZE(drv_data->ctrls); i++) {
		if (sys_dnode_is_linked(&drv_data->ctrls[i].node)) {
			sys_dlist_remove(&drv_data->ctrls[i].node);
		}
	}
}

static int arducam_mega_init(const struct device *dev)
{
	const struct arducam_mega_config *cfg = dev->config;
	struct arducam_mega_data *drv_data = dev->data;
	struct video_format fmt;
	int ret = 0;
	uint32_t reg_data;

	if (!spi_is_ready_dt(&cfg->bus)) {
		LOG_ERR("%s: device is not ready", cfg->bus.bus->name);
		return -ENODEV;
	}

	drv_data->dev = dev;
	k_fifo_init(&drv_data->fifo_in);
	k_fifo_init(&drv_data->fifo_out);

	k_timer_init(&drv_data->stream_schedule_timer, arducam_mega_stream_schedule, NULL);
	drv_data->stream_schedule_timer.user_data = (void *)drv_data;

	k_work_init(&drv_data->buf_work, arducam_mega_buffer_work);

	ret = arducam_mega_soft_reset(dev);
	if (ret < 0) {
		LOG_ERR("arducam mega camera reset failed.\n");
		goto err;
	}

	ret = arducam_mega_check_connection(dev);
	if (ret < 0) {
		LOG_ERR("arducam mega camera no connection.\n");
		goto err;
	}

	ret = arducam_mega_read_reg(&cfg->bus, CAM_REG_YEAR_SDK, &reg_data);
	if (ret < 0) {
		LOG_ERR("Failed to read year (%d)", ret);
		goto err;
	}

	uint8_t year = reg_data & 0x3F;

	ret = arducam_mega_read_reg(&cfg->bus, CAM_REG_MONTH_SDK, &reg_data);
	if (ret < 0) {
		LOG_ERR("Failed to read month(%d)", ret);
		goto err;
	}

	uint8_t month = reg_data & 0x0F;

	ret = arducam_mega_read_reg(&cfg->bus, CAM_REG_DAY_SDK, &reg_data);
	if (ret < 0) {
		LOG_ERR("Failed to read day (%d)", ret);
		goto err;
	}

	uint8_t day = reg_data & 0x1F;

	ret = arducam_mega_read_reg(&cfg->bus, CAM_REG_FPGA_VERSION_NUMBER, &reg_data);
	if (ret < 0) {
		LOG_ERR("Failed to read version number (%d)", ret);
		goto err;
	}

	uint8_t version = reg_data & 0xFF;

	LOG_INF("arducam mega ver: %d-%d-%d \t %x", year, month, day, version);

	/* set default/init format, forgetting any format set before the sensor reset */
	drv_data->fmt = (struct video_format){0};
	fmt.type = VIDEO_BUF_TYPE_OUTPUT;
	fmt.pixelformat = VIDEO_PIX_FMT_RGB565;
	fmt.width = 320;
	fmt.height = 240;

	ret = arducam_mega_set_fmt(dev, &fmt);
	if (ret < 0) {
		LOG_ERR("Unable to configure default format");
		goto err;
	}
	ret = arducam_mega_init_controls(dev);
	if (ret < 0) {
		LOG_ERR("Unable to initialize controls");
		goto err;
	}

	ret = arducam_mega_write_ctrls(dev);
	if (ret < 0) {
		LOG_ERR("Unable to write the controls to the camera");
		goto err;
	}

	k_work_queue_init(&ac_work_q);
	k_work_queue_start(&ac_work_q, ac_stack_area, K_KERNEL_STACK_SIZEOF(ac_stack_area),
			   AC_PRIORITY, NULL);

	return 0;

err:
	/* Leave nothing behind, so that device_init() can be called again */
	arducam_mega_unregister_controls(dev);
	(void)spi_release_dt(&cfg->bus);

	return ret;
}

__maybe_unused static int arducam_mega_deinit(const struct device *dev)
{
	const struct arducam_mega_config *cfg = dev->config;
	struct arducam_mega_data *drv_data = dev->data;
	struct k_work_sync sync;
	int ret;

	arducam_mega_stream_stop(dev);
	(void)k_work_cancel_sync(&drv_data->buf_work, &sync);

	ret = k_work_queue_drain(&ac_work_q, true);
	if (ret < 0) {
		return ret;
	}

	ret = k_work_queue_stop(&ac_work_q, K_FOREVER);
	if (ret < 0) {
		return ret;
	}

	/*
	 * Drop the buffers still queued: they belong to the application, which enqueues them
	 * again after device_init(). Wake up a thread waiting in dequeue.
	 */
	while (k_fifo_get(&drv_data->fifo_in, K_NO_WAIT) != NULL) {
	}
	while (k_fifo_get(&drv_data->fifo_out, K_NO_WAIT) != NULL) {
	}
	k_fifo_cancel_wait(&drv_data->fifo_out);

	arducam_mega_unregister_controls(dev);
	(void)spi_release_dt(&cfg->bus);

	return 0;
}

#define ARDUCAM_MEGA_INIT(inst)                                                                    \
	static const struct arducam_mega_config arducam_mega_cfg_##inst = {                        \
		.bus = SPI_DT_SPEC_INST_GET(                                                       \
			inst,                                                                      \
			SPI_OP_MODE_CONTROLLER | SPI_WORD_SET(8) | SPI_LINES_SINGLE | SPI_LOCK_ON),\
	};                                                                                         \
                                                                                                   \
	static struct arducam_mega_data arducam_mega_data_##inst = {                               \
		.ctrls = {                                                                         \
			[MEGA_CTRL_RESET] = {.id = VIDEO_CID_ARDUCAM_RESET,                        \
				.range = {.max = 1}},                                              \
			[MEGA_CTRL_BRIGHTNESS] = {.id = VIDEO_CID_BRIGHTNESS,                      \
				.range = {.max = 8}},                                              \
			[MEGA_CTRL_CONTRAST] = {.id = VIDEO_CID_CONTRAST, .range = {.max = 6}},    \
			[MEGA_CTRL_SATURATION] = {.id = VIDEO_CID_SATURATION,                      \
				.range = {.max = 6}},                                              \
			[MEGA_CTRL_EV] = {.id = VIDEO_CID_AUTO_EXPOSURE_BIAS,                      \
				.range = {.max = 6}},                                              \
			[MEGA_CTRL_WHITEBAL] = {.id = VIDEO_CID_WHITE_BALANCE_TEMPERATURE,         \
				.range = {.max = 4}},                                              \
			[MEGA_CTRL_QUALITY] = {.id = VIDEO_CID_JPEG_COMPRESSION_QUALITY,           \
				.range = {.max = 65535, .def = DEFAULT_QUALITY}},                  \
			[MEGA_CTRL_LOWPOWER] = {.id = VIDEO_CID_ARDUCAM_LOWPOWER,                  \
				.range = {.max = 65535}},                                          \
			[MEGA_CTRL_WHITEBALAUTO] = {.id = VIDEO_CID_AUTO_WHITE_BALANCE,            \
				.range = {.def = 1}},                                              \
			[MEGA_CTRL_EXP_AUTO] = {.id = VIDEO_CID_EXPOSURE_AUTO,                     \
				.range = {.min = VIDEO_EXPOSURE_AUTO,                              \
					  .max = VIDEO_EXPOSURE_MANUAL,                            \
					  .def = VIDEO_EXPOSURE_AUTO}},                            \
			[MEGA_CTRL_EXPOSURE] = {.id = VIDEO_CID_EXPOSURE,                          \
				.range = {.max = 30000}},                                          \
			[MEGA_CTRL_GAIN] = {.id = VIDEO_CID_GAIN, .range = {.max = 1023}},         \
			[MEGA_CTRL_GAIN_AUTO] = {.id = VIDEO_CID_AUTOGAIN, .range = {.def = 1}},   \
			[MEGA_CTRL_LINKFREQ] = {.id = VIDEO_CID_LINK_FREQ,                         \
				.flags = VIDEO_CTRL_FLAG_READ_ONLY,                                \
				.range = {.max = ARRAY_SIZE(arducam_mega_link_frequency) - 1,      \
					  .def = ARDUCAM_MEGA_640_480_LINK_FREQ_ID},               \
				.int_menu = arducam_mega_link_frequency},                          \
			[MEGA_CTRL_COLORFX] = {.id = VIDEO_CID_COLORFX, .range = {.max = 14}},     \
			[MEGA_CTRL_SHARPNESS] = {.id = VIDEO_CID_SHARPNESS, .range = {.max = 8}},  \
			[MEGA_CTRL_FOCUS_AUTO] = {.id = VIDEO_CID_FOCUS_AUTO},                     \
		},                                                                                 \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_INST_DEINIT_DEFINE(inst, &arducam_mega_init, &arducam_mega_deinit, NULL,         \
				     &arducam_mega_data_##inst, &arducam_mega_cfg_##inst,          \
				     POST_KERNEL, CONFIG_VIDEO_INIT_PRIORITY,                      \
				     &arducam_mega_driver_api);                                    \
                                                                                                   \
	VIDEO_DEVICE_DEFINE(arducam_mega_##inst, DEVICE_DT_INST_GET(inst), NULL);

DT_INST_FOREACH_STATUS_OKAY(ARDUCAM_MEGA_INIT)

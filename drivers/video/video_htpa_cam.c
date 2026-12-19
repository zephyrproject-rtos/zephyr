/*
 * Copyright (c) 2026 sensry.io
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/cache.h>
#include <zephyr/device.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/drivers/video.h>
#include <zephyr/drivers/video/htpa_sensor.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include <zephyr/logging/log.h>

#include "video_common.h"

LOG_MODULE_REGISTER(htpa, CONFIG_VIDEO_LOG_LEVEL);

struct htpa_acquisition_conf {
	uint32_t id;
	uint8_t mbit_calib;
	uint8_t bias_calib;
	uint8_t clk_calib;
	uint8_t bpa_calib;
};

struct htpa_frame {
	uint8_t *top_offsets;
	uint8_t *bottom_offsets;
	uint8_t *top_pixels;
	uint8_t *bottom_pixels;
};

struct htpa_config {
	const struct video_format_cap *hm_htpa_caps;
	const struct device *calibration_flash;
	const struct video_htpa_raw_layout *sensor;
	struct video_format fmt;
};

#define HTPA_CONVERSION_TIMEOUT_MS                 100U
#define HTPA_DEFAULT_OFFSET_INTERVAL               1U
#define HTPA_FRAME_SIZE(block_count, block_length) (2U * ((block_count) + 1U) * (block_length))

#ifdef CONFIG_DCACHE
#define HTPA_RX_ALIGNMENT CONFIG_DCACHE_LINE_SIZE
#else
#define HTPA_RX_ALIGNMENT 4U
#endif
#define HTPA_MAX_BLOCK_SIZE MAX(VIDEO_HTPA_120X84_BLOCK_LENGTH, VIDEO_HTPA_160X120_BLOCK_LENGTH)
#define HTPA_RX_SIZE        ROUND_UP(HTPA_MAX_BLOCK_SIZE, HTPA_RX_ALIGNMENT)

struct htpa_data {
	struct spi_dt_spec spi;

	struct k_fifo framebuffer_take_queue;
	struct k_fifo framebuffer_release_queue;
	struct k_thread worker_thread;

	K_KERNEL_STACK_MEMBER(worker_stack, CONFIG_VIDEO_HTPA_CAM_WORKER_STACK_SIZE);
	struct k_mutex lock;
	struct k_condvar state_changed;
	struct video_buffer *in_flight;
	/* Includes a buffer dequeued by the worker but not yet in flight. */
	size_t queued_count;
	atomic_t streaming;
	bool flushing;
	/* A canceling flush keeps this set until all owned buffers are returned. */
	atomic_t canceling;

	struct htpa_acquisition_conf acquisition_conf;

	k_timepoint_t next_frame;
	atomic_t fps;
	uint32_t acquisition_time;
	uint32_t frames_since_offsets;
	struct video_ctrl offset_interval_ctrl;
	atomic_t offset_interval;
	bool offsets_valid;
	uint8_t top_offsets[HTPA_MAX_BLOCK_SIZE];
	uint8_t bottom_offsets[HTPA_MAX_BLOCK_SIZE];
	uint8_t rx_block[HTPA_RX_SIZE] __aligned(HTPA_RX_ALIGNMENT);
};

/*
 * Configuration register (write only):
 *
 * |  7  |  6  |  5  |  4  |   3   |    2     |   1   |    0   |
 * | RESERVED  |   Block   | Start | VDD_MEAS | BLIND | WAKEUP |
 */
#define CONFIGURATION_REGISTER 0x01

/*
 * Status register (read only):
 *
 * |  7  |  6  |  5  |  4  |   3   |    2     |   1   |   0   |
 * | RESERVED  |   Block   | RESERVED | VDD_MEAS | BLIND | EOC |
 */
#define STATUS_REGISTER 0x02

/*
 * Trim register 1 (write only):
 *
 * |  7  |  6  |  5  |  4  |  3  |  2  |  1  |  0  |
 * | RESERVED  |  REF_CAL  |         MBIT          |
 */
#define TRIM_REGISTER1 0x03

/*
 * Trim register 2 (write only):
 *
 * |  7  |  6  |  5  |  4  |  3  |  2  |  1  |  0  |
 * |    RESERVED     |       BIAS TRIM TOP         |
 */
#define TRIM_REGISTER2 0x04

/*
 * Trim register 3 (write only):
 *
 * |  7  |  6  |  5  |  4  |  3  |  2  |  1  |  0  |
 * |    RESERVED     |       BIAS TRIM BOT         |
 */
#define TRIM_REGISTER3 0x05

/*
 * Trim register 4 (write only):
 *
 * |  7  |  6  |  5  |  4  |  3  |  2  |  1  |  0  |
 * |    RESERVED     |             CLK TRIM        |
 */
#define TRIM_REGISTER4 0x06

/* Select the top-half sensor data for reading or writing. */
#define TOP_HALF_SENSOR_DATA_REGISTER 0x0A

/* Select the bottom-half sensor data for reading or writing. */
#define BOTTOM_HALF_SENSOR_DATA_REGISTER 0x0B

static int htpa_flash_read_bytewise(const struct device *dev, uint32_t address, uint8_t *value)
{
	const struct htpa_config *cfg = dev->config;

	return flash_read(cfg->calibration_flash, address, value, sizeof(*value));
}

static int htpa_flash_read_acquisition_conf(const struct device *dev,
					    struct htpa_acquisition_conf *acquisition_conf)
{
	enum {
		HTPA_FLASH_MBIT_OFFSET = 0x1a,
		HTPA_FLASH_BIAS_OFFSET = 0x1b,
		HTPA_FLASH_CLK_OFFSET = 0x1c,
		HTPA_FLASH_BPA_OFFSET = 0x1d,
		HTPA_FLASH_ID_OFFSET = 0x74,
	};
	const struct htpa_config *cfg = dev->config;
	uint8_t id[sizeof(acquisition_conf->id)];
	int ret;

	if (!device_is_ready(cfg->calibration_flash)) {
		LOG_ERR("Calibration flash is not ready");
		return -ENODEV;
	}

	for (size_t i = sizeof(id); i > 0U; i--) {
		ret = htpa_flash_read_bytewise(dev, HTPA_FLASH_ID_OFFSET + i - 1U, &id[i - 1U]);
		if (ret != 0) {
			return ret;
		}
	}
	acquisition_conf->id = sys_get_le32(id);

	ret = htpa_flash_read_bytewise(dev, HTPA_FLASH_MBIT_OFFSET, &acquisition_conf->mbit_calib);
	if (ret != 0) {
		return ret;
	}

	ret = htpa_flash_read_bytewise(dev, HTPA_FLASH_BIAS_OFFSET, &acquisition_conf->bias_calib);
	if (ret != 0) {
		return ret;
	}

	ret = htpa_flash_read_bytewise(dev, HTPA_FLASH_CLK_OFFSET, &acquisition_conf->clk_calib);
	if (ret != 0) {
		return ret;
	}

	ret = htpa_flash_read_bytewise(dev, HTPA_FLASH_BPA_OFFSET, &acquisition_conf->bpa_calib);
	if (ret != 0) {
		return ret;
	}

	if ((acquisition_conf->id == 0U) || (acquisition_conf->id == UINT32_MAX)) {
		LOG_ERR("Invalid calibration data id");
		return -EINVAL;
	}

	return 0;
}

static int htpa_cam_write_reg(const struct device *dev, uint8_t reg, uint8_t value)
{
	struct htpa_data *data = dev->data;
	struct spi_buf tx_buf[2];
	const struct spi_buf_set tx = {
		.buffers = tx_buf,
		.count = ARRAY_SIZE(tx_buf),
	};
	int ret;

	tx_buf[0].buf = &reg;
	tx_buf[0].len = 1;
	tx_buf[1].buf = &value;
	tx_buf[1].len = 1;

	ret = spi_transceive_dt(&data->spi, &tx, NULL);
	if (ret != 0) {
		LOG_ERR("%s, write sensor reg: %u, failed: %d", data->spi.bus->name, reg, ret);
		return ret;
	}

	return 0;
}

static int htpa_cam_read(const struct device *dev, uint8_t reg, uint8_t *rx_buffer, size_t rx_len)
{
	struct htpa_data *data = dev->data;
	struct spi_buf tx_buf = {
		.buf = &reg,
		.len = 1,
	};
	const struct spi_buf_set tx = {
		.buffers = &tx_buf,
		.count = 1,
	};
	struct spi_buf rx_buf[2] = {
		{
			.buf = NULL,
			.len = 1,
		},
		{
			.buf = rx_len > 1U ? data->rx_block : rx_buffer,
			.len = rx_len,
		},
	};
	const struct spi_buf_set rx = {
		.buffers = rx_buf,
		.count = ARRAY_SIZE(rx_buf),
	};
	int ret;

	if (rx_len > sizeof(data->rx_block)) {
		return -EINVAL;
	}

	if (IS_ENABLED(CONFIG_DCACHE) && rx_len > 1U) {
		ret = sys_cache_data_flush_and_invd_range(data->rx_block, sizeof(data->rx_block));
		if (ret != 0) {
			return ret;
		}
	}

	ret = spi_transceive_dt(&data->spi, &tx, &rx);
	if (ret != 0) {
		LOG_ERR("%s, read sensor reg: %u, failed: %d", data->spi.bus->name, reg, ret);
		return ret;
	}

	if (rx_len > 1U) {
		if (IS_ENABLED(CONFIG_DCACHE)) {
			/* Preserve CPU-written data when the SPI driver uses programmed I/O. */
			ret = sys_cache_data_flush_and_invd_range(data->rx_block,
								  sizeof(data->rx_block));
			if (ret != 0) {
				return ret;
			}
		}
		memcpy(rx_buffer, data->rx_block, rx_len);
	}

	return 0;
}

static int htpa_cam_read_reg(const struct device *dev, uint8_t reg, uint8_t *value)
{
	return htpa_cam_read(dev, reg, value, 1);
}

static int htpa_cam_wakeup(const struct device *dev)
{
	struct htpa_data *data = dev->data;
	uint8_t status;
	uint32_t retry_counter = 100;
	int ret;

	ret = htpa_cam_write_reg(dev, CONFIGURATION_REGISTER, 0x01);
	if (ret != 0) {
		LOG_ERR("Failed to wakeup sensor %s", dev->name);
		return ret;
	}

	do {
		ret = htpa_cam_read_reg(dev, STATUS_REGISTER, &status);
		if (ret != 0) {
			return ret;
		}
		k_sleep(K_MSEC(1));
		retry_counter--;
		if (retry_counter == 0) {
			LOG_ERR("Failed to wakeup sensor %s", dev->name);
			return -EINVAL;
		}
	} while ((status & 0x01) == 0);

	ret = htpa_cam_write_reg(dev, TRIM_REGISTER1, data->acquisition_conf.mbit_calib);
	if (ret != 0) {
		LOG_ERR("Failed to write TRIM_REGISTER1 %s", dev->name);
		return ret;
	}

	ret = htpa_cam_write_reg(dev, TRIM_REGISTER2, data->acquisition_conf.bias_calib);
	if (ret != 0) {
		LOG_ERR("Failed to write TRIM_REGISTER2 %s", dev->name);
		return ret;
	}

	ret = htpa_cam_write_reg(dev, TRIM_REGISTER3, data->acquisition_conf.bpa_calib);
	if (ret != 0) {
		LOG_ERR("Failed to write TRIM_REGISTER3 %s", dev->name);
		return ret;
	}

	ret = htpa_cam_write_reg(dev, TRIM_REGISTER4, data->acquisition_conf.clk_calib);
	if (ret != 0) {
		LOG_ERR("Failed to write TRIM_REGISTER4 %s", dev->name);
		return ret;
	}

	return 0;
}

static int htpa_grab_image(const struct device *dev, struct video_buffer *frame)
{
	const struct htpa_config *cfg = dev->config;
	const struct video_htpa_raw_layout *sensor = cfg->sensor;
	struct htpa_data *data = dev->data;
	struct htpa_frame raw = {
		.top_offsets = frame->buffer,
		.bottom_offsets = frame->buffer + sensor->block_length,
		.top_pixels = frame->buffer + 2U * sensor->block_length,
		.bottom_pixels = frame->buffer + (2U + sensor->block_count) * sensor->block_length,
	};
	struct {
		uint32_t write;
		uint32_t sleep;
		uint32_t poll;
		uint32_t top;
		uint32_t bottom;
		uint32_t loops;
	} timing[VIDEO_HTPA_160X120_BLOCK_COUNT + 1U];
	uint8_t status;
	uint32_t offset_interval = (uint32_t)atomic_get(&data->offset_interval);
	bool read_offsets = !data->offsets_valid || data->frames_since_offsets >= offset_interval;
	int ret;
	uint32_t frame_start = k_cycle_get_32();

	for (uint32_t block = 0; block < sensor->block_count + (read_offsets ? 1U : 0U); block++) {
		uint8_t *top_block;
		uint8_t *bottom_block;
		uint8_t configuration;
		uint32_t waiting_loops = 0;
		uint32_t start;
		k_timepoint_t deadline;

		if (block == sensor->block_count) {
			configuration = 0x0bU;
			top_block = raw.top_offsets;
			bottom_block = raw.bottom_offsets;
		} else {
			configuration = (uint8_t)(0x09U | (block << 4));
			top_block = raw.top_pixels + block * sensor->block_length;
			bottom_block = raw.bottom_pixels + block * sensor->block_length;
		}

		if (atomic_get(&data->canceling) != 0) {
			return -ECANCELED;
		}

		start = k_cycle_get_32();
		ret = htpa_cam_write_reg(dev, CONFIGURATION_REGISTER, configuration);
		if (ret != 0) {
			return ret;
		}

		timing[block].write = k_cycle_get_32() - start;
		start = k_cycle_get_32();
		k_sleep(K_USEC(data->acquisition_time));
		timing[block].sleep = k_cycle_get_32() - start;
		start = k_cycle_get_32();
		status = 0U;
		/* Keep the polling deadline aligned to the millisecond uptime clock. */
		deadline = sys_timepoint_calc(
			K_TIMEOUT_ABS_MS(k_uptime_get() + HTPA_CONVERSION_TIMEOUT_MS));

		while ((status & 0x1U) == 0U) {
			ret = htpa_cam_read_reg(dev, STATUS_REGISTER, &status);
			if (ret != 0) {
				return ret;
			}
			if ((status & 0x1U) != 0U) {
				continue;
			}
			if (sys_timepoint_expired(deadline)) {
				LOG_ERR("Sensor conversion timed out on block %u", block);
				return -ETIMEDOUT;
			}
			waiting_loops++;
			k_sleep(K_MSEC(1));
		}

		timing[block].poll = k_cycle_get_32() - start;
		timing[block].loops = waiting_loops;
		if (waiting_loops > 0) {
			data->acquisition_time = MIN(data->acquisition_time + 100U,
						     HTPA_CONVERSION_TIMEOUT_MS * USEC_PER_MSEC);
		}

		start = k_cycle_get_32();
		ret = htpa_cam_read(dev, TOP_HALF_SENSOR_DATA_REGISTER, top_block,
				    sensor->block_length);
		if (ret != 0) {
			return ret;
		}

		timing[block].top = k_cycle_get_32() - start;
		start = k_cycle_get_32();
		ret = htpa_cam_read(dev, BOTTOM_HALF_SENSOR_DATA_REGISTER, bottom_block,
				    sensor->block_length);
		if (ret != 0) {
			return ret;
		}
		timing[block].bottom = k_cycle_get_32() - start;
	}

	if (atomic_get(&data->canceling) != 0) {
		return -ECANCELED;
	}

	if (read_offsets) {
		memcpy(data->top_offsets, raw.top_offsets, sensor->block_length);
		memcpy(data->bottom_offsets, raw.bottom_offsets, sensor->block_length);
		data->offsets_valid = true;
		data->frames_since_offsets = 0U;
	} else {
		memcpy(raw.top_offsets, data->top_offsets, sensor->block_length);
		memcpy(raw.bottom_offsets, data->bottom_offsets, sensor->block_length);
	}
	data->frames_since_offsets++;

	LOG_INF("Frame acquisition: %u us", k_cyc_to_us_floor32(k_cycle_get_32() - frame_start));
	for (uint32_t block = 0U; block < sensor->block_count + (read_offsets ? 1U : 0U); block++) {
		LOG_DBG("Block %u%s: write %u us, sleep %u us, poll %u us (%u retries), "
			"top %u us, bottom %u us",
			block, block == sensor->block_count ? " (offsets)" : "",
			k_cyc_to_us_floor32(timing[block].write),
			k_cyc_to_us_floor32(timing[block].sleep),
			k_cyc_to_us_floor32(timing[block].poll), timing[block].loops,
			k_cyc_to_us_floor32(timing[block].top),
			k_cyc_to_us_floor32(timing[block].bottom));
	}
	return 0;
}

static void hm_htpa_worker(void *p1, void *p2, void *p3)
{
	const struct device *dev = p1;
	const struct htpa_config *cfg = dev->config;
	struct htpa_data *data = dev->data;
	struct video_buffer *vbuf;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	while (true) {
		uint32_t fps;
		int ret;

		vbuf = k_fifo_get(&data->framebuffer_take_queue, K_FOREVER);
		if (vbuf == NULL) {
			continue;
		}

		k_mutex_lock(&data->lock, K_FOREVER);
		while (atomic_get(&data->streaming) == 0 && !data->flushing) {
			k_condvar_wait(&data->state_changed, &data->lock, K_FOREVER);
		}
		while (atomic_get(&data->canceling) == 0 &&
		       !K_TIMEOUT_EQ(sys_timepoint_timeout(data->next_frame), K_NO_WAIT)) {
			k_condvar_wait(&data->state_changed, &data->lock,
				       K_TIMEOUT_ABS_TICKS(data->next_frame.tick));
		}

		data->queued_count--;
		if (atomic_get(&data->canceling) != 0) {
			vbuf->bytesused = 0;
			vbuf->timestamp = k_uptime_get_32();
			k_fifo_put(&data->framebuffer_release_queue, vbuf);
			k_condvar_broadcast(&data->state_changed);
			k_mutex_unlock(&data->lock);
			continue;
		}

		data->in_flight = vbuf;
		k_mutex_unlock(&data->lock);

		fps = (uint32_t)atomic_get(&data->fps);
		data->next_frame = sys_timepoint_calc(K_USEC(DIV_ROUND_UP(USEC_PER_SEC, fps)));
		ret = htpa_grab_image(dev, vbuf);

		k_mutex_lock(&data->lock, K_FOREVER);
		if (ret != 0 || atomic_get(&data->canceling) != 0) {
			vbuf->bytesused = 0;
			if (ret != 0 && ret != -ECANCELED) {
				LOG_ERR("Frame acquisition failed: %d", ret);
			}
		} else {
			vbuf->bytesused = cfg->fmt.size;
		}
		vbuf->timestamp = k_uptime_get_32();

		k_fifo_put(&data->framebuffer_release_queue, vbuf);
		data->in_flight = NULL;
		k_condvar_broadcast(&data->state_changed);
		k_mutex_unlock(&data->lock);
	}
}

static int htpa_api_get_caps(const struct device *dev, struct video_caps *caps)
{
	const struct htpa_config *cfg = dev->config;

	if (caps->type != VIDEO_BUF_TYPE_OUTPUT) {
		LOG_ERR("Only output buffers supported");
		return -EINVAL;
	}

	caps->format_caps = cfg->hm_htpa_caps;
	caps->min_vbuf_count = 1;
	caps->buf_align = sizeof(uint16_t);

	return 0;
}

static int htpa_api_set_fmt(const struct device *dev, struct video_format *fmt)
{
	const struct htpa_config *cfg = dev->config;

	if (fmt->type != cfg->fmt.type) {
		return -ENOTSUP;
	}

	if (fmt->pixelformat != cfg->fmt.pixelformat) {
		return -ENOTSUP;
	}

	if (fmt->width != cfg->fmt.width || fmt->height != cfg->fmt.height) {
		return -ENOTSUP;
	}

	*fmt = cfg->fmt;

	return 0;
}

static int htpa_api_get_fmt(const struct device *dev, struct video_format *fmt)
{
	const struct htpa_config *cfg = dev->config;

	fmt->pixelformat = cfg->fmt.pixelformat;
	fmt->width = cfg->fmt.width;
	fmt->height = cfg->fmt.height;
	fmt->pitch = cfg->fmt.pitch;
	fmt->size = cfg->fmt.size;

	return 0;
}

static int htpa_api_set_stream(const struct device *dev, bool enable, enum video_buf_type type)
{
	struct htpa_data *data = dev->data;

	if (type != VIDEO_BUF_TYPE_OUTPUT) {
		return -ENOTSUP;
	}

	if (enable) {
		k_mutex_lock(&data->lock, K_FOREVER);
		atomic_set(&data->streaming, 1);
		k_condvar_broadcast(&data->state_changed);
		k_mutex_unlock(&data->lock);
	} else {
		atomic_clear(&data->streaming);
	}

	LOG_INF("SPI IR camera stream %s", enable ? "enabled" : "disabled");

	return 0;
}

static int htpa_api_enqueue(const struct device *dev, struct video_buffer *vbuf)
{
	const struct htpa_config *cfg = dev->config;
	struct htpa_data *data = dev->data;

	if (vbuf->type != VIDEO_BUF_TYPE_OUTPUT) {
		return -EINVAL;
	}

	if (vbuf->size < cfg->fmt.size) {
		return -EINVAL;
	}
	if (!IS_ALIGNED((uintptr_t)vbuf->buffer, sizeof(uint16_t))) {
		return -EINVAL;
	}

	k_mutex_lock(&data->lock, K_FOREVER);
	if (data->flushing) {
		k_mutex_unlock(&data->lock);
		return -EBUSY;
	}
	vbuf->bytesused = 0;
	vbuf->timestamp = 0;
	data->queued_count++;
	k_fifo_put(&data->framebuffer_take_queue, vbuf);
	k_mutex_unlock(&data->lock);

	return 0;
}

static int htpa_api_dequeue(const struct device *dev, struct video_buffer **vbuf,
			    k_timeout_t timeout)
{
	struct htpa_data *data = dev->data;

	*vbuf = k_fifo_get(&data->framebuffer_release_queue, timeout);
	if (*vbuf == NULL) {
		return -EAGAIN;
	}

	return 0;
}

static int htpa_api_flush(const struct device *dev, bool cancel)
{
	struct htpa_data *data = dev->data;
	struct video_buffer *vbuf;

	k_mutex_lock(&data->lock, K_FOREVER);
	while (data->flushing) {
		k_condvar_wait(&data->state_changed, &data->lock, K_FOREVER);
	}

	data->flushing = true;
	atomic_set(&data->canceling, cancel);
	if (cancel && data->in_flight != NULL) {
		/* Return queued buffers while the worker finishes the canceled capture. */
		while ((vbuf = k_fifo_get(&data->framebuffer_take_queue, K_NO_WAIT)) != NULL) {
			data->queued_count--;
			vbuf->bytesused = 0;
			vbuf->timestamp = k_uptime_get_32();
			k_fifo_put(&data->framebuffer_release_queue, vbuf);
		}
	}

	k_condvar_broadcast(&data->state_changed);
	while (data->in_flight != NULL || data->queued_count > 0) {
		k_condvar_wait(&data->state_changed, &data->lock, K_FOREVER);
	}

	atomic_clear(&data->canceling);
	data->flushing = false;
	k_condvar_broadcast(&data->state_changed);
	k_mutex_unlock(&data->lock);

	return 0;
}

static int htpa_api_get_frmival(const struct device *dev, struct video_frmival *frmival)
{
	struct htpa_data *data = dev->data;

	*frmival = (struct video_frmival){.numerator = 1U,
					  .denominator = (uint32_t)atomic_get(&data->fps)};
	return 0;
}

static int htpa_api_set_frmival(const struct device *dev, struct video_frmival *frmival)
{
	const struct htpa_config *cfg = dev->config;
	struct htpa_data *data = dev->data;
	struct video_frmival_enum match = {
		.index = UINT32_MAX,
		.format = &cfg->fmt,
		.type = VIDEO_FRMIVAL_TYPE_DISCRETE,
		.discrete = *frmival,
	};
	int ret;

	if (frmival->denominator == 0U) {
		return -EINVAL;
	}

	ret = video_closest_frmival(dev, &match);
	if (ret != 0) {
		return ret;
	}
	/* If all intervals are outside the search range, use the longest one. */
	if (match.index == UINT32_MAX) {
		match.discrete = (struct video_frmival){.numerator = 1U, .denominator = 1U};
	}

	atomic_set(&data->fps, (atomic_val_t)match.discrete.denominator);
	*frmival = match.discrete;
	return 0;
}

static int htpa_api_enum_frmival(const struct device *dev, struct video_frmival_enum *fie)
{
	const struct htpa_config *cfg = dev->config;

	if (fie->index >= CONFIG_VIDEO_HTPA_CAM_MAX_FPS ||
	    fie->format->pixelformat != cfg->fmt.pixelformat ||
	    fie->format->width != cfg->fmt.width || fie->format->height != cfg->fmt.height) {
		return -EINVAL;
	}
	fie->type = VIDEO_FRMIVAL_TYPE_DISCRETE;
	fie->discrete = (struct video_frmival){
		.numerator = 1U, .denominator = CONFIG_VIDEO_HTPA_CAM_MAX_FPS - fie->index};
	return 0;
}

static int htpa_api_set_ctrl(const struct device *dev, uint32_t id)
{
	struct htpa_data *data = dev->data;

	if (id != VIDEO_CID_ELECTRICAL_OFFSET_INTERVAL) {
		return -ENOTSUP;
	}

	atomic_set(&data->offset_interval, data->offset_interval_ctrl.val);
	return 0;
}

static DEVICE_API(video, htpa_api) = {
	.set_format = htpa_api_set_fmt,
	.get_format = htpa_api_get_fmt,
	.set_frmival = htpa_api_set_frmival,
	.get_frmival = htpa_api_get_frmival,
	.enum_frmival = htpa_api_enum_frmival,
	.set_stream = htpa_api_set_stream,
	.get_caps = htpa_api_get_caps,
	.enqueue = htpa_api_enqueue,
	.dequeue = htpa_api_dequeue,
	.flush = htpa_api_flush,
	.set_ctrl = htpa_api_set_ctrl,
};

static int htpa_cam_init(const struct device *dev)
{
	struct htpa_data *data = dev->data;
	int ret;

	if (!spi_is_ready_dt(&data->spi)) {
		LOG_ERR("SPI bus for sensor and flash not ready");
		return -ENODEV;
	}

	ret = htpa_flash_read_acquisition_conf(dev, &data->acquisition_conf);
	if (ret != 0) {
		LOG_ERR("Error reading calibration data");
		return ret;
	}

	LOG_INF("Calibration data id: %d", data->acquisition_conf.id);

	/*
	 * The CS pin (PA24) is shared:
	 *   LOW  = camera deselected, flash selected
	 *   HIGH = camera selected, flash deselected
	 *
	 * The flash is no longer needed, so leave the line configured
	 * according to the camera CS definition.
	 */
	data->spi.config.cs.gpio.dt_flags &= ~GPIO_ACTIVE_LOW;

	ret = gpio_pin_configure_dt(&data->spi.config.cs.gpio, GPIO_OUTPUT_ACTIVE);

	if (ret < 0) {
		return ret;
	}

	ret = htpa_cam_wakeup(dev);
	if (ret != 0) {
		LOG_ERR("Failed to initialize sensor %s", dev->name);
		return ret;
	}

	ret = video_register_ctrl(&data->offset_interval_ctrl, dev);
	if (ret < 0) {
		return ret;
	}
	atomic_set(&data->offset_interval, HTPA_DEFAULT_OFFSET_INTERVAL);
	atomic_set(&data->fps, CONFIG_VIDEO_HTPA_CAM_MAX_FPS);

	LOG_INF("HTPA camera device is ready");

	k_fifo_init(&data->framebuffer_take_queue);
	k_fifo_init(&data->framebuffer_release_queue);
	k_mutex_init(&data->lock);
	k_condvar_init(&data->state_changed);
	data->in_flight = NULL;
	data->queued_count = 0;
	atomic_clear(&data->streaming);
	data->flushing = false;
	atomic_clear(&data->canceling);
	k_thread_create(&data->worker_thread, data->worker_stack,
			K_THREAD_STACK_SIZEOF(data->worker_stack), hm_htpa_worker, (void *)dev,
			NULL, NULL, CONFIG_VIDEO_HTPA_CAM_WORKER_THREAD_PRIORITY, 0, K_NO_WAIT);
	k_thread_name_set(&data->worker_thread, "htpa_worker");

	LOG_INF("SPI IR camera initialized on %s", data->spi.bus->name);

	return 0;
}

#define HTPA_DEFAULT_ACQUISITION_TIME_USEC 1000

/* A pitch of zero indicates that raw sensor blocks have no uniform row stride. */
#define HM_HTPA_DEFINE(inst, model, caps, sensor_cfg, resolution)                                  \
	static const struct htpa_config hm_htpa_cfg_##model##_##inst = {                           \
		.hm_htpa_caps = caps,                                                              \
		.calibration_flash = DEVICE_DT_GET(DT_INST_PHANDLE(inst, calibration_flash)),      \
		.sensor = sensor_cfg,                                                              \
		.fmt =                                                                             \
			{                                                                          \
				.type = VIDEO_BUF_TYPE_OUTPUT,                                     \
				.pixelformat = VIDEO_PIX_FMT_HTPA_RAW,                             \
				.width = VIDEO_HTPA_##resolution##_WIDTH,                          \
				.height = VIDEO_HTPA_##resolution##_HEIGHT,                        \
				.pitch = 0,                                                        \
				.size = HTPA_FRAME_SIZE(VIDEO_HTPA_##resolution##_BLOCK_COUNT,     \
							VIDEO_HTPA_##resolution##_BLOCK_LENGTH),   \
			},                                                                         \
	};                                                                                         \
	static struct htpa_data hm_htpa_data_##model##_##inst = {                                  \
		.offset_interval_ctrl =                                                            \
			{                                                                          \
				.id = VIDEO_CID_ELECTRICAL_OFFSET_INTERVAL,                        \
				.range =                                                           \
					{                                                          \
						.min = 1,                                          \
						.max = UINT16_MAX,                                 \
						.step = 1,                                         \
						.def = HTPA_DEFAULT_OFFSET_INTERVAL,               \
					},                                                         \
			},                                                                         \
		.acquisition_time = HTPA_DEFAULT_ACQUISITION_TIME_USEC,                            \
		.spi = SPI_DT_SPEC_INST_GET(inst, SPI_OP_MODE_CONTROLLER | SPI_WORD_SET(8) |       \
							  SPI_LINES_SINGLE),                       \
	};                                                                                         \
	DEVICE_DT_INST_DEFINE(inst, htpa_cam_init, NULL, &hm_htpa_data_##model##_##inst,           \
			      &hm_htpa_cfg_##model##_##inst, POST_KERNEL,                          \
			      CONFIG_VIDEO_INIT_PRIORITY, &htpa_api);                              \
	VIDEO_DEVICE_DEFINE(htpa_##model##_##inst, DEVICE_DT_INST_GET(inst), NULL);

#if defined(CONFIG_DT_HAS_HEIMANN_HTPA_120X84_CAMERA_ENABLED)

#define DT_DRV_COMPAT heimann_htpa_120x84_camera

static const struct video_htpa_raw_layout hm_htpa_sensor_cfg_120x84 = VIDEO_HTPA_120X84_RAW_LAYOUT;

static const struct video_format_cap hm_htpa_caps_120x84[] = {
	{
		.pixelformat = VIDEO_PIX_FMT_HTPA_RAW,
		.width_min = VIDEO_HTPA_120X84_WIDTH,
		.width_max = VIDEO_HTPA_120X84_WIDTH,
		.height_min = VIDEO_HTPA_120X84_HEIGHT,
		.height_max = VIDEO_HTPA_120X84_HEIGHT,
		.width_step = 0,
		.height_step = 0,
	},
	{0},
};

#define HM_HTPA_INIT_120X84(inst)                                                                  \
	HM_HTPA_DEFINE(inst, htpa_120x84, hm_htpa_caps_120x84, &hm_htpa_sensor_cfg_120x84, 120X84)

DT_INST_FOREACH_STATUS_OKAY(HM_HTPA_INIT_120X84)

#undef DT_DRV_COMPAT

#endif /* CONFIG_DT_HAS_HEIMANN_HTPA_120X84_CAMERA_ENABLED */

#if defined(CONFIG_DT_HAS_HEIMANN_HTPA_160X120_CAMERA_ENABLED)

#define DT_DRV_COMPAT heimann_htpa_160x120_camera

static const struct video_htpa_raw_layout hm_htpa_sensor_cfg_160x120 =
	VIDEO_HTPA_160X120_RAW_LAYOUT;

static const struct video_format_cap hm_htpa_caps_160x120[] = {
	{
		.pixelformat = VIDEO_PIX_FMT_HTPA_RAW,
		.width_min = VIDEO_HTPA_160X120_WIDTH,
		.width_max = VIDEO_HTPA_160X120_WIDTH,
		.height_min = VIDEO_HTPA_160X120_HEIGHT,
		.height_max = VIDEO_HTPA_160X120_HEIGHT,
		.width_step = 0,
		.height_step = 0,
	},
	{0},
};

#define HM_HTPA_INIT_160X120(inst)                                                                 \
	HM_HTPA_DEFINE(inst, htpa_160x120, hm_htpa_caps_160x120, &hm_htpa_sensor_cfg_160x120,      \
		       160X120)

DT_INST_FOREACH_STATUS_OKAY(HM_HTPA_INIT_160X120)

#undef DT_DRV_COMPAT

#endif /* CONFIG_DT_HAS_HEIMANN_HTPA_160X120_CAMERA_ENABLED */

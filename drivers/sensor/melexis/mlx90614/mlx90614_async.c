/*
 * Copyright (c) 2026 Florian Schuele
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#include <zephyr/drivers/sensor_clock.h>
#include <zephyr/logging/log.h>
#include <zephyr/rtio/work.h>
#include <zephyr/sys/util.h>

#include "mlx90614.h"

LOG_MODULE_DECLARE(mlx90614, CONFIG_SENSOR_LOG_LEVEL);

/* Cells needed for all channels of a read, or -ENOTSUP if one is not supported */
static int mlx90614_read_cfg_cells(const struct sensor_read_config *read_cfg)
{
	uint8_t cells = 0;

	for (size_t i = 0; i < read_cfg->count; i++) {
		struct sensor_chan_spec chan_spec = read_cfg->channels[i];
		uint8_t chan_cells;

		if (chan_spec.chan_idx != 0) {
			return -ENOTSUP;
		}

		chan_cells = mlx90614_chan_cells(read_cfg->sensor, chan_spec.chan_type);
		if (chan_cells == 0) {
			return -ENOTSUP;
		}

		cells |= chan_cells;
	}

	return cells;
}

static void mlx90614_submit_sync(struct rtio_iodev_sqe *iodev_sqe)
{
	const struct sensor_read_config *read_cfg = iodev_sqe->sqe.iodev->data;
	struct mlx90614_encoded_data *edata;
	uint8_t *buf;
	uint32_t buf_len;
	uint64_t cycles;
	int cells;
	int err;

	cells = mlx90614_read_cfg_cells(read_cfg);
	if (cells < 0) {
		rtio_iodev_sqe_err(iodev_sqe, cells);
		return;
	}

	err = rtio_sqe_rx_buf(iodev_sqe, sizeof(*edata), sizeof(*edata), &buf, &buf_len);
	if (err != 0) {
		rtio_iodev_sqe_err(iodev_sqe, err);
		return;
	}

	edata = (struct mlx90614_encoded_data *)buf;
	memset(edata, 0, sizeof(*edata));

	err = mlx90614_read_cells(read_cfg->sensor, (uint8_t)cells, edata->raw);
	if (err < 0) {
		rtio_iodev_sqe_err(iodev_sqe, err);
		return;
	}

	err = sensor_clock_get_cycles(&cycles);
	if (err < 0) {
		rtio_iodev_sqe_err(iodev_sqe, err);
		return;
	}

	edata->timestamp = sensor_clock_cycles_to_ns(cycles);
	edata->cells = (uint8_t)cells;

	rtio_iodev_sqe_ok(iodev_sqe, 0);
}

void mlx90614_submit(const struct device *dev, struct rtio_iodev_sqe *iodev_sqe)
{
	const struct sensor_read_config *read_cfg = iodev_sqe->sqe.iodev->data;
	struct rtio_work_req *req;
	int cells;

	ARG_UNUSED(dev);

	if (read_cfg->is_streaming) {
		rtio_iodev_sqe_err(iodev_sqe, -ENOTSUP);
		return;
	}

	cells = mlx90614_read_cfg_cells(read_cfg);
	if (cells < 0) {
		rtio_iodev_sqe_err(iodev_sqe, cells);
		return;
	}

	req = rtio_work_req_alloc();
	if (req == NULL) {
		LOG_ERR("RTIO work item allocation failed, consider increasing "
			"CONFIG_RTIO_WORKQ_POOL_ITEMS");
		rtio_iodev_sqe_err(iodev_sqe, -ENOMEM);
		return;
	}

	/* SMBus transfers block, so they run on the RTIO work queue */
	rtio_work_req_submit(req, iodev_sqe, mlx90614_submit_sync);
}

static int mlx90614_decoder_get_frame_count(const uint8_t *buffer,
					    struct sensor_chan_spec chan_spec,
					    uint16_t *frame_count)
{
	const struct mlx90614_encoded_data *edata = (const struct mlx90614_encoded_data *)buffer;
	int cell = mlx90614_chan_to_cell(chan_spec.chan_type);

	if (cell < 0 || chan_spec.chan_idx != 0) {
		return -ENOTSUP;
	}

	*frame_count = (edata->cells & BIT(cell)) != 0 ? 1 : 0;
	return 0;
}

static int mlx90614_decoder_get_size_info(struct sensor_chan_spec chan_spec, size_t *base_size,
					  size_t *frame_size)
{
	if (mlx90614_chan_to_cell(chan_spec.chan_type) < 0 || chan_spec.chan_idx != 0) {
		return -ENOTSUP;
	}

	*base_size = sizeof(struct sensor_q31_data);
	*frame_size = sizeof(struct sensor_q31_sample_data);
	return 0;
}

static int mlx90614_decoder_decode(const uint8_t *buffer, struct sensor_chan_spec chan_spec,
				   uint32_t *fit, uint16_t max_count, void *data_out)
{
	const struct mlx90614_encoded_data *edata = (const struct mlx90614_encoded_data *)buffer;
	struct sensor_q31_data *out = data_out;
	int cell = mlx90614_chan_to_cell(chan_spec.chan_type);
	int64_t micro_c;

	/* A buffer holds a single frame */
	if (*fit != 0) {
		return 0;
	}

	if (max_count == 0 || cell < 0 || chan_spec.chan_idx != 0) {
		return -EINVAL;
	}

	if ((edata->cells & BIT(cell)) == 0) {
		return -ENODATA;
	}

	/*
	 * q31 = temperature / 2^shift * 2^31. The sensor range of -273.15 to
	 * 382.19 degrees Celsius fits into +/- 2^9, so this cannot saturate.
	 */
	micro_c = mlx90614_raw_to_micro_celsius(edata->raw[cell]);

	out->header.base_timestamp_ns = edata->timestamp;
	out->header.reading_count = 1;
	out->shift = MLX90614_TEMP_SHIFT;
	out->readings[0].timestamp_delta = 0;
	out->readings[0].temperature =
		(q31_t)(micro_c * (int64_t)BIT64(31 - MLX90614_TEMP_SHIFT) / 1000000);

	*fit = 1;
	return 1;
}

SENSOR_DECODER_API_DT_DEFINE() = {
	.get_frame_count = mlx90614_decoder_get_frame_count,
	.get_size_info = mlx90614_decoder_get_size_info,
	.decode = mlx90614_decoder_decode,
};

int mlx90614_get_decoder(const struct device *dev, const struct sensor_decoder_api **decoder)
{
	ARG_UNUSED(dev);

	*decoder = &SENSOR_DECODER_NAME();
	return 0;
}

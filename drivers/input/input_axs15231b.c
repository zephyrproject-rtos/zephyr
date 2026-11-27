/*
 * Copyright (c) 2026 ha_display project.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Touch driver for the touch controller embedded in the AXS15231B panel,
 * polled over I2C. The panel exposes neither an INT nor a RESET pin, so the
 * driver reports by polling: a magic I2C write followed by a raw read of the
 * touch frame.
 *
 * Protocol mirrors the vendor Arduino/ESP-IDF BSP for the panel
 * (touch_axs15231b_read_data()): an 11-byte command
 * {0xB5, 0xAB, 0xA5, 0x5A, 0x00, 0x00, len_h, len_l, 0x00, 0x00, 0x00}
 * with len = points*6 + 2 (big-endian), then a plain read. The reference
 * read path debounces single-point reads by treating a non-zero point
 * count as "pressed" (coords are refreshed, count goes to 0 only when the
 * finger is gone); this driver reports INPUT_BTN_TOUCH from the point
 * count accordingly. INPUT_BTN_TOUCH is reported on every contact sample
 * (not only on press/release transitions), following the convention of
 * the in-tree touch drivers, so position updates are delivered while the
 * finger is dragged.
 *
 * Frame layout (the record struct in the reference is a little-endian
 * bitfield, reproduced here with explicit bit extraction, see
 * axs_touch_parse()):
 *   [0] gesture id
 *   [1] number of points that follow
 *   per point (6 bytes):
 *     x: ((byte & 0x0F) << 8) | next byte
 *     event: upper 2 bits of the x-hi byte (lift/press/contact codes)
 *     y: ((byte & 0x0F) << 8) | next byte
 *     2 reserved bytes pad every point record to 6 bytes.
 */

#define DT_DRV_COMPAT axs_axs15231b_touch

#include <stddef.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/input/input.h>
#include <zephyr/input/input_touch.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(input_axs15231b, CONFIG_INPUT_LOG_LEVEL);

#define AXS_TOUCH_ADDR_CMD 11U /* magic command length sent before each read */
#define AXS_TOUCH_FRAME_HDR 2U /* gesture id + point count */
#define AXS_TOUCH_POINT_LEN 6U /* bytes per point record */
#define AXS_TOUCH_MAX_POINTS 5U

struct axs_touch_point {
	uint16_t x;
	uint16_t y;
	uint8_t event;
};

struct axs_touch_config {
	struct input_touchscreen_common_config common;
	struct i2c_dt_spec i2c;
	uint16_t poll_period_ms;
	uint8_t num_points;
};

struct axs_touch_data {
	const struct device *dev;
	struct k_timer timer;
	struct k_work work;
	bool pressed;
	bool error_logged;
};

#define DEV_CFG(dev) ((const struct axs_touch_config *)((dev)->config))
#define DEV_DATA(dev) ((struct axs_touch_data *)((dev)->data))

static int axs_touch_parse(const uint8_t *buf, size_t buf_len,
			   struct axs_touch_point *points, uint8_t *num_points)
{
	uint8_t frame_points;
	size_t avail;

	if (buf_len < AXS_TOUCH_FRAME_HDR) {
		return -EINVAL;
	}

	frame_points = buf[1];
	*num_points = 0U;

	if (frame_points == 0U) {
		return 0;
	}

	/* The declared point count must fit in the received frame */
	avail = (buf_len - AXS_TOUCH_FRAME_HDR) / AXS_TOUCH_POINT_LEN;
	if ((size_t)frame_points > avail) {
		return -EINVAL;
	}
	if (avail > AXS_TOUCH_MAX_POINTS) {
		avail = AXS_TOUCH_MAX_POINTS;
	}

	for (uint8_t i = 0U; i < frame_points; i++) {
		const uint8_t *rec = &buf[AXS_TOUCH_FRAME_HDR +
					  (size_t)i * AXS_TOUCH_POINT_LEN];

		points[i].x = (uint16_t)((rec[0] & 0x0FU) << 8) | rec[1];
		points[i].y = (uint16_t)((rec[2] & 0x0FU) << 8) | rec[3];
		points[i].event = (uint8_t)((rec[0] >> 6) & 0x03U);
	}

	*num_points = frame_points;

	return 0;
}

static void axs_touch_process(const struct device *dev)
{
	const struct axs_touch_config *cfg = DEV_CFG(dev);
	struct axs_touch_data *data = DEV_DATA(dev);
	uint8_t frame[AXS_TOUCH_FRAME_HDR + AXS_TOUCH_POINT_LEN * AXS_TOUCH_MAX_POINTS];
	const uint16_t frame_len = AXS_TOUCH_FRAME_HDR +
		(uint16_t)cfg->num_points * AXS_TOUCH_POINT_LEN;
	struct axs_touch_point points[AXS_TOUCH_MAX_POINTS];
	uint8_t num = 0U;
	uint8_t cmd[AXS_TOUCH_ADDR_CMD] = {
		0xB5U, 0xABU, 0xA5U, 0x5AU, 0x00U, 0x00U,
		0x00U, 0x00U, /* len_h, len_l (filled below) */
		0x00U, 0x00U, 0x00U,
	};
	int ret;

	cmd[6] = (uint8_t)(frame_len >> 8);
	cmd[7] = (uint8_t)(frame_len & 0xFFU);

	ret = i2c_write_dt(&cfg->i2c, cmd, sizeof(cmd));
	if (ret != 0) {
		goto io_error;
	}

	ret = i2c_read_dt(&cfg->i2c, frame, frame_len);
	if (ret != 0) {
		goto io_error;
	}

	data->error_logged = false;

	ret = axs_touch_parse(frame, frame_len, points, &num);
	if (ret != 0) {
		return;
	}

	bool any_contact = false;

	for (uint8_t i = 0U; i < num; i++) {
		LOG_DBG("pt%u event=%u x=%u y=%u", i, points[i].event,
			points[i].x, points[i].y);
		if (points[i].event == 0x01U) {
			continue; /* lift record */
		}
		input_touchscreen_report_pos(dev, points[i].x, points[i].y,
					     K_FOREVER);
		any_contact = true;
		break;
	}

	if (!any_contact) {
		if (data->pressed) {
			data->pressed = false;
			input_report_key(dev, INPUT_BTN_TOUCH, 0, true,
					 K_FOREVER);
		}
		return;
	}

	/* Report BTN_TOUCH on every contact sample so the sync event
	 * flushes the fresh coordinates to consumers (e.g. the LVGL
	 * pointer input, which only reads synced events), keeping
	 * position updates flowing during a drag.
	 */
	data->pressed = true;
	input_report_key(dev, INPUT_BTN_TOUCH, 1, true, K_FOREVER);

	return;

io_error:
	/* Polling would flood the console on a busy bus; report the failure
	 * once and stay quiet until the controller recovers.
	 */
	if (!data->error_logged) {
		LOG_ERR("touch read failed (%d): write 11B + read %uB @0x%02x",
			ret, frame_len, cfg->i2c.addr);
		data->error_logged = true;
	}
}

static void axs_touch_work_handler(struct k_work *work)
{
	struct axs_touch_data *data = CONTAINER_OF(work, struct axs_touch_data, work);

	axs_touch_process(data->dev);
}

static void axs_touch_timer_handler(struct k_timer *timer)
{
	struct axs_touch_data *data = CONTAINER_OF(timer, struct axs_touch_data, timer);

	k_work_submit(&data->work);
}

static int axs_touch_init(const struct device *dev)
{
	const struct axs_touch_config *cfg = DEV_CFG(dev);
	struct axs_touch_data *data = DEV_DATA(dev);

	if (!i2c_is_ready_dt(&cfg->i2c)) {
		LOG_ERR_DEVICE_NOT_READY(cfg->i2c.bus);
		return -ENODEV;
	}

	data->dev = dev;
	k_work_init(&data->work, axs_touch_work_handler);

	/* Touch controller lives inside the panel; give the panel's own init
	 * (display driver) a moment to finish before the first frame read.
	 */
	k_timer_init(&data->timer, axs_touch_timer_handler, NULL);
	k_timer_start(&data->timer, K_MSEC(500), K_MSEC(cfg->poll_period_ms));

	LOG_INF("AXS15231B touch polling every %u ms, %u point(s) @0x%02x",
		cfg->poll_period_ms, cfg->num_points, cfg->i2c.addr);

	return 0;
}

#define AXS_TOUCH_DEFINE(inst)						       \
	static struct axs_touch_data axs_touch_data_##inst;		       \
	static const struct axs_touch_config axs_touch_cfg_##inst = {	       \
		.common = INPUT_TOUCH_DT_INST_COMMON_CONFIG_INIT(inst),	       \
		.i2c = I2C_DT_SPEC_INST_GET(inst),			       \
		.poll_period_ms = DT_INST_PROP(inst, poll_period_ms),	       \
		.num_points = CLAMP(DT_INST_PROP(inst, num_points), 1,	       \
				    (int)AXS_TOUCH_MAX_POINTS),		       \
	};								       \
	INPUT_TOUCH_STRUCT_CHECK(struct axs_touch_config);		       \
	DEVICE_DT_INST_DEFINE(inst, axs_touch_init, NULL,		       \
			      &axs_touch_data_##inst, &axs_touch_cfg_##inst,   \
			      POST_KERNEL, CONFIG_INPUT_INIT_PRIORITY, NULL);

DT_INST_FOREACH_STATUS_OKAY(AXS_TOUCH_DEFINE)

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
 * count accordingly. Once a press has been reported for a slot, further
 * presses are suppressed while the slot remains pressed and the point stays
 * within the configured radius of the last reported press point. A point
 * leaving that radius reports a new press, and a disappearing contact always
 * reports a release. Before any press is reported, the same point must be
 * observed for the configured number of consecutive samples.
 *
 * Multiple simultaneous points are reported using the Zephyr input
 * multitouch convention: INPUT_ABS_MT_SLOT selects a slot, followed by
 * ABS_X/ABS_Y via input_touchscreen_report_pos() and BTN_TOUCH, followed by
 * input_sync(). The AXS frame has no persistent finger tracking ID, so the
 * slot is the point record index in the frame (0..num_points-1); slots can
 * swap when fingers cross. With num-points set to 1, no INPUT_ABS_MT_SLOT
 * events are emitted and the stream matches the single-touch behavior.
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
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(input_axs15231b, CONFIG_INPUT_LOG_LEVEL);

#define AXS_TOUCH_MAX_POINTS 2U

#define AXS_TOUCH_CMD_SIZE   11U /* magic command sent before each read */
#define AXS_TOUCH_POINT_SIZE 6U  /* bytes per point record */

#define AXS_TOUCH_FRAME_HDR_SIZE 2U /* header size: gesture id + point count*/
#define AXS_TOUCH_FRAME_MAX_SIZE                                                                   \
	(AXS_TOUCH_FRAME_HDR_SIZE + AXS_TOUCH_POINT_SIZE * AXS_TOUCH_MAX_POINTS)

#define AXS_TOUCH_EVENT_LIFT          0x01U
#define AXS_TOUCH_PRESS_FILTER_RADIUS CONFIG_INPUT_AXS15231B_PRESS_FILTER_RADIUS
#define AXS_TOUCH_FILTER_CNT          CONFIG_INPUT_AXS15231B_TOUCH_FILTER_CNT

#define AXS_TOUCH_COORD_HI_MASK GENMASK(3, 0)
#define AXS_TOUCH_EVENT_MASK    GENMASK(7, 6)

typedef struct {
	uint8_t x_hi_event;
	uint8_t x_lo;
	uint8_t y_hi;
	uint8_t y_lo;
	uint8_t reserved[2];
} __packed axs_touch_raw_point_t;

typedef struct {
	uint8_t gesture;
	uint8_t num_points;
	axs_touch_raw_point_t points[AXS_TOUCH_MAX_POINTS];
} __packed axs_touch_raw_frame_t;

typedef union {
	axs_touch_raw_frame_t raw;
	uint8_t bytes[AXS_TOUCH_FRAME_MAX_SIZE];
} axs_touch_frame_buf_t;

BUILD_ASSERT(offsetof(axs_touch_raw_point_t, x_lo) == 1U);
BUILD_ASSERT(sizeof(axs_touch_raw_point_t) == AXS_TOUCH_POINT_SIZE);
BUILD_ASSERT(sizeof(axs_touch_raw_frame_t) == AXS_TOUCH_FRAME_MAX_SIZE);

typedef struct {
	uint16_t x;
	uint16_t y;
	uint8_t event;
} axs_touch_point_t;

typedef struct {
	bool active;
	uint8_t filter_cnt;
	uint16_t x;
	uint16_t y;
	uint16_t pending_x;
	uint16_t pending_y;
} axs_touch_slot_state_t;

typedef struct {
	struct input_touchscreen_common_config common;
	struct i2c_dt_spec i2c;
	uint16_t poll_period_ms;
	uint8_t num_points;
} axs_touch_config_t;

typedef struct {
	struct input_common_data common;
	const struct device *dev;
	struct k_timer timer;
	struct k_work work;
	axs_touch_slot_state_t slots[AXS_TOUCH_MAX_POINTS];
	bool error_logged;
} axs_touch_data_t;

#define DEV_CFG(dev)  ((const axs_touch_config_t *)((dev)->config))
#define DEV_DATA(dev) ((axs_touch_data_t *)((dev)->data))

static uint8_t axs_touch_parse(const axs_touch_frame_buf_t *frame, axs_touch_point_t *points,
			       uint8_t max_points)
{
	uint8_t num_points = frame->raw.num_points;

	/* An idle/invalid frame may contain a non-zero but out-of-range point
	 * count (the controller can return a filler byte pattern). Do not clamp
	 * and decode garbage as touch points; treat the frame as no contacts.
	 */
	num_points = MIN(MIN(num_points, max_points), AXS_TOUCH_MAX_POINTS);

	for (uint8_t i = 0U; i < num_points; i++) {
		const axs_touch_raw_point_t *pt = &frame->raw.points[i];
		uint16_t x = (uint16_t)FIELD_GET(AXS_TOUCH_COORD_HI_MASK, pt->x_hi_event);
		uint16_t y = (uint16_t)FIELD_GET(AXS_TOUCH_COORD_HI_MASK, pt->y_hi);

		points[i].x = (x << 8) | pt->x_lo;
		points[i].y = (y << 8) | pt->y_lo;
		points[i].event = FIELD_GET(AXS_TOUCH_EVENT_MASK, pt->x_hi_event);
	}

	return num_points;
}

static bool axs_touch_in_press_filter(uint16_t x, uint16_t y, uint16_t anchor_x, uint16_t anchor_y)
{
	const uint32_t radius = AXS_TOUCH_PRESS_FILTER_RADIUS;
	uint16_t dx;
	uint16_t dy;

	if (radius == 0U) {
		return false;
	}

	dx = (x > anchor_x) ? x - anchor_x : anchor_x - x;
	dy = (y > anchor_y) ? y - anchor_y : anchor_y - y;

	if (dx > radius || dy > radius) {
		return false;
	}

	return (uint32_t)dx * dx + (uint32_t)dy * dy <= radius * radius;
}

static bool axs_touch_same_press_point(uint16_t x, uint16_t y, uint16_t anchor_x, uint16_t anchor_y)
{
	if (AXS_TOUCH_PRESS_FILTER_RADIUS == 0U) {
		return x == anchor_x && y == anchor_y;
	}

	return axs_touch_in_press_filter(x, y, anchor_x, anchor_y);
}

static void axs_touch_report_slot(const struct device *dev, uint8_t slot, uint16_t x, uint16_t y,
				  bool pressed)
{
	const axs_touch_config_t *cfg = DEV_CFG(dev);

	if (cfg->num_points > 1U) {
		input_report_abs(dev, INPUT_ABS_MT_SLOT, slot);
	}

	input_touchscreen_report_pos(dev, x, y);
	input_report_key(dev, INPUT_BTN_TOUCH, pressed ? 1 : 0);
	input_sync(dev);
}

static void axs_touch_process(const struct device *dev)
{
	const axs_touch_config_t *cfg = DEV_CFG(dev);
	axs_touch_data_t *data = DEV_DATA(dev);
	axs_touch_frame_buf_t frame;
	const uint16_t read_len =
		AXS_TOUCH_FRAME_HDR_SIZE + (uint16_t)cfg->num_points * AXS_TOUCH_POINT_SIZE;
	axs_touch_point_t points[AXS_TOUCH_MAX_POINTS];
	bool current_active[AXS_TOUCH_MAX_POINTS] = {false};
	uint8_t num;
	uint8_t cmd[AXS_TOUCH_CMD_SIZE] = {
		0xB5U, 0xABU, 0xA5U, 0x5AU,
		0x00U, 0x00U, 0x00U, 0x00U, /* len_h, len_l (filled below) */
		0x00U, 0x00U, 0x00U,
	};
	int ret;

	cmd[6] = (uint8_t)(read_len >> 8);
	cmd[7] = (uint8_t)(read_len & 0xFFU);

	ret = i2c_write_read_dt(&cfg->i2c, cmd, sizeof(cmd), frame.bytes, read_len);
	if (ret != 0) {
		goto io_error;
	}

	data->error_logged = false;

	num = axs_touch_parse(&frame, points, cfg->num_points);

	for (uint8_t i = 0U; i < num; i++) {
		LOG_DBG("pt%u event=%u x=%u y=%u", i, points[i].event, points[i].x, points[i].y);
		if (points[i].event == AXS_TOUCH_EVENT_LIFT) {
			continue;
		}
		if ((cfg->common.screen_width > 0U && points[i].x >= cfg->common.screen_width) ||
		    (cfg->common.screen_height > 0U && points[i].y >= cfg->common.screen_height)) {
			LOG_DBG("pt%u out of range: x=%u y=%u", i, points[i].x, points[i].y);
			continue;
		}
		current_active[i] = true;
	}

	/* Release slots that disappeared first, then report active contacts.
	 * This keeps the last synced state of a single-pointer consumer pressed
	 * when one finger lifts while another one remains in the frame.
	 */
	for (uint8_t i = 0U; i < cfg->num_points; i++) {
		if (data->slots[i].active && !current_active[i]) {
			axs_touch_report_slot(dev, i, data->slots[i].x, data->slots[i].y, false);
			data->slots[i].active = false;
			data->slots[i].filter_cnt = 0U;
		}
	}

	for (uint8_t i = 0U; i < cfg->num_points; i++) {
		if (!current_active[i]) {
			data->slots[i].filter_cnt = 0U;
			continue;
		}

		if (data->slots[i].active &&
		    axs_touch_in_press_filter(points[i].x, points[i].y, data->slots[i].x,
					      data->slots[i].y)) {
			data->slots[i].filter_cnt = 0U;
			continue;
		}

		if (data->slots[i].filter_cnt == 0U ||
		    !axs_touch_same_press_point(points[i].x, points[i].y, data->slots[i].pending_x,
						data->slots[i].pending_y)) {
			data->slots[i].pending_x = points[i].x;
			data->slots[i].pending_y = points[i].y;
			data->slots[i].filter_cnt = 1U;
		} else if (data->slots[i].filter_cnt < AXS_TOUCH_FILTER_CNT) {
			data->slots[i].filter_cnt++;
		}

		if (data->slots[i].filter_cnt < AXS_TOUCH_FILTER_CNT) {
			continue;
		}

		axs_touch_report_slot(dev, i, points[i].x, points[i].y, true);
		data->slots[i].x = points[i].x;
		data->slots[i].y = points[i].y;
		data->slots[i].active = true;
		data->slots[i].filter_cnt = 0U;
	}

	return;

io_error:
	/* Polling would flood the console on a busy bus; report the failure
	 * once and stay quiet until the controller recovers.
	 */
	if (!data->error_logged) {
		LOG_ERR("touch write_read failed (%d): %uB -> %uB @0x%02x", ret,
			(unsigned int)sizeof(cmd), read_len, cfg->i2c.addr);
		data->error_logged = true;
	}
}

static void axs_touch_work_handler(struct k_work *work)
{
	axs_touch_data_t *data = CONTAINER_OF(work, axs_touch_data_t, work);

	axs_touch_process(data->dev);
}

static void axs_touch_timer_handler(struct k_timer *timer)
{
	axs_touch_data_t *data = CONTAINER_OF(timer, axs_touch_data_t, timer);

	k_work_submit(&data->work);
}

static int axs_touch_init(const struct device *dev)
{
	const axs_touch_config_t *cfg = DEV_CFG(dev);
	axs_touch_data_t *data = DEV_DATA(dev);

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

	LOG_DBG("AXS15231B touch polling every %u ms, %u slot(s) @0x%02x", cfg->poll_period_ms,
		cfg->num_points, cfg->i2c.addr);

	return 0;
}

#define AXS_TOUCH_DEFINE(inst)                                                                     \
	static axs_touch_data_t axs_touch_data_##inst;                                             \
	static const axs_touch_config_t axs_touch_cfg_##inst = {                                   \
		.common = INPUT_TOUCH_DT_INST_COMMON_CONFIG_INIT(inst),                            \
		.i2c = I2C_DT_SPEC_INST_GET(inst),                                                 \
		.poll_period_ms = DT_INST_PROP(inst, poll_period_ms),                              \
		.num_points = CLAMP(DT_INST_PROP(inst, num_points), 1, (int)AXS_TOUCH_MAX_POINTS), \
	};                                                                                         \
	INPUT_TOUCH_STRUCT_CHECK(axs_touch_config_t);                                              \
	DEVICE_DT_INST_DEFINE(inst, axs_touch_init, NULL, &axs_touch_data_##inst,                  \
			      &axs_touch_cfg_##inst, POST_KERNEL, CONFIG_INPUT_INIT_PRIORITY,      \
			      NULL);

DT_INST_FOREACH_STATUS_OKAY(AXS_TOUCH_DEFINE)

/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Frédéric Mahiant
 * SPDX-License-Identifier: Apache-2.0
 */

/* ST L6470 motion engine: positioning, constant speed and ramp settings */

#define DT_DRV_COMPAT st_l6470_stepper_ctrl

#include <zephyr/device.h>
#include <zephyr/drivers/stepper/stepper.h>
#include <zephyr/drivers/stepper/stepper_ctrl.h>
#include <zephyr/drivers/stepper/stepper_l6470.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

#include "l6470.h"
#include "l6470_reg.h"

LOG_MODULE_DECLARE(l6470, CONFIG_STEPPER_LOG_LEVEL);

/*
 * Units (§6.6, §9.1.4-9.1.7), tick = 250 ns:
 * - positions (ABS_POS, Move, GoTo) are in micro-steps of the current step mode;
 * - speeds and accelerations are in FULL steps, whatever the step mode.
 * The Zephyr API works in micro-steps, so values are divided by the micro-step
 * resolution read from the sibling stepper driver when they are set.
 *
 *   SPD       = steps/s   * 2^28 * tick   = steps/s   * 2^16 / 976.5625
 *   MAX_SPEED = steps/s   * 2^18 * tick   = steps/s   * 2^16 / 10^6
 *   ACC/DEC   = steps/s^2 * 2^40 * tick^2 = steps/s^2 * 2^24 / 5^12
 *
 * Expressed from the API inputs (micro-steps, nanoseconds), in integer arithmetic:
 *   SPD       = (250 * 2^28) / (interval_ns * res)
 *   MAX_SPEED = (10^9 * 2^16 / 10^6) / (interval_ns * res) = 65536000 / (interval_ns * res)
 *   MAX_SPEED = (speed_max * 2^16) / (10^6 * res)
 *   ACC/DEC   = (acc * 2^24) / (5^12 * res)
 */
#define L6470_SPD_NUM       (250ULL << 28)
#define L6470_MAX_SPEED_NUM 65536000ULL
#define L6470_ACC_MUL       (1ULL << 24)
#define L6470_ACC_DIV       244140625ULL /* 5^12 */

#define L6470_ABS_POS_MASK GENMASK(L6470_ABS_POS_BITS - 1, 0)
#define L6470_ABS_POS_MIN  (-(int32_t)BIT(L6470_ABS_POS_BITS - 1))
#define L6470_ABS_POS_MAX  ((int32_t)BIT(L6470_ABS_POS_BITS - 1) - 1)

/* What the next BUSY release means for the event callback */
enum l6470_pending {
	L6470_PENDING_NONE,
	/* Move or GoTo_DIR in progress: completed if ABS_POS reaches target_raw */
	L6470_PENDING_MOVE,
	/* SoftStop in progress */
	L6470_PENDING_STOP,
};

struct l6470_stepper_ctrl_config {
	/* Parent device, owner of the SPI bus */
	const struct device *controller;
	/* Sibling stepper driver, source of the current micro-step resolution */
	const struct device *stepper_driver;
};

struct l6470_stepper_ctrl_data {
	/* Serialises commands against the status handler (motion state below) */
	struct k_mutex lock;
	stepper_ctrl_event_callback_t event_cb;
	void *event_cb_user_data;
	enum l6470_pending pending;
	/* Target of the pending move, 22-bit raw ABS_POS value */
	uint32_t target_raw;
	/* run() in progress and its direction, to re-issue Run on a speed change */
	bool running;
	enum stepper_ctrl_direction run_dir;
	/* Run speed (SPD unit), 0 until set_microstep_interval() is called */
	uint32_t run_spd;
	/* Move speed from the step interval and cap from the ramp (MAX_SPEED unit) */
	uint16_t move_max_speed;
	uint16_t ramp_max_speed;
};

static void l6470_stepper_ctrl_raise(const struct device *dev, enum stepper_ctrl_event event)
{
	struct l6470_stepper_ctrl_data *data = dev->data;

	if (data->event_cb != NULL) {
		data->event_cb(dev, event, data->event_cb_user_data);
	}
}

static int l6470_stepper_ctrl_micro_step_res(const struct device *dev, uint32_t *res)
{
	const struct l6470_stepper_ctrl_config *config = dev->config;
	enum stepper_micro_step_resolution micro_step_res;
	int ret;

	if (!device_is_ready(config->stepper_driver)) {
		return -ENODEV;
	}

	ret = stepper_get_micro_step_res(config->stepper_driver, &micro_step_res);
	if (ret == 0) {
		*res = micro_step_res;
	}

	return ret;
}

static int l6470_stepper_ctrl_status(const struct device *dev, uint16_t *status)
{
	const struct l6470_stepper_ctrl_config *config = dev->config;

	/* GetParam, not GetStatus: latched flags are left to the parent's event handling */
	return l6470_read_status(config->controller, status);
}

static bool l6470_status_stopped(uint16_t status)
{
	return FIELD_GET(L6470_STATUS_MOT_STATUS, status) == L6470_MOT_STATUS_STOPPED;
}

static bool l6470_status_busy(uint16_t status)
{
	/* BUSY is active low */
	return (status & L6470_STATUS_BUSY) == 0;
}

static int l6470_read_abs_pos_raw(const struct device *dev, uint32_t *raw)
{
	const struct l6470_stepper_ctrl_config *config = dev->config;
	int ret;

	ret = l6470_get_param(config->controller, L6470_REG_ABS_POS, raw);
	if (ret == 0) {
		*raw &= L6470_ABS_POS_MASK;
	}

	return ret;
}

/* Write MAX_SPEED = min(move speed, ramp cap). MAX_SPEED is always writable. */
static int l6470_stepper_ctrl_write_max_speed(const struct device *dev)
{
	const struct l6470_stepper_ctrl_config *config = dev->config;
	struct l6470_stepper_ctrl_data *data = dev->data;

	return l6470_set_param(config->controller, L6470_REG_MAX_SPEED,
			       MIN(data->move_max_speed, data->ramp_max_speed));
}

static int l6470_stepper_ctrl_send_run(const struct device *dev,
				       enum stepper_ctrl_direction direction)
{
	const struct l6470_stepper_ctrl_config *config = dev->config;
	struct l6470_stepper_ctrl_data *data = dev->data;
	uint8_t dir =
		(direction == STEPPER_CTRL_DIRECTION_POSITIVE) ? L6470_DIR_FWD : L6470_DIR_REV;

	return l6470_send(config->controller, L6470_CMD_RUN | dir, data->run_spd, 3);
}

static int l6470_stepper_ctrl_set_reference_position(const struct device *dev, const int32_t value)
{
	const struct l6470_stepper_ctrl_config *config = dev->config;
	struct l6470_stepper_ctrl_data *data = dev->data;
	uint16_t status;
	int ret;

	if (value < L6470_ABS_POS_MIN || value > L6470_ABS_POS_MAX) {
		return -EINVAL;
	}

	k_mutex_lock(&data->lock, K_FOREVER);

	ret = l6470_stepper_ctrl_status(dev, &status);
	if (ret != 0) {
		goto out;
	}

	/* ABS_POS is writable only with the motor stopped (WS, Table 9) */
	if (!l6470_status_stopped(status)) {
		ret = -EBUSY;
		goto out;
	}

	ret = l6470_set_param(config->controller, L6470_REG_ABS_POS,
			      (uint32_t)value & L6470_ABS_POS_MASK);

out:
	k_mutex_unlock(&data->lock);
	return ret;
}

static int l6470_stepper_ctrl_get_actual_position(const struct device *dev, int32_t *value)
{
	uint32_t raw;
	int ret;

	ret = l6470_read_abs_pos_raw(dev, &raw);
	if (ret == 0) {
		*value = sign_extend(raw, L6470_ABS_POS_BITS - 1);
	}

	return ret;
}

static int l6470_stepper_ctrl_set_event_cb(const struct device *dev,
					   stepper_ctrl_event_callback_t cb, void *user_data)
{
	struct l6470_stepper_ctrl_data *data = dev->data;

	k_mutex_lock(&data->lock, K_FOREVER);
	data->event_cb = cb;
	data->event_cb_user_data = user_data;
	k_mutex_unlock(&data->lock);

	return 0;
}

static int l6470_stepper_ctrl_set_microstep_interval(const struct device *dev,
						     const uint64_t microstep_interval_ns)
{
	struct l6470_stepper_ctrl_data *data = dev->data;
	uint64_t divisor;
	uint64_t spd;
	uint64_t max_speed;
	uint32_t res;
	int ret;

	if (microstep_interval_ns == 0) {
		return -EINVAL;
	}

	ret = l6470_stepper_ctrl_micro_step_res(dev, &res);
	if (ret != 0) {
		return ret;
	}

	/* Intervals this long are far below the slowest speed anyway */
	if (microstep_interval_ns > UINT64_MAX / res) {
		return -EINVAL;
	}
	divisor = microstep_interval_ns * res;

	spd = DIV_ROUND_CLOSEST(L6470_SPD_NUM, divisor);
	if (spd == 0 || spd > L6470_SPEED_MAX) {
		LOG_WRN("%s: step interval %llu ns out of range", dev->name, microstep_interval_ns);
		return -EINVAL;
	}

	/* MAX_SPEED has a 15.25 steps/s resolution: keep at least one LSB */
	max_speed = CLAMP(DIV_ROUND_CLOSEST(L6470_MAX_SPEED_NUM, divisor), 1, L6470_MAX_SPEED_MAX);

	k_mutex_lock(&data->lock, K_FOREVER);

	data->run_spd = (uint32_t)spd;
	data->move_max_speed = (uint16_t)max_speed;

	ret = l6470_stepper_ctrl_write_max_speed(dev);
	/* Immediate effect: a new Run command changes the speed of a running motor */
	if (ret == 0 && data->running) {
		ret = l6470_stepper_ctrl_send_run(dev, data->run_dir);
	}

	k_mutex_unlock(&data->lock);

	LOG_DBG("%s: interval %llu ns -> SPD %llu, MAX_SPEED %llu", dev->name,
		microstep_interval_ns, spd, max_speed);

	return ret;
}

static int l6470_acc_reg(uint32_t acc, uint32_t res, uint32_t *reg)
{
	uint64_t value;

	if (acc == 0) {
		return -EINVAL;
	}

	/* acc < 2^32 so acc * 2^24 < 2^56: no overflow */
	value = DIV_ROUND_CLOSEST((uint64_t)acc * L6470_ACC_MUL, L6470_ACC_DIV * res);
	*reg = CLAMP(value, 1, L6470_ACC_MAX);

	return 0;
}

static int l6470_stepper_ctrl_configure_ramp(const struct device *dev,
					     const struct stepper_ctrl_ramp *ramp)
{
	const struct l6470_stepper_ctrl_config *config = dev->config;
	struct l6470_stepper_ctrl_data *data = dev->data;
	uint32_t acc;
	uint32_t dec;
	uint64_t max_speed;
	uint32_t res;
	uint16_t status;
	int ret;

	ret = l6470_stepper_ctrl_micro_step_res(dev, &res);
	if (ret != 0) {
		return ret;
	}

	ret = l6470_acc_reg(ramp->acceleration_max, res, &acc);
	if (ret == 0) {
		ret = l6470_acc_reg(ramp->deceleration_max, res, &dec);
	}
	if (ret != 0 || ramp->speed_max == 0) {
		return -EINVAL;
	}

	max_speed = DIV_ROUND_CLOSEST((uint64_t)ramp->speed_max << 16, 1000000ULL * res);
	max_speed = CLAMP(max_speed, 1, L6470_MAX_SPEED_MAX);

	k_mutex_lock(&data->lock, K_FOREVER);

	ret = l6470_stepper_ctrl_status(dev, &status);
	if (ret != 0) {
		goto out;
	}

	/* ACC and DEC are writable only with the motor stopped (WS, Table 9) */
	if (!l6470_status_stopped(status)) {
		ret = -EBUSY;
		goto out;
	}

	ret = l6470_set_param(config->controller, L6470_REG_ACC, acc);
	if (ret == 0) {
		ret = l6470_set_param(config->controller, L6470_REG_DEC, dec);
	}
	if (ret == 0) {
		data->ramp_max_speed = (uint16_t)max_speed;
		ret = l6470_stepper_ctrl_write_max_speed(dev);
	}

out:
	k_mutex_unlock(&data->lock);

	LOG_DBG("%s: ramp ACC %u DEC %u MAX_SPEED cap %llu (%d)", dev->name, acc, dec, max_speed,
		ret);

	return ret;
}

static int l6470_stepper_ctrl_move_by(const struct device *dev, const int32_t micro_steps)
{
	const struct l6470_stepper_ctrl_config *config = dev->config;
	struct l6470_stepper_ctrl_data *data = dev->data;
	uint32_t n_step = (micro_steps < 0) ? -(int64_t)micro_steps : micro_steps;
	uint8_t dir = (micro_steps < 0) ? L6470_DIR_REV : L6470_DIR_FWD;
	uint16_t status;
	uint32_t pos_raw;
	int ret;

	if (n_step > L6470_N_STEP_MAX) {
		return -EINVAL;
	}

	if (micro_steps == 0) {
		l6470_stepper_ctrl_raise(dev, STEPPER_CTRL_EVENT_STEPS_COMPLETED);
		return 0;
	}

	k_mutex_lock(&data->lock, K_FOREVER);

	ret = l6470_stepper_ctrl_status(dev, &status);
	if (ret != 0) {
		goto out;
	}

	/* Move is not performable while the motor is running (§9.2.7) */
	if (!l6470_status_stopped(status)) {
		ret = -EBUSY;
		goto out;
	}

	ret = l6470_read_abs_pos_raw(dev, &pos_raw);
	if (ret != 0) {
		goto out;
	}

	data->target_raw = (pos_raw + (uint32_t)micro_steps) & L6470_ABS_POS_MASK;
	data->pending = L6470_PENDING_MOVE;
	data->running = false;

	ret = l6470_send(config->controller, L6470_CMD_MOVE | dir, n_step, 3);
	if (ret == 0) {
		l6470_poll_motion(config->controller);
	} else {
		data->pending = L6470_PENDING_NONE;
	}

out:
	k_mutex_unlock(&data->lock);
	return ret;
}

static int l6470_stepper_ctrl_move_to(const struct device *dev, const int32_t micro_steps)
{
	const struct l6470_stepper_ctrl_config *config = dev->config;
	struct l6470_stepper_ctrl_data *data = dev->data;
	uint32_t target_raw = (uint32_t)micro_steps & L6470_ABS_POS_MASK;
	uint16_t status;
	uint32_t pos_raw;
	int32_t pos;
	uint8_t dir;
	int ret;

	if (micro_steps < L6470_ABS_POS_MIN || micro_steps > L6470_ABS_POS_MAX) {
		return -EINVAL;
	}

	k_mutex_lock(&data->lock, K_FOREVER);

	ret = l6470_stepper_ctrl_status(dev, &status);
	if (ret != 0) {
		goto out;
	}

	/* GoTo commands are accepted only once BUSY is released (§9.2.8) */
	if (l6470_status_busy(status)) {
		ret = -EBUSY;
		goto out;
	}

	ret = l6470_read_abs_pos_raw(dev, &pos_raw);
	if (ret != 0) {
		goto out;
	}

	pos = sign_extend(pos_raw, L6470_ABS_POS_BITS - 1);
	if (pos == micro_steps && l6470_status_stopped(status)) {
		k_mutex_unlock(&data->lock);
		l6470_stepper_ctrl_raise(dev, STEPPER_CTRL_EVENT_STEPS_COMPLETED);
		return 0;
	}

	/*
	 * Plain GoTo takes the shortest path on the 22-bit position circle and may
	 * wrap through +/-2^21. Force the direction so the axis behaves linearly.
	 */
	dir = (micro_steps > pos) ? L6470_DIR_FWD : L6470_DIR_REV;

	data->target_raw = target_raw;
	data->pending = L6470_PENDING_MOVE;
	data->running = false;

	ret = l6470_send(config->controller, L6470_CMD_GOTO_DIR | dir, target_raw, 3);
	if (ret == 0) {
		l6470_poll_motion(config->controller);
	} else {
		data->pending = L6470_PENDING_NONE;
	}

out:
	k_mutex_unlock(&data->lock);
	return ret;
}

static int l6470_stepper_ctrl_run(const struct device *dev,
				  const enum stepper_ctrl_direction direction)
{
	struct l6470_stepper_ctrl_data *data = dev->data;
	int ret;

	k_mutex_lock(&data->lock, K_FOREVER);

	if (data->run_spd == 0) {
		LOG_ERR("%s: set the step interval before run()", dev->name);
		ret = -EINVAL;
		goto out;
	}

	/* Run is accepted anytime, it also replaces a Move or GoTo in progress */
	ret = l6470_stepper_ctrl_send_run(dev, direction);
	if (ret == 0) {
		data->pending = L6470_PENDING_NONE;
		data->running = true;
		data->run_dir = direction;
	}

out:
	k_mutex_unlock(&data->lock);
	return ret;
}

/* @p cmd is SoftStop or HardStop */
static int l6470_stepper_ctrl_halt(const struct device *dev, uint8_t cmd)
{
	const struct l6470_stepper_ctrl_config *config = dev->config;
	struct l6470_stepper_ctrl_data *data = dev->data;
	uint16_t status;
	int ret;

	k_mutex_lock(&data->lock, K_FOREVER);

	ret = l6470_stepper_ctrl_status(dev, &status);
	if (ret != 0) {
		goto out;
	}

	data->running = false;

	/*
	 * A stop command would take the bridges out of HiZ (§9.2.16): when the motor is
	 * disabled or already stopped there is nothing to cancel.
	 */
	if ((status & L6470_STATUS_HIZ) != 0 ||
	    (l6470_status_stopped(status) && !l6470_status_busy(status))) {
		data->pending = L6470_PENDING_NONE;
		k_mutex_unlock(&data->lock);
		l6470_stepper_ctrl_raise(dev, STEPPER_CTRL_EVENT_STOPPED);
		return 0;
	}

	data->pending = L6470_PENDING_STOP;
	ret = l6470_cmd(config->controller, cmd);
	if (ret == 0) {
		l6470_poll_motion(config->controller);
	} else {
		data->pending = L6470_PENDING_NONE;
	}

out:
	k_mutex_unlock(&data->lock);
	return ret;
}

static int l6470_stepper_ctrl_stop(const struct device *dev)
{
	return l6470_stepper_ctrl_halt(dev, L6470_CMD_SOFT_STOP);
}

int l6470_stepper_ctrl_hard_stop(const struct device *dev)
{
	return l6470_stepper_ctrl_halt(dev, L6470_CMD_HARD_STOP);
}

static int l6470_stepper_ctrl_is_moving(const struct device *dev, bool *is_moving)
{
	uint16_t status;
	int ret;

	/* Not BUSY: it is released once Run reaches its target speed (§9.2.5) */
	ret = l6470_stepper_ctrl_status(dev, &status);
	if (ret == 0) {
		*is_moving = !l6470_status_stopped(status);
	}

	return ret;
}

/*
 * Called from the parent's work item after a GetStatus, typically on the BUSY
 * release interrupt. @p status may predate a command sent meanwhile, so a
 * release is confirmed with a fresh read under the lock before raising events.
 */
void l6470_stepper_ctrl_handle_status(const struct device *dev, uint16_t status)
{
	struct l6470_stepper_ctrl_data *data = dev->data;
	enum stepper_ctrl_event event;
	uint32_t pos_raw;

	if (l6470_status_busy(status)) {
		return;
	}

	k_mutex_lock(&data->lock, K_FOREVER);

	if (data->pending == L6470_PENDING_NONE) {
		goto out;
	}

	if (l6470_stepper_ctrl_status(dev, &status) != 0 || l6470_status_busy(status)) {
		goto out;
	}

	if (data->pending == L6470_PENDING_MOVE) {
		if (l6470_read_abs_pos_raw(dev, &pos_raw) != 0) {
			goto out;
		}
		/* Anything else (HardHiZ, switch HardStop, fault) interrupted the move */
		event = (pos_raw == data->target_raw) ? STEPPER_CTRL_EVENT_STEPS_COMPLETED
						      : STEPPER_CTRL_EVENT_STOPPED;
	} else {
		event = STEPPER_CTRL_EVENT_STOPPED;
	}

	data->pending = L6470_PENDING_NONE;
	k_mutex_unlock(&data->lock);

	l6470_stepper_ctrl_raise(dev, event);
	return;

out:
	k_mutex_unlock(&data->lock);
}

static int l6470_stepper_ctrl_init(const struct device *dev)
{
	const struct l6470_stepper_ctrl_config *config = dev->config;
	struct l6470_stepper_ctrl_data *data = dev->data;
	uint32_t max_speed;
	int ret;

	k_mutex_init(&data->lock);

	/*
	 * The sibling stepper driver may be initialised after this device: it is
	 * checked when it is used.
	 */
	if (!device_is_ready(config->controller)) {
		LOG_ERR("%s: parent L6470 not ready", dev->name);
		return -ENODEV;
	}

	/* Start from the chip's MAX_SPEED (reset value 991.8 steps/s) as move speed, no cap */
	ret = l6470_get_param(config->controller, L6470_REG_MAX_SPEED, &max_speed);
	if (ret != 0) {
		return ret;
	}
	data->move_max_speed = (uint16_t)max_speed;
	data->ramp_max_speed = L6470_MAX_SPEED_MAX;

	return 0;
}

static DEVICE_API(stepper_ctrl, l6470_stepper_ctrl_api) = {
	.set_reference_position = l6470_stepper_ctrl_set_reference_position,
	.get_actual_position = l6470_stepper_ctrl_get_actual_position,
	.set_event_cb = l6470_stepper_ctrl_set_event_cb,
	.set_microstep_interval = l6470_stepper_ctrl_set_microstep_interval,
	.configure_ramp = l6470_stepper_ctrl_configure_ramp,
	.move_by = l6470_stepper_ctrl_move_by,
	.move_to = l6470_stepper_ctrl_move_to,
	.run = l6470_stepper_ctrl_run,
	.stop = l6470_stepper_ctrl_stop,
	.is_moving = l6470_stepper_ctrl_is_moving,
};

#define L6470_STEPPER_CTRL_DEFINE(inst)                                                            \
	static const struct l6470_stepper_ctrl_config l6470_stepper_ctrl_config_##inst = {         \
		.controller = DEVICE_DT_GET(DT_INST_PARENT(inst)),                                 \
		.stepper_driver = DEVICE_DT_GET(                                                   \
			L6470_DT_CHILD_BY_COMPAT(DT_INST_PARENT(inst), st_l6470_stepper_driver)),  \
	};                                                                                         \
	static struct l6470_stepper_ctrl_data l6470_stepper_ctrl_data_##inst;                      \
	DEVICE_DT_INST_DEFINE(inst, l6470_stepper_ctrl_init, NULL,                                 \
			      &l6470_stepper_ctrl_data_##inst, &l6470_stepper_ctrl_config_##inst,  \
			      POST_KERNEL, CONFIG_STEPPER_INIT_PRIORITY, &l6470_stepper_ctrl_api);

DT_INST_FOREACH_STATUS_OKAY(L6470_STEPPER_CTRL_DEFINE)

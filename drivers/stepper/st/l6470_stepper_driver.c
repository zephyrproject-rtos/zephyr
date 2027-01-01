/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Frédéric Mahiant
 * SPDX-License-Identifier: Apache-2.0
 */

/* ST L6470 power stage: bridge enable/HiZ, step mode, stall and fault events */

#define DT_DRV_COMPAT st_l6470_stepper_driver

#include <zephyr/device.h>
#include <zephyr/drivers/stepper/stepper.h>
#include <zephyr/drivers/stepper/stepper_l6470.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

#include "l6470.h"
#include "l6470_reg.h"

LOG_MODULE_DECLARE(l6470, CONFIG_STEPPER_LOG_LEVEL);

struct l6470_stepper_driver_config {
	/* Parent device, owner of the SPI bus */
	const struct device *controller;
	enum stepper_micro_step_resolution default_micro_step_res;
};

struct l6470_stepper_driver_data {
	enum stepper_micro_step_resolution micro_step_res;
	stepper_event_cb_t event_cb;
	void *event_cb_user_data;
};

static int l6470_stepper_driver_enable(const struct device *dev)
{
	const struct l6470_stepper_driver_config *config = dev->config;
	uint16_t status;
	int ret;

	ret = l6470_read_status(config->controller, &status);
	if (ret != 0) {
		return ret;
	}

	/* Already energised: a HardStop now would abort a motion in progress */
	if ((status & L6470_STATUS_HIZ) == 0) {
		return 0;
	}

	/*
	 * Any motion command leaves the HiZ state; with the motor stopped,
	 * HardStop does so without motion and applies the holding torque (§9.2.17).
	 */
	return l6470_cmd(config->controller, L6470_CMD_HARD_STOP);
}

static int l6470_stepper_driver_disable(const struct device *dev)
{
	const struct l6470_stepper_driver_config *config = dev->config;

	/* Bridges in high impedance immediately, no deceleration (§9.2.19) */
	return l6470_cmd(config->controller, L6470_CMD_HARD_HIZ);
}

static int l6470_stepper_driver_set_micro_step_res(const struct device *dev,
						   enum stepper_micro_step_resolution res)
{
	const struct l6470_stepper_driver_config *config = dev->config;
	struct l6470_stepper_driver_data *data = dev->data;
	uint16_t status;
	uint32_t step_mode;
	int ret;

	if (!VALID_MICRO_STEP_RES(res)) {
		return -EINVAL;
	}
	if (res > STEPPER_MICRO_STEP_128) {
		return -ENOTSUP;
	}

	/* STEP_MODE is writable only with the bridges in high impedance (WH, Table 9) */
	ret = l6470_read_status(config->controller, &status);
	if (ret != 0) {
		return ret;
	}
	if ((status & L6470_STATUS_HIZ) == 0) {
		LOG_WRN("%s: disable the stepper before changing the step mode", dev->name);
		return -EBUSY;
	}

	ret = l6470_get_param(config->controller, L6470_REG_STEP_MODE, &step_mode);
	if (ret != 0) {
		return ret;
	}

	/* Keep SYNC_EN/SYNC_SEL, bit 3 must be written as 0 (Table 17) */
	step_mode &= L6470_STEP_MODE_SYNC_EN | L6470_STEP_MODE_SYNC_SEL;
	step_mode |= FIELD_PREP(L6470_STEP_MODE_STEP_SEL, MICRO_STEP_RES_INDEX(res));

	ret = l6470_set_param(config->controller, L6470_REG_STEP_MODE, step_mode);
	if (ret != 0) {
		return ret;
	}

	/* Changing STEP_SEL makes ABS_POS meaningless (§9.1.19): restart from home */
	ret = l6470_cmd(config->controller, L6470_CMD_RESET_POS);
	if (ret != 0) {
		return ret;
	}

	data->micro_step_res = res;
	LOG_DBG("%s: micro-step resolution %u, position reset", dev->name, res);

	return 0;
}

static int l6470_stepper_driver_get_micro_step_res(const struct device *dev,
						   enum stepper_micro_step_resolution *res)
{
	const struct l6470_stepper_driver_data *data = dev->data;

	*res = data->micro_step_res;

	return 0;
}

static int l6470_stepper_driver_set_event_cb(const struct device *dev, stepper_event_cb_t cb,
					     void *user_data)
{
	struct l6470_stepper_driver_data *data = dev->data;

	data->event_cb = cb;
	data->event_cb_user_data = user_data;

	return 0;
}

/* Active-low latched flags reported as a fault (Table 34) */
#define L6470_FAULT_FLAGS (L6470_STATUS_OCD | L6470_STATUS_TH_SD | L6470_STATUS_UVLO)
#define L6470_STALL_FLAGS (L6470_STATUS_STEP_LOSS_A | L6470_STATUS_STEP_LOSS_B)

/*
 * Called from the parent's work item with the value returned by GetStatus,
 * which also cleared the latched flags: each condition is reported once.
 */
void l6470_stepper_driver_handle_status(const struct device *dev, uint16_t status)
{
	struct l6470_stepper_driver_data *data = dev->data;
	/* Invert the active-low flags so that a set bit means "condition present" */
	uint16_t active_low = ~status;
	bool stall = (active_low & L6470_STALL_FLAGS) != 0;
	bool fault = (active_low & L6470_FAULT_FLAGS) != 0;

	if ((active_low & L6470_STATUS_TH_WRN) != 0) {
		LOG_WRN("%s: thermal warning", dev->name);
	}
	if ((status & (L6470_STATUS_WRONG_CMD | L6470_STATUS_NOTPERF_CMD)) != 0) {
		LOG_WRN("%s: command rejected (STATUS 0x%04x)", dev->name, status);
	}
	if (stall) {
		LOG_WRN("%s: stall detected (STATUS 0x%04x)", dev->name, status);
	}
	if (fault) {
		LOG_ERR("%s: fault%s%s%s (STATUS 0x%04x)", dev->name,
			(active_low & L6470_STATUS_OCD) ? " overcurrent" : "",
			(active_low & L6470_STATUS_TH_SD) ? " thermal-shutdown" : "",
			(active_low & L6470_STATUS_UVLO) ? " undervoltage" : "", status);
	}

	if (data->event_cb == NULL) {
		return;
	}
	if (stall) {
		data->event_cb(dev, STEPPER_EVENT_STALL_DETECTED, data->event_cb_user_data);
	}
	if (fault) {
		data->event_cb(dev, STEPPER_EVENT_FAULT_DETECTED, data->event_cb_user_data);
	}
}

static int l6470_stepper_driver_init(const struct device *dev)
{
	const struct l6470_stepper_driver_config *config = dev->config;
	int ret;

	if (!device_is_ready(config->controller)) {
		LOG_ERR("%s: parent L6470 not ready", dev->name);
		return -ENODEV;
	}

	/* The parent has just reset the chip, so the bridges are in HiZ */
	ret = l6470_stepper_driver_set_micro_step_res(dev, config->default_micro_step_res);
	if (ret != 0) {
		LOG_ERR("%s: cannot set micro-step resolution (%d)", dev->name, ret);
		return ret;
	}

	return 0;
}

int l6470_stepper_driver_read_status(const struct device *dev, struct l6470_status *status)
{
	const struct l6470_stepper_driver_config *config = dev->config;
	uint16_t raw;
	uint16_t active_low;
	int ret;

	ret = l6470_read_status(config->controller, &raw);
	if (ret != 0) {
		return ret;
	}

	/* MISO stuck low or high: unpowered or missing chip, broken chain */
	if (raw == 0x0000 || raw == 0xFFFF) {
		return -EIO;
	}

	active_low = ~raw;
	*status = (struct l6470_status){
		.raw = raw,
		.motion = (enum l6470_motion)FIELD_GET(L6470_STATUS_MOT_STATUS, raw),
		.high_z = (raw & L6470_STATUS_HIZ) != 0,
		.busy = (active_low & L6470_STATUS_BUSY) != 0,
		.forward = (raw & L6470_STATUS_DIR) != 0,
		.switch_closed = (raw & L6470_STATUS_SW_F) != 0,
		.command_error = (raw & (L6470_STATUS_WRONG_CMD | L6470_STATUS_NOTPERF_CMD)) != 0,
		.undervoltage = (active_low & L6470_STATUS_UVLO) != 0,
		.thermal_warning = (active_low & L6470_STATUS_TH_WRN) != 0,
		.thermal_shutdown = (active_low & L6470_STATUS_TH_SD) != 0,
		.overcurrent = (active_low & L6470_STATUS_OCD) != 0,
		.stall_a = (active_low & L6470_STATUS_STEP_LOSS_A) != 0,
		.stall_b = (active_low & L6470_STATUS_STEP_LOSS_B) != 0,
	};

	return 0;
}

static DEVICE_API(stepper, l6470_stepper_driver_api) = {
	.enable = l6470_stepper_driver_enable,
	.disable = l6470_stepper_driver_disable,
	.set_micro_step_res = l6470_stepper_driver_set_micro_step_res,
	.get_micro_step_res = l6470_stepper_driver_get_micro_step_res,
	.set_event_cb = l6470_stepper_driver_set_event_cb,
};

#define L6470_STEPPER_DRIVER_DEFINE(inst)                                                          \
	BUILD_ASSERT(DT_INST_PROP(inst, micro_step_res) <= 128,                                    \
		     "L6470 supports up to 128 micro-steps per full step");                        \
	static const struct l6470_stepper_driver_config l6470_stepper_driver_config_##inst = {     \
		.controller = DEVICE_DT_GET(DT_INST_PARENT(inst)),                                 \
		.default_micro_step_res = DT_INST_PROP(inst, micro_step_res),                      \
	};                                                                                         \
	static struct l6470_stepper_driver_data l6470_stepper_driver_data_##inst;                  \
	DEVICE_DT_INST_DEFINE(inst, l6470_stepper_driver_init, NULL,                               \
			      &l6470_stepper_driver_data_##inst,                                   \
			      &l6470_stepper_driver_config_##inst, POST_KERNEL,                    \
			      CONFIG_STEPPER_INIT_PRIORITY, &l6470_stepper_driver_api);

DT_INST_FOREACH_STATUS_OKAY(L6470_STEPPER_DRIVER_DEFINE)

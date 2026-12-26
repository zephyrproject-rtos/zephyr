/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Analog Devices, Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/drivers/stepper/stepper.h>
#include <zephyr/drivers/stepper/stepper_ctrl.h>
#include <zephyr/drivers/stepper/stepper_tmc5241.h>
#include <zephyr/kernel.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(stepper_tmc5241, CONFIG_STEPPER_LOG_LEVEL);

static const struct device *stepper_ctrl = DEVICE_DT_GET(DT_ALIAS(stepper_ctrl));
static const struct device *stepper_driver = DEVICE_DT_GET(DT_ALIAS(stepper_driver));

static int32_t ping_pong_target_position = CONFIG_STEPS_PER_REV * CONFIG_PING_PONG_N_REV *
					   DT_PROP(DT_ALIAS(stepper_driver), micro_step_res);

K_SEM_DEFINE(steps_completed_sem, 0, 1);

/* Stall and fault events come from the stepper driver (stepper.h) device. */
static void stepper_driver_callback(const struct device *dev, const enum stepper_event event,
				    void *user_data)
{
	ARG_UNUSED(user_data);

	switch (event) {
	case STEPPER_EVENT_STALL_DETECTED:
		LOG_WRN("event: stall detected");
		break;
	case STEPPER_EVENT_FAULT_DETECTED:
		LOG_ERR("event: fault detected");
		break;
	default:
		break;
	}
}

/* Motion events come from the stepper controller (stepper_ctrl.h) device. */
static void stepper_ctrl_callback(const struct device *dev, const enum stepper_ctrl_event event,
				  void *user_data)
{
	ARG_UNUSED(user_data);

	switch (event) {
	case STEPPER_CTRL_EVENT_STEPS_COMPLETED:
		LOG_INF("event: steps completed");
		k_sem_give(&steps_completed_sem);
		break;
	case STEPPER_CTRL_EVENT_RIGHT_END_STOP_DETECTED:
		LOG_INF("event: right end-stop detected");
		break;
	case STEPPER_CTRL_EVENT_LEFT_END_STOP_DETECTED:
		LOG_INF("event: left end-stop detected");
		break;
	default:
		break;
	}
}

int main(void)
{
	int ret;

	LOG_INF("Starting tmc5241 stepper sample");

	if (!device_is_ready(stepper_ctrl) || !device_is_ready(stepper_driver)) {
		LOG_ERR("stepper_ctrl/stepper_driver device not ready");
		return -ENODEV;
	}

	/* The settings take effect on the next move_to()/run(): the driver arms and disarms
	 * the StallGuard stop itself, so there is no separate enable call.
	 */
	struct tmc_stallguard_settings sg_settings = {
		.is_sg_enabled = true,
		.sg_velocity_check_interval_ms = 100,
		.sg_threshold_velocity = CONFIG_STALLGUARD_THRESHOLD_VELOCITY,
	};

	tmc5241_stepper_ctrl_configure_stallguard(stepper_ctrl, &sg_settings);

	stepper_set_event_cb(stepper_driver, stepper_driver_callback, NULL);
	stepper_ctrl_set_event_cb(stepper_ctrl, stepper_ctrl_callback, NULL);

	stepper_enable(stepper_driver);

	/* Read back the devicetree microstep resolution, then show that an invalid value is
	 * rejected.
	 */
	enum stepper_micro_step_resolution micro_step_res;

	stepper_get_micro_step_res(stepper_driver, &micro_step_res);
	LOG_INF("Microstep resolution is %d", micro_step_res);

	ret = stepper_set_micro_step_res(stepper_driver, (enum stepper_micro_step_resolution)3);
	LOG_INF("set_micro_step_res(3) [invalid] returned %d (expect -EINVAL)", ret);

	/* The ramp generator has no fixed step interval. */
	ret = stepper_ctrl_set_microstep_interval(stepper_ctrl, 1000);
	LOG_INF("set_microstep_interval() returned %d (expect -ENOSYS)", ret);

	stepper_ctrl_set_reference_position(stepper_ctrl, 0);

	/* Run in velocity mode briefly before switching to position-mode ping-pong. */
	stepper_ctrl_run(stepper_ctrl, STEPPER_CTRL_DIRECTION_POSITIVE);
	k_sleep(K_MSEC(500));
	stepper_ctrl_stop(stepper_ctrl);

	stepper_ctrl_move_by(stepper_ctrl, ping_pong_target_position);

	/* Change VMAX at runtime with the TMC5241 specific API. */
	int32_t tmc_velocity =
		DT_PROP(DT_ALIAS(stepper_ctrl), vmax) * CONFIG_MAX_VELOCITY_MULTIPLIER;

	(void)tmc5241_stepper_ctrl_set_max_velocity(stepper_ctrl, tmc_velocity);

	for (;;) {
		if (k_sem_take(&steps_completed_sem, K_FOREVER) == 0) {
			/* is_moving() comes from DRVSTATUS.STST, which is only set 2^20 fCLK
			 * cycles (65 ms at 16 MHz) after the last step: it still reads true
			 * right after the event and false once that time has passed.
			 */
			bool is_moving;

			stepper_ctrl_is_moving(stepper_ctrl, &is_moving);
			LOG_INF("is_moving right after the event: %d", is_moving);
			k_msleep(100);
			stepper_ctrl_is_moving(stepper_ctrl, &is_moving);
			LOG_INF("is_moving 100 ms later: %d", is_moving);

			ping_pong_target_position *= -1;
			stepper_ctrl_move_by(stepper_ctrl, ping_pong_target_position);

			int32_t actual_position;

			ret = stepper_ctrl_get_actual_position(stepper_ctrl, &actual_position);
			if (ret == 0) {
				LOG_INF("Actual position: %d", actual_position);
			} else {
				LOG_ERR("Failed to get actual position");
			}
		}
	}

	return 0;
}

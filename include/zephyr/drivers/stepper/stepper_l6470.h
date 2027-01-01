/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Frédéric Mahiant
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief ST L6470 specific extensions of the stepper API
 * @ingroup l6470_stepper
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_STEPPER_STEPPER_L6470_H_
#define ZEPHYR_INCLUDE_DRIVERS_STEPPER_STEPPER_L6470_H_

/**
 * @brief ST L6470 specific stepper functions
 * @defgroup l6470_stepper L6470 Stepper
 * @ingroup stepper_interface_ext
 * @{
 */

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/device.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Motor motion, MOT_STATUS field of STATUS */
enum l6470_motion {
	/** Motor stopped */
	L6470_MOTION_STOPPED,
	/** Motor accelerating */
	L6470_MOTION_ACCELERATING,
	/** Motor decelerating */
	L6470_MOTION_DECELERATING,
	/** Motor running at constant speed */
	L6470_MOTION_CONSTANT_SPEED,
};

/** Decoded STATUS register. Flags are true when the condition is present. */
struct l6470_status {
	/** Register value as read */
	uint16_t raw;
	/** Motor motion */
	enum l6470_motion motion;
	/** Bridges in high impedance */
	bool high_z;
	/** Motion command in progress */
	bool busy;
	/** Direction is forward */
	bool forward;
	/** External switch closed */
	bool switch_closed;
	/** A command was rejected */
	bool command_error;
	/** Undervoltage lockout or reset */
	bool undervoltage;
	/** Thermal warning */
	bool thermal_warning;
	/** Thermal shutdown */
	bool thermal_shutdown;
	/** Overcurrent */
	bool overcurrent;
	/** Stall on bridge A */
	bool stall_a;
	/** Stall on bridge B */
	bool stall_b;
};

/**
 * @brief Read the STATUS register without clearing its latched flags.
 *
 * The driver's event handling clears the latched flags: use the event callback
 * of the stepper API so that no fault or stall is missed.
 *
 * @param dev "st,l6470-stepper-driver" device.
 * @param status Decoded register.
 *
 * @retval 0 Success
 * @retval -EIO No chip answers
 * @retval -errno Other SPI error
 */
int l6470_stepper_driver_read_status(const struct device *dev, struct l6470_status *status);

/**
 * @brief Stop the motor immediately, without deceleration (HardStop).
 *
 * The holding torque stays applied. stepper_ctrl_stop() is the decelerating
 * stop. As with it, a disabled or stopped motor is left as it is.
 *
 * @param dev "st,l6470-stepper-ctrl" device.
 *
 * @retval 0 Success
 * @retval -errno SPI error
 */
int l6470_stepper_ctrl_hard_stop(const struct device *dev);

/**
 * @}
 */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_STEPPER_STEPPER_L6470_H_ */

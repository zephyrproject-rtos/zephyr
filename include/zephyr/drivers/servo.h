/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @ingroup servo_interface
 * @brief Main header file for servo driver API.
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_SERVO_H_
#define ZEPHYR_INCLUDE_DRIVERS_SERVO_H_

#include <errno.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/sys/util_macro.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Interfaces for servo motors.
 * @defgroup servo_interface Servo
 * @ingroup io_interfaces
 * @since 4.6
 * @version 0.1.0
 *
 * A servo is a motor driven by a position, a velocity or a torque setpoint,
 * such as a PWM hobby servo, a continuous rotation servo or a smart servo.
 *
 * Units:
 * - position: millidegrees (mdeg)
 * - velocity: millidegrees per second (mdeg/s)
 * - torque: per mille of the maximum torque of the servo, signed like the
 *   velocity. Servos regulate a current or a load rather than a torque, and
 *   give them in per mille of their maximum.
 *
 * @{
 */

/**
 * @brief Control mode of a servo
 */
enum servo_mode {
	/** The setpoint is a position in mdeg */
	SERVO_MODE_POSITION,
	/** The setpoint is a velocity in mdeg/s */
	SERVO_MODE_VELOCITY,
	/** The setpoint is a torque in per mille of the maximum torque */
	SERVO_MODE_TORQUE,
	/**
	 * This and higher values are servo specific.
	 * Refer to the servo header file.
	 */
	SERVO_MODE_PRIV_START,
	/**
	 * Maximum value describing a servo mode.
	 */
	SERVO_MODE_MAX = INT8_MAX
};

/**
 * @brief Quantities a servo can measure
 */
enum servo_feedback {
	/** Measured position in mdeg, home offset included */
	SERVO_FEEDBACK_POSITION,
	/** Measured velocity in mdeg/s */
	SERVO_FEEDBACK_VELOCITY,
	/** Measured torque in per mille of the maximum torque */
	SERVO_FEEDBACK_TORQUE,
	/**
	 * This and higher values are servo specific.
	 * Refer to the servo header file.
	 */
	SERVO_FEEDBACK_PRIV_START,
	/**
	 * Maximum value describing a servo feedback.
	 */
	SERVO_FEEDBACK_MAX = INT8_MAX
};

/**
 * @name Servo status bits
 * @{
 */
/** The servo reached its position setpoint */
#define SERVO_STATUS_POSITION_REACHED BIT(0)
/** The servo is moving */
#define SERVO_STATUS_MOVING           BIT(1)
/** The supply voltage is out of the servo range */
#define SERVO_STATUS_VOLTAGE_ERROR    BIT(2)
/** The servo is overheating */
#define SERVO_STATUS_OVERHEAT         BIT(3)
/** The load exceeds the servo torque */
#define SERVO_STATUS_OVERLOAD         BIT(4)
/** The motor drive failed, such as on an overcurrent */
#define SERVO_STATUS_DRIVE_ERROR      BIT(5)
/** The position sensor of the servo failed */
#define SERVO_STATUS_SENSOR_ERROR     BIT(6)
/** The servo stopped driving its motor because of a fault */
#define SERVO_STATUS_SHUTDOWN         BIT(7)
/** These bits are servo specific. Refer to the servo header file. */
#define SERVO_STATUS_PRIV_MASK        GENMASK(31, 16)
/** @} */

/**
 * @brief Servo attributes
 */
enum servo_attr {
	/**
	 * Home offset in mdeg. A position setpoint p moves the servo to
	 * p - offset in its own range, so the offset is the setpoint that
	 * reaches the zero of that range.
	 */
	SERVO_ATTR_HOME_OFFSET,
	/** Lowest position in mdeg, home offset included. */
	SERVO_ATTR_MIN_POSITION,
	/** Highest position in mdeg, home offset included. */
	SERVO_ATTR_MAX_POSITION,
	/** Lowest velocity in mdeg/s. */
	SERVO_ATTR_MIN_VELOCITY,
	/** Highest velocity in mdeg/s. */
	SERVO_ATTR_MAX_VELOCITY,
	/**
	 * Torque limit in per mille of the maximum torque, in both directions,
	 * whatever the mode.
	 */
	SERVO_ATTR_MAX_TORQUE,
	/**
	 * Velocity in mdeg/s at which the servo moves to a position setpoint,
	 * within the velocity limits. 0 moves it as fast as it can.
	 */
	SERVO_ATTR_PROFILE_VELOCITY,
	/**
	 * Acceleration in mdeg/s^2 with which the servo reaches its setpoint.
	 * 0 applies no ramp.
	 */
	SERVO_ATTR_PROFILE_ACCELERATION,
	/**
	 * This and higher values are servo specific.
	 * Refer to the servo header file.
	 */
	SERVO_ATTR_PRIV_START,
	/**
	 * Maximum value describing a servo attribute type.
	 */
	SERVO_ATTR_MAX = INT8_MAX
};

/**
 * @def_driverbackendgroup{Servo,servo_interface}
 * @{
 */

/**
 * @brief Callback API to enable a servo.
 * See servo_enable() for argument description.
 */
typedef int (*servo_enable_t)(const struct device *dev);

/**
 * @brief Callback API to disable a servo.
 * See servo_disable() for argument description.
 */
typedef int (*servo_disable_t)(const struct device *dev);

/**
 * @brief Callback API to set the control mode.
 * See servo_set_mode() for argument description.
 */
typedef int (*servo_set_mode_t)(const struct device *dev, enum servo_mode mode);

/**
 * @brief Callback API to get the control mode.
 * See servo_get_mode() for argument description.
 */
typedef int (*servo_get_mode_t)(const struct device *dev, enum servo_mode *mode);

/**
 * @brief Callback API to set the setpoint.
 * See servo_set_setpoint() for argument description.
 */
typedef int (*servo_set_setpoint_t)(const struct device *dev, enum servo_mode mode, int32_t value);

/**
 * @brief Callback API to get a measurement.
 * See servo_get_feedback() for argument description.
 */
typedef int (*servo_get_feedback_t)(const struct device *dev, enum servo_feedback feedback,
				    int32_t *value);

/**
 * @brief Callback API to get the status.
 * See servo_get_status() for argument description.
 */
typedef int (*servo_get_status_t)(const struct device *dev, uint32_t *status);

/**
 * @brief Callback API to set an attribute.
 * See servo_attr_set() for argument description.
 */
typedef int (*servo_attr_set_t)(const struct device *dev, enum servo_attr attr, int32_t value);

/**
 * @brief Callback API to get an attribute.
 * See servo_attr_get() for argument description.
 */
typedef int (*servo_attr_get_t)(const struct device *dev, enum servo_attr attr, int32_t *value);

/**
 * @driver_ops{Servo}
 */
__subsystem struct servo_driver_api {
	/**
	 * @driver_ops_mandatory @copybrief servo_enable
	 */
	servo_enable_t enable;
	/**
	 * @driver_ops_mandatory @copybrief servo_disable
	 */
	servo_disable_t disable;
	/**
	 * @driver_ops_mandatory @copybrief servo_set_mode
	 */
	servo_set_mode_t set_mode;
	/**
	 * @driver_ops_mandatory @copybrief servo_get_mode
	 */
	servo_get_mode_t get_mode;
	/**
	 * @driver_ops_mandatory @copybrief servo_set_setpoint
	 */
	servo_set_setpoint_t set_setpoint;
	/**
	 * @driver_ops_optional @copybrief servo_get_feedback
	 */
	servo_get_feedback_t get_feedback;
	/**
	 * @driver_ops_optional @copybrief servo_get_status
	 */
	servo_get_status_t get_status;
	/**
	 * @driver_ops_optional @copybrief servo_attr_set
	 */
	servo_attr_set_t attr_set;
	/**
	 * @driver_ops_optional @copybrief servo_attr_get
	 */
	servo_attr_get_t attr_get;
};

/** @} */

/**
 * @brief Enable a servo.
 *
 * The servo applies its setpoint and holds it. A servo without a setpoint
 * stays idle until it is given one.
 *
 * @param dev Servo device.
 *
 * @retval 0 Success.
 * @retval <0 Negative errno code on failure.
 */
__syscall int servo_enable(const struct device *dev);

static inline int z_impl_servo_enable(const struct device *dev)
{
	return DEVICE_API_GET(servo, dev)->enable(dev);
}

/**
 * @brief Disable a servo.
 *
 * The servo stops driving its motor and can be moved by hand.
 *
 * @param dev Servo device.
 *
 * @retval 0 Success.
 * @retval <0 Negative errno code on failure.
 */
__syscall int servo_disable(const struct device *dev);

static inline int z_impl_servo_disable(const struct device *dev)
{
	return DEVICE_API_GET(servo, dev)->disable(dev);
}

/**
 * @brief Set the control mode of a servo.
 *
 * The mode is never changed by a setpoint function. A servo with a single
 * mode accepts that mode only.
 *
 * @param dev Servo device.
 * @param mode Control mode.
 *
 * @retval 0 Success.
 * @retval -ENOTSUP The servo does not support @p mode.
 * @retval <0 Other negative errno code on failure.
 */
__syscall int servo_set_mode(const struct device *dev, enum servo_mode mode);

static inline int z_impl_servo_set_mode(const struct device *dev, enum servo_mode mode)
{
	return DEVICE_API_GET(servo, dev)->set_mode(dev, mode);
}

/**
 * @brief Get the control mode of a servo.
 *
 * @param dev Servo device.
 * @param[out] mode Control mode.
 *
 * @retval 0 Success.
 * @retval <0 Negative errno code on failure.
 */
__syscall int servo_get_mode(const struct device *dev, enum servo_mode *mode);

static inline int z_impl_servo_get_mode(const struct device *dev, enum servo_mode *mode)
{
	return DEVICE_API_GET(servo, dev)->get_mode(dev, mode);
}

/**
 * @brief Set the setpoint of a servo.
 *
 * @p mode gives the meaning of @p value and must be the current mode of the
 * servo. A setpoint given while the servo is disabled is applied when it is
 * enabled.
 *
 * @param dev Servo device.
 * @param mode Mode the setpoint applies to.
 * @param value Setpoint, in the unit of @p mode.
 *
 * @retval 0 Success.
 * @retval -EINVAL @p value is out of the servo range.
 * @retval -EPERM The servo is not in @p mode.
 * @retval <0 Other negative errno code on failure.
 */
__syscall int servo_set_setpoint(const struct device *dev, enum servo_mode mode, int32_t value);

static inline int z_impl_servo_set_setpoint(const struct device *dev, enum servo_mode mode,
					    int32_t value)
{
	return DEVICE_API_GET(servo, dev)->set_setpoint(dev, mode, value);
}

/**
 * @brief Set the position setpoint of a servo.
 *
 * Same as servo_set_setpoint() with @ref SERVO_MODE_POSITION.
 *
 * @param dev Servo device.
 * @param position Position in mdeg.
 *
 * @retval 0 Success.
 * @retval -EINVAL @p position is out of the servo range.
 * @retval -EPERM The servo is not in @ref SERVO_MODE_POSITION.
 * @retval <0 Other negative errno code on failure.
 */
static inline int servo_set_position(const struct device *dev, int32_t position)
{
	return servo_set_setpoint(dev, SERVO_MODE_POSITION, position);
}

/**
 * @brief Set the velocity setpoint of a servo.
 *
 * Same as servo_set_setpoint() with @ref SERVO_MODE_VELOCITY.
 *
 * @param dev Servo device.
 * @param velocity Velocity in mdeg/s.
 *
 * @retval 0 Success.
 * @retval -EINVAL @p velocity is out of the servo range.
 * @retval -EPERM The servo is not in @ref SERVO_MODE_VELOCITY.
 * @retval <0 Other negative errno code on failure.
 */
static inline int servo_set_velocity(const struct device *dev, int32_t velocity)
{
	return servo_set_setpoint(dev, SERVO_MODE_VELOCITY, velocity);
}

/**
 * @brief Set the torque setpoint of a servo.
 *
 * Same as servo_set_setpoint() with @ref SERVO_MODE_TORQUE.
 *
 * @param dev Servo device.
 * @param torque Torque in per mille of the maximum torque.
 *
 * @retval 0 Success.
 * @retval -EINVAL @p torque is out of the servo range.
 * @retval -EPERM The servo is not in @ref SERVO_MODE_TORQUE.
 * @retval <0 Other negative errno code on failure.
 */
static inline int servo_set_torque(const struct device *dev, int32_t torque)
{
	return servo_set_setpoint(dev, SERVO_MODE_TORQUE, torque);
}

/**
 * @brief Get a measurement of a servo.
 *
 * The value is measured by the servo, whatever its mode: a servo in position
 * mode may give its velocity.
 *
 * @param dev Servo device.
 * @param feedback Quantity to measure.
 * @param[out] value Measurement, in the unit of @p feedback.
 *
 * @retval 0 Success.
 * @retval -ENOTSUP The servo does not measure @p feedback.
 * @retval -ENOSYS The servo has no feedback, such as a PWM servo.
 * @retval <0 Other negative errno code on failure.
 */
__syscall int servo_get_feedback(const struct device *dev, enum servo_feedback feedback,
				 int32_t *value);

static inline int z_impl_servo_get_feedback(const struct device *dev, enum servo_feedback feedback,
					    int32_t *value)
{
	const struct servo_driver_api *api = DEVICE_API_GET(servo, dev);

	if (api->get_feedback == NULL) {
		return -ENOSYS;
	}

	return api->get_feedback(dev, feedback, value);
}

/**
 * @brief Get the measured position of a servo.
 *
 * Same as servo_get_feedback() with @ref SERVO_FEEDBACK_POSITION.
 *
 * @param dev Servo device.
 * @param[out] position Position in mdeg, home offset included.
 *
 * @retval 0 Success.
 * @retval -ENOTSUP The servo does not measure its position.
 * @retval -ENOSYS The servo has no feedback.
 * @retval <0 Other negative errno code on failure.
 */
static inline int servo_get_position(const struct device *dev, int32_t *position)
{
	return servo_get_feedback(dev, SERVO_FEEDBACK_POSITION, position);
}

/**
 * @brief Get the measured velocity of a servo.
 *
 * Same as servo_get_feedback() with @ref SERVO_FEEDBACK_VELOCITY.
 *
 * @param dev Servo device.
 * @param[out] velocity Velocity in mdeg/s.
 *
 * @retval 0 Success.
 * @retval -ENOTSUP The servo does not measure its velocity.
 * @retval -ENOSYS The servo has no feedback.
 * @retval <0 Other negative errno code on failure.
 */
static inline int servo_get_velocity(const struct device *dev, int32_t *velocity)
{
	return servo_get_feedback(dev, SERVO_FEEDBACK_VELOCITY, velocity);
}

/**
 * @brief Get the measured torque of a servo.
 *
 * Same as servo_get_feedback() with @ref SERVO_FEEDBACK_TORQUE.
 *
 * @param dev Servo device.
 * @param[out] torque Torque in per mille of the maximum torque.
 *
 * @retval 0 Success.
 * @retval -ENOTSUP The servo does not measure its torque.
 * @retval -ENOSYS The servo has no feedback.
 * @retval <0 Other negative errno code on failure.
 */
static inline int servo_get_torque(const struct device *dev, int32_t *torque)
{
	return servo_get_feedback(dev, SERVO_FEEDBACK_TORQUE, torque);
}

/**
 * @brief Get the status of a servo.
 *
 * @param dev Servo device.
 * @param[out] status Status, a mask of SERVO_STATUS_* bits. A bit the servo
 *             does not report stays cleared.
 *
 * @retval 0 Success.
 * @retval -ENOSYS The servo reports no status, such as a PWM servo.
 * @retval <0 Other negative errno code on failure.
 */
__syscall int servo_get_status(const struct device *dev, uint32_t *status);

static inline int z_impl_servo_get_status(const struct device *dev, uint32_t *status)
{
	const struct servo_driver_api *api = DEVICE_API_GET(servo, dev);

	if (api->get_status == NULL) {
		return -ENOSYS;
	}

	return api->get_status(dev, status);
}

/**
 * @brief Set an attribute of a servo.
 *
 * The new value applies to the next setpoint.
 *
 * @param dev Servo device.
 * @param attr Attribute.
 * @param value Attribute value, in the unit of @p attr.
 *
 * @retval 0 Success.
 * @retval -EINVAL @p value is out of the attribute range.
 * @retval -ENOTSUP The servo does not support @p attr.
 * @retval -ENOSYS The driver does not implement this function.
 * @retval <0 Other negative errno code on failure.
 */
__syscall int servo_attr_set(const struct device *dev, enum servo_attr attr, int32_t value);

static inline int z_impl_servo_attr_set(const struct device *dev, enum servo_attr attr,
					int32_t value)
{
	const struct servo_driver_api *api = DEVICE_API_GET(servo, dev);

	if (api->attr_set == NULL) {
		return -ENOSYS;
	}

	return api->attr_set(dev, attr, value);
}

/**
 * @brief Get an attribute of a servo.
 *
 * @param dev Servo device.
 * @param attr Attribute.
 * @param[out] value Attribute value, in the unit of @p attr.
 *
 * @retval 0 Success.
 * @retval -ENOTSUP The servo does not support @p attr.
 * @retval -ENOSYS The driver does not implement this function.
 * @retval <0 Other negative errno code on failure.
 */
__syscall int servo_attr_get(const struct device *dev, enum servo_attr attr, int32_t *value);

static inline int z_impl_servo_attr_get(const struct device *dev, enum servo_attr attr,
					int32_t *value)
{
	const struct servo_driver_api *api = DEVICE_API_GET(servo, dev);

	if (api->attr_get == NULL) {
		return -ENOSYS;
	}

	return api->attr_get(dev, attr, value);
}

/** @} */

#ifdef __cplusplus
}
#endif

#include <zephyr/syscalls/servo.h>

#endif /* ZEPHYR_INCLUDE_DRIVERS_SERVO_H_ */

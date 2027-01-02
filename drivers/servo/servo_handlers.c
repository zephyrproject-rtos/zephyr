/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/servo.h>
#include <zephyr/internal/syscall_handler.h>

static inline int z_vrfy_servo_enable(const struct device *dev)
{
	K_OOPS(K_SYSCALL_DRIVER_SERVO(dev, enable));
	return z_impl_servo_enable(dev);
}
#include <zephyr/syscalls/servo_enable_mrsh.c>

static inline int z_vrfy_servo_disable(const struct device *dev)
{
	K_OOPS(K_SYSCALL_DRIVER_SERVO(dev, disable));
	return z_impl_servo_disable(dev);
}
#include <zephyr/syscalls/servo_disable_mrsh.c>

static inline int z_vrfy_servo_set_mode(const struct device *dev, enum servo_mode mode)
{
	K_OOPS(K_SYSCALL_DRIVER_SERVO(dev, set_mode));
	return z_impl_servo_set_mode(dev, mode);
}
#include <zephyr/syscalls/servo_set_mode_mrsh.c>

static inline int z_vrfy_servo_get_mode(const struct device *dev, enum servo_mode *mode)
{
	K_OOPS(K_SYSCALL_DRIVER_SERVO(dev, get_mode));
	K_OOPS(K_SYSCALL_MEMORY_WRITE(mode, sizeof(*mode)));
	return z_impl_servo_get_mode(dev, mode);
}
#include <zephyr/syscalls/servo_get_mode_mrsh.c>

static inline int z_vrfy_servo_set_setpoint(const struct device *dev, enum servo_mode mode,
					    int32_t value)
{
	K_OOPS(K_SYSCALL_DRIVER_SERVO(dev, set_setpoint));
	return z_impl_servo_set_setpoint(dev, mode, value);
}
#include <zephyr/syscalls/servo_set_setpoint_mrsh.c>

static inline int z_vrfy_servo_get_feedback(const struct device *dev, enum servo_feedback feedback,
					    int32_t *value)
{
	K_OOPS(K_SYSCALL_OBJ(dev, K_OBJ_DRIVER_SERVO));
	K_OOPS(K_SYSCALL_MEMORY_WRITE(value, sizeof(*value)));
	return z_impl_servo_get_feedback(dev, feedback, value);
}
#include <zephyr/syscalls/servo_get_feedback_mrsh.c>

static inline int z_vrfy_servo_get_status(const struct device *dev, uint32_t *status)
{
	K_OOPS(K_SYSCALL_OBJ(dev, K_OBJ_DRIVER_SERVO));
	K_OOPS(K_SYSCALL_MEMORY_WRITE(status, sizeof(*status)));
	return z_impl_servo_get_status(dev, status);
}
#include <zephyr/syscalls/servo_get_status_mrsh.c>

static inline int z_vrfy_servo_attr_set(const struct device *dev, enum servo_attr attr,
					int32_t value)
{
	K_OOPS(K_SYSCALL_OBJ(dev, K_OBJ_DRIVER_SERVO));
	return z_impl_servo_attr_set(dev, attr, value);
}
#include <zephyr/syscalls/servo_attr_set_mrsh.c>

static inline int z_vrfy_servo_attr_get(const struct device *dev, enum servo_attr attr,
					int32_t *value)
{
	K_OOPS(K_SYSCALL_OBJ(dev, K_OBJ_DRIVER_SERVO));
	K_OOPS(K_SYSCALL_MEMORY_WRITE(value, sizeof(*value)));
	return z_impl_servo_attr_get(dev, attr, value);
}
#include <zephyr/syscalls/servo_attr_get_mrsh.c>

/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/pwm.h>
#include <zephyr/drivers/pwm/pwm_fake.h>
#include <zephyr/drivers/servo.h>
#include <zephyr/fff.h>
#include <zephyr/pm/device.h>
#include <zephyr/ztest.h>

DEFINE_FFF_GLOBALS;

static const struct device *const positional = DEVICE_DT_GET(DT_NODELABEL(positional_servo));
static const struct device *const continuous = DEVICE_DT_GET(DT_NODELABEL(continuous_servo));
static const struct device *const inverted = DEVICE_DT_GET(DT_NODELABEL(inverted_servo));

/* The fake PWM runs at 1 GHz: one cycle is one nanosecond. */
static uint32_t last_pulse(uint32_t channel)
{
	zassert_true(fake_pwm_set_cycles_fake.call_count > 0, "PWM not set");
	zassert_equal(fake_pwm_set_cycles_fake.arg1_val, channel);

	return fake_pwm_set_cycles_fake.arg3_val;
}

static void servo_pwm_before(void *fixture)
{
	ARG_UNUSED(fixture);

	zassert_ok(servo_disable(positional));
	zassert_ok(servo_disable(continuous));
	zassert_ok(servo_disable(inverted));
	zassert_ok(servo_attr_set(positional, SERVO_ATTR_HOME_OFFSET, 0));
	RESET_FAKE(fake_pwm_set_cycles);
}

ZTEST(servo_pwm, test_position_maps_to_pulse)
{
	zassert_ok(servo_enable(positional));

	zassert_ok(servo_set_position(positional, -90000));
	zassert_equal(last_pulse(0), PWM_USEC(500));

	zassert_ok(servo_set_position(positional, 0));
	zassert_equal(last_pulse(0), PWM_USEC(1500));

	zassert_ok(servo_set_position(positional, 45000));
	zassert_equal(last_pulse(0), PWM_USEC(2000));

	zassert_ok(servo_set_position(positional, 90000));
	zassert_equal(last_pulse(0), PWM_USEC(2500));
}

ZTEST(servo_pwm, test_position_out_of_range)
{
	zassert_ok(servo_enable(positional));
	RESET_FAKE(fake_pwm_set_cycles);

	zassert_equal(servo_set_position(positional, -90001), -EINVAL);
	zassert_equal(servo_set_position(positional, 90001), -EINVAL);
	zassert_equal(fake_pwm_set_cycles_fake.call_count, 0);
}

ZTEST(servo_pwm, test_setpoint_applied_on_enable)
{
	zassert_ok(servo_set_position(positional, 0));
	zassert_equal(fake_pwm_set_cycles_fake.call_count, 0);

	zassert_ok(servo_enable(positional));
	zassert_equal(last_pulse(0), PWM_USEC(1500));
}

ZTEST(servo_pwm, test_disable_stops_pulse)
{
	zassert_ok(servo_set_position(positional, 0));
	zassert_ok(servo_enable(positional));

	zassert_ok(servo_disable(positional));
	zassert_equal(last_pulse(0), 0);
}

ZTEST(servo_pwm, test_fixed_mode)
{
	zassert_ok(servo_set_mode(positional, SERVO_MODE_POSITION));
	zassert_equal(servo_set_mode(positional, SERVO_MODE_VELOCITY), -ENOTSUP);
	zassert_equal(servo_set_velocity(positional, 0), -EPERM);
	zassert_equal(servo_set_mode(positional, SERVO_MODE_TORQUE), -ENOTSUP);
	zassert_equal(servo_set_torque(positional, 0), -EPERM);

	zassert_ok(servo_set_mode(continuous, SERVO_MODE_VELOCITY));
	zassert_equal(servo_set_mode(continuous, SERVO_MODE_POSITION), -ENOTSUP);
	zassert_equal(servo_set_position(continuous, 0), -EPERM);
	zassert_equal(servo_set_mode(continuous, SERVO_MODE_TORQUE), -ENOTSUP);
	zassert_equal(servo_set_torque(continuous, 0), -EPERM);
}

ZTEST(servo_pwm, test_velocity_maps_to_pulse)
{
	zassert_ok(servo_set_velocity(continuous, 0));
	zassert_ok(servo_enable(continuous));
	zassert_equal(last_pulse(1), PWM_USEC(1375));

	zassert_ok(servo_set_velocity(continuous, -300000));
	zassert_equal(last_pulse(1), PWM_USEC(1000));

	zassert_ok(servo_set_velocity(continuous, 100000));
	zassert_equal(last_pulse(1), PWM_USEC(1500));

	zassert_ok(servo_set_velocity(continuous, 500000));
	zassert_equal(last_pulse(1), PWM_USEC(2000));

	zassert_equal(servo_set_velocity(continuous, -300001), -EINVAL);
	zassert_equal(servo_set_velocity(continuous, 500001), -EINVAL);
}

ZTEST(servo_pwm, test_home_offset)
{
	int32_t offset;

	zassert_ok(servo_attr_set(positional, SERVO_ATTR_HOME_OFFSET, 10000));
	zassert_ok(servo_attr_get(positional, SERVO_ATTR_HOME_OFFSET, &offset));
	zassert_equal(offset, 10000);

	zassert_ok(servo_enable(positional));

	zassert_ok(servo_set_position(positional, 10000));
	zassert_equal(last_pulse(0), PWM_USEC(1500));

	zassert_ok(servo_set_position(positional, -80000));
	zassert_equal(last_pulse(0), PWM_USEC(500));

	zassert_ok(servo_set_position(positional, 100000));
	zassert_equal(last_pulse(0), PWM_USEC(2500));

	RESET_FAKE(fake_pwm_set_cycles);
	zassert_equal(servo_set_position(positional, -80001), -EINVAL);
	zassert_equal(servo_set_position(positional, 100001), -EINVAL);
	zassert_equal(fake_pwm_set_cycles_fake.call_count, 0);
}

ZTEST(servo_pwm, test_home_offset_not_supported)
{
	int32_t offset;

	zassert_equal(servo_attr_set(continuous, SERVO_ATTR_HOME_OFFSET, 0), -ENOTSUP);
	zassert_equal(servo_attr_get(continuous, SERVO_ATTR_HOME_OFFSET, &offset), -ENOTSUP);
}

ZTEST(servo_pwm, test_inverted_direction)
{
	zassert_ok(servo_enable(inverted));

	zassert_ok(servo_set_position(inverted, -90000));
	zassert_equal(last_pulse(2), PWM_USEC(2500));

	zassert_ok(servo_set_position(inverted, 45000));
	zassert_equal(last_pulse(2), PWM_USEC(1000));

	zassert_ok(servo_set_position(inverted, 90000));
	zassert_equal(last_pulse(2), PWM_USEC(500));

	zassert_equal(servo_set_position(inverted, 90001), -EINVAL);
}

ZTEST(servo_pwm, test_get_mode)
{
	enum servo_mode mode;

	zassert_ok(servo_get_mode(positional, &mode));
	zassert_equal(mode, SERVO_MODE_POSITION);

	zassert_ok(servo_get_mode(continuous, &mode));
	zassert_equal(mode, SERVO_MODE_VELOCITY);
}

ZTEST(servo_pwm, test_limits)
{
	int32_t value;

	zassert_ok(servo_attr_get(positional, SERVO_ATTR_MIN_POSITION, &value));
	zassert_equal(value, -90000);
	zassert_ok(servo_attr_get(positional, SERVO_ATTR_MAX_POSITION, &value));
	zassert_equal(value, 90000);

	zassert_ok(servo_attr_set(positional, SERVO_ATTR_HOME_OFFSET, 10000));
	zassert_ok(servo_attr_get(positional, SERVO_ATTR_MIN_POSITION, &value));
	zassert_equal(value, -80000);
	zassert_ok(servo_attr_get(positional, SERVO_ATTR_MAX_POSITION, &value));
	zassert_equal(value, 100000);

	zassert_ok(servo_attr_get(continuous, SERVO_ATTR_MIN_VELOCITY, &value));
	zassert_equal(value, -300000);
	zassert_ok(servo_attr_get(continuous, SERVO_ATTR_MAX_VELOCITY, &value));
	zassert_equal(value, 500000);

	zassert_equal(servo_attr_get(positional, SERVO_ATTR_MAX_VELOCITY, &value), -ENOTSUP);
	zassert_equal(servo_attr_get(continuous, SERVO_ATTR_MIN_POSITION, &value), -ENOTSUP);

	zassert_equal(servo_attr_set(positional, SERVO_ATTR_MIN_POSITION, 0), -ENOTSUP);
	zassert_equal(servo_attr_set(continuous, SERVO_ATTR_MAX_VELOCITY, 0), -ENOTSUP);

	/* The limits must stay within the int32_t setpoints. */
	zassert_equal(servo_attr_set(positional, SERVO_ATTR_HOME_OFFSET, INT32_MAX), -EINVAL);
	zassert_equal(servo_attr_set(positional, SERVO_ATTR_HOME_OFFSET, INT32_MIN), -EINVAL);
	zassert_ok(servo_attr_set(positional, SERVO_ATTR_HOME_OFFSET, INT32_MAX - 90000));
	zassert_ok(servo_attr_get(positional, SERVO_ATTR_MAX_POSITION, &value));
	zassert_equal(value, INT32_MAX);

	/* A PWM servo has no torque limit. */
	zassert_equal(servo_attr_get(positional, SERVO_ATTR_MAX_TORQUE, &value), -ENOTSUP);
	zassert_equal(servo_attr_set(continuous, SERVO_ATTR_MAX_TORQUE, 500), -ENOTSUP);
}

ZTEST(servo_pwm, test_no_profile)
{
	int32_t value;

	zassert_equal(servo_attr_set(positional, SERVO_ATTR_PROFILE_VELOCITY, 60000), -ENOTSUP);
	zassert_equal(servo_attr_get(positional, SERVO_ATTR_PROFILE_VELOCITY, &value), -ENOTSUP);
	zassert_equal(servo_attr_set(continuous, SERVO_ATTR_PROFILE_ACCELERATION, 0), -ENOTSUP);
	zassert_equal(servo_attr_get(continuous, SERVO_ATTR_PROFILE_ACCELERATION, &value),
		      -ENOTSUP);
}

ZTEST(servo_pwm, test_no_feedback)
{
	int32_t value;

	zassert_equal(servo_get_feedback(positional, SERVO_FEEDBACK_POSITION, &value), -ENOSYS);
	zassert_equal(servo_get_position(positional, &value), -ENOSYS);
	zassert_equal(servo_get_velocity(continuous, &value), -ENOSYS);
	zassert_equal(servo_get_torque(continuous, &value), -ENOSYS);
}

ZTEST(servo_pwm, test_no_status)
{
	uint32_t status;

	zassert_equal(servo_get_status(positional, &status), -ENOSYS);
	zassert_equal(servo_get_status(continuous, &status), -ENOSYS);
}

ZTEST(servo_pwm, test_pm_suspend_resume)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_PM_DEVICE);

	zassert_ok(servo_set_position(positional, 0));
	zassert_ok(servo_enable(positional));

	zassert_ok(pm_device_action_run(positional, PM_DEVICE_ACTION_SUSPEND));
	zassert_equal(last_pulse(0), 0);

	zassert_ok(pm_device_action_run(positional, PM_DEVICE_ACTION_RESUME));
	zassert_equal(last_pulse(0), PWM_USEC(1500));

	/* A disabled servo stays off on resume. */
	zassert_ok(servo_disable(positional));
	RESET_FAKE(fake_pwm_set_cycles);
	zassert_ok(pm_device_action_run(positional, PM_DEVICE_ACTION_SUSPEND));
	zassert_ok(pm_device_action_run(positional, PM_DEVICE_ACTION_RESUME));
	zassert_equal(fake_pwm_set_cycles_fake.call_count, 0);
}

ZTEST_USER(servo_pwm, test_user_calls)
{
	enum servo_mode mode;
	uint32_t status;
	int32_t offset;
	int32_t value;

	if (IS_ENABLED(CONFIG_USERSPACE)) {
		zassert_true(k_is_user_context());
	}

	zassert_ok(servo_set_mode(positional, SERVO_MODE_POSITION));
	zassert_equal(servo_set_mode(positional, SERVO_MODE_VELOCITY), -ENOTSUP);
	zassert_equal(servo_set_velocity(positional, 0), -EPERM);
	zassert_ok(servo_set_position(positional, 0));
	zassert_ok(servo_get_mode(positional, &mode));
	zassert_equal(mode, SERVO_MODE_POSITION);
	zassert_equal(servo_get_position(positional, &value), -ENOSYS);
	zassert_equal(servo_get_status(positional, &status), -ENOSYS);

	zassert_ok(servo_attr_set(positional, SERVO_ATTR_HOME_OFFSET, 5000));
	zassert_ok(servo_attr_get(positional, SERVO_ATTR_HOME_OFFSET, &offset));
	zassert_equal(offset, 5000);
}

static void *servo_pwm_setup(void)
{
	k_object_access_all_grant(positional);
	k_object_access_all_grant(continuous);
	k_object_access_all_grant(inverted);

	return NULL;
}

ZTEST_SUITE(servo_pwm, NULL, servo_pwm_setup, servo_pwm_before, NULL, NULL);

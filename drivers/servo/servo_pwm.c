/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT pwm_servo

#include <zephyr/device.h>
#include <zephyr/drivers/pwm.h>
#include <zephyr/drivers/servo.h>
#include <zephyr/logging/log.h>
#include <zephyr/pm/device.h>

LOG_MODULE_REGISTER(servo_pwm, CONFIG_SERVO_LOG_LEVEL);

struct servo_pwm_config {
	struct pwm_dt_spec pwm;
	uint32_t min_pulse;
	uint32_t pulse_span;
	int32_t min_value;
	uint32_t value_span;
	enum servo_mode mode;
	bool inverted;
};

struct servo_pwm_data {
	/* Pulse of the last setpoint, 0 (no output) until one is given. */
	uint32_t pulse;
	int32_t home_offset;
	bool enabled;
};

static int servo_pwm_apply(const struct device *dev, uint32_t pulse)
{
	const struct servo_pwm_config *config = dev->config;
	struct servo_pwm_data *data = dev->data;

	if (data->enabled) {
		int ret = pwm_set_pulse_dt(&config->pwm, pulse);

		if (ret < 0) {
			return ret;
		}
	}

	data->pulse = pulse;

	return 0;
}

static int servo_pwm_enable(const struct device *dev)
{
	const struct servo_pwm_config *config = dev->config;
	struct servo_pwm_data *data = dev->data;
	int ret;

	ret = pwm_set_pulse_dt(&config->pwm, data->pulse);
	if (ret < 0) {
		return ret;
	}

	data->enabled = true;

	return 0;
}

static int servo_pwm_disable(const struct device *dev)
{
	const struct servo_pwm_config *config = dev->config;
	struct servo_pwm_data *data = dev->data;
	int ret;

	ret = pwm_set_pulse_dt(&config->pwm, 0);
	if (ret < 0) {
		return ret;
	}

	data->enabled = false;

	return 0;
}

static int servo_pwm_set_mode(const struct device *dev, enum servo_mode mode)
{
	const struct servo_pwm_config *config = dev->config;

	return (mode == config->mode) ? 0 : -ENOTSUP;
}

static int servo_pwm_get_mode(const struct device *dev, enum servo_mode *mode)
{
	const struct servo_pwm_config *config = dev->config;

	*mode = config->mode;

	return 0;
}

static int servo_pwm_attr_set(const struct device *dev, enum servo_attr attr, int32_t value)
{
	const struct servo_pwm_config *config = dev->config;
	struct servo_pwm_data *data = dev->data;
	int64_t min;

	if ((attr != SERVO_ATTR_HOME_OFFSET) || (config->mode != SERVO_MODE_POSITION)) {
		return -ENOTSUP;
	}

	min = (int64_t)config->min_value + value;

	/* Keep the position limits within the int32_t setpoints. */
	if ((min < INT32_MIN) || ((min + config->value_span) > INT32_MAX)) {
		return -EINVAL;
	}

	data->home_offset = value;

	return 0;
}

static int servo_pwm_attr_get(const struct device *dev, enum servo_attr attr, int32_t *value)
{
	const struct servo_pwm_config *config = dev->config;
	struct servo_pwm_data *data = dev->data;
	int ret = 0;

	if (config->mode == SERVO_MODE_POSITION) {
		switch (attr) {
		case SERVO_ATTR_HOME_OFFSET:
			*value = data->home_offset;
			break;
		case SERVO_ATTR_MIN_POSITION:
			*value = config->min_value + data->home_offset;
			break;
		case SERVO_ATTR_MAX_POSITION:
			*value = config->min_value + data->home_offset + config->value_span;
			break;
		default:
			ret = -ENOTSUP;
			break;
		}
	} else {
		switch (attr) {
		case SERVO_ATTR_MIN_VELOCITY:
			*value = config->min_value;
			break;
		case SERVO_ATTR_MAX_VELOCITY:
			*value = config->min_value + config->value_span;
			break;
		default:
			ret = -ENOTSUP;
			break;
		}
	}

	return ret;
}

static int servo_pwm_value_to_pulse(const struct servo_pwm_config *config, int64_t value,
				    uint32_t *pulse)
{
	/* A value below min_value wraps around to a huge offset. */
	uint64_t offset = value - config->min_value;

	if (offset > config->value_span) {
		return -EINVAL;
	}

	if (config->inverted) {
		offset = config->value_span - offset;
	}

	*pulse = config->min_pulse + (offset * config->pulse_span) / config->value_span;

	return 0;
}

static int servo_pwm_set_setpoint(const struct device *dev, enum servo_mode mode, int32_t value)
{
	const struct servo_pwm_config *config = dev->config;
	struct servo_pwm_data *data = dev->data;
	int64_t range_value;
	uint32_t pulse;
	int ret;

	if (mode != config->mode) {
		return -EPERM;
	}

	range_value = value;
	if (mode == SERVO_MODE_POSITION) {
		range_value -= data->home_offset;
	}

	ret = servo_pwm_value_to_pulse(config, range_value, &pulse);
	if (ret < 0) {
		return ret;
	}

	return servo_pwm_apply(dev, pulse);
}

static int servo_pwm_init(const struct device *dev)
{
	const struct servo_pwm_config *config = dev->config;
	struct servo_pwm_data *data = dev->data;
	int ret;

	if (!pwm_is_ready_dt(&config->pwm)) {
		LOG_ERR("PWM device %s not ready", config->pwm.dev->name);
		return -ENODEV;
	}

	if (config->mode == SERVO_MODE_VELOCITY) {
		/* The velocity range includes zero: start with the stop pulse. */
		(void)servo_pwm_value_to_pulse(config, 0, &data->pulse);
	}

	ret = pwm_set_pulse_dt(&config->pwm, 0);
	if (ret < 0) {
		LOG_ERR("Failed to stop PWM output (%d)", ret);
	}

	return ret;
}

#ifdef CONFIG_PM_DEVICE
static int servo_pwm_pm_action(const struct device *dev, enum pm_device_action action)
{
	const struct servo_pwm_config *config = dev->config;
	struct servo_pwm_data *data = dev->data;

	switch (action) {
	case PM_DEVICE_ACTION_SUSPEND:
		/* Stop the pulse; the setpoint is kept for the resume. */
		return data->enabled ? pwm_set_pulse_dt(&config->pwm, 0) : 0;
	case PM_DEVICE_ACTION_RESUME:
		return data->enabled ? pwm_set_pulse_dt(&config->pwm, data->pulse) : 0;
	default:
		return -ENOTSUP;
	}
}
#endif /* CONFIG_PM_DEVICE */

static DEVICE_API(servo, servo_pwm_api) = {
	.enable = servo_pwm_enable,
	.disable = servo_pwm_disable,
	.set_mode = servo_pwm_set_mode,
	.get_mode = servo_pwm_get_mode,
	.set_setpoint = servo_pwm_set_setpoint,
	.attr_set = servo_pwm_attr_set,
	.attr_get = servo_pwm_attr_get,
};

#define SERVO_PWM_IS_CONTINUOUS(inst) DT_INST_NODE_HAS_PROP(inst, velocity_range)

#define SERVO_PWM_RANGE(inst)                                                                      \
	COND_CODE_1(SERVO_PWM_IS_CONTINUOUS(inst), (velocity_range), (position_range))

#define SERVO_PWM_DEFINE(inst)                                                                     \
	BUILD_ASSERT(DT_INST_NODE_HAS_PROP(inst, position_range) !=                                \
			     DT_INST_NODE_HAS_PROP(inst, velocity_range),                          \
		     "exactly one of position-range and velocity-range must be set");              \
	BUILD_ASSERT(DT_INST_PROP_BY_IDX(inst, pulse_range, 0) > 0,                                \
		     "pulse-range must not start at zero");                                        \
	BUILD_ASSERT(DT_INST_PROP_BY_IDX(inst, pulse_range, 0) <                                   \
			     DT_INST_PROP_BY_IDX(inst, pulse_range, 1),                            \
		     "pulse-range must be increasing");                                            \
	BUILD_ASSERT(DT_INST_PROP_BY_IDX(inst, pulse_range, 1) <= DT_INST_PWMS_PERIOD(inst),       \
		     "pulse-range must not exceed the PWM period");                                \
	BUILD_ASSERT(DT_INST_PROP_BY_IDX(inst, SERVO_PWM_RANGE(inst), 0) <                         \
			     DT_INST_PROP_BY_IDX(inst, SERVO_PWM_RANGE(inst), 1),                  \
		     "position-range and velocity-range must be increasing");                      \
	BUILD_ASSERT(!SERVO_PWM_IS_CONTINUOUS(inst) ||                                             \
			     ((DT_INST_PROP_BY_IDX(inst, SERVO_PWM_RANGE(inst), 0) <= 0) &&        \
			      (DT_INST_PROP_BY_IDX(inst, SERVO_PWM_RANGE(inst), 1) >= 0)),         \
		     "velocity-range must include zero");                                          \
                                                                                                   \
	static const struct servo_pwm_config servo_pwm_config_##inst = {                           \
		.pwm = PWM_DT_SPEC_INST_GET(inst),                                                 \
		.min_pulse = DT_INST_PROP_BY_IDX(inst, pulse_range, 0),                            \
		.pulse_span = DT_INST_PROP_BY_IDX(inst, pulse_range, 1) -                          \
			      DT_INST_PROP_BY_IDX(inst, pulse_range, 0),                           \
		.min_value = DT_INST_PROP_BY_IDX(inst, SERVO_PWM_RANGE(inst), 0),                  \
		.value_span = (int64_t)DT_INST_PROP_BY_IDX(inst, SERVO_PWM_RANGE(inst), 1) -       \
			      DT_INST_PROP_BY_IDX(inst, SERVO_PWM_RANGE(inst), 0),                 \
		.mode = SERVO_PWM_IS_CONTINUOUS(inst) ? SERVO_MODE_VELOCITY : SERVO_MODE_POSITION, \
		.inverted = DT_INST_PROP(inst, invert_direction),                                  \
	};                                                                                         \
                                                                                                   \
	static struct servo_pwm_data servo_pwm_data_##inst;                                        \
                                                                                                   \
	PM_DEVICE_DT_INST_DEFINE(inst, servo_pwm_pm_action);                                       \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(inst, servo_pwm_init, PM_DEVICE_DT_INST_GET(inst),                   \
			      &servo_pwm_data_##inst, &servo_pwm_config_##inst, POST_KERNEL,       \
			      CONFIG_SERVO_INIT_PRIORITY, &servo_pwm_api);

DT_INST_FOREACH_STATUS_OKAY(SERVO_PWM_DEFINE)

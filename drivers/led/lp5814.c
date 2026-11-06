/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT ti_lp5814

#include <string.h>

#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/led.h>
#include <zephyr/kernel.h>
#include <zephyr/pm/device.h>

#define LP5814_CHANNELS        4U
#define LP5814_CHIP_EN         0x00U
#define LP5814_DEV_CONFIG0     0x01U
#define LP5814_DEV_CONFIG1     0x02U
#define LP5814_DEV_CONFIG3     0x04U
#define LP5814_RESET_CMD       0x0EU
#define LP5814_UPDATE_CMD      0x0FU
#define LP5814_OUT0_DC         0x14U
#define LP5814_OUT0_MANUAL_PWM 0x18U
#define LP5814_RESET           0xCCU
#define LP5814_UPDATE          0x55U

enum lp5814_setting {
	LP5814_SETTING_MAX_CURRENT,
	LP5814_SETTING_OUTPUT_ENABLE,
	LP5814_SETTING_FADE,
	LP5814_SETTING_DIMMING_MODE,
	LP5814_SETTING_ENGINE_ASSIGNMENT,
	LP5814_SETTING_COUNT,
};

struct lp5814_led {
	struct led_info info;
	uint32_t max_microamp;
	uint8_t default_state;
	uint8_t default_brightness;
};

struct lp5814_config {
	struct i2c_dt_spec bus;
	const struct lp5814_led *leds;
	size_t num_leds;
};

static int lp5814_get_info(const struct device *dev, uint32_t led, const struct led_info **info)
{
	const struct lp5814_config *config = dev->config;

	if (led >= config->num_leds || info == NULL) {
		return -EINVAL;
	}

	*info = &config->leds[led].info;
	return 0;
}

static int lp5814_set_brightness(const struct device *dev, uint32_t led, uint8_t value)
{
	const struct lp5814_config *config = dev->config;

	if (led >= config->num_leds) {
		return -EINVAL;
	}
	if (config->leds[led].info.num_colors > 1U) {
		return -ENOTSUP;
	}

	return i2c_reg_write_byte_dt(
		&config->bus, (uint8_t)(LP5814_OUT0_MANUAL_PWM + config->leds[led].info.index),
		(uint8_t)(value * UINT8_MAX / LED_BRIGHTNESS_MAX));
}

static int lp5814_write_channels(const struct device *dev, uint32_t start_channel,
				 uint32_t num_channels, const uint8_t *channels)
{
	const struct lp5814_config *config = dev->config;
	uint8_t buffer[1U + LP5814_CHANNELS];

	if (start_channel >= LP5814_CHANNELS || num_channels == 0U ||
	    num_channels > LP5814_CHANNELS - start_channel || channels == NULL) {
		return -EINVAL;
	}

	buffer[0] = (uint8_t)(LP5814_OUT0_MANUAL_PWM + start_channel);
	memcpy(&buffer[1], channels, num_channels);

	return i2c_write_dt(&config->bus, buffer, num_channels + 1U);
}

static int lp5814_set_color(const struct device *dev, uint32_t led, uint8_t num_colors,
			    const uint8_t *color)
{
	const struct lp5814_config *config = dev->config;

	if (led >= config->num_leds || num_colors == 0U || color == NULL) {
		return -EINVAL;
	}
	if (num_colors != config->leds[led].info.num_colors) {
		return -EINVAL;
	}

	return lp5814_write_channels(dev, config->leds[led].info.index, num_colors, color);
}

static int lp5814_keep_pwm(const struct device *dev, uint8_t keep_mask, uint8_t *pwm,
			   bool *enabled)
{
	const struct lp5814_config *config = dev->config;
	uint8_t enable;
	uint8_t outputs;
	uint8_t mode;
	uint8_t levels[2U * LP5814_CHANNELS];
	int ret;

	ret = i2c_reg_read_byte_dt(&config->bus, LP5814_CHIP_EN, &enable);
	if (ret != 0) {
		return ret;
	}
	*enabled = (enable & BIT(0)) != 0U;
	if (!*enabled) {
		return 0;
	}
	ret = i2c_reg_read_byte_dt(&config->bus, LP5814_DEV_CONFIG1, &outputs);
	if (ret != 0) {
		return ret;
	}
	ret = i2c_reg_read_byte_dt(&config->bus, LP5814_DEV_CONFIG3, &mode);
	if (ret != 0) {
		return ret;
	}
	ret = i2c_burst_read_dt(&config->bus, LP5814_OUT0_DC, levels, sizeof(levels));
	if (ret != 0) {
		return ret;
	}

	for (uint8_t channel = 0U; channel < LP5814_CHANNELS; channel++) {
		if ((keep_mask & outputs & BIT(channel)) != 0U && levels[channel] != 0U) {
			/* Manual PWM cannot preserve animations or exponential dimming. */
			if ((mode & (BIT(channel) | BIT(channel + LP5814_CHANNELS))) != 0U) {
				return -ENOTSUP;
			}
			pwm[channel] = levels[LP5814_CHANNELS + channel];
		}
	}

	return 0;
}

static int lp5814_init(const struct device *dev)
{
	const struct lp5814_config *config = dev->config;
	uint8_t current[LP5814_CHANNELS] = {0};
	uint8_t pwm[LP5814_CHANNELS] = {0};
	uint8_t settings[LP5814_SETTING_COUNT] = {0};
	uint8_t keep_mask = 0U;
	uint32_t current_step = 100U;
	bool enabled = false;
	int ret;

	if (!i2c_is_ready_dt(&config->bus)) {
		return -ENODEV;
	}

	for (size_t i = 0U; i < config->num_leds; i++) {
		const struct led_info *info = &config->leds[i].info;
		uint8_t mask = (uint8_t)(BIT_MASK(info->num_colors) << info->index);

		if ((settings[LP5814_SETTING_OUTPUT_ENABLE] & mask) != 0U) {
			return -EINVAL;
		}
		settings[LP5814_SETTING_OUTPUT_ENABLE] |= mask;
		if (config->leds[i].default_state == LED_DEFAULT_STATE_KEEP) {
			keep_mask |= mask;
		}
		if (config->leds[i].max_microamp > 25500U) {
			settings[LP5814_SETTING_MAX_CURRENT] = 1U;
			current_step = 200U;
		}
	}
	for (size_t i = 0U; i < config->num_leds; i++) {
		const struct led_info *info = &config->leds[i].info;
		uint8_t value = (uint8_t)(config->leds[i].max_microamp / current_step);

		for (uint8_t channel = 0U; channel < info->num_colors; channel++) {
			current[info->index + channel] = value;
			if (config->leds[i].default_state == LED_DEFAULT_STATE_ON) {
				pwm[info->index + channel] =
					(uint8_t)(config->leds[i].default_brightness * UINT8_MAX /
						  LED_BRIGHTNESS_MAX);
			}
		}
	}

	if (keep_mask != 0U) {
		ret = lp5814_keep_pwm(dev, keep_mask, pwm, &enabled);
		if (ret != 0) {
			return ret;
		}
	}
	/* Reset only when no active device state needs to be preserved. */
	if (!enabled) {
		ret = i2c_reg_write_byte_dt(&config->bus, LP5814_RESET_CMD, LP5814_RESET);
		if (ret != 0) {
			return ret;
		}
		k_sleep(K_MSEC(1));
	}

	/* Set PWM before enabling outputs to avoid exposing stale brightness values. */
	ret = i2c_burst_write_dt(&config->bus, LP5814_OUT0_MANUAL_PWM, pwm, sizeof(pwm));
	if (ret != 0) {
		return ret;
	}
	ret = i2c_reg_write_byte_dt(&config->bus, LP5814_CHIP_EN, 1U);
	if (ret != 0) {
		return ret;
	}
	ret = i2c_burst_write_dt(&config->bus, LP5814_OUT0_DC, current, sizeof(current));
	if (ret != 0) {
		return ret;
	}
	ret = i2c_burst_write_dt(&config->bus, LP5814_DEV_CONFIG0, settings, sizeof(settings));
	if (ret != 0) {
		return ret;
	}

	return i2c_reg_write_byte_dt(&config->bus, LP5814_UPDATE_CMD, LP5814_UPDATE);
}

#ifdef CONFIG_PM_DEVICE
static int lp5814_pm_action(const struct device *dev, enum pm_device_action action)
{
	const struct lp5814_config *config = dev->config;
	uint8_t enable;

	switch (action) {
	case PM_DEVICE_ACTION_SUSPEND:
		enable = 0U;
		break;
	case PM_DEVICE_ACTION_RESUME:
		enable = 1U;
		break;
	default:
		return -ENOTSUP;
	}
	if (!k_can_yield()) {
		return -ENOTSUP;
	}

	/* Standby disables the outputs without resetting current or PWM settings. */
	return i2c_reg_write_byte_dt(&config->bus, LP5814_CHIP_EN, enable);
}
#endif

static DEVICE_API(led, lp5814_api) = {
	.get_info = lp5814_get_info,
	.set_brightness = lp5814_set_brightness,
	.set_color = lp5814_set_color,
	.write_channels = lp5814_write_channels,
};

#define LP5814_LED_CHECK(node)                                                                   \
	BUILD_ASSERT(DT_PROP(node, index) >= 0 &&                                              \
		     DT_PROP(node, index) < LP5814_CHANNELS &&                                  \
		     DT_PROP_LEN_OR(node, color_mapping, 1) > 0 &&                             \
		     DT_PROP_LEN_OR(node, color_mapping, 1) <=                                  \
			     LP5814_CHANNELS - DT_PROP(node, index),                               \
		     "Invalid LED channel range");                                               \
	BUILD_ASSERT(DT_PROP(node, led_max_microamp) >= 0 &&                                     \
		     DT_PROP(node, led_max_microamp) <= 51000, "Invalid LED current limit");

#define LP5814_COLOR_MAPPING(node)                                                              \
	IF_ENABLED(DT_NODE_HAS_PROP(node, color_mapping),                                        \
		   (static const uint8_t lp5814_colors_##node[] = DT_PROP(node, color_mapping);))

#define LP5814_LED_CONFIG(node)                                                                  \
	{                                                                                        \
		.info = {                                                                       \
			.label = DT_PROP_OR(node, label, NULL),                                  \
			.index = DT_PROP(node, index),                                          \
			.num_colors = DT_PROP_LEN_OR(node, color_mapping, 1),                    \
			.color_mapping = COND_CODE_1(DT_NODE_HAS_PROP(node, color_mapping),       \
						    (lp5814_colors_##node), (NULL)),             \
		},                                                                               \
		.max_microamp = DT_PROP(node, led_max_microamp),                                 \
		.default_state = DT_ENUM_IDX(node, default_state),                              \
		.default_brightness = DT_PROP(node, default_brightness),                        \
	},

#define LP5814_DEFINE(inst)                                                                      \
	DT_INST_FOREACH_CHILD(inst, LP5814_LED_CHECK)                                            \
	DT_INST_FOREACH_CHILD(inst, LP5814_COLOR_MAPPING)                                        \
	BUILD_ASSERT(DT_INST_CHILD_NUM(inst) > 0 &&                                              \
		     DT_INST_CHILD_NUM(inst) <= LP5814_CHANNELS, "Invalid LED count");           \
	static const struct lp5814_led lp5814_leds_##inst[] = {                                  \
		DT_INST_FOREACH_CHILD(inst, LP5814_LED_CONFIG)                                   \
	};                                                                                       \
	static const struct lp5814_config lp5814_config_##inst = {                               \
		.bus = I2C_DT_SPEC_INST_GET(inst),                                               \
		.leds = lp5814_leds_##inst,                                                      \
		.num_leds = ARRAY_SIZE(lp5814_leds_##inst),                                      \
	};                                                                                       \
	PM_DEVICE_DT_INST_DEFINE(inst, lp5814_pm_action);                                        \
	DEVICE_DT_INST_DEFINE(inst, lp5814_init, PM_DEVICE_DT_INST_GET(inst), NULL,              \
			      &lp5814_config_##inst, \
			      POST_KERNEL, CONFIG_LED_INIT_PRIORITY, &lp5814_api);

DT_INST_FOREACH_STATUS_OKAY(LP5814_DEFINE)

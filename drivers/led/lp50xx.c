/*
 * Copyright (c) 2020 Seagate Technology LLC
 * Copyright (c) 2022 Grinn
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief LP50xx LED controller
 */
#include <errno.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/led.h>
#include <zephyr/drivers/led/lp50xx.h>
#include <zephyr/kernel.h>
#include <zephyr/pm/device.h>
#include <zephyr/sys/util.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(lp50xx, CONFIG_LED_LOG_LEVEL);

/*
 * Number of supported RGB led modules per compatible.
 *
 * For each module, there are 4 associated registers:
 *   - 1 brightness register
 *   - 3 color registers (RGB)
 *
 * A chipset can have more modules than leds. In this case, the
 * associated registers will simply be inactive.
 */
#define LP50XX_NUM_MODULES_ti_lp5009	4
#define LP50XX_NUM_MODULES_ti_lp5012	4
#define LP50XX_NUM_MODULES_ti_lp5018	8
#define LP50XX_NUM_MODULES_ti_lp5024	8
#define LP50XX_NUM_MODULES_ti_lp5030	12
#define LP50XX_NUM_MODULES_ti_lp5036	12
#define LP50XX_NUM_MODULES_diodes_al5887 12

#define LP50XX_NUM_MODULES(compat)	UTIL_CAT(LP50XX_NUM_MODULES_, compat)

/* Number of modules if the compatible is enabled, 0 otherwise */
#define LP50XX_DT_NUM_MODULES(compat)	\
	(DT_HAS_COMPAT_STATUS_OKAY(compat) ? LP50XX_NUM_MODULES(compat) : 0)

/* Largest number of modules among the enabled chips */
#define LP50XX_DT_MAX_MODULES					\
	MAX_FROM_LIST(LP50XX_DT_NUM_MODULES(ti_lp5009),		\
		      LP50XX_DT_NUM_MODULES(ti_lp5012),		\
		      LP50XX_DT_NUM_MODULES(ti_lp5018),		\
		      LP50XX_DT_NUM_MODULES(ti_lp5024),		\
		      LP50XX_DT_NUM_MODULES(ti_lp5030),		\
		      LP50XX_DT_NUM_MODULES(ti_lp5036),		\
		      LP50XX_DT_NUM_MODULES(diodes_al5887))

/* Maximum number of channels */
#define LP50XX_MAX_CHANNELS(nmodules)	\
	((LP50XX_COLORS_PER_LED + 1) * ((nmodules) + 1))

#define LP50XX_DISABLE_DELAY_US		3
#define LP50XX_ENABLE_DELAY_US		500

/* Base registers */
#define LP50XX_DEVICE_CONFIG0		0x00
#define LP50XX_DEVICE_CONFIG1		0x01
#define LP50XX_LED_CONFIG0		0x02

#define LP50XX_BANK_BASE(nmodules)		\
	(0x03 + (((nmodules) - 1) / 8))

#define LP50XX_LED0_BRIGHTNESS(nmodules)	\
	((LP50XX_BANK_BASE(nmodules)) + 4)

#define LP50XX_OUT0_COLOR(nmodules)		\
	(LP50XX_LED0_BRIGHTNESS(nmodules) + (nmodules))

#define LP50XX_RESET(nmodules)			\
	(LP50XX_OUT0_COLOR(nmodules) + LP50XX_COLORS_PER_LED * (nmodules))

/* AL5887 specific registers */
#define AL5887_LED_GLOBAL_DIMMING	0x66

/* Register values */
#define CONFIG0_CHIP_EN			BIT(6)

#define CONFIG1_LED_GLOBAL_OFF		BIT(0)
#define CONFIG1_MAX_CURRENT_OPT		BIT(1)
#define CONFIG1_PWM_DITHERING_EN	BIT(2)
#define CONFIG1_AUTO_INCR_EN		BIT(3)
#define CONFIG1_POWER_SAVE_EN		BIT(4)
#define CONFIG1_LOG_SCALE_EN		BIT(5)
#define CONFIG1_PHASE_SHIFT_EN		BIT(7)

#define RESET_SW			0xFF

struct lp50xx_config {
	struct i2c_dt_spec bus;
	const struct gpio_dt_spec gpio_enable;
	uint8_t num_modules;
	uint8_t max_leds;
	uint8_t num_leds;
	uint8_t config1;
	uint8_t global_dimming;
	const struct led_info *leds_info;
};

static const struct led_info *lp50xx_led_to_info(
			const struct lp50xx_config *config, uint32_t led)
{
	if (led < config->num_leds) {
		return &config->leds_info[led];
	}

	return NULL;
}

static int lp50xx_get_info(const struct device *dev, uint32_t led,
			   const struct led_info **info)
{
	const struct lp50xx_config *config = dev->config;
	const struct led_info *led_info = lp50xx_led_to_info(config, led);

	if (!led_info) {
		return -EINVAL;
	}

	*info = led_info;

	return 0;
}

static int lp50xx_set_brightness(const struct device *dev,
				 uint32_t led, uint8_t value)
{
	const struct lp50xx_config *config = dev->config;
	const struct led_info *led_info = lp50xx_led_to_info(config, led);
	uint8_t buf[2];

	if (!led_info) {
		return -ENODEV;
	}

	buf[0] = LP50XX_LED0_BRIGHTNESS(config->num_modules) + led_info->index;
	buf[1] = (value * 0xff) / LED_BRIGHTNESS_MAX;

	return i2c_write_dt(&config->bus, buf, sizeof(buf));
}

static int lp50xx_set_color(const struct device *dev, uint32_t led,
			    uint8_t num_colors, const uint8_t *color)
{
	const struct lp50xx_config *config = dev->config;
	const struct led_info *led_info = lp50xx_led_to_info(config, led);
	uint8_t buf[LP50XX_COLORS_PER_LED + 1];
	uint8_t i;

	if (!led_info) {
		return -ENODEV;
	}

	if (num_colors != led_info->num_colors) {
		LOG_ERR("%s: invalid number of colors: got=%d, expected=%d",
			dev->name,
			num_colors,
			led_info->num_colors);
		return -EINVAL;
	}

	buf[0] = LP50XX_OUT0_COLOR(config->num_modules);
	buf[0] += LP50XX_COLORS_PER_LED * led_info->index;

	for (i = 0; i < led_info->num_colors; i++) {
		buf[1 + i] = color[i];
	}

	return i2c_write_dt(&config->bus, buf, led_info->num_colors + 1);
}

static int lp50xx_write_channels(const struct device *dev,
				 uint32_t start_channel,
				 uint32_t num_channels, const uint8_t *buf)
{
	const struct lp50xx_config *config = dev->config;
	uint8_t base_channel = LP50XX_BANK_BASE(config->num_modules);
	uint32_t max_channels = LP50XX_MAX_CHANNELS(config->num_modules);
	uint8_t chan_buf[LP50XX_MAX_CHANNELS(LP50XX_DT_MAX_MODULES) + 1];

	if ((start_channel > max_channels) || (num_channels > max_channels) ||
	    ((start_channel + num_channels) > max_channels)) {
		return -EINVAL;
	}

	/*
	 * Unfortunately this controller doesn't support commands split into
	 * two I2C messages.
	 */
	chan_buf[0] = base_channel + start_channel;
	memcpy(chan_buf + 1, buf, num_channels);

	return i2c_write_dt(&config->bus, chan_buf, num_channels + 1);
}

static int lp50xx_reset(const struct device *dev)
{
	const struct lp50xx_config *config = dev->config;
	uint8_t buf[2];
	int err;

	/* Software reset */
	buf[0] = LP50XX_RESET(config->num_modules);
	buf[1] = RESET_SW;
	err = i2c_write_dt(&config->bus, buf, 2);
	if (err < 0) {
		return err;
	}

	/* After reset, apply configuration since all registers are reset. */
	buf[0] = LP50XX_DEVICE_CONFIG1;
	buf[1] = config->config1;
	err = i2c_write_dt(&config->bus, buf, 2);
	if (err < 0) {
		return err;
	}

	/* Always 0 on the TI chips, which don't have this register. */
	if (DT_HAS_COMPAT_STATUS_OKAY(diodes_al5887) && config->global_dimming != 0) {
		buf[0] = AL5887_LED_GLOBAL_DIMMING;
		buf[1] = config->global_dimming;
		err = i2c_write_dt(&config->bus, buf, 2);
	}

	return err;
}

static int lp50xx_hw_enable(const struct device *dev, bool enable)
{
	const struct lp50xx_config *config = dev->config;
	int err;

	if (config->gpio_enable.port == NULL) {
		/* Nothing to do */
		return 0;
	}

	err = gpio_pin_set_dt(&config->gpio_enable, enable);
	if (err < 0) {
		LOG_ERR("%s: failed to set enable gpio", dev->name);
		return err;
	}

	k_usleep(enable ? LP50XX_ENABLE_DELAY_US : LP50XX_DISABLE_DELAY_US);

	return 0;
}

static int lp50xx_enable(const struct device *dev, bool enable)
{
	const struct lp50xx_config *config = dev->config;
	uint8_t value = enable ? CONFIG0_CHIP_EN : 0;

	return i2c_reg_update_byte_dt(&config->bus,
				      LP50XX_DEVICE_CONFIG0,
				      CONFIG0_CHIP_EN,
				      value);
}

static int lp50xx_init(const struct device *dev)
{
	const struct lp50xx_config *config = dev->config;
	uint8_t led;
	int err;

	if (!i2c_is_ready_dt(&config->bus)) {
		LOG_ERR("%s: I2C device not ready", dev->name);
		return -ENODEV;
	}

	/* Check LED configuration found in DT */
	if (config->num_leds > config->max_leds) {
		LOG_ERR("%s: invalid number of LEDs %d (max %d)",
			dev->name,
			config->num_leds,
			config->max_leds);
		return -EINVAL;
	}
	for (led = 0; led < config->num_leds; led++) {
		const struct led_info *led_info =
			lp50xx_led_to_info(config, led);

		if (led_info->num_colors > LP50XX_COLORS_PER_LED) {
			LOG_ERR("%s: LED %d: invalid number of colors (max %d)",
				dev->name, led, LP50XX_COLORS_PER_LED);
			return -EINVAL;
		}
	}

	/* Configure GPIO if present */
	if (config->gpio_enable.port != NULL) {
		if (!gpio_is_ready_dt(&config->gpio_enable)) {
			LOG_ERR("%s: enable gpio is not ready", dev->name);
			return -ENODEV;
		}

		err = gpio_pin_configure_dt(&config->gpio_enable,
					    GPIO_OUTPUT_INACTIVE);
		if (err < 0) {
			LOG_ERR("%s: failed to initialize enable gpio",
				dev->name);
			return err;
		}
	}

	/* Enable hardware */
	err = lp50xx_hw_enable(dev, true);
	if (err < 0) {
		LOG_ERR("%s: failed to enable hardware", dev->name);
		return err;
	}

	/* Reset device */
	err = lp50xx_reset(dev);
	if (err < 0) {
		LOG_ERR("%s: failed to reset", dev->name);
		return err;
	}

	/* Enable device */
	err = lp50xx_enable(dev, true);
	if (err < 0) {
		LOG_ERR("%s: failed to enable", dev->name);
		return err;
	}

	return 0;
}

#ifdef CONFIG_PM_DEVICE
static int lp50xx_pm_action(const struct device *dev,
			    enum pm_device_action action)
{
	switch (action) {
	case PM_DEVICE_ACTION_SUSPEND:
		return lp50xx_enable(dev, false);
	case PM_DEVICE_ACTION_RESUME:
		return lp50xx_enable(dev, true);
	case PM_DEVICE_ACTION_TURN_ON:
		return lp50xx_init(dev);
	case PM_DEVICE_ACTION_TURN_OFF:
		return lp50xx_hw_enable(dev, false);
	default:
		return -ENOTSUP;
	}

	return 0;
}
#endif /* CONFIG_PM_DEVICE */

static DEVICE_API(led, lp50xx_led_api) = {
	.get_info	= lp50xx_get_info,
	.set_brightness	= lp50xx_set_brightness,
	.set_color	= lp50xx_set_color,
	.write_channels	= lp50xx_write_channels,
};

#define COLOR_MAPPING(led_node_id)						\
	const uint8_t color_mapping_##led_node_id[] =				\
		DT_PROP(led_node_id, color_mapping);

#define LED_INFO(led_node_id)							\
	{									\
		.label		= DT_PROP(led_node_id, label),			\
		.index		= DT_PROP(led_node_id, index),			\
		.num_colors	=						\
			DT_PROP_LEN(led_node_id, color_mapping),		\
		.color_mapping	= color_mapping_##led_node_id,			\
	},

#define LP50XX_CONFIG1(node_id)							\
	(CONFIG1_PWM_DITHERING_EN | CONFIG1_AUTO_INCR_EN |			\
	 CONFIG1_POWER_SAVE_EN |						\
	 (DT_PROP(node_id, max_curr_opt) ? CONFIG1_MAX_CURRENT_OPT : 0) |	\
	 (DT_PROP(node_id, log_scale_en) ? CONFIG1_LOG_SCALE_EN : 0))

#define LP50XX_TI_CONFIG(node_id)						\
	.config1 = LP50XX_CONFIG1(node_id),

#define AL5887_CONFIG(node_id)							\
	.config1 = LP50XX_CONFIG1(node_id) | CONFIG1_PHASE_SHIFT_EN,		\
	.global_dimming = DT_PROP(node_id, global_dimming),

#define LP50XX_DEVICE(node_id, nmodules, nleds, chip_config)			\
	BUILD_ASSERT((nmodules) <= LP50XX_DT_MAX_MODULES,			\
		     "write_channels buffer too small");			\
										\
	DT_FOREACH_CHILD(node_id, COLOR_MAPPING)				\
										\
	static const struct led_info lp50xx_leds_##node_id[] = {		\
		DT_FOREACH_CHILD(node_id, LED_INFO)				\
	};									\
										\
	static const struct lp50xx_config lp50xx_config_##node_id = {		\
		.bus			= I2C_DT_SPEC_GET(node_id),		\
		.gpio_enable		=					\
			GPIO_DT_SPEC_GET_OR(node_id, enable_gpios, {0}),	\
		.num_modules		= nmodules,				\
		.max_leds		= nleds,				\
		.num_leds		= ARRAY_SIZE(lp50xx_leds_##node_id),	\
		.leds_info		= lp50xx_leds_##node_id,		\
		chip_config(node_id)						\
	};									\
										\
	PM_DEVICE_DT_DEFINE(node_id, lp50xx_pm_action);				\
										\
	DEVICE_DT_DEFINE(node_id,						\
			 lp50xx_init,						\
			 PM_DEVICE_DT_GET(node_id),				\
			 NULL,							\
			 &lp50xx_config_##node_id,				\
			 POST_KERNEL, CONFIG_LED_INIT_PRIORITY,			\
			 &lp50xx_led_api);

DT_FOREACH_STATUS_OKAY_VARGS(ti_lp5009, LP50XX_DEVICE,
			     LP50XX_NUM_MODULES(ti_lp5009), LP5009_MAX_LEDS,
			     LP50XX_TI_CONFIG)
DT_FOREACH_STATUS_OKAY_VARGS(ti_lp5012, LP50XX_DEVICE,
			     LP50XX_NUM_MODULES(ti_lp5012), LP5012_MAX_LEDS,
			     LP50XX_TI_CONFIG)
DT_FOREACH_STATUS_OKAY_VARGS(ti_lp5018, LP50XX_DEVICE,
			     LP50XX_NUM_MODULES(ti_lp5018), LP5018_MAX_LEDS,
			     LP50XX_TI_CONFIG)
DT_FOREACH_STATUS_OKAY_VARGS(ti_lp5024, LP50XX_DEVICE,
			     LP50XX_NUM_MODULES(ti_lp5024), LP5024_MAX_LEDS,
			     LP50XX_TI_CONFIG)
DT_FOREACH_STATUS_OKAY_VARGS(ti_lp5030, LP50XX_DEVICE,
			     LP50XX_NUM_MODULES(ti_lp5030), LP5030_MAX_LEDS,
			     LP50XX_TI_CONFIG)
DT_FOREACH_STATUS_OKAY_VARGS(ti_lp5036, LP50XX_DEVICE,
			     LP50XX_NUM_MODULES(ti_lp5036), LP5036_MAX_LEDS,
			     LP50XX_TI_CONFIG)
DT_FOREACH_STATUS_OKAY_VARGS(diodes_al5887, LP50XX_DEVICE,
			     LP50XX_NUM_MODULES(diodes_al5887), AL5887_MAX_LEDS,
			     AL5887_CONFIG)

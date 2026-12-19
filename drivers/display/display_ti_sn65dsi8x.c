/*
 * Copyright 2026 Ezurio
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT ti_sn65dsi84

#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/mipi_dsi.h>
#include <zephyr/drivers/pwm.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(ti_sn65dsi8x, CONFIG_DISPLAY_LOG_LEVEL);

BUILD_ASSERT(CONFIG_DISPLAY_TI_SN65DSI8X_INIT_PRIORITY > CONFIG_MIPI_DSI_INIT_PRIORITY,
	     "TI SN65DSI8x init priority must be later than MIPI DSI init");

#define REG_ID(n)                           (0x00 + (n))
#define REG_RC_RESET                        0x09
#define REG_RC_RESET_SOFT_RESET             BIT(0)
#define REG_RC_LVDS_PLL                     0x0a
#define REG_RC_LVDS_PLL_PLL_EN_STAT         BIT(7)
#define REG_RC_LVDS_PLL_LVDS_CLK_RANGE(n)   (((n) & 0x7) << 1)
#define REG_RC_LVDS_PLL_HS_CLK_SRC_DPHY     BIT(0)
#define REG_RC_DSI_CLK                      0x0b
#define REG_RC_DSI_CLK_DSI_CLK_DIVIDER(n)   (((n) & 0x1f) << 3)
#define REG_RC_PLL_EN                       0x0d
#define REG_RC_PLL_EN_PLL_EN                BIT(0)
#define REG_DSI_LANE                        0x10
#define REG_DSI_LANE_CHANNEL_MODE_SINGLE    BIT(5)
#define REG_DSI_LANE_CHA_DSI_LANES(n)       (((n) & 0x3) << 3)
#define REG_DSI_LANE_CHB_DSI_LANES(n)       (((n) & 0x3) << 1)
#define REG_DSI_EQ                          0x11
#define REG_DSI_CLK                         0x12
#define REG_LVDS_FMT                        0x18
#define REG_LVDS_FMT_DE_NEG_POLARITY        BIT(7)
#define REG_LVDS_FMT_HS_NEG_POLARITY        BIT(6)
#define REG_LVDS_FMT_VS_NEG_POLARITY        BIT(5)
#define REG_LVDS_FMT_LVDS_LINK_CFG          BIT(4)
#define REG_LVDS_FMT_CHA_24BPP_MODE         BIT(3)
#define REG_LVDS_FMT_CHA_24BPP_FORMAT1      BIT(1)
#define REG_LVDS_VCOM                       0x19
#define REG_LVDS_VCOM_CHA_LVDS_VOD_SWING(n) (((n) & 0x3) << 2)
#define REG_LVDS_VCOM_CHB_LVDS_VOD_SWING(n) ((n) & 0x3)
#define REG_LVDS_LANE                       0x1a
#define REG_LVDS_LANE_CHA_LVDS_TERM         BIT(1)
#define REG_LVDS_LANE_CHB_LVDS_TERM         BIT(0)
#define REG_LVDS_CM                         0x1b
#define REG_VID_CHA_ACTIVE_LINE_LENGTH_LOW  0x20
#define REG_VID_CHA_VERTICAL_SIZE_LOW       0x24
#define REG_VID_CHA_SYNC_DELAY_LOW          0x28
#define REG_VID_CHA_HSYNC_WIDTH_LOW         0x2c
#define REG_VID_CHA_VSYNC_WIDTH_LOW         0x30
#define REG_VID_CHA_HBP                     0x34
#define REG_VID_CHA_VBP                     0x36
#define REG_VID_CHA_HFP                     0x38
#define REG_VID_CHA_VFP                     0x3a
#define REG_VID_CHA_TEST_PATTERN            0x3c
#define REG_VID_CHA_TEST_PATTERN_EN         BIT(4)
#define REG_IRQ_STAT                        0xe5

#define SN65DSI8X_ID_LEN      9
#define SN65DSI8X_PLL_POLL_MS 1
#define SN65DSI8X_PLL_TIMEOUT 100
#define SN65DSI8X_PLL_SETTLE_MS 3
#define SN65DSI8X_EN_RESET_DELAY_MS 10
#define SN65DSI8X_RESET_WAIT  10
#define SN65DSI8X_SYNC_DELAY  (32 + 1)

struct sn65dsi8x_timing {
	uint32_t pixel_clock;
	uint16_t hactive;
	uint16_t vactive;
	uint16_t hsync_len;
	uint16_t hfp;
	uint16_t hbp;
	uint16_t vsync_len;
	uint16_t vfp;
	uint16_t vbp;
	bool hsync_active_high;
	bool vsync_active_high;
	bool de_active_high;
};

struct sn65dsi8x_config {
	struct i2c_dt_spec i2c;
	const struct device *mipi_dsi;
	struct gpio_dt_spec enable_gpio;
	struct pwm_dt_spec backlight;
	struct sn65dsi8x_timing timing;
	uint16_t enable_delay_ms;
	uint16_t pll_lock_delay_ms;
	uint8_t channel;
	uint8_t data_lanes;
	uint8_t vod_swing;
	uint8_t backlight_brightness;
	uint32_t dsi_hs_clock_frequency;
	bool lvds_jeida;
	bool lvds_18bpp;
	bool lvds_term_200;
	bool test_pattern;
};

struct sn65dsi8x_clocks {
	uint32_t lvds_range;
	uint32_t dsi_range;
	uint32_t dsi_div;
};

static int sn65dsi8x_write(const struct device *dev, uint8_t reg, uint8_t val)
{
	const struct sn65dsi8x_config *config = dev->config;

	return i2c_reg_write_byte_dt(&config->i2c, reg, val);
}

static int sn65dsi8x_write16(const struct device *dev, uint8_t reg, uint16_t val)
{
	const struct sn65dsi8x_config *config = dev->config;
	uint8_t buf[3] = {reg};

	sys_put_le16(val, &buf[1]);

	return i2c_write_dt(&config->i2c, buf, sizeof(buf));
}

static int sn65dsi8x_read(const struct device *dev, uint8_t reg, uint8_t *val)
{
	const struct sn65dsi8x_config *config = dev->config;

	return i2c_reg_read_byte_dt(&config->i2c, reg, val);
}

static int sn65dsi8x_check_id(const struct device *dev)
{
	/* "DSI85   " stored byte-reversed, shared by SN65DSI83/84/85, followed by revision */
	static const uint8_t expected[SN65DSI8X_ID_LEN - 1] = {'5', '8', 'I', 'S',
							       'D', ' ', ' ', ' '};
	const struct sn65dsi8x_config *config = dev->config;
	uint8_t id[SN65DSI8X_ID_LEN];
	int ret;

	ret = i2c_burst_read_dt(&config->i2c, REG_ID(0), id, sizeof(id));
	if (ret < 0) {
		LOG_ERR("Could not read device ID (%d)", ret);
		return ret;
	}

	if (memcmp(id, expected, sizeof(expected)) != 0) {
		LOG_ERR("Unexpected device ID %02x %02x %02x %02x %02x %02x %02x %02x", id[0],
			id[1], id[2], id[3], id[4], id[5], id[6], id[7]);
		return -ENODEV;
	}

	return 0;
}

static int sn65dsi8x_get_clocks(const struct sn65dsi8x_config *config,
				struct sn65dsi8x_clocks *clocks)
{
	const struct sn65dsi8x_timing *t = &config->timing;
	/* Panel timings alone do not describe the host's actual D-PHY HS clock. */
	uint32_t dsi_clk = config->dsi_hs_clock_frequency;
	uint32_t bpp = 24U;

	if ((t->pixel_clock < MHZ(25)) || (t->pixel_clock > MHZ(154))) {
		LOG_ERR("LVDS pixel clock %u Hz is outside the 25-154 MHz range",
			t->pixel_clock);
		return -ERANGE;
	}

	if ((dsi_clk < MHZ(40)) || (dsi_clk > MHZ(500))) {
		LOG_ERR("DSI HS clock %u Hz is outside the 40-500 MHz range", dsi_clk);
		return -ERANGE;
	}

	if ((dsi_clk % t->pixel_clock) != 0U) {
		LOG_ERR("DSI HS clock %u Hz is not an integer multiple of pixel clock %u Hz",
			dsi_clk, t->pixel_clock);
		return -EINVAL;
	}

	clocks->dsi_div = dsi_clk / t->pixel_clock;
	if ((clocks->dsi_div == 0U) || (clocks->dsi_div > 32U)) {
		LOG_ERR("DSI clock divider %u is outside the 1-32 range", clocks->dsi_div);
		return -ERANGE;
	}

	if (((uint64_t)dsi_clk * 2U * config->data_lanes) <
	    ((uint64_t)t->pixel_clock * bpp)) {
		LOG_ERR("DSI HS clock %u Hz is insufficient for %u data lanes at %u Hz pixel clock",
			dsi_clk, config->data_lanes, t->pixel_clock);
		return -EINVAL;
	}

	/* The bridge divides the D-PHY clock to produce the LVDS pixel clock. */
	clocks->lvds_range = (t->pixel_clock - KHZ(12500)) / KHZ(25000);
	clocks->dsi_range = dsi_clk / MHZ(5);

	LOG_DBG("pixel clock %u Hz, DSI HS clock %u Hz, lvds range %u, dsi range %u, div %u",
		t->pixel_clock, dsi_clk, clocks->lvds_range, clocks->dsi_range,
		clocks->dsi_div);

	return 0;
}

static int sn65dsi8x_configure(const struct device *dev, const struct sn65dsi8x_clocks *clocks)
{
	const struct sn65dsi8x_config *config = dev->config;
	const struct sn65dsi8x_timing *t = &config->timing;
	uint8_t fmt;
	int ret = 0;

	fmt = REG_LVDS_FMT_LVDS_LINK_CFG;
	if (!config->lvds_18bpp) {
		fmt |= REG_LVDS_FMT_CHA_24BPP_MODE;
	}
	if (config->lvds_jeida || config->lvds_18bpp) {
		fmt |= REG_LVDS_FMT_CHA_24BPP_FORMAT1;
	}
	if (!t->de_active_high) {
		fmt |= REG_LVDS_FMT_DE_NEG_POLARITY;
	}
	if (!t->hsync_active_high) {
		fmt |= REG_LVDS_FMT_HS_NEG_POLARITY;
	}
	if (!t->vsync_active_high) {
		fmt |= REG_LVDS_FMT_VS_NEG_POLARITY;
	}

	ret |= sn65dsi8x_write(dev, REG_RC_RESET, 0x00);
	ret |= sn65dsi8x_write(dev, REG_RC_PLL_EN, 0x00);
	ret |= sn65dsi8x_write(dev, REG_RC_LVDS_PLL,
			       REG_RC_LVDS_PLL_LVDS_CLK_RANGE(clocks->lvds_range) |
				       REG_RC_LVDS_PLL_HS_CLK_SRC_DPHY);
	ret |= sn65dsi8x_write(dev, REG_DSI_CLK, clocks->dsi_range);
	ret |= sn65dsi8x_write(dev, REG_RC_DSI_CLK,
			       REG_RC_DSI_CLK_DSI_CLK_DIVIDER(clocks->dsi_div - 1U));
	ret |= sn65dsi8x_write(dev, REG_DSI_LANE,
			       REG_DSI_LANE_CHANNEL_MODE_SINGLE |
				       REG_DSI_LANE_CHA_DSI_LANES(~(config->data_lanes - 1U)) |
				       REG_DSI_LANE_CHB_DSI_LANES(3));
	ret |= sn65dsi8x_write(dev, REG_DSI_EQ, 0x00);
	ret |= sn65dsi8x_write(dev, REG_LVDS_FMT, fmt);
	ret |= sn65dsi8x_write(dev, REG_LVDS_VCOM,
			       REG_LVDS_VCOM_CHA_LVDS_VOD_SWING(config->vod_swing) |
				       REG_LVDS_VCOM_CHB_LVDS_VOD_SWING(config->vod_swing));
	ret |= sn65dsi8x_write(dev, REG_LVDS_LANE,
			       config->lvds_term_200
				       ? (REG_LVDS_LANE_CHA_LVDS_TERM | REG_LVDS_LANE_CHB_LVDS_TERM)
				       : 0);
	ret |= sn65dsi8x_write(dev, REG_LVDS_CM, 0x00);

	ret |= sn65dsi8x_write16(dev, REG_VID_CHA_ACTIVE_LINE_LENGTH_LOW, t->hactive);
	ret |= sn65dsi8x_write16(dev, REG_VID_CHA_VERTICAL_SIZE_LOW, t->vactive);
	ret |= sn65dsi8x_write16(dev, REG_VID_CHA_SYNC_DELAY_LOW, SN65DSI8X_SYNC_DELAY);
	ret |= sn65dsi8x_write16(dev, REG_VID_CHA_HSYNC_WIDTH_LOW, t->hsync_len);
	ret |= sn65dsi8x_write16(dev, REG_VID_CHA_VSYNC_WIDTH_LOW, t->vsync_len);
	ret |= sn65dsi8x_write(dev, REG_VID_CHA_HBP, (uint8_t)t->hbp);
	ret |= sn65dsi8x_write(dev, REG_VID_CHA_VBP, (uint8_t)t->vbp);
	ret |= sn65dsi8x_write(dev, REG_VID_CHA_HFP, (uint8_t)t->hfp);
	ret |= sn65dsi8x_write(dev, REG_VID_CHA_VFP, (uint8_t)t->vfp);
	ret |= sn65dsi8x_write(dev, REG_VID_CHA_TEST_PATTERN,
			       config->test_pattern ? REG_VID_CHA_TEST_PATTERN_EN : 0);

	return ret ? -EIO : 0;
}

static int sn65dsi8x_start(const struct device *dev)
{
	const struct sn65dsi8x_config *config = dev->config;
	uint8_t val = 0;
	int ret;
	int i;

	ret = sn65dsi8x_write(dev, REG_RC_PLL_EN, REG_RC_PLL_EN_PLL_EN);
	if (ret < 0) {
		return ret;
	}

	k_msleep(config->pll_lock_delay_ms);

	for (i = 0; i < SN65DSI8X_PLL_TIMEOUT; i++) {
		ret = sn65dsi8x_read(dev, REG_RC_LVDS_PLL, &val);
		if (ret < 0) {
			(void)sn65dsi8x_write(dev, REG_RC_PLL_EN, 0x00);
			return ret;
		}
		if ((val & REG_RC_LVDS_PLL_PLL_EN_STAT) != 0U) {
			k_msleep(SN65DSI8X_PLL_SETTLE_MS);
			break;
		}
		k_msleep(SN65DSI8X_PLL_POLL_MS);
	}

	if (i == SN65DSI8X_PLL_TIMEOUT) {
		LOG_ERR("PLL enable status did not assert, is the DSI HS clock running?");
		(void)sn65dsi8x_write(dev, REG_RC_PLL_EN, 0x00);
		return -ETIMEDOUT;
	}

	/* CSR updates only take effect after a soft reset */
	ret = sn65dsi8x_write(dev, REG_RC_RESET, REG_RC_RESET_SOFT_RESET);
	if (ret < 0) {
		return ret;
	}
	k_msleep(SN65DSI8X_RESET_WAIT);

	/* Clear errors latched during start-up, then check the link is clean */
	ret = sn65dsi8x_read(dev, REG_IRQ_STAT, &val);
	if (ret < 0) {
		return ret;
	}
	ret = sn65dsi8x_write(dev, REG_IRQ_STAT, val);
	if (ret < 0) {
		return ret;
	}
	k_msleep(1);
	ret = sn65dsi8x_read(dev, REG_IRQ_STAT, &val);
	if (ret < 0) {
		return ret;
	}
	if (val != 0U) {
		LOG_WRN("Unexpected link status 0x%02x", val);
	}

	return 0;
}

static int sn65dsi8x_backlight_init(const struct device *dev)
{
	const struct sn65dsi8x_config *config = dev->config;
	uint32_t pulse;

	if (config->backlight.dev == NULL) {
		return 0;
	}

	if (!pwm_is_ready_dt(&config->backlight)) {
		LOG_ERR("Backlight PWM not ready");
		return -ENODEV;
	}

	pulse = (uint32_t)((uint64_t)config->backlight.period * config->backlight_brightness /
			   100U);

	return pwm_set_pulse_dt(&config->backlight, pulse);
}

static int sn65dsi8x_init(const struct device *dev)
{
	const struct sn65dsi8x_config *config = dev->config;
	struct sn65dsi8x_clocks clocks;
	struct mipi_dsi_device mdev = {0};
	int ret;
	int cleanup_ret;

	if (!i2c_is_ready_dt(&config->i2c)) {
		LOG_ERR("I2C bus %s not ready", config->i2c.bus->name);
		return -ENODEV;
	}

	if (!device_is_ready(config->mipi_dsi)) {
		LOG_ERR("MIPI DSI host not ready");
		return -ENODEV;
	}

	ret = sn65dsi8x_get_clocks(config, &clocks);
	if (ret < 0) {
		return ret;
	}

	if (config->enable_gpio.port != NULL) {
		if (!gpio_is_ready_dt(&config->enable_gpio)) {
			LOG_ERR("Enable GPIO not ready");
			return -ENODEV;
		}

		ret = gpio_pin_configure_dt(&config->enable_gpio, GPIO_OUTPUT_INACTIVE);
		if (ret < 0) {
			LOG_ERR("Could not hold bridge in reset (%d)", ret);
			return ret;
		}
	}

	/* The bridge PLL locks to the DSI HS clock, so bring up the DSI link first */
	mdev.data_lanes = config->data_lanes;
	mdev.pixfmt = MIPI_DSI_PIXFMT_RGB888;
	mdev.mode_flags = MIPI_DSI_MODE_VIDEO | MIPI_DSI_MODE_VIDEO_SYNC_PULSE;
	mdev.timings.hactive = config->timing.hactive;
	mdev.timings.hfp = config->timing.hfp;
	mdev.timings.hbp = config->timing.hbp;
	mdev.timings.hsync = config->timing.hsync_len;
	mdev.timings.vactive = config->timing.vactive;
	mdev.timings.vfp = config->timing.vfp;
	mdev.timings.vbp = config->timing.vbp;
	mdev.timings.vsync = config->timing.vsync_len;

	ret = mipi_dsi_attach(config->mipi_dsi, config->channel, &mdev);
	if (ret < 0) {
		LOG_ERR("Could not attach to MIPI DSI host (%d)", ret);
		return ret;
	}

	if (config->enable_gpio.port != NULL) {
		/* EN must remain low for at least 10 ms after the DSI link is prepared. */
		k_msleep(SN65DSI8X_EN_RESET_DELAY_MS);

		ret = gpio_pin_set_dt(&config->enable_gpio, 1);
		if (ret < 0) {
			LOG_ERR("Could not release bridge from reset (%d)", ret);
			goto fail;
		}

		k_msleep(config->enable_delay_ms);
	}

	ret = sn65dsi8x_check_id(dev);
	if (ret < 0) {
		goto fail;
	}

	ret = sn65dsi8x_configure(dev, &clocks);
	if (ret < 0) {
		LOG_ERR("Could not configure bridge (%d)", ret);
		goto fail;
	}

	ret = sn65dsi8x_start(dev);
	if (ret < 0) {
		goto fail;
	}

	ret = sn65dsi8x_backlight_init(dev);
	if (ret < 0) {
		LOG_ERR("Could not enable backlight (%d)", ret);
		goto fail;
	}

	LOG_INF("%ux%u LVDS output enabled%s", config->timing.hactive, config->timing.vactive,
		config->test_pattern ? " (test pattern)" : "");

	return 0;

fail:
	cleanup_ret = mipi_dsi_detach(config->mipi_dsi, config->channel, &mdev);
	switch (cleanup_ret) {
	case 0:
		break;
	case -ENOSYS:
		LOG_WRN("MIPI DSI host does not support detach");
		break;
	default:
		LOG_ERR("Could not detach from MIPI DSI host (%d)", cleanup_ret);
		break;
	}

	if (config->enable_gpio.port != NULL) {
		cleanup_ret = gpio_pin_set_dt(&config->enable_gpio, 0);
		if (cleanup_ret < 0) {
			LOG_ERR("Could not disable bridge after initialization failure (%d)",
				cleanup_ret);
		}
	}

	return ret;
}

#define SN65DSI8X_TIMING(n, prop) DT_PROP(DT_INST_CHILD(n, display_timings), prop)
#define SN65DSI8X_DSI(n) DT_INST_PHANDLE(n, dsi_device)

#define SN65DSI8X_DEFINE(n)                                                                        \
	BUILD_ASSERT(DT_PROP_LEN(SN65DSI8X_DSI(n), data_lanes) == 1,                              \
		     "data-lanes must contain one lane count");                                   \
	BUILD_ASSERT(DT_PROP_BY_IDX(SN65DSI8X_DSI(n), data_lanes, 0) >= 1 &&                     \
			     DT_PROP_BY_IDX(SN65DSI8X_DSI(n), data_lanes, 0) <= 4,               \
		     "data-lanes must be between 1 and 4");                                       \
	BUILD_ASSERT(DT_PROP(SN65DSI8X_DSI(n), pixel_format) == MIPI_DSI_PIXFMT_RGB888,           \
		     "pixel-format must be RGB888");                                              \
	BUILD_ASSERT(DT_REG_ADDR(SN65DSI8X_DSI(n)) <= 3, "DSI virtual channel must be 0 to 3");   \
	BUILD_ASSERT(DT_INST_PROP(n, width) >= 1 && DT_INST_PROP(n, width) <= 0x0fff,            \
		     "width must fit in the 12-bit active line length register");                 \
	BUILD_ASSERT(DT_INST_PROP(n, height) >= 1 && DT_INST_PROP(n, height) <= 0x0fff,           \
		     "height must fit in the 12-bit vertical size register");                    \
	BUILD_ASSERT(SN65DSI8X_TIMING(n, hsync_len) <= 0x03ff,                                    \
		     "hsync-len must fit in the 10-bit sync width register");                    \
	BUILD_ASSERT(SN65DSI8X_TIMING(n, vsync_len) <= 0x03ff,                                    \
		     "vsync-len must fit in the 10-bit sync width register");                    \
	BUILD_ASSERT(SN65DSI8X_TIMING(n, hback_porch) <= UINT8_MAX,                             \
		     "hback-porch must fit in an 8-bit bridge register");                        \
	BUILD_ASSERT(SN65DSI8X_TIMING(n, hfront_porch) <= UINT8_MAX,                            \
		     "hfront-porch must fit in an 8-bit bridge register");                       \
	BUILD_ASSERT(SN65DSI8X_TIMING(n, vback_porch) <= UINT8_MAX,                             \
		     "vback-porch must fit in an 8-bit bridge register");                        \
	BUILD_ASSERT(SN65DSI8X_TIMING(n, vfront_porch) <= UINT8_MAX,                            \
		     "vfront-porch must fit in an 8-bit bridge register");                       \
	static const struct sn65dsi8x_config sn65dsi8x_config_##n = {                              \
		.i2c = I2C_DT_SPEC_INST_GET(n),                                                    \
		.mipi_dsi = DEVICE_DT_GET(DT_PARENT(SN65DSI8X_DSI(n))),                           \
		.enable_gpio = GPIO_DT_SPEC_INST_GET_OR(n, enable_gpios, {0}),                     \
		.backlight = PWM_DT_SPEC_INST_GET_OR(n, {0}),                                      \
		.dsi_hs_clock_frequency = DT_PROP(SN65DSI8X_DSI(n), dsi_hs_clock_frequency),       \
		.timing =                                                                          \
			{                                                                          \
				.pixel_clock = SN65DSI8X_TIMING(n, clock_frequency),               \
				.hactive = DT_INST_PROP(n, width),                                 \
				.vactive = DT_INST_PROP(n, height),                                \
				.hsync_len = SN65DSI8X_TIMING(n, hsync_len),                       \
				.hfp = SN65DSI8X_TIMING(n, hfront_porch),                          \
				.hbp = SN65DSI8X_TIMING(n, hback_porch),                           \
				.vsync_len = SN65DSI8X_TIMING(n, vsync_len),                       \
				.vfp = SN65DSI8X_TIMING(n, vfront_porch),                          \
				.vbp = SN65DSI8X_TIMING(n, vback_porch),                           \
				.hsync_active_high = SN65DSI8X_TIMING(n, hsync_active),            \
				.vsync_active_high = SN65DSI8X_TIMING(n, vsync_active),            \
				.de_active_high = SN65DSI8X_TIMING(n, de_active),                  \
			},                                                                         \
		.enable_delay_ms = DT_INST_PROP(n, enable_delay_ms),                               \
		.pll_lock_delay_ms = DT_INST_PROP(n, pll_lock_delay_ms),                           \
		.channel = DT_REG_ADDR(SN65DSI8X_DSI(n)),                                         \
		.data_lanes = DT_PROP_BY_IDX(SN65DSI8X_DSI(n), data_lanes, 0),                    \
		.vod_swing = DT_INST_PROP(n, lvds_vod_swing),                                      \
		.backlight_brightness = MIN(MAX(DT_INST_PROP(n, backlight_brightness), 0), 100),   \
		.lvds_jeida = DT_INST_PROP(n, lvds_format_jeida),                                  \
		.lvds_18bpp = DT_INST_PROP(n, lvds_18bpp),                                         \
		.lvds_term_200 = DT_INST_PROP(n, lvds_termination_ohms) == 200,                    \
		.test_pattern = DT_INST_PROP(n, test_pattern),                                     \
	};                                                                                         \
	DEVICE_DT_INST_DEFINE(n, sn65dsi8x_init, NULL, NULL, &sn65dsi8x_config_##n, POST_KERNEL,   \
			      CONFIG_DISPLAY_TI_SN65DSI8X_INIT_PRIORITY, NULL);

DT_INST_FOREACH_STATUS_OKAY(SN65DSI8X_DEFINE)

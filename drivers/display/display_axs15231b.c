/*
 * Copyright (c) 2026 The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * Display driver for the AXS15231B display controller, connected over SPI
 * in half-duplex quad mode (QSPI). The init sequence and protocol follow
 * the vendor reference BSP for this controller.
 *
 * The controller protocol wraps every register and pixel write in a QSPI
 * envelope: a 32-bit command word on a single line, followed by the
 * payload on 4 lines, all inside one chip-select window. Zephyr's SPI
 * driver has no command phase concept, so each envelope is assembled
 * from two spi_write() calls with SPI_HOLD_ON_CS keeping CS asserted
 * across both. The quad data phase additionally drives IO2/IO3
 * (WP/HOLD), which the board must route from pinctrl.
 *
 * The vendor BSP configures SPI mode 3, but this controller only latches in
 * mode 0, so the driver uses mode 0.
 *
 * Addressing: the panel QSPI write sequence has no row-address window
 * (CASET only, vendor parity): RAMWR restarts at y=0 and RAMWRC continues
 * from the panel's internal pointer, so writes must cover the panel
 * top-to-bottom in full-width bands. CONFIG_AXS15231B_SHADOW_BUFFER keeps
 * a full-frame shadow buffer, letting display_write() target arbitrary
 * (x, y) windows and streaming the merged frame back sequentially.
 *
 * Colors: the controller takes high-byte-first RGB565, reported as Zephyr
 * PIXEL_FORMAT_RGB_565X.
 */

#define DT_DRV_COMPAT axs_axs15231b

#include <stdbool.h>
#include <stddef.h>
#ifdef CONFIG_AXS15231B_SHADOW_BUFFER
#include <string.h>
#endif

#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/drivers/display.h>
#include <zephyr/drivers/spi.h>
#ifdef CONFIG_AXS15231B_SHADOW_BUFFER
#include <zephyr/multi_heap/shared_multi_heap.h>
#endif
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(display_axs15231b, CONFIG_DISPLAY_LOG_LEVEL);

/* SPI envelope opcodes (byte 0 of the 32-bit command phase) */
#define AXS_OPCODE_WRITE_CMD   0x02U /* write, single-line data phase */
#define AXS_OPCODE_WRITE_COLOR 0x32U /* write, quad (4-line) data phase */

/* Panel registers / commands */
#define AXS_REG_SWRESET 0x01U
#define AXS_REG_SLPOUT  0x11U
#define AXS_REG_SLPIN   0x10U
#define AXS_REG_DISPOFF 0x28U
#define AXS_REG_DISPON  0x29U
#define AXS_REG_CASET   0x2AU /* column address set */
#define AXS_REG_RAMWR   0x2CU /* memory write (restarts at y=0) */
#define AXS_REG_MADCTL  0x36U /* memory access control */
#define AXS_REG_COLMOD  0x3AU /* pixel format */
#define AXS_REG_RAMWRC  0x3CU /* memory write continue */

#define AXS_COLMOD_RGB565 0x55U /* 16 bpp, big-endian */

/* Payload always on 4 data lines; the command phase stays single-line. */
#define AXS_DATA_LINES SPI_LINES_QUAD

static inline uint8_t axs_hi(uint16_t v)
{
	return (uint8_t)((v >> 8) & 0xFFU);
}

static inline uint8_t axs_lo(uint16_t v)
{
	return (uint8_t)(v & 0xFFU);
}

/* Panel DT interface: one SPI dt-spec per envelope phase */
struct axs15231b_config {
	const struct spi_dt_spec *cmd;      /* command word (CS held) in window */
	const struct spi_dt_spec *cmd_free; /* command word, ends the window */
	const struct spi_dt_spec *data;     /* payload (quad lines) */
	uint16_t width;
	uint16_t height;
};

#define DEV_CFG(dev) ((const struct axs15231b_config *)((dev)->config))

struct axs15231b_data {
	enum display_orientation orientation;
#ifdef CONFIG_AXS15231B_SHADOW_BUFFER
	/* Full-frame shadow buffer and last row merged but not streamed */
	uint8_t *shadow;
	uint16_t dirty_end;
#endif
};

/* Vendor init step: register write envelope + optional delay after it */
struct axs15231b_init_step {
	uint8_t cmd;
	uint16_t len;
	uint16_t delay_ms;
	const uint8_t *data;
};

static const uint8_t axs_dat_00[] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x5A, 0xA5};
static const uint8_t axs_dat_01[] = {0xC0, 0x10, 0x00, 0x02, 0x00, 0x00, 0x04, 0x3F, 0x20,
				     0x05, 0x3F, 0x3F, 0x00, 0x00, 0x00, 0x00, 0x00};
static const uint8_t axs_dat_02[] = {0x30, 0x3C, 0x24, 0x14, 0xD0, 0x20, 0xFF, 0xE0, 0x40,
				     0x19, 0x80, 0x80, 0x80, 0x20, 0xF9, 0x10, 0x02, 0xFF,
				     0xFF, 0xF0, 0x90, 0x01, 0x32, 0xA0, 0x91, 0xE0, 0x20,
				     0x7F, 0xFF, 0x00, 0x5A};
static const uint8_t axs_dat_03[] = {0xE0, 0x40, 0x51, 0x24, 0x08, 0x05, 0x10, 0x01, 0x20,
				     0x15, 0x42, 0xC2, 0x22, 0x22, 0xAA, 0x03, 0x10, 0x12,
				     0x60, 0x14, 0x1E, 0x51, 0x15, 0x00, 0x8A, 0x20, 0x00,
				     0x03, 0x3A, 0x12};
static const uint8_t axs_dat_04[] = {0xA0, 0x06, 0xAA, 0x00, 0x08, 0x02, 0x0A, 0x04, 0x04,
				     0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04,
				     0x04, 0x00, 0x55, 0x55};
static const uint8_t axs_dat_05[] = {0x31, 0x04, 0x02, 0x02, 0x71, 0x05, 0x24, 0x55, 0x02,
				     0x00, 0x41, 0x00, 0x53, 0xFF, 0xFF, 0xFF, 0x4F, 0x52,
				     0x00, 0x4F, 0x52, 0x00, 0x45, 0x3B, 0x0B, 0x02, 0x0D,
				     0x00, 0xFF, 0x40};
static const uint8_t axs_dat_06[] = {0x00, 0x00, 0x00, 0x50, 0x03, 0x00, 0x00, 0x00, 0x01,
				     0x80, 0x01};
static const uint8_t axs_dat_07[] = {0x00, 0x24, 0x33, 0x80, 0x00, 0xEA, 0x64, 0x32, 0xC8,
				     0x64, 0xC8, 0x32, 0x90, 0x90, 0x11, 0x06, 0xDC, 0xFA,
				     0x00, 0x00, 0x80, 0xFE, 0x10, 0x10, 0x00, 0x0A, 0x0A,
				     0x44, 0x50};
static const uint8_t axs_dat_08[] = {0x18, 0x00, 0x00, 0x03, 0xFE, 0x3A, 0x4A, 0x20, 0x30,
				     0x10, 0x88, 0xDE, 0x0D, 0x08, 0x0F, 0x0F, 0x01, 0x3A,
				     0x4A, 0x20, 0x10, 0x10, 0x00};
static const uint8_t axs_dat_09[] = {0x05, 0x0A, 0x05, 0x0A, 0x00, 0xE0, 0x2E, 0x0B, 0x12,
				     0x22, 0x12, 0x22, 0x01, 0x03, 0x00, 0x3F, 0x6A, 0x18,
				     0xC8, 0x22};
static const uint8_t axs_dat_10[] = {0x50, 0x32, 0x28, 0x00, 0xA2, 0x80, 0x8F, 0x00, 0x80,
				     0xFF, 0x07, 0x11, 0x9C, 0x67, 0xFF, 0x24, 0x0C, 0x0D,
				     0x0E, 0x0F};
static const uint8_t axs_dat_11[] = {0x33, 0x44, 0x44, 0x01};
static const uint8_t axs_dat_12[] = {0x2C, 0x1E, 0x88, 0x58, 0x13, 0x18, 0x56, 0x18, 0x1E,
				     0x68, 0x88, 0x00, 0x65, 0x09, 0x22, 0xC4, 0x0C, 0x77,
				     0x22, 0x44, 0xAA, 0x55, 0x08, 0x08, 0x12, 0xA0, 0x08};
static const uint8_t axs_dat_13[] = {0x40, 0x8E, 0x8D, 0x01, 0x35, 0x04, 0x92, 0x74, 0x04,
				     0x92, 0x74, 0x04, 0x08, 0x6A, 0x04, 0x46, 0x03, 0x03,
				     0x03, 0x03, 0x82, 0x01, 0x03, 0x00, 0xE0, 0x51, 0xA1,
				     0x00, 0x00, 0x00};
static const uint8_t axs_dat_14[] = {0x10, 0x32, 0x54, 0x76, 0x98, 0xBA, 0xDC, 0xFE, 0x93,
				     0x00, 0x01, 0x83, 0x07, 0x07, 0x00, 0x07, 0x07, 0x00,
				     0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x00, 0x84, 0x00,
				     0x20, 0x01, 0x00};
static const uint8_t axs_dat_15[] = {0x03, 0x01, 0x0B, 0x09, 0x0F, 0x0D, 0x1E, 0x1F, 0x18,
				     0x1D, 0x1F, 0x19, 0x40, 0x8E, 0x04, 0x00, 0x20, 0xA0,
				     0x1F};
static const uint8_t axs_dat_16[] = {0x02, 0x00, 0x0A, 0x08, 0x0E, 0x0C, 0x1E, 0x1F, 0x18,
				     0x1D, 0x1F, 0x19};
static const uint8_t axs_dat_17[] = {0x1F, 0x1F, 0x1F, 0x1F, 0x1F, 0x1F, 0x1F, 0x1F, 0x1F,
				     0x1F, 0x1F, 0x1F};
static const uint8_t axs_dat_18[] = {0x1F, 0x1F, 0x1F, 0x1F, 0x1F, 0x1F, 0x1F, 0x1F, 0x1F,
				     0x1F, 0x1F, 0x1F};
static const uint8_t axs_dat_19[] = {0x44, 0x73, 0x4B, 0x69, 0x00, 0x0A, 0x02, 0x90};
static const uint8_t axs_dat_20[] = {0x3B, 0x28, 0x10, 0x16, 0x0C, 0x06, 0x11, 0x28, 0x5C,
				     0x21, 0x0D, 0x35, 0x13, 0x2C, 0x33, 0x28, 0x0D};
static const uint8_t axs_dat_21[] = {0x37, 0x28, 0x10, 0x16, 0x0B, 0x06, 0x11, 0x28, 0x5C,
				     0x21, 0x0D, 0x35, 0x14, 0x2C, 0x33, 0x28, 0x0F};
static const uint8_t axs_dat_22[] = {0x3B, 0x07, 0x12, 0x18, 0x0E, 0x0D, 0x17, 0x35, 0x44,
				     0x32, 0x0C, 0x14, 0x14, 0x36, 0x3A, 0x2F, 0x0D};
static const uint8_t axs_dat_23[] = {0x37, 0x07, 0x12, 0x18, 0x0E, 0x0D, 0x17, 0x35, 0x44,
				     0x32, 0x0C, 0x14, 0x14, 0x36, 0x32, 0x2F, 0x0F};
static const uint8_t axs_dat_24[] = {0x3B, 0x07, 0x12, 0x18, 0x0E, 0x0D, 0x17, 0x39, 0x44,
				     0x2E, 0x0C, 0x14, 0x14, 0x36, 0x3A, 0x2F, 0x0D};
static const uint8_t axs_dat_25[] = {0x37, 0x07, 0x12, 0x18, 0x0E, 0x0D, 0x17, 0x39, 0x44,
				     0x2E, 0x0C, 0x14, 0x14, 0x36, 0x3A, 0x2F, 0x0F};
static const uint8_t axs_dat_26[] = {0x85, 0x85, 0x95, 0x82, 0xAF, 0xAA, 0xAA, 0x80, 0x10,
				     0x30, 0x40, 0x40, 0x20, 0xFF, 0x60, 0x30};
static const uint8_t axs_dat_27[] = {0x85, 0x85, 0x95, 0x85};
static const uint8_t axs_dat_28[] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
static const uint8_t axs_dat_29[] = {0x00, 0x00, 0x00, 0x00};

/*
 * Vendor init sequence, vendored byte-for-byte from the reference BSP
 * (entries 0x13 and 0x11 carry no payload). When a custom init_cmds table
 * is supplied, the reference BSP additionally sends SWRESET (via
 * reset()), SLPOUT, MADCTL=[0x00] (RGB element order) and COLMOD=[0x55]
 * (16 bpp) before this table; those steps are handled by
 * axs15231b_panel_reset() and axs15231b_init() below.
 */
static const struct axs15231b_init_step axs_init_table[] = {
	{0xBB, 8, 0, axs_dat_00},   {0xA0, 17, 0, axs_dat_01},  {0xA2, 31, 0, axs_dat_02},
	{0xD0, 30, 0, axs_dat_03},  {0xA3, 22, 0, axs_dat_04},  {0xC1, 30, 0, axs_dat_05},
	{0xC3, 11, 0, axs_dat_06},  {0xC4, 29, 0, axs_dat_07},  {0xC5, 23, 0, axs_dat_08},
	{0xC6, 20, 0, axs_dat_09},  {0xC7, 20, 0, axs_dat_10},  {0xC9, 4, 0, axs_dat_11},
	{0xCF, 27, 0, axs_dat_12},  {0xD5, 30, 0, axs_dat_13},  {0xD6, 30, 0, axs_dat_14},
	{0xD7, 19, 0, axs_dat_15},  {0xD8, 12, 0, axs_dat_16},  {0xD9, 13, 0, axs_dat_17},
	{0xDD, 12, 0, axs_dat_18},  {0xDF, 8, 0, axs_dat_19},   {0xE0, 17, 0, axs_dat_20},
	{0xE1, 17, 0, axs_dat_21},  {0xE2, 17, 0, axs_dat_22},  {0xE3, 17, 0, axs_dat_23},
	{0xE4, 17, 0, axs_dat_24},  {0xE5, 17, 0, axs_dat_25},  {0xA4, 16, 0, axs_dat_26},
	{0xA4, 4, 0, axs_dat_27},   {0xBB, 8, 0, axs_dat_28},   {0x13, 0, 0, NULL},
	{0x11, 0, 120, NULL},       {0x2C, 4, 0, axs_dat_29},
};

/* envelope helper: 32-bit single-line command word [opcode][w2][w1][w0] */
static int axs_send_word(const struct device *dev, const struct spi_config *cfg,
			 uint8_t opcode, uint8_t w2, uint8_t w1, uint8_t w0)
{
	uint8_t word[4] = {opcode, w2, w1, w0};
	struct spi_buf tx_buf = {.buf = word, .len = sizeof(word)};
	const struct spi_buf_set tx = {.buffers = &tx_buf, .count = 1};

	return spi_write(DEV_CFG(dev)->cmd->bus, cfg, &tx);
}

/* register write without payload: single CS window */
static int axs_write_cmd(const struct device *dev, uint8_t reg)
{
	return axs_send_word(dev, &DEV_CFG(dev)->cmd_free->config, AXS_OPCODE_WRITE_CMD, 0x00,
			     reg, 0x00);
}

/*
 * Register write with payload in one CS window: [0x02][0x00][reg][0x00]
 * (with SPI_HOLD_ON_CS) followed by the payload with the configured line
 * mode; the payload transfer releases CS at the end.
 */
static int axs_write_reg(const struct device *dev, uint8_t reg, const uint8_t *payload,
			 size_t payload_len)
{
	struct spi_buf tx_buf = {.buf = (void *)payload, .len = payload_len};
	const struct spi_buf_set tx = {.buffers = &tx_buf, .count = 1};
	int ret;

	ret = axs_send_word(dev, &DEV_CFG(dev)->cmd->config, AXS_OPCODE_WRITE_CMD, 0x00,
			    reg, 0x00);
	if (ret != 0) {
		LOG_ERR("cmd 0x%02X: word transfer failed (%d)", reg, ret);
		return ret;
	}

	ret = spi_write(DEV_CFG(dev)->data->bus, &DEV_CFG(dev)->data->config, &tx);
	if (ret != 0) {
		LOG_ERR("cmd 0x%02X: payload %zu B failed (%d)", reg, payload_len, ret);
	}

	return ret;
}

/*
 * Pixel write for one contiguous block of `len` bytes starting at column x:
 * CASET window, then [0x32][0x00][RAMWR|RAMWRC][0x00] + pixel data. RAMWR
 * only when the flush starts at y=0, otherwise RAMWRC continues from the
 * panel's internal address pointer (as draw_bitmap() in the reference BSP).
 */
static int axs_write_window(const struct device *dev, uint16_t x, uint16_t width,
			    const uint8_t *pixels, size_t len, bool at_y0)
{
	uint8_t caset[4] = {axs_hi(x), axs_lo(x),
			    axs_hi((uint16_t)(x + width - 1U)),
			    axs_lo((uint16_t)(x + width - 1U))};
	uint8_t color_word[4] = {AXS_OPCODE_WRITE_COLOR, 0x00,
				 at_y0 ? AXS_REG_RAMWR : AXS_REG_RAMWRC, 0x00};
	int ret;

	ret = axs_send_word(dev, &DEV_CFG(dev)->cmd->config, AXS_OPCODE_WRITE_CMD, 0x00,
			    AXS_REG_CASET, 0x00);
	if (ret != 0) {
		LOG_ERR("CASET: word transfer failed (%d)", ret);
		return ret;
	}

	struct spi_buf caset_buf = {.buf = caset, .len = sizeof(caset)};
	const struct spi_buf_set caset_tx = {.buffers = &caset_buf, .count = 1};

	ret = spi_write(DEV_CFG(dev)->data->bus, &DEV_CFG(dev)->data->config, &caset_tx);
	if (ret != 0) {
		LOG_ERR("CASET: payload failed (%d)", ret);
		return ret;
	}

	struct spi_buf color_buf = {.buf = color_word, .len = sizeof(color_word)};
	const struct spi_buf_set color_tx = {.buffers = &color_buf, .count = 1};

	ret = spi_write(DEV_CFG(dev)->cmd->bus, &DEV_CFG(dev)->cmd->config, &color_tx);
	if (ret != 0) {
		LOG_ERR("color: word transfer failed (%d)", ret);
		return ret;
	}

	struct spi_buf tx_buf = {.buf = (void *)pixels, .len = len};
	const struct spi_buf_set tx = {.buffers = &tx_buf, .count = 1};

	ret = spi_write(DEV_CFG(dev)->data->bus, &DEV_CFG(dev)->data->config, &tx);
	if (ret != 0) {
		LOG_ERR("color: pixel buffer %zu B failed (%d)", len, ret);
	}

	return ret;
}

#ifdef CONFIG_AXS15231B_SHADOW_BUFFER
/*
 * Stream shadow framebuffer rows 0..end to the panel. Rows cannot be
 * skipped (RAMWR restarts at y=0, RAMWRC continues from the panel's
 * internal pointer), so writing a band requires streaming every row above
 * it. Always one envelope per row (each <= 640 B = a single DMA chunk,
 * the hardware-verified path): a full-frame single envelope would be
 * split into many 4092 B DMA chunks by the SPI driver, and that
 * multi-chunk stream was measured as corrupted (DMA + quad + mode 0).
 */
static int axs15231b_flush_shadow(const struct device *dev, uint16_t end)
{
	const struct axs15231b_config *dev_cfg = DEV_CFG(dev);
	const struct axs15231b_data *data = dev->data;
	uint16_t row;
	int ret;

	for (row = 0U; row <= end; row++) {
		ret = axs_write_window(dev, 0U, dev_cfg->width,
				       data->shadow + (size_t)2U * dev_cfg->width * row,
				       (size_t)2U * dev_cfg->width, row == 0U);
		if (ret != 0) {
			return ret;
		}
	}

	return 0;
}
#endif

/* Panel has no dedicated reset line wired: software reset, as the reference BSP */
static int axs15231b_panel_reset(const struct device *dev)
{
	int ret;

	ret = axs_write_cmd(dev, AXS_REG_SWRESET);
	if (ret != 0) {
		LOG_ERR("software reset failed (%d)", ret);
		return ret;
	}
	k_msleep(120);

	return 0;
}

static int axs15231b_init(const struct device *dev)
{
	const struct axs15231b_config *dev_cfg = DEV_CFG(dev);
	uint8_t colmod = AXS_COLMOD_RGB565;
	int ret;

	if (!device_is_ready(dev_cfg->cmd->bus)) {
		LOG_ERR("SPI bus %s not ready", dev_cfg->cmd->bus->name);
		return -ENODEV;
	}

	LOG_INF("panel init start (payload lines: quad)");

	ret = axs15231b_panel_reset(dev);
	if (ret != 0) {
		return ret;
	}

	ret = axs_write_cmd(dev, AXS_REG_SLPOUT);
	if (ret != 0) {
		return ret;
	}
	k_msleep(100);

	/*
	 * Fixed MADCTL=0x00 write, vendor parity with the reference BSP,
	 * which always sends MADCTL=[0x00] before the init table. Rotation
	 * is not applied in hardware: the panel outputs its native
	 * orientation and current_orientation reports
	 * DISPLAY_ORIENTATION_NORMAL.
	 */
	const uint8_t madctl = 0x00U;

	ret = axs_write_reg(dev, AXS_REG_MADCTL, &madctl, sizeof(madctl));
	if (ret != 0) {
		return ret;
	}

	ret = axs_write_reg(dev, AXS_REG_COLMOD, &colmod, sizeof(colmod));
	if (ret != 0) {
		return ret;
	}

	for (size_t i = 0U; i < ARRAY_SIZE(axs_init_table); i++) {
		const struct axs15231b_init_step *step = &axs_init_table[i];

		if (step->len == 0U) {
			ret = axs_write_cmd(dev, step->cmd);
		} else {
			ret = axs_write_reg(dev, step->cmd, step->data, step->len);
		}
		if (ret != 0) {
			LOG_ERR("init step 0x%02X failed (%d)", step->cmd, ret);
			return ret;
		}
		if (step->delay_ms != 0U) {
			k_msleep(step->delay_ms);
		}
	}

#ifdef CONFIG_AXS15231B_SHADOW_BUFFER
	struct axs15231b_data *data = dev->data;
	size_t shadow_size = (size_t)2U * dev_cfg->width * dev_cfg->height;

	data->shadow = shared_multi_heap_alloc(SMH_REG_ATTR_EXTERNAL, shadow_size);
	if (data->shadow == NULL) {
		LOG_ERR("shadow buffer %zu B alloc failed", shadow_size);
		return -ENOMEM;
	}

	memset(data->shadow, 0, shadow_size);
	LOG_INF("shadow framebuffer %zu B allocated", shadow_size);

	/*
	 * The panel write pointer state is unknown after init: force the
	 * first write to refresh the whole frame.
	 */
	data->dirty_end = dev_cfg->height - 1U;
#endif

	LOG_INF("AXS15231B initialized (%ux%u)", dev_cfg->width, dev_cfg->height);

	return 0;
}

static int axs15231b_write(const struct device *dev, const uint16_t x, const uint16_t y,
			   const struct display_buffer_descriptor *desc, const void *buf)
{
	const struct axs15231b_config *dev_cfg = DEV_CFG(dev);
	const uint8_t *src = (const uint8_t *)buf;

	if (buf == NULL) {
		LOG_ERR("write: null buffer");
		return -EINVAL;
	}

	if ((desc->width == 0U) || (desc->height == 0U) || (desc->pitch < desc->width)) {
		return -EINVAL;
	}

	if ((y >= dev_cfg->height) || (x >= dev_cfg->width)) {
		return -EINVAL;
	}

	if (((x + desc->width) > dev_cfg->width) ||
	    ((y + desc->height) > dev_cfg->height)) {
		LOG_ERR("write: window %ux%u at (%u,%u) exceeds %ux%u", desc->width,
			desc->height, x, y, dev_cfg->width, dev_cfg->height);
		return -EINVAL;
	}

	if ((2U * desc->pitch * (desc->height - 1U) + 2U * desc->width) > desc->buf_size) {
		LOG_ERR("write: buffer too small for %ux%u window", desc->width,
			desc->height);
		return -EINVAL;
	}

#ifdef CONFIG_AXS15231B_SHADOW_BUFFER
	struct axs15231b_data *data = dev->data;
	int ret;

	if (data->shadow == NULL) {
		LOG_ERR("write: shadow buffer not allocated");
		return -ENOMEM;
	}

	for (uint16_t row = 0U; row < desc->height; row++) {
		uint8_t *dst = data->shadow +
				(size_t)2U * dev_cfg->width * (y + row) +
				(size_t)2U * x;

		memcpy(dst, src + (size_t)2U * desc->pitch * row,
		       (size_t)2U * desc->width);
	}

	if ((y + desc->height - 1U) > data->dirty_end) {
		data->dirty_end = y + desc->height - 1U;
	}

	/* Hold the frame back until the write ending it arrives */
	if (desc->frame_incomplete) {
		return 0;
	}

	ret = axs15231b_flush_shadow(dev, data->dirty_end);
	if (ret != 0) {
		return ret;
	}

	data->dirty_end = 0U;

	return 0;
#endif

	/*
	 * Always one envelope per row (each <= 640 B = a single DMA chunk, the
	 * hardware-verified path): a full-frame single envelope would be split
	 * into many 4092 B DMA chunks by the SPI driver, and that multi-chunk
	 * stream was measured as corrupted (DMA + quad + mode 0).
	 * Also the panel QSPI write sequence has no row-address window (CASET
	 * only, vendor parity); RAMWR restarts at y=0, RAMWRC continues.
	 */
	for (uint16_t row = 0U; row < desc->height; row++) {
		int ret;

		ret = axs_write_window(dev, x, desc->width,
				       src + (size_t)2U * desc->pitch * row,
				       (size_t)2U * desc->width,
				       (y == 0U) && (row == 0U));
		if (ret != 0) {
			return ret;
		}
	}

	return 0;
}

static int axs15231b_blanking_on(const struct device *dev)
{
	int ret;

	/*
	 * Vendor sequence (panel_axs15231b_disp_off() in the reference BSP):
	 * DISPOFF alone does not blank this panel; SLPIN is required.
	 * Wake-up needs the reverse order (SLPOUT, 120 ms, then DISPON),
	 * see blanking_off().
	 */
	ret = axs_write_cmd(dev, AXS_REG_DISPOFF);
	if (ret != 0) {
		return ret;
	}
	k_msleep(10);

	ret = axs_write_cmd(dev, AXS_REG_SLPIN);
	if (ret != 0) {
		return ret;
	}
	k_msleep(120);

	return 0;
}

static int axs15231b_blanking_off(const struct device *dev)
{
	int ret;

	ret = axs_write_cmd(dev, AXS_REG_SLPOUT);
	if (ret != 0) {
		return ret;
	}
	k_msleep(120);

	ret = axs_write_cmd(dev, AXS_REG_DISPON);
	if (ret != 0) {
		return ret;
	}
	k_msleep(10);

#ifdef CONFIG_AXS15231B_SHADOW_BUFFER
	/*
	 * The panel write pointer state across sleep is unknown: mark the
	 * whole frame dirty so the next write refreshes it in full.
	 */
	((struct axs15231b_data *)dev->data)->dirty_end = DEV_CFG(dev)->height - 1U;
#endif

	return 0;
}

static const pixel_format_t axs15231b_supported_pixel_formats[] = {
	PIXEL_FORMAT_RGB_565X,
	0,
};

static void axs15231b_get_capabilities(const struct device *dev,
				       struct display_capabilities *capabilities)
{
	const struct axs15231b_config *dev_cfg = DEV_CFG(dev);

	capabilities->x_resolution = dev_cfg->width;
	capabilities->y_resolution = dev_cfg->height;
	capabilities->supported_pixel_formats = axs15231b_supported_pixel_formats;
	capabilities->current_pixel_format = PIXEL_FORMAT_RGB_565X;
	capabilities->screen_info = 0U;
	capabilities->current_orientation =
		((const struct axs15231b_data *)dev->data)->orientation;
}

static int axs15231b_set_pixel_format(const struct device *dev,
				      const pixel_format_t pixel_format)
{
	if (pixel_format != PIXEL_FORMAT_RGB_565X) {
		return -ENOTSUP;
	}

	return 0;
}

static DEVICE_API(display, axs15231b_display_api) = {
	.write = axs15231b_write,
	.blanking_on = axs15231b_blanking_on,
	.blanking_off = axs15231b_blanking_off,
	.get_capabilities = axs15231b_get_capabilities,
	.set_pixel_format = axs15231b_set_pixel_format,
};

#define AXS_SPI_OP_BASE (SPI_OP_MODE_CONTROLLER | SPI_TRANSFER_MSB | SPI_WORD_SET(8))

#define AXS15231B_INIT(inst)                                                                      \
	static const struct spi_dt_spec axs15231b_spec_cmd_free_##inst =                          \
		SPI_DT_SPEC_INST_GET(inst, AXS_SPI_OP_BASE | SPI_LINES_SINGLE);                   \
	static const struct spi_dt_spec axs15231b_spec_cmd_##inst =                               \
		SPI_DT_SPEC_INST_GET(inst, AXS_SPI_OP_BASE | SPI_LINES_SINGLE | SPI_HOLD_ON_CS);  \
	static const struct spi_dt_spec axs15231b_spec_data_##inst =                              \
		SPI_DT_SPEC_INST_GET(inst, AXS_SPI_OP_BASE | AXS_DATA_LINES);                     \
	static const struct axs15231b_config axs15231b_config_##inst = {                          \
		.cmd = &axs15231b_spec_cmd_##inst,                                                \
		.cmd_free = &axs15231b_spec_cmd_free_##inst,                                      \
		.data = &axs15231b_spec_data_##inst,                                              \
		.width = DT_INST_PROP(inst, width),                                               \
		.height = DT_INST_PROP(inst, height),                                             \
	};                                                                                        \
	static struct axs15231b_data axs15231b_data_##inst = {                                    \
		.orientation = DISPLAY_ORIENTATION_NORMAL,                                        \
	};                                                                                        \
	DEVICE_DT_INST_DEFINE(inst, axs15231b_init, NULL, &axs15231b_data_##inst,                 \
			      &axs15231b_config_##inst, POST_KERNEL,                              \
			      CONFIG_DISPLAY_INIT_PRIORITY, &axs15231b_display_api)

DT_INST_FOREACH_STATUS_OKAY(AXS15231B_INIT)

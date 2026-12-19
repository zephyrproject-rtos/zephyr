/*
 * Copyright (c) 2026 The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * Display driver for the AXS15231B display controller, connected over QSPI
 * in half-duplex quad mode. The init sequence and protocol follow the
 * vendor reference BSP for this controller.
 *
 * Every write envelope starts with a four-byte header
 * [opcode][0x00][reg][0x00] sent as plain single-line data with CS held.
 * Register and column-address parameters follow in the same single-line
 * mode; only colour data follows in a separate quad-mode transfer without
 * command or address phases, matching the reference BSP's tx_param() and
 * tx_color() transactions. IO2/IO3 (WP/HOLD) must therefore be routed by
 * the board pinctrl.
 *
 * The AXS devicetree node is a child of the MSPI controller, so the
 * mspi-device binding supplies its reg and mspi-* properties; the driver
 * derives the bus and chip-enable from that parent.
 *
 * The vendor BSP configures SPI mode 3, but this controller only latches in
 * mode 0, so the driver uses mode 0.
 *
 * Addressing: the panel QSPI write sequence has no row-address window
 * (CASET only, vendor parity): RAMWR restarts at y=0 and RAMWRC continues
 * from the panel's internal pointer, so the driver sends the whole frame
 * from y=0 in one colour envelope. The MSPI driver splits the payload into
 * hardware-sized chunks with CS held. CONFIG_AXS15231B_SHADOW_BUFFER keeps
 * a full-frame shadow buffer, letting display_write() target arbitrary
 * (x, y) windows; the merged frame is sent in full when a frame ends.
 * Without it, display_write() accepts only full-frame writes.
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
#include <zephyr/drivers/mspi.h>
#ifdef CONFIG_AXS15231B_SHADOW_BUFFER
#include <zephyr/multi_heap/shared_multi_heap.h>
#endif
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(display_axs15231b, CONFIG_DISPLAY_LOG_LEVEL);

/* QSPI envelope opcodes (first byte of the command phase) */
#define AXS_OPCODE_WRITE_CMD   0x02U /* register write */
#define AXS_OPCODE_WRITE_COLOR 0x32U /* pixel memory write */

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

static inline uint8_t axs_hi(uint16_t v)
{
	return (uint8_t)((v >> 8) & 0xFFU);
}

static inline uint8_t axs_lo(uint16_t v)
{
	return (uint8_t)(v & 0xFFU);
}

/* Panel DT interface: bus and chip-enable come from the MSPI parent node. */
struct axs15231b_config {
	const struct device *bus;
	struct mspi_dev_id dev_id;
	struct mspi_dev_cfg dev_cfg;
	enum mspi_xfer_mode xfer_mode;
	uint16_t width;
	uint16_t height;
};

#define DEV_CFG(dev) ((const struct axs15231b_config *)((dev)->config))

struct axs15231b_data {
	enum display_orientation orientation;
#ifdef CONFIG_AXS15231B_SHADOW_BUFFER
	/* Full-frame shadow buffer */
	uint8_t *shadow;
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

#define AXS_XFER_TIMEOUT_MS  1000U

#define AXS_MSPI_DEV_ID(inst) MSPI_DEVICE_ID_DT_INST(inst)

#define AXS_MSPI_DEV_CFG(inst) MSPI_DEVICE_CONFIG_DT_INST(inst)

#define AXS_XFER_MODE(inst)                                                                       \
	COND_CODE_1(DT_PROP_OR(DT_INST_BUS(inst), dma_enabled, 0), (MSPI_DMA), (MSPI_PIO))

static int axs_set_io_mode(const struct device *dev, enum mspi_io_mode io_mode)
{
	const struct axs15231b_config *dev_cfg = DEV_CFG(dev);
	struct mspi_dev_cfg cfg = dev_cfg->dev_cfg;

	cfg.io_mode = io_mode;
	return mspi_dev_config(dev_cfg->bus, &dev_cfg->dev_id,
			       MSPI_DEVICE_CONFIG_IO_MODE, &cfg);
}

static int axs_send_data(const struct device *dev, const uint8_t *data, size_t len,
			 bool hold_ce)
{
	const struct axs15231b_config *dev_cfg = DEV_CFG(dev);
	struct mspi_xfer_packet packet = {
		.dir = MSPI_TX,
		.cb_mask = MSPI_BUS_NO_CB,
		.num_bytes = (uint32_t)len,
		.data_buf = (uint8_t *)data,
	};
	struct mspi_xfer xfer = {
		.async = false,
		.xfer_mode = dev_cfg->xfer_mode,
		.cmd_length = 0U,
		.addr_length = 0U,
		.hold_ce = hold_ce,
		.packets = &packet,
		.num_packet = 1,
		.timeout = AXS_XFER_TIMEOUT_MS,
	};

	return mspi_transceive(dev_cfg->bus, &dev_cfg->dev_id, &xfer);
}

static int axs_send_header(const struct device *dev, uint8_t opcode, uint8_t reg,
			   bool hold_ce)
{
	uint8_t header[4] = {opcode, 0x00U, reg, 0x00U};

	return axs_send_data(dev, header, sizeof(header), hold_ce);
}

static void axs_release_ce(const struct device *dev)
{
	uint8_t dummy = 0U;
	int ret;

	ret = axs_send_data(dev, &dummy, sizeof(dummy), false);
	if (ret != 0) {
		LOG_ERR("CS release failed (%d)", ret);
	}
}

/*
 * One AXS envelope in one chip-select window. The four-byte header is
 * always sent as single-line data. The payload, when present, is sent as
 * single-line data for register writes or as quad data for pixel writes.
 */
static int axs_xfer(const struct device *dev, uint8_t opcode, uint8_t reg,
		    const uint8_t *data, size_t len, bool payload_quad)
{
	const struct axs15231b_config *dev_cfg = DEV_CFG(dev);
	const enum mspi_io_mode payload_mode =
		payload_quad ? dev_cfg->dev_cfg.io_mode : MSPI_IO_MODE_SINGLE;
	int ret;
	int restore_ret;

	ret = axs_set_io_mode(dev, MSPI_IO_MODE_SINGLE);
	if (ret != 0) {
		LOG_ERR("cmd 0x%02X: single-line mode failed (%d)", reg, ret);
		return ret;
	}

	ret = axs_send_header(dev, opcode, reg, len > 0U);
	if (ret != 0) {
		LOG_ERR("cmd 0x%02X: header failed (%d)", reg, ret);
		goto restore;
	}

	if (len > 0U) {
		if (payload_mode != MSPI_IO_MODE_SINGLE) {
			ret = axs_set_io_mode(dev, payload_mode);
			if (ret != 0) {
				LOG_ERR("cmd 0x%02X: payload mode failed (%d)", reg, ret);
				axs_release_ce(dev);
				goto restore;
			}
		}

		ret = axs_send_data(dev, data, len, false);
		if (ret != 0) {
			LOG_ERR("cmd 0x%02X: payload %zu B failed (%d)", reg, len, ret);
		}
	}

restore:
	restore_ret = axs_set_io_mode(dev, dev_cfg->dev_cfg.io_mode);
	if (restore_ret != 0) {
		LOG_ERR("cmd 0x%02X: mode restore failed (%d)", reg, restore_ret);
		if (ret == 0) {
			ret = restore_ret;
		}
	}

	return ret;
}

/* register write without payload: single CS window */
static int axs_write_cmd(const struct device *dev, uint8_t reg)
{
	return axs_xfer(dev, AXS_OPCODE_WRITE_CMD, reg, NULL, 0U, false);
}

/* register write with single-line payload in one CS window */
static int axs_write_reg(const struct device *dev, uint8_t reg, const uint8_t *payload,
			 size_t payload_len)
{
	return axs_xfer(dev, AXS_OPCODE_WRITE_CMD, reg, payload, payload_len, false);
}

/* Column window for columns [x, x + width - 1]; no row window on this panel. */
static int axs_set_caset(const struct device *dev, uint16_t x, uint16_t width)
{
	uint8_t caset[4] = {axs_hi(x), axs_lo(x),
			    axs_hi((uint16_t)(x + width - 1U)),
			    axs_lo((uint16_t)(x + width - 1U))};

	return axs_xfer(dev, AXS_OPCODE_WRITE_CMD, AXS_REG_CASET, caset, sizeof(caset), false);
}

/*
 * Colour data envelope: [0x32][0x00][RAMWR|RAMWRC][0x00] + pixel data.
 * RAMWR only when the stream starts at y=0, otherwise RAMWRC continues
 * from the panel's internal address pointer (as draw_bitmap() in the
 * reference BSP).
 *
 * As in the reference BSP, the four-byte header goes out as plain
 * single-line data with CS held, then the colour payload follows in a
 * separate quad-mode transfer without command or address phases.
 */
static int axs_write_color(const struct device *dev, const uint8_t *pixels, size_t len,
			   bool at_y0)
{
	return axs_xfer(dev, AXS_OPCODE_WRITE_COLOR,
			at_y0 ? AXS_REG_RAMWR : AXS_REG_RAMWRC,
			pixels, len, true);
}

/* Send the complete contiguous frame to the panel in one colour envelope. */
static int axs_write_frame(const struct device *dev, const uint8_t *frame)
{
	const struct axs15231b_config *dev_cfg = DEV_CFG(dev);
	int ret;

	ret = axs_set_caset(dev, 0U, dev_cfg->width);
	if (ret != 0) {
		return ret;
	}

	size_t frame_len = 2U * dev_cfg->width * dev_cfg->height;

	return axs_write_color(dev, frame, frame_len, true);
}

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

	if (!device_is_ready(dev_cfg->bus)) {
		LOG_ERR("MSPI bus %s not ready", dev_cfg->bus->name);
		return -ENODEV;
	}

	ret = mspi_dev_config(dev_cfg->bus, &dev_cfg->dev_id, MSPI_DEVICE_CONFIG_ALL,
			      &dev_cfg->dev_cfg);
	if (ret != 0) {
		LOG_ERR("mspi_dev_config failed (%d)", ret);
		return ret;
	}

	LOG_DBG("panel init start (MSPI, quad data)");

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
	LOG_DBG("shadow framebuffer %zu B allocated", shadow_size);
#endif

	LOG_DBG("AXS15231B initialized (%ux%u)", dev_cfg->width, dev_cfg->height);

	return 0;
}

#ifdef CONFIG_AXS15231B_SHADOW_BUFFER
static int fill_shadow_framebuffer(const struct device *dev, uint16_t x, uint16_t y,
				   const struct display_buffer_descriptor *desc,
				   const uint8_t *src)
{
	const struct axs15231b_config *dev_cfg = DEV_CFG(dev);
	struct axs15231b_data *data = dev->data;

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

	return 0;
}
#endif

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

	ret = fill_shadow_framebuffer(dev, x, y, desc, src);
	if (ret != 0) {
		return ret;
	}

	/* Hold the frame back until the write ending it arrives */
	if (desc->frame_incomplete) {
		return 0;
	}

	return axs_write_frame(dev, data->shadow);
#else
	if ((x != 0U) || (y != 0U) || (desc->width != dev_cfg->width) ||
	    (desc->height != dev_cfg->height) || (desc->pitch != dev_cfg->width) ||
	    desc->frame_incomplete) {
		LOG_ERR("write: shadow buffer disabled, partial writes unavailable");
		return -ENOTSUP;
	}

	return axs_write_frame(dev, src);
#endif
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

#define AXS15231B_INIT(inst)                                                                      \
	static const struct axs15231b_config axs15231b_config_##inst = {                          \
		.bus = DEVICE_DT_GET(DT_INST_BUS(inst)),                                          \
		.dev_id = AXS_MSPI_DEV_ID(inst),                                                  \
		.dev_cfg = AXS_MSPI_DEV_CFG(inst),                                                \
		.xfer_mode = AXS_XFER_MODE(inst),                                                 \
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

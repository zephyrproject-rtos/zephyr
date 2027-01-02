/*
 * Copyright (C) 2024 Alif Semiconductor.
 * SPDX-License-Identifier: Apache-2.0
 */
#include <zephyr/logging/log.h>
#include <zephyr/devicetree.h>
#include <zephyr/pm/device.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/drivers/regulator.h>
#include <zephyr/sys/util.h>
#include "dphy_dw.h"
#include "dsi_dw_priv.h"

#define DT_DRV_COMPAT alif_mipi_dsi

LOG_MODULE_DECLARE(dsi_dw, CONFIG_MIPI_DSI_LOG_LEVEL);

/*
 * CLKCTL_PER_MST registers driving the D-PHY system control inputs that the
 * DSI host does not provide.
 */
#define DPHY_PLL_CTRL0                0x10
#define DPHY_PLL_CTRL0_CLKSEL         GENMASK(21, 20)
#define DPHY_PLL_CTRL0_SHADOW_CONTROL BIT(4)

#define TX_DPHY_CTRL0                 0x30
#define TX_DPHY_CTRL0_CFGCLKFREQRANGE GENMASK(31, 24)
#define TX_DPHY_CTRL0_HSFREQRANGE     GENMASK(22, 16)
#define TX_DPHY_CTRL0_BASEDIR         GENMASK(13, 12)
#define TX_DPHY_CTRL0_TXRXZ           BIT(8)
/* Routes the DSI host PHY_TST_CTRL0/1 signals to the TX (0) or RX (1) test port. */
#define TX_DPHY_CTRL0_TESTPORT_SEL    BIT(4)

#define TX_DPHY_CTRL1             0x34
#define TX_DPHY_CTRL1_FORCERXMODE GENMASK(1, 0)

struct dsi_dw_alif_config {
	/* Must be first member- generic DSI controller configuration */
	struct dsi_dw_config dsi;
	uintptr_t clkctl_phys;
	size_t clkctl_size;
	clock_control_subsys_t dphy_clkin;
	clock_control_subsys_t dphy_clkext;
	clock_control_subsys_t dphy_cfgclk;
	const struct device *tx_dphy_reg;
	const struct device *pll_dphy_reg;
	const struct device *ldo_phy_reg;
};

struct dsi_dw_alif_data {
	/* Must be first member- generic DSI controller data */
	struct dsi_dw_data dsi;
	mm_reg_t clkctl;
};

static void dsi_dw_alif_write_field(mm_reg_t reg, uint32_t mask, uint32_t value)
{
	uint32_t tmp = sys_read32(reg);

	tmp &= ~mask;
	tmp |= FIELD_PREP(mask, value);
	sys_write32(tmp, reg);
}

static void dsi_dw_alif_select_test_port(const struct device *dev, enum dphy_dw_test_port port)
{
	struct dsi_dw_alif_data *data = dev->data;
	mm_reg_t reg = data->clkctl + TX_DPHY_CTRL0;
	uint32_t tmp = sys_read32(reg);
	uint32_t sel = (port == DPHY_DW_TEST_PORT_RX) ? TX_DPHY_CTRL0_TESTPORT_SEL : 0U;

	if ((tmp & TX_DPHY_CTRL0_TESTPORT_SEL) != sel) {
		sys_write32((tmp & ~TX_DPHY_CTRL0_TESTPORT_SEL) | sel, reg);
	}
}

static void dsi_dw_alif_dphy_test_write(const struct device *dev, enum dphy_dw_test_port port,
					enum dphy_dw_test_signal sig, uint8_t value)
{
	uintptr_t dsi_regs = DEVICE_MMIO_NAMED_GET(dev, dsi_regs);

	dsi_dw_alif_select_test_port(dev, port);

	switch (sig) {
	case DPHY_DW_TESTCLR:
		dsi_dw_alif_write_field(dsi_regs + DSI_PHY_TST_CTRL0, DSI_PHY_TST_CTRL0_CLR, value);
		break;
	case DPHY_DW_TESTCLK:
		dsi_dw_alif_write_field(dsi_regs + DSI_PHY_TST_CTRL0, DSI_PHY_TST_CTRL0_CLK, value);
		break;
	case DPHY_DW_TESTEN:
		dsi_dw_alif_write_field(dsi_regs + DSI_PHY_TST_CTRL1, DSI_PHY_TST_CTRL1_TESTEN,
					value);
		break;
	case DPHY_DW_TESTDIN:
		dsi_dw_alif_write_field(dsi_regs + DSI_PHY_TST_CTRL1,
					DSI_PHY_TST_CTRL1_TESTDIN_MASK
						<< DSI_PHY_TST_CTRL1_TESTDIN_SHIFT,
					value);
		break;
	default:
		break;
	}
}

static uint8_t dsi_dw_alif_dphy_test_read(const struct device *dev, enum dphy_dw_test_port port)
{
	uintptr_t dsi_regs = DEVICE_MMIO_NAMED_GET(dev, dsi_regs);

	dsi_dw_alif_select_test_port(dev, port);

	return (sys_read32(dsi_regs + DSI_PHY_TST_CTRL1) >> DSI_PHY_TST_CTRL1_TESTDOUT_SHIFT) &
	       DSI_PHY_TST_CTRL1_TESTDOUT_MASK;
}

static void dsi_dw_alif_dphy_ctrl_write(const struct device *dev, enum dphy_dw_ctrl_signal sig,
					uint32_t value)
{
	struct dsi_dw_alif_data *data = dev->data;
	uintptr_t dsi_regs = DEVICE_MMIO_NAMED_GET(dev, dsi_regs);

	switch (sig) {
	/* Signals driven by the DSI host. */
	case DPHY_DW_CTRL_SHUTDOWNZ:
		dsi_dw_alif_write_field(dsi_regs + DSI_PHY_RSTZ, DSI_PHY_RSTZ_SHUTDOWNZ, value);
		break;
	case DPHY_DW_CTRL_RSTZ:
		dsi_dw_alif_write_field(dsi_regs + DSI_PHY_RSTZ, DSI_PHY_RSTZ_RSTZ, value);
		break;
	case DPHY_DW_CTRL_ENABLECLK:
		dsi_dw_alif_write_field(dsi_regs + DSI_PHY_RSTZ, DSI_PHY_RSTZ_ENABLECLK, value);
		break;
	case DPHY_DW_CTRL_ENABLE:
		/* The DSI host enables lanes 0 to n_lanes. */
		dsi_dw_alif_write_field(dsi_regs + DSI_PHY_IF_CFG,
					DSI_PHY_IF_CFG_N_LANES_MASK << DSI_PHY_IF_CFG_N_LANES_SHIFT,
					MAX(find_msb_set(value), 1U) - 1U);
		break;
	/* Signals driven by CLKCTL_PER_MST. */
	case DPHY_DW_CTRL_TX_RXZ:
		dsi_dw_alif_write_field(data->clkctl + TX_DPHY_CTRL0, TX_DPHY_CTRL0_TXRXZ, value);
		break;
	case DPHY_DW_CTRL_BASEDIR:
		dsi_dw_alif_write_field(data->clkctl + TX_DPHY_CTRL0, TX_DPHY_CTRL0_BASEDIR, value);
		break;
	case DPHY_DW_CTRL_FORCERXMODE:
		dsi_dw_alif_write_field(data->clkctl + TX_DPHY_CTRL1, TX_DPHY_CTRL1_FORCERXMODE,
					value);
		break;
	case DPHY_DW_CTRL_HSFREQRANGE:
		dsi_dw_alif_write_field(data->clkctl + TX_DPHY_CTRL0, TX_DPHY_CTRL0_HSFREQRANGE,
					value);
		break;
	case DPHY_DW_CTRL_CFGCLKFREQRANGE:
		dsi_dw_alif_write_field(data->clkctl + TX_DPHY_CTRL0,
					TX_DPHY_CTRL0_CFGCLKFREQRANGE, value);
		break;
	case DPHY_DW_CTRL_PLL_SHADOW_CONTROL:
		dsi_dw_alif_write_field(data->clkctl + DPHY_PLL_CTRL0,
					DPHY_PLL_CTRL0_SHADOW_CONTROL, value);
		break;
	case DPHY_DW_CTRL_PLL_CLKSEL:
		dsi_dw_alif_write_field(data->clkctl + DPHY_PLL_CTRL0, DPHY_PLL_CTRL0_CLKSEL,
					value);
		break;
	default:
		break;
	}
}

static uint32_t dsi_dw_alif_dphy_status_read(const struct device *dev,
					     enum dphy_dw_status_signal sig)
{
	uintptr_t dsi_regs = DEVICE_MMIO_NAMED_GET(dev, dsi_regs);
	uint32_t status = sys_read32(dsi_regs + DSI_PHY_STATUS);

	switch (sig) {
	case DPHY_DW_STATUS_LOCK:
		return ((status & DSI_PHY_STATUS_PHY_PHY_LOCK) != 0U) ? 1U : 0U;
	case DPHY_DW_STATUS_STOPSTATECLK:
		return ((status & DSI_PHY_STATUS_PHY_STOPSTATECLKLANE) != 0U) ? 1U : 0U;
	case DPHY_DW_STATUS_STOPSTATEDATA:
		return (((status & DSI_PHY_STATUS_PHY_STOPSTATE0LANE) != 0U) ? BIT(0) : 0U) |
		       (((status & DSI_PHY_STATUS_PHY_STOPSTATE1LANE) != 0U) ? BIT(1) : 0U);
	default:
		return 0U;
	}
}

static const struct dphy_dw_ops dsi_dw_alif_dphy_ops = {
	.test_write = dsi_dw_alif_dphy_test_write,
	.test_read = dsi_dw_alif_dphy_test_read,
	.ctrl_write = dsi_dw_alif_dphy_ctrl_write,
	.status_read = dsi_dw_alif_dphy_status_read,
};

static int dsi_dw_alif_phy_setup(const struct device *dev, struct dphy_dsi_settings *phy)
{
	const struct dsi_dw_alif_config *config = dev->config;
	uint32_t cfg_clk_freq, ref_clk_freq;
	int ret;

	ret = clock_control_get_rate(config->dsi.clk_dev, config->dphy_cfgclk, &cfg_clk_freq);
	if (ret < 0) {
		LOG_ERR("Failed to get D-PHY config clock rate: %d", ret);
		return ret;
	}

	ret = clock_control_get_rate(config->dsi.clk_dev, config->dphy_clkin, &ref_clk_freq);
	if (ret < 0) {
		LOG_ERR("Failed to get D-PHY reference clock rate: %d", ret);
		return ret;
	}

	return dphy_dw_master_setup(dev, &dsi_dw_alif_dphy_ops, cfg_clk_freq, ref_clk_freq, phy);
}

static const struct dsi_dw_ops dsi_dw_alif_ops = {
	.phy_setup = dsi_dw_alif_phy_setup,
};

static int dsi_dw_platform_init(const struct device *dev)
{
	const struct dsi_dw_alif_config *config = dev->config;
	int ret;

	/* Power on the PHYs */
	ret = regulator_enable(config->tx_dphy_reg);
	if (ret) {
		LOG_ERR("Failed to enable TX D-PHY regulator! ret - %d", ret);
		return ret;
	}
	ret = regulator_enable(config->pll_dphy_reg);
	if (ret) {
		LOG_ERR("Failed to enable PLL D-PHY regulator! ret - %d", ret);
		return ret;
	}
	ret = regulator_enable(config->ldo_phy_reg);
	if (ret) {
		LOG_ERR("Failed to enable LDO PHY regulator! ret - %d", ret);
		return ret;
	}

	/* Enable DSI clock. */
	ret = clock_control_on(config->dsi.clk_dev, config->dsi.pclk);
	if (ret) {
		LOG_ERR("Enable DSI clock source for APB interface failed! ret - %d", ret);
		return ret;
	}

	/* Enable D-PHY PLL reference clock. */
	ret = clock_control_on(config->dsi.clk_dev, config->dphy_clkin);
	if (ret) {
		LOG_ERR("Enable D-PHY PLL reference clock failed! ret - %d", ret);
		return ret;
	}

	/* Enable TX-DPHY clock. */
	ret = clock_control_on(config->dsi.clk_dev, config->dphy_cfgclk);
	if (ret) {
		LOG_ERR("Enable TX-DPHY clock source failed! ret - %d", ret);
		return ret;
	}

	/* Enable DPHY PLL bypass clock */
	ret = clock_control_on(config->dsi.clk_dev, config->dphy_clkext);
	if (ret) {
		LOG_ERR("Enable D-PHY PLL bypass clock failed! ret - %d", ret);
		return ret;
	}

	return 0;
}

static int dsi_dw_alif_init(const struct device *dev)
{
	const struct dsi_dw_alif_config *alif_config = dev->config;
	const struct dsi_dw_config *config = &alif_config->dsi;
	struct dsi_dw_alif_data *alif_data = dev->data;
	struct dsi_dw_data *data = &alif_data->dsi;
	int ret = 0;

	DEVICE_MMIO_NAMED_MAP(dev, dsi_regs, K_MEM_CACHE_NONE);
	device_map(&alif_data->clkctl, alif_config->clkctl_phys, alif_config->clkctl_size,
		   K_MEM_CACHE_NONE);

	ret = dsi_dw_platform_init(dev);
	if (ret) {
		LOG_ERR("Clock init failed! ret - %d", ret);
		return ret;
	}

	config->irq_config_func(dev);

	LOG_DBG("MMIO address: 0x%x", (uint32_t)DEVICE_MMIO_NAMED_GET(dev, dsi_regs));
	LOG_DBG("CLKCTL MMIO address: 0x%x", (uint32_t)alif_data->clkctl);

	LOG_DBG("irq - %d", config->irq);
	LOG_DBG("Video pattern generator: %d", config->dpi.vpg_pattern);
	LOG_DBG("Packet size - %d", data->pkt_size);
	LOG_DBG("Max Bit Clock - %d", config->max_bit_clk);
	return 0;
}

#ifdef CONFIG_PM_DEVICE
/**
 * @brief DSI DW suspend handler.
 *
 * Stops the DSI controller, disables its clock, and marks the current
 * mode as invalid so a full reconfiguration is forced on
 * the next resume.
 *
 * @param dev DSI device struct.
 * @return 0 on success, negative errno otherwise.
 */
static int dsi_dw_suspend(const struct device *dev)
{
	const struct dsi_dw_alif_config *alif_config = dev->config;
	const struct dsi_dw_config *config = &alif_config->dsi;
	struct dsi_dw_data *data = dev->data;
	uintptr_t regs = DEVICE_MMIO_NAMED_GET(dev, dsi_regs);

	/* Stop DSI controller */
	dsi_dw_pwr_down(regs);

	/* Force a reconfiguration after resume */
	data->curr_mode = DSI_DW_UNCONFIGURED;

	int ret;

	/* Disable controller clock */
	ret = clock_control_off(config->clk_dev, config->pclk);
	if (ret) {
		LOG_ERR("Failed to disable controller clock (%d)", ret);
		return ret;
	}

	/*
	 * Turn off D-PHY clocks so clock gate registers reflect "off".
	 * After S2RAM, clock_control_on() then performs a real
	 * 0->1 transition to restart the hardware clock.
	 */
	ret = clock_control_off(config->clk_dev, alif_config->dphy_cfgclk);
	if (ret) {
		LOG_ERR("Failed to disable TX D-PHY clock (%d)", ret);
		return ret;
	}

	ret = clock_control_off(config->clk_dev, alif_config->dphy_clkext);
	if (ret) {
		LOG_ERR("Failed to disable D-PHY PLL bypass clock (%d)", ret);
		return ret;
	}

	ret = clock_control_off(config->clk_dev, alif_config->dphy_clkin);
	if (ret) {
		LOG_ERR("Failed to disable D-PHY PLL reference clock (%d)", ret);
		return ret;
	}

	if (config->dpi.vpg_pattern != DSI_VPG_PATTERN_NONE) {
		/* Disable pixel clock */
		ret = clock_control_off(config->clk_dev, config->pixel_clk);
		if (ret) {
			LOG_ERR("Failed to disable pixel clock (%d)", ret);
			return ret;
		}
	}

	/* Power off the PHYs */
	ret = regulator_disable(alif_config->tx_dphy_reg);
	if (ret) {
		LOG_ERR("Failed to disable TX D-PHY regulator! ret - %d", ret);
		return ret;
	}
	ret = regulator_disable(alif_config->pll_dphy_reg);
	if (ret) {
		LOG_ERR("Failed to disable PLL D-PHY regulator! ret - %d", ret);
		return ret;
	}
	ret = regulator_disable(alif_config->ldo_phy_reg);
	if (ret) {
		LOG_ERR("Failed to disable LDO PHY regulator! ret - %d", ret);
		return ret;
	}

	LOG_DBG("PM: Suspended %s", dev->name);

	return 0;
}

/**
 * @brief DSI DW resume handler.
 *
 * Re-enables the controller clock. Does not reprogram DSI mode
 * or packet-size registers directly; these are left invalidated
 * (curr_mode = DSI_DW_UNCONFIGURED) so the next configuration call
 * re-applies them.
 *
 * @param dev DSI device struct.
 * @return 0 on success, negative errno otherwise.
 */
static int dsi_dw_resume(const struct device *dev)
{
	int ret = 0;
	const struct dsi_dw_alif_config *alif_config = dev->config;
	const struct dsi_dw_config *config = &alif_config->dsi;

	if (config->dpi.vpg_pattern != DSI_VPG_PATTERN_NONE) {
		/* Enable pixel clock */
		ret = clock_control_on(config->clk_dev, config->pixel_clk);
		if (ret) {
			LOG_ERR("Failed to enable pixel clock (%d)", ret);
			return ret;
		}
	}

	ret = dsi_dw_platform_init(dev);
	if (ret) {
		LOG_ERR("Failed to restore clocks");
		return ret;
	}

	LOG_DBG("PM: Resumed %s", dev->name);

	return 0;
}

/**
 * @brief DSI PM device action handler
 *
 * Handles power management state transitions for the DSI DW Controller.
 *
 * @param dev DSI device struct
 * @param action PM device action
 * @return 0 if successful, negative errno otherwise
 */
static int dsi_dw_pm_action(const struct device *dev, enum pm_device_action action)
{
	switch (action) {

	case PM_DEVICE_ACTION_SUSPEND:
		return dsi_dw_suspend(dev);

	case PM_DEVICE_ACTION_RESUME:
		return dsi_dw_resume(dev);

	case PM_DEVICE_ACTION_TURN_OFF:
	case PM_DEVICE_ACTION_TURN_ON:
		/* Power domain handling is automatic via the PM framework */
		return 0;

	default:
		return -ENOTSUP;
	}
}
#endif /* CONFIG_PM_DEVICE */

static DEVICE_API(mipi_dsi, dsi_dw_api) = {
	.attach = dsi_dw_attach,
	.transfer = dsi_dw_transfer,
};

#define MIPI_DSI_GET_CLK(i)                                                                        \
	IF_ENABLED(DT_INST_NODE_HAS_PROP(i, clocks),                                            \
		(.clk_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(i)),                              \
		 .pixel_clk = (clock_control_subsys_t)DT_INST_CLOCKS_CELL_BY_NAME(i,              \
			 pixel_clk, clkid),                                                     \
		 .pclk = (clock_control_subsys_t)DT_INST_CLOCKS_CELL_BY_NAME(i,              \
			 pclk, clkid),))

#define MIPI_DSI_GET_DPHY_CLK(i)                                                                   \
	IF_ENABLED(DT_INST_NODE_HAS_PROP(i, clocks),                                            \
		(.dphy_clkin = (clock_control_subsys_t)DT_INST_CLOCKS_CELL_BY_NAME(i,           \
			 dphy_clkin, clkid),                                                    \
		 .dphy_clkext = ((clock_control_subsys_t)DT_INST_CLOCKS_CELL_BY_NAME(i,        \
			dphy_clkext, clkid)),                                                   \
		 .dphy_cfgclk = (clock_control_subsys_t)DT_INST_CLOCKS_CELL_BY_NAME(i,           \
			 dphy_cfgclk, clkid),))

#define DSI_DW_INIT(i)                                                                             \
	DEVICE_MMIO_NAMED_ROM_INIT_BY_NAME(dsi_regs, DT_DRV_INST(i)),                              \
		.ops = &dsi_dw_alif_ops,                                                           \
                                                                                                   \
		MIPI_DSI_GET_CLK(i).irq = DT_INST_IRQN(i),                                         \
		.irq_config_func = dsi_dw_config_func_##i,                                         \
                                                                                                   \
		IF_ENABLED(DT_INST_NODE_HAS_PROP(i, dpi_in), (                                  \
			.dpi = {                                                                   \
			.polarity =                                                 \
			COND_CODE_0(DT_PROP(DT_CHILD(DT_INST_PHANDLE(i, dpi_in),    \
			    display_timings), hsync_active),                        \
			    DSI_DPI_CFG_POL_HSYNC_ACTIVE_LOW,                       \
			    (0)) |                                                  \
			COND_CODE_0(DT_PROP(DT_CHILD(DT_INST_PHANDLE(i, dpi_in),    \
			    display_timings), vsync_active),                        \
			    DSI_DPI_CFG_POL_VSYNC_ACTIVE_LOW,                       \
			    (0)) |                                                  \
			COND_CODE_0(DT_PROP(DT_CHILD(DT_INST_PHANDLE(i, dpi_in),    \
			    display_timings), de_active),                           \
			    DSI_DPI_CFG_POL_DATAEN_ACTIVE_LOW,                      \
			    (0)) |                                                  \
			COND_CODE_0(DT_PROP(DT_CHILD(DT_INST_PHANDLE(i, dpi_in),    \
			    display_timings), de_active),                           \
			    DSI_DPI_CFG_POL_DATAEN_ACTIVE_LOW,                      \
			    (0)) |                                                  \
			COND_CODE_0(DT_INST_PROP(i, dpi_colorm_active),		\
			    DSI_DPI_CFG_POL_COLM_ACTIVE_LOW,		\
			    (0)) |					\
			COND_CODE_0(DT_INST_PROP(i, dpi_shutdn_active),		\
			    DSI_DPI_CFG_POL_SHUTD_ACTIVE_LOW,		\
			    (0)),					\
			},)) \
		.dpi.vpg_pattern = DT_INST_ENUM_IDX_OR(i, dpi_video_pattern_gen, \
			DPI_VID_PATTERN_GEN_NONE), \
		.dpi.vpg_pixel_clk = DT_PROP_OR(DT_INST_CHILD(i, display_timings), \
			clock_frequency, 0), \
		.eotp_lp_tx = DT_INST_PROP(i, eotp_lp_tx_en), \
		.eotp_rx = DT_INST_PROP(i, eotp_rx_en), \
		.ecc_recv_en = DT_INST_PROP(i, ecc_recv_en), \
		.crc_recv_en = DT_INST_PROP(i, crc_recv_en), \
		.frame_ack_en = DT_INST_PROP(i, frame_ack_en), \
		.max_bit_clk = DT_INST_PROP_OR(i, max_bit_clk, UINT32_MAX),

#define ALIF_MIPI_DSI_DEVICE(i)                                                                    \
	static void dsi_dw_config_func_##i(const struct device *dev);                              \
	static const struct dsi_dw_alif_config config_##i = {                                      \
		.dsi = {DSI_DW_INIT(i)},                                                           \
		.clkctl_phys = DT_INST_REG_ADDR_BY_NAME(i, clkctl_regs),                           \
		.clkctl_size = DT_INST_REG_SIZE_BY_NAME(i, clkctl_regs),                           \
		MIPI_DSI_GET_DPHY_CLK(i)                                                           \
		.ldo_phy_reg = DEVICE_DT_GET(DT_INST_PHANDLE(i, ldo_phy)),                         \
		.tx_dphy_reg = DEVICE_DT_GET(DT_INST_PHANDLE(i, tx_dphy)),                         \
		.pll_dphy_reg = DEVICE_DT_GET(DT_INST_PHANDLE(i, pll_dphy)),                       \
	};                                                                                         \
	static struct dsi_dw_alif_data data_##i = {                                                \
		.dsi = {                                                                           \
			.pkt_size = DT_INST_PROP(i, vid_pkt_size),                                 \
			.num_chunks = 0,                                                           \
			.null_size = 0,                                                            \
		},                                                                                 \
	};                                                                                         \
	IF_ENABLED(CONFIG_PM_DEVICE, (PM_DEVICE_DT_INST_DEFINE(i, dsi_dw_pm_action);))             \
	DEVICE_DT_INST_DEFINE(i, &dsi_dw_alif_init, PM_DEVICE_DT_INST_GET(i), &data_##i,           \
			      &config_##i, POST_KERNEL, CONFIG_MIPI_DSI_INIT_PRIORITY,             \
			      &dsi_dw_api);                                                        \
                                                                                                   \
	static void dsi_dw_config_func_##i(const struct device *dev)                               \
	{                                                                                          \
		IRQ_CONNECT(DT_INST_IRQN(i), DT_INST_IRQ(i, priority), dsi_dw_irq,                 \
			    DEVICE_DT_INST_GET(i), 0);                                             \
		irq_enable(DT_INST_IRQN(i));                                                       \
	}

DT_INST_FOREACH_STATUS_OKAY(ALIF_MIPI_DSI_DEVICE)

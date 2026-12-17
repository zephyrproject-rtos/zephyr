/*
 * Driver for Synopsys DesignWare MAC
 *
 * SPDX-FileCopyrightText: Copyright (c) 2026 KylinSoft Corporation
 * SPDX-License-Identifier: Apache-2.0
 *
 * Rockchip RK3588 specific glue.
 */

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(dwmac_plat, CONFIG_ETHERNET_LOG_LEVEL);

#define DT_DRV_COMPAT rockchip_rk3588_gmac

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/devicetree/clocks.h>
#include <zephyr/devicetree/reset.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/reset.h>
#include <zephyr/drivers/syscon.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/kernel/mm.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/phy.h>
#include <zephyr/sys/util.h>

#include "eth_dwmac_priv.h"

BUILD_ASSERT(IS_ENABLED(CONFIG_NOCACHE_MEMORY),
	     "RK3588 DWMAC requires CONFIG_NOCACHE_MEMORY for DMA descriptors");

/* The DMA bus master interface is a 64-bit AXI4 interface on this IP */
#define DATA_BUS_WIDTH 64

DWMAC_ASSERT_BUFFER_ALIGNMENT(DATA_BUS_WIDTH);

/* MMC counters present in the controller */
#define RK3588_GMAC_MMC_COUNTERS(X)                                                                \
	X(TX_OCTET_COUNT_GOOD_BAD)                                                                 \
	X(TX_PACKET_COUNT_GOOD_BAD)                                                                \
	X(TX_UNDERFLOW_ERROR_PACKETS)                                                              \
	X(TX_CARRIER_ERROR_PACKETS)                                                                \
	X(TX_OCTET_COUNT_GOOD)                                                                     \
	X(TX_PACKET_COUNT_GOOD)                                                                    \
	X(TX_PAUSE_PACKETS)                                                                        \
	X(RX_PACKETS_COUNT_GOOD_BAD)                                                               \
	X(RX_OCTET_COUNT_GOOD_BAD)                                                                 \
	X(RX_OCTET_COUNT_GOOD)                                                                     \
	X(RX_MULTICAST_PACKETS_GOOD)                                                               \
	X(RX_CRC_ERROR_PACKETS)                                                                    \
	X(RX_OVERSIZE_PACKETS_GOOD)                                                                \
	X(RX_LENGTH_ERROR_PACKETS)                                                                 \
	X(RX_PAUSE_PACKETS)                                                                        \
	X(RX_FIFO_OVERFLOW_PACKETS)                                                                \
	X(RX_WATCHDOG_ERROR_PACKETS)                                                               \
	X(RXIPV4_GOOD_PACKETS)                                                                     \
	X(RXIPV4_HEADER_ERROR_PACKETS)                                                             \
	X(RXIPV6_GOOD_PACKETS)                                                                     \
	X(RXIPV6_HEADER_ERROR_PACKETS)                                                             \
	X(RXUDP_ERROR_PACKETS)                                                                     \
	X(RXTCP_ERROR_PACKETS)                                                                     \
	X(RXICMP_ERROR_PACKETS)                                                                    \
	X(RXIPV4_HEADER_ERROR_OCTETS)                                                              \
	X(RXIPV6_HEADER_ERROR_OCTETS)                                                              \
	X(RXUDP_ERROR_OCTETS)                                                                      \
	X(RXTCP_ERROR_OCTETS)                                                                      \
	X(RXICMP_ERROR_OCTETS)                                                                     \
	X(TX_FPE_FRAGMENT_CNTR)                                                                    \
	X(TX_HOLD_REQ_CNTR)                                                                        \
	X(RX_PACKET_ASSEMBLY_ERR_CNTR)                                                             \
	X(RX_PACKET_SMD_ERR_CNTR)                                                                  \
	X(RX_PACKET_ASSEMBLY_OK_CNTR)                                                              \
	X(RX_FPE_FRAGMENT_CNTR)

struct rk3588_gmac_clk {
	const struct device *dev;
	uint16_t id;
};

struct rk3588_gmac_config {
	struct dwmac_config dwmac;
	const struct rk3588_gmac_clk *clocks;
	uint8_t num_clocks;
	int (*platform_init)(const struct device *dev);
	const struct device *sys_grf;
	const struct device *php_grf;
	uint8_t id;
	uint8_t tx_delay;
	uint8_t rx_delay;
	uint8_t conn_type;
	bool clock_input;
	struct reset_dt_spec reset;
};

/* GRF / PHP RGMII programming */

#define RK3588_PHP_CLK_CON1 0x0070U

#define GRF_BIT(nr)     (BIT(nr) | BIT((nr) + 16))
#define GRF_CLR_BIT(nr) BIT((nr) + 16)

#define RK3588_GMAC_CLK_RMII_NOGATE(id) GRF_CLR_BIT(5 * (id) + 1)
#define RK3588_GMAC_CLK_SELECT_IO(id)   GRF_CLR_BIT(5 * (id) + 4)
#define RK3588_GMAC_CLK_SELECT_CRU(id)  GRF_BIT(5 * (id) + 4)
#define RK3588_GMAC_CLK_RGMII_DIV1(id)  (GRF_CLR_BIT(5 * (id) + 2) | GRF_CLR_BIT(5 * (id) + 3))
#define RK3588_GMAC_CLK_RGMII_DIV5(id)  (GRF_BIT(5 * (id) + 2) | GRF_BIT(5 * (id) + 3))
#define RK3588_GMAC_CLK_RGMII_DIV50(id) (GRF_CLR_BIT(5 * (id) + 2) | GRF_BIT(5 * (id) + 3))

#define RK3588_GMAC_PHY_INTF_SEL_RGMII(id)                                                         \
	(GRF_BIT(3 + (id) * 6) | GRF_CLR_BIT(4 + (id) * 6) | GRF_CLR_BIT(5 + (id) * 6))
#define RK3588_GMAC_TXCLK_DLY_ENABLE(id)  GRF_BIT(2 * (id) + 2)
#define RK3588_GMAC_TXCLK_DLY_DISABLE(id) GRF_CLR_BIT(2 * (id) + 2)
#define RK3588_GMAC_RXCLK_DLY_ENABLE(id)  GRF_BIT(2 * (id) + 3)
#define RK3588_GMAC_RXCLK_DLY_DISABLE(id) GRF_CLR_BIT(2 * (id) + 3)
#define RK3588_GMAC_TXCLK_DLY_CFG(val)    (((val) & 0xffU) | (0xffU << 16))
#define RK3588_GMAC_RXCLK_DLY_CFG(val)    ((((val) & 0xffU) << 8) | (0xffU << 24))
/* One step of the delay lines is about 31 ps */
#define RK3588_GMAC_DLY_STEP_PS 31U

#define RK3588_GMAC_TXCLK_RXCLK_DLY_CFG(tx, rx)                                                    \
	(RK3588_GMAC_TXCLK_DLY_CFG(tx) | RK3588_GMAC_RXCLK_DLY_CFG(rx))
#define RK3588_GRF_GMAC_CON7 0x031cU
#define RK3588_GRF_GMAC_CON8 0x0320U
#define RK3588_GRF_GMAC_CON9 0x0324U
#define RK3588_PHP_GMAC_CON0 0x0008U

static void rk3588_gmac_configure_clock_selection(const struct device *php_grf, unsigned int id,
						  bool clock_input)
{
	uint32_t val = RK3588_GMAC_CLK_RMII_NOGATE(id);

	val |= clock_input ? RK3588_GMAC_CLK_SELECT_IO(id) : RK3588_GMAC_CLK_SELECT_CRU(id);

	syscon_write_reg(php_grf, RK3588_PHP_CLK_CON1, val);
}

/*
 * The MAC adds a delay that the PCB does not add, unless its delay is not set
 * or 0. Then the delay is left to the PHY.
 */
static bool rk3588_gmac_adds_tx_delay(const struct rk3588_gmac_config *cfg)
{
	return phy_conn_type_has_tx_delay(cfg->conn_type) && (cfg->tx_delay != 0U);
}

static bool rk3588_gmac_adds_rx_delay(const struct rk3588_gmac_config *cfg)
{
	return phy_conn_type_has_rx_delay(cfg->conn_type) && (cfg->rx_delay != 0U);
}

static void rk3588_gmac_grf_prepare(const struct rk3588_gmac_config *cfg)
{
	unsigned int id = cfg->id;
	uint32_t delay_con;
	uint32_t con7 = 0;

	syscon_write_reg(cfg->php_grf, RK3588_PHP_GMAC_CON0, RK3588_GMAC_PHY_INTF_SEL_RGMII(id));
	syscon_write_reg(cfg->php_grf, RK3588_PHP_CLK_CON1, GRF_CLR_BIT(id * 5U));

	delay_con = (id == 0U) ? RK3588_GRF_GMAC_CON8 : RK3588_GRF_GMAC_CON9;
	syscon_write_reg(cfg->sys_grf, delay_con,
			 RK3588_GMAC_TXCLK_RXCLK_DLY_CFG(cfg->tx_delay, cfg->rx_delay));

	if (rk3588_gmac_adds_tx_delay(cfg)) {
		con7 |= RK3588_GMAC_TXCLK_DLY_ENABLE(id);
	} else {
		con7 |= RK3588_GMAC_TXCLK_DLY_DISABLE(id);
	}

	if (rk3588_gmac_adds_rx_delay(cfg)) {
		con7 |= RK3588_GMAC_RXCLK_DLY_ENABLE(id);
	} else {
		con7 |= RK3588_GMAC_RXCLK_DLY_DISABLE(id);
	}

	syscon_write_reg(cfg->sys_grf, RK3588_GRF_GMAC_CON7, con7);
}

static void rk3588_gmac_grf_set_rgmii_speed(const struct device *php_grf, unsigned int id,
					    enum phy_link_speed speed)
{
	uint32_t clk_div;

	if (PHY_LINK_IS_SPEED_1000M(speed)) {
		clk_div = RK3588_GMAC_CLK_RGMII_DIV1(id);
	} else if (PHY_LINK_IS_SPEED_100M(speed)) {
		clk_div = RK3588_GMAC_CLK_RGMII_DIV5(id);
	} else {
		clk_div = RK3588_GMAC_CLK_RGMII_DIV50(id);
	}

	syscon_write_reg(php_grf, RK3588_PHP_CLK_CON1, clk_div);
}

/* CRU clock helpers */

static int rk3588_gmac_enable_clocks(const struct device *dev)
{
	const struct rk3588_gmac_config *cfg = dev->config;

	for (uint8_t i = 0; i < cfg->num_clocks; i++) {
		const struct rk3588_gmac_clk *clk = &cfg->clocks[i];
		int ret;

		if (!device_is_ready(clk->dev)) {
			LOG_ERR("clock controller not ready");
			return -ENODEV;
		}

		ret = clock_control_on(clk->dev, (clock_control_subsys_t)(uintptr_t)clk->id);
		if (ret < 0) {
			LOG_ERR("failed to enable clock %u (%d)", clk->id, ret);
			return ret;
		}
	}

	return 0;
}

/*
 * The RGMII transmit clock is divided down from the PHP_GRF divider rather
 * than driven by the MAC, so it has to be reprogrammed on every link speed
 * change.
 */
void dwmac_platform_link_speed_changed(const struct device *dev, enum phy_link_speed speed)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct rk3588_gmac_config *cfg = dev->config;

	rk3588_gmac_grf_set_rgmii_speed(cfg->php_grf, cfg->id, speed);
}

/* The delays the MAC adds must not be added by the PHY as well. */
void dwmac_platform_iface_init(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct rk3588_gmac_config *cfg = dev->config;
	bool rx = rk3588_gmac_adds_rx_delay(cfg);
	bool tx = rk3588_gmac_adds_tx_delay(cfg);
	int ret;

	if (!rx && !tx) {
		return;
	}

	ret = phy_set_conn_type(cfg->dwmac.phy_dev,
				phy_conn_type_remove_delay(cfg->conn_type, rx, tx));
	if (ret < 0) {
		LOG_WRN("Failed to set the connection type of the PHY (%d)", ret);
	}
}

/* Bus init and device instances */

int dwmac_bus_init(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct rk3588_gmac_config *cfg = dev->config;
	int ret;

	ret = rk3588_gmac_enable_clocks(dev);
	if (ret < 0) {
		return ret;
	}

	if (!device_is_ready(cfg->reset.dev)) {
		LOG_ERR("reset controller not ready");
		return -ENODEV;
	}

	if (!device_is_ready(cfg->sys_grf) || !device_is_ready(cfg->php_grf)) {
		LOG_ERR("GRF syscon not ready");
		return -ENODEV;
	}

	ret = reset_line_assert_dt(&cfg->reset);
	if (ret < 0) {
		return ret;
	}

	rk3588_gmac_configure_clock_selection(cfg->php_grf, cfg->id, cfg->clock_input);
	rk3588_gmac_grf_prepare(cfg);
	rk3588_gmac_grf_set_rgmii_speed(cfg->php_grf, cfg->id, LINK_FULL_1000BASE);

	ret = reset_line_deassert_dt(&cfg->reset);
	if (ret < 0) {
		return ret;
	}

	/*
	 * The CRU reset and PHP/SYS GRF writes switch the RGMII clock path.
	 * Give the PHY and the transmit clock divider time to settle before
	 * dwmac_probe issues the MAC software reset.
	 */
	k_msleep(1);

	LOG_DBG("GMAC%u bus init done", cfg->id);

	return 0;
}

#define RK3588_GMAC0_REG_ADDR    0xfe1b0000
#define RK3588_GMAC1_REG_ADDR    0xfe1c0000
#define RK3588_GMAC_ID(n)        ((DT_INST_REG_ADDR(n) == RK3588_GMAC0_REG_ADDR) ? 0 : 1)
#define RK3588_GMAC_PTP_CLOCK(n) DEVICE_DT_GET_OR_NULL(DT_INST_CHILD(n, ptp_clock))
#define RK3588_GMAC_PTP_CLK(n)                                                                     \
	((clock_control_subsys_t)(uintptr_t)DT_INST_CLOCKS_CELL_BY_NAME(n, ptp_ref, clkid))
#define RK3588_GMAC_PTP_CFG(n)                                                                     \
	IF_ENABLED(CONFIG_PTP_CLOCK_DWC_MAC,                                                       \
		   (.ptp_clock = RK3588_GMAC_PTP_CLOCK(n), .ptp_clk = RK3588_GMAC_PTP_CLK(n),)     \
	)

#define RK3588_GMAC_CLK_ENTRY(node_id, prop, idx)                                                  \
	{                                                                                          \
		.dev = DEVICE_DT_GET(DT_CLOCKS_CTLR_BY_IDX(node_id, idx)),                         \
		.id = DT_CLOCKS_CELL_BY_IDX(node_id, idx, clkid),                                  \
	}

/* Delay line setting for a delay in picoseconds, 0 if the delay is not set */
#define RK3588_GMAC_DLY(n, prop)                                                                   \
	DIV_ROUND_CLOSEST(DT_INST_PROP_OR(n, prop, 0), RK3588_GMAC_DLY_STEP_PS)

#define RK3588_GMAC_DEFINE(n)                                                                      \
	BUILD_ASSERT(DT_INST_REG_ADDR(n) == RK3588_GMAC0_REG_ADDR ||                               \
			     DT_INST_REG_ADDR(n) == RK3588_GMAC1_REG_ADDR,                         \
		     "unknown RK3588 GMAC register address");                                      \
	BUILD_ASSERT(ETH_DT_INST_CONN_TYPE_IS_RGMII(n),                                            \
		     "RK3588 GMAC requires an RGMII phy-connection-type");                         \
                                                                                                   \
	static struct dwmac_dma_desc __nocache_noinit                                              \
		__aligned(CONFIG_DCACHE_LINE_SIZE) dwmac_tx_descs_##n[NB_TX_DESCS];                \
	static struct dwmac_dma_desc __nocache_noinit                                              \
		__aligned(CONFIG_DCACHE_LINE_SIZE) dwmac_rx_descs_##n[NB_RX_DESCS];                \
                                                                                                   \
	static const struct rk3588_gmac_clk rk3588_gmac_clocks_##n[] = {                           \
		DT_INST_FOREACH_PROP_ELEM_SEP(n, clocks, RK3588_GMAC_CLK_ENTRY, (,))               \
	};                                                                                         \
                                                                                                   \
	DWMAC_MMC_COUNTERS_DEFINE(rk3588_gmac_mmc_##n, RK3588_GMAC_MMC_COUNTERS);                  \
                                                                                                   \
	static int rk3588_gmac_platform_init_##n(const struct device *dev)                         \
	{                                                                                          \
		const struct net_eth_mac_config mac_cfg = NET_ETH_MAC_DT_INST_CONFIG_INIT(n);      \
		struct dwmac_priv *p = dev->data;                                                  \
		uintptr_t tx_phys = k_mem_phys_addr(dwmac_tx_descs_##n);                           \
		uintptr_t rx_phys = k_mem_phys_addr(dwmac_rx_descs_##n);                           \
		int ret;                                                                           \
                                                                                                   \
		p->tx_descs = dwmac_tx_descs_##n;                                                  \
		p->rx_descs = dwmac_rx_descs_##n;                                                  \
		p->tx_descs_phys = (struct dwmac_dma_desc *)tx_phys;                               \
		p->rx_descs_phys = (struct dwmac_dma_desc *)rx_phys;                               \
                                                                                                   \
		IRQ_CONNECT(DT_INST_IRQN(n), DT_INST_IRQ(n, priority), dwmac_isr,                  \
			    DEVICE_DT_INST_GET(n), 0);                                             \
		irq_enable(DT_INST_IRQN(n));                                                       \
                                                                                                   \
		ret = net_eth_mac_load(&mac_cfg, p->mac_addr);                                     \
		if (ret == -ENODATA) {                                                             \
			LOG_DBG("No MAC address configured");                                      \
			return 0;                                                                  \
		}                                                                                  \
		if (ret < 0) {                                                                     \
			LOG_ERR("Failed to load MAC address (%d)", ret);                           \
			return ret;                                                                \
		}                                                                                  \
		return 0;                                                                          \
	}                                                                                          \
                                                                                                   \
	static const struct rk3588_gmac_config rk3588_gmac_config_##n = {                          \
		.dwmac = {                                                                         \
			DEVICE_MMIO_ROM_INIT(DT_DRV_INST(n)),                                      \
			.phy_dev = DEVICE_DT_GET(DT_INST_PHANDLE(n, phy_handle)),                  \
			.clock = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(n)),                            \
			.mac_clk = (clock_control_subsys_t)(uintptr_t)                             \
				DT_INST_CLOCKS_CELL(n, clkid),                                     \
			RK3588_GMAC_PTP_CFG(n)                                                     \
			DWMAC_MMC_CONFIG_INIT(rk3588_gmac_mmc_##n)                                 \
		},                                                                                 \
		.clocks = rk3588_gmac_clocks_##n,                                                  \
		.num_clocks = ARRAY_SIZE(rk3588_gmac_clocks_##n),                                  \
		.platform_init = rk3588_gmac_platform_init_##n,                                    \
		.sys_grf = DEVICE_DT_GET(DT_INST_PHANDLE(n, rockchip_grf)),                        \
		.php_grf = DEVICE_DT_GET(DT_INST_PHANDLE(n, rockchip_php_grf)),                    \
		.id = RK3588_GMAC_ID(n),                                                           \
		.tx_delay = RK3588_GMAC_DLY(n, tx_internal_delay_ps),                              \
		.rx_delay = RK3588_GMAC_DLY(n, rx_internal_delay_ps),                              \
		.conn_type = DT_INST_ENUM_IDX(n, phy_connection_type),                             \
		.clock_input = DT_INST_ENUM_HAS_VALUE(n, clock_in_out, input),                     \
		.reset = RESET_DT_SPEC_INST_GET(n),                                                \
	};                                                                                         \
                                                                                                   \
	static struct dwmac_priv dwmac_instance_##n;

DT_INST_FOREACH_STATUS_OKAY(RK3588_GMAC_DEFINE)

int dwmac_platform_init(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct rk3588_gmac_config *cfg = dev->config;

	DWMAC_REG_WRITE(MAC_CONF, MAC_CONF_DM);
	DWMAC_REG_WRITE(DMA_SYSBUS_MODE, DMA_SYSBUS_MODE_AAL | DMA_SYSBUS_MODE_EAME |
						 DMA_SYSBUS_MODE_FB | DMA_SYSBUS_MODE_BLEN16 |
						 DMA_SYSBUS_MODE_BLEN8 | DMA_SYSBUS_MODE_BLEN4 |
						 FIELD_PREP(DMA_SYSBUS_MODE_RD_OSR_LMT, 7) |
						 FIELD_PREP(DMA_SYSBUS_MODE_WR_OSR_LMT, 3));

	return cfg->platform_init(dev);
}

#define RK3588_GMAC_DEVICE_DEFINE(n)                                                               \
	ETH_NET_DEVICE_DT_INST_DEFINE(n, dwmac_probe, NULL, &dwmac_instance_##n,                   \
				      &rk3588_gmac_config_##n, CONFIG_ETH_INIT_PRIORITY,           \
				      &dwmac_api, NET_ETH_MTU);

DT_INST_FOREACH_STATUS_OKAY(RK3588_GMAC_DEVICE_DEFINE)

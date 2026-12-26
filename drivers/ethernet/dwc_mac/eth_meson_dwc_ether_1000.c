/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT amlogic_meson_g12a_dwmac

#include <zephyr/devicetree/sram.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/syscon.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/sys_io.h>

#include "eth_dwmac_priv.h"

LOG_MODULE_REGISTER(dwmac_plat, CONFIG_ETHERNET_LOG_LEVEL);

#define MAC_INT_MASK   0x3cU
#define MAC_INT_RGSMII BIT(0)

#define HHI_MEM_POWER 0x100U
#define ETH_MEM_POWER GENMASK(3, 2)

#define RGMII_CONTROL_MASK GENMASK(30, 0)
#define RGMII_SELECT       BIT(0)
#define RGMII_TX_DELAY     GENMASK(6, 5)
#define RGMII_CLK_DIV      GENMASK(9, 7)
#define RGMII_TX_ENABLE    BIT(10)
#define RGMII_CLK_ENABLE   BIT(12)
#define RGMII_RX_DELAY     GENMASK(19, 16)
#define RGMII_INPUT_HZ     250000000U
#define RGMII_RATE_TOL     12500U

#define PHY_MUX_CONTROL    0x88U
#define PHY_MUX_ROUTE_MASK (GENMASK(12, 11) | GENMASK(9, 0))

#define CLK_DEV(name) DEVICE_DT_GET(DT_INST_CLOCKS_CTLR_BY_NAME(0, name))
#define CLK_ID(name)  UINT_TO_POINTER(DT_INST_CLOCKS_CELL_BY_NAME(0, name, id))

#define MESON_DMA_RAM_START ((uint64_t)DT_CHOSEN_SRAM_ADDR)
#define MESON_DMA_RAM_SIZE  ((uint64_t)DT_CHOSEN_SRAM_SIZE)
#define MESON_DMA_RAM_END   (MESON_DMA_RAM_START + MESON_DMA_RAM_SIZE)

DWMAC_ASSERT_BUFFER_ALIGNMENT(32);
BUILD_ASSERT(DT_NUM_INST_STATUS_OKAY(DT_DRV_COMPAT) == 1, "Expected one Ethernet MAC");
BUILD_ASSERT(DT_INST_REG_SIZE_BY_NAME(0, mac) >= 0x1058U);
BUILD_ASSERT(DT_INST_REG_SIZE_BY_NAME(0, interface) >= 8U);
BUILD_ASSERT(DT_REG_SIZE(DT_INST_PHANDLE(0, amlogic_phy_mux)) >= PHY_MUX_CONTROL + 4U);
BUILD_ASSERT(DT_INST_ENUM_HAS_VALUE(0, phy_connection_type, rgmii) ||
		     DT_INST_ENUM_HAS_VALUE(0, phy_connection_type, rgmii_id) ||
		     DT_INST_ENUM_HAS_VALUE(0, phy_connection_type, rgmii_rxid) ||
		     DT_INST_ENUM_HAS_VALUE(0, phy_connection_type, rgmii_txid),
	     "External RGMII PHY required");
BUILD_ASSERT(!(DT_INST_ENUM_HAS_VALUE(0, phy_connection_type, rgmii_id) ||
	       DT_INST_ENUM_HAS_VALUE(0, phy_connection_type, rgmii_txid)) ||
		     DT_INST_PROP(0, tx_internal_delay_ps) == 0,
	     "TX delay is supplied by the PHY");
BUILD_ASSERT(!(DT_INST_ENUM_HAS_VALUE(0, phy_connection_type, rgmii_id) ||
	       DT_INST_ENUM_HAS_VALUE(0, phy_connection_type, rgmii_rxid)) ||
		     DT_INST_PROP(0, rx_internal_delay_ps) == 0,
	     "RX delay is supplied by the PHY");
#ifdef CONFIG_MMU
BUILD_ASSERT((uint64_t)CONFIG_KERNEL_VM_BASE == MESON_DMA_RAM_START &&
		     CONFIG_KERNEL_VM_OFFSET == 0 && CONFIG_SRAM_OFFSET == 0,
	     "Meson Ethernet requires permanently identity-mapped RAM");
#endif /* CONFIG_MMU */
BUILD_ASSERT(MESON_DMA_RAM_START <= UINT32_MAX &&
		     MESON_DMA_RAM_SIZE <= UINT32_MAX + 1ULL - MESON_DMA_RAM_START,
	     "Ethernet DMA requires RAM below 4 GiB");
BUILD_ASSERT(!IS_ENABLED(CONFIG_DCACHE) || IS_ENABLED(CONFIG_NOCACHE_MEMORY),
	     "DMA descriptors require uncached memory");

PINCTRL_DT_INST_DEFINE(0);

static int meson_configure_interface(void)
{
	const struct device *clock_dev = CLK_DEV(clkin0);
	mm_reg_t base;
	uint32_t rate;
	uint32_t divisor;
	uint32_t control;
	int ret;

	if (!device_is_ready(clock_dev)) {
		LOG_ERR_DEVICE_NOT_READY(clock_dev);
		return -ENODEV;
	}

	ret = clock_control_get_rate(clock_dev, CLK_ID(clkin0), &rate);
	if (ret != 0) {
		return ret;
	}

	/* The MAC divides this 250 MHz input according to the negotiated speed. */
	divisor = (uint32_t)DIV_ROUND_CLOSEST((uint64_t)rate, RGMII_INPUT_HZ);
	if (divisor < 2U || divisor > 7U) {
		return -ERANGE;
	}
	rate /= divisor;
	if (rate < RGMII_INPUT_HZ - RGMII_RATE_TOL || rate > RGMII_INPUT_HZ + RGMII_RATE_TOL) {
		return -ERANGE;
	}

	device_map(&base, DT_INST_REG_ADDR_BY_NAME(0, interface),
		   DT_INST_REG_SIZE_BY_NAME(0, interface), K_MEM_CACHE_NONE);

	/* Leave AHB arbitration priority unchanged. */
	control = sys_read32(base) & ~RGMII_CONTROL_MASK;
	control |= RGMII_SELECT | RGMII_TX_ENABLE | RGMII_CLK_ENABLE |
		   FIELD_PREP(RGMII_CLK_DIV, divisor) |
		   FIELD_PREP(RGMII_TX_DELAY, DT_INST_PROP(0, tx_internal_delay_ps) / 2000U);
	sys_write32(control, base);

	control = sys_read32(base + 4U) & ~RGMII_RX_DELAY;
	control |= FIELD_PREP(RGMII_RX_DELAY, DT_INST_PROP(0, rx_internal_delay_ps) / 200U);
	sys_write32(control, base + 4U);

	return 0;
}

int dwmac_bus_init(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct dwmac_config *cfg = dev->config;
	const struct device *hhi = DEVICE_DT_GET(DT_INST_PHANDLE(0, amlogic_hhi));
	const struct device *mux = DEVICE_DT_GET(DT_INST_PHANDLE(0, amlogic_phy_mux));
	const struct device *mux_clock = CLK_DEV(phy_mux);
	int ret;

	if (!device_is_ready(cfg->clock)) {
		LOG_ERR_DEVICE_NOT_READY(cfg->clock);
		return -ENODEV;
	}
	if (!device_is_ready(mux_clock)) {
		LOG_ERR_DEVICE_NOT_READY(mux_clock);
		return -ENODEV;
	}
	if (!device_is_ready(hhi)) {
		LOG_ERR_DEVICE_NOT_READY(hhi);
		return -ENODEV;
	}
	if (!device_is_ready(mux)) {
		LOG_ERR_DEVICE_NOT_READY(mux);
		return -ENODEV;
	}

	ret = pinctrl_apply_state(PINCTRL_DT_INST_DEV_CONFIG_GET(0), PINCTRL_STATE_DEFAULT);
	if (ret != 0) {
		return ret;
	}

	ret = clock_control_on(cfg->clock, cfg->mac_clk);
	if (ret != 0 && ret != -EALREADY) {
		return ret;
	}

	ret = syscon_update_bits(hhi, HHI_MEM_POWER, ETH_MEM_POWER, 0U);
	if (ret != 0) {
		return ret;
	}

	ret = clock_control_on(mux_clock, CLK_ID(phy_mux));
	if (ret != 0 && ret != -EALREADY) {
		return ret;
	}

	ret = syscon_update_bits(mux, PHY_MUX_CONTROL, PHY_MUX_ROUTE_MASK, 0U);
	if (ret != 0) {
		return ret;
	}

	ret = meson_configure_interface();
	if (ret != 0) {
		return ret;
	}

	/* The interface mode and endianness are sampled on MAC reset. */
	barrier_dsync_fence_full();
	return 0;
}

#ifdef CONFIG_NOCACHE_MEMORY
#define DESC_MEM __nocache_noinit
#else
#define DESC_MEM __noinit
#endif

static struct dwmac_dma_desc dwmac_tx_descs[NB_TX_DESCS] DESC_MEM __aligned(4);
static struct dwmac_dma_desc dwmac_rx_descs[NB_RX_DESCS] DESC_MEM __aligned(4);

BUILD_ASSERT(MESON_DMA_RAM_SIZE >= sizeof(dwmac_tx_descs) &&
		     MESON_DMA_RAM_SIZE >= sizeof(dwmac_rx_descs),
	     "Ethernet DMA descriptors must fit in RAM");

int dwmac_platform_init(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct net_eth_mac_config mac_cfg = NET_ETH_MAC_DT_INST_CONFIG_INIT(0);
	struct dwmac_priv *p = dev->data;
	int ret;

	if (!IN_RANGE((uint64_t)(uintptr_t)dwmac_tx_descs, MESON_DMA_RAM_START,
		      MESON_DMA_RAM_END - (uint64_t)sizeof(dwmac_tx_descs)) ||
	    !IN_RANGE((uint64_t)(uintptr_t)dwmac_rx_descs, MESON_DMA_RAM_START,
		      MESON_DMA_RAM_END - (uint64_t)sizeof(dwmac_rx_descs))) {
		return -ERANGE;
	}

	p->tx_descs = dwmac_tx_descs;
	p->rx_descs = dwmac_rx_descs;

	DWMAC_REG_WRITE(DWMAC_DMABMR, DWMAC_DMABMR_AAL | DWMAC_DMABMR_FB);

	ret = net_eth_mac_load(&mac_cfg, p->mac_addr);
	if (ret != 0) {
		LOG_ERR("Failed to load MAC address (%d)", ret);
		return ret;
	}

	/* The external PHY reports link changes. Mask the MAC's in-band interrupt. */
	DWMAC_REG_WRITE(MAC_INT_MASK, DWMAC_REG_READ(MAC_INT_MASK) | MAC_INT_RGSMII);

	irq_disable(DT_INST_IRQN(0));
	IRQ_CONNECT(DT_INST_IRQN(0), DT_INST_IRQ(0, priority), dwmac_isr, DEVICE_DT_INST_GET(0), 0);
	irq_enable(DT_INST_IRQN(0));

	return 0;
}

static const struct dwmac_config meson_dwmac_cfg = {
	DEVICE_MMIO_ROM_INIT(DT_DRV_INST(0)),
	.phy_dev = DEVICE_DT_GET(DT_INST_PHANDLE(0, phy_handle)),
	.clock = CLK_DEV(stmmaceth),
	.mac_clk = CLK_ID(stmmaceth),
};

static struct dwmac_priv dwmac_instance;

ETH_NET_DEVICE_DT_INST_DEFINE(0, dwmac_probe, NULL, &dwmac_instance, &meson_dwmac_cfg,
			      CONFIG_ETH_INIT_PRIORITY, &dwmac_api, NET_ETH_MTU);

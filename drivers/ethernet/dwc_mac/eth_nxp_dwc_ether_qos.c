/*
 * Driver for Synopsys DesignWare MAC
 *
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * NXP specific glue.
 */

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(dwmac_plat, CONFIG_ETHERNET_LOG_LEVEL);

#include <zephyr/devicetree.h>

#if DT_HAS_COMPAT_STATUS_OKAY(nxp_s32_gmac)
#define DT_DRV_COMPAT nxp_s32_gmac
#else
#define DT_DRV_COMPAT nxp_enet_qos
#endif

#include <sys/types.h>
#include <zephyr/kernel.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/hwinfo.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/reset.h>
#include <zephyr/sys/crc.h>
#include <zephyr/irq.h>

#if defined(CONFIG_SOC_SERIES_S32K3)
#include <soc.h>
#else
#include <fsl_device_registers.h>
#endif

#include "eth_dwmac_priv.h"

/* The DMA bus master interface is 64-bit AXI on RT11xx, 32-bit AHB elsewhere */
#if defined(CONFIG_SOC_SERIES_IMXRT11XX)
#define DATA_BUS_WIDTH 64
#else
#define DATA_BUS_WIDTH 32
#endif

#if defined(CONFIG_SOC_SERIES_IMXRT11XX)
/*
 * FB limits AXI bursts to the enabled BLEN sizes; with none the DMA cannot
 * drain the RX FIFO at 1 Gbit. OSR_LMT stays at its reset value of 1; a soak
 * with 3 showed memory corruption that was not root-caused.
 */
#define NXP_ETH_DMA_SYSBUS_MODE                                                                    \
	(DMA_SYSBUS_MODE_AAL | DMA_SYSBUS_MODE_FB |                                                \
	 DMA_SYSBUS_MODE_BLEN16 | DMA_SYSBUS_MODE_BLEN8 | DMA_SYSBUS_MODE_BLEN4 |                  \
	 FIELD_PREP(DMA_SYSBUS_MODE_RD_OSR_LMT, 1) | FIELD_PREP(DMA_SYSBUS_MODE_WR_OSR_LMT, 1))
#else
#define NXP_ETH_DMA_SYSBUS_MODE (DMA_SYSBUS_MODE_AAL | DMA_SYSBUS_MODE_FB)
#endif

DWMAC_ASSERT_BUFFER_ALIGNMENT(DATA_BUS_WIDTH);

#if DT_INST_ENUM_HAS_VALUE(0, phy_connection_type, mii)
#define PHY_MODE 0U
#define PHY_INTERNAL 0U
#elif DT_INST_ENUM_HAS_VALUE(0, phy_connection_type, rmii)
#if defined(CONFIG_SOC_SERIES_S32K3)
#define PHY_MODE 2U
#else
#define PHY_MODE 1U
#endif
#define PHY_INTERNAL 0U
#elif DT_INST_ENUM_HAS_VALUE(0, phy_connection_type, internal) && defined(CONFIG_SOC_FAMILY_MCXA)
#define PHY_MODE 0U
#define PHY_INTERNAL 1U
#elif DT_INST_ENUM_HAS_VALUE(0, phy_connection_type, rgmii) &&                                     \
	defined(CONFIG_SOC_SERIES_IMXRT11XX)
#define PHY_MODE 1U
#define PHY_INTERNAL 0U
#else
#error "Unsupported PHY connection type"
#endif

#if defined(CONFIG_SOC_SERIES_MCXE31X) || defined(CONFIG_SOC_SERIES_MCXE32X) ||                    \
	defined(CONFIG_SOC_SERIES_S32K3) || defined(CONFIG_SOC_SERIES_IMXRT11XX)
/* MMC counters present in the controller of each of these series */
#define NXP_ETH_MMC_COUNTERS_BASE(X)                                                               \
	X(TX_OCTET_COUNT_GOOD_BAD)                                                                 \
	X(TX_PACKET_COUNT_GOOD_BAD)                                                                \
	X(TX_BROADCAST_PACKETS_GOOD)                                                               \
	X(TX_MULTICAST_PACKETS_GOOD)                                                               \
	X(TX_64OCTETS_PACKETS_GOOD_BAD)                                                            \
	X(TX_65TO127OCTETS_PACKETS_GOOD_BAD)                                                       \
	X(TX_128TO255OCTETS_PACKETS_GOOD_BAD)                                                      \
	X(TX_256TO511OCTETS_PACKETS_GOOD_BAD)                                                      \
	X(TX_512TO1023OCTETS_PACKETS_GOOD_BAD)                                                     \
	X(TX_1024TOMAXOCTETS_PACKETS_GOOD_BAD)                                                     \
	X(TX_UNICAST_PACKETS_GOOD_BAD)                                                             \
	X(TX_MULTICAST_PACKETS_GOOD_BAD)                                                           \
	X(TX_BROADCAST_PACKETS_GOOD_BAD)                                                           \
	X(TX_UNDERFLOW_ERROR_PACKETS)                                                              \
	X(TX_SINGLE_COLLISION_GOOD_PACKETS)                                                        \
	X(TX_MULTIPLE_COLLISION_GOOD_PACKETS)                                                      \
	X(TX_DEFERRED_PACKETS)                                                                     \
	X(TX_LATE_COLLISION_PACKETS)                                                               \
	X(TX_EXCESSIVE_COLLISION_PACKETS)                                                          \
	X(TX_CARRIER_ERROR_PACKETS)                                                                \
	X(TX_OCTET_COUNT_GOOD)                                                                     \
	X(TX_PACKET_COUNT_GOOD)                                                                    \
	X(TX_EXCESSIVE_DEFERRAL_ERROR)                                                             \
	X(TX_PAUSE_PACKETS)                                                                        \
	X(TX_VLAN_PACKETS_GOOD)                                                                    \
	X(TX_OSIZE_PACKETS_GOOD)                                                                   \
	X(RX_PACKETS_COUNT_GOOD_BAD)                                                               \
	X(RX_OCTET_COUNT_GOOD_BAD)                                                                 \
	X(RX_OCTET_COUNT_GOOD)                                                                     \
	X(RX_BROADCAST_PACKETS_GOOD)                                                               \
	X(RX_MULTICAST_PACKETS_GOOD)                                                               \
	X(RX_CRC_ERROR_PACKETS)                                                                    \
	X(RX_ALIGNMENT_ERROR_PACKETS)                                                              \
	X(RX_RUNT_ERROR_PACKETS)                                                                   \
	X(RX_JABBER_ERROR_PACKETS)                                                                 \
	X(RX_UNDERSIZE_PACKETS_GOOD)                                                               \
	X(RX_OVERSIZE_PACKETS_GOOD)                                                                \
	X(RX_64OCTETS_PACKETS_GOOD_BAD)                                                            \
	X(RX_65TO127OCTETS_PACKETS_GOOD_BAD)                                                       \
	X(RX_128TO255OCTETS_PACKETS_GOOD_BAD)                                                      \
	X(RX_256TO511OCTETS_PACKETS_GOOD_BAD)                                                      \
	X(RX_512TO1023OCTETS_PACKETS_GOOD_BAD)                                                     \
	X(RX_1024TOMAXOCTETS_PACKETS_GOOD_BAD)                                                     \
	X(RX_UNICAST_PACKETS_GOOD)                                                                 \
	X(RX_LENGTH_ERROR_PACKETS)                                                                 \
	X(RX_OUT_OF_RANGE_TYPE_PACKETS)                                                            \
	X(RX_PAUSE_PACKETS)                                                                        \
	X(RX_FIFO_OVERFLOW_PACKETS)                                                                \
	X(RX_VLAN_PACKETS_GOOD_BAD)                                                                \
	X(RX_WATCHDOG_ERROR_PACKETS)                                                               \
	X(RX_RECEIVE_ERROR_PACKETS)                                                                \
	X(RX_CONTROL_PACKETS_GOOD)

/* Energy efficient Ethernet counters */
#define NXP_ETH_MMC_COUNTERS_LPI(X)                                                                \
	X(TX_LPI_USEC_CNTR)                                                                        \
	X(TX_LPI_TRAN_CNTR)                                                                        \
	X(RX_LPI_USEC_CNTR)                                                                        \
	X(RX_LPI_TRAN_CNTR)

/* Receive checksum offload counters */
#define NXP_ETH_MMC_COUNTERS_IPC(X)                                                                \
	X(RXIPV4_GOOD_PACKETS)                                                                     \
	X(RXIPV4_HEADER_ERROR_PACKETS)                                                             \
	X(RXIPV4_NO_PAYLOAD_PACKETS)                                                               \
	X(RXIPV4_FRAGMENTED_PACKETS)                                                               \
	X(RXIPV4_UDP_CHECKSUM_DISABLED_PACKETS)                                                    \
	X(RXIPV6_GOOD_PACKETS)                                                                     \
	X(RXIPV6_HEADER_ERROR_PACKETS)                                                             \
	X(RXIPV6_NO_PAYLOAD_PACKETS)                                                               \
	X(RXUDP_GOOD_PACKETS)                                                                      \
	X(RXUDP_ERROR_PACKETS)                                                                     \
	X(RXTCP_GOOD_PACKETS)                                                                      \
	X(RXTCP_ERROR_PACKETS)                                                                     \
	X(RXICMP_GOOD_PACKETS)                                                                     \
	X(RXICMP_ERROR_PACKETS)                                                                    \
	X(RXIPV4_GOOD_OCTETS)                                                                      \
	X(RXIPV4_HEADER_ERROR_OCTETS)                                                              \
	X(RXIPV4_NO_PAYLOAD_OCTETS)                                                                \
	X(RXIPV4_FRAGMENTED_OCTETS)                                                                \
	X(RXIPV4_UDP_CHECKSUM_DISABLE_OCTETS)                                                      \
	X(RXIPV6_GOOD_OCTETS)                                                                      \
	X(RXIPV6_HEADER_ERROR_OCTETS)                                                              \
	X(RXIPV6_NO_PAYLOAD_OCTETS)                                                                \
	X(RXUDP_GOOD_OCTETS)                                                                       \
	X(RXUDP_ERROR_OCTETS)                                                                      \
	X(RXTCP_GOOD_OCTETS)                                                                       \
	X(RXTCP_ERROR_OCTETS)                                                                      \
	X(RXICMP_GOOD_OCTETS)                                                                      \
	X(RXICMP_ERROR_OCTETS)

/* Frame preemption counters */
#define NXP_ETH_MMC_COUNTERS_FPE(X)                                                                \
	X(TX_FPE_FRAGMENT_CNTR)                                                                    \
	X(TX_HOLD_REQ_CNTR)                                                                        \
	X(RX_PACKET_ASSEMBLY_ERR_CNTR)                                                             \
	X(RX_PACKET_SMD_ERR_CNTR)                                                                  \
	X(RX_PACKET_ASSEMBLY_OK_CNTR)                                                              \
	X(RX_FPE_FRAGMENT_CNTR)

#if defined(CONFIG_SOC_SERIES_IMXRT11XX)
#define NXP_ETH_MMC_COUNTERS(X)                                                                    \
	NXP_ETH_MMC_COUNTERS_BASE(X)                                                               \
	NXP_ETH_MMC_COUNTERS_LPI(X)                                                                \
	NXP_ETH_MMC_COUNTERS_IPC(X)                                                                \
	NXP_ETH_MMC_COUNTERS_FPE(X)
#else
#define NXP_ETH_MMC_COUNTERS(X)                                                                    \
	NXP_ETH_MMC_COUNTERS_BASE(X)                                                               \
	NXP_ETH_MMC_COUNTERS_FPE(X)
#endif

DWMAC_MMC_COUNTERS_DEFINE(nxp_eth_mmc, NXP_ETH_MMC_COUNTERS);
#endif

/*
 * OUI used when devicetree carries no MAC address and one has to be derived
 * from the chip's unique ID. NXP prints a per-board address from this same OUI
 * on the board label, but does not store it anywhere the SoC can read; set
 * local-mac-address in devicetree to use that one instead.
 */
#define NXP_OUI_BYTE_0 0x00
#define NXP_OUI_BYTE_1 0x04
#define NXP_OUI_BYTE_2 0x9f

/* Locally administered address bit of the first MAC octet */
#define ETH_MAC_LAA_BIT 0x02

PINCTRL_DT_INST_DEFINE(0);
static const struct pinctrl_dev_config *eth0_pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(0);

/*
 * The PHY interface selection is sampled when the MAC leaves reset, so the MAC
 * has to be held there while dwmac_bus_init() sets it. MCXE31x, MCXE32x and
 * S32K3 have no reset line, gating the MAC clocks takes that role there
 * instead. RT11xx has none either and latches the selection at the DMA
 * software reset, which dwmac_probe() issues after this function returns.
 */
BUILD_ASSERT(DT_INST_NODE_HAS_PROP(0, resets) || IS_ENABLED(CONFIG_SOC_SERIES_MCXE31X) ||
		     IS_ENABLED(CONFIG_SOC_SERIES_MCXE32X) ||
		     IS_ENABLED(CONFIG_SOC_SERIES_S32K3) ||
		     IS_ENABLED(CONFIG_SOC_SERIES_IMXRT11XX),
	     "Ethernet node is missing the resets property");

/* The mii/rmii cases above are not valid for RT11xx, where INTF_SEL 1 is RGMII. */
BUILD_ASSERT(!IS_ENABLED(CONFIG_SOC_SERIES_IMXRT11XX) ||
		     DT_INST_ENUM_HAS_VALUE(0, phy_connection_type, rgmii),
	     "RT11xx ENET_QOS: only RGMII is supported");

static const struct reset_dt_spec eth_reset = RESET_DT_SPEC_INST_GET_OR(0, {0});

/* The clock controller cell is itself named "name", hence the repetition. */
#define NXP_ETH_CLOCK_SUBSYS(clk)                                                                 \
	(clock_control_subsys_t)DT_INST_CLOCKS_CELL_BY_NAME(0, clk, name)

static const clock_control_subsys_t eth0_clocks[] = {
#if defined(CONFIG_SOC_SERIES_MCXE31X) || defined(CONFIG_SOC_SERIES_MCXE32X) ||                    \
	defined(CONFIG_SOC_SERIES_S32K3)
	NXP_ETH_CLOCK_SUBSYS(tx),
	NXP_ETH_CLOCK_SUBSYS(rx),
#endif
	NXP_ETH_CLOCK_SUBSYS(ptp),
	NXP_ETH_CLOCK_SUBSYS(mac),
};

int dwmac_bus_init(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct dwmac_config *cfg = dev->config;
	int ret;

	/*
	 * Hold the MAC in reset while the pads, the PHY interface and the
	 * clocks are set up: the interface selection is sampled by the MAC
	 * when it leaves reset.
	 */
	if (eth_reset.dev != NULL) {
		ret = reset_line_assert_dt(&eth_reset);
		if (ret != 0) {
			LOG_ERR("Could not assert ethernet reset (%d)", ret);
			return ret;
		}
	}

#if !DT_INST_NODE_HAS_PROP(0, resets)
	/*
	 * MCXE31x, MCXE32x and S32K3 have no reset line for the MAC: its MC_ME block
	 * clock is the only gate, and the MAC leaves reset when that clock is
	 * turned on. Gate the clocks off here in case they were left on, so
	 * that the interface selection below is in place before the loop turns
	 * them on again.
	 */
	for (size_t n = 0; n < ARRAY_SIZE(eth0_clocks); n++) {
		ret = clock_control_off(cfg->clock, eth0_clocks[n]);
		if (ret != 0) {
			LOG_ERR("Failed to disable ethernet clock #%zu (%d)", n, ret);
			return ret;
		}
	}
#endif

	/* Mux the pads first: the clocks below are derived from what they carry. */
	ret = pinctrl_apply_state(eth0_pcfg, PINCTRL_STATE_DEFAULT);
	if (ret < 0) {
		LOG_ERR("Could not configure ethernet pins");
		return ret;
	}

	/* Select the PHY interface. */
#if defined(CONFIG_SOC_SERIES_MCXE31X) || defined(CONFIG_SOC_SERIES_MCXE32X)
	DCM_GPR->DCMRWF1 = (DCM_GPR->DCMRWF1 & ~DCM_GPR_DCMRWF1_RMII_MII_SEL_MASK) |
			   DCM_GPR_DCMRWF1_RMII_MII_SEL(PHY_MODE);
#elif defined(CONFIG_SOC_SERIES_S32K3)
	IP_DCM_GPR->DCMRWF1 = (IP_DCM_GPR->DCMRWF1 & ~DCM_GPR_DCMRWF1_EMAC_CONF_SEL_MASK) |
			      DCM_GPR_DCMRWF1_EMAC_CONF_SEL(PHY_MODE);
#elif defined(CONFIG_SOC_FAMILY_MCXN)
	SYSCON->ENET_PHY_INTF_SEL =
		(SYSCON->ENET_PHY_INTF_SEL & ~SYSCON_ENET_PHY_INTF_SEL_PHY_SEL_MASK) |
		SYSCON_ENET_PHY_INTF_SEL_PHY_SEL(PHY_MODE);
#elif defined(CONFIG_SOC_FAMILY_MCXA)
	SYSCON->ENET_CTRL =
		(SYSCON->ENET_CTRL &
		 ~(SYSCON_ENET_CTRL_PHY_INTF_MASK | SYSCON_ENET_CTRL_PHY_SEL_MASK)) |
		SYSCON_ENET_CTRL_PHY_INTF(PHY_MODE) | SYSCON_ENET_CTRL_PHY_SEL(PHY_INTERNAL);
#elif defined(CONFIG_SOC_SERIES_LPC54XXX)
	SYSCON->ETHPHYSEL = (SYSCON->ETHPHYSEL & ~SYSCON_ETHPHYSEL_PHY_SEL_MASK) |
			    SYSCON_ETHPHYSEL_PHY_SEL(PHY_MODE);
#elif defined(CONFIG_SOC_SERIES_IMXRT11XX)
	IOMUXC_GPR->GPR6 = (IOMUXC_GPR->GPR6 & ~IOMUXC_GPR_GPR6_ENET_QOS_INTF_SEL_MASK) |
			   IOMUXC_GPR_GPR6_ENET_QOS_INTF_SEL(PHY_MODE);
#endif

	for (size_t n = 0; n < ARRAY_SIZE(eth0_clocks); n++) {
		ret = clock_control_on(cfg->clock, eth0_clocks[n]);
		if (ret != 0) {
			LOG_ERR("Failed to enable ethernet clock #%zu (%d)", n, ret);
			return ret;
		}
	}

	if (eth_reset.dev != NULL) {
		ret = reset_line_deassert_dt(&eth_reset);
		if (ret != 0) {
			LOG_ERR("Could not deassert ethernet reset (%d)", ret);
			return ret;
		}
	}

	return 0;
}

#define DESCRIPTOR_ALIGNMENT ((DATA_BUS_WIDTH) / (BITS_PER_BYTE))
#if defined(CONFIG_NOCACHE_MEMORY)
#define __desc_mem __nocache __aligned(DESCRIPTOR_ALIGNMENT)
#else
/*
 * The core driver maintains the cache for the packet buffers but not for the
 * descriptors, so those have to live in memory the DMA and the CPU see alike.
 */
BUILD_ASSERT(!IS_ENABLED(CONFIG_DCACHE),
	     "DMA descriptors would be cached; enable CONFIG_ARM_MPU to get a nocache region");
#define __desc_mem __aligned(DESCRIPTOR_ALIGNMENT)
#endif

/* Descriptor rings in uncached memory */
static struct dwmac_dma_desc dwmac_tx_descs[NB_TX_DESCS] __desc_mem;
static struct dwmac_dma_desc dwmac_rx_descs[NB_RX_DESCS] __desc_mem;

static int nxp_load_mac_addr(const struct net_eth_mac_config *cfg, uint8_t *mac_addr)
{
	uint8_t unique_device_id[16] = {0};
	ssize_t uuid_length;
	uint32_t hash;
	int ret;

	ret = net_eth_mac_load(cfg, mac_addr);
	if (ret != -ENODATA) {
		if (ret < 0) {
			LOG_ERR("Failed to load MAC address (%d)", ret);
		}

		return ret;
	}

	/*
	 * Nothing defined by the user, hash the chip's unique ID. Note this is
	 * not universally unique, it just is probably unique on a network.
	 */
	uuid_length = hwinfo_get_device_id(unique_device_id,
					   sizeof(unique_device_id));
	if (uuid_length <= 0) {
		/*
		 * Hashing the empty buffer would give every affected board the
		 * same address, so refuse rather than hand out a duplicate.
		 */
		return (uuid_length < 0) ? (int)uuid_length : -ENODATA;
	}

	hash = crc24_pgp(unique_device_id, (size_t)uuid_length);

	/* Setting LAA bit because it is not guaranteed universally unique */
	mac_addr[0] = NXP_OUI_BYTE_0 | ETH_MAC_LAA_BIT;
	mac_addr[1] = NXP_OUI_BYTE_1;
	mac_addr[2] = NXP_OUI_BYTE_2;
	mac_addr[3] = FIELD_GET(0xFF0000, hash);
	mac_addr[4] = FIELD_GET(0x00FF00, hash);
	mac_addr[5] = FIELD_GET(0x0000FF, hash);

	return 0;
}

#define NXP_ETH_IRQ_CONNECT(name)                                                                  \
	do {                                                                                       \
		IRQ_CONNECT(DT_INST_IRQ_BY_NAME(0, name, irq),                                     \
			    DT_INST_IRQ_BY_NAME(0, name, priority), dwmac_isr,                     \
			    DEVICE_DT_INST_GET(0), 0);                                             \
		irq_enable(DT_INST_IRQ_BY_NAME(0, name, irq));                                     \
	} while (0)

int dwmac_platform_init(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct net_eth_mac_config mac_cfg = NET_ETH_MAC_DT_INST_CONFIG_INIT(0);
	struct dwmac_priv *p = dev->data;

	p->tx_descs = dwmac_tx_descs;
	p->rx_descs = dwmac_rx_descs;

	/* basic configuration for this platform */
	DWMAC_REG_WRITE(MAC_CONF,
			MAC_CONF_PS |
			MAC_CONF_FES |
			MAC_CONF_DM);
	DWMAC_REG_WRITE(DMA_SYSBUS_MODE, NXP_ETH_DMA_SYSBUS_MODE);

	/* Set up IRQs (still masked for now) */
#if defined(CONFIG_SOC_SERIES_MCXE31X) || defined(CONFIG_SOC_SERIES_MCXE32X) ||                    \
	defined(CONFIG_SOC_SERIES_S32K3)
	/*
	 * The MAC raises DMA transfer completion on the dedicated tx/rx
	 * lines and everything else on the common line, so all three share
	 * the same handler.
	 */
	NXP_ETH_IRQ_CONNECT(common);
	NXP_ETH_IRQ_CONNECT(tx);
	NXP_ETH_IRQ_CONNECT(rx);
#elif defined(CONFIG_SOC_FAMILY_MCXN) || defined(CONFIG_SOC_FAMILY_MCXA) ||                        \
	defined(CONFIG_SOC_SERIES_LPC54XXX) || defined(CONFIG_SOC_SERIES_IMXRT11XX)
	NXP_ETH_IRQ_CONNECT(mac);
#endif

	return nxp_load_mac_addr(&mac_cfg, p->mac_addr);
}

/* Our private device instance */
static const struct dwmac_config dwmac_config = {
	DEVICE_MMIO_ROM_INIT(DT_DRV_INST(0)),
	.phy_dev = DEVICE_DT_GET_OR_NULL(DT_INST_PHANDLE(0, phy_handle)),
	.clock = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(0)),
	.mac_clk = NXP_ETH_CLOCK_SUBSYS(mac),
#if defined(CONFIG_PTP_CLOCK_DWC_MAC)
	.ptp_clock = DEVICE_DT_GET(DT_INST_CHILD(0, ptp_clock)),
	.ptp_clk = NXP_ETH_CLOCK_SUBSYS(ptp),
#endif
#if defined(NXP_ETH_MMC_COUNTERS)
	DWMAC_MMC_CONFIG_INIT(nxp_eth_mmc)
#endif
};

static struct dwmac_priv dwmac_instance;

ETH_NET_DEVICE_DT_INST_DEFINE(0,
			      dwmac_probe,
			      NULL,
			      &dwmac_instance,
			      &dwmac_config,
			      CONFIG_ETH_INIT_PRIORITY,
			      &dwmac_api,
			      NET_ETH_MTU);

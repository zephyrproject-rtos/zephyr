/*
 * Driver for Synopsys DesignWare MAC
 *
 * Copyright (c) 2021 BayLibre SAS
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Definitions in this file are based on:
 *
 *   DesignWare Cores Ethernet Quality-of-Service Databook
 *   Version 5.10a, December 2017
 */

#ifndef ZEPHYR_DRIVERS_ETHERNET_ETH_DWMAC_PRIV_H_
#define ZEPHYR_DRIVERS_ETHERNET_ETH_DWMAC_PRIV_H_

#include <zephyr/devicetree.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/phy.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/time_units.h>

/*
 * Common checks
 */

/*
 * If a data cache is enabled, cache line size must be configured to a non-zero
 * value for this driver to work correctly.
 */
#if CONFIG_DCACHE
#if (CONFIG_DCACHE_LINE_SIZE+0 == 0)
#error "CONFIG_DCACHE_LINE_SIZE must be configured to a non-zero value"
#endif
#endif

/*
 * The DMA imposes certain constraints on the buffers:
 * 1. The DMA can only perform accesses with the data bus width. Even though buffers can start on
 *    any address, other data in the first and last words of the buffer may be corrupted. To
 *    avoid this, we require buffers to be aligned to the data bus width and their size to be a
 *    multiple of the data bus width.
 * 2. If a data cache is enabled, buffers must also be aligned to the cache line size and their
 *    size must be a multiple of the cache line size. This is because for cache management, cache
 *    lines are invalidated, so if a buffer is not aligned to cache line size, the first and last
 *    cache line of the buffer may contain other data, which can be corrupted when invalidated.
 */
#define DWMAC_ASSERT_BUFFER_ALIGNMENT(bus_width)                                                   \
	BUILD_ASSERT(                                                                              \
		((CONFIG_NET_BUF_DATA_SIZE) % MAX(                                                 \
			((bus_width) / 8),                                                         \
			COND_CODE_1(CONFIG_DCACHE, (CONFIG_DCACHE_LINE_SIZE), (0))                 \
		)) == 0, "CONFIG_NET_BUF_DATA_SIZE must be a multiple of the data bus width or "   \
			 "cache line size"                                                         \
	);                                                                                         \
	BUILD_ASSERT(                                                                              \
		COND_CODE_0(CONFIG_NET_BUF_ALIGNMENT, (sizeof(void *)), (CONFIG_NET_BUF_ALIGNMENT))\
		>= MAX(                                                                            \
			((bus_width) / 8),                                                         \
			COND_CODE_1(CONFIG_DCACHE, (CONFIG_DCACHE_LINE_SIZE), (0))                 \
		), "CONFIG_NET_BUF_ALIGNMENT must be at least the data bus width or cache line"    \
		   "size"                                                                          \
	);                                                                                         \
	IF_ENABLED(CONFIG_DCACHE, (                                                                \
		BUILD_ASSERT(                                                                      \
			(CONFIG_NET_BUF_ALIGNMENT) % (CONFIG_DCACHE_LINE_SIZE) == 0,               \
			"CONFIG_NET_BUF_ALIGNMENT must be a multiple of the data cache line size"  \
		)                                                                                  \
	));

/*
 * Global driver parameters
 */

/* number of hardware descriptors in uncached memory */
#define NB_TX_DESCS		CONFIG_DWMAC_NB_TX_DESCS
#define NB_RX_DESCS		CONFIG_DWMAC_NB_RX_DESCS

/*
 * The devicetree node of the first MAC instance. The snps,dwmac properties
 * are assumed to be the same for all instances.
 */

BUILD_ASSERT(DT_HAS_COMPAT_STATUS_OKAY(snps_dwmac),
	     "No device tree node with compatible \"snps,dwmac\" found");

#define DWMAC_DT_NODE DT_INST(0, snps_dwmac)

/* multicast filter capabilities of the hardware */
#define DWMAC_MULTICAST_FILTER_BINS	DT_PROP_OR(DWMAC_DT_NODE, snps_multicast_filter_bins, 0)
#define DWMAC_PERFECT_FILTER_ENTRIES	DT_PROP(DWMAC_DT_NODE, snps_perfect_filter_entries)
/* MAC address entry 0 holds the station address */
#define DWMAC_MULTICAST_PERFECT_SLOTS	(DWMAC_PERFECT_FILTER_ENTRIES - 1)

/* DMA configuration */
#define DWMAC_DMA_PBL		DT_PROP_OR(DWMAC_DT_NODE, snps_pbl, 8)
#define DWMAC_DMA_TXPBL		DT_PROP_OR(DWMAC_DT_NODE, snps_txpbl, DWMAC_DMA_PBL)
#define DWMAC_DMA_RXPBL		DT_PROP_OR(DWMAC_DT_NODE, snps_rxpbl, DWMAC_DMA_PBL)
#define DWMAC_DMA_PBLX8		(!DT_PROP(DWMAC_DT_NODE, snps_no_pbl_x8))
#define DWMAC_DMA_AAL		DT_PROP(DWMAC_DT_NODE, snps_aal)
#define DWMAC_DMA_FIXED_BURST	DT_PROP(DWMAC_DT_NODE, snps_fixed_burst)
#define DWMAC_DMA_MIXED_BURST	DT_PROP(DWMAC_DT_NODE, snps_mixed_burst)
/*
 * Threshold mode if forced. Otherwise RX is store and forward, and TX is too
 * if forced or if the checksum insertion needs the whole frame in the FIFO.
 */
#define DWMAC_DMA_RX_SF		(!DT_PROP(DWMAC_DT_NODE, snps_force_thresh_dma_mode))
#define DWMAC_DMA_TX_SF                                                                            \
	(DWMAC_DMA_RX_SF && (DT_PROP(DWMAC_DT_NODE, snps_force_sf_dma_mode) ||                     \
			     IS_ENABLED(CONFIG_ETH_DWC_ETHER_TX_HW_CHECKSUM_EN)))

/* FIFO thresholds in bytes and their TTC and RTC field values, -1 if not supported */
#define DWMAC_DMA_TX_THRESHOLD	DT_PROP(DWMAC_DT_NODE, snps_tx_threshold)
#define DWMAC_DMA_RX_THRESHOLD	DT_PROP(DWMAC_DT_NODE, snps_rx_threshold)
#ifdef CONFIG_ETH_DWC_ETHER_QOS_CORE
#define DWMAC_DMA_TTC_VAL                                                                          \
	((DWMAC_DMA_TX_THRESHOLD == 32) ? 0 : (DWMAC_DMA_TX_THRESHOLD == 64) ? 1 :                 \
	 (DWMAC_DMA_TX_THRESHOLD == 96) ? 2 : (DWMAC_DMA_TX_THRESHOLD == 128) ? 3 :                \
	 (DWMAC_DMA_TX_THRESHOLD == 192) ? 4 : (DWMAC_DMA_TX_THRESHOLD == 256) ? 5 :               \
	 (DWMAC_DMA_TX_THRESHOLD == 384) ? 6 : (DWMAC_DMA_TX_THRESHOLD == 512) ? 7 : -1)
#else
#define DWMAC_DMA_TTC_VAL                                                                          \
	((DWMAC_DMA_TX_THRESHOLD == 64) ? 0 : (DWMAC_DMA_TX_THRESHOLD == 128) ? 1 :                \
	 (DWMAC_DMA_TX_THRESHOLD == 192) ? 2 : (DWMAC_DMA_TX_THRESHOLD == 256) ? 3 :               \
	 (DWMAC_DMA_TX_THRESHOLD == 40) ? 4 : (DWMAC_DMA_TX_THRESHOLD == 32) ? 5 :                 \
	 (DWMAC_DMA_TX_THRESHOLD == 24) ? 6 : (DWMAC_DMA_TX_THRESHOLD == 16) ? 7 : -1)
#endif
BUILD_ASSERT(DWMAC_DMA_TTC_VAL >= 0, "snps,tx-threshold is not supported by this core");
/* the RTC field has the same encoding in both cores */
#define DWMAC_DMA_RTC_VAL                                                                          \
	((DWMAC_DMA_RX_THRESHOLD == 64) ? 0 : (DWMAC_DMA_RX_THRESHOLD == 32) ? 1 :                 \
	 (DWMAC_DMA_RX_THRESHOLD == 96) ? 2 : 3)

/* stack size for RX refill thread */
#define RX_REFILL_STACK_SIZE	1024

/*
 * Common structure definitions
 */

/* hardware descriptor representation */
struct dwmac_dma_desc {
	uint32_t des0;
	uint32_t des1;
	uint32_t des2;
	uint32_t des3;
#ifdef CONFIG_ETH_DWC_ETHER_1000_CORE_EDFE
	uint32_t des4;
	uint32_t des5;
	uint32_t des6;
	uint32_t des7;
#endif
};

/* our private instance structure */
struct dwmac_config {
	DEVICE_MMIO_ROM;
	const struct device *phy_dev;
	const struct device *clock;
	const clock_control_subsys_t mac_clk;
#if defined(CONFIG_PTP_CLOCK_DWC_MAC)
	const struct device *ptp_clock;
	const clock_control_subsys_t ptp_clk;
#endif
#if defined(CONFIG_NET_STATISTICS_ETHERNET_VENDOR)
	/* MMC counter registers, one per entry of mmc_vendor */
	const uint16_t *mmc_regs;
	/* vendor specific statistics, terminated by a NULL key */
	struct net_stats_eth_vendor *mmc_vendor;
#endif
};

struct dwmac_priv {
	DEVICE_MMIO_RAM;
	struct net_if *iface;

	uint8_t mac_addr[6];

	uint32_t feature0;
#ifdef CONFIG_ETH_DWC_ETHER_QOS_CORE
	uint32_t feature1;
	uint32_t feature2;
	uint32_t feature3;
#endif

#if defined(CONFIG_NET_STATISTICS_ETHERNET)
	struct net_stats_eth stats;
#endif

	struct dwmac_dma_desc *tx_descs, *rx_descs;
	struct k_sem free_tx_descs, free_rx_descs;
	unsigned int tx_desc_head, tx_desc_tail;
	unsigned int rx_desc_head, rx_desc_tail;

#ifdef CONFIG_MMU
	struct dwmac_dma_desc *tx_descs_phys, *rx_descs_phys;
#endif

	struct net_buf *rx_frags[NB_RX_DESCS]; /* index shared with rx_descs */

	struct net_pkt *rx_pkt;
	uint16_t rx_bytes;

	struct k_fifo tx_queue;

	K_KERNEL_STACK_MEMBER(rx_refill_thread_stack, RX_REFILL_STACK_SIZE);
	struct k_thread rx_refill_thread;

	struct k_spinlock spinlock;

#ifdef CONFIG_ETH_DWC_ETHER_QOS_CORE
	/* given by the MAC interrupt when an MDIO transaction completes */
	struct k_sem mdio_done;
#endif
};

/*
 * Handy register accessors
 */

#define DWMAC_REG_READ(r) sys_read32(DEVICE_MMIO_GET(dev) + (r))
#define DWMAC_REG_WRITE(r, v) sys_write32((v), DEVICE_MMIO_GET(dev) + (r))

/*
 * PTP register definitions shared between the DWMAC core drivers and the
 * dedicated PTP clock child device.
 */
#if defined(CONFIG_ETH_DWC_ETHER_QOS_CORE)
#define DWMAC_PTP_MACTSCR  0x0b00
#define DWMAC_PTP_MACSSIR  0x0b04
#define DWMAC_PTP_MACSTSR  0x0b08
#define DWMAC_PTP_MACSTNR  0x0b0c
#define DWMAC_PTP_MACSTSUR 0x0b10
#define DWMAC_PTP_MACSTNUR 0x0b14
#define DWMAC_PTP_MACTSAR  0x0b18
#define DWMAC_PTP_MACPPSCR 0x0b70

#define DWMAC_PTP_CTRL_REG        DWMAC_PTP_MACTSCR
#define DWMAC_PTP_SSINC_REG       DWMAC_PTP_MACSSIR
#define DWMAC_PTP_SEC_UPDATE_REG  DWMAC_PTP_MACSTSUR
#define DWMAC_PTP_NSEC_UPDATE_REG DWMAC_PTP_MACSTNUR
#define DWMAC_PTP_SEC_REG         DWMAC_PTP_MACSTSR
#define DWMAC_PTP_NSEC_REG        DWMAC_PTP_MACSTNR
#define DWMAC_PTP_ADDEND_REG      DWMAC_PTP_MACTSAR
#define DWMAC_PTP_PPSCR_REG       DWMAC_PTP_MACPPSCR

#define DWMAC_PTP_SSINC_SHIFT 16
#else
#define DWMAC_PTP_PTPTSCR  0x0700
#define DWMAC_PTP_PTPSSIR  0x0704
#define DWMAC_PTP_PTPTSHR  0x0708
#define DWMAC_PTP_PTPTSLR  0x070c
#define DWMAC_PTP_PTPTSHUR 0x0710
#define DWMAC_PTP_PTPTSLUR 0x0714
#define DWMAC_PTP_PTPTSAR  0x0718
#define DWMAC_PTP_PTPPPSCR 0x072c

#define DWMAC_PTP_CTRL_REG        DWMAC_PTP_PTPTSCR
#define DWMAC_PTP_SSINC_REG       DWMAC_PTP_PTPSSIR
#define DWMAC_PTP_SEC_UPDATE_REG  DWMAC_PTP_PTPTSHUR
#define DWMAC_PTP_NSEC_UPDATE_REG DWMAC_PTP_PTPTSLUR
#define DWMAC_PTP_SEC_REG         DWMAC_PTP_PTPTSHR
#define DWMAC_PTP_NSEC_REG        DWMAC_PTP_PTPTSLR
#define DWMAC_PTP_ADDEND_REG      DWMAC_PTP_PTPTSAR
#define DWMAC_PTP_PPSCR_REG       DWMAC_PTP_PTPPPSCR

#define DWMAC_PTP_SSINC_SHIFT 0
#endif

#define DWMAC_PTP_PPSCR_PPSCTRL   GENMASK(3, 0)

#define DWMAC_PTP_CTRL_ENABLE			BIT(0)
#define DWMAC_PTP_CTRL_FINE_UPDATE		BIT(1)
#define DWMAC_PTP_CTRL_TIME_INIT		BIT(2)
#define DWMAC_PTP_CTRL_TIME_UPDATE		BIT(3)
#define DWMAC_PTP_CTRL_ADDEND_UPDATE		BIT(5)
#define DWMAC_PTP_CTRL_ALL_RX			BIT(8)
#define DWMAC_PTP_CTRL_ROLLOVER			BIT(9)
#define DWMAC_PTP_CTRL_PTPV2			BIT(10)
#define DWMAC_PTP_CTRL_L2			BIT(11)
#define DWMAC_PTP_CTRL_IPV6			BIT(12)
#define DWMAC_PTP_CTRL_IPV4			BIT(13)
#define DWMAC_PTP_CTRL_SNAPTYPSEL		GENMASK(17, 16)
/* all event messages, from core version 3.70 on */
#define DWMAC_PTP_CTRL_SNAPTYPSEL_EVENT		1
/* all event messages, before core version 3.70 (P2P transparent clock node) */
#define DWMAC_PTP_CTRL_SNAPTYPSEL_P2P_TC	3
#define DWMAC_PTP_NSEC_UPDATE_ADDSUB		BIT(31)

/*
 * Rate of the sub-second field of the system time and of the timestamps in
 * the DMA descriptors. In binary rollover mode it counts in units of 2^-31 s
 * and wraps into the seconds field after 2^31 - 1. In digital rollover mode
 * it counts nanoseconds and the conversions below are the identity.
 */
#define DWMAC_PTP_SUBSEC_PER_SEC                                                                   \
	(IS_ENABLED(CONFIG_PTP_CLOCK_DWC_MAC_DIGITAL_ROLLOVER) ? NSEC_PER_SEC : BIT(31))

/* truncates, so a full sub-second field never rounds up to NSEC_PER_SEC */
#define DWMAC_PTP_SUBSEC_TO_NS(subsec)                                                             \
	z_tmcvt_32(subsec, DWMAC_PTP_SUBSEC_PER_SEC, Z_HZ_ns, true, false, false)
#define DWMAC_PTP_NS_TO_SUBSEC(ns)                                                                 \
	z_tmcvt_32(ns, Z_HZ_ns, DWMAC_PTP_SUBSEC_PER_SEC, true, false, false)

/*
 * Shared declarations between core and platform glue code
 */

int dwmac_probe(const struct device *dev);
int dwmac_bus_init(const struct device *dev);
int dwmac_platform_init(const struct device *dev);
void dwmac_setup_multicast_filter(const struct device *dev, const struct ethernet_filter *filter);
void dwmac_isr(const struct device *ddev);
/*
 * Called by the QoS core whenever the PHY reports a link at a new speed, after
 * MAC_CONF has been updated. Platforms feeding the MAC from a speed-dependent
 * clock, as RGMII ones typically do, override this to retune that clock. The
 * default implementation does nothing.
 */
void dwmac_platform_link_speed_changed(const struct device *dev, enum phy_link_speed speed);
#if defined(CONFIG_PTP_CLOCK_DWC_MAC)
const struct device *dwmac_get_ptp_clock(const struct device *dev, struct net_if *iface);
#endif
extern const struct ethernet_driver_api dwmac_api;

/*
 * MAC Register Definitions
 */

#ifdef CONFIG_ETH_DWC_ETHER_QOS_CORE

/* 17.1.1 */

#define MAC_CONF				0x0000

#define MAC_CONF_ARPEN					BIT(31)
#define MAC_CONF_SARC				GENMASK(30, 28)
#define MAC_CONF_IPC				BIT(27)
#define MAC_CONF_IPG				GENMASK(26, 24)
#define MAC_CONF_GPSLCE				BIT(23)
#define MAC_CONF_S2KP				BIT(22)
#define MAC_CONF_CST				BIT(21)
#define MAC_CONF_ACS				BIT(20)
#define MAC_CONF_WD				BIT(19)
#define MAC_CONF_BE				BIT(18)
#define MAC_CONF_JD				BIT(17)
#define MAC_CONF_JE				BIT(16)
#define MAC_CONF_PS				BIT(15)
#define MAC_CONF_FES				BIT(14)
#define MAC_CONF_DM				BIT(13)
#define MAC_CONF_LM				BIT(12)
#define MAC_CONF_ECRSFD				BIT(11)
#define MAC_CONF_DO				BIT(10)
#define MAC_CONF_DCRS				BIT(9)
#define MAC_CONF_DR				BIT(8)
#define MAC_CONF_BL				GENMASK(6, 5)
#define MAC_CONF_DC				BIT(4)
#define MAC_CONF_PRELEN				GENMASK(3, 2)
#define MAC_CONF_TE				BIT(1)
#define MAC_CONF_RE				BIT(0)

/* 17.1.2 */

#define MAC_EXT_CONF				0x0004

#define MAC_EXT_CONF_FHE			BIT(31)
#define MAC_EXT_CONF_EIPG			GENMASK(29, 25)
#define MAC_EXT_CONF_EIPGEN			BIT(24)
#define MAC_EXT_CONF_HDSMS			GENMASK(22, 20)
#define MAC_EXT_CONF_PDC			BIT(19)
#define MAC_EXT_CONF_USP			BIT(18)
#define MAC_EXT_CONF_SPEN			BIT(17)
#define MAC_EXT_CONF_DCRCC			BIT(16)
#define MAC_EXT_CONF_GPSL			GENMASK(13, 0)

/* 17.1.3 */

#define MAC_PKT_FILTER				0x0008

#define MAC_PKT_FILTER_RA			BIT(31)
#define MAC_PKT_FILTER_DNTU			BIT(21)
#define MAC_PKT_FILTER_IPFE			BIT(20)
#define MAC_PKT_FILTER_VTFE			BIT(16)
#define MAC_PKT_FILTER_HPF			it(10)
#define MAC_PKT_FILTER_SAF			BIT(9)
#define MAC_PKT_FILTER_SAIF			BIT(8)
#define MAC_PKT_FILTER_PCF			GENMASK(7, 6)
#define MAC_PKT_FILTER_DBF			BIT(5)
#define MAC_PKT_FILTER_PM			BIT(4)
#define MAC_PKT_FILTER_DAIF			BIT(3)
#define MAC_PKT_FILTER_HMC			BIT(2)
#define MAC_PKT_FILTER_HUC			BIT(1)
#define MAC_PKT_FILTER_PR			BIT(0)

/* 17.1.4 */

#define MAC_WDOG_TIMEOUT			0x000c

#define MAC_WDOG_TIMEOUT_PWE			BIT(8)
#define MAC_WDOG_TIMEOUT_WTO			GENMASK(3, 0)

/* 17.1.5 ... 17.1.12 */

#define MAC_HASH_TABLE(n)			(0x0010 + 4 * (n))

/* 17.1.13 */

#define MAC_VLAN_TAG				0x0050

/* 17.1.14 */

#define MAC_VLAN_TAG_CTRL			0x0050

#define MAC_VLAN_TAG_CTRL_EIVLRXS		BIT(31)
#define MAC_VLAN_TAG_CTRL_EIVLS			GENMASK(29, 28)
#define MAC_VLAN_TAG_CTRL_ERIVLT		BIT(27)
#define MAC_VLAN_TAG_CTRL_EDVLP			BIT(26)
#define MAC_VLAN_TAG_CTRL_VTHM			BIT(25)
#define MAC_VLAN_TAG_CTRL_EVLRXS		BIT(24)
#define MAC_VLAN_TAG_CTRL_EVLS			GENMASK(22, 21)
#define MAC_VLAN_TAG_CTRL_DOVLTC		BIT(20)
#define MAC_VLAN_TAG_CTRL_ERSVLM		BIT(19)
#define MAC_VLAN_TAG_CTRL_ESVL			BIT(18)
#define MAC_VLAN_TAG_CTRL_VTIM			BIT(17)
#define MAC_VLAN_TAG_CTRL_ETV			BIT(16)
#define MAC_VLAN_TAG_CTRL_VL			GENMASK(15, 0)
#define MAC_VLAN_TAG_CTRL_OFS			GENMASK(6, 2)
#define MAC_VLAN_TAG_CTRL_CT			BIT(1)
#define MAC_VLAN_TAG_CTRL_OB			BIT(0)

/* 17.1.15 */

#define MAC_VLAN_TAG_DATA			0x0054

/* 17.1.17 */

#define MAC_VLAN_HASH_TBL			0x0058

/* 17.1.19 */

#define MAC_VLAN_INCL				0x0060

/* 17.1.20 */

#define MAC_INNER_VLAN_INCL			0x0064

/* 17.1.21 */

#define MAC_Qn_TX_FLOW_CTRL(n)			(0x0070 + 4 * (n))

#define MAC_Qn_TX_FLOW_CTRL_PT			GENMASK(31, 16)
#define MAC_Qn_TX_FLOW_CTRL_DZPQ		BIT(7)
#define MAC_Qn_TX_FLOW_CTRL_PLT			GENMASK(6, 4)
#define MAC_Qn_TX_FLOW_CTRL_TFE			BIT(1)
#define MAC_Qn_TX_FLOW_CTRL_FCB_BPA		BIT(0)

/* 17.1.23 */

#define MAC_RX_FLOW_CTRL			0x0090

#define MAC_RX_FLOW_CTRL_PFCE			BIT(8)
#define MAC_RX_FLOW_CTRL_UP			BIT(1)
#define MAC_RX_FLOW_CTRL_RFE			BIT(0)

/* 17.1.24 */

#define MAC_RXQ_CTRL4				0x0094

/* 17.1.5 */

#define MAC_TXQ_PRTY_MAP0			0x0098

/* 17.1.26 */

#define MAC_TXQ_PRTY_MAP1			0x009c

/* 17.1.27 */

#define MAC_RXQ_CTRL0				0x00a0

#define MAC_RXQ_CTRL7_RXQ0EN			GENMASK(15, 14)
#define MAC_RXQ_CTRL6_RXQ0EN			GENMASK(13, 12)
#define MAC_RXQ_CTRL5_RXQ0EN			GENMASK(11, 10)
#define MAC_RXQ_CTRL4_RXQ0EN			GENMASK(9, 8)
#define MAC_RXQ_CTRL3_RXQ0EN			GENMASK(7, 6)
#define MAC_RXQ_CTRL2_RXQ0EN			GENMASK(5, 4)
#define MAC_RXQ_CTRL1_RXQ0EN			GENMASK(3, 2)
#define MAC_RXQ_CTRL0_RXQ0EN			GENMASK(1, 0)

/* 17.1.28 */

#define MAC_RXQ_CTRL1				0x00a4

/* 17.1.29 */

#define MAC_RXQ_CTRL2				0x00a8

/* 17.1.30 */

#define MAC_RXQ_CTRL3				0x00ac

/* 17.1.31 */

#define MAC_IRQ_STATUS				0x00b0

#define MAC_IRQ_STATUS_MFRIS			BIT(20)
#define MAC_IRQ_STATUS_MFTIS			BIT(19)
#define MAC_IRQ_STATUS_MDIOIS			BIT(18)
#define MAC_IRQ_STATUS_FPEIS			BIT(17)
#define MAC_IRQ_STATUS_GPIIS			BIT(15)
#define MAC_IRQ_STATUS_RXSTSIS			BIT(14)
#define MAC_IRQ_STATUS_TXSTSIS			BIT(13)
#define MAC_IRQ_STATUS_TSIS			BIT(12)
#define MAC_IRQ_STATUS_MMCRXIPIS		BIT(11)
#define MAC_IRQ_STATUS_MMCTXIS			BIT(10)
#define MAC_IRQ_STATUS_MMCRXIS			BIT(9)
#define MAC_IRQ_STATUS_MMCIS			BIT(8)
#define MAC_IRQ_STATUS_LPIIS			BIT(5)
#define MAC_IRQ_STATUS_PMTIS			BIT(4)
#define MAC_IRQ_STATUS_PHYIS			BIT(3)
#define MAC_IRQ_STATUS_PCSANCIS			BIT(2)
#define MAC_IRQ_STATUS_PCSLCHGIS		BIT(1)
#define MAC_IRQ_STATUS_RGSMIIIS			BIT(0)

/* 17.1.32 */

#define MAC_IRQ_ENABLE				0x00b4

#define MAC_IRQ_ENABLE_MDIOIE			BIT(18)
#define MAC_IRQ_ENABLE_FPEIE			BIT(17)
#define MAC_IRQ_ENABLE_RXSTSIE			BIT(14)
#define MAC_IRQ_ENABLE_TXSTSIE			BIT(13)
#define MAC_IRQ_ENABLE_TSIE			BIT(12)
#define MAC_IRQ_ENABLE_LPIIE			BIT(5)
#define MAC_IRQ_ENABLE_PMTIE			BIT(4)
#define MAC_IRQ_ENABLE_PHYIE			BIT(3)
#define MAC_IRQ_ENABLE_PCSANCIE			BIT(2)
#define MAC_IRQ_ENABLE_PCSLCHGIE		BIT(1)
#define MAC_IRQ_ENABLE_RGSMIIIE			BIT(0)

/* 17.1.33 */

#define MAC_RX_TX_STATUS			0x00b8

#define MAC_RX_TX_STATUS_WT			BIT(8)
#define MAC_RX_TX_STATUS_EXCOL			BIT(5)
#define MAC_RX_TX_STATUS_LCOL			BIT(4)
#define MAC_RX_TX_STATUS_EXDEF			BIT(3)
#define MAC_RX_TX_STATUS_LCARR			BIT(2)
#define MAC_RX_TX_STATUS_NCARR			BIT(1)
#define MAC_RX_TX_STATUS_TJT			BIT(0)

/* 17.1.34 */

#define MAC_PMT_CTRL_STATUS			0x00c0

#define MAC_PMT_CTRL_STATUS_RWKFILTRST		BIT(31)
#define MAC_PMT_CTRL_STATUS_RWKPTR		GENMASK(28, 24)
#define MAC_PMT_CTRL_STATUS_RWKPFE		BIT(10)
#define MAC_PMT_CTRL_STATUS_GLBLUCAST		BIT(9)
#define MAC_PMT_CTRL_STATUS_RWKPRCVD		BIT(6)
#define MAC_PMT_CTRL_STATUS_MGKPRCVD		BIT(5)
#define MAC_PMT_CTRL_STATUS_RWKPKTEN		BIT(2)
#define MAC_PMT_CTRL_STATUS_MGKPKTEN		BIT(1)
#define MAC_PMT_CTRL_STATUS_PWRDWN		BIT(0)

/* 17.1.35 */

#define MAC_RWK_PKT_FILTER			0x00c4

/* 17.1.40 */

#define MAC_LPI_CTRL_STATUS			0x00d0

#define MAC_LPI_CTRL_STATUS_LPITCSE		BIT(21)
#define MAC_LPI_CTRL_STATUS_LPIATE		BIT(20)
#define MAC_LPI_CTRL_STATUS_LPITXA		BIT(19)
#define MAC_LPI_CTRL_STATUS_PLSEN		BIT(18)
#define MAC_LPI_CTRL_STATUS_PLS			BIT(17)
#define MAC_LPI_CTRL_STATUS_LPIEN		BIT(16)
#define MAC_LPI_CTRL_STATUS_RLPIST		BIT(9)
#define MAC_LPI_CTRL_STATUS_TLPIST		BIT(8)
#define MAC_LPI_CTRL_STATUS_RLPIEX		BIT(3)
#define MAC_LPI_CTRL_STATUS_RLPIEN		BIT(2)
#define MAC_LPI_CTRL_STATUS_TLPIEX		BIT(1)
#define MAC_LPI_CTRL_STATUS_TLPIEN		BIT(0)

/* 17.1.41 */

#define MAC_LPI_TIMERS_CTRL			0x00d4

/* 17.1.42 */

#define MAC_LPI_ENTRY_TIMER			0x00d8

/* 17.1.43 */

#define MAC_1US_TIC_COUNTERR			0x00dc

/* 17.1.44 */

#define MAC_AN_CTRL				0x00e0

#define MAC_AN_CTRL_SGMRAL			BIT(18)
#define MAC_AN_CTRL_LR				BIT(17)
#define MAC_AN_CTRL_ECD				BIT(16)
#define MAC_AN_CTRL_ELE				BIT(14)
#define MAC_AN_CTRL_ANE				BIT(12)
#define MAC_AN_CTRL_RAN				BIT(9)

/* 17.1.45 */

#define MAC_AN_STATUS				0x00e4

#define MAC_AN_STATUS_ES			BIT(8)
#define MAC_AN_STATUS_ANC			BIT(5)
#define MAC_AN_STATUS_ANA			BIT(3)
#define MAC_AN_STATUS_LS			BIT(2)

/* 17.1.46 */

#define MAC_AN_ADVERT				0x00e8

#define MAC_AN_ADVERT_NP			BIT(15)
#define MAC_AN_ADVERT_RFE			GENMASK(13, 12)
#define MAC_AN_ADVERT_PSE			GENMASK(8, 7)
#define MAC_AN_ADVERT_HD			BIT(6)
#define MAC_AN_ADVERT_FD			BIT(5)

/* 17.1.47 */

#define MAC_AN_LINK_PRTNR			0x00ec

#define MAC_AN_LINK_PRTNR_NP			BIT(15)
#define MAC_AN_LINK_PRTNR_ACK			BIT(14)
#define MAC_AN_LINK_PRTNR_RFE			GENMASK(13, 12)
#define MAC_AN_LINK_PRTNR_PSE			GENMASK(8, 7)
#define MAC_AN_LINK_PRTNR_HD			BIT(6)
#define MAC_AN_LINK_PRTNR_FD			BIT(5)

/* 17.1.48 */

#define MAC_AN_EXPANSION			0x00f0

#define MAC_AN_EXPANSION_NPA			BIT(2)
#define MAC_AN_EXPANSION_NPR			BIT(1)

/* 17.1.49 */

#define MAC_TBI_EXT_STATUS			0x00f4

#define MAC_TBI_EXT_STATUS_GFD			BIT(15)
#define MAC_TBI_EXT_STATUS_GHD			BIT(14)

/* 17.1.50 */

#define MAC_PHYIF_CTRL_STATUS			0x00f8

#define MAC_PHYIF_CTRL_STATUS_FALSCARDET	BIT(21)
#define MAC_PHYIF_CTRL_STATUS_JABTO		BIT(20)
#define MAC_PHYIF_CTRL_STATUS_LNKSTS		BIT(19)
#define MAC_PHYIF_CTRL_STATUS_LNKSPEED		GENMASK(18, 17)
#define MAC_PHYIF_CTRL_STATUS_LNKMOD		BIT(16)
#define MAC_PHYIF_CTRL_STATUS_SMIDRXS		BIT(4)
#define MAC_PHYIF_CTRL_STATUS_SFTERR		BIT(2)
#define MAC_PHYIF_CTRL_STATUS_LUD		BIT(1)
#define MAC_PHYIF_CTRL_STATUS_TC		BIT(0)

/* 17.1.51 */

#define MAC_VERSION				0x0110

#define MAC_VERSION_USERVER			GENMASK(15, 8)
#define MAC_VERSION_SNPSVER			GENMASK(7, 0)

#define DWMAC_VERSION_REG			MAC_VERSION

/* 17.1.52 */

#define MAC_DEBUG				0x0114

#define MAC_DEBUG_TFCSTS			GENMASK(18, 17)
#define MAC_DEBUG_TPESTS			BIT(16)
#define MAC_DEBUG_RFCFCSTS			GENMASK(2, 1)
#define MAC_DEBUG_RPESTS			BIT(0)

/* 17.1.53 */

#define MAC_HW_FEATURE0				0x011c

#define MAC_HW_FEATURE0_ACTPHYSEL		GENMASK(30, 28)
#define MAC_HW_FEATURE0_SAVLANINS		BIT(27)
#define MAC_HW_FEATURE0_TSSTSSEL		GENMASK(26, 25)
#define MAC_HW_FEATURE0_MACADR64SEL		BIT(24)
#define MAC_HW_FEATURE0_MACADR32SEL		BIT(23)
#define MAC_HW_FEATURE0_ADDMACADRSEL		GENMASK(22, 18)
#define MAC_HW_FEATURE0_RXCOESEL		BIT(16)
#define MAC_HW_FEATURE0_TXCOESEL		BIT(14)
#define MAC_HW_FEATURE0_EEESEL			BIT(13)
#define MAC_HW_FEATURE0_TSSEL			BIT(12)
#define MAC_HW_FEATURE0_ARPOFFSEL		BIT(9)
#define MAC_HW_FEATURE0_MMCSEL			BIT(8)
#define MAC_HW_FEATURE0_MGKSEL			BIT(7)
#define MAC_HW_FEATURE0_RWKSEL			BIT(6)
#define MAC_HW_FEATURE0_SMASEL			BIT(5)
#define MAC_HW_FEATURE0_VLHASH			BIT(4)
#define MAC_HW_FEATURE0_PCSSEL			BIT(3)
#define MAC_HW_FEATURE0_HDSEL			BIT(2)
#define MAC_HW_FEATURE0_GMIISEL			BIT(1)
#define MAC_HW_FEATURE0_MIISEL			BIT(0)

/* 17.1.54 */

#define MAC_HW_FEATURE1				0x0120

#define MAC_HW_FEATURE1_L3L4FNUM		GENMASK(30, 27)
#define MAC_HW_FEATURE1_HASHTBLSZ		GENMASK(25, 24)
#define MAC_HW_FEATURE1_POUOST			BIT(23)
#define MAC_HW_FEATURE1_RAVSEL			BIT(21)
#define MAC_HW_FEATURE1_AVSEL			BIT(20)
#define MAC_HW_FEATURE1_DBGMEMA			BIT(19)
#define MAC_HW_FEATURE1_TSOEN			BIT(18)
#define MAC_HW_FEATURE1_SPHEN			BIT(17)
#define MAC_HW_FEATURE1_DCBEN			BIT(16)
#define MAC_HW_FEATURE1_ADDR64			GENMASK(15, 14)
#define MAC_HW_FEATURE1_ADVTHWORD		BIT(13)
#define MAC_HW_FEATURE1_PTOEN			BIT(12)
#define MAC_HW_FEATURE1_OSTEN			BIT(11)
#define MAC_HW_FEATURE1_TXFIFOSIZE		GENMASK(10, 6)
#define MAC_HW_FEATURE1_SPRAM			BIT(5)
#define MAC_HW_FEATURE1_RXFIFOSIZE		GENMASK(4, 0)

/* 17.1.55 */

#define MAC_HW_FEATURE2				0x0124

#define MAC_HW_FEATURE2_AUXSNAPNUM		GENMASK(30, 28)
#define MAC_HW_FEATURE2_PPSOUTNUM		GENMASK(28, 24)
#define MAC_HW_FEATURE2_TXCHCNT			GENMASK(21, 18)
#define MAC_HW_FEATURE2_RXCHCNT			GENMASK(15, 12)
#define MAC_HW_FEATURE2_TXQCNT			GENMASK(9, 6)
#define MAC_HW_FEATURE2_RXQCNT			GENMASK(3, 0)

/* 17.1.56 */

#define MAC_HW_FEATURE3				0x0128

#define MAC_HW_FEATURE3_ASP			GENMASK(29, 28)
#define MAC_HW_FEATURE3_TBSSEL			BIT(27)
#define MAC_HW_FEATURE3_FPESEL			BIT(26)
#define MAC_HW_FEATURE3_ESTWID			GENMASK(21, 20)
#define MAC_HW_FEATURE3_ESTDEP			GENMASK(19, 17)
#define MAC_HW_FEATURE3_ESTSEL			BIT(16)
#define MAC_HW_FEATURE3_FRPES			GENMASK(14, 13)
#define MAC_HW_FEATURE3_FRPBS			GENMASK(12, 11)
#define MAC_HW_FEATURE3_FRPSEL			BIT(10)
#define MAC_HW_FEATURE3_PDUPSEL			BIT(9)
#define MAC_HW_FEATURE3_DVLAN			BIT(5)
#define MAC_HW_FEATURE3_CBTISEL			BIT(4)
#define MAC_HW_FEATURE3_NRVF			GENMASK(2, 0)

/* 17.1.57 */

#define MAC_DPP_FSM_IRQ_STATUS			0x0140

#define MAC_DPP_FSM_IRQ_STATUS_FSMPES		BIT(24)
#define MAC_DPP_FSM_IRQ_STATUS_SLVTES		BIT(17)
#define MAC_DPP_FSM_IRQ_STATUS_MSTTES		BIT(16)
#define MAC_DPP_FSM_IRQ_STATUS_RVCTES		BIT(15)
#define MAC_DPP_FSM_IRQ_STATUS_R125ES		BIT(14)
#define MAC_DPP_FSM_IRQ_STATUS_T125ES		BIT(13)
#define MAC_DPP_FSM_IRQ_STATUS_PTES		BIT(12)
#define MAC_DPP_FSM_IRQ_STATUS_ATES		BIT(11)
#define MAC_DPP_FSM_IRQ_STATUS_CTES		BIT(10)
#define MAC_DPP_FSM_IRQ_STATUS_RTES		BIT(9)
#define MAC_DPP_FSM_IRQ_STATUS_TTES		BIT(8)
#define MAC_DPP_FSM_IRQ_STATUS_ASRPES		BIT(7)
#define MAC_DPP_FSM_IRQ_STATUS_CWPES		BIT(6)
#define MAC_DPP_FSM_IRQ_STATUS_ARPES		BIT(5)
#define MAC_DPP_FSM_IRQ_STATUS_MTSPES		BIT(4)
#define MAC_DPP_FSM_IRQ_STATUS_MPES		BIT(3)
#define MAC_DPP_FSM_IRQ_STATUS_RDPES		BIT(2)
#define MAC_DPP_FSM_IRQ_STATUS_TPES		BIT(1)
#define MAC_DPP_FSM_IRQ_STATUS_ATPES		BIT(0)

/* 17.1.58 */

#define MAC_AXI_SLV_DPE_ADDR_STATUS		0x0144

#define MAC_AXI_SLV_DPE_ADDR_STATUS_ASPEAS	GENMASK(13, 0)

/* 17.1.59 */

#define MAC_FSM_CTRL				0x0148

#define MAC_FSM_CTRL_RVCLGRNML			BIT(31)
#define MAC_FSM_CTRL_R125LGRNML			BIT(30)
#define MAC_FSM_CTRL_T125LGRNML			BIT(29)
#define MAC_FSM_CTRL_PLGRNML			BIT(28)
#define MAC_FSM_CTRL_ALGRNML			BIT(27)
#define MAC_FSM_CTRL_CLGRNML			BIT(26)
#define MAC_FSM_CTRL_RLGRNML			BIT(25)
#define MAC_FSM_CTRL_TLGRNML			BIT(24)
#define MAC_FSM_CTRL_RVCPEIN			BIT(23)
#define MAC_FSM_CTRL_R125PEIN			BIT(22)
#define MAC_FSM_CTRL_T125PEIN			BIT(21)
#define MAC_FSM_CTRL_PPEIN			BIT(20)
#define MAC_FSM_CTRL_APEIN			BIT(19)
#define MAC_FSM_CTRL_CPEIN			BIT(18)
#define MAC_FSM_CTRL_RPEIN			BIT(17)
#define MAC_FSM_CTRL_TPEIN			BIT(16)
#define MAC_FSM_CTRL_RVCTEIN			BIT(15)
#define MAC_FSM_CTRL_R125TEIN			BIT(14)
#define MAC_FSM_CTRL_T125TEIN			BIT(13)
#define MAC_FSM_CTRL_PTEIN			BIT(12)
#define MAC_FSM_CTRL_ATEIN			BIT(11)
#define MAC_FSM_CTRL_CTEIN			BIT(10)
#define MAC_FSM_CTRL_RTEIN			BIT(9)
#define MAC_FSM_CTRL_TTEIN			BIT(8)
#define MAC_FSM_CTRL_PRTYEN			BIT(1)
#define MAC_FSM_CTRL_TMOUTEN			BIT(0)

/* 17.1.60 */

#define MAC_FSM_ACT_TIMER			0x014c

#define MAC_FSM_ACT_TIMER_LTMRMD		GENMASK(23, 20)
#define MAC_FSM_ACT_TIMER_NTMRMD		GENMASK(19, 16)
#define MAC_FSM_ACT_TIMER_TMR			GENMASK(9, 0)

/* 17.1.62 */

#define MAC_MDIO_ADDRESS			0x0200

#define MAC_MDIO_ADDRESS_PSE			BIT(27)
#define MAC_MDIO_ADDRESS_BTB			BIT(26)
#define MAC_MDIO_ADDRESS_PA			GENMASK(25, 21)
#define MAC_MDIO_ADDRESS_RDA			GENMASK(20, 16)
#define MAC_MDIO_ADDRESS_NTC			GENMASK(14, 12)
#define MAC_MDIO_ADDRESS_CR			GENMASK(11, 8)
#define MAC_MDIO_ADDRESS_SKAP			BIT(4)
#define MAC_MDIO_ADDRESS_GOC_1			BIT(3)
#define MAC_MDIO_ADDRESS_GOC_0			BIT(2)
#define MAC_MDIO_ADDRESS_GOC_C45E			BIT(1)
#define MAC_MDIO_ADDRESS_GOC_GB			BIT(0)

/* 17.1.63 */

#define MAC_MDIO_DATA				0x0204

#define MAC_MDIO_DATA_RA			GENMASK(31, 16)
#define MAC_MDIO_DATA_GD			GENMASK(15, 0)

/* 17.1.64 */

#define MAC_GPIO_CTRL				0x0208

/* 17.1.65 */

#define MAC_GPIO_STATUS				0x020c

/* 17.1.66 */

#define MAC_ARP_ADDRESS				0x0210

/* 17.1.67 */

#define MAC_CSR_SW_CTRL				0x0230

/* 17.1.68 */

#define MAC_FPE_CTRL_STS			0x0234

/* 17.1.69 */

#define MAC_EXT_CFG1				0x0238

#define MAC_EXT_CFG1_SPLM			GENMASK(9, 8)
#define MAC_EXT_CFG1_SPLOFST			GENMASK(6, 0)

/* 17.1.70 */

#define MAC_PRESN_TIME_NS			0x0240

/* 17.1.71 */

#define MAC_PRESN_TIME_UPDT			0x0244

/* 17.1.72, 17.1.74 */

#define MAC_ADDRESS_HIGH(n)			(0x0300 + 8 * (n))

#define MAC_ADDRESS_HIGH_AE			BIT(31)

/* 17.1.73, 17.1.75 */

#define MAC_ADDRESS_LOW(n)			(0x0304 + 8 * (n))

/* 17.1.80 and up: MAC management counters (MMC) */

#define DWMAC_MMC_BASE				0x0700

/*
 * MTL Register Definitions
 */

/* 17.2.1 */

#define MTL_OPERATION_MODE			0x0c00

/* 17.2.2 */

#define MTL_DBG_CTL				0x0c08

/* 17.2.3 */

#define MTL_DBG_STS				0x0c0c

/* 17.2.4 */

#define MTL_FIFO_DEBUG_DATA			0x0c10

/* 17.2.5 */

#define MTL_IRQ_STATUS				0x0c20

#define MTL_IRQ_STATUS_MTLPIS			BIT(23)
#define MTL_IRQ_STATUS_ESTIS			BIT(18)
#define MTL_IRQ_STATUS_DBGIS			BIT(17)
#define MTL_IRQ_STATUS_MACIS			BIT(16)
#define MTL_IRQ_STATUS_Q7IS			BIT(7)
#define MTL_IRQ_STATUS_Q6IS			BIT(6)
#define MTL_IRQ_STATUS_Q5IS			BIT(5)
#define MTL_IRQ_STATUS_Q4IS			BIT(4)
#define MTL_IRQ_STATUS_Q3IS			BIT(3)
#define MTL_IRQ_STATUS_Q2IS			BIT(2)
#define MTL_IRQ_STATUS_Q1IS			BIT(1)
#define MTL_IRQ_STATUS_Q0IS			BIT(0)

/* 17.2.6 */

#define MTL_RXQ_DMA_MAP0			0x0c30

/* 17.2.7 */

#define MTL_RXQ_DMA_MAP1			0x0c34

/* 17.2.8 */

#define MTL_TBS_CTRL				0x0c40

/* 17.2.9 */

#define MTL_EST_CTRL				0x0c50

/* 17.2.10 */

#define MTL_EST_STATUS				0x0c58

/* 17.2.11 */

#define MTL_EST_SCH_ERROR			0x0c60

/* 17.2.12 */

#define MTL_EST_FRM_SIZE_ERROR			0x0c64

/* 17.2.13 */

#define MTL_EST_FRM_SIZE_CAPTURE		0x0c68

/* 17.2.14 */

#define MTL_EST_IRQ_ENABLE			0x0c70

/* 17.2.15 */

#define MTL_EST_GCL_CONTROL			0x0c80

/* 17.2.16 */

#define MTL_EST_GCL_DATA			0x0c84

/* 17.2.17 */

#define MTL_FPE_CTRL_STS			0x0c90

/* 17.2.18 */

#define MTL_FPE_ADVANCE				0x0c94

/* 17.2.19 */

#define MTL_RXP_CTRL_STATUS			0x0ca0

/* 17.2.20 */

#define MTL_RXP_IRQ_CTRL_STATUS			0x0ca4

/* 17.2.21 */

#define MTL_RXP_DROP_CNT			0x0ca8

/* 17.2.22 */

#define MTL_RXP_ERROR_CNT			0x0cac

/* 17.2.23 */

#define MTL_RXP_INDIRECT_ACC_CTRL_STATUS	0x0cb0

/* 17.2.24 */

#define MTL_RXP_INDIRECT_ACC_DATA		0x0cb4

/* 17.2.25 */

#define MTL_ECC_CTRL				0x0cc0

/* 17.2.26 */

#define MTL_SAFETY_IRQ_STATUS			0x0cc4

/* 17.2.27 */

#define MTL_ECC_IRQ_ENABLE			0x0cc8

/* 17.2.28 */

#define MTL_ECC_IRQ_STATUS			0x0ccc

/* 17.2.29 */

#define MTL_ECC_ERR_STS_RCTL			0x0cd0

/* 17.2.30 */

#define MTL_ECC_ERR_ADDR_STATUS			0x0cd4

/* 17.2.31 */

#define MTL_ECC_ERR_CNTR_STATUS			0x0cd8

/* 17.2.32 */

#define MTL_DPP_CTRL				0x0ce0

/* 17.3.1, 17.4.1 */

#define MTL_TXQn_OPERATION_MODE(n)		(0x0d00 + 0x40 * (n))

#define MTL_TXQn_OPERATION_MODE_TQS		GENMASK(24, 16)
#define MTL_TXQn_OPERATION_MODE_TTC		GENMASK(6, 4)
#define MTL_TXQn_OPERATION_MODE_TXQEN		GENMASK(3, 2)
#define MTL_TXQn_OPERATION_MODE_TSF		BIT(1)
#define MTL_TXQn_OPERATION_MODE_FTQ		BIT(0)

/* 17.3.2, 17.4.2 */

#define MTL_TXQn_UNDERFLOW(n)			(0x0d04 + 0x40 * (n))

/* 17.3.3, 17.4.3 */

#define MTL_TXQn_DEBUG(n)			(0x0d08 + 0x40 * (n))

#define MTL_TXQn_DEBUG_TXQSTS			BIT(4)
#define MTL_TXQn_DEBUG_TRCSTS			GENMASK(2, 1)
#define MTL_TXQn_DEBUG_TRCSTS_READ		1U

/* 17.4.4 */

#define MTL_TXQn_ETS_CTRL(n)			(0x0d10 + 0x40 * (n))

/* 17.3.4, 17.4.5 */

#define MTL_TXQn_ETS_STATUS(n)			(0x0d14 + 0x40 * (n))

/* 17.3.5, 17.4.6 */

#define MTL_TXQn_QUANTUM_WEIGHT(n)		(0x0d18 + 0x40 * (n))

/* 17.4.7 */

#define MTL_TXQn_SENDSLOPECREDIT(n)		(0x0d1c + 0x40 * (n))

/* 17.4.8 */

#define MTL_TXQn_HICREDIT(n)			(0x0d20 + 0x40 * (n))

/* 17.4.9 */

#define MTL_TXQn_LOCREDIT(n)			(0x0d24 + 0x40 * (n))

/* 17.3.6, 17.4.10 */

#define MTL_Qn_IRQ_CTRL_STATUS(n)		(0x0d2c + 0x40 * (n))

/* 17.3.7, 17.4.11 */

#define MTL_RXQn_OPERATION_MODE(n)		(0x0d30 + 0x40 * (n))

#define MTL_RXQn_OPERATION_MODE_RQS		GENMASK(28, 20)
#define MTL_RXQn_OPERATION_MODE_RFD		GENMASK(19, 14)
#define MTL_RXQn_OPERATION_MODE_RFA		GENMASK(13, 8)
#define MTL_RXQn_OPERATION_MODE_EHFC		BIT(7)
#define MTL_RXQn_OPERATION_MODE_DIS_TCP_EF	BIT(6)
#define MTL_RXQn_OPERATION_MODE_RSF		BIT(5)
#define MTL_RXQn_OPERATION_MODE_FEP		BIT(4)
#define MTL_RXQn_OPERATION_MODE_FUP		BIT(3)
#define MTL_RXQn_OPERATION_MODE_RTC		GENMASK(1, 0)

/* 17.3.8, 17.4.12 */

#define MTL_RXQn_MISSED_PKT_OVFL_CNT(n)		(0x0d34 + 0x40 * (n))

/* 17.3.9, 17.4.13 */

#define MTL_RXQn_DEBUG(n)			(0x0d38 + 0x40 * (n))

#define MTL_RXQn_DEBUG_PRXQ			GENMASK(29, 16)
#define MTL_RXQn_DEBUG_RXQSTS			GENMASK(5, 4)

/* 17.3.10, 17.4.14 */

#define MTL_RXQn_CTRL(n)			(0x0d3c + 0x40 * (n))

/*
 * DMA Register Definitions
 */

/* 17.5.1 */

#define DMA_MODE				0x1000

#define DMA_MODE_INTM				GENMASK(17, 16)
#define DMA_MODE_PR				GENMASK(14, 12)
#define DMA_MODE_TXPR				BIT(12)
#define DMA_MODE_ARBC				BIT(9)
#define DMA_MODE_DSPW				BIT(8)
#define DMA_MODE_TAA				GENMASK(4, 2)
#define DMA_MODE_DA				BIT(1)
#define DMA_MODE_SWR				BIT(0)

/* 17.5.2 */

#define DMA_SYSBUS_MODE				0x1004

#define DMA_SYSBUS_MODE_EN_LPI			BIT(31)
#define DMA_SYSBUS_MODE_LPI_XIT_PKT		BIT(30)
#define DMA_SYSBUS_MODE_WR_OSR_LMT		GENMASK(27, 24)
#define DMA_SYSBUS_MODE_RD_OSR_LMT		GENMASK(19, 16)
#define DMA_SYSBUS_MODE_RB			BIT(15)
#define DMA_SYSBUS_MODE_MB			BIT(14)
#define DMA_SYSBUS_MODE_ONEKBBE			BIT(13)
#define DMA_SYSBUS_MODE_AAL			BIT(12)
#define DMA_SYSBUS_MODE_EAME			BIT(11)
#define DMA_SYSBUS_MODE_AALE			BIT(10)
#define DMA_SYSBUS_MODE_BLEN256			BIT(7)
#define DMA_SYSBUS_MODE_BLEN128			BIT(6)
#define DMA_SYSBUS_MODE_BLEN64			BIT(5)
#define DMA_SYSBUS_MODE_BLEN32			BIT(4)
#define DMA_SYSBUS_MODE_BLEN16			BIT(3)
#define DMA_SYSBUS_MODE_BLEN8			BIT(2)
#define DMA_SYSBUS_MODE_BLEN4			BIT(1)
#define DMA_SYSBUS_MODE_FB			BIT(0)

/* 17.5.3 */

#define DMA_IRQ_STATUS				0x1008

#define DMA_IRQ_STATUS_MACIS			BIT(17)
#define DMA_IRQ_STATUS_MTLIS			BIT(16)
#define DMA_IRQ_STATUS_DC7IS			BIT(7)
#define DMA_IRQ_STATUS_DC6IS			BIT(6)
#define DMA_IRQ_STATUS_DC5IS			BIT(5)
#define DMA_IRQ_STATUS_DC4IS			BIT(4)
#define DMA_IRQ_STATUS_DC3IS			BIT(3)
#define DMA_IRQ_STATUS_DC2IS			BIT(2)
#define DMA_IRQ_STATUS_DC1IS			BIT(1)
#define DMA_IRQ_STATUS_DC0IS			BIT(0)

/* 17.5.4 */

#define DMA_DEBUG_STATUS0			0x100c

#define DMA_DEBUG_STATUS0_TPS0			GENMASK(15, 12)
#define DMA_DEBUG_STATUS0_TPS0_STOPPED		0U

/* 17.5.5 */

#define DMA_DEBUG_STATUS1			0x1010

/* 17.5.6 */

#define DMA_DEBUG_STATUS2			0x1014

/* 17.5.7 */

#define AXI4_TX_AR_ACE_CTRL			0x1020

/* 17.5.8 */

#define AXI4_RX_AW_ACE_CTRL			0x1024

/* 17.5.9 */

#define AXI4_TXRX_AWAR_ACE_CTRL			0x1028

/* 17.5.10 */

#define AXI_LPI_ENTRY_INTERVAL			0x1040

/* 17.5.11 */

#define DMA_TBS_CTRL				0x1050

/* 17.5.12 */

#define DMA_SAFETY_IRQ_STATUS			0x1080

/* 17.5.13 */

#define DMA_ECC_IRQ_ENABLE			0x1084

/* 17.5.14 */

#define DMA_ECC_IRQ_STATUS			0x1088

/* 17.6.1 */

#define DMA_CHn_CTRL(n)				(0x1100 + 0x80 * (n))

#define DMA_CHn_CTRL_SPH			BIT(24)
#define DMA_CHn_CTRL_DSL			GENMASK(20, 18)
#define DMA_CHn_CTRL_PBLx8			BIT(16)
#define DMA_CHn_CTRL_MSS			GENMASK(13, 0)

/* 17.6.2 */

#define DMA_CHn_TX_CTRL(n)			(0x1104 + 0x80 * (n))

#define DMA_CHn_TX_CTRL_EDSE			BIT(28)
#define DMA_CHn_TX_CTRL_TQOS			GENMASK(27, 24)
#define DMA_CHn_TX_CTRL_ETIC			BIT(22)
#define DMA_CHn_TX_CTRL_PBL			GENMASK(21, 16)
#define DMA_CHn_TX_CTRL_IPBL			BIT(15)
#define DMA_CHn_TX_CTRL_TSE_MODE		GENMASK(14, 13)
#define DMA_CHn_TX_CTRL_TSE			BIT(12)
#define DMA_CHn_TX_CTRL_OSF			BIT(4)
#define DMA_CHn_TX_CTRL_TCW			GENMASK(3, 1)
#define DMA_CHn_TX_CTRL_St			BIT(0)

/* 17.6.3 */

#define DMA_CHn_RX_CTRL(n)			(0x1108 + 0x80 * (n))

#define DMA_CHn_RX_CTRL_RPF			BIT(31)
#define DMA_CHn_RX_CTRL_RQOS			GENMASK(27, 24)
#define DMA_CHn_RX_CTRL_ERIC			BIT(22)
#define DMA_CHn_RX_CTRL_PBL			GENMASK(21, 16)
#define DMA_CHn_RX_CTRL_RBSZ			GENMASK(14, 1)
#define DMA_CHn_RX_CTRL_SR			BIT(0)

/* 17.6.4 */

#define DMA_CHn_TXDESC_LIST_HADDR(n)		(0x1110 + 0x80 * (n))

/* 17.6.5 */

#define DMA_CHn_TXDESC_LIST_ADDR(n)		(0x1114 + 0x80 * (n))

/* 17.6.6 */

#define DMA_CHn_RXDESC_LIST_HADDR(n)		(0x1118 + 0x80 * (n))

/* 17.6.7 */

#define DMA_CHn_RXDESC_LIST_ADDR(n)		(0x111c + 0x80 * (n))

/* 17.6.8 */

#define DMA_CHn_TXDESC_TAIL_PTR(n)		(0x1120 + 0x80 * (n))

/* 17.6.9 */

#define DMA_CHn_RXDESC_TAIL_PTR(n)		(0x1128 + 0x80 * (n))

/* 17.6.10 */

#define DMA_CHn_TXDESC_RING_LENGTH(n)		(0x112c + 0x80 * (n))

/* 17.6.11 */

#define DMA_CHn_RXDESC_RING_LENGTH(n)		(0x1130 + 0x80 * (n))

/* 17.6.12 */

#define DMA_CHn_IRQ_ENABLE(n)			(0x1134 + 0x80 * (n))

#define DMA_CHn_IRQ_ENABLE_NIE			BIT(15)
#define DMA_CHn_IRQ_ENABLE_AIE			BIT(14)
#define DMA_CHn_IRQ_ENABLE_CDEE			BIT(13)
#define DMA_CHn_IRQ_ENABLE_FBEE			BIT(12)
#define DMA_CHn_IRQ_ENABLE_ERIE			BIT(11)
#define DMA_CHn_IRQ_ENABLE_ETIE			BIT(10)
#define DMA_CHn_IRQ_ENABLE_RWTE			BIT(9)
#define DMA_CHn_IRQ_ENABLE_RSE			BIT(8)
#define DMA_CHn_IRQ_ENABLE_RBUE			BIT(7)
#define DMA_CHn_IRQ_ENABLE_RIE			BIT(6)
#define DMA_CHn_IRQ_ENABLE_TBUE			BIT(2)
#define DMA_CHn_IRQ_ENABLE_TXSE			BIT(1)
#define DMA_CHn_IRQ_ENABLE_TIE			BIT(0)

/* 17.6.13 */

#define DMA_CHn_RX_IRQ_WATCHDOG_TIMER(n)	(0x1138 + 0x80 * (n))

/* 17.6.14 */

#define DMA_CHn_SLOT_FN_CTRL_STATUS(n)		(0x113c + 0x80 * (n))

/* 17.6.15 */

#define DMA_CHn_CURR_APP_TXDESC(n)		(0x1144 + 0x80 * (n))

/* 17.6.16 */

#define DMA_CHn_CURR_APP_RXDESC(n)		(0x114c + 0x80 * (n))

/* 17.6.17 */

#define DMA_CHn_CURR_APP_TX_BUF_H(n)		(0x1150 + 0x80 * (n))

/* 17.6.18 */

#define DMA_CHn_CURR_APP_TX_BUF(n)		(0x1154 + 0x80 * (n))

/* 17.6.19 */

#define DMA_CHn_CURR_APP_RX_BUF_H(n)		(0x1158 + 0x80 * (n))

/* 17.6.20 */

#define DMA_CHn_CURR_APP_RX_BUF(n)		(0x115c + 0x80 * (n))

/* 17.6.21 */

#define DMA_CHn_STATUS(n)			(0x1160 + 0x80 * (n))

#define DMA_CHn_STATUS_REB			GENMASK(21, 19)
#define DMA_CHn_STATUS_TEB			GENMASK(18, 16)
#define DMA_CHn_STATUS_NIS			BIT(15)
#define DMA_CHn_STATUS_AIS			BIT(14)
#define DMA_CHn_STATUS_CDE			BIT(13)
#define DMA_CHn_STATUS_FBE			BIT(12)
#define DMA_CHn_STATUS_ERI			BIT(11)
#define DMA_CHn_STATUS_ETI			BIT(10)
#define DMA_CHn_STATUS_RWT			BIT(9)
#define DMA_CHn_STATUS_RPS			BIT(8)
#define DMA_CHn_STATUS_RBU			BIT(7)
#define DMA_CHn_STATUS_RI			BIT(6)
#define DMA_CHn_STATUS_TBU			BIT(2)
#define DMA_CHn_STATUS_TPS			BIT(1)
#define DMA_CHn_STATUS_TI			BIT(0)

/* 17.6.22 */

#define DMA_CHn_MISS_FRAME_CNT(n)		(0x1164 + 0x80 * (n))

/* 17.6.23 */

#define DMA_CHn_RXP_ACCEPT_CNT(n)		(0x1168 + 0x80 * (n))

/* 17.6.24 */

#define DMA_CHn_RX_ERI_CNT(n)			(0x116c + 0x80 * (n))

/*
 * DMA Descriptor Flag Definitions
 */

/* 19.5.1.3 */

#define TDES2_IOC				BIT(31)
#define TDES2_TTSE				BIT(30)
#define TDES2_TMWD				BIT(30)
#define TDES2_B2L				GENMASK(29, 16)
#define TDES2_VTIR				GENMASK(15, 14)
#define TDES2_HL				GENMASK(13, 0)
#define TDES2_B1L				GENMASK(13, 0)

/* 19.5.1.4 */

#define TDES3_OWN				BIT(31)
#define TDES3_CTXT				BIT(30)
#define TDES3_FD				BIT(29)
#define TDES3_LD				BIT(28)
#define TDES3_CPC				GENMASK(27, 26)
#define TDES3_SAIC				GENMASK(25, 23)
#define TDES3_SLOTNUM				GENMASK(22, 19)
#define TDES3_THL				GENMASK(22, 19)
#define TDES3_TSE				BIT(18)
#define TDES3_CIC				GENMASK(17, 16)
/* Checksum Insertion Control: IPv4 header checksum only */
#define TDES3_CIC_IP_HDR			FIELD_PREP(TDES3_CIC, 1)
#define TDES3_TPL				GENMASK(17, 0)
#define TDES3_FL				GENMASK(14, 0)

/* 19.5.1.9 */

     /* TDES3_OWN				BIT(31) */
#define TDES3_CTXT				BIT(30)
     /* TDES3_FD				BIT(29) */
     /* TDES3_LD				BIT(28) */
#define TDES3_DE				BIT(23)
#define TDES3_TTSS				BIT(17)
#define TDES3_EUE				BIT(16)
#define TDES3_ES				BIT(15)
#define TDES3_JT				BIT(14)
#define TDES3_FF				BIT(13)
#define TDES3_PCE				BIT(12)
#define TDES3_LoC				BIT(11)
#define TDES3_NC				BIT(10)
#define TDES3_LC				BIT(9)
#define TDES3_EC				BIT(8)
#define TDES3_CC				GENMASK(7, 4)
#define TDES3_ED				BIT(3)
#define TDES3_UF				BIT(2)
#define TDES3_DB				BIT(1)
#define TDES3_IHE				BIT(0)

/* 19.6.1.4 */

#define RDES3_OWN				BIT(31)
#define RDES3_IOC				BIT(30)
#define RDES3_BUF2V				BIT(25)
#define RDES3_BUF1V				BIT(24)

/* 19.6.2.1 */

#define RDES0_IVT				GENMASK(31, 16)
#define RDES0_OVT				GENMASK(15, 0)

/* 19.6.2.2 */

#define RDES1_OPC				GENMASK(31, 16)
#define RDES1_TD				BIT(15)
#define RDES1_TSA				BIT(14)
#define RDES1_PV				BIT(13)
#define RDES1_PFT				BIT(12)
#define RDES1_PMT				GENMASK(11, 8)
#define RDES1_ipce				BIT(7)
#define RDES1_IPCB				BIT(6)
#define RDES1_IPV6				BIT(5)
#define RDES1_IPV4				BIT(4)
#define RDES1_IPHE				BIT(3)
#define RDES1_PT				GENMASK(2, 0)

/* 19.6.2.3 */

#define RDES2_L3L4FM				GENMASK(31, 29)
#define RDES2_L4FM				BIT(28)
#define RDES2_L3FM				BIT(27)
#define RDES2_MADRM				GENMASK(26, 19)
#define RDES2_HF				BIT(18)
#define RDES2_DAF				BIT(17)
#define RDES2_RXPI				BIT(17)
#define RDES2_SAF				BIT(16)
#define RDES2_RXPD				BIT(16)
#define RDES2_OTS				BIT(15)
#define RDES2_ITS				BIT(14)
#define RDES2_ARPNR				BIT(10)
#define RDES2_HL				GENMASK(9, 0)

/* 19.6.2.4 */

     /* RDES3_OWN				BIT(31) */
#define RDES3_CTXT				BIT(30)
#define RDES3_FD				BIT(29)
#define RDES3_LD				BIT(28)
#define RDES3_RS2V				BIT(27)
#define RDES3_RS1V				BIT(26)
#define RDES3_RS0V				BIT(25)
#define RDES3_CE				BIT(24)
#define RDES3_GP				BIT(23)
#define RDES3_RWT				BIT(22)
#define RDES3_OE				BIT(21)
#define RDES3_RE				BIT(20)
#define RDES3_DE				BIT(19)
#define RDES3_LT				GENMASK(18, 16)
#define RDES3_ES				BIT(15)
#define RDES3_PL				GENMASK(14, 0)

#elif defined(CONFIG_ETH_DWC_ETHER_1000_CORE)

/*
 * In some SoCs, the order of the MAC and DMA register blocks is different from the default order.
 * The following offsets are used to adjust the register addresses accordingly. We assume here that
 * the order is the same for all instances of the DWMAC driver, so we only check the first instance.
 */
#if DT_REG_HAS_NAME(DT_INST(0, snps_dwmac), base)
#if DT_REG_HAS_NAME(DT_INST(0, snps_dwmac), mac)
#define DWMAC_MAC_OFFSET                                                                           \
	(DT_REG_ADDR_BY_NAME(DT_INST(0, snps_dwmac), mac) -                                        \
	 DT_REG_ADDR_BY_NAME(DT_INST(0, snps_dwmac), base))
#endif

#if DT_REG_HAS_NAME(DT_INST(0, snps_dwmac), dma)
#define DWMAC_DMA_OFFSET                                                                           \
	(DT_REG_ADDR_BY_NAME(DT_INST(0, snps_dwmac), dma) -                                        \
	 DT_REG_ADDR_BY_NAME(DT_INST(0, snps_dwmac), base))
#endif
#endif /* DT_REG_HAS_NAME(DT_INST(0, snps_dwmac), base) */

#ifndef DWMAC_MAC_OFFSET
#define DWMAC_MAC_OFFSET		0x0000
#endif

#ifndef DWMAC_DMA_OFFSET
#define DWMAC_DMA_OFFSET		0x1000
#endif

/* GMAC register map */
#define DWMAC_MACCR      (DWMAC_MAC_OFFSET + 0x0000)
#define DWMAC_MACFFR     (DWMAC_MAC_OFFSET + 0x0004)
#define DWMAC_MACHTHR    (DWMAC_MAC_OFFSET + 0x0008)
#define DWMAC_MACHTLR    (DWMAC_MAC_OFFSET + 0x000C)
#define DWMAC_MACVERR    (DWMAC_MAC_OFFSET + 0x0020)
#define DWMAC_MACAHR(n)  (DWMAC_MAC_OFFSET + 0x0040 + 8 * (n))
#define DWMAC_MACALR(n)  (DWMAC_MAC_OFFSET + 0x0044 + 8 * (n))
#define DWMAC_MACA0HR    DWMAC_MACAHR(0)
#define DWMAC_MACA0LR    DWMAC_MACALR(0)

/* MAC version register bits */
#define DWMAC_MACVERR_SNPSVER GENMASK(7, 0)

#define DWMAC_VERSION_REG DWMAC_MACVERR

/* MAC address high register bits (entries 1 and up) */
#define DWMAC_MACAHR_AE  BIT(31)

#define DWMAC_DMABMR       (DWMAC_DMA_OFFSET + 0x0000)
#define DWMAC_DMATPDR      (DWMAC_DMA_OFFSET + 0x0004)
#define DWMAC_DMARPDR      (DWMAC_DMA_OFFSET + 0x0008)
#define DWMAC_DMARDLAR     (DWMAC_DMA_OFFSET + 0x000C)
#define DWMAC_DMATDLAR     (DWMAC_DMA_OFFSET + 0x0010)
#define DWMAC_DMASR        (DWMAC_DMA_OFFSET + 0x0014)
#define DWMAC_DMAOMR       (DWMAC_DMA_OFFSET + 0x0018)
#define DWMAC_DMAIER       (DWMAC_DMA_OFFSET + 0x001C)
#define DWMAC_HWFR         (DWMAC_DMA_OFFSET + 0x0058)

/* MAC control bits */
#define DWMAC_MACCR_RE     BIT(2)
#define DWMAC_MACCR_TE     BIT(3)
#define DWMAC_MACCR_APCS   BIT(7)
#define DWMAC_MACCR_IPCO   BIT(10)
#define DWMAC_MACCR_DM     BIT(11)
#define DWMAC_MACCR_FES    BIT(14)
#define DWMAC_MACCR_PS     BIT(15)
#define DWMAC_MACCR_CSTF   BIT(25)

/* MAC frame filter bits */
#define DWMAC_MACFFR_PM    BIT(0)
#define DWMAC_MACFFR_HM    BIT(2)
#define DWMAC_MACFFR_PAM   BIT(4)

/* DMA status bits */
#define DWMAC_DMASR_TI     BIT(0)
#define DWMAC_DMASR_TBUS   BIT(2)
#define DWMAC_DMASR_RI     BIT(6)
#define DWMAC_DMASR_RBUS   BIT(7)
#define DWMAC_DMASR_AIS    BIT(15)

/* DMA operation mode bits */
#define DWMAC_DMAOMR_SR    BIT(1)
#define DWMAC_DMAOMR_OSF   BIT(2)
#define DWMAC_DMAOMR_ST    BIT(13)
#define DWMAC_DMAOMR_TSF   BIT(21)
#define DWMAC_DMAOMR_RSF   BIT(25)
#define DWMAC_DMAOMR_TTC   GENMASK(16, 14)
#define DWMAC_DMAOMR_RTC   GENMASK(4, 3)

/* DMA bus mode bits */
#define DWMAC_DMABMR_SR    BIT(0)
#define DWMAC_DMABMR_DA    BIT(1)
#define DWMAC_DMABMR_DSL   GENMASK(6, 2)
#define DWMAC_DMABMR_EDFE  BIT(7)
#define DWMAC_DMABMR_PBL   GENMASK(13, 8)
#define DWMAC_DMABMR_PR    GENMASK(15, 14)
#define DWMAC_DMABMR_FB    BIT(16)
#define DWMAC_DMABMR_RPBL  GENMASK(22, 17)
#define DWMAC_DMABMR_USP   BIT(23)
#define DWMAC_DMABMR_PBLx8 BIT(24)
#define DWMAC_DMABMR_AAL   BIT(25)
#define DWMAC_DMABMR_MB    BIT(26)

/* DMA interrupt enable bits */
#define DWMAC_DMAIER_TIE   BIT(0)
#define DWMAC_DMAIER_TBUIE BIT(2)
#define DWMAC_DMAIER_RIE   BIT(6)
#define DWMAC_DMAIER_RBUIE BIT(7)
#define DWMAC_DMAIER_AISE  BIT(15)
#define DWMAC_DMAIER_NISE  BIT(16)

/* Hardware Feature Register */
#define DWMAC_HWFR_10_100  BIT(0)
#define DWMAC_HWFR_1000    BIT(1)
#define DWMAC_HWFR_HD      BIT(2)
#define DWMAC_HWFR_HASHF   BIT(4)
#define DWMAC_HWFR_ADDMAC  BIT(5)
#define DWMAC_HWFR_PCS     BIT(6)
#define DWMAC_HWFR_SMA     BIT(8)
#define DWMAC_HWFR_PMTW    BIT(9)
#define DWMAC_HWFR_PMTM    BIT(10)
#define DWMAC_HWFR_RMON    BIT(11)
#define DWMAC_HWFR_TS2002  BIT(12)
#define DWMAC_HWFR_TS2008  BIT(13)
#define DWMAC_HWFR_TX_CHK  BIT(16)
#define DWMAC_HWFR_RXCHKV1 BIT(17)
#define DWMAC_HWFR_RXCHKV2 BIT(18)
#define DWMAC_HWFR_FIFO2K  BIT(19)
#define DWMAC_HWFR_ALTDESC BIT(24)

/* MAC management counters (MMC) */
#define DWMAC_MMC_BASE (DWMAC_MAC_OFFSET + 0x0100)

/* DWMAC v3.x MDIO registers (GMAC core) */
#define MAC_MDIO_ADDRESS (DWMAC_MAC_OFFSET + 0x0010)
#define MAC_MDIO_DATA    (DWMAC_MAC_OFFSET + 0x0014)

#define MAC_MDIO_ADDRESS_PA     GENMASK(15, 11)
#define MAC_MDIO_ADDRESS_RDA    GENMASK(10, 6)
#define MAC_MDIO_ADDRESS_CR     GENMASK(5, 2)
#define MAC_MDIO_ADDRESS_GWRITE BIT(1)
#define MAC_MDIO_ADDRESS_GBUSY  BIT(0)

#define MAC_MDIO_DATA_RA GENMASK(31, 16)
#define MAC_MDIO_DATA_GD GENMASK(15, 0)

#endif /* CONFIG_ETH_DWC_ETHER_1000_CORE */

/* MAC version register bits, the same in both cores */
#define DWMAC_VERSION_SNPSVER GENMASK(7, 0)
#define DWMAC_CORE_3_70       0x37U

/*
 * MAC management counters (MMC)
 *
 * The block has the same layout in both cores,
 * DWMAC_MMC_BASE being its offset.
 */
#define DWMAC_MMC_CONTROL               (DWMAC_MMC_BASE + 0x0000)
#define DWMAC_MMC_RX_INTERRUPT          (DWMAC_MMC_BASE + 0x0004)
#define DWMAC_MMC_TX_INTERRUPT          (DWMAC_MMC_BASE + 0x0008)
#define DWMAC_MMC_RX_INTERRUPT_MASK     (DWMAC_MMC_BASE + 0x000C)
#define DWMAC_MMC_TX_INTERRUPT_MASK     (DWMAC_MMC_BASE + 0x0010)
#define DWMAC_MMC_IPC_RX_INTERRUPT_MASK (DWMAC_MMC_BASE + 0x0100)
#define DWMAC_MMC_IPC_RX_INTERRUPT      (DWMAC_MMC_BASE + 0x0108)
#define DWMAC_MMC_FPE_TX_INTERRUPT      (DWMAC_MMC_BASE + 0x01A0)
#define DWMAC_MMC_FPE_TX_INTERRUPT_MASK (DWMAC_MMC_BASE + 0x01A4)
#define DWMAC_MMC_FPE_RX_INTERRUPT      (DWMAC_MMC_BASE + 0x01C0)
#define DWMAC_MMC_FPE_RX_INTERRUPT_MASK (DWMAC_MMC_BASE + 0x01C4)

/* MMC control bits */
#define DWMAC_MMC_CONTROL_CNTRST     BIT(0)
#define DWMAC_MMC_CONTROL_CNTSTOPRO  BIT(1)
#define DWMAC_MMC_CONTROL_RSTONRD    BIT(2)
#define DWMAC_MMC_CONTROL_CNTFREEZ   BIT(3)
#define DWMAC_MMC_CONTROL_CNTPRST    BIT(4)
#define DWMAC_MMC_CONTROL_CNTPRSTLVL BIT(5)
#define DWMAC_MMC_CONTROL_UCDBC      BIT(8)

/*
 * MMC counters
 *
 * Which of them exist depends on the IP version and on its configuration, so
 * each platform lists the ones it implements with DWMAC_MMC_COUNTERS_DEFINE().
 */
#define DWMAC_MMC_TX_OCTET_COUNT_GOOD_BAD              (DWMAC_MMC_BASE + 0x0014)
#define DWMAC_MMC_TX_PACKET_COUNT_GOOD_BAD             (DWMAC_MMC_BASE + 0x0018)
#define DWMAC_MMC_TX_BROADCAST_PACKETS_GOOD            (DWMAC_MMC_BASE + 0x001C)
#define DWMAC_MMC_TX_MULTICAST_PACKETS_GOOD            (DWMAC_MMC_BASE + 0x0020)
#define DWMAC_MMC_TX_64OCTETS_PACKETS_GOOD_BAD         (DWMAC_MMC_BASE + 0x0024)
#define DWMAC_MMC_TX_65TO127OCTETS_PACKETS_GOOD_BAD    (DWMAC_MMC_BASE + 0x0028)
#define DWMAC_MMC_TX_128TO255OCTETS_PACKETS_GOOD_BAD   (DWMAC_MMC_BASE + 0x002C)
#define DWMAC_MMC_TX_256TO511OCTETS_PACKETS_GOOD_BAD   (DWMAC_MMC_BASE + 0x0030)
#define DWMAC_MMC_TX_512TO1023OCTETS_PACKETS_GOOD_BAD  (DWMAC_MMC_BASE + 0x0034)
#define DWMAC_MMC_TX_1024TOMAXOCTETS_PACKETS_GOOD_BAD  (DWMAC_MMC_BASE + 0x0038)
#define DWMAC_MMC_TX_UNICAST_PACKETS_GOOD_BAD          (DWMAC_MMC_BASE + 0x003C)
#define DWMAC_MMC_TX_MULTICAST_PACKETS_GOOD_BAD        (DWMAC_MMC_BASE + 0x0040)
#define DWMAC_MMC_TX_BROADCAST_PACKETS_GOOD_BAD        (DWMAC_MMC_BASE + 0x0044)
#define DWMAC_MMC_TX_UNDERFLOW_ERROR_PACKETS           (DWMAC_MMC_BASE + 0x0048)
#define DWMAC_MMC_TX_SINGLE_COLLISION_GOOD_PACKETS     (DWMAC_MMC_BASE + 0x004C)
#define DWMAC_MMC_TX_MULTIPLE_COLLISION_GOOD_PACKETS   (DWMAC_MMC_BASE + 0x0050)
#define DWMAC_MMC_TX_DEFERRED_PACKETS                  (DWMAC_MMC_BASE + 0x0054)
#define DWMAC_MMC_TX_LATE_COLLISION_PACKETS            (DWMAC_MMC_BASE + 0x0058)
#define DWMAC_MMC_TX_EXCESSIVE_COLLISION_PACKETS       (DWMAC_MMC_BASE + 0x005C)
#define DWMAC_MMC_TX_CARRIER_ERROR_PACKETS             (DWMAC_MMC_BASE + 0x0060)
#define DWMAC_MMC_TX_OCTET_COUNT_GOOD                  (DWMAC_MMC_BASE + 0x0064)
#define DWMAC_MMC_TX_PACKET_COUNT_GOOD                 (DWMAC_MMC_BASE + 0x0068)
#define DWMAC_MMC_TX_EXCESSIVE_DEFERRAL_ERROR          (DWMAC_MMC_BASE + 0x006C)
#define DWMAC_MMC_TX_PAUSE_PACKETS                     (DWMAC_MMC_BASE + 0x0070)
#define DWMAC_MMC_TX_VLAN_PACKETS_GOOD                 (DWMAC_MMC_BASE + 0x0074)
#define DWMAC_MMC_TX_OSIZE_PACKETS_GOOD                (DWMAC_MMC_BASE + 0x0078)
#define DWMAC_MMC_RX_PACKETS_COUNT_GOOD_BAD            (DWMAC_MMC_BASE + 0x0080)
#define DWMAC_MMC_RX_OCTET_COUNT_GOOD_BAD              (DWMAC_MMC_BASE + 0x0084)
#define DWMAC_MMC_RX_OCTET_COUNT_GOOD                  (DWMAC_MMC_BASE + 0x0088)
#define DWMAC_MMC_RX_BROADCAST_PACKETS_GOOD            (DWMAC_MMC_BASE + 0x008C)
#define DWMAC_MMC_RX_MULTICAST_PACKETS_GOOD            (DWMAC_MMC_BASE + 0x0090)
#define DWMAC_MMC_RX_CRC_ERROR_PACKETS                 (DWMAC_MMC_BASE + 0x0094)
#define DWMAC_MMC_RX_ALIGNMENT_ERROR_PACKETS           (DWMAC_MMC_BASE + 0x0098)
#define DWMAC_MMC_RX_RUNT_ERROR_PACKETS                (DWMAC_MMC_BASE + 0x009C)
#define DWMAC_MMC_RX_JABBER_ERROR_PACKETS              (DWMAC_MMC_BASE + 0x00A0)
#define DWMAC_MMC_RX_UNDERSIZE_PACKETS_GOOD            (DWMAC_MMC_BASE + 0x00A4)
#define DWMAC_MMC_RX_OVERSIZE_PACKETS_GOOD             (DWMAC_MMC_BASE + 0x00A8)
#define DWMAC_MMC_RX_64OCTETS_PACKETS_GOOD_BAD         (DWMAC_MMC_BASE + 0x00AC)
#define DWMAC_MMC_RX_65TO127OCTETS_PACKETS_GOOD_BAD    (DWMAC_MMC_BASE + 0x00B0)
#define DWMAC_MMC_RX_128TO255OCTETS_PACKETS_GOOD_BAD   (DWMAC_MMC_BASE + 0x00B4)
#define DWMAC_MMC_RX_256TO511OCTETS_PACKETS_GOOD_BAD   (DWMAC_MMC_BASE + 0x00B8)
#define DWMAC_MMC_RX_512TO1023OCTETS_PACKETS_GOOD_BAD  (DWMAC_MMC_BASE + 0x00BC)
#define DWMAC_MMC_RX_1024TOMAXOCTETS_PACKETS_GOOD_BAD  (DWMAC_MMC_BASE + 0x00C0)
#define DWMAC_MMC_RX_UNICAST_PACKETS_GOOD              (DWMAC_MMC_BASE + 0x00C4)
#define DWMAC_MMC_RX_LENGTH_ERROR_PACKETS              (DWMAC_MMC_BASE + 0x00C8)
#define DWMAC_MMC_RX_OUT_OF_RANGE_TYPE_PACKETS         (DWMAC_MMC_BASE + 0x00CC)
#define DWMAC_MMC_RX_PAUSE_PACKETS                     (DWMAC_MMC_BASE + 0x00D0)
#define DWMAC_MMC_RX_FIFO_OVERFLOW_PACKETS             (DWMAC_MMC_BASE + 0x00D4)
#define DWMAC_MMC_RX_VLAN_PACKETS_GOOD_BAD             (DWMAC_MMC_BASE + 0x00D8)
#define DWMAC_MMC_RX_WATCHDOG_ERROR_PACKETS            (DWMAC_MMC_BASE + 0x00DC)
#define DWMAC_MMC_RX_RECEIVE_ERROR_PACKETS             (DWMAC_MMC_BASE + 0x00E0)
#define DWMAC_MMC_RX_CONTROL_PACKETS_GOOD              (DWMAC_MMC_BASE + 0x00E4)
#define DWMAC_MMC_TX_LPI_USEC_CNTR                     (DWMAC_MMC_BASE + 0x00EC)
#define DWMAC_MMC_TX_LPI_TRAN_CNTR                     (DWMAC_MMC_BASE + 0x00F0)
#define DWMAC_MMC_RX_LPI_USEC_CNTR                     (DWMAC_MMC_BASE + 0x00F4)
#define DWMAC_MMC_RX_LPI_TRAN_CNTR                     (DWMAC_MMC_BASE + 0x00F8)
#define DWMAC_MMC_RXIPV4_GOOD_PACKETS                  (DWMAC_MMC_BASE + 0x0110)
#define DWMAC_MMC_RXIPV4_HEADER_ERROR_PACKETS          (DWMAC_MMC_BASE + 0x0114)
#define DWMAC_MMC_RXIPV4_NO_PAYLOAD_PACKETS            (DWMAC_MMC_BASE + 0x0118)
#define DWMAC_MMC_RXIPV4_FRAGMENTED_PACKETS            (DWMAC_MMC_BASE + 0x011C)
#define DWMAC_MMC_RXIPV4_UDP_CHECKSUM_DISABLED_PACKETS (DWMAC_MMC_BASE + 0x0120)
#define DWMAC_MMC_RXIPV6_GOOD_PACKETS                  (DWMAC_MMC_BASE + 0x0124)
#define DWMAC_MMC_RXIPV6_HEADER_ERROR_PACKETS          (DWMAC_MMC_BASE + 0x0128)
#define DWMAC_MMC_RXIPV6_NO_PAYLOAD_PACKETS            (DWMAC_MMC_BASE + 0x012C)
#define DWMAC_MMC_RXUDP_GOOD_PACKETS                   (DWMAC_MMC_BASE + 0x0130)
#define DWMAC_MMC_RXUDP_ERROR_PACKETS                  (DWMAC_MMC_BASE + 0x0134)
#define DWMAC_MMC_RXTCP_GOOD_PACKETS                   (DWMAC_MMC_BASE + 0x0138)
#define DWMAC_MMC_RXTCP_ERROR_PACKETS                  (DWMAC_MMC_BASE + 0x013C)
#define DWMAC_MMC_RXICMP_GOOD_PACKETS                  (DWMAC_MMC_BASE + 0x0140)
#define DWMAC_MMC_RXICMP_ERROR_PACKETS                 (DWMAC_MMC_BASE + 0x0144)
#define DWMAC_MMC_RXIPV4_GOOD_OCTETS                   (DWMAC_MMC_BASE + 0x0150)
#define DWMAC_MMC_RXIPV4_HEADER_ERROR_OCTETS           (DWMAC_MMC_BASE + 0x0154)
#define DWMAC_MMC_RXIPV4_NO_PAYLOAD_OCTETS             (DWMAC_MMC_BASE + 0x0158)
#define DWMAC_MMC_RXIPV4_FRAGMENTED_OCTETS             (DWMAC_MMC_BASE + 0x015C)
#define DWMAC_MMC_RXIPV4_UDP_CHECKSUM_DISABLE_OCTETS   (DWMAC_MMC_BASE + 0x0160)
#define DWMAC_MMC_RXIPV6_GOOD_OCTETS                   (DWMAC_MMC_BASE + 0x0164)
#define DWMAC_MMC_RXIPV6_HEADER_ERROR_OCTETS           (DWMAC_MMC_BASE + 0x0168)
#define DWMAC_MMC_RXIPV6_NO_PAYLOAD_OCTETS             (DWMAC_MMC_BASE + 0x016C)
#define DWMAC_MMC_RXUDP_GOOD_OCTETS                    (DWMAC_MMC_BASE + 0x0170)
#define DWMAC_MMC_RXUDP_ERROR_OCTETS                   (DWMAC_MMC_BASE + 0x0174)
#define DWMAC_MMC_RXTCP_GOOD_OCTETS                    (DWMAC_MMC_BASE + 0x0178)
#define DWMAC_MMC_RXTCP_ERROR_OCTETS                   (DWMAC_MMC_BASE + 0x017C)
#define DWMAC_MMC_RXICMP_GOOD_OCTETS                   (DWMAC_MMC_BASE + 0x0180)
#define DWMAC_MMC_RXICMP_ERROR_OCTETS                  (DWMAC_MMC_BASE + 0x0184)
#define DWMAC_MMC_TX_FPE_FRAGMENT_CNTR                 (DWMAC_MMC_BASE + 0x01A8)
#define DWMAC_MMC_TX_HOLD_REQ_CNTR                     (DWMAC_MMC_BASE + 0x01AC)
#define DWMAC_MMC_RX_PACKET_ASSEMBLY_ERR_CNTR          (DWMAC_MMC_BASE + 0x01C8)
#define DWMAC_MMC_RX_PACKET_SMD_ERR_CNTR               (DWMAC_MMC_BASE + 0x01CC)
#define DWMAC_MMC_RX_PACKET_ASSEMBLY_OK_CNTR           (DWMAC_MMC_BASE + 0x01D0)
#define DWMAC_MMC_RX_FPE_FRAGMENT_CNTR                 (DWMAC_MMC_BASE + 0x01D4)

/*
 * Keys of the counters in the vendor specific Ethernet statistics. They follow
 * the names the Linux stmmac driver reports through ethtool.
 */
#define DWMAC_MMC_TX_OCTET_COUNT_GOOD_BAD_KEY              "mmc_tx_octetcount_gb"
#define DWMAC_MMC_TX_PACKET_COUNT_GOOD_BAD_KEY             "mmc_tx_framecount_gb"
#define DWMAC_MMC_TX_BROADCAST_PACKETS_GOOD_KEY            "mmc_tx_broadcastframe_g"
#define DWMAC_MMC_TX_MULTICAST_PACKETS_GOOD_KEY            "mmc_tx_multicastframe_g"
#define DWMAC_MMC_TX_64OCTETS_PACKETS_GOOD_BAD_KEY         "mmc_tx_64_octets_gb"
#define DWMAC_MMC_TX_65TO127OCTETS_PACKETS_GOOD_BAD_KEY    "mmc_tx_65_to_127_octets_gb"
#define DWMAC_MMC_TX_128TO255OCTETS_PACKETS_GOOD_BAD_KEY   "mmc_tx_128_to_255_octets_gb"
#define DWMAC_MMC_TX_256TO511OCTETS_PACKETS_GOOD_BAD_KEY   "mmc_tx_256_to_511_octets_gb"
#define DWMAC_MMC_TX_512TO1023OCTETS_PACKETS_GOOD_BAD_KEY  "mmc_tx_512_to_1023_octets_gb"
#define DWMAC_MMC_TX_1024TOMAXOCTETS_PACKETS_GOOD_BAD_KEY  "mmc_tx_1024_to_max_octets_gb"
#define DWMAC_MMC_TX_UNICAST_PACKETS_GOOD_BAD_KEY          "mmc_tx_unicast_gb"
#define DWMAC_MMC_TX_MULTICAST_PACKETS_GOOD_BAD_KEY        "mmc_tx_multicast_gb"
#define DWMAC_MMC_TX_BROADCAST_PACKETS_GOOD_BAD_KEY        "mmc_tx_broadcast_gb"
#define DWMAC_MMC_TX_UNDERFLOW_ERROR_PACKETS_KEY           "mmc_tx_underflow_error"
#define DWMAC_MMC_TX_SINGLE_COLLISION_GOOD_PACKETS_KEY     "mmc_tx_singlecol_g"
#define DWMAC_MMC_TX_MULTIPLE_COLLISION_GOOD_PACKETS_KEY   "mmc_tx_multicol_g"
#define DWMAC_MMC_TX_DEFERRED_PACKETS_KEY                  "mmc_tx_deferred"
#define DWMAC_MMC_TX_LATE_COLLISION_PACKETS_KEY            "mmc_tx_latecol"
#define DWMAC_MMC_TX_EXCESSIVE_COLLISION_PACKETS_KEY       "mmc_tx_exesscol"
#define DWMAC_MMC_TX_CARRIER_ERROR_PACKETS_KEY             "mmc_tx_carrier_error"
#define DWMAC_MMC_TX_OCTET_COUNT_GOOD_KEY                  "mmc_tx_octetcount_g"
#define DWMAC_MMC_TX_PACKET_COUNT_GOOD_KEY                 "mmc_tx_framecount_g"
#define DWMAC_MMC_TX_EXCESSIVE_DEFERRAL_ERROR_KEY          "mmc_tx_excessdef"
#define DWMAC_MMC_TX_PAUSE_PACKETS_KEY                     "mmc_tx_pause_frame"
#define DWMAC_MMC_TX_VLAN_PACKETS_GOOD_KEY                 "mmc_tx_vlan_frame_g"
#define DWMAC_MMC_TX_OSIZE_PACKETS_GOOD_KEY                "mmc_tx_oversize_g"
#define DWMAC_MMC_RX_PACKETS_COUNT_GOOD_BAD_KEY            "mmc_rx_framecount_gb"
#define DWMAC_MMC_RX_OCTET_COUNT_GOOD_BAD_KEY              "mmc_rx_octetcount_gb"
#define DWMAC_MMC_RX_OCTET_COUNT_GOOD_KEY                  "mmc_rx_octetcount_g"
#define DWMAC_MMC_RX_BROADCAST_PACKETS_GOOD_KEY            "mmc_rx_broadcastframe_g"
#define DWMAC_MMC_RX_MULTICAST_PACKETS_GOOD_KEY            "mmc_rx_multicastframe_g"
#define DWMAC_MMC_RX_CRC_ERROR_PACKETS_KEY                 "mmc_rx_crc_error"
#define DWMAC_MMC_RX_ALIGNMENT_ERROR_PACKETS_KEY           "mmc_rx_align_error"
#define DWMAC_MMC_RX_RUNT_ERROR_PACKETS_KEY                "mmc_rx_runt_error"
#define DWMAC_MMC_RX_JABBER_ERROR_PACKETS_KEY              "mmc_rx_jabber_error"
#define DWMAC_MMC_RX_UNDERSIZE_PACKETS_GOOD_KEY            "mmc_rx_undersize_g"
#define DWMAC_MMC_RX_OVERSIZE_PACKETS_GOOD_KEY             "mmc_rx_oversize_g"
#define DWMAC_MMC_RX_64OCTETS_PACKETS_GOOD_BAD_KEY         "mmc_rx_64_octets_gb"
#define DWMAC_MMC_RX_65TO127OCTETS_PACKETS_GOOD_BAD_KEY    "mmc_rx_65_to_127_octets_gb"
#define DWMAC_MMC_RX_128TO255OCTETS_PACKETS_GOOD_BAD_KEY   "mmc_rx_128_to_255_octets_gb"
#define DWMAC_MMC_RX_256TO511OCTETS_PACKETS_GOOD_BAD_KEY   "mmc_rx_256_to_511_octets_gb"
#define DWMAC_MMC_RX_512TO1023OCTETS_PACKETS_GOOD_BAD_KEY  "mmc_rx_512_to_1023_octets_gb"
#define DWMAC_MMC_RX_1024TOMAXOCTETS_PACKETS_GOOD_BAD_KEY  "mmc_rx_1024_to_max_octets_gb"
#define DWMAC_MMC_RX_UNICAST_PACKETS_GOOD_KEY              "mmc_rx_unicast_g"
#define DWMAC_MMC_RX_LENGTH_ERROR_PACKETS_KEY              "mmc_rx_length_error"
#define DWMAC_MMC_RX_OUT_OF_RANGE_TYPE_PACKETS_KEY         "mmc_rx_outofrangetype"
#define DWMAC_MMC_RX_PAUSE_PACKETS_KEY                     "mmc_rx_pause_frames"
#define DWMAC_MMC_RX_FIFO_OVERFLOW_PACKETS_KEY             "mmc_rx_fifo_overflow"
#define DWMAC_MMC_RX_VLAN_PACKETS_GOOD_BAD_KEY             "mmc_rx_vlan_frames_gb"
#define DWMAC_MMC_RX_WATCHDOG_ERROR_PACKETS_KEY            "mmc_rx_watchdog_error"
#define DWMAC_MMC_RX_RECEIVE_ERROR_PACKETS_KEY             "mmc_rx_error"
#define DWMAC_MMC_RX_CONTROL_PACKETS_GOOD_KEY              "mmc_rx_control_g"
#define DWMAC_MMC_TX_LPI_USEC_CNTR_KEY                     "mmc_tx_lpi_usec"
#define DWMAC_MMC_TX_LPI_TRAN_CNTR_KEY                     "mmc_tx_lpi_tran"
#define DWMAC_MMC_RX_LPI_USEC_CNTR_KEY                     "mmc_rx_lpi_usec"
#define DWMAC_MMC_RX_LPI_TRAN_CNTR_KEY                     "mmc_rx_lpi_tran"
#define DWMAC_MMC_RXIPV4_GOOD_PACKETS_KEY                  "mmc_rx_ipv4_gd"
#define DWMAC_MMC_RXIPV4_HEADER_ERROR_PACKETS_KEY          "mmc_rx_ipv4_hderr"
#define DWMAC_MMC_RXIPV4_NO_PAYLOAD_PACKETS_KEY            "mmc_rx_ipv4_nopay"
#define DWMAC_MMC_RXIPV4_FRAGMENTED_PACKETS_KEY            "mmc_rx_ipv4_frag"
#define DWMAC_MMC_RXIPV4_UDP_CHECKSUM_DISABLED_PACKETS_KEY "mmc_rx_ipv4_udsbl"
#define DWMAC_MMC_RXIPV6_GOOD_PACKETS_KEY                  "mmc_rx_ipv6_gd"
#define DWMAC_MMC_RXIPV6_HEADER_ERROR_PACKETS_KEY          "mmc_rx_ipv6_hderr"
#define DWMAC_MMC_RXIPV6_NO_PAYLOAD_PACKETS_KEY            "mmc_rx_ipv6_nopay"
#define DWMAC_MMC_RXUDP_GOOD_PACKETS_KEY                   "mmc_rx_udp_gd"
#define DWMAC_MMC_RXUDP_ERROR_PACKETS_KEY                  "mmc_rx_udp_err"
#define DWMAC_MMC_RXTCP_GOOD_PACKETS_KEY                   "mmc_rx_tcp_gd"
#define DWMAC_MMC_RXTCP_ERROR_PACKETS_KEY                  "mmc_rx_tcp_err"
#define DWMAC_MMC_RXICMP_GOOD_PACKETS_KEY                  "mmc_rx_icmp_gd"
#define DWMAC_MMC_RXICMP_ERROR_PACKETS_KEY                 "mmc_rx_icmp_err"
#define DWMAC_MMC_RXIPV4_GOOD_OCTETS_KEY                   "mmc_rx_ipv4_gd_octets"
#define DWMAC_MMC_RXIPV4_HEADER_ERROR_OCTETS_KEY           "mmc_rx_ipv4_hderr_octets"
#define DWMAC_MMC_RXIPV4_NO_PAYLOAD_OCTETS_KEY             "mmc_rx_ipv4_nopay_octets"
#define DWMAC_MMC_RXIPV4_FRAGMENTED_OCTETS_KEY             "mmc_rx_ipv4_frag_octets"
#define DWMAC_MMC_RXIPV4_UDP_CHECKSUM_DISABLE_OCTETS_KEY   "mmc_rx_ipv4_udsbl_octets"
#define DWMAC_MMC_RXIPV6_GOOD_OCTETS_KEY                   "mmc_rx_ipv6_gd_octets"
#define DWMAC_MMC_RXIPV6_HEADER_ERROR_OCTETS_KEY           "mmc_rx_ipv6_hderr_octets"
#define DWMAC_MMC_RXIPV6_NO_PAYLOAD_OCTETS_KEY             "mmc_rx_ipv6_nopay_octets"
#define DWMAC_MMC_RXUDP_GOOD_OCTETS_KEY                    "mmc_rx_udp_gd_octets"
#define DWMAC_MMC_RXUDP_ERROR_OCTETS_KEY                   "mmc_rx_udp_err_octets"
#define DWMAC_MMC_RXTCP_GOOD_OCTETS_KEY                    "mmc_rx_tcp_gd_octets"
#define DWMAC_MMC_RXTCP_ERROR_OCTETS_KEY                   "mmc_rx_tcp_err_octets"
#define DWMAC_MMC_RXICMP_GOOD_OCTETS_KEY                   "mmc_rx_icmp_gd_octets"
#define DWMAC_MMC_RXICMP_ERROR_OCTETS_KEY                  "mmc_rx_icmp_err_octets"
#define DWMAC_MMC_TX_FPE_FRAGMENT_CNTR_KEY                 "mmc_tx_fpe_fragment_cntr"
#define DWMAC_MMC_TX_HOLD_REQ_CNTR_KEY                     "mmc_tx_hold_req_cntr"
#define DWMAC_MMC_RX_PACKET_ASSEMBLY_ERR_CNTR_KEY          "mmc_rx_packet_assembly_err_cntr"
#define DWMAC_MMC_RX_PACKET_SMD_ERR_CNTR_KEY               "mmc_rx_packet_smd_err_cntr"
#define DWMAC_MMC_RX_PACKET_ASSEMBLY_OK_CNTR_KEY           "mmc_rx_packet_assembly_ok_cntr"
#define DWMAC_MMC_RX_FPE_FRAGMENT_CNTR_KEY                 "mmc_rx_fpe_fragment_cntr"

#define DWMAC_MMC_COUNTER_REG(counter)  DWMAC_MMC_##counter,
#define DWMAC_MMC_COUNTER_STAT(counter) { .key = DWMAC_MMC_##counter##_KEY },

/*
 * Define the MMC counters a platform implements. "list" is a function-like
 * macro invoking its argument once per counter, in the order the counters are
 * reported:
 *
 *   #define FOO_MMC_COUNTERS(X)          \
 *           X(TX_OCTET_COUNT_GOOD_BAD)   \
 *           X(TX_PACKET_COUNT_GOOD_BAD)
 *
 *   DWMAC_MMC_COUNTERS_DEFINE(foo_mmc, FOO_MMC_COUNTERS);
 *
 * DWMAC_MMC_CONFIG_INIT(foo_mmc) then goes into the struct dwmac_config
 * initializer. Both expand to nothing without vendor specific statistics.
 */
#if defined(CONFIG_NET_STATISTICS_ETHERNET_VENDOR)
#define DWMAC_MMC_COUNTERS_DEFINE(name, list)                                                      \
	static const uint16_t name##_regs[] = { list(DWMAC_MMC_COUNTER_REG) };                     \
	static struct net_stats_eth_vendor name##_vendor[] = {                                     \
		list(DWMAC_MMC_COUNTER_STAT)                                                       \
		{ .key = NULL, .value = 0 }                                                        \
	}
#define DWMAC_MMC_CONFIG_INIT(name) .mmc_regs = name##_regs, .mmc_vendor = name##_vendor,
#else
#define DWMAC_MMC_COUNTERS_DEFINE(name, list)
#define DWMAC_MMC_CONFIG_INIT(name)
#endif


#endif /* ZEPHYR_DRIVERS_ETHERNET_ETH_DWMAC_PRIV_H_ */

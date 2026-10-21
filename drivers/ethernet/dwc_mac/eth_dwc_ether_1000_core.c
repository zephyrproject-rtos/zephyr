/*
 * Driver for Synopsys DesignWare MAC (10/100/1000 Universal version)
 *
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(dwmac_core, CONFIG_ETHERNET_LOG_LEVEL);

#include <sys/types.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/cache.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/phy.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/device_mmio.h>
#include <ethernet/eth_stats.h>

#include "eth_dwmac_priv.h"
#include "../eth.h"

#define RX_FRAG_SIZE  CONFIG_NET_BUF_DATA_SIZE
#define TX_AVAIL_WAIT K_MSEC(1)

#define INC_WRAP(idx, size) ((idx) = ((idx) + 1) % (size))

#define TDES0_OWN BIT(31)
#define TDES0_IC  BIT(30)
#define TDES0_LS  BIT(29)
#define TDES0_FS  BIT(28)
#define TDES0_TER BIT(21)
#define TDES0_TCH BIT(20)
#define TDES0_TTSE BIT(25)
#define TDES0_TTSS BIT(17)
#define TDES0_ES  BIT(15)
#define TDES0_CIC GENMASK(23, 22)
/* Checksum Insertion Control values */
#define TDES0_CIC_IP_HDR FIELD_PREP(TDES0_CIC, 1)
#define TDES0_CIC_FULL   FIELD_PREP(TDES0_CIC, 3)

#define TDES1_TBS1 GENMASK(12, 0)
#define TDES1_TBS2 GENMASK(28, 16)

#define RDES0_OWN BIT(31)
#define RDES0_FL  GENMASK(29, 16)
#define RDES0_ES  BIT(15)
#define RDES0_TSV BIT(7)
#define RDES0_FS  BIT(9)
#define RDES0_LS  BIT(8)
/* normal descriptors */
#define RDES0_IPHE BIT(7)
#define RDES0_FT   BIT(5)
#define RDES0_PCE  BIT(0)
/* enhanced descriptors */
#define RDES0_ESA  BIT(0)

#define RDES1_RBS1 GENMASK(12, 0)
#define RDES1_RER  BIT(15)
#define RDES1_RCH  BIT(14)

#define RDES4_IPCB BIT(5)
#define RDES4_IPPE BIT(4)
#define RDES4_IPHE BIT(3)
#define RDES4_IPPT GENMASK(2, 0)
#define RDES4_IPPT_UNKNOWN 0U

#define RX_LEN_FROM_RDES0(rdes0) (FIELD_GET(RDES0_FL, (rdes0)))

#define TXDESC_PHYS_L(idx) phys_lo32(&p->tx_descs[idx])
#define RXDESC_PHYS_L(idx) phys_lo32(&p->rx_descs[idx])

static void dwmac_rx_refill(const struct device *dev);

static uint32_t phys_lo32(void *addr)
{
	return (uint32_t)(uintptr_t)addr;
}

static enum ethernet_hw_caps dwmac_caps(const struct device *dev __unused,
					struct net_if *iface __unused)
{
	return ETHERNET_LINK_10BASE | ETHERNET_LINK_100BASE
#ifdef CONFIG_NET_PROMISCUOUS_MODE
	       | ETHERNET_PROMISC_MODE
#endif
#ifdef CONFIG_NET_VLAN
	       | ETHERNET_HW_VLAN
#endif
#ifdef CONFIG_ETH_DWC_ETHER_RX_HW_CHECKSUM_EN
	       | ETHERNET_HW_RX_CHKSUM_OFFLOAD
#endif
#ifdef CONFIG_ETH_DWC_ETHER_TX_HW_CHECKSUM_EN
	       | ETHERNET_HW_TX_CHKSUM_OFFLOAD
#endif
#ifdef CONFIG_ETH_DWC_ETHER_MULTICAST_FILTER
	       | ETHERNET_HW_FILTERING
#endif
		;
}

static __maybe_unused unsigned int net_pkt_get_nbfrags(struct net_pkt *pkt)
{
	unsigned int nbfrags = 0U;

	NET_PKT_FRAG_FOR_EACH(pkt, frag) {
		nbfrags++;
	}

	return nbfrags;
}

/* The MAC computes the ICMPv4 checksum over the field as it is, so a
 * packet that carries its transport layer checksum already, a forwarded one
 * for example, gets the IPv4 header checksum only.
 */
static uint32_t tdes0_cic(struct net_pkt *pkt)
{
	if (!IS_ENABLED(CONFIG_ETH_DWC_ETHER_TX_HW_CHECKSUM_EN)) {
		return 0U;
	}

	return net_pkt_is_chksum_done(pkt) ? TDES0_CIC_IP_HDR : TDES0_CIC_FULL;
}

static int dwmac_send(const struct device *dev, struct net_pkt *pkt)
{
	DEVICE_DT_ASSUME_ANY(dev, snps_dwmac);

	struct dwmac_priv *p = dev->data;
	unsigned int d_idx, first_d_idx;
	struct dwmac_dma_desc *d;
	uint32_t des0_flags;
	uint32_t cic = tdes0_cic(pkt);

	LOG_DBG("pkt len/frags=%zu/%u", net_pkt_get_len(pkt), net_pkt_get_nbfrags(pkt));

	NET_PKT_FRAG_FOR_EACH(pkt, frag) {
		if (k_sem_take(&p->free_tx_descs, TX_AVAIL_WAIT) != 0) {
			LOG_DBG("no more free tx descriptors");
			NET_PKT_FRAG_FOR_EACH(pkt, frag1) {
				if (frag1 == frag) {
					break;
				}
				k_sem_give(&p->free_tx_descs);
				/* we can put 2 fragments in one descriptor */
				if (frag1->frags != NULL) {
					frag1 = frag1->frags;
				}
			}
			return -ENOMEM;
		}
		/* we can put 2 fragments in one descriptor */
		if (frag->frags != NULL) {
			frag = frag->frags;
		}
	}

	first_d_idx = p->tx_desc_head;
	d_idx = first_d_idx;
	des0_flags = TDES0_IC | cic;

	NET_PKT_FRAG_FOR_EACH(pkt, frag) {
		LOG_DBG("tx frag %p len=%zu", frag, frag->len);

		sys_cache_data_flush_range(frag->data, frag->len);

		d = &p->tx_descs[d_idx];
		d->des0 = des0_flags;

		if (d_idx == NB_TX_DESCS - 1) {
			d->des0 |= TDES0_TER;
		}

		d->des1 = FIELD_PREP(TDES1_TBS1, frag->len);
		d->des2 = phys_lo32(frag->data);

		if (frag->frags != NULL) {
			frag = frag->frags;
			d->des1 |= FIELD_PREP(TDES1_TBS2, frag->len);
			d->des3 = phys_lo32(frag->data);
			sys_cache_data_flush_range(frag->data, frag->len);
		}

		des0_flags = TDES0_OWN | TDES0_IC | cic;
		INC_WRAP(d_idx, NB_TX_DESCS);

		if (frag->frags == NULL) {
			d->des0 |= TDES0_LS;
		}
	}

	des0_flags = TDES0_OWN | TDES0_FS;

	if (IS_ENABLED(CONFIG_PTP_CLOCK_DWC_MAC) &&
		net_pkt_is_tx_timestamping(pkt)) {
		des0_flags |= TDES0_TTSE;
	}

	K_SPINLOCK(&p->spinlock) {
		net_pkt_ref(pkt);
		k_fifo_put(&p->tx_queue, pkt);

		p->tx_desc_head = d_idx;

		barrier_dmem_fence_full();

		d = &p->tx_descs[first_d_idx];
		d->des0 |= des0_flags;

		barrier_dmem_fence_full();
		DWMAC_REG_WRITE(DWMAC_DMATPDR, 0);
	}

	return 0;
}

static void dwmac_tx_release(const struct device *dev)
{
	struct dwmac_priv *p = dev->data;
	unsigned int d_idx;
	struct dwmac_dma_desc *d;
	uint32_t des0;

	for (d_idx = p->tx_desc_tail; d_idx != p->tx_desc_head; INC_WRAP(d_idx, NB_TX_DESCS)) {
		d = &p->tx_descs[d_idx];
		des0 = d->des0;

		if ((des0 & TDES0_OWN) != 0U) {
			break;
		}

		if ((des0 & TDES0_LS) != 0U) {
			struct net_pkt *pkt = k_fifo_get(&p->tx_queue, K_NO_WAIT);

			if (pkt != NULL) {
				LOG_DBG("pkt len/frags=%zu/%u", net_pkt_get_len(pkt),
					net_pkt_get_nbfrags(pkt));

#if defined(CONFIG_PTP_CLOCK_DWC_MAC)
				if ((des0 & TDES0_TTSS) != 0U) {
#if defined(CONFIG_ETH_DWC_ETHER_1000_CORE_EDFE)
					pkt->timestamp.second = d->des7;
					pkt->timestamp.nanosecond = DWMAC_PTP_SUBSEC_TO_NS(d->des6);
#else /* CONFIG_ETH_DWC_ETHER_1000_CORE_EDFE */
					pkt->timestamp.second = d->des3;
					pkt->timestamp.nanosecond = DWMAC_PTP_SUBSEC_TO_NS(d->des2);
#endif /* CONFIG_ETH_DWC_ETHER_1000_CORE_EDFE */
					net_if_add_tx_timestamp(pkt);
				}
#endif /* CONFIG_PTP_CLOCK_DWC_MAC */
			}

			net_pkt_unref(pkt);

			if ((des0 & TDES0_ES) != 0U) {
				LOG_DBG("tx error (DES0 = 0x%08x)", des0);
				eth_stats_update_errors_tx(p->iface);
			}
		}

		k_sem_give(&p->free_tx_descs);
	}

	p->tx_desc_tail = d_idx;
}

#if defined(CONFIG_PTP_CLOCK_DWC_MAC)
static void dwmac_receive_timestamp(struct net_pkt *pkt, struct dwmac_dma_desc *d)
{
#if defined(CONFIG_ETH_DWC_ETHER_1000_CORE_EDFE)
	if ((d->des0 & RDES0_TSV) == 0U) {
		return;
	}
	pkt->timestamp.second = d->des7;
	pkt->timestamp.nanosecond = DWMAC_PTP_SUBSEC_TO_NS(d->des6);
#else
	if (d->des2 == UINT32_MAX && d->des3 == UINT32_MAX) {
		return;
	}

	pkt->timestamp.second = d->des3;
	pkt->timestamp.nanosecond = DWMAC_PTP_SUBSEC_TO_NS(d->des2);
#endif /* CONFIG_ETH_DWC_ETHER_1000_CORE_EDFE */
	net_pkt_set_rx_timestamping(pkt, true);
}
#else
static void dwmac_receive_timestamp(struct net_pkt *pkt __unused, struct dwmac_dma_desc *d __unused)
{
}
#endif /* CONFIG_PTP_CLOCK_DWC_MAC */

#if defined(CONFIG_ETH_DWC_ETHER_1000_CORE_EDFE)
/*
 * The DMA drops frames with an IP header or payload checksum error (DT in
 * DMAOMR is clear), so a frame that gets here was either verified or bypassed
 * by the checksum offload engine. The extended status in RDES4 tells which;
 * claim a verified checksum only when the engine reports a payload type it
 * checks and no bypass.
 */
static void dwmac_rx_set_chksum_done(struct net_pkt *pkt, struct dwmac_dma_desc *d)
{
	if (!IS_ENABLED(CONFIG_ETH_DWC_ETHER_RX_HW_CHECKSUM_EN)) {
		return;
	}

	if ((d->des0 & RDES0_ESA) == 0U) {
		return;
	}

	if ((d->des4 & (RDES4_IPPE | RDES4_IPCB | RDES4_IPHE)) != 0U) {
		return;
	}

	if (FIELD_GET(RDES4_IPPT, d->des4) == RDES4_IPPT_UNKNOWN) {
		return;
	}

	net_pkt_set_chksum_done(pkt, true);
}
#else
/*
 * Normal descriptors report the result in RDES0 alone: FT set with IPHE and
 * PCE clear is an IPv4 or IPv6 frame whose payload the engine checked without
 * error. Every other combination is a non-IP frame, an error or a bypass.
 * With timestamping, bit 7 also reports an available timestamp, so such a
 * frame stays unmarked.
 */
static void dwmac_rx_set_chksum_done(struct net_pkt *pkt, struct dwmac_dma_desc *d)
{
	if (!IS_ENABLED(CONFIG_ETH_DWC_ETHER_RX_HW_CHECKSUM_EN)) {
		return;
	}

	if ((d->des0 & (RDES0_FT | RDES0_IPHE | RDES0_PCE)) != RDES0_FT) {
		return;
	}

	net_pkt_set_chksum_done(pkt, true);
}
#endif /* CONFIG_ETH_DWC_ETHER_1000_CORE_EDFE */

static void dwmac_receive(const struct device *dev)
{
	struct dwmac_priv *p = dev->data;
	struct dwmac_dma_desc *d;
	struct net_buf *frag;
	unsigned int d_idx;
	uint32_t des0;
	uint16_t bytes_so_far;
	unsigned int num_frags = 0U;

	for (d_idx = p->rx_desc_tail; d_idx != p->rx_desc_head;
	     INC_WRAP(d_idx, NB_RX_DESCS), num_frags++) {
		d = &p->rx_descs[d_idx];
		des0 = d->des0;

		if ((des0 & RDES0_OWN) != 0U) {
			break;
		}

		if ((des0 & RDES0_FS) != 0U) {
			p->rx_bytes = 0;
			if (p->rx_pkt != NULL) {
				eth_stats_update_errors_rx(p->iface);
				net_pkt_unref(p->rx_pkt);
			}
			p->rx_pkt = net_pkt_rx_alloc_on_iface(p->iface, K_NO_WAIT);
			if (p->rx_pkt == NULL) {
				eth_stats_update_errors_rx(p->iface);
			}
		}

		frag = p->rx_frags[d_idx];
		p->rx_frags[d_idx] = NULL;

		if (p->rx_pkt == NULL) {
			net_pkt_frag_unref(frag);
			continue;
		}

		sys_cache_data_invd_range(frag->data, frag->size);

		bytes_so_far = RX_LEN_FROM_RDES0(des0);

		if (bytes_so_far < p->rx_bytes) {
			eth_stats_update_errors_rx(p->iface);
			net_pkt_unref(p->rx_pkt);
			p->rx_pkt = NULL;
			net_pkt_frag_unref(frag);
			continue;
		}

		frag->len = bytes_so_far - p->rx_bytes;
		p->rx_bytes = bytes_so_far;
		net_pkt_frag_add(p->rx_pkt, frag);

		if ((des0 & RDES0_LS) != 0U) {
			if ((des0 & RDES0_ES) == 0U) {
				dwmac_receive_timestamp(p->rx_pkt, d);
				dwmac_rx_set_chksum_done(p->rx_pkt, d);

				if (net_recv_data(p->iface, p->rx_pkt) < 0) {
					net_pkt_unref(p->rx_pkt);
				}
			} else {
				LOG_DBG("rx error (DES0 = 0x%08x)", des0);
				eth_stats_update_errors_rx(p->iface);
				net_pkt_unref(p->rx_pkt);
			}
			p->rx_pkt = NULL;
		}
	}

	p->rx_desc_tail = d_idx;

	for (unsigned int i = 0; i < num_frags; i++) {
		if (IS_ENABLED(CONFIG_ETH_DWMAC_RX_REFILL_IRQ)) {
			dwmac_rx_refill(dev);
		} else {
			k_sem_give(&p->free_rx_descs);
		}
	}
}

static void dwmac_rx_refill_desc(const struct device *dev, struct net_buf *frag)
{
	struct dwmac_priv *p = dev->data;
	struct dwmac_dma_desc *d;
	unsigned int d_idx;

	d_idx = p->rx_desc_head;
	p->rx_frags[d_idx] = frag;

	d = &p->rx_descs[d_idx];
	__ASSERT(!(d->des0 & RDES0_OWN), "rx desc still owned");

	d->des1 = FIELD_PREP(RDES1_RBS1, frag->size);

	if (d_idx == NB_RX_DESCS - 1) {
		d->des1 |= RDES1_RER;
	}
	d->des2 = phys_lo32(frag->data);

	barrier_dmem_fence_full();

	d->des0 = RDES0_OWN;

	INC_WRAP(d_idx, NB_RX_DESCS);
	p->rx_desc_head = d_idx;
	DWMAC_REG_WRITE(DWMAC_DMARPDR, 0);

	LOG_DBG("desc sem/head/tail=%d/%d/%d %s", k_sem_count_get(&p->free_rx_descs),
		p->rx_desc_head, p->rx_desc_tail, k_is_in_isr() ? "ISR" : "thread");
}

static void dwmac_rx_refill(const struct device *dev)
{
	struct dwmac_priv *p = dev->data;
	struct net_buf *frag;

	frag = net_pkt_get_reserve_rx_data(RX_FRAG_SIZE, K_FOREVER);
	if (frag == NULL) {
		k_sem_give(&p->free_rx_descs);
		return;
	}

	K_SPINLOCK(&p->spinlock) {
		dwmac_rx_refill_desc(dev, frag);
	}
}

static void dwmac_rx_refill_thread(void *arg1, void *unused1, void *unused2)
{
	const struct device *dev = arg1;

	DEVICE_DT_ASSUME_ANY(dev, snps_dwmac);

	struct dwmac_priv *p = dev->data;

	ARG_UNUSED(unused1);
	ARG_UNUSED(unused2);

	while (true) {
		if (k_sem_take(&p->free_rx_descs, K_FOREVER) == 0) {
			dwmac_rx_refill(dev);
		}
	}
}

void dwmac_isr(const struct device *dev)
{
	DEVICE_DT_ASSUME_ANY(dev, snps_dwmac);

	uint32_t status;

	status = DWMAC_REG_READ(DWMAC_DMASR);
	DWMAC_REG_WRITE(DWMAC_DMASR, status);

	LOG_DBG("DMA status 0x%08x", status);

	if ((status & DWMAC_DMASR_AIS) != 0) {
		LOG_ERR("abnormal interrupt status (0x%08x)", status);
	}

	if ((status & DWMAC_DMASR_TI) != 0) {
		dwmac_tx_release(dev);
	}

	if ((status & DWMAC_DMASR_RI) != 0) {
		dwmac_receive(dev);
	}
}

static void dwmac_set_mac_addr(const struct device *dev, const uint8_t *addr)
{
	DWMAC_REG_WRITE(DWMAC_MACA0HR, (uint32_t)sys_get_le16(&addr[4]));
	DWMAC_REG_WRITE(DWMAC_MACA0LR, sys_get_le32(&addr[0]));
}

static int dwmac_set_config(const struct device *dev, struct net_if *iface __unused,
			    enum ethernet_config_type type, const struct ethernet_config *config)
{
	DEVICE_DT_ASSUME_ANY(dev, snps_dwmac);

	uint32_t reg __maybe_unused;

	switch (type) {
	case ETHERNET_CONFIG_TYPE_MAC_ADDRESS:
		dwmac_set_mac_addr(dev, config->mac_address.addr);
		break;
#if defined(CONFIG_NET_PROMISCUOUS_MODE)
	case ETHERNET_CONFIG_TYPE_PROMISC_MODE:
		reg = DWMAC_REG_READ(DWMAC_MACFFR);
		if (config->promisc_mode) {
			reg |= DWMAC_MACFFR_PM;
		} else {
			reg &= ~DWMAC_MACFFR_PM;
		}
		DWMAC_REG_WRITE(DWMAC_MACFFR, reg);
		break;
#endif
#if defined(CONFIG_ETH_DWC_ETHER_MULTICAST_FILTER)
	case ETHERNET_CONFIG_TYPE_FILTER:
		dwmac_setup_multicast_filter(dev, &config->filter);
		break;
#endif
	default:
		return -ENOTSUP;
	}

	return 0;
}

static void phy_link_state_changed(const struct device *phy_dev __unused,
				   struct phy_link_state *state, void *user_data)
{
	const struct device *dev = user_data;

	DEVICE_DT_ASSUME_ANY(dev, snps_dwmac);

	struct dwmac_priv *p = dev->data;
	uint32_t reg;

	if (state->is_up) {
		reg = DWMAC_REG_READ(DWMAC_MACCR);

		reg &= ~(DWMAC_MACCR_PS | DWMAC_MACCR_FES | DWMAC_MACCR_DM);

		if (PHY_LINK_IS_SPEED_100M(state->speed)) {
			reg |= DWMAC_MACCR_FES | DWMAC_MACCR_PS;
		} else if (PHY_LINK_IS_SPEED_10M(state->speed)) {
			reg |= DWMAC_MACCR_PS;
		} else {
			/* nothing to do for other speeds */
		}

		if (PHY_LINK_IS_FULL_DUPLEX(state->speed)) {
			reg |= DWMAC_MACCR_DM;
		}

		DWMAC_REG_WRITE(DWMAC_MACCR, reg);
	}

	net_eth_carrier_set(p->iface, state->is_up);
}

static const struct device *dwmac_get_phy(const struct device *dev, struct net_if *iface __unused)
{
	DEVICE_DT_ASSUME_ANY(dev, snps_dwmac);

	const struct dwmac_config *cfg = dev->config;

	return cfg->phy_dev;
}

static void dwmac_iface_init(struct net_if *iface)
{
	const struct device *dev = net_if_get_device(iface);

	DEVICE_DT_ASSUME_ANY(dev, snps_dwmac);

	struct dwmac_priv *p = dev->data;
	const struct dwmac_config *cfg = dev->config;

	p->iface = iface;

	ethernet_init(iface);
	k_sem_init(&p->free_tx_descs, NB_TX_DESCS - 1, NB_TX_DESCS - 1);
	k_sem_init(&p->free_rx_descs, NB_RX_DESCS - 1, NB_RX_DESCS - 1);
	k_fifo_init(&p->tx_queue);

	net_if_set_link_addr(iface, p->mac_addr, sizeof(p->mac_addr), NET_LINK_ETHERNET);
	dwmac_set_mac_addr(dev, p->mac_addr);

	if (!IS_ENABLED(CONFIG_ETH_DWC_ETHER_MULTICAST_FILTER)) {
		/* Pass all multicast frames */
		DWMAC_REG_WRITE(DWMAC_MACFFR, DWMAC_REG_READ(DWMAC_MACFFR) | DWMAC_MACFFR_PAM);
	} else if (IS_ENABLED(CONFIG_ETH_DWC_ETHER_MULTICAST_FILTER_HASH)) {
		DWMAC_REG_WRITE(DWMAC_MACFFR, DWMAC_REG_READ(DWMAC_MACFFR) | DWMAC_MACFFR_HM);
	} else {
		/* multicast is perfect filtered against the MAC address entries,
		 * which is the default filter mode
		 */
	}

	net_if_carrier_off(iface);
	if (device_is_ready(cfg->phy_dev)) {
		phy_link_callback_set(cfg->phy_dev, phy_link_state_changed, (void *)dev);
	}

	k_thread_create(&p->rx_refill_thread, p->rx_refill_thread_stack,
			K_KERNEL_STACK_SIZEOF(p->rx_refill_thread_stack), dwmac_rx_refill_thread,
			(void *)dev, NULL, NULL, CONFIG_ETH_DWMAC_RX_REFILL_THREAD_PRIORITY,
			K_ESSENTIAL, K_NO_WAIT);
	k_thread_name_set(&p->rx_refill_thread, "dwmac_rx_refill");

	DWMAC_REG_WRITE(DWMAC_DMAIER,
			DWMAC_DMAIER_NISE |
			DWMAC_DMAIER_RIE |
			DWMAC_DMAIER_TIE |
			DWMAC_DMAIER_AISE);

	DWMAC_REG_WRITE(DWMAC_DMAOMR,
			DWMAC_REG_READ(DWMAC_DMAOMR) |
			DWMAC_DMAOMR_SR |
			DWMAC_DMAOMR_ST);

	DWMAC_REG_WRITE(DWMAC_MACCR,
			DWMAC_REG_READ(DWMAC_MACCR) |
			DWMAC_MACCR_APCS |
			DWMAC_MACCR_CSTF |
			DWMAC_MACCR_TE |
			DWMAC_MACCR_RE);
}

#if defined(CONFIG_NET_STATISTICS_ETHERNET)
#if defined(CONFIG_NET_STATISTICS_ETHERNET_VENDOR)
static void dwmac_stats_init(const struct device *dev)
{
	const struct dwmac_config *cfg = dev->config;
	struct dwmac_priv *p = dev->data;

	if (cfg->mmc_vendor == NULL) {
		return;
	}

	/*
	 * The counters are read as they are: they roll over like the 32-bit
	 * values they are reported in, so neither reset on read nor the
	 * counter interrupts are needed.
	 */
	DWMAC_REG_WRITE(DWMAC_MMC_CONTROL, DWMAC_MMC_CONTROL_CNTRST);

	p->stats.vendor = cfg->mmc_vendor;
}

static void dwmac_stats_update(const struct device *dev)
{
	const struct dwmac_config *cfg = dev->config;

	if (cfg->mmc_vendor == NULL) {
		return;
	}

	for (size_t i = 0; cfg->mmc_vendor[i].key != NULL; i++) {
		cfg->mmc_vendor[i].value = DWMAC_REG_READ(cfg->mmc_regs[i]);
	}
}
#endif /* CONFIG_NET_STATISTICS_ETHERNET_VENDOR */

static struct net_stats_eth *dwmac_stats(const struct device *dev, struct net_if *iface,
					 uint32_t type)
{
	DEVICE_DT_ASSUME_ANY(dev, snps_dwmac);

	struct dwmac_priv *p = dev->data;

	ARG_UNUSED(iface);

#if defined(CONFIG_NET_STATISTICS_ETHERNET_VENDOR)
	if ((type & ETHERNET_STATS_TYPE_VENDOR) != 0U) {
		dwmac_stats_update(dev);
	}
#else
	ARG_UNUSED(type);
#endif

	return &p->stats;
}
#endif /* CONFIG_NET_STATISTICS_ETHERNET */

int dwmac_probe(const struct device *dev)
{
	DEVICE_DT_ASSUME_ANY(dev, snps_dwmac);

	struct dwmac_priv *p = dev->data;
	int ret;
	k_timepoint_t timeout;
	uint32_t reg_val;

	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);

	ret = dwmac_bus_init(dev);
	if (ret < 0) {
		return ret;
	}

	DWMAC_REG_WRITE(DWMAC_DMABMR, DWMAC_REG_READ(DWMAC_DMABMR) | DWMAC_DMABMR_SR);

	timeout = sys_timepoint_calc(K_MSEC(100));
	while ((DWMAC_REG_READ(DWMAC_DMABMR) & DWMAC_DMABMR_SR) != 0U) {
		if (sys_timepoint_expired(timeout)) {
			LOG_ERR("unable to reset hardware");
			return -EIO;
		}
	}

	reg_val = DWMAC_REG_READ(DWMAC_MACVERR);
	LOG_INF("HW version %u.%u0", (reg_val >> 4) & 0xf, reg_val & 0xf);

	/* get configured hardware features */
	p->feature0 = DWMAC_REG_READ(DWMAC_HWFR);
	LOG_DBG("hw_feature: 0x%08x", p->feature0);
	/* early IP versions don't support this register */
	if (p->feature0 != 0) {
		LOG_DBG("10/100 Mbps support: %s",
			(p->feature0 & DWMAC_HWFR_10_100) ? "yes" : "no");
		LOG_DBG("1000 Mbps support: %s", (p->feature0 & DWMAC_HWFR_1000) ? "yes" : "no");
		LOG_DBG("Half-duplex support: %s", (p->feature0 & DWMAC_HWFR_HD) ? "yes" : "no");
		LOG_DBG("Expanded DA Hash Filter: %s",
			(p->feature0 & DWMAC_HWFR_HASHF) ? "yes" : "no");
		LOG_DBG("Multiple MAC Addr Reg: %s",
			(p->feature0 & DWMAC_HWFR_ADDMAC) ? "yes" : "no");
		LOG_DBG("PCS register support: %s", (p->feature0 & DWMAC_HWFR_PCS) ? "yes" : "no");
		LOG_DBG("SMA(MDIO) support: %s",
			(p->feature0 & DWMAC_HWFR_SMA) ? "yes" : "no");
		LOG_DBG("PMT Remote Wakeup support: %s",
			(p->feature0 & DWMAC_HWFR_PMTW) ? "yes" : "no");
		LOG_DBG("PMT Magic Packet support: %s",
			(p->feature0 & DWMAC_HWFR_PMTM) ? "yes" : "no");
		LOG_DBG("RMON support: %s", (p->feature0 & DWMAC_HWFR_RMON) ? "yes" : "no");
		LOG_DBG("IEEE 1588-2002 support: %s",
			(p->feature0 & DWMAC_HWFR_TS2002) ? "yes" : "no");
		LOG_DBG("IEEE 1588-2008 support: %s",
			(p->feature0 & DWMAC_HWFR_TS2008) ? "yes" : "no");
		LOG_DBG("TX Checksum Offload support: %s",
			(p->feature0 & DWMAC_HWFR_TX_CHK) ? "yes" : "no");
		LOG_DBG("RX Checksum Offload support: %s",
			(p->feature0 & DWMAC_HWFR_RXCHKV1) ? "yes" : "no");
		LOG_DBG("RX Checksum Offload v2 support: %s",
			(p->feature0 & DWMAC_HWFR_RXCHKV2) ? "yes" : "no");
		LOG_DBG(">2K FIFO support: %s", (p->feature0 & DWMAC_HWFR_FIFO2K) ? "yes" : "no");
		LOG_DBG("Alternate Descriptor support: %s",
			(p->feature0 & DWMAC_HWFR_ALTDESC) ? "yes" : "no");
	}

	/*
	 * The MMC counters run from reset with their interrupts unmasked. A
	 * counter reaching half or full scale raises the MAC interrupt until
	 * that counter is read, which the interrupt handler never does.
	 */
	DWMAC_REG_WRITE(DWMAC_MMC_RX_INTERRUPT_MASK, UINT32_MAX);
	DWMAC_REG_WRITE(DWMAC_MMC_TX_INTERRUPT_MASK, UINT32_MAX);
	DWMAC_REG_WRITE(DWMAC_MMC_IPC_RX_INTERRUPT_MASK, UINT32_MAX);

	DWMAC_REG_WRITE(DWMAC_DMAOMR, DWMAC_DMAOMR_TSF | DWMAC_DMAOMR_RSF);

	ret = dwmac_platform_init(dev);
	if (ret < 0) {
		return ret;
	}

	memset(p->tx_descs, 0, NB_TX_DESCS * sizeof(struct dwmac_dma_desc));
	memset(p->rx_descs, 0, NB_RX_DESCS * sizeof(struct dwmac_dma_desc));

	reg_val = DWMAC_REG_READ(DWMAC_DMABMR) & ~DWMAC_DMABMR_PBL;
	reg_val |= FIELD_PREP(DWMAC_DMABMR_PBL, 32);

	if (IS_ENABLED(CONFIG_ETH_DWC_ETHER_1000_CORE_EDFE)) {
		reg_val |= DWMAC_DMABMR_EDFE;
	}

	DWMAC_REG_WRITE(DWMAC_DMABMR, reg_val);

	DWMAC_REG_WRITE(DWMAC_DMATDLAR, TXDESC_PHYS_L(0));
	DWMAC_REG_WRITE(DWMAC_DMARDLAR, RXDESC_PHYS_L(0));

	if (IS_ENABLED(CONFIG_ETH_DWC_ETHER_RX_HW_CHECKSUM_EN)) {
		DWMAC_REG_WRITE(DWMAC_MACCR, DWMAC_REG_READ(DWMAC_MACCR) | DWMAC_MACCR_IPCO);
	}

#if defined(CONFIG_NET_STATISTICS_ETHERNET_VENDOR)
	dwmac_stats_init(dev);
#endif

	return 0;
}

DEVICE_API(ethernet, dwmac_api) = {
	.iface_api.init = dwmac_iface_init,
	.get_capabilities = dwmac_caps,
	.set_config = dwmac_set_config,
	.get_phy = dwmac_get_phy,
	.send = dwmac_send,
#if defined(CONFIG_PTP_CLOCK_DWC_MAC)
	.get_ptp_clock = dwmac_get_ptp_clock,
#endif
#if defined(CONFIG_NET_STATISTICS_ETHERNET)
	.get_stats_type = dwmac_stats,
#endif
};

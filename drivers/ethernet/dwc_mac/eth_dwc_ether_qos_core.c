/*
 * Driver for Synopsys DesignWare MAC
 *
 * Copyright (c) 2021 BayLibre SAS
 *
 * SPDX-License-Identifier: Apache-2.0
 */


#define LOG_MODULE_NAME dwmac_core
#define LOG_LEVEL CONFIG_ETHERNET_LOG_LEVEL
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(LOG_MODULE_NAME);

#include <sys/types.h>
#include <zephyr/kernel.h>
#include <zephyr/cache.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/phy.h>
#include <zephyr/sys/barrier.h>
#include <ethernet/eth_stats.h>

#include "eth_dwmac_priv.h"
#include "../eth.h"


/*
 * This driver references network data fragments with a zero-copy approach.
 * Even though the hardware can store received packets with an arbitrary
 * offset in memory, the gap bytes in the first word will be overwritten,
 * and subsequent fragments have to be buswidth-aligned anyway.
 * This means CONFIG_NET_BUF_VARIABLE_DATA_SIZE requires special care due
 * to its refcount byte placement, so we take the easy way out for now.
 */
#ifdef CONFIG_NET_BUF_VARIABLE_DATA_SIZE
#error "CONFIG_NET_BUF_VARIABLE_DATA_SIZE=y is not supported"
#endif

/* size of pre-allocated packet fragments */
#define RX_FRAG_SIZE CONFIG_NET_BUF_DATA_SIZE

/*
 * Grace period to wait for TX descriptor/fragment availability.
 * Worst case estimate is 1514*8 bits at 10 mbps for an existing packet
 * to be sent and freed, therefore 1ms is far more than enough.
 * Beyond that we'll drop the packet.
 */
#define TX_AVAIL_WAIT K_MSEC(1)

/*
 * Grace period for each step of stopping transmission and reception.
 * Draining a 16 KiB TX FIFO at 10 mbps takes about 13ms.
 */
#define STOP_TIMEOUT_US (100U * USEC_PER_MSEC)

/* descriptor index iterators */
#define INC_WRAP(idx, size) ((idx) = ((idx) + 1) % (size))

/*
 * Descriptor physical location .
 * MMU is special here as we have a separate uncached mapping that is
 * different from the normal RAM virt_to_phys mapping.
 */
#ifdef CONFIG_MMU
#define TXDESC_PHYS_H(idx) phys_hi32(&p->tx_descs_phys[idx])
#define TXDESC_PHYS_L(idx) phys_lo32(&p->tx_descs_phys[idx])
#define RXDESC_PHYS_H(idx) phys_hi32(&p->rx_descs_phys[idx])
#define RXDESC_PHYS_L(idx) phys_lo32(&p->rx_descs_phys[idx])
#else
#define TXDESC_PHYS_H(idx) phys_hi32(&p->tx_descs[idx])
#define TXDESC_PHYS_L(idx) phys_lo32(&p->tx_descs[idx])
#define RXDESC_PHYS_H(idx) phys_hi32(&p->rx_descs[idx])
#define RXDESC_PHYS_L(idx) phys_lo32(&p->rx_descs[idx])
#endif

/*
 * If dribbling error flag (RDES3_DE) is set but CRC error flag (RDES3_CE)
 * is not set, the packet is still valid and can be passed up to the stack.
 * Therefore, exclude the dribbling error flag from the error mask to avoid
 * dropping valid packets.
 */
#define RDES3_ERROR_MASK (RDES3_RE | RDES3_OE | RDES3_RWT | RDES3_GP | RDES3_CE)

static inline uint32_t phys_hi32(void *addr)
{
	/* trickery to avoid compiler warnings on 32-bit build targets */
	if (sizeof(void *) > 4) {
		uint64_t hi = POINTER_TO_UINT(addr);

		return hi >> 32;
	}
	return 0;
}

static inline uint32_t phys_lo32(void *addr)
{
	return (uint32_t)POINTER_TO_UINT(addr);
}

static enum ethernet_hw_caps dwmac_caps(const struct device *dev, struct net_if *iface __unused)
{
	DEVICE_DT_ASSUME_ANY(dev, snps_dwmac);

	struct dwmac_priv *p = dev->data;
	enum ethernet_hw_caps caps = 0;

	if (p->feature0 & MAC_HW_FEATURE0_GMIISEL) {
		caps |= ETHERNET_LINK_1000BASE;
	}

	if (p->feature0 & MAC_HW_FEATURE0_MIISEL) {
		caps |= ETHERNET_LINK_10BASE | ETHERNET_LINK_100BASE;
	}

	caps |= ETHERNET_PROMISC_MODE;

#ifdef CONFIG_NET_VLAN
	caps |= ETHERNET_HW_VLAN;
#endif
#ifdef CONFIG_ETH_DWC_ETHER_MULTICAST_FILTER
	caps |= ETHERNET_HW_FILTERING;
#endif

#ifdef CONFIG_ETH_DWC_ETHER_RX_HW_CHECKSUM_EN
	caps |= ETHERNET_HW_RX_CHKSUM_OFFLOAD;
#endif

#ifdef CONFIG_ETH_DWC_ETHER_TX_HW_CHECKSUM_EN
	caps |= ETHERNET_HW_TX_CHKSUM_OFFLOAD;
#endif

	return caps;
}

/* for debug logs */
static __maybe_unused unsigned int net_pkt_get_nbfrags(struct net_pkt *pkt)
{
	unsigned int nbfrags = 0U;

	NET_PKT_FRAG_FOR_EACH(pkt, frag) {
		nbfrags++;
	}

	return nbfrags;
}

static int dwmac_send(const struct device *dev, struct net_pkt *pkt)
{
	DEVICE_DT_ASSUME_ANY(dev, snps_dwmac);

	struct dwmac_priv *p = dev->data;
	unsigned int pkt_len = net_pkt_get_len(pkt);
	unsigned int d_idx;
	struct dwmac_dma_desc *d;
	uint32_t des2_flags, des3_flags;

	LOG_DBG("pkt len/frags=%u/%u", pkt_len, net_pkt_get_nbfrags(pkt));

	NET_PKT_FRAG_FOR_EACH(pkt, frag) {
		if (k_sem_take(&p->free_tx_descs, TX_AVAIL_WAIT) < 0) {

			LOG_DBG("no more free tx descriptors");
			NET_PKT_FRAG_FOR_EACH(pkt, frag1) {
				if (frag1 == frag) {
					break;
				}
				k_sem_give(&p->free_tx_descs);

				if (!IS_ENABLED(CONFIG_64BIT) && (frag1->frags != NULL)) {
					/*
					 * On 32-bit, each descriptor can accept two fragments.
					 * Skip over the next fragment in the chain to ensure
					 * we only increment the "free descriptors" count once
					 * per two fragments.
					 */
					frag1 = frag1->frags;
				}
			}
			return -ENOMEM;
		}

		if (!IS_ENABLED(CONFIG_64BIT) && (frag->frags != NULL)) {
			/* Same logic as above */
			frag = frag->frags;
		}
	}

	/* initial flag values */
	des2_flags = TDES2_IOC;
	des3_flags = TDES3_FD | TDES3_OWN;

	if (IS_ENABLED(CONFIG_PTP_CLOCK_DWC_MAC) &&
		net_pkt_is_tx_timestamping(pkt)) {
		des2_flags |= TDES2_TTSE;
	}

	/* The MAC computes the ICMPv4 checksum over the field as it is, so a
	 * packet that carries its transport layer checksum already, a forwarded
	 * one for example, gets the IPv4 header checksum only.
	 */
	if (IS_ENABLED(CONFIG_ETH_DWC_ETHER_TX_HW_CHECKSUM_EN)) {
		des3_flags |= net_pkt_is_chksum_done(pkt) ? TDES3_CIC_IP_HDR : TDES3_CIC;
	}

	/* map packet fragments */
	d_idx = p->tx_desc_head;
	NET_PKT_FRAG_FOR_EACH(pkt, frag) {
		LOG_DBG("desc sem/head/tail=%d/%d/%d",
			k_sem_count_get(&p->free_tx_descs),
			p->tx_desc_head, p->tx_desc_tail);

		sys_cache_data_flush_range(frag->data, frag->len);
		LOG_DBG("d[%d]: frag %p len %d", d_idx, (void *)frag->data, frag->len);

		/* fill the descriptor */
		d = &p->tx_descs[d_idx];
		d->des0 = phys_lo32(frag->data);
		d->des2 = frag->len | des2_flags;
		d->des3 = pkt_len | des3_flags;

		if (IS_ENABLED(CONFIG_64BIT)) {
			d->des1 = phys_hi32(frag->data);
		} else if (frag->frags == NULL) {
			d->des1 = 0U;
		} else {
			frag = frag->frags;
			d->des2 |= FIELD_PREP(TDES2_B2L, frag->len);
			d->des1 = phys_lo32(frag->data);
			sys_cache_data_flush_range(frag->data, frag->len);
			LOG_DBG("d[%d]: frag %p len %d", d_idx, (void *)frag->data, frag->len);
		}

		/* clear the FD flag on subsequent descriptors */
		des3_flags &= ~TDES3_FD;

		INC_WRAP(d_idx, NB_TX_DESCS);

		if (frag->frags == NULL) {
			/* set LD flag on last descriptor */
			d->des3 |= TDES3_LD;
		}
	};

	net_pkt_ref(pkt);
	k_fifo_put(&p->tx_queue, pkt);

	/* update the descriptor index head */
	p->tx_desc_head = d_idx;

	/* make sure all the above made it to memory */
	barrier_dmem_fence_full();

	/* lastly notify the hardware */
	DWMAC_REG_WRITE(DMA_CHn_TXDESC_TAIL_PTR(0), TXDESC_PHYS_L(d_idx));

	return 0;
}

static void dwmac_tx_release(const struct device *dev)
{
	struct dwmac_priv *p = dev->data;
	unsigned int d_idx;
	struct dwmac_dma_desc *d;
	uint32_t des3_val;

	for (d_idx = p->tx_desc_tail;
	     d_idx != p->tx_desc_head;
	     INC_WRAP(d_idx, NB_TX_DESCS), k_sem_give(&p->free_tx_descs)) {

		LOG_DBG("desc sem/tail/head=%d/%d/%d",
			k_sem_count_get(&p->free_tx_descs),
			p->tx_desc_tail, p->tx_desc_head);

		d = &p->tx_descs[d_idx];
		des3_val = d->des3;
		LOG_DBG("TDES3[%d] = 0x%08x", d_idx, des3_val);

		/* stop here if hardware still owns it */
		if (des3_val & TDES3_OWN) {
			break;
		}

		/* last packet descriptor: */
		if (des3_val & TDES3_LD) {
			struct net_pkt *pkt = k_fifo_get(&p->tx_queue, K_NO_WAIT);

			if (pkt != NULL) {
				LOG_DBG("pkt len/frags=%zu/%u", net_pkt_get_len(pkt),
					net_pkt_get_nbfrags(pkt));

#ifdef CONFIG_PTP_CLOCK_DWC_MAC
				if ((des3_val & TDES3_TTSS) != 0U) {
					pkt->timestamp.second = d->des1;
					pkt->timestamp.nanosecond = DWMAC_PTP_SUBSEC_TO_NS(d->des0);
					net_if_add_tx_timestamp(pkt);
				}
#endif /* CONFIG_PTP_CLOCK_DWC_MAC */
			}

			net_pkt_unref(pkt);

			/* log any errors */
			if (des3_val & TDES3_ES) {
				LOG_ERR("tx error (DES3 = 0x%08x)", des3_val);
				eth_stats_update_errors_tx(p->iface);
			}
		}
	}
	p->tx_desc_tail = d_idx;
}

static void dwmac_rx_refill(const struct device *dev);

/*
 * The MTL drops packets with an IP header or payload checksum error
 * (DIS_TCP_EF is clear), so a packet that gets here was either verified or
 * bypassed by the checksum offload engine. Claim a verified checksum only
 * when the engine reports a payload type it checks and no bypass.
 */
static void dwmac_rx_set_chksum_done(struct net_pkt *pkt, uint32_t des3_val, uint32_t des1_val)
{
	uint32_t pt;

	if (!IS_ENABLED(CONFIG_ETH_DWC_ETHER_RX_HW_CHECKSUM_EN)) {
		return;
	}

	if ((des3_val & RDES3_RS1V) == 0U) {
		return;
	}

	if ((des1_val & (RDES1_IPCE | RDES1_IPCB | RDES1_IPHE)) != 0U) {
		return;
	}

	pt = FIELD_GET(RDES1_PT, des1_val);
	if (pt != RDES1_PT_UDP && pt != RDES1_PT_TCP && pt != RDES1_PT_ICMP) {
		return;
	}

	net_pkt_set_chksum_done(pkt, true);
}

static void dwmac_receive(const struct device *dev)
{
	struct dwmac_priv *p = dev->data;
	struct dwmac_dma_desc *d;
	struct net_buf *frag;
	unsigned int d_idx;
	uint32_t des3_val;
	uint16_t bytes_so_far;
	unsigned int num_frags = 0U;

	for (d_idx = p->rx_desc_tail; d_idx != p->rx_desc_head;
	     INC_WRAP(d_idx, NB_RX_DESCS), num_frags++) {

		LOG_DBG("desc sem/tail/head=%d/%d/%d",
			k_sem_count_get(&p->free_rx_descs),
			d_idx, p->rx_desc_head);

		d = &p->rx_descs[d_idx];
		des3_val = d->des3;
		LOG_DBG("RDES3[%d] = 0x%08x", d_idx, des3_val);

		/* stop here if hardware still owns it */
		if (des3_val & RDES3_OWN) {
			break;
		}

		/* retrieve current fragment */
		frag = p->rx_frags[d_idx];
		p->rx_frags[d_idx] = NULL;

		/* a context descriptor, it contains the packet's timestamp */
		if (des3_val & RDES3_CTXT) {
			net_pkt_frag_unref(frag);
#ifdef CONFIG_PTP_CLOCK_DWC_MAC
			if (p->rx_pkt != NULL) {
				if (d->des0 != UINT32_MAX && d->des1 != UINT32_MAX) {
					p->rx_pkt->timestamp.second = d->des1;
					p->rx_pkt->timestamp.nanosecond =
						DWMAC_PTP_SUBSEC_TO_NS(d->des0);
					net_pkt_set_rx_timestamping(p->rx_pkt, true);
				}

				if (net_recv_data(p->iface, p->rx_pkt) < 0) {
					net_pkt_unref(p->rx_pkt);
				}
				p->rx_pkt = NULL;
			}
#endif
			continue;
		}

		/* a packet's first descriptor: */
		if (des3_val & RDES3_FD) {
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

		if (p->rx_pkt == NULL) {
			net_pkt_frag_unref(frag);
			continue;
		}

		sys_cache_data_invd_range(frag->data, frag->size);

		bytes_so_far = FIELD_GET(RDES3_PL, des3_val);
		frag->len = bytes_so_far - p->rx_bytes;
		p->rx_bytes = bytes_so_far;
		net_pkt_frag_add(p->rx_pkt, frag);

		/* last descriptor: */
		if (des3_val & RDES3_LD) {
			/* submit packet if no errors */
			if ((des3_val & RDES3_ERROR_MASK) == 0) {
				LOG_DBG("pkt len/frags=%zd/%d",
					net_pkt_get_len(p->rx_pkt),
					net_pkt_get_nbfrags(p->rx_pkt));
				dwmac_rx_set_chksum_done(p->rx_pkt, des3_val, d->des1);
#ifdef CONFIG_PTP_CLOCK_DWC_MAC
				/*
				 * The next descriptor is a context descriptor with a timestamp
				 * for this packet, so skip here to the next descriptor, so we
				 * can add the timestamp to this packet, before submitting it.
				 */
				if (((des3_val & RDES3_RS1V) != 0) &&
				    ((d->des1 & RDES1_TSA) != 0)) {
					continue;
				}
#endif
				if (net_recv_data(p->iface, p->rx_pkt) < 0) {
					net_pkt_unref(p->rx_pkt);
				}
			} else {
				LOG_ERR("rx error (DES3 = 0x%08x)", des3_val);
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
	__ASSERT(!(d->des3 & RDES3_OWN), "rx desc still owned");

	/* all is good: initialize the descriptor */
	d->des0 = phys_lo32(frag->data);
	d->des1 = phys_hi32(frag->data);
	d->des2 = 0;
	d->des3 = RDES3_BUF1V | RDES3_IOC | RDES3_OWN;

	/* commit the above to memory */
	barrier_dmem_fence_full();

	/* advance to the next descriptor */
	INC_WRAP(d_idx, NB_RX_DESCS);
	p->rx_desc_head = d_idx;

	/* lastly notify the hardware */
	DWMAC_REG_WRITE(DMA_CHn_RXDESC_TAIL_PTR(0), RXDESC_PHYS_L(d_idx));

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

static void dwmac_dma_irq(const struct device *dev, unsigned int ch)
{
	uint32_t status;

	status = DWMAC_REG_READ(DMA_CHn_STATUS(ch));
	LOG_DBG("DMA_CHn_STATUS(%d) = 0x%08x", ch, status);
	DWMAC_REG_WRITE(DMA_CHn_STATUS(ch), status);

	__ASSERT(ch == 0, "only one DMA channel is currently supported");

	if (status & DMA_CHn_STATUS_AIS) {
		LOG_ERR("Abnormal Interrupt Status received (0x%x)", status);
	}

	if (status & DMA_CHn_STATUS_TI) {
		dwmac_tx_release(dev);
	}

	if (status & DMA_CHn_STATUS_RI) {
		dwmac_receive(dev);
	}
}

static void dwmac_mac_irq(const struct device *dev)
{
	struct dwmac_priv *p = dev->data;
	uint32_t status;

	/* reading clears the status bits */
	status = DWMAC_REG_READ(MAC_IRQ_STATUS);
	LOG_DBG("MAC_IRQ_STATUS = 0x%08x", status);

	if ((status & MAC_IRQ_STATUS_MDIOIS) != 0U) {
		k_sem_give(&p->mdio_done);
	}
}

static void dwmac_mtl_irq(const struct device *dev)
{
	uint32_t status;

	status = DWMAC_REG_READ(MTL_IRQ_STATUS);
	LOG_DBG("MTL_IRQ_STATUS = 0x%08x", status);
	__ASSERT(false, "unimplemented");
}

void dwmac_isr(const struct device *dev)
{
	DEVICE_DT_ASSUME_ANY(dev, snps_dwmac);

	uint32_t irq_status;
	unsigned int ch;

	irq_status = DWMAC_REG_READ(DMA_IRQ_STATUS);
	LOG_DBG("DMA_IRQ_STATUS = 0x%08x", irq_status);

	while (irq_status & 0xff) {
		ch = find_lsb_set(irq_status & 0xff) - 1;
		irq_status &= ~BIT(ch);
		dwmac_dma_irq(dev, ch);
	}

	if (irq_status & DMA_IRQ_STATUS_MTLIS) {
		dwmac_mtl_irq(dev);
	}

	if (irq_status & DMA_IRQ_STATUS_MACIS) {
		dwmac_mac_irq(dev);
	}
}

static void dwmac_set_mac_addr(const struct device *dev, const uint8_t *addr, int n)
{
	uint32_t reg_val;

	reg_val = (addr[5] << 8) | addr[4];
	DWMAC_REG_WRITE(MAC_ADDRESS_HIGH(n), reg_val | MAC_ADDRESS_HIGH_AE);
	reg_val = (addr[3] << 24) | (addr[2] << 16) | (addr[1] << 8) | addr[0];
	DWMAC_REG_WRITE(MAC_ADDRESS_LOW(n), reg_val);
}

static int dwmac_set_config(const struct device *dev,
			    struct net_if *iface __unused,
			    enum ethernet_config_type type,
			    const struct ethernet_config *config)
{
	DEVICE_DT_ASSUME_ANY(dev, snps_dwmac);

	uint32_t reg_val;
	int ret = 0;

	(void) reg_val; /* silence the "unused variable" warning */

	switch (type) {
	case ETHERNET_CONFIG_TYPE_MAC_ADDRESS:
		dwmac_set_mac_addr(dev, config->mac_address.addr, 0);
		break;

#if defined(CONFIG_NET_PROMISCUOUS_MODE)
	case ETHERNET_CONFIG_TYPE_PROMISC_MODE:
		reg_val = DWMAC_REG_READ(MAC_PKT_FILTER);
		if (config->promisc_mode &&
		    !(reg_val & MAC_PKT_FILTER_PR)) {
			DWMAC_REG_WRITE(MAC_PKT_FILTER,
					reg_val | MAC_PKT_FILTER_PR);
		} else if (!config->promisc_mode &&
			   (reg_val & MAC_PKT_FILTER_PR)) {
			DWMAC_REG_WRITE(MAC_PKT_FILTER,
					reg_val & ~MAC_PKT_FILTER_PR);
		} else {
			ret = -EALREADY;
		}
		break;
#endif
#if defined(CONFIG_ETH_DWC_ETHER_MULTICAST_FILTER)
	case ETHERNET_CONFIG_TYPE_FILTER:
		dwmac_setup_multicast_filter(dev, &config->filter);
		break;
#endif
	default:
		ret = -ENOTSUP;
		break;
	}

	return ret;
}

__weak void dwmac_platform_link_speed_changed(const struct device *dev, enum phy_link_speed speed)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(speed);
}

static void dwmac_start_tx_rx(const struct device *dev)
{
	uint32_t reg_val;

	/* the DMA has to be running before the MAC is enabled */
	reg_val = DWMAC_REG_READ(DMA_CHn_TX_CTRL(0));
	DWMAC_REG_WRITE(DMA_CHn_TX_CTRL(0), reg_val | DMA_CHn_TX_CTRL_St);
	reg_val = DWMAC_REG_READ(DMA_CHn_RX_CTRL(0));
	DWMAC_REG_WRITE(DMA_CHn_RX_CTRL(0), reg_val | DMA_CHn_RX_CTRL_SR);
	reg_val = DWMAC_REG_READ(MAC_CONF);
	DWMAC_REG_WRITE(MAC_CONF, reg_val | MAC_CONF_TE | MAC_CONF_RE);
}

static bool dwmac_tx_dma_stopped(const struct device *dev)
{
	return FIELD_GET(DMA_DEBUG_STATUS0_TPS0, DWMAC_REG_READ(DMA_DEBUG_STATUS0)) ==
	       DMA_DEBUG_STATUS0_TPS0_STOPPED;
}

static bool dwmac_tx_queue_drained(const struct device *dev)
{
	uint32_t reg_val = DWMAC_REG_READ(MTL_TXQn_DEBUG(0));

	return ((reg_val & MTL_TXQn_DEBUG_TXQSTS) == 0U) &&
	       (FIELD_GET(MTL_TXQn_DEBUG_TRCSTS, reg_val) != MTL_TXQn_DEBUG_TRCSTS_READ);
}

static bool dwmac_mac_idle(const struct device *dev)
{
	return (DWMAC_REG_READ(MAC_DEBUG) & (MAC_DEBUG_TFCSTS | MAC_DEBUG_TPESTS |
					     MAC_DEBUG_RFCFCSTS | MAC_DEBUG_RPESTS)) == 0U;
}

static bool dwmac_rx_queue_drained(const struct device *dev)
{
	return (DWMAC_REG_READ(MTL_RXQn_DEBUG(0)) &
		(MTL_RXQn_DEBUG_PRXQ | MTL_RXQn_DEBUG_RXQSTS)) == 0U;
}

/*
 * The MAC configuration must only be changed while the MAC neither transmits
 * nor receives. Stop both directions in the order the reference manual
 * gives. The DMA channels keep their descriptor position and resume from
 * there once started again.
 */
static void dwmac_stop_tx_rx(const struct device *dev)
{
	uint32_t reg_val;

	/* the TX DMA completes the packet it is fetching before it stops */
	reg_val = DWMAC_REG_READ(DMA_CHn_TX_CTRL(0));
	DWMAC_REG_WRITE(DMA_CHn_TX_CTRL(0), reg_val & ~DMA_CHn_TX_CTRL_St);
	if (!WAIT_FOR(dwmac_tx_dma_stopped(dev), STOP_TIMEOUT_US, k_msleep(1))) {
		LOG_WRN("TX DMA did not stop");
	}

	/* let the MAC transmit what is left in the TX queue */
	if (!WAIT_FOR(dwmac_tx_queue_drained(dev), STOP_TIMEOUT_US, k_msleep(1))) {
		LOG_WRN("TX queue did not drain");
	}

	/* the MAC completes the packet it is transmitting or receiving */
	reg_val = DWMAC_REG_READ(MAC_CONF);
	DWMAC_REG_WRITE(MAC_CONF, reg_val & ~(MAC_CONF_TE | MAC_CONF_RE));
	if (!WAIT_FOR(dwmac_mac_idle(dev), STOP_TIMEOUT_US, k_msleep(1))) {
		LOG_WRN("MAC did not become idle");
	}

	/* let the RX DMA move what is left in the RX queue to memory */
	if (!WAIT_FOR(dwmac_rx_queue_drained(dev), STOP_TIMEOUT_US, k_msleep(1))) {
		LOG_WRN("RX queue did not drain");
	}
	reg_val = DWMAC_REG_READ(DMA_CHn_RX_CTRL(0));
	DWMAC_REG_WRITE(DMA_CHn_RX_CTRL(0), reg_val & ~DMA_CHn_RX_CTRL_SR);
}

static void phy_link_state_changed(const struct device *phy_dev,
				   struct phy_link_state *state,
				   void *user_data)
{
	uint32_t reg_val;
	uint32_t cur_val;
	const struct device *dev = (const struct device *)user_data;

	DEVICE_DT_ASSUME_ANY(dev, snps_dwmac);

	struct dwmac_priv *p = dev->data;

	ARG_UNUSED(phy_dev);

	if (state->is_up) {
		reg_val = DWMAC_REG_READ(MAC_CONF);
		cur_val = reg_val;

		switch (state->speed) {
		case LINK_HALF_10BASE:
		case LINK_FULL_10BASE:
			reg_val &= ~MAC_CONF_FES;
			reg_val |= MAC_CONF_PS;
			break;
		case LINK_HALF_100BASE:
		case LINK_FULL_100BASE:
			reg_val |= MAC_CONF_FES;
			reg_val |= MAC_CONF_PS;
			break;
		case LINK_HALF_1000BASE:
		case LINK_FULL_1000BASE:
			reg_val &= ~MAC_CONF_FES;
			reg_val &= ~MAC_CONF_PS;
			break;
		case LINK_FULL_2500BASE:
			reg_val |= MAC_CONF_FES;
			reg_val &= ~MAC_CONF_PS;
			break;
		default:
			LOG_ERR("unknown link speed %d", state->speed);
		}

		if (PHY_LINK_IS_FULL_DUPLEX(state->speed)) {
			reg_val |= MAC_CONF_DM;
		} else {
			reg_val &= ~MAC_CONF_DM;
		}

		/*
		 * TX and RX are started on the first link up. Afterwards the PHY
		 * may report a new speed or duplex mode without a link down in
		 * between, so the MAC can still be busy at this point.
		 */
		if ((cur_val & (MAC_CONF_TE | MAC_CONF_RE)) == 0U) {
			DWMAC_REG_WRITE(MAC_CONF, reg_val);
			dwmac_platform_link_speed_changed(dev, state->speed);
			dwmac_start_tx_rx(dev);
		} else if (reg_val != cur_val) {
			dwmac_stop_tx_rx(dev);
			DWMAC_REG_WRITE(MAC_CONF, reg_val & ~(MAC_CONF_TE | MAC_CONF_RE));
			dwmac_platform_link_speed_changed(dev, state->speed);
			dwmac_start_tx_rx(dev);
		} else {
			/* nothing changed */
		}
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
	uint32_t reg_val;

	__ASSERT(!p->iface, "interface already initialized?");
	p->iface = iface;

	ethernet_init(iface);

	net_if_set_link_addr(iface, p->mac_addr, sizeof(p->mac_addr),
			     NET_LINK_ETHERNET);
	dwmac_set_mac_addr(dev, p->mac_addr, 0);

	/*
	 * Configure MAC address filter to
	 *   - pass unicast packets with our MAC address
	 *   - pass multicast packets matching the multicast filter,
	 *     or all multicast packets if there is no filter
	 *   - pass broadcast packets
	 */
	if (!IS_ENABLED(CONFIG_ETH_DWC_ETHER_MULTICAST_FILTER)) {
		DWMAC_REG_WRITE(MAC_PKT_FILTER, MAC_PKT_FILTER_PM);
	} else if (IS_ENABLED(CONFIG_ETH_DWC_ETHER_MULTICAST_FILTER_HASH)) {
		DWMAC_REG_WRITE(MAC_PKT_FILTER, MAC_PKT_FILTER_HMC);
	} else {
		/* multicast is perfect filtered against the MAC address entries */
		DWMAC_REG_WRITE(MAC_PKT_FILTER, 0);
	}

	/*
	 * Semaphores are used to represent number of available descriptors.
	 * The total is one less than ring size in order to always have
	 * at least one inactive slot for the hardware tail pointer to
	 * stop at and to prevent our head indexes from looping back
	 * onto our tail indexes.
	 */
	k_sem_init(&p->free_tx_descs, NB_TX_DESCS - 1, NB_TX_DESCS - 1);
	k_sem_init(&p->free_rx_descs, NB_RX_DESCS - 1, NB_RX_DESCS - 1);
	k_fifo_init(&p->tx_queue);

	/* set up RX buffer refill thread */
	k_thread_create(&p->rx_refill_thread, p->rx_refill_thread_stack,
			K_KERNEL_STACK_SIZEOF(p->rx_refill_thread_stack),
			dwmac_rx_refill_thread, (void *)dev, NULL, NULL,
			CONFIG_ETH_DWMAC_RX_REFILL_THREAD_PRIORITY,
			K_ESSENTIAL, K_NO_WAIT);
	k_thread_name_set(&p->rx_refill_thread, "dwmac_rx_refill");

	/* unmask IRQs */
	DWMAC_REG_WRITE(DMA_CHn_IRQ_ENABLE(0),
		  DMA_CHn_IRQ_ENABLE_TIE |
		  DMA_CHn_IRQ_ENABLE_RIE |
		  DMA_CHn_IRQ_ENABLE_NIE |
		  DMA_CHn_IRQ_ENABLE_FBEE |
		  DMA_CHn_IRQ_ENABLE_CDEE |
		  DMA_CHn_IRQ_ENABLE_AIE);

	reg_val = DWMAC_REG_READ(MAC_CONF);
	DWMAC_REG_WRITE(MAC_CONF, reg_val | MAC_CONF_CST);

	if (cfg->phy_dev != NULL) {
		/* Do not start the interface until PHY link is up */
		net_if_carrier_off(iface);

		if (device_is_ready(cfg->phy_dev)) {
			/*
			 * TX/RX are started by the link callback, which may already
			 * run from here, so everything else has to be set up by now.
			 */
			phy_link_callback_set(cfg->phy_dev, phy_link_state_changed,
					      (void *)dev);
		} else {
			LOG_ERR("PHY device not ready");
		}
	} else {
		/* start up TX/RX */
		dwmac_start_tx_rx(dev);
	}

	LOG_DBG("done");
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
	uint32_t reg_val;
	k_timepoint_t timeout;
	uint32_t rx_fifo_size;
	uint32_t tx_fifo_size;

	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);

	ret = dwmac_bus_init(dev);
	if (ret != 0) {
		return ret;
	}

	reg_val = DWMAC_REG_READ(MAC_VERSION);
	LOG_INF("HW version %u.%u0", (reg_val >> 4) & 0xf, reg_val & 0xf);
	__ASSERT(FIELD_GET(MAC_VERSION_SNPSVER, reg_val) >= 0x40,
		 "This driver expects DWC-ETHERNET version >= 4.00");

	/* resets all of the MAC internal registers and logic */
	DWMAC_REG_WRITE(DMA_MODE, DMA_MODE_SWR);
	timeout = sys_timepoint_calc(K_MSEC(100));
	while (DWMAC_REG_READ(DMA_MODE) & DMA_MODE_SWR) {
		if (sys_timepoint_expired(timeout)) {
			LOG_ERR("unable to reset hardware");
			return -EIO;
		}
	}

	/* get configured hardware features */
	p->feature0 = DWMAC_REG_READ(MAC_HW_FEATURE0);
	p->feature1 = DWMAC_REG_READ(MAC_HW_FEATURE1);
	p->feature2 = DWMAC_REG_READ(MAC_HW_FEATURE2);
	p->feature3 = DWMAC_REG_READ(MAC_HW_FEATURE3);
	LOG_DBG("hw_feature: 0x%08x 0x%08x 0x%08x 0x%08x",
		p->feature0, p->feature1, p->feature2, p->feature3);

	/*
	 * The MMC counters run from reset with their interrupts unmasked. A
	 * counter reaching half or full scale raises the MAC interrupt until
	 * that counter is read, which the interrupt handler never does.
	 */
	DWMAC_REG_WRITE(DWMAC_MMC_RX_INTERRUPT_MASK, UINT32_MAX);
	DWMAC_REG_WRITE(DWMAC_MMC_TX_INTERRUPT_MASK, UINT32_MAX);
	DWMAC_REG_WRITE(DWMAC_MMC_IPC_RX_INTERRUPT_MASK, UINT32_MAX);
	DWMAC_REG_WRITE(DWMAC_MMC_FPE_TX_INTERRUPT_MASK, UINT32_MAX);
	DWMAC_REG_WRITE(DWMAC_MMC_FPE_RX_INTERRUPT_MASK, UINT32_MAX);

	/* the MDIO driver enables the MDIO interrupt if the IP has it */
	k_sem_init(&p->mdio_done, 0, 1);

	ret = dwmac_platform_init(dev);
	if (ret != 0) {
		return ret;
	}

	/* setup queues */
	/* currently only a single queue is supported, assign full FIFO to it */
	rx_fifo_size = BIT(7 + FIELD_GET(MAC_HW_FEATURE1_RXFIFOSIZE, p->feature1));
	tx_fifo_size = BIT(7 + FIELD_GET(MAC_HW_FEATURE1_TXFIFOSIZE, p->feature1));
	LOG_DBG("RX/TX fifo size: %u/%u bytes", rx_fifo_size, tx_fifo_size);

	DWMAC_REG_WRITE(MTL_RXQn_OPERATION_MODE(0),
			MTL_RXQn_OPERATION_MODE_RSF |
			FIELD_PREP(MTL_RXQn_OPERATION_MODE_RQS, (rx_fifo_size/256) - 1));
	DWMAC_REG_WRITE(MAC_RXQ_CTRL0, FIELD_PREP(MAC_RXQ_CTRL0_RXQ0EN, 2));
	DWMAC_REG_WRITE(MTL_TXQn_OPERATION_MODE(0),
			MTL_TXQn_OPERATION_MODE_TSF |
			FIELD_PREP(MTL_TXQn_OPERATION_MODE_TQS, (tx_fifo_size/256) - 1) |
			FIELD_PREP(MTL_TXQn_OPERATION_MODE_TXQEN, 1));

	/* set up DMA */
	memset(p->tx_descs, 0, NB_TX_DESCS * sizeof(struct dwmac_dma_desc));
	memset(p->rx_descs, 0, NB_RX_DESCS * sizeof(struct dwmac_dma_desc));

	DWMAC_REG_WRITE(DMA_CHn_TX_CTRL(0),
			FIELD_PREP(DMA_CHn_TX_CTRL_PBL, 32));
	DWMAC_REG_WRITE(DMA_CHn_RX_CTRL(0),
			FIELD_PREP(DMA_CHn_RX_CTRL_PBL, 32) |
			FIELD_PREP(DMA_CHn_RX_CTRL_RBSZ, RX_FRAG_SIZE));
	DWMAC_REG_WRITE(DMA_CHn_TXDESC_LIST_HADDR(0), TXDESC_PHYS_H(0));
	DWMAC_REG_WRITE(DMA_CHn_TXDESC_LIST_ADDR(0), TXDESC_PHYS_L(0));
	DWMAC_REG_WRITE(DMA_CHn_RXDESC_LIST_HADDR(0), RXDESC_PHYS_H(0));
	DWMAC_REG_WRITE(DMA_CHn_RXDESC_LIST_ADDR(0), RXDESC_PHYS_L(0));
	DWMAC_REG_WRITE(DMA_CHn_TXDESC_RING_LENGTH(0), NB_TX_DESCS - 1);
	DWMAC_REG_WRITE(DMA_CHn_RXDESC_RING_LENGTH(0), NB_RX_DESCS - 1);

	/* setup RX checksum offloading */
	if (IS_ENABLED(CONFIG_ETH_DWC_ETHER_RX_HW_CHECKSUM_EN)) {
		DWMAC_REG_WRITE(MAC_CONF, DWMAC_REG_READ(MAC_CONF) | MAC_CONF_IPC);
	}

#if defined(CONFIG_NET_STATISTICS_ETHERNET_VENDOR)
	dwmac_stats_init(dev);
#endif

	return 0;
}

DEVICE_API(ethernet, dwmac_api) = {
	.iface_api.init		= dwmac_iface_init,
	.get_capabilities	= dwmac_caps,
	.set_config		= dwmac_set_config,
	.get_phy		= dwmac_get_phy,
	.send			= dwmac_send,
#if defined(CONFIG_PTP_CLOCK_DWC_MAC)
	.get_ptp_clock		= dwmac_get_ptp_clock,
#endif
#if defined(CONFIG_NET_STATISTICS_ETHERNET)
	.get_stats_type		= dwmac_stats,
#endif
};

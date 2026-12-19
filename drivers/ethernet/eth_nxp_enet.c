/* NXP ENET MAC Driver
 *
 * SPDX-FileCopyrightText: Copyright 2023-2024, 2026 NXP
 *
 * Inspiration from eth_mcux.c, which was:
 *  Copyright (c) 2016-2017 ARM Ltd
 *  Copyright (c) 2016 Linaro Ltd
 *  Copyright (c) 2018 Intel Corporation
 *  Copyright 2023 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT nxp_enet_mac

/* Set up logging module for this driver */
#define LOG_MODULE_NAME eth_nxp_enet_mac
#define LOG_LEVEL CONFIG_ETHERNET_LOG_LEVEL
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(LOG_MODULE_NAME);

#include <zephyr/device.h>
#include <zephyr/sys/util.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/kernel/thread_stack.h>

#include <zephyr/net/net_pkt.h>
#include <zephyr/net_buf.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/devicetree/nvmem.h>
#include <zephyr/net/phy.h>
#include <zephyr/net/mii.h>
#include <ethernet/eth_stats.h>

#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/hwinfo.h>

#ifdef CONFIG_PTP_CLOCK_NXP_ENET
#include <zephyr/drivers/ptp_clock.h>
#endif

#if defined(CONFIG_NET_POWER_MANAGEMENT) && defined(CONFIG_PM_DEVICE)
#include <zephyr/pm/device.h>
#endif

#include "eth.h"
#include <zephyr/drivers/ethernet/eth_nxp_enet.h>
#include <zephyr/dt-bindings/ethernet/nxp_enet.h>
#include <fsl_enet.h>

#define FREESCALE_OUI_B0 0x00
#define FREESCALE_OUI_B1 0x04
#define FREESCALE_OUI_B2 0x9f

#if defined(CONFIG_SOC_SERIES_IMXRT10XX)
#define ETH_NXP_ENET_UNIQUE_ID	(OCOTP->CFG1 ^ OCOTP->CFG2)
#elif defined(CONFIG_SOC_SERIES_IMXRT11XX)
#define ETH_NXP_ENET_UNIQUE_ID	(OCOTP->FUSEN[40].FUSE)
#elif defined(CONFIG_SOC_SERIES_K6X)
#define ETH_NXP_ENET_UNIQUE_ID	(SIM->UIDH ^ SIM->UIDMH ^ SIM->UIDML ^ SIM->UIDL)
#elif defined(CONFIG_SOC_SERIES_RW6XX)
#define ETH_NXP_ENET_UNIQUE_ID	(OCOTP->OTP_SHADOW[46])
#else
#define ETH_NXP_ENET_UNIQUE_ID 0xFFFFFF
#endif

#define RING_ID 0

/* The longest frame of the network stack, with a VLAN and a DSA tag when enabled, and its FCS */
#define ETH_NXP_ENET_MAX_FRAMELEN (NET_ETH_MAX_FRAME_SIZE + ENET_FRAME_CRC_LEN)
#define ETH_NXP_ENET_BUFFER_SIZE \
		ROUND_UP(ETH_NXP_ENET_MAX_FRAMELEN, ENET_BUFF_ALIGNMENT)

#ifdef CONFIG_ETH_NXP_ENET_RX_RECV_ZERO_COPY
/* A descriptor takes one net buffer, so a frame takes this many. */
#define NXP_ENET_RX_BUFF_SIZE CONFIG_NET_BUF_DATA_SIZE
#define NXP_ENET_RX_FRAME_BUFS \
	DIV_ROUND_UP(ETH_NXP_ENET_MAX_FRAMELEN, NXP_ENET_RX_BUFF_SIZE)
#else
#define NXP_ENET_RX_BUFF_SIZE ETH_NXP_ENET_BUFFER_SIZE
#endif

enum mac_address_source {
	MAC_ADDR_SOURCE_UNIQUE,
	MAC_ADDR_SOURCE_FUSED,
	MAC_ADDR_SOURCE_INVALID,
};

struct nxp_enet_mac_config {
	const struct device *module_dev;
	const struct device *clock_dev;
	clock_control_subsys_t clock_subsys;

	struct net_eth_mac_config mac_cfg;

	/* Deprecated */
	enum mac_address_source mac_addr_source;

	enet_buffer_config_t buffer_config[1];
	uint8_t phy_mode;
	void (*irq_config_func)(void);
	const struct device *phy_dev;
#ifdef CONFIG_MDIO_NXP_ENET
	const struct device *mdio;
#endif
#ifdef CONFIG_PTP_CLOCK_NXP_ENET
	const struct device *ptp_clock;
#endif
};

struct nxp_enet_mac_data {
	ENET_Type *base;
	struct net_if *iface;
	uint8_t mac_addr[6];
	enet_handle_t enet_handle;
	struct k_sem tx_buf_sem;
	struct k_work rx_work;
	struct k_work_delayable rx_resume_work;
	const struct device *dev;
	struct k_sem rx_thread_sem;
#ifndef CONFIG_ETH_NXP_ENET_RX_RECV_ZERO_COPY
	struct k_mutex rx_frame_buf_mutex;
#endif
#ifdef CONFIG_PTP_CLOCK_NXP_ENET
	struct nxp_enet_ptp_data ptp;
#endif
#ifndef CONFIG_ETH_NXP_ENET_TX_SEND_ZERO_COPY
	uint8_t *tx_frame_buf;
#endif
#ifndef CONFIG_ETH_NXP_ENET_RX_RECV_ZERO_COPY
	uint8_t *rx_frame_buf;
#endif
#ifdef CONFIG_ETH_NXP_ENET_RX_RECV_ZERO_COPY
	/*
	 * The buffers out with the DMA: one per descriptor, plus a frame's
	 * worth, since the SDK takes each replacement before it returns the
	 * old buffer. Nothing touches a buffer while it is out here, so
	 * buf->data still matches the address the SDK hands back.
	 */
	struct net_buf *rx_bufs[CONFIG_ETH_NXP_ENET_RX_BUFFERS + NXP_ENET_RX_FRAME_BUFS];
	struct k_spinlock rx_bufs_lock;
#endif
};

#ifdef CONFIG_ETH_NXP_ENET_RX_RECV_ZERO_COPY
static void *eth_nxp_enet_rx_alloc(ENET_Type *base, void *user_data, uint8_t ring_id)
{
	const struct device *dev = user_data;
	struct nxp_enet_mac_data *data = dev->data;
	struct net_buf *buf;
	k_spinlock_key_t key;

	ARG_UNUSED(base);
	ARG_UNUSED(ring_id);

	buf = net_pkt_get_reserve_rx_data(NXP_ENET_RX_BUFF_SIZE, K_NO_WAIT);
	if (buf == NULL) {
		return NULL;
	}

	key = k_spin_lock(&data->rx_bufs_lock);
	ARRAY_FOR_EACH(data->rx_bufs, i) {
		if (data->rx_bufs[i] == NULL) {
			data->rx_bufs[i] = buf;
			k_spin_unlock(&data->rx_bufs_lock, key);
			return buf->data;
		}
	}
	k_spin_unlock(&data->rx_bufs_lock, key);

	/* More buffers out at once than the SDK says it takes: something is off. */
	LOG_ERR_RATELIMIT("no slot for a receive buffer");
	net_buf_unref(buf);

	return NULL;
}

/* Takes the buffer back from the DMA. Unrefs it as well unless keep is asked. */
static struct net_buf *eth_nxp_enet_rx_claim(struct nxp_enet_mac_data *data,
					     void *addr, bool keep)
{
	k_spinlock_key_t key = k_spin_lock(&data->rx_bufs_lock);
	struct net_buf *buf = NULL;

	ARRAY_FOR_EACH(data->rx_bufs, i) {
		if (data->rx_bufs[i] != NULL && data->rx_bufs[i]->data == addr) {
			buf = data->rx_bufs[i];
			data->rx_bufs[i] = NULL;
			break;
		}
	}
	k_spin_unlock(&data->rx_bufs_lock, key);

	if (buf == NULL) {
		LOG_ERR_RATELIMIT("receive buffer %p is not one of ours", addr);
		return NULL;
	}

	if (!keep) {
		net_buf_unref(buf);
		return NULL;
	}

	return buf;
}

static void eth_nxp_enet_rx_free(ENET_Type *base, void *buffer, void *user_data, uint8_t ring_id)
{
	const struct device *dev = user_data;

	ARG_UNUSED(base);
	ARG_UNUSED(ring_id);

	(void)eth_nxp_enet_rx_claim(dev->data, buffer, false);
}
#endif /* CONFIG_ETH_NXP_ENET_RX_RECV_ZERO_COPY */

static K_KERNEL_STACK_DEFINE(enet_rx_stack, CONFIG_ETH_NXP_ENET_RX_THREAD_STACK_SIZE);
static struct k_work_q rx_work_queue;

/* Priority of the dedicated ENET RX drain thread. Cooperative by default;
 * on a sustained 1G receive path that can be delayed long enough for the RX
 * DMA to overrun its descriptors (kStatus_ENET_RxFrameError). Selecting
 * ETH_NXP_ENET_RX_THREAD_PREEMPTIVE runs it preemptibly so it recycles
 * descriptors promptly.
 */
#if defined(CONFIG_ETH_NXP_ENET_RX_THREAD_PREEMPTIVE)
#define ENET_RX_THREAD_PRIO K_PRIO_PREEMPT(CONFIG_ETH_NXP_ENET_RX_THREAD_PRIORITY)
#else
#define ENET_RX_THREAD_PRIO K_PRIO_COOP(CONFIG_ETH_NXP_ENET_RX_THREAD_PRIORITY)
#endif

static int rx_queue_init(void)
{
	struct k_work_queue_config cfg = {.name = "ENET_RX"};

	k_work_queue_init(&rx_work_queue);
	k_work_queue_start(&rx_work_queue, enet_rx_stack,
			   K_KERNEL_STACK_SIZEOF(enet_rx_stack),
			   ENET_RX_THREAD_PRIO,
			   &cfg);

	return 0;
}

SYS_INIT(rx_queue_init, POST_KERNEL, 0);

static inline struct net_if *get_iface(struct nxp_enet_mac_data *data)
{
	return data->iface;
}

#if defined(CONFIG_PTP_CLOCK_NXP_ENET)
static inline void ts_register_tx_event(const struct device *dev,
					 enet_frame_info_t *frameinfo)
{
	struct nxp_enet_mac_data *data = dev->data;
	struct net_pkt *pkt = frameinfo->context;

	if (pkt && atomic_get(&pkt->atomic_ref) > 0) {
		if (net_pkt_is_tx_timestamping(pkt) && frameinfo->isTsAvail) {
			/* Timestamp is written to packet in ISR.
			 * Semaphore ensures sequential execution of writing
			 * the timestamp here and subsequently reading the timestamp
			 * after waiting for the semaphore in eth_wait_for_ptp_ts().
			 */

			pkt->timestamp.nanosecond = frameinfo->timeStamp.nanosecond;
			pkt->timestamp.second = frameinfo->timeStamp.second;

			net_if_add_tx_timestamp(pkt);
			k_sem_give(&data->ptp.ptp_ts_sem);
		}
		net_pkt_unref(pkt);
	}
}

static inline void eth_wait_for_ptp_ts(const struct device *dev, struct net_pkt *pkt)
{
	struct nxp_enet_mac_data *data = dev->data;

	net_pkt_ref(pkt);
	while (k_sem_take(&data->ptp.ptp_ts_sem, K_MSEC(200)) != 0) {
		LOG_ERR("error on take PTP semaphore");
	}
}
#else
#define ts_register_tx_event(...)
#define eth_wait_for_ptp_ts(...)
#endif /* CONFIG_PTP_CLOCK_NXP_ENET */

#ifdef CONFIG_PTP_CLOCK_NXP_ENET
static const struct device *eth_nxp_enet_get_ptp_clock(const struct device *dev,
						       struct net_if *iface __unused)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct nxp_enet_mac_config *config = dev->config;

	return config->ptp_clock;
}

/* The descriptor holds the fraction of the second; the clock has the rest. */
static void eth_nxp_enet_rx_timestamp(const struct device *dev, struct net_pkt *pkt,
				      uint32_t nanosecond)
{
	const struct nxp_enet_mac_config *config = dev->config;
	struct nxp_enet_mac_data *data = dev->data;
	struct net_ptp_time ptp_time;

	/* Without a running 1588 timer the frame has no timestamp */
	if (!data->ptp.ptp_running) {
		return;
	}

	k_mutex_lock(data->ptp.ptp_mutex, K_FOREVER);
	ptp_clock_get(config->ptp_clock, &ptp_time);

	/* The second turned over between the two readings. */
	if (ptp_time.nanosecond < nanosecond) {
		ptp_time.second--;
	}

	pkt->timestamp.nanosecond = nanosecond;
	pkt->timestamp.second = ptp_time.second;
	net_pkt_set_rx_timestamping(pkt, true);
	k_mutex_unlock(data->ptp.ptp_mutex);
}
#else
#define eth_nxp_enet_rx_timestamp(...)
#endif /* CONFIG_PTP_CLOCK_NXP_ENET */

/* With the accelerator on, the ENET inserts the IPv4 header checksum and the
 * TCP, UDP and ICMP checksum into every frame it sends, and it needs the
 * checksum fields cleared. The stack clears them only when it offloads the
 * checksum, but a frame forwarded by a bridge, or sent by the bridge
 * interface, has them filled in.
 */
static void eth_nxp_enet_clear_tx_chksum(uint8_t *frame, size_t len)
{
	const struct net_eth_hdr *eth_hdr = (const struct net_eth_hdr *)frame;
	size_t ip_off = sizeof(struct net_eth_hdr);
	uint16_t type;
	size_t chksum_off;
	size_t l4_off;
	uint8_t proto;

	if (len < ip_off) {
		return;
	}

	type = eth_hdr->type;

	/* The ENET also inserts the checksums of a frame with an 802.1Q tag */
	if (type == net_htons(NET_ETH_PTYPE_VLAN)) {
		ip_off = sizeof(struct net_eth_vlan_hdr);
		if (len < ip_off) {
			return;
		}

		type = ((const struct net_eth_vlan_hdr *)frame)->type;
	}

	if (type == net_htons(NET_ETH_PTYPE_IP)) {
		struct net_ipv4_hdr *ipv4_hdr = (struct net_ipv4_hdr *)&frame[ip_off];

		if (len < ip_off + sizeof(struct net_ipv4_hdr)) {
			return;
		}

		ipv4_hdr->chksum = 0U;

		/* The protocol checksum covers the whole datagram, which a
		 * fragment does not carry, so the stack computes it in software
		 * before fragmenting.
		 */
		if ((sys_get_be16(ipv4_hdr->offset) &
		     (NET_IPV4_MORE_FRAG_MASK | NET_IPV4_FRAGH_OFFSET_MASK)) != 0U) {
			return;
		}

		l4_off = ip_off + (size_t)(ipv4_hdr->vhl & 0x0fU) * 4U;
		proto = ipv4_hdr->proto;
	} else if (type == net_htons(NET_ETH_PTYPE_IPV6)) {
		const struct net_ipv6_hdr *ipv6_hdr = (const struct net_ipv6_hdr *)&frame[ip_off];

		if (len < ip_off + sizeof(struct net_ipv6_hdr)) {
			return;
		}

		l4_off = ip_off + sizeof(struct net_ipv6_hdr);
		proto = ipv6_hdr->nexthdr;
	} else {
		return;
	}

	switch (proto) {
	case NET_IPPROTO_TCP:
		chksum_off = l4_off + offsetof(struct net_tcp_hdr, chksum);
		break;
	case NET_IPPROTO_UDP:
		chksum_off = l4_off + offsetof(struct net_udp_hdr, chksum);
		break;
	case NET_IPPROTO_ICMP:
		chksum_off = l4_off + offsetof(struct net_icmp_hdr, chksum);
		break;
	default:
		return;
	}

	if (chksum_off + sizeof(uint16_t) <= len) {
		sys_put_be16(0U, &frame[chksum_off]);
	}
}

#ifdef CONFIG_ETH_NXP_ENET_TX_SEND_ZERO_COPY
/* Headers may straddle net_buf fragments, so linearize the leading bytes (L2
 * + worst-case IPv6), clear the checksums on the copy, and write it back.
 */
static void eth_nxp_enet_clear_tx_chksum_pkt(struct net_pkt *pkt)
{
	uint8_t hdrs[sizeof(struct net_eth_vlan_hdr) + sizeof(struct net_ipv6_hdr)];
	size_t len = MIN(sizeof(hdrs), net_pkt_get_len(pkt));
	struct net_pkt_cursor backup;

	net_pkt_cursor_backup(pkt, &backup);
	net_pkt_cursor_init(pkt);

	if (net_pkt_read(pkt, hdrs, len) == 0) {
		eth_nxp_enet_clear_tx_chksum(hdrs, len);
		net_pkt_cursor_init(pkt);
		(void)net_pkt_write(pkt, hdrs, len);
	}

	net_pkt_cursor_restore(pkt, &backup);
}

/* ENET_StartTxFrame() consumes one descriptor per non-empty fragment, so the
 * ring must hold a whole worst-case frame or it stalls on
 * kStatus_ENET_TxFrameBusy.
 */
#define NXP_ENET_TX_FRAME_BDS \
	(DIV_ROUND_UP(ETH_NXP_ENET_MAX_FRAMELEN, CONFIG_NET_BUF_DATA_SIZE) + 1)

BUILD_ASSERT(CONFIG_ETH_NXP_ENET_TX_BUFFERS >= NXP_ENET_TX_FRAME_BDS,
	     "ETH_NXP_ENET_TX_BUFFERS has to hold one whole frame");

/* Frames in flight at once, so a scattered frame cannot deadlock the ring. */
#define NXP_ENET_TX_FRAMES (CONFIG_ETH_NXP_ENET_TX_BUFFERS / NXP_ENET_TX_FRAME_BDS)

static int eth_nxp_enet_tx(const struct device *dev, struct net_pkt *pkt)
{
	struct nxp_enet_mac_data *data = dev->data;
	enet_buffer_struct_t bufs[NXP_ENET_TX_FRAME_BDS];
	enet_tx_frame_struct_t frame = {0};
	unsigned int used = 0;
	status_t ret;

	NET_PKT_FRAG_FOR_EACH(pkt, frag) {
		if (frag->len == 0U) {
			continue;
		}
		if (used >= ARRAY_SIZE(bufs)) {
			return -ENOMEM;
		}
		bufs[used].buffer = frag->data;
		bufs[used].length = frag->len;
		used++;
	}

	if (used == 0U) {
		return -EINVAL;
	}

	if (IS_ENABLED(CONFIG_ETH_NXP_ENET_HW_ACCELERATION)) {
		eth_nxp_enet_clear_tx_chksum_pkt(pkt);
	}

	k_sem_take(&data->tx_buf_sem, K_FOREVER);

	/* The reclaim callback holds the packet until the DMA is done with it. */
	net_pkt_ref(pkt);

	frame.txBuffArray = bufs;
	frame.txBuffNum = used;
	frame.context = pkt;

/* txConfig and ENET_PrepareTxDesc() exist only in enhanced-BD mode (set by PTP) */
#ifdef ENET_ENHANCEDBUFFERDESCRIPTOR_MODE
	/* ENET_PrepareTxDesc writes controlExtend1 whole, clearing the Tx-done
	 * interrupt bit the SDK set at init; without it reclaim never runs.
	 */
	frame.txConfig.intEnable = true;

	if (IS_ENABLED(CONFIG_ETH_NXP_ENET_HW_ACCELERATION)) {
		frame.txConfig.autoProtocolChecksum = true;
		frame.txConfig.autoIPChecksum = true;
	}

#if defined(CONFIG_PTP_CLOCK_NXP_ENET)
	/*
	 * Without a running 1588 timer there is no timestamp, and reading the timer when the
	 * frame is reclaimed would wait forever with interrupts locked
	 */
	frame.txConfig.tsEnable = net_pkt_is_tx_timestamping(pkt) && data->ptp.ptp_running;
#endif
#endif /* ENET_ENHANCEDBUFFERDESCRIPTOR_MODE */

	ret = ENET_StartTxFrame(data->base, &data->enet_handle, &frame, RING_ID);
	if (ret != kStatus_Success) {
		LOG_ERR("ENET_StartTxFrame error: %d", ret);
		net_pkt_unref(pkt);
		k_sem_give(&data->tx_buf_sem);
		return -EIO;
	}

	return 0;
}
#else /* CONFIG_ETH_NXP_ENET_TX_SEND_ZERO_COPY */
static int eth_nxp_enet_tx(const struct device *dev, struct net_pkt *pkt)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct nxp_enet_mac_data *data = dev->data;
	size_t total_len = net_pkt_get_len(pkt);
	bool frame_is_timestamped;
	status_t ret;

	if (total_len > NET_ETH_MAX_FRAME_SIZE) {
		return -EMSGSIZE;
	}

	/* Wait for a TX buffer descriptor to be available */
	k_sem_take(&data->tx_buf_sem, K_FOREVER);

	ret = net_pkt_read(pkt, data->tx_frame_buf, total_len);
	if (ret) {
		k_sem_give(&data->tx_buf_sem);
		return ret;
	}

	if (IS_ENABLED(CONFIG_ETH_NXP_ENET_HW_ACCELERATION)) {
		eth_nxp_enet_clear_tx_chksum(data->tx_frame_buf, total_len);
	}

	frame_is_timestamped = net_pkt_is_tx_timestamping(pkt);
#if defined(CONFIG_PTP_CLOCK_NXP_ENET)
	/*
	 * Without a running 1588 timer there is no timestamp, and reading the timer when the
	 * frame is reclaimed would wait forever with interrupts locked
	 */
	frame_is_timestamped = frame_is_timestamped && data->ptp.ptp_running;
#endif

	/*
	 * The reclaim callback releases the packet given as frame context. Only a
	 * timestamped frame gets a reference for it, in eth_wait_for_ptp_ts(), so
	 * only that frame carries the packet.
	 */
	ret = ENET_SendFrame(data->base, &data->enet_handle, data->tx_frame_buf, total_len, RING_ID,
			     frame_is_timestamped, frame_is_timestamped ? pkt : NULL);

	if (ret != kStatus_Success) {
		LOG_ERR("ENET_SendFrame error: %d", ret);
		ENET_ReclaimTxDescriptor(data->base, &data->enet_handle, RING_ID);
		return -EIO;
	}

	if (frame_is_timestamped) {
		eth_wait_for_ptp_ts(dev, pkt);
	}

	return 0;
}
#endif /* CONFIG_ETH_NXP_ENET_TX_SEND_ZERO_COPY */

static enum ethernet_hw_caps eth_nxp_enet_get_capabilities(const struct device *dev,
							   struct net_if *iface __unused)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct nxp_enet_mac_config *config = dev->config;
	enum ethernet_hw_caps caps;

	caps = ETHERNET_LINK_10BASE |
#if defined(CONFIG_ETH_NXP_ENET_MULTICAST_FILTER)
		ETHERNET_HW_FILTERING |
#endif
#if defined(CONFIG_NET_VLAN)
		ETHERNET_HW_VLAN |
#endif
#if defined(CONFIG_ETH_NXP_ENET_HW_ACCELERATION)
		ETHERNET_HW_TX_CHKSUM_OFFLOAD |
		ETHERNET_HW_RX_CHKSUM_OFFLOAD |
#endif
#if defined(CONFIG_NET_PROMISCUOUS_MODE)
		ETHERNET_PROMISC_MODE |
#endif
		ETHERNET_LINK_100BASE;

	if (config->phy_mode == NXP_ENET_RGMII_MODE) {
		caps |= ETHERNET_LINK_1000BASE;
	}

	return caps;
}

static int eth_nxp_enet_set_config(const struct device *dev,
				   struct net_if *iface __unused,
				   enum ethernet_config_type type,
				   const struct ethernet_config *cfg)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct nxp_enet_mac_data *data = dev->data;

	switch (type) {
	case ETHERNET_CONFIG_TYPE_MAC_ADDRESS:
		memcpy(data->mac_addr,
		       cfg->mac_address.addr,
		       sizeof(data->mac_addr));
		ENET_SetMacAddr(data->base, data->mac_addr);
		LOG_DBG("%s MAC set to %02x:%02x:%02x:%02x:%02x:%02x",
			dev->name,
			data->mac_addr[0], data->mac_addr[1],
			data->mac_addr[2], data->mac_addr[3],
			data->mac_addr[4], data->mac_addr[5]);
		return 0;
#if defined(CONFIG_ETH_NXP_ENET_MULTICAST_FILTER)
	case ETHERNET_CONFIG_TYPE_FILTER:
		/* The ENET driver does not modify the address buffer but the API is not const */
		if (cfg->filter.set) {
			ENET_AddMulticastGroup(data->base,
					       (uint8_t *)cfg->filter.mac_address.addr);
		} else {
			ENET_LeaveMulticastGroup(data->base,
						 (uint8_t *)cfg->filter.mac_address.addr);
		}
		return 0;
#endif
	case ETHERNET_CONFIG_TYPE_PROMISC_MODE:
		/* Promiscuous mode is enabled at eth_nxp_enet_init and
		 * cannot be disabled at runtime
		 */
		if (!cfg->promisc_mode) {
			return -EINVAL;
		}
		return 0;
	default:
		break;
	}

	return -ENOTSUP;
}

static int eth_nxp_enet_get_config(const struct device *dev,
				   struct net_if *iface __unused,
				   enum ethernet_config_type type,
				   struct ethernet_config *cfg)
{
	switch (type) {
	case ETHERNET_CONFIG_TYPE_RX_CHECKSUM_SUPPORT:
	case ETHERNET_CONFIG_TYPE_TX_CHECKSUM_SUPPORT:
		cfg->chksum_support = ETHERNET_CHECKSUM_SUPPORT_IPV4_HEADER	|
				      ETHERNET_CHECKSUM_SUPPORT_IPV4_ICMP	|
				      ETHERNET_CHECKSUM_SUPPORT_IPV4_TCP	|
				      ETHERNET_CHECKSUM_SUPPORT_IPV4_UDP	|
				      ETHERNET_CHECKSUM_SUPPORT_IPV6_TCP	|
				      ETHERNET_CHECKSUM_SUPPORT_IPV6_UDP;
		return 0;
	default:
		break;
	}

	return -ENOTSUP;
}

#ifdef CONFIG_ETH_NXP_ENET_RX_RECV_ZERO_COPY
static int eth_nxp_enet_rx(const struct device *dev)
{
	struct nxp_enet_mac_data *data = dev->data;
	enet_buffer_struct_t bufs[NXP_ENET_RX_FRAME_BUFS] = {0};
	enet_rx_frame_struct_t frame = { .rxBuffArray = bufs };
	struct net_pkt *pkt = NULL;
	struct net_if *iface;
	status_t status;
	uint16_t taken = 0;
	unsigned int used = 0;
	int err = -EIO;

	status = ENET_GetRxFrame(data->base, &data->enet_handle, &frame, RING_ID);
	if (status == kStatus_ENET_RxFrameEmpty) {
		return 0;
	} else if (status != kStatus_Success) {
		/* The SDK already returned the buffers to the ring. */
		eth_stats_update_errors_rx(get_iface(data));
		/* RxFrameDrop: no net buffer was free to replace the ones of the frame */
		return (status == kStatus_ENET_RxFrameDrop) ? -ENOMEM : -EIO;
	}

	pkt = net_pkt_rx_alloc_on_iface(get_iface(data), K_NO_WAIT);
	if (pkt == NULL) {
		err = -ENOMEM;
		goto drop;
	}

	for (used = 0; used < ARRAY_SIZE(bufs) && bufs[used].buffer != NULL; used++) {
		struct net_buf *buf;

		if (bufs[used].length == 0) {
			/* Nothing of the frame in it, but it is off the ring all the same. */
			(void)eth_nxp_enet_rx_claim(data, bufs[used].buffer, false);
			bufs[used].buffer = NULL;
			continue;
		}

		buf = eth_nxp_enet_rx_claim(data, bufs[used].buffer, true);
		if (buf == NULL) {
			goto drop;
		}

		bufs[used].buffer = NULL;
		net_buf_add(buf, bufs[used].length);
		net_pkt_append_buffer(pkt, buf);
		taken += bufs[used].length;
	}

	if (taken != frame.totLen) {
		LOG_ERR_RATELIMIT("frame of %u bytes came back as %u", frame.totLen, taken);
		goto drop;
	}

	eth_nxp_enet_rx_timestamp(dev, pkt, frame.rxAttribute.timestamp);

	iface = get_iface(data);
	if (net_recv_data(iface, pkt) < 0) {
		goto drop;
	}

	return 1;
drop:
	/* Buffers on the packet go back with it; the rest are ours. */
	for (; used < ARRAY_SIZE(bufs); used++) {
		if (bufs[used].buffer != NULL) {
			(void)eth_nxp_enet_rx_claim(data, bufs[used].buffer, false);
		}
	}

	if (pkt != NULL) {
		net_pkt_unref(pkt);
	}

	eth_stats_update_errors_rx(get_iface(data));

	return err;
}
#else /* CONFIG_ETH_NXP_ENET_RX_RECV_ZERO_COPY */
static int eth_nxp_enet_rx(const struct device *dev)
{
	struct nxp_enet_mac_data *data = dev->data;
	uint32_t frame_length = 0U;
	struct net_if *iface;
	struct net_pkt *pkt = NULL;
	status_t status;
	uint32_t ts;
	int err = -EIO;

	status = ENET_GetRxFrameSize(&data->enet_handle,
				     (uint32_t *)&frame_length, RING_ID);
	if (status == kStatus_ENET_RxFrameEmpty) {
		return 0;
	} else if (status == kStatus_ENET_RxFrameError) {
		enet_data_error_stats_t error_stats;

		LOG_ERR_RATELIMIT("ENET_GetRxFrameSize return: %d", (int)status);

		ENET_GetRxErrBeforeReadFrame(&data->enet_handle,
					     &error_stats, RING_ID);
		goto flush;
	}

	if (frame_length > NET_ETH_MAX_FRAME_SIZE) {
		LOG_ERR_RATELIMIT("Frame too large (%d)", frame_length);
		goto flush;
	}

	/* Using root iface. It will be updated in net_recv_data() */
	pkt = net_pkt_rx_alloc_with_buffer(data->iface, frame_length,
					   NET_AF_UNSPEC, 0, K_NO_WAIT);
	if (!pkt) {
		err = -ENOMEM;
		goto flush;
	}

	k_mutex_lock(&data->rx_frame_buf_mutex, K_FOREVER);
	status = ENET_ReadFrame(data->base, &data->enet_handle,
				data->rx_frame_buf, frame_length, RING_ID, &ts);
	k_mutex_unlock(&data->rx_frame_buf_mutex);

	if (status) {
		LOG_ERR_RATELIMIT("ENET_ReadFrame failed: %d", (int)status);
		goto error;
	}

	if (net_pkt_write(pkt, data->rx_frame_buf, frame_length)) {
		LOG_ERR_RATELIMIT("Unable to write frame into the packet");
		goto error;
	}

	eth_nxp_enet_rx_timestamp(dev, pkt, ts);

	iface = get_iface(data);
	if (net_recv_data(iface, pkt) < 0) {
		goto error;
	}

	return 1;
flush:
	/* Flush the current read buffer.  This operation can
	 * only report failure if there is no frame to flush,
	 * which cannot happen in this context.
	 */
	status = ENET_ReadFrame(data->base, &data->enet_handle, NULL,
					0, RING_ID, NULL);
	__ASSERT_NO_MSG(status == kStatus_Success);
error:
	if (pkt) {
		net_pkt_unref(pkt);
	}
	eth_stats_update_errors_rx(get_iface(data));
	return err;
}
#endif /* CONFIG_ETH_NXP_ENET_RX_RECV_ZERO_COPY */

static void eth_nxp_enet_rx_resume(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct nxp_enet_mac_data *data =
		CONTAINER_OF(dwork, struct nxp_enet_mac_data, rx_resume_work);

	/* Stands in for the RX interrupt, which is still masked */
	k_sem_give(&data->rx_thread_sem);
	k_work_submit_to_queue(&rx_work_queue, &data->rx_work);
}

static void eth_nxp_enet_rx_thread(struct k_work *work)
{
	struct nxp_enet_mac_data *data =
		CONTAINER_OF(work, struct nxp_enet_mac_data, rx_work);
	const struct device *dev = data->dev;

	DEVICE_DT_INST_ASSUME_ANY(dev);

	int ret;

	if (k_sem_take(&data->rx_thread_sem, K_FOREVER)) {
		return;
	}

	/*
	 * Keep reading after a dropped frame (-EIO) too. It has been consumed,
	 * and the ISR already cleared the RX flags, so the frames still in the
	 * ring would not raise another interrupt.
	 */
	do {
		ret = eth_nxp_enet_rx(dev);
	} while ((ret != 0) && (ret != -ENOMEM));

	if (ret == 0) {
		ENET_EnableInterrupts(data->base, kENET_RxFrameInterrupt | kENET_RxBufferInterrupt);
		return;
	}

	/*
	 * No packet buffer is free. This work queue is cooperative, so the network
	 * stack, which frees the buffers, only runs once it blocks: keep the RX
	 * interrupt masked and come back one tick later, which also picks up the
	 * frames left in the ring. Meanwhile the MAC drops what does not fit in
	 * the ring, at no CPU cost.
	 */
	k_work_schedule_for_queue(&rx_work_queue, &data->rx_resume_work, K_TICKS(1));
}

static void nxp_enet_phy_cb(const struct device *phy,
				struct phy_link_state *state,
				void *eth_dev)
{
	const struct device *dev = eth_dev;

	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct nxp_enet_mac_data *data = dev->data;
	enet_mii_speed_t speed;
	enet_mii_duplex_t duplex;

	if (state->is_up) {
#if defined(FSL_FEATURE_ENET_HAS_AVB) && FSL_FEATURE_ENET_HAS_AVB
		if (PHY_LINK_IS_SPEED_1000M(state->speed)) {
			speed = kENET_MiiSpeed1000M;
		} else
#endif /* FSL_FEATURE_ENET_HAS_AVB */
			if (PHY_LINK_IS_SPEED_100M(state->speed)) {
				speed = kENET_MiiSpeed100M;
			} else {
				speed = kENET_MiiSpeed10M;
			}

		if (PHY_LINK_IS_FULL_DUPLEX(state->speed)) {
			duplex = kENET_MiiFullDuplex;
		} else {
			duplex = kENET_MiiHalfDuplex;
		}

		ENET_SetMII(data->base, speed, duplex);
	}

	net_eth_carrier_set(data->iface, state->is_up);
}

static void eth_nxp_enet_iface_init(struct net_if *iface)
{
	const struct device *dev = net_if_get_device(iface);

	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct nxp_enet_mac_data *data = dev->data;
	const struct nxp_enet_mac_config *config = dev->config;

	net_if_set_link_addr(iface, data->mac_addr,
			     sizeof(data->mac_addr),
			     NET_LINK_ETHERNET);

	data->iface = iface;

	ethernet_init(iface);
	net_if_carrier_off(iface);

	/* Each packet is copied into the TX frame buffer before it is sent */
	net_if_set_tx_sg_frags(iface, NET_IF_TX_SG_FRAGS_UNLIMITED);

	phy_link_callback_set(config->phy_dev, nxp_enet_phy_cb, (void *)dev);

	config->irq_config_func();

#ifdef CONFIG_MDIO_NXP_ENET
	nxp_enet_driver_cb(config->mdio, NXP_ENET_MDIO, NXP_ENET_INTERRUPT_ENABLED, NULL);
#endif
}

void nxp_enet_driver_cb(const struct device *dev __maybe_unused, enum nxp_enet_driver dev_type,
			enum nxp_enet_callback_reason event __maybe_unused,
			void *data __maybe_unused)
{
	if (dev_type == NXP_ENET_MDIO) {
		nxp_enet_mdio_callback(dev, event, data);
	} else if (dev_type == NXP_ENET_PTP_CLOCK) {
		nxp_enet_ptp_clock_callback(dev, event, data);
	}
}

static void eth_callback(ENET_Type *base, enet_handle_t *handle,
#if FSL_FEATURE_ENET_QUEUE > 1
			 uint32_t ringId,
#endif /* FSL_FEATURE_ENET_QUEUE > 1 */
			 enet_event_t event, enet_frame_info_t *frameinfo, void *param)
{
	const struct device *dev = param;

	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct nxp_enet_mac_data *data = dev->data;

	switch (event) {
	case kENET_RxEvent:
		k_sem_give(&data->rx_thread_sem);
		break;
	case kENET_TxEvent:
#ifdef CONFIG_ETH_NXP_ENET_TX_SEND_ZERO_COPY
		/* Reclaim runs once per frame, and only a frame the driver sent
		 * carries a packet; the SDK also reclaims on ENET_Down.
		 */
		if (frameinfo == NULL || frameinfo->context == NULL) {
			break;
		}
		if (IS_ENABLED(CONFIG_PTP_CLOCK_NXP_ENET)) {
			ts_register_tx_event(dev, frameinfo);
		} else {
			net_pkt_unref(frameinfo->context);
		}
#else
		ts_register_tx_event(dev, frameinfo);
#endif
		k_sem_give(&data->tx_buf_sem);
		break;
	case kENET_TimeStampEvent:
		/* Reset periodic timer to default value. */
		data->base->ATPER = NSEC_PER_SEC;
		break;
	default:
		break;
	}
}

#if FSL_FEATURE_ENET_QUEUE > 1
#define ENET_IRQ_HANDLER_ARGS(base, handle) base, handle, 0
#else
#define ENET_IRQ_HANDLER_ARGS(base, handle) base, handle
#endif /* FSL_FEATURE_ENET_QUEUE > 1 */

static void eth_nxp_enet_isr(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct nxp_enet_mac_config *config __maybe_unused = dev->config;
	struct nxp_enet_mac_data *data = dev->data;
	unsigned int irq_lock_key = irq_lock();

	/* EIR reflects each source even where EIMR masks it off, so branching
	 * on it alone re-enters branches for events the driver has disabled
	 */
	uint32_t eir = ENET_GetInterruptStatus(data->base) & data->base->EIMR;

	if (eir & (kENET_RxFrameInterrupt | kENET_RxBufferInterrupt)) {
		ENET_ReceiveIRQHandler(ENET_IRQ_HANDLER_ARGS(data->base, &data->enet_handle));
		ENET_DisableInterrupts(data->base,
				      kENET_RxFrameInterrupt | kENET_RxBufferInterrupt);
		k_work_submit_to_queue(&rx_work_queue, &data->rx_work);
	}

	if (eir & kENET_TxFrameInterrupt) {
		ENET_TransmitIRQHandler(ENET_IRQ_HANDLER_ARGS(data->base, &data->enet_handle));
	}

#ifdef CONFIG_MDIO_NXP_ENET
	if (eir & ENET_EIR_MII_MASK) {
		nxp_enet_driver_cb(config->mdio, NXP_ENET_MDIO, NXP_ENET_INTERRUPT, NULL);
	}
#endif

#ifdef CONFIG_PTP_CLOCK_NXP_ENET
	ENET_TimeStampIRQHandler(data->base, &data->enet_handle);
#endif
	irq_unlock(irq_lock_key);
}

static const struct device *eth_nxp_enet_get_phy(const struct device *dev,
						 struct net_if *iface __unused)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct nxp_enet_mac_config *config = dev->config;

	return config->phy_dev;
}

/* we enable HWINFO from kconfig if the relevant DT prop is in the tree */
#ifdef CONFIG_HWINFO
/* Note this is not universally unique, it just is probably unique on a network */
static inline void nxp_enet_unique_mac(uint8_t *mac_addr)
{
	uint8_t id_buf[3];
	uint32_t id = 0;
	int ret;

	ret = hwinfo_get_device_id(id_buf, sizeof(id_buf));
	if (ret == sizeof(id_buf)) {
		id |= FIELD_PREP(0xFF0000, id_buf[2]);
		id |= FIELD_PREP(0x00FF00, id_buf[1]);
		id |= FIELD_PREP(0x0000FF, id_buf[0]);
	} else {
		/* Either implemented wrong, implemented insufficiently, or not at all */
		/* This is fallback for platforms that don't have HWINFO properly */
		id = ETH_NXP_ENET_UNIQUE_ID;
	}

	if (id == 0xFFFFFF) {
		/* Allowed but should raise highest level error notice to user */
		LOG_ERR("No unique MAC can be provided in this platform");
	}

	/* Setting LAA bit because it is not guaranteed universally unique */
	mac_addr[0] = FREESCALE_OUI_B0 | 0x02;
	mac_addr[1] = FREESCALE_OUI_B1;
	mac_addr[2] = FREESCALE_OUI_B2;
	mac_addr[3] = FIELD_GET(0xFF0000, id);
	mac_addr[4] = FIELD_GET(0x00FF00, id);
	mac_addr[5] = FIELD_GET(0x0000FF, id);
}
#else
#define nxp_enet_unique_mac(...)
#endif

#ifdef CONFIG_SOC_FAMILY_NXP_IMXRT
#include <fsl_ocotp.h>
#endif

static inline void nxp_enet_fused_mac(uint8_t *mac_addr)
{
#ifdef CONFIG_SOC_FAMILY_NXP_IMXRT
	uint32_t mac_addr_fuse[2] = {0};

#if defined(CONFIG_SOC_SERIES_IMXRT10XX)
	OCOTP_Init((OCOTP_Type *)OCOTP_BASE, CLOCK_GetIpgFreq());
	/* OTP bank 4, word 2: MAC0 */
	OCOTP_ReadFuseShadowRegisterExt((OCOTP_Type *)OCOTP_BASE,
		0x22, &mac_addr_fuse[0], 1);
	/* OTP bank 4, word 3: MAC1*/
	OCOTP_ReadFuseShadowRegisterExt((OCOTP_Type *)OCOTP_BASE,
		0x23, &mac_addr_fuse[1], 1);
#elif defined(CONFIG_SOC_SERIES_IMXRT11XX)
	OCOTP_Init((OCOTP_Type *)OCOTP_BASE, 0);
	OCOTP_ReadFuseShadowRegisterExt((OCOTP_Type *)OCOTP_BASE,
		0x28, &mac_addr_fuse[0], 2);
#endif
	mac_addr[0] = mac_addr_fuse[0] & 0x000000FF;
	mac_addr[1] = (mac_addr_fuse[0] & 0x0000FF00) >> 8;
	mac_addr[2] = (mac_addr_fuse[0] & 0x00FF0000) >> 16;
	mac_addr[3] = (mac_addr_fuse[0] & 0xFF000000) >> 24;
	mac_addr[4] = (mac_addr_fuse[1] & 0x00FF);
	mac_addr[5] = (mac_addr_fuse[1] & 0xFF00) >> 8;
#else
	ARG_UNUSED(mac_addr);
#endif
}

static int eth_nxp_enet_init(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct nxp_enet_mac_data *data = dev->data;
	const struct nxp_enet_mac_config *config = dev->config;
	enet_config_t enet_config;
	uint32_t enet_module_clock_rate;
	int err;

	data->base = (ENET_Type *)DEVICE_MMIO_GET(config->module_dev);

#ifndef CONFIG_ETH_NXP_ENET_RX_RECV_ZERO_COPY
	k_mutex_init(&data->rx_frame_buf_mutex);
#endif
	k_sem_init(&data->rx_thread_sem, 0, CONFIG_ETH_NXP_ENET_RX_BUFFERS);
#ifdef CONFIG_ETH_NXP_ENET_TX_SEND_ZERO_COPY
	k_sem_init(&data->tx_buf_sem, NXP_ENET_TX_FRAMES, NXP_ENET_TX_FRAMES);
#else
	k_sem_init(&data->tx_buf_sem,
		   CONFIG_ETH_NXP_ENET_TX_BUFFERS, CONFIG_ETH_NXP_ENET_TX_BUFFERS);
#endif
#if defined(CONFIG_PTP_CLOCK_NXP_ENET)
	k_sem_init(&data->ptp.ptp_ts_sem, 0, 1);
#endif
	k_work_init(&data->rx_work, eth_nxp_enet_rx_thread);
	k_work_init_delayable(&data->rx_resume_work, eth_nxp_enet_rx_resume);

	err = net_eth_mac_load(&config->mac_cfg, data->mac_addr);
	if (err == -ENODATA) {
		switch (config->mac_addr_source) {
		case MAC_ADDR_SOURCE_UNIQUE:
			nxp_enet_unique_mac(data->mac_addr);
			break;
		case MAC_ADDR_SOURCE_FUSED:
			nxp_enet_fused_mac(data->mac_addr);
			break;
		default:
			break;
		}
	}

	err = clock_control_get_rate(config->clock_dev, config->clock_subsys,
			&enet_module_clock_rate);
	if (err) {
		return err;
	}

	ENET_GetDefaultConfig(&enet_config);

	if (IS_ENABLED(CONFIG_NET_PROMISCUOUS_MODE)) {
		enet_config.macSpecialConfig |= kENET_ControlPromiscuousEnable;
	}

	/*
	 * The length of a VLAN tag is part of this one. kENET_ControlVLANTagEnable is not
	 * set, as all it does is replace this length by the one of a frame with a VLAN tag.
	 */
	enet_config.rxMaxFrameLen = ETH_NXP_ENET_MAX_FRAMELEN;

	if (IS_ENABLED(CONFIG_ETH_NXP_ENET_HW_ACCELERATION)) {
		enet_config.txAccelerConfig |=
			kENET_TxAccelIpCheckEnabled | kENET_TxAccelProtoCheckEnabled;
		enet_config.rxAccelerConfig |=
			kENET_RxAccelIpCheckEnabled | kENET_RxAccelProtoCheckEnabled;
	}

	enet_config.interrupt |= kENET_RxFrameInterrupt;
	enet_config.interrupt |= kENET_RxBufferInterrupt;
	enet_config.interrupt |= kENET_TxFrameInterrupt;

	if (config->phy_mode == NXP_ENET_MII_MODE) {
		enet_config.miiMode = kENET_MiiMode;
	} else if (config->phy_mode == NXP_ENET_RMII_MODE) {
		enet_config.miiMode = kENET_RmiiMode;
#if defined(FSL_FEATURE_ENET_HAS_AVB) && FSL_FEATURE_ENET_HAS_AVB
	} else if (config->phy_mode == NXP_ENET_RGMII_MODE) {
		enet_config.miiMode = kENET_RgmiiMode;
#endif /* FSL_FEATURE_ENET_HAS_AVB */
	} else {
		return -EINVAL;
	}

	enet_config.callback = eth_callback;
	enet_config.userData = (void *)dev;

#if defined(CONFIG_ETH_NXP_ENET_RX_INT_COALESCE) &&					\
	defined(FSL_FEATURE_ENET_HAS_INTERRUPT_COALESCE) &&				\
	FSL_FEATURE_ENET_HAS_INTERRUPT_COALESCE
	/* Program hardware RX/TX interrupt coalescing so the MAC raises an
	 * interrupt only after a batch of frames (or a hardware timer) rather
	 * than once per frame. This amortizes the fixed per-interrupt and
	 * RX-thread wake cost across many standard frames on the 1G path. Ring 0
	 * only; the other rings (AVB-classified) are left uncoalesced.
	 */
	{
		static enet_intcoalesce_config_t intcoalesce_cfg;

		intcoalesce_cfg.rxCoalesceFrameCount[0] =
			CONFIG_ETH_NXP_ENET_RX_COALESCE_FRAMES;
		intcoalesce_cfg.rxCoalesceTimeCount[0] =
			CONFIG_ETH_NXP_ENET_RX_COALESCE_TICKS;
		intcoalesce_cfg.txCoalesceFrameCount[0] =
			CONFIG_ETH_NXP_ENET_TX_COALESCE_FRAMES;
		intcoalesce_cfg.txCoalesceTimeCount[0] =
			CONFIG_ETH_NXP_ENET_TX_COALESCE_TICKS;
		enet_config.intCoalesceCfg = &intcoalesce_cfg;
	}
#endif

#ifdef CONFIG_ETH_NXP_ENET_RX_RECV_ZERO_COPY
	/* ENET_Up and ENET_Down take and return buffers through these. */
	enet_config.rxBuffAlloc = eth_nxp_enet_rx_alloc;
	enet_config.rxBuffFree = eth_nxp_enet_rx_free;
#endif

	/* It fails only when the receive ring cannot be filled. */
	if (ENET_Up(data->base, &data->enet_handle, &enet_config, config->buffer_config,
		    data->mac_addr, enet_module_clock_rate) != kStatus_Success) {
		LOG_ERR("no buffers for the receive ring");
		return -ENOMEM;
	}

#ifdef CONFIG_MDIO_NXP_ENET
	nxp_enet_driver_cb(config->mdio, NXP_ENET_MDIO, NXP_ENET_MODULE_RESET, NULL);
#endif
#if defined(CONFIG_PTP_CLOCK_NXP_ENET)
	data->ptp.enet = &data->enet_handle;
	nxp_enet_driver_cb(config->ptp_clock, NXP_ENET_PTP_CLOCK,
				NXP_ENET_MODULE_RESET, &data->ptp);
	ENET_SetTxReclaim(&data->enet_handle, true, 0);
#endif

#if !defined(CONFIG_ETH_NXP_ENET_MULTICAST_FILTER)
	/*
	 * With hash filtering disabled, open the group-address hash (GAUR/GALR)
	 * to every multicast address so reception does not depend on per-group
	 * hash installation. Software filtering still applies in the stack.
	 */
	data->base->GAUR = 0xFFFFFFFFU;
	data->base->GALR = 0xFFFFFFFFU;
#endif

#if defined(CONFIG_ETH_NXP_ENET_TX_SEND_ZERO_COPY) && !defined(CONFIG_PTP_CLOCK_NXP_ENET)
	/* The packet of a frame is released in the reclaim callback, which the
	 * PTP path above already turns on.
	 */
	ENET_SetTxReclaim(&data->enet_handle, true, 0);
#endif

	ENET_ActiveRead(data->base);

	LOG_DBG("%s MAC %02x:%02x:%02x:%02x:%02x:%02x",
		dev->name,
		data->mac_addr[0], data->mac_addr[1],
		data->mac_addr[2], data->mac_addr[3],
		data->mac_addr[4], data->mac_addr[5]);

	return 0;
}

#if defined(CONFIG_NET_POWER_MANAGEMENT)
static int eth_nxp_enet_device_pm_action(const struct device *dev, enum pm_device_action action)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct nxp_enet_mac_config *config = dev->config;
	struct nxp_enet_mac_data *data = dev->data;
	int ret;

	if (!device_is_ready(config->clock_dev)) {
		return -ENODEV;
	}

	if (action == PM_DEVICE_ACTION_SUSPEND) {
		LOG_DBG("Suspending");

		ret = net_if_suspend(data->iface);
		if (ret) {
			return ret;
		}

		ENET_EnableSleepMode(data->base, true);
	} else if (action == PM_DEVICE_ACTION_RESUME) {
		LOG_DBG("Resuming");

		ENET_EnableSleepMode(data->base, false);
		net_if_resume(data->iface);
	} else {
		return -ENOTSUP;
	}

	return 0;
}

#define ETH_NXP_ENET_PM_DEVICE_INIT(n)	\
	PM_DEVICE_DT_INST_DEFINE(n, eth_nxp_enet_device_pm_action);
#define ETH_NXP_ENET_PM_DEVICE_GET(n) PM_DEVICE_DT_INST_GET(n)

#else
#define ETH_NXP_ENET_PM_DEVICE_INIT(n)
#define ETH_NXP_ENET_PM_DEVICE_GET(n) NULL
#endif /* CONFIG_NET_POWER_MANAGEMENT */

static DEVICE_API(ethernet, api_funcs) = {
	.iface_api.init		= eth_nxp_enet_iface_init,
	.get_capabilities	= eth_nxp_enet_get_capabilities,
	.get_phy                = eth_nxp_enet_get_phy,
	.set_config		= eth_nxp_enet_set_config,
	.get_config		= eth_nxp_enet_get_config,
	.send			= eth_nxp_enet_tx,
#if defined(CONFIG_PTP_CLOCK_NXP_ENET)
	.get_ptp_clock		= eth_nxp_enet_get_ptp_clock,
#endif
};

#define NXP_ENET_CONNECT_IRQ(node_id, irq_names, idx)				\
	do {									\
		IRQ_CONNECT(DT_IRQ_BY_IDX(node_id, idx, irq),			\
				DT_IRQ_BY_IDX(node_id, idx, priority),		\
				eth_nxp_enet_isr,				\
				DEVICE_DT_GET(node_id),				\
				0);						\
		irq_enable(DT_IRQ_BY_IDX(node_id, idx, irq));			\
	} while (false);

#if DT_NODE_HAS_STATUS_OKAY(DT_CHOSEN(zephyr_dtcm)) && \
	CONFIG_ETH_NXP_ENET_USE_DTCM_FOR_DMA_BUFFER
#define _nxp_enet_dma_desc_section __dtcm_bss_section
#define _nxp_enet_dma_buffer_section __dtcm_noinit_section
#define _nxp_enet_driver_buffer_section __dtcm_noinit_section
#define driver_cache_maintain	false
#elif defined(CONFIG_NOCACHE_MEMORY)
#define _nxp_enet_dma_desc_section __nocache
#define _nxp_enet_dma_buffer_section
#define _nxp_enet_driver_buffer_section
#define driver_cache_maintain	true
#else
#define _nxp_enet_dma_desc_section
#define _nxp_enet_dma_buffer_section
#define _nxp_enet_driver_buffer_section
#define driver_cache_maintain	true
#endif


/*
 * Zero copy takes its buffers from the network buffer pool, so cache
 * maintenance has to be on and the static buffers are not built at all.
 */
#ifdef CONFIG_ETH_NXP_ENET_RX_RECV_ZERO_COPY
#define NXP_ENET_RX_FRAME_BUF_DECL(n)
#define NXP_ENET_RX_FRAME_BUF_INIT(n)
#else
#define NXP_ENET_RX_FRAME_BUF_DECL(n)						\
	static _nxp_enet_driver_buffer_section uint8_t				\
		nxp_enet_##n##_rx_frame_buf[NET_ETH_MAX_FRAME_SIZE];
#define NXP_ENET_RX_FRAME_BUF_INIT(n)						\
	.rx_frame_buf = nxp_enet_##n##_rx_frame_buf,
#endif

#ifdef CONFIG_ETH_NXP_ENET_RX_RECV_ZERO_COPY
#define NXP_ENET_RX_BUFFERS_DECL(n)
#define NXP_ENET_RX_BUFFER_ALIGN(n) NULL
#else
#define NXP_ENET_RX_BUFFERS_DECL(n)						\
	static uint8_t __aligned(ENET_BUFF_ALIGNMENT)				\
		_nxp_enet_dma_buffer_section					\
		nxp_enet_##n##_rx_buffer[CONFIG_ETH_NXP_ENET_RX_BUFFERS]	\
					[ETH_NXP_ENET_BUFFER_SIZE];
#define NXP_ENET_RX_BUFFER_ALIGN(n) nxp_enet_##n##_rx_buffer[0]
#endif

#ifdef CONFIG_ETH_NXP_ENET_RX_RECV_ZERO_COPY
#define NXP_ENET_CACHE_MAINTAIN(n) true
#else
#define NXP_ENET_CACHE_MAINTAIN(n) driver_cache_maintain
#endif

#ifdef CONFIG_ETH_NXP_ENET_RX_RECV_ZERO_COPY
/*
 * What the SDK asserts at run time or states in the notes on
 * ENET_GetRxFrame, checked at build time instead. It invalidates a whole
 * buffer rather than the length of the frame in it, hence the alignment.
 */
BUILD_ASSERT(NXP_ENET_RX_BUFF_SIZE >= ENET_RX_MIN_BUFFERSIZE,
	     "CONFIG_NET_BUF_DATA_SIZE is below the smallest receive buffer "
	     "the ENET takes");
BUILD_ASSERT((NXP_ENET_RX_BUFF_SIZE % ENET_BUFF_ALIGNMENT) == 0,
	     "CONFIG_NET_BUF_DATA_SIZE has to be a multiple of the DMA "
	     "alignment, or two buffers share a cache line");
BUILD_ASSERT(CONFIG_NET_BUF_ALIGNMENT >= ENET_BUFF_ALIGNMENT,
	     "CONFIG_NET_BUF_ALIGNMENT has to be at least the DMA alignment");
BUILD_ASSERT(NXP_ENET_RX_BUFF_SIZE * CONFIG_ETH_NXP_ENET_RX_BUFFERS >
	     ETH_NXP_ENET_MAX_FRAMELEN,
	     "the receive ring has to hold more than one whole frame");
BUILD_ASSERT(CONFIG_NET_BUF_RX_COUNT >=
		     DT_NUM_INST_STATUS_OKAY(nxp_enet_mac) *
			     (CONFIG_ETH_NXP_ENET_RX_BUFFERS + 2 * NXP_ENET_RX_FRAME_BUFS),
	     "the receive descriptors hold a buffer each, a frame is taken out "
	     "before its buffers come back, and the stack has to keep at least "
	     "one more frame, so the pool needs that many for each enabled MAC");
#endif /* CONFIG_ETH_NXP_ENET_RX_RECV_ZERO_COPY */


#define NXP_ENET_PHY_MODE(node_id)							\
	DT_ENUM_HAS_VALUE(node_id, phy_connection_type, mii) ? NXP_ENET_MII_MODE :	\
	(DT_ENUM_HAS_VALUE(node_id, phy_connection_type, rmii) ? NXP_ENET_RMII_MODE :	\
	(DT_ENUM_HAS_VALUE(node_id, phy_connection_type, rgmii) ? NXP_ENET_RGMII_MODE :	\
	NXP_ENET_INVALID_MII_MODE))

#ifdef CONFIG_MDIO_NXP_ENET
#define NXP_ENET_MDIO_DEV(n) .mdio = DEVICE_DT_GET(DT_INST_PHANDLE(n, nxp_mdio)),
#else
#define NXP_ENET_MDIO_DEV(n)
#endif

#ifdef CONFIG_PTP_CLOCK_NXP_ENET
#define NXP_ENET_PTP_DEV(n) .ptp_clock = DEVICE_DT_GET(DT_INST_PHANDLE(n, ptp_clock)),
#else
#define NXP_ENET_PTP_DEV(n)
#endif

/*
 * The SDK keeps the transmit reclaim ring in here, which the PTP timestamp
 * path and zero copy both go through.
 */
#if defined(CONFIG_PTP_CLOCK_NXP_ENET) || defined(CONFIG_ETH_NXP_ENET_TX_SEND_ZERO_COPY)
#define NXP_ENET_FRAMEINFO_ARRAY(n)							\
	static enet_frame_info_t							\
		nxp_enet_##n##_tx_frameinfo_array[CONFIG_ETH_NXP_ENET_TX_BUFFERS];
#define NXP_ENET_FRAMEINFO(n)	\
	.txFrameInfo = nxp_enet_##n##_tx_frameinfo_array,
#else
#define NXP_ENET_FRAMEINFO_ARRAY(n)
#define NXP_ENET_FRAMEINFO(n)	\
	.txFrameInfo = NULL
#endif

/* Zero copy sends out of the net buffers, so neither transmit buffer is built. */
#ifdef CONFIG_ETH_NXP_ENET_TX_SEND_ZERO_COPY
#define NXP_ENET_TX_BUFFERS_DECL(n)
#define NXP_ENET_TX_BUFFER_ALIGN(n) NULL
#define NXP_ENET_TX_FRAME_BUF_DECL(n)
#define NXP_ENET_TX_FRAME_BUF_INIT(n)
#else
#define NXP_ENET_TX_BUFFERS_DECL(n)						\
	static uint8_t __aligned(ENET_BUFF_ALIGNMENT)				\
		_nxp_enet_dma_buffer_section					\
		nxp_enet_##n##_tx_buffer[CONFIG_ETH_NXP_ENET_TX_BUFFERS]	\
					[ETH_NXP_ENET_BUFFER_SIZE];
#define NXP_ENET_TX_BUFFER_ALIGN(n) nxp_enet_##n##_tx_buffer[0]
#define NXP_ENET_TX_FRAME_BUF_DECL(n)						\
	static _nxp_enet_driver_buffer_section uint8_t				\
		nxp_enet_##n##_tx_frame_buf[NET_ETH_MAX_FRAME_SIZE];
#define NXP_ENET_TX_FRAME_BUF_INIT(n)						\
	.tx_frame_buf = nxp_enet_##n##_tx_frame_buf,
#endif

#define NXP_ENET_NODE_HAS_MAC_ADDR_CHECK(n)						\
	BUILD_ASSERT(NODE_HAS_VALID_MAC_ADDR(DT_DRV_INST(n)) ||				\
			DT_INST_PROP(n, zephyr_random_mac_address) ||			\
			DT_INST_PROP(n, nxp_unique_mac) ||				\
			DT_INST_PROP(n, nxp_fused_mac) ||				\
			DT_INST_NVMEM_CELLS_HAS_NAME(n, mac_address),			\
			"MAC address not specified on ENET DT node");

/* Deprecated but kept for backwards compatibility */
#define NXP_ENET_MAC_ADDR_SOURCE(n)							\
	COND_CASE_1(DT_INST_PROP(n, nxp_unique_mac), (MAC_ADDR_SOURCE_UNIQUE),		\
		    DT_INST_PROP(n, nxp_fused_mac), (MAC_ADDR_SOURCE_FUSED),		\
		    (MAC_ADDR_SOURCE_INVALID))

#define NXP_ENET_MAC_INIT(n)								\
		NXP_ENET_NODE_HAS_MAC_ADDR_CHECK(n)					\
											\
		NXP_ENET_FRAMEINFO_ARRAY(n)						\
											\
		static void nxp_enet_##n##_irq_config_func(void)			\
		{									\
			DT_INST_FOREACH_PROP_ELEM(n, interrupt_names,			\
						NXP_ENET_CONNECT_IRQ);			\
		}									\
											\
		volatile static __aligned(ENET_BUFF_ALIGNMENT)				\
			_nxp_enet_dma_desc_section					\
			enet_rx_bd_struct_t						\
			nxp_enet_##n##_rx_buffer_desc[CONFIG_ETH_NXP_ENET_RX_BUFFERS];	\
											\
		volatile static __aligned(ENET_BUFF_ALIGNMENT)				\
			_nxp_enet_dma_desc_section					\
			enet_tx_bd_struct_t						\
			nxp_enet_##n##_tx_buffer_desc[CONFIG_ETH_NXP_ENET_TX_BUFFERS];	\
											\
		NXP_ENET_RX_BUFFERS_DECL(n)						\
		NXP_ENET_TX_BUFFERS_DECL(n)						\
											\
		const struct nxp_enet_mac_config nxp_enet_##n##_config = {		\
			.irq_config_func = nxp_enet_##n##_irq_config_func,		\
			.module_dev = DEVICE_DT_GET(DT_INST_PARENT(n)),			\
			.clock_dev = DEVICE_DT_GET(DT_CLOCKS_CTLR(DT_INST_PARENT(n))),	\
			.clock_subsys = (void *)DT_CLOCKS_CELL_BY_IDX(			\
						DT_INST_PARENT(n), 0, name),		\
			.buffer_config = {{						\
				.rxBdNumber = CONFIG_ETH_NXP_ENET_RX_BUFFERS,		\
				.txBdNumber = CONFIG_ETH_NXP_ENET_TX_BUFFERS,		\
				.rxBuffSizeAlign = NXP_ENET_RX_BUFF_SIZE,		\
				.txBuffSizeAlign = ETH_NXP_ENET_BUFFER_SIZE,		\
				.rxBdStartAddrAlign = nxp_enet_##n##_rx_buffer_desc,	\
				.txBdStartAddrAlign = nxp_enet_##n##_tx_buffer_desc,	\
				.rxBufferAlign = NXP_ENET_RX_BUFFER_ALIGN(n),		\
				.txBufferAlign = NXP_ENET_TX_BUFFER_ALIGN(n),		\
				.rxMaintainEnable = NXP_ENET_CACHE_MAINTAIN(n),		\
				.txMaintainEnable = NXP_ENET_CACHE_MAINTAIN(n),		\
				NXP_ENET_FRAMEINFO(n)					\
			}},								\
			.phy_mode = NXP_ENET_PHY_MODE(DT_DRV_INST(n)),			\
			.phy_dev = DEVICE_DT_GET(DT_INST_PHANDLE(n, phy_handle)),	\
			NXP_ENET_MDIO_DEV(n)						\
			NXP_ENET_PTP_DEV(n)						\
			.mac_cfg = NET_ETH_MAC_DT_INST_CONFIG_INIT(n),			\
			.mac_addr_source = NXP_ENET_MAC_ADDR_SOURCE(n),			\
		};									\
											\
		NXP_ENET_TX_FRAME_BUF_DECL(n)						\
		NXP_ENET_RX_FRAME_BUF_DECL(n)						\
											\
		struct nxp_enet_mac_data nxp_enet_##n##_data = {			\
			NXP_ENET_TX_FRAME_BUF_INIT(n)					\
			NXP_ENET_RX_FRAME_BUF_INIT(n)					\
			.dev = DEVICE_DT_INST_GET(n),					\
		};									\
											\
		ETH_NXP_ENET_PM_DEVICE_INIT(n)						\
											\
		ETH_NET_DEVICE_DT_INST_DEFINE(n, eth_nxp_enet_init,			\
					ETH_NXP_ENET_PM_DEVICE_GET(n),			\
					&nxp_enet_##n##_data, &nxp_enet_##n##_config,	\
					CONFIG_ETH_INIT_PRIORITY,			\
					&api_funcs, NET_ETH_MTU);

DT_INST_FOREACH_STATUS_OKAY(NXP_ENET_MAC_INIT)

struct nxp_enet_mod_config {
	DEVICE_MMIO_ROM;
	const struct device *clock_dev;
	clock_control_subsys_t clock_subsys;
	const struct pinctrl_dev_config *pincfg;
};

struct nxp_enet_mod_data {
	DEVICE_MMIO_RAM;
};

static int nxp_enet_mod_init(const struct device *dev)
{
	DEVICE_DT_ASSUME_ANY(dev, nxp_enet);

	const struct nxp_enet_mod_config *config = dev->config;
	int ret;

	ret = clock_control_on(config->clock_dev, config->clock_subsys);
	if (ret) {
		LOG_ERR("ENET module clock error");
		return ret;
	}

	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE | K_MEM_DIRECT_MAP);

	ENET_Reset((ENET_Type *)DEVICE_MMIO_GET(dev));

	ret = pinctrl_apply_state(config->pincfg, PINCTRL_STATE_DEFAULT);
	if (ret < 0) {
		return ret;
	}

	return 0;
}

#define NXP_ENET_INIT(n, compat)							\
											\
PINCTRL_DT_INST_DEFINE(n);								\
											\
static const struct nxp_enet_mod_config nxp_enet_mod_cfg_##n = {			\
		DEVICE_MMIO_ROM_INIT(DT_DRV_INST(n)),					\
		.clock_dev = DEVICE_DT_GET(DT_CLOCKS_CTLR(DT_DRV_INST(n))),		\
		.clock_subsys = (void *) DT_CLOCKS_CELL_BY_IDX(				\
							DT_DRV_INST(n), 0, name),	\
		.pincfg = PINCTRL_DT_INST_DEV_CONFIG_GET(n),				\
};											\
											\
static struct nxp_enet_mod_data nxp_enet_mod_data_##n;					\
											\
DEVICE_DT_INST_DEFINE(n, nxp_enet_mod_init, NULL,					\
		&nxp_enet_mod_data_##n, &nxp_enet_mod_cfg_##n,				\
		POST_KERNEL, CONFIG_ETH_INIT_PRIORITY, NULL);

#undef DT_DRV_COMPAT
#define DT_DRV_COMPAT nxp_enet

DT_INST_FOREACH_STATUS_OKAY_VARGS(NXP_ENET_INIT, DT_DRV_COMPAT)

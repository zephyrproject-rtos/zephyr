/*
 * Copyright 2023 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Header file for NXP ENET Ethernet driver internal definitions.
 * @ingroup ethernet
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_ETH_NXP_ENET_H__
#define ZEPHYR_INCLUDE_DRIVERS_ETH_NXP_ENET_H__

/*
 * This header is for NXP ENET driver development
 * and has definitions for internal implementations
 * not to be used by application
 */

#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/net_if.h>

#include <fsl_enet.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @cond INTERNAL_HIDDEN */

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

struct nxp_enet_mac_data {
	DEVICE_MMIO_RAM;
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
#ifdef CONFIG_MDIO_NXP_ENET
	/* Given by the MAC ISR on MDIO transfer completion */
	struct k_sem mdio_done;
#endif
#ifdef CONFIG_PTP_CLOCK_NXP_ENET
	struct k_sem ptp_ts_sem;
	struct k_mutex ptp_mutex;
	/* Set by the PTP clock driver once the 1588 timer is started */
	bool ptp_running;
#endif
	uint8_t *tx_frame_buf;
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

/** INTERNAL_HIDDEN @endcond */

#ifdef __cplusplus
}
#endif


#endif /* ZEPHYR_INCLUDE_DRIVERS_ETH_NXP_ENET_H__ */

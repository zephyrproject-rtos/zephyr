/** @file
 * @brief Ethernet Bridge public header file
 *
 * Ethernet Bridges connect two or more Ethernet networks together and
 * transparently forward packets from one network to the others as if
 * they were part of the same network.
 */

/*
 * Copyright (c) 2021 BayLibre SAS
 * Copyright (c) 2024 Nordic Semiconductor
 * SPDX-FileCopyrightText: Copyright 2025 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_NET_ETHERNET_BRIDGE_H_
#define ZEPHYR_INCLUDE_NET_ETHERNET_BRIDGE_H_

#include <zephyr/sys/slist.h>
#include <zephyr/sys/iterable_sections.h>
#include <zephyr/net/ethernet.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Ethernet Bridging API
 * @defgroup eth_bridge Ethernet Bridging API
 * @since 2.7
 * @version 0.8.0
 * @ingroup networking
 * @{
 */

/** @cond INTERNAL_HIDDEN */

#if defined(CONFIG_NET_ETHERNET_BRIDGE)
#define NET_ETHERNET_BRIDGE_ETH_INTERFACE_COUNT CONFIG_NET_ETHERNET_BRIDGE_ETH_INTERFACE_COUNT
#else
#define NET_ETHERNET_BRIDGE_ETH_INTERFACE_COUNT 1
#endif

/* Forwarding state of a bridge port, as in IEEE 802.1D-2004 7.4 */
enum eth_bridge_port_state {
	/* Frames are neither forwarded nor learned from */
	ETH_BRIDGE_PORT_STATE_DISCARDING = 0,
	/* Source addresses are learned, frames are not forwarded */
	ETH_BRIDGE_PORT_STATE_LEARNING,
	/* Frames are learned from and forwarded */
	ETH_BRIDGE_PORT_STATE_FORWARDING,
};

/* One Ethernet interface bridged by a bridge interface */
struct eth_bridge_port {
	/* The bridged Ethernet interface, NULL if the slot is free */
	struct net_if *iface;

	/* Port state, an enum eth_bridge_port_state. Read without the
	 * bridge lock in the data path.
	 */
	atomic_t state;
};

struct eth_bridge_iface_context {
	/* Lock to protect access to the port array below */
	struct k_mutex lock;

	/* The actual bridge virtual interface  */
	struct net_if *iface;

	/* What Ethernet interfaces are bridged together */
	struct eth_bridge_port ports[NET_ETHERNET_BRIDGE_ETH_INTERFACE_COUNT];

#if defined(NET_ETH_MCAST_FILTER_SUPPORTED)
	/* The L2 multicast groups joined on the bridge interface, which the
	 * devices of its ports listen to. Tracked by the Ethernet L2.
	 */
	struct net_eth_mcast_addr mcast_addrs[NET_ETH_MCAST_FILTER_COUNT];
#endif

	/* How many interfaces are bridged atm */
	size_t count;

	/* Bridge instance id */
	int id;

	/* Has user configured the bridge */
	bool is_setup : 1;

	/* Is the interface enabled or not */
	bool status : 1;
};

/** @endcond */

/**
 * @brief Add an Ethernet network interface to a bridge
 *
 * This adds a network interface to a bridge. The interface is then put
 * into promiscuous mode. After more than one Ethernet interfaces are
 * added to the bridge interface, the bridge interface is setup.
 * After the setup is done, the bridge interface can be brought up so
 * that it can start bridging L2 traffic.
 *
 * The device of the interface is told to listen to the L2 multicast groups
 * that are joined on the bridge interface, see net_eth_mcast_addr_add(), so
 * that a device that filters multicast passes up what the bridge interface
 * listens to.
 *
 * @param br A pointer to a bridge interface
 * @param iface Interface to add
 *
 * @return 0 if OK, negative error code otherwise. -ENOTSUP if the spanning
 *         tree protocol runs on @p br and @p iface forwards frames in hardware
 *         that its device cannot block, see eth_bridge_stp_enable().
 */
int eth_bridge_iface_add(struct net_if *br, struct net_if *iface);

/**
 * @brief Remove an Ethernet network interface from a bridge.
 *
 * If the bridge interface setup has only one Ethernet interface left
 * after this function call, the bridge is disabled as it cannot bridge
 * the L2 traffic any more. The bridge interface is left in UP state
 * if this case.
 *
 * The device of the interface stops listening to the L2 multicast groups of
 * the bridge interface, but for those the interface joined itself.
 *
 * @param br A pointer to a bridge interface
 * @param iface Interface to remove
 *
 * @return 0 if OK, negative error code otherwise.
 */
int eth_bridge_iface_remove(struct net_if *br, struct net_if *iface);

#if defined(CONFIG_NET_ETHERNET_BRIDGE) || defined(__DOXYGEN__)
/**
 * @brief Check if a network interface is a bridge interface
 *
 * @param iface Network interface
 *
 * @retval true @p iface is a bridge interface.
 * @retval false @p iface is not a bridge interface.
 */
bool net_eth_is_bridge(struct net_if *iface);
#else
static inline bool net_eth_is_bridge(struct net_if *iface)
{
	ARG_UNUSED(iface);

	return false;
}
#endif

/**
 * @brief Get bridge index according to pointer
 *
 * @param br Pointer to bridge instance
 *
 * @return Bridge index
 */
int eth_bridge_get_index(struct net_if *br);

/**
 * @brief Get bridge instance according to index
 *
 * @param index Bridge instance index
 *
 * @return Pointer to bridge interface or NULL if not found.
 */
struct net_if *eth_bridge_get_by_index(int index);

/**
 * @typedef eth_bridge_cb_t
 * @brief Callback used while iterating over bridge instances
 *
 * @param br Pointer to bridge context instance
 * @param user_data User supplied data
 */
typedef void (*eth_bridge_cb_t)(struct eth_bridge_iface_context *br, void *user_data);

/**
 * @brief Go through all the bridge context instances in order to get
 *        information about them. This is mainly useful in
 *        net-shell to print data about currently active bridges.
 *
 * @param cb Callback to call for each bridge instance
 * @param user_data User supplied data
 */
void net_eth_bridge_foreach(eth_bridge_cb_t cb, void *user_data);

/**
 * @brief Check if the iface is bridged.
 *
 * @param ctx Pointer to ethernet_context
 *
 * @return true if bridged, or false.
 */
static inline bool net_eth_iface_is_bridged(struct ethernet_context *ctx)
{
#if defined(CONFIG_NET_ETHERNET_BRIDGE)
	struct eth_bridge_iface_context *br_ctx;
	const struct device *br_dev;

	NET_ASSERT(ctx != NULL);

	if (ctx->bridge == NULL) {
		return false;
	}

	br_dev = net_if_get_device(ctx->bridge);

	br_ctx = (struct eth_bridge_iface_context *)br_dev->data;
	if (br_ctx->is_setup) {
		return true;
	}
#endif
	return false;
}

/**
 * @brief Get bridge iface.
 *
 * @param ctx Pointer to ethernet_context
 *
 * @return Pointer to bridge iface, or NULL.
 */
static inline struct net_if *net_eth_get_bridge(struct ethernet_context *ctx)
{
#if defined(CONFIG_NET_ETHERNET_BRIDGE)
	NET_ASSERT(ctx != NULL);

	return ctx->bridge;
#else
	return NULL;
#endif
}

/**
 * @brief Process pkt received on bridged interface.
 *
 * @param iface Pointer to bridged iface
 * @param pkt Pointer to pkt
 * @param dst_iface Pointer to pointer to destination iface
 *
 * @return net_verdict.
 */
enum net_verdict eth_bridge_input_process(struct net_if *iface, struct net_pkt *pkt,
					  struct net_if **dst_iface);

/**
 * @}
 */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_NET_ETHERNET_BRIDGE_H_ */

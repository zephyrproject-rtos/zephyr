/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Ethernet bridge internal functions
 *
 * Shared between the bridge sources. Not part of the public API.
 */

#ifndef ZEPHYR_SUBSYS_NET_L2_ETHERNET_BRIDGE_BRIDGE_INTERNAL_H_
#define ZEPHYR_SUBSYS_NET_L2_ETHERNET_BRIDGE_BRIDGE_INTERNAL_H_

#include <stdbool.h>

#include <zephyr/net/net_if.h>
#include <zephyr/net/ethernet_bridge.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Get the port state of a bridged interface
 *
 * @param iface Bridged Ethernet interface
 *
 * @return The state of the port of @p iface, or
 *         ETH_BRIDGE_PORT_STATE_DISCARDING if @p iface is not bridged.
 */
enum eth_bridge_port_state eth_bridge_port_get_state(struct net_if *iface);

/**
 * @brief Set the port state of a bridged interface
 *
 * @param br Bridge interface
 * @param iface Ethernet interface bridged by @p br
 * @param state New port state
 *
 * @retval 0 The state was set.
 * @retval -EINVAL The state is not a valid port state.
 * @retval -ENOENT @p iface is not a port of @p br.
 */
int eth_bridge_port_set_state(struct net_if *br, struct net_if *iface,
			      enum eth_bridge_port_state state);

/**
 * @brief Check whether a bridged interface forwards frames
 *
 * @param iface Bridged Ethernet interface
 *
 * @return true if the port of @p iface is forwarding, false otherwise.
 */
static inline bool eth_bridge_port_is_forwarding(struct net_if *iface)
{
	return eth_bridge_port_get_state(iface) == ETH_BRIDGE_PORT_STATE_FORWARDING;
}

#if defined(NET_ETH_MCAST_FILTER_SUPPORTED)
/**
 * @brief Get the L2 multicast groups joined on a bridge interface
 *
 * The groups are tracked by the Ethernet L2 like those of an Ethernet
 * interface, see net_eth_mcast_addr_add(), and are protected by its lock.
 *
 * @param br Bridge interface
 *
 * @return An array of NET_ETH_MCAST_FILTER_COUNT addresses
 */
struct net_eth_mcast_addr *eth_bridge_mcast_addrs(struct net_if *br);

/**
 * @brief Tell the Ethernet L2 that a port was added to or removed from a bridge
 *
 * The device of a port listens to the L2 multicast groups of the bridge
 * interface on top of those of the port itself. It is told about the groups of
 * the bridge interface here, and about those joined or left later as long as
 * it is a port. Implemented by the Ethernet L2.
 *
 * @param br Bridge interface
 * @param port Ethernet interface of the port
 * @param add True if the port was added, false if it is removed
 */
void net_eth_mcast_bridge_port_update(struct net_if *br, struct net_if *port, bool add);
#else
static inline void net_eth_mcast_bridge_port_update(struct net_if *br, struct net_if *port,
						     bool add)
{
	ARG_UNUSED(br);
	ARG_UNUSED(port);
	ARG_UNUSED(add);
}
#endif /* NET_ETH_MCAST_FILTER_SUPPORTED */

/**
 * @brief Learn the port of a source MAC address
 *
 * Adds a dynamic FDB entry for @p mac on @p iface, or moves an existing
 * dynamic entry of the bridge to @p iface. Static entries are left as they
 * are, and nothing is learned when the table is full or @p mac is not a
 * unicast address.
 *
 * @param bridge Bridge interface
 * @param mac Source MAC address of a received frame
 * @param iface Bridged interface the frame was received on
 */
void eth_bridge_fdb_learn(struct net_if *bridge, struct net_eth_addr *mac, struct net_if *iface);

/**
 * @brief Find the ports of a destination MAC address
 *
 * @param bridge Bridge interface
 * @param mac Destination MAC address
 * @param ports Array filled with the interfaces of the matching entries
 * @param max_ports Number of elements in @p ports
 *
 * @return Number of matching FDB entries of @p bridge. At most
 *         @p max_ports of them are stored in @p ports.
 */
size_t eth_bridge_fdb_lookup(struct net_if *bridge, const struct net_eth_addr *mac,
			     struct net_if *ports[], size_t max_ports);

/**
 * @brief Remove FDB entries of a bridge
 *
 * Used when the topology changes, so that frames are flooded until the
 * stations are learned again.
 *
 * @param bridge Bridge interface
 * @param iface Remove only the entries of this port, or NULL for all ports
 * @param dynamic_only Keep the static entries
 */
void eth_bridge_fdb_flush(struct net_if *bridge, struct net_if *iface, bool dynamic_only);

/**
 * @brief Set up the spanning tree state of a bridge
 *
 * @param ctx Bridge context, with its interface and link address set
 */
void eth_bridge_stp_init(struct eth_bridge_iface_context *ctx);

/**
 * @brief Check whether the spanning tree protocol runs on a bridge
 *
 * @param ctx Bridge context
 *
 * @return true if the protocol runs, false otherwise.
 */
bool eth_bridge_stp_is_running(struct eth_bridge_iface_context *ctx);

/**
 * @brief Check that the spanning tree protocol can block a port
 *
 * @param iface Ethernet interface
 *
 * @return false if the device of @p iface forwards to other ports in hardware.
 */
bool eth_bridge_stp_port_supported(struct net_if *iface);

/**
 * @brief Tell the spanning tree protocol that a port was added
 *
 * Called with the bridge lock held, after the port slot was filled.
 *
 * @param ctx Bridge context
 * @param index Index of the port in the ports array of @p ctx
 */
void eth_bridge_stp_port_added(struct eth_bridge_iface_context *ctx, size_t index);

/**
 * @brief Tell the spanning tree protocol that a port is being removed
 *
 * Called with the bridge lock held, before the port slot is cleared.
 *
 * @param ctx Bridge context
 * @param index Index of the port in the ports array of @p ctx
 */
void eth_bridge_stp_port_removed(struct eth_bridge_iface_context *ctx, size_t index);

/**
 * @brief Pass a BPDU received on a bridge port to the spanning tree protocol
 *
 * @param bridge Bridge interface
 * @param iface Bridged interface the frame was received on
 * @param pkt Received frame
 *
 * @return true if the frame was for the Bridge Group Address and is consumed,
 *         false if the bridge processes it as usual.
 */
bool eth_bridge_stp_input(struct net_if *bridge, struct net_if *iface, struct net_pkt *pkt);

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_SUBSYS_NET_L2_ETHERNET_BRIDGE_BRIDGE_INTERNAL_H_ */

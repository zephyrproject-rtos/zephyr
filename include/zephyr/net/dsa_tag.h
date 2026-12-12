/*
 * SPDX-FileCopyrightText: Copyright 2025-2026 NXP
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Definitions for DSA tag protocol
 */

#ifndef ZEPHYR_INCLUDE_NET_DSA_TAG_H_
#define ZEPHYR_INCLUDE_NET_DSA_TAG_H_

/**
 * @brief Definitions for DSA tag protocol
 * @defgroup dsa_tag DSA tag protocol
 * @since 4.4
 * @version 0.8.0
 * @ingroup ethernet
 * @{
 */

#include <zephyr/net/net_if.h>
#include <zephyr/net/net_pkt.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Tag protocol of a DSA switch
 *
 * Defined with @ref DSA_TAG_DEFINE. The driver of a switch refers to the protocol of its
 * CPU port in the tag member of struct dsa_port_config.
 */
struct dsa_tag_ops {
	/**
	 * Remove the tag of a packet received on the conduit interface
	 *
	 * @param iface Conduit interface
	 * @param pkt Received packet
	 *
	 * @return Interface of the user port the packet is for, NULL to drop the packet
	 */
	struct net_if *(*recv)(struct net_if *iface, struct net_pkt *pkt);

	/**
	 * Add the tag to a packet to transmit
	 *
	 * Tags @p pkt in place and returns it. If the packet cannot be tagged, it must be left
	 * unmodified and is still owned by the caller.
	 *
	 * @param iface Interface of the user port the packet leaves from
	 * @param pkt Packet to transmit
	 *
	 * @return Tagged packet, NULL on failure
	 */
	struct net_pkt *(*xmit)(struct net_if *iface, struct net_pkt *pkt);
};

/** @cond INTERNAL_HIDDEN */
#define DSA_TAG_GET_NAME(_name) _dsa_tag_##_name
/** @endcond */

/**
 * @brief Define a DSA tag protocol
 *
 * @param _name Name of the tag protocol
 * @param _recv Function that removes the tag of a received packet
 * @param _xmit Function that adds the tag to a packet to transmit
 */
#define DSA_TAG_DEFINE(_name, _recv, _xmit)                                                        \
	const struct dsa_tag_ops DSA_TAG_GET_NAME(_name) = {                                       \
		.recv = (_recv),                                                                   \
		.xmit = (_xmit),                                                                   \
	}

/**
 * @brief Declare a DSA tag protocol that another file defines
 *
 * @param _name Name of the tag protocol
 */
#define DSA_TAG_DECLARE(_name) extern const struct dsa_tag_ops DSA_TAG_GET_NAME(_name)

/**
 * @brief Get a pointer to a DSA tag protocol
 *
 * @param _name Name of the tag protocol
 */
#define DSA_TAG_GET(_name) (&DSA_TAG_GET_NAME(_name))

/** @cond INTERNAL_HIDDEN */

/*
 * DSA tag protocol handles packet received by untagging
 *
 * param iface: Interface of DSA conduit port on which receives the packet
 * param pkt: Network packet
 *
 * Returns: Interface of DSA user port to redirect
 */
struct net_if *dsa_tag_recv(struct net_if *iface, struct net_pkt *pkt);

/*
 * DSA tag protocol handles packet transmitted by tagging
 *
 * param iface: Interface of DSA user port to transmit
 * param pkt: Network packet
 *
 * Returns: Network packet tagged
 */
struct net_pkt *dsa_tag_xmit(struct net_if *iface, struct net_pkt *pkt);

/** @endcond */

/**
 * @}
 */

#endif /* ZEPHYR_INCLUDE_NET_DSA_TAG_H_ */

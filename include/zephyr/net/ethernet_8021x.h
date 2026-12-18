/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Basalte bv
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief IEEE 802.1X supplicant for Ethernet interfaces
 */

#ifndef ZEPHYR_INCLUDE_NET_ETHERNET_8021X_H_
#define ZEPHYR_INCLUDE_NET_ETHERNET_8021X_H_

/**
 * @brief IEEE 802.1X supplicant
 * @defgroup ethernet_8021x IEEE 802.1X supplicant
 * @since 4.6
 * @version 0.1.0
 * @ingroup ethernet
 * @{
 */

#include <stdbool.h>

#include <zephyr/kernel.h>
#include <zephyr/net/eap_peer.h>
#include <zephyr/net/net_if.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/clock.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Configuration of the supplicant of an interface. */
struct net_eth_8021x_config {
	/** Identity and credentials the supplicant authenticates with. */
	struct net_eap_peer_config eap;
	/**
	 * Authorize the port when there is no authenticator on the link, or when the
	 * authenticator does not authenticate on the port.
	 */
	bool allow_unauthenticated;
};

/** State of the supplicant of an interface. */
enum net_eth_8021x_state {
	/** The interface has no carrier. */
	NET_ETH_8021X_DISCONNECTED,
	/** Looking for an authenticator. */
	NET_ETH_8021X_CONNECTING,
	/** An authentication is in progress. */
	NET_ETH_8021X_AUTHENTICATING,
	/** The authentication succeeded, or the port is authorized without one. */
	NET_ETH_8021X_AUTHENTICATED,
	/** The authentication failed, the supplicant waits before it tries again. */
	NET_ETH_8021X_HELD,
	/** Logged off, the port stays closed until the supplicant is logged on again. */
	NET_ETH_8021X_LOGOFF,
};

/** Status of the supplicant of an interface. */
struct net_eth_8021x_status {
	/** State of the supplicant. */
	enum net_eth_8021x_state state;
	/** Whether the port is authorized, that is, the interface is not kept dormant. */
	bool authorized;
	/** Whether an authenticator took part in authorizing the port. */
	bool authenticated;
};

/**
 * @brief Enable the IEEE 802.1X supplicant on an Ethernet interface.
 *
 * The interface is kept dormant until the port is authorized. The supplicant starts when
 * the interface has carrier and starts over each time the carrier returns. While it is
 * enabled, the dormant state of the interface is under its control.
 *
 * @kconfig_dep{CONFIG_NET_ETHERNET_8021X}
 *
 * @param iface Ethernet network interface.
 * @param cfg Configuration. It must stay valid until the supplicant is disabled.
 *
 * @retval 0 The supplicant is enabled.
 * @retval -EINVAL Invalid argument, or @p iface is not an Ethernet interface.
 * @retval -ENOTSUP The driver of the interface does not use the Ethernet L2.
 * @retval -EALREADY The supplicant is already enabled on the interface.
 * @retval -errno The PAE group address could not be added to the receive filter.
 */
int net_eth_8021x_enable(struct net_if *iface, const struct net_eth_8021x_config *cfg);

/**
 * @brief Disable the IEEE 802.1X supplicant on an Ethernet interface.
 *
 * The interface is not kept dormant any longer, as on a port that needs no authentication.
 * Nothing is sent: an authenticator that authorized the port keeps it authorized until it
 * authenticates the port again or the carrier is lost. Use net_eth_8021x_logoff() to end the
 * use of the port.
 *
 * @kconfig_dep{CONFIG_NET_ETHERNET_8021X}
 *
 * @param iface Ethernet network interface.
 *
 * @retval 0 The supplicant is disabled.
 * @retval -ENOENT The supplicant is not enabled on the interface.
 */
int net_eth_8021x_disable(struct net_if *iface);

/**
 * @brief Log the IEEE 802.1X supplicant of an Ethernet interface off.
 *
 * Sends an EAPOL-Logoff and closes the port: the interface is dormant until
 * net_eth_8021x_logon() is called. The supplicant stays logged off when the carrier is lost
 * and returns.
 *
 * @kconfig_dep{CONFIG_NET_ETHERNET_8021X}
 *
 * @param iface Ethernet network interface.
 *
 * @retval 0 The supplicant is logged off.
 * @retval -ENOENT The supplicant is not enabled on the interface.
 * @retval -EALREADY The supplicant is logged off already.
 */
int net_eth_8021x_logoff(struct net_if *iface);

/**
 * @brief Log the IEEE 802.1X supplicant of an Ethernet interface on again.
 *
 * The supplicant starts to authenticate as it does when it is enabled.
 *
 * @kconfig_dep{CONFIG_NET_ETHERNET_8021X}
 *
 * @param iface Ethernet network interface.
 *
 * @retval 0 The supplicant is logged on.
 * @retval -ENOENT The supplicant is not enabled on the interface.
 * @retval -EALREADY The supplicant is not logged off.
 */
int net_eth_8021x_logon(struct net_if *iface);

/**
 * @brief Get the status of the IEEE 802.1X supplicant of an Ethernet interface.
 *
 * @kconfig_dep{CONFIG_NET_ETHERNET_8021X}
 *
 * @param iface Ethernet network interface.
 * @param status Filled with the status.
 *
 * @retval 0 The status was filled in.
 * @retval -EINVAL Invalid argument.
 * @retval -ENOENT The supplicant is not enabled on the interface.
 */
int net_eth_8021x_status_get(struct net_if *iface, struct net_eth_8021x_status *status);

/** @cond INTERNAL_HIDDEN */

struct net_pkt;

/** State of the supplicant of an Ethernet interface, kept in its L2 context. */
struct net_eth_8021x_port {
	/** Interface of the port. */
	struct net_if *iface;
	/** Configuration of the supplicant, NULL while it is disabled. */
	const struct net_eth_8021x_config *cfg;
	/** EAP peer of the port. */
	struct net_eap_peer eap;
	/** Last response, kept here while the response buffer serves another port. */
	struct net_pkt *resp_saved;
	/** Timer of the supplicant state machine. */
	struct k_work_delayable timer;
	/** Work that follows the carrier of the interface. */
	struct k_work carrier_work;
	/** Time at which @ref timer is due. */
	k_timepoint_t deadline;
	/** State of the supplicant. */
	enum net_eth_8021x_state state;
	/** EAPOL-Start frames sent since the supplicant started to look for an authenticator. */
	uint8_t start_count;
	/** Whether the port is authorized. */
	bool authorized;
	/** Whether an authenticator took part in authorizing the port. */
	bool authenticated;
	/** Whether an authenticator sent a request or a Failure since the carrier came up. */
	bool authenticator_seen;
	/** Whether the supplicant was logged off, and not logged on since. */
	bool user_logoff;
	/**
	 * What the paths that take no lock go by: whether a supplicant is enabled, whether
	 * the port is closed, and whether the carrier was lost and the supplicant has not
	 * followed yet.
	 */
	atomic_t flags;
	/** Received EAPOL frames the supplicant has not processed yet. */
	atomic_t rx_queued;
};

/**
 * @brief Initialize the supplicant state of an Ethernet interface.
 *
 * @param iface Ethernet network interface.
 */
void net_eth_8021x_init(struct net_if *iface);

/**
 * @brief Tell the supplicant that the carrier of an Ethernet interface changed.
 *
 * @param iface Ethernet network interface.
 */
void net_eth_8021x_carrier_changed(struct net_if *iface);

/**
 * @brief Tell the supplicant that an Ethernet interface lost its carrier.
 *
 * Closes the port at once, as the next link has to be authorized anew. Callable from any
 * context, and for every loss, also one that is over before the Ethernet L2 gets to it.
 *
 * @param iface Ethernet network interface.
 */
void net_eth_8021x_carrier_lost(struct net_if *iface);

/**
 * @brief Tell whether a frame received or to be sent on an interface is to be dropped.
 *
 * @param iface Network interface.
 * @param pkt Packet with the frame, starting at its Ethernet header.
 *
 * @return true when a supplicant is enabled on the interface, its port is not authorized
 *         and the frame is not an EAPOL frame.
 */
#if defined(CONFIG_NET_ETHERNET_8021X)
bool net_eth_8021x_frame_blocked(struct net_if *iface, struct net_pkt *pkt);
#else
static inline bool net_eth_8021x_frame_blocked(struct net_if *iface, struct net_pkt *pkt)
{
	ARG_UNUSED(iface);
	ARG_UNUSED(pkt);

	return false;
}
#endif

/** @endcond */

#ifdef __cplusplus
}
#endif

/**
 * @}
 */

#endif /* ZEPHYR_INCLUDE_NET_ETHERNET_8021X_H_ */

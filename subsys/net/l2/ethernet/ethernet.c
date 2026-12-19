/*
 * Copyright (c) 2016-2018 Intel Corporation.
 * SPDX-FileCopyrightText: Copyright 2025 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(net_ethernet, CONFIG_NET_L2_ETHERNET_LOG_LEVEL);

#include <zephyr/net/net_core.h>
#include <zephyr/net/net_l2.h>
#include <zephyr/net/net_log.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/ethernet_mgmt.h>
#include <zephyr/net/ethernet_bridge.h>
#include <zephyr/net/ethernet_8021x.h>
#if defined(CONFIG_NET_DSA)
#include <zephyr/net/dsa_core.h>
#endif
#include <zephyr/random/random.h>

#if defined(CONFIG_NET_LLDP)
#include <zephyr/net/lldp.h>
#endif

#include <zephyr/internal/syscall_handler.h>

#include "arp.h"
#include "bridge/bridge_internal.h"
#include "eth_stats.h"
#include "net_private.h"
#include "ipv6.h"
#include "ipv4.h"

#define NET_BUF_TIMEOUT K_MSEC(100)

static const struct net_eth_addr multicast_eth_addr __unused = {
	{ 0x33, 0x33, 0x00, 0x00, 0x00, 0x00 } };

static const struct net_eth_addr broadcast_eth_addr = {
	{ 0xff, 0xff, 0xff, 0xff, 0xff, 0xff } };

const struct net_eth_addr *net_eth_broadcast_addr(void)
{
	return &broadcast_eth_addr;
}

void net_eth_ipv4_mcast_to_mac_addr(const struct net_in_addr *ipv4_addr,
				    struct net_eth_addr *mac_addr)
{
	/* RFC 1112 6.4. Extensions to an Ethernet Local Network Module
	 * "An IP host group address is mapped to an Ethernet multicast
	 * address by placing the low-order 23-bits of the IP address into
	 * the low-order 23 bits of the Ethernet multicast address
	 * 01-00-5E-00-00-00 (hex)."
	 */
	mac_addr->addr[0] = 0x01;
	mac_addr->addr[1] = 0x00;
	mac_addr->addr[2] = 0x5e;
	mac_addr->addr[3] = ipv4_addr->s4_addr[1];
	mac_addr->addr[4] = ipv4_addr->s4_addr[2];
	mac_addr->addr[5] = ipv4_addr->s4_addr[3];

	mac_addr->addr[3] &= 0x7f;
}

void net_eth_ipv6_mcast_to_mac_addr(const struct net_in6_addr *ipv6_addr,
				    struct net_eth_addr *mac_addr)
{
	/* RFC 2464 7. Address Mapping -- Multicast
	 * "An IPv6 packet with a multicast destination address DST,
	 * consisting of the sixteen octets DST[1] through DST[16],
	 * is transmitted to the Ethernet multicast address whose
	 * first two octets are the value 3333 hexadecimal and whose
	 * last four octets are the last four octets of DST."
	 */
	mac_addr->addr[0] = mac_addr->addr[1] = 0x33;
	memcpy(mac_addr->addr + 2, &ipv6_addr->s6_addr[12], 4);
}

#define print_ll_addrs(pkt, type, len, src, dst)			   \
	if (CONFIG_NET_L2_ETHERNET_LOG_LEVEL >= LOG_LEVEL_DBG) {	   \
		char out[sizeof("xx:xx:xx:xx:xx:xx")];			   \
									   \
		snprintk(out, sizeof(out), "%s",			   \
			 net_sprint_ll_addr((src)->addr,		   \
					    sizeof(struct net_eth_addr))); \
									   \
		NET_DBG("iface %d (%p) src %s dst %s type 0x%x len %zu",   \
			net_if_get_by_iface(net_pkt_iface(pkt)),	   \
			net_pkt_iface(pkt), out,			   \
			net_sprint_ll_addr((dst)->addr,			   \
					    sizeof(struct net_eth_addr)),  \
			type, (size_t)len);				   \
	}

#ifdef CONFIG_NET_VLAN
#define print_vlan_ll_addrs(pkt, type, tci, len, src, dst, tagstrip)       \
	if (CONFIG_NET_L2_ETHERNET_LOG_LEVEL >= LOG_LEVEL_DBG) {	   \
		char out[sizeof("xx:xx:xx:xx:xx:xx")];			   \
									   \
		snprintk(out, sizeof(out), "%s",			   \
			 net_sprint_ll_addr((src)->addr,		   \
					    sizeof(struct net_eth_addr))); \
									   \
		NET_DBG("iface %d (%p) src %s dst %s type 0x%x "	   \
			"tag %d %spri %d len %zu",			   \
			net_if_get_by_iface(net_pkt_iface(pkt)),	   \
			net_pkt_iface(pkt), out,			   \
			net_sprint_ll_addr((dst)->addr,			   \
				   sizeof(struct net_eth_addr)),	   \
			type, net_eth_vlan_get_vid(tci),		   \
			tagstrip ? "(stripped) " : "",			   \
			net_eth_vlan_get_pcp(tci), (size_t)len);	   \
	}
#else
#define print_vlan_ll_addrs(...)
#endif /* CONFIG_NET_VLAN */

static inline void ethernet_update_length(struct net_if *iface,
					  struct net_pkt *pkt)
{
	uint16_t len;
#ifdef CONFIG_NET_VLAN
	const uint16_t min_len =
		NET_ETH_MINIMAL_FRAME_SIZE - (net_pkt_vlan_tag(pkt) != NET_VLAN_TAG_UNSPEC
						      ? sizeof(struct net_eth_vlan_hdr)
						      : sizeof(struct net_eth_hdr));
#else
	const uint16_t min_len = NET_ETH_MINIMAL_FRAME_SIZE - sizeof(struct net_eth_hdr);
#endif

	/* Let's check IP payload's length. If it's smaller than 46 bytes,
	 * i.e. smaller than minimal Ethernet frame size minus ethernet
	 * header size,then Ethernet has padded so it fits in the minimal
	 * frame size of 60 bytes. In that case, we need to get rid of it.
	 */

	if (net_pkt_family(pkt) == NET_AF_INET) {
		len = net_ntohs(NET_IPV4_HDR(pkt)->len);
	} else if (net_pkt_family(pkt) == NET_AF_INET6) {
		len = net_ntohs(NET_IPV6_HDR(pkt)->len) + NET_IPV6H_LEN;
	} else {
		return;
	}

	if (len < min_len) {
		struct net_buf *frag;

		for (frag = pkt->frags; frag; frag = frag->frags) {
			if (frag->len < len) {
				len -= frag->len;
			} else {
				frag->len = len;
				len = 0U;
			}
		}
	}
}

static void ethernet_update_rx_stats(struct net_if *iface __maybe_unused,
				     size_t length __maybe_unused,
				     bool dst_broadcast __maybe_unused,
				     bool dst_eth_multicast __maybe_unused)
{
#if defined(CONFIG_NET_STATISTICS_ETHERNET)
	struct net_stats_eth *stats = eth_stats_get_common(iface);

	if (stats == NULL) {
		return;
	}

	stats->bytes.received += length;
	stats->pkts.rx++;

	if (dst_broadcast) {
		stats->broadcast.rx++;
	} else if (dst_eth_multicast) {
		stats->multicast.rx++;
	} else {
		/* Unicast frame */
	}
#endif /* CONFIG_NET_STATISTICS_ETHERNET */
}

static inline bool eth_is_vlan_tag_stripped(struct net_if *iface)
{
	return (net_eth_get_hw_capabilities(iface) & ETHERNET_HW_VLAN_TAG_STRIP);
}

/* A priority-tagged frame carries the null VLAN ID (VID 0): its tag holds only
 * priority information and no VLAN identifier (IEEE 802.1Q, Table 9-2), so
 * the frame belongs to the interface itself. It is received and sent even
 * when no VLAN is enabled on that interface.
 */
static bool eth_is_priority_tagged(struct net_pkt *pkt)
{
	struct net_eth_vlan_hdr *hdr_vlan = (struct net_eth_vlan_hdr *)NET_ETH_HDR(pkt);

	if (pkt->buffer->len < sizeof(struct net_eth_vlan_hdr)) {
		return false;
	}

	return net_eth_vlan_get_vid(net_ntohs(hdr_vlan->vlan.tci)) == NET_VLAN_TAG_PRIORITY;
}

#if defined(CONFIG_NET_IPV4) || defined(CONFIG_NET_IPV6)
/* Drop packet if it has broadcast destination MAC address but the IP
 * address is not multicast or broadcast address. See RFC 1122 ch 3.3.6
 *
 * This runs after the Ethernet header has been pulled off the packet, so the
 * destination MAC address is read from the link address stored in the packet
 * and the IPv4 header is fetched through the cursor.
 */
static enum net_verdict ethernet_check_ipv4_bcast_addr(struct net_pkt *pkt)
{
	NET_PKT_DATA_ACCESS_CONTIGUOUS_DEFINE(ipv4_access, struct net_ipv4_hdr);
	struct net_linkaddr *lladdr = net_pkt_lladdr_dst(pkt);
	enum net_verdict verdict = NET_OK;
	struct net_pkt_cursor cur;
	struct net_ipv4_hdr *hdr;

	if (IS_ENABLED(CONFIG_NET_L2_ETHERNET_ACCEPT_MISMATCH_L3_L2_ADDR)) {
		return NET_OK;
	}

	if (lladdr->len != sizeof(struct net_eth_addr) ||
	    !net_eth_is_addr_broadcast((struct net_eth_addr *)lladdr->addr)) {
		return NET_OK;
	}

	net_pkt_cursor_backup(pkt, &cur);
	net_pkt_cursor_init(pkt);

	hdr = (struct net_ipv4_hdr *)net_pkt_get_data(pkt, &ipv4_access);
	if (hdr == NULL ||
	    !(net_ipv4_is_addr_mcast_raw(hdr->dst) ||
	      net_ipv4_is_addr_bcast_raw(net_pkt_iface(pkt), hdr->dst))) {
		verdict = NET_DROP;
	}

	net_pkt_cursor_restore(pkt, &cur);

	return verdict;
}
#endif

#if defined(NET_ETH_MCAST_FILTER_SUPPORTED)
BUILD_ASSERT(NET_ETH_MCAST_FILTER_COUNT > 0,
	     "No room for the L2 multicast addresses, increase "
	     "CONFIG_NET_L2_ETHERNET_MCAST_FILTER_COUNT");

/* Program the multicast address to the receive filter of the device. */
static int ethernet_mcast_filter_set(struct net_if *iface,
				     const struct net_eth_addr *mac_addr,
				     bool is_joined)
{
	struct ethernet_config cfg = {
		.filter = {
			.set = is_joined,
			.type = ETHERNET_FILTER_TYPE_DST_MAC_ADDRESS,
		},
	};
	const struct device *dev = net_if_get_device(iface);
	const struct ethernet_driver_api *api;

	NET_ASSERT(dev != NULL);

	api = dev->api;

	/* Make sure we're an ethernet device */
	if (net_if_l2(iface) != &NET_L2_GET_NAME(ETHERNET)) {
		return -ENOTSUP;
	}

	if (!(net_eth_get_hw_capabilities(iface) & ETHERNET_HW_FILTERING)) {
		return -ENOTSUP;
	}

	if (api->set_config == NULL) {
		return -ENOTSUP;
	}

	memcpy(&cfg.filter.mac_address, mac_addr, sizeof(cfg.filter.mac_address));

	return api->set_config(dev, iface, ETHERNET_CONFIG_TYPE_FILTER, &cfg);
}

/* Protects the L2 multicast addresses of every interface. The interface lock
 * is not used for this, as the addresses of a VLAN interface belong to the
 * Ethernet interface it is attached to, and the lock of that interface would
 * have to be taken with the lock of the VLAN interface held.
 */
static K_MUTEX_DEFINE(mcast_lock);

/* Serializes the changes to the L2 multicast addresses, from the address that
 * is tracked to the device that is told about it, so that a device hears of
 * the first user of a group and of the last one in that order. This matters
 * all the more for a port of a bridge, whose device listens for two.
 *
 * It is taken before mcast_lock, which is released again before a device is
 * told: a driver may take a lock of its own there, and may read the addresses
 * back with that lock held, which only takes mcast_lock. The addresses do not
 * change while this lock is held, so its holder reads them without mcast_lock.
 */
static K_MUTEX_DEFINE(mcast_update_lock);

/* A VLAN interface has no receive filter of its own, the groups belong to
 * the Ethernet interface it is attached to.
 */
static struct net_if *ethernet_mcast_iface(struct net_if *iface)
{
	if (IS_ENABLED(CONFIG_NET_VLAN) && net_eth_is_vlan_interface(iface)) {
		return net_eth_get_vlan_main(iface);
	}

	return iface;
}

/* Return the L2 multicast addresses that are tracked for the interface, an
 * array of NET_ETH_MCAST_FILTER_COUNT, or NULL if they are not tracked. A
 * bridge interface has no device of its own: its addresses are kept by the
 * bridge, and its ports listen for it.
 */
static struct net_eth_mcast_addr *ethernet_mcast_addrs(struct net_if *iface)
{
	struct ethernet_context *ctx;

	if (IS_ENABLED(CONFIG_NET_ETHERNET_BRIDGE) && net_eth_is_bridge(iface)) {
		return eth_bridge_mcast_addrs(iface);
	}

	if (net_if_l2(iface) != &NET_L2_GET_NAME(ETHERNET)) {
		return NULL;
	}

	ctx = net_if_l2_data(iface);

	return ctx->mcast_addrs;
}

static struct net_eth_mcast_addr *ethernet_mcast_addr_find(struct net_eth_mcast_addr *addrs,
							    const struct net_eth_addr *addr)
{
	for (size_t i = 0; i < NET_ETH_MCAST_FILTER_COUNT; i++) {
		if (addrs[i].is_used && memcmp(&addrs[i].addr, addr, sizeof(*addr)) == 0) {
			return &addrs[i];
		}
	}

	return NULL;
}

/* Return the bridge interface that the Ethernet interface is a port of, as
 * far as its multicast addresses go, NULL if it is none.
 */
static struct net_if *ethernet_mcast_bridge(struct net_if *iface)
{
#if defined(CONFIG_NET_ETHERNET_BRIDGE)
	if (net_if_l2(iface) == &NET_L2_GET_NAME(ETHERNET)) {
		struct ethernet_context *ctx = net_if_l2_data(iface);

		return ctx->mcast_bridge;
	}
#else
	ARG_UNUSED(iface);
#endif

	return NULL;
}

/* The device of a port listens to the groups of the port and to those of its
 * bridge interface. Tell it about a group of the bridge interface, unless the
 * port listens to that group for itself. Called with the update lock held.
 *
 * A device that refuses the group does not keep the bridge interface from
 * joining it: the group is tracked, and the other ports listen to it.
 */
static void ethernet_mcast_bridge_port_set(struct net_if *port, const struct net_eth_addr *addr,
					   bool is_joined)
{
	int ret;

	if (ethernet_mcast_addr_find(ethernet_mcast_addrs(port), addr) != NULL) {
		return;
	}

	ret = ethernet_mcast_filter_set(port, addr, is_joined);
	if (ret < 0 && ret != -ENOTSUP) {
		NET_WARN("iface %d (%p) address %s of its bridge not %s (%d)",
			 net_if_get_by_iface(port), port,
			 net_sprint_ll_addr(addr->addr, sizeof(*addr)),
			 is_joined ? "joined" : "left", ret);
	}
}

/* A group was joined by its first user on the interface, or left by its last
 * one: tell the devices that listen for the interface. That is each port of a
 * bridge interface, and the device of an Ethernet interface, unless that is a
 * port of a bridge whose interface listens to the group. Called with the
 * update lock held.
 */
static int ethernet_mcast_device_set(struct net_if *iface, const struct net_eth_addr *addr,
				     bool is_joined)
{
	struct net_if *bridge = ethernet_mcast_bridge(iface);

	if (IS_ENABLED(CONFIG_NET_ETHERNET_BRIDGE) && net_eth_is_bridge(iface)) {
		STRUCT_SECTION_FOREACH(net_if, port) {
			if (ethernet_mcast_bridge(port) == iface) {
				ethernet_mcast_bridge_port_set(port, addr, is_joined);
			}
		}

		return 0;
	}

	if (bridge != NULL &&
	    ethernet_mcast_addr_find(ethernet_mcast_addrs(bridge), addr) != NULL) {
		return 0;
	}

	return ethernet_mcast_filter_set(iface, addr, is_joined);
}

#if defined(CONFIG_NET_ETHERNET_BRIDGE)
void net_eth_mcast_bridge_port_update(struct net_if *br, struct net_if *port, bool add)
{
	struct net_eth_mcast_addr *addrs = ethernet_mcast_addrs(br);
	struct ethernet_context *ctx = net_if_l2_data(port);

	k_mutex_lock(&mcast_update_lock, K_FOREVER);

	k_mutex_lock(&mcast_lock, K_FOREVER);
	ctx->mcast_bridge = add ? br : NULL;
	k_mutex_unlock(&mcast_lock);

	for (size_t i = 0; i < NET_ETH_MCAST_FILTER_COUNT; i++) {
		if (addrs[i].is_used) {
			ethernet_mcast_bridge_port_set(port, &addrs[i].addr, add);
		}
	}

	k_mutex_unlock(&mcast_update_lock);
}
#endif /* CONFIG_NET_ETHERNET_BRIDGE */

int net_eth_mcast_addr_add(struct net_if *iface, const struct net_eth_addr *addr)
{
	struct net_eth_mcast_addr *maddr, *free_slot = NULL;
	struct net_eth_mcast_addr *addrs;
	bool program = false;
	int ret = 0;

	if (iface == NULL || addr == NULL) {
		return -EINVAL;
	}

	iface = ethernet_mcast_iface(iface);
	if (iface == NULL) {
		return -ENOTSUP;
	}

	addrs = ethernet_mcast_addrs(iface);
	if (addrs == NULL) {
		return -ENOTSUP;
	}

	k_mutex_lock(&mcast_update_lock, K_FOREVER);
	k_mutex_lock(&mcast_lock, K_FOREVER);

	maddr = ethernet_mcast_addr_find(addrs, addr);
	if (maddr != NULL) {
		atomic_inc(&maddr->atomic_ref);

		NET_DBG("iface %d (%p) address %s already joined (ref %ld)",
			net_if_get_by_iface(iface), iface,
			net_sprint_ll_addr(addr->addr, sizeof(*addr)),
			atomic_get(&maddr->atomic_ref));
		goto out;
	}

	for (size_t i = 0; i < NET_ETH_MCAST_FILTER_COUNT; i++) {
		if (!addrs[i].is_used) {
			free_slot = &addrs[i];
			break;
		}
	}

	if (free_slot == NULL) {
		/* The address cannot be tracked, so it is not given to the
		 * device either. Programming it without tracking it would
		 * break the drivers that reprogram their whole filter from
		 * net_eth_mcast_addr_foreach(), and the group would be lost
		 * anyway as soon as another user of the same address leaves.
		 */
		NET_ERR("iface %d (%p) out of L2 multicast addresses (%d), "
			"address %s not joined. Increase "
			"CONFIG_NET_L2_ETHERNET_MCAST_FILTER_COUNT.",
			net_if_get_by_iface(iface), iface,
			NET_ETH_MCAST_FILTER_COUNT,
			net_sprint_ll_addr(addr->addr, sizeof(*addr)));

		ret = -ENOMEM;
		goto out;
	}

	free_slot->is_used = true;
	free_slot->addr = *addr;
	atomic_set(&free_slot->atomic_ref, 1);
	program = true;

	NET_DBG("iface %d (%p) address %s joined", net_if_get_by_iface(iface),
		iface, net_sprint_ll_addr(addr->addr, sizeof(*addr)));

out:
	k_mutex_unlock(&mcast_lock);

	/* The device is told about the group only when it is joined by the
	 * first user, and the filter is programmed with mcast_lock released as
	 * the driver may block and may want to read the addresses back.
	 *
	 * A controller that has no receive filter passes the group up anyway,
	 * so -ENOTSUP means that there was nothing to program and not that
	 * the group was not joined. The address is tracked in either case,
	 * which keeps net_eth_mcast_addr_foreach() telling the truth if the
	 * device later reprograms its filter from it.
	 */
	if (program) {
		ret = ethernet_mcast_device_set(iface, addr, true);
		if (ret == -ENOTSUP) {
			ret = 0;
		}

		if (ret < 0) {
			(void)net_eth_mcast_addr_rm(iface, addr);
		}
	}

	k_mutex_unlock(&mcast_update_lock);

	return ret;
}

int net_eth_mcast_addr_rm(struct net_if *iface, const struct net_eth_addr *addr)
{
	struct net_eth_mcast_addr *maddr;
	struct net_eth_mcast_addr *addrs;
	bool program = false;
	int ret = 0;

	if (iface == NULL || addr == NULL) {
		return -EINVAL;
	}

	iface = ethernet_mcast_iface(iface);
	if (iface == NULL) {
		return -ENOTSUP;
	}

	addrs = ethernet_mcast_addrs(iface);
	if (addrs == NULL) {
		return -ENOTSUP;
	}

	k_mutex_lock(&mcast_update_lock, K_FOREVER);
	k_mutex_lock(&mcast_lock, K_FOREVER);

	maddr = ethernet_mcast_addr_find(addrs, addr);
	if (maddr == NULL) {
		/* The group was never joined, so the device was never told
		 * about it either and there is nothing to unset.
		 */
		ret = -ENOENT;
		goto out;
	}

	if (atomic_dec(&maddr->atomic_ref) > 1) {
		NET_DBG("iface %d (%p) address %s still in use (ref %ld)",
			net_if_get_by_iface(iface), iface,
			net_sprint_ll_addr(addr->addr, sizeof(*addr)),
			atomic_get(&maddr->atomic_ref));
		goto out;
	}

	maddr->is_used = false;
	program = true;

	NET_DBG("iface %d (%p) address %s left", net_if_get_by_iface(iface),
		iface, net_sprint_ll_addr(addr->addr, sizeof(*addr)));

out:
	k_mutex_unlock(&mcast_lock);

	/* Like when joining, a device that cannot filter has nothing to unset
	 * and that is not a failure to leave the group.
	 */
	if (program) {
		ret = ethernet_mcast_device_set(iface, addr, false);
		if (ret == -ENOTSUP) {
			ret = 0;
		}
	}

	k_mutex_unlock(&mcast_update_lock);

	return ret;
}

void net_eth_mcast_addr_foreach(struct net_if *iface,
				net_eth_mcast_addr_cb_t cb, void *user_data)
{
	struct net_eth_mcast_addr *addrs, *bridge_addrs = NULL;
	struct net_if *bridge;

	if (iface == NULL || cb == NULL) {
		return;
	}

	iface = ethernet_mcast_iface(iface);
	if (iface == NULL) {
		return;
	}

	addrs = ethernet_mcast_addrs(iface);
	if (addrs == NULL) {
		return;
	}

	k_mutex_lock(&mcast_lock, K_FOREVER);

	for (size_t i = 0; i < NET_ETH_MCAST_FILTER_COUNT; i++) {
		if (addrs[i].is_used) {
			cb(iface, &addrs[i], user_data);
		}
	}

	/* A port of a bridge listens to the groups of the bridge interface too */
	bridge = ethernet_mcast_bridge(iface);
	if (bridge != NULL) {
		bridge_addrs = ethernet_mcast_addrs(bridge);
	}

	for (size_t i = 0; bridge_addrs != NULL && i < NET_ETH_MCAST_FILTER_COUNT; i++) {
		if (bridge_addrs[i].is_used &&
		    ethernet_mcast_addr_find(addrs, &bridge_addrs[i].addr) == NULL) {
			cb(iface, &bridge_addrs[i], user_data);
		}
	}

	k_mutex_unlock(&mcast_lock);
}

int net_eth_mcast_ip_addr_update(struct net_if *iface, const struct net_addr *addr, bool add)
{
	struct net_eth_addr mac_addr;

	NET_ASSERT(iface != NULL);
	NET_ASSERT(addr != NULL);

	switch (addr->family) {
#if defined(CONFIG_NET_IPV4)
	case NET_AF_INET:
		net_eth_ipv4_mcast_to_mac_addr(&addr->in_addr, &mac_addr);
		break;
#endif /* CONFIG_NET_IPV4 */
#if defined(CONFIG_NET_IPV6)
	case NET_AF_INET6:
		net_eth_ipv6_mcast_to_mac_addr(&addr->in6_addr, &mac_addr);
		break;
#endif /* CONFIG_NET_IPV6 */
	default:
		return -EINVAL;
	}

	/* Several IP multicast addresses can map to the same link layer
	 * address, so the group is tracked by the L2 to know when the device
	 * really has to start or stop listening to it.
	 */
	if (add) {
		return net_eth_mcast_addr_add(iface, &mac_addr);
	}

	return net_eth_mcast_addr_rm(iface, &mac_addr);
}
#endif /* NET_ETH_MCAST_FILTER_SUPPORTED */

static enum net_verdict ethernet_recv(struct net_if *iface,
				      struct net_pkt *pkt)
{
	struct ethernet_context *ctx = net_if_l2_data(iface);
	uint8_t hdr_len = sizeof(struct net_eth_hdr);
	size_t body_len;
	struct net_eth_hdr *hdr = NET_ETH_HDR(pkt);
	enum net_verdict verdict = NET_CONTINUE;
	bool is_vlan_pkt = false;
	bool handled = false;
	struct net_linkaddr *lladdr;
	struct net_linkaddr *mac_addr;
	uint16_t type;
	bool dst_broadcast, dst_eth_multicast, dst_iface_addr;
	struct net_if *iface_eth = iface;

	/* This expects that the Ethernet header is in the first net_buf
	 * fragment. This is a safe expectation here as it would not make
	 * any sense to split the Ethernet header to two net_buf's by the
	 * Ethernet driver.
	 */
	if (hdr == NULL || pkt->buffer->len < hdr_len) {
		goto drop;
	}

	/* Set the pointers to ll src and dst addresses */
	(void)net_linkaddr_create(net_pkt_lladdr_src(pkt), hdr->src.addr,
				  sizeof(struct net_eth_addr), NET_LINK_ETHERNET);

	(void)net_linkaddr_create(net_pkt_lladdr_dst(pkt), hdr->dst.addr,
				  sizeof(struct net_eth_addr), NET_LINK_ETHERNET);

	if (IS_ENABLED(CONFIG_NET_ETHERNET_BRIDGE) && net_eth_iface_is_bridged(ctx)) {
		verdict = eth_bridge_input_process(iface, pkt, &iface);
		if (verdict == NET_DROP) {
			goto drop;
		}
	}

	type = net_ntohs(hdr->type);

	if (IS_ENABLED(CONFIG_NET_VLAN) && type == NET_ETH_PTYPE_VLAN) {
		if ((net_eth_is_vlan_enabled(ctx, iface) || eth_is_priority_tagged(pkt)) &&
		    !eth_is_vlan_tag_stripped(iface)) {
			struct net_eth_vlan_hdr *hdr_vlan =
				(struct net_eth_vlan_hdr *)NET_ETH_HDR(pkt);
			struct net_if *vlan_iface;

			/* The frame was only checked to hold a non-tagged
			 * Ethernet header so far. Make sure the larger VLAN
			 * header is fully present before reading the tag out
			 * of it and before pulling it below.
			 */
			if (pkt->buffer->len < sizeof(struct net_eth_vlan_hdr)) {
				NET_DBG("Dropping frame, truncated VLAN header");
				goto drop;
			}

			net_pkt_set_vlan_tci(pkt, net_ntohs(hdr_vlan->vlan.tci));
			type = net_ntohs(hdr_vlan->type);
			hdr_len = sizeof(struct net_eth_vlan_hdr);
			is_vlan_pkt = true;

			/* If we receive a packet with a VLAN tag, for that we don't
			 * have a VLAN interface, drop the packet.
			 */
			vlan_iface = net_eth_get_vlan_iface(iface,
							    net_pkt_vlan_tag(pkt));
			if (vlan_iface == NULL) {
				NET_DBG("Dropping frame, no VLAN interface for tag %d",
					net_pkt_vlan_tag(pkt));
				goto drop;
			}

			net_pkt_set_iface(pkt, vlan_iface);

			if (net_if_l2(net_pkt_iface(pkt)) == NULL) {
				goto drop;
			}

			if (net_pkt_vlan_tag(pkt) != NET_VLAN_TAG_PRIORITY) {
				/* We could call VLAN interface directly but then the
				 * interface statistics would not get updated so route
				 * the call via Virtual L2 layer.
				 */
				if (net_if_l2(net_pkt_iface(pkt))->recv != NULL) {
					verdict = net_if_l2(net_pkt_iface(pkt))->recv(iface, pkt);
					if (verdict == NET_DROP) {
						goto drop;
					}
				}
			}
		}
	}

	lladdr = net_pkt_lladdr_dst(pkt);
	mac_addr = net_if_get_link_addr(iface);

	NET_ASSERT(mac_addr != NULL);

	net_pkt_set_ll_proto_type(pkt, type);
	dst_broadcast = net_eth_is_addr_broadcast((struct net_eth_addr *)lladdr->addr);
	dst_eth_multicast = net_eth_is_addr_multicast((struct net_eth_addr *)lladdr->addr);
	dst_iface_addr = net_linkaddr_cmp(mac_addr, lladdr);

	if (is_vlan_pkt) {
		print_vlan_ll_addrs(pkt, type, net_pkt_vlan_tci(pkt),
				    net_pkt_get_len(pkt),
				    net_pkt_lladdr_src(pkt),
				    net_pkt_lladdr_dst(pkt),
				    eth_is_vlan_tag_stripped(iface));
	} else {
		print_ll_addrs(pkt, type, net_pkt_get_len(pkt),
			       net_pkt_lladdr_src(pkt),
			       net_pkt_lladdr_dst(pkt));
	}

	if (!(dst_broadcast || dst_eth_multicast || dst_iface_addr)) {
		/* The ethernet frame is not for me as the link addresses
		 * are different.
		 */
		NET_DBG("Dropping frame, not for me [%s]",
			net_sprint_ll_addr(mac_addr->addr,
					   sizeof(struct net_eth_addr)));
		goto drop;
	}

	/* Get rid of the Ethernet header. */
	net_buf_pull(pkt->frags, hdr_len);

	body_len = net_pkt_get_len(pkt);

	STRUCT_SECTION_FOREACH(net_l3_register, l3) {
		if (l3->ptype != type || l3->l2 != &NET_L2_GET_NAME(ETHERNET) ||
		    l3->handler == NULL) {
			continue;
		}

		NET_DBG("Calling L3 %s handler for type 0x%04x iface %d (%p)",
			l3->name, type, net_if_get_by_iface(iface), iface);

		verdict = l3->handler(iface, type, pkt);
		if (verdict == NET_OK) {
			/* the packet was consumed by the l3-handler */
			goto out;
		} else if (verdict == NET_DROP) {
			NET_DBG("Dropping frame, packet rejected by %s", l3->name);
			goto drop;
		}

		/* NET_CONTINUE leaves the packet to the next handler of the
		 * protocol type, and to the IP stack after the last one.
		 */
		handled = true;
	}

	if (!handled) {
		if (IS_ENABLED(CONFIG_NET_ETHERNET_FORWARD_UNRECOGNISED_ETHERTYPE)) {
			net_pkt_set_family(pkt, NET_AF_UNSPEC);
		} else {
			NET_DBG("Unknown hdr type 0x%04x iface %d (%p)", type,
				net_if_get_by_iface(iface), iface);
			eth_stats_update_unknown_protocol(iface_eth);

			/* The frame is valid, there is only no handler for its
			 * type, and unknown_protocol counts it. Consume it here,
			 * as NET_DROP would also count it as a processing error.
			 */
			net_pkt_unref(pkt);
			return NET_OK;
		}
	}

	if (type != NET_ETH_PTYPE_EAPOL) {
		ethernet_update_length(iface, pkt);
	}

out:
	ethernet_update_rx_stats(iface_eth, body_len + hdr_len, dst_broadcast, dst_eth_multicast);
	return verdict;
drop:
	eth_stats_update_errors_rx(iface_eth);
	return NET_DROP;
}

#if defined(CONFIG_NET_IPV4) || defined(CONFIG_NET_IPV6)
static enum net_verdict ethernet_ip_recv(struct net_if *iface,
					 uint16_t ptype,
					 struct net_pkt *pkt)
{
	ARG_UNUSED(iface);

	if (ptype == NET_ETH_PTYPE_IP) {
		if (ethernet_check_ipv4_bcast_addr(pkt) == NET_DROP) {
			return NET_DROP;
		}

		net_pkt_set_family(pkt, NET_AF_INET);
	} else if (ptype == NET_ETH_PTYPE_IPV6) {
		net_pkt_set_family(pkt, NET_AF_INET6);
	} else {
		return NET_DROP;
	}

	return NET_CONTINUE;
}
#endif /* CONFIG_NET_IPV4 || CONFIG_NET_IPV6 */

#ifdef CONFIG_NET_IPV4
ETH_NET_L3_REGISTER(IPv4, NET_ETH_PTYPE_IP, ethernet_ip_recv);
#endif

#if defined(CONFIG_NET_IPV6)
ETH_NET_L3_REGISTER(IPv6, NET_ETH_PTYPE_IPV6, ethernet_ip_recv);
#endif /* CONFIG_NET_IPV6 */

#if defined(CONFIG_NET_IPV4)
static inline bool ethernet_ipv4_dst_is_broadcast_or_mcast(struct net_pkt *pkt)
{
	if (net_ipv4_is_addr_bcast_raw(net_pkt_iface(pkt),
				       NET_IPV4_HDR(pkt)->dst) ||
	    net_ipv4_is_addr_mcast_raw(NET_IPV4_HDR(pkt)->dst)) {
		return true;
	}

	return false;
}

static bool ethernet_fill_in_dst_on_ipv4_mcast(struct net_pkt *pkt,
					       struct net_eth_addr *dst)
{
	if (net_pkt_family(pkt) == NET_AF_INET &&
	    net_ipv4_is_addr_mcast_raw(NET_IPV4_HDR(pkt)->dst)) {
		/* Multicast address */
		net_eth_ipv4_mcast_to_mac_addr(
			(struct net_in_addr *)NET_IPV4_HDR(pkt)->dst, dst);

		return true;
	}

	return false;
}

static int ethernet_ll_prepare_on_ipv4(struct net_if *iface,
				       struct net_pkt *pkt,
				       struct net_pkt **out)
{
	struct ethernet_context *ctx = net_if_l2_data(iface);
	__maybe_unused const struct net_in_addr *request_ip = net_pkt_ipv4_ll_resolve_addr(pkt);

	if (IS_ENABLED(CONFIG_NET_VLAN) &&
	    net_pkt_vlan_tag(pkt) != NET_VLAN_TAG_UNSPEC &&
	    net_eth_is_vlan_enabled(ctx, net_pkt_iface(pkt))) {
		iface = net_eth_get_vlan_iface(iface,
					       net_pkt_vlan_tag(pkt));
		net_pkt_set_iface(pkt, iface);
	}

	if (net_pkt_lladdr_dst(pkt)->len > 0U) {
		return NET_ARP_COMPLETE;
	}

	if (ethernet_ipv4_dst_is_broadcast_or_mcast(pkt)) {
		return NET_ARP_COMPLETE;
	}

	if (IS_ENABLED(CONFIG_NET_ARP)) {
		struct net_in_addr addr;

		if (request_ip == NULL) {
			net_ipv4_addr_copy_raw((uint8_t *)&addr, NET_IPV4_HDR(pkt)->dst);
			request_ip = &addr;
		}

		return net_arp_prepare(pkt, (struct net_in_addr *)request_ip, NULL, out);
	}

	return NET_ARP_COMPLETE;
}
#else
#define ethernet_ipv4_dst_is_broadcast_or_mcast(...) false
#define ethernet_fill_in_dst_on_ipv4_mcast(...) false
#define ethernet_ll_prepare_on_ipv4(...) NET_ARP_COMPLETE
#endif /* CONFIG_NET_IPV4 */

#ifdef CONFIG_NET_IPV6
static bool ethernet_fill_in_dst_on_ipv6_mcast(struct net_pkt *pkt,
					       struct net_eth_addr *dst)
{
	if (net_pkt_family(pkt) == NET_AF_INET6 &&
	    net_ipv6_is_addr_mcast_raw(NET_IPV6_HDR(pkt)->dst)) {
		memcpy(dst, (uint8_t *)multicast_eth_addr.addr,
		       sizeof(struct net_eth_addr) - 4);
		memcpy((uint8_t *)dst + 2,
		       NET_IPV6_HDR(pkt)->dst + 12,
		       sizeof(struct net_eth_addr) - 2);

		return true;
	}

	return false;
}
#else
#define ethernet_fill_in_dst_on_ipv6_mcast(...) false
#endif /* CONFIG_NET_IPV6 */

static inline size_t get_reserve_ll_header_size(bool is_vlan)
{
	if (!IS_ENABLED(CONFIG_NET_L2_ETHERNET_RESERVE_HEADER)) {
		return 0U;
	}

	return is_vlan ? sizeof(struct net_eth_vlan_hdr) : sizeof(struct net_eth_hdr);
}

static struct net_buf *ethernet_fill_header(struct ethernet_context *ctx,
					    struct net_if *iface,
					    struct net_pkt *pkt,
					    uint32_t ptype)
{
	struct net_buf *hdr_frag;
	size_t reserve_ll_header;
	size_t hdr_len;
	bool is_vlan;

	is_vlan = IS_ENABLED(CONFIG_NET_VLAN) && (net_pkt_vlan_tag(pkt) != NET_VLAN_TAG_UNSPEC) &&
		  (net_eth_is_vlan_enabled(ctx, iface) ||
		   (net_pkt_vlan_tag(pkt) == NET_VLAN_TAG_PRIORITY));

	reserve_ll_header = get_reserve_ll_header_size(is_vlan);
	if ((reserve_ll_header > 0) && (reserve_ll_header <= net_buf_headroom(pkt->buffer))) {
		hdr_len = reserve_ll_header;
		hdr_frag = pkt->buffer;
	} else {
		/*
		 * Packets can be allocated by a different L2 and forwarded to
		 * Ethernet. Such packets do not have the Ethernet header space
		 * reserved by ethernet_l2_alloc(), so use a separate fragment.
		 */
		reserve_ll_header = 0U;
		hdr_len = IS_ENABLED(CONFIG_NET_VLAN) ?
			sizeof(struct net_eth_vlan_hdr) :
			sizeof(struct net_eth_hdr);

		hdr_frag = net_pkt_get_frag(pkt, hdr_len, NET_BUF_TIMEOUT);
		if (!hdr_frag) {
			return NULL;
		}
	}

	if (is_vlan) {
		struct net_eth_vlan_hdr *hdr_vlan;

		NET_ASSERT(hdr_len >= sizeof(struct net_eth_vlan_hdr));
		hdr_len = sizeof(struct net_eth_vlan_hdr);

		if (reserve_ll_header == 0U) {
			net_buf_add(hdr_frag, hdr_len);
		} else {
			/* Make room for the header */
			net_buf_push(pkt->buffer, hdr_len);
		}

		hdr_vlan = (struct net_eth_vlan_hdr *)(hdr_frag->data);

		if (ptype == net_htons(NET_ETH_PTYPE_ARP) ||
		    (!ethernet_fill_in_dst_on_ipv4_mcast(pkt, &hdr_vlan->dst) &&
		     !ethernet_fill_in_dst_on_ipv6_mcast(pkt, &hdr_vlan->dst))) {
			memcpy(&hdr_vlan->dst, net_pkt_lladdr_dst(pkt)->addr,
			       sizeof(struct net_eth_addr));
		}

		memcpy(&hdr_vlan->src, net_pkt_lladdr_src(pkt)->addr,
		       sizeof(struct net_eth_addr));

		hdr_vlan->type = ptype;
		hdr_vlan->vlan.tpid = net_htons(NET_ETH_PTYPE_VLAN);
		hdr_vlan->vlan.tci = net_htons(net_pkt_vlan_tci(pkt));

		print_vlan_ll_addrs(pkt, net_ntohs(hdr_vlan->type),
				    net_pkt_vlan_tci(pkt),
				    hdr_len,
				    &hdr_vlan->src, &hdr_vlan->dst, false);
	} else {
		struct net_eth_hdr *hdr;

		NET_ASSERT(hdr_len >= sizeof(struct net_eth_hdr));
		hdr_len = sizeof(struct net_eth_hdr);

		if (reserve_ll_header == 0U) {
			net_buf_add(hdr_frag, hdr_len);
		} else {
			/* Make room for the header */
			net_buf_push(pkt->buffer, hdr_len);
		}

		hdr = (struct net_eth_hdr *)(hdr_frag->data);

		if (ptype == net_htons(NET_ETH_PTYPE_ARP) ||
		    (!ethernet_fill_in_dst_on_ipv4_mcast(pkt, &hdr->dst) &&
		     !ethernet_fill_in_dst_on_ipv6_mcast(pkt, &hdr->dst))) {
			memcpy(&hdr->dst, net_pkt_lladdr_dst(pkt)->addr,
			       sizeof(struct net_eth_addr));
		}

		memcpy(&hdr->src, net_pkt_lladdr_src(pkt)->addr,
		       sizeof(struct net_eth_addr));

		hdr->type = ptype;

		print_ll_addrs(pkt, net_ntohs(hdr->type),
			       hdr_len, &hdr->src, &hdr->dst);
	}

	if (reserve_ll_header == 0U) {
		net_pkt_frag_insert(pkt, hdr_frag);
	}

	return hdr_frag;
}

static void ethernet_update_tx_stats(struct net_if *iface __maybe_unused,
				     struct net_pkt *pkt __maybe_unused)
{
#if defined(CONFIG_NET_STATISTICS_ETHERNET)
	struct net_eth_hdr *hdr = NET_ETH_HDR(pkt);
	struct net_stats_eth *stats = eth_stats_get_common(iface);

	if (stats == NULL) {
		return;
	}

	stats->bytes.sent += net_pkt_get_len(pkt);
	stats->pkts.tx++;

	if (net_eth_is_addr_broadcast(&hdr->dst)) {
		stats->broadcast.tx++;
	} else if (net_eth_is_addr_multicast(&hdr->dst)) {
		stats->multicast.tx++;
	} else {
		/* Unicast frame */
	}
#endif /* CONFIG_NET_STATISTICS_ETHERNET */
}

static int ethernet_send(struct net_if *iface, struct net_pkt *pkt)
{
	const struct device *dev = net_if_get_device(iface);
	const struct ethernet_driver_api *api;
	struct ethernet_context *ctx = net_if_l2_data(iface);
	uint16_t ptype = net_htons(net_pkt_ll_proto_type(pkt));
	struct net_pkt *orig_pkt = pkt;
#if defined(CONFIG_NET_ARP) && defined(CONFIG_NET_NATIVE)
	struct net_in_addr arp_dst = {0};
#endif
	int ret;

	NET_ASSERT(dev != NULL);

	api = dev->api;

	NET_ASSERT(api != NULL);
	NET_ASSERT(api->send != NULL);

	/* We are trying to send a packet that is from bridge interface,
	 * so all the bits and pieces should be there (like Ethernet header etc)
	 * so just send it.
	 */
	if (IS_ENABLED(CONFIG_NET_ETHERNET_BRIDGE) && net_pkt_is_l2_bridged(pkt)) {
		goto send;
	}

	if (IS_ENABLED(CONFIG_NET_IPV4) && net_pkt_family(pkt) == NET_AF_INET &&
	    net_pkt_ll_proto_type(pkt) == NET_ETH_PTYPE_IP) {
		if (!net_pkt_ipv4_acd(pkt)) {
			struct net_pkt *arp;

			ret = ethernet_ll_prepare_on_ipv4(iface, pkt, &arp);
			if (ret == NET_ARP_COMPLETE) {
				/* ARP resolution complete, packet ready to send */
				NET_DBG("Found ARP entry, sending pkt %p to iface %d (%p)",
					pkt, net_if_get_by_iface(iface), iface);
			} else if (ret == NET_ARP_PKT_REPLACED) {
				/* pkt is replaced by an ARP request. ARP holds
				 * its own reference on pkt only if it queued it,
				 * so the caller's reference is kept until the
				 * request has been sent.
				 */
				NET_DBG("Sending arp pkt %p (orig %p) to iface %d (%p)",
					arp, pkt, net_if_get_by_iface(iface), iface);
#if defined(CONFIG_NET_ARP) && defined(CONFIG_NET_NATIVE)
				/* Saved before the Ethernet header is added. */
				memcpy(&arp_dst, NET_ARP_HDR(arp)->dst_ipaddr, sizeof(arp_dst));
#endif
				pkt = arp;
				ptype = net_htons(net_pkt_ll_proto_type(pkt));
			} else if (ret == NET_ARP_PKT_QUEUED) {
				/* Original pkt got queued, pending resolution
				 * of an ongoing ARP request.
				 */
				NET_DBG("Pending ARP request, pkt %p queued", pkt);
				net_pkt_unref(pkt);
				ret = 0;
				goto error;
			} else {
				__ASSERT_NO_MSG(ret < 0);
				goto error;
			}
		}
	} else if (IS_ENABLED(CONFIG_NET_SOCKETS_PACKET) &&
		   net_pkt_family(pkt) == NET_AF_PACKET) {
		struct net_context *context = net_pkt_context(pkt);

		if (!(context && net_context_get_type(context) == NET_SOCK_DGRAM)) {
			/* Raw packet, just send it */
			goto send;
		}
	}

	if (ptype == 0) {
		/* Caller of this function has not set the ptype */
		NET_ERR("No protocol set for pkt %p", pkt);
		ret = -ENOTSUP;
		goto error;
	}

	/* If the ll dst addr has not been set before, let's assume
	 * temporarily it's a broadcast one. When filling the header,
	 * it might detect this should be multicast and act accordingly.
	 */
	if (net_pkt_lladdr_dst(pkt)->len == 0) {
		(void)net_linkaddr_set(net_pkt_lladdr_dst(pkt),
				       broadcast_eth_addr.addr,
				       sizeof(struct net_eth_addr));
	}

	/* Then set the ethernet header. Note that the iface parameter tells
	 * where we are actually sending the packet. The interface in net_pkt
	 * is used to determine if the VLAN header is added to Ethernet frame.
	 */
	if (!ethernet_fill_header(ctx, iface, pkt, ptype)) {
		ret = -ENOMEM;
		goto arp_error;
	}

	net_pkt_cursor_init(pkt);

send:
	/* Whoever queued the frame, and whenever: nothing but EAPOL leaves a port that is
	 * not authorized.
	 */
	if (net_eth_8021x_frame_blocked(iface, pkt)) {
		NET_DBG("Port of iface %d not authorized, frame not sent",
			net_if_get_by_iface(iface));
		ret = -ENETDOWN;
		goto arp_error;
	}

	ret = net_l2_send(api->send, dev, iface, pkt);
	if (ret != 0) {
		eth_stats_update_errors_tx(iface);
		goto arp_error;
	}

	ethernet_update_tx_stats(iface, pkt);

	ret = net_pkt_get_len(pkt);

	if (pkt != orig_pkt) {
		/* ARP request sent, drop the caller's reference on the
		 * packet it replaced.
		 */
		net_pkt_unref(orig_pkt);
	}

	net_pkt_unref(pkt);
error:
	return ret;

arp_error:
	if (IS_ENABLED(CONFIG_NET_ARP) && pkt != orig_pkt) {
		/* The caller's reference on orig_pkt is still held and
		 * net_if releases it on error. Clearing the pending entry
		 * releases the reference ARP took when it queued orig_pkt.
		 * The entry is keyed on the packet's interface, which may
		 * be a VLAN interface on top of this one.
		 */
		if (net_arp_clear_pending(net_pkt_iface(orig_pkt), &arp_dst)) {
			NET_DBG("Could not find pending ARP entry");
		}
		/* Free the ARP request */
		net_pkt_unref(pkt);
	}

	return ret;
}

static inline int ethernet_enable(struct net_if *iface, bool state)
{
	const struct device *dev = net_if_get_device(iface);
	const struct ethernet_driver_api *eth;
	struct net_linkaddr *mac_addr;
	int ret;

	NET_ASSERT(dev != NULL);

	eth = dev->api;

	NET_ASSERT(eth != NULL);

	if (!state) {
		net_arp_clear_cache(iface);

		if (eth->stop) {
			return eth->stop(dev, iface);
		}

		return 0;
	}

	if (eth->start) {
		ret = eth->start(dev, iface);
		if (ret < 0) {
			return ret;
		}
	}

	/* Validate the MAC address after the driver has started so that
	 * companion chipsets which fetch their address from firmware/OTP
	 * during bring-up have a valid link address by this point. A failure
	 * here is terminal: net_if_up() fails and the interface is left
	 * unusable, the same as if eth->start() itself had failed, so there
	 * is no need to roll back with eth->stop() (which not every driver
	 * implements).
	 */
	mac_addr = net_if_get_link_addr(iface);

	NET_ASSERT(mac_addr != NULL);

	if ((mac_addr->len != NET_ETH_ADDR_LEN) ||
	    !net_eth_is_addr_valid((struct net_eth_addr *)mac_addr->addr)) {
		NET_ERR("Invalid MAC address for iface %d (%p)", net_if_get_by_iface(iface), iface);
		return -EINVAL;
	}

	return 0;
}

enum net_l2_flags ethernet_flags(struct net_if *iface)
{
	struct ethernet_context *ctx = net_if_l2_data(iface);

	NET_ASSERT(ctx != NULL);

	return ctx->ethernet_l2_flags;
}

#if defined(CONFIG_NET_L2_ETHERNET_RESERVE_HEADER)
static int ethernet_l2_alloc(struct net_if *iface, struct net_pkt *pkt,
			     size_t size, enum net_ip_protocol proto,
			     k_timeout_t timeout)
{
	/* Any packet of the main Ethernet interface can be sent
	 * priority-tagged, so leave room for a VLAN header.
	 */
	size_t reserve = get_reserve_ll_header_size(IS_ENABLED(CONFIG_NET_VLAN));
	struct ethernet_config config;

	if (IS_ENABLED(CONFIG_NET_L2_ETHERNET_EXTRA_TX_PKT_HEADROOM) &&
	    net_eth_get_hw_config(iface,
				  ETHERNET_CONFIG_TYPE_EXTRA_TX_PKT_HEADROOM, &config) == 0) {
		reserve += config.extra_tx_pkt_headroom;
	}

	return net_pkt_alloc_buffer_with_reserve(pkt, size, reserve,
						 proto, timeout);
}
#else
#define ethernet_l2_alloc NULL
#endif

NET_L2_INIT(ETHERNET_L2, ethernet_recv, ethernet_send, ethernet_enable,
	    ethernet_flags, ethernet_l2_alloc);

static void carrier_on_off(struct k_work *work)
{
	struct ethernet_context *ctx = CONTAINER_OF(work, struct ethernet_context,
						    carrier_work);
	bool eth_carrier_up;

	NET_ASSERT(ctx->iface != NULL);

	eth_carrier_up = atomic_test_bit(&ctx->flags, ETH_CARRIER_UP);

	if (eth_carrier_up == ctx->is_net_carrier_up) {
		return;
	}

	ctx->is_net_carrier_up = eth_carrier_up;

	NET_DBG("Carrier %s for interface %p", eth_carrier_up ? "ON" : "OFF",
		ctx->iface);

	if (eth_carrier_up) {
		ethernet_mgmt_raise_carrier_on_event(ctx->iface);
		net_if_carrier_on(ctx->iface);
	} else {
		ethernet_mgmt_raise_carrier_off_event(ctx->iface);
		net_if_carrier_off(ctx->iface);
	}

	if (IS_ENABLED(CONFIG_NET_ETHERNET_8021X)) {
		net_eth_8021x_carrier_changed(ctx->iface);
	}
}

void net_eth_carrier_set(struct net_if *iface, bool carrier_up)
{
	struct ethernet_context *ctx = net_if_l2_data(iface);

	NET_ASSERT(ctx != NULL);

	if (atomic_test_and_set_bit_to(&ctx->flags, ETH_CARRIER_UP, carrier_up)) {
		if (IS_ENABLED(CONFIG_NET_ETHERNET_8021X) && !carrier_up) {
			/* A loss that is over before the work runs is not seen there */
			net_eth_8021x_carrier_lost(iface);
		}

		net_work_submit(&ctx->carrier_work);
	}
}

const struct device *net_eth_get_phy(struct net_if *iface)
{
	const struct device *dev = net_if_get_device(iface);
	const struct ethernet_driver_api *api;

	NET_ASSERT(dev != NULL);

	api = dev->api;

	NET_ASSERT(api != NULL);

	if (net_if_l2(iface) != &NET_L2_GET_NAME(ETHERNET)) {
		return NULL;
	}

	if (!api->get_phy) {
		return NULL;
	}

	return api->get_phy(dev, iface);
}

#if defined(CONFIG_PTP_CLOCK)
const struct device *net_eth_get_ptp_clock(struct net_if *iface)
{
	const struct device *dev = net_if_get_device(iface);
	const struct ethernet_driver_api *api;

	NET_ASSERT(dev != NULL);

	api = dev->api;

	NET_ASSERT(api != NULL);

	if (net_if_l2(iface) != &NET_L2_GET_NAME(ETHERNET)) {
		return NULL;
	}

	if (!api->get_ptp_clock) {
		return NULL;
	}

	return api->get_ptp_clock(dev, iface);
}
#endif /* CONFIG_PTP_CLOCK */

#if defined(CONFIG_PTP_CLOCK)
const struct device *z_impl_net_eth_get_ptp_clock_by_index(int index)
{
	struct net_if *iface;

	iface = net_if_get_by_index(index);
	if (!iface) {
		return NULL;
	}

	return net_eth_get_ptp_clock(iface);
}
#else /* CONFIG_PTP_CLOCK */
const struct device *z_impl_net_eth_get_ptp_clock_by_index(int index)
{
	ARG_UNUSED(index);

	return NULL;
}
#endif /* CONFIG_PTP_CLOCK */

#ifdef CONFIG_USERSPACE
static inline const struct device *z_vrfy_net_eth_get_ptp_clock_by_index(int index)
{
	return z_impl_net_eth_get_ptp_clock_by_index(index);
}
#include <zephyr/syscalls/net_eth_get_ptp_clock_by_index_mrsh.c>
#endif /* CONFIG_USERSPACE */

#if defined(CONFIG_NET_PROMISCUOUS_MODE)
int net_eth_promisc_mode(struct net_if *iface, bool enable)
{
	struct ethernet_req_params params;

	params.promisc_mode = enable;

	return net_mgmt(NET_REQUEST_ETHERNET_SET_PROMISC_MODE, iface,
			&params, sizeof(struct ethernet_req_params));
}
#endif/* CONFIG_NET_PROMISCUOUS_MODE */

int net_eth_txinjection_mode(struct net_if *iface, bool enable)
{
#ifdef CONFIG_NET_L2_ETHERNET_MGMT
	struct ethernet_req_params params;

	params.txinjection_mode = enable;

	return net_mgmt(NET_REQUEST_ETHERNET_SET_TXINJECTION_MODE, iface,
			&params, sizeof(struct ethernet_req_params));
#else
	ARG_UNUSED(iface);
	ARG_UNUSED(enable);

	return -ENOTSUP;
#endif
}

int net_eth_mac_filter(struct net_if *iface, struct net_eth_addr *mac,
		       enum ethernet_filter_type type, bool enable)
{
#ifdef CONFIG_NET_L2_ETHERNET_MGMT
	struct ethernet_req_params params;

	memcpy(&params.filter.mac_address, mac, sizeof(struct net_eth_addr));
	params.filter.type = type;
	params.filter.set = enable;

	return net_mgmt(NET_REQUEST_ETHERNET_SET_MAC_FILTER, iface, &params,
			sizeof(struct ethernet_req_params));
#else
	ARG_UNUSED(iface);
	ARG_UNUSED(mac);
	ARG_UNUSED(type);
	ARG_UNUSED(enable);

	return -ENOTSUP;
#endif
}

void ethernet_init(struct net_if *iface)
{
	struct ethernet_context *ctx = net_if_l2_data(iface);
	enum ethernet_hw_caps caps;

	NET_ASSERT(ctx != NULL);

	NET_DBG("Initializing Ethernet L2 %p for iface %d (%p)", ctx,
		net_if_get_by_iface(iface), iface);

	if (IS_ENABLED(CONFIG_ETH_NET_IF_NO_AUTO_START)) {
		/* Do not start Ethernet interface automatically */
		net_if_flag_set(iface, NET_IF_NO_AUTO_START);
	}

	ctx->ethernet_l2_flags = NET_L2_MULTICAST | NET_L2_ETHERNET_FRAMES;
	ctx->iface = iface;

	if (IS_ENABLED(CONFIG_NET_ETHERNET_8021X)) {
		net_eth_8021x_init(iface);
	}

	k_work_init(&ctx->carrier_work, carrier_on_off);

	caps = net_eth_get_hw_capabilities(iface);

	if ((caps & ETHERNET_PROMISC_MODE) != 0) {
		ctx->ethernet_l2_flags |= NET_L2_PROMISC_MODE;
	}

#if defined(CONFIG_NET_DSA)
	/* DSA port may need to handle flags */
	dsa_eth_init(iface);
#endif

	net_lldp_set_lldpdu(iface);

	ctx->is_init = true;
}

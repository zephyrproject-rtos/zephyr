/*
 * Copyright (c) 2021 BayLibre SAS
 * Copyright (c) 2024 Nordic Semiconductor
 * SPDX-FileCopyrightText: Copyright 2025 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(net_eth_bridge, CONFIG_NET_ETHERNET_BRIDGE_LOG_LEVEL);

#include <ctype.h>

#include <zephyr/net/net_core.h>
#include <zephyr/net/net_l2.h>
#include <zephyr/net/net_log.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/virtual.h>
#include <zephyr/net/ethernet_bridge.h>
#if defined(CONFIG_NET_ETHERNET_BRIDGE_FDB)
#include <zephyr/net/ethernet_bridge_fdb.h>
#endif
#include <zephyr/sys/slist.h>
#include <zephyr/random/random.h>
#if defined(CONFIG_NET_ETHERNET_BRIDGE_UNIQUE_MAC)
#include <zephyr/drivers/hwinfo.h>
#endif

#include "net_private.h"
#include "arp.h"
#include "bridge_internal.h"

#if defined(CONFIG_NET_ETHERNET_BRIDGE_TXRX_DEBUG)
#define DEBUG_TX 1
#define DEBUG_RX 1
#else
#define DEBUG_TX 0
#define DEBUG_RX 0
#endif

#define MAX_BRIDGE_NAME_LEN MIN(sizeof("bridge##"), CONFIG_NET_INTERFACE_NAME_LEN)
#define MAX_VIRT_NAME_LEN MIN(sizeof("<no config>"), CONFIG_NET_L2_VIRTUAL_MAX_NAME_LEN)

static void lock_bridge(struct eth_bridge_iface_context *ctx)
{
	k_mutex_lock(&ctx->lock, K_FOREVER);
}

static void unlock_bridge(struct eth_bridge_iface_context *ctx)
{
	k_mutex_unlock(&ctx->lock);
}

struct ud {
	eth_bridge_cb_t cb;
	void *user_data;
};

static void iface_cb(struct net_if *iface, void *user_data)
{
	struct ud *br_user_data = user_data;
	struct eth_bridge_iface_context *ctx;
	enum virtual_interface_caps caps;
	const struct device *dev;

	if (net_if_l2(iface) != &NET_L2_GET_NAME(VIRTUAL)) {
		return;
	}

	caps = net_virtual_get_iface_capabilities(iface);
	if (!(caps & VIRTUAL_INTERFACE_BRIDGE)) {
		return;
	}

	dev = net_if_get_device(iface);

	NET_ASSERT(dev != NULL);

	ctx = dev->data;

	br_user_data->cb(ctx, br_user_data->user_data);
}

void net_eth_bridge_foreach(eth_bridge_cb_t cb, void *user_data)
{
	struct ud br_user_data = {
		.cb = cb,
		.user_data = user_data,
	};

	net_if_foreach(iface_cb, &br_user_data);
}

int eth_bridge_get_index(struct net_if *br)
{
	return net_if_get_by_iface(br);
}

struct net_if *eth_bridge_get_by_index(int index)
{
	return net_if_get_by_index(index);
}

#if defined(CONFIG_NET_ETHERNET_BRIDGE_HW_OFFLOAD)
/* Tell the device of a port which bridge the port is in, NULL for none */
static int bridge_port_hw_config(struct net_if *iface, struct net_if *br)
{
	const struct device *dev = net_if_get_device(iface);
	const struct ethernet_driver_api *api = dev->api;
	struct ethernet_config config = {
		.bridge = br,
	};

	if (api->set_config == NULL) {
		return -ENOTSUP;
	}

	return api->set_config(dev, iface, ETHERNET_CONFIG_TYPE_BRIDGE_PORT, &config);
}

/* What the device of a port forwards in hardware for: the same value for the
 * ports it forwards between, and NULL when it does not tell.
 */
static const void *bridge_port_hw_domain_get(struct net_if *iface)
{
	struct ethernet_config config = {
		.bridge_hw_domain = NULL,
	};

	if (net_eth_get_hw_config(iface, ETHERNET_CONFIG_TYPE_BRIDGE_HW_DOMAIN, &config) != 0) {
		return NULL;
	}

	return config.bridge_hw_domain;
}

/* Whether the device of a port forwards for it when it is given a bridge */
static bool bridge_port_hw_can_forward(struct eth_bridge_port *port)
{
	return (net_eth_get_hw_capabilities(port->iface) & ETHERNET_HW_BRIDGE_OFFLOAD) != 0;
}

static inline bool bridge_port_is_hw_forwarding(struct eth_bridge_port *port)
{
	return atomic_ptr_get(&port->hw_domain) != NULL;
}

/* The device of the port no longer forwards for it. Returns true if it did. */
static bool bridge_port_hw_forwarding_clear(struct eth_bridge_port *port)
{
	return atomic_ptr_set(&port->hw_domain, NULL) != NULL;
}

/* A device may forward between its ports in a bridge only while the bridge
 * itself would, and the way the bridge would. So not while the bridge is
 * down, and not while its FDB has entries set by the user, which the device
 * knows nothing of.
 */
static bool bridge_hw_forwarding_allowed(struct eth_bridge_iface_context *ctx)
{
	if (!ctx->status) {
		return false;
	}

	if (IS_ENABLED(CONFIG_NET_ETHERNET_BRIDGE_FDB)) {
		return !eth_bridge_fdb_has_static(ctx->iface);
	}

	return true;
}

/* The bridge forwards to and from a port in the forwarding state only, and a
 * device forwards whatever the state the bridge has for a port. A device that
 * takes the states of its ports itself applies them to its own forwarding.
 */
static bool bridge_port_hw_forwarding_allowed(struct eth_bridge_port *port)
{
	if (atomic_get(&port->state) == ETH_BRIDGE_PORT_STATE_FORWARDING) {
		return true;
	}

	return (net_eth_get_hw_capabilities(port->iface) & ETHERNET_HW_STP_PORT_STATE) != 0;
}

/* Called with the bridge lock held, so that what the bridge allows is still
 * what it allowed when the last device has been told
 */
static void bridge_ports_hw_forwarding_set(struct eth_bridge_iface_context *ctx)
{
	bool bridge_allowed = bridge_hw_forwarding_allowed(ctx);
	void *hw_domain;

	ARRAY_FOR_EACH_PTR(ctx->ports, port) {
		bool allowed;

		if (port->iface == NULL) {
			continue;
		}

		allowed = bridge_allowed && bridge_port_hw_forwarding_allowed(port);
		if (bridge_port_is_hw_forwarding(port) == allowed) {
			continue;
		}

		if (!allowed) {
			/* The bridge forwards again before the device stops */
			(void)bridge_port_hw_forwarding_clear(port);
			(void)bridge_port_hw_config(port->iface, NULL);
			continue;
		}

		if (!bridge_port_hw_can_forward(port) ||
		    bridge_port_hw_config(port->iface, ctx->iface) != 0) {
			/* The device does not forward: bridged in software */
			continue;
		}

		hw_domain = (void *)bridge_port_hw_domain_get(port->iface);
		if (hw_domain == NULL) {
			/* Between which ports it forwards is not known, so the
			 * bridge cannot leave any frame to it
			 */
			NET_WARN("iface %d forwards in hardware without a domain",
				 net_if_get_by_iface(port->iface));
			(void)bridge_port_hw_config(port->iface, NULL);
			continue;
		}

		(void)atomic_ptr_set(&port->hw_domain, hw_domain);

		/* The device learns for this port from now on */
		if (IS_ENABLED(CONFIG_NET_ETHERNET_BRIDGE_FDB)) {
			eth_bridge_fdb_flush(ctx->iface, port->iface, true);
		}
	}
}

bool eth_bridge_port_is_hw_forwarding(struct net_if *iface)
{
	struct ethernet_context *eth_ctx = net_if_l2_data(iface);
	struct eth_bridge_iface_context *ctx;

	if (eth_ctx->bridge == NULL) {
		return false;
	}

	ctx = net_if_get_device(eth_ctx->bridge)->data;

	return bridge_port_is_hw_forwarding(&ctx->ports[eth_ctx->bridge_port]);
}

bool eth_bridge_port_hw_forwards(struct net_if *from, struct net_if *to)
{
	struct ethernet_context *eth_ctx_from;
	struct ethernet_context *eth_ctx_to;
	struct eth_bridge_iface_context *ctx;
	void *hw_domain;

	/* A frame of the bridge interface itself has no port it came from */
	if (from == NULL || net_if_l2(from) != &NET_L2_GET_NAME(ETHERNET)) {
		return false;
	}

	eth_ctx_from = net_if_l2_data(from);
	eth_ctx_to = net_if_l2_data(to);

	if (eth_ctx_from->bridge == NULL || eth_ctx_from->bridge != eth_ctx_to->bridge) {
		return false;
	}

	ctx = net_if_get_device(eth_ctx_from->bridge)->data;

	/* Ports that one device forwards between, in the same bridge */
	hw_domain = atomic_ptr_get(&ctx->ports[eth_ctx_from->bridge_port].hw_domain);

	return hw_domain != NULL &&
	       hw_domain == atomic_ptr_get(&ctx->ports[eth_ctx_to->bridge_port].hw_domain);
}
#else
static int bridge_port_hw_config(struct net_if *iface, struct net_if *br)
{
	ARG_UNUSED(iface);
	ARG_UNUSED(br);

	return -ENOTSUP;
}

static bool bridge_port_hw_forwarding_clear(struct eth_bridge_port *port)
{
	ARG_UNUSED(port);

	return false;
}

static void bridge_ports_hw_forwarding_set(struct eth_bridge_iface_context *ctx)
{
	ARG_UNUSED(ctx);
}
#endif /* CONFIG_NET_ETHERNET_BRIDGE_HW_OFFLOAD */

static void bridge_hw_forwarding_update(struct eth_bridge_iface_context *ctx)
{
	lock_bridge(ctx);

	bridge_ports_hw_forwarding_set(ctx);

	unlock_bridge(ctx);
}

static void bridge_hw_forwarding_update_cb(struct eth_bridge_iface_context *ctx, void *user_data)
{
	ARG_UNUSED(user_data);

	bridge_hw_forwarding_update(ctx);
}

void eth_bridge_hw_forwarding_update(struct net_if *br)
{
	if (br == NULL) {
		net_eth_bridge_foreach(bridge_hw_forwarding_update_cb, NULL);
	} else {
		bridge_hw_forwarding_update(net_if_get_device(br)->data);
	}
}

int eth_bridge_iface_add(struct net_if *br, struct net_if *iface)
{
	const struct device *dev = net_if_get_device(br);
	struct eth_bridge_iface_context *ctx;
	struct ethernet_context *eth_ctx = net_if_l2_data(iface);
	enum eth_bridge_port_state state = ETH_BRIDGE_PORT_STATE_FORWARDING;
	size_t added = SIZE_MAX;
	bool found = false;
	int count = 0;
	int ret;

	NET_ASSERT(dev != NULL);
	NET_ASSERT(eth_ctx != NULL);

	ctx = dev->data;

#if defined(CONFIG_NET_DSA)
	if (net_if_l2(iface) != &NET_L2_GET_NAME(ETHERNET) ||
	    (eth_ctx->dsa_port != DSA_USER_PORT &&
	     !(net_eth_get_hw_capabilities(iface) & ETHERNET_PROMISC_MODE))) {
		return -EINVAL;
	}
#else
	if (net_if_l2(iface) != &NET_L2_GET_NAME(ETHERNET) ||
	    !(net_eth_get_hw_capabilities(iface) & ETHERNET_PROMISC_MODE)) {
		return -EINVAL;
	}
#endif
	if (net_if_l2(br) != &NET_L2_GET_NAME(VIRTUAL) ||
	    !(net_virtual_get_iface_capabilities(br) & VIRTUAL_INTERFACE_BRIDGE)) {
		return -EINVAL;
	}

	lock_bridge(ctx);

	if (eth_ctx->bridge == br) {
		/* This Ethernet interface was already added to the bridge */
		found = true;
	}

	/* With the spanning tree running, a new port forwards only once the
	 * protocol has given it a role, and it must be one the protocol can
	 * block.
	 */
	if (IS_ENABLED(CONFIG_NET_ETHERNET_BRIDGE_STP) && eth_bridge_stp_is_running(ctx)) {
		if (!found && !eth_bridge_stp_port_supported(iface)) {
			unlock_bridge(ctx);
			return -ENOTSUP;
		}

		state = ETH_BRIDGE_PORT_STATE_DISCARDING;
	}

	ARRAY_FOR_EACH(ctx->ports, i) {
		if (!found && ctx->ports[i].iface == NULL) {
			ctx->ports[i].iface = iface;
			(void)bridge_port_hw_forwarding_clear(&ctx->ports[i]);
			(void)atomic_set(&ctx->ports[i].state, state);
			eth_ctx->bridge = br;
			eth_ctx->bridge_port = (uint8_t)i;
			added = i;
			found = true;
		}

		/* Calculate how many interfaces are added to this bridge */
		if (ctx->ports[i].iface != NULL) {
			struct ethernet_context *tmp = net_if_l2_data(ctx->ports[i].iface);

			NET_ASSERT(tmp != NULL);

			if (tmp->bridge == br) {
				count++;
			}
		}
	}

	if (IS_ENABLED(CONFIG_NET_ETHERNET_BRIDGE_STP) && added != SIZE_MAX) {
		eth_bridge_stp_port_added(ctx, added);
	}

	unlock_bridge(ctx);

	if (!found) {
		return -ENOMEM;
	}

	/* A device that forwards between its ports in hardware does so for the
	 * ports it knows to be in the same bridge
	 */
	if (added != SIZE_MAX) {
		bridge_hw_forwarding_update(ctx);
	}

#if defined(CONFIG_NET_DSA)
	if (eth_ctx->dsa_port != DSA_USER_PORT) {
		ret = net_eth_promisc_mode(iface, true);
		if (ret != 0 && ret != -EALREADY) {
			NET_DBG("iface %d promiscuous mode failed: %d",
				net_if_get_by_iface(iface), ret);
			eth_bridge_iface_remove(br, iface);
			return ret;
		}
	}
#else
	ret = net_eth_promisc_mode(iface, true);
	if (ret != 0 && ret != -EALREADY) {
		/* Ignore any errors when using native-sim driver,
		 * we do not need host promiscuous working when testing
		 * bridging using native-sim.
		 */
		if (!IS_ENABLED(CONFIG_ETH_NATIVE_TAP)) {
			NET_DBG("iface %d promiscuous mode failed: %d",
				net_if_get_by_iface(iface), ret);
			eth_bridge_iface_remove(br, iface);
			return ret;
		}
	}

#endif
	NET_DBG("iface %d added to bridge %d", net_if_get_by_iface(iface),
		net_if_get_by_iface(br));

	if (count > 1) {
		ctx->is_setup = true;

		NET_INFO("Bridge %d is %ssetup", net_if_get_by_iface(eth_ctx->bridge), "");

		net_virtual_set_name(ctx->iface, "<config ok>");
	}

	ctx->count = count;

	return 0;
}

int eth_bridge_iface_remove(struct net_if *br, struct net_if *iface)
{
	const struct device *dev = net_if_get_device(br);
	struct eth_bridge_iface_context *ctx;
	struct ethernet_context *eth_ctx = net_if_l2_data(iface);
	bool hw_forwarding = false;
	bool found = false;
	int count = 0;

	NET_ASSERT(dev != NULL);
	NET_ASSERT(eth_ctx != NULL);

	ctx = dev->data;

	if (net_if_l2(iface) != &NET_L2_GET_NAME(ETHERNET)) {
		return -EINVAL;
	}

	if (net_if_l2(br) != &NET_L2_GET_NAME(VIRTUAL) ||
	    !(net_virtual_get_iface_capabilities(br) & VIRTUAL_INTERFACE_BRIDGE)) {
		return -EINVAL;
	}

#if defined(CONFIG_NET_ETHERNET_BRIDGE_FDB)
	if (eth_bridge_fdb_del_iface(iface) != 0) {
		return -EINVAL;
	}
#endif
	lock_bridge(ctx);

	ARRAY_FOR_EACH(ctx->ports, i) {
		if (!found && ctx->ports[i].iface == iface) {
			if (IS_ENABLED(CONFIG_NET_ETHERNET_BRIDGE_STP)) {
				eth_bridge_stp_port_removed(ctx, i);
			}

			hw_forwarding = bridge_port_hw_forwarding_clear(&ctx->ports[i]);
			ctx->ports[i].iface = NULL;
			(void)atomic_set(&ctx->ports[i].state, ETH_BRIDGE_PORT_STATE_DISCARDING);
			eth_ctx->bridge = NULL;
			eth_ctx->bridge_port = 0U;
			found = true;
		}

		/* Calculate how many interfaces are added to this bridge */
		if (ctx->ports[i].iface != NULL) {
			struct ethernet_context *tmp = net_if_l2_data(ctx->ports[i].iface);

			NET_ASSERT(tmp != NULL);

			if (tmp->bridge == br) {
				count++;
			}
		}
	}

	unlock_bridge(ctx);

	if (hw_forwarding) {
		(void)bridge_port_hw_config(iface, NULL);
	}

	/* The static FDB entries of the port are gone with it */
	bridge_hw_forwarding_update(ctx);

	NET_DBG("iface %d removed from bridge %d", net_if_get_by_iface(iface),
		net_if_get_by_iface(br));

	if (count < 2) {
		ctx->is_setup = false;

		NET_INFO("Bridge %d is %ssetup", net_if_get_by_iface(br), "not ");

		net_virtual_set_name(ctx->iface, "<no config>");
	}

	ctx->count = count;

	return 0;
}

enum eth_bridge_port_state eth_bridge_port_get_state(struct net_if *iface)
{
	struct ethernet_context *eth_ctx = net_if_l2_data(iface);
	struct eth_bridge_iface_context *ctx;
	const struct device *dev;

	if (eth_ctx == NULL || eth_ctx->bridge == NULL) {
		return ETH_BRIDGE_PORT_STATE_DISCARDING;
	}

	dev = net_if_get_device(eth_ctx->bridge);

	NET_ASSERT(dev != NULL);

	ctx = dev->data;

	return (enum eth_bridge_port_state)atomic_get(&ctx->ports[eth_ctx->bridge_port].state);
}

int eth_bridge_port_set_state(struct net_if *br, struct net_if *iface,
			      enum eth_bridge_port_state state)
{
	struct ethernet_context *eth_ctx = net_if_l2_data(iface);
	struct eth_bridge_iface_context *ctx;
	const struct device *dev;
	int ret = -ENOENT;

	if (state != ETH_BRIDGE_PORT_STATE_DISCARDING && state != ETH_BRIDGE_PORT_STATE_LEARNING &&
	    state != ETH_BRIDGE_PORT_STATE_FORWARDING) {
		return -EINVAL;
	}

	dev = net_if_get_device(br);

	NET_ASSERT(dev != NULL);

	ctx = dev->data;

	lock_bridge(ctx);

	if (eth_ctx != NULL && eth_ctx->bridge == br &&
	    ctx->ports[eth_ctx->bridge_port].iface == iface) {
		(void)atomic_set(&ctx->ports[eth_ctx->bridge_port].state, state);
		ret = 0;

		/* A device forwards for a port in the forwarding state only */
		bridge_hw_forwarding_update(ctx);
	}

	unlock_bridge(ctx);

	return ret;
}

static void set_laa_unicast(uint8_t *linkaddr)
{
	linkaddr[0] |= 0x02;  /* force LAA (locally administered) bit */
	linkaddr[0] &= ~0x01; /* clear multicast bit */
}

static void random_linkaddr(uint8_t *linkaddr, size_t len)
{
	sys_rand_get(linkaddr, len);

	set_laa_unicast(linkaddr);
}

#if defined(CONFIG_NET_ETHERNET_BRIDGE_PREFIX_MAC)
static bool is_bridge_mac_prefix_valid(const char *prefix)
{
	for (size_t i = 0; i < sizeof("xx:xx:xx:xx:xx") - 1; i++) {
		if ((i % 3) == 2) {
			if (prefix[i] != ':') {
				return false;
			}
		} else if (!isxdigit((unsigned char)prefix[i])) {
			return false;
		}
	}

	return prefix[sizeof("xx:xx:xx:xx:xx") - 1] == '\0';
}

static void prefix_linkaddr(uint8_t *linkaddr, size_t len, uint8_t id)
{
	int ret;

	(void)memset(linkaddr, 0, len);

	if (!is_bridge_mac_prefix_valid(CONFIG_NET_ETHERNET_BRIDGE_MAC_PREFIX)) {
		NET_DBG("Invalid bridge MAC prefix \"%s\", using random link address",
			CONFIG_NET_ETHERNET_BRIDGE_MAC_PREFIX);
		random_linkaddr(linkaddr, len);
		return;
	}

	ret = net_bytes_from_str(linkaddr, NET_ETH_ADDR_LEN - 1,
				 CONFIG_NET_ETHERNET_BRIDGE_MAC_PREFIX);
	if (ret < 0) {
		NET_DBG("Cannot parse bridge MAC prefix \"%s\" (%d), using random link address",
			CONFIG_NET_ETHERNET_BRIDGE_MAC_PREFIX, ret);
		random_linkaddr(linkaddr, len);
		return;
	}

	linkaddr[NET_ETH_ADDR_LEN - 1] = id;

	/* A bridge MAC address must be unicast. Preserve the configured U/L bit
	 * so users can provide either a locally administered prefix or their
	 * assigned OUI.
	 */
	linkaddr[0] &= ~0x01;
}
#endif /* CONFIG_NET_ETHERNET_BRIDGE_PREFIX_MAC */

#if defined(CONFIG_NET_ETHERNET_BRIDGE_UNIQUE_MAC)
/* Derive a stable MAC address from the hardware device ID so that it stays the
 * same across reboots. The bridge index is mixed in so that multiple bridge
 * interfaces get distinct addresses. Falls back to a random address if no
 * device ID is available.
 */
static void unique_linkaddr(uint8_t *linkaddr, size_t len, uint8_t id)
{
	uint8_t hwid[16];
	ssize_t ret;

	ret = hwinfo_get_device_id(hwid, sizeof(hwid));
	if (ret <= 0) {
		NET_DBG("No device id available (%d), using random link address",
			(int)ret);
		random_linkaddr(linkaddr, len);
		return;
	}

	/* Fold the device id into the link address so that a device id shorter
	 * or longer than the link address still contributes all of its bytes.
	 */
	(void)memset(linkaddr, 0, len);
	for (ssize_t i = 0; i < ret; i++) {
		linkaddr[i % len] ^= hwid[i];
	}

	linkaddr[len - 1] ^= id;

	set_laa_unicast(linkaddr);
}
#endif /* CONFIG_NET_ETHERNET_BRIDGE_UNIQUE_MAC */

static void bridge_iface_init(struct net_if *iface)
{
	const struct device *dev = net_if_get_device(iface);
	struct eth_bridge_iface_context *ctx;
	struct virtual_interface_context *vctx = net_if_l2_data(iface);
	char name[MAX_BRIDGE_NAME_LEN];

	NET_ASSERT(dev != NULL);
	NET_ASSERT(vctx != NULL);

	ctx = dev->data;

	k_mutex_init(&ctx->lock);

	net_if_flag_set(iface, NET_IF_NO_AUTO_START);
	net_if_flag_set(iface, NET_IF_IPV4);
	net_if_flag_set(iface, NET_IF_IPV6);
	net_if_flag_clear(iface, NET_IF_FORWARD_MULTICASTS);

	net_virtual_set_flags(iface, NET_L2_PROMISC_MODE | NET_L2_ETHERNET_FRAMES);

	snprintk(name, sizeof(name), "bridge%d", ctx->id);
	net_if_set_name(iface, name);

	net_virtual_set_name(iface, "<no config>");

	/* We need to set the link address here as normally it would be set in
	 * virtual interface API attach function but we do not use that in
	 * bridging.
	 *
	 * The bridge can own an IP address and terminate/originate traffic of
	 * its own, so it acts as an Ethernet endpoint. Its link address must be
	 * a proper 6-byte Ethernet MAC: a locally destined unicast (e.g. an ARP
	 * reply) is compared against the interface link address with
	 * net_linkaddr_cmp(), which requires the lengths to match. A longer
	 * address would make that comparison fail and the frame be dropped as
	 * "not for me".
	 */
#if defined(CONFIG_NET_ETHERNET_BRIDGE_UNIQUE_MAC)
	unique_linkaddr(vctx->lladdr.addr, NET_ETH_ADDR_LEN, ctx->id);
#elif defined(CONFIG_NET_ETHERNET_BRIDGE_PREFIX_MAC)
	prefix_linkaddr(vctx->lladdr.addr, NET_ETH_ADDR_LEN, ctx->id);
#else
	random_linkaddr(vctx->lladdr.addr, NET_ETH_ADDR_LEN);
#endif

	vctx->lladdr.len = NET_ETH_ADDR_LEN;
	vctx->lladdr.type = NET_LINK_ETHERNET;

	net_if_set_link_addr(iface, vctx->lladdr.addr,
			     vctx->lladdr.len, vctx->lladdr.type);

	ctx->is_setup = false;

	if (IS_ENABLED(CONFIG_NET_ETHERNET_BRIDGE_STP)) {
		eth_bridge_stp_init(ctx);
	}
}

static enum virtual_interface_caps bridge_get_capabilities(struct net_if *iface)
{
	ARG_UNUSED(iface);

	return VIRTUAL_INTERFACE_BRIDGE;
}

static int bridge_iface_start(const struct device *dev)
{
	struct eth_bridge_iface_context *ctx = dev->data;

	if (!ctx->is_setup) {
		NET_DBG("Bridge interface %d not configured yet.",
			net_if_get_by_iface(ctx->iface));
		return -ENOENT;
	}

	if (ctx->status) {
		return -EALREADY;
	}

	ctx->status = true;
	bridge_hw_forwarding_update(ctx);

	NET_DBG("Starting iface %d", net_if_get_by_iface(ctx->iface));

	NET_INFO("Bridge %d is %sactive", net_if_get_by_iface(ctx->iface), "");

	net_virtual_set_name(ctx->iface, "<enabled>");

	return 0;
}

static int bridge_iface_stop(const struct device *dev)
{
	struct eth_bridge_iface_context *ctx = dev->data;

	if (!ctx->status) {
		return -EALREADY;
	}

	ctx->status = false;
	bridge_hw_forwarding_update(ctx);

	NET_DBG("Stopping iface %d", net_if_get_by_iface(ctx->iface));

	NET_INFO("Bridge %d is %sactive", net_if_get_by_iface(ctx->iface), "not ");

	if (ctx->is_setup) {
		net_virtual_set_name(ctx->iface, "<disabled>");
	} else {
		net_virtual_set_name(ctx->iface, "<no config>");
	}

	return 0;
}

/*
 * Resolve the destination link-layer address of a locally originated packet on
 * the bridge interface before it is flooded to the member ports.
 *
 * A bridge interface can own an IP address and therefore originate traffic of
 * its own. For IPv6 unicast the neighbor is resolved in
 * net_ipv6_prepare_for_send() on the interface the packet is sent on, so the
 * destination link address is already known by the time it reaches this layer.
 * IPv6 multicast is left unresolved there and is mapped here. IPv4 is different: its
 * destination link address is normally resolved later, in the Ethernet L2 send
 * routine. But the bridge forwards packets to its member ports with the family
 * reset to AF_UNSPEC (so the already-built header of *forwarded* frames is not
 * rebuilt), which also disables that ARP step, leaving the destination
 * unresolved and thus defaulted to broadcast by the Ethernet layer.
 *
 * The member ports cannot resolve on the bridge's behalf either: an ARP reply
 * is addressed to the bridge link address, so a member port would drop it as
 * "not for me". Resolve here, on the bridge interface, where the ARP cache is
 * populated and where a request/reply exchange completes correctly.
 *
 * Returns the packet to forward to the member ports: the original packet once
 * the destination is known, an ARP request packet while resolution is pending,
 * or NULL if nothing should be sent now (packet queued for later or on error).
 */
static struct net_pkt *bridge_resolve_local_dst(struct net_if *bridge, struct net_pkt *pkt)
{
#if defined(CONFIG_NET_IPV6)
	/* The ports no longer see the IPv6 family, so they would send a
	 * multicast destination to the broadcast address: map it here.
	 */
	if (!net_pkt_is_l2_bridged(pkt) &&
	    net_pkt_ll_proto_type(pkt) == NET_ETH_PTYPE_IPV6 &&
	    net_pkt_lladdr_dst(pkt)->len == 0 &&
	    net_ipv6_is_addr_mcast_raw(NET_IPV6_HDR(pkt)->dst)) {
		struct net_eth_addr mac;

		net_eth_ipv6_mcast_to_mac_addr((struct net_in6_addr *)NET_IPV6_HDR(pkt)->dst,
					       &mac);
		(void)net_linkaddr_create(net_pkt_lladdr_dst(pkt), mac.addr, sizeof(mac.addr),
					  NET_LINK_ETHERNET);
		return pkt;
	}
#endif /* CONFIG_NET_IPV6 */

#if defined(CONFIG_NET_IPV4) && defined(CONFIG_NET_ARP)
	struct net_pkt *arp_pkt = NULL;
	int ret;

	/* Only locally originated IPv4 packets need resolving here. Forwarded
	 * (L2 bridged) frames already carry a complete Ethernet header, ARP
	 * frames drive their own destination, and packets whose destination is
	 * already known (broadcast/multicast or a cached neighbor) have a
	 * non-zero link address.
	 */
	if (net_pkt_is_l2_bridged(pkt) ||
	    net_pkt_ll_proto_type(pkt) != NET_ETH_PTYPE_IP ||
	    net_pkt_lladdr_dst(pkt)->len > 0) {
		return pkt;
	}

	/* Broadcast and multicast need no ARP, as in the Ethernet L2 send path.
	 * Without an address yet (e.g. a DHCP discover to 255.255.255.255), ARP
	 * would fail looking for a gateway and drop the packet. The ports send
	 * an unresolved destination to the broadcast address; a multicast one
	 * gets its MAC here, since the ports no longer see the IPv4 family.
	 */
	if (net_ipv4_is_addr_mcast_raw(NET_IPV4_HDR(pkt)->dst)) {
		struct net_eth_addr mac;

		net_eth_ipv4_mcast_to_mac_addr((struct net_in_addr *)NET_IPV4_HDR(pkt)->dst,
					       &mac);
		(void)net_linkaddr_create(net_pkt_lladdr_dst(pkt), mac.addr, sizeof(mac.addr),
					  NET_LINK_ETHERNET);
		return pkt;
	}

	if (net_ipv4_is_addr_bcast_raw(bridge, NET_IPV4_HDR(pkt)->dst)) {
		return pkt;
	}

	ret = net_arp_prepare(pkt, (struct net_in_addr *)NET_IPV4_HDR(pkt)->dst,
			      NULL, &arp_pkt);
	switch (ret) {
	case NET_ARP_COMPLETE:
		/* Destination link address is now filled in pkt. */
		return pkt;
	case NET_ARP_PKT_REPLACED:
		/* The original packet was queued inside ARP pending its
		 * resolution; release our reference and flood the ARP request
		 * instead so the reply comes back to the bridge.
		 */
		net_pkt_unref(pkt);
		return arp_pkt;
	case NET_ARP_PKT_QUEUED:
		/* Appended to an already in-flight request for this address. */
		net_pkt_unref(pkt);
		return NULL;
	default:
		NET_DBG("DROP: IPv4 ARP prepare failed (%d)", ret);
		net_pkt_unref(pkt);
		return NULL;
	}
#else
	ARG_UNUSED(bridge);

	return pkt;
#endif /* CONFIG_NET_IPV4 && CONFIG_NET_ARP */
}

/*
 * For direct TX, send pkt to all ifaces.
 * For forward TX (pkt from an original iface), send to all other ifaces.
 */
static enum net_verdict bridge_iface_send_process(struct net_if *iface,
						  struct net_pkt *pkt)
{
	const struct device *dev = net_if_get_device(iface);
	struct eth_bridge_iface_context *ctx;
	struct net_if *orig_iface;
	struct net_pkt *send_pkt;
	uint32_t fwd_ports = 0U;
	int fwd_iface_num = 0;

	BUILD_ASSERT(NET_ETHERNET_BRIDGE_ETH_INTERFACE_COUNT <= 32,
		     "The port mask holds at most 32 ports");

	NET_ASSERT(dev != NULL);

	ctx = dev->data;

	/* Resolve the destination link address of locally originated
	 * traffic before flooding, otherwise the Ethernet layer defaults it to
	 * broadcast (see bridge_resolve_local_dst).
	 */
	pkt = bridge_resolve_local_dst(iface, pkt);
	if (pkt == NULL) {
		return NET_OK;
	}

	send_pkt = pkt;

	lock_bridge(ctx);

	orig_iface = net_pkt_orig_iface(pkt);

	/* Pick the ports to forward to once, so that a port going down or
	 * changing its state meanwhile cannot make the count below wrong.
	 */
	ARRAY_FOR_EACH(ctx->ports, i) {
		struct net_if *port_iface = ctx->ports[i].iface;

		if (port_iface != NULL && port_iface != orig_iface) {
			/* Skip it if not up or not forwarding */
			if (!net_if_flag_is_set(port_iface, NET_IF_UP) ||
			    atomic_get(&ctx->ports[i].state) != ETH_BRIDGE_PORT_STATE_FORWARDING) {
				continue;
			}

			/* The hardware has forwarded the frame to this port.
			 * Only a frame that the bridge forwards can be one:
			 * a packet of the host is new to the device.
			 */
			if (net_pkt_is_l2_bridged(pkt) && net_pkt_is_hw_forwarded(pkt) &&
			    eth_bridge_port_hw_forwards(orig_iface, port_iface)) {
				continue;
			}

			fwd_ports |= BIT(i);
			fwd_iface_num++;
		}
	}

	if (fwd_iface_num == 0) {
		NET_DBG("DROP: no port to forward to");
		net_pkt_unref(pkt);
		unlock_bridge(ctx);
		return NET_OK;
	}

	/* Forward pkt to other interfaces */
	ARRAY_FOR_EACH(ctx->ports, i) {
		struct net_if *port_iface = ctx->ports[i].iface;

		if ((fwd_ports & BIT(i)) != 0U) {
			/* Clone the packet if we have more than two interfaces in the bridge
			 * because the first send might mess the data part of the message.
			 * A bridged frame already carries its Ethernet header, a locally
			 * originated packet gets it from the port, so let the port reserve
			 * the header space for it.
			 */
			if (fwd_iface_num > 1) {
				if (net_pkt_is_l2_bridged(pkt)) {
					send_pkt = net_pkt_tx_clone_raw(pkt, port_iface, K_NO_WAIT);
				} else {
					send_pkt = net_pkt_tx_clone(pkt, port_iface, K_NO_WAIT);
				}
				if (send_pkt == NULL) {
					NET_DBG("DROP: clone failed");
					break;
				}
			}

			net_pkt_set_family(send_pkt, NET_AF_UNSPEC);
			net_pkt_set_iface(send_pkt, port_iface);
			net_if_queue_tx(port_iface, send_pkt);

			NET_DBG("Send iface %d pkt %p (ref %d)", net_if_get_by_iface(port_iface),
				send_pkt, (int)atomic_get(&send_pkt->atomic_ref));
		}
	}

	/* With more than one port only clones are sent, also when a clone
	 * failed, so the original is ours to free.
	 */
	if (fwd_iface_num > 1) {
		net_pkt_unref(pkt);
	}

	unlock_bridge(ctx);

	return NET_OK;
}

int bridge_iface_send(struct net_if *iface, struct net_pkt *pkt)
{
	if (DEBUG_TX) {
		char str[sizeof("TX iface xx")];

		snprintk(str, sizeof(str), "TX iface %d",
			 net_if_get_by_iface(net_pkt_iface(pkt)));

		net_pkt_hexdump(pkt, str);
	}

	(void)bridge_iface_send_process(iface, pkt);

	return 0;
}

static enum net_verdict bridge_iface_recv(struct net_if *iface, struct net_pkt *pkt)
{
	const struct device *dev = net_if_get_device(iface);
	struct eth_bridge_iface_context *ctx;

	NET_ASSERT(dev != NULL);

	ctx = dev->data;

	if (DEBUG_RX) {
		char str[sizeof("RX bridge xx")];

		snprintk(str, sizeof(str), "RX bridge %d", net_if_get_by_iface(iface));
		net_pkt_hexdump(pkt, str);
	}

	if (!ctx->status) {
		NET_DBG("Bridge interface %d not active", net_if_get_by_iface(iface));
		return NET_DROP;
	}

	return NET_CONTINUE;
}

/* We cannot attach the bridge interface to Ethernet interface because
 * the attachment can be done to only one Ethernet interface and we
 * need to "attach" at least two Ethernet interfaces to the bridge interface.
 * So we return -ENOTSUP here so that the attachment fails if it is tried.
 */
static int bridge_iface_attach(struct net_if *br,
			       struct net_if *iface)
{
	ARG_UNUSED(br);
	ARG_UNUSED(iface);

	return -ENOTSUP;
}

static DEVICE_API(virtual_interface, bridge_iface_api) = {
	.iface_api.init = bridge_iface_init,

	.get_capabilities = bridge_get_capabilities,
	.start = bridge_iface_start,
	.stop = bridge_iface_stop,
	.send = bridge_iface_send,
	.recv = bridge_iface_recv,
	.attach = bridge_iface_attach,
};

#define ETH_DEFINE_BRIDGE(x, _)						\
	static struct eth_bridge_iface_context bridge_context_data_##x;	\
									\
	NET_VIRTUAL_INTERFACE_INIT_INSTANCE(bridge_##x,			\
					    "BRIDGE_" #x,		\
					    x,				\
					    NULL,			\
					    NULL,			\
					    &bridge_context_data_##x,	\
					    NULL, /* config */		\
					    CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, \
					    &bridge_iface_api,		\
					    NET_ETH_MTU)		\
									\
	static struct eth_bridge_iface_context bridge_context_data_##x = { \
		.iface = NET_IF_GET(bridge_##x, x),			\
		.id = x,						\
	};

LISTIFY(CONFIG_NET_ETHERNET_BRIDGE_COUNT, ETH_DEFINE_BRIDGE, (;), _);

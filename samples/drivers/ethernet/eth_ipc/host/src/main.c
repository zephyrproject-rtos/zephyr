/*
 * Copyright (c) 2026 Mario Paja
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Host core: bridge the Ethernet port with the IPC Ethernet link to the
 * remote core, so the remote core appears on the LAN with its own MAC and IP
 * address. The host itself gets an address by DHCP on the bridge interface.
 */

#include <zephyr/kernel.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/ethernet_bridge.h>
#include <zephyr/net/virtual.h>
#include <zephyr/net/dhcpv4.h>
#include <zephyr/net/net_mgmt.h>

static struct net_if *bridge;
static struct net_if *ports[2];
static int port_count;
static struct net_mgmt_event_callback mgmt_cb;

static void find_iface(struct net_if *iface, void *user_data)
{
	ARG_UNUSED(user_data);

	if (net_if_l2(iface) == &NET_L2_GET_NAME(ETHERNET) && port_count < ARRAY_SIZE(ports)) {
		ports[port_count++] = iface;
	} else if (net_if_l2(iface) == &NET_L2_GET_NAME(VIRTUAL) &&
		   ((net_virtual_get_iface_capabilities(iface) & VIRTUAL_INTERFACE_BRIDGE) != 0)) {
		bridge = iface;
	} else {
		/* neither a port nor the bridge */
	}
}

static void addr_added(struct net_mgmt_event_callback *cb, uint64_t event, struct net_if *iface)
{
	char buf[NET_IPV4_ADDR_LEN];

	ARG_UNUSED(cb);
	ARG_UNUSED(event);

	ARRAY_FOR_EACH(iface->config.ip.ipv4->unicast, i) {
		struct net_if_addr *a = &iface->config.ip.ipv4->unicast[i].ipv4;

		if ((a->is_used != 0U) && (a->addr_type == NET_ADDR_DHCP)) {
			printk("host: bridge address %s\n",
			       net_addr_ntop(NET_AF_INET, &a->address.in_addr, buf, sizeof(buf)));
		}
	}
}

int main(void)
{
	int ret;

	net_if_foreach(find_iface, NULL);
	if (bridge == NULL || port_count != 2) {
		printk("host: need a bridge and 2 Ethernet ports (found %d)\n", port_count);
		return 0;
	}

	for (int i = 0; i < port_count; i++) {
		ret = eth_bridge_iface_add(bridge, ports[i]);
		printk("host: bridge port %s: %d\n", net_if_get_device(ports[i])->name, ret);
	}
	ret = net_if_up(bridge);
	printk("host: bridge up: %d\n", ret);

	net_mgmt_init_event_callback(&mgmt_cb, addr_added, NET_EVENT_IPV4_ADDR_ADD);
	net_mgmt_add_event_callback(&mgmt_cb);
	net_dhcpv4_start(bridge);
	return 0;
}

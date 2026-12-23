/*
 * Copyright (c) 2026 Mario Paja
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Remote core: network access through the host's bridge. Gets its own address
 * by DHCP on the IPC Ethernet link and answers ping.
 */

#include <zephyr/kernel.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/dhcpv4.h>
#include <zephyr/net/net_mgmt.h>

static struct net_mgmt_event_callback mgmt_cb;

static void addr_added(struct net_mgmt_event_callback *cb, uint64_t event, struct net_if *iface)
{
	char buf[NET_IPV4_ADDR_LEN];

	ARG_UNUSED(cb);
	ARG_UNUSED(event);

	ARRAY_FOR_EACH(iface->config.ip.ipv4->unicast, i) {
		struct net_if_addr *a = &iface->config.ip.ipv4->unicast[i].ipv4;

		if ((a->is_used != 0U) && (a->addr_type == NET_ADDR_DHCP)) {
			printk("remote: address %s\n",
			       net_addr_ntop(NET_AF_INET, &a->address.in_addr, buf, sizeof(buf)));
		}
	}
}

int main(void)
{
	net_mgmt_init_event_callback(&mgmt_cb, addr_added, NET_EVENT_IPV4_ADDR_ADD);
	net_mgmt_add_event_callback(&mgmt_cb);
	net_dhcpv4_start(net_if_get_default());
	printk("remote: DHCP started\n");
	return 0;
}

/* main.c - IPv4 route tests */

/*
 * Copyright (c) 2016 Intel Corporation
 * Copyright (c) 2025 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(net_test, CONFIG_NET_IPV4_ROUTE_LOG_LEVEL);

#include <errno.h>

#include <zephyr/ztest.h>

#include <zephyr/net/ethernet.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_context.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/virtual.h>

#include "route_ipv4.h"
#include "arp.h"
#include "ipv4.h"

static struct net_in_addr my_addr = { .s4_addr = { 192, 0, 2, 1 } };
static struct net_in_addr my_addr_alt = { .s4_addr = { 192, 0, 3, 1 } };
static struct net_in_addr iface_netmask = { .s4_addr = { 255, 255, 255, 0 } };
static struct net_in_addr peer_addr = { .s4_addr = { 198, 51, 100, 3 } };
static struct net_in_addr peer_addr_alt = { .s4_addr = { 198, 51, 100, 4 } };
static struct net_in_addr dest_addr = { .s4_addr = { 203, 0, 113, 7 } };
static struct net_in_addr dest_addr_iface0 = { .s4_addr = { 203, 0, 113, 10 } };
static struct net_in_addr dest_addr_iface1 = { .s4_addr = { 203, 0, 113, 11 } };
static struct net_in_addr dest_addr_override = { .s4_addr = { 192, 0, 3, 77 } };
static struct net_in_addr default_route_addr = { .s4_addr = { 0, 0, 0, 0 } };
static struct net_in_addr default_route_dest = { .s4_addr = { 198, 18, 0, 1 } };
static struct net_in_addr gateway_addr = { .s4_addr = { 192, 0, 2, 2 } };
static struct net_in_addr gateway_addr_alt = { .s4_addr = { 192, 0, 3, 2 } };
static struct net_in_addr subnet_addr = { .s4_addr = { 198, 51, 100, 99 } };
static struct net_in_addr subnet_prefix = { .s4_addr = { 198, 51, 100, 0 } };
static struct net_in_addr subnet_dest_addr = { .s4_addr = { 198, 51, 100, 42 } };
static struct net_in_addr forward_src_addr = { .s4_addr = { 198, 51, 100, 200 } };
static struct net_in_addr onlink_dest_addr_alt = { .s4_addr = { 192, 0, 3, 50 } };
static struct net_in_addr onlink_input_dest = { .s4_addr = { 192, 0, 3, 60 } };
static struct net_in_addr offlink_dest_addr = { .s4_addr = { 203, 0, 113, 200 } };
static struct net_in_addr onlink_same_iface_dest = { .s4_addr = { 192, 0, 2, 50 } };
static struct net_in_addr my_subnet_bcast = { .s4_addr = { 192, 0, 2, 255 } };
/* Tunnel subnet of the VPN interface, and an off-link address (for example the VPN
 * peer endpoint) that shares a longer prefix with the tunnel address than with the
 * addresses of the Ethernet interfaces.
 */
static struct net_in_addr vpn_addr = { .s4_addr = { 10, 77, 0, 20 } };
static struct net_in_addr vpn_peer_addr = { .s4_addr = { 10, 77, 0, 1 } };
static struct net_in_addr vpn_endpoint_addr = { .s4_addr = { 11, 0, 0, 1 } };
static struct net_in_addr my_subnet_bcast_alt = { .s4_addr = { 192, 0, 3, 255 } };
static struct net_eth_addr onlink_input_lladdr = { { 0x02, 0x00, 0x5e, 0x00, 0x53, 0x60 } };
static struct net_eth_addr onlink_same_iface_lladdr = { { 0x02, 0x00, 0x5e, 0x00, 0x53, 0x50 } };
static struct net_eth_addr gateway_lladdr = { { 0x02, 0x00, 0x5e, 0x00, 0x53, 0x10 } };
static struct net_eth_addr gateway_lladdr_alt = { { 0x02, 0x00, 0x5e, 0x00, 0x53, 0x11 } };

static struct net_if *my_iface;
static struct net_if *my_iface_alt;
static struct net_if *vpn_iface;
static struct net_route_entry *route_entry;
static struct net_in_addr sent_ll_resolve_addr;
static bool sent_ll_resolve_addr_set;
static bool sent_pkt_seen;
static uint16_t sent_ll_proto_type;
static bool sent_arp_request_seen;
static struct net_if *sent_iface;
static struct net_if *sent_orig_iface;
static bool sent_forwarding;
static bool sent_chksum_done;
static uint8_t sent_ipv4_ttl;
static bool sent_ipv4_chksum_ok;

K_SEM_DEFINE(wait_data, 0, UINT_MAX);

#define WAIT_TIME K_MSEC(250)

#define MAX_ROUTES CONFIG_NET_IPV4_MAX_ROUTES
static struct net_route_entry *test_routes[MAX_ROUTES];
static struct net_in_addr dest_addresses[MAX_ROUTES];

struct net_route_test {
	uint8_t mac_addr[sizeof(struct net_eth_addr)];
	struct net_linkaddr ll_addr;
};

static int net_route_dev_init(const struct device *dev)
{
	ARG_UNUSED(dev);

	return 0;
}

static uint8_t *net_route_get_mac(const struct device *dev)
{
	struct net_route_test *route = dev->data;

	if (route->mac_addr[2] == 0x00U) {
		route->mac_addr[0] = 0x00U;
		route->mac_addr[1] = 0x00U;
		route->mac_addr[2] = 0x5EU;
		route->mac_addr[3] = 0x00U;
		route->mac_addr[4] = 0x53U;
		route->mac_addr[5] = 0x01U;
	}

	memcpy(route->ll_addr.addr, route->mac_addr, sizeof(route->mac_addr));
	route->ll_addr.len = sizeof(route->mac_addr);

	return route->mac_addr;
}

static void net_route_iface_init(struct net_if *iface)
{
	uint8_t *mac = net_route_get_mac(net_if_get_device(iface));

	net_if_set_link_addr(iface, mac, sizeof(struct net_eth_addr),
			     NET_LINK_ETHERNET);

	ethernet_init(iface);
}

static uint16_t ipv4_checksum(const uint8_t *data, size_t len)
{
	uint32_t sum = 0U;

	for (size_t i = 0; i < len; i += 2U) {
		sum += ((uint16_t)data[i] << 8) | data[i + 1];
	}

	while ((sum >> 16U) != 0U) {
		sum = (sum & 0xFFFFU) + (sum >> 16U);
	}

	return net_htons((uint16_t)(~sum & 0xFFFFU));
}

/* Verify the header checksum over the full header, options included */
static bool forwarded_ipv4_chksum_ok(struct net_pkt *pkt)
{
	uint8_t hdr[NET_IPV4H_LEN + NET_IPV4_HDR_OPTNS_MAX_LEN];
	struct net_pkt_cursor backup;
	size_t hdr_len;
	bool ok = false;

	net_pkt_cursor_backup(pkt, &backup);
	net_pkt_cursor_init(pkt);

	if (net_pkt_skip(pkt, sizeof(struct net_eth_hdr)) == 0 &&
	    net_pkt_read(pkt, hdr, NET_IPV4H_LEN) == 0) {
		hdr_len = (hdr[0] & 0x0FU) * 4U;

		if (hdr_len >= NET_IPV4H_LEN &&
		    net_pkt_read(pkt, &hdr[NET_IPV4H_LEN], hdr_len - NET_IPV4H_LEN) == 0) {
			ok = ipv4_checksum(hdr, hdr_len) == 0U;
		}
	}

	net_pkt_cursor_restore(pkt, &backup);

	return ok;
}

static int tester_send(const struct device *dev, struct net_pkt *pkt)
{
	NET_PKT_DATA_ACCESS_CONTIGUOUS_DEFINE(ipv4_access, struct net_ipv4_hdr);
	const struct net_in_addr *resolve_addr;
	struct net_pkt_cursor backup;
	struct net_ipv4_hdr *hdr;
	size_t ip_offset = sizeof(struct net_eth_hdr);

	sent_pkt_seen = true;
	sent_iface = net_if_lookup_by_dev(dev);
	sent_orig_iface = net_pkt_orig_iface(pkt);
	sent_forwarding = net_pkt_forwarding(pkt);
	sent_chksum_done = net_pkt_is_chksum_done(pkt);
	sent_ll_proto_type = net_pkt_ll_proto_type(pkt);
	sent_arp_request_seen = false;
	sent_ipv4_ttl = sent_forwarding ? net_pkt_ipv4_ttl(pkt) : 0U;
	sent_ipv4_chksum_ok = sent_forwarding &&
			      net_pkt_ll_proto_type(pkt) == NET_ETH_PTYPE_IP &&
			      forwarded_ipv4_chksum_ok(pkt);

	resolve_addr = net_pkt_ipv4_ll_resolve_addr(pkt);
	if (resolve_addr != NULL) {
		net_ipaddr_copy(&sent_ll_resolve_addr, resolve_addr);
		sent_ll_resolve_addr_set = true;
	} else {
		sent_ll_resolve_addr_set = false;
	}

	if (net_pkt_ll_proto_type(pkt) == NET_ETH_PTYPE_ARP &&
	    net_pkt_get_len(pkt) >= sizeof(struct net_eth_hdr)) {
		sent_arp_request_seen = true;
	} else if (!sent_forwarding &&
		   net_pkt_ll_proto_type(pkt) == NET_ETH_PTYPE_IP &&
		   net_pkt_get_len(pkt) >= sizeof(struct net_ipv4_hdr)) {
		if (net_pkt_get_len(pkt) >= ip_offset + sizeof(struct net_ipv4_hdr)) {
			ip_offset = sizeof(struct net_eth_hdr);
		} else {
			ip_offset = 0U;
		}

		net_pkt_cursor_backup(pkt, &backup);
		net_pkt_cursor_init(pkt);
		if (net_pkt_skip(pkt, ip_offset) == 0) {
			hdr = (struct net_ipv4_hdr *)net_pkt_get_data(pkt, &ipv4_access);
			if (hdr != NULL) {
				sent_ipv4_ttl = hdr->ttl;
			}
		}
		net_pkt_cursor_restore(pkt, &backup);
	}

	k_sem_give(&wait_data);

	return 0;
}

static void drain_wait_data(void)
{
	while (k_sem_take(&wait_data, K_NO_WAIT) == 0) {
	}
}

static void reset_send_state(void)
{
	sent_pkt_seen = false;
	sent_ll_resolve_addr_set = false;
	sent_ll_proto_type = 0U;
	sent_arp_request_seen = false;
	sent_iface = NULL;
	sent_orig_iface = NULL;
	sent_forwarding = false;
	sent_ipv4_ttl = 0U;
	sent_ipv4_chksum_ok = false;
}

static uint16_t ipv4_header_checksum(const struct net_ipv4_hdr *hdr)
{
	return ipv4_checksum((const uint8_t *)hdr, sizeof(*hdr));
}

static struct net_route_test net_route_data = {
	.mac_addr = { 0x00U, 0x00U, 0x5EU, 0x00U, 0x53U, 0x01U },
};
static struct net_route_test net_route_data_alt = {
	.mac_addr = { 0x00U, 0x00U, 0x5EU, 0x00U, 0x53U, 0x02U },
};

static DEVICE_API(ethernet, net_route_if_api) = {
	.iface_api.init = net_route_iface_init,
	.send = tester_send,
};

#define _ETH_L2_LAYER ETHERNET_L2
#define _ETH_L2_CTX_TYPE NET_L2_GET_CTX_TYPE(ETHERNET_L2)

NET_DEVICE_INIT_INSTANCE(net_route_test, "net_route_test", host,
			 net_route_dev_init, NULL,
			 &net_route_data, NULL,
			 CONFIG_KERNEL_INIT_PRIORITY_DEFAULT,
			 &net_route_if_api, _ETH_L2_LAYER,
			 _ETH_L2_CTX_TYPE, 127);

NET_DEVICE_INIT_INSTANCE(net_route_test_alt, "net_route_test_alt", host_alt,
			 net_route_dev_init, NULL,
			 &net_route_data_alt, NULL,
			 CONFIG_KERNEL_INIT_PRIORITY_DEFAULT,
			 &net_route_if_api, _ETH_L2_LAYER,
			 _ETH_L2_CTX_TYPE, 127);

static void vpn_iface_init(struct net_if *iface)
{
	ARG_UNUSED(iface);
}

static enum virtual_interface_caps vpn_get_capabilities(struct net_if *iface)
{
	ARG_UNUSED(iface);

	return VIRTUAL_INTERFACE_VPN;
}

static int vpn_send(struct net_if *iface, struct net_pkt *pkt)
{
	ARG_UNUSED(iface);
	ARG_UNUSED(pkt);

	return -ENOTSUP;
}

static DEVICE_API(virtual_interface, vpn_iface_api) = {
	.iface_api.init = vpn_iface_init,
	.get_capabilities = vpn_get_capabilities,
	.send = vpn_send,
};

NET_VIRTUAL_INTERFACE_INIT(net_route_test_vpn, "net_route_test_vpn", NULL, NULL, NULL, NULL,
			   CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &vpn_iface_api, NET_IPV4_MTU);

static void test_init(void)
{
	struct net_if_addr *ifaddr;

	my_iface = net_if_lookup_by_dev(DEVICE_GET(net_route_test));
	zassert_not_null(my_iface, "Interface is NULL");

	ifaddr = net_if_ipv4_addr_add(my_iface, &my_addr, NET_ADDR_MANUAL, 0);
	zassert_not_null(ifaddr, "Cannot add IPv4 address");
	ifaddr->addr_state = NET_ADDR_PREFERRED;
	zassert_true(net_if_ipv4_set_netmask_by_addr(my_iface, &my_addr, &iface_netmask),
		     "Cannot set IPv4 netmask");

	my_iface_alt = net_if_lookup_by_dev(DEVICE_GET(net_route_test_alt));
	zassert_not_null(my_iface_alt, "Alt interface is NULL");

	ifaddr = net_if_ipv4_addr_add(my_iface_alt, &my_addr_alt, NET_ADDR_MANUAL, 0);
	zassert_not_null(ifaddr, "Cannot add alt IPv4 address");
	ifaddr->addr_state = NET_ADDR_PREFERRED;
	zassert_true(net_if_ipv4_set_netmask_by_addr(my_iface_alt, &my_addr_alt,
						     &iface_netmask),
		     "Cannot set alt IPv4 netmask");

	vpn_iface = net_if_lookup_by_dev(DEVICE_GET(net_route_test_vpn));
	zassert_not_null(vpn_iface, "VPN interface is NULL");

	for (int i = 0; i < MAX_ROUTES; i++) {
		dest_addresses[i].s4_addr[0] = 203U;
		dest_addresses[i].s4_addr[1] = 0U;
		dest_addresses[i].s4_addr[2] = 113U;
		dest_addresses[i].s4_addr[3] = (uint8_t)(i + 1);
	}
}

static void send_routed_ipv4_packet(struct net_in_addr *dst,
				    struct net_in_addr *src,
				    struct net_if *expected_iface,
				    struct net_in_addr *expected_nexthop,
				    struct net_eth_addr *expected_lladdr)
{
	struct net_route_entry *route;
	struct net_in_addr *nexthop;
	struct net_ipv4_hdr *hdr;
	struct net_pkt *pkt;

	zassert_true(net_route_ipv4_get_info(NULL, dst, &route, &nexthop),
		     "Route info lookup failed");
	zassert_not_null(route, "Missing route entry");
	zassert_equal_ptr(route->iface, expected_iface,
			  "Route selected wrong interface");
	zassert_not_null(nexthop, "Missing nexthop");
	zassert_true(net_ipv4_addr_cmp(nexthop, expected_nexthop),
		     "Route selected wrong nexthop");

	sent_pkt_seen = false;
	sent_ll_resolve_addr_set = false;
	sent_ll_proto_type = 0U;
	sent_arp_request_seen = false;
	sent_iface = NULL;

	pkt = net_pkt_alloc_with_buffer(my_iface, sizeof(struct net_ipv4_hdr),
					NET_AF_INET, 0, K_NO_WAIT);
	zassert_not_null(pkt, "Packet alloc failed");

	net_pkt_set_ll_proto_type(pkt, NET_ETH_PTYPE_IP);

	hdr = (struct net_ipv4_hdr *)net_buf_add(pkt->buffer,
						 sizeof(struct net_ipv4_hdr));
	zassert_not_null(hdr, "Cannot reserve IPv4 header");

	hdr->ttl = 2U;
	net_ipv4_addr_copy_raw(hdr->src, src->s4_addr);
	net_ipv4_addr_copy_raw(hdr->dst, dst->s4_addr);

	net_pkt_set_orig_iface(pkt, net_pkt_iface(pkt));
	net_pkt_set_iface(pkt, route->iface);
	(void)net_linkaddr_set(net_pkt_lladdr_src(pkt),
			       net_if_get_link_addr(route->iface)->addr,
			       sizeof(struct net_eth_addr));
	(void)net_linkaddr_set(net_pkt_lladdr_dst(pkt),
			       (const uint8_t *)expected_lladdr,
			       sizeof(struct net_eth_addr));

	zassert_ok(net_send_data(pkt), "Packet send failed");
	zassert_true(sent_pkt_seen, "Packet was not sent");
	zassert_equal_ptr(sent_iface, expected_iface,
			  "Packet was sent via wrong interface");
	zassert_equal(sent_ll_proto_type, NET_ETH_PTYPE_IP,
		      "Expected the routed IPv4 packet to be sent");
	zassert_false(sent_arp_request_seen,
		      "Unexpected ARP request while gateway was cached");
}

static void test_route_ipv4_add(void)
{
	route_entry = net_route_ipv4_add(my_iface, &dest_addr, 32,
					 &peer_addr, NET_ROUTE_INFINITE_LIFETIME,
					 NET_ROUTE_PREFERENCE_LOW);

	zassert_not_null(route_entry, "Route add failed");
}

static void test_route_ipv4_update(void)
{
	struct net_route_entry *update_entry;

	update_entry = net_route_ipv4_add(my_iface, &dest_addr, 32,
					  &peer_addr, NET_ROUTE_INFINITE_LIFETIME,
					  NET_ROUTE_PREFERENCE_LOW);
	zassert_equal_ptr(update_entry, route_entry, "Route update failed");
}

static void test_route_ipv4_del(void)
{
	zassert_ok(net_route_ipv4_del(route_entry), "Route del failed");
}

static void test_route_ipv4_del_again(void)
{
	zassert_true(net_route_ipv4_del(route_entry) < 0, "Route del again failed");
}

static void test_route_ipv4_get_nexthop(void)
{
	struct net_in_addr *nexthop;

	nexthop = net_route_ipv4_get_nexthop(route_entry);
	zassert_not_null(nexthop, "Route get nexthop failed");
	zassert_true(net_ipv4_addr_cmp(nexthop, &peer_addr),
		     "Route nexthop does not match");
}

static void test_route_ipv4_lookup_ok(void)
{
	zassert_not_null(net_route_ipv4_lookup(my_iface, &dest_addr),
			 "Route lookup failed");
}

static void test_route_ipv4_lookup_fail(void)
{
	zassert_is_null(net_route_ipv4_lookup(my_iface, &peer_addr),
			"Route lookup unexpectedly succeeded");
}

static void test_route_ipv4_del_nexthop(void)
{
	int ret = net_route_ipv4_del_by_nexthop(my_iface, &peer_addr);

	zassert_true(ret > 0, "Route del nexthop failed");
}

static void test_route_ipv4_del_nexthop_again(void)
{
	int ret = net_route_ipv4_del_by_nexthop(my_iface, &peer_addr);

	zassert_true(ret < 0, "Route del nexthop again failed");
}

static void test_route_ipv4_add_many(void)
{
	for (int i = 0; i < MAX_ROUTES; i++) {
		test_routes[i] = net_route_ipv4_add(my_iface, &dest_addresses[i], 32,
						    &peer_addr, NET_ROUTE_INFINITE_LIFETIME,
						    NET_ROUTE_PREFERENCE_LOW);
		zassert_not_null(test_routes[i], "Route add failed");
	}
}

static void test_route_ipv4_del_many(void)
{
	for (int i = 0; i < MAX_ROUTES; i++) {
		zassert_ok(net_route_ipv4_del(test_routes[i]), "Route del failed");
	}
}

static void test_route_ipv4_lifetime(void)
{
	route_entry = net_route_ipv4_add(my_iface, &dest_addr, 32,
					 &peer_addr, NET_ROUTE_INFINITE_LIFETIME,
					 NET_ROUTE_PREFERENCE_LOW);
	zassert_not_null(route_entry, "Route add failed");

	net_route_ipv4_update_lifetime(route_entry, 1U);
	k_sleep(K_MSEC(1200));

	zassert_is_null(net_route_ipv4_lookup(my_iface, &dest_addr),
			"Route did not expire");
}

static void test_route_ipv4_preference(void)
{
	struct net_route_entry *update_entry;
	struct net_in_addr *nexthop;

	route_entry = net_route_ipv4_add(my_iface, &dest_addr, 32,
					 &peer_addr, NET_ROUTE_INFINITE_LIFETIME,
					 NET_ROUTE_PREFERENCE_LOW);
	zassert_not_null(route_entry, "Route add failed");

	update_entry = net_route_ipv4_add(my_iface, &dest_addr, 32,
					  &peer_addr_alt, NET_ROUTE_INFINITE_LIFETIME,
					  NET_ROUTE_PREFERENCE_MEDIUM);
	zassert_not_null(update_entry, "Preference update failed");

	nexthop = net_route_ipv4_get_nexthop(update_entry);
	zassert_not_null(nexthop, "Missing nexthop after preference update");
	zassert_true(net_ipv4_addr_cmp(nexthop, &peer_addr_alt),
		     "Higher preference route did not replace nexthop");

	update_entry = net_route_ipv4_add(my_iface, &dest_addr, 32,
					  &peer_addr, NET_ROUTE_INFINITE_LIFETIME,
					  NET_ROUTE_PREFERENCE_LOW);
	zassert_is_null(update_entry, "Low preference route overwrote better route");

	nexthop = net_route_ipv4_get_nexthop(route_entry);
	zassert_not_null(nexthop, "Missing nexthop after low preference add");
	zassert_true(net_ipv4_addr_cmp(nexthop, &peer_addr_alt),
		     "Low preference route changed nexthop");

	zassert_ok(net_route_ipv4_del(route_entry), "Route del failed");
}

static void test_route_ipv4_onlink_subnet(void)
{
	struct net_route_entry *entry;
	struct net_route_entry *update_entry;
	struct net_route_entry *lookup;
	struct net_in_addr *nexthop;
	struct net_route_entry *info_route;
	struct net_in_addr *info_nexthop;

	entry = net_route_ipv4_add(my_iface, &subnet_addr, 24, NULL,
				   NET_ROUTE_INFINITE_LIFETIME,
				   NET_ROUTE_PREFERENCE_MEDIUM);
	zassert_not_null(entry, "On-link route add failed");

	update_entry = net_route_ipv4_add(my_iface, &subnet_addr, 24, NULL,
					  NET_ROUTE_INFINITE_LIFETIME,
					  NET_ROUTE_PREFERENCE_MEDIUM);
	zassert_equal_ptr(update_entry, entry,
			  "On-link route update should reuse the existing route");

	lookup = net_route_ipv4_lookup(my_iface, &subnet_dest_addr);
	zassert_equal_ptr(lookup, entry, "On-link subnet lookup failed");
	zassert_equal(entry->addr.in_addr.s_addr, subnet_prefix.s_addr,
		      "Stored route prefix was not normalized");

	nexthop = net_route_ipv4_get_nexthop(entry);
	zassert_is_null(nexthop, "On-link route should not have a nexthop");

	zassert_true(net_route_ipv4_get_info(my_iface, &subnet_dest_addr,
					     &info_route, &info_nexthop),
		     "On-link route info lookup failed");
	zassert_equal_ptr(info_route, entry, "Route info returned wrong route");
	zassert_not_null(info_nexthop, "On-link route should resolve via destination");
	zassert_true(net_ipv4_addr_cmp(info_nexthop, &subnet_dest_addr),
		     "On-link route should use destination address for ARP");

	zassert_equal(net_route_ipv4_del_by_nexthop(my_iface, &peer_addr), -ENOENT,
		      "Deleting by nexthop should ignore on-link route");
	zassert_ok(net_route_ipv4_del(entry), "On-link route del failed");
}

static void test_route_ipv4_default_route(void)
{
	struct net_route_entry *entry;
	struct net_route_entry *lookup;
	struct net_route_entry *info_route;
	struct net_in_addr *nexthop;
	struct net_in_addr *info_nexthop;

	entry = net_route_ipv4_add(my_iface, &default_route_addr, 0,
				   &gateway_addr, NET_ROUTE_INFINITE_LIFETIME,
				   NET_ROUTE_PREFERENCE_MEDIUM);
	zassert_not_null(entry, "Default route add failed");
	zassert_true(net_ipv4_addr_cmp(&entry->addr.in_addr, &default_route_addr),
		     "Stored default route prefix was not normalized");

	nexthop = net_route_ipv4_get_nexthop(entry);
	zassert_not_null(nexthop, "Default route should have a nexthop");
	zassert_true(net_ipv4_addr_cmp(nexthop, &gateway_addr),
		     "Default route nexthop mismatch");

	lookup = net_route_ipv4_lookup(my_iface, &default_route_dest);
	zassert_equal_ptr(lookup, entry, "Default route lookup failed");

	zassert_true(net_route_ipv4_get_info(my_iface, &default_route_dest,
					     &info_route, &info_nexthop),
		     "Default route info lookup failed");
	zassert_equal_ptr(info_route, entry, "Route info returned wrong default route");
	zassert_not_null(info_nexthop, "Default route should return a nexthop");
	zassert_true(net_ipv4_addr_cmp(info_nexthop, &gateway_addr),
		     "Route info returned wrong default-route nexthop");

	zassert_ok(net_route_ipv4_del(entry), "Default route del failed");
}

static void test_route_ipv4_packet_arp_handoff(void)
{
	struct net_ipv4_hdr *hdr;
	struct net_pkt *pkt;

	sent_pkt_seen = false;
	sent_ll_resolve_addr_set = false;
	sent_ll_proto_type = 0U;
	sent_arp_request_seen = false;

	pkt = net_pkt_alloc_with_buffer(my_iface, sizeof(struct net_ipv4_hdr),
					NET_AF_INET, 0, K_NO_WAIT);
	zassert_not_null(pkt, "Packet alloc failed");

	net_pkt_set_ll_proto_type(pkt, NET_ETH_PTYPE_IP);

	hdr = (struct net_ipv4_hdr *)net_buf_add(pkt->buffer,
						 sizeof(struct net_ipv4_hdr));
	zassert_not_null(hdr, "Cannot reserve IPv4 header");

	hdr->ttl = 2U;
	net_ipv4_addr_copy_raw(hdr->src, my_addr.s4_addr);
	net_ipv4_addr_copy_raw(hdr->dst, dest_addr.s4_addr);

	zassert_ok(net_route_ipv4_packet(pkt, &gateway_addr), "Route packet failed");
	zassert_true(sent_pkt_seen, "Packet was not sent");
	zassert_equal(sent_ll_proto_type, NET_ETH_PTYPE_ARP,
		      "Expected an ARP request to be sent");
	zassert_false(sent_ll_resolve_addr_set,
		      "ARP request packet should not carry routed resolve metadata");
	zassert_true(sent_arp_request_seen, "ARP request was not captured");
	zassert_ok(net_arp_clear_pending(my_iface, &gateway_addr),
		   "Original routed packet was not queued pending ARP");
}

static void test_route_ipv4_packet_without_iface(void)
{
	struct net_ipv4_hdr *hdr;
	struct net_pkt *pkt;

	pkt = net_pkt_alloc_with_buffer(my_iface, sizeof(struct net_ipv4_hdr),
					NET_AF_INET, 0, K_NO_WAIT);
	zassert_not_null(pkt, "Packet alloc failed");

	hdr = (struct net_ipv4_hdr *)net_buf_add(pkt->buffer,
						 sizeof(struct net_ipv4_hdr));
	zassert_not_null(hdr, "Cannot reserve IPv4 header");

	hdr->ttl = 1U;
	net_ipv4_addr_copy_raw(hdr->src, my_addr.s4_addr);
	net_ipv4_addr_copy_raw(hdr->dst, dest_addr.s4_addr);

	net_pkt_set_iface(pkt, NULL);

	zassert_equal(net_route_ipv4_packet(pkt, &gateway_addr), -EINVAL,
		      "IPv4 route packet should reject missing iface");

	net_pkt_unref(pkt);
}

static void test_route_ipv4_packet_multi_iface(void)
{
	struct net_route_entry *route_iface0;
	struct net_route_entry *route_iface1;

	route_iface0 = net_route_ipv4_add(my_iface, &dest_addr_iface0, 32,
					  &gateway_addr, NET_ROUTE_INFINITE_LIFETIME,
					  NET_ROUTE_PREFERENCE_MEDIUM);
	zassert_not_null(route_iface0, "Interface 0 route add failed");

	route_iface1 = net_route_ipv4_add(my_iface_alt, &dest_addr_iface1, 32,
					  &gateway_addr_alt, NET_ROUTE_INFINITE_LIFETIME,
					  NET_ROUTE_PREFERENCE_MEDIUM);
	zassert_not_null(route_iface1, "Interface 1 route add failed");

	send_routed_ipv4_packet(&dest_addr_iface0, &my_addr, my_iface, &gateway_addr,
				    &gateway_lladdr);
	send_routed_ipv4_packet(&dest_addr_iface1, &my_addr, my_iface_alt,
				    &gateway_addr_alt, &gateway_lladdr_alt);

	zassert_ok(net_route_ipv4_del(route_iface0), "Interface 0 route del failed");
	zassert_ok(net_route_ipv4_del(route_iface1), "Interface 1 route del failed");
}

static void test_route_ipv4_host_route_overrides_normal_iface(void)
{
	struct net_route_entry *route_override;
	struct net_if *normal_iface = my_iface_alt;

	zassert_true(net_if_ipv4_addr_onlink(&normal_iface, &dest_addr_override),
		     "Override destination should be on-link");
	zassert_equal_ptr(normal_iface, my_iface_alt,
			  "Override destination should normally use alt iface");

	route_override = net_route_ipv4_add(my_iface, &dest_addr_override, 32,
					    &gateway_addr, NET_ROUTE_INFINITE_LIFETIME,
					    NET_ROUTE_PREFERENCE_HIGH);
	zassert_not_null(route_override, "Override route add failed");

	send_routed_ipv4_packet(&dest_addr_override, &my_addr, my_iface,
				    &gateway_addr, &gateway_lladdr);

	zassert_ok(net_route_ipv4_del(route_override), "Override route del failed");
}

static void test_route_ipv4_select_src_iface_uses_explicit_route(void)
{
	const struct net_in_addr *src_addr;
	struct net_if *iface;
	struct net_route_entry *route;

	net_if_ipv4_set_gw(my_iface, &gateway_addr);

	route = net_route_ipv4_add(my_iface_alt, &dest_addr_iface1, 32,
				   &gateway_addr_alt, NET_ROUTE_INFINITE_LIFETIME,
				   NET_ROUTE_PREFERENCE_HIGH);
	zassert_not_null(route, "Selection route add failed");

	src_addr = net_if_ipv4_select_src_addr(NULL, &dest_addr_iface1);
	zassert_false(src_addr == net_ipv4_unspecified_address(),
		      "Source address selection failed");
	zassert_true(net_ipv4_addr_cmp(src_addr, &my_addr_alt),
		     "Source address should come from the routed interface");

	iface = net_if_ipv4_select_src_iface(&dest_addr_iface1);
	zassert_equal_ptr(iface, my_iface_alt,
			  "Explicit host route should select alt interface");

	net_if_ipv4_set_gw(my_iface, net_ipv4_unspecified_address());

	zassert_ok(net_route_ipv4_del(route), "Selection route del failed");
}

static void test_route_ipv4_select_src_vpn_iface(void)
{
	const struct net_in_addr *src_addr;
	struct net_route_entry *route;
	struct net_if_addr *ifaddr;
	struct net_if *iface;

	if (!net_if_is_up(vpn_iface)) {
		zassert_ok(net_if_up(vpn_iface), "Cannot take VPN interface up");
	}

	ifaddr = net_if_ipv4_addr_add(vpn_iface, &vpn_addr, NET_ADDR_MANUAL, 0);
	zassert_not_null(ifaddr, "Cannot add VPN IPv4 address");
	ifaddr->addr_state = NET_ADDR_PREFERRED;
	zassert_true(net_if_ipv4_set_netmask_by_addr(vpn_iface, &vpn_addr, &iface_netmask),
		     "Cannot set VPN IPv4 netmask");

	/* Neither a route nor a default router covers the destination, so
	 * the tunnel address must not be selected for it.
	 */
	src_addr = net_if_ipv4_select_src_addr(NULL, &vpn_endpoint_addr);
	zassert_false(src_addr == net_ipv4_unspecified_address(),
		      "Source address selection failed");
	zassert_false(net_ipv4_addr_cmp(src_addr, &vpn_addr),
		      "Tunnel address selected for an off-link destination");

	iface = net_if_ipv4_select_src_iface(&vpn_endpoint_addr);
	zassert_not_equal(iface, vpn_iface, "VPN interface selected for an off-link destination");

	/* The tunnel subnet is still reached through the VPN interface */
	src_addr = net_if_ipv4_select_src_addr(NULL, &vpn_peer_addr);
	zassert_true(net_ipv4_addr_cmp(src_addr, &vpn_addr),
		     "Tunnel address not selected for the tunnel subnet");

	iface = net_if_ipv4_select_src_iface(&vpn_peer_addr);
	zassert_equal_ptr(iface, vpn_iface, "VPN interface not selected for the tunnel subnet");

	/* An explicit route through the VPN interface still selects it */
	route = net_route_ipv4_add(vpn_iface, &vpn_endpoint_addr, 32, NULL,
				   NET_ROUTE_INFINITE_LIFETIME, NET_ROUTE_PREFERENCE_HIGH);
	zassert_not_null(route, "VPN route add failed");

	src_addr = net_if_ipv4_select_src_addr(NULL, &vpn_endpoint_addr);
	zassert_true(net_ipv4_addr_cmp(src_addr, &vpn_addr),
		     "Tunnel address not selected for a route through the VPN");

	iface = net_if_ipv4_select_src_iface(&vpn_endpoint_addr);
	zassert_equal_ptr(iface, vpn_iface,
			  "VPN interface not selected for a route through the VPN");

	zassert_ok(net_route_ipv4_del(route), "VPN route del failed");
	zassert_true(net_if_ipv4_addr_rm(vpn_iface, &vpn_addr), "Cannot remove VPN IPv4 address");
}

static void test_route_ipv4_forward_packet_between_ifaces(void)
{
	struct net_route_entry *route;
	struct net_pkt *pkt;
	struct net_eth_hdr *eth;
	struct net_ipv4_hdr *hdr;
	struct net_eth_addr src_lladdr = { { 0x02, 0x00, 0x5e, 0x00, 0x53, 0x22 } };

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_IPV4_FORWARDING);

	route = net_route_ipv4_add(my_iface_alt, &dest_addr_iface1, 32,
				   &gateway_addr_alt, NET_ROUTE_INFINITE_LIFETIME,
				   NET_ROUTE_PREFERENCE_HIGH);
	zassert_not_null(route, "Forwarding route add failed");

	net_arp_update(my_iface_alt, &gateway_addr_alt, &gateway_lladdr_alt, true);

	reset_send_state();
	drain_wait_data();

	pkt = net_pkt_alloc_with_buffer(my_iface,
					sizeof(struct net_eth_hdr) +
					sizeof(struct net_ipv4_hdr),
					NET_AF_UNSPEC, 0, K_NO_WAIT);
	zassert_not_null(pkt, "Forwarding packet alloc failed");

	eth = (struct net_eth_hdr *)net_buf_add(pkt->buffer, sizeof(struct net_eth_hdr));
	zassert_not_null(eth, "Cannot reserve Ethernet header");
	memcpy(eth->dst.addr, net_if_get_link_addr(my_iface)->addr, sizeof(eth->dst.addr));
	memcpy(eth->src.addr, src_lladdr.addr, sizeof(eth->src.addr));
	eth->type = net_htons(NET_ETH_PTYPE_IP);

	hdr = (struct net_ipv4_hdr *)net_buf_add(pkt->buffer, sizeof(struct net_ipv4_hdr));
	zassert_not_null(hdr, "Cannot reserve IPv4 header");

	memset(hdr, 0, sizeof(*hdr));
	hdr->vhl = 0x45;
	hdr->ttl = 2U;
	hdr->proto = NET_IPPROTO_UDP;
	hdr->len = net_htons(sizeof(struct net_ipv4_hdr));
	net_ipv4_addr_copy_raw(hdr->src, forward_src_addr.s4_addr);
	net_ipv4_addr_copy_raw(hdr->dst, dest_addr_iface1.s4_addr);
	hdr->chksum = ipv4_header_checksum(hdr);

	zassert_ok(net_recv_data(my_iface, pkt), "Forwarding receive failed");
	zassert_ok(k_sem_take(&wait_data, WAIT_TIME), "Forwarded packet was not sent");

	zassert_true(sent_pkt_seen, "Forwarded packet not observed");
	zassert_equal(sent_ll_proto_type, NET_ETH_PTYPE_IP,
		      "Expected forwarded IPv4 packet");
	zassert_equal_ptr(sent_iface, my_iface_alt,
			  "Forwarded packet used wrong egress interface");
	zassert_true(sent_ll_resolve_addr_set,
		     "Forwarded packet missing L2 resolve address");
	zassert_true(net_ipv4_addr_cmp(&sent_ll_resolve_addr, &gateway_addr_alt),
		     "Forwarded packet resolved wrong nexthop");
	zassert_false(sent_arp_request_seen,
		      "Forwarding should use cached ARP entry");
	zassert_equal(sent_ipv4_ttl, 1U,
		      "Forwarded IPv4 packet should decrement TTL");

	net_arp_clear_cache(my_iface_alt);
	zassert_ok(net_route_ipv4_del(route), "Forwarding route del failed");
}

static void test_route_ipv4_forward_ttl_expired_drops(void)
{
	struct net_route_entry *route;
	struct net_pkt *pkt;
	struct net_eth_hdr *eth;
	struct net_ipv4_hdr *hdr;
	struct net_eth_addr src_lladdr = { { 0x02, 0x00, 0x5e, 0x00, 0x53, 0x23 } };

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_IPV4_FORWARDING);

	route = net_route_ipv4_add(my_iface_alt, &dest_addr_iface1, 32,
				   &gateway_addr_alt, NET_ROUTE_INFINITE_LIFETIME,
				   NET_ROUTE_PREFERENCE_HIGH);
	zassert_not_null(route, "Forwarding route add failed");

	reset_send_state();
	drain_wait_data();

	pkt = net_pkt_alloc_with_buffer(my_iface,
					sizeof(struct net_eth_hdr) +
					sizeof(struct net_ipv4_hdr),
					NET_AF_UNSPEC, 0, K_NO_WAIT);
	zassert_not_null(pkt, "Forwarding packet alloc failed");

	eth = (struct net_eth_hdr *)net_buf_add(pkt->buffer, sizeof(struct net_eth_hdr));
	zassert_not_null(eth, "Cannot reserve Ethernet header");
	memcpy(eth->dst.addr, net_if_get_link_addr(my_iface)->addr, sizeof(eth->dst.addr));
	memcpy(eth->src.addr, src_lladdr.addr, sizeof(eth->src.addr));
	eth->type = net_htons(NET_ETH_PTYPE_IP);

	hdr = (struct net_ipv4_hdr *)net_buf_add(pkt->buffer, sizeof(struct net_ipv4_hdr));
	zassert_not_null(hdr, "Cannot reserve IPv4 header");

	memset(hdr, 0, sizeof(*hdr));
	hdr->vhl = 0x45;
	hdr->ttl = 1U;
	hdr->proto = NET_IPPROTO_UDP;
	hdr->len = net_htons(sizeof(struct net_ipv4_hdr));
	net_ipv4_addr_copy_raw(hdr->src, forward_src_addr.s4_addr);
	net_ipv4_addr_copy_raw(hdr->dst, dest_addr_iface1.s4_addr);
	hdr->chksum = ipv4_header_checksum(hdr);

	zassert_ok(net_recv_data(my_iface, pkt), "Forwarding receive failed");
	zassert_not_equal(k_sem_take(&wait_data, WAIT_TIME), 0,
			  "TTL-expired IPv4 packet must not be forwarded");
	zassert_false(sent_pkt_seen,
		      "TTL-expired IPv4 packet should be dropped before send");

	zassert_ok(net_route_ipv4_del(route), "Forwarding route del failed");
}

/* Receive an IPv4 header with 40 bytes of options. With split_options the
 * options are in a second buffer, apart from the fixed header.
 */
static void recv_ipv4_options_frame(uint16_t total_len, bool split_options)
{
	uint8_t ip[NET_IPV4H_LEN + NET_IPV4_HDR_OPTNS_MAX_LEN] = { 0 };
	struct net_ipv4_hdr *hdr = (struct net_ipv4_hdr *)ip;
	size_t first_len = split_options ? NET_IPV4H_LEN : sizeof(ip);
	struct net_eth_hdr eth = { 0 };
	struct net_buf *buf;
	struct net_pkt *pkt;

	reset_send_state();
	drain_wait_data();

	hdr->vhl = 0x4f;
	hdr->ttl = 2U;
	hdr->proto = NET_IPPROTO_UDP;
	hdr->len = net_htons(total_len);
	net_ipv4_addr_copy_raw(hdr->src, forward_src_addr.s4_addr);
	net_ipv4_addr_copy_raw(hdr->dst, dest_addr_iface1.s4_addr);
	memset(&ip[NET_IPV4H_LEN], NET_IPV4_OPTS_NOP, NET_IPV4_HDR_OPTNS_MAX_LEN);
	hdr->chksum = ipv4_checksum(ip, sizeof(ip));

	memcpy(eth.dst.addr, net_if_get_link_addr(my_iface)->addr, sizeof(eth.dst.addr));
	memcpy(eth.src.addr, gateway_lladdr.addr, sizeof(eth.src.addr));
	eth.type = net_htons(NET_ETH_PTYPE_IP);

	pkt = net_pkt_rx_alloc_on_iface(my_iface, K_NO_WAIT);
	zassert_not_null(pkt, "Input packet alloc failed");

	buf = net_pkt_get_frag(pkt, sizeof(eth) + first_len, K_NO_WAIT);
	zassert_not_null(buf, "Input buffer alloc failed");
	net_buf_add_mem(buf, &eth, sizeof(eth));
	net_buf_add_mem(buf, ip, first_len);
	/* Bytes past the end of the data must never be read */
	memset(net_buf_tail(buf), 0xAA, net_buf_tailroom(buf));
	net_pkt_append_buffer(pkt, buf);

	if (split_options) {
		buf = net_pkt_get_frag(pkt, sizeof(ip) - first_len, K_NO_WAIT);
		zassert_not_null(buf, "Option buffer alloc failed");
		net_buf_add_mem(buf, &ip[first_len], sizeof(ip) - first_len);
		net_pkt_append_buffer(pkt, buf);
	}

	zassert_ok(net_recv_data(my_iface, pkt), "Input receive failed");
}

static void test_route_ipv4_forward_hdr_options(void)
{
	struct net_route_entry *route;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_IPV4_FORWARDING);

	route = net_route_ipv4_add(my_iface_alt, &dest_addr_iface1, 32,
				   &gateway_addr_alt, NET_ROUTE_INFINITE_LIFETIME,
				   NET_ROUTE_PREFERENCE_HIGH);
	zassert_not_null(route, "Forwarding route add failed");

	net_arp_update(my_iface_alt, &gateway_addr_alt, &gateway_lladdr_alt, true);

	/* The checksum covers 60 bytes, but the datagram ends after 20 */
	recv_ipv4_options_frame(NET_IPV4H_LEN, false);
	zexpect_not_equal(k_sem_take(&wait_data, WAIT_TIME), 0,
			  "IPv4 header longer than the datagram must not be forwarded");
	zexpect_false(sent_pkt_seen, "IPv4 header longer than the datagram was sent");

	recv_ipv4_options_frame(NET_IPV4H_LEN + NET_IPV4_HDR_OPTNS_MAX_LEN, false);
	zexpect_ok(k_sem_take(&wait_data, WAIT_TIME), "IPv4 packet with options not forwarded");
	zexpect_true(sent_ipv4_chksum_ok, "Forwarded IPv4 header checksum is wrong");

	recv_ipv4_options_frame(NET_IPV4H_LEN + NET_IPV4_HDR_OPTNS_MAX_LEN, true);
	zexpect_ok(k_sem_take(&wait_data, WAIT_TIME),
		   "IPv4 packet with options in a second buffer not forwarded");
	zexpect_true(sent_ipv4_chksum_ok, "Forwarded IPv4 header checksum is wrong");

	net_arp_clear_cache(my_iface_alt);
	zassert_ok(net_route_ipv4_del(route), "Forwarding route del failed");
}

static void test_route_ipv4_forward_onlink_packet_between_ifaces(void)
{
	struct net_pkt *pkt;
	struct net_ipv4_hdr *hdr;
	int ret;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_IPV4_FORWARDING);

	net_arp_clear_cache(my_iface_alt);
	net_arp_update(my_iface_alt, &onlink_dest_addr_alt, &gateway_lladdr_alt, true);

	reset_send_state();
	drain_wait_data();

	pkt = net_pkt_alloc_with_buffer(my_iface, sizeof(struct net_ipv4_hdr),
					NET_AF_INET, 0, K_NO_WAIT);
	zassert_not_null(pkt, "On-link forwarding packet alloc failed");

	net_pkt_set_ll_proto_type(pkt, NET_ETH_PTYPE_IP);

	hdr = (struct net_ipv4_hdr *)net_buf_add(pkt->buffer,
						 sizeof(struct net_ipv4_hdr));
	zassert_not_null(hdr, "Cannot reserve IPv4 header");

	memset(hdr, 0, sizeof(*hdr));
	hdr->vhl = 0x45;
	hdr->ttl = 2U;
	hdr->proto = NET_IPPROTO_UDP;
	hdr->len = net_htons(sizeof(struct net_ipv4_hdr));
	net_ipv4_addr_copy_raw(hdr->src, forward_src_addr.s4_addr);
	net_ipv4_addr_copy_raw(hdr->dst, onlink_dest_addr_alt.s4_addr);
	hdr->chksum = ipv4_header_checksum(hdr);

	net_pkt_set_ip_hdr_len(pkt, sizeof(struct net_ipv4_hdr));
	net_pkt_set_ipv4_opts_len(pkt, 0U);
	net_pkt_set_iface(pkt, my_iface);
	net_pkt_set_family(pkt, NET_AF_INET);

	ret = net_route_packet_if(pkt, my_iface_alt);
	zassert_ok(ret, "On-link IPv4 route packet failed");

	for (int i = 0; i < 5; i++) {
		zassert_ok(k_sem_take(&wait_data, WAIT_TIME),
			   "On-link forwarded packet was not sent");
		if (sent_ll_proto_type != NET_ETH_PTYPE_ARP) {
			break;
		}
	}

	zassert_not_equal(sent_ll_proto_type, NET_ETH_PTYPE_ARP,
			  "On-link forwarding should not stop at ARP");

	zassert_true(sent_pkt_seen, "On-link forwarded packet not observed");
	zassert_true(sent_forwarding, "On-link packet should be marked forwarded");
	zexpect_true(sent_chksum_done, "Forwarded packet should keep its checksum");
	zassert_equal_ptr(sent_iface, my_iface_alt,
			  "On-link forwarded packet used wrong egress interface");
	zassert_equal_ptr(sent_orig_iface, my_iface,
			  "On-link forwarded packet missing ingress interface");
	zassert_equal(sent_ipv4_ttl, 1U,
		      "On-link forwarded IPv4 packet should decrement TTL");
}

static void test_route_ipv4_forward_onlink_ttl_expired_drops(void)
{
	struct net_pkt *pkt;
	struct net_ipv4_hdr *hdr;
	int ret;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_IPV4_FORWARDING);

	net_arp_update(my_iface_alt, &onlink_dest_addr_alt, &gateway_lladdr_alt, true);

	reset_send_state();
	drain_wait_data();

	pkt = net_pkt_alloc_with_buffer(my_iface, sizeof(struct net_ipv4_hdr),
					NET_AF_INET, 0, K_NO_WAIT);
	zassert_not_null(pkt, "On-link forwarding packet alloc failed");

	net_pkt_set_ll_proto_type(pkt, NET_ETH_PTYPE_IP);

	hdr = (struct net_ipv4_hdr *)net_buf_add(pkt->buffer,
						 sizeof(struct net_ipv4_hdr));
	zassert_not_null(hdr, "Cannot reserve IPv4 header");

	memset(hdr, 0, sizeof(*hdr));
	hdr->vhl = 0x45;
	hdr->ttl = 1U;
	hdr->proto = NET_IPPROTO_UDP;
	hdr->len = net_htons(sizeof(struct net_ipv4_hdr));
	net_ipv4_addr_copy_raw(hdr->src, forward_src_addr.s4_addr);
	net_ipv4_addr_copy_raw(hdr->dst, onlink_dest_addr_alt.s4_addr);
	hdr->chksum = ipv4_header_checksum(hdr);

	net_pkt_set_ip_hdr_len(pkt, sizeof(struct net_ipv4_hdr));
	net_pkt_set_ipv4_opts_len(pkt, 0U);
	net_pkt_set_iface(pkt, my_iface);
	net_pkt_set_family(pkt, NET_AF_INET);

	ret = net_route_packet_if(pkt, my_iface_alt);
	zassert_equal(ret, -ETIMEDOUT,
		      "TTL-expired on-link packet must not be forwarded");
	zassert_not_equal(k_sem_take(&wait_data, WAIT_TIME), 0,
			  "TTL-expired on-link packet unexpectedly sent");
	zassert_false(sent_pkt_seen,
		      "TTL-expired on-link packet unexpectedly sent");

	net_pkt_unref(pkt);
}

static void test_route_ipv4_onlink_null_iface_searches_all(void)
{
	struct net_if *iface;

	/* With a NULL *iface, net_if_ipv4_addr_onlink() must search across all
	 * interfaces and return the one whose subnet matches, mirroring the
	 * IPv6 variant and the documented contract. Previously the IPv4 helper
	 * returned false whenever *iface was NULL, which left the on-link
	 * routing branches in ipv4_route_packet() and net_route_ipv4_get_info()
	 * dead.
	 */
	iface = NULL;
	zassert_true(net_if_ipv4_addr_onlink(&iface, &dest_addr_override),
		     "On-link search with NULL iface should succeed");
	zassert_equal_ptr(iface, my_iface_alt,
			  "On-link search should select the alt interface subnet");

	/* An address on the primary interface's subnet resolves to my_iface. */
	iface = NULL;
	zassert_true(net_if_ipv4_addr_onlink(&iface, &gateway_addr),
		     "On-link search should match the primary subnet");
	zassert_equal_ptr(iface, my_iface,
			  "On-link search should select the primary interface subnet");

	/* A NULL iface pointer (not just *iface) must be tolerated, as
	 * net_route_ipv4_get_info() calls it that way.
	 */
	zassert_true(net_if_ipv4_addr_onlink(NULL, &gateway_addr),
		     "On-link check with NULL iface pointer should succeed");

	/* An address that is not on-link on any interface must fail. */
	iface = NULL;
	zassert_false(net_if_ipv4_addr_onlink(&iface, &offlink_dest_addr),
		      "Off-link address must not match any interface");
	zassert_false(net_if_ipv4_addr_onlink(NULL, &offlink_dest_addr),
		      "Off-link address must not match with NULL iface pointer");
}

static const struct net_eth_addr *my_iface_lladdr(void)
{
	return (const struct net_eth_addr *)net_if_get_link_addr(my_iface)->addr;
}

/* Inject a frame as if received on my_iface. */
static void recv_ipv4_frame(const struct net_eth_addr *eth_dst,
			    const struct net_in_addr *dst,
			    uint8_t proto, uint8_t ttl)
{
	struct net_eth_addr src_lladdr = { { 0x02, 0x00, 0x5e, 0x00, 0x53, 0x61 } };
	struct net_ipv4_hdr *hdr;
	struct net_eth_hdr *eth;
	struct net_pkt *pkt;

	reset_send_state();
	drain_wait_data();

	pkt = net_pkt_alloc_with_buffer(my_iface,
					sizeof(struct net_eth_hdr) +
					sizeof(struct net_ipv4_hdr),
					NET_AF_UNSPEC, 0, K_NO_WAIT);
	zassert_not_null(pkt, "Input packet alloc failed");

	eth = (struct net_eth_hdr *)net_buf_add(pkt->buffer, sizeof(struct net_eth_hdr));
	zassert_not_null(eth, "Cannot reserve Ethernet header");
	memcpy(eth->dst.addr, eth_dst->addr, sizeof(eth->dst.addr));
	memcpy(eth->src.addr, src_lladdr.addr, sizeof(eth->src.addr));
	eth->type = net_htons(NET_ETH_PTYPE_IP);

	hdr = (struct net_ipv4_hdr *)net_buf_add(pkt->buffer, sizeof(struct net_ipv4_hdr));
	zassert_not_null(hdr, "Cannot reserve IPv4 header");

	memset(hdr, 0, sizeof(*hdr));
	hdr->vhl = 0x45;
	hdr->ttl = ttl;
	hdr->proto = proto;
	hdr->len = net_htons(sizeof(struct net_ipv4_hdr));
	net_ipv4_addr_copy_raw(hdr->src, forward_src_addr.s4_addr);
	net_ipv4_addr_copy_raw(hdr->dst, dst->s4_addr);
	hdr->chksum = ipv4_header_checksum(hdr);

	zassert_ok(net_recv_data(my_iface, pkt), "Input receive failed");
}

/* Wait for a routed IPv4 packet to leave, skipping ARP frames. */
static bool routed_pkt_sent(void)
{
	for (int i = 0; i < 5; i++) {
		if (k_sem_take(&wait_data, WAIT_TIME) != 0) {
			return false;
		}

		if (sent_ll_proto_type == NET_ETH_PTYPE_IP) {
			return true;
		}
	}

	return false;
}

static void test_route_ipv4_input_onlink_routes_via_matching_iface(void)
{
	bool sent;

	/* A packet received on my_iface for an address that is not ours, has
	 * no routing table entry and is on-link on my_iface_alt. A forwarder
	 * sends it out my_iface_alt, a host drops it.
	 */
	net_arp_clear_cache(my_iface_alt);
	net_arp_update(my_iface_alt, &onlink_input_dest, &onlink_input_lladdr, true);

	recv_ipv4_frame(my_iface_lladdr(), &onlink_input_dest, NET_IPPROTO_UDP, 2U);
	sent = routed_pkt_sent();

	if (!IS_ENABLED(CONFIG_NET_IPV4_FORWARDING)) {
		zassert_false(sent, "Host must not route a packet that is not for it");
	} else {
		zassert_true(sent, "On-link routed packet was not sent");
		zassert_equal_ptr(sent_iface, my_iface_alt,
				  "On-link packet routed via wrong egress interface");
		zassert_equal_ptr(sent_orig_iface, my_iface,
				  "On-link routed packet missing ingress interface");
		zassert_true(sent_forwarding,
			     "On-link routed packet should be marked forwarded");
		zexpect_true(sent_chksum_done, "Forwarded packet should keep its checksum");
		zassert_equal(sent_ipv4_ttl, 1U,
			      "On-link routed packet should decrement TTL");
	}

	net_arp_clear_cache(my_iface_alt);
}

static void test_route_ipv4_input_onlink_same_iface(void)
{
	bool sent;

	/* The destination is another host on the ingress link. A forwarder
	 * sends it back out my_iface with the TTL decremented, a host drops it.
	 */
	net_arp_clear_cache(my_iface);
	net_arp_update(my_iface, &onlink_same_iface_dest, &onlink_same_iface_lladdr, true);

	recv_ipv4_frame(my_iface_lladdr(), &onlink_same_iface_dest, NET_IPPROTO_UDP, 2U);
	sent = routed_pkt_sent();

	if (!IS_ENABLED(CONFIG_NET_IPV4_FORWARDING)) {
		zassert_false(sent, "Host must not relay a packet for another host");
	} else {
		zassert_true(sent, "Routed packet was not sent");
		zassert_equal_ptr(sent_iface, my_iface,
				  "Routed packet used wrong egress interface");
		zassert_true(sent_forwarding, "Routed packet should be marked forwarded");
		zexpect_true(sent_chksum_done, "Forwarded packet should keep its checksum");
		zassert_equal(sent_ipv4_ttl, 1U, "Routed packet should decrement TTL");
	}

	net_arp_clear_cache(my_iface);
}

static void test_route_ipv4_input_default_router(void)
{
	struct net_if_router *router;
	bool sent;

	/* Off-link destination with a default router on the ingress link. */
	router = net_if_ipv4_router_add(my_iface, &gateway_addr, true, 0);
	zassert_not_null(router, "Default router add failed");

	net_arp_clear_cache(my_iface);
	net_arp_update(my_iface, &gateway_addr, &gateway_lladdr, true);

	recv_ipv4_frame(my_iface_lladdr(), &offlink_dest_addr, NET_IPPROTO_UDP, 2U);
	sent = routed_pkt_sent();

	if (!IS_ENABLED(CONFIG_NET_IPV4_FORWARDING)) {
		zassert_false(sent, "Host must not relay a packet to its default router");
	} else {
		zassert_true(sent, "Routed packet was not sent");
		zassert_equal_ptr(sent_iface, my_iface,
				  "Routed packet used wrong egress interface");
		zassert_true(sent_ll_resolve_addr_set,
			     "Routed packet missing L2 resolve address");
		zassert_true(net_ipv4_addr_cmp(&sent_ll_resolve_addr, &gateway_addr),
			     "Routed packet should go to the default router");
		zassert_true(sent_forwarding, "Routed packet should be marked forwarded");
		zexpect_true(sent_chksum_done, "Forwarded packet should keep its checksum");
		zassert_equal(sent_ipv4_ttl, 1U, "Routed packet should decrement TTL");
	}

	net_arp_clear_cache(my_iface);
	zassert_true(net_if_ipv4_router_rm(router), "Default router remove failed");
}

static void test_route_ipv4_input_bcast_not_routed(void)
{
	/* TCP to the subnet broadcast is not for us and must not be re-sent on
	 * the link, with or without forwarding.
	 */
	recv_ipv4_frame(net_eth_broadcast_addr(), &my_subnet_bcast, NET_IPPROTO_TCP, 2U);
	zassert_false(routed_pkt_sent(), "Broadcast packet must not be re-sent");
}

static void test_route_ipv4_send_other_iface_bcast_not_looped_back(void)
{
	struct net_ipv4_hdr *hdr;
	struct net_pkt *pkt;

	reset_send_state();

	pkt = net_pkt_alloc_with_buffer(my_iface, sizeof(struct net_ipv4_hdr),
					NET_AF_INET, 0, K_NO_WAIT);
	zassert_not_null(pkt, "Packet alloc failed");

	net_pkt_set_ll_proto_type(pkt, NET_ETH_PTYPE_IP);

	hdr = (struct net_ipv4_hdr *)net_buf_add(pkt->buffer, sizeof(struct net_ipv4_hdr));
	zassert_not_null(hdr, "Cannot reserve IPv4 header");

	hdr->ttl = 2U;
	net_ipv4_addr_copy_raw(hdr->src, my_addr.s4_addr);
	net_ipv4_addr_copy_raw(hdr->dst, my_subnet_bcast_alt.s4_addr);

	(void)net_linkaddr_set(net_pkt_lladdr_src(pkt), net_if_get_link_addr(my_iface)->addr,
			       sizeof(struct net_eth_addr));
	(void)net_linkaddr_set(net_pkt_lladdr_dst(pkt),
			       (const uint8_t *)net_eth_broadcast_addr(),
			       sizeof(struct net_eth_addr));

	zassert_ok(net_send_data(pkt), "Packet send failed");

	/* The destination is the subnet broadcast of my_iface_alt, which is a
	 * different interface than the one used for sending. The packet must
	 * go out on the wire and must not be looped back to the local stack.
	 */
	zassert_true(sent_pkt_seen, "Packet to other interface's broadcast was looped back");
	zassert_equal_ptr(sent_iface, my_iface, "Packet was sent via wrong interface");

	net_arp_clear_cache(my_iface);
}

static void test_route_ipv4_send_bcast_of_other_iface_unicast_looped_back(void)
{
	/* 192.0.3.255 is the subnet broadcast of my_iface_alt, but here it is a
	 * unicast address of my_iface on a wider subnet.
	 */
	struct net_in_addr host_addr = { .s4_addr = { 192, 0, 3, 255 } };
	struct net_in_addr wide_mask = { .s4_addr = { 255, 255, 0, 0 } };
	struct net_if_addr *ifaddr;
	struct net_ipv4_hdr *hdr;
	struct net_pkt *pkt;

	ifaddr = net_if_ipv4_addr_add(my_iface, &host_addr, NET_ADDR_MANUAL, 0);
	zassert_not_null(ifaddr, "Cannot add address");
	zassert_true(net_if_ipv4_set_netmask_by_addr(my_iface, &host_addr, &wide_mask),
		     "Cannot set netmask");

	reset_send_state();

	pkt = net_pkt_alloc_with_buffer(my_iface, sizeof(struct net_ipv4_hdr),
					NET_AF_INET, 0, K_NO_WAIT);
	zassert_not_null(pkt, "Packet alloc failed");

	net_pkt_set_ll_proto_type(pkt, NET_ETH_PTYPE_IP);

	hdr = (struct net_ipv4_hdr *)net_buf_add(pkt->buffer, sizeof(struct net_ipv4_hdr));
	zassert_not_null(hdr, "Cannot reserve IPv4 header");

	hdr->ttl = 2U;
	net_ipv4_addr_copy_raw(hdr->src, my_addr.s4_addr);
	net_ipv4_addr_copy_raw(hdr->dst, host_addr.s4_addr);

	(void)net_linkaddr_set(net_pkt_lladdr_src(pkt), net_if_get_link_addr(my_iface)->addr,
			       sizeof(struct net_eth_addr));
	(void)net_linkaddr_set(net_pkt_lladdr_dst(pkt),
			       (const uint8_t *)net_eth_broadcast_addr(),
			       sizeof(struct net_eth_addr));

	zassert_ok(net_send_data(pkt), "Packet send failed");

	zassert_false(sent_pkt_seen, "Packet to own unicast address was sent on the wire");

	zassert_true(net_if_ipv4_addr_rm(my_iface, &host_addr), "Cannot remove address");
}

static void test_route_ipv4_connect_other_iface_bcast_no_next_hop(void)
{
	struct net_sockaddr_in local = {
		.sin_family = NET_AF_INET,
		.sin_addr = my_addr,
	};
	struct net_sockaddr_in remote = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(4242),
		.sin_addr = my_subnet_bcast_alt,
	};
	struct net_context *ctx;

	zassert_ok(net_context_get(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP, &ctx),
		   "Cannot get context");
	zassert_ok(net_context_bind(ctx, (struct net_sockaddr *)&local, sizeof(local)),
		   "Cannot bind context");

	/* my_iface has no gateway, and the broadcast address of my_iface_alt is
	 * not turned around by check_ip(), so connect() must report that there is
	 * no next hop.
	 */
	zassert_equal(net_context_connect(ctx, (struct net_sockaddr *)&remote, sizeof(remote),
					  NULL, K_NO_WAIT, NULL),
		      -ENETUNREACH, "Connect to other interface's broadcast should fail");

	net_context_put(ctx);
}

ZTEST(route_test_suite, test_route)
{
	test_init();
	test_route_ipv4_add();
	test_route_ipv4_update();
	test_route_ipv4_get_nexthop();
	test_route_ipv4_lookup_ok();
	test_route_ipv4_lookup_fail();
	test_route_ipv4_del();
	test_route_ipv4_add();
	test_route_ipv4_del_nexthop();
	test_route_ipv4_del_again();
	test_route_ipv4_del_nexthop_again();
	test_route_ipv4_add_many();
	test_route_ipv4_del_many();
	test_route_ipv4_lifetime();
	test_route_ipv4_preference();
	test_route_ipv4_onlink_subnet();
	test_route_ipv4_onlink_null_iface_searches_all();
	test_route_ipv4_input_onlink_routes_via_matching_iface();
	test_route_ipv4_input_onlink_same_iface();
	test_route_ipv4_input_default_router();
	test_route_ipv4_input_bcast_not_routed();
	test_route_ipv4_send_other_iface_bcast_not_looped_back();
	test_route_ipv4_send_bcast_of_other_iface_unicast_looped_back();
	test_route_ipv4_connect_other_iface_bcast_no_next_hop();
	test_route_ipv4_default_route();
	test_route_ipv4_packet_arp_handoff();
	test_route_ipv4_packet_without_iface();
	test_route_ipv4_packet_multi_iface();
	test_route_ipv4_host_route_overrides_normal_iface();
	test_route_ipv4_select_src_iface_uses_explicit_route();
	test_route_ipv4_select_src_vpn_iface();
	test_route_ipv4_forward_ttl_expired_drops();
	test_route_ipv4_forward_packet_between_ifaces();
	test_route_ipv4_forward_hdr_options();
	test_route_ipv4_forward_onlink_packet_between_ifaces();
	test_route_ipv4_forward_onlink_ttl_expired_drops();
}

ZTEST_SUITE(route_test_suite, NULL, NULL, NULL, NULL, NULL);

/*
 * Copyright (c) 2021 BayLibre SAS
 * Copyright (c) 2024 Nordic Semiconductor
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define NET_LOG_LEVEL CONFIG_NET_ETHERNET_BRIDGE_LOG_LEVEL

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(net_test, NET_LOG_LEVEL);

#include <zephyr/types.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <errno.h>
#include <zephyr/sys/printk.h>

#include <zephyr/ztest.h>

#include <zephyr/net/net_if.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/ethernet_bridge.h>
#include <zephyr/net/ethernet_bridge_fdb.h>
#include <zephyr/net/virtual.h>
#include <zephyr/net/promiscuous.h>

#include "arp.h"
#include "bridge/bridge_internal.h"

#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
#define DBG(fmt, ...) printk(fmt, ##__VA_ARGS__)
#else
#define DBG(fmt, ...)
#endif

static struct net_if *bridge;

struct eth_fake_context {
	struct net_if *iface;
	struct net_pkt *sent_pkt;
	uint8_t mac_address[6];
	bool promisc_mode;
	/* The multicast addresses the device was told to listen to */
	struct net_eth_addr filter[16];
	bool filter_used[16];
	/* Destination MAC of the last locally originated IPv4 frame seen on
	 * this interface, used by the local-TX regression test.
	 */
	struct net_eth_addr last_ipv4_dst;
	bool last_ipv4_seen;
	/* Set when an ARP frame egressed this interface (used by the
	 * cache-miss variant of the local-TX regression test).
	 */
	bool arp_seen;
	/* Destination MAC of the last IPv6 UDP frame seen on this interface */
	struct net_eth_addr last_ipv6_dst;
	bool last_ipv6_seen;
};

static void eth_fake_iface_init(struct net_if *iface)
{
	const struct device *dev = net_if_get_device(iface);
	struct eth_fake_context *ctx = dev->data;

	ctx->iface = iface;

	ctx->mac_address[0] = 0xc2;
	ctx->mac_address[1] = 0xaa;
	ctx->mac_address[2] = 0xbb;
	ctx->mac_address[3] = 0xcc;
	ctx->mac_address[4] = 0xdd;
	ctx->mac_address[5] = 0xee;

	net_if_set_link_addr(iface, ctx->mac_address,
			     sizeof(ctx->mac_address),
			     NET_LINK_ETHERNET);

	ethernet_init(iface);
}

static int eth_fake_send(const struct device *dev,
			 struct net_pkt *pkt)
{
	struct eth_fake_context *ctx = dev->data;
	struct net_eth_hdr *eth_hdr = NET_ETH_HDR(pkt);

	/*
	 * Record the destination MAC of locally originated IPv4 frames so the
	 * local-TX regression test can check it was resolved to a unicast
	 * address instead of defaulting to broadcast.
	 */
	if (eth_hdr->type == net_htons(NET_ETH_PTYPE_IP)) {
		memcpy(&ctx->last_ipv4_dst, &eth_hdr->dst,
		       sizeof(ctx->last_ipv4_dst));
		ctx->last_ipv4_seen = true;
		return 0;
	}

	if (eth_hdr->type == net_htons(NET_ETH_PTYPE_ARP)) {
		ctx->arp_seen = true;
		return 0;
	}

	if (eth_hdr->type == net_htons(NET_ETH_PTYPE_IPV6)) {
		struct net_ipv6_hdr ip_hdr;

		/* Only the test's UDP frames, not the stack's own ND/MLD traffic */
		net_pkt_set_overwrite(pkt, true);
		net_pkt_cursor_init(pkt);
		if (net_pkt_skip(pkt, sizeof(*eth_hdr)) == 0 &&
		    net_pkt_read(pkt, &ip_hdr, sizeof(ip_hdr)) == 0 &&
		    ip_hdr.nexthdr == NET_IPPROTO_UDP) {
			memcpy(&ctx->last_ipv6_dst, &eth_hdr->dst, sizeof(ctx->last_ipv6_dst));
			ctx->last_ipv6_seen = true;
		}
		return 0;
	}

	/*
	 * Ignore packets we don't care about for this test, like
	 * the IP autoconfig related ones, etc.
	 */
	if (eth_hdr->type != net_htons(NET_ETH_PTYPE_ALL)) {
		DBG("Fake send ignoring pkt %p\n", pkt);
		return 0;
	}

	if (ctx->sent_pkt != NULL) {
		DBG("Fake send found pkt %p while sending %p\n",
		    ctx->sent_pkt, pkt);
		return -EBUSY;
	}
	ctx->sent_pkt = net_pkt_shallow_clone(pkt, K_NO_WAIT);
	if (ctx->sent_pkt == NULL) {
		DBG("Fake send out of mem while sending pkt %p\n", pkt);
		return -ENOMEM;
	}

	DBG("Fake send pkt %p kept locally as %p\n", pkt, ctx->sent_pkt);
	return 0;
}

static enum ethernet_hw_caps eth_fake_get_capabilities(const struct device *dev,
						       struct net_if *iface __unused)
{
	return ETHERNET_PROMISC_MODE | ETHERNET_HW_FILTERING;
}

#if defined(NET_ETH_MCAST_FILTER_SUPPORTED)
/* A driver may hold a lock of its own when it is told about an address, and
 * read the addresses back elsewhere with that lock held. The L2 must not keep
 * the addresses locked while it tells the device then, which is checked by
 * reading them from another thread meanwhile.
 */
static K_SEM_DEFINE(filter_read_done, 0, 1);
static struct net_if *filter_read_iface;

static void filter_read_cb(struct net_if *iface, const struct net_eth_mcast_addr *maddr,
			   void *user_data)
{
	ARG_UNUSED(iface);
	ARG_UNUSED(maddr);
	ARG_UNUSED(user_data);
}

static void filter_read_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	net_eth_mcast_addr_foreach(filter_read_iface, filter_read_cb, NULL);
	k_sem_give(&filter_read_done);
}

static K_WORK_DEFINE(filter_read_work, filter_read_handler);

static void eth_fake_filter_read(struct eth_fake_context *ctx)
{
	filter_read_iface = ctx->iface;
	k_work_submit(&filter_read_work);
	zassert_ok(k_sem_take(&filter_read_done, K_SECONDS(1)),
		   "The addresses are locked while the device is told");
}
#else
static void eth_fake_filter_read(struct eth_fake_context *ctx)
{
	ARG_UNUSED(ctx);
}
#endif /* NET_ETH_MCAST_FILTER_SUPPORTED */

/* The L2 tells a device once to listen to an address, and once to stop */
static int eth_fake_filter(struct eth_fake_context *ctx, const struct ethernet_filter *filter)
{
	int free_slot = -1;

	eth_fake_filter_read(ctx);

	ARRAY_FOR_EACH(ctx->filter, i) {
		if (!ctx->filter_used[i]) {
			free_slot = i;
			continue;
		}

		if (memcmp(&ctx->filter[i], &filter->mac_address, sizeof(ctx->filter[i])) == 0) {
			zassert_false(filter->set, "Address set twice");
			ctx->filter_used[i] = false;
			return 0;
		}
	}

	zassert_true(filter->set, "Address unset that was not set");
	zassert_true(free_slot >= 0, "Fake filter is full");

	ctx->filter[free_slot] = filter->mac_address;
	ctx->filter_used[free_slot] = true;

	return 0;
}

static int eth_fake_set_config(const struct device *dev,
			       struct net_if *iface __unused,
			       enum ethernet_config_type type,
			       const struct ethernet_config *config)
{
	struct eth_fake_context *ctx = dev->data;

	switch (type) {
	case ETHERNET_CONFIG_TYPE_PROMISC_MODE:
		if (config->promisc_mode == ctx->promisc_mode) {
			return -EALREADY;
		}

		ctx->promisc_mode = config->promisc_mode;

		break;

	case ETHERNET_CONFIG_TYPE_FILTER:
		return eth_fake_filter(ctx, &config->filter);

	default:
		return -ENOTSUP;
	}

	return 0;
}

static DEVICE_API(ethernet, eth_fake_api_funcs) = {
	.iface_api.init = eth_fake_iface_init,
	.get_capabilities = eth_fake_get_capabilities,
	.set_config = eth_fake_set_config,
	.send = eth_fake_send,
};

static int eth_fake_init(const struct device *dev)
{
	struct eth_fake_context *ctx = dev->data;

	ctx->promisc_mode = false;

	return 0;
}

static struct eth_fake_context eth_fake_data[3];

ETH_NET_DEVICE_INIT(eth_fake0, "eth_fake0",
		    eth_fake_init, NULL,
		    &eth_fake_data[0], NULL, CONFIG_ETH_INIT_PRIORITY,
		    &eth_fake_api_funcs, NET_ETH_MTU);

ETH_NET_DEVICE_INIT(eth_fake1, "eth_fake1",
		    eth_fake_init, NULL,
		    &eth_fake_data[1], NULL, CONFIG_ETH_INIT_PRIORITY,
		    &eth_fake_api_funcs, NET_ETH_MTU);

ETH_NET_DEVICE_INIT(eth_fake2, "eth_fake2",
		    eth_fake_init, NULL,
		    &eth_fake_data[2], NULL, CONFIG_ETH_INIT_PRIORITY,
		    &eth_fake_api_funcs, NET_ETH_MTU);

static struct net_if *fake_iface[3];

static void iface_cb(struct net_if *iface, void *user_data)
{
	static int if_count;

	if (if_count >= ARRAY_SIZE(fake_iface)) {
		return;
	}

	DBG("Interface %p [%d]\n", iface, net_if_get_by_iface(iface));

	if (net_if_l2(iface) == &NET_L2_GET_NAME(ETHERNET)) {
		const struct ethernet_driver_api *api =
			net_if_get_device(iface)->api;

		/*
		 * We want to only use struct net_if devices defined in
		 * this test as board on which it is run can have its
		 * own set of interfaces.
		 */
		if (api->get_capabilities ==
		    eth_fake_api_funcs.get_capabilities) {
			fake_iface[if_count++] = iface;
		}
	}

	if (net_if_l2(iface) == &NET_L2_GET_NAME(VIRTUAL)) {
		enum virtual_interface_caps caps;

		caps = net_virtual_get_iface_capabilities(iface);
		if (caps & VIRTUAL_INTERFACE_BRIDGE) {
			bridge = iface;
		}
	}
}

static int orig_rx_num_blocks;
static int orig_tx_num_blocks;

static void get_free_packet_count(void)
{
	struct k_mem_slab *rx, *tx;

	net_pkt_get_info(&rx, &tx, NULL, NULL);
	orig_rx_num_blocks = rx->info.num_blocks;
	orig_tx_num_blocks = tx->info.num_blocks;
}

static void check_free_packet_count(void)
{
	struct k_mem_slab *rx, *tx;

	net_pkt_get_info(&rx, &tx, NULL, NULL);
	zassert_equal(rx->info.num_blocks, orig_rx_num_blocks, "");
	zassert_equal(tx->info.num_blocks, orig_tx_num_blocks, "");
}

static void test_iface_setup(void)
{
	net_if_foreach(iface_cb, NULL);

	zassert_not_null(fake_iface[0], "");
	zassert_not_null(fake_iface[1], "");
	zassert_not_null(fake_iface[2], "");

	DBG("Interfaces: [%d] iface0 %p, [%d] iface1 %p, [%d] iface2 %p\n",
	    net_if_get_by_iface(fake_iface[0]), fake_iface[0],
	    net_if_get_by_iface(fake_iface[1]), fake_iface[1],
	    net_if_get_by_iface(fake_iface[2]), fake_iface[2]);

	net_if_up(fake_iface[0]);
	net_if_up(fake_iface[1]);
	net_if_up(fake_iface[2]);

	/* Remember the initial number of free packets in the pool. */
	get_free_packet_count();
}

/*
 * Simulate a packet reception from the outside world
 */
static void _recv_data(struct net_if *iface)
{
	struct net_pkt *pkt;
	struct net_eth_hdr eth_hdr;
	static uint8_t data[] = { 't', 'e', 's', 't', '\0' };
	int ret;

	pkt = net_pkt_rx_alloc_with_buffer(iface, sizeof(eth_hdr) + sizeof(data),
					   NET_AF_UNSPEC, 0, K_FOREVER);
	zassert_not_null(pkt, "");

	/*
	 * The source and destination MAC addresses are completely arbitrary
	 * except for the U/L and I/G bits. However, the index of the faked
	 * incoming interface is mixed in as well to create some variation,
	 * and to help with validation on the transmit side.
	 */

	eth_hdr.dst.addr[0] = 0xb2;
	eth_hdr.dst.addr[1] = 0x11;
	eth_hdr.dst.addr[2] = 0x22;
	eth_hdr.dst.addr[3] = 0x33;
	eth_hdr.dst.addr[4] = net_if_get_by_iface(iface);
	eth_hdr.dst.addr[5] = 0x55;

	eth_hdr.src.addr[0] = 0xa2;
	eth_hdr.src.addr[1] = 0x11;
	eth_hdr.src.addr[2] = 0x22;
	eth_hdr.src.addr[3] = net_if_get_by_iface(iface);
	eth_hdr.src.addr[4] = 0x77;
	eth_hdr.src.addr[5] = 0x88;

	eth_hdr.type = net_htons(NET_ETH_PTYPE_ALL);

	ret = net_pkt_write(pkt, &eth_hdr, sizeof(eth_hdr));
	zassert_equal(ret, 0, "");

	ret = net_pkt_write(pkt, data, sizeof(data));
	zassert_equal(ret, 0, "");

	DBG("[%d] Fake recv pkt %p\n", net_if_get_by_iface(iface), pkt);
	ret = net_recv_data(iface, pkt);
	zassert_equal(ret, 0, "");
}

static void test_recv_before_bridging(void)
{
	/* fake some packet reception */
	_recv_data(fake_iface[0]);
	_recv_data(fake_iface[1]);
	_recv_data(fake_iface[2]);

	/* give time to the processing threads to run */
	k_sleep(K_MSEC(100));

	/* nothing should have been transmitted at this point */
	zassert_is_null(eth_fake_data[0].sent_pkt, "");
	zassert_is_null(eth_fake_data[1].sent_pkt, "");
	zassert_is_null(eth_fake_data[2].sent_pkt, "");

	/* and everything already dropped. */
	check_free_packet_count();
}

static void test_setup_bridge(void)
{
	int ret;

	/* add our interfaces to the bridge */
	ret = eth_bridge_iface_add(bridge, fake_iface[0]);
	zassert_equal(ret, 0, "");
	ret = eth_bridge_iface_add(bridge, fake_iface[1]);
	zassert_equal(ret, 0, "");

	/* Try to add the bridge twice, there should be no error */
	ret = eth_bridge_iface_add(bridge, fake_iface[1]);
	zassert_equal(ret, 0, "");

	ret = eth_bridge_iface_add(bridge, fake_iface[2]);
	zassert_equal(ret, 0, "");

	ret = net_if_up(bridge);
	zassert_equal(ret, 0, "");
}

/* The bridge can terminate/originate IP traffic, so it must present a proper
 * 6-byte Ethernet link address. If the link address max length is larger (e.g.
 * 8 when another L2 such as IEEE 802.15.4/PPP or a custom length is enabled),
 * setting the bridge address to that full length makes the Ethernet "for me"
 * check (net_linkaddr_cmp, which requires equal lengths) reject locally
 * destined unicast frames like ARP replies, breaking address resolution.
 */
static void test_bridge_link_addr(void)
{
	struct net_linkaddr *lladdr = net_if_get_link_addr(bridge);

	zassert_not_null(lladdr, "");
	zassert_equal(lladdr->len, NET_ETH_ADDR_LEN,
		      "bridge link address length is %u, expected %u",
		      lladdr->len, NET_ETH_ADDR_LEN);
	zassert_equal(lladdr->type, NET_LINK_ETHERNET,
		      "bridge link address type is %u, expected NET_LINK_ETHERNET",
		      lladdr->type);

#if defined(CONFIG_NET_ETHERNET_BRIDGE_PREFIX_MAC)
	{
		static const uint8_t expected_addr[NET_ETH_ADDR_LEN] = {
			0x02, 0x34, 0x56, 0x78, 0x9a, 0x00
		};

		zassert_mem_equal(lladdr->addr, expected_addr, sizeof(expected_addr),
				  "bridge link address does not use configured prefix");
	}
#else
	/* Random and device-id-derived addresses must be locally administered.
	 * A configured prefix may use a globally assigned OUI, so it is checked
	 * separately above.
	 */
	zassert_equal(lladdr->addr[0] & 0x01, 0x00,
		      "bridge link address is not unicast");
	zassert_equal(lladdr->addr[0] & 0x02, 0x02,
		      "bridge link address is not locally administered");
#endif
}

#if defined(NET_ETH_MCAST_FILTER_SUPPORTED)
struct mcast_find {
	const struct net_eth_addr *addr;
	int found;
};

static void mcast_find_cb(struct net_if *iface, const struct net_eth_mcast_addr *maddr,
			  void *user_data)
{
	struct mcast_find *find = user_data;

	ARG_UNUSED(iface);

	if (memcmp(&maddr->addr, find->addr, sizeof(*find->addr)) == 0) {
		find->found++;
	}
}

/* Whether the device of a port was told to listen to a group */
static bool port_filter_has_group(struct net_if *iface, const struct net_eth_addr *addr)
{
	struct eth_fake_context *ctx = net_if_get_device(iface)->data;

	ARRAY_FOR_EACH(ctx->filter, i) {
		if (ctx->filter_used[i] && memcmp(&ctx->filter[i], addr, sizeof(*addr)) == 0) {
			return true;
		}
	}

	return false;
}

/* The device of a port listens to a group, and a driver that reads the groups
 * of the port back finds it there once, or neither.
 */
static void check_port_group(struct net_if *iface, const struct net_eth_addr *addr, bool joined)
{
	struct mcast_find find = {.addr = addr};

	net_eth_mcast_addr_foreach(iface, mcast_find_cb, &find);

	zassert_equal(find.found, joined ? 1 : 0, "iface %d: group ..:%02x listed %d times",
		      net_if_get_by_iface(iface), addr->addr[5], find.found);
	zassert_equal(port_filter_has_group(iface, addr), joined,
		      "iface %d: device %slistening to group ..:%02x", net_if_get_by_iface(iface),
		      joined ? "not " : "", addr->addr[5]);
}

static void check_ports_group(const struct net_eth_addr *addr, bool joined)
{
	for (int i = 0; i < ARRAY_SIZE(fake_iface); i++) {
		check_port_group(fake_iface[i], addr, joined);
	}
}

/* The devices of the ports are told to listen to a group joined on the bridge
 * interface, once, and to stop when its last user on the bridge leaves it.
 */
static void test_bridge_mcast(void)
{
	static const struct net_eth_addr group = {.addr = {0x01, 0x00, 0x5e, 0x00, 0x53, 0x01}};

	check_ports_group(&group, false);

	zassert_ok(net_eth_mcast_addr_add(bridge, &group));
	check_ports_group(&group, true);

	/* A second user of the group */
	zassert_ok(net_eth_mcast_addr_add(bridge, &group));
	zassert_ok(net_eth_mcast_addr_rm(bridge, &group));
	check_ports_group(&group, true);

	zassert_ok(net_eth_mcast_addr_rm(bridge, &group));
	check_ports_group(&group, false);

	zassert_equal(net_eth_mcast_addr_rm(bridge, &group), -ENOENT);

	/* The group is one of the bridge interface, not of the ports */
	for (int i = 0; i < ARRAY_SIZE(fake_iface); i++) {
		zassert_equal(net_eth_mcast_addr_rm(fake_iface[i], &group), -ENOENT);
	}
}

/* The device of a port that is added to the bridge is told about the groups of
 * the bridge interface, and stops listening to them when the port is removed.
 */
static void test_bridge_mcast_port(void)
{
	static const struct net_eth_addr group = {.addr = {0x01, 0x00, 0x5e, 0x00, 0x53, 0x02}};

	zassert_ok(net_eth_mcast_addr_add(bridge, &group));

	zassert_ok(eth_bridge_iface_remove(bridge, fake_iface[2]));
	check_port_group(fake_iface[2], &group, false);
	check_port_group(fake_iface[0], &group, true);

	zassert_ok(eth_bridge_iface_add(bridge, fake_iface[2]));
	check_ports_group(&group, true);

	zassert_ok(net_eth_mcast_addr_rm(bridge, &group));
	check_ports_group(&group, false);
}

/* A group that a port and the bridge interface both listen to is set once on
 * the device of the port, by the first of them, and unset by the last.
 */
static void test_bridge_mcast_port_own(void)
{
	static const struct net_eth_addr group = {.addr = {0x01, 0x00, 0x5e, 0x00, 0x53, 0x03}};
	struct net_if *port = fake_iface[2];

	/* The port first, and the bridge interface the last to leave */
	zassert_ok(net_eth_mcast_addr_add(port, &group));
	zassert_ok(net_eth_mcast_addr_add(bridge, &group));
	check_ports_group(&group, true);

	zassert_ok(net_eth_mcast_addr_rm(port, &group));
	check_ports_group(&group, true);

	/* The bridge interface first, and the port the last to leave */
	zassert_ok(net_eth_mcast_addr_add(port, &group));
	zassert_ok(net_eth_mcast_addr_rm(bridge, &group));
	check_port_group(port, &group, true);
	check_port_group(fake_iface[0], &group, false);

	/* The port keeps its own group through leaving and joining the bridge */
	zassert_ok(net_eth_mcast_addr_add(bridge, &group));
	zassert_ok(eth_bridge_iface_remove(bridge, port));
	check_port_group(port, &group, true);

	zassert_ok(eth_bridge_iface_add(bridge, port));
	check_ports_group(&group, true);

	zassert_ok(net_eth_mcast_addr_rm(bridge, &group));
	check_port_group(port, &group, true);

	zassert_ok(net_eth_mcast_addr_rm(port, &group));
	check_ports_group(&group, false);
}

/* The groups of the bridge interface take no room in the groups of a port */
static void test_bridge_mcast_port_full(void)
{
	static const struct net_eth_addr group = {.addr = {0x01, 0x00, 0x5e, 0x00, 0x53, 0x04}};
	struct net_eth_addr filler = {.addr = {0x01, 0x00, 0x5e, 0x00, 0x54, 0x00}};
	struct net_if *port = fake_iface[2];
	int filled = 0;

	while (net_eth_mcast_addr_add(port, &filler) == 0) {
		filled++;
		filler.addr[5]++;
	}

	zassert_true(filled > 0);

	zassert_ok(net_eth_mcast_addr_add(bridge, &group));
	check_ports_group(&group, true);

	zassert_ok(eth_bridge_iface_remove(bridge, port));
	zassert_ok(eth_bridge_iface_add(bridge, port));
	check_ports_group(&group, true);

	zassert_ok(net_eth_mcast_addr_rm(bridge, &group));
	check_ports_group(&group, false);

	while (filled-- > 0) {
		filler.addr[5]--;
		zassert_ok(net_eth_mcast_addr_rm(port, &filler));
	}
}

#if defined(CONFIG_NET_IPV4)
/* An IPv4 multicast address added to the bridge interface is listened to on
 * the ports, with its Ethernet multicast address.
 */
static void test_bridge_mcast_ipv4(void)
{
	struct net_in_addr maddr = {{{224, 0, 1, 187}}};
	static const struct net_eth_addr group = {.addr = {0x01, 0x00, 0x5e, 0x00, 0x01, 0xbb}};

	zassert_not_null(net_if_ipv4_maddr_add(bridge, &maddr));
	check_ports_group(&group, true);

	zassert_true(net_if_ipv4_maddr_rm(bridge, &maddr));
	check_ports_group(&group, false);
}
#endif /* CONFIG_NET_IPV4 */
#endif /* NET_ETH_MCAST_FILTER_SUPPORTED */

/*
 * When the bridge interface owns an IPv4 address it can originate traffic of
 * its own (e.g. a TCP server bound to the bridge). Such locally originated
 * IPv4 packets used to be flooded to the member ports with an unresolved
 * destination link address, which the Ethernet layer then defaulted to
 * broadcast (ff:ff:ff:ff:ff:ff). Verify the destination is resolved to the
 * neighbor's unicast MAC instead.
 */
#if defined(CONFIG_NET_IPV4)
static const struct net_in_addr bridge_ip = { { { 192, 0, 2, 1 } } };

/* Give the bridge an IPv4 address so a same-subnet peer is considered on-link.
 * Idempotent: safe to call from more than one test.
 */
static void ensure_bridge_ipv4(void)
{
	struct net_in_addr netmask = { { { 255, 255, 255, 0 } } };

	zassert_not_null(net_if_ipv4_addr_add(bridge, (struct net_in_addr *)&bridge_ip,
					      NET_ADDR_MANUAL, 0), "");
	zassert_true(net_if_ipv4_set_netmask_by_addr(bridge,
						     (struct net_in_addr *)&bridge_ip,
						     &netmask), "");
}

/* Craft a locally originated IPv4 unicast packet for the peer and hand it to
 * the bridge TX path, mimicking the bridge's own IP stack.
 */
static void send_local_ipv4(const struct net_in_addr *peer_ip)
{
	struct net_ipv4_hdr ip_hdr = { 0 };
	static uint8_t payload[] = { 'p', 'i', 'n', 'g' };
	struct net_pkt *pkt;
	int i, ret;

	for (i = 0; i < 3; i++) {
		eth_fake_data[i].last_ipv4_seen = false;
		eth_fake_data[i].arp_seen = false;
	}

	pkt = net_pkt_alloc_with_buffer(bridge, sizeof(ip_hdr) + sizeof(payload),
					NET_AF_INET, NET_IPPROTO_UDP, K_FOREVER);
	zassert_not_null(pkt, "");

	ip_hdr.vhl = 0x45;
	ip_hdr.ttl = 64;
	ip_hdr.proto = NET_IPPROTO_UDP;
	ip_hdr.len = net_htons(sizeof(ip_hdr) + sizeof(payload));
	net_ipv4_addr_copy_raw(ip_hdr.src, (uint8_t *)&bridge_ip);
	net_ipv4_addr_copy_raw(ip_hdr.dst, (uint8_t *)peer_ip);

	ret = net_pkt_write(pkt, &ip_hdr, sizeof(ip_hdr));
	zassert_equal(ret, 0, "");
	ret = net_pkt_write(pkt, payload, sizeof(payload));
	zassert_equal(ret, 0, "");

	net_pkt_cursor_init(pkt);
	net_pkt_set_family(pkt, NET_AF_INET);
	net_pkt_set_ll_proto_type(pkt, NET_ETH_PTYPE_IP);

	net_if_queue_tx(bridge, pkt);

	/* give time to the processing threads to run */
	k_sleep(K_MSEC(100));
}

/* Every IPv4 frame that egressed a member port must carry the peer's unicast
 * MAC, never broadcast. At least one copy must have egressed.
 */
static void check_ipv4_unicast(const struct net_eth_addr *peer_mac)
{
	bool checked = false;
	int i;

	for (i = 0; i < 3; i++) {
		if (!eth_fake_data[i].last_ipv4_seen) {
			continue;
		}

		checked = true;

		zassert_false(net_eth_is_addr_broadcast(&eth_fake_data[i].last_ipv4_dst),
			      "iface %d: IPv4 frame sent to broadcast MAC",
			      net_if_get_by_iface(eth_fake_data[i].iface));
		zassert_mem_equal(&eth_fake_data[i].last_ipv4_dst, peer_mac,
				  sizeof(*peer_mac),
				  "iface %d: IPv4 frame dst MAC not resolved to peer",
				  net_if_get_by_iface(eth_fake_data[i].iface));
	}

	zassert_true(checked, "no IPv4 frame egressed any member port");
}

/* Cache hit: the neighbor is already in the bridge ARP cache, so the packet is
 * resolved and flooded to the members straight away.
 */
static void test_local_ipv4_tx_unicast(void)
{
	struct net_in_addr peer_ip = { { { 192, 0, 2, 2 } } };
	struct net_eth_addr peer_mac = {
		.addr = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 }
	};

	ensure_bridge_ipv4();

	/* Seed the bridge ARP cache as if the peer had already been resolved
	 * (this is what an incoming SYN/ARP from the peer would have done).
	 */
	net_arp_update(bridge, &peer_ip, &peer_mac, true);

	send_local_ipv4(&peer_ip);

	check_ipv4_unicast(&peer_mac);

	check_free_packet_count();
}

/* Cache miss: the neighbor is unknown, so the bridge must flood an ARP request
 * (not the data frame) and hold the packet until the reply resolves it. Once
 * resolved, the held packet is flushed to the members with the unicast MAC.
 */
static void test_local_ipv4_tx_unicast_arp_miss(void)
{
	struct net_in_addr peer_ip = { { { 192, 0, 2, 3 } } };
	struct net_eth_addr peer_mac = {
		.addr = { 0x02, 0x66, 0x77, 0x88, 0x99, 0xaa }
	};
	bool arp_requested = false;
	int i;

	ensure_bridge_ipv4();

	/* Make sure the peer is not resolved yet. */
	send_local_ipv4(&peer_ip);

	/* The data frame must not have been sent yet: it is queued pending ARP.
	 * Instead an ARP request must have been flooded to the member ports.
	 */
	for (i = 0; i < 3; i++) {
		zassert_false(eth_fake_data[i].last_ipv4_seen,
			      "iface %d: IPv4 frame sent before ARP resolved",
			      net_if_get_by_iface(eth_fake_data[i].iface));
		arp_requested |= eth_fake_data[i].arp_seen;
	}

	zassert_true(arp_requested, "no ARP request flooded on cache miss");

	/* Simulate the peer's ARP reply arriving: this resolves the entry and
	 * flushes the queued packet back through the bridge TX path.
	 */
	net_arp_update(bridge, &peer_ip, &peer_mac, false);

	/* give time to the processing threads to run */
	k_sleep(K_MSEC(100));

	check_ipv4_unicast(&peer_mac);

	check_free_packet_count();
}

/* A locally destined unicast frame arriving on a member port must be delivered
 * to the bridge, not dropped by the Ethernet "for me" check. Inject a unicast
 * ARP request for the bridge's own IP and verify the bridge answers: the reply
 * is flooded out the other member ports. If the request were dropped (e.g. due
 * to a mismatched bridge link address length), no reply would be produced.
 */
static void check_ipv4_dst(const struct net_eth_addr *expected)
{
	bool checked = false;

	for (int i = 0; i < 3; i++) {
		zassert_false(eth_fake_data[i].arp_seen,
			      "iface %d: ARP sent for non-unicast dst",
			      net_if_get_by_iface(eth_fake_data[i].iface));
		if (!eth_fake_data[i].last_ipv4_seen) {
			continue;
		}

		checked = true;

		zassert_mem_equal(&eth_fake_data[i].last_ipv4_dst, expected, sizeof(*expected),
				  "iface %d: wrong IPv4 frame dst MAC",
				  net_if_get_by_iface(eth_fake_data[i].iface));
	}

	zassert_true(checked, "no IPv4 frame egressed any member port");
}

/* Locally originated IPv4 broadcast and multicast must leave the member ports
 * directly, without ARP: the limited broadcast used to be dropped ("Gateway not
 * set"), subnet broadcast and multicast used to trigger an ARP request.
 */
static void test_local_ipv4_tx_bcast_mcast(void)
{
	struct net_in_addr bcast = { { { 255, 255, 255, 255 } } };
	struct net_in_addr subnet_bcast = { { { 192, 0, 2, 255 } } };
	struct net_in_addr mcast = { { { 224, 0, 0, 251 } } };
	struct net_eth_addr mcast_mac = {
		.addr = { 0x01, 0x00, 0x5e, 0x00, 0x00, 0xfb }
	};

	ensure_bridge_ipv4();

	send_local_ipv4(&bcast);
	check_ipv4_dst(net_eth_broadcast_addr());

	send_local_ipv4(&subnet_bcast);
	check_ipv4_dst(net_eth_broadcast_addr());

	send_local_ipv4(&mcast);
	check_ipv4_dst(&mcast_mac);

	check_free_packet_count();
}

static void test_local_unicast_delivered_to_bridge(void)
{
	struct net_in_addr peer_ip = { { { 192, 0, 2, 9 } } };
	struct net_eth_addr peer_mac = {
		.addr = { 0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee }
	};
	struct net_eth_hdr eth_hdr = { 0 };
	struct net_arp_hdr arp_hdr = { 0 };
	struct net_linkaddr *bridge_ll;
	bool reply_seen = false;
	struct net_pkt *pkt;
	int i, ret;

	ensure_bridge_ipv4();
	bridge_ll = net_if_get_link_addr(bridge);

	for (i = 0; i < 3; i++) {
		eth_fake_data[i].arp_seen = false;
	}

	pkt = net_pkt_rx_alloc_with_buffer(fake_iface[1],
					   sizeof(eth_hdr) + sizeof(arp_hdr),
					   NET_AF_UNSPEC, 0, K_FOREVER);
	zassert_not_null(pkt, "");

	/* Unicast Ethernet frame addressed to the bridge's own MAC. */
	memcpy(&eth_hdr.dst, bridge_ll->addr, sizeof(eth_hdr.dst));
	memcpy(&eth_hdr.src, peer_mac.addr, sizeof(eth_hdr.src));
	eth_hdr.type = net_htons(NET_ETH_PTYPE_ARP);

	/* ARP request: who-has <bridge_ip> tell <peer>. */
	arp_hdr.hwtype = net_htons(NET_ARP_HTYPE_ETH);
	arp_hdr.protocol = net_htons(NET_ETH_PTYPE_IP);
	arp_hdr.hwlen = NET_ETH_ADDR_LEN;
	arp_hdr.protolen = NET_ARP_IPV4_PTYPE_SIZE;
	arp_hdr.opcode = net_htons(NET_ARP_REQUEST);
	memcpy(&arp_hdr.src_hwaddr, peer_mac.addr, sizeof(arp_hdr.src_hwaddr));
	memcpy(arp_hdr.src_ipaddr, &peer_ip, sizeof(arp_hdr.src_ipaddr));
	memcpy(&arp_hdr.dst_hwaddr, bridge_ll->addr, sizeof(arp_hdr.dst_hwaddr));
	memcpy(arp_hdr.dst_ipaddr, &bridge_ip, sizeof(arp_hdr.dst_ipaddr));

	ret = net_pkt_write(pkt, &eth_hdr, sizeof(eth_hdr));
	zassert_equal(ret, 0, "");
	ret = net_pkt_write(pkt, &arp_hdr, sizeof(arp_hdr));
	zassert_equal(ret, 0, "");

	ret = net_recv_data(fake_iface[1], pkt);
	zassert_equal(ret, 0, "");

	/* give time to the processing threads to run */
	k_sleep(K_MSEC(100));

	for (i = 0; i < 3; i++) {
		reply_seen |= eth_fake_data[i].arp_seen;
	}

	zassert_true(reply_seen,
		     "unicast ARP request to bridge was dropped, no reply sent");

	check_free_packet_count();
}
#endif /* CONFIG_NET_IPV4 */

#if defined(CONFIG_NET_IPV6)
/* Locally originated IPv6 multicast must leave the member ports with its
 * 33:33:xx:xx:xx:xx MAC, not broadcast: the ports see the family reset to
 * AF_UNSPEC, so the Ethernet layer does not map the address itself.
 */
static void test_local_ipv6_tx_mcast(void)
{
	const struct net_eth_addr expected = {
		.addr = { 0x33, 0x33, 0x00, 0x00, 0x00, 0x01 }
	};
	static uint8_t payload[] = { 'p', 'i', 'n', 'g' };
	struct net_ipv6_hdr ip_hdr = { 0 };
	struct net_in6_addr dst;
	bool checked = false;
	struct net_pkt *pkt;
	int i, ret;

	for (i = 0; i < 3; i++) {
		eth_fake_data[i].last_ipv6_seen = false;
	}

	pkt = net_pkt_alloc_with_buffer(bridge, sizeof(ip_hdr) + sizeof(payload),
					NET_AF_INET6, NET_IPPROTO_UDP, K_FOREVER);
	zassert_not_null(pkt, "");

	net_ipv6_addr_create_ll_allnodes_mcast(&dst);
	ip_hdr.vtc = 0x60;
	ip_hdr.len = net_htons(sizeof(payload));
	ip_hdr.nexthdr = NET_IPPROTO_UDP;
	ip_hdr.hop_limit = 1;
	net_ipv6_addr_copy_raw(ip_hdr.dst, (uint8_t *)&dst);

	ret = net_pkt_write(pkt, &ip_hdr, sizeof(ip_hdr));
	zassert_equal(ret, 0, "");
	ret = net_pkt_write(pkt, payload, sizeof(payload));
	zassert_equal(ret, 0, "");

	net_pkt_cursor_init(pkt);
	net_pkt_set_family(pkt, NET_AF_INET6);
	net_pkt_set_ll_proto_type(pkt, NET_ETH_PTYPE_IPV6);

	net_if_queue_tx(bridge, pkt);

	/* give time to the processing threads to run */
	k_sleep(K_MSEC(100));

	for (i = 0; i < 3; i++) {
		if (!eth_fake_data[i].last_ipv6_seen) {
			continue;
		}

		checked = true;

		zassert_mem_equal(&eth_fake_data[i].last_ipv6_dst, &expected, sizeof(expected),
				  "iface %d: wrong IPv6 frame dst MAC",
				  net_if_get_by_iface(eth_fake_data[i].iface));
	}

	zassert_true(checked, "no IPv6 frame egressed any member port");

	check_free_packet_count();
}
#endif /* CONFIG_NET_IPV6 */

static void test_recv_with_bridge(void)
{
	int i, j;

	for (i = 0; i < 3; i++) {
		int src_if_idx = net_if_get_by_iface(fake_iface[i]);

		/* fake reception of packets */
		_recv_data(fake_iface[i]);

		/* give time to the processing threads to run */
		k_sleep(K_MSEC(100));

		/*
		 * fake_iface[0] and fake_iface[2] should have sent the packet
		 * but only if it didn't come from them.
		 * We skip fake_iface[1] handled above.
		 */
		for (j = 0; j < 3; j += 2) {
			struct net_pkt *pkt = eth_fake_data[j].sent_pkt;
			struct net_eth_hdr *hdr;

			if (eth_fake_data[j].iface == fake_iface[i]) {
				zassert_is_null(pkt, "");
				continue;
			}

			eth_fake_data[j].sent_pkt = NULL;
			zassert_not_null(pkt, "");

			/* make sure nothing messed up our ethernet header */
			hdr = NET_ETH_HDR(pkt);

			zassert_equal(hdr->dst.addr[0], 0xb2, "");
			zassert_equal(hdr->src.addr[0], 0xa2, "");
			zassert_equal(hdr->dst.addr[4], src_if_idx, "");
			zassert_equal(hdr->src.addr[3], src_if_idx, "");

			/* The bridge sends it on with the checksums of its sender */
			zexpect_true(net_pkt_is_chksum_done(pkt), "Forwarded frame not marked");

			net_pkt_unref(pkt);
		}
	}

	check_free_packet_count();
}

/* A frame that no other port can take is freed, not kept by the bridge.
 * The received frame is on the RX pool and its forwarded copy on the TX
 * pool, so a leak shows in one of them.
 */
static void test_recv_no_forwarding_port(void)
{
	struct k_mem_slab *rx, *tx;
	uint32_t rx_free, tx_free;

	net_pkt_get_info(&rx, &tx, NULL, NULL);

	/* test_recv_with_bridge() leaves what fake_iface[1] sent */
	for (int i = 0; i < 3; i++) {
		if (eth_fake_data[i].sent_pkt != NULL) {
			net_pkt_unref(eth_fake_data[i].sent_pkt);
			eth_fake_data[i].sent_pkt = NULL;
		}
	}

	net_if_down(fake_iface[1]);
	net_if_down(fake_iface[2]);

	rx_free = k_mem_slab_num_free_get(rx);
	tx_free = k_mem_slab_num_free_get(tx);

	_recv_data(fake_iface[0]);

	/* give time to the processing threads to run */
	k_sleep(K_MSEC(100));

	zexpect_equal(k_mem_slab_num_free_get(rx), rx_free, "RX packet leaked");
	zexpect_equal(k_mem_slab_num_free_get(tx), tx_free, "TX packet leaked");

	for (int i = 0; i < 3; i++) {
		zexpect_is_null(eth_fake_data[i].sent_pkt, "Frame sent on fake_iface[%d]", i);
	}

	net_if_up(fake_iface[1]);
	net_if_up(fake_iface[2]);
}

/* Release what the fake driver kept and tell which ports sent a frame */
static uint32_t collect_sent(void)
{
	uint32_t sent = 0U;

	for (int i = 0; i < 3; i++) {
		if (eth_fake_data[i].sent_pkt != NULL) {
			sent |= BIT(i);
			net_pkt_unref(eth_fake_data[i].sent_pkt);
			eth_fake_data[i].sent_pkt = NULL;
		}
	}

	return sent;
}

/* Receive a frame from src to dst on fake_iface[idx] and tell which ports
 * sent it on.
 */
static uint32_t recv_frame_and_collect(int idx, const struct net_eth_addr *src,
				       const struct net_eth_addr *dst)
{
	static const uint8_t data[] = {'r', 's', 'v', 'd'};
	struct net_eth_hdr eth_hdr;
	struct net_pkt *pkt;

	pkt = net_pkt_rx_alloc_with_buffer(fake_iface[idx], sizeof(eth_hdr) + sizeof(data),
					   NET_AF_UNSPEC, 0, K_FOREVER);
	zassert_not_null(pkt, "");

	memcpy(&eth_hdr.dst, dst, sizeof(eth_hdr.dst));
	memcpy(&eth_hdr.src, src, sizeof(eth_hdr.src));
	eth_hdr.type = net_htons(NET_ETH_PTYPE_ALL);

	zassert_equal(net_pkt_write(pkt, &eth_hdr, sizeof(eth_hdr)), 0, "");
	zassert_equal(net_pkt_write(pkt, data, sizeof(data)), 0, "");
	zassert_equal(net_recv_data(fake_iface[idx], pkt), 0, "");

	/* give time to the processing threads to run */
	k_sleep(K_MSEC(20));

	return collect_sent();
}

/* The reserved addresses 01-80-C2-00-00-00 to 01-80-C2-00-00-0F are never
 * forwarded, the address after them is.
 */
static void test_recv_reserved_addresses(void)
{
	static const struct net_eth_addr src = {{0x02, 0x00, 0x5e, 0x30, 0x00, 0x01}};
	struct net_eth_addr dst = {{0x01, 0x80, 0xc2, 0x00, 0x00, 0x00}};

	/* Release what an earlier test left in the fake driver */
	(void)collect_sent();

	for (uint8_t last = 0x00; last <= 0x0f; last++) {
		dst.addr[5] = last;
		zexpect_equal(recv_frame_and_collect(0, &src, &dst), 0U,
			      "Frame to 01:80:c2:00:00:%02x forwarded", last);
	}

	dst.addr[5] = 0x10;
	zexpect_equal(recv_frame_and_collect(0, &src, &dst), BIT(1) | BIT(2),
		      "Frame to 01:80:c2:00:00:10 not forwarded");

	check_free_packet_count();
}

/* Receive a frame on fake_iface[idx] and tell which ports sent it on */
static uint32_t recv_and_collect(int idx)
{
	_recv_data(fake_iface[idx]);

	/* give time to the processing threads to run */
	k_sleep(K_MSEC(100));

	return collect_sent();
}

/* A port that is not forwarding neither sends nor passes on frames */
static void test_port_state_gating(void)
{
	static const enum eth_bridge_port_state blocked[] = {
		ETH_BRIDGE_PORT_STATE_DISCARDING,
		ETH_BRIDGE_PORT_STATE_LEARNING,
	};
	int ret;

	(void)collect_sent();

	zexpect_equal(eth_bridge_port_get_state(fake_iface[1]), ETH_BRIDGE_PORT_STATE_FORWARDING,
		      "A new port is not forwarding");

	ARRAY_FOR_EACH(blocked, i) {
		ret = eth_bridge_port_set_state(bridge, fake_iface[1], blocked[i]);
		zassert_equal(ret, 0, "Cannot set port state %d (%d)", blocked[i], ret);

		zexpect_equal(recv_and_collect(0), BIT(2), "Flood reached a port in state %d",
			      blocked[i]);
		zexpect_equal(recv_and_collect(1), 0U, "Frame from a port in state %d forwarded",
			      blocked[i]);
	}

	ret = eth_bridge_port_set_state(bridge, fake_iface[1], ETH_BRIDGE_PORT_STATE_FORWARDING);
	zassert_equal(ret, 0, "Cannot set the port forwarding (%d)", ret);

	zexpect_equal(recv_and_collect(0), BIT(1) | BIT(2), "Flood not restored");
	zexpect_equal(recv_and_collect(1), BIT(0) | BIT(2), "Forwarding not restored");

	zexpect_equal(eth_bridge_port_set_state(bridge, fake_iface[1], 42), -EINVAL,
		      "Invalid state accepted");
	zexpect_equal(eth_bridge_port_set_state(bridge, bridge, ETH_BRIDGE_PORT_STATE_FORWARDING),
		      -ENOENT, "State set on an interface that is not a port");

	check_free_packet_count();
}

static void test_recv_with_bridge_fdb(void)
{
	struct net_eth_addr mac;
	struct net_pkt *pkt;
	struct net_eth_hdr *hdr;
	uint8_t iface0_index = net_if_get_by_iface(fake_iface[0]);
	int ret;

	/* Add FDB entry: forward fake_iface[0] rx pkt to fake_iface[1] tx path */
	mac.addr[0] = 0xb2;
	mac.addr[1] = 0x11;
	mac.addr[2] = 0x22;
	mac.addr[3] = 0x33;
	mac.addr[4] = iface0_index;
	mac.addr[5] = 0x55;

	ret = eth_bridge_fdb_add(&mac, fake_iface[1]);
	zassert_equal(ret, 0, "");

	/* fake reception of packets */
	_recv_data(fake_iface[0]);

	/* give time to the processing threads to run */
	k_sleep(K_MSEC(100));

	/* check fake_iface[0] tx path */
	pkt = eth_fake_data[0].sent_pkt;
	zassert_is_null(pkt, "");

	/* check fake_iface[2] tx path */
	pkt = eth_fake_data[2].sent_pkt;
	zassert_is_null(pkt, "");

	/* check fake_iface[1] tx path */
	pkt = eth_fake_data[1].sent_pkt;

	eth_fake_data[1].sent_pkt = NULL;
	zassert_not_null(pkt, "");

	/* make sure nothing messed up our ethernet header */
	hdr = NET_ETH_HDR(pkt);

	zassert_equal(hdr->dst.addr[0], 0xb2, "");
	zassert_equal(hdr->src.addr[0], 0xa2, "");
	zassert_equal(hdr->dst.addr[4], iface0_index, "");
	zassert_equal(hdr->src.addr[3], iface0_index, "");

	net_pkt_unref(pkt);

	check_free_packet_count();
}

/* Destination of the frames _recv_data() builds on fake_iface[idx] */
static void recv_data_dst(int idx, struct net_eth_addr *mac)
{
	mac->addr[0] = 0xb2;
	mac->addr[1] = 0x11;
	mac->addr[2] = 0x22;
	mac->addr[3] = 0x33;
	mac->addr[4] = net_if_get_by_iface(fake_iface[idx]);
	mac->addr[5] = 0x55;
}

struct fdb_count_data {
	struct net_if *iface;
	uint8_t flags;
	int count;
};

static void fdb_count_cb(struct eth_bridge_fdb_entry *entry, void *user_data)
{
	struct fdb_count_data *data = user_data;

	if (entry->iface == data->iface && (entry->flags & data->flags) != 0U) {
		data->count++;
	}
}

/* Count the static FDB entries of a port; learning adds dynamic ones */
static int fdb_count(struct net_if *iface)
{
	struct fdb_count_data data = {
		.iface = iface,
		.flags = ETHERNET_BRIDGE_FDB_FLAG_STATIC,
	};

	eth_bridge_fdb_foreach(fdb_count_cb, &data);

	return data.count;
}

/* A frame whose destination has an FDB entry on its ingress port is
 * filtered: it is not sent back out of that port, nor flooded.
 */
static void test_recv_with_bridge_fdb_ingress(void)
{
	struct net_eth_addr mac;
	int ret;

	recv_data_dst(0, &mac);

	/* Moves the entry test_recv_with_bridge_fdb() put on fake_iface[1] */
	ret = eth_bridge_fdb_add(&mac, fake_iface[0]);
	zassert_equal(ret, 0, "Cannot add FDB entry (%d)", ret);

	_recv_data(fake_iface[0]);

	/* give time to the processing threads to run */
	k_sleep(K_MSEC(100));

	for (int i = 0; i < 3; i++) {
		zexpect_is_null(eth_fake_data[i].sent_pkt, "Frame sent on fake_iface[%d]", i);

		if (eth_fake_data[i].sent_pkt != NULL) {
			net_pkt_unref(eth_fake_data[i].sent_pkt);
			eth_fake_data[i].sent_pkt = NULL;
		}
	}

	ret = eth_bridge_fdb_del(&mac, fake_iface[0]);
	zexpect_equal(ret, 0, "Cannot delete FDB entry (%d)", ret);

	check_free_packet_count();
}

/* Deleting the FDB entries of a port deletes all of them and only those */
static void test_fdb_del_iface(void)
{
	struct net_eth_addr mac = {.addr = {0x02, 0x00, 0x5e, 0x10, 0x00, 0x00}};
	int ret;

	for (int i = 0; i < 3; i++) {
		mac.addr[5] = i;
		ret = eth_bridge_fdb_add(&mac, fake_iface[1]);
		zassert_equal(ret, 0, "Cannot add FDB entry %d (%d)", i, ret);
	}

	mac.addr[5] = 0x10;
	ret = eth_bridge_fdb_add(&mac, fake_iface[2]);
	zassert_equal(ret, 0, "Cannot add FDB entry (%d)", ret);

	zexpect_equal(fdb_count(fake_iface[1]), 3, "Unexpected entries on fake_iface[1]");

	ret = eth_bridge_fdb_del_iface(fake_iface[1]);
	zexpect_equal(ret, 0, "Cannot delete entries of fake_iface[1] (%d)", ret);

	zexpect_equal(fdb_count(fake_iface[1]), 0, "Entries left on fake_iface[1]");
	zexpect_equal(fdb_count(fake_iface[2]), 1, "Entry of fake_iface[2] deleted");

	ret = eth_bridge_fdb_del_iface(fake_iface[2]);
	zexpect_equal(ret, 0, "Cannot delete entries of fake_iface[2] (%d)", ret);
	zexpect_equal(fdb_count(fake_iface[2]), 0, "Entries left on fake_iface[2]");
}

/* A NULL interface deletes from every interface, as the API documents */
static void test_fdb_del_any_iface(void)
{
	/* A multicast address can have an entry on several ports */
	struct net_eth_addr mcast = {.addr = {0x01, 0x00, 0x5e, 0x10, 0x00, 0x01}};
	struct net_eth_addr ucast = {.addr = {0x02, 0x00, 0x5e, 0x10, 0x00, 0x20}};
	int ret;

	ret = eth_bridge_fdb_add(&mcast, fake_iface[0]);
	zassert_equal(ret, 0, "Cannot add FDB entry (%d)", ret);
	ret = eth_bridge_fdb_add(&mcast, fake_iface[1]);
	zassert_equal(ret, 0, "Cannot add FDB entry (%d)", ret);
	ret = eth_bridge_fdb_add(&ucast, fake_iface[2]);
	zassert_equal(ret, 0, "Cannot add FDB entry (%d)", ret);

	ret = eth_bridge_fdb_del(&mcast, NULL);
	zexpect_equal(ret, 0, "Cannot delete address from any interface (%d)", ret);
	zexpect_equal(fdb_count(fake_iface[0]), 0, "Entry left on fake_iface[0]");
	zexpect_equal(fdb_count(fake_iface[1]), 0, "Entry left on fake_iface[1]");
	zexpect_equal(fdb_count(fake_iface[2]), 1, "Other address deleted");

	ret = eth_bridge_fdb_del(&mcast, NULL);
	zexpect_equal(ret, -ENOENT, "Deleted a missing address (%d)", ret);

	ret = eth_bridge_fdb_add(&mcast, fake_iface[0]);
	zassert_equal(ret, 0, "Cannot add FDB entry (%d)", ret);

	ret = eth_bridge_fdb_del_iface(NULL);
	zexpect_equal(ret, 0, "Cannot delete entries of every interface (%d)", ret);

	for (int i = 0; i < 3; i++) {
		zexpect_equal(fdb_count(fake_iface[i]), 0, "Entries left on fake_iface[%d]", i);
	}
}

#if defined(CONFIG_NET_ETHERNET_BRIDGE_FDB_LEARNING)
static int fdb_count_all(void)
{
	int count = 0;

	for (int i = 0; i < 3; i++) {
		struct fdb_count_data data = {
			.iface = fake_iface[i],
			.flags = ETHERNET_BRIDGE_FDB_FLAG_STATIC | ETHERNET_BRIDGE_FDB_FLAG_DYNAMIC,
		};

		eth_bridge_fdb_foreach(fdb_count_cb, &data);
		count += data.count;
	}

	return count;
}

/* The source of a received frame is learned, so that frames to it go out
 * of its port only, and follow it when it moves to another port.
 */
static void test_fdb_learning(void)
{
	static const struct net_eth_addr station = {{0x02, 0x00, 0x5e, 0x20, 0x00, 0x01}};
	static const struct net_eth_addr peer = {{0x02, 0x00, 0x5e, 0x20, 0x00, 0x02}};
	int ret;

	(void)collect_sent();

	/* Unknown yet: flooded, and learned on fake_iface[0] */
	zexpect_equal(recv_frame_and_collect(0, &station, &peer), BIT(1) | BIT(2),
		      "Frame to an unknown destination not flooded");
	zexpect_equal(recv_frame_and_collect(1, &peer, &station), BIT(0),
		      "Frame to a learned station not sent to its port only");

	/* The station moves to fake_iface[2]; the peer was learned meanwhile */
	zexpect_equal(recv_frame_and_collect(2, &station, &peer), BIT(1),
		      "Frame to a learned station not sent to its port only");
	zexpect_equal(recv_frame_and_collect(1, &peer, &station), BIT(2),
		      "Learned entry did not follow the station");

	ret = eth_bridge_fdb_del((struct net_eth_addr *)&station, fake_iface[2]);
	zexpect_equal(ret, 0, "Cannot delete the learned entry (%d)", ret);
	ret = eth_bridge_fdb_del((struct net_eth_addr *)&peer, fake_iface[1]);
	zexpect_equal(ret, 0, "Cannot delete the learned entry (%d)", ret);

	check_free_packet_count();
}

/* A frame with the bridge's own address as source is not learned, and a
 * frame for the bridge is delivered to it, not sent to a port.
 */
static void test_fdb_learning_own_address(void)
{
	static const struct net_eth_addr peer = {{0x02, 0x00, 0x5e, 0x23, 0x00, 0x02}};
	struct net_eth_addr own;
	int entries;

	memcpy(own.addr, net_if_get_link_addr(bridge)->addr, sizeof(own.addr));
	(void)collect_sent();
	entries = fdb_count_all();

	(void)recv_frame_and_collect(0, &own, &peer);
	zexpect_equal(fdb_count_all(), entries, "The bridge address was learned");

	zassert_equal(eth_bridge_fdb_add(&own, fake_iface[0]), 0, "");
	zexpect_equal(recv_frame_and_collect(1, &peer, &own), 0U,
		      "Frame to the bridge address sent to a port");
	zassert_equal(eth_bridge_fdb_del(&own, fake_iface[0]), 0, "");
	zassert_equal(eth_bridge_fdb_del((struct net_eth_addr *)&peer, fake_iface[1]), 0, "");

	check_free_packet_count();
}

/* Learning never changes a static entry */
static void test_fdb_learning_keeps_static(void)
{
	static const struct net_eth_addr station = {{0x02, 0x00, 0x5e, 0x21, 0x00, 0x01}};
	static const struct net_eth_addr peer = {{0x02, 0x00, 0x5e, 0x21, 0x00, 0x02}};
	int ret;

	(void)collect_sent();

	ret = eth_bridge_fdb_add((struct net_eth_addr *)&station, fake_iface[0]);
	zassert_equal(ret, 0, "Cannot add FDB entry (%d)", ret);

	/* The station shows up behind another port */
	(void)recv_frame_and_collect(2, &station, &peer);

	zexpect_equal(recv_frame_and_collect(1, &peer, &station), BIT(0),
		      "Static entry changed by learning");
	zexpect_equal(fdb_count(fake_iface[0]), 1, "Static entry lost");

	ret = eth_bridge_fdb_del((struct net_eth_addr *)&station, fake_iface[0]);
	zexpect_equal(ret, 0, "Cannot delete FDB entry (%d)", ret);
	(void)eth_bridge_fdb_del((struct net_eth_addr *)&peer, fake_iface[1]);

	check_free_packet_count();
}

/* A flush removes the entries of one port or of the whole bridge */
static void test_fdb_flush(void)
{
	static const struct net_eth_addr a = {{0x02, 0x00, 0x5e, 0x23, 0x00, 0x01}};
	static const struct net_eth_addr b = {{0x02, 0x00, 0x5e, 0x23, 0x00, 0x02}};
	static const struct net_eth_addr c = {{0x02, 0x00, 0x5e, 0x23, 0x00, 0x03}};
	int ret;

	(void)collect_sent();

	/* Start from an empty table: earlier tests leave learned entries */
	eth_bridge_fdb_flush(bridge, NULL, false);
	zassert_equal(fdb_count_all(), 0, "Entries left after a full flush");

	/* a learned on fake_iface[0], b learned on fake_iface[2] */
	(void)recv_frame_and_collect(0, &a, &b);
	(void)recv_frame_and_collect(2, &b, &a);

	ret = eth_bridge_fdb_add((struct net_eth_addr *)&c, fake_iface[0]);
	zassert_equal(ret, 0, "Cannot add FDB entry (%d)", ret);

	zassert_equal(fdb_count_all(), 3, "Unexpected FDB entries");

	eth_bridge_fdb_flush(bridge, fake_iface[0], true);

	zexpect_equal(fdb_count_all(), 2, "Not only the learned entry of the port removed");
	zexpect_equal(fdb_count(fake_iface[0]), 1, "Static entry removed by a dynamic flush");
	zexpect_equal(recv_frame_and_collect(1, &c, &a), BIT(0) | BIT(2),
		      "Frame to a flushed station not flooded");

	eth_bridge_fdb_flush(bridge, NULL, false);

	zexpect_equal(fdb_count_all(), 0, "Entries left after a full flush");

	check_free_packet_count();
}

#if CONFIG_NET_ETHERNET_BRIDGE_FDB_AGEING_TIME < 5
/* A learned entry ages out, a static one does not */
static void test_fdb_ageing(void)
{
	static const struct net_eth_addr station = {{0x02, 0x00, 0x5e, 0x24, 0x00, 0x01}};
	static const struct net_eth_addr fixed = {{0x02, 0x00, 0x5e, 0x24, 0x00, 0x02}};
	static const struct net_eth_addr peer = {{0x02, 0x00, 0x5e, 0x24, 0x00, 0x03}};
	int ret;

	(void)collect_sent();

	ret = eth_bridge_fdb_add((struct net_eth_addr *)&fixed, fake_iface[2]);
	zassert_equal(ret, 0, "Cannot add FDB entry (%d)", ret);

	(void)recv_frame_and_collect(0, &station, &peer);

	zexpect_equal(recv_frame_and_collect(1, &peer, &station), BIT(0), "Station not learned");

	/* No frame from the station: its entry expires. The peer is also
	 * learned, on fake_iface[1], and expires as well.
	 */
	k_sleep(K_SECONDS(CONFIG_NET_ETHERNET_BRIDGE_FDB_AGEING_TIME + 2));

	zexpect_equal(fdb_count_all(), 1, "Learned entries not aged out");
	zexpect_equal(fdb_count(fake_iface[2]), 1, "Static entry aged out");

	ret = eth_bridge_fdb_del((struct net_eth_addr *)&fixed, fake_iface[2]);
	zexpect_equal(ret, 0, "Cannot delete FDB entry (%d)", ret);

	/* Nothing to forward to now: the frame floods */
	zexpect_equal(recv_frame_and_collect(1, &peer, &station), BIT(0) | BIT(2),
		      "Frame to an aged out station not flooded");

	eth_bridge_fdb_flush(bridge, NULL, false);

	check_free_packet_count();
}
#endif

/* With a full table nothing more is learned, so frames are flooded */
static void test_fdb_learning_table_full(void)
{
	struct net_eth_addr src = {{0x02, 0x00, 0x5e, 0x22, 0x00, 0x00}};
	static const struct net_eth_addr peer = {{0x02, 0x00, 0x5e, 0x22, 0x01, 0x00}};
	int free_entries;

	(void)collect_sent();

	free_entries = CONFIG_NET_ETHERNET_BRIDGE_FDB_MAX_ENTRIES - fdb_count_all();
	zassert_true(free_entries > 0, "FDB already full");

	for (int i = 0; i < free_entries; i++) {
		src.addr[5] = (uint8_t)i;
		(void)recv_frame_and_collect(0, &src, &peer);
	}

	zexpect_equal(fdb_count_all(), CONFIG_NET_ETHERNET_BRIDGE_FDB_MAX_ENTRIES,
		      "Table not full");

	/* One more station: not learned */
	src.addr[5] = (uint8_t)free_entries;
	(void)recv_frame_and_collect(0, &src, &peer);

	zexpect_equal(recv_frame_and_collect(1, &peer, &src), BIT(0) | BIT(2),
		      "Frame to a station not learned is not flooded");

	/* A static entry still fits, in place of a learned one */
	zexpect_equal(eth_bridge_fdb_add((struct net_eth_addr *)&peer, fake_iface[1]), 0,
		      "Learned entries keep a static one out");
	zexpect_equal(fdb_count(fake_iface[1]), 1, "Static entry not added");
	zexpect_equal(fdb_count_all(), CONFIG_NET_ETHERNET_BRIDGE_FDB_MAX_ENTRIES,
		      "Table not full");

	for (int i = 0; i < 3; i++) {
		zexpect_equal(eth_bridge_fdb_del_iface(fake_iface[i]), 0,
			      "Cannot flush fake_iface[%d]", i);
	}

	zexpect_equal(fdb_count_all(), 0, "Entries left");

	check_free_packet_count();
}
#endif /* CONFIG_NET_ETHERNET_BRIDGE_FDB_LEARNING */

static void test_recv_after_bridging(void)
{
	int ret;

	ret = net_if_down(bridge);
	zassert_equal(ret, 0, "");

	/* remove our interfaces from the bridge */
	ret = eth_bridge_iface_remove(bridge, fake_iface[0]);
	zassert_equal(ret, 0, "");
	ret = eth_bridge_iface_remove(bridge, fake_iface[1]);
	zassert_equal(ret, 0, "");
	ret = eth_bridge_iface_remove(bridge, fake_iface[2]);
	zassert_equal(ret, 0, "");

	/* If there are not enough interfaces in the bridge, it is not created */
	ret = net_if_up(bridge);
	zassert_equal(ret, -ENOENT, "");

	eth_fake_data[0].sent_pkt = eth_fake_data[1].sent_pkt =
		eth_fake_data[2].sent_pkt = NULL;

	/* things should have returned to the pre-bridging state */
	test_recv_before_bridging();
}

/* Make sure bridge interface support promiscuous API */
ZTEST(net_eth_bridge, test_verify_promisc_mode)
{
	int ret;

	ret = net_promisc_mode_on(bridge);
	zassert_equal(ret, 0, "");
}

ZTEST(net_eth_bridge, test_net_eth_bridge)
{
	DBG("Before bridging\n");
	test_iface_setup();
	test_recv_before_bridging();
	DBG("With bridging\n");
	test_setup_bridge();
	test_bridge_link_addr();
#if defined(NET_ETH_MCAST_FILTER_SUPPORTED)
	test_bridge_mcast();
	test_bridge_mcast_port();
	test_bridge_mcast_port_own();
	test_bridge_mcast_port_full();
#if defined(CONFIG_NET_IPV4)
	test_bridge_mcast_ipv4();
#endif
#endif
#if defined(CONFIG_NET_IPV4)
	test_local_ipv4_tx_unicast();
	test_local_ipv4_tx_unicast_arp_miss();
	test_local_ipv4_tx_bcast_mcast();
	test_local_unicast_delivered_to_bridge();
#endif
#if defined(CONFIG_NET_IPV6)
	test_local_ipv6_tx_mcast();
#endif
	test_recv_with_bridge();
	test_recv_no_forwarding_port();
	test_recv_reserved_addresses();
	test_port_state_gating();
	test_recv_with_bridge_fdb();
	test_recv_with_bridge_fdb_ingress();
	test_fdb_del_iface();
	test_fdb_del_any_iface();
#if defined(CONFIG_NET_ETHERNET_BRIDGE_FDB_LEARNING)
	test_fdb_learning();
	test_fdb_learning_own_address();
	test_fdb_learning_keeps_static();
	test_fdb_flush();
#if CONFIG_NET_ETHERNET_BRIDGE_FDB_AGEING_TIME < 5
	test_fdb_ageing();
#endif
	test_fdb_learning_table_full();
#endif
	DBG("After bridging\n");
	test_recv_after_bridging();
}

ZTEST_SUITE(net_eth_bridge, NULL, NULL, NULL, NULL, NULL);

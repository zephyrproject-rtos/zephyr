/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/* The responder probes once per interface and address family, and starts to
 * announce when all of those probes have ended without a conflict. This checks
 * the bookkeeping over three rounds of probes: in the first one another host
 * owns the name, in the other two, after the network was disconnected, the
 * name is free. The state of the responder is global, so this needs an image
 * of its own.
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(mdns_probe_conflict_test, LOG_LEVEL_DBG);

#include <zephyr/net/dummy.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/net_event.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/ztest.h>

#include "ipv6.h"

#define MDNS_PORT      5353
#define DNS_FLAG_QR    BIT(15)
#define PROBE_TIMEOUT  K_MSEC(500)
/* A probe ends 1750 ms after it was sent if nobody answers it, and it is sent
 * after a delay of up to 250 ms
 */
#define PROBE_DURATION 1750
/* The time of a probe is taken in the driver, after the resolver has set the
 * deadline, so the measured time can be a bit shorter
 */
#define PROBE_MARGIN   10
#define PROBE_WINDOW   K_MSEC(2500)
#define EVENT_TIMEOUT  K_SECONDS(1)

static struct net_if *iface;
static uint8_t mac_addr[] = {0x00, 0x00, 0x5e, 0x00, 0x53, 0x01};

static struct net_in_addr addr4[] = {
	{{{192, 0, 2, 1}}},
	{{{192, 0, 2, 2}}},
	{{{192, 0, 2, 3}}},
};
static struct net_in6_addr addr6[] = {
	{{{0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}}},
	{{{0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2}}},
	{{{0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 3}}},
};
static struct net_in6_addr peer6 = {
	{{0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff}}};

static K_SEM_DEFINE(probe4_sent, 0, K_SEM_MAX_LIMIT);
static K_SEM_DEFINE(probe6_sent, 0, K_SEM_MAX_LIMIT);
static K_SEM_DEFINE(announced, 0, K_SEM_MAX_LIMIT);
static K_SEM_DEFINE(disconnected, 0, 1);
static uint16_t probe6_port;
static int64_t last_probe_time;
static int64_t announce_time;
static struct net_mgmt_event_callback mgmt_cb;

static void iface_init(struct net_if *net_iface)
{
	net_if_set_link_addr(net_iface, mac_addr, sizeof(mac_addr), NET_LINK_ETHERNET);
	net_if_flag_set(net_iface, NET_IF_IPV6_NO_ND);
}

static int iface_send(const struct device *dev, struct net_pkt *pkt)
{
	net_sa_family_t family = net_pkt_family(pkt);
	size_t ip_len = family == NET_AF_INET ? sizeof(struct net_ipv4_hdr)
					      : sizeof(struct net_ipv6_hdr);
	uint8_t proto = family == NET_AF_INET ? NET_IPV4_HDR(pkt)->proto
					      : NET_IPV6_HDR(pkt)->nexthdr;
	struct net_pkt_cursor backup;
	uint16_t src_port, dst_port, flags;

	ARG_UNUSED(dev);

	if (proto != NET_IPPROTO_UDP) {
		return 0;
	}

	net_pkt_cursor_backup(pkt, &backup);
	net_pkt_cursor_init(pkt);
	net_pkt_set_overwrite(pkt, true);

	if (net_pkt_skip(pkt, ip_len) == 0 && net_pkt_read_be16(pkt, &src_port) == 0 &&
	    net_pkt_read_be16(pkt, &dst_port) == 0 &&
	    net_pkt_skip(pkt, sizeof(struct net_udp_hdr) - 2 * sizeof(uint16_t) +
				      sizeof(uint16_t)) == 0 &&
	    net_pkt_read_be16(pkt, &flags) == 0 && dst_port == MDNS_PORT) {
		if ((flags & DNS_FLAG_QR) != 0) {
			if (announce_time == 0) {
				announce_time = k_uptime_get();
			}

			k_sem_give(&announced);
		} else if (family == NET_AF_INET) {
			last_probe_time = k_uptime_get();
			k_sem_give(&probe4_sent);
		} else {
			last_probe_time = k_uptime_get();
			probe6_port = src_port;
			k_sem_give(&probe6_sent);
		}
	}

	net_pkt_cursor_restore(pkt, &backup);

	return 0;
}

static DEVICE_API(dummy, iface_api) = {
	.iface_api.init = iface_init,
	.send = iface_send,
};

NET_DEVICE_INIT(probe_conflict_iface, "iface", NULL, NULL, NULL, NULL,
		CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &iface_api, DUMMY_L2,
		NET_L2_GET_CTX_TYPE(DUMMY_L2), 127);

/* Runs after the handler of the responder, which is a static one */
static void event_handler(struct net_mgmt_event_callback *cb, uint64_t mgmt_event,
			  struct net_if *net_iface)
{
	ARG_UNUSED(cb);
	ARG_UNUSED(net_iface);

	if (mgmt_event == NET_EVENT_L4_DISCONNECTED) {
		k_sem_give(&disconnected);
	}
}

static void add_addresses(int idx)
{
	struct net_if_addr *ifaddr;

	ifaddr = net_if_ipv6_addr_add(iface, &addr6[idx], NET_ADDR_MANUAL, 0);
	zassert_not_null(ifaddr, "Cannot add IPv6 address %d", idx);
	ifaddr->addr_state = NET_ADDR_PREFERRED;

	zassert_not_null(net_if_ipv4_addr_add(iface, &addr4[idx], NET_ADDR_MANUAL, 0),
			 "Cannot add IPv4 address %d", idx);
}

/* Claim zephyr.local, as its owner does when the name is probed */
static void send_conflict(void)
{
	static const uint8_t reply[] = {
		/* Header: authoritative response, one answer */
		0x00, 0x00, 0x84, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
		/* zephyr.local AAAA IN with the cache-flush bit, TTL 120, fe80::ff */
		0x06, 'z', 'e', 'p', 'h', 'y', 'r', 0x05, 'l', 'o', 'c', 'a', 'l', 0x00,
		0x00, 0x1c, 0x80, 0x01, 0x00, 0x00, 0x00, 0x78, 0x00, 0x10,
		0xfe, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xff,
	};
	struct net_pkt *pkt;

	pkt = net_pkt_alloc_with_buffer(iface, sizeof(struct net_udp_hdr) + sizeof(reply),
					NET_AF_INET6, NET_IPPROTO_UDP, K_SECONDS(1));
	zassert_not_null(pkt, "Cannot allocate packet");

	net_pkt_set_ipv6_hop_limit(pkt, 255);
	zassert_ok(net_ipv6_create(pkt, &peer6, &addr6[0]));
	zassert_ok(net_pkt_write_be16(pkt, MDNS_PORT));
	zassert_ok(net_pkt_write_be16(pkt, probe6_port));
	zassert_ok(net_pkt_write_be16(pkt, sizeof(struct net_udp_hdr) + sizeof(reply)));
	zassert_ok(net_pkt_write_be16(pkt, 0));
	zassert_ok(net_pkt_write(pkt, reply, sizeof(reply)));

	net_pkt_cursor_init(pkt);
	zassert_ok(net_ipv6_finalize(pkt, NET_IPPROTO_UDP));
	zassert_ok(net_recv_data(iface, pkt), "Cannot receive packet");
}

ZTEST(mdns_responder_probe_conflict, test_probe_again_after_conflict)
{
	/* Both address families probe, the IPv6 one finds the name in use */
	zassert_ok(k_sem_take(&probe6_sent, PROBE_TIMEOUT), "No IPv6 probe");
	zassert_ok(k_sem_take(&probe4_sent, PROBE_TIMEOUT), "No IPv4 probe");
	send_conflict();

	zassert_not_ok(k_sem_take(&announced, PROBE_WINDOW),
		       "Announced a name another host owns");

	/* A new network, where nobody owns the name */
	net_mgmt_event_notify(NET_EVENT_L4_DISCONNECTED, iface);
	zassert_ok(k_sem_take(&disconnected, EVENT_TIMEOUT), "No disconnect event");

	k_sem_reset(&probe4_sent);
	k_sem_reset(&probe6_sent);
	add_addresses(1);

	zexpect_ok(k_sem_take(&probe6_sent, PROBE_TIMEOUT), "No IPv6 probe after the conflict");
	zexpect_ok(k_sem_take(&probe4_sent, PROBE_TIMEOUT), "No IPv4 probe after the conflict");
	zassert_ok(k_sem_take(&announced, PROBE_WINDOW), "The responder did not start");
	zexpect_true(announce_time - last_probe_time >= PROBE_DURATION - PROBE_MARGIN,
		     "Announced %lld ms after the last probe was sent",
		     (long long)(announce_time - last_probe_time));

	/* Addresses added later are probed for too */
	add_addresses(2);

	zexpect_ok(k_sem_take(&probe6_sent, PROBE_TIMEOUT), "No IPv6 probe after the start");
	zexpect_ok(k_sem_take(&probe4_sent, PROBE_TIMEOUT), "No IPv4 probe after the start");
}

static void *test_setup(void)
{
	iface = net_if_get_first_by_type(&NET_L2_GET_NAME(DUMMY));
	zassert_not_null(iface, "No interface");

	net_mgmt_init_event_callback(&mgmt_cb, event_handler, NET_EVENT_L4_DISCONNECTED);
	net_mgmt_add_event_callback(&mgmt_cb);

	add_addresses(0);
	net_ipv6_nbr_add(iface, &peer6, net_if_get_link_addr(iface), false,
			 NET_IPV6_NBR_STATE_STATIC);

	return NULL;
}

ZTEST_SUITE(mdns_responder_probe_conflict, NULL, test_setup, NULL, NULL, NULL);

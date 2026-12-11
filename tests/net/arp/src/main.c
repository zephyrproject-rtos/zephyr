/* main.c - Application main entry point */

/*
 * Copyright (c) 2016 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(net_test, CONFIG_NET_ARP_LOG_LEVEL);

#include <zephyr/kernel.h>
#include <zephyr/linker/sections.h>

#include <zephyr/tc_util.h>

#include <zephyr/types.h>
#include <stddef.h>
#include <string.h>
#include <errno.h>
#include <zephyr/device.h>
#include <zephyr/init.h>
#include <zephyr/net/net_core.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/dummy.h>
#include <zephyr/ztest.h>
#include <zephyr/random/random.h>

#include "arp.h"

#define NET_LOG_ENABLED 1
#include "net_private.h"

static bool req_test;

static char *app_data = "0123456789";

static bool entry_found;
static struct net_eth_addr *expected_hwaddr;

static struct net_pkt *pending_pkt;

static struct net_eth_addr eth_hwaddr = { { 0x42, 0x11, 0x69, 0xde, 0xfa, 0xec } };

static int send_status = -EINVAL;

/* Returned by the fake driver for ARP requests when non-zero. */
static int arp_req_send_ret;

struct net_arp_context {
	uint8_t mac_addr[sizeof(struct net_eth_addr)];
	struct net_linkaddr ll_addr;
};

int net_arp_dev_init(const struct device *dev)
{
	ARG_UNUSED(dev);

	return 0;
}

static uint8_t *net_arp_get_mac(const struct device *dev)
{
	struct net_arp_context *context = dev->data;

	if (context->mac_addr[2] == 0x00) {
		/* 00-00-5E-00-53-xx Documentation RFC 7042 */
		context->mac_addr[0] = 0x00;
		context->mac_addr[1] = 0x00;
		context->mac_addr[2] = 0x5E;
		context->mac_addr[3] = 0x00;
		context->mac_addr[4] = 0x53;
		context->mac_addr[5] = sys_rand8_get();
	}

	return context->mac_addr;
}

static void net_arp_iface_init(struct net_if *iface)
{
	uint8_t *mac = net_arp_get_mac(net_if_get_device(iface));

	net_if_set_link_addr(iface, mac, 6, NET_LINK_ETHERNET);
}

static int tester_send(const struct device *dev, struct net_pkt *pkt)
{
	struct net_if *iface = net_if_lookup_by_dev(dev);
	struct net_eth_hdr *hdr;

	if (!pkt->buffer) {
		printk("No data to send!\n");
		return -ENODATA;
	}

	hdr = (struct net_eth_hdr *)net_pkt_data(pkt);

	if (net_ntohs(hdr->type) == NET_ETH_PTYPE_ARP) {
		struct net_arp_hdr *arp_hdr;

		if (IS_ENABLED(CONFIG_NET_L2_ETHERNET_RESERVE_HEADER)) {
			/* Ethernet header is pushed in front of the ARP header. */
			arp_hdr = (struct net_arp_hdr *)(net_pkt_data(pkt) +
							 sizeof(struct net_eth_hdr));
		} else {
			/* Ethernet header is in a fragment of its own. */
			arp_hdr = (struct net_arp_hdr *)pkt->frags->frags->data;
		}

		if (net_ntohs(arp_hdr->opcode) == NET_ARP_REPLY) {
			if (!req_test && pkt != pending_pkt) {
				printk("Pending data but to be sent is wrong, "
				       "expecting %p but got %p\n",
				       pending_pkt, pkt);
				return -EINVAL;
			}

			if (!req_test && memcmp(&hdr->dst, &eth_hwaddr,
						sizeof(struct net_eth_addr))) {
				char out[sizeof("xx:xx:xx:xx:xx:xx")];

				snprintk(out, sizeof(out), "%s",
					 net_sprint_ll_addr(
						 (uint8_t *)&hdr->dst,
						 sizeof(struct net_eth_addr)));
				printk("Invalid dst hwaddr %s, should be %s\n",
				       out,
				       net_sprint_ll_addr(
					       (uint8_t *)&eth_hwaddr,
					       sizeof(struct net_eth_addr)));
				send_status = -EINVAL;
				return send_status;
			}

		} else if (net_ntohs(arp_hdr->opcode) == NET_ARP_REQUEST) {
			if (arp_req_send_ret != 0) {
				send_status = arp_req_send_ret;
				return send_status;
			}

			/* A request we send carries our own link address. */
			if (memcmp(&hdr->src, net_if_get_link_addr(iface)->addr,
				   sizeof(struct net_eth_addr))) {
				char out[sizeof("xx:xx:xx:xx:xx:xx")];

				snprintk(out, sizeof(out), "%s",
					 net_sprint_ll_addr(
						 (uint8_t *)&hdr->src,
						 sizeof(struct net_eth_addr)));
				printk("Invalid src hwaddr %s, should be %s\n",
				       out,
				       net_sprint_ll_addr(
					       net_if_get_link_addr(iface)->addr,
					       sizeof(struct net_eth_addr)));
				send_status = -EINVAL;
				return send_status;
			}
		}
	}

	send_status = 0;

	return 0;
}

static inline struct net_pkt *prepare_arp_reply(struct net_if *iface,
						struct net_pkt *req,
						struct net_eth_addr *addr,
						struct net_eth_hdr **eth_rep)
{
	struct net_pkt *pkt;
	struct net_arp_hdr *hdr;
	struct net_eth_hdr *eth;

	pkt = net_pkt_alloc_with_buffer(iface, sizeof(struct net_eth_hdr) +
					sizeof(struct net_eth_hdr) +
					sizeof(struct net_arp_hdr),
					NET_AF_UNSPEC, 0, K_SECONDS(1));
	zassert_not_null(pkt, "out of mem reply");

	eth = NET_ETH_HDR(pkt);

	net_buf_add(pkt->buffer, sizeof(struct net_eth_hdr));
	net_buf_pull(pkt->buffer, sizeof(struct net_eth_hdr));

	(void)memset(&eth->dst.addr, 0xff, sizeof(struct net_eth_addr));
	memcpy(&eth->src.addr, net_if_get_link_addr(iface)->addr,
	       sizeof(struct net_eth_addr));
	eth->type = net_htons(NET_ETH_PTYPE_ARP);

	*eth_rep = eth;

	net_buf_add(pkt->buffer, sizeof(struct net_eth_hdr));
	net_buf_pull(pkt->buffer, sizeof(struct net_eth_hdr));

	hdr = NET_ARP_HDR(pkt);

	hdr->hwtype = net_htons(NET_ARP_HTYPE_ETH);
	hdr->protocol = net_htons(NET_ETH_PTYPE_IP);
	hdr->hwlen = sizeof(struct net_eth_addr);
	hdr->protolen = sizeof(struct net_in_addr);
	hdr->opcode = net_htons(NET_ARP_REPLY);

	memcpy(&hdr->dst_hwaddr.addr, &eth->src.addr,
	       sizeof(struct net_eth_addr));
	memcpy(&hdr->src_hwaddr.addr, addr,
	       sizeof(struct net_eth_addr));

	net_ipv4_addr_copy_raw(hdr->dst_ipaddr, NET_ARP_HDR(req)->src_ipaddr);
	net_ipv4_addr_copy_raw(hdr->src_ipaddr, NET_ARP_HDR(req)->dst_ipaddr);

	net_buf_add(pkt->buffer, sizeof(struct net_arp_hdr));

	net_pkt_set_ll_proto_type(pkt, NET_ETH_PTYPE_ARP);

	return pkt;
}

static inline struct net_pkt *prepare_arp_request(struct net_if *iface,
						  struct net_pkt *req,
						  struct net_eth_addr *addr,
						  struct net_eth_hdr **eth_hdr)
{
	struct net_pkt *pkt;
	struct net_arp_hdr *hdr, *req_hdr;
	struct net_eth_hdr *eth, *eth_req;

	pkt = net_pkt_alloc_with_buffer(iface, sizeof(struct net_eth_hdr) +
					sizeof(struct net_arp_hdr),
					NET_AF_UNSPEC, 0, K_SECONDS(1));
	zassert_not_null(pkt, "out of mem request");

	eth_req = NET_ETH_HDR(req);
	eth = NET_ETH_HDR(pkt);

	net_buf_add(req->buffer, sizeof(struct net_eth_hdr));
	net_buf_pull(req->buffer, sizeof(struct net_eth_hdr));

	req_hdr = NET_ARP_HDR(req);

	(void)memset(&eth->dst.addr, 0xff, sizeof(struct net_eth_addr));
	memcpy(&eth->src.addr, addr, sizeof(struct net_eth_addr));

	eth->type = net_htons(NET_ETH_PTYPE_ARP);
	*eth_hdr = eth;

	net_buf_add(pkt->buffer, sizeof(struct net_eth_hdr));
	net_buf_pull(pkt->buffer, sizeof(struct net_eth_hdr));

	hdr = NET_ARP_HDR(pkt);

	hdr->hwtype = net_htons(NET_ARP_HTYPE_ETH);
	hdr->protocol = net_htons(NET_ETH_PTYPE_IP);
	hdr->hwlen = sizeof(struct net_eth_addr);
	hdr->protolen = sizeof(struct net_in_addr);
	hdr->opcode = net_htons(NET_ARP_REQUEST);

	(void)memset(&hdr->dst_hwaddr.addr, 0x00, sizeof(struct net_eth_addr));
	memcpy(&hdr->src_hwaddr.addr, addr, sizeof(struct net_eth_addr));

	net_ipv4_addr_copy_raw(hdr->src_ipaddr, req_hdr->src_ipaddr);
	net_ipv4_addr_copy_raw(hdr->dst_ipaddr, req_hdr->dst_ipaddr);

	net_buf_add(pkt->buffer, sizeof(struct net_arp_hdr));

	net_pkt_set_ll_proto_type(pkt, NET_ETH_PTYPE_ARP);

	return pkt;
}

static void setup_eth_header(struct net_if *iface, struct net_pkt *pkt,
			     const struct net_eth_addr *hwaddr, uint16_t type)
{
	struct net_eth_hdr *hdr = (struct net_eth_hdr *)net_pkt_data(pkt);

	memcpy(&hdr->dst.addr, hwaddr, sizeof(struct net_eth_addr));
	memcpy(&hdr->src.addr, net_if_get_link_addr(iface)->addr,
	       sizeof(struct net_eth_addr));

	hdr->type = net_htons(type);
}

struct net_arp_context net_arp_context_data;

#if defined(CONFIG_NET_ARP) && defined(CONFIG_NET_L2_ETHERNET)
static DEVICE_API(ethernet, net_arp_if_api) = {
	.iface_api.init = net_arp_iface_init,
	.send = tester_send,
};

#define _ETH_L2_LAYER ETHERNET_L2
#define _ETH_L2_CTX_TYPE NET_L2_GET_CTX_TYPE(ETHERNET_L2)
#else
static DEVICE_API(dummy, net_arp_if_api) = {
	.iface_api.init = net_arp_iface_init,
	.send = tester_send,
};

#define _ETH_L2_LAYER DUMMY_L2
#define _ETH_L2_CTX_TYPE NET_L2_GET_CTX_TYPE(DUMMY_L2)
#endif

NET_DEVICE_INIT(net_arp_test, "net_arp_test",
		net_arp_dev_init, NULL,
		&net_arp_context_data, NULL,
		CONFIG_KERNEL_INIT_PRIORITY_DEFAULT,
		&net_arp_if_api, _ETH_L2_LAYER, _ETH_L2_CTX_TYPE, 127);

static void arp_cb(struct arp_entry *entry, void *user_data)
{
	struct net_in_addr *addr = user_data;

	if (memcmp(&entry->ip, addr, sizeof(struct net_in_addr)) == 0 &&
	    memcmp(&entry->eth, expected_hwaddr,
		   sizeof(struct net_eth_addr)) == 0) {
		entry_found = true;
	}
}

ZTEST(arp_fn_tests, test_arp)
{
	if (IS_ENABLED(CONFIG_NET_TC_THREAD_COOPERATIVE)) {
		k_thread_priority_set(k_current_get(),
				K_PRIO_COOP(CONFIG_NUM_COOP_PRIORITIES - 1));
	} else {
		k_thread_priority_set(k_current_get(), K_PRIO_PREEMPT(9));
	}

	struct net_eth_hdr *eth_hdr = NULL;
	struct net_eth_addr dst_lladdr;
	struct net_pkt *pkt;
	struct net_pkt *pkt2;
	struct net_pkt *pkt_far;
	struct net_pkt *pkt_arp;
	struct net_if *iface;
	struct net_if_addr *ifaddr;
	struct net_arp_hdr *arp_hdr;
	struct net_ipv4_hdr *ipv4;
	int len, ret;

	struct net_in_addr dst = { { { 192, 0, 2, 2 } } };
	struct net_in_addr dst_far = { { { 10, 11, 12, 13 } } };
	struct net_in_addr dst_far2 = { { { 172, 16, 14, 186 } } };
	struct net_in_addr src = { { { 192, 0, 2, 1 } } };
	struct net_in_addr netmask = { { { 255, 255, 255, 0 } } };
	struct net_in_addr gw = { { { 192, 0, 2, 42 } } };

	net_arp_init();

	(void)memset(&dst_lladdr, 0xff, sizeof(struct net_eth_addr));

	iface = net_if_lookup_by_dev(DEVICE_GET(net_arp_test));

	net_if_ipv4_set_gw(iface, &gw);

	/* Unicast test */
	ifaddr = net_if_ipv4_addr_add(iface,
				      &src,
				      NET_ADDR_MANUAL,
				      0);
	zassert_not_null(ifaddr, "Cannot add address");
	ifaddr->addr_state = NET_ADDR_PREFERRED;

	net_if_ipv4_set_netmask_by_addr(iface, &src, &netmask);

	len = strlen(app_data);

	/* Application data for testing */
	pkt = net_pkt_alloc_with_buffer(iface, sizeof(struct net_ipv4_hdr) +
		len, NET_AF_INET, 0, K_SECONDS(1));
	zassert_not_null(pkt, "out of mem");

	(void)net_linkaddr_set(net_pkt_lladdr_src(pkt),
			       net_if_get_link_addr(iface)->addr,
			       sizeof(struct net_eth_addr));

	ipv4 = (struct net_ipv4_hdr *)net_buf_add(pkt->buffer,
						  sizeof(struct net_ipv4_hdr));
	net_ipv4_addr_copy_raw(ipv4->src, (uint8_t *)&src);
	net_ipv4_addr_copy_raw(ipv4->dst, (uint8_t *)&dst);

	net_pkt_set_ll_proto_type(pkt, NET_ETH_PTYPE_IP);

	memcpy(net_buf_add(pkt->buffer, len), app_data, len);

	/* Duplicate packet */
	pkt2 = net_pkt_clone(pkt, K_SECONDS(1));
	zassert_not_null(pkt2, "out of mem");

	/* First ARP request */
	ret = net_arp_prepare(pkt, &dst, NULL, &pkt_arp);

	zassert_equal(NET_ARP_PKT_REPLACED, ret);

	/* pkt_arp is the ARP packet and pkt is the IPv4 packet and it was
	 * stored in ARP table.
	 */

	zassert_equal(net_pkt_ll_proto_type(pkt_arp), NET_ETH_PTYPE_ARP,
		      "ARP packet type is wrong");

	/**TESTPOINTS: Check packets*/
	zassert_not_equal((void *)(pkt_arp), (void *)(pkt),
		/* The packets cannot be the same as the ARP cache has
		 * still room for the pkt.
		 */
		"ARP cache should still have free space");

	zassert_not_null(pkt_arp, "ARP pkt is empty");

	/* The ARP cache should now have a link to pending net_pkt
	 * that is to be sent after we have got an ARP reply.
	 */
	zassert_not_null(pkt->buffer,
		"Pending pkt buffer is NULL");

	pending_pkt = pkt;

	/* pkt_arp should contain the arp header, verify it */
	arp_hdr = NET_ARP_HDR(pkt_arp);

	if (arp_hdr->hwtype != net_htons(NET_ARP_HTYPE_ETH)) {
		printk("ARP hwtype 0x%x, should be 0x%x\n",
		       arp_hdr->hwtype, net_htons(NET_ARP_HTYPE_ETH));
		zassert_true(0, "exiting");
	}

	if (arp_hdr->protocol != net_htons(NET_ETH_PTYPE_IP)) {
		printk("ARP protocol 0x%x, should be 0x%x\n",
		       arp_hdr->protocol, net_htons(NET_ETH_PTYPE_IP));
		zassert_true(0, "exiting");
	}

	if (arp_hdr->hwlen != sizeof(struct net_eth_addr)) {
		printk("ARP hwlen 0x%x, should be 0x%zx\n",
		       arp_hdr->hwlen, sizeof(struct net_eth_addr));
		zassert_true(0, "exiting");
	}

	if (arp_hdr->protolen != sizeof(struct net_in_addr)) {
		printk("ARP IP addr len 0x%x, should be 0x%zx\n",
		       arp_hdr->protolen, sizeof(struct net_in_addr));
		zassert_true(0, "exiting");
	}

	if (arp_hdr->opcode != net_htons(NET_ARP_REQUEST)) {
		printk("ARP opcode 0x%x, should be 0x%x\n",
		       arp_hdr->opcode, net_htons(NET_ARP_REQUEST));
		zassert_true(0, "exiting");
	}

	if (!net_ipv4_addr_cmp_raw(arp_hdr->dst_ipaddr,
				   NET_IPV4_HDR(pkt)->dst)) {
		printk("ARP IP dest invalid %s, should be %s",
			net_sprint_ipv4_addr(&arp_hdr->dst_ipaddr),
			net_sprint_ipv4_addr(&NET_IPV4_HDR(pkt)->dst));
		zassert_true(0, "exiting");
	}

	if (!net_ipv4_addr_cmp_raw(arp_hdr->src_ipaddr,
				   NET_IPV4_HDR(pkt)->src)) {
		printk("ARP IP src invalid %s, should be %s",
			net_sprint_ipv4_addr(&arp_hdr->src_ipaddr),
			net_sprint_ipv4_addr(&NET_IPV4_HDR(pkt)->src));
		zassert_true(0, "exiting");
	}

	/* We could have send the new ARP request but for this test we
	 * just free it.
	 */
	net_pkt_unref(pkt_arp);

	zassert_equal(atomic_get(&pkt->atomic_ref), 2,
		"ARP cache should own the original packet");


	/* A second packet going to the same destination */
	pkt_arp = NULL;
	ret = net_arp_prepare(pkt2, &dst, NULL, &pkt_arp);

	/* Packet should have been queued, not generating an ARP request */
	zassert_equal(NET_ARP_PKT_QUEUED, ret);
	zassert_is_null(pkt_arp, "ARP packet should not have been generated");

	zassert_equal(atomic_get(&pkt2->atomic_ref), 2,
		"ARP cache should own the original packet");

	/* Done with the duplicate packet */
	net_pkt_unref(pkt2);

	/* Then a case where target is not in the same subnet. pkt sits on
	 * the pending queue for dst and a packet can be on one queue only,
	 * so use a separate packet.
	 */
	pkt_far = net_pkt_clone(pkt, K_SECONDS(1));
	zassert_not_null(pkt_far, "out of mem");

	net_ipv4_addr_copy_raw(NET_IPV4_HDR(pkt_far)->dst, (uint8_t *)&dst_far);

	ret = net_arp_prepare(pkt_far, &dst_far, NULL, &pkt_arp);

	zassert_equal(NET_ARP_PKT_REPLACED, ret);

	zassert_not_equal((void *)(pkt_arp), (void *)(pkt_far),
			  "ARP cache should not find anything");

	/**TESTPOINTS: Check if packets not empty*/
	zassert_not_null(pkt_arp,
		"ARP pkt_arp is empty");

	arp_hdr = NET_ARP_HDR(pkt_arp);

	if (!net_ipv4_addr_cmp_raw(arp_hdr->dst_ipaddr,
				   (uint8_t *)&iface->config.ip.ipv4->gw)) {
		printk("ARP IP dst invalid %s, should be %s\n",
			net_sprint_ipv4_addr(&arp_hdr->dst_ipaddr),
			net_sprint_ipv4_addr(&iface->config.ip.ipv4->gw));
		zassert_true(0, "exiting");
	}

	net_pkt_unref(pkt_arp);

	/* Try to find the same destination again, this should fail as there
	 * is a pending request in ARP cache.
	 */
	ret = net_arp_prepare(pkt_far, &dst_far, NULL, &pkt_arp);

	zassert_equal(NET_ARP_PKT_REPLACED, ret);

	zassert_not_null(pkt_arp,
		"ARP cache is not sending the request again");

	net_pkt_unref(pkt_arp);

	ret = net_arp_prepare(pkt_far, &dst_far, NULL, &pkt_arp);

	zassert_equal(NET_ARP_PKT_REPLACED, ret);

	zassert_not_null(pkt_arp,
		"ARP cache is not sending the request again");

	net_pkt_unref(pkt_arp);

	/* Try to find the different destination, this should fail too
	 * as the cache table should be full.
	 */
	net_ipv4_addr_copy_raw(NET_IPV4_HDR(pkt_far)->dst, (uint8_t *)&dst_far2);

	ret = net_arp_prepare(pkt_far, &dst_far2, NULL, &pkt_arp);

	zassert_equal(NET_ARP_PKT_REPLACED, ret);

	zassert_not_null(pkt_arp,
		"ARP cache did not send a req");

	net_pkt_unref(pkt_arp);

	/* The gateway's pending queue keeps its own reference. */
	net_pkt_unref(pkt_far);

	/* The arp request packet is now verified, create an arp reply.
	 * The previous value of pkt is stored in arp table and is not lost.
	 */
	pkt = net_pkt_alloc_with_buffer(iface, sizeof(struct net_eth_hdr) +
					sizeof(struct net_arp_hdr),
					NET_AF_UNSPEC, 0, K_SECONDS(1));
	zassert_not_null(pkt, "out of mem reply");

	arp_hdr = NET_ARP_HDR(pkt);
	net_buf_add(pkt->buffer, sizeof(struct net_arp_hdr));

	net_ipv4_addr_copy_raw(arp_hdr->dst_ipaddr, (uint8_t *)&dst);
	net_ipv4_addr_copy_raw(arp_hdr->src_ipaddr, (uint8_t *)&src);

	net_pkt_set_ll_proto_type(pkt, NET_ETH_PTYPE_ARP);

	pkt_arp = prepare_arp_reply(iface, pkt, &eth_hwaddr, &eth_hdr);

	zassert_not_null(pkt_arp, "ARP reply generation failed.");

	/* The pending packet should now be sent */
	switch (net_arp_input(pkt_arp,
			      (struct net_eth_addr *)net_pkt_lladdr_src(pkt_arp)->addr,
			      &dst_lladdr)) {
	case NET_OK:
	case NET_CONTINUE:
		break;
	case NET_DROP:
		break;
	}

	/* Yielding so that network interface TX thread can proceed. */
	k_yield();

	/**TESTPOINTS: Check ARP reply*/
	zassert_false(send_status < 0, "ARP reply was not sent");

	zassert_equal(atomic_get(&pkt->atomic_ref), 1,
		      "ARP cache should no longer own the original packet");

	net_pkt_unref(pkt);

	/* Then feed in ARP request */
	pkt = net_pkt_alloc_with_buffer(iface, sizeof(struct net_eth_hdr) +
					sizeof(struct net_arp_hdr),
					NET_AF_UNSPEC, 0, K_SECONDS(1));
	zassert_not_null(pkt, "out of mem reply");

	send_status = -EINVAL;

	setup_eth_header(iface, pkt, &eth_hwaddr, NET_ETH_PTYPE_ARP);

	arp_hdr = (struct net_arp_hdr *)(pkt->buffer->data +
					 (sizeof(struct net_eth_hdr)));
	net_buf_add(pkt->buffer, sizeof(struct net_arp_hdr));

	net_ipv4_addr_copy_raw(arp_hdr->dst_ipaddr, (uint8_t *)&src);
	net_ipv4_addr_copy_raw(arp_hdr->src_ipaddr, (uint8_t *)&dst);

	net_pkt_set_ll_proto_type(pkt, NET_ETH_PTYPE_ARP);

	pkt_arp = prepare_arp_request(iface, pkt, &eth_hwaddr, &eth_hdr);

	/**TESTPOINT: Check if ARP request generation failed*/
	zassert_not_null(pkt_arp, "ARP request generation failed.");

	req_test = true;

	switch (net_arp_input(pkt_arp,
			      (struct net_eth_addr *)net_pkt_lladdr_src(pkt_arp)->addr,
			      &dst_lladdr)) {
	case NET_OK:
	case NET_CONTINUE:
		break;
	case NET_DROP:
		break;
	}

	/* Yielding so that network interface TX thread can proceed. */
	k_yield();

	/**TESTPOINT: Check if ARP request sent*/
	zassert_false(send_status < 0, "ARP req was not sent");

	net_pkt_unref(pkt);

	/**TESTPOINT: Check gratuitous ARP */
	if (IS_ENABLED(CONFIG_NET_ARP_GRATUITOUS)) {
		struct net_eth_addr new_hwaddr = {
			{ 0x11, 0x12, 0x13, 0x14, 0x15, 0x16 }
		};
		enum net_verdict verdict;

		/* First make sure that we have an entry in cache */
		entry_found = false;
		expected_hwaddr = &eth_hwaddr;
		net_arp_foreach(arp_cb, &dst);
		zassert_true(entry_found, "Entry not found");

		pkt = net_pkt_alloc_with_buffer(iface,
						sizeof(struct net_eth_hdr) +
						sizeof(struct net_arp_hdr),
						NET_AF_UNSPEC, 0, K_SECONDS(1));
		zassert_not_null(pkt, "out of mem request");

		setup_eth_header(iface, pkt, net_eth_broadcast_addr(),
				 NET_ETH_PTYPE_ARP);

		eth_hdr = (struct net_eth_hdr *)net_pkt_data(pkt);
		net_buf_add(pkt->buffer, sizeof(struct net_eth_hdr));
		net_buf_pull(pkt->buffer, sizeof(struct net_eth_hdr));
		arp_hdr = NET_ARP_HDR(pkt);

		arp_hdr->hwtype = net_htons(NET_ARP_HTYPE_ETH);
		arp_hdr->protocol = net_htons(NET_ETH_PTYPE_IP);
		arp_hdr->hwlen = sizeof(struct net_eth_addr);
		arp_hdr->protolen = sizeof(struct net_in_addr);
		arp_hdr->opcode = net_htons(NET_ARP_REQUEST);
		memcpy(&arp_hdr->src_hwaddr, &new_hwaddr, 6);
		memcpy(&arp_hdr->dst_hwaddr, net_eth_broadcast_addr(), 6);
		net_ipv4_addr_copy_raw(arp_hdr->dst_ipaddr, (uint8_t *)&dst);
		net_ipv4_addr_copy_raw(arp_hdr->src_ipaddr, (uint8_t *)&dst);

		net_buf_add(pkt->buffer, sizeof(struct net_arp_hdr));

		net_pkt_set_ll_proto_type(pkt, NET_ETH_PTYPE_ARP);

		verdict = net_arp_input(pkt,
					(struct net_eth_addr *)net_pkt_lladdr_src(pkt)->addr,
					&dst_lladdr);

		zassert_not_equal(verdict, NET_DROP, "Gratuitous ARP failed");

		/* Then check that the HW address is changed for an existing
		 * entry.
		 */
		entry_found = false;
		expected_hwaddr = &new_hwaddr;
		net_arp_foreach(arp_cb, &dst);
		zassert_true(entry_found, "Changed entry not found");

		net_pkt_unref(pkt);
	}
}

/* Feed an IPv4 frame to the Ethernet L2 and tell whether it was let through.
 * The L2 sets the packet family only for a frame that it accepts, so a family
 * that is still unspecified afterwards means the frame was dropped.
 */
static void recv_ipv4_frame(struct net_if *iface,
			    const struct net_eth_addr *dst_hwaddr,
			    const uint8_t *dst_ipaddr,
			    bool expect_accepted)
{
	static const struct net_eth_addr peer_hwaddr = {
		{ 0x00, 0x00, 0x5e, 0x00, 0x53, 0x01 } };
	static const uint8_t peer_ipaddr[] = { 192, 0, 2, 2 };
	struct net_ipv4_hdr *ipv4_hdr;
	struct net_eth_hdr *eth_hdr;
	struct net_pkt *pkt;
	int ret;

	pkt = net_pkt_rx_alloc_with_buffer(iface,
					   sizeof(struct net_eth_hdr) +
					   sizeof(struct net_ipv4_hdr),
					   NET_AF_UNSPEC, 0, K_SECONDS(1));
	zassert_not_null(pkt, "out of mem");

	net_buf_add(pkt->buffer, sizeof(struct net_eth_hdr) +
		    sizeof(struct net_ipv4_hdr));

	setup_eth_header(iface, pkt, dst_hwaddr, NET_ETH_PTYPE_IP);

	/* setup_eth_header() uses our own address as the source but the frame
	 * is supposed to come from a peer.
	 */
	eth_hdr = (struct net_eth_hdr *)net_pkt_data(pkt);
	memcpy(&eth_hdr->src.addr, &peer_hwaddr, sizeof(struct net_eth_addr));

	ipv4_hdr = (struct net_ipv4_hdr *)(net_pkt_data(pkt) +
					   sizeof(struct net_eth_hdr));
	memset(ipv4_hdr, 0, sizeof(struct net_ipv4_hdr));
	ipv4_hdr->vhl = 0x45;
	ipv4_hdr->len = net_htons(sizeof(struct net_ipv4_hdr));
	ipv4_hdr->ttl = 64;
	ipv4_hdr->proto = NET_IPPROTO_UDP;
	net_ipv4_addr_copy_raw(ipv4_hdr->src, peer_ipaddr);
	net_ipv4_addr_copy_raw(ipv4_hdr->dst, dst_ipaddr);

	/* Hold on to the packet so that the family can still be read after the
	 * stack is done with it.
	 */
	net_pkt_ref(pkt);

	ret = net_recv_data(iface, pkt);
	zassert_equal(ret, 0, "Cannot receive data (%d)", ret);

	/* Give the RX thread a chance to process the frame. */
	k_msleep(10);

	if (expect_accepted) {
		zexpect_equal(net_pkt_family(pkt), NET_AF_INET,
			      "Frame was dropped by the L2");
	} else {
		zexpect_equal(net_pkt_family(pkt), NET_AF_UNSPEC,
			      "Frame was accepted by the L2");
	}

	net_pkt_unref(pkt);
}

/* RFC 1122 ch 3.3.6: a frame sent to the broadcast link layer address must not
 * carry a unicast IPv4 destination address.
 */
ZTEST(arp_fn_tests, test_bcast_hwaddr_unicast_ipaddr)
{
	static const uint8_t unicast_ipaddr[] = { 192, 0, 2, 1 };
	static const uint8_t bcast_ipaddr[] = { 255, 255, 255, 255 };
	struct net_if *iface = net_if_get_first_by_type(
					&NET_L2_GET_NAME(ETHERNET));

	zassert_not_null(iface, "No Ethernet interface");

	/* The mismatching frame must be dropped. */
	recv_ipv4_frame(iface, net_eth_broadcast_addr(), unicast_ipaddr, false);

	/* A broadcast IPv4 destination matches the broadcast MAC address, and
	 * a unicast IPv4 destination matches our own MAC address, so both of
	 * these must be accepted.
	 */
	recv_ipv4_frame(iface, net_eth_broadcast_addr(), bcast_ipaddr, true);
	recv_ipv4_frame(iface,
			(struct net_eth_addr *)net_if_get_link_addr(iface)->addr,
			unicast_ipaddr, true);
}

static void arp_cb_ip_only(struct arp_entry *entry, void *user_data)
{
	struct net_in_addr *addr = user_data;

	if (memcmp(&entry->ip, addr, sizeof(struct net_in_addr)) == 0) {
		entry_found = true;
	}
}

/* Craft an ARP message with the given opcode and addresses and feed it to the
 * ARP input handler the way the Ethernet L2 would.
 */
static enum net_verdict recv_arp_msg(struct net_if *iface, uint16_t opcode,
				     const struct net_in_addr *src_ip,
				     const struct net_eth_addr *src_hwaddr,
				     const struct net_in_addr *dst_ip,
				     const struct net_eth_addr *dst_hwaddr,
				     const struct net_eth_addr *eth_dst)
{
	struct net_arp_hdr *arp_hdr;
	enum net_verdict verdict;
	struct net_pkt *pkt;

	pkt = net_pkt_alloc_with_buffer(iface, sizeof(struct net_eth_hdr) +
					sizeof(struct net_arp_hdr),
					NET_AF_UNSPEC, 0, K_SECONDS(1));
	zassert_not_null(pkt, "out of mem");

	setup_eth_header(iface, pkt, eth_dst, NET_ETH_PTYPE_ARP);

	net_buf_add(pkt->buffer, sizeof(struct net_eth_hdr));
	net_buf_pull(pkt->buffer, sizeof(struct net_eth_hdr));

	arp_hdr = NET_ARP_HDR(pkt);

	arp_hdr->hwtype = net_htons(NET_ARP_HTYPE_ETH);
	arp_hdr->protocol = net_htons(NET_ETH_PTYPE_IP);
	arp_hdr->hwlen = sizeof(struct net_eth_addr);
	arp_hdr->protolen = sizeof(struct net_in_addr);
	arp_hdr->opcode = net_htons(opcode);

	memcpy(&arp_hdr->src_hwaddr, src_hwaddr, sizeof(struct net_eth_addr));
	memcpy(&arp_hdr->dst_hwaddr, dst_hwaddr, sizeof(struct net_eth_addr));
	net_ipv4_addr_copy_raw(arp_hdr->src_ipaddr, (const uint8_t *)src_ip);
	net_ipv4_addr_copy_raw(arp_hdr->dst_ipaddr, (const uint8_t *)dst_ip);

	net_buf_add(pkt->buffer, sizeof(struct net_arp_hdr));

	net_pkt_set_ll_proto_type(pkt, NET_ETH_PTYPE_ARP);

	verdict = net_arp_input(pkt, (struct net_eth_addr *)src_hwaddr,
				(struct net_eth_addr *)eth_dst);
	if (verdict == NET_DROP) {
		net_pkt_unref(pkt);
	}

	return verdict;
}

/* A peer whose link address changed can announce itself with an ARP reply we
 * never solicited. As the peer is already in our cache, that reply must
 * refresh it instead of being ignored, otherwise we keep sending to the old
 * link address forever.
 */
ZTEST(arp_fn_tests, test_arp_msg_updates_known_entry)
{
	struct net_eth_addr hwaddr_old = { { 0x02, 0x00, 0x5e, 0x11, 0x22, 0x33 } };
	struct net_eth_addr hwaddr_new = { { 0x02, 0x00, 0x5e, 0x44, 0x55, 0x66 } };
	struct net_eth_addr zero_hwaddr = { { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 } };
	struct net_in_addr peer = { { { 192, 0, 2, 2 } } };
	struct net_in_addr unknown = { { { 192, 0, 2, 3 } } };
	struct net_in_addr src = { { { 192, 0, 2, 1 } } };
	struct net_eth_addr *our_hwaddr;
	struct net_if_addr *ifaddr;
	enum net_verdict verdict;
	struct net_if *iface;

	iface = net_if_lookup_by_dev(DEVICE_GET(net_arp_test));
	zassert_not_null(iface, "No ARP test interface");

	ifaddr = net_if_ipv4_addr_add(iface, &src, NET_ADDR_MANUAL, 0);
	zassert_not_null(ifaddr, "Cannot add address");
	ifaddr->addr_state = NET_ADDR_PREFERRED;

	our_hwaddr = (struct net_eth_addr *)net_if_get_link_addr(iface)->addr;

	req_test = true;

	net_arp_clear_cache(iface);

	/* Learn the peer from an ordinary broadcast ARP request asking for our
	 * address. This is the path that keeps the cache fresh for any peer
	 * that sends something to us.
	 */
	verdict = recv_arp_msg(iface, NET_ARP_REQUEST, &peer, &hwaddr_old,
			       &src, &zero_hwaddr, net_eth_broadcast_addr());
	zassert_not_equal(verdict, NET_DROP, "ARP request was dropped");

	/* Yielding so that network interface TX thread can proceed. */
	k_yield();

	entry_found = false;
	expected_hwaddr = &hwaddr_old;
	net_arp_foreach(arp_cb, &peer);
	zassert_true(entry_found, "Peer was not added to the ARP cache");

	/* The same peer now announces a new link address with an ARP reply
	 * that we did not solicit.
	 */
	verdict = recv_arp_msg(iface, NET_ARP_REPLY, &peer, &hwaddr_new,
			       &src, our_hwaddr, our_hwaddr);
	zexpect_not_equal(verdict, NET_DROP, "ARP reply was dropped");

	entry_found = false;
	expected_hwaddr = &hwaddr_new;
	net_arp_foreach(arp_cb, &peer);
	zexpect_true(entry_found, "ARP reply did not update the cache entry");

	/* A reply from a peer we know nothing about must not add an entry, we
	 * only refresh what we already have.
	 */
	verdict = recv_arp_msg(iface, NET_ARP_REPLY, &unknown, &hwaddr_new,
			       &src, our_hwaddr, our_hwaddr);
	zexpect_not_equal(verdict, NET_DROP, "ARP reply was dropped");

	entry_found = false;
	net_arp_foreach(arp_cb_ip_only, &unknown);
	zexpect_false(entry_found, "Unsolicited ARP reply created a cache entry");
}

struct arp_lookup_result {
	const struct net_in_addr *ip;
	struct net_eth_addr eth;
	bool found;
	bool is_static;
};

static void arp_lookup_cb(struct arp_entry *entry, void *user_data)
{
	struct arp_lookup_result *result = user_data;

	if (net_ipv4_addr_cmp(&entry->ip, result->ip)) {
		result->found = true;
		result->is_static = entry->is_static;
		memcpy(&result->eth, &entry->eth, sizeof(struct net_eth_addr));
	}
}

static struct arp_lookup_result arp_lookup(const struct net_in_addr *ip)
{
	struct arp_lookup_result result = { .ip = ip };

	(void)net_arp_foreach(arp_lookup_cb, &result);

	return result;
}

static void arp_count_cb(struct arp_entry *entry, void *user_data)
{
	ARG_UNUSED(entry);
	ARG_UNUSED(user_data);
}

static int arp_entry_count(void)
{
	return net_arp_foreach(arp_count_cb, NULL);
}

/* A static entry belongs to the user: it survives a flush, it is not evicted
 * to make room, and a peer cannot rewrite it by sending us an ARP message.
 */
ZTEST(arp_fn_tests, test_arp_static_entry)
{
	struct net_eth_addr hwaddr = { { 0x00, 0x00, 0x5e, 0x00, 0x53, 0x11 } };
	struct net_eth_addr hwaddr2 = { { 0x00, 0x00, 0x5e, 0x00, 0x53, 0x22 } };
	struct net_in_addr dynamic = { { { 192, 0, 2, 21 } } };
	struct net_in_addr fixed = { { { 192, 0, 2, 22 } } };
	struct arp_lookup_result result;
	struct net_if *iface;
	int ret;

	iface = net_if_get_first_by_type(&NET_L2_GET_NAME(ETHERNET));
	zassert_not_null(iface, "No Ethernet interface");

	net_if_ipv4_nbr_flush(NULL);

	net_arp_update(iface, &dynamic, &hwaddr, true);

	ret = net_arp_add_static(iface, &fixed, &hwaddr);
	zassert_ok(ret, "Cannot add a static entry");

	result = arp_lookup(&dynamic);
	zassert_true(result.found, "Dynamic entry was not added");
	zexpect_false(result.is_static, "Dynamic entry is marked static");

	result = arp_lookup(&fixed);
	zassert_true(result.found, "Static entry was not added");
	zexpect_true(result.is_static, "Static entry is not marked static");

	/* An ARP message from the peer must not change the address we were
	 * told to use.
	 */
	net_arp_update(iface, &fixed, &hwaddr2, true);
	result = arp_lookup(&fixed);
	zexpect_mem_equal(&result.eth, &hwaddr, sizeof(struct net_eth_addr),
			  "Static entry was overwritten from the network");

	/* The same message for a dynamic entry must go through. */
	net_arp_update(iface, &dynamic, &hwaddr2, true);
	result = arp_lookup(&dynamic);
	zexpect_mem_equal(&result.eth, &hwaddr2, sizeof(struct net_eth_addr),
			  "Dynamic entry was not updated");

	/* A flush keeps the static entry and drops the dynamic one. */
	net_if_ipv4_nbr_flush(iface);

	zexpect_false(arp_lookup(&dynamic).found,
		      "Dynamic entry survived a flush");
	zexpect_true(arp_lookup(&fixed).found,
		     "Static entry did not survive a flush");

	zexpect_true(net_arp_entry_rm(iface, &fixed),
		     "Static entry could not be removed");
	zexpect_false(arp_lookup(&fixed).found,
		      "Static entry is still in the cache");
}

ZTEST(arp_fn_tests, test_arp_iface_removed)
{
	struct net_eth_addr hwaddr = { { 0x00, 0x00, 0x5e, 0x00, 0x53, 0x11 } };
	struct net_in_addr dynamic = { { { 192, 0, 2, 21 } } };
	struct net_in_addr fixed = { { { 192, 0, 2, 22 } } };
	struct net_if *iface;

	iface = net_if_get_first_by_type(&NET_L2_GET_NAME(ETHERNET));
	zassert_not_null(iface, "No Ethernet interface");

	net_arp_update(iface, &dynamic, &hwaddr, true);
	zassert_ok(net_arp_add_static(iface, &fixed, &hwaddr), "Cannot add a static entry");

	net_arp_iface_removed(iface);

	zexpect_false(arp_lookup(&dynamic).found, "Dynamic entry survived");
	zexpect_false(arp_lookup(&fixed).found, "Static entry survived");
	zexpect_equal(arp_entry_count(), 0, "Entries are left");
}

/* Static entries are never evicted, so a table full of them has nothing to
 * give back and resolution fails instead of throwing one away.
 */
ZTEST(arp_fn_tests, test_arp_static_entries_are_not_evicted)
{
	struct net_eth_addr hwaddr = { { 0x00, 0x00, 0x5e, 0x00, 0x53, 0x33 } };
	struct net_in_addr dynamic = { { { 192, 0, 2, 40 } } };
	struct net_if *iface;
	int i, ret;

	iface = net_if_get_first_by_type(&NET_L2_GET_NAME(ETHERNET));
	zassert_not_null(iface, "No Ethernet interface");

	net_if_ipv4_nbr_flush(NULL);

	for (i = 0; i < CONFIG_NET_ARP_TABLE_SIZE; i++) {
		struct net_in_addr fixed = { { { 192, 0, 2, 30 + i } } };

		ret = net_arp_add_static(iface, &fixed, &hwaddr);
		zassert_ok(ret, "Cannot add static entry %d", i);
	}

	zassert_equal(arp_entry_count(), CONFIG_NET_ARP_TABLE_SIZE,
		      "Not all static entries were added");

	net_arp_update(iface, &dynamic, &hwaddr, true);
	zexpect_false(arp_lookup(&dynamic).found,
		      "A static entry was evicted to make room");

	/* And a flush still leaves them all in place. */
	net_if_ipv4_nbr_flush(NULL);
	zexpect_equal(arp_entry_count(), CONFIG_NET_ARP_TABLE_SIZE,
		      "Static entries were flushed");

	for (i = 0; i < CONFIG_NET_ARP_TABLE_SIZE; i++) {
		struct net_in_addr fixed = { { { 192, 0, 2, 30 + i } } };

		zexpect_true(net_arp_entry_rm(NULL, &fixed),
			     "Cannot remove static entry %d", i);
	}

	zexpect_equal(arp_entry_count(), 0, "Cache is not empty");
}

/* Removing one address leaves the others alone, and says whether it did
 * anything.
 */
ZTEST(arp_fn_tests, test_arp_entry_rm)
{
	struct net_eth_addr hwaddr = { { 0x00, 0x00, 0x5e, 0x00, 0x53, 0x44 } };
	struct net_in_addr first = { { { 192, 0, 2, 51 } } };
	struct net_in_addr second = { { { 192, 0, 2, 52 } } };
	struct net_in_addr unknown = { { { 192, 0, 2, 53 } } };
	struct net_if *iface;

	iface = net_if_get_first_by_type(&NET_L2_GET_NAME(ETHERNET));
	zassert_not_null(iface, "No Ethernet interface");

	net_if_ipv4_nbr_flush(NULL);

	net_arp_update(iface, &first, &hwaddr, true);
	net_arp_update(iface, &second, &hwaddr, true);

	zassert_true(arp_lookup(&first).found, "First entry was not added");
	zassert_true(arp_lookup(&second).found, "Second entry was not added");

	zexpect_false(net_if_ipv4_nbr_rm(iface, &unknown),
		      "Removing an unknown address reported success");

	zexpect_true(net_if_ipv4_nbr_rm(iface, &first),
		     "Cannot remove the first entry");
	zexpect_false(arp_lookup(&first).found, "First entry is still there");
	zexpect_true(arp_lookup(&second).found,
		     "Second entry was removed as well");

	zexpect_false(net_if_ipv4_nbr_rm(iface, &first),
		      "Removing the entry twice reported success");

	zexpect_true(net_if_ipv4_nbr_rm(NULL, &second),
		     "Cannot remove the second entry without an interface");

	zexpect_equal(arp_entry_count(), 0, "Cache is not empty");
}

/* Queue a packet for an address that nobody has answered for yet, so that the
 * ARP cache holds a pending entry for it.
 */
static void arp_start_resolving(struct net_if *iface,
				struct net_in_addr *src,
				struct net_in_addr *dst)
{
	struct net_ipv4_hdr *ipv4;
	struct net_pkt *pkt_arp = NULL;
	struct net_pkt *pkt;
	int ret;

	pkt = net_pkt_alloc_with_buffer(iface, sizeof(struct net_ipv4_hdr),
					NET_AF_INET, 0, K_SECONDS(1));
	zassert_not_null(pkt, "out of mem");

	(void)net_linkaddr_set(net_pkt_lladdr_src(pkt),
			       net_if_get_link_addr(iface)->addr,
			       sizeof(struct net_eth_addr));

	ipv4 = (struct net_ipv4_hdr *)net_buf_add(pkt->buffer,
						  sizeof(struct net_ipv4_hdr));
	net_ipv4_addr_copy_raw(ipv4->src, (uint8_t *)src);
	net_ipv4_addr_copy_raw(ipv4->dst, (uint8_t *)dst);

	net_pkt_set_ll_proto_type(pkt, NET_ETH_PTYPE_IP);

	ret = net_arp_prepare(pkt, dst, NULL, &pkt_arp);
	zassert_equal(ret, NET_ARP_PKT_REPLACED,
		      "Resolution of %s did not start (%d)",
		      net_sprint_ipv4_addr(dst), ret);

	net_pkt_unref(pkt_arp);
}

/* An address that is still being resolved is removed from the pending list,
 * which is walked separately from the resolved one.
 */
ZTEST(arp_fn_tests, test_arp_entry_rm_pending)
{
	struct net_eth_addr hwaddr = { { 0x00, 0x00, 0x5e, 0x00, 0x53, 0x55 } };
	struct net_in_addr src = { { { 192, 0, 2, 1 } } };
	struct net_in_addr resolved = { { { 192, 0, 2, 61 } } };
	struct net_in_addr first = { { { 192, 0, 2, 62 } } };
	struct net_in_addr second = { { { 192, 0, 2, 63 } } };
	struct net_if *iface;

	iface = net_if_get_first_by_type(&NET_L2_GET_NAME(ETHERNET));
	zassert_not_null(iface, "No Ethernet interface");

	net_if_ipv4_nbr_flush(NULL);

	net_arp_update(iface, &resolved, &hwaddr, true);
	zassert_equal(arp_entry_count(), 1, "Resolved entry was not added");

	arp_start_resolving(iface, &src, &first);
	arp_start_resolving(iface, &src, &second);

	/* Only the resolved entry is in the table, the other two are pending
	 * and must not be reachable from it.
	 */
	zassert_equal(arp_entry_count(), 1, "Pending entries are in the table");

	zexpect_true(net_if_ipv4_nbr_rm(iface, &first),
		     "Cannot remove the pending entry");
	zexpect_equal(arp_entry_count(), 1,
		      "Removing a pending entry disturbed the resolved list");

	zexpect_true(net_if_ipv4_nbr_rm(iface, &second),
		     "Cannot remove the second pending entry");
	zexpect_equal(arp_entry_count(), 1,
		      "Removing a pending entry disturbed the resolved list");

	zexpect_true(net_if_ipv4_nbr_rm(iface, &resolved),
		     "Cannot remove the resolved entry");
	zexpect_equal(arp_entry_count(), 0, "Cache is not empty");
}

static struct net_if *arp_test_iface_setup(void)
{
	struct net_in_addr src = { { { 192, 0, 2, 1 } } };
	struct net_in_addr netmask = { { { 255, 255, 255, 0 } } };
	struct net_if_addr *ifaddr;
	struct net_if *iface;

	iface = net_if_lookup_by_dev(DEVICE_GET(net_arp_test));
	zassert_not_null(iface, "No ARP test interface");

	ifaddr = net_if_ipv4_addr_add(iface, &src, NET_ADDR_MANUAL, 0);
	zassert_not_null(ifaddr, "Cannot add address");
	ifaddr->addr_state = NET_ADDR_PREFERRED;

	net_if_ipv4_set_netmask_by_addr(iface, &src, &netmask);

	return iface;
}

/* An IPv4 packet to an on-link destination with no link layer destination
 * address, so that sending it through the L2 triggers ARP resolution.
 */
static struct net_pkt *alloc_ipv4_pkt(struct net_if *iface, const struct net_in_addr *dst)
{
	struct net_in_addr src = { { { 192, 0, 2, 1 } } };
	struct net_ipv4_hdr *ipv4;
	struct net_pkt *pkt;
	size_t len = strlen(app_data);

	pkt = net_pkt_alloc_with_buffer(iface, sizeof(struct net_ipv4_hdr) + len, NET_AF_INET, 0,
					K_SECONDS(1));
	zassert_not_null(pkt, "out of mem");

	(void)net_linkaddr_set(net_pkt_lladdr_src(pkt), net_if_get_link_addr(iface)->addr,
			       sizeof(struct net_eth_addr));

	ipv4 = (struct net_ipv4_hdr *)net_buf_add(pkt->buffer, sizeof(struct net_ipv4_hdr));
	memset(ipv4, 0, sizeof(struct net_ipv4_hdr));
	net_ipv4_addr_copy_raw(ipv4->src, (uint8_t *)&src);
	net_ipv4_addr_copy_raw(ipv4->dst, (const uint8_t *)dst);

	net_pkt_set_ll_proto_type(pkt, NET_ETH_PTYPE_IP);

	memcpy(net_buf_add(pkt->buffer, len), app_data, len);

	return pkt;
}

/* Hand the packet to the L2 the way net_if_tx() does. The caller keeps the
 * responsibility net_if_tx() has of releasing the packet on a negative return.
 */
static int l2_send(struct net_if *iface, struct net_pkt *pkt)
{
	int ret;

	net_if_tx_lock(iface);
	ret = net_if_l2(iface)->send(iface, pkt);
	net_if_tx_unlock(iface);

	return ret;
}

/* Give each destination its own on-link address. */
static void pending_dsts(struct net_in_addr *dsts, size_t count)
{
	for (size_t i = 0; i < count; i++) {
		struct net_in_addr dst = { { { 192, 0, 2, 201 + i } } };

		dsts[i] = dst;
	}
}

/* Fill the ARP table with pending requests, one per destination. */
static void fill_pending_table(struct net_if *iface, struct net_pkt **pkts,
			       struct net_in_addr *dsts, size_t count)
{
	for (size_t i = 0; i < count; i++) {
		struct net_pkt *pkt_arp;
		int ret;

		pkts[i] = alloc_ipv4_pkt(iface, &dsts[i]);
		ret = net_arp_prepare(pkts[i], &dsts[i], NULL, &pkt_arp);
		zassert_equal(ret, NET_ARP_PKT_REPLACED, "No ARP request for entry %zu (%d)", i,
			      ret);
		net_pkt_unref(pkt_arp);

		zassert_equal(atomic_get(&pkts[i]->atomic_ref), 2, "Packet %zu not queued", i);
	}
}

/* Clear every pending entry and release the packets that were queued on them. */
static void clear_pending_table(struct net_if *iface, struct net_pkt **pkts,
				struct net_in_addr *dsts, size_t count)
{
	for (size_t i = 0; i < count; i++) {
		zassert_equal(net_arp_clear_pending(iface, &dsts[i]), 0, "Pending entry %zu lost",
			      i);
		zassert_equal(atomic_get(&pkts[i]->atomic_ref), 1,
			      "Queue reference on packet %zu not released (ref %ld)", i,
			      atomic_get(&pkts[i]->atomic_ref));
		net_pkt_unref(pkts[i]);
	}
}

/* A failed ARP request must leave the caller with exactly its own reference on
 * the packet that was queued for the request, and the pending entry must be
 * reclaimed so that the next packet to that destination starts a new request.
 */
ZTEST(arp_fn_tests, test_arp_req_send_fail_queued)
{
	struct net_in_addr dst = { { { 192, 0, 2, 201 } } };
	struct net_pkt *pkt, *pkt_arp;
	struct net_if *iface;
	int ret;

	iface = arp_test_iface_setup();
	req_test = true;

	pkt = alloc_ipv4_pkt(iface, &dst);

	arp_req_send_ret = -EIO;
	ret = l2_send(iface, pkt);
	zassert_equal(ret, -EIO, "Unexpected send result %d", ret);

	zassert_equal(atomic_get(&pkt->atomic_ref), 1,
		      "Caller's reference not intact after failed request (ref %ld)",
		      atomic_get(&pkt->atomic_ref));
	zassert_equal(net_arp_clear_pending(iface, &dst), -ENOENT,
		      "Pending entry not cleared after failed request");

	/* The entry is free again, a new request queues the packet. */
	arp_req_send_ret = 0;
	ret = net_arp_prepare(pkt, &dst, NULL, &pkt_arp);
	zassert_equal(ret, NET_ARP_PKT_REPLACED, "No ARP request (%d)", ret);
	zassert_equal(atomic_get(&pkt->atomic_ref), 2, "Packet not queued (ref %ld)",
		      atomic_get(&pkt->atomic_ref));
	net_pkt_unref(pkt_arp);

	zassert_equal(net_arp_clear_pending(iface, &dst), 0);
	zassert_equal(atomic_get(&pkt->atomic_ref), 1, "ref %ld", atomic_get(&pkt->atomic_ref));
	net_pkt_unref(pkt);
}

/* With every ARP entry pending, a packet to a new destination cannot be
 * queued and only an ARP request is sent. When that fails, the packet must
 * still be alive for net_if_tx() to release, and the pending entries of the
 * other destinations must be untouched.
 */
ZTEST(arp_fn_tests, test_arp_req_send_fail_table_full)
{
	struct net_in_addr dsts[CONFIG_NET_ARP_TABLE_SIZE];
	struct net_pkt *pkts[CONFIG_NET_ARP_TABLE_SIZE];
	struct net_in_addr dst = { { { 192, 0, 2, 250 } } };
	struct net_pkt *pkt;
	struct net_if *iface;
	int ret;

	iface = arp_test_iface_setup();
	req_test = true;

	pending_dsts(dsts, ARRAY_SIZE(dsts));
	fill_pending_table(iface, pkts, dsts, ARRAY_SIZE(dsts));

	pkt = alloc_ipv4_pkt(iface, &dst);

	arp_req_send_ret = -EIO;
	ret = l2_send(iface, pkt);
	zassert_equal(ret, -EIO, "Unexpected send result %d", ret);

	zassert_equal(atomic_get(&pkt->atomic_ref), 1,
		      "Packet released while still owned by the caller (ref %ld)",
		      atomic_get(&pkt->atomic_ref));
	net_pkt_unref(pkt);

	clear_pending_table(iface, pkts, dsts, ARRAY_SIZE(dsts));
}

/* A cleared pending entry must be usable for a new destination right away. */
ZTEST(arp_fn_tests, test_arp_clear_pending_frees_entry)
{
	struct net_in_addr dsts[CONFIG_NET_ARP_TABLE_SIZE];
	struct net_pkt *pkts[CONFIG_NET_ARP_TABLE_SIZE];
	struct net_in_addr dst = { { { 192, 0, 2, 250 } } };
	struct net_pkt *pkt, *pkt_arp;
	struct net_if *iface;
	int ret;

	iface = arp_test_iface_setup();

	pending_dsts(dsts, ARRAY_SIZE(dsts));
	fill_pending_table(iface, pkts, dsts, ARRAY_SIZE(dsts));

	zassert_equal(net_arp_clear_pending(iface, &dsts[0]), 0);
	zassert_equal(atomic_get(&pkts[0]->atomic_ref), 1, "Queue reference not released (ref %ld)",
		      atomic_get(&pkts[0]->atomic_ref));
	net_pkt_unref(pkts[0]);

	pkt = alloc_ipv4_pkt(iface, &dst);
	ret = net_arp_prepare(pkt, &dst, NULL, &pkt_arp);
	zassert_equal(ret, NET_ARP_PKT_REPLACED, "No ARP request (%d)", ret);
	zassert_equal(atomic_get(&pkt->atomic_ref), 2,
		      "Packet not queued, cleared entry not reusable (ref %ld)",
		      atomic_get(&pkt->atomic_ref));
	net_pkt_unref(pkt_arp);

	/* The new entry took the cleared slot, so the rest are still pending. */
	clear_pending_table(iface, &pkts[1], &dsts[1], ARRAY_SIZE(dsts) - 1);
	clear_pending_table(iface, &pkt, &dst, 1);
}

/* A sent ARP request consumes the caller's reference on the packet it
 * replaced, leaving only the one held by the pending queue.
 */
ZTEST(arp_fn_tests, test_arp_req_send_ok_releases_caller_ref)
{
	struct net_in_addr dst = { { { 192, 0, 2, 201 } } };
	struct net_pkt *pkt;
	struct net_if *iface;
	int ret;

	iface = arp_test_iface_setup();
	req_test = true;

	pkt = alloc_ipv4_pkt(iface, &dst);

	/* Keep a reference so that the count can be read after the send. */
	net_pkt_ref(pkt);

	ret = l2_send(iface, pkt);
	zassert_true(ret > 0, "ARP request not sent (%d)", ret);
	zassert_equal(send_status, 0, "ARP request not seen by the driver");

	zassert_equal(atomic_get(&pkt->atomic_ref), 2,
		      "Caller's reference not released after sent request (ref %ld)",
		      atomic_get(&pkt->atomic_ref));

	zassert_equal(net_arp_clear_pending(iface, &dst), 0, "No pending entry after sent request");
	zassert_equal(atomic_get(&pkt->atomic_ref), 1, "ref %ld", atomic_get(&pkt->atomic_ref));
	net_pkt_unref(pkt);
}

/* A pending entry keeps at most CONFIG_NET_ARP_PENDING_MAX packets and, as
 * RFC 1122 section 2.3.2.2 asks, keeps the latest ones.
 */
ZTEST(arp_fn_tests, test_arp_pending_queue_keeps_latest)
{
	struct net_in_addr dst = { { { 192, 0, 2, 202 } } };
	struct net_pkt *pkts[CONFIG_NET_ARP_PENDING_MAX + 2];
	struct net_pkt *pkt_arp = NULL;
	struct net_if *iface;
	size_t first_kept;
	int ret;

	iface = arp_test_iface_setup();

	pkts[0] = alloc_ipv4_pkt(iface, &dst);
	ret = net_arp_prepare(pkts[0], &dst, NULL, &pkt_arp);
	zassert_equal(ret, NET_ARP_PKT_REPLACED, "No ARP request (%d)", ret);
	net_pkt_unref(pkt_arp);

	for (size_t i = 1; i < ARRAY_SIZE(pkts); i++) {
		pkts[i] = alloc_ipv4_pkt(iface, &dst);
		pkt_arp = NULL;
		ret = net_arp_prepare(pkts[i], &dst, NULL, &pkt_arp);
		zexpect_equal(ret, NET_ARP_PKT_QUEUED, "Packet %zu not queued (%d)", i, ret);
		zexpect_is_null(pkt_arp, "ARP request generated for packet %zu", i);
	}

	/* Only the latest packets still hold the reference taken by the queue. */
	first_kept = ARRAY_SIZE(pkts) - CONFIG_NET_ARP_PENDING_MAX;

	for (size_t i = 0; i < ARRAY_SIZE(pkts); i++) {
		zexpect_equal(atomic_get(&pkts[i]->atomic_ref), i < first_kept ? 1 : 2,
			      "Packet %zu ref %ld", i, atomic_get(&pkts[i]->atomic_ref));
	}

	zexpect_equal(net_arp_clear_pending(iface, &dst), 0);

	for (size_t i = 0; i < ARRAY_SIZE(pkts); i++) {
		zexpect_equal(atomic_get(&pkts[i]->atomic_ref), 1, "Packet %zu ref %ld", i,
			      atomic_get(&pkts[i]->atomic_ref));
		net_pkt_unref(pkts[i]);
	}
}

static void arp_test_before(void *fixture)
{
	ARG_UNUSED(fixture);

	/* Release any queued packets, then drop static entries as well. */
	net_arp_clear_cache(NULL);
	net_arp_init();

	req_test = false;
	send_status = -EINVAL;
	arp_req_send_ret = 0;
}

ZTEST_SUITE(arp_fn_tests, NULL, NULL, arp_test_before, NULL, NULL);

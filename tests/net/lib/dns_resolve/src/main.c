/*
 * Copyright (c) 2017 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(net_test, CONFIG_DNS_RESOLVER_LOG_LEVEL);

#include <zephyr/types.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <errno.h>
#include <zephyr/sys/printk.h>
#include <zephyr/random/random.h>

#include <zephyr/ztest.h>

#include <zephyr/net/ethernet.h>
#include <zephyr/net/dummy.h>
#include <zephyr/net_buf.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/dns_resolve.h>
#include <zephyr/net/hostname.h>
#include <zephyr/net/socket.h>
#include <zephyr/net/socket_service.h>
#include <zephyr/net/udp.h>

#define NET_LOG_ENABLED 1
#include "net_private.h"
#include "ipv4.h"
#include "udp_internal.h"
#include "dns_pack.h"

#if defined(CONFIG_DNS_RESOLVER_LOG_LEVEL_DBG)
#define DBG(fmt, ...) printk(fmt, ##__VA_ARGS__)
#else
#define DBG(fmt, ...)
#endif

#define NAME4 "4.zephyr.test"
#define NAME6 "6.zephyr.test"
#define NAME_MDNS "test.local"
#define NAME_LLMNR "zephyr"
#define NAME_IPV4 "192.0.2.1"
#define NAME_IPV6 "2001:db8::1"

#define DNS_TIMEOUT 500 /* ms */
#define THREAD_SLEEP 10
#define TEST_DNS_ANSWER_LEN (DNS_POINTER_SIZE + DNS_QTYPE_LEN + DNS_QCLASS_LEN + \
			     DNS_TTL_LEN + DNS_RDLENGTH_LEN + sizeof(struct net_in6_addr))
#define TEST_DNS_RESPONSE_LEN (DNS_MSG_HEADER_SIZE + CONFIG_DNS_RESOLVER_MAX_QUERY_LEN + \
			       DNS_QTYPE_LEN + DNS_QCLASS_LEN + TEST_DNS_ANSWER_LEN)
#define TEST_DNS_QUERY_POS DNS_MSG_HEADER_SIZE

#if defined(CONFIG_NET_IPV6)
/* Interface 1 addresses */
static struct net_in6_addr my_addr1 = { { { 0x20, 0x01, 0x0d, 0xb8, 1, 0, 0, 0,
					0, 0, 0, 0, 0, 0, 0, 0x1 } } };
static struct net_in6_addr my_addr3 = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
					0, 0, 0, 0, 0, 0, 0, 0x1 } } };

/* Extra address is assigned to ll_addr */
static struct net_in6_addr ll_addr = { { { 0xfe, 0x80, 0x43, 0xb8, 0, 0, 0, 0,
				       0, 0, 0, 0xf2, 0xaa, 0x29, 0x02,
				       0x04 } } };
#endif

#if defined(CONFIG_NET_IPV4)
/* Interface 1 addresses */
static struct net_in_addr my_addr2 = { { { 192, 0, 2, 1 } } };
#endif

static struct net_if *iface1;

static bool test_failed;
static bool test_started;
static bool timeout_query;
static struct k_sem wait_data;
static struct k_sem wait_data2;
static uint16_t current_dns_id;
static struct dns_addrinfo addrinfo;
static uint8_t send_count;
/* Set by check_query_route() so that only its queries are recorded */
static bool record_queries;
static uint16_t last_query_dst_port;
static bool last_query_mcast;
static uint8_t last_query_msg[128];
static size_t last_query_msg_len;
static uint8_t success_send_count;
static bool auto_response = true;

NET_BUF_POOL_DEFINE(test_dns_qname_pool, 2, CONFIG_DNS_RESOLVER_MAX_QUERY_LEN,
		    0, NULL);
NET_BUF_POOL_DEFINE(test_dns_response_pool, 1, TEST_DNS_RESPONSE_LEN, 0, NULL);

#if defined(CONFIG_DNS_RESOLVER_QUERY_ALL_AVAILABLE_SERVERS)
static uint8_t callback_count;
static struct k_work multi_server_response_work;
static bool query_all_auto_response = true;
#endif /* CONFIG_DNS_RESOLVER_QUERY_ALL_AVAILABLE_SERVERS */

#if defined(CONFIG_NET_IPV4) && defined(CONFIG_NET_IPV6)
#define EXPECTED_SERVER_COUNT CONFIG_DNS_RESOLVER_MAX_SERVERS
#else
#define EXPECTED_SERVER_COUNT (CONFIG_DNS_RESOLVER_MAX_SERVERS / 2)
#endif

/* this must be higher that the DNS_TIMEOUT */
#define WAIT_TIME K_MSEC(DNS_TIMEOUT + 300)

struct net_if_test {
	uint8_t idx;
	uint8_t mac_addr[sizeof(struct net_eth_addr)];
	struct net_linkaddr ll_addr;
};

#if defined(CONFIG_DNS_RESOLVER_PRIVATE_RR_SUPPORT)
static uint8_t test_private_data[CONFIG_DNS_RESOLVER_MAX_PRIVATE_DATA_LEN];

static void init_test_private_data(void)
{
	/* Initialize with test pattern */
	for (int i = 0; i < CONFIG_DNS_RESOLVER_MAX_PRIVATE_DATA_LEN; i++) {
		test_private_data[i] = 0x01 + i;
	}
}
#endif /* CONFIG_DNS_RESOLVER_PRIVATE_RR_SUPPORT */

#if defined(CONFIG_DNS_RESOLVER_QUERY_ALL_AVAILABLE_SERVERS)
static void multi_server_response_handler(struct k_work *work);
#endif /* CONFIG_DNS_RESOLVER_QUERY_ALL_AVAILABLE_SERVERS */

static uint8_t *net_iface_get_mac(const struct device *dev)
{
	struct net_if_test *data = dev->data;

	if (data->mac_addr[2] == 0x00) {
		/* 00-00-5E-00-53-xx Documentation RFC 7042 */
		data->mac_addr[0] = 0x00;
		data->mac_addr[1] = 0x00;
		data->mac_addr[2] = 0x5E;
		data->mac_addr[3] = 0x00;
		data->mac_addr[4] = 0x53;
		data->mac_addr[5] = sys_rand8_get();
	}

	memcpy(data->ll_addr.addr, data->mac_addr, sizeof(data->mac_addr));
	data->ll_addr.len = 6U;

	return data->mac_addr;
}

static void net_iface_init(struct net_if *iface)
{
	uint8_t *mac = net_iface_get_mac(net_if_get_device(iface));

	net_if_set_link_addr(iface, mac, sizeof(struct net_eth_addr),
			     NET_LINK_ETHERNET);

	net_if_flag_set(iface, NET_IF_IPV6_NO_ND);
}

static inline int get_slot_by_id(struct dns_resolve_context *ctx,
				 uint16_t dns_id)
{
	int i;

	for (i = 0; i < CONFIG_DNS_NUM_CONCUR_QUERIES; i++) {
		if (ctx->queries[i].cb && ctx->queries[i].id == dns_id) {
			return i;
		}
	}

	return -1;
}

/* The source port the last two queries left from, so that a test can see
 * whether it moves. RFC 5452 9.2 asks that it does.
 */
static uint16_t query_src_port;
static uint16_t last_query_src_port;

static bool is_dns_query_packet(struct net_pkt *pkt)
{
	struct net_udp_hdr *udp;
	uint16_t dst_port;
	uint8_t proto;

	if (net_pkt_family(pkt) == NET_AF_INET) {
		proto = NET_IPV4_HDR(pkt)->proto;
	} else if (net_pkt_family(pkt) == NET_AF_INET6) {
		proto = NET_IPV6_HDR(pkt)->nexthdr;
	} else {
		return false;
	}

	if (proto != NET_IPPROTO_UDP) {
		return false;
	}

	udp = net_udp_get_hdr(pkt, NULL);
	if (udp == NULL) {
		return false;
	}

	dst_port = net_ntohs(udp->dst_port);

	return dst_port == 53U || dst_port == 5353U || dst_port == 5355U;
}

/* State for test_dns_cname_requery_keeps_source_port(): the first ordinary
 * IPv4 query is answered with a CNAME, delivered through the resolver's
 * socket so that the resolver handles it inside a dispatch.
 */
static bool cname_test;
static int cname_queries;
static uint16_t cname_ports[2];
static uint8_t cname_answer[128];
static size_t cname_answer_len;
static struct net_in_addr cname_from;
static struct net_in_addr cname_to;
static K_SEM_DEFINE(cname_sem, 0, 2);

static void cname_inject(struct k_work *work)
{
	struct net_if *iface = net_if_get_default();
	struct net_pkt *pkt;

	ARG_UNUSED(work);

	pkt = net_pkt_alloc_with_buffer(iface, cname_answer_len, NET_AF_INET, NET_IPPROTO_UDP,
					K_FOREVER);
	if (pkt == NULL || net_ipv4_create(pkt, &cname_from, &cname_to) < 0 ||
	    net_udp_create(pkt, net_htons(53U), net_htons(cname_ports[0])) < 0 ||
	    net_pkt_write(pkt, cname_answer, cname_answer_len) < 0) {
		test_failed = true;
		if (pkt != NULL) {
			net_pkt_unref(pkt);
		}
		return;
	}

	net_pkt_cursor_init(pkt);
	net_ipv4_finalize(pkt, NET_IPPROTO_UDP);

	if (net_recv_data(iface, pkt) < 0) {
		test_failed = true;
		net_pkt_unref(pkt);
	}
}

static K_WORK_DEFINE(cname_inject_work, cname_inject);

/* Build a reply to the query in pkt that answers only with a CNAME */
static void cname_build_answer(struct net_pkt *pkt)
{
	static const uint8_t answer[] = {
		0xc0, 0x0c,             /* name: the question's */
		0x00, 0x05, 0x00, 0x01, /* CNAME, IN */
		0x00, 0x00, 0x00, 0x3c, /* TTL */
		0x00, 0x13,             /* rdlength */
		5, 'a', 'l', 'i', 'a', 's', 6, 'z', 'e', 'p', 'h', 'y', 'r',
		4, 't', 'e', 's', 't', 0,
	};
	uint8_t query[64];
	size_t len = net_pkt_get_len(pkt) - NET_IPV4UDPH_LEN;
	size_t qend = DNS_MSG_HEADER_SIZE;

	net_pkt_cursor_init(pkt);
	if (len > sizeof(query) || net_pkt_skip(pkt, NET_IPV4UDPH_LEN) < 0 ||
	    net_pkt_read(pkt, query, len) < 0) {
		test_failed = true;
		return;
	}

	/* Question: the name, then type and class */
	while (qend < len && query[qend] != 0U) {
		qend += query[qend] + 1U;
	}
	qend += 1U + 4U;
	if (qend > len || qend + sizeof(answer) > sizeof(cname_answer)) {
		test_failed = true;
		return;
	}

	memcpy(cname_answer, query, qend);
	cname_answer[2] = 0x81;             /* response, recursion desired */
	cname_answer[3] = 0x80;             /* recursion available, no error */
	sys_put_be16(1U, &cname_answer[4]); /* one question */
	sys_put_be16(1U, &cname_answer[6]); /* one answer */
	sys_put_be16(0U, &cname_answer[8]);
	sys_put_be16(0U, &cname_answer[10]);
	memcpy(&cname_answer[qend], answer, sizeof(answer));
	cname_answer_len = qend + sizeof(answer);

	net_ipv4_addr_copy_raw((uint8_t *)&cname_from, NET_IPV4_HDR(pkt)->dst);
	net_ipv4_addr_copy_raw((uint8_t *)&cname_to, NET_IPV4_HDR(pkt)->src);
}

/* Copy the DNS message of the query in pkt to last_query_msg. Not inlined, so
 * that its locals do not grow the frame of sender_iface(), which also runs on
 * the small stack of the work queue that sends the DNS queries.
 */
static __noinline void capture_query_msg(struct net_pkt *pkt)
{
	size_t hdr_len = net_pkt_family(pkt) == NET_AF_INET ? NET_IPV4UDPH_LEN : NET_IPV6UDPH_LEN;
	size_t len = net_pkt_get_len(pkt) - hdr_len;
	bool overwrite = net_pkt_is_being_overwritten(pkt);
	struct net_pkt_cursor backup;

	last_query_msg_len = 0U;

	net_pkt_cursor_backup(pkt, &backup);
	net_pkt_set_overwrite(pkt, true);
	net_pkt_cursor_init(pkt);

	if (len <= sizeof(last_query_msg) && net_pkt_skip(pkt, hdr_len) == 0 &&
	    net_pkt_read(pkt, last_query_msg, len) == 0) {
		last_query_msg_len = len;
	}

	net_pkt_cursor_restore(pkt, &backup);
	net_pkt_set_overwrite(pkt, overwrite);
}

static int sender_iface(const struct device *dev, struct net_pkt *pkt)
{
	struct net_udp_hdr *query_udp;

	if (!pkt->frags) {
		DBG("No data to send!\n");
		return -ENODATA;
	}

	if (!is_dns_query_packet(pkt)) {
		return 0;
	}

	send_count++;

	/* Queries are also sent from the work queue running the DNS query
	 * timeouts, whose stack is small, so record them only for the tests
	 * that look at them.
	 */
	if (record_queries) {
		query_udp = net_udp_get_hdr(pkt, NULL);
		if (query_udp != NULL) {
			last_query_dst_port = net_ntohs(query_udp->dst_port);
		}

		if (net_pkt_family(pkt) == NET_AF_INET) {
			last_query_mcast = net_ipv4_is_addr_mcast_raw(NET_IPV4_HDR(pkt)->dst);
		} else {
			last_query_mcast = net_ipv6_is_addr_mcast_raw(NET_IPV6_HDR(pkt)->dst);
		}

		capture_query_msg(pkt);
	}

	if (cname_test && net_pkt_family(pkt) == NET_AF_INET) {
		struct net_udp_hdr *udp = net_udp_get_hdr(pkt, NULL);

		if (udp != NULL && net_ntohs(udp->dst_port) == 53U &&
		    cname_queries < (int)ARRAY_SIZE(cname_ports)) {
			cname_ports[cname_queries] = net_ntohs(udp->src_port);
			if (cname_queries == 0) {
				cname_build_answer(pkt);
				net_work_submit(&cname_inject_work);
			}

			cname_queries++;
			k_sem_give(&cname_sem);
		}

		return 0;
	}

	if (IS_ENABLED(CONFIG_DNS_RESOLVER_RANDOMIZE_SOURCE_PORT)) {
		struct net_udp_hdr *udp = net_udp_get_hdr(pkt, NULL);

		/* Only ordinary queries. Multicast DNS and LLMNR are spoken
		 * from a fixed port on purpose, so theirs does not move.
		 */
		if (udp != NULL && net_ntohs(udp->dst_port) == 53U) {
			last_query_src_port = query_src_port;
			query_src_port = net_ntohs(udp->src_port);
		}
	}

	if (!timeout_query) {
		struct net_if_test *data = dev->data;

		if (net_if_get_by_iface(net_pkt_iface(pkt)) != data->idx) {
			DBG("Invalid interface %d index, expecting %d\n",
			    data->idx, net_if_get_by_iface(net_pkt_iface(pkt)));
			test_failed = true;
		}

#if defined(CONFIG_DNS_RESOLVER_QUERY_ALL_AVAILABLE_SERVERS)
		/* Defer response until all dns_write() calls complete.
		 * Each dns_write() re-arms the query timer before sendto(),
		 * so responding synchronously here would orphan the timer
		 * on an already-freed slot, corrupting the kernel timeout
		 * queue when the next test reinitializes it.
		 */
		if (query_all_auto_response) {
			struct dns_resolve_context *ctx;
			int slot;

			ctx = dns_resolve_get_default();
			slot = get_slot_by_id(ctx, current_dns_id);
			if (slot >= 0) {
				net_work_submit(&multi_server_response_work);
			}
		}
#else
		struct dns_resolve_context *ctx;
		int slot;

		if (!auto_response) {
			return 0;
		}

		ctx = dns_resolve_get_default();

		slot = get_slot_by_id(ctx, current_dns_id);
		if (slot < 0) {
			DBG("Skipping this query dns id %u\n", current_dns_id);
		} else if (success_send_count > 0U &&
			   send_count != success_send_count) {
			DBG("Delaying response for send %u, waiting for %u\n",
			    send_count, success_send_count);
		} else {
			k_work_cancel_delayable(&ctx->queries[slot].timer);

			DBG("Calling cb %p with user data %p\n",
			    ctx->queries[slot].cb,
			    ctx->queries[slot].user_data);

			ctx->queries[slot].cb(DNS_EAI_INPROGRESS,
					      &addrinfo,
					      ctx->queries[slot].user_data);
			ctx->queries[slot].cb(DNS_EAI_ALLDONE,
					      NULL,
					      ctx->queries[slot].user_data);

			ctx->queries[slot].cb = NULL;
		}
#endif /* CONFIG_DNS_RESOLVER_QUERY_ALL_AVAILABLE_SERVERS */
	}

return 0;
}

struct net_if_test net_iface1_data;

static DEVICE_API(dummy, net_iface_api) = {
	.iface_api.init = net_iface_init,
	.send = sender_iface,
};

#define _ETH_L2_LAYER DUMMY_L2
#define _ETH_L2_CTX_TYPE NET_L2_GET_CTX_TYPE(DUMMY_L2)

NET_DEVICE_INIT_INSTANCE(net_iface1_test,
			 "iface1",
			 iface1,
			 NULL,
			 NULL,
			 &net_iface1_data,
			 NULL,
			 CONFIG_KERNEL_INIT_PRIORITY_DEFAULT,
			 &net_iface_api,
			 _ETH_L2_LAYER,
			 _ETH_L2_CTX_TYPE,
			 127);

static void *test_init(void)
{
	struct net_if_addr *ifaddr;

	/* The semaphore is there to wait the data to be received. */
	k_sem_init(&wait_data, 0, UINT_MAX);
	k_sem_init(&wait_data2, 0, UINT_MAX);

	iface1 = net_if_get_by_index(0);
	zassert_is_null(iface1, "iface1");

	iface1 = net_if_get_by_index(1);

	((struct net_if_test *) net_if_get_device(iface1)->data)->idx =
		net_if_get_by_iface(iface1);

#if defined(CONFIG_NET_IPV6)
	ifaddr = net_if_ipv6_addr_add(iface1, &my_addr1,
				      NET_ADDR_MANUAL, 0);
	if (!ifaddr) {
		DBG("Cannot add IPv6 address %s\n",
		       net_sprint_ipv6_addr(&my_addr1));
		zassert_not_null(ifaddr, "addr1");

		return NULL;
	}

	/* For testing purposes we need to set the addresses preferred */
	ifaddr->addr_state = NET_ADDR_PREFERRED;

	ifaddr = net_if_ipv6_addr_add(iface1, &ll_addr,
				      NET_ADDR_MANUAL, 0);
	if (!ifaddr) {
		DBG("Cannot add IPv6 address %s\n",
		       net_sprint_ipv6_addr(&ll_addr));
		zassert_not_null(ifaddr, "ll_addr");

		return NULL;
	}

	ifaddr->addr_state = NET_ADDR_PREFERRED;
#endif

#if defined(CONFIG_NET_IPV4)
	ifaddr = net_if_ipv4_addr_add(iface1, &my_addr2,
				      NET_ADDR_MANUAL, 0);
	if (!ifaddr) {
		DBG("Cannot add IPv4 address %s\n",
		       net_sprint_ipv4_addr(&my_addr2));
		zassert_not_null(ifaddr, "addr2");

		return NULL;
	}

	ifaddr->addr_state = NET_ADDR_PREFERRED;
#endif

#if defined(CONFIG_DNS_RESOLVER_PRIVATE_RR_SUPPORT)
	/* Initialize test data for private RR tests */
	init_test_private_data();
#endif

#if defined(CONFIG_DNS_RESOLVER_QUERY_ALL_AVAILABLE_SERVERS)
	k_work_init(&multi_server_response_work, multi_server_response_handler);
	query_all_auto_response = true;
#endif /* CONFIG_DNS_RESOLVER_QUERY_ALL_AVAILABLE_SERVERS */

	auto_response = true;

	net_if_up(iface1);

	/* The interface might receive data which might fail the checks
	 * in the iface sending function, so we need to reset the failure
	 * flag.
	 */
	test_failed = false;

	test_started = true;

	return NULL;
}

void dns_result_cb_dummy(enum dns_resolve_status status,
			 struct dns_addrinfo *info,
			 void *user_data)
{
	return;
}

ZTEST(dns_resolve, test_dns_query_invalid_timeout)
{
	int ret;

	ret = dns_get_addr_info(NAME6,
				DNS_QUERY_TYPE_AAAA,
				NULL,
				dns_result_cb_dummy,
				NULL,
				0);
	zassert_equal(ret, -EINVAL, "Wrong return code for timeout");
}

ZTEST(dns_resolve, test_dns_query_invalid_context)
{
	int ret;

	ret = dns_resolve_name(NULL,
			       NAME6,
			       DNS_QUERY_TYPE_AAAA,
			       NULL,
			       dns_result_cb_dummy,
			       NULL,
			       DNS_TIMEOUT);
	zassert_equal(ret, -EINVAL, "Wrong return code for context");
}

ZTEST(dns_resolve, test_dns_query_invalid_callback)
{
	int ret;

	ret = dns_get_addr_info(NAME6,
				DNS_QUERY_TYPE_AAAA,
				NULL,
				NULL,
				NULL,
				DNS_TIMEOUT);
	zassert_equal(ret, -EINVAL, "Wrong return code for callback");
}

ZTEST(dns_resolve, test_dns_query_invalid_query)
{
	int ret;

	ret = dns_get_addr_info(NULL,
				DNS_QUERY_TYPE_AAAA,
				NULL,
				dns_result_cb_dummy,
				NULL,
				DNS_TIMEOUT);
	zassert_equal(ret, -EINVAL, "Wrong return code for query");
}

void dns_result_cb_timeout(enum dns_resolve_status status,
			   struct dns_addrinfo *info,
			   void *user_data)
{
	int expected_status = POINTER_TO_INT(user_data);

	if (expected_status != status) {
		DBG("Result status %d\n", status);
		DBG("Expected status %d\n", expected_status);

		zassert_equal(expected_status, status, "Invalid status");
	}

	k_sem_give(&wait_data);
}

ZTEST(dns_resolve, test_dns_query_server_count)
{
	struct dns_resolve_context *ctx = dns_resolve_get_default();
	int i, count = 0;

	for (i = 0; i < EXPECTED_SERVER_COUNT; i++) {
		if (ctx->state != DNS_RESOLVE_CONTEXT_ACTIVE) {
			continue;
		}

		if (ctx->servers[i].sock < 0) {
			continue;
		}

		count++;
	}

	zassert_equal(count, EXPECTED_SERVER_COUNT,
		      "Invalid number of servers (%d vs %d)",
		      count, EXPECTED_SERVER_COUNT);
}

ZTEST(dns_resolve, test_dns_query_ipv4_server_count)
{
	struct dns_resolve_context *ctx = dns_resolve_get_default();
	int i, count = 0, port = 0;

	if (!IS_ENABLED(CONFIG_NET_IPV4)) {
		return;
	}

	for (i = 0; i < CONFIG_DNS_RESOLVER_MAX_SERVERS; i++) {
		if (ctx->state != DNS_RESOLVE_CONTEXT_ACTIVE) {
			continue;
		}

		if (ctx->servers[i].sock < 0) {
			continue;
		}

		if (ctx->servers[i].dns_server_addr.ss_family == NET_AF_INET6) {
			continue;
		}

		count++;

		if (net_sin(net_sad(&ctx->servers[i].dns_server_addr))->sin_port ==
		    net_ntohs(53)) {
			port++;
		}
	}

	zassert_equal(count, 2, "Invalid number of IPv4 servers");
	zassert_equal(port, 1, "Invalid number of IPv4 servers with port 53");
}

ZTEST(dns_resolve, test_dns_query_ipv6_server_count)
{
	struct dns_resolve_context *ctx = dns_resolve_get_default();
	int i, count = 0, port = 0;

	for (i = 0; i < CONFIG_DNS_RESOLVER_MAX_SERVERS; i++) {
		if (ctx->state != DNS_RESOLVE_CONTEXT_ACTIVE) {
			continue;
		}

		if (ctx->servers[i].sock < 0) {
			continue;
		}

		if (ctx->servers[i].dns_server_addr.ss_family == NET_AF_INET) {
			continue;
		}

		count++;

		if (net_sin6(net_sad(&ctx->servers[i].dns_server_addr))->sin6_port ==
		    net_ntohs(53)) {
			port++;
		}
	}

#if defined(CONFIG_NET_IPV6)
	zassert_equal(count, 2, "Invalid number of IPv6 servers");
	zassert_equal(port, 1, "Invalid number of IPv6 servers with port 53");
#else
	zassert_equal(count, 0, "Invalid number of IPv6 servers");
	zassert_equal(port, 0, "Invalid number of IPv6 servers with port 53");
#endif
}

ZTEST(dns_resolve, test_dns_query_too_many)
{
	int expected_status = DNS_EAI_CANCELED;
	int ret;

	timeout_query = true;

	ret = dns_get_addr_info(NAME4,
				DNS_QUERY_TYPE_A,
				NULL,
				dns_result_cb_timeout,
				INT_TO_POINTER(expected_status),
				DNS_TIMEOUT);
	zassert_equal(ret, 0, "Cannot create IPv4 query");

	/* Fill whatever query slots are left before expecting a rejection. */
	for (int i = 1; i < CONFIG_DNS_NUM_CONCUR_QUERIES; i++) {
		ret = dns_get_addr_info(NAME4,
					DNS_QUERY_TYPE_A,
					NULL,
					dns_result_cb_dummy,
					INT_TO_POINTER(expected_status),
					DNS_TIMEOUT);
		zassert_equal(ret, 0, "Cannot create IPv4 query %d", i);
	}

	ret = dns_get_addr_info(NAME4,
				DNS_QUERY_TYPE_A,
				NULL,
				dns_result_cb_dummy,
				INT_TO_POINTER(expected_status),
				DNS_TIMEOUT);
	zassert_equal(ret, -EAGAIN, "Should have run out of space");

	if (k_sem_take(&wait_data, WAIT_TIME)) {
		zassert_true(false, "Timeout while waiting data");
	}

	timeout_query = false;
}

ZTEST(dns_resolve, test_dns_query_ipv4_timeout)
{
	int expected_status = DNS_EAI_CANCELED;
	int ret;

	timeout_query = true;

	ret = dns_get_addr_info(NAME4,
				DNS_QUERY_TYPE_A,
				NULL,
				dns_result_cb_timeout,
				INT_TO_POINTER(expected_status),
				DNS_TIMEOUT);
	zassert_equal(ret, 0, "Cannot create IPv4 query");

	if (k_sem_take(&wait_data, WAIT_TIME)) {
		zassert_true(false, "Timeout while waiting data");
	}

	timeout_query = false;
}

ZTEST(dns_resolve, test_dns_query_ipv6_timeout)
{
	int expected_status = DNS_EAI_CANCELED;
	int ret;

	timeout_query = true;

	ret = dns_get_addr_info(NAME6,
				DNS_QUERY_TYPE_AAAA,
				NULL,
				dns_result_cb_timeout,
				INT_TO_POINTER(expected_status),
				DNS_TIMEOUT);
	zassert_equal(ret, 0, "Cannot create IPv6 query");

	if (k_sem_take(&wait_data, WAIT_TIME)) {
		zassert_true(false, "Timeout while waiting data");
	}

	timeout_query = false;
}

static void verify_cancelled(void)
{
	struct dns_resolve_context *ctx = dns_resolve_get_default();
	int i, count = 0, timer_not_stopped = 0;

	for (i = 0; i < CONFIG_DNS_NUM_CONCUR_QUERIES; i++) {
		if (ctx->queries[i].cb) {
			count++;
		}

		if (k_work_delayable_busy_get(&ctx->queries[i].timer) != 0) {
			timer_not_stopped++;
		}
	}

	zassert_equal(count, 0, "Not all pending queries vere cancelled");
	zassert_equal(timer_not_stopped, 0, "Not all timers vere cancelled");
}

ZTEST(dns_resolve, test_dns_query_ipv4_cancel)
{
	int expected_status = DNS_EAI_CANCELED;
	uint16_t dns_id;
	int ret;

	timeout_query = true;

	ret = dns_get_addr_info(NAME4,
				DNS_QUERY_TYPE_A,
				&dns_id,
				dns_result_cb_timeout,
				INT_TO_POINTER(expected_status),
				DNS_TIMEOUT);
	zassert_equal(ret, 0, "Cannot create IPv4 query");

	ret = dns_cancel_addr_info(dns_id);
	zassert_equal(ret, 0, "Cannot cancel IPv4 query");

	if (k_sem_take(&wait_data, WAIT_TIME)) {
		zassert_true(false, "Timeout while waiting data");
	}

	verify_cancelled();
}

ZTEST(dns_resolve, test_dns_close_cancels_pending_query)
{
	struct dns_resolve_context *ctx = dns_resolve_get_default();
	int expected_status = DNS_EAI_CANCELED;
	int ret;

	k_sem_reset(&wait_data);
	timeout_query = true;

	ret = dns_get_addr_info(NAME4, DNS_QUERY_TYPE_A, NULL, dns_result_cb_timeout,
				INT_TO_POINTER(expected_status), DNS_TIMEOUT);
	zassert_equal(ret, 0, "Cannot create pending IPv4 query");

	k_yield();
	zassert_not_equal(k_work_delayable_busy_get(&ctx->queries[0].timer), 0,
			  "DNS query timer was not armed");

	ret = dns_resolve_close(ctx);
	zassert_equal(ret, 0, "Cannot close DNS resolver context");

	ret = k_sem_take(&wait_data, K_NO_WAIT);
	zassert_equal(ret, 0, "Close did not cancel the pending DNS query");

	verify_cancelled();
	timeout_query = false;

	ret = dns_resolve_init_default(ctx);
	zassert_equal(ret, 0, "Cannot reinitialize DNS resolver context");
	zassert_equal(ctx->state, DNS_RESOLVE_CONTEXT_ACTIVE,
		      "DNS resolver context is not active after reinitialization");

	/* The canceled query's timer must not fire after the context is reused. */
	k_sem_reset(&wait_data);
	k_msleep(DNS_TIMEOUT + THREAD_SLEEP);
	zassert_equal(k_sem_take(&wait_data, K_NO_WAIT), -EBUSY,
		      "Stale DNS query callback after context reinitialization");
	verify_cancelled();
}

struct same_name_lookup {
	int canceled;
	int other;
};

static void same_name_cb(enum dns_resolve_status status,
			 struct dns_addrinfo *info,
			 void *user_data)
{
	struct same_name_lookup *lookup = user_data;

	if (status == DNS_EAI_CANCELED) {
		lookup->canceled++;
	} else {
		lookup->other++;
	}
}

/* Every mDNS query has id 0, so two pending lookups of one name share the id
 * and the name. A caller that cancels its own lookup (as getaddrinfo() does
 * when its wait expires) must not end up cancelling the other one and leave
 * its own live, with its callback data pointing at a frame that is gone.
 */
ZTEST(dns_resolve, test_mdns_cancel_own_lookup_of_same_name)
{
	struct dns_resolve_context *ctx = dns_resolve_get_default();
	struct same_name_lookup unrelated = { 0 };
	struct same_name_lookup lookup_a = { 0 };
	struct same_name_lookup lookup_b = { 0 };
	uint16_t unrelated_id = 0;
	uint16_t id;
	int ret;
	int i;

	Z_TEST_SKIP_IFNDEF(CONFIG_MDNS_RESOLVER);
	if (CONFIG_DNS_NUM_CONCUR_QUERIES < 2) {
		ztest_test_skip();
		return;
	}

	/* The lookups point to this stack frame: check with zexpect, so that a
	 * failed check does not end the test before they are cancelled.
	 */
	timeout_query = true;

	/* Slot 0 is taken by an unrelated query, so lookup A gets slot 1 */
	ret = dns_get_addr_info(NAME4, DNS_QUERY_TYPE_A, &unrelated_id,
				same_name_cb, &unrelated, DNS_TIMEOUT);
	zexpect_equal(ret, 0, "Cannot create the unrelated query");
	zexpect_equal(get_slot_by_id(ctx, unrelated_id), 0,
		      "Unrelated query not in slot 0");

	ret = dns_get_addr_info(NAME_MDNS, DNS_QUERY_TYPE_A, &id, same_name_cb,
				&lookup_a, DNS_TIMEOUT);
	zexpect_equal(ret, 0, "Cannot create lookup A");
	zexpect_equal(id, 0, "mDNS query id is not 0");

	/* Free slot 0 and let lookup B of the same name take it */
	ret = dns_cancel_addr_info_with_name(NAME4, DNS_QUERY_TYPE_A,
					     unrelated_id);
	zexpect_equal(ret, 0, "Cannot cancel the unrelated query");
	zexpect_equal(unrelated.canceled, 1, "Unrelated query not cancelled");

	ret = dns_get_addr_info(NAME_MDNS, DNS_QUERY_TYPE_A, &id, same_name_cb,
				&lookup_b, DNS_TIMEOUT);
	zexpect_equal(ret, 0, "Cannot create lookup B");
	zexpect_equal(ctx->queries[0].user_data, &lookup_b, "B is not in slot 0");
	zexpect_equal(ctx->queries[1].user_data, &lookup_a, "A is not in slot 1");

	/* A gives up, the way getaddrinfo() does it */
	(void)dns_resolve_cancel_with_user_data(ctx, 0, &lookup_a);

	zexpect_equal(lookup_a.canceled, 1, "Lookup A was not cancelled");
	zexpect_equal(lookup_b.canceled, 0, "Lookup B was cancelled by A's cancel");

	for (i = 0; i < CONFIG_DNS_NUM_CONCUR_QUERIES; i++) {
		zexpect_false(ctx->queries[i].cb != NULL &&
			      ctx->queries[i].user_data == &lookup_a,
			      "Slot %d still holds lookup A", i);
	}

	/* Do not leave a query that points to this stack frame */
	(void)dns_resolve_cancel_with_user_data(ctx, unrelated_id, &unrelated);
	(void)dns_resolve_cancel_with_user_data(ctx, 0, &lookup_a);
	(void)dns_resolve_cancel_with_user_data(ctx, 0, &lookup_b);

	timeout_query = false;
	verify_cancelled();
}

ZTEST(dns_resolve, test_dns_query_ipv6_cancel)
{
	int expected_status = DNS_EAI_CANCELED;
	uint16_t dns_id;
	int ret;

	timeout_query = true;

	ret = dns_get_addr_info(NAME6,
				DNS_QUERY_TYPE_AAAA,
				&dns_id,
				dns_result_cb_timeout,
				INT_TO_POINTER(expected_status),
				DNS_TIMEOUT);
	zassert_equal(ret, 0, "Cannot create IPv6 query");

	ret = dns_cancel_addr_info(dns_id);
	zassert_equal(ret, 0, "Cannot cancel IPv6 query");

	if (k_sem_take(&wait_data, WAIT_TIME)) {
		zassert_true(false, "Timeout while waiting data");
	}

	verify_cancelled();
}

ZTEST(dns_resolve, test_dns_query_cancel_with_name_after_cname)
{
	struct dns_resolve_context *ctx = dns_resolve_get_default();
	int expected_status = DNS_EAI_CANCELED;
	uint16_t dns_id;
	int slot;
	int ret;

	timeout_query = true;

	ret = dns_get_addr_info(NAME4,
				DNS_QUERY_TYPE_A,
				&dns_id,
				dns_result_cb_timeout,
				INT_TO_POINTER(expected_status),
				DNS_TIMEOUT);
	zassert_equal(ret, 0, "Cannot create IPv4 query");

	/* Following a CNAME alias re-queries the alias target in the same
	 * slot, which replaces query_hash with the hash of the target name.
	 */
	k_mutex_lock(&ctx->lock, K_FOREVER);
	slot = get_slot_by_id(ctx, dns_id);
	zassert_true(slot >= 0, "Pending query not found");
	ctx->queries[slot].query_hash ^= 0xffff;
	k_mutex_unlock(&ctx->lock);

	/* The caller only knows the name it asked for */
	ret = dns_cancel_addr_info_with_name(NAME4, DNS_QUERY_TYPE_A, dns_id);
	if (ret != 0) {
		/* Free the slot so that the following tests are not affected */
		(void)dns_cancel_addr_info(dns_id);
		k_sem_reset(&wait_data);
	}
	zassert_equal(ret, 0, "Cannot cancel query by name after CNAME");

	if (k_sem_take(&wait_data, K_NO_WAIT)) {
		zassert_true(false, "Callback not called on cancel");
	}

	verify_cancelled();
}

struct expected_status {
	int status1;
	int status2;
	const char *caller;
};

struct observed_status {
	int status;
	int callback_count;
};

void dns_result_cb(enum dns_resolve_status status,
		   struct dns_addrinfo *info,
		   void *user_data)
{
	struct expected_status *expected = user_data;

	if (status != expected->status1 && status != expected->status2) {
		DBG("Result status %d\n", status);
		DBG("Expected status1 %d\n", expected->status1);
		DBG("Expected status2 %d\n", expected->status2);
		DBG("Caller %s\n", expected->caller);

		zassert_true(false, "Invalid status");
	}

	k_sem_give(&wait_data2);
}

static void dns_result_record_cb(enum dns_resolve_status status,
				 struct dns_addrinfo *info,
				 void *user_data)
{
	struct observed_status *observed = user_data;

	ARG_UNUSED(info);

	observed->status = status;
	observed->callback_count++;

	k_sem_give(&wait_data2);
}

static size_t dns_server_addr_len(const struct net_sockaddr *addr)
{
	if (addr->sa_family == NET_AF_INET) {
		return sizeof(struct net_sockaddr_in);
	}

	return sizeof(struct net_sockaddr_in6);
}

static void inject_empty_dns_response(struct dns_resolve_context *ctx,
				      int server_idx, uint16_t dns_id,
				      const char *query,
				      enum dns_query_type query_type)
{
	uint8_t buf[DNS_MSG_HEADER_SIZE + CONFIG_DNS_RESOLVER_MAX_QUERY_LEN +
		    DNS_QTYPE_LEN + DNS_QCLASS_LEN];
	uint8_t qname[CONFIG_DNS_RESOLVER_MAX_QUERY_LEN];
	struct net_buf *dns_data;
	uint16_t len = sizeof(buf);
	uint16_t qname_len;
	int ret;

	ret = dns_msg_pack_qname(&qname_len, qname, sizeof(qname), query);
	zassert_equal(ret, 0, "Cannot pack DNS qname");

	ret = dns_msg_pack_query(buf, &len, sizeof(buf), qname, qname_len,
				 dns_id, (enum dns_rr_type)query_type);
	zassert_equal(ret, 0, "Cannot pack DNS response");

	buf[2] |= 0x80;

	dns_data = net_buf_alloc(&test_dns_response_pool, K_NO_WAIT);
	zassert_not_null(dns_data, "Cannot allocate DNS response buffer");

	net_buf_add_mem(dns_data, buf, len);

	ret = ctx->servers[server_idx].dispatcher.cb(
		&ctx->servers[server_idx].dispatcher,
		ctx->servers[server_idx].sock,
		net_sad(&ctx->servers[server_idx].dns_server_addr),
		dns_server_addr_len(net_sad(&ctx->servers[server_idx].dns_server_addr)),
		dns_data, len);
	zassert_equal(ret, 0, "Cannot inject DNS response");

	net_buf_unref(dns_data);
}

static void inject_refused_dns_response(struct dns_resolve_context *ctx,
					int server_idx, uint16_t dns_id,
					const char *query,
					enum dns_query_type query_type)
{
	uint8_t buf[DNS_MSG_HEADER_SIZE + CONFIG_DNS_RESOLVER_MAX_QUERY_LEN +
		    DNS_QTYPE_LEN + DNS_QCLASS_LEN];
	uint8_t qname[CONFIG_DNS_RESOLVER_MAX_QUERY_LEN];
	struct net_buf *dns_data;
	uint16_t len = sizeof(buf);
	uint16_t qname_len;
	int ret;

	ret = dns_msg_pack_qname(&qname_len, qname, sizeof(qname), query);
	zassert_equal(ret, 0, "Cannot pack DNS qname");

	ret = dns_msg_pack_query(buf, &len, sizeof(buf), qname, qname_len,
				 dns_id, (enum dns_rr_type)query_type);
	zassert_equal(ret, 0, "Cannot pack DNS response");

	buf[2] |= 0x80;
	buf[3] = (buf[3] & 0xf0) | DNS_HEADER_REFUSED;

	dns_data = net_buf_alloc(&test_dns_response_pool, K_NO_WAIT);
	zassert_not_null(dns_data, "Cannot allocate DNS response buffer");

	net_buf_add_mem(dns_data, buf, len);

	ret = ctx->servers[server_idx].dispatcher.cb(
		&ctx->servers[server_idx].dispatcher,
		ctx->servers[server_idx].sock,
		net_sad(&ctx->servers[server_idx].dns_server_addr),
		dns_server_addr_len(net_sad(&ctx->servers[server_idx].dns_server_addr)),
		dns_data, len);
	zassert_true(ret == 0 || ret == DNS_EAI_FAIL,
		     "Unexpected REFUSED response status %d", ret);

	net_buf_unref(dns_data);
}

static void inject_success_dns_response(struct dns_resolve_context *ctx,
					int server_idx, uint16_t dns_id,
					const char *query,
					enum dns_query_type query_type)
{
	uint8_t buf[TEST_DNS_RESPONSE_LEN];
	uint8_t qname[CONFIG_DNS_RESOLVER_MAX_QUERY_LEN];
	static const uint8_t addr4[] = { 192, 0, 2, 123 };
	static const uint8_t addr6[] = {
		0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
		0, 0, 0, 0, 0, 0, 0, 0x7b,
	};
	struct net_buf *dns_data;
	uint16_t len = sizeof(buf);
	uint16_t qname_len;
	int ret;

	ret = dns_msg_pack_qname(&qname_len, qname, sizeof(qname), query);
	zassert_equal(ret, 0, "Cannot pack DNS qname");

	ret = dns_msg_pack_query(buf, &len, sizeof(buf), qname, qname_len,
				 dns_id, (enum dns_rr_type)query_type);
	zassert_equal(ret, 0, "Cannot pack DNS response");

	buf[2] |= 0x80;
	sys_put_be16(1U, &buf[6]);

	buf[len++] = NS_CMPRSFLGS;
	buf[len++] = TEST_DNS_QUERY_POS;
	sys_put_be16((uint16_t)query_type, &buf[len]);
	len += sizeof(uint16_t);
	sys_put_be16(DNS_CLASS_IN, &buf[len]);
	len += sizeof(uint16_t);
	sys_put_be32(60U, &buf[len]);
	len += sizeof(uint32_t);

	if (query_type == DNS_QUERY_TYPE_A) {
		sys_put_be16(sizeof(addr4), &buf[len]);
		len += sizeof(uint16_t);
		memcpy(&buf[len], addr4, sizeof(addr4));
		len += sizeof(addr4);
	} else {
		sys_put_be16(sizeof(addr6), &buf[len]);
		len += sizeof(uint16_t);
		memcpy(&buf[len], addr6, sizeof(addr6));
		len += sizeof(addr6);
	}

	dns_data = net_buf_alloc(&test_dns_response_pool, K_NO_WAIT);
	zassert_not_null(dns_data, "Cannot allocate DNS response buffer");

	net_buf_add_mem(dns_data, buf, len);

	ret = ctx->servers[server_idx].dispatcher.cb(
		&ctx->servers[server_idx].dispatcher,
		ctx->servers[server_idx].sock,
		net_sad(&ctx->servers[server_idx].dns_server_addr),
		dns_server_addr_len(net_sad(&ctx->servers[server_idx].dns_server_addr)),
		dns_data, len);
	zassert_equal(ret, 0, "Cannot inject DNS response");

	net_buf_unref(dns_data);
}

#if defined(CONFIG_DNS_RESOLVER_QUERY_ALL_AVAILABLE_SERVERS)
static int get_active_server_idx(struct dns_resolve_context *ctx, int nth)
{
	int seen = 0;

	ARRAY_FOR_EACH(ctx->servers, i) {
		if (ctx->servers[i].sock < 0) {
			continue;
		}

		if (seen == nth) {
			return i;
		}

		seen++;
	}

	return -1;
}
#endif /* CONFIG_DNS_RESOLVER_QUERY_ALL_AVAILABLE_SERVERS */

static int get_active_unicast_server_idx(struct dns_resolve_context *ctx, int nth)
{
	int seen = 0;

	ARRAY_FOR_EACH(ctx->servers, i) {
		if (ctx->servers[i].sock < 0 ||
		    ctx->servers[i].is_mdns ||
		    ctx->servers[i].is_llmnr) {
			continue;
		}

		if (seen == nth) {
			return i;
		}

		seen++;
	}

	return -1;
}

static int get_active_unicast_server_count(struct dns_resolve_context *ctx)
{
	int count = 0;

	ARRAY_FOR_EACH(ctx->servers, i) {
		if (ctx->servers[i].sock >= 0 &&
		    !ctx->servers[i].is_mdns &&
		    !ctx->servers[i].is_llmnr) {
			count++;
		}
	}

	return count;
}

#if defined(CONFIG_DNS_RESOLVER_QUERY_ALL_AVAILABLE_SERVERS)
static void wait_for_callbacks(int expected_count)
{
	for (int i = 0; i < expected_count; i++) {
		if (k_sem_take(&wait_data2, WAIT_TIME)) {
			zassert_true(false, "Timeout waiting for callback %d", i + 1);
		}
	}
}
#endif /* CONFIG_DNS_RESOLVER_QUERY_ALL_AVAILABLE_SERVERS */

static void wait_for_send_count(uint8_t expected_count)
{
	int64_t end = k_uptime_get() + DNS_TIMEOUT + 300;

	while (send_count < expected_count && k_uptime_get() < end) {
		k_msleep(THREAD_SLEEP);
	}

	zassert_equal(send_count, expected_count,
		      "Expected %u sends, got %u", expected_count, send_count);
}

ZTEST(dns_resolve, test_dns_query_ipv4)
{
	struct expected_status status = {
		.status1 = DNS_EAI_INPROGRESS,
		.status2 = DNS_EAI_ALLDONE,
		.caller = __func__,
	};
	int ret;

	timeout_query = false;

	ret = dns_get_addr_info(NAME4,
				DNS_QUERY_TYPE_A,
				&current_dns_id,
				dns_result_cb,
				&status,
				DNS_TIMEOUT);
	zassert_equal(ret, 0, "Cannot create IPv4 query");

	DBG("Query id %u\n", current_dns_id);

	/* Let the network stack to proceed */
	k_msleep(THREAD_SLEEP);

	if (k_sem_take(&wait_data2, WAIT_TIME)) {
		zassert_true(false, "Timeout while waiting data");
	}
}

/* RFC 5452 9.2: an off path attacker forging an answer has to guess the
 * identifier and the source port together. A port that never moves is learned
 * from any single query, leaving only the identifier to guess.
 */
ZTEST(dns_resolve, test_dns_query_source_port_varies)
{
	struct observed_status observed;
	int ret;

	Z_TEST_SKIP_IFNDEF(CONFIG_DNS_RESOLVER_RANDOMIZE_SOURCE_PORT);

	timeout_query = false;
	query_src_port = 0U;
	last_query_src_port = 0U;

	/* The port is only renewed for a server with nothing outstanding, so
	 * each lookup has to be seen through to the end before the next.
	 */
	for (int i = 0; i < 2; i++) {
		observed = (struct observed_status){ 0 };

		ret = dns_get_addr_info(NAME4, DNS_QUERY_TYPE_A, &current_dns_id,
					dns_result_record_cb, &observed, DNS_TIMEOUT);
		zassert_equal(ret, 0, "Cannot create IPv4 query");

		k_msleep(THREAD_SLEEP);

		while (observed.status != DNS_EAI_ALLDONE) {
			if (k_sem_take(&wait_data2, WAIT_TIME)) {
				zassert_true(false, "Timeout while waiting data");
			}
		}

		if (i == 0) {
			zassert_not_equal(query_src_port, 0U, "No query was seen");
		}
	}

	zassert_not_equal(query_src_port, last_query_src_port,
			  "Both queries left from port %u; an observer learns it "
			  "from the first and need only guess the identifier",
			  query_src_port);
}

/* A CNAME answer makes the resolver query again for the alias, from inside
 * the dispatch of the server that sent the answer. That re-query must not
 * renew the server's source port: doing so re-registers the dispatcher whose
 * dispatch is running and re-initializes the lock it holds.
 */
ZTEST(dns_resolve, test_dns_cname_requery_keeps_source_port)
{
	uint16_t dns_id = 0U;
	int ret;

	Z_TEST_SKIP_IFNDEF(CONFIG_DNS_RESOLVER_RANDOMIZE_SOURCE_PORT);
	Z_TEST_SKIP_IFDEF(CONFIG_DNS_RESOLVER_QUERY_ALL_AVAILABLE_SERVERS);

	timeout_query = false;
	test_failed = false;
	cname_queries = 0;
	cname_ports[0] = 0U;
	cname_ports[1] = 0U;
	k_sem_reset(&cname_sem);
	cname_test = true;

	ret = dns_get_addr_info(NAME4, DNS_QUERY_TYPE_A, &dns_id, dns_result_cb_dummy, NULL,
				DNS_TIMEOUT);
	zassert_equal(ret, 0, "Cannot create IPv4 query");

	zassert_ok(k_sem_take(&cname_sem, WAIT_TIME), "the query was not sent");
	ret = k_sem_take(&cname_sem, WAIT_TIME);

	cname_test = false;
	(void)dns_cancel_addr_info(dns_id);

	zassert_false(test_failed, "could not deliver the CNAME answer");
	zassert_ok(ret, "the CNAME answer did not cause a re-query");
	zassert_equal(cname_ports[1], cname_ports[0],
		      "the CNAME re-query left from port %u instead of %u, so the server's "
		      "dispatcher was re-registered inside its own dispatch",
		      cname_ports[1], cname_ports[0]);
}

ZTEST(dns_resolve, test_dns_query_ipv4_timeout_fallback)
{
	struct expected_status status = {
		.status1 = DNS_EAI_INPROGRESS,
		.status2 = DNS_EAI_ALLDONE,
		.caller = __func__,
	};
	int ret;

	Z_TEST_SKIP_IFDEF(CONFIG_DNS_RESOLVER_QUERY_ALL_AVAILABLE_SERVERS);

	k_sem_reset(&wait_data2);

	timeout_query = false;
	send_count = 0U;
	success_send_count = 2U;

	ret = dns_get_addr_info(NAME4,
				DNS_QUERY_TYPE_A,
				&current_dns_id,
				dns_result_cb,
				&status,
				DNS_TIMEOUT);
	zassert_equal(ret, 0, "Cannot create IPv4 fallback query");

	if (k_sem_take(&wait_data2, WAIT_TIME)) {
		zassert_true(false, "Timeout while waiting fallback response");
	}

	zassert_equal(send_count, 2U, "Expected query fallback to second server");

	success_send_count = 0U;

	verify_cancelled();
}

ZTEST(dns_resolve, test_dns_query_ipv4_timeout_fallback_accepts_late_reply)
{
	struct expected_status status = {
		.status1 = DNS_EAI_INPROGRESS,
		.status2 = DNS_EAI_ALLDONE,
		.caller = __func__,
	};
	struct dns_resolve_context *ctx = dns_resolve_get_default();
	int first_server;
	int ret;

	Z_TEST_SKIP_IFDEF(CONFIG_DNS_RESOLVER_QUERY_ALL_AVAILABLE_SERVERS);

	first_server = get_active_unicast_server_idx(ctx, 0);

	zassert_true(first_server >= 0, "Need first active DNS server");
	zassert_true(get_active_unicast_server_idx(ctx, 1) >= 0,
		     "Need second active DNS server");

	k_sem_reset(&wait_data2);

	timeout_query = false;
	send_count = 0U;
	success_send_count = 0U;
	auto_response = false;

	ret = dns_get_addr_info(NAME4,
				DNS_QUERY_TYPE_A,
				&current_dns_id,
				dns_result_cb,
				&status,
				DNS_TIMEOUT);
	zassert_equal(ret, 0, "Cannot create IPv4 timeout fallback query");

	wait_for_send_count(1U);

	wait_for_send_count(2U);

	inject_success_dns_response(ctx, first_server, current_dns_id,
				     NAME4, DNS_QUERY_TYPE_A);

	if (k_sem_take(&wait_data2, WAIT_TIME)) {
		zassert_true(false, "Timeout while waiting late fallback response");
	}

	zassert_equal(send_count, 2U, "Late reply should finish after fallback send");

	auto_response = true;

	verify_cancelled();
}

ZTEST(dns_resolve, test_dns_query_ipv4_drops_reply_from_unqueried_server)
{
	struct expected_status status = {
		.status1 = DNS_EAI_INPROGRESS,
		.status2 = DNS_EAI_ALLDONE,
		.caller = __func__,
	};
	struct dns_resolve_context *ctx = dns_resolve_get_default();
	int first_server, second_server;
	int ret;

	Z_TEST_SKIP_IFDEF(CONFIG_DNS_RESOLVER_QUERY_ALL_AVAILABLE_SERVERS);

	first_server = get_active_unicast_server_idx(ctx, 0);
	second_server = get_active_unicast_server_idx(ctx, 1);

	zassert_true(first_server >= 0, "Need first active DNS server");
	zassert_true(second_server >= 0, "Need second active DNS server");

	k_sem_reset(&wait_data2);

	timeout_query = false;
	send_count = 0U;
	success_send_count = 0U;
	auto_response = false;

	ret = dns_get_addr_info(NAME4,
				DNS_QUERY_TYPE_A,
				&current_dns_id,
				dns_result_cb,
				&status,
				DNS_TIMEOUT);
	zassert_equal(ret, 0, "Cannot create IPv4 query");

	/* In sequential mode only the first server has been queried so far. */
	wait_for_send_count(1U);

	/* A valid-looking reply that arrives on the socket of a server we have
	 * not queried for this slot must be ignored. Otherwise any open server
	 * socket could be used to inject a forged reply that merely matches the
	 * DNS id and query hash.
	 */
	inject_success_dns_response(ctx, second_server, current_dns_id,
				    NAME4, DNS_QUERY_TYPE_A);

	zassert_not_equal(k_sem_take(&wait_data2, K_MSEC(THREAD_SLEEP)), 0,
			  "Reply from an unqueried server must be dropped");

	/* The query must still be pending and a reply from the queried server
	 * is still accepted normally.
	 */
	inject_success_dns_response(ctx, first_server, current_dns_id,
				    NAME4, DNS_QUERY_TYPE_A);

	if (k_sem_take(&wait_data2, WAIT_TIME)) {
		zassert_true(false, "Timeout while waiting for queried-server reply");
	}

	zassert_equal(send_count, 1U, "Dropped reply must not trigger fallback");

	auto_response = true;

	verify_cancelled();
}

ZTEST(dns_resolve, test_dns_query_ipv4_nodata_fallback)
{
	struct expected_status status = {
		.status1 = DNS_EAI_INPROGRESS,
		.status2 = DNS_EAI_ALLDONE,
		.caller = __func__,
	};
	struct dns_resolve_context *ctx = dns_resolve_get_default();
	int ret;

	Z_TEST_SKIP_IFDEF(CONFIG_DNS_RESOLVER_QUERY_ALL_AVAILABLE_SERVERS);

	k_sem_reset(&wait_data2);

	timeout_query = false;
	send_count = 0U;
	success_send_count = 2U;

	ret = dns_get_addr_info(NAME4,
				DNS_QUERY_TYPE_A,
				&current_dns_id,
				dns_result_cb,
				&status,
				DNS_TIMEOUT);
	zassert_equal(ret, 0, "Cannot create IPv4 fallback query");

	wait_for_send_count(1U);
	zassert_true(ctx->servers[0].sock >= 0, "First DNS server socket is invalid");

	inject_empty_dns_response(ctx, 0, current_dns_id, NAME4, DNS_QUERY_TYPE_A);

	if (k_sem_take(&wait_data2, WAIT_TIME)) {
		zassert_unreachable("Timeout while waiting fallback response");
	}

	zassert_equal(send_count, 2U, "Expected empty reply to trigger fallback");

	success_send_count = 0U;

	verify_cancelled();
}

#if defined(CONFIG_DNS_RESOLVER_PACKET_FORWARDING)
#define TEST_QTYPE_MX ((enum dns_query_type)15)

static int fw_count;

static void dns_fw_cb(struct net_buf *dns_data, size_t buf_len, void *user_data)
{
	ARG_UNUSED(dns_data);
	ARG_UNUSED(buf_len);
	ARG_UNUSED(user_data);

	fw_count++;
}

static void check_forwarded_only_query(struct dns_resolve_context *ctx, int server,
				       bool with_answer)
{
	struct observed_status observed = { 0 };
	int ret;

	fw_count = 0;
	send_count = 0U;
	k_sem_reset(&wait_data2);

	ret = dns_resolve_name(ctx, NAME4, TEST_QTYPE_MX, &current_dns_id,
			       dns_result_record_cb, &observed, DNS_TIMEOUT);
	zassert_equal(ret, 0, "MX query rejected with a forwarding callback (%d)", ret);

	k_yield();
	zassert_equal(send_count, 1U, "Expected a query to the first server only");

	/* The resolver cannot parse the answer to this type: the forwarded
	 * reply ends the query, with an answer record or without (NXDOMAIN).
	 */
	if (with_answer) {
		inject_success_dns_response(ctx, server, current_dns_id, NAME4,
					    TEST_QTYPE_MX);
	} else {
		inject_empty_dns_response(ctx, server, current_dns_id, NAME4,
					  TEST_QTYPE_MX);
	}

	zassert_equal(fw_count, 1, "Reply not forwarded (%d)", fw_count);
	zassert_equal(observed.callback_count, 1, "Expected one final status, got %d",
		      observed.callback_count);
	zassert_equal(observed.status, DNS_EAI_ALLDONE, "Unexpected final status %d",
		      observed.status);

	/* The other server is not asked */
	k_msleep(100);
	zassert_equal(send_count, 1U, "Query sent to another server (%u)", send_count);
	zassert_equal(fw_count, 1, "Unexpected forwarded reply after the end");

	verify_cancelled();
}
#endif /* CONFIG_DNS_RESOLVER_PACKET_FORWARDING */

ZTEST(dns_resolve, test_dns_query_forwarded_any_type)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_DNS_RESOLVER_PACKET_FORWARDING);
	Z_TEST_SKIP_IFDEF(CONFIG_DNS_RESOLVER_QUERY_ALL_AVAILABLE_SERVERS);

#if defined(CONFIG_DNS_RESOLVER_PACKET_FORWARDING)
	struct dns_resolve_context *ctx = dns_resolve_get_default();
	struct observed_status observed = { 0 };
	int first_server;
	int ret;

	first_server = get_active_unicast_server_idx(ctx, 0);
	zassert_true(first_server >= 0, "Need first active DNS server");
	zassert_true(get_active_unicast_server_idx(ctx, 1) >= 0,
		     "Need second active DNS server");

	/* Without a forwarding callback, a type the resolver cannot parse is rejected */
	ret = dns_resolve_name(ctx, NAME4, TEST_QTYPE_MX, &current_dns_id,
			       dns_result_record_cb, &observed, DNS_TIMEOUT);
	zassert_equal(ret, -EINVAL, "MX query accepted without forwarding callback (%d)", ret);

	dns_resolve_enable_packet_forwarding(ctx, dns_fw_cb);
	timeout_query = false;
	auto_response = false;

	check_forwarded_only_query(ctx, first_server, true);
	check_forwarded_only_query(ctx, first_server, false);

	dns_resolve_enable_packet_forwarding(ctx, NULL);
	auto_response = true;
#endif /* CONFIG_DNS_RESOLVER_PACKET_FORWARDING */
}

ZTEST(dns_resolve, test_dns_query_ipv4_timeout_all_servers)
{
	struct dns_resolve_context *ctx = dns_resolve_get_default();
	int expected_status = DNS_EAI_CANCELED;
	int active_servers;
	int ret;

	Z_TEST_SKIP_IFDEF(CONFIG_DNS_RESOLVER_QUERY_ALL_AVAILABLE_SERVERS);

	k_sem_reset(&wait_data);

	active_servers = get_active_unicast_server_count(ctx);
	zassert_true(active_servers >= 2, "Need at least two active DNS servers");

	timeout_query = true;
	send_count = 0U;

	ret = dns_get_addr_info(NAME4,
				DNS_QUERY_TYPE_A,
				NULL,
				dns_result_cb_timeout,
				INT_TO_POINTER(expected_status),
				DNS_TIMEOUT);
	zassert_equal(ret, 0, "Cannot create IPv4 timeout query");

	if (k_sem_take(&wait_data, WAIT_TIME)) {
		zassert_true(false, "Timeout while waiting all-server timeout");
	}

	zassert_true(send_count >= active_servers,
		     "Expected timeout fallback to try at least %d servers, got %u",
		     active_servers, send_count);

	timeout_query = false;

}

ZTEST(dns_resolve, test_dns_query_ipv4_all_servers_refused)
{
	struct observed_status observed = {
		.status = INT32_MIN,
		.callback_count = 0,
	};
	struct dns_resolve_context *ctx = dns_resolve_get_default();
	int active_servers;
	int ret;

	Z_TEST_SKIP_IFDEF(CONFIG_DNS_RESOLVER_QUERY_ALL_AVAILABLE_SERVERS);

	k_sem_reset(&wait_data2);

	active_servers = get_active_unicast_server_count(ctx);
	zassert_true(active_servers >= 2, "Need at least two active DNS servers");

	timeout_query = false;
	send_count = 0U;
	success_send_count = 0U;
	auto_response = false;

	ret = dns_get_addr_info(NAME4,
				DNS_QUERY_TYPE_A,
				&current_dns_id,
				dns_result_record_cb,
				&observed,
				DNS_TIMEOUT);
	zassert_equal(ret, 0, "Cannot create IPv4 refusal query");

	wait_for_send_count(1U);

	for (int nth = 0; nth < active_servers; nth++) {
		int server_idx = get_active_unicast_server_idx(ctx, nth);

		zassert_true(server_idx >= 0, "Cannot find active DNS server %d", nth);

		inject_refused_dns_response(ctx, server_idx, current_dns_id,
					    NAME4, DNS_QUERY_TYPE_A);

		if (nth < active_servers - 1) {
			wait_for_send_count(nth + 2);
		}
	}

	if (k_sem_take(&wait_data2, WAIT_TIME)) {
		zassert_true(false, "Timeout while waiting refusal failure");
	}

	auto_response = true;

	zassert_equal(observed.callback_count, 1,
		      "Expected one terminal refusal callback, got %d",
		      observed.callback_count);
	zassert_equal(observed.status, DNS_EAI_FAIL,
		      "Expected all-server refusal to fail, got %d",
		      observed.status);
	zassert_true(send_count >= active_servers,
		     "Expected refusal fallback to try at least %d servers, got %u",
		     active_servers, send_count);
}

ZTEST(dns_resolve, test_dns_query_ipv6)
{
	struct expected_status status = {
		.status1 = DNS_EAI_INPROGRESS,
		.status2 = DNS_EAI_ALLDONE,
		.caller = __func__,
	};
	int ret;

	timeout_query = false;

	ret = dns_get_addr_info(NAME6,
				DNS_QUERY_TYPE_AAAA,
				&current_dns_id,
				dns_result_cb,
				&status,
				DNS_TIMEOUT);
	zassert_equal(ret, 0, "Cannot create IPv6 query");

	DBG("Query id %u\n", current_dns_id);

	k_yield(); /* mandatory so that net_if send func gets to run */

	if (k_sem_take(&wait_data2, WAIT_TIME)) {
		zassert_true(false, "Timeout while waiting data");
	}
}

struct expected_addr_status {
	struct net_sockaddr addr;
	int status1;
	int status2;
	const char *caller;
};

void dns_result_numeric_cb(enum dns_resolve_status status,
			   struct dns_addrinfo *info,
			   void *user_data)
{
	struct expected_addr_status *expected = user_data;

	if (status != expected->status1 && status != expected->status2) {
		DBG("Result status %d\n", status);
		DBG("Expected status1 %d\n", expected->status1);
		DBG("Expected status2 %d\n", expected->status2);
		DBG("Caller %s\n", expected->caller);

		zassert_true(false, "Invalid status");
	}

	if (info && info->ai_family == NET_AF_INET) {
#if defined(CONFIG_NET_IPV4)
		if (net_ipv4_addr_cmp(&net_sin(net_sad(&info->ai_addr_storage))->sin_addr,
				      &my_addr2) != true) {
			zassert_true(false, "IPv4 address does not match");
		}
#endif
	}

	if (info && info->ai_family == NET_AF_INET6) {
#if defined(CONFIG_NET_IPV6)
		if (net_ipv6_addr_cmp(&net_sin6(net_sad(&info->ai_addr_storage))->sin6_addr,
				      &my_addr3) != true) {
			zassert_true(false, "IPv6 address does not match");
		}
#endif
	}

	k_sem_give(&wait_data2);
}

ZTEST(dns_resolve, test_dns_query_ipv4_numeric)
{
	struct expected_addr_status status = {
		.status1 = DNS_EAI_INPROGRESS,
		.status2 = DNS_EAI_ALLDONE,
		.caller = __func__,
	};
	int ret;

	timeout_query = false;

	ret = dns_get_addr_info(NAME_IPV4,
				DNS_QUERY_TYPE_A,
				&current_dns_id,
				dns_result_numeric_cb,
				&status,
				DNS_TIMEOUT);
	zassert_equal(ret, 0, "Cannot create IPv4 numeric query");

	DBG("Query id %u\n", current_dns_id);

	k_yield(); /* mandatory so that net_if send func gets to run */

	if (k_sem_take(&wait_data2, WAIT_TIME)) {
		zassert_true(false, "Timeout while waiting data");
	}
}

ZTEST(dns_resolve, test_dns_query_ipv6_numeric)
{
	struct expected_addr_status status = {
		.status1 = DNS_EAI_INPROGRESS,
		.status2 = DNS_EAI_ALLDONE,
		.caller = __func__,
	};
	int ret;

	timeout_query = false;

	ret = dns_get_addr_info(NAME_IPV6,
				DNS_QUERY_TYPE_AAAA,
				&current_dns_id,
				dns_result_numeric_cb,
				&status,
				DNS_TIMEOUT);
	zassert_equal(ret, 0, "Cannot create IPv6 query");

	DBG("Query id %u\n", current_dns_id);

	k_yield(); /* mandatory so that net_if send func gets to run */

	if (k_sem_take(&wait_data2, WAIT_TIME)) {
		zassert_true(false, "Timeout while waiting data");
	}
}

#define MDNS_IPV4_ADDR "224.0.0.251:5353"
#define MDNS_IPV6_ADDR "[ff02::fb]:5353"

ZTEST(dns_resolve, test_mdns_ipv4_igmp_group)
{
	struct net_if_mcast_addr *maddr;
	struct net_sockaddr_in addr4;
	bool st;

	/* Skip this test if mDNS responder is enabled because it will join
	 * multicast group automatically.
	 */
	Z_TEST_SKIP_IFDEF(CONFIG_MDNS_RESPONDER);
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_IPV4);
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_IPV4_IGMP);

	st = net_ipaddr_parse(MDNS_IPV4_ADDR, sizeof(MDNS_IPV4_ADDR) - 1,
			      (struct net_sockaddr *)&addr4);
	zassert_true(st, "Cannot parse IPv4 address");

	maddr = net_if_ipv4_maddr_lookup(&addr4.sin_addr, NULL);
	zassert_not_null(maddr, "IPv4 mDNS address not found");

	st = net_if_ipv4_maddr_is_joined(maddr);
	zassert_true(st, "IPv4 mDNS group not joined");
}

ZTEST(dns_resolve, test_mdns_ipv6_mld_group)
{
	struct net_if_mcast_addr *maddr;
	struct net_sockaddr_in6 addr6;
	bool st;

	/* Skip this test if mDNS responder is enabled because it will join
	 * multicast group automatically.
	 */
	Z_TEST_SKIP_IFDEF(CONFIG_MDNS_RESPONDER);
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_IPV6);
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_IPV6_MLD);

	st = net_ipaddr_parse(MDNS_IPV6_ADDR, sizeof(MDNS_IPV6_ADDR) - 1,
			      (struct net_sockaddr *)&addr6);
	zassert_true(st, "Cannot parse IPv6 address");

	maddr = net_if_ipv6_maddr_lookup(&addr6.sin6_addr, NULL);
	zassert_not_null(maddr, "IPv6 mDNS address not found");

	st = net_if_ipv6_maddr_is_joined(maddr);
	zassert_true(st, "IPv6 mDNS group not joined");
}

/* Regression test for the resolver-only case: after the interface goes fully
 * down and comes back up (as the connection manager does when e.g. an
 * Ethernet cable is removed and reattached), the resolver must still be a
 * member of the mDNS multicast groups, otherwise multicast responses are
 * dropped at the IP input and name resolution stops working.
 */
ZTEST(dns_resolve, test_mdns_group_recovery_after_iface_down_up)
{
	struct net_if_mcast_addr *maddr;

	Z_TEST_SKIP_IFDEF(CONFIG_MDNS_RESPONDER);

	/* Baseline: the resolver has joined the mDNS group(s). */
	if (IS_ENABLED(CONFIG_NET_IPV4) && IS_ENABLED(CONFIG_NET_IPV4_IGMP)) {
		struct net_sockaddr_in addr4;

		zassert_true(net_ipaddr_parse(MDNS_IPV4_ADDR, sizeof(MDNS_IPV4_ADDR) - 1,
					      (struct net_sockaddr *)&addr4),
			     "Cannot parse IPv4 address");

		maddr = net_if_ipv4_maddr_lookup(&addr4.sin_addr, NULL);
		zassert_true(maddr != NULL && net_if_ipv4_maddr_is_joined(maddr),
			     "IPv4 mDNS group not joined before the link went down");
	}

	if (IS_ENABLED(CONFIG_NET_IPV6) && IS_ENABLED(CONFIG_NET_IPV6_MLD)) {
		struct net_sockaddr_in6 addr6;

		zassert_true(net_ipaddr_parse(MDNS_IPV6_ADDR, sizeof(MDNS_IPV6_ADDR) - 1,
					      (struct net_sockaddr *)&addr6),
			     "Cannot parse IPv6 address");

		maddr = net_if_ipv6_maddr_lookup(&addr6.sin6_addr, NULL);
		zassert_true(maddr != NULL && net_if_ipv6_maddr_is_joined(maddr),
			     "IPv6 mDNS group not joined before the link went down");
	}

	/* Simulate the Ethernet cable being removed and reattached. */
	(void)net_if_down(iface1);
	(void)net_if_up(iface1);

	k_sleep(K_MSEC(100));

	/* After recovery the resolver must still be a member of the groups. */
	if (IS_ENABLED(CONFIG_NET_IPV4) && IS_ENABLED(CONFIG_NET_IPV4_IGMP)) {
		struct net_sockaddr_in addr4;

		(void)net_ipaddr_parse(MDNS_IPV4_ADDR, sizeof(MDNS_IPV4_ADDR) - 1,
				       (struct net_sockaddr *)&addr4);

		maddr = net_if_ipv4_maddr_lookup(&addr4.sin_addr, NULL);
		zassert_true(maddr != NULL && net_if_ipv4_maddr_is_joined(maddr),
			     "IPv4 mDNS group not rejoined after the interface came back up");
	}

	if (IS_ENABLED(CONFIG_NET_IPV6) && IS_ENABLED(CONFIG_NET_IPV6_MLD)) {
		struct net_sockaddr_in6 addr6;

		(void)net_ipaddr_parse(MDNS_IPV6_ADDR, sizeof(MDNS_IPV6_ADDR) - 1,
				       (struct net_sockaddr *)&addr6);

		maddr = net_if_ipv6_maddr_lookup(&addr6.sin6_addr, NULL);
		zassert_true(maddr != NULL && net_if_ipv6_maddr_is_joined(maddr),
			     "IPv6 mDNS group not rejoined after the interface came back up");
	}
}

#define MAX_HOSTNAME_LEN 64

ZTEST(dns_resolve, test_dns_hostname_resolve_ipv4)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_HOSTNAME_ENABLE);
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_IPV4);

	struct zsock_addrinfo hints = { 0 };
	struct zsock_addrinfo *addrinfos;
	char hostname[MAX_HOSTNAME_LEN + 1] = { 0 };
	int ret;

	hints.ai_family = NET_AF_INET;
	strncpy(hostname, net_hostname_get(), sizeof(hostname) - 1);

	ret = zsock_getaddrinfo(hostname, NULL, &hints, &addrinfos);
	zassert_equal(ret, 0, "getaddrinfo failed with %d (%s)",
		      ret, zsock_gai_strerror(ret));

	DBG("Query %s -> address  %s\n", hostname,
	    net_sprint_ipv4_addr(&net_sin(addrinfos[0].ai_addr)->sin_addr));
	zsock_freeaddrinfo(addrinfos);

	hostname[strlen(hostname) - 1] = '\0';
	ret = zsock_getaddrinfo(hostname, NULL, &hints, &addrinfos);
	zassert_not_equal(ret, 0, "getaddrinfo succeed but should have failed");
}

ZTEST(dns_resolve, test_dns_hostname_resolve_ipv6)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_HOSTNAME_ENABLE);
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_IPV6);

	struct zsock_addrinfo hints = { 0 };
	struct zsock_addrinfo *addrinfos;
	char hostname[MAX_HOSTNAME_LEN + 1] = { 0 };
	int ret;

	hints.ai_family = NET_AF_INET6;
	strncpy(hostname, net_hostname_get(), sizeof(hostname) - 1);

	ret = zsock_getaddrinfo(hostname, NULL, &hints, &addrinfos);
	zassert_equal(ret, 0, "getaddrinfo failed with %d (%s)",
		      ret, zsock_gai_strerror(ret));

	DBG("Query %s -> address  %s\n", hostname,
	    net_sprint_ipv6_addr(&net_sin6(addrinfos[0].ai_addr)->sin6_addr));
	zsock_freeaddrinfo(addrinfos);

	hostname[strlen(hostname) - 1] = '\0';
	ret = zsock_getaddrinfo(hostname, NULL, &hints, &addrinfos);
	zassert_not_equal(ret, 0, "getaddrinfo succeed but should have failed");
}

ZTEST(dns_resolve, test_dns_localhost_resolve_ipv4)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_IPV4);

	struct net_in_addr addr = NET_INADDR_LOOPBACK_INIT;
	struct zsock_addrinfo hints = { 0 };
	struct zsock_addrinfo *addrinfos;
	const char *hostname = "localhost";
	int ret;

	hints.ai_family = NET_AF_INET;

	ret = zsock_getaddrinfo(hostname, NULL, &hints, &addrinfos);
	zassert_equal(ret, 0, "getaddrinfo failed with %d (%s)",
		      ret, zsock_gai_strerror(ret));

	zassert_equal(memcmp(&net_sin(addrinfos[0].ai_addr)->sin_addr,
			     &addr, sizeof(struct net_in_addr)),
		      0, "not loopback address");
	zsock_freeaddrinfo(addrinfos);
}

ZTEST(dns_resolve, test_dns_localhost_resolve_ipv6)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_IPV6);

	struct net_in6_addr addr = NET_IN6ADDR_LOOPBACK_INIT;
	struct zsock_addrinfo hints = { 0 };
	struct zsock_addrinfo *addrinfos;
	const char *hostname = "localhost";
	int ret;

	hints.ai_family = NET_AF_INET6;

	ret = zsock_getaddrinfo(hostname, NULL, &hints, &addrinfos);
	zassert_equal(ret, 0, "getaddrinfo failed with %d (%s)",
		      ret, zsock_gai_strerror(ret));

	zassert_equal(memcmp(&net_sin6(addrinfos[0].ai_addr)->sin6_addr,
			     &addr, sizeof(struct net_in6_addr)),
		      0, "not loopback address");
	zsock_freeaddrinfo(addrinfos);
}

ZTEST(dns_resolve, test_dns_unpack_name)
{
	/* NULL string terminator serves a role of a final zero-length label */
	static const uint8_t *test_records[] = {
		/* example.com */
		"\007example\003com",
		/* www.zephyrproject.org */
		"\003www\015zephyrproject\003org",
		/* These records should barely fit (fills up the buffer size limit). */
		"\077very_long_record_that_has_a_length_of_63_bytes_xxxxxxxxxxxxxxxx"
		"\077very_long_record_that_has_a_length_of_63_bytes_xxxxxxxxxxxxxxxx"
		"\077very_long_record_that_has_a_length_of_63_bytes_xxxxxxxxxxxxxxxx"
		"\076very_long_record_that_has_a_length_of_62_bytes_xxxxxxxxxxxxxxx",
	};
	static const uint8_t *expected_names[] = {
		"example.com",
		"www.zephyrproject.org",
		"very_long_record_that_has_a_length_of_63_bytes_xxxxxxxxxxxxxxxx."
		"very_long_record_that_has_a_length_of_63_bytes_xxxxxxxxxxxxxxxx."
		"very_long_record_that_has_a_length_of_63_bytes_xxxxxxxxxxxxxxxx."
		"very_long_record_that_has_a_length_of_62_bytes_xxxxxxxxxxxxxxx",

	};
	struct net_buf *result;
	int ret;

	zassert_equal(CONFIG_DNS_RESOLVER_MAX_QUERY_LEN, 255, "Invalid test configuration");

	for (int i = 0; i < ARRAY_SIZE(test_records); i++) {
		const uint8_t *end_of_label = NULL;

		result = net_buf_alloc(&test_dns_qname_pool, K_NO_WAIT);
		zassert_not_null(result, "Failed to allocate buffer");

		/* +1 to include NULL as terminating label */
		ret = dns_unpack_name(test_records[i], strlen(test_records[i]) + 1,
				      test_records[i], result, &end_of_label);
		zassert_equal(ret, strlen(expected_names[i]),
			      "Error parsing records (%d)", ret);
		zassert_str_equal(expected_names[i], result->data,
				  "Parsed wrong name (%s)", result->data);
		zassert_equal_ptr(test_records[i] + strlen(test_records[i]) + 1,
				  end_of_label, "Wrong end of label");

		net_buf_unref(result);
	}
}

ZTEST(dns_resolve, test_dns_unpack_name_with_pointer)
{
	static const uint8_t test_records[] = {
		/* www.example.com followed by ftp.example.com with pointer */
		"\003www\007example\003com\000\003ftp\300\004" /* Last two bytes are pointer */
	};
	static const uint8_t *expected_names[] = {
		"www.example.com",
		"ftp.example.com",
	};
	const size_t offset_2nd_rec = 17;
	const uint8_t *end_of_label = NULL;
	struct net_buf *result;
	int ret;

	/* First name */
	result = net_buf_alloc(&test_dns_qname_pool, K_NO_WAIT);
	zassert_not_null(result, "Failed to allocate buffer");

	ret = dns_unpack_name(test_records, sizeof(test_records),
			      test_records, result, &end_of_label);
	zassert_equal(ret, strlen(expected_names[0]),
		      "Error parsing records (%d)", ret);
	zassert_str_equal(expected_names[0], result->data,
			  "Parsed wrong name (%s)", result->data);
	zassert_equal_ptr(test_records + offset_2nd_rec, end_of_label,
			  "Wrong end of label");

	net_buf_unref(result);

	/* Second name with a pointer within */
	end_of_label = NULL;

	result = net_buf_alloc(&test_dns_qname_pool, K_NO_WAIT);
	zassert_not_null(result, "Failed to allocate buffer");

	ret = dns_unpack_name(test_records, sizeof(test_records),
			      test_records + offset_2nd_rec, result, &end_of_label);
	zassert_equal(ret, strlen(expected_names[1]),
		      "Error parsing records (%d)", ret);
	zassert_str_equal(expected_names[1], result->data,
			  "Parsed wrong name (%s)", result->data);
	/* -1 as end_of_label should point to the null terminator in the buffer */
	zassert_equal_ptr(test_records + sizeof(test_records) - 1, end_of_label,
			  "Wrong end of label");

	net_buf_unref(result);
}

ZTEST(dns_resolve, test_dns_unpack_name_with_nested_pointer)
{
	static const uint8_t test_records[] = {
		/* www.example.com */
		"\003www\007example\003com\000"
		/* ftp.xyz.com, using pointer for .com */
		"\003ftp\003xyz\300\014"
		/* ssh.xyz.com, using pointer for xyz.com, which is nested */
		"\003ssh\300\025"
	};
	static const uint8_t *expected_names[] = {
		"www.example.com",
		"ftp.xyz.com",
		"ssh.xyz.com"
	};
	const size_t offset_2nd_rec = 17;
	const size_t offset_3rd_rec = 27;
	const uint8_t *end_of_label = NULL;
	struct net_buf *result;
	int ret;

	/* First name */
	result = net_buf_alloc(&test_dns_qname_pool, K_NO_WAIT);
	zassert_not_null(result, "Failed to allocate buffer");

	ret = dns_unpack_name(test_records, sizeof(test_records),
			      test_records, result, &end_of_label);
	zassert_equal(ret, strlen(expected_names[0]),
		      "Error parsing records (%d)", ret);
	zassert_str_equal(expected_names[0], result->data,
			  "Parsed wrong name (%s)", result->data);
	zassert_equal_ptr(test_records + offset_2nd_rec, end_of_label,
			  "Wrong end of label");

	net_buf_unref(result);

	/* Second name with a pointer within */
	end_of_label = NULL;

	result = net_buf_alloc(&test_dns_qname_pool, K_NO_WAIT);
	zassert_not_null(result, "Failed to allocate buffer");

	ret = dns_unpack_name(test_records, sizeof(test_records),
			      test_records + offset_2nd_rec, result, &end_of_label);
	zassert_equal(ret, strlen(expected_names[1]),
		      "Error parsing records (%d)", ret);
	zassert_str_equal(expected_names[1], result->data,
			  "Parsed wrong name (%s)", result->data);
	zassert_equal_ptr(test_records + offset_3rd_rec, end_of_label,
			  "Wrong end of label");

	net_buf_unref(result);

	/* Third name with a nested pointer */
	end_of_label = NULL;

	result = net_buf_alloc(&test_dns_qname_pool, K_NO_WAIT);
	zassert_not_null(result, "Failed to allocate buffer");

	ret = dns_unpack_name(test_records, sizeof(test_records),
			      test_records + offset_3rd_rec, result, &end_of_label);
	zassert_equal(ret, strlen(expected_names[2]),
		      "Error parsing records (%d)", ret);
	zassert_str_equal(expected_names[2], result->data,
			  "Parsed wrong name (%s)", result->data);
	/* -1 as end_of_label should point to the null terminator in the buffer */
	zassert_equal_ptr(test_records + sizeof(test_records) - 1, end_of_label,
			  "Wrong end of label");

	net_buf_unref(result);
}

ZTEST(dns_resolve, test_dns_unpack_name_overflow)
{
	static const uint8_t *test_records[] = {
		/* 4 records 63 bytes (252 bytes) + 3 bytes for dot separators,
		 * no space left for NULL terminator.
		 */
		"\077very_long_record_that_has_a_length_of_63_bytes_xxxxxxxxxxxxxxxx"
		"\077very_long_record_that_has_a_length_of_63_bytes_xxxxxxxxxxxxxxxx"
		"\077very_long_record_that_has_a_length_of_63_bytes_xxxxxxxxxxxxxxxx"
		"\077very_long_record_that_has_a_length_of_63_bytes_xxxxxxxxxxxxxxxx",
		/* 4 records fit (251 bytes), 4 bytes for dot separators, 5th one-byte
		 * record won't fit.
		 */
		"\077very_long_record_that_has_a_length_of_63_bytes_xxxxxxxxxxxxxxxx"
		"\077very_long_record_that_has_a_length_of_63_bytes_xxxxxxxxxxxxxxxx"
		"\077very_long_record_that_has_a_length_of_63_bytes_xxxxxxxxxxxxxxxx"
		"\076very_long_record_that_has_a_length_of_62_bytes_xxxxxxxxxxxxxxx"
		"\001x",
		/* Single 64 byte record, that's forbidden (max record len is 63). */
		"\100very_long_record_that_has_a_length_of_64_bytes_that_is_incorrect",
	};
	struct net_buf *result;
	int ret;

	zassert_equal(CONFIG_DNS_RESOLVER_MAX_QUERY_LEN, 255, "Invalid test configuration");

	for (int i = 0; i < ARRAY_SIZE(test_records); i++) {
		result = net_buf_alloc(&test_dns_qname_pool, K_NO_WAIT);
		zassert_not_null(result, "Failed to allocate buffer");

		/* +1 to include NULL as terminating label */
		ret = dns_unpack_name(test_records[i], strlen(test_records[i]) + 1,
				      test_records[i], result, NULL);
		zassert_equal(ret, -EMSGSIZE, "Name parsing should've failed");

		net_buf_unref(result);
	}
}

#if defined(CONFIG_DNS_RESOLVER_PRIVATE_RR_SUPPORT)

#define PRIVATE_RR_TYPE_TEST 65280  /* Start of private range */

struct expected_private_status {
	uint16_t expected_type;
	size_t expected_datalen;
	int status1;
	int status2;
	const char *caller;
	bool verified;
};

void dns_result_private_cb(enum dns_resolve_status status,
			   struct dns_addrinfo *info,
			   void *user_data)
{
	struct expected_private_status *expected = user_data;

	if (status != expected->status1 && status != expected->status2) {
		DBG("Result status %d\n", status);
		DBG("Expected status1 %d\n", expected->status1);
		DBG("Expected status2 %d\n", expected->status2);
		DBG("Caller %s\n", expected->caller);

		zassert_true(false, "Invalid status");
	}

	if (status == DNS_EAI_INPROGRESS && info) {
		zassert_equal(info->ai_family, NET_AF_UNSPEC,
			      "Private RR should use NET_AF_UNSPEC");
		zassert_equal(info->ai_extension, DNS_RESOLVE_PRIVATE,
			      "Extension type should be DNS_RESOLVE_PRIVATE");
		zassert_equal(info->ai_private.type, expected->expected_type,
			      "Private RR type mismatch");
		zassert_equal(info->ai_private.datalen, expected->expected_datalen,
			      "Private RR data length mismatch");

		/* Verify the actual data content matches test pattern */
		zassert_equal(memcmp(info->ai_private.data, test_private_data,
				     expected->expected_datalen), 0,
			      "Private RR data content mismatch");

		expected->verified = true;
	}

	k_sem_give(&wait_data2);
}

ZTEST(dns_resolve, test_dns_query_private_rr_success)
{
	struct expected_private_status status = {
		.expected_type = PRIVATE_RR_TYPE_TEST,
		.expected_datalen = CONFIG_DNS_RESOLVER_MAX_PRIVATE_DATA_LEN,
		.status1 = DNS_EAI_INPROGRESS,
		.status2 = DNS_EAI_ALLDONE,
		.caller = __func__,
		.verified = false,
	};
	int ret;

	timeout_query = false;

	/* Setup addrinfo for private RR response */
	memset(&addrinfo, 0, sizeof(addrinfo));
	addrinfo.ai_family = NET_AF_UNSPEC;
	addrinfo.ai_extension = DNS_RESOLVE_PRIVATE;
	addrinfo.ai_private.type = PRIVATE_RR_TYPE_TEST;
	addrinfo.ai_private.datalen = CONFIG_DNS_RESOLVER_MAX_PRIVATE_DATA_LEN;

	memcpy(addrinfo.ai_private.data, test_private_data,
	       CONFIG_DNS_RESOLVER_MAX_PRIVATE_DATA_LEN);

	ret = dns_get_addr_info("test.private.local",
				PRIVATE_RR_TYPE_TEST,
				&current_dns_id,
				dns_result_private_cb,
				&status,
				DNS_TIMEOUT);
	zassert_equal(ret, 0, "Cannot create private RR query");

	DBG("Private RR Query id %u\n", current_dns_id);

	k_yield();

	if (k_sem_take(&wait_data2, WAIT_TIME)) {
		zassert_true(false, "Timeout while waiting for private RR data");
	}

	zassert_true(status.verified, "Private RR data was not verified");
}

ZTEST(dns_resolve, test_dns_query_invalid_rr_type)
{
	int ret;
	uint16_t dns_id;

	/* Test 1: Type just below private range (65279) - should be rejected */
	ret = dns_get_addr_info("invalid1.test",
				(enum dns_query_type)65279,
				&dns_id,
				dns_result_cb_dummy,
				NULL,
				DNS_TIMEOUT);
	zassert_not_equal(ret, 0, "Type 65279 should be rejected (below private range)");
	DBG("Type 65279 correctly rejected with code: %d\n", ret);

	/* Test 2: Reserved type (65535) - should be rejected */
	ret = dns_get_addr_info("invalid2.test",
				DNS_QUERY_TYPE_RESERVED,
				&dns_id,
				dns_result_cb_dummy,
				NULL,
				DNS_TIMEOUT);
	zassert_not_equal(ret, 0, "Type 65535 (RESERVED) should be rejected");
	DBG("Type 65535 (RESERVED) correctly rejected with code: %d\n", ret);

	/* Test 3: Undefined standard type (e.g., 100) - should be rejected */
	ret = dns_get_addr_info("invalid3.test",
				(enum dns_query_type)100,
				&dns_id,
				dns_result_cb_dummy,
				NULL,
				DNS_TIMEOUT);
	zassert_not_equal(ret, 0, "Undefined type 100 should be rejected");
	DBG("Type 100 correctly rejected with code: %d\n", ret);

	/* Test 4: Type 0 (INVALID) - should be rejected */
	ret = dns_get_addr_info("invalid4.test",
				(enum dns_query_type)DNS_RR_TYPE_INVALID,
				&dns_id,
				dns_result_cb_dummy,
				NULL,
				DNS_TIMEOUT);
	zassert_not_equal(ret, 0, "Type 0 (INVALID) should be rejected");
	DBG("Type 0 (INVALID) correctly rejected with code: %d\n", ret);

	/* Verify no resource leaks - all queries should be cleaned up */
	verify_cancelled();
}

ZTEST(dns_resolve, test_dns_query_private_rr_cancel)
{
	int expected_status = DNS_EAI_CANCELED;
	uint16_t dns_id;
	int ret;

	timeout_query = true;

	ret = dns_get_addr_info("cancel.private.test",
				PRIVATE_RR_TYPE_TEST,
				&dns_id,
				dns_result_cb_timeout,
				INT_TO_POINTER(expected_status),
				DNS_TIMEOUT);
	zassert_equal(ret, 0, "Cannot create private RR query for cancellation");

	ret = dns_cancel_addr_info(dns_id);
	zassert_equal(ret, 0, "Cannot cancel private RR query");

	if (k_sem_take(&wait_data, WAIT_TIME)) {
		zassert_true(false, "Timeout while waiting for cancel confirmation");
	}

	verify_cancelled();

	timeout_query = false;
}

ZTEST(dns_resolve, test_dns_query_private_rr_timeout)
{
	int expected_status = DNS_EAI_CANCELED;
	int ret;

	timeout_query = true;

	ret = dns_get_addr_info("timeout.private.test",
				PRIVATE_RR_TYPE_TEST,
				NULL,
				dns_result_cb_timeout,
				INT_TO_POINTER(expected_status),
				DNS_TIMEOUT);
	zassert_equal(ret, 0, "Cannot create private RR timeout query");

	if (k_sem_take(&wait_data, WAIT_TIME)) {
		zassert_true(false, "Timeout while waiting for timeout callback");
	}

	timeout_query = false;
}

#endif /* CONFIG_DNS_RESOLVER_PRIVATE_RR_SUPPORT */

#if defined(CONFIG_DNS_RESOLVER_QUERY_ALL_AVAILABLE_SERVERS)

void dns_result_multi_server_cb(enum dns_resolve_status status,
				struct dns_addrinfo *info,
				void *user_data)
{
	struct expected_status *expected = user_data;

	if (status != expected->status1 && status != expected->status2) {
		DBG("Result status %d\n", status);
		DBG("Expected status1 %d\n", expected->status1);
		DBG("Expected status2 %d\n", expected->status2);
		DBG("Caller %s\n", expected->caller);

		zassert_true(false, "Invalid status");
	}

	callback_count++;

	k_sem_give(&wait_data2);
}

static void multi_server_response_handler(struct k_work *work)
{
	struct dns_resolve_context *ctx = dns_resolve_get_default();
	int slot;

	slot = get_slot_by_id(ctx, current_dns_id);
	if (slot < 0) {
		DBG("Response work: slot already released for dns id %u\n",
		    current_dns_id);
		return;
	}

	DBG("Response work: processing first response for dns id %u\n",
	    current_dns_id);

	/* Now safe to cancel — no further dns_write will reschedule it */
	k_work_cancel_delayable(&ctx->queries[slot].timer);

	ctx->queries[slot].cb(DNS_EAI_INPROGRESS,
			      &addrinfo,
			      ctx->queries[slot].user_data);
	ctx->queries[slot].cb(DNS_EAI_ALLDONE,
			      NULL,
			      ctx->queries[slot].user_data);

	ctx->queries[slot].cb = NULL;
}

ZTEST(dns_resolve, test_dns_query_all_servers_ipv4)
{
	struct expected_status status = {
		.status1 = DNS_EAI_INPROGRESS,
		.status2 = DNS_EAI_ALLDONE,
		.caller = __func__,
	};
	struct dns_resolve_context *ctx = dns_resolve_get_default();
	int success_server;
	int ret;

	timeout_query = false;
	send_count = 0;
	callback_count = 0;
	query_all_auto_response = false;
	k_sem_reset(&wait_data2);

	ret = dns_get_addr_info(NAME4,
				DNS_QUERY_TYPE_A,
				&current_dns_id,
				dns_result_multi_server_cb,
				&status,
				DNS_TIMEOUT);
	zassert_equal(ret, 0, "Cannot create IPv4 query");

	DBG("Multi-server Query id %u\n", current_dns_id);

	/* Query must have been sent to every server */
	wait_for_send_count(EXPECTED_SERVER_COUNT);

	success_server = get_active_unicast_server_idx(ctx, 0);
	zassert_true(success_server >= 0, "Cannot find active DNS server");

	inject_success_dns_response(ctx, success_server, current_dns_id,
				     NAME4, DNS_QUERY_TYPE_A);
	wait_for_callbacks(2);

	DBG("Total sends: %u, Total callbacks: %u\n",
	    send_count, callback_count);

	/* But only the first response is processed */
	zassert_equal(callback_count, 2,
		      "First response wins: expected 2 callbacks (INPROGRESS + ALLDONE), got %u",
		      callback_count);

	query_all_auto_response = true;
	verify_cancelled();
}

ZTEST(dns_resolve, test_dns_query_all_servers_ipv6)
{
	struct expected_status status = {
		.status1 = DNS_EAI_INPROGRESS,
		.status2 = DNS_EAI_ALLDONE,
		.caller = __func__,
	};
	struct dns_resolve_context *ctx = dns_resolve_get_default();
	int success_server;
	int ret;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_IPV6);

	timeout_query = false;
	send_count = 0;
	callback_count = 0;
	query_all_auto_response = false;
	k_sem_reset(&wait_data2);

	ret = dns_get_addr_info(NAME6,
				DNS_QUERY_TYPE_AAAA,
				&current_dns_id,
				dns_result_multi_server_cb,
				&status,
				DNS_TIMEOUT);
	zassert_equal(ret, 0, "Cannot create IPv6 query");

	DBG("Multi-server Query id %u\n", current_dns_id);

	/* Query must have been sent to every server */
	wait_for_send_count(EXPECTED_SERVER_COUNT);

	success_server = get_active_server_idx(ctx, 0);
	zassert_true(success_server >= 0, "Cannot find active DNS server");

	inject_success_dns_response(ctx, success_server, current_dns_id,
				     NAME6, DNS_QUERY_TYPE_AAAA);
	wait_for_callbacks(2);

	DBG("Total sends: %u, Total callbacks: %u\n",
	    send_count, callback_count);

	/* But only the first response is processed */
	zassert_equal(callback_count, 2,
		      "First response wins: expected 2 callbacks (INPROGRESS + ALLDONE), got %u",
		      callback_count);

	query_all_auto_response = true;
	verify_cancelled();
}

ZTEST(dns_resolve, test_dns_query_all_servers_mixed_failures_ipv4)
{
	struct expected_status status = {
		.status1 = DNS_EAI_INPROGRESS,
		.status2 = DNS_EAI_ALLDONE,
		.caller = __func__,
	};
	struct dns_resolve_context *ctx = dns_resolve_get_default();
	int first_server;
	int second_server;
	int third_server;
	int ret;

	timeout_query = false;
	send_count = 0;
	callback_count = 0;
	query_all_auto_response = false;
	k_sem_reset(&wait_data2);

	ret = dns_get_addr_info(NAME4,
				DNS_QUERY_TYPE_A,
				&current_dns_id,
				dns_result_multi_server_cb,
				&status,
				DNS_TIMEOUT);
	zassert_equal(ret, 0, "Cannot create IPv4 query");

	wait_for_send_count(EXPECTED_SERVER_COUNT);

	first_server = get_active_server_idx(ctx, 0);
	second_server = get_active_server_idx(ctx, 1);
	third_server = get_active_server_idx(ctx, 2);

	zassert_true(first_server >= 0, "Cannot find first active DNS server");
	zassert_true(second_server >= 0, "Cannot find second active DNS server");
	zassert_true(third_server >= 0, "Cannot find third active DNS server");

	inject_empty_dns_response(ctx, first_server, current_dns_id,
				       NAME4, DNS_QUERY_TYPE_A);
	inject_refused_dns_response(ctx, second_server, current_dns_id,
					NAME4, DNS_QUERY_TYPE_A);
	inject_success_dns_response(ctx, third_server, current_dns_id,
				     NAME4, DNS_QUERY_TYPE_A);

	wait_for_callbacks(2);

	zassert_equal(callback_count, 2,
		      "Expected mixed failures to still allow success, got %u callbacks",
		      callback_count);

	query_all_auto_response = true;
	verify_cancelled();
}

ZTEST(dns_resolve, test_dns_query_all_servers_all_fail_ipv4)
{
	struct expected_status status = {
		.status1 = DNS_EAI_FAIL,
		.status2 = DNS_EAI_FAIL,
		.caller = __func__,
	};
	struct dns_resolve_context *ctx = dns_resolve_get_default();
	int ret;

	timeout_query = false;
	send_count = 0;
	callback_count = 0;
	query_all_auto_response = false;
	k_sem_reset(&wait_data2);

	ret = dns_get_addr_info(NAME4,
				DNS_QUERY_TYPE_A,
				&current_dns_id,
				dns_result_multi_server_cb,
				&status,
				DNS_TIMEOUT);
	zassert_equal(ret, 0, "Cannot create IPv4 query");

	wait_for_send_count(EXPECTED_SERVER_COUNT);

	ARRAY_FOR_EACH(ctx->servers, i) {
		if (ctx->servers[i].sock < 0) {
			continue;
		}

		inject_refused_dns_response(ctx, i, current_dns_id,
						NAME4, DNS_QUERY_TYPE_A);
	}

	wait_for_callbacks(1);

	zassert_equal(callback_count, 1,
		      "Expected one terminal failure callback, got %u",
		      callback_count);

	query_all_auto_response = true;
	verify_cancelled();
}

ZTEST(dns_resolve, test_dns_query_all_servers_drops_reply_from_unqueried_server)
{
	struct expected_status status = {
		.status1 = DNS_EAI_INPROGRESS,
		.status2 = DNS_EAI_ALLDONE,
		.caller = __func__,
	};
	struct dns_resolve_context *ctx = dns_resolve_get_default();
	int active, queried_server, unqueried_server, saved_sock;
	int ret;

	active = get_active_unicast_server_count(ctx);
	zassert_true(active >= 2, "Need at least two active unicast DNS servers");

	queried_server = get_active_unicast_server_idx(ctx, 0);
	unqueried_server = get_active_unicast_server_idx(ctx, active - 1);
	zassert_true(queried_server >= 0 && unqueried_server >= 0 &&
		     queried_server != unqueried_server,
		     "Need two distinct active unicast DNS servers");

	/* Take one server out of the eligible set so that the query-all path
	 * does not send to it, while its dispatcher is still able to receive a
	 * (forged) datagram on the socket.
	 */
	saved_sock = ctx->servers[unqueried_server].sock;
	ctx->servers[unqueried_server].sock = -1;

	timeout_query = false;
	send_count = 0;
	callback_count = 0;
	query_all_auto_response = false;
	k_sem_reset(&wait_data2);

	ret = dns_get_addr_info(NAME4,
				DNS_QUERY_TYPE_A,
				&current_dns_id,
				dns_result_multi_server_cb,
				&status,
				DNS_TIMEOUT);
	zassert_equal(ret, 0, "Cannot create IPv4 query");

	wait_for_send_count(active - 1);

	/* A valid-looking reply that arrives on the server we did not query
	 * must be dropped even in query-all mode.
	 */
	inject_success_dns_response(ctx, unqueried_server, current_dns_id,
				    NAME4, DNS_QUERY_TYPE_A);

	zassert_equal(callback_count, 0,
		      "Reply from an unqueried server must be dropped, got %u callbacks",
		      callback_count);

	/* A reply from one of the queried servers is still accepted. */
	inject_success_dns_response(ctx, queried_server, current_dns_id,
				    NAME4, DNS_QUERY_TYPE_A);
	wait_for_callbacks(2);

	zassert_equal(callback_count, 2,
		      "Queried-server reply should win, got %u callbacks",
		      callback_count);

	ctx->servers[unqueried_server].sock = saved_sock;
	query_all_auto_response = true;
	verify_cancelled();
}

ZTEST(dns_resolve, test_dns_query_all_servers_mdns_single_send)
{
	struct expected_status status = {
		.status1 = DNS_EAI_INPROGRESS,
		.status2 = DNS_EAI_ALLDONE,
		.caller = __func__,
	};
	int ret;

	Z_TEST_SKIP_IFNDEF(CONFIG_MDNS_RESOLVER);

	timeout_query = false;
	send_count = 0;
	callback_count = 0;
	query_all_auto_response = true;
	k_sem_reset(&wait_data2);

	ret = dns_get_addr_info(NAME_MDNS,
				DNS_QUERY_TYPE_A,
				&current_dns_id,
				dns_result_multi_server_cb,
				&status,
				DNS_TIMEOUT);
	zassert_equal(ret, 0, "Cannot create mDNS query");

	wait_for_callbacks(2);

	zassert_equal(send_count, 1U,
		      "mDNS multicast query should be sent once, got %u",
		      send_count);

	verify_cancelled();
}

ZTEST(dns_resolve, test_dns_query_all_servers_llmnr_single_send)
{
	struct expected_status status = {
		.status1 = DNS_EAI_INPROGRESS,
		.status2 = DNS_EAI_ALLDONE,
		.caller = __func__,
	};
	int ret;

	Z_TEST_SKIP_IFNDEF(CONFIG_LLMNR_RESOLVER);

	timeout_query = false;
	send_count = 0;
	callback_count = 0;
	query_all_auto_response = true;
	k_sem_reset(&wait_data2);

	ret = dns_get_addr_info(NAME_LLMNR,
				DNS_QUERY_TYPE_A,
				&current_dns_id,
				dns_result_multi_server_cb,
				&status,
				DNS_TIMEOUT);
	zassert_equal(ret, 0, "Cannot create LLMNR query");

	wait_for_callbacks(2);

	zassert_equal(send_count, 1U,
		      "LLMNR multicast query should be sent once, got %u",
		      send_count);

	verify_cancelled();
}

ZTEST(dns_resolve, test_dns_query_all_servers_llmnr_enabled_dns_fanout)
{
	struct expected_status status = {
		.status1 = DNS_EAI_INPROGRESS,
		.status2 = DNS_EAI_ALLDONE,
		.caller = __func__,
	};
	struct dns_resolve_context *ctx = dns_resolve_get_default();
	int success_server;
	int ret;

	Z_TEST_SKIP_IFNDEF(CONFIG_LLMNR_RESOLVER);

	timeout_query = false;
	send_count = 0;
	callback_count = 0;
	query_all_auto_response = false;
	k_sem_reset(&wait_data2);

	ret = dns_get_addr_info(NAME4,
				DNS_QUERY_TYPE_A,
				&current_dns_id,
				dns_result_multi_server_cb,
				&status,
				DNS_TIMEOUT);
	zassert_equal(ret, 0, "Cannot create DNS query");

	wait_for_send_count(EXPECTED_SERVER_COUNT);

	success_server = get_active_server_idx(ctx, 0);
	zassert_true(success_server >= 0, "Cannot find active DNS server");

	inject_success_dns_response(ctx, success_server, current_dns_id,
				     NAME4, DNS_QUERY_TYPE_A);
	wait_for_callbacks(2);

	query_all_auto_response = true;
	verify_cancelled();
}

#endif /* CONFIG_DNS_RESOLVER_QUERY_ALL_AVAILABLE_SERVERS */

/* A lookup started while a reply from its server waits to be dispatched must
 * not deadlock. The dispatch holds the dispatcher's lock and waits for the
 * resolver lock, which the thread starting the lookup holds. The lookup's
 * first send is deferred to the work queue, which takes the resolver lock once
 * the dispatch is over, so nothing waits on the dispatch and the query leaves
 * from a renewed port like any other.
 */
static K_THREAD_STACK_DEFINE(renew_stack, 2048);
static struct k_thread renew_thread;
static volatile int renew_ret;
static uint16_t renew_dns_id;

static void renew_inject_reply(const struct net_in_addr *from, uint16_t to_port)
{
	/* A bare response header: enough to be dispatched to the resolver */
	static const uint8_t reply[] = { 0x55, 0xaa, 0x81, 0x80, 0, 0, 0, 0, 0, 0, 0, 0 };
	struct net_if *iface = net_if_get_default();
	struct net_pkt *pkt;

	pkt = net_pkt_alloc_with_buffer(iface, sizeof(reply), NET_AF_INET, NET_IPPROTO_UDP,
					K_FOREVER);
	if (pkt == NULL || net_ipv4_create(pkt, from, &my_addr2) < 0 ||
	    net_udp_create(pkt, net_htons(53U), net_htons(to_port)) < 0 ||
	    net_pkt_write(pkt, reply, sizeof(reply)) < 0) {
		test_failed = true;
		if (pkt != NULL) {
			net_pkt_unref(pkt);
		}
		return;
	}

	net_pkt_cursor_init(pkt);
	net_ipv4_finalize(pkt, NET_IPPROTO_UDP);

	if (net_recv_data(iface, pkt) < 0) {
		test_failed = true;
		net_pkt_unref(pkt);
	}
}

static void renew_worker(void *p1, void *p2, void *p3)
{
	struct dns_resolve_context *ctx = p1;
	struct dns_server_info *server = p2;
	struct net_sockaddr *local = net_sad(&server->dispatcher.local_addr_storage);

	ARG_UNUSED(p3);

	k_mutex_lock(&ctx->lock, K_FOREVER);

	renew_inject_reply(&net_sin(net_sad(&server->dns_server_addr))->sin_addr,
			   net_ntohs(net_sin(local)->sin_port));

	/* Let the socket service thread take the dispatcher's lock and block
	 * on the resolver lock held here.
	 */
	k_msleep(100);

	renew_ret = dns_get_addr_info(NAME4, DNS_QUERY_TYPE_A, &renew_dns_id, dns_result_cb_dummy,
				      NULL, DNS_TIMEOUT);

	k_mutex_unlock(&ctx->lock);
}

ZTEST(dns_resolve, test_dns_source_port_renewal_during_dispatch)
{
	struct dns_resolve_context *ctx = dns_resolve_get_default();
	struct dns_server_info *server = NULL;
	uint16_t old_port;

	Z_TEST_SKIP_IFNDEF(CONFIG_DNS_RESOLVER_RANDOMIZE_SOURCE_PORT);
	Z_TEST_SKIP_IFDEF(CONFIG_DNS_RESOLVER_QUERY_ALL_AVAILABLE_SERVERS);

	/* The first ordinary IPv4 server, which NAME4 is asked from */
	for (int i = 0; i < ARRAY_SIZE(ctx->servers); i++) {
		if (ctx->servers[i].sock >= 0 && !ctx->servers[i].is_mdns &&
		    !ctx->servers[i].is_llmnr &&
		    ctx->servers[i].dns_server_addr.ss_family == NET_AF_INET &&
		    net_sin(net_sad(&ctx->servers[i].dns_server_addr))->sin_port ==
			    net_htons(53U)) {
			server = &ctx->servers[i];
			break;
		}
	}

	zassert_not_null(server, "no IPv4 server on port 53");
	old_port = net_ntohs(net_sin(net_sad(&server->dispatcher.local_addr_storage))->sin_port);

	/* Answering is not wanted; only the source port of the query */
	timeout_query = true;
	test_failed = false;
	query_src_port = 0U;
	renew_ret = -EINPROGRESS;

	k_thread_create(&renew_thread, renew_stack, K_THREAD_STACK_SIZEOF(renew_stack),
			renew_worker, ctx, server, NULL, K_PRIO_PREEMPT(8), 0, K_NO_WAIT);

	zassert_ok(k_thread_join(&renew_thread, K_SECONDS(3)),
		   "starting a lookup during a dispatch deadlocked");

	/* Let the dispatch that was waiting finish and the deferred send go out */
	for (int i = 0; i < 20 && query_src_port == 0U; i++) {
		k_msleep(50);
	}

	if (renew_ret == 0) {
		(void)dns_cancel_addr_info(renew_dns_id);
	}

	zassert_false(test_failed, "could not deliver the reply");
	zassert_ok(renew_ret, "the lookup was not accepted (%d)", renew_ret);
	zassert_not_equal(query_src_port, 0U, "the query was not sent");
	zassert_not_equal(query_src_port, old_port,
			  "the query left from port %u, the dispatch's; sent after it, the port "
			  "should have been renewed",
			  query_src_port);
}

/* Regression tests for the poll slots the resolver keeps in ctx->fds.
 *
 * A server that is closed on its own releases its slot and leaves a hole in
 * the array. These check that the hole does not end up holding a copy of a
 * socket that is already polled further along, and that the next server to
 * come up can still be given a slot.
 *
 * They run on a private resolver context so that the default context, and
 * therefore every other test in this suite, is left untouched. The context
 * needs its own socket service because resolve_svc is sized for exactly one
 * full context.
 */
extern void dns_dispatcher_svc_handler(struct net_socket_service_event *pev);

NET_SOCKET_SERVICE_SYNC_DEFINE_STATIC(test_resolve_svc, dns_dispatcher_svc_handler,
				      DNS_RESOLVER_MAX_POLL);

static struct dns_resolve_context test_ctx;

/* Enough servers to fill the poll array in any config this test is built for.
 * IPv4 only so that the no-IPv6 variant works too.
 */
static const char *const server_pool[] = {
	"192.0.2.10:5310", "192.0.2.11:5311", "192.0.2.12:5312", "192.0.2.13:5313",
	"192.0.2.14:5314", "192.0.2.15:5315", "192.0.2.16:5316", "192.0.2.17:5317",
};

BUILD_ASSERT(ARRAY_SIZE(server_pool) >= DNS_RESOLVER_MAX_POLL,
	     "Not enough test servers to fill the poll array");

#define REPLACEMENT_SERVER "192.0.2.20:5320"
#define NAME_OTHER "other.zephyr.test"

static struct net_sockaddr test_servers[DNS_RESOLVER_MAX_POLL];
static const struct net_sockaddr *test_servers_sa[DNS_RESOLVER_MAX_POLL + 1];
static int test_server_ifaces[DNS_RESOLVER_MAX_POLL];
static struct net_sockaddr replacement_server;

static void check_no_duplicate_poll_slots(struct dns_resolve_context *ctx,
					  const char *when)
{
	ARRAY_FOR_EACH(ctx->fds, i) {
		if (ctx->fds[i].fd < 0) {
			continue;
		}

		for (size_t j = i + 1; j < ARRAY_SIZE(ctx->fds); j++) {
			zassert_not_equal(ctx->fds[i].fd, ctx->fds[j].fd,
					  "%s: socket %d is in poll slots %zu and %zu",
					  when, ctx->fds[i].fd, i, j);
		}
	}
}

static void check_all_servers_polled(struct dns_resolve_context *ctx,
				     const char *when)
{
	ARRAY_FOR_EACH(ctx->servers, i) {
		bool polled = false;

		if (ctx->servers[i].sock < 0) {
			continue;
		}

		ARRAY_FOR_EACH(ctx->fds, j) {
			if (ctx->fds[j].fd == ctx->servers[i].sock) {
				polled = true;
				break;
			}
		}

		zassert_true(polled, "%s: server %zu socket %d has no poll slot",
			     when, i, ctx->servers[i].sock);
	}
}

/* Fill every poll slot, the state the resolver is in once all configured
 * servers are up. The servers are bound to an interface so that they can be
 * closed individually later on.
 */
static void setup_full_poll_array(void)
{
	int if_index = net_if_get_by_iface(iface1);
	int ret;

	/* A previous test may have left the context active if it failed. */
	if (test_ctx.state == DNS_RESOLVE_CONTEXT_ACTIVE) {
		(void)dns_resolve_close(&test_ctx);
	}

	ARRAY_FOR_EACH(test_ctx.fds, i) {
		zassert_true(net_ipaddr_parse(server_pool[i],
					      strlen(server_pool[i]),
					      &test_servers[i]),
			     "Cannot parse server %s", server_pool[i]);

		test_servers_sa[i] = &test_servers[i];
		test_server_ifaces[i] = if_index;
	}

	test_servers_sa[ARRAY_SIZE(test_ctx.fds)] = NULL;

	ret = dns_resolve_init_with_svc(&test_ctx, NULL, test_servers_sa,
					&test_resolve_svc, 0, test_server_ifaces);
	zassert_equal(ret, 0, "Cannot init test resolver context (%d)", ret);

	check_no_duplicate_poll_slots(&test_ctx, "after init");
	check_all_servers_polled(&test_ctx, "after init");
}

/* Close one server only, as dns_server_close() does when a single interface
 * goes down. The slot it releases is the hole the scan can trip over.
 */
static void close_server(int idx)
{
	const struct net_sockaddr *remove_list[2] = { &test_servers[idx], NULL };
	int interfaces[1] = { test_server_ifaces[idx] };
	int ret;

	ret = dns_resolve_remove_server_addresses(&test_ctx, remove_list,
						  interfaces);
	zassert_equal(ret, 0, "Cannot remove DNS server %d (%d)", idx, ret);

	zassert_equal(test_ctx.fds[idx].fd, -1, "Poll slot %d was not released",
		      idx);
}

/* The scenario needs a query already outstanding on a server further along the
 * poll array, so that the source port renewal leaves that server's socket
 * alone and a hole can be opened in front of it.
 */
static bool poll_slot_scenario_supported(void)
{
	return IS_ENABLED(CONFIG_DNS_RESOLVER_QUERY_ALL_AVAILABLE_SERVERS) &&
	       CONFIG_DNS_NUM_CONCUR_QUERIES >= 2 &&
	       DNS_RESOLVER_MAX_POLL >= 3;
}

static int start_query(uint16_t *dns_id, const char *name)
{
	return dns_resolve_name(&test_ctx, name, DNS_QUERY_TYPE_A, dns_id,
				dns_result_cb_dummy, NULL, DNS_TIMEOUT);
}

ZTEST(dns_resolve, test_dns_poll_slot_not_duplicated)
{
	uint16_t dns_id_pending = 0;
	uint16_t dns_id = 0;
	int ret;

	if (!poll_slot_scenario_supported()) {
		ztest_test_skip();
	}

	setup_full_poll_array();

	/* Nothing answers these queries, so they stay outstanding. */
	timeout_query = true;

	/* Leave every server waiting for a reply. A server with a query
	 * outstanding keeps its socket when the next query is sent.
	 */
	ret = start_query(&dns_id_pending, NAME4);
	zassert_equal(ret, 0, "Cannot send first DNS query (%d)", ret);

	/* An interface goes down while that query is in flight: one server is
	 * closed and its poll slot is released, in front of the others.
	 */
	close_server(1);

	ret = start_query(&dns_id, NAME_OTHER);
	zassert_equal(ret, 0, "Cannot send second DNS query (%d)", ret);

	check_no_duplicate_poll_slots(&test_ctx, "after second query");

	(void)dns_resolve_cancel(&test_ctx, dns_id);
	(void)dns_resolve_cancel(&test_ctx, dns_id_pending);
	timeout_query = false;

	(void)dns_resolve_close(&test_ctx);
}

ZTEST(dns_resolve, test_dns_poll_slot_free_for_new_server)
{
	const struct net_sockaddr *new_servers[2] = { &replacement_server, NULL };
	uint16_t dns_id_pending = 0;
	uint16_t dns_id = 0;
	int ret;

	if (!poll_slot_scenario_supported()) {
		ztest_test_skip();
	}

	setup_full_poll_array();

	timeout_query = true;

	ret = start_query(&dns_id_pending, NAME4);
	zassert_equal(ret, 0, "Cannot send first DNS query (%d)", ret);

	close_server(1);

	ret = start_query(&dns_id, NAME_OTHER);
	zassert_equal(ret, 0, "Cannot send second DNS query (%d)", ret);

	(void)dns_resolve_cancel(&test_ctx, dns_id);
	(void)dns_resolve_cancel(&test_ctx, dns_id_pending);
	timeout_query = false;

	/* A replacement server arrives, as it does when the interface comes
	 * back up. It must get the poll slot the closed server released.
	 */
	zassert_true(net_ipaddr_parse(REPLACEMENT_SERVER,
				      strlen(REPLACEMENT_SERVER),
				      &replacement_server),
		     "Cannot parse server %s", REPLACEMENT_SERVER);

	ret = dns_resolve_reconfigure(&test_ctx, NULL, new_servers,
				      DNS_SOURCE_MANUAL);
	zassert_equal(ret, 0, "Cannot add replacement DNS server (%d)", ret);

	check_all_servers_polled(&test_ctx, "after reconfigure");
	check_no_duplicate_poll_slots(&test_ctx, "after reconfigure");

	(void)dns_resolve_close(&test_ctx);
}

ZTEST(dns_resolve, test_dns_init_with_unsupported_family)
{
	struct net_sockaddr_in6 unsupported = {
		.sin6_family = IS_ENABLED(CONFIG_NET_IPV6) ? NET_AF_PACKET : NET_AF_INET6,
		.sin6_addr = NET_IN6ADDR_LOOPBACK_INIT,
	};
	const struct net_sockaddr *servers[3] = {
		(struct net_sockaddr *)&unsupported, &test_servers[0], NULL
	};
	int ret;

	if (test_ctx.state == DNS_RESOLVE_CONTEXT_ACTIVE) {
		(void)dns_resolve_close(&test_ctx);
	}

	zassert_true(net_ipaddr_parse(server_pool[0], strlen(server_pool[0]), &test_servers[0]),
		     "Cannot parse server %s", server_pool[0]);

	ret = dns_resolve_init_with_svc(&test_ctx, NULL, servers, &test_resolve_svc, 0, NULL);
	zassert_ok(ret, "the supported server was not added (%d)", ret);
	zassert_mem_equal(&net_sin(net_sad(&test_ctx.servers[0].dns_server_addr))->sin_addr,
			  &net_sin(&test_servers[0])->sin_addr, sizeof(struct net_in_addr),
			  "the unsupported server took a slot");
	check_all_servers_polled(&test_ctx, "after init");
	zassert_ok(dns_resolve_close(&test_ctx), "Cannot close the resolver");

	servers[1] = NULL;
	ret = dns_resolve_init_with_svc(&test_ctx, NULL, servers, &test_resolve_svc, 0, NULL);
	zassert_equal(ret, -EINVAL, "an init with no supported server returned %d", ret);
}

#define REMOVE_PRIO (CONFIG_ZTEST_THREAD_PRIORITY - 1)

static void remove_first_server(void *p1, void *p2, void *p3)
{
	const struct net_sockaddr *remove_list[2] = { &test_servers[0], NULL };

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	renew_ret = dns_resolve_remove_server_addresses(&test_ctx, remove_list,
							test_server_ifaces);
}

static void remove_interface_servers(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	renew_ret = dns_resolve_remove(&test_ctx, test_server_ifaces[0]);
}

static void close_resolver(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	renew_ret = dns_resolve_close(&test_ctx);
}

static void start_test_servers(int count)
{
	int ret;

	if (test_ctx.state == DNS_RESOLVE_CONTEXT_ACTIVE) {
		(void)dns_resolve_close(&test_ctx);
	}

	for (int i = 0; i < count; i++) {
		zassert_true(net_ipaddr_parse(server_pool[i], strlen(server_pool[i]),
					      &test_servers[i]),
			     "Cannot parse server %s", server_pool[i]);
		test_servers_sa[i] = &test_servers[i];
		test_server_ifaces[i] = net_if_get_by_iface(iface1);
	}

	test_servers_sa[count] = NULL;

	ret = dns_resolve_init_with_svc(&test_ctx, NULL, test_servers_sa, &test_resolve_svc, 0,
					test_server_ifaces);
	zassert_ok(ret, "Cannot init test resolver context (%d)", ret);
}

static void block_first_dispatcher(k_thread_entry_t entry)
{
	char state[32];

	zassert_ok(k_mutex_lock(&test_ctx.servers[0].dispatcher.lock, K_FOREVER));

	renew_ret = -EINPROGRESS;
	k_thread_create(&renew_thread, renew_stack, K_THREAD_STACK_SIZEOF(renew_stack),
			entry, NULL, NULL, NULL, REMOVE_PRIO, 0, K_NO_WAIT);

	for (int i = 0; i < 100; i++) {
		k_msleep(1);

		if (strstr(k_thread_state_str(&renew_thread, state, sizeof(state)),
			   "pending") != NULL) {
			break;
		}
	}
}

static void start_blocked(k_thread_entry_t entry, const char *name)
{
	uint16_t dns_id = 0U;

	timeout_query = true;
	zassert_ok(start_query(&dns_id, name), "Cannot send the first query");
	(void)dns_resolve_cancel(&test_ctx, dns_id);
	timeout_query = false;

	block_first_dispatcher(entry);
}

static void start_blocked_remove(const char *name)
{
	start_blocked(remove_first_server, name);
}

static void finish_blocked_remove(void)
{
	int unlock_ret = k_mutex_unlock(&test_ctx.servers[0].dispatcher.lock);
	int join_ret = k_thread_join(&renew_thread, K_SECONDS(3));

	if (join_ret != 0) {
		k_thread_abort(&renew_thread);
	}

	zassert_ok(join_ret, "the remove never returned");
	zassert_ok(unlock_ret, "the dispatcher was registered again during the remove");
	zassert_ok(renew_ret, "the remove failed (%d)", renew_ret);
	zassert_equal(test_ctx.servers[0].dns_server_addr.ss_family, 0,
		      "the removed server still has an address");
	zassert_true(test_ctx.servers[0].sock < 0, "the removed server still has a socket");
}

ZTEST(dns_resolve, test_dns_lookup_while_server_removed)
{
	uint16_t dns_id = 0U;
	int remove_ret;
	int ret;

	start_test_servers(2);
	start_blocked_remove(NAME4);
	remove_ret = renew_ret;

	timeout_query = true;
	ret = start_query(&dns_id, NAME4);
	k_msleep(100);

	finish_blocked_remove();

	(void)dns_resolve_cancel(&test_ctx, dns_id);
	timeout_query = false;

	zassert_equal(remove_ret, -EINPROGRESS, "the remove did not wait for the dispatch");
	zassert_ok(ret, "the remaining server was not asked (%d)", ret);

	check_all_servers_polled(&test_ctx, "after the remove");
	(void)dns_resolve_close(&test_ctx);
}

ZTEST(dns_resolve, test_dns_add_while_server_removed)
{
	const struct net_sockaddr *new_servers[2] = { &replacement_server, NULL };
	int remove_ret;
	int ret;

	zassert_true(net_ipaddr_parse(REPLACEMENT_SERVER, strlen(REPLACEMENT_SERVER),
				      &replacement_server),
		     "Cannot parse server %s", REPLACEMENT_SERVER);

	start_test_servers(1);
	start_blocked_remove(NAME4);
	remove_ret = renew_ret;

	ret = dns_resolve_reconfigure(&test_ctx, NULL, new_servers, DNS_SOURCE_MANUAL);

	finish_blocked_remove();

	zassert_equal(remove_ret, -EINPROGRESS, "the remove did not wait for the dispatch");
	zassert_ok(ret, "Cannot add server (%d)", ret);
	zassert_mem_equal(&net_sin(net_sad(&test_ctx.servers[1].dns_server_addr))->sin_addr,
			  &net_sin(&replacement_server)->sin_addr, sizeof(struct net_in_addr),
			  "the added server is not in the next slot");
	zassert_true(test_ctx.servers[1].sock >= 0, "the added server has no socket");

	check_all_servers_polled(&test_ctx, "after the remove");
	(void)dns_resolve_close(&test_ctx);
}

ZTEST(dns_resolve, test_dns_use_while_resolver_closed)
{
	const struct net_sockaddr *new_servers[2] = { &replacement_server, NULL };
	uint16_t dns_id = 0U;
	int lookup_ret;
	int close_ret;
	int add_ret;

	zassert_true(net_ipaddr_parse(REPLACEMENT_SERVER, strlen(REPLACEMENT_SERVER),
				      &replacement_server),
		     "Cannot parse server %s", REPLACEMENT_SERVER);

	start_test_servers(2);
	start_blocked(close_resolver, NAME4);
	close_ret = renew_ret;

	lookup_ret = start_query(&dns_id, NAME4);
	add_ret = dns_resolve_reconfigure(&test_ctx, NULL, new_servers, DNS_SOURCE_MANUAL);

	finish_blocked_remove();

	zassert_equal(close_ret, -EINPROGRESS, "the close did not wait for the dispatch");
	zassert_not_ok(lookup_ret, "a lookup started on a resolver being closed");
	zassert_equal(add_ret, -EBUSY, "a server was added during the close (%d)", add_ret);
	zassert_equal(test_ctx.state, DNS_RESOLVE_CONTEXT_INACTIVE, "the resolver is not closed");

	ARRAY_FOR_EACH(test_ctx.servers, i) {
		zassert_true(test_ctx.servers[i].sock < 0, "server %zu still has a socket", i);
		zassert_equal(test_ctx.servers[i].dns_server_addr.ss_family, 0,
			      "server %zu still has an address", i);
	}

	start_test_servers(2);
	check_all_servers_polled(&test_ctx, "after the close");
	(void)dns_resolve_close(&test_ctx);
}

static void reset_test_context(void)
{
	if (test_ctx.state == DNS_RESOLVE_CONTEXT_ACTIVE) {
		(void)dns_resolve_close(&test_ctx);
	}

	test_ctx.state = DNS_RESOLVE_CONTEXT_UNINITIALIZED;
}

static void check_init_while_removed(k_thread_entry_t entry, int count)
{
	int remove_ret;
	int close_ret;
	int init_ret;

	reset_test_context();
	start_test_servers(count);
	start_blocked(entry, NAME4);
	remove_ret = renew_ret;

	close_ret = dns_resolve_close(&test_ctx);
	init_ret = dns_resolve_init_with_svc(&test_ctx, NULL, test_servers_sa, &test_resolve_svc,
					     0, test_server_ifaces);

	finish_blocked_remove();

	zassert_equal(remove_ret, -EINPROGRESS, "the remove did not wait for the dispatch");
	zassert_ok(close_ret, "Cannot close during the remove (%d)", close_ret);
	zassert_equal(init_ret, -EBUSY, "the init during the remove returned %d", init_ret);

	start_test_servers(count);
	check_all_servers_polled(&test_ctx, "after the remove");
	(void)dns_resolve_close(&test_ctx);
}

ZTEST(dns_resolve, test_dns_init_while_server_removed)
{
	check_init_while_removed(remove_first_server, 2);
}

ZTEST(dns_resolve, test_dns_init_while_interface_removed)
{
	check_init_while_removed(remove_interface_servers, 1);
}

static void check_readd_while_removed(const char *servers[],
				      const struct net_sockaddr *servers_sa[])
{
	int remove_ret;
	int ret;

	start_test_servers(1);
	start_blocked_remove(NAME4);
	remove_ret = renew_ret;

	ret = dns_resolve_reconfigure(&test_ctx, servers, servers_sa, DNS_SOURCE_MANUAL);

	finish_blocked_remove();

	zassert_equal(remove_ret, -EINPROGRESS, "the remove did not wait for the dispatch");
	zassert_ok(ret, "Cannot add the server again (%d)", ret);
	zassert_mem_equal(&net_sin(net_sad(&test_ctx.servers[1].dns_server_addr))->sin_addr,
			  &net_sin(&test_servers[0])->sin_addr, sizeof(struct net_in_addr),
			  "the server is gone although it was added again");
	zassert_true(test_ctx.servers[1].sock >= 0, "the server has no socket");

	(void)dns_resolve_close(&test_ctx);
}

ZTEST(dns_resolve, test_dns_readd_address_while_server_removed)
{
	const struct net_sockaddr *same_server[2] = { &test_servers[0], NULL };

	check_readd_while_removed(NULL, same_server);
}

ZTEST(dns_resolve, test_dns_readd_name_while_server_removed)
{
	const char *same_server[2] = { "192.0.2.10", NULL };

	check_readd_while_removed(same_server, NULL);
}

ZTEST(dns_resolve, test_dns_readd_mdns_after_failed_readd)
{
	const struct net_sockaddr *mdns_server[2] = { &test_servers[0], NULL };
	struct dns_resolve_context *ctx = dns_resolve_get_default();
	int again_ret;
	int ret;

	Z_TEST_SKIP_IFNDEF(CONFIG_MDNS_RESOLVER);

	zassert_ok(dns_resolve_close(ctx), "Cannot close the default context");

	if (test_ctx.state == DNS_RESOLVE_CONTEXT_ACTIVE) {
		(void)dns_resolve_close(&test_ctx);
	}

	zassert_true(net_ipaddr_parse("224.0.0.251:5353", strlen("224.0.0.251:5353"),
				      &test_servers[0]), "Cannot parse the mDNS server");
	test_server_ifaces[0] = net_if_get_by_iface(iface1);
	zassert_ok(dns_resolve_init_with_svc(&test_ctx, NULL, mdns_server, &test_resolve_svc, 0,
					     test_server_ifaces), "Cannot init the context");

	start_blocked_remove(NAME_MDNS);
	ret = dns_resolve_reconfigure(&test_ctx, NULL, mdns_server, DNS_SOURCE_MANUAL);
	finish_blocked_remove();

	again_ret = dns_resolve_reconfigure(&test_ctx, NULL, mdns_server, DNS_SOURCE_MANUAL);

	zexpect_equal(ret, -EADDRINUSE, "the add during the remove returned %d", ret);
	zexpect_ok(again_ret, "Cannot add the server after the remove (%d)", again_ret);
	zexpect_true(test_ctx.servers[0].sock >= 0, "the server was not added after the remove");

	(void)dns_resolve_close(&test_ctx);
	zassert_ok(dns_resolve_init_default(ctx), "Cannot init the default context");
}

static int take_all_sockets(int spare[CONFIG_ZVFS_OPEN_MAX])
{
	int count = 0;

	while (count < CONFIG_ZVFS_OPEN_MAX) {
		spare[count] = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
		if (spare[count] < 0) {
			break;
		}

		count++;
	}

	return count;
}

static void release_sockets(const int *spare, int count)
{
	for (int i = 0; i < count; i++) {
		(void)zsock_close(spare[i]);
	}
}

ZTEST(dns_resolve, test_dns_init_again_while_server_removed)
{
	int spare[CONFIG_ZVFS_OPEN_MAX];
	int remove_ret;
	int first_ret;
	int again_ret;
	int count;

	start_test_servers(2);
	reset_test_context();

	count = take_all_sockets(spare);
	zassert_true(count > 0, "no socket to spare");
	count--;
	(void)zsock_close(spare[count]);
	first_ret = dns_resolve_init_with_svc(&test_ctx, NULL, test_servers_sa,
					      &test_resolve_svc, 0, test_server_ifaces);
	release_sockets(spare, count);

	zassert_true(first_ret < 0, "two servers were added with one descriptor to spare");
	zassert_true(test_ctx.servers[0].sock >= 0, "the first server has no socket");

	block_first_dispatcher(remove_first_server);
	remove_ret = renew_ret;
	again_ret = dns_resolve_init_with_svc(&test_ctx, NULL, test_servers_sa,
					      &test_resolve_svc, 0, test_server_ifaces);

	finish_blocked_remove();

	zassert_equal(remove_ret, -EINPROGRESS, "the remove did not wait for the dispatch");
	zassert_equal(again_ret, -EBUSY, "the init during the remove returned %d", again_ret);

	start_test_servers(2);
	check_all_servers_polled(&test_ctx, "after the remove");
	(void)dns_resolve_close(&test_ctx);
}

ZTEST(dns_resolve, test_dns_init_drops_servers_of_failed_init)
{
	struct net_sockaddr_in6 unsupported = { .sin6_family = NET_AF_PACKET };
	const struct net_sockaddr *bad_server[2] = { (struct net_sockaddr *)&unsupported, NULL };

	reset_test_context();
	zassert_not_ok(dns_resolve_init_with_svc(&test_ctx, NULL, bad_server, &test_resolve_svc,
						 0, NULL),
		       "a server of an unsupported address family was added");

	start_test_servers(1);
	zassert_mem_equal(&net_sin(net_sad(&test_ctx.servers[0].dns_server_addr))->sin_addr,
			  &net_sin(&test_servers[0])->sin_addr, sizeof(struct net_in_addr),
			  "the failed init kept its slot");
	zassert_true(test_ctx.servers[0].sock >= 0, "the server has no socket");
	(void)dns_resolve_close(&test_ctx);
}

ZTEST(dns_resolve, test_dns_init_mdns_server_in_llmnr_slot)
{
	struct net_sockaddr_storage addr = { 0 };
	const struct net_sockaddr *server[2] = { net_sad(&addr), NULL };
	uint16_t dns_id;
	int llmnr_ret;
	int mdns_ret;

	Z_TEST_SKIP_IFNDEF(CONFIG_LLMNR_RESOLVER);

	reset_test_context();
	timeout_query = true;

	zassert_true(net_ipaddr_parse("224.0.0.252", strlen("224.0.0.252"), net_sad(&addr)),
		     "Cannot parse the LLMNR server");
	zassert_ok(dns_resolve_init_with_svc(&test_ctx, NULL, server, &test_resolve_svc, 0, NULL),
		   "Cannot init with the LLMNR server");
	llmnr_ret = start_query(&dns_id, NAME_LLMNR);
	(void)dns_resolve_close(&test_ctx);

	zassert_true(net_ipaddr_parse("224.0.0.251", strlen("224.0.0.251"), net_sad(&addr)),
		     "Cannot parse the mDNS server");
	zassert_ok(dns_resolve_init_with_svc(&test_ctx, NULL, server, &test_resolve_svc, 0, NULL),
		   "Cannot init with the mDNS server");
	mdns_ret = start_query(&dns_id, NAME_LLMNR);
	(void)dns_resolve_close(&test_ctx);

	timeout_query = false;

	zassert_ok(llmnr_ret, "Cannot send an LLMNR query to its server (%d)", llmnr_ret);
	zassert_equal(mdns_ret, -ENOENT, "the mDNS server got an LLMNR query (%d)", mdns_ret);
}

static void fail_to_add_two_servers(void)
{
	const struct net_sockaddr *both[3] = { &replacement_server, &test_servers[1], NULL };
	const struct net_sockaddr *second[2] = { &test_servers[1], NULL };
	int interfaces[2];
	int spare[CONFIG_ZVFS_OPEN_MAX];
	int count;
	int ret;

	start_test_servers(2);
	zassert_ok(dns_resolve_remove_server_addresses(&test_ctx, second, &test_server_ifaces[1]),
		   "Cannot remove the second server");
	zassert_true(net_ipaddr_parse(REPLACEMENT_SERVER, strlen(REPLACEMENT_SERVER),
				      &replacement_server),
		     "Cannot parse server %s", REPLACEMENT_SERVER);

	interfaces[0] = test_server_ifaces[0];
	interfaces[1] = test_server_ifaces[0];

	count = take_all_sockets(spare);
	ret = dns_resolve_reconfigure_with_interfaces(&test_ctx, NULL, both, interfaces,
						      DNS_SOURCE_MANUAL);
	release_sockets(spare, count);

	zassert_true(ret < 0, "two servers were added with no descriptor to spare");
}

ZTEST(dns_resolve, test_dns_add_again_after_failed_add)
{
	const struct net_sockaddr *second[2] = { &test_servers[1], NULL };

	fail_to_add_two_servers();

	zassert_ok(dns_resolve_reconfigure(&test_ctx, NULL, second, DNS_SOURCE_MANUAL),
		   "Cannot add the second server again");
	zassert_mem_equal(&net_sin(net_sad(&test_ctx.servers[1].dns_server_addr))->sin_addr,
			  &net_sin(&test_servers[1])->sin_addr, sizeof(struct net_in_addr),
			  "the failed add kept its slot");
	zassert_true(test_ctx.servers[1].sock >= 0, "the second server has no socket");

	(void)dns_resolve_close(&test_ctx);
}

ZTEST(dns_resolve, test_dns_failed_add_keeps_server_without_socket)
{
	const struct net_sockaddr *first[2] = { &test_servers[0], NULL };
	const struct net_sockaddr *added[2] = { &replacement_server, NULL };
	int spare[CONFIG_ZVFS_OPEN_MAX];
	int count;
	int ret;

	start_test_servers(2);
	zassert_ok(dns_resolve_remove_server_addresses(&test_ctx, first, test_server_ifaces),
		   "Cannot remove the first server");
	zassert_true(net_ipaddr_parse(REPLACEMENT_SERVER, strlen(REPLACEMENT_SERVER),
				      &replacement_server),
		     "Cannot parse server %s", REPLACEMENT_SERVER);

	zassert_ok(dns_dispatcher_unregister(&test_ctx.servers[1].dispatcher), "Cannot unregister");
	ARRAY_FOR_EACH(test_ctx.fds, i) {
		if (test_ctx.fds[i].fd == test_ctx.servers[1].sock) {
			test_ctx.fds[i].fd = -1;
		}
	}
	(void)zsock_close(test_ctx.servers[1].sock);
	test_ctx.servers[1].sock = -1;

	count = take_all_sockets(spare);
	ret = dns_resolve_reconfigure(&test_ctx, NULL, added, DNS_SOURCE_MANUAL);
	release_sockets(spare, count);

	zassert_true(ret < 0, "a server was added with no descriptor to spare");
	zassert_ok(dns_resolve_reconfigure(&test_ctx, NULL, added, DNS_SOURCE_MANUAL),
		   "Cannot add the server again");
	zassert_mem_equal(&net_sin(net_sad(&test_ctx.servers[1].dns_server_addr))->sin_addr,
			  &net_sin(&test_servers[1])->sin_addr, sizeof(struct net_in_addr),
			  "the failed add dropped another server");
	zassert_true(test_ctx.servers[1].sock >= 0, "the other server did not get a socket again");

	(void)dns_resolve_close(&test_ctx);
}

ZTEST(dns_resolve, test_dns_failed_add_clears_interface)
{
	fail_to_add_two_servers();

	for (int i = 1; i < ARRAY_SIZE(test_ctx.servers); i++) {
		zassert_equal(test_ctx.servers[i].if_index, 0,
			      "slot %d kept the interface of a server", i);
	}

	(void)dns_resolve_close(&test_ctx);
}

struct query_capture {
	uint8_t msg[sizeof(last_query_msg)];
	size_t len;
	uint16_t hash;
};

/* Start a query for name, check that it went to the multicast group on
 * expected_port, store the message sent and the hash the resolver matches
 * replies against, then cancel the query
 */
static void check_query_route(const char *name, uint16_t expected_port,
			      struct query_capture *capture)
{
	struct dns_resolve_context *ctx = dns_resolve_get_default();
	int64_t end = k_uptime_get() + DNS_TIMEOUT;
	uint16_t dns_id;
	int slot;
	int ret;

	timeout_query = true;
	send_count = 0U;
	last_query_dst_port = 0U;
	last_query_mcast = false;
	last_query_msg_len = 0U;
	record_queries = true;

	ret = dns_get_addr_info(name, DNS_QUERY_TYPE_A, &dns_id, dns_result_cb_timeout,
				INT_TO_POINTER(DNS_EAI_CANCELED), DNS_TIMEOUT);
	zassert_equal(ret, 0, "Cannot create query for %s (%d)", name, ret);

	while (send_count == 0U && k_uptime_get() < end) {
		k_msleep(THREAD_SLEEP);
	}

	record_queries = false;

	zexpect_equal(last_query_dst_port, expected_port, "%s was sent to port %u, expected %u",
		      name, last_query_dst_port, expected_port);
	zexpect_true(last_query_mcast, "%s was sent to a unicast server", name);
	zexpect_true(last_query_msg_len > DNS_MSG_HEADER_SIZE, "No query captured for %s", name);

	if (expected_port == 5353U) {
		/* RFC 6762 ch. 18.1 */
		zexpect_equal(dns_id, 0U, "mDNS query for %s has id %u", name, dns_id);
	}

	/* The id is random for LLMNR, so it is left out of the comparison */
	memcpy(capture->msg, last_query_msg, last_query_msg_len);
	capture->len = last_query_msg_len;
	capture->msg[0] = 0U;
	capture->msg[1] = 0U;

	slot = get_slot_by_id(ctx, dns_id);
	zassert_true(slot >= 0, "No pending query for %s", name);
	capture->hash = ctx->queries[slot].query_hash;

	ret = dns_cancel_addr_info(dns_id);
	zassert_equal(ret, 0, "Cannot cancel query for %s", name);
	zassert_equal(k_sem_take(&wait_data, WAIT_TIME), 0, "No callback for %s", name);

	verify_cancelled();
}

/* The absolute and relative forms of a name are the same name, so their
 * queries must be identical on the wire and match the same replies.
 */
static void check_same_query(const struct query_capture *relative,
			     const struct query_capture *absolute)
{
	zexpect_equal(absolute->len, relative->len, "Absolute query is %zu bytes, relative %zu",
		      absolute->len, relative->len);
	zexpect_mem_equal(absolute->msg, relative->msg, MIN(absolute->len, relative->len),
			  "Absolute and relative queries differ");
	zexpect_equal(absolute->hash, relative->hash, "Query hashes differ: 0x%04x and 0x%04x",
		      absolute->hash, relative->hash);
}

ZTEST(dns_resolve, test_dns_query_mdns_absolute_name)
{
	static struct query_capture relative, absolute;

	Z_TEST_SKIP_IFNDEF(CONFIG_MDNS_RESOLVER);

	/* RFC 6762 ch. 3: a query for a name ending with ".local." goes to mDNS */
	check_query_route(NAME_MDNS, 5353U, &relative);
	check_query_route(NAME_MDNS ".", 5353U, &absolute);
	check_same_query(&relative, &absolute);
}

ZTEST(dns_resolve, test_dns_query_llmnr_absolute_name)
{
	static struct query_capture relative, absolute;

	Z_TEST_SKIP_IFNDEF(CONFIG_LLMNR_RESOLVER);

	/* RFC 4795 ch. 3: LLMNR is used for single-label names */
	check_query_route(NAME_LLMNR, 5355U, &relative);
	check_query_route(NAME_LLMNR ".", 5355U, &absolute);
	check_same_query(&relative, &absolute);
}

/* A multicast DNS server is not asked for an ordinary name, so a context with
 * only that server has no server for NAME4: the lookup is refused at once,
 * with no callback and no slot kept.
 */
ZTEST(dns_resolve, test_dns_query_no_eligible_server)
{
	static const char *const servers[] = {"224.0.0.251:5353", NULL};
	uint16_t dns_id = 1U;
	int ret;

	if (test_ctx.state == DNS_RESOLVE_CONTEXT_ACTIVE) {
		(void)dns_resolve_close(&test_ctx);
	}

	ret = dns_resolve_init_with_svc(&test_ctx, (const char **)servers, NULL, &test_resolve_svc,
					0, NULL);
	zassert_equal(ret, 0, "Cannot init test resolver context (%d)", ret);

	ret = dns_resolve_name(&test_ctx, NAME4, DNS_QUERY_TYPE_A, &dns_id, dns_result_cb_timeout,
			       INT_TO_POINTER(DNS_EAI_CANCELED), DNS_TIMEOUT);
	zassert_equal(ret, -ENOENT, "A name no server takes was accepted (%d)", ret);
	zassert_equal(dns_id, 0U, "A refused lookup was given id %u", dns_id);
	zassert_is_null(test_ctx.queries[0].cb, "The slot of a refused lookup was kept");

	k_msleep(THREAD_SLEEP);
	zassert_equal(k_sem_take(&wait_data, K_NO_WAIT), -EBUSY, "A refused lookup called back");

	ret = dns_resolve_close(&test_ctx);
	zassert_equal(ret, 0, "Cannot close test resolver context (%d)", ret);
}

/* The first query is sent from the work queue, after dns_get_addr_info() has
 * returned: the name is packed from the resolver's own copy, so the caller
 * may reuse its buffer as soon as the call returns.
 */
ZTEST(dns_resolve, test_dns_query_name_copied)
{
	/* NAME4 as the labels of a question */
	static const uint8_t qname[] = "\0014\006zephyr\004test";
	int64_t end = k_uptime_get() + DNS_TIMEOUT;
	char name[] = NAME4;
	uint16_t dns_id;
	int ret;

	timeout_query = true;
	send_count = 0U;
	last_query_msg_len = 0U;
	record_queries = true;

	ret = dns_get_addr_info(name, DNS_QUERY_TYPE_A, &dns_id, dns_result_cb_timeout,
				INT_TO_POINTER(DNS_EAI_CANCELED), DNS_TIMEOUT);
	zassert_equal(ret, 0, "Cannot create query (%d)", ret);

	memset(name, 'x', strlen(name));

	while (send_count == 0U && k_uptime_get() < end) {
		k_msleep(THREAD_SLEEP);
	}

	record_queries = false;

	zassert_true(last_query_msg_len >=
			     DNS_MSG_HEADER_SIZE + sizeof(qname) + DNS_QTYPE_LEN + DNS_QCLASS_LEN,
		     "No query captured (%zu bytes)", last_query_msg_len);
	zassert_mem_equal(&last_query_msg[DNS_MSG_HEADER_SIZE], qname, sizeof(qname),
			  "The query does not carry the name as it was given");

	ret = dns_cancel_addr_info(dns_id);
	zassert_equal(ret, 0, "Cannot cancel query (%d)", ret);
	zassert_equal(k_sem_take(&wait_data, WAIT_TIME), 0, "No callback for the cancelled query");

	verify_cancelled();
}

static void test_before(void *fixture)
{
	ARG_UNUSED(fixture);

	k_sem_reset(&wait_data);
	k_sem_reset(&wait_data2);
}

ZTEST_SUITE(dns_resolve, NULL, test_init, test_before, NULL, NULL);

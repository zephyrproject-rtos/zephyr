/*
 * Copyright (c) 2026 Sergei Shirokov
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * A CoAP server answers on the interface a request came in on. Here both
 * interfaces have the same address, so only the interface index tells them
 * apart: the reply must go back through the interface of the request, for a
 * request to the unicast address and to a multicast group alike. A
 * notification goes out through the interface its observer registered on.
 */

#include <zephyr/kernel.h>
#include <zephyr/net/coap.h>
#include <zephyr/net/coap_service.h>
#include <zephyr/net/dummy.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/net_core.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/ztest.h>

#include <string.h>

#include "ipv4.h"
#include "ipv6.h"
#include "udp_internal.h"

#define PEER_PORT 4343
#define WAIT_TIME K_MSEC(1000)

static const uint16_t service_v4_port = 5683;
static const uint16_t service_v6_port = 5684;

/* The same address on both interfaces. */
static const struct net_in_addr my_addr4 = { { { 192, 0, 2, 1 } } };
static const struct net_in_addr netmask4 = { { { 255, 255, 255, 0 } } };
static const struct net_in_addr peer_addr4 = { { { 192, 0, 2, 10 } } };
/* All CoAP Nodes, RFC 7252 section 12.8. */
static const struct net_in_addr mcast_addr4 = { { { 224, 0, 1, 187 } } };

static const struct net_in6_addr my_addr6 = {
	{ { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x1 } } };
static const struct net_in6_addr prefix6 = {
	{ { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 } } };
static const struct net_in6_addr peer_addr6 = {
	{ { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x10 } } };
static const struct net_in6_addr mcast_addr6 = {
	{ { 0xff, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xfd } } };

/* Neighbour discovery is off, so the peer is added to the cache by hand. */
static const struct net_linkaddr peer_lladdr = {
	.addr = { 0x00, 0x00, 0x5e, 0x00, 0x53, 0x10 },
	.len = NET_ETH_ADDR_LEN,
	.type = NET_LINK_ETHERNET,
};

/* A UDP packet sent: its interface, its source address and the CoAP header. */
struct sent_msg {
	struct net_if *iface;
	uint8_t src[NET_IPV6_ADDR_SIZE];
	uint8_t type;
	uint8_t code;
	uint16_t id;
};

K_MSGQ_DEFINE(sent_msgq, sizeof(struct sent_msg), 8, 4);

struct test_dev_context {
	uint8_t mac_addr[sizeof(struct net_eth_addr)];
};

static struct test_dev_context test_dev_ctx[2] = {
	{ .mac_addr = { 0x00, 0x00, 0x5e, 0x00, 0x53, 0x01 } },
	{ .mac_addr = { 0x00, 0x00, 0x5e, 0x00, 0x53, 0x02 } },
};

static void test_iface_init(struct net_if *iface)
{
	struct test_dev_context *ctx = net_if_get_device(iface)->data;

	net_if_set_link_addr(iface, ctx->mac_addr, sizeof(ctx->mac_addr), NET_LINK_ETHERNET);
}

static int test_send(const struct device *dev, struct net_pkt *pkt)
{
	uint8_t proto;

	ARG_UNUSED(dev);

	proto = (net_pkt_family(pkt) == NET_AF_INET) ? NET_IPV4_HDR(pkt)->proto :
						       NET_IPV6_HDR(pkt)->nexthdr;
	if (proto == NET_IPPROTO_UDP) {
		struct sent_msg msg = { .iface = net_pkt_iface(pkt) };
		struct net_pkt_cursor backup;
		size_t hdr_len;
		uint8_t coap[4];

		if (net_pkt_family(pkt) == NET_AF_INET) {
			memcpy(msg.src, NET_IPV4_HDR(pkt)->src, NET_IPV4_ADDR_SIZE);
			hdr_len = (NET_IPV4_HDR(pkt)->vhl & NET_IPV4_IHL_MASK) * 4U;
		} else {
			memcpy(msg.src, NET_IPV6_HDR(pkt)->src, NET_IPV6_ADDR_SIZE);
			hdr_len = sizeof(struct net_ipv6_hdr);
		}

		net_pkt_cursor_backup(pkt, &backup);
		net_pkt_cursor_init(pkt);
		if (net_pkt_skip(pkt, hdr_len + sizeof(struct net_udp_hdr)) == 0 &&
		    net_pkt_read(pkt, coap, sizeof(coap)) == 0) {
			msg.type = (coap[0] >> 4) & 0x3;
			msg.code = coap[1];
			msg.id = sys_get_be16(&coap[2]);
		}
		net_pkt_cursor_restore(pkt, &backup);

		(void)k_msgq_put(&sent_msgq, &msg, K_NO_WAIT);
	}

	return 0;
}

static DEVICE_API(dummy, test_if_api) = {
	.iface_api.init = test_iface_init,
	.send = test_send,
};

NET_DEVICE_INIT_INSTANCE(test_dev0, "test_dev0", 0, NULL, NULL, &test_dev_ctx[0], NULL,
			 CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &test_if_api, DUMMY_L2,
			 NET_L2_GET_CTX_TYPE(DUMMY_L2), 1280);

NET_DEVICE_INIT_INSTANCE(test_dev1, "test_dev1", 1, NULL, NULL, &test_dev_ctx[1], NULL,
			 CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &test_if_api, DUMMY_L2,
			 NET_L2_GET_CTX_TYPE(DUMMY_L2), 1280);

static struct net_if *ifaces[2];

static int ping_get(struct coap_resource *resource, struct coap_packet *request,
		    struct net_sockaddr *addr, net_socklen_t addr_len)
{
	uint8_t data[32];
	uint8_t token[COAP_TOKEN_MAX_LEN];
	uint8_t tkl = coap_header_get_token(request, token);
	uint8_t type = (coap_header_get_type(request) == COAP_TYPE_CON) ? COAP_TYPE_ACK :
									  COAP_TYPE_NON_CON;
	struct coap_packet response;
	int ret;

	ret = coap_packet_init(&response, data, sizeof(data), COAP_VERSION_1, type, tkl, token,
			       COAP_RESPONSE_CODE_CONTENT,
			       (type == COAP_TYPE_ACK) ? coap_header_get_id(request) :
							 coap_next_id());
	if (ret < 0) {
		return ret;
	}

	return coap_resource_send(resource, &response, addr, addr_len, NULL);
}

static const char * const ping_path[] = { "ping", NULL };

COAP_SERVICE_DEFINE(service_v4, "0.0.0.0", &service_v4_port, COAP_SERVICE_AUTOSTART);
COAP_RESOURCE_DEFINE(resource_v4, service_v4, {
	.path = ping_path,
	.get = ping_get,
});

COAP_SERVICE_DEFINE(service_v6, "::", &service_v6_port, COAP_SERVICE_AUTOSTART);
COAP_RESOURCE_DEFINE(resource_v6, service_v6, {
	.path = ping_path,
	.get = ping_get,
});

static int obs_get(struct coap_resource *resource, struct coap_packet *request,
		   struct net_sockaddr *addr, net_socklen_t addr_len);
static int obs_post(struct coap_resource *resource, struct coap_packet *request,
		    struct net_sockaddr *addr, net_socklen_t addr_len);
static void obs_notify(struct coap_resource *resource, struct coap_observer *observer);

static const char * const obs_path[] = { "obs", NULL };

COAP_RESOURCE_DEFINE(obs_v4, service_v4, {
	.path = obs_path,
	.get = obs_get,
	.post = obs_post,
	.notify = obs_notify,
});

COAP_RESOURCE_DEFINE(obs_v6, service_v6, {
	.path = obs_path,
	.get = obs_get,
	.post = obs_post,
	.notify = obs_notify,
});

static struct coap_resource *obs_resource(net_sa_family_t family)
{
	return (family == NET_AF_INET) ? &obs_v4 : &obs_v6;
}

static const struct coap_service *obs_service(const struct coap_resource *resource)
{
	return (resource == &obs_v4) ? &service_v4 : &service_v6;
}

static void *setup(void)
{
	struct net_if_mcast_addr *maddr4;
	struct net_if_mcast_addr *maddr6;

	ifaces[0] = NET_IF_GET(test_dev0, 0);
	ifaces[1] = NET_IF_GET(test_dev1, 1);

	for (int i = 0; i < ARRAY_SIZE(ifaces); i++) {
		zassert_not_null(net_if_ipv4_addr_add(ifaces[i], &my_addr4, NET_ADDR_MANUAL, 0),
				 "Cannot add IPv4 address %d", i);
		zassert_true(net_if_ipv4_set_netmask_by_addr(ifaces[i], &my_addr4, &netmask4),
			     "Cannot set IPv4 netmask %d", i);

		zassert_not_null(net_if_ipv6_addr_add(ifaces[i], &my_addr6, NET_ADDR_MANUAL, 0),
				 "Cannot add IPv6 address %d", i);
		zassert_not_null(net_if_ipv6_prefix_add(ifaces[i], &prefix6, 64, UINT32_MAX),
				 "Cannot add IPv6 prefix %d", i);
		zassert_not_null(net_ipv6_nbr_add(ifaces[i], &peer_addr6, &peer_lladdr, false,
						  NET_IPV6_NBR_STATE_REACHABLE),
				 "Cannot add IPv6 neighbour %d", i);

		/* IGMP and MLD are off, so joining sends nothing. */
		maddr4 = net_if_ipv4_maddr_add(ifaces[i], &mcast_addr4);
		zassert_not_null(maddr4, "Cannot add IPv4 multicast group %d", i);
		net_if_ipv4_maddr_join(ifaces[i], maddr4);

		maddr6 = net_if_ipv6_maddr_add(ifaces[i], &mcast_addr6);
		zassert_not_null(maddr6, "Cannot add IPv6 multicast group %d", i);
		net_if_ipv6_maddr_join(ifaces[i], maddr6);

		(void)net_if_up(ifaces[i]);
	}

	for (int i = 0; i < 100 && (coap_service_is_running(&service_v4) != 1 ||
				    coap_service_is_running(&service_v6) != 1);
	     i++) {
		k_sleep(K_MSEC(10));
	}

	zassert_equal(coap_service_is_running(&service_v4), 1, "IPv4 service not running");
	zassert_equal(coap_service_is_running(&service_v6), 1, "IPv6 service not running");

	return NULL;
}

/* A GET of /ping, as a client would send it. */
static uint16_t make_request(uint8_t *buf, size_t size, uint8_t type)
{
	struct coap_packet request;

	zassert_ok(coap_packet_init(&request, buf, size, COAP_VERSION_1, type, 0, NULL,
				    COAP_METHOD_GET, coap_next_id()),
		   "Cannot create request");
	zassert_ok(coap_packet_append_option(&request, COAP_OPTION_URI_PATH, "ping", 4),
		   "Cannot add path");

	return request.offset;
}

/* Deliver a CoAP message from the peer, as if it came in on iface, to the
 * unicast address or to the multicast group.
 */
static void inject_coap(struct net_if *iface, net_sa_family_t family, uint16_t port, bool mcast,
			const uint8_t *buf, uint16_t len)
{
	struct net_pkt *pkt =
		net_pkt_rx_alloc_with_buffer(iface, len, family, NET_IPPROTO_UDP, K_NO_WAIT);

	zassert_not_null(pkt, "Cannot allocate packet");

	if (family == NET_AF_INET) {
		zassert_ok(net_ipv4_create(pkt, &peer_addr4, mcast ? &mcast_addr4 : &my_addr4),
			   "Cannot create IPv4 header");
	} else {
		zassert_ok(net_ipv6_create(pkt, &peer_addr6, mcast ? &mcast_addr6 : &my_addr6),
			   "Cannot create IPv6 header");
	}

	zassert_ok(net_udp_create(pkt, net_htons(PEER_PORT), net_htons(port)),
		   "Cannot create UDP header");
	zassert_ok(net_pkt_write(pkt, buf, len), "Cannot write request");
	net_pkt_cursor_init(pkt);

	if (family == NET_AF_INET) {
		zassert_ok(net_ipv4_finalize(pkt, NET_IPPROTO_UDP), "Cannot finalize packet");
	} else {
		zassert_ok(net_ipv6_finalize(pkt, NET_IPPROTO_UDP), "Cannot finalize packet");
	}

	zassert_ok(net_recv_data(iface, pkt), "Cannot receive packet");
}

/* Deliver a CoAP request from the peer, as if it came in on iface: confirmable
 * to the unicast address, or non-confirmable to the multicast group, as
 * RFC 7252 section 8.1 requires.
 */
static void inject_request(struct net_if *iface, net_sa_family_t family, uint16_t port,
			   bool mcast)
{
	uint8_t buf[32];
	uint16_t len =
		make_request(buf, sizeof(buf), mcast ? COAP_TYPE_NON_CON : COAP_TYPE_CON);

	inject_coap(iface, family, port, mcast, buf, len);
}

/* The next UDP packet sent. */
static struct sent_msg next_sent(void)
{
	struct sent_msg msg;

	zassert_ok(k_msgq_get(&sent_msgq, &msg, WAIT_TIME), "Nothing sent");

	return msg;
}

/* That a packet left on the interface, from the interface's own address. */
static void check_sent_on(const struct sent_msg *msg, net_sa_family_t family, int n,
			  const char *what)
{
	zassert_equal_ptr(msg->iface, ifaces[n], "%s on interface %d, expected %d", what,
			  net_if_get_by_iface(msg->iface), net_if_get_by_iface(ifaces[n]));

	if (family == NET_AF_INET) {
		zassert_mem_equal(msg->src, &my_addr4, NET_IPV4_ADDR_SIZE,
				  "%s from the wrong source address", what);
	} else {
		zassert_mem_equal(msg->src, &my_addr6, NET_IPV6_ADDR_SIZE,
				  "%s from the wrong source address", what);
	}
}

/* Each request in turn, in both orders, so that neither interface wins only by
 * being first.
 */
static void check_reply_iface(net_sa_family_t family, uint16_t port, bool mcast)
{
	for (int i = 0; i < 2 * ARRAY_SIZE(ifaces); i++) {
		int n = (i == 1 || i == 2) ? 1 : 0;

		struct sent_msg msg;

		k_msgq_purge(&sent_msgq);

		inject_request(ifaces[n], family, port, mcast);

		/* Never from the multicast group, but from the interface's own address. */
		msg = next_sent();
		check_sent_on(&msg, family, n, "Reply");
	}
}

/* How obs_notify() sends a notification: its type, and its code. A code other
 * than 2.05 makes it an error notification, which has no Observe option.
 */
static uint8_t notify_type = COAP_TYPE_NON_CON;
static uint8_t notify_code = COAP_RESPONSE_CODE_CONTENT;
static const struct coap_transmission_parameters notify_params = {
	.ack_timeout = 100,
	.coap_backoff_percent = 200,
	.max_retransmission = 1,
};

/* A GET registers or deregisters as the Observe option says. */
static int obs_get(struct coap_resource *resource, struct coap_packet *request,
		   struct net_sockaddr *addr, net_socklen_t addr_len)
{
	uint8_t data[32];
	uint8_t token[COAP_TOKEN_MAX_LEN];
	uint8_t tkl = coap_header_get_token(request, token);
	struct coap_packet response;
	int observe = coap_resource_parse_observe(resource, request, addr);
	int ret;

	ret = coap_packet_init(&response, data, sizeof(data), COAP_VERSION_1, COAP_TYPE_ACK, tkl,
			       token, COAP_RESPONSE_CODE_CONTENT, coap_header_get_id(request));
	if (ret < 0) {
		return ret;
	}

	if (observe == 0) {
		ret = coap_append_option_int(&response, COAP_OPTION_OBSERVE, resource->age);
		if (ret < 0) {
			return ret;
		}
	}

	return coap_resource_send(resource, &response, addr, addr_len, NULL);
}

/* A POST changes the resource: its observers are notified before the reply. */
static int obs_post(struct coap_resource *resource, struct coap_packet *request,
		    struct net_sockaddr *addr, net_socklen_t addr_len)
{
	uint8_t data[32];
	uint8_t token[COAP_TOKEN_MAX_LEN];
	uint8_t tkl = coap_header_get_token(request, token);
	struct coap_packet response;
	int ret;

	ret = coap_service_notify(obs_service(resource), resource);
	if (ret < 0) {
		return ret;
	}

	ret = coap_packet_init(&response, data, sizeof(data), COAP_VERSION_1, COAP_TYPE_ACK, tkl,
			       token, COAP_RESPONSE_CODE_CHANGED, coap_header_get_id(request));
	if (ret < 0) {
		return ret;
	}

	return coap_resource_send(resource, &response, addr, addr_len, NULL);
}

static void obs_notify(struct coap_resource *resource, struct coap_observer *observer)
{
	uint8_t data[32];
	struct coap_packet notification;
	net_socklen_t addr_len = (observer->addr.ss_family == NET_AF_INET) ?
					 sizeof(struct net_sockaddr_in) :
					 sizeof(struct net_sockaddr_in6);

	zassert_ok(coap_packet_init(&notification, data, sizeof(data), COAP_VERSION_1,
				    notify_type, observer->tkl, observer->token, notify_code,
				    coap_next_id()));
	if (notify_code == COAP_RESPONSE_CODE_CONTENT) {
		zassert_ok(coap_append_option_int(&notification, COAP_OPTION_OBSERVE,
						  resource->age));
	}
	zassert_ok(coap_resource_send(resource, &notification, net_sad(&observer->addr),
				      addr_len, &notify_params));
}

/* The peer's endpoint, as the server sees it. */
static void peer_sockaddr(net_sa_family_t family, struct net_sockaddr_storage *addr)
{
	memset(addr, 0, sizeof(*addr));

	if (family == NET_AF_INET) {
		struct net_sockaddr_in *addr4 = (struct net_sockaddr_in *)addr;

		addr4->sin_family = NET_AF_INET;
		addr4->sin_port = net_htons(PEER_PORT);
		addr4->sin_addr = peer_addr4;
	} else {
		struct net_sockaddr_in6 *addr6 = (struct net_sockaddr_in6 *)addr;

		addr6->sin6_family = NET_AF_INET6;
		addr6->sin6_port = net_htons(PEER_PORT);
		addr6->sin6_addr = peer_addr6;
	}
}

/* Sends a request for /obs from the peer over the interface and returns the
 * server's reply.
 */
static struct sent_msg request_obs(int n, net_sa_family_t family, uint16_t port,
				   uint8_t method, int observe, uint8_t token)
{
	struct coap_packet request;
	uint8_t buf[32];

	zassert_ok(coap_packet_init(&request, buf, sizeof(buf), COAP_VERSION_1, COAP_TYPE_CON,
				    sizeof(token), &token, method, coap_next_id()));
	if (observe >= 0) {
		zassert_ok(coap_append_option_int(&request, COAP_OPTION_OBSERVE, observe));
	}
	zassert_ok(coap_packet_append_option(&request, COAP_OPTION_URI_PATH, "obs", 3));

	inject_coap(ifaces[n], family, port, false, request.data, request.offset);

	return next_sent();
}

/* Registers the peer as an observer of /obs over the interface. */
static void register_on(int n, net_sa_family_t family, uint16_t port, uint8_t token)
{
	struct sent_msg msg;

	k_msgq_purge(&sent_msgq);
	msg = request_obs(n, family, port, COAP_METHOD_GET, 0, token);
	zassert_equal(msg.type, COAP_TYPE_ACK, "No reply to the registration");
	check_sent_on(&msg, family, n, "Reply to the registration");
}

static void deregister(net_sa_family_t family)
{
	struct net_sockaddr_storage peer;

	peer_sockaddr(family, &peer);
	zassert_ok(coap_resource_remove_observer_by_addr(obs_resource(family), net_sad(&peer)),
		   "The observer was not registered");
}

/* Interface by interface, in both orders, as for the replies. */
#define FOR_EACH_IFACE_ROUND(n)                                                                    \
	for (int i_ = 0, n = 0; i_ < 2 * ARRAY_SIZE(ifaces);                                       \
	     i_++, n = (i_ == 1 || i_ == 2) ? 1 : 0)

/* A notification sent outside any request, as from a work queue, leaves on the
 * interface its observer registered on.
 */
static void check_notify_iface(net_sa_family_t family, uint16_t port)
{
	notify_type = COAP_TYPE_NON_CON;

	FOR_EACH_IFACE_ROUND(n) {
		struct sent_msg msg;

		register_on(n, family, port, 0x40 + n);

		zassert_ok(coap_service_notify(obs_service(obs_resource(family)),
					       obs_resource(family)));
		msg = next_sent();
		zassert_equal(msg.type, COAP_TYPE_NON_CON, "Not a notification");
		check_sent_on(&msg, family, n, "Notification");

		deregister(family);
	}
}

/* A confirmable notification is retransmitted the same way. */
static void check_notify_retransmit_iface(net_sa_family_t family, uint16_t port)
{
	notify_type = COAP_TYPE_CON;

	FOR_EACH_IFACE_ROUND(n) {
		struct coap_packet ack;
		struct sent_msg msg;
		uint8_t buf[4];

		register_on(n, family, port, 0x50 + n);

		zassert_ok(coap_service_notify(obs_service(obs_resource(family)),
					       obs_resource(family)));
		msg = next_sent();
		zassert_equal(msg.type, COAP_TYPE_CON, "Not a notification");
		check_sent_on(&msg, family, n, "Notification");

		msg = next_sent();
		zassert_equal(msg.type, COAP_TYPE_CON, "Not a retransmission");
		check_sent_on(&msg, family, n, "Retransmission");

		zassert_ok(coap_packet_init(&ack, buf, sizeof(buf), COAP_VERSION_1, COAP_TYPE_ACK,
					    0, NULL, COAP_CODE_EMPTY, msg.id));
		inject_coap(ifaces[n], family, port, false, ack.data, ack.offset);

		deregister(family);
	}

	notify_type = COAP_TYPE_NON_CON;
}

/* RFC 7641, section 4.2: an error notification, which has no Observe option,
 * also leaves on the interface its observer registered on.
 */
static void check_error_notify_iface(net_sa_family_t family, uint16_t port)
{
	notify_type = COAP_TYPE_NON_CON;
	notify_code = COAP_RESPONSE_CODE_NOT_FOUND;

	FOR_EACH_IFACE_ROUND(n) {
		struct sent_msg msg;

		register_on(n, family, port, 0x80 + n);

		zassert_ok(coap_service_notify(obs_service(obs_resource(family)),
					       obs_resource(family)));
		msg = next_sent();
		zassert_equal(msg.code, COAP_RESPONSE_CODE_NOT_FOUND, "Not an error notification");
		check_sent_on(&msg, family, n, "Error notification");

		deregister(family);
	}

	notify_code = COAP_RESPONSE_CODE_CONTENT;
}

/* The interface the route picks for the peer: that of a message sent outside
 * any request.
 */
static struct net_if *route_iface(net_sa_family_t family)
{
	struct net_sockaddr_storage peer;
	struct coap_packet cpkt;
	uint8_t buf[4];

	peer_sockaddr(family, &peer);
	k_msgq_purge(&sent_msgq);
	zassert_ok(coap_packet_init(&cpkt, buf, sizeof(buf), COAP_VERSION_1, COAP_TYPE_NON_CON, 0,
				    NULL, COAP_RESPONSE_CODE_CONTENT, coap_next_id()));
	zassert_ok(coap_service_send(obs_service(obs_resource(family)), &cpkt, net_sad(&peer),
				     (family == NET_AF_INET) ? sizeof(struct net_sockaddr_in) :
							       sizeof(struct net_sockaddr_in6),
				     NULL));

	return next_sent().iface;
}

/* An observer registered outside any request, so with no interface of its own,
 * is notified on the interface the route picks, even while the server handles
 * a request that came in on another one.
 */
static void check_unbound_observer_from_other_request(net_sa_family_t family, uint16_t port)
{
	struct net_sockaddr_storage peer;
	struct coap_packet request;
	struct net_if *route;
	uint8_t token = 0x90;
	uint8_t buf[16];

	notify_type = COAP_TYPE_NON_CON;
	route = route_iface(family);

	peer_sockaddr(family, &peer);
	zassert_ok(coap_packet_init(&request, buf, sizeof(buf), COAP_VERSION_1, COAP_TYPE_CON,
				    sizeof(token), &token, COAP_METHOD_GET, coap_next_id()));
	zassert_ok(coap_append_option_int(&request, COAP_OPTION_OBSERVE, 0));
	zassert_ok(coap_resource_parse_observe(obs_resource(family), &request, net_sad(&peer)),
		   "The observer was not registered");

	ARRAY_FOR_EACH(ifaces, n) {
		struct sent_msg msg;

		k_msgq_purge(&sent_msgq);
		msg = request_obs(n, family, port, COAP_METHOD_POST, -1, 0xa0 + n);
		zassert_equal(msg.type, COAP_TYPE_NON_CON, "Not a notification");
		zassert_equal_ptr(msg.iface, route,
				  "Notification on interface %d, the route picks %d",
				  net_if_get_by_iface(msg.iface), net_if_get_by_iface(route));

		msg = next_sent();
		zassert_equal(msg.type, COAP_TYPE_ACK, "No reply to the POST");
		check_sent_on(&msg, family, n, "Reply to the POST");
	}

	deregister(family);
}

/* A notification sent while the server handles another request, here a POST
 * that came in on the other interface, still leaves on the interface its
 * observer registered on; the reply to the POST on the POST's.
 */
static void check_notify_from_other_request(net_sa_family_t family, uint16_t port)
{
	notify_type = COAP_TYPE_NON_CON;

	FOR_EACH_IFACE_ROUND(n) {
		int other = 1 - n;
		struct sent_msg msg;

		register_on(n, family, port, 0x60 + n);

		msg = request_obs(other, family, port, COAP_METHOD_POST, -1, 0x70 + n);
		zassert_equal(msg.type, COAP_TYPE_NON_CON, "Not a notification");
		check_sent_on(&msg, family, n, "Notification");

		msg = next_sent();
		zassert_equal(msg.type, COAP_TYPE_ACK, "No reply to the POST");
		check_sent_on(&msg, family, other, "Reply to the POST");

		deregister(family);
	}
}

ZTEST(coap_server_iface, test_v4_reply_on_request_iface)
{
	check_reply_iface(NET_AF_INET, service_v4_port, false);
}

ZTEST(coap_server_iface, test_v6_reply_on_request_iface)
{
	check_reply_iface(NET_AF_INET6, service_v6_port, false);
}

ZTEST(coap_server_iface, test_v4_reply_on_request_iface_mcast)
{
	check_reply_iface(NET_AF_INET, service_v4_port, true);
}

ZTEST(coap_server_iface, test_v6_reply_on_request_iface_mcast)
{
	check_reply_iface(NET_AF_INET6, service_v6_port, true);
}

ZTEST(coap_server_iface, test_v4_notify_on_register_iface)
{
	check_notify_iface(NET_AF_INET, service_v4_port);
}

ZTEST(coap_server_iface, test_v6_notify_on_register_iface)
{
	check_notify_iface(NET_AF_INET6, service_v6_port);
}

ZTEST(coap_server_iface, test_v4_notify_retransmit_on_register_iface)
{
	check_notify_retransmit_iface(NET_AF_INET, service_v4_port);
}

ZTEST(coap_server_iface, test_v6_notify_retransmit_on_register_iface)
{
	check_notify_retransmit_iface(NET_AF_INET6, service_v6_port);
}

ZTEST(coap_server_iface, test_v4_notify_from_other_request)
{
	check_notify_from_other_request(NET_AF_INET, service_v4_port);
}

ZTEST(coap_server_iface, test_v6_notify_from_other_request)
{
	check_notify_from_other_request(NET_AF_INET6, service_v6_port);
}

/* A failed check leaves its observer registered: remove it for the next test. */
static void after(void *fixture)
{
	static const net_sa_family_t families[] = { NET_AF_INET, NET_AF_INET6 };
	struct net_sockaddr_storage peer;

	ARG_UNUSED(fixture);

	notify_type = COAP_TYPE_NON_CON;
	notify_code = COAP_RESPONSE_CODE_CONTENT;

	ARRAY_FOR_EACH(families, i) {
		peer_sockaddr(families[i], &peer);
		(void)coap_resource_remove_observer_by_addr(obs_resource(families[i]),
							    net_sad(&peer));
	}
}

ZTEST(coap_server_iface, test_v4_error_notify_on_register_iface)
{
	check_error_notify_iface(NET_AF_INET, service_v4_port);
}

ZTEST(coap_server_iface, test_v6_error_notify_on_register_iface)
{
	check_error_notify_iface(NET_AF_INET6, service_v6_port);
}

ZTEST(coap_server_iface, test_v4_unbound_observer_from_other_request)
{
	check_unbound_observer_from_other_request(NET_AF_INET, service_v4_port);
}

ZTEST(coap_server_iface, test_v6_unbound_observer_from_other_request)
{
	check_unbound_observer_from_other_request(NET_AF_INET6, service_v6_port);
}

ZTEST_SUITE(coap_server_iface, NULL, setup, NULL, after, NULL);

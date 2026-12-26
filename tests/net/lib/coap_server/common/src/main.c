/*
 * Copyright (c) 2023 Basalte bv
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#include <zephyr/ztest.h>
#include <zephyr/net/coap_service.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/socket.h>
#include <zephyr/net/tls_credentials.h>
#include <zephyr/sys/byteorder.h>

#include "sockets_internal.h"

extern const k_tid_t coap_server_id;

static int coap_method1(struct coap_resource *resource, struct coap_packet *request,
			struct net_sockaddr *addr, net_socklen_t addr_len)
{
	ARG_UNUSED(resource);
	ARG_UNUSED(request);
	ARG_UNUSED(addr);
	ARG_UNUSED(addr_len);

	return -ENOSYS;
}

static int coap_method2(struct coap_resource *resource, struct coap_packet *request,
			struct net_sockaddr *addr, net_socklen_t addr_len)
{
	ARG_UNUSED(resource);
	ARG_UNUSED(request);
	ARG_UNUSED(addr);
	ARG_UNUSED(addr_len);

	return -ENOSYS;
}

static const uint16_t service_A_port = 4242;
COAP_SERVICE_DEFINE(service_A, "a.service.com", &service_A_port, COAP_SERVICE_AUTOSTART);

static const char * const resource_0_path[] = { "res0", NULL };
COAP_RESOURCE_DEFINE(resource_0, service_A, {
	.path = resource_0_path,
	.get = coap_method1,
	.put = coap_method2,
});

static int coap_ping_get(struct coap_resource *resource, struct coap_packet *request,
			 struct net_sockaddr *addr, net_socklen_t addr_len);

static const char * const resource_1_path[] = { "res1", NULL };
COAP_RESOURCE_DEFINE(resource_1, service_A, {
	.path = resource_1_path,
	.get = coap_ping_get,
	.post = coap_method1,
});

static uint16_t service_B_port;
COAP_SERVICE_DEFINE(service_B, "b.service.com", &service_B_port, 0);

static const char * const resource_2_path[] = { "res2", "sub", NULL };
COAP_RESOURCE_DEFINE(resource_2, service_B, {
	.path = resource_2_path,
	.get = coap_method2,
	.put = coap_method1,
});

static const char * const resource_3_path[] = { "res3", "+", NULL };
COAP_RESOURCE_DEFINE(resource_3, service_B, {
	.path = resource_3_path,
	.post = coap_method2,
});

static const uint16_t service_C_port = 5959;
#ifdef CONFIG_NET_SOCKETS_ENABLE_DTLS
static const sec_tag_t sec_tag_list[] = { 1 };

COAPS_SERVICE_DEFINE(service_C, "192.168.1.1", &service_C_port, 0, sec_tag_list,
		     sizeof(sec_tag_list));

#else

COAP_SERVICE_DEFINE(service_C, "192.168.1.1", &service_C_port, 0);
#endif /* CONFIG_NET_SOCKETS_ENABLE_DTLS */

static const char * const resource_4_path[] = { "res4", "*", NULL };
COAP_RESOURCE_DEFINE(resource_4, service_C, {
	.path = resource_4_path,
	.get = coap_method1,
});

/* Replies to a GET with a piggybacked 2.05 response. */
static int coap_ping_get(struct coap_resource *resource, struct coap_packet *request,
			 struct net_sockaddr *addr, net_socklen_t addr_len)
{
	uint8_t data[32];
	uint8_t token[COAP_TOKEN_MAX_LEN];
	uint8_t tkl = coap_header_get_token(request, token);
	struct coap_packet response;
	int ret;

	ret = coap_packet_init(&response, data, sizeof(data), COAP_VERSION_1, COAP_TYPE_ACK,
			       tkl, token, COAP_RESPONSE_CODE_CONTENT,
			       coap_header_get_id(request));
	if (ret < 0) {
		return ret;
	}

	return coap_resource_send(resource, &response, addr, addr_len, NULL);
}

static const uint16_t service_D_port = 5700;
COAP_SERVICE_DEFINE(service_D, "127.0.0.1", &service_D_port, COAP_SERVICE_AUTOSTART);

static const char * const resource_ping_path[] = { "ping", NULL };
COAP_RESOURCE_DEFINE(resource_ping, service_D, {
	.path = resource_ping_path,
	.get = coap_ping_get,
});

ZTEST(coap_service, test_COAP_SERVICE_DEFINE)
{
	zassert_ok(strcmp(service_A.host, "a.service.com"));
	zassert_equal(service_A.port, &service_A_port);
	zassert_equal(*service_A.port, 4242);
	zassert_equal(service_A.sec_tag_list, NULL);
	zassert_equal(service_A.sec_tag_list_size, 0);

	zassert_ok(strcmp(service_B.host, "b.service.com"));
	zassert_equal(service_B.port, &service_B_port);
	zassert_equal(*service_B.port, 0);
	zassert_equal(service_B.sec_tag_list, NULL);
	zassert_equal(service_B.sec_tag_list_size, 0);

	zassert_ok(strcmp(service_C.host, "192.168.1.1"));
	zassert_equal(service_C.port, &service_C_port);
	zassert_equal(*service_C.port, 5959);

#ifdef CONFIG_NET_SOCKETS_ENABLE_DTLS
	zassert_equal(service_C.sec_tag_list, sec_tag_list);
	zassert_equal(service_C.sec_tag_list_size, sizeof(sec_tag_list));
#else
	zassert_equal(service_C.sec_tag_list, NULL);
	zassert_equal(service_C.sec_tag_list_size, 0);
#endif
}

ZTEST(coap_service, test_COAP_SERVICE_COUNT)
{
	size_t n_svc;

	n_svc = 4273;
	COAP_SERVICE_COUNT(&n_svc);
	zassert_equal(n_svc, 4);
}

ZTEST(coap_service, test_COAP_SERVICE_RESOURCE_COUNT)
{
	zassert_equal(COAP_SERVICE_RESOURCE_COUNT(&service_A), 2);
	zassert_equal(COAP_SERVICE_RESOURCE_COUNT(&service_B), 2);
	zassert_equal(COAP_SERVICE_RESOURCE_COUNT(&service_C), 1);
	zassert_equal(COAP_SERVICE_RESOURCE_COUNT(&service_D), 1);
}

ZTEST(coap_service, test_COAP_SERVICE_HAS_RESOURCE)
{
	zassert_true(COAP_SERVICE_HAS_RESOURCE(&service_A, &resource_0));
	zassert_true(COAP_SERVICE_HAS_RESOURCE(&service_A, &resource_1));
	zassert_false(COAP_SERVICE_HAS_RESOURCE(&service_A, &resource_2));
	zassert_false(COAP_SERVICE_HAS_RESOURCE(&service_A, &resource_3));

	zassert_false(COAP_SERVICE_HAS_RESOURCE(&service_B, &resource_0));
	zassert_false(COAP_SERVICE_HAS_RESOURCE(&service_B, &resource_1));
	zassert_true(COAP_SERVICE_HAS_RESOURCE(&service_B, &resource_2));
	zassert_true(COAP_SERVICE_HAS_RESOURCE(&service_B, &resource_3));

	zassert_false(COAP_SERVICE_HAS_RESOURCE(&service_C, &resource_0));
	zassert_true(COAP_SERVICE_HAS_RESOURCE(&service_C, &resource_4));
}

ZTEST(coap_service, test_COAP_SERVICE_FOREACH)
{
	size_t n_svc = 0;
	size_t have_service_A = 0;
	size_t have_service_B = 0;
	size_t have_service_C = 0;
	size_t have_service_D = 0;

	COAP_SERVICE_FOREACH(svc) {
		if (svc == &service_A) {
			have_service_A = 1;
			zassert_equal(svc->flags & COAP_SERVICE_AUTOSTART, COAP_SERVICE_AUTOSTART);
		} else if (svc == &service_B) {
			have_service_B = 1;
			zassert_equal(svc->flags & COAP_SERVICE_AUTOSTART, 0);
		} else if (svc == &service_C) {
			have_service_C = 1;
			zassert_equal(svc->flags & COAP_SERVICE_AUTOSTART, 0);
		} else if (svc == &service_D) {
			have_service_D = 1;
			zassert_equal(svc->flags & COAP_SERVICE_AUTOSTART, COAP_SERVICE_AUTOSTART);
		} else {
			zassert_unreachable("svc (%p) not equal to &service_A (%p), &service_B "
					    "(%p), &service_C (%p), or &service_D (%p)",
					    svc, &service_A, &service_B, &service_C, &service_D);
		}

		n_svc++;
	}

	zassert_equal(n_svc, 4);
	zassert_equal(have_service_A + have_service_B + have_service_C + have_service_D, n_svc);
}

ZTEST(coap_service, test_COAP_RESOURCE_FOREACH)
{
	size_t first_res, second_res, n_res;

	n_res = 0;
	first_res = 0;
	second_res = 0;
	COAP_RESOURCE_FOREACH(service_A, res) {
		if (res == &resource_0) {
			first_res = 1;
		} else if (res == &resource_1) {
			second_res = 1;
		} else {
			zassert_unreachable(
				"res (%p) not equal to &resource_0 (%p) or &resource_1 (%p)", res,
				&resource_0, &resource_1);
		}

		n_res++;
	}

	zassert_equal(n_res, 2);
	zassert_equal(first_res + second_res, n_res);

	n_res = 0;
	first_res = 0;
	second_res = 0;
	COAP_RESOURCE_FOREACH(service_B, res) {
		if (res == &resource_2) {
			first_res = 1;
		} else if (res == &resource_3) {
			second_res = 1;
		} else {
			zassert_unreachable(
				"res (%p) not equal to &resource_2 (%p) or &resource_3 (%p)", res,
				&resource_2, &resource_3);
		}

		n_res++;
	}

	zassert_equal(n_res, 2);
	zassert_equal(first_res + second_res, n_res);

	n_res = 0;
	first_res = 0;
	second_res = 0;
	COAP_RESOURCE_FOREACH(service_C, res) {
		if (res == &resource_4) {
			first_res = 1;
		} else {
			zassert_unreachable(
				"res (%p) not equal to &resource_4 (%p)", res, &resource_4);
		}
		n_res++;
	}

	zassert_equal(n_res, 1);
	zassert_equal(first_res + second_res, n_res);
}

ZTEST(coap_service, test_COAP_SERVICE_FOREACH_RESOURCE)
{
	size_t first_res, second_res, n_res;

	n_res = 0;
	first_res = 0;
	second_res = 0;
	COAP_SERVICE_FOREACH_RESOURCE(&service_A, res) {
		if (res == &resource_0) {
			first_res = 1;
		} else if (res == &resource_1) {
			second_res = 1;
		} else {
			zassert_unreachable(
				"res (%p) not equal to &resource_0 (%p) or &resource_1 (%p)", res,
				&resource_0, &resource_1);
		}

		n_res++;
	}

	zassert_equal(n_res, 2);
	zassert_equal(first_res + second_res, n_res);

	n_res = 0;
	first_res = 0;
	second_res = 0;
	COAP_SERVICE_FOREACH_RESOURCE(&service_B, res) {
		if (res == &resource_2) {
			first_res = 1;
		} else if (res == &resource_3) {
			second_res = 1;
		} else {
			zassert_unreachable(
				"res (%p) not equal to &resource_2 (%p) or &resource_3 (%p)", res,
				&resource_2, &resource_3);
		}

		n_res++;
	}

	zassert_equal(n_res, 2);
	zassert_equal(first_res + second_res, n_res);

	n_res = 0;
	first_res = 0;
	second_res = 0;
	COAP_SERVICE_FOREACH_RESOURCE(&service_C, res) {
		if (res == &resource_4) {
			first_res = 1;
		} else {
			zassert_unreachable(
				"res (%p) not equal to &resource_4 (%p)", res, &resource_4);
		}
		n_res++;
	}

	zassert_equal(n_res, 1);
	zassert_equal(first_res + second_res, n_res);
}

ZTEST(coap_service, test_COAP_RESOURCE_DEFINE)
{
	COAP_SERVICE_FOREACH_RESOURCE(&service_A, res) {
		if (res == &resource_0) {
			zassert_ok(strcmp(res->path[0], "res0"));
			zassert_equal(res->get, coap_method1);
			zassert_equal(res->put, coap_method2);
		} else if (res == &resource_1) {
			zassert_ok(strcmp(res->path[0], "res1"));
			zassert_equal(res->post, coap_method1);
		} else {
			zassert_unreachable(
				"res (%p) not equal to &resource_0 (%p) or &resource_1 (%p)", res,
				&resource_0, &resource_1);
		}
	}

	COAP_SERVICE_FOREACH_RESOURCE(&service_B, res) {
		if (res == &resource_2) {
			zassert_ok(strcmp(res->path[0], "res2"));
			zassert_ok(strcmp(res->path[1], "sub"));
			zassert_equal(res->get, coap_method2);
			zassert_equal(res->put, coap_method1);
		} else if (res == &resource_3) {
			zassert_ok(strcmp(res->path[0], "res3"));
			zassert_ok(strcmp(res->path[1], "+"));
			zassert_equal(res->post, coap_method2);
		} else {
			zassert_unreachable(
				"res (%p) not equal to &resource_2 (%p) or &resource_3 (%p)", res,
				&resource_2, &resource_3);
		}
	}

	COAP_SERVICE_FOREACH_RESOURCE(&service_C, res) {
		if (res == &resource_4) {
			zassert_ok(strcmp(res->path[0], "res4"));
			zassert_ok(strcmp(res->path[1], "*"));
			zassert_equal(res->get, coap_method1);
			zassert_equal(res->put, NULL);
		} else {
			zassert_unreachable(
				"res (%p) not equal to &resource_4 (%p)", res, &resource_4);
		}
	}
}

/*
 * Regression test: a confirmable message whose retransmission fails to send
 * (for example the network interface goes down while awaiting the ACK) must
 * not trip an assertion in the CoAP server thread; it used to kernel-panic
 * with ASSERTION FAIL [ret == pending->len] once zsock_sendto() returned
 * -ENETDOWN.
 */
ZTEST(coap_service, test_retransmit_send_failure_no_assert)
{
	struct net_if *iface = net_if_get_default();
	struct coap_transmission_parameters params = coap_get_transmission_parameters();
	struct net_sockaddr_in6 dst = {
		.sin6_family = NET_AF_INET6,
		.sin6_port = net_htons(5684),
	};
	struct coap_packet cpkt;
	uint8_t buf[64];

	zassert_equal(zsock_inet_pton(NET_AF_INET6, "::1", &dst.sin6_addr), 1);

	/* Wait for the CoAP service to start */
	for (int i = 0; i < 100 && coap_service_is_running(&service_A) != 1; i++) {
		k_sleep(K_MSEC(10));
	}
	zassert_equal(coap_service_is_running(&service_A), 1);

	/* Use short retransmission timeouts so the test finishes quickly */
	params.ack_timeout = 50;
	params.coap_backoff_percent = 200;
	params.max_retransmission = 2;

	zassert_ok(coap_packet_init(&cpkt, buf, sizeof(buf), COAP_VERSION_1, COAP_TYPE_CON, 0,
				    NULL, COAP_METHOD_GET, coap_next_id()));

	/* Sending a confirmable packet queues it for retransmission */
	zassert_ok(coap_service_send(&service_A, &cpkt, (struct net_sockaddr *)&dst,
				     sizeof(dst), &params));

	/* Take the interface down so the pending retransmissions fail to send */
	zassert_ok(net_if_down(iface));

	/* Let the whole retransmission schedule expire while the interface is
	 * down; each attempt fails with -ENETDOWN in the CoAP server thread.
	 */
	k_sleep(K_MSEC(500));

	zassert_ok(net_if_up(iface));
}

/* An observer is keyed by its endpoint and its token, and an empty token is
 * a token like any other: a client that registers with one has to be
 * notified, and has to be able to deregister again. RFC 7641 section 4.1.
 */
ZTEST(coap_service, test_observe_with_empty_token)
{
	struct net_sockaddr_in6 peer = {
		.sin6_family = NET_AF_INET6,
		.sin6_port = net_htons(5683),
	};
	struct coap_packet request;
	uint8_t buf[64];

	zassert_equal(zsock_inet_pton(NET_AF_INET6, "::1", &peer.sin6_addr), 1);

	/* A GET with the Observe option set to 0 and no token registers. */
	zassert_ok(coap_packet_init(&request, buf, sizeof(buf), COAP_VERSION_1, COAP_TYPE_CON,
				    0, NULL, COAP_METHOD_GET, coap_next_id()));
	zassert_ok(coap_append_option_int(&request, COAP_OPTION_OBSERVE, 0));

	zassert_equal(coap_resource_parse_observe(&resource_0, &request,
						  (struct net_sockaddr *)&peer),
		      0, "an observer with an empty token was not registered");

	/* The same again is a refresh, not a second observer. */
	zassert_equal(coap_resource_parse_observe(&resource_0, &request,
						  (struct net_sockaddr *)&peer),
		      0, "a refresh with an empty token was not accepted");

	/* The Observe option set to 1 deregisters that same observer. */
	zassert_ok(coap_packet_init(&request, buf, sizeof(buf), COAP_VERSION_1, COAP_TYPE_CON,
				    0, NULL, COAP_METHOD_GET, coap_next_id()));
	zassert_ok(coap_append_option_int(&request, COAP_OPTION_OBSERVE, 1));

	zassert_equal(coap_resource_parse_observe(&resource_0, &request,
						  (struct net_sockaddr *)&peer),
		      1, "the observer with an empty token was not removed");

	zassert_equal(coap_resource_parse_observe(&resource_0, &request,
						  (struct net_sockaddr *)&peer),
		      -ENOENT, "a removed observer was found again");
}

/* A reply to an IPv4 request is sent with an IP_PKTINFO control message, which
 * is smaller than the control buffer the server reserves for IPV6_PKTINFO.
 * On 64-bit targets the server thread used to spin forever in the stack on the
 * unused tail of that buffer and never answered.
 */
ZTEST(coap_service, test_ipv4_request_gets_reply)
{
	struct net_sockaddr_in dst = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(5700),
	};
	struct zsock_pollfd pfd;
	struct coap_packet request;
	uint8_t buf[64];
	uint8_t rsp[64];
	int sock;
	ssize_t len;

	zassert_equal(zsock_inet_pton(NET_AF_INET, "127.0.0.1", &dst.sin_addr), 1);

	for (int i = 0; i < 100 && coap_service_is_running(&service_D) != 1; i++) {
		k_sleep(K_MSEC(10));
	}
	zassert_equal(coap_service_is_running(&service_D), 1);

	zassert_ok(coap_packet_init(&request, buf, sizeof(buf), COAP_VERSION_1, COAP_TYPE_CON,
				    0, NULL, COAP_METHOD_GET, coap_next_id()));
	zassert_ok(coap_packet_append_option(&request, COAP_OPTION_URI_PATH, "ping", 4));

	sock = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(sock >= 0);

	len = zsock_sendto(sock, request.data, request.offset, 0,
			   (struct net_sockaddr *)&dst, sizeof(dst));
	zassert_equal(len, request.offset);

	pfd.fd = sock;
	pfd.events = ZSOCK_POLLIN;
	zassert_equal(zsock_poll(&pfd, 1, 1000), 1, "no reply to an IPv4 request");

	len = zsock_recv(sock, rsp, sizeof(rsp), 0);
	zassert_true(len >= 4, "short reply");
	zassert_equal(rsp[1], COAP_RESPONSE_CODE_CONTENT);

	zsock_close(sock);
}

#define SERVICE_WAIT_TRIES 100U
#define SERVICE_WAIT_MS 10U

static void wait_for_service(const struct coap_service *service, int running)
{
	for (unsigned int i = 0U;
	     (i < SERVICE_WAIT_TRIES) && (coap_service_is_running(service) != running); i++) {
		(void)k_sleep(K_MSEC(SERVICE_WAIT_MS));
	}
}

#define PENDING_ACK_TIMEOUT_MS 100U
#define PENDING_RECV_TIMEOUT_MS 1000
#define NO_REPLY_TIMEOUT_MS 300

static const struct net_sockaddr_in6 service_A_addr = {
	.sin6_family = NET_AF_INET6,
	.sin6_port = net_htons(4242),
	.sin6_addr = NET_IN6ADDR_LOOPBACK_INIT,
};

/* Client sockets of the running test, closed when it ends. */
static int client_socks[2] = { -1, -1 };

/* Opens a client socket on the loopback address and reports its endpoint. */
static int open_client(struct net_sockaddr_in6 *addr)
{
	net_socklen_t addr_len = sizeof(*addr);
	int *slot = NULL;
	int sock;

	ARRAY_FOR_EACH_PTR(client_socks, client_sock) {
		if (*client_sock < 0) {
			slot = client_sock;
			break;
		}
	}

	zassert_not_null(slot, "too many client sockets");

	*addr = (struct net_sockaddr_in6){
		.sin6_family = NET_AF_INET6,
		.sin6_addr = NET_IN6ADDR_LOOPBACK_INIT,
	};

	sock = zsock_socket(NET_AF_INET6, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(sock >= 0, "socket() failed");
	*slot = sock;
	zassert_ok(zsock_bind(sock, (struct net_sockaddr *)addr, sizeof(*addr)));
	zassert_ok(zsock_getsockname(sock, (struct net_sockaddr *)addr, &addr_len));

	return sock;
}

/* Has service_A send a Confirmable message to a client, returns its ID. */
static uint16_t send_confirmable(const struct net_sockaddr_in6 *dst)
{
	struct coap_transmission_parameters params = coap_get_transmission_parameters();
	uint16_t id = coap_next_id();
	struct coap_packet cpkt;
	uint8_t buf[16];

	params.ack_timeout = PENDING_ACK_TIMEOUT_MS;
	params.coap_backoff_percent = 200;
	params.max_retransmission = 3;

	zassert_ok(coap_packet_init(&cpkt, buf, sizeof(buf), COAP_VERSION_1, COAP_TYPE_CON, 0,
				    NULL, COAP_RESPONSE_CODE_CONTENT, id));
	zassert_ok(coap_service_send(&service_A, &cpkt, (const struct net_sockaddr *)dst,
				     sizeof(*dst), &params));

	return id;
}

/* Sends a message with no token, options or payload to service_A. */
static void send_header_only(int sock, uint8_t type, uint8_t code, uint16_t id)
{
	struct coap_packet cpkt;
	uint8_t buf[4];

	zassert_ok(coap_packet_init(&cpkt, buf, sizeof(buf), COAP_VERSION_1, type, 0, NULL, code,
				    id));
	zassert_equal(zsock_sendto(sock, cpkt.data, cpkt.offset, 0,
				   (const struct net_sockaddr *)&service_A_addr,
				   sizeof(service_A_addr)),
		      cpkt.offset);
}

static void send_empty(int sock, uint8_t type, uint16_t id)
{
	send_header_only(sock, type, COAP_CODE_EMPTY, id);
}

/* Registers or deregisters an observer of resource_0, depending on the value of
 * the Observe option.
 */
static int observe_resource_0(const struct net_sockaddr_in6 *addr, uint32_t observe)
{
	struct coap_packet request;
	uint8_t buf[16];

	zassert_ok(coap_packet_init(&request, buf, sizeof(buf), COAP_VERSION_1, COAP_TYPE_CON,
				    0, NULL, COAP_METHOD_GET, coap_next_id()));
	zassert_ok(coap_append_option_int(&request, COAP_OPTION_OBSERVE, observe));

	return coap_resource_parse_observe(&resource_0, &request,
					   (const struct net_sockaddr *)addr);
}

/* Whether a message of the given type and ID arrives on the socket in time.
 * Other messages that arrive meanwhile are dropped.
 */
static bool message_received(int sock, uint8_t type, uint16_t id)
{
	k_timepoint_t end = sys_timepoint_calc(K_MSEC(PENDING_RECV_TIMEOUT_MS));
	struct zsock_pollfd pfd = {
		.fd = sock,
		.events = ZSOCK_POLLIN,
	};
	struct coap_packet cpkt;
	uint8_t buf[64];
	ssize_t len;

	while (zsock_poll(&pfd, 1, k_ticks_to_ms_ceil32(sys_timepoint_timeout(end).ticks)) == 1) {
		len = zsock_recv(sock, buf, sizeof(buf), 0);
		if (len < 0 || coap_packet_parse(&cpkt, buf, len, NULL, 0) < 0) {
			return false;
		}

		if (coap_header_get_type(&cpkt) == type && coap_header_get_id(&cpkt) == id) {
			return true;
		}
	}

	return false;
}

/* Whether any message arrives on the socket in a short while. */
static bool any_message_received(int sock)
{
	struct zsock_pollfd pfd = {
		.fd = sock,
		.events = ZSOCK_POLLIN,
	};
	uint8_t buf[64];

	if (zsock_poll(&pfd, 1, NO_REPLY_TIMEOUT_MS) != 1) {
		return false;
	}

	(void)zsock_recv(sock, buf, sizeof(buf), 0);

	return true;
}

/* RFC 7252, section 4.4: an Acknowledgment or Reset matches a Confirmable
 * message by its message ID and by the endpoint the message was sent to. One
 * with the right message ID from another endpoint leaves the retransmissions
 * running, the one from the recipient stops them.
 */
static void test_empty_from_other_endpoint(uint8_t type)
{
	struct net_sockaddr_in6 recipient_addr;
	struct net_sockaddr_in6 other_addr;
	int recipient;
	int other;
	uint16_t id;

	wait_for_service(&service_A, 1);
	zassert_equal(coap_service_is_running(&service_A), 1);

	recipient = open_client(&recipient_addr);
	other = open_client(&other_addr);

	id = send_confirmable(&recipient_addr);
	zassert_true(message_received(recipient, COAP_TYPE_CON, id),
		     "the message did not arrive");

	send_empty(other, type, id);
	zassert_true(message_received(recipient, COAP_TYPE_CON, id),
		     "another endpoint stopped the retransmissions");

	send_empty(recipient, type, id);
	zassert_false(message_received(recipient, COAP_TYPE_CON, id),
		      "the recipient did not stop the retransmissions");
}

ZTEST(coap_service, test_ack_from_other_endpoint)
{
	test_empty_from_other_endpoint(COAP_TYPE_ACK);
}

ZTEST(coap_service, test_reset_from_other_endpoint)
{
	test_empty_from_other_endpoint(COAP_TYPE_RESET);
}

/* The message ID of a request is chosen by the client, so it may be the same
 * as that of a Confirmable message the server is waiting on from that client.
 * The request is served, and the message stays pending.
 */
ZTEST(coap_service, test_request_with_pending_message_id)
{
	struct net_sockaddr_in6 recipient_addr;
	struct coap_packet request;
	uint8_t buf[32];
	int recipient;
	uint16_t id;

	wait_for_service(&service_A, 1);
	zassert_equal(coap_service_is_running(&service_A), 1);

	recipient = open_client(&recipient_addr);

	id = send_confirmable(&recipient_addr);
	zassert_true(message_received(recipient, COAP_TYPE_CON, id),
		     "the message did not arrive");

	zassert_ok(coap_packet_init(&request, buf, sizeof(buf), COAP_VERSION_1, COAP_TYPE_CON,
				    0, NULL, COAP_METHOD_GET, id));
	zassert_ok(coap_packet_append_option(&request, COAP_OPTION_URI_PATH, "res1", 4));
	zassert_equal(zsock_sendto(recipient, request.data, request.offset, 0,
				   (const struct net_sockaddr *)&service_A_addr,
				   sizeof(service_A_addr)),
		      request.offset);

	zassert_true(message_received(recipient, COAP_TYPE_ACK, id),
		     "the request was not served");
	zassert_true(message_received(recipient, COAP_TYPE_CON, id),
		     "the request stopped the retransmissions");

	send_empty(recipient, COAP_TYPE_ACK, id);
	zassert_false(message_received(recipient, COAP_TYPE_CON, id),
		      "the recipient did not stop the retransmissions");
}

/* RFC 7252, section 4.2: an Acknowledgment that carries a request or a code of
 * a reserved class, and a Reset that is not Empty, are silently ignored. They
 * leave the retransmissions of the Confirmable message running.
 */
ZTEST(coap_service, test_invalid_ack_or_reset_ignored)
{
	static const struct {
		uint8_t type;
		uint8_t code;
	} invalid[] = {
		{ COAP_TYPE_ACK, COAP_METHOD_GET },
		{ COAP_TYPE_ACK, COAP_MAKE_RESPONSE_CODE(1, 0) },
		{ COAP_TYPE_ACK, COAP_MAKE_RESPONSE_CODE(7, 0) },
		{ COAP_TYPE_RESET, COAP_RESPONSE_CODE_CONTENT },
		{ COAP_TYPE_RESET, COAP_MAKE_RESPONSE_CODE(7, 0) },
	};
	struct net_sockaddr_in6 recipient_addr;
	int recipient;
	uint16_t id;

	wait_for_service(&service_A, 1);
	zassert_equal(coap_service_is_running(&service_A), 1);

	recipient = open_client(&recipient_addr);

	ARRAY_FOR_EACH_PTR(invalid, msg) {
		id = send_confirmable(&recipient_addr);
		zassert_true(message_received(recipient, COAP_TYPE_CON, id),
			     "the message did not arrive");

		zassert_equal(observe_resource_0(&recipient_addr, 0U), 0,
			      "the observer was not registered");

		send_header_only(recipient, msg->type, msg->code, id);
		zexpect_true(message_received(recipient, COAP_TYPE_CON, id),
			     "type %u code 0x%02x stopped the retransmissions", msg->type,
			     msg->code);
		zexpect_equal(observe_resource_0(&recipient_addr, 1U), 1,
			      "type %u code 0x%02x removed the observer", msg->type, msg->code);

		send_empty(recipient, COAP_TYPE_ACK, id);
		zexpect_false(message_received(recipient, COAP_TYPE_CON, id),
			      "the recipient did not stop the retransmissions");
	}

	id = send_confirmable(&recipient_addr);
	zassert_true(message_received(recipient, COAP_TYPE_CON, id), "the message did not arrive");
	zassert_equal(observe_resource_0(&recipient_addr, 0U), 0,
		      "the observer was not registered");

	send_empty(recipient, COAP_TYPE_RESET, id);
	zexpect_false(message_received(recipient, COAP_TYPE_CON, id),
		      "the Reset did not stop the retransmissions");
	zexpect_equal(observe_resource_0(&recipient_addr, 1U), -ENOENT,
		      "the Reset did not remove the observer");
}

/* RFC 7252, section 4.2: a Confirmable message that is Empty (a CoAP ping),
 * carries a response or has a code of a reserved class is rejected with a
 * Reset. Section 4.3: a Non-confirmable one is ignored. A request with an
 * unknown method is still a request and gets an error response.
 */
ZTEST(coap_service, test_non_request_rejected)
{
	static const uint8_t codes[] = {
		COAP_CODE_EMPTY,
		COAP_RESPONSE_CODE_CONTENT,
		COAP_MAKE_RESPONSE_CODE(1, 0),
		COAP_MAKE_RESPONSE_CODE(7, 0),
	};
	struct net_sockaddr_in6 client_addr;
	int client;
	uint16_t id;

	wait_for_service(&service_A, 1);
	zassert_equal(coap_service_is_running(&service_A), 1);

	client = open_client(&client_addr);

	ARRAY_FOR_EACH_PTR(codes, code) {
		id = coap_next_id();
		send_header_only(client, COAP_TYPE_CON, *code, id);
		zexpect_true(message_received(client, COAP_TYPE_RESET, id),
			     "no Reset for a Confirmable message with code 0x%02x", *code);

		send_header_only(client, COAP_TYPE_NON_CON, *code, coap_next_id());
		zexpect_false(any_message_received(client),
			      "a Non-confirmable message with code 0x%02x got a reply", *code);
	}

	id = coap_next_id();
	send_header_only(client, COAP_TYPE_CON, 0x1f, id);
	zexpect_true(message_received(client, COAP_TYPE_ACK, id),
		     "a request with an unknown method got no error response");
}

ZTEST(coap_service, test_socket_error_is_cleared)
{
	int prio = k_thread_priority_get(coap_server_id);
	struct zsock_pollfd pfd = {.events = ZSOCK_POLLIN};
	struct net_sockaddr_in6 client_addr;
	int client, stop_ret, start_ret;
	struct net_context *ctx;
	uint16_t id;
	bool replied;

	wait_for_service(&service_A, 1);
	wait_for_service(&service_D, 1);
	client = open_client(&client_addr);
	pfd.fd = service_A.data->sock_fd;
	ctx = zvfs_get_fd_obj(pfd.fd, NULL, 0);
	zassert_not_null(ctx, "no context for socket %d", pfd.fd);

	k_thread_priority_set(coap_server_id, K_PRIO_PREEMPT(0));
	k_msleep(10);

	(void)k_mutex_lock(ctx->cond.lock, K_FOREVER);
	sock_set_error(ctx, ENOTCONN);
	(void)k_mutex_unlock(ctx->cond.lock);

	stop_ret = coap_service_stop(&service_D);
	id = coap_next_id();
	send_empty(client, COAP_TYPE_CON, id);
	replied = message_received(client, COAP_TYPE_RESET, id);
	(void)zsock_poll(&pfd, 1, 0);

	(void)k_mutex_lock(ctx->cond.lock, K_FOREVER);
	ctx->sock_error = 0;
	sock_set_flag(ctx, SOCK_ERROR, 0);
	(void)k_mutex_unlock(ctx->cond.lock);
	start_ret = coap_service_start(&service_D);
	k_thread_priority_set(coap_server_id, prio);

	zexpect_ok(stop_ret);
	zexpect_ok(start_ret);
	zexpect_true(replied, "the server did not answer the ping");
	zexpect_equal(pfd.revents & ZSOCK_POLLERR, 0, "the error was not read, revents 0x%x",
		      pfd.revents);
}

#ifdef CONFIG_NET_SOCKETS_ENABLE_DTLS
#define PING_REPLY_TIMEOUT_MS 1000U

static const uint8_t service_C_psk[] = { 0x01, 0x02, 0x03, 0x04 };
static const char service_C_psk_id[] = "coap_server_test";

static bool ping_service_A(int sock, int timeout_ms)
{
	struct zsock_pollfd pfd = {
		.fd = sock,
		.events = ZSOCK_POLLIN,
	};
	struct coap_packet request;
	uint8_t buf[64];
	uint8_t rsp[64];
	ssize_t len;

	if (coap_packet_init(&request, buf, sizeof(buf), COAP_VERSION_1, COAP_TYPE_CON, 0, NULL,
			     COAP_METHOD_GET, coap_next_id()) != 0) {
		return false;
	}

	if (coap_packet_append_option(&request, COAP_OPTION_URI_PATH, "res1", 4) != 0) {
		return false;
	}

	if (zsock_sendto(sock, request.data, request.offset, 0,
			 (const struct net_sockaddr *)&service_A_addr,
			 sizeof(service_A_addr)) != request.offset) {
		return false;
	}

	if (zsock_poll(&pfd, 1, timeout_ms) != 1) {
		return false;
	}

	len = zsock_recv(sock, rsp, sizeof(rsp), 0);
	if (len < 4) {
		return false;
	}

	return rsp[1] == COAP_RESPONSE_CODE_CONTENT;
}

ZTEST(coap_service, test_dtls_service_in_full_poll_set)
{
	struct net_if *iface = net_if_get_default();
	struct net_in_addr service_C_addr;
	bool addr_added;
	bool replied = false;
	int psk_ret;
	int psk_id_ret;
	int stop_D_ret;
	int start_ret;
	int stop_ret;
	int restart_ret;
	int sock;

	zassert_equal(zsock_inet_pton(NET_AF_INET, "192.168.1.1", &service_C_addr), 1);
	addr_added = net_if_ipv4_addr_add(iface, &service_C_addr, NET_ADDR_MANUAL, 0) != NULL;
	psk_ret = tls_credential_add(sec_tag_list[0], TLS_CREDENTIAL_PSK, service_C_psk,
				     sizeof(service_C_psk));
	psk_id_ret = tls_credential_add(sec_tag_list[0], TLS_CREDENTIAL_PSK_ID, service_C_psk_id,
					strlen(service_C_psk_id));

	sock = zsock_socket(NET_AF_INET6, NET_SOCK_DGRAM, NET_IPPROTO_UDP);

	wait_for_service(&service_A, 1);
	wait_for_service(&service_D, 1);
	stop_D_ret = coap_service_stop(&service_D);
	start_ret = coap_service_start(&service_C);
	wait_for_service(&service_C, 1);
	if (sock >= 0) {
		replied = ping_service_A(sock, PING_REPLY_TIMEOUT_MS);
	}

	stop_ret = coap_service_stop(&service_C);

	if (sock >= 0) {
		(void)zsock_close(sock);
	}

	restart_ret = coap_service_start(&service_D);
	if (addr_added) {
		(void)net_if_ipv4_addr_rm(iface, &service_C_addr);
	}

	(void)tls_credential_delete(sec_tag_list[0], TLS_CREDENTIAL_PSK_ID);
	(void)tls_credential_delete(sec_tag_list[0], TLS_CREDENTIAL_PSK);

	zexpect_true(addr_added, "adding the address of service_C failed");
	zexpect_ok(psk_ret);
	zexpect_ok(psk_id_ret);
	zexpect_true(sock >= 0, "socket() failed");
	zexpect_ok(stop_D_ret);
	zexpect_ok(start_ret);
	zexpect_true(replied, "the plain service beside a DTLS service did not reply");
	zexpect_ok(stop_ret);
	zexpect_ok(restart_ret);
}
#endif /* CONFIG_NET_SOCKETS_ENABLE_DTLS */

/* RFC 7252, section 3: a message with an unknown version number is silently
 * ignored. The same request with version 1 is answered.
 */
ZTEST(coap_service, test_unknown_version_ignored)
{
	static const uint8_t versions[] = { 0U, 2U, 3U, COAP_VERSION_1 };
	struct net_sockaddr_in dst = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(5700),
	};
	struct zsock_pollfd pfd;
	struct coap_packet request;
	uint8_t buf[64];
	uint8_t rsp[64];
	int sock;
	ssize_t len;

	zassert_equal(zsock_inet_pton(NET_AF_INET, "127.0.0.1", &dst.sin_addr), 1);

	for (int i = 0; i < 100 && coap_service_is_running(&service_D) != 1; i++) {
		k_sleep(K_MSEC(10));
	}
	zassert_equal(coap_service_is_running(&service_D), 1);

	sock = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(sock >= 0);

	pfd.fd = sock;
	pfd.events = ZSOCK_POLLIN;

	ARRAY_FOR_EACH(versions, i) {
		zassert_ok(coap_packet_init(&request, buf, sizeof(buf), versions[i],
					    COAP_TYPE_CON, 0, NULL, COAP_METHOD_GET,
					    coap_next_id()));
		zassert_ok(coap_packet_append_option(&request, COAP_OPTION_URI_PATH, "ping", 4));

		len = zsock_sendto(sock, request.data, request.offset, 0,
				   (struct net_sockaddr *)&dst, sizeof(dst));
		zassert_equal(len, request.offset);

		if (versions[i] != COAP_VERSION_1) {
			zexpect_equal(zsock_poll(&pfd, 1, 200), 0,
				      "reply to a request with version %u", versions[i]);
			continue;
		}

		zassert_equal(zsock_poll(&pfd, 1, 1000), 1, "no reply to a request");

		len = zsock_recv(sock, rsp, sizeof(rsp), 0);
		zassert_true(len >= 4, "short reply");
		zexpect_equal(rsp[1], COAP_RESPONSE_CODE_CONTENT);
		zexpect_equal(sys_get_be16(&rsp[2]), coap_header_get_id(&request),
			      "reply is not for the version 1 request");
	}

	zsock_close(sock);
}

/* RFC 7252, sections 5.4.1 and 5.4.3: a critical option with a length outside
 * the defined range is treated like an unrecognized one. A Confirmable request
 * is answered with 4.02 (Bad Option) and a Non-confirmable request is rejected.
 */
ZTEST(coap_service, test_critical_option_invalid_length)
{
	static const struct {
		uint8_t type;
		uint8_t accept_len;
		uint8_t code;
	} requests[] = {
		{ COAP_TYPE_CON, 3U, COAP_RESPONSE_CODE_BAD_OPTION },
		{ COAP_TYPE_NON_CON, 3U, 0U },
		{ COAP_TYPE_CON, 2U, COAP_RESPONSE_CODE_CONTENT },
	};
	static const uint8_t accept[] = { 0x00, 0x00, 0x00 };
	struct net_sockaddr_in dst = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(5700),
	};
	struct zsock_pollfd pfd;
	struct coap_packet request;
	uint8_t buf[64];
	uint8_t rsp[64];
	int sock;
	ssize_t len;

	zassert_equal(zsock_inet_pton(NET_AF_INET, "127.0.0.1", &dst.sin_addr), 1);

	for (int i = 0; i < 100 && coap_service_is_running(&service_D) != 1; i++) {
		k_sleep(K_MSEC(10));
	}
	zassert_equal(coap_service_is_running(&service_D), 1);

	sock = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(sock >= 0);

	pfd.fd = sock;
	pfd.events = ZSOCK_POLLIN;

	ARRAY_FOR_EACH(requests, i) {
		zassert_ok(coap_packet_init(&request, buf, sizeof(buf), COAP_VERSION_1,
					    requests[i].type, 0, NULL, COAP_METHOD_GET,
					    coap_next_id()));
		zassert_ok(coap_packet_append_option(&request, COAP_OPTION_URI_PATH, "ping", 4));
		zassert_ok(coap_packet_append_option(&request, COAP_OPTION_ACCEPT, accept,
						     requests[i].accept_len));

		len = zsock_sendto(sock, request.data, request.offset, 0,
				   (struct net_sockaddr *)&dst, sizeof(dst));
		zassert_equal(len, request.offset);

		if (requests[i].code == 0U) {
			zexpect_equal(zsock_poll(&pfd, 1, 200), 0,
				      "reply to a rejected Non-confirmable request");
			continue;
		}

		zassert_equal(zsock_poll(&pfd, 1, 1000), 1, "no reply to request %zu", i);

		len = zsock_recv(sock, rsp, sizeof(rsp), 0);
		zassert_true(len >= 4, "short reply");
		zexpect_equal(rsp[0] & 0x30, COAP_TYPE_ACK << 4, "reply %zu is not an ACK", i);
		zexpect_equal(rsp[1], requests[i].code, "wrong code in reply %zu", i);
		zexpect_equal(sys_get_be16(&rsp[2]), coap_header_get_id(&request),
			      "reply %zu is for another request", i);
	}

	zsock_close(sock);
}

/* RFC 7252, section 5.4.5: a second Accept option is treated like an
 * unrecognized critical option, so the request gets 4.02 (Bad Option).
 */
ZTEST(coap_service, test_critical_option_repeated)
{
	static const uint8_t accept[] = { 0x00 };
	struct net_sockaddr_in dst = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(5700),
	};
	struct zsock_pollfd pfd;
	struct coap_packet request;
	uint8_t buf[64];
	uint8_t rsp[64];
	int sock;
	ssize_t len;

	zassert_equal(zsock_inet_pton(NET_AF_INET, "127.0.0.1", &dst.sin_addr), 1);

	for (int i = 0; i < 100 && coap_service_is_running(&service_D) != 1; i++) {
		k_sleep(K_MSEC(10));
	}
	zassert_equal(coap_service_is_running(&service_D), 1);

	sock = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(sock >= 0);

	zassert_ok(coap_packet_init(&request, buf, sizeof(buf), COAP_VERSION_1, COAP_TYPE_CON,
				    0, NULL, COAP_METHOD_GET, coap_next_id()));
	zassert_ok(coap_packet_append_option(&request, COAP_OPTION_URI_PATH, "ping", 4));
	zassert_ok(coap_packet_append_option(&request, COAP_OPTION_ACCEPT, accept,
					     sizeof(accept)));
	zassert_ok(coap_packet_append_option(&request, COAP_OPTION_ACCEPT, accept,
					     sizeof(accept)));

	len = zsock_sendto(sock, request.data, request.offset, 0,
			   (struct net_sockaddr *)&dst, sizeof(dst));
	zassert_equal(len, request.offset);

	pfd.fd = sock;
	pfd.events = ZSOCK_POLLIN;
	zassert_equal(zsock_poll(&pfd, 1, 1000), 1, "no reply to the request");

	len = zsock_recv(sock, rsp, sizeof(rsp), 0);
	zassert_true(len >= 4, "short reply");
	zexpect_equal(rsp[0] & 0x30, COAP_TYPE_ACK << 4, "reply is not an ACK");
	zexpect_equal(rsp[1], COAP_RESPONSE_CODE_BAD_OPTION);
	zexpect_equal(sys_get_be16(&rsp[2]), coap_header_get_id(&request),
		      "reply is for another request");

	zsock_close(sock);
}

/* What notify_resource_0() does to the first observer it is called for. */
enum notify_action {
	NOTIFY_REMOVE_BY_RESET,
	NOTIFY_REMOVE_BY_ADDR,
};

#define NOTIFY_OBSERVERS 3U
#define NOTIFY_RESET_WAIT_MS 100

static struct {
	enum notify_action action;
	int sock;
	uint16_t pending_id;
	size_t calls;
} notify_test;

static void notify_resource_0(struct coap_resource *resource, struct coap_observer *observer)
{
	if (notify_test.calls++ > 0U) {
		return;
	}

	if (notify_test.action == NOTIFY_REMOVE_BY_RESET) {
		/* The observer resets the pending message. The server thread is
		 * given the time to handle that, but must not remove the observer
		 * before the walk has ended.
		 */
		send_empty(notify_test.sock, COAP_TYPE_RESET, notify_test.pending_id);
		(void)k_sleep(K_MSEC(NOTIFY_RESET_WAIT_MS));
		zexpect_true(sys_slist_find(&resource->observers, &observer->list, NULL),
			     "the observer was removed during the walk");
	} else {
		zassert_ok(coap_resource_remove_observer_by_addr(resource,
								 net_sad(&observer->addr)));
	}
}

/* Registers the client and two more endpoints as observers of resource_0,
 * the client first, and calls coap_service_notify() on it.
 */
static void notify_with_removal(enum notify_action action)
{
	struct net_sockaddr_in6 addrs[NOTIFY_OBSERVERS];
	int ret;

	wait_for_service(&service_A, 1);
	zassert_equal(coap_service_is_running(&service_A), 1);

	notify_test.action = action;
	notify_test.calls = 0U;
	notify_test.sock = open_client(&addrs[0]);
	for (size_t i = 1U; i < ARRAY_SIZE(addrs); i++) {
		addrs[i] = addrs[0];
		addrs[i].sin6_port = net_htons(net_ntohs(addrs[0].sin6_port) + i);
	}

	ARRAY_FOR_EACH_PTR(addrs, addr) {
		zassert_equal(observe_resource_0(addr, 0U), 0, "the observer was not registered");
	}

	/* A Reset is accepted only for a pending message. */
	notify_test.pending_id = send_confirmable(&addrs[0]);
	zassert_true(message_received(notify_test.sock, COAP_TYPE_CON, notify_test.pending_id),
		     "the message did not arrive");

	resource_0.notify = notify_resource_0;
	ret = coap_service_notify(&service_A, &resource_0);
	resource_0.notify = NULL;

	/* Let a removal that waited for the walk finish. */
	(void)k_sleep(K_MSEC(NOTIFY_RESET_WAIT_MS));

	zexpect_ok(ret);
	zexpect_equal(notify_test.calls, NOTIFY_OBSERVERS,
		      "%zu of the %u observers were notified", notify_test.calls,
		      NOTIFY_OBSERVERS);
	zexpect_equal(observe_resource_0(&addrs[0], 1U), -ENOENT,
		      "the first observer was not removed");
	for (size_t i = 1U; i < ARRAY_SIZE(addrs); i++) {
		zexpect_equal(observe_resource_0(&addrs[i], 1U), 1,
			      "observer %zu was not registered any more", i);
	}

	if (action == NOTIFY_REMOVE_BY_ADDR) {
		send_empty(notify_test.sock, COAP_TYPE_ACK, notify_test.pending_id);
	}
}

/* The server thread may have to remove an observer, here on a Reset, while
 * another thread notifies the observers of its resource. The removal must wait
 * until the walk over them has ended, and all of them must be notified.
 */
ZTEST(coap_service, test_notify_with_concurrent_removal)
{
	notify_with_removal(NOTIFY_REMOVE_BY_RESET);
}

/* A resource is notified through the service that owns it, and only if it has
 * a notify callback.
 */
ZTEST(coap_service, test_service_notify_checks_resource)
{
	zassert_equal(coap_service_notify(&service_B, &resource_0), -EINVAL,
		      "a resource of another service was notified");
	zassert_equal(coap_service_notify(&service_A, &resource_0), -ENOENT,
		      "a resource without a notify callback was notified");
}

/* A notify callback may remove the observer it was called for. */
ZTEST(coap_service, test_notify_callback_removes_observer)
{
	notify_with_removal(NOTIFY_REMOVE_BY_ADDR);
}

static void coap_service_after(void *fixture)
{
	ARG_UNUSED(fixture);

	ARRAY_FOR_EACH_PTR(client_socks, client_sock) {
		if (*client_sock >= 0) {
			(void)zsock_close(*client_sock);
			*client_sock = -1;
		}
	}
}

ZTEST_SUITE(coap_service, NULL, NULL, NULL, coap_service_after, NULL);

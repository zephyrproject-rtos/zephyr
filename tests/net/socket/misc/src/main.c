/*
 * Copyright (c) 2019 Linaro Limited
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(net_test, CONFIG_NET_SOCKETS_LOG_LEVEL);

#include <stdio.h>
#include <zephyr/ztest_assert.h>
#include <zephyr/sys/sem.h>

#include <zephyr/net/net_log.h>
#include <zephyr/net/socket.h>
#include <zephyr/net/dummy.h>
#include <zephyr/sys/fdtable.h>

#include "net_private.h"

#include "../../socket_helpers.h"

ZTEST_USER(socket_misc_test_suite, test_gethostname)
{
	static ZTEST_BMEM char buf[80];
	int res;

	res = zsock_gethostname(buf, sizeof(buf));
	zassert_equal(res, 0, "");
	printk("%s\n", buf);
	zassert_equal(strcmp(buf, "ztest_hostname"), 0, "");
}

ZTEST_USER(socket_misc_test_suite, test_inet_pton)
{
	int res;
	uint8_t buf[32];

	res = zsock_inet_pton(NET_AF_INET, "127.0.0.1", buf);
	zassert_equal(res, 1, "");

	res = zsock_inet_pton(NET_AF_INET, "127.0.0.1a", buf);
	zassert_equal(res, 0, "");

	res = zsock_inet_pton(NET_AF_INET6, "a:b:c:d:0:1:2:3", buf);
	zassert_equal(res, 1, "");

	res = zsock_inet_pton(NET_AF_INET6, "::1", buf);
	zassert_equal(res, 1, "");

	res = zsock_inet_pton(NET_AF_INET6, "1::", buf);
	zassert_equal(res, 1, "");

	res = zsock_inet_pton(NET_AF_INET6, "a:b:c:d:0:1:2:3z", buf);
	zassert_equal(res, 0, "");

	res = zsock_inet_pton(NET_AF_INET, "192.0.2.400", buf);
	zassert_equal(res, 0, "");

	res = zsock_inet_pton(NET_AF_INET, "0.0", buf);
	zassert_equal(res, 0, "");

	res = zsock_inet_pton(NET_AF_INET, "0.1", buf);
	zassert_equal(res, 0, "");

	res = zsock_inet_pton(NET_AF_INET, "0", buf);
	zassert_equal(res, 0, "");

	res = zsock_inet_pton(NET_AF_INET, "1", buf);
	zassert_equal(res, 0, "");

	res = zsock_inet_pton(NET_AF_INET, "256", buf);
	zassert_equal(res, 0, "");

	res = zsock_inet_pton(NET_AF_INET, "00.0.0.0", buf);
	zassert_equal(res, 0, "");

	res = zsock_inet_pton(NET_AF_INET, "0.0.0.0", buf);
	zassert_equal(res, 1, "");

	res = zsock_inet_pton(NET_AF_INET, "0.0..0", buf);
	zassert_equal(res, 0, "");

	res = zsock_inet_pton(NET_AF_INET, "1.2.3.0.", buf);
	zassert_equal(res, 0, "");
}

#define TEST_MY_IPV4_ADDR "192.0.1.1"
#define TEST_PEER_IPV4_ADDR "192.0.2.2"
#define TEST_MY_IPV6_ADDR "2001:db8::1"
#define TEST_PEER_IPV6_ADDR "2001:db8::2"

static struct net_in6_addr my_ipv6_addr1 = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
					     0, 0, 0, 0, 0, 0, 0, 0x1 } } };
static struct net_in_addr my_ipv4_addr1 = { { { 192, 0, 1, 1 } } };

static struct net_in6_addr my_ipv6_addr2 = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
					     0, 0, 0, 0, 0, 0, 0, 0x2 } } };
static struct net_in_addr my_ipv4_addr2 = { { { 192, 0, 2, 2 } } };

static uint8_t lladdr1[] = { 0x01, 0x01, 0x01, 0x01, 0x01, 0x01 };
static uint8_t lladdr2[] = { 0x02, 0x02, 0x02, 0x02, 0x02, 0x02 };

struct dummy_context {
	struct net_if *iface;
	uint8_t *mac_address;
	struct net_in6_addr *ipv6_addr;
	struct net_in_addr *ipv4_addr;
};

static struct dummy_context dummy_data1 = {
	.mac_address = lladdr1,
	.ipv6_addr = &my_ipv6_addr1,
	.ipv4_addr = &my_ipv4_addr1
};
static struct dummy_context dummy_data2 = {
	.mac_address = lladdr2,
	.ipv6_addr = &my_ipv6_addr2,
	.ipv4_addr = &my_ipv4_addr2
};

static ZTEST_BMEM const struct device *current_dev;
static ZTEST_BMEM struct sys_sem send_sem;

static int dummy_send(const struct device *dev, struct net_pkt *pkt)
{
	struct net_pkt *recv_pkt;
	int ret;

	ARG_UNUSED(dev);

	NET_DBG("Sending data (%zd bytes) to iface %d",
		net_pkt_get_len(pkt), net_if_get_by_iface(net_pkt_iface(pkt)));

	current_dev = dev;

	sys_sem_give(&send_sem);

	/* Report it back to the interface. */
	recv_pkt = net_pkt_clone(pkt, K_NO_WAIT);
	if (recv_pkt == NULL) {
		return -ENOMEM;
	}

	ret = net_recv_data(net_pkt_iface(recv_pkt), recv_pkt);
	zassert_equal(ret, 0, "Cannot receive data (%d)", ret);

	net_pkt_unref(pkt);

	return 0;
}

static void dummy_iface_init(struct net_if *iface)
{
	const struct device *dev = net_if_get_device(iface);
	struct dummy_context *ctx = dev->data;
	struct net_if_addr *ifaddr;

	ctx->iface = iface;

	net_if_set_link_addr(iface, ctx->mac_address, 6, NET_LINK_DUMMY);

	ifaddr = net_if_ipv6_addr_add(net_if_lookup_by_dev(dev), ctx->ipv6_addr,
				      NET_ADDR_MANUAL, 0);
	if (!ifaddr) {
		zassert_not_null(ifaddr, "ipv6 addr");
	}

	ifaddr = net_if_ipv4_addr_add(net_if_lookup_by_dev(dev), ctx->ipv4_addr,
				      NET_ADDR_MANUAL, 0);
	if (!ifaddr) {
		zassert_not_null(ifaddr, "ipv4 addr");
	}
}

static DEVICE_API(dummy, dummy_api_funcs) = {
	.iface_api.init = dummy_iface_init,
	.send = dummy_send,
};

#if defined(CONFIG_NET_INTERFACE_NAME)
#define DEV1_NAME "dummy0"
#define DEV2_NAME "dummy1"
#else
#define DEV1_NAME "dummy_1"
#define DEV2_NAME "dummy_2"
#endif

NET_DEVICE_INIT(dummy_1, DEV1_NAME, NULL, NULL, &dummy_data1, NULL,
		CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &dummy_api_funcs,
		DUMMY_L2, NET_L2_GET_CTX_TYPE(DUMMY_L2), 127);


NET_DEVICE_INIT(dummy_2, DEV2_NAME, NULL, NULL, &dummy_data2, NULL,
		CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &dummy_api_funcs,
		DUMMY_L2, NET_L2_GET_CTX_TYPE(DUMMY_L2), 127);

#define DST_PORT 4242
#define BIND_PORT 4240

void test_so_bindtodevice(int sock_c, int sock_s, struct net_sockaddr *peer_addr_1,
			  struct net_sockaddr *peer_addr_2, net_socklen_t peer_addrlen,
			  struct net_sockaddr *bind_addr, net_socklen_t bind_addrlen)
{
	int ret;
	struct net_ifreq ifreq = { 0 };

#if !defined(CONFIG_NET_INTERFACE_NAME)
	const struct device *dev1 = device_get_binding(DEV1_NAME);
	const struct device *dev2 = device_get_binding(DEV2_NAME);
#endif

	char send_buf[32];
	uint8_t recv_buf[sizeof(send_buf)] = { 0 };

	ret = zsock_bind(sock_s, bind_addr, bind_addrlen);
	zassert_equal(ret, 0, "bind failed, %d", errno);

	/* Bind server socket with interface 2. */

	strcpy(ifreq.ifr_name, DEV2_NAME);
	ret = zsock_setsockopt(sock_s, ZSOCK_SOL_SOCKET, ZSOCK_SO_BINDTODEVICE, &ifreq,
			       sizeof(ifreq));
	zassert_equal(ret, 0, "SO_BINDTODEVICE failed, %d", errno);

	/* Bind client socket with interface 1 and send a packet. */

	current_dev = NULL;
	sys_sem_init(&send_sem, 0, 1);
	strcpy(ifreq.ifr_name, DEV1_NAME);
	strcpy(send_buf, DEV1_NAME);

	ret = zsock_setsockopt(sock_c, ZSOCK_SOL_SOCKET, ZSOCK_SO_BINDTODEVICE, &ifreq,
			       sizeof(ifreq));
	zassert_equal(ret, 0, "SO_BINDTODEVICE failed, %d", errno);

	ret = zsock_sendto(sock_c, send_buf, strlen(send_buf) + 1, 0,
			   peer_addr_1, peer_addrlen);
	zassert_equal(ret, strlen(send_buf) + 1, "sendto failed, %d", errno);

	ret = sys_sem_take(&send_sem, K_MSEC(100));
	zassert_equal(ret, 0, "iface did not receive packet");

#if !defined(CONFIG_NET_INTERFACE_NAME)
	zassert_equal_ptr(dev1, current_dev, "invalid interface used (%p vs %p)",
			  dev1, current_dev);
#endif

	k_msleep(10);

	/* Bind client socket with interface 2 and send a packet. */

	current_dev = NULL;
	sys_sem_init(&send_sem, 0, 1);
	strcpy(ifreq.ifr_name, DEV2_NAME);
	strcpy(send_buf, DEV2_NAME);

	ret = zsock_setsockopt(sock_c, ZSOCK_SOL_SOCKET, ZSOCK_SO_BINDTODEVICE, &ifreq,
			       sizeof(ifreq));
	zassert_equal(ret, 0, "SO_BINDTODEVICE failed, %d", errno);

	ret = zsock_sendto(sock_c, send_buf, strlen(send_buf) + 1, 0,
			   peer_addr_2, peer_addrlen);
	zassert_equal(ret, strlen(send_buf) + 1, "sendto failed, %d", errno);

	ret = sys_sem_take(&send_sem, K_MSEC(100));
	zassert_equal(ret, 0, "iface did not receive packet");

#if !defined(CONFIG_NET_INTERFACE_NAME)
	zassert_equal_ptr(dev2, current_dev, "invalid interface used (%p vs %p)",
			  dev2, current_dev);
#endif

	/* Server socket should only receive data from the bound interface. */

	k_msleep(10);

	ret = zsock_recv(sock_s, recv_buf, sizeof(recv_buf), ZSOCK_MSG_DONTWAIT);
	zassert_true(ret > 0, "recv failed, %d", errno);
	zassert_mem_equal(recv_buf, DEV2_NAME, strlen(DEV2_NAME),
			 "received datagram from invalid interface");

	/* Remove the binding from the server socket. */

	strcpy(ifreq.ifr_name, "");
	ret = zsock_setsockopt(sock_s, ZSOCK_SOL_SOCKET, ZSOCK_SO_BINDTODEVICE, &ifreq,
			       sizeof(ifreq));
	zassert_equal(ret, 0, "SO_BINDTODEVICE failed, %d", errno);

	/* Bind client socket with interface 1 again. */

	sys_sem_init(&send_sem, 0, 1);
	strcpy(ifreq.ifr_name, DEV1_NAME);
	strcpy(send_buf, DEV1_NAME);

	ret = zsock_setsockopt(sock_c, ZSOCK_SOL_SOCKET, ZSOCK_SO_BINDTODEVICE, &ifreq,
			       sizeof(ifreq));
	zassert_equal(ret, 0, "SO_BINDTODEVICE failed, %d", errno);

	ret = zsock_sendto(sock_c, send_buf, strlen(send_buf) + 1, 0,
			   peer_addr_1, peer_addrlen);
	zassert_equal(ret, strlen(send_buf) + 1, "sendto failed, %d", errno);

	ret = sys_sem_take(&send_sem, K_MSEC(100));
	zassert_equal(ret, 0, "iface did not receive packet");

#if !defined(CONFIG_NET_INTERFACE_NAME)
	zassert_equal_ptr(dev1, current_dev, "invalid interface used");
#endif

	/* Server socket should now receive data from interface 1 as well. */

	k_msleep(10);

	ret = zsock_recv(sock_s, recv_buf, sizeof(recv_buf), ZSOCK_MSG_DONTWAIT);
	zassert_true(ret > 0, "recv failed, %d", errno);
	zassert_mem_equal(recv_buf, DEV1_NAME, strlen(DEV1_NAME),
			 "received datagram from invalid interface");

	ret = zsock_close(sock_c);
	zassert_equal(ret, 0, "close failed, %d", errno);
	ret = zsock_close(sock_s);
	zassert_equal(ret, 0, "close failed, %d", errno);

	k_sleep(K_MSEC(CONFIG_NET_TCP_TIME_WAIT_DELAY));
}

void test_ipv4_so_bindtodevice(void)
{
	int sock_c;
	int sock_s;
	struct net_sockaddr_in peer_addr_1 = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(DST_PORT),
		.sin_addr = { { { 192, 0, 1, 1 } } },
	};
	struct net_sockaddr_in peer_addr_2 = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(DST_PORT),
		.sin_addr = { { { 192, 0, 2, 2 } } },
	};
	struct net_sockaddr_in bind_addr = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(DST_PORT),
		.sin_addr = NET_INADDR_ANY_INIT,
	};

	sock_c = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(sock_c >= 0, "socket open failed");
	sock_s = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(sock_s >= 0, "socket open failed");

	test_so_bindtodevice(sock_c, sock_s, (struct net_sockaddr *)&peer_addr_1,
			     (struct net_sockaddr *)&peer_addr_2, sizeof(peer_addr_1),
			     (struct net_sockaddr *)&bind_addr, sizeof(bind_addr));
}

void test_ipv6_so_bindtodevice(void)
{
	int sock_c;
	int sock_s;
	struct net_sockaddr_in6 peer_addr_1 = {
		.sin6_family = NET_AF_INET6,
		.sin6_port = net_htons(DST_PORT),
		.sin6_addr = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
					0, 0, 0, 0, 0, 0, 0, 0x1 } } },
	};
	struct net_sockaddr_in6 peer_addr_2 = {
		.sin6_family = NET_AF_INET6,
		.sin6_port = net_htons(DST_PORT),
		.sin6_addr = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
					0, 0, 0, 0, 0, 0, 0, 0x2 } } },
	};
	struct net_sockaddr_in6 bind_addr = {
		.sin6_family = NET_AF_INET6,
		.sin6_port = net_htons(DST_PORT),
		.sin6_addr = NET_IN6ADDR_ANY_INIT,
	};

	sock_c = zsock_socket(NET_AF_INET6, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(sock_c >= 0, "socket open failed");
	sock_s = zsock_socket(NET_AF_INET6, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(sock_s >= 0, "socket open failed");

	test_so_bindtodevice(sock_c, sock_s, (struct net_sockaddr *)&peer_addr_1,
			     (struct net_sockaddr *)&peer_addr_2, sizeof(peer_addr_1),
			     (struct net_sockaddr *)&bind_addr, sizeof(bind_addr));
}

struct tcp_device_binding {
	struct net_if *iface;
	net_sa_family_t family;
	uint16_t port;
	bool bound;
	bool found;
};

static void check_tcp_device_binding(struct net_context *context, void *user_data)
{
	struct tcp_device_binding *expected = user_data;

	if (net_context_get_family(context) != expected->family ||
	    net_context_get_proto(context) != NET_IPPROTO_TCP ||
	    net_context_get_state(context) != NET_CONTEXT_CONNECTED ||
	    net_sin(&context->local)->sin_port != expected->port) {
		return;
	}

	expected->found = true;
	zexpect_equal(net_context_is_bound_to_iface(context), expected->bound);
	zexpect_equal_ptr(net_context_get_iface(context), expected->iface);
}

static void tcp_bind_device(int sock, const char *name)
{
	struct net_ifreq dev = {0};

	strcpy(dev.ifr_name, name);
	zassert_ok(zsock_setsockopt(sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_BINDTODEVICE, &dev,
				    sizeof(dev)));
}

static void expect_tcp_data(int sender, int receiver, char data)
{
	struct zsock_pollfd pfd = {.fd = receiver, .events = ZSOCK_POLLIN};
	char received = 0;

	zassert_equal(zsock_send(sender, &data, sizeof(data), 0), sizeof(data));
	zassert_equal(zsock_poll(&pfd, 1, 1000), 1);
	zassert_equal(zsock_recv(receiver, &received, sizeof(received), ZSOCK_MSG_DONTWAIT),
		       sizeof(received));
	zexpect_equal(received, data);
}

static int accept_tcp_connection(int listener)
{
	struct zsock_pollfd pfd = {.fd = listener, .events = ZSOCK_POLLIN};
	int accepted;

	zassert_equal(zsock_poll(&pfd, 1, 1000), 1, "No connection arrived at the listener");
	accepted = zsock_accept(listener, NULL, NULL);
	zassert_true(accepted >= 0, "accept failed: %d", errno);

	return accepted;
}

static void check_accepted_tcp_device(net_sa_family_t family, const char *name,
				      const struct dummy_context *dummy, bool bound)
{
	struct net_sockaddr_storage local = {.ss_family = family};
	struct tcp_device_binding binding = {
		.iface = dummy->iface, .family = family, .bound = bound,
	};
	net_socklen_t len;
	int listener = zsock_socket(family, NET_SOCK_STREAM, NET_IPPROTO_TCP);
	int client = zsock_socket(family, NET_SOCK_STREAM, NET_IPPROTO_TCP);
	int accepted;

	if (family == NET_AF_INET6) {
		net_sin6(net_sad(&local))->sin6_addr = *dummy->ipv6_addr;
		len = sizeof(struct net_sockaddr_in6);
	} else {
		net_sin(net_sad(&local))->sin_addr = *dummy->ipv4_addr;
		len = sizeof(struct net_sockaddr_in);
	}

	zassert_true(listener >= 0);
	zassert_true(client >= 0);
	if (bound) {
		tcp_bind_device(listener, name);
	}
	zassert_ok(zsock_bind(listener, net_sad(&local), len));
	zassert_ok(zsock_getsockname(listener, net_sad(&local), &len));
	zassert_ok(zsock_listen(listener, 1));
	zassert_ok(zsock_connect(client, net_sad(&local), len));
	accepted = accept_tcp_connection(listener);

	binding.port = net_sin(net_sad(&local))->sin_port;
	net_context_foreach(check_tcp_device_binding, &binding);
	zexpect_true(binding.found);
	expect_tcp_data(client, accepted, 'q');
	expect_tcp_data(accepted, client, 'r');
	zexpect_equal_ptr(current_dev, net_if_get_device(dummy->iface));

	zassert_ok(zsock_close(accepted));
	zassert_ok(zsock_close(client));
	zassert_ok(zsock_close(listener));
	k_sleep(K_MSEC(2 * CONFIG_NET_TCP_TIME_WAIT_DELAY));
}

ZTEST(socket_misc_test_suite, test_accepted_tcp_bindtodevice)
{
	check_accepted_tcp_device(NET_AF_INET, DEV1_NAME, &dummy_data1, true);
	check_accepted_tcp_device(NET_AF_INET, DEV2_NAME, &dummy_data2, true);
	check_accepted_tcp_device(NET_AF_INET, DEV2_NAME, &dummy_data2, false);
	check_accepted_tcp_device(NET_AF_INET6, DEV1_NAME, &dummy_data1, true);
	check_accepted_tcp_device(NET_AF_INET6, DEV2_NAME, &dummy_data2, true);
	check_accepted_tcp_device(NET_AF_INET6, DEV2_NAME, &dummy_data2, false);
}

struct tcp_test_pair {
	int listener;
	int client;
	int accepted;
};

struct tcp_accept_fixture {
	struct tcp_test_pair pairs[2];
	bool added_address;
};

ZTEST_F(tcp_accept, test_wildcard_listener_on_other_local_address)
{
	struct tcp_test_pair *pair = &fixture->pairs[0];
	struct net_sockaddr_in server = {.sin_family = NET_AF_INET};
	struct tcp_device_binding binding = {
		.iface = dummy_data1.iface, .family = NET_AF_INET, .bound = true,
	};
	net_socklen_t len = sizeof(server);

	pair->listener = zsock_socket(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP);
	zassert_true(pair->listener >= 0);
	tcp_bind_device(pair->listener, DEV1_NAME);
	zassert_ok(zsock_bind(pair->listener, (struct net_sockaddr *)&server, len));
	zassert_ok(zsock_getsockname(pair->listener, (struct net_sockaddr *)&server, &len));
	zassert_ok(zsock_listen(pair->listener, 1));

	pair->client = zsock_socket(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP);
	zassert_true(pair->client >= 0);
	tcp_bind_device(pair->client, DEV1_NAME);
	server.sin_addr = my_ipv4_addr2;
	zassert_ok(zsock_connect(pair->client, (struct net_sockaddr *)&server, len));
	pair->accepted = accept_tcp_connection(pair->listener);
	binding.port = server.sin_port;
	net_context_foreach(check_tcp_device_binding, &binding);
	zexpect_true(binding.found);
	expect_tcp_data(pair->client, pair->accepted, 'x');
	expect_tcp_data(pair->accepted, pair->client, 'y');
}

ZTEST_F(tcp_accept, test_accepted_tcp_same_tuple_on_two_devices)
{
	const char *const devices[] = {DEV1_NAME, DEV2_NAME};
	struct net_sockaddr_in server = {.sin_family = NET_AF_INET, .sin_addr = my_ipv4_addr1};
	struct net_sockaddr_in source = server;
	net_socklen_t len = sizeof(server);

	zassert_not_null(net_if_ipv4_addr_add(dummy_data2.iface, &my_ipv4_addr1,
					      NET_ADDR_MANUAL, 0));
	fixture->added_address = true;

	/* Reuse both endpoints on the second interface while the first connection is live. */
	for (size_t i = 0; i < ARRAY_SIZE(devices); i++) {
		struct tcp_test_pair *pair = &fixture->pairs[i];

		pair->listener = zsock_socket(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP);
		pair->client = zsock_socket(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP);
		zassert_true(pair->listener >= 0);
		zassert_true(pair->client >= 0);
		tcp_bind_device(pair->listener, devices[i]);
		tcp_bind_device(pair->client, devices[i]);

		zassert_ok(zsock_bind(pair->listener, (struct net_sockaddr *)&server, len));
		zassert_ok(zsock_getsockname(pair->listener, (struct net_sockaddr *)&server, &len));
		zassert_ok(zsock_listen(pair->listener, 1));
		zassert_ok(zsock_bind(pair->client, (struct net_sockaddr *)&source, len));
		zassert_ok(zsock_getsockname(pair->client, (struct net_sockaddr *)&source, &len));
		zassert_ok(zsock_connect(pair->client, (struct net_sockaddr *)&server, len));
		pair->accepted = accept_tcp_connection(pair->listener);
	}

	for (size_t i = 0; i < ARRAY_SIZE(devices); i++) {
		struct tcp_test_pair *pair = &fixture->pairs[i];

		expect_tcp_data(pair->client, pair->accepted, "ab"[i]);
		expect_tcp_data(pair->accepted, pair->client, "xy"[i]);
	}
}

/* A socket bound to a given interface can only be bound to an address that is
 * assigned to that interface.
 */
static void test_so_bindtodevice_addr(int family, struct net_sockaddr *own_addr,
				      struct net_sockaddr *other_addr,
				      net_socklen_t addrlen)
{
	struct net_ifreq ifreq = { 0 };
	int sock;
	int ret;

	sock = zsock_socket(family, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(sock >= 0, "socket open failed");

	strcpy(ifreq.ifr_name, DEV1_NAME);
	ret = zsock_setsockopt(sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_BINDTODEVICE,
			       &ifreq, sizeof(ifreq));
	zassert_equal(ret, 0, "SO_BINDTODEVICE failed, %d", errno);

	ret = zsock_bind(sock, other_addr, addrlen);
	zassert_equal(ret, -1, "bind to an address of another interface passed");
	zassert_equal(errno, ENOENT, "bind failed with invalid errno, %d", errno);

	ret = zsock_bind(sock, own_addr, addrlen);
	zassert_equal(ret, 0, "bind failed, %d", errno);

	ret = zsock_close(sock);
	zassert_equal(ret, 0, "close failed, %d", errno);
}

void test_ipv4_so_bindtodevice_addr(void)
{
	struct net_sockaddr_in own_addr = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(BIND_PORT),
		.sin_addr = { { { 192, 0, 1, 1 } } },
	};
	struct net_sockaddr_in other_addr = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(BIND_PORT),
		.sin_addr = { { { 192, 0, 2, 2 } } },
	};

	test_so_bindtodevice_addr(NET_AF_INET,
				  (struct net_sockaddr *)&own_addr,
				  (struct net_sockaddr *)&other_addr,
				  sizeof(own_addr));
}

void test_ipv6_so_bindtodevice_addr(void)
{
	struct net_sockaddr_in6 own_addr = {
		.sin6_family = NET_AF_INET6,
		.sin6_port = net_htons(BIND_PORT),
		.sin6_addr = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
					0, 0, 0, 0, 0, 0, 0, 0x1 } } },
	};
	struct net_sockaddr_in6 other_addr = {
		.sin6_family = NET_AF_INET6,
		.sin6_port = net_htons(BIND_PORT),
		.sin6_addr = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
					0, 0, 0, 0, 0, 0, 0, 0x2 } } },
	};

	test_so_bindtodevice_addr(NET_AF_INET6,
				  (struct net_sockaddr *)&own_addr,
				  (struct net_sockaddr *)&other_addr,
				  sizeof(own_addr));
}

#define ADDR_SIZE(family) ((family == NET_AF_INET) ? \
			   sizeof(struct net_sockaddr_in) : \
			   sizeof(struct net_sockaddr_in6))

void test_getpeername(int family)
{
	int ret;
	int sock_c;
	int sock_s;
	struct net_sockaddr peer_addr;
	net_socklen_t peer_addr_len;
	struct net_sockaddr srv_addr = { 0 };

	srv_addr.sa_family = family;
	if (family == NET_AF_INET) {
		net_sin(&srv_addr)->sin_port = net_htons(DST_PORT);
		ret = zsock_inet_pton(NET_AF_INET, TEST_MY_IPV4_ADDR,
				      &net_sin(&srv_addr)->sin_addr);
	} else {
		net_sin6(&srv_addr)->sin6_port = net_htons(DST_PORT);
		ret = zsock_inet_pton(NET_AF_INET6, TEST_MY_IPV6_ADDR,
				      &net_sin6(&srv_addr)->sin6_addr);
	}
	zassert_equal(ret, 1, "inet_pton failed");

	/* UDP socket */
	sock_c = zsock_socket(family, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(sock_c >= 0, "socket open failed");

	peer_addr_len = ADDR_SIZE(family);
	ret = zsock_getpeername(sock_c, &peer_addr, &peer_addr_len);
	zassert_equal(ret, -1, "getpeername shouldn've failed");
	zassert_equal(errno, ENOTCONN, "getpeername returned invalid error");

	ret = zsock_connect(sock_c, &srv_addr, ADDR_SIZE(family));
	zassert_equal(ret, 0, "connect failed");

	memset(&peer_addr, 0, sizeof(peer_addr));
	peer_addr_len = ADDR_SIZE(family);
	ret = zsock_getpeername(sock_c, &peer_addr, &peer_addr_len);
	zassert_equal(ret, 0, "getpeername failed");
	zassert_mem_equal(&peer_addr, &srv_addr, ADDR_SIZE(family),
			 "obtained wrong address");

	ret = zsock_close(sock_c);
	zassert_equal(ret, 0, "close failed, %d", errno);

	/* TCP socket */
	sock_c = zsock_socket(family, NET_SOCK_STREAM, NET_IPPROTO_TCP);
	zassert_true(sock_c >= 0, "socket open failed");
	sock_s = zsock_socket(family, NET_SOCK_STREAM, NET_IPPROTO_TCP);
	zassert_true(sock_s >= 0, "socket open failed");

	ret = zsock_bind(sock_s, &srv_addr, ADDR_SIZE(family));
	zassert_equal(ret, 0, "bind failed, %d", errno);

	ret = zsock_listen(sock_s, 1);
	zassert_equal(ret, 0, "listen failed, %d", errno);

	peer_addr_len = ADDR_SIZE(family);
	ret = zsock_getpeername(sock_c, &peer_addr, &peer_addr_len);
	zassert_equal(ret, -1, "getpeername shouldn've failed");
	zassert_equal(errno, ENOTCONN, "getpeername returned invalid error");

	ret = zsock_connect(sock_c, &srv_addr, ADDR_SIZE(family));
	zassert_equal(ret, 0, "connect failed");

	memset(&peer_addr, 0, sizeof(peer_addr));
	peer_addr_len = ADDR_SIZE(family);
	ret = zsock_getpeername(sock_c, &peer_addr, &peer_addr_len);
	zassert_equal(ret, 0, "getpeername failed");
	zassert_mem_equal(&peer_addr, &srv_addr, ADDR_SIZE(family),
			 "obtained wrong address");

	ret = zsock_close(sock_c);
	zassert_equal(ret, 0, "close failed, %d", errno);
	ret = zsock_close(sock_s);
	zassert_equal(ret, 0, "close failed, %d", errno);

	k_sleep(K_MSEC(2 * CONFIG_NET_TCP_TIME_WAIT_DELAY));
}


void test_ipv4_getpeername(void)
{
	test_getpeername(NET_AF_INET);
}

void test_ipv6_getpeername(void)
{
	test_getpeername(NET_AF_INET6);
}

void test_getsockname_tcp(int family)
{
	int ret;
	int sock_c;
	int sock_s;
	struct net_sockaddr local_addr = { 0 };
	net_socklen_t local_addr_len = ADDR_SIZE(family);
	struct net_sockaddr srv_addr = { 0 };

	srv_addr.sa_family = family;
	if (family == NET_AF_INET) {
		net_sin(&srv_addr)->sin_port = net_htons(DST_PORT);
		ret = zsock_inet_pton(NET_AF_INET, TEST_MY_IPV4_ADDR,
				      &net_sin(&srv_addr)->sin_addr);
	} else {
		net_sin6(&srv_addr)->sin6_port = net_htons(DST_PORT);
		ret = zsock_inet_pton(NET_AF_INET6, TEST_MY_IPV6_ADDR,
				      &net_sin6(&srv_addr)->sin6_addr);
	}
	zassert_equal(ret, 1, "inet_pton failed");

	sock_c = zsock_socket(family, NET_SOCK_STREAM, NET_IPPROTO_TCP);
	zassert_true(sock_c >= 0, "socket open failed");
	sock_s = zsock_socket(family, NET_SOCK_STREAM, NET_IPPROTO_TCP);
	zassert_true(sock_s >= 0, "socket open failed");

	/* Verify that unbound/unconnected socket has no local address set */
	ret = zsock_getsockname(sock_c, &local_addr, &local_addr_len);
	zassert_equal(ret, -1, "getsockname shouldn've failed");
	zassert_equal(errno, EINVAL, "getsockname returned invalid error");
	ret = zsock_getsockname(sock_s, &local_addr, &local_addr_len);
	zassert_equal(ret, -1, "getsockname shouldn've failed");
	zassert_equal(errno, EINVAL, "getsockname returned invalid error");

	/* Verify that getsockname() can read local address of a bound socket */
	ret = zsock_bind(sock_s, &srv_addr, ADDR_SIZE(family));
	zassert_equal(ret, 0, "bind failed, %d", errno);

	memset(&local_addr, 0, sizeof(local_addr));
	local_addr_len = ADDR_SIZE(family);
	ret = zsock_getsockname(sock_s, &local_addr, &local_addr_len);
	zassert_equal(ret, 0, "getsockname failed");
	zassert_mem_equal(&local_addr, &srv_addr, ADDR_SIZE(family),
			 "obtained wrong address");

	ret = zsock_listen(sock_s, 1);
	zassert_equal(ret, 0, "listen failed, %d", errno);

	/* Verify that getsockname() can read local address of a connected socket */
	ret = zsock_connect(sock_c, &srv_addr, ADDR_SIZE(family));
	zassert_equal(ret, 0, "connect failed");

	memset(&local_addr, 0, sizeof(local_addr));
	local_addr_len = ADDR_SIZE(family);
	ret = zsock_getsockname(sock_c, &local_addr, &local_addr_len);
	zassert_equal(ret, 0, "getsockname failed");
	zassert_equal(local_addr.sa_family, family, "wrong family");
	/* Can't verify address/port of client socket here reliably as they're
	 * chosen by net stack
	 */

	ret = zsock_close(sock_c);
	zassert_equal(ret, 0, "close failed, %d", errno);
	ret = zsock_close(sock_s);
	zassert_equal(ret, 0, "close failed, %d", errno);

	k_sleep(K_MSEC(CONFIG_NET_TCP_TIME_WAIT_DELAY));
}

void test_getsockname_udp(int family)
{
	int ret;
	int sock_c;
	int sock_s;
	struct net_sockaddr local_addr = { 0 };
	net_socklen_t local_addr_len = ADDR_SIZE(family);
	struct net_sockaddr srv_addr = { 0 };

	srv_addr.sa_family = family;
	if (family == NET_AF_INET) {
		net_sin(&srv_addr)->sin_port = net_htons(DST_PORT);
		ret = zsock_inet_pton(NET_AF_INET, TEST_MY_IPV4_ADDR,
				      &net_sin(&srv_addr)->sin_addr);
	} else {
		net_sin6(&srv_addr)->sin6_port = net_htons(DST_PORT);
		ret = zsock_inet_pton(NET_AF_INET6, TEST_MY_IPV6_ADDR,
				      &net_sin6(&srv_addr)->sin6_addr);
	}
	zassert_equal(ret, 1, "inet_pton failed");

	sock_c = zsock_socket(family, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(sock_c >= 0, "socket open failed");
	sock_s = zsock_socket(family, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(sock_s >= 0, "socket open failed");

	/* Verify that unbound/unconnected socket has no local address set */
	ret = zsock_getsockname(sock_c, &local_addr, &local_addr_len);
	zassert_equal(ret, -1, "getsockname shouldn've failed");
	zassert_equal(errno, EINVAL, "getsockname returned invalid error");
	ret = zsock_getsockname(sock_s, &local_addr, &local_addr_len);
	zassert_equal(ret, -1, "getsockname shouldn've failed");
	zassert_equal(errno, EINVAL, "getsockname returned invalid error");

	/* Verify that getsockname() can read local address of a bound socket */
	ret = zsock_bind(sock_s, &srv_addr, ADDR_SIZE(family));
	zassert_equal(ret, 0, "bind failed, %d", errno);

	memset(&local_addr, 0, sizeof(local_addr));
	local_addr_len = ADDR_SIZE(family);
	ret = zsock_getsockname(sock_s, &local_addr, &local_addr_len);
	zassert_equal(ret, 0, "getsockname failed");
	zassert_mem_equal(&local_addr, &srv_addr, ADDR_SIZE(family),
			 "obtained wrong address");

	/* Verify that getsockname() can read local address of a connected socket */
	ret = zsock_connect(sock_c, &srv_addr, ADDR_SIZE(family));
	zassert_equal(ret, 0, "connect failed");

	memset(&local_addr, 0, sizeof(local_addr));
	local_addr_len = ADDR_SIZE(family);
	ret = zsock_getsockname(sock_c, &local_addr, &local_addr_len);
	zassert_equal(ret, 0, "getsockname failed");
	zassert_equal(local_addr.sa_family, family, "wrong family");
	/* Can't verify address/port of client socket here reliably as they're
	 * chosen by net stack
	 */

	ret = zsock_close(sock_c);
	zassert_equal(ret, 0, "close failed, %d", errno);
	ret = zsock_close(sock_s);
	zassert_equal(ret, 0, "close failed, %d", errno);
}

#define MAPPING_PORT 4244

void test_ipv4_mapped_to_ipv6_disabled(void)
{
	int ret;
	int sock_s4, sock_s6;
	struct net_sockaddr srv_addr4 = { 0 };
	struct net_sockaddr srv_addr6 = { 0 };

	if (IS_ENABLED(CONFIG_NET_IPV4_MAPPING_TO_IPV6)) {
		return;
	}

	srv_addr4.sa_family = NET_AF_INET;
	net_sin(&srv_addr4)->sin_port = net_htons(MAPPING_PORT);
	ret = zsock_inet_pton(NET_AF_INET, TEST_MY_IPV4_ADDR,
			      &net_sin(&srv_addr4)->sin_addr);
	zassert_equal(ret, 1, "inet_pton failed");

	srv_addr6.sa_family = NET_AF_INET6;
	net_sin6(&srv_addr6)->sin6_port = net_htons(MAPPING_PORT);
	ret = zsock_inet_pton(NET_AF_INET6, TEST_MY_IPV6_ADDR,
			      &net_sin6(&srv_addr6)->sin6_addr);
	zassert_equal(ret, 1, "inet_pton failed");

	sock_s4 = zsock_socket(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP);
	zassert_true(sock_s4 >= 0, "socket open failed");

	ret = zsock_bind(sock_s4, &srv_addr4, ADDR_SIZE(NET_AF_INET));
	zassert_equal(ret, 0, "bind failed, %d", errno);

	ret = zsock_listen(sock_s4, 1);
	zassert_equal(ret, 0, "listen failed, %d", errno);

	sock_s6 = zsock_socket(NET_AF_INET6, NET_SOCK_STREAM, NET_IPPROTO_TCP);
	zassert_true(sock_s6 >= 0, "socket open failed");

	ret = zsock_bind(sock_s6, &srv_addr6, ADDR_SIZE(NET_AF_INET6));
	zassert_equal(ret, 0, "bind failed, %d", errno);

	ret = zsock_close(sock_s4);
	zassert_equal(ret, 0, "close failed, %d", errno);
	ret = zsock_close(sock_s6);
	zassert_equal(ret, 0, "close failed, %d", errno);
}

void test_ipv4_mapped_to_ipv6_enabled(void)
{
	net_socklen_t optlen = sizeof(int);
	int off = 0;
	int ret;
	int sock_s4, sock_s6;
	struct net_sockaddr srv_addr4 = { 0 };
	struct net_sockaddr srv_addr6 = { 0 };

	if (!IS_ENABLED(CONFIG_NET_IPV4_MAPPING_TO_IPV6)) {
		return;
	}

	/* We must have bound to ANY address so that the
	 * v4-mapping-to-v6 works as expected.
	 */
	srv_addr4.sa_family = NET_AF_INET;
	net_sin(&srv_addr4)->sin_port = net_htons(MAPPING_PORT);
	ret = zsock_inet_pton(NET_AF_INET, "0.0.0.0",
			      &net_sin(&srv_addr4)->sin_addr);
	zassert_equal(ret, 1, "inet_pton failed");

	srv_addr6.sa_family = NET_AF_INET6;
	net_sin6(&srv_addr6)->sin6_port = net_htons(MAPPING_PORT);
	ret = zsock_inet_pton(NET_AF_INET6, "::",
			      &net_sin6(&srv_addr6)->sin6_addr);
	zassert_equal(ret, 1, "inet_pton failed");

	/* First create IPv6 socket */
	sock_s6 = zsock_socket(NET_AF_INET6, NET_SOCK_STREAM, NET_IPPROTO_TCP);
	zassert_true(sock_s6 >= 0, "socket open failed");

	ret = zsock_bind(sock_s6, &srv_addr6, ADDR_SIZE(NET_AF_INET6));
	zassert_equal(ret, 0, "bind failed, %d", errno);

	ret = zsock_listen(sock_s6, 1);
	zassert_equal(ret, 0, "listen failed, %d", errno);

	/* Then try to create IPv4 socket to the same port */
	sock_s4 = zsock_socket(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP);
	zassert_true(sock_s4 >= 0, "socket open failed");

	/* Initially the IPV6_V6ONLY is set so the next bind is ok */
	ret = zsock_bind(sock_s4, &srv_addr4, ADDR_SIZE(NET_AF_INET));
	zassert_equal(ret, 0, "bind failed, %d", errno);

	ret = zsock_close(sock_s4);
	zassert_equal(ret, 0, "close failed, %d", errno);

	/* Then we turn off IPV6_V6ONLY which means that IPv4 and IPv6
	 * will have same port space and the next bind should fail.
	 */
	ret = zsock_setsockopt(sock_s6, NET_IPPROTO_IPV6, ZSOCK_IPV6_V6ONLY, &off, sizeof(off));
	zassert_equal(ret, 0, "setsockopt failed, %d", errno);

	ret = zsock_getsockopt(sock_s6, NET_IPPROTO_IPV6, ZSOCK_IPV6_V6ONLY, &off, &optlen);
	zassert_equal(ret, 0, "getsockopt failed, %d", errno);
	zassert_equal(off, 0, "IPV6_V6ONLY option setting failed");

	sock_s4 = zsock_socket(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP);
	zassert_true(sock_s4 >= 0, "socket open failed");

	/* Now v4 bind should fail */
	ret = zsock_bind(sock_s4, &srv_addr4, ADDR_SIZE(NET_AF_INET));
	zassert_equal(ret, -1, "bind failed, %d", errno);
	zassert_equal(errno, EADDRINUSE, "bind failed");

	ret = zsock_close(sock_s4);
	zassert_equal(ret, 0, "close failed, %d", errno);
	ret = zsock_close(sock_s6);
	zassert_equal(ret, 0, "close failed, %d", errno);
}

void test_ipv4_mapped_to_ipv6_server(void)
{
	net_socklen_t optlen = sizeof(int);
	int off;
	int ret, len;
	int sock_c4, sock_c6, sock_s6, new_sock;
	struct net_sockaddr srv_addr6 = { 0 };
	struct net_sockaddr srv_addr = { 0 };
	struct net_sockaddr connect_addr6 = { 0 };
	struct net_sockaddr addr = { 0 };
	net_socklen_t addrlen = sizeof(addr);
	struct net_sockaddr_in6 mapped;

#define MAX_BUF_SIZE 16
	char buf[MAX_BUF_SIZE];

	if (!IS_ENABLED(CONFIG_NET_IPV4_MAPPING_TO_IPV6)) {
		return;
	}

	len = strlen("foobar");

	/* Create a server socket and try to connect IPv4
	 * socket to it. If v4-mapping-to-v6 is enabled,
	 * this will work and we should be bound internally
	 * to ::ffff:a.b.c.d IPv6 address.
	 */
	srv_addr.sa_family = NET_AF_INET;
	net_sin(&srv_addr)->sin_port = net_htons(MAPPING_PORT);
	ret = zsock_inet_pton(NET_AF_INET, "192.0.1.1",
			      &net_sin(&srv_addr)->sin_addr);
	zassert_equal(ret, 1, "inet_pton failed");

	connect_addr6.sa_family = NET_AF_INET6;
	net_sin6(&connect_addr6)->sin6_port = net_htons(MAPPING_PORT);
	ret = zsock_inet_pton(NET_AF_INET6, TEST_PEER_IPV6_ADDR,
			      &net_sin6(&connect_addr6)->sin6_addr);
	zassert_equal(ret, 1, "inet_pton failed");

	net_ipv6_addr_create_v4_mapped(&net_sin(&srv_addr)->sin_addr,
				       &mapped.sin6_addr);

	/* We must have bound to ANY address so that the
	 * v4-mapping-to-v6 works as expected.
	 */
	srv_addr6.sa_family = NET_AF_INET6;
	net_sin6(&srv_addr6)->sin6_port = net_htons(MAPPING_PORT);
	ret = zsock_inet_pton(NET_AF_INET6, "::",
			      &net_sin6(&srv_addr6)->sin6_addr);
	zassert_equal(ret, 1, "inet_pton failed");

	/* First create IPv6 socket */
	sock_s6 = zsock_socket(NET_AF_INET6, NET_SOCK_STREAM, NET_IPPROTO_TCP);
	zassert_true(sock_s6 >= 0, "socket open failed");

	/* Verify that by default the IPV6_V6ONLY option is set */
	ret = zsock_getsockopt(sock_s6, NET_IPPROTO_IPV6, ZSOCK_IPV6_V6ONLY, &off, &optlen);
	zassert_equal(ret, 0, "getsockopt failed, %d", errno);
	zassert_not_equal(off, 0, "IPV6_V6ONLY option setting failed");

	/* Then we turn off IPV6_V6ONLY which means that IPv4 and IPv6
	 * will have same port space.
	 */
	off = 0;
	ret = zsock_setsockopt(sock_s6, NET_IPPROTO_IPV6, ZSOCK_IPV6_V6ONLY, &off, sizeof(off));
	zassert_equal(ret, 0, "setsockopt failed, %d", errno);

	ret = zsock_getsockopt(sock_s6, NET_IPPROTO_IPV6, ZSOCK_IPV6_V6ONLY, &off, &optlen);
	zassert_equal(ret, 0, "getsockopt failed, %d", errno);
	zassert_equal(off, 0, "IPV6_V6ONLY option setting failed, %d", off);

	ret = zsock_bind(sock_s6, &srv_addr6, ADDR_SIZE(NET_AF_INET6));
	zassert_equal(ret, 0, "bind failed, %d", errno);

	ret = zsock_listen(sock_s6, 1);
	zassert_equal(ret, 0, "listen failed, %d", errno);

	/* Then create IPv4 socket and connect to the IPv6 port */
	sock_c4 = zsock_socket(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP);
	zassert_true(sock_c4 >= 0, "socket open failed");

	ret = zsock_connect(sock_c4, &srv_addr, ADDR_SIZE(NET_AF_INET));
	zassert_equal(ret, 0, "connect failed");

	new_sock = zsock_accept(sock_s6, &addr, &addrlen);
	zassert_true(new_sock >= 0, "accept failed, %d", errno);

	/* Note that we should get IPv6 address here (mapped from IPv4) */
	zassert_equal(addr.sa_family, NET_AF_INET6, "wrong family");
	zassert_equal(addrlen, sizeof(struct net_sockaddr_in6),
		      "wrong addrlen (%d, expecting %zu)", addrlen,
		      sizeof(struct net_sockaddr_in6));
	zassert_mem_equal(&mapped.sin6_addr, &net_sin6(&addr)->sin6_addr,
			  sizeof(struct net_in6_addr),
			  "wrong address (%s, expecting %s)",
			  net_sprint_ipv6_addr(&mapped.sin6_addr),
			  net_sprint_ipv6_addr(&net_sin6(&addr)->sin6_addr));

	/* Send data back to IPv4 client from IPv6 socket */
	ret = zsock_send(new_sock, "foobar", len, 0);
	zassert_equal(ret, len, "cannot send (%d vs %d), errno %d", ret, len, errno);

	addrlen = sizeof(struct net_sockaddr_in);
	ret = zsock_recv(sock_c4, buf, sizeof(buf), 0);
	zassert_equal(ret, strlen("foobar"), "cannot recv");

	ret = zsock_close(sock_c4);
	zassert_equal(ret, 0, "close failed, %d", errno);

	(void)zsock_close(new_sock);

	/* Let the system stabilize and cleanup itself */
	k_sleep(K_MSEC(200));

	/* Then create IPv6 socket and make sure it works ok too */
	sock_c6 = zsock_socket(NET_AF_INET6, NET_SOCK_STREAM, NET_IPPROTO_TCP);
	zassert_true(sock_c6 >= 0, "socket open failed");

	ret = zsock_connect(sock_c6, &connect_addr6, ADDR_SIZE(NET_AF_INET6));
	zassert_equal(ret, 0, "connect failed, %d", errno);

	new_sock = zsock_accept(sock_s6, &addr, &addrlen);
	zassert_true(new_sock >= 0, "accept failed, %d", errno);

	ret = zsock_send(new_sock, "foobar", len, 0);
	zassert_equal(ret, len, "cannot send (%d vs %d), errno %d", ret, len, errno);

	addrlen = sizeof(struct net_sockaddr_in);
	ret = zsock_recv(sock_c6, buf, sizeof(buf), 0);
	zassert_equal(ret, strlen("foobar"), "cannot recv");

	ret = zsock_close(sock_c6);
	zassert_equal(ret, 0, "close failed, %d", errno);

	ret = zsock_close(sock_s6);
	zassert_equal(ret, 0, "close failed, %d", errno);
	ret = zsock_close(new_sock);
	zassert_equal(ret, 0, "close failed, %d", errno);
}

ZTEST_USER(socket_misc_test_suite, test_ipv4_getsockname_tcp)
{
	test_getsockname_tcp(NET_AF_INET);
}

ZTEST_USER(socket_misc_test_suite, test_ipv4_getsockname_udp)
{
	test_getsockname_udp(NET_AF_INET);
}

ZTEST_USER(socket_misc_test_suite, test_ipv6_getsockname_tcp)
{
	test_getsockname_tcp(NET_AF_INET6);
}

ZTEST_USER(socket_misc_test_suite, test_ipv6_getsockname_udp)
{
	test_getsockname_udp(NET_AF_INET6);
}

#define LL_PORT 4250

static struct net_in6_addr ll_addr1 = { { { 0xfe, 0x80, 0, 0, 0, 0, 0, 0,
					    0, 0, 0, 0, 0, 0, 0, 0x1 } } };
static struct net_in6_addr ll_addr2 = { { { 0xfe, 0x80, 0, 0, 0, 0, 0, 0,
					    0, 0, 0, 0, 0, 0, 0, 0x2 } } };

static void ll_addr_add(struct net_if *iface, struct net_in6_addr *addr)
{
	struct net_if *found = NULL;

	/* Add the address unless the interface already has it. */
	if (net_if_ipv6_addr_lookup_by_iface(iface, addr) == NULL) {
		zassert_not_null(net_if_ipv6_addr_add(iface, addr, NET_ADDR_MANUAL, 0),
				 "cannot add link-local address");
	}
	zassert_not_null(net_if_ipv6_addr_lookup(addr, &found),
			 "link-local address not found");
	zassert_equal_ptr(found, iface, "link-local address on another interface");
}

static void ll_addrs_add(void)
{
	ll_addr_add(dummy_data1.iface, &ll_addr1);
	ll_addr_add(dummy_data2.iface, &ll_addr2);
}

static void ll_addrs_rm(void)
{
	zassert_true(net_if_ipv6_addr_rm(dummy_data1.iface, &ll_addr1),
		     "cannot remove link-local address");
	zassert_true(net_if_ipv6_addr_rm(dummy_data2.iface, &ll_addr2),
		     "cannot remove link-local address");
}

static uint8_t iface_scope_id(struct net_if *iface)
{
	int idx = net_if_get_by_iface(iface);

	zassert_true(idx > 0 && idx <= UINT8_MAX, "invalid interface index %d", idx);

	return (uint8_t)idx;
}

static void check_peer(int sock, const struct net_in6_addr *addr, uint16_t port,
		       uint8_t scope_id)
{
	struct net_sockaddr_in6 peer;
	struct net_sockaddr_in6 again;
	net_socklen_t len;
	int ret;

	memset(&peer, 0xaa, sizeof(peer));
	len = sizeof(peer);
	ret = zsock_getpeername(sock, (struct net_sockaddr *)&peer, &len);
	zassert_equal(ret, 0, "getpeername failed, %d", errno);
	zassert_equal(len, sizeof(peer), "wrong address length");
	zassert_equal(peer.sin6_family, NET_AF_INET6, "wrong family");
	zassert_equal(peer.sin6_port, port, "wrong port");
	zassert_mem_equal(&peer.sin6_addr, addr, sizeof(*addr), "wrong address");
	zassert_equal(peer.sin6_scope_id, scope_id, "wrong scope id %u, expected %u",
		      peer.sin6_scope_id, scope_id);

	/* A second call returns the same address. */
	memset(&again, 0x55, sizeof(again));
	len = sizeof(again);
	ret = zsock_getpeername(sock, (struct net_sockaddr *)&again, &len);
	zassert_equal(ret, 0, "getpeername failed, %d", errno);
	zassert_equal(again.sin6_family, peer.sin6_family, "second call: wrong family");
	zassert_equal(again.sin6_port, peer.sin6_port, "second call: wrong port");
	zassert_mem_equal(&again.sin6_addr, &peer.sin6_addr, sizeof(peer.sin6_addr),
			  "second call: wrong address");
	zassert_equal(again.sin6_scope_id, peer.sin6_scope_id, "second call: wrong scope id");
}

/* How the client socket is set up before connect(). */
enum ll_client {
	LL_CLIENT_UNBOUND,
	LL_CLIENT_BOUND_ANY,
	LL_CLIENT_BOUND_DEVICE,
};

/* TCP to a link-local address of the given interface: the client sends
 * through that interface, and both the client and the accepted socket report
 * the peer with the interface index as the zone.
 */
static void check_tcp_ll_peer(const char *dev_name, struct net_if *iface, struct net_in6_addr *addr,
			      enum ll_client client)
{
	uint8_t scope_id = iface_scope_id(iface);
	struct net_sockaddr_in6 srv_addr = {
		.sin6_family = NET_AF_INET6,
		.sin6_port = net_htons(LL_PORT),
		.sin6_addr = *addr,
		.sin6_scope_id = scope_id,
	};
	struct net_sockaddr_in6 any_addr = {
		.sin6_family = NET_AF_INET6,
		.sin6_addr = NET_IN6ADDR_ANY_INIT,
	};
	struct net_sockaddr_in6 accepted_addr;
	struct net_ifreq ifreq = { 0 };
	net_socklen_t len;
	int sock_s, sock_c, sock_a;
	int ret;

	sock_s = zsock_socket(NET_AF_INET6, NET_SOCK_STREAM, NET_IPPROTO_TCP);
	zassert_true(sock_s >= 0, "socket open failed");
	sock_c = zsock_socket(NET_AF_INET6, NET_SOCK_STREAM, NET_IPPROTO_TCP);
	zassert_true(sock_c >= 0, "socket open failed");

	ret = zsock_bind(sock_s, (struct net_sockaddr *)&srv_addr, sizeof(srv_addr));
	zassert_equal(ret, 0, "bind failed, %d", errno);
	ret = zsock_listen(sock_s, 1);
	zassert_equal(ret, 0, "listen failed, %d", errno);

	if (client == LL_CLIENT_BOUND_ANY) {
		ret = zsock_bind(sock_c, (struct net_sockaddr *)&any_addr, sizeof(any_addr));
		zassert_equal(ret, 0, "bind failed, %d", errno);
	} else if (client == LL_CLIENT_BOUND_DEVICE) {
		strcpy(ifreq.ifr_name, dev_name);
		ret = zsock_setsockopt(sock_c, ZSOCK_SOL_SOCKET, ZSOCK_SO_BINDTODEVICE, &ifreq,
				       sizeof(ifreq));
		zassert_equal(ret, 0, "SO_BINDTODEVICE failed, %d", errno);
	}

	current_dev = NULL;
	ret = zsock_connect(sock_c, (struct net_sockaddr *)&srv_addr, sizeof(srv_addr));
	zassert_equal(ret, 0, "connect failed, %d", errno);
	zassert_equal_ptr(current_dev, net_if_get_device(iface),
			  "handshake through the wrong interface");

	check_peer(sock_c, addr, net_htons(LL_PORT), scope_id);

	memset(&accepted_addr, 0xaa, sizeof(accepted_addr));
	len = sizeof(accepted_addr);
	sock_a = zsock_accept(sock_s, (struct net_sockaddr *)&accepted_addr, &len);
	zassert_true(sock_a >= 0, "accept failed, %d", errno);
	zassert_equal(len, sizeof(accepted_addr), "wrong address length");
	zassert_true(net_ipv6_is_ll_addr(&accepted_addr.sin6_addr),
		     "peer is not link-local");
	zassert_equal(accepted_addr.sin6_scope_id, scope_id,
		      "accept: wrong scope id %u, expected %u",
		      accepted_addr.sin6_scope_id, scope_id);

	check_peer(sock_a, &accepted_addr.sin6_addr, accepted_addr.sin6_port, scope_id);

	ret = zsock_close(sock_a);
	zassert_equal(ret, 0, "close failed, %d", errno);
	ret = zsock_close(sock_c);
	zassert_equal(ret, 0, "close failed, %d", errno);
	ret = zsock_close(sock_s);
	zassert_equal(ret, 0, "close failed, %d", errno);

	k_sleep(K_MSEC(2 * CONFIG_NET_TCP_TIME_WAIT_DELAY));
}

ZTEST(socket_misc_test_suite, test_ipv6_ll_peer_scope_tcp)
{
	static const enum ll_client clients[] = {
		LL_CLIENT_UNBOUND,
		LL_CLIENT_BOUND_ANY,
		LL_CLIENT_BOUND_DEVICE,
	};

	ll_addrs_add();

	ARRAY_FOR_EACH(clients, i) {
		check_tcp_ll_peer(DEV1_NAME, dummy_data1.iface, &ll_addr1, clients[i]);
		check_tcp_ll_peer(DEV2_NAME, dummy_data2.iface, &ll_addr2, clients[i]);
	}
	zassert_not_equal(iface_scope_id(dummy_data1.iface),
			  iface_scope_id(dummy_data2.iface),
			  "interfaces share an index");

	ll_addrs_rm();
}

static void udp_connect(int sock, const struct net_in6_addr *addr, uint8_t scope_id)
{
	struct net_sockaddr_in6 dst = {
		.sin6_family = NET_AF_INET6,
		.sin6_port = net_htons(LL_PORT),
		.sin6_addr = *addr,
		.sin6_scope_id = scope_id,
	};
	int ret;

	ret = zsock_connect(sock, (struct net_sockaddr *)&dst, sizeof(dst));
	zassert_equal(ret, 0, "connect failed, %d", errno);
}

ZTEST(socket_misc_test_suite, test_ipv6_ll_peer_scope_udp)
{
	uint8_t scope_id2 = iface_scope_id(dummy_data2.iface);
	struct net_sockaddr_in6 srv_addr = {
		.sin6_family = NET_AF_INET6,
		.sin6_port = net_htons(LL_PORT),
		.sin6_addr = ll_addr2,
		.sin6_scope_id = scope_id2,
	};
	const struct device *dev2 = net_if_get_device(dummy_data2.iface);
	char recv_buf[8] = { 0 };
	int sock_c, sock_s;
	int ret;

	ll_addrs_add();

	sock_c = zsock_socket(NET_AF_INET6, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(sock_c >= 0, "socket open failed");

	/* A zone given for a link-local peer is kept. */
	udp_connect(sock_c, &ll_addr1, iface_scope_id(dummy_data1.iface));
	check_peer(sock_c, &ll_addr1, net_htons(LL_PORT), iface_scope_id(dummy_data1.iface));

	/* No zone given: none is reported. */
	udp_connect(sock_c, &ll_addr1, 0);
	check_peer(sock_c, &ll_addr1, net_htons(LL_PORT), 0);

	/* A zone given for a global address is not reported. */
	udp_connect(sock_c, &my_ipv6_addr1, iface_scope_id(dummy_data1.iface));
	check_peer(sock_c, &my_ipv6_addr1, net_htons(LL_PORT), 0);

	/* A connected socket sends to a link-local peer through the interface
	 * of the zone.
	 */
	sock_s = zsock_socket(NET_AF_INET6, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(sock_s >= 0, "socket open failed");
	ret = zsock_bind(sock_s, (struct net_sockaddr *)&srv_addr, sizeof(srv_addr));
	zassert_equal(ret, 0, "bind failed, %d", errno);

	udp_connect(sock_c, &ll_addr2, scope_id2);
	check_peer(sock_c, &ll_addr2, net_htons(LL_PORT), scope_id2);

	current_dev = NULL;
	sys_sem_init(&send_sem, 0, 1);
	ret = zsock_send(sock_c, "zone", sizeof("zone"), 0);
	zassert_equal(ret, sizeof("zone"), "send failed, %d", errno);
	ret = sys_sem_take(&send_sem, K_MSEC(100));
	zassert_equal(ret, 0, "iface did not receive packet");
	zassert_equal_ptr(current_dev, dev2, "sent through the wrong interface");

	k_msleep(10);
	ret = zsock_recv(sock_s, recv_buf, sizeof(recv_buf), ZSOCK_MSG_DONTWAIT);
	zassert_equal(ret, sizeof("zone"), "recv failed, %d", errno);
	zassert_mem_equal(recv_buf, "zone", sizeof("zone"), "wrong data");

	ret = zsock_close(sock_s);
	zassert_equal(ret, 0, "close failed, %d", errno);
	ret = zsock_close(sock_c);
	zassert_equal(ret, 0, "close failed, %d", errno);

	ll_addrs_rm();
}

/* Interface-local and link-local multicast peers keep the zone, which selects
 * the interface; wider scopes get none.
 */
ZTEST(socket_misc_test_suite, test_ipv6_mcast_peer_scope_udp)
{
	static const struct net_in6_addr mcast_iface = { { { 0xff, 0x01, 0, 0, 0, 0, 0, 0,
							     0, 0, 0, 0, 0, 0, 0, 0x1 } } };
	static const struct net_in6_addr mcast_link = { { { 0xff, 0x02, 0, 0, 0, 0, 0, 0,
							    0, 0, 0, 0, 0, 0, 0, 0x1 } } };
	static const struct net_in6_addr mcast_site = { { { 0xff, 0x05, 0, 0, 0, 0, 0, 0,
							    0, 0, 0, 0, 0, 0, 0, 0x1 } } };
	uint8_t scope_id2 = iface_scope_id(dummy_data2.iface);
	const struct device *dev2 = net_if_get_device(dummy_data2.iface);
	int sock = -1;
	int ret = 0;

	ll_addrs_add();

	sock = zsock_socket(NET_AF_INET6, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(sock >= 0, "socket open failed");

	udp_connect(sock, &mcast_iface, scope_id2);
	check_peer(sock, &mcast_iface, net_htons(LL_PORT), scope_id2);

	udp_connect(sock, &mcast_site, scope_id2);
	check_peer(sock, &mcast_site, net_htons(LL_PORT), 0);

	udp_connect(sock, &mcast_link, scope_id2);
	check_peer(sock, &mcast_link, net_htons(LL_PORT), scope_id2);

	current_dev = NULL;
	sys_sem_init(&send_sem, 0, 1);
	ret = zsock_send(sock, "zone", sizeof("zone"), 0);
	zassert_equal(ret, sizeof("zone"), "send failed, %d", errno);
	ret = sys_sem_take(&send_sem, K_MSEC(100));
	zassert_equal(ret, 0, "iface did not receive packet");
	zassert_equal_ptr(current_dev, dev2, "sent through the wrong interface");

	ret = zsock_close(sock);
	zassert_equal(ret, 0, "close failed, %d", errno);

	ll_addrs_rm();
}

static void check_connect_fails(int sock, const struct net_in6_addr *addr, uint8_t scope_id,
				int err)
{
	struct net_sockaddr_in6 dst = {
		.sin6_family = NET_AF_INET6,
		.sin6_port = net_htons(LL_PORT),
		.sin6_addr = *addr,
		.sin6_scope_id = scope_id,
	};
	int ret = zsock_connect(sock, (struct net_sockaddr *)&dst, sizeof(dst));

	zassert_equal(ret, -1, "connect to zone %u succeeded", scope_id);
	zassert_equal(errno, err, "connect to zone %u: errno %d, expected %d", scope_id, errno,
		      err);
}

static void check_no_peer(int sock)
{
	struct net_sockaddr_in6 peer = { 0 };
	net_socklen_t len = sizeof(peer);
	int ret = zsock_getpeername(sock, (struct net_sockaddr *)&peer, &len);

	zassert_equal(ret, -1, "getpeername succeeded");
	zassert_equal(errno, ENOTCONN, "getpeername: errno %d, expected %d", errno, ENOTCONN);
}

/* connect() fails for a zone that names no interface, or another interface
 * than the one the socket is bound to, and leaves the socket as it was.
 */
ZTEST(socket_misc_test_suite, test_ipv6_ll_peer_scope_errors)
{
	static const struct {
		enum net_sock_type type;
		enum net_ip_protocol proto;
	} socks[] = {
		{ NET_SOCK_STREAM, NET_IPPROTO_TCP },
		{ NET_SOCK_DGRAM, NET_IPPROTO_UDP },
	};
	uint8_t scope_id1 = iface_scope_id(dummy_data1.iface);
	uint8_t scope_id2 = iface_scope_id(dummy_data2.iface);
	uint8_t no_scope_id = 1U;
	struct net_sockaddr_in6 bind_addr = {
		.sin6_family = NET_AF_INET6,
		.sin6_addr = ll_addr1,
		.sin6_scope_id = scope_id1,
	};
	struct net_sockaddr_in6 global_addr = {
		.sin6_family = NET_AF_INET6,
		.sin6_addr = my_ipv6_addr1,
	};
	struct net_ifreq ifreq = { 0 };
	int sock = -1;
	int ret = 0;

	while (net_if_get_by_index(no_scope_id) != NULL) {
		no_scope_id++;
	}

	ll_addrs_add();

	ARRAY_FOR_EACH(socks, i) {
		sock = zsock_socket(NET_AF_INET6, socks[i].type, socks[i].proto);
		zassert_true(sock >= 0, "socket open failed");
		check_connect_fails(sock, &ll_addr2, no_scope_id, ENODEV);
		check_no_peer(sock);
		ret = zsock_close(sock);
		zassert_equal(ret, 0, "close failed, %d", errno);

		sock = zsock_socket(NET_AF_INET6, socks[i].type, socks[i].proto);
		zassert_true(sock >= 0, "socket open failed");
		strcpy(ifreq.ifr_name, DEV1_NAME);
		ret = zsock_setsockopt(sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_BINDTODEVICE, &ifreq,
				       sizeof(ifreq));
		zassert_equal(ret, 0, "SO_BINDTODEVICE failed, %d", errno);
		check_connect_fails(sock, &ll_addr2, scope_id2, EINVAL);
		check_no_peer(sock);
		ret = zsock_close(sock);
		zassert_equal(ret, 0, "close failed, %d", errno);

		sock = zsock_socket(NET_AF_INET6, socks[i].type, socks[i].proto);
		zassert_true(sock >= 0, "socket open failed");
		ret = zsock_bind(sock, (struct net_sockaddr *)&bind_addr, sizeof(bind_addr));
		zassert_equal(ret, 0, "bind failed, %d", errno);
		check_connect_fails(sock, &ll_addr2, scope_id2, EINVAL);
		check_no_peer(sock);
		ret = zsock_close(sock);
		zassert_equal(ret, 0, "close failed, %d", errno);

		sock = zsock_socket(NET_AF_INET6, socks[i].type, socks[i].proto);
		zassert_true(sock >= 0, "socket open failed");
		ret = zsock_bind(sock, (struct net_sockaddr *)&global_addr, sizeof(global_addr));
		zassert_equal(ret, 0, "bind failed, %d", errno);
		check_connect_fails(sock, &ll_addr2, scope_id2, EINVAL);
		check_no_peer(sock);
		ret = zsock_close(sock);
		zassert_equal(ret, 0, "close failed, %d", errno);
	}

	sock = zsock_socket(NET_AF_INET6, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(sock >= 0, "socket open failed");
	udp_connect(sock, &ll_addr1, scope_id1);
	check_connect_fails(sock, &ll_addr2, no_scope_id, ENODEV);
	check_peer(sock, &ll_addr1, net_htons(LL_PORT), scope_id1);
	ret = zsock_close(sock);
	zassert_equal(ret, 0, "close failed, %d", errno);

	ll_addrs_rm();
}

/* A global peer gets no zone, also on the accepting side. */
ZTEST(socket_misc_test_suite, test_ipv6_global_peer_no_scope_tcp)
{
	struct net_sockaddr_in6 srv_addr = {
		.sin6_family = NET_AF_INET6,
		.sin6_port = net_htons(LL_PORT),
		.sin6_addr = my_ipv6_addr1,
	};
	struct net_sockaddr_in6 accepted_addr;
	net_socklen_t len;
	int sock_s, sock_c, sock_a;
	int ret;

	sock_s = zsock_socket(NET_AF_INET6, NET_SOCK_STREAM, NET_IPPROTO_TCP);
	zassert_true(sock_s >= 0, "socket open failed");
	sock_c = zsock_socket(NET_AF_INET6, NET_SOCK_STREAM, NET_IPPROTO_TCP);
	zassert_true(sock_c >= 0, "socket open failed");

	ret = zsock_bind(sock_s, (struct net_sockaddr *)&srv_addr, sizeof(srv_addr));
	zassert_equal(ret, 0, "bind failed, %d", errno);
	ret = zsock_listen(sock_s, 1);
	zassert_equal(ret, 0, "listen failed, %d", errno);
	ret = zsock_connect(sock_c, (struct net_sockaddr *)&srv_addr, sizeof(srv_addr));
	zassert_equal(ret, 0, "connect failed, %d", errno);

	check_peer(sock_c, &my_ipv6_addr1, net_htons(LL_PORT), 0);

	memset(&accepted_addr, 0xaa, sizeof(accepted_addr));
	len = sizeof(accepted_addr);
	sock_a = zsock_accept(sock_s, (struct net_sockaddr *)&accepted_addr, &len);
	zassert_true(sock_a >= 0, "accept failed, %d", errno);
	zassert_false(net_ipv6_is_ll_addr(&accepted_addr.sin6_addr), "peer is link-local");
	zassert_equal(accepted_addr.sin6_scope_id, 0, "accept: scope id %u for a global peer",
		      accepted_addr.sin6_scope_id);

	check_peer(sock_a, &accepted_addr.sin6_addr, accepted_addr.sin6_port, 0);

	ret = zsock_close(sock_a);
	zassert_equal(ret, 0, "close failed, %d", errno);
	ret = zsock_close(sock_c);
	zassert_equal(ret, 0, "close failed, %d", errno);
	ret = zsock_close(sock_s);
	zassert_equal(ret, 0, "close failed, %d", errno);

	k_sleep(K_MSEC(2 * CONFIG_NET_TCP_TIME_WAIT_DELAY));
}

#define ANY_PORT 4252

/* TCP from a client bound to the unspecified address, to an address of the
 * given interface: bind() runs before the peer is known, so the interface
 * must be picked again at connect() time. The handshake goes through that
 * interface and the client reports the address of that interface.
 *
 * zexpect is used once the sockets are open, so that a failure closes them
 * and does not make the tests that run later fail at socket().
 */
static void check_tcp_bound_any(int family, struct net_if *iface,
				const struct net_sockaddr *srv_addr, net_socklen_t addr_len)
{
	struct net_sockaddr_storage any_addr = {0};
	struct net_sockaddr_storage local;
	net_socklen_t len;
	int sock_s, sock_c, sock_a = -1;
	int ret;

	any_addr.ss_family = family;

	sock_s = zsock_socket(family, NET_SOCK_STREAM, NET_IPPROTO_TCP);
	zassert_true(sock_s >= 0, "socket open failed, %d", errno);
	sock_c = zsock_socket(family, NET_SOCK_STREAM, NET_IPPROTO_TCP);
	if (sock_c < 0) {
		zsock_close(sock_s);
		zassert_unreachable("socket open failed, %d", errno);
	}

	ret = zsock_bind(sock_s, srv_addr, addr_len);
	zexpect_equal(ret, 0, "bind failed, %d", errno);
	if (ret < 0) {
		goto out;
	}

	ret = zsock_listen(sock_s, 1);
	zexpect_equal(ret, 0, "listen failed, %d", errno);
	if (ret < 0) {
		goto out;
	}

	ret = zsock_bind(sock_c, net_sad(&any_addr), addr_len);
	zexpect_equal(ret, 0, "bind failed, %d", errno);
	if (ret < 0) {
		goto out;
	}

	current_dev = NULL;
	ret = zsock_connect(sock_c, srv_addr, addr_len);
	zexpect_equal(ret, 0, "connect failed, %d", errno);
	if (ret < 0) {
		goto out;
	}

	zexpect_equal_ptr(current_dev, net_if_get_device(iface),
			  "handshake through the wrong interface");

	len = sizeof(local);
	ret = zsock_getsockname(sock_c, net_sad(&local), &len);
	zexpect_equal(ret, 0, "getsockname failed, %d", errno);
	if (ret == 0 && family == NET_AF_INET) {
		zexpect_true(net_ipv4_addr_cmp(&net_sin(net_sad(&local))->sin_addr,
					       &net_sin(srv_addr)->sin_addr),
			     "wrong local address");
	} else if (ret == 0) {
		zexpect_true(net_ipv6_addr_cmp(&net_sin6(net_sad(&local))->sin6_addr,
					       &net_sin6(srv_addr)->sin6_addr),
			     "wrong local address");
	}

	sock_a = zsock_accept(sock_s, NULL, NULL);
	zexpect_true(sock_a >= 0, "accept failed, %d", errno);

out:
	if (sock_a >= 0) {
		zexpect_equal(zsock_close(sock_a), 0, "close failed, %d", errno);
	}
	zexpect_equal(zsock_close(sock_c), 0, "close failed, %d", errno);
	zexpect_equal(zsock_close(sock_s), 0, "close failed, %d", errno);

	k_sleep(K_MSEC(2 * CONFIG_NET_TCP_TIME_WAIT_DELAY));
}

ZTEST(socket_misc_test_suite, test_ipv4_tcp_bound_any)
{
	struct net_sockaddr_in srv_addr = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(ANY_PORT),
	};

	srv_addr.sin_addr = my_ipv4_addr1;
	check_tcp_bound_any(NET_AF_INET, dummy_data1.iface, (struct net_sockaddr *)&srv_addr,
			    sizeof(srv_addr));
	srv_addr.sin_addr = my_ipv4_addr2;
	check_tcp_bound_any(NET_AF_INET, dummy_data2.iface, (struct net_sockaddr *)&srv_addr,
			    sizeof(srv_addr));
}

ZTEST(socket_misc_test_suite, test_ipv6_tcp_bound_any)
{
	struct net_sockaddr_in6 srv_addr = {
		.sin6_family = NET_AF_INET6,
		.sin6_port = net_htons(ANY_PORT),
	};

	srv_addr.sin6_addr = my_ipv6_addr1;
	check_tcp_bound_any(NET_AF_INET6, dummy_data1.iface, (struct net_sockaddr *)&srv_addr,
			    sizeof(srv_addr));
	srv_addr.sin6_addr = my_ipv6_addr2;
	check_tcp_bound_any(NET_AF_INET6, dummy_data2.iface, (struct net_sockaddr *)&srv_addr,
			    sizeof(srv_addr));
}

enum udp_binding {
	UDP_BIND_ANY,
	UDP_BIND_DEVICE,
	UDP_BIND_ADDRESS,
};

static void check_udp_reconnect(net_sa_family_t family, enum udp_binding binding)
{
	struct dummy_context *const devices[] = {&dummy_data1, &dummy_data2};
	struct net_sockaddr_storage destination = {.ss_family = family};
	struct net_sockaddr_storage local = {.ss_family = family};
	const net_socklen_t len = ADDR_SIZE(family);
	char payload = 'x';
	char received = 0;
	int sender = zsock_socket(family, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	int receiver = zsock_socket(family, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	struct zsock_pollfd pfd = {.fd = receiver, .events = ZSOCK_POLLIN};

	zassert_true(sender >= 0);
	zassert_true(receiver >= 0);
	if (binding == UDP_BIND_DEVICE) {
		struct net_ifreq dev = {.ifr_name = DEV1_NAME};

		zassert_ok(zsock_setsockopt(sender, ZSOCK_SOL_SOCKET, ZSOCK_SO_BINDTODEVICE,
					    &dev, sizeof(dev)));
	} else if (binding == UDP_BIND_ADDRESS) {
		if (family == NET_AF_INET) {
			net_sin(net_sad(&local))->sin_addr = my_ipv4_addr1;
		} else {
			net_sin6(net_sad(&local))->sin6_addr = my_ipv6_addr1;
		}
	}
	zassert_ok(zsock_bind(sender, net_sad(&local), len));
	if (family == NET_AF_INET) {
		net_sin(net_sad(&destination))->sin_port = net_htons(ANY_PORT);
	} else {
		net_sin6(net_sad(&destination))->sin6_port = net_htons(ANY_PORT);
	}
	zassert_ok(zsock_bind(receiver, net_sad(&destination), len));

	for (size_t i = 0; i < ARRAY_SIZE(devices); i++) {
		struct net_if *expected = dummy_data1.iface;
		struct net_sockaddr_storage source = {0};
		struct net_sockaddr *src = net_sad(&source);
		net_socklen_t source_len = sizeof(source);
		int ret;
		int sem_ret;

		if (family == NET_AF_INET) {
			net_sin(net_sad(&destination))->sin_addr = *devices[i]->ipv4_addr;
		} else {
			net_sin6(net_sad(&destination))->sin6_addr = *devices[i]->ipv6_addr;
		}

		while (sys_sem_take(&send_sem, K_NO_WAIT) == 0) {
		}
		current_dev = NULL;
		ret = zsock_connect(sender, net_sad(&destination), len);
		zexpect_ok(ret, "connect failed: %d", errno);
		if (ret != 0) {
			break;
		}

		ret = zsock_send(sender, &payload, sizeof(payload), 0);
		zexpect_equal(ret, sizeof(payload), "send failed: %d", errno);
		if (ret != sizeof(payload)) {
			break;
		}

		/* Skip stale wakeups left by earlier asynchronous sends. */
		do {
			sem_ret = sys_sem_take(&send_sem, K_MSEC(100));
		} while (sem_ret == 0 && current_dev == NULL);
		zexpect_ok(sem_ret);
		if (binding == UDP_BIND_ANY) {
			expected = devices[i]->iface;
			ret = zsock_poll(&pfd, 1, 1000);
			zexpect_equal(ret, 1);
			if (ret == 1) {
				zexpect_equal(zsock_recv(receiver, &received, sizeof(received),
							 ZSOCK_MSG_DONTWAIT), sizeof(received));
				zexpect_equal(received, payload);
			}
		} else if (binding == UDP_BIND_ADDRESS) {
			zassert_ok(zsock_getsockname(sender, src, &source_len));
			if (family == NET_AF_INET) {
				zexpect_true(net_ipv4_addr_cmp(&net_sin(src)->sin_addr,
							       &my_ipv4_addr1));
			} else {
				zexpect_true(net_ipv6_addr_cmp(&net_sin6(src)->sin6_addr,
							       &my_ipv6_addr1));
			}
		}
		zexpect_equal_ptr(current_dev, net_if_get_device(expected));
	}
	zassert_ok(zsock_close(receiver));
	zassert_ok(zsock_close(sender));
}

ZTEST(socket_misc_test_suite, test_ipv4_udp_bound_any_reconnect)
{
	check_udp_reconnect(NET_AF_INET, UDP_BIND_ANY);
}

ZTEST(socket_misc_test_suite, test_ipv6_udp_bound_any_reconnect)
{
	check_udp_reconnect(NET_AF_INET6, UDP_BIND_ANY);
}

ZTEST(socket_misc_test_suite, test_udp_bound_device_reconnect)
{
	check_udp_reconnect(NET_AF_INET, UDP_BIND_DEVICE);
	check_udp_reconnect(NET_AF_INET6, UDP_BIND_DEVICE);
}

ZTEST(socket_misc_test_suite, test_udp_bound_address_reconnect)
{
	check_udp_reconnect(NET_AF_INET, UDP_BIND_ADDRESS);
	check_udp_reconnect(NET_AF_INET6, UDP_BIND_ADDRESS);
}

/* A client bound to 0.0.0.0 gets the interface of its peer at connect() time,
 * so the subnet broadcast of that interface is refused, also when it is not the
 * default one. An unbound client is covered by test_tcp_connect_not_unicast.
 */
ZTEST(socket_misc_test_suite, test_ipv4_tcp_bound_any_subnet_bcast)
{
	struct net_sockaddr_in any_addr = {
		.sin_family = NET_AF_INET,
	};
	struct net_sockaddr_in dst = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(DST_PORT),
	};
	int sock;
	int ret;

	/* Subnet broadcast of my_ipv4_addr2 (dummy_2) with the default netmask */
	ret = zsock_inet_pton(NET_AF_INET, "192.0.2.255", &dst.sin_addr);
	zassert_equal(ret, 1, "cannot parse address");

	sock = zsock_socket(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP);
	zassert_true(sock >= 0, "socket open failed, %d", errno);

	ret = zsock_bind(sock, (struct net_sockaddr *)&any_addr, sizeof(any_addr));
	zexpect_equal(ret, 0, "bind failed, %d", errno);

	current_dev = NULL;
	sys_sem_init(&send_sem, 0, 1);

	ret = zsock_connect(sock, (struct net_sockaddr *)&dst, sizeof(dst));
	zexpect_equal(ret, -1, "connect succeeded");
	zexpect_equal(errno, EADDRNOTAVAIL, "connect: errno %d, expected %d", errno, EADDRNOTAVAIL);

	ret = sys_sem_take(&send_sem, K_MSEC(100));
	zexpect_not_equal(ret, 0, "connect sent a packet");

	ret = zsock_close(sock);
	zexpect_equal(ret, 0, "close failed, %d", errno);
}

static void *setup(void)
{
	k_thread_system_pool_assign(k_current_get());

	/* dummy_send() gives the semaphore for every packet, also in tests
	 * that never take it.
	 */
	sys_sem_init(&send_sem, 0, 1);

	return NULL;
}

ZTEST_USER(socket_misc_test_suite, test_ipv4)
{
	test_ipv4_so_bindtodevice();
	test_ipv4_so_bindtodevice_addr();
	test_ipv4_getpeername();
}

ZTEST_USER(socket_misc_test_suite, test_ipv6)
{
	test_ipv6_so_bindtodevice();
	test_ipv6_so_bindtodevice_addr();
	test_ipv6_getpeername();
}

ZTEST_USER(socket_misc_test_suite, test_ipv4_mapped_to_ipv6_disabled)
{
	test_ipv4_mapped_to_ipv6_disabled();
}

ZTEST_USER(socket_misc_test_suite, test_ipv4_mapped_to_ipv6_enabled)
{
	test_ipv4_mapped_to_ipv6_enabled();
}

ZTEST(socket_misc_test_suite, test_ipv4_mapped_to_ipv6_server)
{
	test_ipv4_mapped_to_ipv6_server();
}

ZTEST(socket_misc_test_suite, test_so_domain_socket_option)
{
	int ret;
	int sock_u;
	int sock_t;
	net_socklen_t optlen = sizeof(int);
	int domain;

	sock_t = zsock_socket(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP);
	zassert_true(sock_t >= 0, "TCP socket open failed");
	sock_u = zsock_socket(NET_AF_INET6, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(sock_u >= 0, "UDP socket open failed");

	ret = zsock_getsockopt(sock_t, ZSOCK_SOL_SOCKET, ZSOCK_SO_DOMAIN, &domain, &optlen);
	zassert_equal(ret, 0, "getsockopt failed, %d", -errno);
	zassert_equal(domain, NET_AF_INET, "Mismatch domain value %d vs %d",
		      NET_AF_INET, domain);

	ret = zsock_getsockopt(sock_u, ZSOCK_SOL_SOCKET, ZSOCK_SO_DOMAIN, &domain, &optlen);
	zassert_equal(ret, 0, "getsockopt failed, %d", -errno);
	zassert_equal(domain, NET_AF_INET6, "Mismatch domain value %d vs %d",
		      NET_AF_INET6, domain);

	/* setsockopt() is not supported for this option */
	domain = NET_AF_INET;
	ret = zsock_setsockopt(sock_u, ZSOCK_SOL_SOCKET, ZSOCK_SO_DOMAIN, &domain, optlen);
	zassert_equal(ret, -1, "setsockopt succeed");
	zassert_equal(errno, ENOPROTOOPT, "Invalid errno %d", errno);

	ret = zsock_close(sock_t);
	zassert_equal(ret, 0, "close failed, %d", -errno);
	ret = zsock_close(sock_u);
	zassert_equal(ret, 0, "close failed, %d", -errno);
}

/* TCP connect() to a multicast or broadcast address fails at once with
 * EADDRNOTAVAIL and sends nothing.
 */
static void check_tcp_connect_not_unicast(int family, const char *addr_str)
{
	struct net_sockaddr_storage dst = { 0 };
	net_socklen_t len;
	int sock;
	int ret;

	if (family == NET_AF_INET6) {
		net_sin6(net_sad(&dst))->sin6_family = NET_AF_INET6;
		net_sin6(net_sad(&dst))->sin6_port = net_htons(DST_PORT);
		ret = zsock_inet_pton(NET_AF_INET6, addr_str, &net_sin6(net_sad(&dst))->sin6_addr);
		len = sizeof(struct net_sockaddr_in6);
	} else {
		net_sin(net_sad(&dst))->sin_family = NET_AF_INET;
		net_sin(net_sad(&dst))->sin_port = net_htons(DST_PORT);
		ret = zsock_inet_pton(NET_AF_INET, addr_str, &net_sin(net_sad(&dst))->sin_addr);
		len = sizeof(struct net_sockaddr_in);
	}

	zassert_equal(ret, 1, "cannot parse %s", addr_str);

	sock = zsock_socket(family, NET_SOCK_STREAM, NET_IPPROTO_TCP);
	zassert_true(sock >= 0, "socket open failed, %d", errno);

	current_dev = NULL;
	sys_sem_init(&send_sem, 0, 1);

	ret = zsock_connect(sock, net_sad(&dst), len);
	zexpect_equal(ret, -1, "connect to %s succeeded", addr_str);
	zexpect_equal(errno, EADDRNOTAVAIL, "connect to %s: errno %d, expected %d", addr_str, errno,
		      EADDRNOTAVAIL);

	ret = sys_sem_take(&send_sem, K_MSEC(100));
	zexpect_not_equal(ret, 0, "connect to %s sent a packet", addr_str);
	zexpect_is_null(current_dev, "connect to %s sent a packet", addr_str);

	ret = zsock_close(sock);
	zexpect_equal(ret, 0, "close failed, %d", errno);
}

ZTEST(socket_misc_test_suite, test_tcp_connect_not_unicast)
{
	check_tcp_connect_not_unicast(NET_AF_INET6, "ff02::1");
	check_tcp_connect_not_unicast(NET_AF_INET6, "ff0e::1");
	check_tcp_connect_not_unicast(NET_AF_INET, "224.0.0.1");
	check_tcp_connect_not_unicast(NET_AF_INET, "239.255.0.1");
	check_tcp_connect_not_unicast(NET_AF_INET, "255.255.255.255");
	/* Subnet broadcast of TEST_MY_IPV4_ADDR with the default netmask */
	check_tcp_connect_not_unicast(NET_AF_INET, "192.0.1.255");
}

static int fake_sock_obj;
static ZTEST_BMEM int fake_op_calls;
static ZTEST_BMEM int fake_close_calls;

static int fake_bind(void *obj, const struct net_sockaddr *addr, net_socklen_t addrlen)
{
	fake_op_calls++;
	return 0;
}

static int fake_shutdown(void *obj, int how)
{
	fake_op_calls++;
	return 0;
}

static int fake_ioctl(void *obj, unsigned int request, va_list args)
{
	if (request != ZFD_IOCTL_SET_LOCK) {
		fake_op_calls++;
	}
	return 0;
}

static int fake_close2(void *obj, int fd)
{
	fake_close_calls++;
	return 0;
}

static const struct socket_op_vtable fake_sock_vtable = {
	.fd_vtable = {
		.close2 = fake_close2,
		.ioctl = fake_ioctl,
	},
	.shutdown = fake_shutdown,
	.bind = fake_bind,
};

static const struct socket_op_vtable fake_no_method_vtable = {
	.fd_vtable = {
		.close2 = fake_close2,
		.ioctl = fake_ioctl,
	},
};

static void fake_sock_set_vtable(int fd, const struct socket_op_vtable *vtable)
{
	zvfs_finalize_typed_fd(fd, &fake_sock_obj, (const struct fd_op_vtable *)vtable,
			       ZVFS_MODE_IFSOCK);
}

static int fake_sock_open(void)
{
	int fd = zvfs_reserve_fd();

	zassert_true(fd >= 0, "no free fd");
	fake_sock_set_vtable(fd, &fake_sock_vtable);
	return fd;
}

ZTEST(socket_misc_test_suite, test_unsupported_call_does_not_leak_fd)
{
	int fd;
	int ret;
	int i;

	fake_close_calls = 0;
	fd = fake_sock_open();
	for (i = 0; i < 50; i++) {
		ret = zsock_listen(fd, 1);
		zassert_equal(ret, -1, "listen succeeded");
		zassert_equal(errno, EOPNOTSUPP, "wrong errno %d", errno);
	}
	zassert_equal(zsock_close(fd), 0, "close failed");
	zassert_equal(fake_close_calls, 1, "close2 did not run");

	for (i = 0; i < ZVFS_OPEN_SIZE + 10; i++) {
		fd = fake_sock_open();
		ret = zsock_listen(fd, 1);
		zassert_equal(ret, -1, "listen succeeded");
		zassert_equal(errno, EOPNOTSUPP, "wrong errno %d", errno);
		zassert_equal(zsock_bind(fd, NULL, 0), 0, "bind failed");
		zassert_equal(zsock_close(fd), 0, "close failed");
	}

	fd = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(fd >= 0, "UDP socket open failed after %d rounds", i);
	zassert_equal(zsock_close(fd), 0, "close failed");
}

static K_THREAD_STACK_DEFINE(queued_stack, 2048);
static struct k_thread queued_thread;
static ZTEST_BMEM bool queued_created;
static ZTEST_BMEM volatile int queued_entered;
static ZTEST_BMEM volatile int queued_done;
static ZTEST_BMEM volatile int queued_ret;
static ZTEST_BMEM volatile int queued_errno;
static ZTEST_BMEM struct net_sockaddr_in queued_addr;
static ZTEST_BMEM int queued_avail;

enum queued_call {
	QUEUED_BIND,
	QUEUED_SHUTDOWN,
	QUEUED_FCNTL,
	QUEUED_IOCTL,
};

static void queued_caller(void *p1, void *p2, void *p3)
{
	int fd = POINTER_TO_INT(p1);

	queued_entered = 1;
	switch (POINTER_TO_INT(p2)) {
	case QUEUED_BIND:
		queued_ret = zsock_bind(fd, (struct net_sockaddr *)&queued_addr,
					 sizeof(queued_addr));
		break;
	case QUEUED_SHUTDOWN:
		queued_ret = zsock_shutdown(fd, ZSOCK_SHUT_RD);
		break;
	case QUEUED_FCNTL:
		queued_ret = zsock_fcntl(fd, ZVFS_F_GETFL, 0);
		break;
	case QUEUED_IOCTL:
		queued_ret = zsock_ioctl(fd, ZFD_IOCTL_FIONREAD, &queued_avail);
		break;
	default:
		break;
	}
	queued_errno = errno;
	queued_done = 1;
}

static void call_queued_during_close(enum queued_call call)
{
	const struct fd_op_vtable *vt;
	struct k_mutex *lock;
	char state[32];
	int fd;

	if (arch_num_cpus() > 1) {
		ztest_test_skip();
	}

	fake_op_calls = 0;
	fake_close_calls = 0;
	queued_entered = 0;
	queued_done = 0;
	fd = fake_sock_open();

	zassert_not_null(zvfs_get_fd_obj_and_vtable(fd, &vt, &lock), "lookup failed");
	zassert_equal(k_mutex_lock(lock, K_FOREVER), 0, "lock failed");

	queued_created = true;
	k_thread_create(&queued_thread, queued_stack, K_THREAD_STACK_SIZEOF(queued_stack),
			queued_caller, INT_TO_POINTER(fd), INT_TO_POINTER(call), NULL,
			k_thread_priority_get(k_current_get()) - 1, 0, K_NO_WAIT);
	k_yield();

	zassert_equal(queued_entered, 1, "caller did not start");
	zassert_not_null(strstr(k_thread_state_str(&queued_thread, state, sizeof(state)),
				"pending"),
			 "caller is not blocked on the lock: %s", state);
	zassert_equal(queued_done, 0, "caller was not blocked on the lock");
	zassert_equal(fake_op_calls, 0, "op ran while the lock was held");

	zassert_equal(zsock_close(fd), 0, "close failed");
	zassert_equal(fake_close_calls, 1, "close2 did not run");
	k_mutex_unlock(lock);

	zassert_equal(k_thread_join(&queued_thread, K_SECONDS(2)), 0, "caller did not return");
	queued_created = false;
	zassert_equal(queued_ret, -1, "call on a closed socket succeeded");
	zassert_equal(queued_errno, EBADF, "wrong errno %d", queued_errno);
	zassert_equal(fake_op_calls, 0, "op ran on a closed socket");

	zassert_equal(zvfs_reserve_fd(), fd, "fd %d was not freed, reference leaked", fd);
	zvfs_free_fd(fd);
}

ZTEST(socket_misc_test_suite, test_call_queued_during_close_gets_ebadf)
{
	call_queued_during_close(QUEUED_BIND);
}

ZTEST(socket_misc_test_suite, test_shutdown_queued_during_close_gets_ebadf)
{
	call_queued_during_close(QUEUED_SHUTDOWN);
}

ZTEST(socket_misc_test_suite, test_fcntl_queued_during_close_gets_ebadf)
{
	call_queued_during_close(QUEUED_FCNTL);
}

ZTEST(socket_misc_test_suite, test_ioctl_queued_during_close_gets_ebadf)
{
	call_queued_during_close(QUEUED_IOCTL);
}

static void unsupported_call(enum queued_call call, bool replaced_while_queued, int err)
{
	const struct fd_op_vtable *vt;
	struct k_mutex *lock;
	int done;
	int fd;

	if (arch_num_cpus() > 1) {
		ztest_test_skip();
	}

	fake_op_calls = 0;
	queued_entered = 0;
	queued_done = 0;
	fd = fake_sock_open();
	if (!replaced_while_queued) {
		fake_sock_set_vtable(fd, &fake_no_method_vtable);
	}

	zassert_not_null(zvfs_get_fd_obj_and_vtable(fd, &vt, &lock), "lookup failed");
	zassert_equal(k_mutex_lock(lock, K_FOREVER), 0, "lock failed");

	queued_created = true;
	k_thread_create(&queued_thread, queued_stack, K_THREAD_STACK_SIZEOF(queued_stack),
			queued_caller, INT_TO_POINTER(fd), INT_TO_POINTER(call), NULL,
			k_thread_priority_get(k_current_get()) - 1, 0, K_NO_WAIT);
	k_yield();

	done = queued_done;
	if (replaced_while_queued) {
		fake_sock_set_vtable(fd, &fake_no_method_vtable);
	}
	zassert_equal(k_mutex_unlock(lock), 0, "unlock failed");
	zassert_equal(k_thread_join(&queued_thread, K_SECONDS(2)), 0, "caller did not return");
	queued_created = false;
	zassert_equal(zsock_close(fd), 0, "close failed");

	zassert_equal(queued_entered, 1, "caller did not start");
	zassert_equal(done, replaced_while_queued ? 0 : 1, "call %s the fd lock",
		      replaced_while_queued ? "did not wait on" : "waited on");
	zassert_equal(queued_ret, -1, "unsupported call succeeded");
	zassert_equal(queued_errno, err, "wrong errno %d", queued_errno);
	zassert_equal(fake_op_calls, 0, "op ran");
	zassert_equal(zvfs_reserve_fd(), fd, "fd %d was not freed, reference leaked", fd);
	zvfs_free_fd(fd);
}

ZTEST(socket_misc_test_suite, test_unsupported_call_refused_without_lock)
{
	unsupported_call(QUEUED_BIND, false, EOPNOTSUPP);
}

ZTEST(socket_misc_test_suite, test_unsupported_shutdown_refused_without_lock)
{
	unsupported_call(QUEUED_SHUTDOWN, false, ENOTSUP);
}

ZTEST(socket_misc_test_suite, test_call_support_rechecked_under_lock)
{
	unsupported_call(QUEUED_BIND, true, EOPNOTSUPP);
}

ZTEST(socket_misc_test_suite, test_shutdown_support_rechecked_under_lock)
{
	unsupported_call(QUEUED_SHUTDOWN, true, ENOTSUP);
}

static void user_call_refused_without_lock(enum queued_call call)
{
	const struct fd_op_vtable *vt;
	struct k_mutex *lock;
	int done;
	int fd;

	if (!IS_ENABLED(CONFIG_USERSPACE) || arch_num_cpus() > 1) {
		ztest_test_skip();
	}

	fake_op_calls = 0;
	queued_entered = 0;
	queued_done = 0;
	fd = fake_sock_open();

	zassert_not_null(zvfs_get_fd_obj_and_vtable(fd, &vt, &lock), "lookup failed");
	zassert_equal(k_mutex_lock(lock, K_FOREVER), 0, "lock failed");

	queued_created = true;
	k_thread_create(&queued_thread, queued_stack, K_THREAD_STACK_SIZEOF(queued_stack),
			queued_caller, INT_TO_POINTER(fd), INT_TO_POINTER(call), NULL,
			k_thread_priority_get(k_current_get()) - 1, K_USER, K_NO_WAIT);
	k_yield();

	done = queued_done;
	zassert_equal(k_mutex_unlock(lock), 0, "unlock failed");
	zassert_equal(k_thread_join(&queued_thread, K_SECONDS(2)), 0, "caller did not return");
	queued_created = false;
	zassert_equal(zsock_close(fd), 0, "close failed");

	zassert_equal(queued_entered, 1, "caller did not start");
	zassert_equal(done, 1, "user call on a non-socket object waited on the fd lock");
	zassert_equal(queued_ret, -1, "user call on a non-socket object succeeded");
	zassert_equal(queued_errno, EBADF, "wrong errno %d", queued_errno);
	zassert_equal(fake_op_calls, 0, "op ran for a user call on a non-socket object");
	zassert_equal(zvfs_reserve_fd(), fd, "fd %d was not freed, reference leaked", fd);
	zvfs_free_fd(fd);
}

ZTEST(socket_misc_test_suite, test_user_call_refused_without_lock)
{
	user_call_refused_without_lock(QUEUED_BIND);
}

ZTEST(socket_misc_test_suite, test_user_shutdown_refused_without_lock)
{
	user_call_refused_without_lock(QUEUED_SHUTDOWN);
}

ZTEST(socket_misc_test_suite, test_user_fcntl_refused_without_lock)
{
	user_call_refused_without_lock(QUEUED_FCNTL);
}

ZTEST(socket_misc_test_suite, test_user_ioctl_refused_without_lock)
{
	user_call_refused_without_lock(QUEUED_IOCTL);
}

ZTEST(socket_misc_test_suite, test_user_call_rechecked_under_lock)
{
	const struct fd_op_vtable *vt;
	struct k_mutex *lock;
	void *ctx;
	int done;
	int fd;

	if (!IS_ENABLED(CONFIG_USERSPACE) || arch_num_cpus() > 1) {
		ztest_test_skip();
	}

	queued_entered = 0;
	queued_done = 0;
	fd = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(fd >= 0, "UDP socket open failed");
	ctx = zsock_get_context_object(fd);
	zassert_not_null(ctx, "no context for the socket");

	zassert_not_null(zvfs_get_fd_obj_and_vtable(fd, &vt, &lock), "lookup failed");
	zassert_equal(k_mutex_lock(lock, K_FOREVER), 0, "lock failed");

	queued_created = true;
	k_thread_create(&queued_thread, queued_stack, K_THREAD_STACK_SIZEOF(queued_stack),
			queued_caller, INT_TO_POINTER(fd), INT_TO_POINTER(QUEUED_FCNTL), NULL,
			k_thread_priority_get(k_current_get()) - 1, K_USER, K_FOREVER);
	k_object_access_grant(ctx, &queued_thread);
	k_thread_start(&queued_thread);
	k_yield();

	done = queued_done;
	k_object_access_revoke(ctx, &queued_thread);
	zassert_equal(k_mutex_unlock(lock), 0, "unlock failed");
	zassert_equal(k_thread_join(&queued_thread, K_SECONDS(2)), 0, "caller did not return");
	queued_created = false;
	zassert_equal(zsock_close(fd), 0, "close failed");

	zassert_equal(queued_entered, 1, "caller did not start");
	zassert_equal(done, 0, "caller with access did not wait on the fd lock");
	zassert_equal(queued_ret, -1, "call went on after access was revoked");
	zassert_equal(queued_errno, EBADF, "wrong errno %d", queued_errno);
	zassert_equal(zvfs_reserve_fd(), fd, "fd %d was not freed, reference leaked", fd);
	zvfs_free_fd(fd);
}

static void after(void *arg)
{
	ARG_UNUSED(arg);

	if (queued_created) {
		k_thread_abort(&queued_thread);
		queued_created = false;
	}
}

static void *tcp_accept_setup(void)
{
	static struct tcp_accept_fixture fixture;

	(void)setup();
	return &fixture;
}

static void tcp_accept_before(void *data)
{
	struct tcp_accept_fixture *fixture = data;

	for (size_t i = 0; i < ARRAY_SIZE(fixture->pairs); i++) {
		fixture->pairs[i] = (struct tcp_test_pair){.listener = -1, .client = -1,
							   .accepted = -1};
	}
	fixture->added_address = false;
}

static void tcp_accept_after(void *data)
{
	struct tcp_accept_fixture *fixture = data;

	for (size_t i = 0; i < ARRAY_SIZE(fixture->pairs); i++) {
		struct tcp_test_pair *pair = &fixture->pairs[i];

		if (pair->accepted >= 0) {
			zexpect_ok(zsock_close(pair->accepted));
		}
		if (pair->client >= 0) {
			zexpect_ok(zsock_close(pair->client));
		}
		if (pair->listener >= 0) {
			zexpect_ok(zsock_close(pair->listener));
		}
	}
	k_sleep(K_MSEC(2 * CONFIG_NET_TCP_TIME_WAIT_DELAY));
	if (fixture->added_address) {
		zexpect_true(net_if_ipv4_addr_rm(dummy_data2.iface, &my_ipv4_addr1));
	}
}

ZTEST_SUITE(tcp_accept, NULL, tcp_accept_setup, tcp_accept_before, tcp_accept_after, NULL);
ZTEST_SUITE(socket_misc_test_suite, NULL, setup, NULL, after, NULL);

/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/logging/log.h>
#include <zephyr/net/dummy.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/snmp.h>
#include <zephyr/net/socket.h>
#include <zephyr/ztest.h>

/* net_private.h logs to the module of the file that includes it */
LOG_MODULE_REGISTER(snmp_test_transport, LOG_LEVEL_INF);

#include "helpers.h"
#include "net_private.h"
#include "snmp_ber.h"
#include "test_objects.h"

#define REPLY_TIMEOUT_MS 500

/* Port of a notification receiver on loopback */
#define RECEIVER_PORT 16170

/* Largest datagram the loopback interface carries over IPv4 */
#define LOOPBACK_PAYLOAD (CONFIG_NET_LOOPBACK_MTU - NET_IPV4UDPH_LEN)

/* GetRequest, version 2c, community "public", request-id 1, for 1.3.6.1.7.1.1.0 */
static const uint8_t get_a[] = {0x30, 0x25, 0x02, 0x01, 0x01, 0x04, 0x06, 0x70, 0x75, 0x62,
				0x6C, 0x69, 0x63, 0xA0, 0x18, 0x02, 0x01, 0x01, 0x02, 0x01,
				0x00, 0x02, 0x01, 0x00, 0x30, 0x0D, 0x30, 0x0B, 0x06, 0x07,
				0x2B, 0x06, 0x01, 0x07, 0x01, 0x01, 0x00, 0x05, 0x00};

/* A second loopback address, to check which one the agent answers from */
#define SECOND_IPV4_ADDR "127.0.0.2"

static const char *server_ipv4 = "127.0.0.1";

/* Address the IPv4 client binds to, or NULL to let the stack choose. On
 * loopback an unbound client is given the destination as its own source,
 * so the reply's destination then selects the same address and a check of
 * the reply source proves nothing; a bound client makes the two differ.
 */
static const char *client_ipv4;

static int client_socket(net_sa_family_t family, struct net_sockaddr_storage *server,
			 net_socklen_t *server_len)
{
	int sock;

	memset(server, 0, sizeof(*server));

	if (family == NET_AF_INET) {
		struct net_sockaddr_in *addr4 = net_sin(net_sad(server));

		addr4->sin_family = NET_AF_INET;
		addr4->sin_port = net_htons(CONFIG_SNMP_PORT);
		zassert_equal(zsock_inet_pton(NET_AF_INET, server_ipv4, &addr4->sin_addr), 1);
		*server_len = sizeof(*addr4);
	} else {
		struct net_sockaddr_in6 *addr6 = net_sin6(net_sad(server));

		addr6->sin6_family = NET_AF_INET6;
		addr6->sin6_port = net_htons(CONFIG_SNMP_PORT);
		zassert_equal(zsock_inet_pton(NET_AF_INET6, "::1", &addr6->sin6_addr), 1);
		*server_len = sizeof(*addr6);
	}

	sock = zsock_socket(family, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(sock >= 0, "Cannot create client socket (%d)", -errno);

	if (family == NET_AF_INET && client_ipv4 != NULL) {
		struct net_sockaddr_in local = {.sin_family = NET_AF_INET};

		zassert_equal(zsock_inet_pton(NET_AF_INET, client_ipv4, &local.sin_addr), 1);
		zassert_ok(zsock_bind(sock, (struct net_sockaddr *)&local, sizeof(local)),
			   "Cannot bind client to %s (%d)", client_ipv4, -errno);
	}

	return sock;
}

/* Send a request and return the reply length, or -1 when none arrived. */
static int query(net_sa_family_t family, const uint8_t *request, size_t request_len, uint8_t *reply,
		 size_t reply_size)
{
	struct net_sockaddr_storage server;
	net_socklen_t server_len;
	struct zsock_pollfd fds[1];
	int sock, ret;

	sock = client_socket(family, &server, &server_len);

	ret = zsock_sendto(sock, request, request_len, 0, net_sad(&server), server_len);
	zassert_equal(ret, (int)request_len, "Cannot send request (%d)", -errno);

	fds[0].fd = sock;
	fds[0].events = ZSOCK_POLLIN;

	ret = zsock_poll(fds, 1, REPLY_TIMEOUT_MS);
	if (ret <= 0) {
		(void)zsock_close(sock);
		return -1;
	}

	{
		struct net_sockaddr_storage from;
		net_socklen_t from_len = sizeof(from);

		ret = zsock_recvfrom(sock, reply, reply_size, 0, net_sad(&from), &from_len);
		zassert_true(ret >= 0, "Cannot receive reply (%d)", -errno);

		/* RFC 1157 4.1: the reply comes from the address the request went to */
		if (family == NET_AF_INET) {
			zassert_mem_equal(&net_sin(net_sad(&from))->sin_addr,
					  &net_sin(net_sad(&server))->sin_addr,
					  sizeof(struct net_in_addr),
					  "Reply source differs from the request destination");
		}
	}

	(void)zsock_close(sock);

	return ret;
}

static void check_reply(const uint8_t *reply, size_t len)
{
	struct snmp_ber_reader outer, msg, pdu, list, vb;
	const uint8_t *community;
	size_t community_len, pdu_len;
	int32_t val;
	uint8_t tag;

	snmp_ber_reader_init(&outer, reply, len);
	zassert_ok(snmp_ber_read_sequence(&outer, SNMP_BER_TAG_SEQUENCE, &msg));
	zassert_ok(snmp_ber_read_int32(&msg, &val));
	zassert_equal(val, 1, "Version");
	zassert_ok(
		snmp_ber_read_octets(&msg, SNMP_BER_TAG_OCTET_STRING, &community, &community_len));
	zassert_equal(community_len, 6);
	zassert_ok(snmp_ber_read_header(&msg, &tag, &pdu_len));
	zassert_equal(tag, SNMP_BER_TAG_RESPONSE);
	snmp_ber_reader_init(&pdu, &msg.data[msg.pos], pdu_len);
	zassert_ok(snmp_ber_read_int32(&pdu, &val));
	zassert_equal(val, 1, "Request id");
	zassert_ok(snmp_ber_read_int32(&pdu, &val));
	zassert_equal(val, 0, "Error status");
	zassert_ok(snmp_ber_read_int32(&pdu, &val));
	zassert_ok(snmp_ber_read_sequence(&pdu, SNMP_BER_TAG_SEQUENCE, &list));
	zassert_ok(snmp_ber_read_sequence(&list, SNMP_BER_TAG_SEQUENCE, &vb));
	zassert_ok(snmp_ber_skip(&vb));
	zassert_ok(snmp_ber_read_int32(&vb, &val));
	zassert_equal(val, 1, "Value of test scalar a");
}

ZTEST(snmp_transport, test_lifecycle_and_exchange)
{
	/* get_a with community "wrong" */
	static const uint8_t get_a_wrong[] = {
		0x30, 0x24, 0x02, 0x01, 0x01, 0x04, 0x05, 0x77, 0x72, 0x6F, 0x6E, 0x67, 0xA0,
		0x18, 0x02, 0x01, 0x01, 0x02, 0x01, 0x00, 0x02, 0x01, 0x00, 0x30, 0x0D, 0x30,
		0x0B, 0x06, 0x07, 0x2B, 0x06, 0x01, 0x07, 0x01, 0x01, 0x00, 0x05, 0x00};
	uint8_t reply[128];
	int ret;

	zassert_equal(snmp_agent_stop(), -EALREADY, "Stopping a stopped agent");

	zassert_ok(snmp_agent_start());
	zassert_equal(snmp_agent_start(), -EALREADY, "Starting twice");

	ret = query(NET_AF_INET, get_a, sizeof(get_a), reply, sizeof(reply));
	zassert_true(ret > 0, "No reply over IPv4");
	check_reply(reply, ret);

	if (IS_ENABLED(CONFIG_NET_IPV6)) {
		ret = query(NET_AF_INET6, get_a, sizeof(get_a), reply, sizeof(reply));
		zassert_true(ret > 0, "No reply over IPv6");
		check_reply(reply, ret);
	}

	ret = query(NET_AF_INET, get_a_wrong, sizeof(get_a_wrong), reply, sizeof(reply));
	zassert_equal(ret, -1, "Wrong community must be ignored");

	/* Garbage is ignored and does not break the service */
	ret = query(NET_AF_INET, reply, 3, reply, sizeof(reply));
	zassert_equal(ret, -1);

	ret = query(NET_AF_INET, get_a, sizeof(get_a), reply, sizeof(reply));
	zassert_true(ret > 0, "No reply after garbage");

	zassert_ok(snmp_agent_stop());
	ret = query(NET_AF_INET, get_a, sizeof(get_a), reply, sizeof(reply));
	zassert_equal(ret, -1, "A stopped agent must not answer");

	zassert_ok(snmp_agent_start(), "Restart after stop");
	ret = query(NET_AF_INET, get_a, sizeof(get_a), reply, sizeof(reply));
	zassert_true(ret > 0, "No reply after restart");
	zassert_ok(snmp_agent_stop());
}

/* A request of CONFIG_SNMP_MAX_MSG_SIZE bytes is the largest the agent
 * receives. A larger one is counted and dropped, and not for being
 * malformed. The test can only send what the interface carries.
 */
ZTEST(snmp_transport, test_request_size_limit)
{
	static uint8_t request[MIN(CONFIG_SNMP_MAX_MSG_SIZE + 88, LOOPBACK_PAYLOAD)];
	const size_t largest = MIN(CONFIG_SNMP_MAX_MSG_SIZE, LOOPBACK_PAYLOAD);
	uint32_t parse_errs, pkts;
	uint8_t reply[128];
	int ret;

	zassert_ok(snmp_agent_start());

	build_sized_get(request, largest);
	ret = query(NET_AF_INET, request, largest, reply, sizeof(reply));
	zassert_true(ret > 0, "No reply to the largest request");

	parse_errs = snmp_stats.in_asn_parse_errs;
	pkts = snmp_stats.in_pkts;

	if (sizeof(request) > CONFIG_SNMP_MAX_MSG_SIZE) {
		build_sized_get(request, CONFIG_SNMP_MAX_MSG_SIZE + 1);
		ret = query(NET_AF_INET, request, CONFIG_SNMP_MAX_MSG_SIZE + 1, reply,
			    sizeof(reply));
		zassert_equal(ret, -1, "A request one byte too large must be ignored");

		build_sized_get(request, sizeof(request));
		ret = query(NET_AF_INET, request, sizeof(request), reply, sizeof(reply));
		zassert_equal(ret, -1, "A larger request must be ignored");

		zassert_equal(snmp_stats.in_pkts, pkts + 2, "snmpInPkts");
	}

	zassert_equal(snmp_stats.in_asn_parse_errs, parse_errs, "snmpInASNParseErrs");

	ret = query(NET_AF_INET, get_a, sizeof(get_a), reply, sizeof(reply));
	zassert_true(ret > 0, "No reply after oversize requests");
	check_reply(reply, ret);

	zassert_ok(snmp_agent_stop());
}

ZTEST(snmp_transport, test_reply_source_address)
{
	struct net_in_addr first, second;
	struct net_if *iface;
	uint8_t reply[128];
	int ret;

	zassert_equal(zsock_inet_pton(NET_AF_INET, "127.0.0.1", &first), 1);
	zassert_equal(zsock_inet_pton(NET_AF_INET, SECOND_IPV4_ADDR, &second), 1);
	zassert_not_null(net_if_ipv4_addr_lookup(&first, &iface), "No loopback address");
	zassert_not_null(net_if_ipv4_addr_add(iface, &second, NET_ADDR_MANUAL, 0),
			 "Cannot add " SECOND_IPV4_ADDR);

	zassert_ok(snmp_agent_start());

	/* From the first address to the second, then the other way round: the
	 * second request must not be answered from the first one's destination.
	 */
	client_ipv4 = "127.0.0.1";
	server_ipv4 = SECOND_IPV4_ADDR;
	ret = query(NET_AF_INET, get_a, sizeof(get_a), reply, sizeof(reply));
	zassert_true(ret > 0, "No reply on the second address");
	check_reply(reply, ret);

	client_ipv4 = SECOND_IPV4_ADDR;
	server_ipv4 = "127.0.0.1";
	ret = query(NET_AF_INET, get_a, sizeof(get_a), reply, sizeof(reply));
	zassert_true(ret > 0, "No reply on the first address");
	check_reply(reply, ret);
	client_ipv4 = NULL;

	zassert_ok(snmp_agent_stop());
	zassert_true(net_if_ipv4_addr_rm(iface, &second));
}

/* The community check sees the address a request came from. */
ZTEST(snmp_transport, test_source_restricted_community)
{
	static const struct snmp_address_prefix second_only[] = {
		{.family = NET_AF_INET, .len = 32, .in = {.s4_addr = {127, 0, 0, 2}}},
	};
	static const struct snmp_address_prefix loopback6_only[] = {
		{.family = NET_AF_INET6, .len = 128, .in6 = NET_IN6ADDR_LOOPBACK_INIT},
	};
	static const struct snmp_community from_second[] = {
		{.name = "public",
		 .security_name = SNMP_SECURITY_NAME_READ,
		 .sources = second_only,
		 .source_count = ARRAY_SIZE(second_only)},
	};
	static const struct snmp_community from_loopback6[] = {
		{.name = "public",
		 .security_name = SNMP_SECURITY_NAME_READ,
		 .sources = loopback6_only,
		 .source_count = ARRAY_SIZE(loopback6_only)},
	};
	struct net_in_addr first, second;
	struct net_if *iface;
	uint8_t reply[128];
	int ret;

	zassert_equal(zsock_inet_pton(NET_AF_INET, "127.0.0.1", &first), 1);
	zassert_equal(zsock_inet_pton(NET_AF_INET, SECOND_IPV4_ADDR, &second), 1);
	zassert_not_null(net_if_ipv4_addr_lookup(&first, &iface), "No loopback address");
	zassert_not_null(net_if_ipv4_addr_add(iface, &second, NET_ADDR_MANUAL, 0),
			 "Cannot add " SECOND_IPV4_ADDR);

	/* The loopback driver swaps the addresses of a packet by default, so
	 * that every request would come from the address it went to.
	 */
	loopback_enable_address_swap(false);
	zassert_ok(snmp_agent_set_communities(from_second, ARRAY_SIZE(from_second)));
	zassert_ok(snmp_agent_start());

	client_ipv4 = SECOND_IPV4_ADDR;
	ret = query(NET_AF_INET, get_a, sizeof(get_a), reply, sizeof(reply));
	zassert_true(ret > 0, "No reply to the allowed source");
	check_reply(reply, ret);

	client_ipv4 = "127.0.0.1";
	ret = query(NET_AF_INET, get_a, sizeof(get_a), reply, sizeof(reply));
	zassert_equal(ret, -1, "Reply to a source outside the prefix");
	client_ipv4 = NULL;

	if (IS_ENABLED(CONFIG_NET_IPV6)) {
		zassert_ok(snmp_agent_set_communities(from_loopback6, ARRAY_SIZE(from_loopback6)));
		ret = query(NET_AF_INET6, get_a, sizeof(get_a), reply, sizeof(reply));
		zassert_true(ret > 0, "No reply to the allowed IPv6 source");
		ret = query(NET_AF_INET, get_a, sizeof(get_a), reply, sizeof(reply));
		zassert_equal(ret, -1, "Reply to a source of another family");
	}

	zassert_ok(snmp_agent_stop());
	loopback_enable_address_swap(true);
	zassert_true(net_if_ipv4_addr_rm(iface, &second));
}

/* Stopping while a request is being processed must neither block on the
 * service thread nor let it answer, also not through a socket of a restart,
 * which can have the descriptor of the closed one.
 */
ZTEST(snmp_transport, test_stop_during_request)
{
	/* get_a for 1.3.6.1.7.1.5.0, whose getter the tests can block */
	static const uint8_t get_c[] = {0x30, 0x25, 0x02, 0x01, 0x01, 0x04, 0x06, 0x70, 0x75, 0x62,
					0x6C, 0x69, 0x63, 0xA0, 0x18, 0x02, 0x01, 0x01, 0x02, 0x01,
					0x00, 0x02, 0x01, 0x00, 0x30, 0x0D, 0x30, 0x0B, 0x06, 0x07,
					0x2B, 0x06, 0x01, 0x07, 0x01, 0x05, 0x00, 0x05, 0x00};
	struct net_sockaddr_storage server;
	net_socklen_t server_len;
	struct zsock_pollfd fds[1];
	uint8_t reply[128];
	int sock, ret;

	zassert_ok(snmp_agent_start());

	test_set_get_mode(TEST_GET_BLOCK);
	sock = client_socket(NET_AF_INET, &server, &server_len);
	ret = zsock_sendto(sock, get_c, sizeof(get_c), 0, net_sad(&server), server_len);
	zassert_equal(ret, (int)sizeof(get_c), "Cannot send request (%d)", -errno);
	zassert_true(test_get_wait_blocked(K_MSEC(REPLY_TIMEOUT_MS)),
		     "Request not being processed");

	/* The service thread is inside the getter: stop must still return */
	zassert_ok(snmp_agent_stop());
	zassert_ok(snmp_agent_start(), "Restart while a request is processed");
	test_get_release();

	fds[0].fd = sock;
	fds[0].events = ZSOCK_POLLIN;
	zassert_equal(zsock_poll(fds, 1, REPLY_TIMEOUT_MS), 0,
		      "A request from before the stop must not be answered");
	(void)zsock_close(sock);
	test_c_reset();

	ret = query(NET_AF_INET, get_c, sizeof(get_c), reply, sizeof(reply));
	zassert_true(ret > 0, "No reply after restart");
	zassert_ok(snmp_agent_stop());
}

static K_THREAD_STACK_DEFINE(swap_stack, 1024 + CONFIG_TEST_EXTRA_STACK_SIZE);
static struct k_thread swap_thread;
static K_SEM_DEFINE(swapped, 0, 1);
static int swap_ret;

static void swap_communities(void *p1, void *p2, void *p3)
{
	static const struct snmp_community zephyr[] = {
		{.name = "zephyr", .security_name = SNMP_SECURITY_NAME_READ},
	};

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	/* Checked by the test: an assertion that fails here would end the
	 * test in the middle of the request, which nothing would release.
	 */
	swap_ret = snmp_agent_set_communities(zephyr, ARRAY_SIZE(zephyr));
	k_sem_give(&swapped);
}

/* A new community table waits for the request that uses the old one. */
ZTEST(snmp_transport, test_communities_during_request)
{
	/* get_a for 1.3.6.1.7.1.5.0, whose getter the tests can block */
	static const uint8_t get_c[] = {0x30, 0x25, 0x02, 0x01, 0x01, 0x04, 0x06, 0x70, 0x75, 0x62,
					0x6C, 0x69, 0x63, 0xA0, 0x18, 0x02, 0x01, 0x01, 0x02, 0x01,
					0x00, 0x02, 0x01, 0x00, 0x30, 0x0D, 0x30, 0x0B, 0x06, 0x07,
					0x2B, 0x06, 0x01, 0x07, 0x01, 0x05, 0x00, 0x05, 0x00};
	struct net_sockaddr_storage server;
	net_socklen_t server_len;
	struct zsock_pollfd fds[1];
	uint8_t reply[128];
	int sock, ret;

	zassert_ok(snmp_agent_start());

	test_set_get_mode(TEST_GET_BLOCK);
	sock = client_socket(NET_AF_INET, &server, &server_len);
	ret = zsock_sendto(sock, get_c, sizeof(get_c), 0, net_sad(&server), server_len);
	zassert_equal(ret, (int)sizeof(get_c), "Cannot send request (%d)", -errno);
	zassert_true(test_get_wait_blocked(K_MSEC(REPLY_TIMEOUT_MS)),
		     "Request not being processed");

	k_thread_create(&swap_thread, swap_stack, K_THREAD_STACK_SIZEOF(swap_stack),
			swap_communities, NULL, NULL, NULL, K_PRIO_PREEMPT(1), 0, K_NO_WAIT);
	zassert_not_equal(k_sem_take(&swapped, K_MSEC(100)), 0,
			  "Replaced while a request uses the table");

	test_get_release();
	zassert_ok(k_sem_take(&swapped, K_MSEC(REPLY_TIMEOUT_MS)),
		   "Not replaced after the request");
	zassert_ok(k_thread_join(&swap_thread, K_FOREVER));
	zassert_ok(swap_ret);

	/* The request is answered with the table it started with */
	fds[0].fd = sock;
	fds[0].events = ZSOCK_POLLIN;
	zassert_equal(zsock_poll(fds, 1, REPLY_TIMEOUT_MS), 1, "No reply");
	ret = zsock_recv(sock, reply, sizeof(reply), 0);
	zassert_true(ret > 0);
	(void)zsock_close(sock);
	test_c_reset();

	ret = query(NET_AF_INET, get_a, sizeof(get_a), reply, sizeof(reply));
	zassert_equal(ret, -1, "The community of the old table must be refused");

	zassert_ok(snmp_agent_stop());
}

/* Socket of the receiver, which after() closes, or -1 */
static int receiver_fd = -1;

/* Set the receiver and return a socket that gets its notifications. */
static int receiver_socket(void)
{
	/* Static: the agent uses the receiver in place */
	static struct net_sockaddr_in receiver_addr = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(RECEIVER_PORT),
	};
	static const struct snmp_notification_target receiver = {
		.addr = (const struct net_sockaddr *)&receiver_addr,
		.addrlen = sizeof(receiver_addr),
		.version = SNMP_VERSION_V2C,
		.security_name = SNMP_SECURITY_NAME_READ,
	};
	int sock;

	zassert_equal(zsock_inet_pton(NET_AF_INET, "127.0.0.1", &receiver_addr.sin_addr), 1);
	sock = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(sock >= 0);
	receiver_fd = sock;
	zassert_ok(zsock_bind(sock, (struct net_sockaddr *)&receiver_addr, sizeof(receiver_addr)));
	zassert_ok(snmp_agent_set_notification_targets(&receiver, 1));

	return sock;
}

/* The notification is sent on it down to the loopback interface */
static K_THREAD_STACK_DEFINE(notify_stack, 2048 + CONFIG_TEST_EXTRA_STACK_SIZE);
static struct k_thread notify_thread;
static int notify_ret;

static void send_cold_start(void *p1, void *p2, void *p3)
{
	static const uint32_t cold_start[] = {1, 3, 6, 1, 6, 3, 1, 1, 5, 1};

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	notify_ret = snmp_agent_notify(cold_start, ARRAY_SIZE(cold_start), NULL, 0);
}

/* A new community table is used at once, also while whoever set it waits for
 * the request that uses the old one: a notification is neither kept waiting
 * nor sent with the community of the old table.
 */
ZTEST(snmp_transport, test_notify_while_replacing)
{
	/* get_a for 1.3.6.1.7.1.5.0, whose getter the tests can block */
	static const uint8_t get_c[] = {0x30, 0x25, 0x02, 0x01, 0x01, 0x04, 0x06, 0x70, 0x75, 0x62,
					0x6C, 0x69, 0x63, 0xA0, 0x18, 0x02, 0x01, 0x01, 0x02, 0x01,
					0x00, 0x02, 0x01, 0x00, 0x30, 0x0D, 0x30, 0x0B, 0x06, 0x07,
					0x2B, 0x06, 0x01, 0x07, 0x01, 0x05, 0x00, 0x05, 0x00};
	/* The version and the community of a version 2c message */
	static const uint8_t zephyr_community[] = {0x02, 0x01, 0x01, 0x04, 0x06, 'z',
						   'e',  'p',  'h',  'y',  'r'};
	struct net_sockaddr_storage server;
	net_socklen_t server_len;
	struct zsock_pollfd fds[1];
	uint8_t trap[128];
	int sock, receiver_sock, ret, waiting, joined, received, replied;

	/* Started first, so that the receiver gets no coldStart */
	zassert_ok(snmp_agent_start());
	receiver_sock = receiver_socket();

	test_set_get_mode(TEST_GET_BLOCK);
	sock = client_socket(NET_AF_INET, &server, &server_len);
	ret = zsock_sendto(sock, get_c, sizeof(get_c), 0, net_sad(&server), server_len);
	zassert_equal(ret, (int)sizeof(get_c), "Cannot send request (%d)", -errno);
	zassert_true(test_get_wait_blocked(K_MSEC(REPLY_TIMEOUT_MS)),
		     "Request not being processed");

	k_thread_create(&swap_thread, swap_stack, K_THREAD_STACK_SIZEOF(swap_stack),
			swap_communities, NULL, NULL, NULL, K_PRIO_PREEMPT(1), 0, K_NO_WAIT);
	waiting = k_sem_take(&swapped, K_MSEC(100));

	/* From a thread of its own, so that one that waits fails the test */
	notify_ret = -1;
	k_thread_create(&notify_thread, notify_stack, K_THREAD_STACK_SIZEOF(notify_stack),
			send_cold_start, NULL, NULL, NULL, K_PRIO_PREEMPT(1), 0, K_NO_WAIT);
	joined = k_thread_join(&notify_thread, K_MSEC(REPLY_TIMEOUT_MS));
	fds[0].fd = receiver_sock;
	fds[0].events = ZSOCK_POLLIN;
	received = zsock_poll(fds, 1, REPLY_TIMEOUT_MS);
	if (received == 1) {
		received = zsock_recv(receiver_sock, trap, sizeof(trap), 0);
	}

	/* Released whatever the outcome, so that the request ends */
	test_get_release();
	(void)k_thread_join(&notify_thread, K_FOREVER);
	(void)k_thread_join(&swap_thread, K_FOREVER);
	/* Given once the request ended, which the next test must not see */
	(void)k_sem_take(&swapped, K_NO_WAIT);

	/* Answered before the socket closes, so that the reply cannot reach a
	 * client of the next test that gets the same port
	 */
	fds[0].fd = sock;
	fds[0].events = ZSOCK_POLLIN;
	replied = zsock_poll(fds, 1, REPLY_TIMEOUT_MS);
	(void)zsock_close(sock);
	zassert_not_equal(waiting, 0, "Replaced while a request uses the table");
	zassert_ok(swap_ret);
	zassert_ok(joined, "The notification waited");
	zassert_ok(notify_ret);
	zassert_true(received >= 2 + (int)sizeof(zephyr_community), "No notification");
	zassert_mem_equal(&trap[2], zephyr_community, sizeof(zephyr_community),
			  "Not the community of the new table");
	zassert_equal(replied, 1, "No reply to the request");
	zassert_ok(snmp_agent_stop());
}

/* A notification does not wait for the request in progress, whose callbacks
 * may wait for a lock that the thread sending the notification holds.
 */
ZTEST(snmp_transport, test_notify_during_request)
{
	/* get_a for 1.3.6.1.7.1.5.0, whose getter the tests can block */
	static const uint8_t get_c[] = {0x30, 0x25, 0x02, 0x01, 0x01, 0x04, 0x06, 0x70, 0x75, 0x62,
					0x6C, 0x69, 0x63, 0xA0, 0x18, 0x02, 0x01, 0x01, 0x02, 0x01,
					0x00, 0x02, 0x01, 0x00, 0x30, 0x0D, 0x30, 0x0B, 0x06, 0x07,
					0x2B, 0x06, 0x01, 0x07, 0x01, 0x05, 0x00, 0x05, 0x00};
	struct net_sockaddr_storage server;
	net_socklen_t server_len;
	struct zsock_pollfd fds[1];
	int sock, ret, joined, replied;

	(void)receiver_socket();
	zassert_ok(snmp_agent_start());

	test_set_get_mode(TEST_GET_BLOCK);
	sock = client_socket(NET_AF_INET, &server, &server_len);
	ret = zsock_sendto(sock, get_c, sizeof(get_c), 0, net_sad(&server), server_len);
	zassert_equal(ret, (int)sizeof(get_c), "Cannot send request (%d)", -errno);
	zassert_true(test_get_wait_blocked(K_MSEC(REPLY_TIMEOUT_MS)),
		     "Request not being processed");

	notify_ret = -1;
	k_thread_create(&notify_thread, notify_stack, K_THREAD_STACK_SIZEOF(notify_stack),
			send_cold_start, NULL, NULL, NULL, K_PRIO_PREEMPT(1), 0, K_NO_WAIT);
	joined = k_thread_join(&notify_thread, K_MSEC(REPLY_TIMEOUT_MS));

	/* Released whatever the outcome, so that the request ends */
	test_get_release();
	(void)k_thread_join(&notify_thread, K_FOREVER);

	/* Answered before the socket closes, so that the reply cannot reach a
	 * client of the next test that gets the same port
	 */
	fds[0].fd = sock;
	fds[0].events = ZSOCK_POLLIN;
	replied = zsock_poll(fds, 1, REPLY_TIMEOUT_MS);
	(void)zsock_close(sock);
	zassert_ok(joined, "The notification waited for the request");
	zassert_ok(notify_ret);
	zassert_equal(replied, 1, "No reply to the request");
	zassert_ok(snmp_agent_stop());
}

/* Address of an interface whose driver can hold a packet that is being sent,
 * and of a receiver on its network
 */
#define HOLD_IPV4_ADDR     "192.0.2.1"
#define HOLD_RECEIVER_ADDR "192.0.2.2"

static struct net_if *hold_iface;
static atomic_t hold_armed;
static K_SEM_DEFINE(hold_sending, 0, 1);
static K_SEM_DEFINE(hold_release, 0, 1);
/* The start of the packet held: IPv4 and UDP header, then the message */
static uint8_t held[NET_IPV4UDPH_LEN + 16];

/* Hold the first IPv4 packet once armed until hold_release is given; drop
 * the others, such as IPv6 packets the stack sends on its own.
 */
static int hold_send(const struct device *dev, struct net_pkt *pkt)
{
	ARG_UNUSED(dev);

	if (net_pkt_family(pkt) != NET_AF_INET || !atomic_cas(&hold_armed, 1, 0)) {
		return 0;
	}

	net_pkt_cursor_init(pkt);
	if (net_pkt_read(pkt, held, MIN(sizeof(held), net_pkt_get_len(pkt))) != 0) {
		memset(held, 0, sizeof(held));
	}

	k_sem_give(&hold_sending);
	(void)k_sem_take(&hold_release, K_FOREVER);

	return 0;
}

static void hold_iface_init(struct net_if *iface)
{
	hold_iface = iface;
	net_if_flag_set(iface, NET_IF_IPV6_NO_ND);
}

static DEVICE_API(dummy, hold_api) = {
	.iface_api.init = hold_iface_init,
	.send = hold_send,
};

NET_DEVICE_INIT(snmp_hold, "snmp_hold", NULL, NULL, NULL, NULL, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT,
		&hold_api, DUMMY_L2, NET_L2_GET_CTX_TYPE(DUMMY_L2), NET_IPV4_MTU);

/* A new community table waits for the notification that is being sent with
 * the old one, which goes on with it.
 */
ZTEST(snmp_transport, test_replace_during_notification)
{
	static struct net_sockaddr_in receiver_addr = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(RECEIVER_PORT),
	};
	static const struct snmp_notification_target receiver = {
		.addr = (const struct net_sockaddr *)&receiver_addr,
		.addrlen = sizeof(receiver_addr),
		.version = SNMP_VERSION_V2C,
		.security_name = SNMP_SECURITY_NAME_READ,
	};
	/* The version and the community of a version 2c message */
	static const uint8_t public_community[] = {0x02, 0x01, 0x01, 0x04, 0x06, 'p',
						   'u',  'b',  'l',  'i',  'c'};
	struct net_in_addr addr, netmask = {{{255, 255, 255, 0}}};
	int sending, waiting, joined;

	zassert_equal(zsock_inet_pton(NET_AF_INET, HOLD_IPV4_ADDR, &addr), 1);
	zassert_not_null(net_if_ipv4_addr_add(hold_iface, &addr, NET_ADDR_MANUAL, 0));
	zassert_true(net_if_ipv4_set_netmask_by_addr(hold_iface, &addr, &netmask));
	zassert_equal(zsock_inet_pton(NET_AF_INET, HOLD_RECEIVER_ADDR, &receiver_addr.sin_addr), 1);

	/* Started first, so that the receiver gets no coldStart */
	zassert_ok(snmp_agent_start());
	zassert_ok(snmp_agent_set_notification_targets(&receiver, 1));

	atomic_set(&hold_armed, 1);
	notify_ret = -1;
	k_thread_create(&notify_thread, notify_stack, K_THREAD_STACK_SIZEOF(notify_stack),
			send_cold_start, NULL, NULL, NULL, K_PRIO_PREEMPT(1), 0, K_NO_WAIT);
	sending = k_sem_take(&hold_sending, K_MSEC(REPLY_TIMEOUT_MS));

	k_thread_create(&swap_thread, swap_stack, K_THREAD_STACK_SIZEOF(swap_stack),
			swap_communities, NULL, NULL, NULL, K_PRIO_PREEMPT(1), 0, K_NO_WAIT);
	waiting = k_sem_take(&swapped, K_MSEC(100));

	/* Released whatever the outcome, so that the notification ends */
	atomic_set(&hold_armed, 0);
	k_sem_give(&hold_release);
	joined = k_thread_join(&notify_thread, K_MSEC(REPLY_TIMEOUT_MS));
	(void)k_thread_join(&swap_thread, K_FOREVER);
	/* Given once the notification ended, which the next test must not see */
	(void)k_sem_take(&swapped, K_NO_WAIT);

	zassert_ok(sending, "The notification was not sent");
	zassert_not_equal(waiting, 0, "Replaced while a notification uses the table");
	zassert_ok(swap_ret);
	zassert_ok(joined, "The notification did not end");
	zassert_ok(notify_ret);
	zassert_mem_equal(&held[NET_IPV4UDPH_LEN + 2], public_community, sizeof(public_community),
			  "Not the community of the old table");
	zassert_ok(snmp_agent_stop());
}

static void before(void *fixture)
{
	ARG_UNUSED(fixture);

	test_c_reset();
	zassert_ok(snmp_agent_set_communities(NULL, 0));
	/* Given by a thread that a test which failed did not wait for */
	k_sem_reset(&swapped);
	k_sem_reset(&hold_sending);
	k_sem_reset(&hold_release);
}

/* A test that failed must not leave the agent running for the next one,
 * nor its receiver, the socket of that receiver, the second address or the
 * address of the interface that holds a packet.
 */
static void after(void *fixture)
{
	struct net_in_addr first, second;
	struct net_if *iface;

	ARG_UNUSED(fixture);

	client_ipv4 = NULL;
	server_ipv4 = "127.0.0.1";
	loopback_enable_address_swap(true);
	test_c_reset();
	(void)snmp_agent_stop();

	(void)snmp_agent_set_notification_targets(NULL, 0);
	if (receiver_fd >= 0) {
		(void)zsock_close(receiver_fd);
		receiver_fd = -1;
	}

	if (zsock_inet_pton(NET_AF_INET, "127.0.0.1", &first) == 1 &&
	    zsock_inet_pton(NET_AF_INET, SECOND_IPV4_ADDR, &second) == 1 &&
	    net_if_ipv4_addr_lookup(&first, &iface) != NULL) {
		(void)net_if_ipv4_addr_rm(iface, &second);
	}

	if (zsock_inet_pton(NET_AF_INET, HOLD_IPV4_ADDR, &first) == 1) {
		(void)net_if_ipv4_addr_rm(hold_iface, &first);
	}
}

ZTEST_SUITE(snmp_transport, NULL, NULL, before, after, NULL);

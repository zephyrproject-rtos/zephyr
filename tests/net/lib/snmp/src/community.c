/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/net/net_ip.h>
#include <zephyr/net/snmp.h>
#include <zephyr/net/socket.h>
#include <zephyr/ztest.h>

#include "helpers.h"
#include "test_objects.h"

static const struct req_vb get_a[] = {VB_NULL(TEST_OID_A, 0)};
static const struct req_vb set_c[] = {VB_INT(9, TEST_OID_C, 0)};

static struct net_sockaddr_in ipv4(uint8_t a, uint8_t b, uint8_t c, uint8_t d)
{
	struct net_sockaddr_in addr = {.sin_family = NET_AF_INET};

	addr.sin_addr.s4_addr[0] = a;
	addr.sin_addr.s4_addr[1] = b;
	addr.sin_addr.s4_addr[2] = c;
	addr.sin_addr.s4_addr[3] = d;

	return addr;
}

static struct net_sockaddr_in6 ipv6(const char *text)
{
	struct net_sockaddr_in6 addr = {.sin6_family = NET_AF_INET6};

	zassert_equal(zsock_inet_pton(NET_AF_INET6, text, &addr.sin6_addr), 1);

	return addr;
}

/* Whether a GET of a with this community from src is answered. */
static bool answered(const void *src, const char *community)
{
	return exchange_from(src, V2C, community, SNMP_BER_TAG_GET_REQUEST, 0, 0, get_a,
			     ARRAY_SIZE(get_a)) != NULL;
}

/* Whether a SET of c with this community from src is answered and succeeds. */
static bool written(const void *src, const char *community)
{
	const struct response *rsp;

	rsp = exchange_from(src, V2C, community, SNMP_BER_TAG_SET_REQUEST, 0, 0, set_c,
			    ARRAY_SIZE(set_c));
	zassert_not_null(rsp, "SET with %s dropped", community);

	return rsp->error_status == SNMP_ERR_NO_ERROR;
}

ZTEST(snmp_community, test_invalid_tables)
{
	static const struct snmp_community zephyr[] = {
		{.name = "zephyr", .security_name = SNMP_SECURITY_NAME_READ},
	};
	static const struct snmp_address_prefix unspec[] = {{.family = NET_AF_UNSPEC}};
	static const struct snmp_address_prefix long_ipv4[] = {{.family = NET_AF_INET, .len = 33}};
	static const struct snmp_address_prefix long_ipv6[] = {
		{.family = NET_AF_INET6, .len = 129},
	};
	static const struct snmp_address_prefix any_ipv6[] = {{.family = NET_AF_INET6}};
	/* An address whose length was left out, which must not mean any address */
	static const struct snmp_address_prefix no_len_ipv4[] = {
		{.family = NET_AF_INET, .in = {.s4_addr = {192, 0, 2, 7}}},
	};
	static const struct snmp_address_prefix no_len_ipv6[] = {
		{.family = NET_AF_INET6, .in6 = {.s6_addr = {0x20, 0x01, 0x0d, 0xb8, [15] = 7}}},
	};
	static const struct snmp_community invalid[] = {
		{.name = NULL, .security_name = SNMP_SECURITY_NAME_READ},
		{.name = "x", .security_name = NULL},
		{.name = "x", .security_name = ""},
		{.name = "x", .security_name = "123456789012345678901234567890123"},
		{.name = "x", .security_name = "read", .source_count = 1},
		{.name = "x", .security_name = "read", .sources = unspec, .source_count = 1},
		{.name = "x", .security_name = "read", .sources = long_ipv4, .source_count = 1},
		{.name = "x", .security_name = "read", .sources = long_ipv6, .source_count = 1},
		{.name = "x", .security_name = "read", .sources = no_len_ipv4, .source_count = 1},
		{.name = "x", .security_name = "read", .sources = no_len_ipv6, .source_count = 1},
		/* An empty list, which must not mean any address */
		{.name = "x", .security_name = "read", .sources = long_ipv4, .source_count = 0},
	};
	static const struct snmp_community longest[] = {
		{.name = "x", .security_name = "12345678901234567890123456789012"},
	};
	/* For notifications only, which do not use the length */
	static const struct snmp_community receiver_only[] = {
		{.name = "x",
		 .security_name = "receiver",
		 .sources = no_len_ipv4,
		 .source_count = 1,
		 .notify_only = true},
	};
	static const struct snmp_community ipv6_source[] = {
		{.name = "x", .security_name = "read", .sources = any_ipv6, .source_count = 1},
	};

	zassert_ok(snmp_agent_set_communities(zephyr, ARRAY_SIZE(zephyr)));

	zassert_equal(snmp_agent_set_communities(NULL, 1), -EINVAL);
	for (size_t i = 0; i < ARRAY_SIZE(invalid); i++) {
		zassert_equal(snmp_agent_set_communities(&invalid[i], 1), -EINVAL, "Entry %zu", i);
	}

	/* The table stays as it was */
	zassert_true(answered(NULL, "zephyr"));
	zassert_false(answered(NULL, "public"));

	zassert_ok(snmp_agent_set_communities(longest, ARRAY_SIZE(longest)));
	zassert_ok(snmp_agent_set_communities(receiver_only, ARRAY_SIZE(receiver_only)));

	zassert_equal(snmp_agent_set_communities(ipv6_source, ARRAY_SIZE(ipv6_source)),
		      IS_ENABLED(CONFIG_NET_IPV6) ? 0 : -EINVAL);

	/* An empty table accepts no request */
	zassert_ok(snmp_agent_set_communities(zephyr, 0));
	zassert_false(answered(NULL, "zephyr"));
}

ZTEST(snmp_community, test_security_names)
{
	static const struct snmp_community table[] = {
		{.name = "admin", .security_name = SNMP_SECURITY_NAME_WRITE},
		{.name = "monitor", .security_name = SNMP_SECURITY_NAME_READ},
		{.name = "other", .security_name = "other"},
		/* The first entry of a community decides */
		{.name = "monitor", .security_name = SNMP_SECURITY_NAME_WRITE},
	};
	const uint8_t read_types[] = {SNMP_BER_TAG_GET_REQUEST, SNMP_BER_TAG_GET_NEXT_REQUEST,
				      SNMP_BER_TAG_GET_BULK_REQUEST};
	uint32_t uses = snmp_stats.in_bad_community_uses;
	const struct response *rsp;

	zassert_ok(snmp_agent_set_communities(table, ARRAY_SIZE(table)));

	zassert_true(written(NULL, "admin"));
	zassert_equal(test_c_value(), 9);
	zassert_false(written(NULL, "monitor"));
	zassert_true(answered(NULL, "monitor"));
	zassert_equal(snmp_stats.in_bad_community_uses, uses + 1U);

	/* Another security name may neither read nor write */
	for (size_t i = 0; i < ARRAY_SIZE(read_types); i++) {
		rsp = exchange(V2C, "other", read_types[i], 0, 0, get_a, ARRAY_SIZE(get_a));
		zassert_not_null(rsp);
		expect_error(rsp, SNMP_ERR_AUTHORIZATION_ERROR, 0);
		expect_echo(rsp, get_a, ARRAY_SIZE(get_a));
	}

	rsp = exchange(V2C, "other", SNMP_BER_TAG_SET_REQUEST, 0, 0, set_c, ARRAY_SIZE(set_c));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_AUTHORIZATION_ERROR, 0);

	rsp = exchange(V1, "other", SNMP_BER_TAG_GET_REQUEST, 0, 0, get_a, ARRAY_SIZE(get_a));
	zassert_not_null(rsp);
	expect_error(rsp, SNMP_ERR_NO_SUCH_NAME, 1);

	/* A request without bindings asks for nothing that needs a view */
	rsp = exchange(V2C, "other", SNMP_BER_TAG_GET_REQUEST, 0, 0, NULL, 0);
	zassert_not_null(rsp);
	expect_ok(rsp, 0);
	rsp = exchange(V1, "other", SNMP_BER_TAG_GET_NEXT_REQUEST, 0, 0, NULL, 0);
	zassert_not_null(rsp);
	expect_ok(rsp, 0);

	/* Once per message */
	zassert_equal(snmp_stats.in_bad_community_uses, uses + 6U);
}

ZTEST(snmp_community, test_ipv4_sources)
{
	static const struct snmp_address_prefix service[] = {
		{.family = NET_AF_INET, .len = 20, .in = {.s4_addr = {10, 0, 16, 0}}},
	};
	static const struct snmp_address_prefix host[] = {
		/* The port is that of a receiver: a request may come from any */
		{.family = NET_AF_INET,
		 .len = 32,
		 .port = 162,
		 .in = {.s4_addr = {192, 168, 1, 7}}},
		{.family = NET_AF_INET, .len = 24, .in = {.s4_addr = {172, 16, 5, 0}}},
	};
	static const struct snmp_address_prefix any[] = {{.family = NET_AF_INET}};
	static const struct snmp_community table[] = {
		/* Write access from the service network only, read access
		 * from everywhere
		 */
		{.name = "c",
		 .security_name = SNMP_SECURITY_NAME_WRITE,
		 .sources = service,
		 .source_count = ARRAY_SIZE(service)},
		{.name = "c", .security_name = SNMP_SECURITY_NAME_READ},
		{.name = "host",
		 .security_name = SNMP_SECURITY_NAME_READ,
		 .sources = host,
		 .source_count = ARRAY_SIZE(host)},
		{.name = "v4",
		 .security_name = SNMP_SECURITY_NAME_READ,
		 .sources = any,
		 .source_count = ARRAY_SIZE(any)},
	};
	struct net_sockaddr_in first = ipv4(10, 0, 16, 0);
	struct net_sockaddr_in last = ipv4(10, 0, 31, 255);
	struct net_sockaddr_in after = ipv4(10, 0, 32, 0);
	struct net_sockaddr_in host_addr = ipv4(192, 168, 1, 7);
	struct net_sockaddr_in next_host = ipv4(192, 168, 1, 8);
	struct net_sockaddr_in second_net = ipv4(172, 16, 5, 200);
	uint32_t bad_names = snmp_stats.in_bad_community_names;

	zassert_ok(snmp_agent_set_communities(table, ARRAY_SIZE(table)));

	zassert_true(written(&first, "c"));
	zassert_true(written(&last, "c"));
	zassert_false(written(&after, "c"), "Outside the service network");
	zassert_false(written(NULL, "c"), "Unknown source");

	zassert_true(answered(&host_addr, "host"));
	zassert_true(answered(&second_net, "host"));
	zassert_false(answered(&next_host, "host"));
	zassert_false(answered(NULL, "host"));
	zassert_equal(snmp_stats.in_bad_community_names, bad_names + 2U);

	zassert_true(answered(&next_host, "v4"));
	zassert_false(answered(NULL, "v4"));

	if (IS_ENABLED(CONFIG_NET_IPV6)) {
		struct net_sockaddr_in6 v6 = ipv6("::1");

		zassert_false(answered(&v6, "v4"), "Another family");
	}
}

ZTEST(snmp_community, test_ipv6_sources)
{
	static const struct snmp_address_prefix loopback[] = {
		{.family = NET_AF_INET6, .len = 128, .in6 = NET_IN6ADDR_LOOPBACK_INIT},
	};
	static const struct snmp_address_prefix net[] = {
		{.family = NET_AF_INET6, .len = 64, .in6 = {.s6_addr = {0x20, 0x01, 0x0d, 0xb8}}},
	};
	static const struct snmp_community table[] = {
		{.name = "loopback",
		 .security_name = SNMP_SECURITY_NAME_READ,
		 .sources = loopback,
		 .source_count = ARRAY_SIZE(loopback)},
		{.name = "net",
		 .security_name = SNMP_SECURITY_NAME_READ,
		 .sources = net,
		 .source_count = ARRAY_SIZE(net)},
	};
	struct net_sockaddr_in6 one, two, in_net, outside;
	struct net_sockaddr_in v4 = ipv4(0, 0, 0, 1);

	if (!IS_ENABLED(CONFIG_NET_IPV6)) {
		ztest_test_skip();
	}

	one = ipv6("::1");
	two = ipv6("::2");
	in_net = ipv6("2001:db8::5");
	outside = ipv6("2001:db8:0:1::5");

	zassert_ok(snmp_agent_set_communities(table, ARRAY_SIZE(table)));

	zassert_true(answered(&one, "loopback"));
	zassert_false(answered(&two, "loopback"));
	zassert_true(answered(&in_net, "net"));
	zassert_false(answered(&outside, "net"));
	zassert_false(answered(&v4, "net"), "Another family");
}

/* An entry for notifications only is passed over for requests */
ZTEST(snmp_community, test_notify_only)
{
	static const struct snmp_community table[] = {
		{.name = "trap", .security_name = SNMP_SECURITY_NAME_READ, .notify_only = true},
		{.name = "c", .security_name = SNMP_SECURITY_NAME_WRITE, .notify_only = true},
		{.name = "c", .security_name = SNMP_SECURITY_NAME_READ},
	};
	uint32_t bad_names = snmp_stats.in_bad_community_names;

	zassert_ok(snmp_agent_set_communities(table, ARRAY_SIZE(table)));

	zassert_false(answered(NULL, "trap"));
	zassert_equal(snmp_stats.in_bad_community_names, bad_names + 1U);

	zassert_true(answered(NULL, "c"));
	zassert_false(written(NULL, "c"));
}

static int hook_ret;

static void set_communities_hook(void)
{
	hook_ret = snmp_agent_set_communities(NULL, 0);
}

/* The table cannot be replaced from within the request that uses it */
ZTEST(snmp_community, test_set_in_request)
{
	static const struct snmp_community zephyr[] = {
		{.name = "zephyr", .security_name = SNMP_SECURITY_NAME_READ},
	};
	const struct req_vb get_c[] = {VB_NULL(TEST_OID_C, 0)};
	const struct response *rsp;

	zassert_ok(snmp_agent_set_communities(zephyr, ARRAY_SIZE(zephyr)));

	hook_ret = 0;
	test_set_get_hook(set_communities_hook);
	rsp = exchange(V2C, "zephyr", SNMP_BER_TAG_GET_REQUEST, 0, 0, get_c, ARRAY_SIZE(get_c));
	zassert_not_null(rsp);
	expect_ok(rsp, 1);
	zassert_equal(hook_ret, -EDEADLK);

	zassert_false(answered(NULL, "public"), "The table was replaced");
}

static void before(void *fixture)
{
	ARG_UNUSED(fixture);

	test_c_reset();
	zassert_ok(snmp_agent_set_communities(NULL, 0));
}

static void after(void *fixture)
{
	ARG_UNUSED(fixture);

	test_c_reset();
	zassert_ok(snmp_agent_set_communities(NULL, 0));
}

ZTEST_SUITE(snmp_community, NULL, NULL, before, after, NULL);

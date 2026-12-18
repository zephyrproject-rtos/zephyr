/*
 * Copyright (c) 2023 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/types.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <errno.h>
#include <zephyr/linker/sections.h>

#include <zephyr/ztest.h>

#include <zephyr/net/net_if.h>
#include <zephyr/net/dummy.h>
#include <zephyr/net/conn_mgr_monitor.h>
#include <zephyr/net/conn_mgr_connectivity.h>
#include "conn_mgr_private.h"
#include "test_ifaces.h"
#include <zephyr/net/net_ip.h>
#if defined(CONFIG_DNS_RESOLVER)
#include <zephyr/net/dns_resolve.h>
#endif

#include <zephyr/logging/log.h>

/* Time to wait for NET_MGMT events to finish firing */
#define EVENT_WAIT_TIME_SHORT  K_MSEC(10)
#define EVENT_WAIT_TIME_MEDIUM K_MSEC(100)
#define EVENT_WAIT_TIME        K_MSEC(200)


/* Time to wait for IPv6 DAD-gated events to finish.
 * Equivalent to EVENT_WAIT_TIME if DAD is disabled.
 */
#if defined(CONFIG_NET_IPV6_DAD)
#define DAD_WAIT_TIME K_MSEC(110)
#else
#define DAD_WAIT_TIME EVENT_WAIT_TIME
#endif

#define TEST_EXPECT_L4_CONNECTED         NET_EVENT_L4_CMD_CONNECTED
#define TEST_EXPECT_L4_DISCONNECTED      NET_EVENT_L4_CMD_DISCONNECTED
#define TEST_EXPECT_L4_IPV6_CONNECTED    NET_EVENT_L4_CMD_IPV6_CONNECTED
#define TEST_EXPECT_L4_IPV6_DISCONNECTED NET_EVENT_L4_CMD_IPV6_DISCONNECTED
#define TEST_EXPECT_L4_IPV4_CONNECTED    NET_EVENT_L4_CMD_IPV4_CONNECTED
#define TEST_EXPECT_L4_IPV4_DISCONNECTED NET_EVENT_L4_CMD_IPV4_DISCONNECTED
#define TEST_EXPECT_L4_IF_CONNECTED      NET_EVENT_L4_CMD_IF_CONNECTED
#define TEST_EXPECT_L4_IF_DISCONNECTED   NET_EVENT_L4_CMD_IF_DISCONNECTED
#define TEST_EXPECT_L4_DNS_READY         NET_EVENT_L4_CMD_DNS_READY
#define TEST_EXPECT_L4_DNS_LOST          NET_EVENT_L4_CMD_DNS_LOST

#define TEST_EXPECT_CLEAR(event) (global_stats.expected_events &= ~event)

/* IP addresses -- Two of each are needed because address sharing will cause address removal to
 * fail silently (Address is only removed from one iface).
 */
static struct net_in_addr test_ipv4_a = { { { 10, 0, 0, 1 } } };
static struct net_in_addr test_ipv4_b = { { { 10, 0, 0, 2 } } };
static struct net_in6_addr test_ipv6_a = { { {
	0x20, 0x01, 0x0d, 0xb8, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x1
} } };
static struct net_in6_addr test_ipv6_b = { { {
	0x20, 0x01, 0x0d, 0xb8, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x2
} } };


/* Helpers */
static void reset_test_iface(struct net_if *iface)
{
	struct net_in6_addr *ll_ipv6;

	if (net_if_is_admin_up(iface)) {
		(void)net_if_down(iface);
	}

	net_if_ipv4_addr_rm(iface, &test_ipv4_a);
	net_if_ipv4_addr_rm(iface, &test_ipv4_b);
	net_if_ipv6_addr_rm(iface, &test_ipv6_a);
	net_if_ipv6_addr_rm(iface, &test_ipv6_b);

	/* DAD adds the link-local address automatically. Check for it, and remove it if present. */
	ll_ipv6 = net_if_ipv6_get_ll(iface, NET_ADDR_ANY_STATE);
	if (ll_ipv6) {
		net_if_ipv6_addr_rm(iface, ll_ipv6);
	}

	conn_mgr_watch_iface(iface);
}

/* Thread-safe test statistics */
static K_MUTEX_DEFINE(stats_mutex);
static K_SEM_DEFINE(event_sem, 0, 1);

static struct test_stats {
	/** IPv4 connectivity event counters */
	int event_count_ipv4; /* any */
	int conn_count_ipv4;  /* connect */
	int dconn_count_ipv4; /* disconnect */

	/** IPv6 connectivity event counters */
	int event_count_ipv6; /* any */
	int conn_count_ipv6;  /* connect */
	int dconn_count_ipv6; /* disconnect */

	/** General connectivity event counters */
	int event_count_gen; /* any */
	int conn_count_gen;  /* connect */
	int dconn_count_gen; /* disconnect */

	/** Per-interface connectivity event counters */
	int event_count_iface; /* any */
	int conn_count_iface;  /* connect */
	int dconn_count_iface; /* disconnect */

	/** Name resolution event counters */
	int event_count_dns; /* any */
	int conn_count_dns;  /* ready */
	int dconn_count_dns; /* lost */

	/** The iface blamed for the last disconnect event */
	struct net_if *dconn_iface_gen;
	struct net_if *dconn_iface_ipv4;
	struct net_if *dconn_iface_ipv6;
	struct net_if *dconn_iface;

	/** The iface blamed for the last connect event */
	struct net_if *conn_iface_gen;
	struct net_if *conn_iface_ipv4;
	struct net_if *conn_iface_ipv6;
	struct net_if *conn_iface;

	uint32_t expected_events;
} global_stats;

static void reset_stats(void)
{
	k_mutex_lock(&stats_mutex, K_FOREVER);

	global_stats.conn_count_gen = 0;
	global_stats.dconn_count_gen = 0;
	global_stats.event_count_gen = 0;
	global_stats.dconn_iface_gen = NULL;
	global_stats.conn_iface_gen = NULL;
	global_stats.conn_count_iface = 0;
	global_stats.dconn_count_iface = 0;
	global_stats.event_count_iface = 0;
	global_stats.dconn_iface = NULL;
	global_stats.conn_iface = NULL;

	global_stats.conn_count_ipv4 = 0;
	global_stats.dconn_count_ipv4 = 0;
	global_stats.event_count_ipv4 = 0;
	global_stats.dconn_iface_ipv4 = NULL;
	global_stats.conn_iface_ipv4 = NULL;

	global_stats.conn_count_ipv6 = 0;
	global_stats.dconn_count_ipv6 = 0;
	global_stats.event_count_ipv6 = 0;
	global_stats.dconn_iface_ipv6 = NULL;
	global_stats.conn_iface_ipv6 = NULL;

	global_stats.conn_count_dns = 0;
	global_stats.dconn_count_dns = 0;
	global_stats.event_count_dns = 0;

	global_stats.expected_events = 0;

	k_mutex_unlock(&stats_mutex);
}

/**
 * @brief Copy and then reset global test stats.
 *
 * @return struct test_stats -- The copy of the global test stats struct before it was reset
 */
static struct test_stats get_reset_stats(void)
{
	struct test_stats copy;

	k_mutex_lock(&stats_mutex, K_FOREVER);
	copy = global_stats;
	reset_stats();
	k_mutex_unlock(&stats_mutex);
	return copy;
}

/* Callback hooks */
struct net_mgmt_event_callback l4_callback;

void l4_handler(struct net_mgmt_event_callback *cb, uint64_t event, struct net_if *iface)
{
	if (event == NET_EVENT_L4_CONNECTED) {
		k_mutex_lock(&stats_mutex, K_FOREVER);
		global_stats.conn_count_gen += 1;
		global_stats.event_count_gen += 1;
		global_stats.conn_iface_gen = iface;
		TEST_EXPECT_CLEAR(TEST_EXPECT_L4_CONNECTED);
		k_mutex_unlock(&stats_mutex);
	} else if (event == NET_EVENT_L4_DISCONNECTED) {
		k_mutex_lock(&stats_mutex, K_FOREVER);
		global_stats.dconn_count_gen += 1;
		global_stats.event_count_gen += 1;
		global_stats.dconn_iface_gen = iface;
		TEST_EXPECT_CLEAR(TEST_EXPECT_L4_DISCONNECTED);
		k_mutex_unlock(&stats_mutex);
	}

	if (global_stats.expected_events == 0) {
		k_sem_give(&event_sem);
	}
}

struct net_mgmt_event_callback conn_callback;

void conn_handler(struct net_mgmt_event_callback *cb, uint64_t event, struct net_if *iface)
{
	if (event == NET_EVENT_L4_IPV6_CONNECTED) {
		k_mutex_lock(&stats_mutex, K_FOREVER);
		global_stats.conn_count_ipv6 += 1;
		global_stats.event_count_ipv6 += 1;
		global_stats.conn_iface_ipv6 = iface;
		TEST_EXPECT_CLEAR(TEST_EXPECT_L4_IPV6_CONNECTED);
		k_mutex_unlock(&stats_mutex);
	} else if (event == NET_EVENT_L4_IPV6_DISCONNECTED) {
		k_mutex_lock(&stats_mutex, K_FOREVER);
		global_stats.dconn_count_ipv6 += 1;
		global_stats.event_count_ipv6 += 1;
		global_stats.dconn_iface_ipv6 = iface;
		TEST_EXPECT_CLEAR(TEST_EXPECT_L4_IPV6_DISCONNECTED);
		k_mutex_unlock(&stats_mutex);
	} else if (event == NET_EVENT_L4_IPV4_CONNECTED) {
		k_mutex_lock(&stats_mutex, K_FOREVER);
		global_stats.conn_count_ipv4 += 1;
		global_stats.event_count_ipv4 += 1;
		global_stats.conn_iface_ipv4 = iface;
		TEST_EXPECT_CLEAR(TEST_EXPECT_L4_IPV4_CONNECTED);
		k_mutex_unlock(&stats_mutex);
	} else if (event == NET_EVENT_L4_IPV4_DISCONNECTED) {
		k_mutex_lock(&stats_mutex, K_FOREVER);
		global_stats.dconn_count_ipv4 += 1;
		global_stats.event_count_ipv4 += 1;
		global_stats.dconn_iface_ipv4 = iface;
		TEST_EXPECT_CLEAR(TEST_EXPECT_L4_IPV4_DISCONNECTED);
		k_mutex_unlock(&stats_mutex);
	}

	if (global_stats.expected_events == 0) {
		k_sem_give(&event_sem);
	}
}

struct net_mgmt_event_callback iface_callback;

void iface_handler(struct net_mgmt_event_callback *cb, uint64_t event, struct net_if *iface)
{
	if (event == NET_EVENT_L4_IF_CONNECTED) {
		k_mutex_lock(&stats_mutex, K_FOREVER);
		global_stats.conn_count_iface += 1;
		global_stats.event_count_iface += 1;
		global_stats.conn_iface = iface;
		TEST_EXPECT_CLEAR(TEST_EXPECT_L4_IF_CONNECTED);
		k_mutex_unlock(&stats_mutex);
	} else if (event == NET_EVENT_L4_IF_DISCONNECTED) {
		k_mutex_lock(&stats_mutex, K_FOREVER);
		global_stats.dconn_count_iface += 1;
		global_stats.event_count_iface += 1;
		global_stats.dconn_iface = iface;
		TEST_EXPECT_CLEAR(TEST_EXPECT_L4_IF_DISCONNECTED);
		k_mutex_unlock(&stats_mutex);
	}

	if (global_stats.expected_events == 0) {
		k_sem_give(&event_sem);
	}
}

struct net_mgmt_event_callback dns_callback;

void dns_handler(struct net_mgmt_event_callback *cb, uint64_t event, struct net_if *iface)
{
	if (event == NET_EVENT_L4_DNS_READY) {
		k_mutex_lock(&stats_mutex, K_FOREVER);
		global_stats.conn_count_dns += 1;
		global_stats.event_count_dns += 1;
		TEST_EXPECT_CLEAR(TEST_EXPECT_L4_DNS_READY);
		k_mutex_unlock(&stats_mutex);
	} else if (event == NET_EVENT_L4_DNS_LOST) {
		k_mutex_lock(&stats_mutex, K_FOREVER);
		global_stats.dconn_count_dns += 1;
		global_stats.event_count_dns += 1;
		TEST_EXPECT_CLEAR(TEST_EXPECT_L4_DNS_LOST);
		k_mutex_unlock(&stats_mutex);
	}

	if (global_stats.expected_events == 0) {
		k_sem_give(&event_sem);
	}
}

static void wait_for_events(uint64_t event_mask, k_timeout_t timeout)
{
	k_mutex_lock(&stats_mutex, K_FOREVER);
	k_sem_reset(&event_sem);
	global_stats.expected_events = event_mask;
	k_mutex_unlock(&stats_mutex);

	(void)k_sem_take(&event_sem, timeout);

	/* Add small extra sleep to give any unexpected events to show up. */
	k_sleep(EVENT_WAIT_TIME_SHORT);
}

/* Test suite shared functions & routines */

static void *conn_mgr_setup(void)
{
	net_mgmt_init_event_callback(
		&l4_callback, l4_handler, NET_EVENT_L4_CONNECTED | NET_EVENT_L4_DISCONNECTED
	);
	net_mgmt_add_event_callback(&l4_callback);

	net_mgmt_init_event_callback(
		&conn_callback, conn_handler,
		NET_EVENT_L4_IPV6_CONNECTED | NET_EVENT_L4_IPV6_DISCONNECTED |
		NET_EVENT_L4_IPV4_CONNECTED | NET_EVENT_L4_IPV4_DISCONNECTED
	);
	net_mgmt_add_event_callback(&conn_callback);

	net_mgmt_init_event_callback(
		&iface_callback, iface_handler,
		NET_EVENT_L4_IF_CONNECTED | NET_EVENT_L4_IF_DISCONNECTED
	);
	net_mgmt_add_event_callback(&iface_callback);

	net_mgmt_init_event_callback(
		&dns_callback, dns_handler, NET_EVENT_L4_DNS_READY | NET_EVENT_L4_DNS_LOST
	);
	net_mgmt_add_event_callback(&dns_callback);

	return NULL;
}

#if defined(CONFIG_DNS_RESOLVER)
/**
 * @brief Replace the servers of the default DNS context.
 *
 * @param server Server to configure, or NULL to remove all servers.
 */
static void test_dns_set_server(const char *server)
{
	struct dns_resolve_context *ctx = dns_resolve_get_default();
	const char *servers[2];

	(void)dns_resolve_close(ctx);

	if (server != NULL) {
		servers[0] = server;
		servers[1] = NULL;

		zassert_ok(dns_resolve_reconfigure(ctx, servers, NULL, DNS_SOURCE_MANUAL),
			   "Failed to configure DNS servers");
	}
}
#endif

static void conn_mgr_before(void *data)
{
	ARG_UNUSED(data);

#if defined(CONFIG_DNS_RESOLVER)
	test_dns_set_server(NULL);
#endif

	reset_test_iface(if_simp_a);
	reset_test_iface(if_simp_b);
	reset_test_iface(if_conn_a);
	reset_test_iface(if_conn_b);

	/* Allow any triggered events to shake out */
	k_sleep(K_MSEC(50));

	reset_stats();
}

/**
 * @brief Cycles two ifaces through several transitions from readiness to unreadiness.
 *
 * Ifaces are assigned a single IPv4 address at the start, and cycled through oper-states, since
 * the other manners in which an iface can become L4-ready are covered by cycle_iface_pre_ready
 *
 * It is not necessary to cover all possible state transitions, only half of them, since
 * this will be called twice by the test suites for each combination of iface type (except
 * combinations where both ifaces are of the same type).
 */

static void cycle_ready_ifaces(struct net_if *ifa, struct net_if *ifb)
{
	struct test_stats stats;

	/* Add IPv4 addresses */
	net_if_ipv4_addr_add(ifa, &test_ipv4_a, NET_ADDR_MANUAL, 0);
	net_if_ipv4_addr_add(ifb, &test_ipv4_b, NET_ADDR_MANUAL, 0);

	/* Expect no events */
	k_sleep(EVENT_WAIT_TIME_SHORT);
	stats = get_reset_stats();
	zassert_equal(stats.event_count_gen, 0,
		"No events should be fired if connectivity availability did not change.");

	/* Take A up */
	zassert_equal(net_if_up(ifa), 0, "net_if_up should succeed for ifa.");

	/* Expect connectivity gained */
	wait_for_events(TEST_EXPECT_L4_CONNECTED, EVENT_WAIT_TIME);
	stats = get_reset_stats();
	zassert_equal(stats.conn_count_gen, 1,
		"NET_EVENT_L4_CONNECTED should be fired when connectivity is gained.");
	zassert_equal(stats.event_count_gen, 1,
		"Only NET_EVENT_L4_CONNECTED should be fired when connectivity is gained.");
	zassert_equal(stats.conn_iface_gen, ifa, "ifa should be blamed.");

	/* Take B up */
	zassert_equal(net_if_up(ifb), 0, "net_if_up should succeed for ifb.");

	/* Expect no events */
	k_sleep(EVENT_WAIT_TIME_SHORT);
	stats = get_reset_stats();
	zassert_equal(stats.event_count_gen, 0,
		"No events should be fired if connectivity availability did not change.");

	/* Take A down */
	zassert_equal(net_if_down(ifa), 0, "net_if_down should succeed for ifa.");

	/* Expect no events */
	k_sleep(EVENT_WAIT_TIME_SHORT);
	stats = get_reset_stats();
	zassert_equal(stats.event_count_gen, 0,
		"No events should be fired if connectivity availability did not change.");

	/* Take B down */
	zassert_equal(net_if_down(ifb), 0, "net_if_down should succeed for ifb.");

	/* Expect connectivity loss */
	wait_for_events(TEST_EXPECT_L4_DISCONNECTED, EVENT_WAIT_TIME);
	stats = get_reset_stats();
	zassert_equal(stats.dconn_count_gen, 1,
		"NET_EVENT_L4_DISCONNECTED should be fired when connectivity is lost.");
	zassert_equal(stats.event_count_gen, 1,
		"Only NET_EVENT_L4_DISCONNECTED should be fired when connectivity is lost.");
	zassert_equal(stats.dconn_iface_gen, ifb, "ifb should be blamed.");
}

/**
 * @brief Ignores and then toggles ifb's readiness several times, ensuring no events are fired.
 *
 * At several points, change the readiness state of ifa and ensure events are fired.
 *
 * Steps which bring ifa or ifb online wait for the DAD delay to allow IPv6 events to finish.
 * For test builds that have DAD disabled, this is equivalent to the usual event wait time.
 *
 * @param ifa
 * @param ifb
 */
static void cycle_ignored_iface(struct net_if *ifa, struct net_if *ifb)
{
	struct test_stats stats;
	printk("cycle_ignored_iface\n");

	/* Ignore B */
	conn_mgr_ignore_iface(ifb);

	/* Add IPv4 and IPv6 addresses so that all possible event types are fired. */
	net_if_ipv4_addr_add(ifa, &test_ipv4_a, NET_ADDR_MANUAL, 0);
	net_if_ipv4_addr_add(ifb, &test_ipv4_b, NET_ADDR_MANUAL, 0);
	net_if_ipv6_addr_add(ifa, &test_ipv6_a, NET_ADDR_MANUAL, 0);
	net_if_ipv6_addr_add(ifb, &test_ipv6_b, NET_ADDR_MANUAL, 0);

	/* Set one: Change A state between B state toggles */

	/* Take B up */
	zassert_equal(net_if_up(ifb), 0, "net_if_up should succeed for ifb.");

	/* Expect no events.
	 * Wait for the DAD delay since IPv6 connected events might be delayed by this amount.
	 */
	printk("Expect no events.\n");
	k_sleep(DAD_WAIT_TIME);
	stats = get_reset_stats();
	zassert_equal(stats.event_count_gen, 0,
		"No events should be fired if connectivity availability did not change.");
	zassert_equal(stats.event_count_ipv4, 0,
		"No events should be fired if connectivity availability did not change.");
	zassert_equal(stats.event_count_ipv6, 0,
		"No events should be fired if connectivity availability did not change.");

	/* Take B down */
	zassert_equal(net_if_down(ifb), 0, "net_if_down should succeed for ifb.");

	/* Expect no events */
	k_sleep(EVENT_WAIT_TIME_SHORT);
	stats = get_reset_stats();
	zassert_equal(stats.event_count_gen, 0,
		"No events should be fired if connectivity availability did not change.");
	zassert_equal(stats.event_count_ipv4, 0,
		"No events should be fired if connectivity availability did not change.");
	zassert_equal(stats.event_count_ipv6, 0,
		"No events should be fired if connectivity availability did not change.");

	/* Take A up */
	zassert_equal(net_if_up(ifa), 0, "net_if_up should succeed for ifa.");

	/* Expect connectivity gained */
	wait_for_events(TEST_EXPECT_L4_CONNECTED |
			TEST_EXPECT_L4_IPV4_CONNECTED |
			TEST_EXPECT_L4_IPV6_CONNECTED,
			EVENT_WAIT_TIME);
	stats = get_reset_stats();
	zassert_equal(stats.conn_count_gen, 1,
		"NET_EVENT_L4_CONNECTED should be fired when connectivity is gained.");
	zassert_equal(stats.event_count_gen, 1,
		"Only NET_EVENT_L4_CONNECTED should be fired when connectivity is gained.");
	zassert_equal(stats.conn_count_ipv6, 1,
		"NET_EVENT_L4_IPV6_CONNECTED should be fired when connectivity is gained.");
	zassert_equal(stats.event_count_ipv6, 1,
		"Only NET_EVENT_L4_IPV6_CONNECTED should be fired when connectivity is gained.");
	zassert_equal(stats.conn_count_ipv4, 1,
		"NET_EVENT_L4_IPV4_CONNECTED should be fired when connectivity is gained.");
	zassert_equal(stats.event_count_ipv4, 1,
		"Only NET_EVENT_L4_IPV4_CONNECTED should be fired when connectivity is gained.");
	zassert_equal(stats.conn_iface_gen, ifa, "ifa should be blamed.");
	zassert_equal(stats.conn_iface_ipv4, ifa, "ifa should be blamed.");
	zassert_equal(stats.conn_iface_ipv6, ifa, "ifa should be blamed.");

	/* Take B up */
	zassert_equal(net_if_up(ifb), 0, "net_if_up should succeed for ifb.");

	/* Expect no events */
	k_sleep(DAD_WAIT_TIME);
	stats = get_reset_stats();
	zassert_equal(stats.event_count_gen, 0,
		"No events should be fired if connectivity availability did not change.");
	zassert_equal(stats.event_count_ipv4, 0,
		"No events should be fired if connectivity availability did not change.");
	zassert_equal(stats.event_count_ipv6, 0,
		"No events should be fired if connectivity availability did not change.");

	/* Take B down */
	zassert_equal(net_if_down(ifb), 0, "net_if_down should succeed for ifb.");

	/* Expect no events */
	k_sleep(EVENT_WAIT_TIME_SHORT);
	stats = get_reset_stats();
	zassert_equal(stats.event_count_gen, 0,
		"No events should be fired if connectivity availability did not change.");
	zassert_equal(stats.event_count_ipv4, 0,
		"No events should be fired if connectivity availability did not change.");
	zassert_equal(stats.event_count_ipv6, 0,
		"No events should be fired if connectivity availability did not change.");

	/* Take A down */
	zassert_equal(net_if_down(ifa), 0, "net_if_down should succeed for ifa.");

	/* Expect connectivity lost */
	wait_for_events(TEST_EXPECT_L4_DISCONNECTED |
			TEST_EXPECT_L4_IPV4_DISCONNECTED |
			TEST_EXPECT_L4_IPV6_DISCONNECTED,
			EVENT_WAIT_TIME);
	stats = get_reset_stats();
	zassert_equal(stats.dconn_count_gen, 1,
		"NET_EVENT_L4_DISCONNECTED should be fired when connectivity is lost.");
	zassert_equal(stats.event_count_gen, 1,
		"Only NET_EVENT_L4_DISCONNECTED should be fired when connectivity is lost.");
	zassert_equal(stats.dconn_count_ipv6, 1,
		"NET_EVENT_L4_IPV6_DISCONNECTED should be fired when connectivity is lost.");
	zassert_equal(stats.event_count_ipv6, 1,
		"Only NET_EVENT_L4_IPV6_DISCONNECTED should be fired when connectivity is lost.");
	zassert_equal(stats.dconn_count_ipv4, 1,
		"NET_EVENT_L4_IPV4_DISCONNECTED should be fired when connectivity is lost.");
	zassert_equal(stats.event_count_ipv4, 1,
		"Only NET_EVENT_L4_IPV4_DISCONNECTED should be fired when connectivity is lost.");
	zassert_equal(stats.dconn_iface_gen, ifa, "ifa should be blamed.");
	zassert_equal(stats.dconn_iface_ipv4, ifa, "ifa should be blamed.");
	zassert_equal(stats.dconn_iface_ipv6, ifa, "ifa should be blamed.");


	/* Set two: Change A state during B state toggles */

	/* Take B up */
	zassert_equal(net_if_up(ifb), 0, "net_if_up should succeed for ifb.");

	/* Expect no events */
	k_sleep(DAD_WAIT_TIME);
	stats = get_reset_stats();
	zassert_equal(stats.event_count_gen, 0,
		"No events should be fired if connectivity availability did not change.");
	zassert_equal(stats.event_count_ipv4, 0,
		"No events should be fired if connectivity availability did not change.");
	zassert_equal(stats.event_count_ipv6, 0,
		"No events should be fired if connectivity availability did not change.");

	/* Take A up */
	zassert_equal(net_if_up(ifa), 0, "net_if_up should succeed for ifa.");

	/* Expect connectivity gained */
	wait_for_events(TEST_EXPECT_L4_CONNECTED |
			TEST_EXPECT_L4_IPV4_CONNECTED |
			TEST_EXPECT_L4_IPV6_CONNECTED,
			EVENT_WAIT_TIME);
	stats = get_reset_stats();
	zassert_equal(stats.conn_count_gen, 1,
		"NET_EVENT_L4_CONNECTED should be fired when connectivity is gained.");
	zassert_equal(stats.event_count_gen, 1,
		"Only NET_EVENT_L4_CONNECTED should be fired when connectivity is gained.");
	zassert_equal(stats.conn_count_ipv6, 1,
		"NET_EVENT_L4_IPV6_CONNECTED should be fired when connectivity is gained.");
	zassert_equal(stats.event_count_ipv6, 1,
		"Only NET_EVENT_L4_IPV6_CONNECTED should be fired when connectivity is gained.");
	zassert_equal(stats.conn_count_ipv4, 1,
		"NET_EVENT_L4_IPV4_CONNECTED should be fired when connectivity is gained.");
	zassert_equal(stats.event_count_ipv4, 1,
		"Only NET_EVENT_L4_IPV4_CONNECTED should be fired when connectivity is gained.");
	zassert_equal(stats.conn_iface_gen, ifa, "ifa should be blamed.");
	zassert_equal(stats.conn_iface_ipv4, ifa, "ifa should be blamed.");
	zassert_equal(stats.conn_iface_ipv6, ifa, "ifa should be blamed.");

	/* Take B down */
	zassert_equal(net_if_down(ifb), 0, "net_if_down should succeed for ifb.");

	/* Expect no events */
	k_sleep(EVENT_WAIT_TIME_SHORT);
	stats = get_reset_stats();
	zassert_equal(stats.event_count_gen, 0,
		"No events should be fired if connectivity availability did not change.");
	zassert_equal(stats.event_count_ipv4, 0,
		"No events should be fired if connectivity availability did not change.");
	zassert_equal(stats.event_count_ipv6, 0,
		"No events should be fired if connectivity availability did not change.");


	/* Take B up */
	zassert_equal(net_if_up(ifb), 0, "net_if_up should succeed for ifb.");

	/* Expect no events */
	k_sleep(DAD_WAIT_TIME);
	stats = get_reset_stats();
	zassert_equal(stats.event_count_gen, 0,
		"No events should be fired if connectivity availability did not change.");
	zassert_equal(stats.event_count_ipv4, 0,
		"No events should be fired if connectivity availability did not change.");
	zassert_equal(stats.event_count_ipv6, 0,
		"No events should be fired if connectivity availability did not change.");

	/* Take A down */
	zassert_equal(net_if_down(ifa), 0, "net_if_down should succeed for ifa.");

	/* Expect connectivity lost */
	wait_for_events(TEST_EXPECT_L4_DISCONNECTED |
			TEST_EXPECT_L4_IPV4_DISCONNECTED |
			TEST_EXPECT_L4_IPV6_DISCONNECTED,
			EVENT_WAIT_TIME);
	stats = get_reset_stats();
	zassert_equal(stats.dconn_count_gen, 1,
		"NET_EVENT_L4_DISCONNECTED should be fired when connectivity is lost.");
	zassert_equal(stats.event_count_gen, 1,
		"Only NET_EVENT_L4_DISCONNECTED should be fired when connectivity is lost.");
	zassert_equal(stats.dconn_count_ipv6, 1,
		"NET_EVENT_L4_IPV6_DISCONNECTED should be fired when connectivity is lost.");
	zassert_equal(stats.event_count_ipv6, 1,
		"Only NET_EVENT_L4_IPV6_DISCONNECTED should be fired when connectivity is lost.");
	zassert_equal(stats.dconn_count_ipv4, 1,
		"NET_EVENT_L4_IPV4_DISCONNECTED should be fired when connectivity is lost.");
	zassert_equal(stats.event_count_ipv4, 1,
		"Only NET_EVENT_L4_IPV4_DISCONNECTED should be fired when connectivity is lost.");
	zassert_equal(stats.dconn_iface_gen, ifa, "ifa should be blamed.");
	zassert_equal(stats.dconn_iface_ipv4, ifa, "ifa should be blamed.");
	zassert_equal(stats.dconn_iface_ipv6, ifa, "ifa should be blamed.");

	/* Take B down */
	zassert_equal(net_if_down(ifb), 0, "net_if_down should succeed for ifb.");

	/* Expect no events */
	k_sleep(EVENT_WAIT_TIME_SHORT);
	stats = get_reset_stats();
	zassert_equal(stats.event_count_gen, 0,
		"No events should be fired if connectivity availability did not change.");
	zassert_equal(stats.event_count_ipv4, 0,
		"No events should be fired if connectivity availability did not change.");
	zassert_equal(stats.event_count_ipv6, 0,
		"No events should be fired if connectivity availability did not change.");
}

enum ip_order {
	IPV4_FIRST,
	IPV6_FIRST
};

/**
 * @brief Cycles a single iface through all possible ready and pre-ready states,
 * ensuring the correct events are observed and generated by conn_mgr_monitor.
 *
 * Ifaces can be in one of four states that are relevant to L4 readiness:
 * 00: oper-down, no IPs associated (unready state)
 * 01: Has IP, is oper-down (semi-ready state)
 * 10: Is oper-up, has no IP (semi-ready state)
 * 11: Has IP and is oper-up (ready state)
 *
 * In total there are eight possible state transitions:
 *
 * (00 -> 10): Gain oper-up from unready state
 * (10 -> 11): Gain IP from semi-ready state
 * (11 -> 10): Lose IP from ready state
 * (10 -> 00): Lose oper-up from semi-ready state
 * (00 -> 01): Gain IP from unready state
 * (01 -> 11): Gain Oper-up from semi-ready state
 * (11 -> 01): Lose oper-up from ready state
 * (01 -> 00): Lose IP from semi-ready state
 *
 * We test these state transitions in that order.
 *
 * This is slightly complicated by the fact that ifaces can be assigned multiple IPs, and multiple
 * types of IPs. Whenever IPs are assigned or removed, two of them, an IPv6 and IPv4 address is
 * added or removed.
 *
 * @param iface
 * @param ifa_ipm
 */
static void cycle_iface_states(struct net_if *iface, enum ip_order ifa_ipm)
{
	struct test_stats stats;

	/* (00 -> 10): Gain oper-up from unready state */

	/* Take iface up */
	zassert_equal(net_if_up(iface), 0, "net_if_up should succeed.");

	/* Verify that no events have been fired yet */
	k_sleep(EVENT_WAIT_TIME_MEDIUM);
	stats = get_reset_stats();
	zassert_equal(stats.event_count_gen, 0,
		"No events should be fired if connectivity availability did not change.");

	/* (10 -> 11): Gain IP from semi-ready state */
	switch (ifa_ipm) {
	case IPV4_FIRST:
		/* Add IPv4 */
		net_if_ipv4_addr_add(iface, &test_ipv4_a, NET_ADDR_MANUAL, 0);

		/* Verify correct events */
		wait_for_events(TEST_EXPECT_L4_CONNECTED |
				TEST_EXPECT_L4_IPV4_CONNECTED,
				EVENT_WAIT_TIME);
		stats = get_reset_stats();
		zassert_equal(stats.conn_count_gen, 1,
			"NET_EVENT_L4_CONNECTED should be fired when connectivity is gained.");
		zassert_equal(stats.event_count_gen, 1,
			"Only NET_EVENT_L4_CONNECTED should be fired when connectivity is gained.");
		zassert_equal(stats.conn_count_ipv4, 1,
			"NET_EVENT_L4_IPV4_CONNECTED should be fired when IPv4 "
			"connectivity is gained.");
		zassert_equal(stats.event_count_ipv4, 1,
			"Only NET_EVENT_L4_IPV4_CONNECTED should be fired when IPv4 "
			"connectivity is gained.");
		zassert_equal(stats.event_count_ipv6, 0,
			"No IPv6 events should be fired when IPv4 connectivity is gained.");
		zassert_equal(stats.conn_iface_gen, iface, "The test iface should be blamed.");
		zassert_equal(stats.conn_iface_ipv4, iface, "The test iface should be blamed.");

		/* Add IPv6 */
		net_if_ipv6_addr_add(iface, &test_ipv6_a, NET_ADDR_MANUAL, 0);

		/* Verify only IPv6 events */
		wait_for_events(TEST_EXPECT_L4_IPV6_CONNECTED, EVENT_WAIT_TIME);
		stats = get_reset_stats();
		zassert_equal(stats.event_count_gen, 0,
			"No events should be fired if connectivity availability did not change.");
		zassert_equal(stats.conn_count_ipv6, 1,
			"NET_EVENT_L4_IPV6_CONNECTED should be fired when IPv6 "
			"connectivity is gained.");
		zassert_equal(stats.event_count_ipv6, 1,
			"Only NET_EVENT_L4_IPV6_CONNECTED should be fired when IPv6 "
			"connectivity is gained.");
		zassert_equal(stats.event_count_ipv4, 0,
			"No IPv4 events should be fired when IPv6 connectivity is gained.");
		zassert_equal(stats.conn_iface_ipv6, iface, "The test iface should be blamed.");

		break;
	case IPV6_FIRST:
		/* Add IPv6 */
		net_if_ipv6_addr_add(iface, &test_ipv6_a, NET_ADDR_MANUAL, 0);

		/* Verify correct events */
		wait_for_events(TEST_EXPECT_L4_CONNECTED |
				TEST_EXPECT_L4_IPV6_CONNECTED,
				EVENT_WAIT_TIME);
		stats = get_reset_stats();
		zassert_equal(stats.conn_count_gen, 1,
			"NET_EVENT_L4_CONNECTED should be fired when connectivity is gained.");
		zassert_equal(stats.event_count_gen, 1,
			"Only NET_EVENT_L4_CONNECTED should be fired when connectivity is gained.");
		zassert_equal(stats.conn_count_ipv6, 1,
			"NET_EVENT_L4_IPV6_CONNECTED should be fired when IPv6 "
			"connectivity is gained.");
		zassert_equal(stats.event_count_ipv6, 1,
			"Only NET_EVENT_L4_IPV6_CONNECTED should be fired when IPv6 "
			"connectivity is gained.");
		zassert_equal(stats.event_count_ipv4, 0,
			"No IPv4 events should be fired when IPv6 connectivity is gained.");
		zassert_equal(stats.conn_iface_gen, iface, "The test iface should be blamed.");
		zassert_equal(stats.conn_iface_ipv6, iface, "The test iface should be blamed.");

		/* Add IPv4 */
		net_if_ipv4_addr_add(iface, &test_ipv4_a, NET_ADDR_MANUAL, 0);

		/* Verify only IPv4 events */
		wait_for_events(TEST_EXPECT_L4_IPV4_CONNECTED, EVENT_WAIT_TIME);
		stats = get_reset_stats();
		zassert_equal(stats.event_count_gen, 0,
			"No events should be fired if connectivity availability did not change.");
		zassert_equal(stats.conn_count_ipv4, 1,
			"NET_EVENT_L4_IPV4_CONNECTED should be fired when IPv4 "
			"connectivity is gained.");
		zassert_equal(stats.event_count_ipv4, 1,
			"Only NET_EVENT_L4_IPV4_CONNECTED should be fired when IPv4 "
			"connectivity is gained.");
		zassert_equal(stats.event_count_ipv6, 0,
			"No IPv6 events should be fired when IPv4 connectivity is gained.");
		zassert_equal(stats.conn_iface_ipv4, iface, "The test iface should be blamed.");
		break;
	}

	/* (11 -> 10): Lose IP from ready state */
	switch (ifa_ipm) {
	case IPV4_FIRST:
		/* Remove IPv4 */
		zassert_true(net_if_ipv4_addr_rm(iface, &test_ipv4_a),
							"IPv4 removal should succeed.");

		/* Verify only IPv4 events */
		wait_for_events(TEST_EXPECT_L4_IPV4_DISCONNECTED, EVENT_WAIT_TIME);
		stats = get_reset_stats();
		zassert_equal(stats.event_count_gen, 0,
			"No events should be fired if connectivity availability did not change.");
		zassert_equal(stats.dconn_count_ipv4, 1,
			"NET_EVENT_L4_IPV4_DISCONNECTED should be fired when IPv4 "
			"connectivity is lost.");
		zassert_equal(stats.event_count_ipv4, 1,
			"Only NET_EVENT_L4_IPV4_DISCONNECTED should be fired when IPv4 "
			"connectivity is lost.");
		zassert_equal(stats.event_count_ipv6, 0,
			"No IPv6 events should be fired when IPv4 connectivity is gained.");
		zassert_equal(stats.dconn_iface_ipv4, iface, "The test iface should be blamed.");

		/* Remove IPv6 */
		zassert_true(net_if_ipv6_addr_rm(iface, &test_ipv6_a),
							"IPv6 removal should succeed.");

		/* Verify correct events */
		wait_for_events(TEST_EXPECT_L4_DISCONNECTED |
				TEST_EXPECT_L4_IPV6_DISCONNECTED,
				EVENT_WAIT_TIME);
		stats = get_reset_stats();
		zassert_equal(stats.dconn_count_gen, 1,
			"NET_EVENT_L4_DISCONNECTED should be fired when connectivity is lost.");
		zassert_equal(stats.event_count_gen, 1,
			"Only NET_EVENT_L4_DISCONNECTED should be fired when connectivity "
			"is lost.");
		zassert_equal(stats.dconn_count_ipv6, 1,
			"NET_EVENT_L4_IPV6_DISCONNECTED should be fired when IPv6 "
			"connectivity is lost.");
		zassert_equal(stats.event_count_ipv6, 1,
			"Only NET_EVENT_L4_IPV6_DISCONNECTED should be fired when IPv6 "
			"connectivity is lost.");
		zassert_equal(stats.event_count_ipv4, 0,
			"No IPv4 events should be fired when IPv6 connectivity is gained.");

		zassert_equal(stats.dconn_iface_gen, iface, "The test iface should be blamed.");
		zassert_equal(stats.dconn_iface_ipv6, iface, "The test iface should be blamed.");

		break;
	case IPV6_FIRST:
		/* Remove IPv6 */
		zassert_true(net_if_ipv6_addr_rm(iface, &test_ipv6_a),
							"IPv6 removal should succeed.");

		/* Verify only IPv6 events */
		wait_for_events(TEST_EXPECT_L4_IPV6_DISCONNECTED, EVENT_WAIT_TIME);
		stats = get_reset_stats();
		zassert_equal(stats.event_count_gen, 0,
			"No events should be fired if connectivity availability did not change.");
		zassert_equal(stats.dconn_count_ipv6, 1,
			"NET_EVENT_L4_IPV6_DISCONNECTED should be fired when IPv6 "
			"connectivity is lost.");
		zassert_equal(stats.event_count_ipv6, 1,
			"Only NET_EVENT_L4_IPV6_DISCONNECTED should be fired when IPv6 "
			"connectivity is lost.");
		zassert_equal(stats.event_count_ipv4, 0,
			"No IPv4 events should be fired when IPv6 connectivity is gained.");
		zassert_equal(stats.dconn_iface_ipv6, iface, "The test iface should be blamed.");

		/* Remove IPv4 */
		zassert_true(net_if_ipv4_addr_rm(iface, &test_ipv4_a),
							"IPv4 removal should succeed.");

		/* Verify correct events */
		wait_for_events(TEST_EXPECT_L4_DISCONNECTED |
				TEST_EXPECT_L4_IPV4_DISCONNECTED,
				EVENT_WAIT_TIME);
		stats = get_reset_stats();
		zassert_equal(stats.dconn_count_gen, 1,
			"NET_EVENT_L4_DISCONNECTED should be fired when connectivity is lost.");
		zassert_equal(stats.event_count_gen, 1,
			"Only NET_EVENT_L4_DISCONNECTED should be fired when connectivity "
			"is lost.");
		zassert_equal(stats.dconn_count_ipv4, 1,
			"NET_EVENT_L4_IPV4_DISCONNECTED should be fired when IPv4 "
			"connectivity is lost.");
		zassert_equal(stats.event_count_ipv4, 1,
			"Only NET_EVENT_L4_IPV4_DISCONNECTED should be fired when IPv4 "
			"connectivity is lost.");
		zassert_equal(stats.event_count_ipv6, 0,
			"No IPv6 events should be fired when IPv4 connectivity is gained.");
		zassert_equal(stats.dconn_iface_gen, iface, "The test iface should be blamed.");
		zassert_equal(stats.dconn_iface_ipv4, iface, "The test iface should be blamed.");

		break;
	}

	/* (10 -> 00): Lose oper-up from semi-ready state */

	/* Take iface down */
	zassert_equal(net_if_down(iface), 0, "net_if_down should succeed.");

	/* Verify there are no events fired */
	k_sleep(EVENT_WAIT_TIME_SHORT);
	stats = get_reset_stats();
	zassert_equal(stats.event_count_gen, 0,
		"No events should be fired if connectivity availability did not change.");
	zassert_equal(stats.event_count_ipv4, 0,
		"No events should be fired if connectivity availability did not change.");
	zassert_equal(stats.event_count_ipv6, 0,
		"No events should be fired if connectivity availability did not change.");

	/* (00 -> 01): Gain IP from unready state */

	/* Add IP addresses to iface */
	switch (ifa_ipm) {
	case IPV4_FIRST:
		/* Add IPv4 and IPv6 */
		net_if_ipv4_addr_add(iface, &test_ipv4_a, NET_ADDR_MANUAL, 0);
		net_if_ipv6_addr_add(iface, &test_ipv6_a, NET_ADDR_MANUAL, 0);
		k_sleep(DAD_WAIT_TIME);
		break;
	case IPV6_FIRST:
		/* Add IPv6 then IPv4 */
		net_if_ipv6_addr_add(iface, &test_ipv6_a, NET_ADDR_MANUAL, 0);
		k_sleep(DAD_WAIT_TIME);
		net_if_ipv4_addr_add(iface, &test_ipv4_a, NET_ADDR_MANUAL, 0);
		break;
	}

	/* Verify that no events are fired */
	k_sleep(EVENT_WAIT_TIME_SHORT);
	stats = get_reset_stats();
	zassert_equal(stats.event_count_gen, 0,
		"No events should be fired if connectivity availability did not change.");
	zassert_equal(stats.event_count_ipv4, 0,
		"No events should be fired if connectivity availability did not change.");
	zassert_equal(stats.event_count_ipv6, 0,
		"No events should be fired if connectivity availability did not change.");

	/* (01 -> 11): Gain Oper-up from semi-ready state */

	/* Take iface up */
	zassert_equal(net_if_up(iface), 0, "net_if_up should succeed.");

	/* Verify events are fired */
	wait_for_events(TEST_EXPECT_L4_CONNECTED |
			TEST_EXPECT_L4_IPV4_CONNECTED |
			TEST_EXPECT_L4_IPV6_CONNECTED,
			EVENT_WAIT_TIME);
	stats = get_reset_stats();
	zassert_equal(stats.conn_count_gen, 1,
		"NET_EVENT_L4_CONNECTED should be fired when connectivity is gained.");
	zassert_equal(stats.event_count_gen, 1,
		"Only NET_EVENT_L4_CONNECTED should be fired when connectivity is gained.");
	zassert_equal(stats.conn_count_ipv4, 1,
		"NET_EVENT_L4_IPV4_CONNECTED should be fired when IPv4 "
		"connectivity is gained.");
	zassert_equal(stats.event_count_ipv4, 1,
		"Only NET_EVENT_L4_IPV4_CONNECTED should be fired when IPv4 "
		"connectivity is gained.");
	zassert_equal(stats.conn_count_ipv6, 1,
		"NET_EVENT_L4_IPV6_CONNECTED should be fired when IPv6 "
		"connectivity is gained.");
	zassert_equal(stats.event_count_ipv6, 1,
		"Only NET_EVENT_L4_IPV6_CONNECTED should be fired when IPv6 "
		"connectivity is gained.");
	zassert_equal(stats.conn_iface_gen, iface, "The test iface should be blamed.");
	zassert_equal(stats.conn_iface_ipv4, iface, "The test iface should be blamed.");
	zassert_equal(stats.conn_iface_ipv6, iface, "The test iface should be blamed.");

	/* (11 -> 01): Lose oper-up from ready state */

	/* Take iface down */
	zassert_equal(net_if_down(iface), 0, "net_if_down should succeed.");

	/* Verify events are fired */
	wait_for_events(TEST_EXPECT_L4_DISCONNECTED |
			TEST_EXPECT_L4_IPV4_DISCONNECTED |
			TEST_EXPECT_L4_IPV6_DISCONNECTED,
			EVENT_WAIT_TIME);
	stats = get_reset_stats();
	zassert_equal(stats.dconn_count_gen, 1,
		"NET_EVENT_L4_DISCONNECTED should be fired when connectivity is lost.");
	zassert_equal(stats.event_count_gen, 1,
		"Only NET_EVENT_L4_DISCONNECTED should be fired when connectivity is lost.");
	zassert_equal(stats.dconn_count_ipv4, 1,
		"NET_EVENT_L4_IPV4_DISCONNECTED should be fired when IPv4 "
		"connectivity is lost.");
	zassert_equal(stats.event_count_ipv4, 1,
		"Only NET_EVENT_L4_IPV4_DISCONNECTED should be fired when IPv4 "
		"connectivity is lost.");
	zassert_equal(stats.dconn_count_ipv6, 1,
		"NET_EVENT_L4_IPV6_DISCONNECTED should be fired when IPv6 "
		"connectivity is lost.");
	zassert_equal(stats.event_count_ipv6, 1,
		"Only NET_EVENT_L4_IPV6_DISCONNECTED should be fired when IPv6 "
		"connectivity is lost.");
	zassert_equal(stats.dconn_iface_gen, iface, "The test iface should be blamed.");
	zassert_equal(stats.dconn_iface_ipv4, iface, "The test iface should be blamed.");
	zassert_equal(stats.dconn_iface_ipv6, iface, "The test iface should be blamed.");

	/* (01 -> 00): Lose IP from semi-ready state */

	/* Remove IPs */
	switch (ifa_ipm) {
	case IPV4_FIRST:
		/* Remove IPv4 then IPv6 */
		zassert_true(net_if_ipv4_addr_rm(iface, &test_ipv4_a),
							"IPv4 removal should succeed.");
		zassert_true(net_if_ipv6_addr_rm(iface, &test_ipv6_a),
							"IPv6 removal should succeed.");
		break;
	case IPV6_FIRST:
		/* Remove IPv6 then IPv4 */
		zassert_true(net_if_ipv6_addr_rm(iface, &test_ipv6_a),
							"IPv6 removal should succeed.");
		zassert_true(net_if_ipv4_addr_rm(iface, &test_ipv4_a),
							"IPv4 removal should succeed.");
		break;
	}

	/* Verify no events fired */
	k_sleep(EVENT_WAIT_TIME_SHORT);
	stats = get_reset_stats();
	zassert_equal(stats.event_count_gen, 0,
		"No events should be fired if connectivity availability did not change.");
	zassert_equal(stats.event_count_ipv4, 0,
		"No events should be fired if connectivity availability did not change.");
	zassert_equal(stats.event_count_ipv6, 0,
		"No events should be fired if connectivity availability did not change.");
}

/* Cases */

/* Verify per-interface events are emitted for every iface readiness transition, independently of
 * the aggregate connectivity events.
 */
ZTEST(conn_mgr_monitor, test_iface_events)
{
	struct test_stats stats;

	net_if_ipv4_addr_add(if_simp_a, &test_ipv4_a, NET_ADDR_MANUAL, 0);
	net_if_ipv4_addr_add(if_simp_b, &test_ipv4_b, NET_ADDR_MANUAL, 0);

	/* The first ready iface also establishes aggregate connectivity. */
	zassert_equal(net_if_up(if_simp_a), 0, "net_if_up should succeed for if_simp_a.");
	wait_for_events(TEST_EXPECT_L4_CONNECTED | TEST_EXPECT_L4_IF_CONNECTED, EVENT_WAIT_TIME);
	stats = get_reset_stats();
	zassert_equal(stats.conn_count_gen, 1, "Aggregate connected event should be fired.");
	zassert_equal(stats.conn_count_iface, 1, "Per-interface connected event should be fired.");
	zassert_equal(stats.event_count_iface, 1,
		      "Only one per-interface connected event should be fired.");
	zassert_equal(stats.conn_iface, if_simp_a, "if_simp_a should be reported as connected.");

	/* A second ready iface does not change aggregate connectivity. */
	zassert_equal(net_if_up(if_simp_b), 0, "net_if_up should succeed for if_simp_b.");
	wait_for_events(TEST_EXPECT_L4_IF_CONNECTED, EVENT_WAIT_TIME);
	stats = get_reset_stats();
	zassert_equal(stats.event_count_gen, 0, "No aggregate event should be fired.");
	zassert_equal(stats.conn_count_iface, 1, "Per-interface connected event should be fired.");
	zassert_equal(stats.event_count_iface, 1,
		      "Only one per-interface connected event should be fired.");
	zassert_equal(stats.conn_iface, if_simp_b, "if_simp_b should be reported as connected.");

	/* Losing one of two ready ifaces does not change aggregate connectivity. */
	zassert_equal(net_if_down(if_simp_a), 0, "net_if_down should succeed for if_simp_a.");
	wait_for_events(TEST_EXPECT_L4_IF_DISCONNECTED, EVENT_WAIT_TIME);
	stats = get_reset_stats();
	zassert_equal(stats.event_count_gen, 0, "No aggregate event should be fired.");
	zassert_equal(stats.dconn_count_iface, 1,
		      "Per-interface disconnected event should be fired.");
	zassert_equal(stats.event_count_iface, 1,
		      "Only one per-interface disconnected event should be fired.");
	zassert_equal(stats.dconn_iface, if_simp_a,
		      "if_simp_a should be reported as disconnected.");

	/* Losing the final ready iface also removes aggregate connectivity. */
	zassert_equal(net_if_down(if_simp_b), 0, "net_if_down should succeed for if_simp_b.");
	wait_for_events(TEST_EXPECT_L4_DISCONNECTED | TEST_EXPECT_L4_IF_DISCONNECTED,
			EVENT_WAIT_TIME);
	stats = get_reset_stats();
	zassert_equal(stats.dconn_count_gen, 1, "Aggregate disconnected event should be fired.");
	zassert_equal(stats.dconn_count_iface, 1,
		      "Per-interface disconnected event should be fired.");
	zassert_equal(stats.event_count_iface, 1,
		      "Only one per-interface disconnected event should be fired.");
	zassert_equal(stats.dconn_iface, if_simp_b,
		      "if_simp_b should be reported as disconnected.");
}

/* Make sure all readiness transitions of a pair of connectivity-enabled ifaces results in all
 * expected events.
 */
ZTEST(conn_mgr_monitor, test_cycle_ready_CC)
{
	cycle_ready_ifaces(if_conn_a, if_conn_b);
}

/* Make sure half of all readiness transitions of a connectivity-enabled iface and a simple
 * iface results in all expected events.
 */
ZTEST(conn_mgr_monitor, test_cycle_ready_CNC)
{
	cycle_ready_ifaces(if_conn_a, if_simp_a);
}

/* Make sure the other half of all readiness transitions of a connectivity-enabled iface and a
 * simple iface results in all expected events.
 */
ZTEST(conn_mgr_monitor, test_cycle_ready_NCC)
{
	cycle_ready_ifaces(if_simp_a, if_conn_a);
}

/* Make sure all readiness transitions of a pair of simple ifaces results in all expected events.
 */
ZTEST(conn_mgr_monitor, test_cycle_ready_NCNC)
{
	cycle_ready_ifaces(if_simp_a, if_simp_b);
}

/* Make sure that a simple iface can be successfully ignored without interfering with the events
 * fired by another simple iface
 */
ZTEST(conn_mgr_monitor, test_cycle_ready_NCINC)
{
	cycle_ignored_iface(if_simp_a, if_simp_b);
}

/* Make sure that a connectivity-enabled iface can be successfully ignored without interfering
 * with the events fired by another connectivity-enabled iface
 */
ZTEST(conn_mgr_monitor, test_cycle_ready_CIC)
{
	cycle_ignored_iface(if_conn_a, if_conn_b);
}

/* Make sure that a connectivity-enabled iface can be successfully ignored without interfering
 * with the events fired by a simple iface
 */
ZTEST(conn_mgr_monitor, test_cycle_ready_CINC)
{
	cycle_ignored_iface(if_conn_a, if_simp_a);
}

/* Make sure that a simple iface can be successfully ignored without interfering
 * with the events fired by a connectivity-enabled iface
 */
ZTEST(conn_mgr_monitor, test_cycle_ready_NCIC)
{
	cycle_ignored_iface(if_simp_a, if_conn_a);
}

/* Make sure that DAD readiness is actually verified by conn_mgr_monitor */
ZTEST(conn_mgr_monitor, test_DAD)
{
	struct test_stats stats;

	/* This test specifically requires DAD to function */
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_IPV6_DAD);

	/* Take iface up */
	zassert_equal(net_if_up(if_simp_a), 0, "net_if_up should succeed.");

	/* Add IPv6 */
	net_if_ipv6_addr_add(if_simp_a, &test_ipv6_a, NET_ADDR_MANUAL, 0);

	/* After a delay too short for DAD, ensure no events */
	k_sleep(EVENT_WAIT_TIME_SHORT);
	stats = get_reset_stats();
	zassert_equal(stats.event_count_gen, 0,
		"No events should be fired before DAD success.");

	/* After a delay long enough for DAD, ensure connectivity acquired */
	wait_for_events(TEST_EXPECT_L4_CONNECTED, EVENT_WAIT_TIME);
	stats = get_reset_stats();
	zassert_equal(stats.conn_count_gen, 1,
			"NET_EVENT_L4_CONNECTED should be fired after DAD success.");
}

/* Holds the delivery of a DAD success on if_simp_a once armed, see
 * test_DAD_while_iface_locked. Its name sorts it ahead of the conn_mgr IPv6 handler.
 */
static K_SEM_DEFINE(dad_hold_entered, 0, 1);
static K_SEM_DEFINE(dad_hold_release, 0, 1);
static atomic_t dad_hold_armed;

static void a_dad_hold_handler(uint64_t mgmt_event, struct net_if *iface, void *info,
			       size_t info_length, void *user_data)
{
	ARG_UNUSED(mgmt_event);
	ARG_UNUSED(info);
	ARG_UNUSED(info_length);
	ARG_UNUSED(user_data);

	if (iface != if_simp_a || !atomic_cas(&dad_hold_armed, 1, 0)) {
		return;
	}

	k_sem_give(&dad_hold_entered);
	(void)k_sem_take(&dad_hold_release, K_SECONDS(2));
}

NET_MGMT_REGISTER_EVENT_HANDLER(a_dad_hold, NET_EVENT_IPV6_DAD_SUCCEED, a_dad_hold_handler, NULL);

static K_THREAD_STACK_DEFINE(addr_add_stack, 2048);
static struct k_thread addr_add_thread;

static void addr_add_fn(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	(void)net_if_ipv6_addr_add(p1, &test_ipv6_b, NET_ADDR_MANUAL, 0);
}

static bool iface_lock_held(struct net_if *iface)
{
	if (k_mutex_lock(&iface->lock, K_NO_WAIT) == 0) {
		k_mutex_unlock(&iface->lock);
		return false;
	}

	return true;
}

/* With direct event delivery, a DAD success is raised without the iface lock and its handlers
 * run with the net_mgmt callback lock held. An address added meanwhile holds the iface lock while
 * it waits for that lock to raise its own event, so the conn_mgr handler must not take the iface
 * lock.
 */
ZTEST(conn_mgr_monitor, test_DAD_while_iface_locked)
{
	struct test_stats stats;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_IPV6_DAD);
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_MGMT_EVENT_DIRECT);

	zassert_equal(net_if_up(if_simp_a), 0, "net_if_up should succeed.");

	/* Let DAD of the link-local address finish before arming the hold */
	k_sleep(DAD_WAIT_TIME);
	k_sem_reset(&dad_hold_entered);
	atomic_set(&dad_hold_armed, 1);

	zassert_not_null(net_if_ipv6_addr_add(if_simp_a, &test_ipv6_a, NET_ADDR_MANUAL, 0),
			 "IPv6 address should be added.");
	zassert_ok(k_sem_take(&dad_hold_entered, K_SECONDS(1)), "DAD should succeed.");

	k_thread_create(&addr_add_thread, addr_add_stack, K_THREAD_STACK_SIZEOF(addr_add_stack),
			addr_add_fn, if_simp_a, NULL, NULL,
			k_thread_priority_get(k_current_get()), 0, K_NO_WAIT);

	/* The second address add now holds the iface lock */
	zassert_true(WAIT_FOR(iface_lock_held(if_simp_a), USEC_PER_SEC, k_msleep(1)),
		     "Second address add should hold the iface lock.");
	k_sem_give(&dad_hold_release);

	zassert_ok(k_thread_join(&addr_add_thread, K_SECONDS(1)),
		   "Second address add should not block.");

	wait_for_events(TEST_EXPECT_L4_CONNECTED, EVENT_WAIT_TIME);
	stats = get_reset_stats();
	zexpect_equal(stats.conn_count_gen, 1,
		      "NET_EVENT_L4_CONNECTED should be fired after DAD success.");
}

/* Test whether ignoring and un-ignoring a ready iface fires the appropriate events */
ZTEST(conn_mgr_monitor, test_ignore_while_ready)
{
	struct test_stats stats;

	/* Ignore iface */
	conn_mgr_ignore_iface(if_simp_a);

	/* Add IP and take iface up */
	net_if_ipv4_addr_add(if_simp_a, &test_ipv4_a, NET_ADDR_MANUAL, 0);
	net_if_ipv6_addr_add(if_simp_a, &test_ipv6_a, NET_ADDR_MANUAL, 0);
	zassert_equal(net_if_up(if_simp_a), 0, "net_if_up should succeed for if_simp_a.");

	/* Ensure no events */
	k_sleep(DAD_WAIT_TIME);
	stats = get_reset_stats();
	zassert_equal(stats.event_count_gen, 0,
		"No events should be fired if connecting iface is ignored.");
	zassert_equal(stats.event_count_ipv4, 0,
		"No events should be fired if connecting iface is ignored.");
	zassert_equal(stats.event_count_ipv6, 0,
		"No events should be fired if connecting iface is ignored.");

	/* Watch iface */
	conn_mgr_watch_iface(if_simp_a);

	/* Ensure connectivity gained */
	wait_for_events(TEST_EXPECT_L4_CONNECTED |
			TEST_EXPECT_L4_IPV4_CONNECTED |
			TEST_EXPECT_L4_IPV6_CONNECTED,
			EVENT_WAIT_TIME);
	stats = get_reset_stats();
	zassert_equal(stats.conn_count_gen, 1,
		"NET_EVENT_L4_CONNECTED should be fired when online iface is watched.");
	zassert_equal(stats.event_count_gen, 1,
		"Only NET_EVENT_L4_CONNECTED should be fired.");
	zassert_equal(stats.conn_count_ipv4, 1,
		"NET_EVENT_L4_IPV4_CONNECTED should be fired when online iface is watched.");
	zassert_equal(stats.event_count_ipv4, 1,
		"Only NET_EVENT_L4_IPV4_CONNECTED should be fired.");
	zassert_equal(stats.conn_count_ipv6, 1,
		"NET_EVENT_L4_IPV6_CONNECTED should be fired when online iface is watched.");
	zassert_equal(stats.event_count_ipv6, 1,
		"Only NET_EVENT_L4_IPV6_CONNECTED should be fired.");
	zassert_equal(stats.conn_iface_gen, if_simp_a, "if_simp_a should be blamed");
	zassert_equal(stats.conn_iface_ipv4, if_simp_a, "if_simp_a should be blamed");
	zassert_equal(stats.conn_iface_ipv6, if_simp_a, "if_simp_a should be blamed");


	/* Ignore iface */
	conn_mgr_ignore_iface(if_simp_a);

	/* Ensure connectivity lost */
	wait_for_events(TEST_EXPECT_L4_DISCONNECTED |
			TEST_EXPECT_L4_IPV4_DISCONNECTED |
			TEST_EXPECT_L4_IPV6_DISCONNECTED,
			EVENT_WAIT_TIME);
	stats = get_reset_stats();
	zassert_equal(stats.dconn_count_gen, 1,
		"NET_EVENT_L4_DISCONNECTED should be fired when online iface is ignored.");
	zassert_equal(stats.event_count_gen, 1,
		"Only NET_EVENT_L4_DISCONNECTED should be fired.");
	zassert_equal(stats.dconn_count_ipv4, 1,
		"NET_EVENT_L4_IPV4_DISCONNECTED should be fired when online iface is ignored.");
	zassert_equal(stats.event_count_ipv4, 1,
		"Only NET_EVENT_L4_IPV4_DISCONNECTED should be fired.");
	zassert_equal(stats.dconn_count_ipv6, 1,
		"NET_EVENT_L4_IPV6_DISCONNECTED should be fired when online iface is ignored.");
	zassert_equal(stats.event_count_ipv6, 1,
		"Only NET_EVENT_L4_IPV6_DISCONNECTED should be fired.");
	zassert_equal(stats.dconn_iface_gen, if_simp_a, "if_simp_a should be blamed");
	zassert_equal(stats.dconn_iface_ipv4, if_simp_a, "if_simp_a should be blamed");
	zassert_equal(stats.dconn_iface_ipv6, if_simp_a, "if_simp_a should be blamed");

	/* Take iface down*/
	zassert_equal(net_if_down(if_simp_a), 0, "net_if_down should succeed for if_simp_a.");

	/* Ensure no events */
	k_sleep(EVENT_WAIT_TIME_SHORT);
	stats = get_reset_stats();
	zassert_equal(stats.event_count_gen, 0,
		"No events should be fired if disconnecting iface is ignored.");
	zassert_equal(stats.event_count_ipv4, 0,
		"No events should be fired if disconnecting iface is ignored.");
	zassert_equal(stats.event_count_ipv6, 0,
		"No events should be fired if disconnecting iface is ignored.");
}

/* Get the first iface the connection manager cannot monitor */
static struct net_if *get_untracked_iface(void)
{
	struct net_if *iface = net_if_get_by_index(CONN_MGR_IFACE_MAX + 1);

	zassert_not_null(iface, "Test needs more ifaces than CONN_MGR_IFACE_MAX");
	zassert_true(iface != if_simp_a && iface != if_simp_b && iface != if_conn_a &&
		     iface != if_conn_b && iface != if_dummy_eth,
		     "Untracked iface must not be one used by other tests");

	return iface;
}

/* Ifaces beyond CONN_MGR_IFACE_MAX have no state */
ZTEST(conn_mgr_monitor, test_untracked_iface_state)
{
	zexpect_not_equal(conn_mgr_if_state(if_simp_a), CONN_MGR_IF_STATE_INVALID,
			  "if_simp_a should have a state.");
	zexpect_equal(conn_mgr_if_state(get_untracked_iface()), CONN_MGR_IF_STATE_INVALID,
		      "Untracked iface should have no state.");
	zexpect_equal(conn_mgr_if_state(NULL), CONN_MGR_IF_STATE_INVALID,
		      "Unknown iface should have no state.");
}

/* Changes to an iface beyond CONN_MGR_IFACE_MAX are ignored and affect no other iface */
ZTEST(conn_mgr_monitor, test_untracked_iface_changes)
{
	struct net_if *iface = get_untracked_iface();
	uint16_t state = conn_mgr_if_state(if_simp_a);
	struct test_stats stats;

	conn_mgr_ignore_iface(iface);
	zexpect_false(conn_mgr_is_iface_ignored(iface), "Untracked iface cannot be ignored.");
	conn_mgr_watch_iface(iface);
	zexpect_false(conn_mgr_is_iface_ignored(iface), "Untracked iface cannot be ignored.");

	zassert_not_null(net_if_ipv4_addr_add(iface, &test_ipv4_a, NET_ADDR_MANUAL, 0),
			 "IPv4 address should be added to the untracked iface.");
	zassert_equal(net_if_up(iface), 0, "net_if_up should succeed for the untracked iface.");
	k_sleep(EVENT_WAIT_TIME);
	zassert_equal(net_if_down(iface), 0,
		      "net_if_down should succeed for the untracked iface.");
	zassert_true(net_if_ipv4_addr_rm(iface, &test_ipv4_a),
		     "IPv4 address should be removed from the untracked iface.");
	k_sleep(EVENT_WAIT_TIME);

	stats = get_reset_stats();
	zexpect_equal(stats.event_count_gen, 0, "No events should be fired for untracked iface.");
	zexpect_equal(stats.event_count_iface, 0,
		      "No events should be fired for untracked iface.");
	zexpect_equal(stats.event_count_ipv4, 0,
		      "No IPv4 events should be fired for untracked iface.");
	zexpect_equal(conn_mgr_if_state(if_simp_a), state, "if_simp_a should not be affected.");
	zexpect_equal(conn_mgr_if_state(iface), CONN_MGR_IF_STATE_INVALID,
		      "Untracked iface should have no state.");
}

/* Test L2 and iface ignore API */
ZTEST(conn_mgr_monitor, test_ignores)
{
	/* Ignore if_simp_a, ensuring if_simp_b is unaffected */
	conn_mgr_ignore_iface(if_simp_a);
	zassert_true(conn_mgr_is_iface_ignored(if_simp_a),
			"if_simp_a should be ignored.");
	zassert_false(conn_mgr_is_iface_ignored(if_simp_b),
			"if_simp_b should not be affected.");

	/* Ignore if_simp_b, ensuring if_simp_a is unaffected */
	conn_mgr_ignore_iface(if_simp_b);
	zassert_true(conn_mgr_is_iface_ignored(if_simp_b),
			"if_simp_b should be ignored.");
	zassert_true(conn_mgr_is_iface_ignored(if_simp_a),
			"if_simp_a should not be affected.");

	/* Watch if_simp_a, ensuring if_simp_b is unaffected */
	conn_mgr_watch_iface(if_simp_a);
	zassert_false(conn_mgr_is_iface_ignored(if_simp_a),
			"if_simp_a should be watched.");
	zassert_true(conn_mgr_is_iface_ignored(if_simp_b),
			"if_simp_b should not be affected.");

	/* Watch if_simp_b, ensuring if_simp_a is unaffected */
	conn_mgr_watch_iface(if_simp_b);
	zassert_false(conn_mgr_is_iface_ignored(if_simp_b),
			"if_simp_b should be watched.");
	zassert_false(conn_mgr_is_iface_ignored(if_simp_a),
			"if_simp_a should not be affected.");

	/* Ignore the entire DUMMY_L2, ensuring all ifaces except if_dummy_eth are affected */
	conn_mgr_ignore_l2(&NET_L2_GET_NAME(DUMMY));
	zassert_true(conn_mgr_is_iface_ignored(if_simp_a),
		"All DUMMY_L2 ifaces should be ignored.");
	zassert_true(conn_mgr_is_iface_ignored(if_simp_b),
		"All DUMMY_L2 ifaces should be ignored.");
	zassert_true(conn_mgr_is_iface_ignored(if_conn_a),
		"All DUMMY_L2 ifaces should be ignored.");
	zassert_true(conn_mgr_is_iface_ignored(if_conn_b),
		"All DUMMY_L2 ifaces should be ignored.");
	zassert_false(conn_mgr_is_iface_ignored(if_dummy_eth),
		"if_dummy_eth should not be affected.");

	/* Watch the entire DUMMY_L2, ensuring all ifaces except if_dummy_eth are affected */
	conn_mgr_watch_l2(&NET_L2_GET_NAME(DUMMY));
	zassert_false(conn_mgr_is_iface_ignored(if_simp_a),
		"All DUMMY_L2 ifaces should be watched.");
	zassert_false(conn_mgr_is_iface_ignored(if_simp_b),
		"All DUMMY_L2 ifaces should be watched.");
	zassert_false(conn_mgr_is_iface_ignored(if_conn_a),
		"All DUMMY_L2 ifaces should be watched.");
	zassert_false(conn_mgr_is_iface_ignored(if_conn_b),
		"All DUMMY_L2 ifaces should be watched.");
	zassert_false(conn_mgr_is_iface_ignored(if_dummy_eth),
		"if_dummy_eth should not be affected.");
}

/* Make sure all state transitions of a single connectivity-enabled iface result in all expected
 * events. Perform IPv4 changes before IPv6 changes.
 */
ZTEST(conn_mgr_monitor, test_cycle_states_connected_ipv46)
{
	cycle_iface_states(if_conn_a, IPV4_FIRST);
}

/* Make sure all state transitions of a single connectivity-enabled iface result in all expected
 * events. Perform IPv6 changes before IPv4 changes.
 */
ZTEST(conn_mgr_monitor, test_cycle_states_connected_ipv64)
{
	cycle_iface_states(if_conn_a, IPV6_FIRST);
}

/* Make sure all state transitions of a single simple iface result in all expected events.
 * Perform IPv4 changes before IPv6 changes.
 */
ZTEST(conn_mgr_monitor, test_cycle_states_simple_ipv46)
{
	cycle_iface_states(if_simp_a, IPV4_FIRST);
}

/* Make sure all state transitions of a single simple iface result in all expected events.
 * Perform IPv6 changes before IPv4 changes.
 */
ZTEST(conn_mgr_monitor, test_cycle_states_simple_ipv64)
{
	cycle_iface_states(if_simp_a, IPV6_FIRST);
}

/* Polling reports the current state, and an unknown flag is rejected */
ZTEST(conn_mgr_monitor, test_wait_ready_poll)
{
	uint32_t last_seen = 0U;

	zassert_equal(conn_mgr_get_readiness(), 0U, "No flag should be set.");
	zassert_equal(conn_mgr_wait_ready(BIT(4), NULL, K_NO_WAIT), -EINVAL,
		      "An unknown flag should be rejected.");
	zassert_equal(conn_mgr_wait_ready(0U, NULL, K_NO_WAIT), -EINVAL,
		      "An empty mask should be rejected.");
	zassert_equal(conn_mgr_wait_ready(CONN_MGR_READY_IP_ANY, NULL, K_NO_WAIT), -EAGAIN,
		      "Network should not be ready.");
	zassert_equal(conn_mgr_wait_ready(CONN_MGR_READY_IP_ANY, NULL, EVENT_WAIT_TIME_SHORT),
		      -EAGAIN, "Network should not become ready.");

	net_if_ipv4_addr_add(if_simp_a, &test_ipv4_a, NET_ADDR_MANUAL, 0);
	zassert_equal(net_if_up(if_simp_a), 0, "net_if_up should succeed for if_simp_a.");
	zassert_ok(conn_mgr_wait_ready(CONN_MGR_READY_IPV4, NULL, EVENT_WAIT_TIME),
		   "IPv4 should become ready.");

	zassert_equal(conn_mgr_get_readiness(), CONN_MGR_READY_IPV4 | CONN_MGR_READY_IP_ANY,
		      "Only IPv4 should be ready.");
	zassert_ok(conn_mgr_wait_ready(CONN_MGR_READY_IPV4, &last_seen, K_NO_WAIT),
		   "A first wait should return once the mask is met.");
	zassert_ok(conn_mgr_wait_ready(CONN_MGR_READY_IP_ANY, NULL, K_NO_WAIT),
		   "One IP family should be enough for any.");
	zassert_equal(conn_mgr_wait_ready(CONN_MGR_READY_IPV4 | CONN_MGR_READY_IPV6, NULL,
					  K_NO_WAIT),
		      -EAGAIN, "Both IP families should be required.");
	zassert_equal(conn_mgr_wait_ready(CONN_MGR_READY_IPV6, NULL, K_NO_WAIT), -EAGAIN,
		      "IPv6 should not be ready.");
	zassert_equal(conn_mgr_wait_ready(CONN_MGR_READY_IPV4 | CONN_MGR_READY_DNS, NULL,
					  K_NO_WAIT),
		      -EAGAIN, "Name resolution should not be ready.");
}

static void wait_ready_up_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	/* Checked by the waiter, which fails if the iface does not come up */
	(void)net_if_up(if_simp_a);
}

/* Waiting blocks until the network becomes ready */
ZTEST(conn_mgr_monitor, test_wait_ready_blocks)
{
	static K_WORK_DELAYABLE_DEFINE(up_work, wait_ready_up_handler);
	const int64_t delay_ms = 100;
	uint32_t last_seen = 0U;
	int64_t start;

	net_if_ipv4_addr_add(if_simp_a, &test_ipv4_a, NET_ADDR_MANUAL, 0);
	zassert_equal(conn_mgr_wait_ready(CONN_MGR_READY_IPV4, &last_seen, EVENT_WAIT_TIME_SHORT),
		      -EAGAIN, "IPv4 should not be ready yet.");

	start = k_uptime_get();
	zassert_true(k_work_schedule(&up_work, K_MSEC(delay_ms)) >= 0,
		     "Failed to schedule iface up.");

	zassert_ok(conn_mgr_wait_ready(CONN_MGR_READY_IPV4, &last_seen, K_SECONDS(10)),
		   "IPv4 should become ready.");
	zassert_true(k_uptime_get() - start >= delay_ms, "Wait should have blocked.");
	zassert_true(k_uptime_get() - start < 1000, "Wait should end once IPv4 is ready.");
}

static int wait_in_event_ret;
static int poll_in_event_ret;

static void wait_ready_event_handler(struct net_mgmt_event_callback *cb, uint64_t event,
				     struct net_if *iface)
{
	ARG_UNUSED(cb);
	ARG_UNUSED(event);
	ARG_UNUSED(iface);

	wait_in_event_ret = conn_mgr_wait_ready(CONN_MGR_READY_IPV4, NULL, K_MSEC(1));
	poll_in_event_ret = conn_mgr_wait_ready(CONN_MGR_READY_IPV4, NULL, K_NO_WAIT);
}

/* Waiting in net_mgmt event context is rejected, polling is allowed */
ZTEST(conn_mgr_monitor, test_wait_ready_event_context)
{
	static struct net_mgmt_event_callback cb;

	wait_in_event_ret = 1;
	poll_in_event_ret = 1;
	net_mgmt_init_event_callback(&cb, wait_ready_event_handler, NET_EVENT_L4_IPV4_CONNECTED);
	net_mgmt_add_event_callback(&cb);

	net_if_ipv4_addr_add(if_simp_a, &test_ipv4_a, NET_ADDR_MANUAL, 0);
	zassert_equal(net_if_up(if_simp_a), 0, "net_if_up should succeed for if_simp_a.");
	wait_for_events(TEST_EXPECT_L4_IPV4_CONNECTED, EVENT_WAIT_TIME);
	net_mgmt_del_event_callback(&cb);

	zassert_equal(wait_in_event_ret, -EDEADLK, "Waiting in event context should fail.");
	zassert_ok(poll_in_event_ret, "Polling in event context should succeed.");
}

#define RETRY_DELAY_MS 200

/* Waits with a retry delay, true if the wait ended early on a gain */
static bool wait_ends_early(uint32_t mask, uint32_t *last_seen)
{
	int64_t start = k_uptime_get();

	zassert_ok(conn_mgr_wait_ready(mask, last_seen, K_MSEC(RETRY_DELAY_MS)),
		   "The mask should be met.");

	return k_uptime_get() - start < RETRY_DELAY_MS;
}

/* A retry wait ends early only once a requested flag became ready again */
ZTEST(conn_mgr_monitor, test_wait_ready_change)
{
	uint32_t last_seen = 0U;
	uint32_t any_seen;
	uint32_t prev;

	net_if_ipv4_addr_add(if_simp_a, &test_ipv4_a, NET_ADDR_MANUAL, 0);
	zassert_equal(net_if_up(if_simp_a), 0, "net_if_up should succeed for if_simp_a.");
	zassert_ok(conn_mgr_wait_ready(CONN_MGR_READY_IPV4, &last_seen, EVENT_WAIT_TIME),
		   "IPv4 should become ready.");
	any_seen = last_seen;

	prev = last_seen;
	zassert_false(wait_ends_early(CONN_MGR_READY_IPV4, &last_seen),
		      "Nothing became ready since last_seen.");
	zassert_equal(last_seen, prev, "last_seen should not change without a gain.");

	/* Another family becoming ready is not a gain of IPv4, but one of any family */
	net_if_ipv6_addr_add(if_simp_a, &test_ipv6_a, NET_ADDR_MANUAL, 0);
	zassert_ok(conn_mgr_wait_ready(CONN_MGR_READY_IPV6, NULL, DAD_WAIT_TIME),
		   "IPv6 should become ready.");
	zassert_true(wait_ends_early(CONN_MGR_READY_IP_ANY, &any_seen),
		     "IPv6 becoming ready should be a gain of any family.");
	zassert_false(wait_ends_early(CONN_MGR_READY_IPV4, &last_seen),
		      "IPv6 becoming ready should not end an IPv4 wait early.");

	/* Another iface becoming ready for an already ready family is a gain */
	net_if_ipv4_addr_add(if_simp_b, &test_ipv4_b, NET_ADDR_MANUAL, 0);
	zassert_equal(net_if_up(if_simp_b), 0, "net_if_up should succeed for if_simp_b.");
	zassert_true(wait_ends_early(CONN_MGR_READY_IPV4, &last_seen),
		     "A second IPv4 iface should end the wait early.");
	zassert_false(wait_ends_early(CONN_MGR_READY_IPV4, &last_seen),
		      "last_seen should be updated on return.");

	/* Losing and regaining IPv4 after the last wait is a gain */
	zassert_equal(net_if_down(if_simp_b), 0, "net_if_down should succeed for if_simp_b.");
	zassert_equal(net_if_down(if_simp_a), 0, "net_if_down should succeed for if_simp_a.");
	wait_for_events(TEST_EXPECT_L4_DISCONNECTED, EVENT_WAIT_TIME);
	zassert_equal(conn_mgr_wait_ready(CONN_MGR_READY_IPV4, &last_seen, EVENT_WAIT_TIME_SHORT),
		      -EAGAIN, "Losing IPv4 should not satisfy the wait.");
	zassert_equal(net_if_up(if_simp_a), 0, "net_if_up should succeed for if_simp_a.");
	zassert_true(wait_ends_early(CONN_MGR_READY_IPV4, &last_seen),
		     "Regaining IPv4 should end the wait early.");
}

/* The ai_family is restricted only when a single IP family is ready */
ZTEST(conn_mgr_monitor, test_get_ready_addr_family)
{
	zassert_equal(conn_mgr_get_ready_addr_family(), NET_AF_UNSPEC,
		      "No family ready should give NET_AF_UNSPEC.");

	net_if_ipv4_addr_add(if_simp_a, &test_ipv4_a, NET_ADDR_MANUAL, 0);
	zassert_equal(net_if_up(if_simp_a), 0, "net_if_up should succeed for if_simp_a.");
	zassert_ok(conn_mgr_wait_ready(CONN_MGR_READY_IPV4, NULL, EVENT_WAIT_TIME),
		   "IPv4 should become ready.");
	zassert_equal(conn_mgr_get_ready_addr_family(), NET_AF_INET,
		      "Only IPv4 ready should give NET_AF_INET.");

	net_if_ipv6_addr_add(if_simp_b, &test_ipv6_b, NET_ADDR_MANUAL, 0);
	zassert_equal(net_if_up(if_simp_b), 0, "net_if_up should succeed for if_simp_b.");
	zassert_ok(conn_mgr_wait_ready(CONN_MGR_READY_IPV6, NULL, EVENT_WAIT_TIME),
		   "IPv6 should become ready.");
	zassert_equal(conn_mgr_get_ready_addr_family(), NET_AF_UNSPEC,
		      "Both families ready should give NET_AF_UNSPEC.");

	zassert_equal(net_if_down(if_simp_a), 0, "net_if_down should succeed for if_simp_a.");
	wait_for_events(TEST_EXPECT_L4_IPV4_DISCONNECTED, EVENT_WAIT_TIME);
	zassert_equal(conn_mgr_get_ready_addr_family(), NET_AF_INET6,
		      "Only IPv6 ready should give NET_AF_INET6.");
}

/* L4 connectivity alone must not report name resolution as available */
ZTEST(conn_mgr_monitor, test_dns_not_ready_without_servers)
{
	struct test_stats stats;

	net_if_ipv4_addr_add(if_simp_a, &test_ipv4_a, NET_ADDR_MANUAL, 0);
	net_if_ipv6_addr_add(if_simp_a, &test_ipv6_a, NET_ADDR_MANUAL, 0);
	zassert_equal(net_if_up(if_simp_a), 0, "net_if_up should succeed for if_simp_a.");

	wait_for_events(TEST_EXPECT_L4_CONNECTED, DAD_WAIT_TIME);
	stats = get_reset_stats();
	zassert_equal(stats.conn_count_gen, 1, "NET_EVENT_L4_CONNECTED should be fired.");
	zassert_equal(stats.event_count_dns, 0,
		      "No name resolution events should be fired without DNS servers.");
	zassert_false(conn_mgr_dns_is_ready(), "Name resolution should not be available.");
}

#if defined(CONFIG_DNS_RESOLVER)
#define TEST_DNS_IPV4_SERVER "10.0.0.53"
#define TEST_DNS_IPV6_SERVER "[2001:db8:1::53]:53"

/* Name resolution follows DNS server configuration while the iface stays ready */
ZTEST(conn_mgr_monitor, test_dns_server_add_remove)
{
	struct test_stats stats;

	net_if_ipv4_addr_add(if_simp_a, &test_ipv4_a, NET_ADDR_MANUAL, 0);
	zassert_equal(net_if_up(if_simp_a), 0, "net_if_up should succeed for if_simp_a.");
	wait_for_events(TEST_EXPECT_L4_CONNECTED, EVENT_WAIT_TIME);
	stats = get_reset_stats();
	zassert_equal(stats.event_count_dns, 0, "No name resolution events expected yet.");

	/* Add an IPv4 DNS server */
	test_dns_set_server(TEST_DNS_IPV4_SERVER);
	wait_for_events(TEST_EXPECT_L4_DNS_READY, EVENT_WAIT_TIME);
	stats = get_reset_stats();
	zassert_equal(stats.conn_count_dns, 1, "NET_EVENT_L4_DNS_READY should be fired.");
	zassert_equal(stats.event_count_dns, 1, "Only NET_EVENT_L4_DNS_READY should be fired.");
	zassert_equal(stats.event_count_gen, 0, "L4 connectivity should not change.");
	zassert_true(conn_mgr_dns_is_ready(), "Name resolution should be available.");

	/* Remove all DNS servers */
	test_dns_set_server(NULL);
	wait_for_events(TEST_EXPECT_L4_DNS_LOST, EVENT_WAIT_TIME);
	stats = get_reset_stats();
	zassert_equal(stats.dconn_count_dns, 1, "NET_EVENT_L4_DNS_LOST should be fired.");
	zassert_equal(stats.event_count_dns, 1, "Only NET_EVENT_L4_DNS_LOST should be fired.");
	zassert_equal(stats.event_count_gen, 0, "L4 connectivity should not change.");
	zassert_false(conn_mgr_dns_is_ready(), "Name resolution should not be available.");
}

/* An IPv4 DNS server is useless on an IPv6-only iface, and vice versa */
ZTEST(conn_mgr_monitor, test_dns_family_mismatch)
{
	struct test_stats stats;

	test_dns_set_server(TEST_DNS_IPV4_SERVER);

	/* IPv6-only iface: L4 connected, but the IPv4 DNS server is unreachable */
	net_if_ipv6_addr_add(if_simp_a, &test_ipv6_a, NET_ADDR_MANUAL, 0);
	zassert_equal(net_if_up(if_simp_a), 0, "net_if_up should succeed for if_simp_a.");
	wait_for_events(TEST_EXPECT_L4_CONNECTED, DAD_WAIT_TIME);
	stats = get_reset_stats();
	zassert_equal(stats.conn_count_gen, 1, "NET_EVENT_L4_CONNECTED should be fired.");
	zassert_equal(stats.event_count_dns, 0,
		      "IPv4 DNS server must not make an IPv6-only iface DNS-ready.");

	/* Gaining IPv4 makes the server reachable */
	net_if_ipv4_addr_add(if_simp_a, &test_ipv4_a, NET_ADDR_MANUAL, 0);
	wait_for_events(TEST_EXPECT_L4_DNS_READY, EVENT_WAIT_TIME);
	stats = get_reset_stats();
	zassert_equal(stats.conn_count_dns, 1, "NET_EVENT_L4_DNS_READY should be fired.");
	zassert_equal(stats.event_count_dns, 1, "Only NET_EVENT_L4_DNS_READY should be fired.");

	/* Losing IPv4 makes it unreachable again, while L4 stays connected over IPv6 */
	net_if_ipv4_addr_rm(if_simp_a, &test_ipv4_a);
	wait_for_events(TEST_EXPECT_L4_DNS_LOST, EVENT_WAIT_TIME);
	stats = get_reset_stats();
	zassert_equal(stats.dconn_count_dns, 1, "NET_EVENT_L4_DNS_LOST should be fired.");
	zassert_equal(stats.event_count_dns, 1, "Only NET_EVENT_L4_DNS_LOST should be fired.");
	zassert_equal(stats.event_count_gen, 0, "L4 connectivity should not change.");

	/* An IPv6 DNS server is reachable over IPv6 */
	test_dns_set_server(TEST_DNS_IPV6_SERVER);
	wait_for_events(TEST_EXPECT_L4_DNS_READY, EVENT_WAIT_TIME);
	stats = get_reset_stats();
	zassert_equal(stats.conn_count_dns, 1, "NET_EVENT_L4_DNS_READY should be fired.");
	zassert_equal(stats.event_count_dns, 1, "Only NET_EVENT_L4_DNS_READY should be fired.");
}

/* Taking the only ready iface down loses both L4 connectivity and name resolution */
ZTEST(conn_mgr_monitor, test_dns_iface_down)
{
	struct test_stats stats;

	test_dns_set_server(TEST_DNS_IPV6_SERVER);

	net_if_ipv6_addr_add(if_simp_a, &test_ipv6_a, NET_ADDR_MANUAL, 0);
	zassert_equal(net_if_up(if_simp_a), 0, "net_if_up should succeed for if_simp_a.");
	wait_for_events(TEST_EXPECT_L4_CONNECTED | TEST_EXPECT_L4_DNS_READY, DAD_WAIT_TIME);
	stats = get_reset_stats();
	zassert_equal(stats.conn_count_gen, 1, "NET_EVENT_L4_CONNECTED should be fired.");
	zassert_equal(stats.conn_count_dns, 1, "NET_EVENT_L4_DNS_READY should be fired.");
	zassert_equal(net_if_down(if_simp_a), 0, "net_if_down should succeed for if_simp_a.");
	wait_for_events(TEST_EXPECT_L4_DISCONNECTED | TEST_EXPECT_L4_DNS_LOST, EVENT_WAIT_TIME);
	stats = get_reset_stats();
	zassert_equal(stats.dconn_count_gen, 1, "NET_EVENT_L4_DISCONNECTED should be fired.");
	zassert_equal(stats.dconn_count_dns, 1, "NET_EVENT_L4_DNS_LOST should be fired.");
	zassert_equal(stats.event_count_dns, 1, "Only NET_EVENT_L4_DNS_LOST should be fired.");
}

/* A DNS server bound to an iface only counts when that iface is ready */
ZTEST(conn_mgr_monitor, test_dns_bound_iface)
{
	struct test_stats stats;
	struct dns_resolve_context *ctx = dns_resolve_get_default();
	struct net_sockaddr_in6 server = {
		.sin6_family = NET_AF_INET6,
		.sin6_port = net_htons(53),
		.sin6_addr = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 1, 0, 0,
				   0, 0, 0, 0, 0, 0, 0, 0x53 } } },
	};
	const struct net_sockaddr *servers_sa[] = { (struct net_sockaddr *)&server, NULL };
	int interfaces[] = { net_if_get_by_iface(if_simp_b), 0 };

	zassert_ok(dns_resolve_reconfigure_with_interfaces(ctx, NULL, servers_sa, interfaces,
							   DNS_SOURCE_MANUAL),
		   "Failed to configure DNS servers");

	/* Ready iface is not the one the server is bound to */
	net_if_ipv6_addr_add(if_simp_a, &test_ipv6_a, NET_ADDR_MANUAL, 0);
	zassert_equal(net_if_up(if_simp_a), 0, "net_if_up should succeed for if_simp_a.");
	wait_for_events(TEST_EXPECT_L4_CONNECTED, DAD_WAIT_TIME);
	stats = get_reset_stats();
	zassert_equal(stats.event_count_dns, 0,
		      "DNS server bound to another iface must not count.");

	/* Bound iface becomes ready */
	net_if_ipv6_addr_add(if_simp_b, &test_ipv6_b, NET_ADDR_MANUAL, 0);
	zassert_equal(net_if_up(if_simp_b), 0, "net_if_up should succeed for if_simp_b.");
	wait_for_events(TEST_EXPECT_L4_DNS_READY, DAD_WAIT_TIME);
	stats = get_reset_stats();
	zassert_equal(stats.conn_count_dns, 1, "NET_EVENT_L4_DNS_READY should be fired.");
	/* Bound iface goes down, the other one remains ready */
	zassert_equal(net_if_down(if_simp_b), 0, "net_if_down should succeed for if_simp_b.");
	wait_for_events(TEST_EXPECT_L4_DNS_LOST, EVENT_WAIT_TIME);
	stats = get_reset_stats();
	zassert_equal(stats.dconn_count_dns, 1, "NET_EVENT_L4_DNS_LOST should be fired.");
	zassert_equal(stats.event_count_gen, 0, "L4 connectivity should not change.");
}

/* Resending status also reports name resolution state */
ZTEST(conn_mgr_monitor, test_dns_resend_status)
{
	struct test_stats stats;

	test_dns_set_server(TEST_DNS_IPV4_SERVER);
	net_if_ipv4_addr_add(if_simp_a, &test_ipv4_a, NET_ADDR_MANUAL, 0);
	zassert_equal(net_if_up(if_simp_a), 0, "net_if_up should succeed for if_simp_a.");
	wait_for_events(TEST_EXPECT_L4_CONNECTED | TEST_EXPECT_L4_DNS_READY, EVENT_WAIT_TIME);
	(void)get_reset_stats();

	conn_mgr_mon_resend_status();
	wait_for_events(TEST_EXPECT_L4_CONNECTED | TEST_EXPECT_L4_DNS_READY, EVENT_WAIT_TIME);
	stats = get_reset_stats();
	zassert_equal(stats.conn_count_dns, 1, "NET_EVENT_L4_DNS_READY should be resent.");
	zassert_equal(stats.event_count_dns, 1, "Only NET_EVENT_L4_DNS_READY should be resent.");
}

/* Waiting for name resolution follows DNS server configuration */
ZTEST(conn_mgr_monitor, test_wait_ready_dns)
{
	const uint32_t mask = CONN_MGR_READY_IPV4 | CONN_MGR_READY_DNS;
	uint32_t last_seen = 0U;

	net_if_ipv4_addr_add(if_simp_a, &test_ipv4_a, NET_ADDR_MANUAL, 0);
	zassert_equal(net_if_up(if_simp_a), 0, "net_if_up should succeed for if_simp_a.");
	zassert_ok(conn_mgr_wait_ready(CONN_MGR_READY_IPV4, NULL, EVENT_WAIT_TIME),
		   "IPv4 should become ready.");
	zassert_equal(conn_mgr_wait_ready(mask, NULL, K_NO_WAIT), -EAGAIN,
		      "Name resolution should not be ready without servers.");

	test_dns_set_server(TEST_DNS_IPV4_SERVER);
	zassert_ok(conn_mgr_wait_ready(mask, &last_seen, EVENT_WAIT_TIME),
		   "Name resolution should be ready.");
	zassert_equal(conn_mgr_get_readiness(), mask | CONN_MGR_READY_IP_ANY,
		      "IPv4 and DNS should be ready.");
	zassert_ok(conn_mgr_wait_ready(CONN_MGR_READY_DNS, NULL, K_NO_WAIT),
		   "DNS alone should not require an IP family flag.");

	/* Losing and regaining name resolution is a gain, with IPv4 unchanged */
	test_dns_set_server(NULL);
	wait_for_events(TEST_EXPECT_L4_DNS_LOST, EVENT_WAIT_TIME);
	zassert_equal(conn_mgr_wait_ready(mask, &last_seen, K_NO_WAIT), -EAGAIN,
		      "Name resolution should not be ready.");
	test_dns_set_server(TEST_DNS_IPV4_SERVER);
	zassert_true(wait_ends_early(mask, &last_seen),
		     "Regaining name resolution should end the wait early.");
}
#endif /* CONFIG_DNS_RESOLVER */

ZTEST_SUITE(conn_mgr_monitor, NULL, conn_mgr_setup, conn_mgr_before, NULL, NULL);

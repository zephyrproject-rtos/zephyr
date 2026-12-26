/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/ptp_clock.h>
#include <zephyr/kernel.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/net_event.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/shell/shell_dummy.h>
#include <zephyr/ztest.h>

#include "ipv6.h"
#include "stop_wraps.h"

#define SETTLE_MS 500U
#define STOP_MS (CONFIG_NET_SOCKET_MAX_SEND_WAIT + CONFIG_NET_SAMPLE_PACKET_INTERVAL + \
		 2 * MSEC_PER_SEC)

int txtime_main(void);

static int clock_get(const struct device *dev, struct net_ptp_time *tm)
{
	ARG_UNUSED(dev);

	tm->second = k_uptime_get() / MSEC_PER_SEC;
	tm->nanosecond = 0;

	return 0;
}

static DEVICE_API(ptp_clock, clock_api) = {
	.get = clock_get,
};

DEVICE_DEFINE(test_clock, "test_clock", NULL, NULL, NULL, NULL, POST_KERNEL,
	      CONFIG_APPLICATION_INIT_PRIORITY, &clock_api);

static uint8_t mac[] = { 0x00, 0x00, 0x5e, 0x00, 0x53, 0x01 };

static void iface_init(struct net_if *iface)
{
	(void)net_if_set_link_addr(iface, mac, sizeof(mac), NET_LINK_ETHERNET);
	ethernet_init(iface);
}

static enum ethernet_hw_caps get_capabilities(const struct device *dev, struct net_if *iface)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(iface);

	return ETHERNET_TXTIME;
}

static const struct device *get_ptp_clock(const struct device *dev, struct net_if *iface)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(iface);

	return DEVICE_GET(test_clock);
}

static int send(const struct device *dev, struct net_pkt *pkt)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(pkt);

	return 0;
}

static DEVICE_API(ethernet, eth_api) = {
	.iface_api.init = iface_init,
	.get_capabilities = get_capabilities,
	.get_ptp_clock = get_ptp_clock,
	.send = send,
};

ETH_NET_DEVICE_INIT(eth_test, "eth_test", NULL, NULL, NULL, NULL,
		    CONFIG_ETH_INIT_PRIORITY, &eth_api, NET_ETH_MTU);

static K_THREAD_STACK_DEFINE(sample_stack, 4096);
static struct k_thread sample_thread;

static void sample(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	(void)txtime_main();
}

/* The peer of the sample is a static neighbour, so that sending to it works */
static void add_addresses(struct net_if *iface)
{
	static uint8_t peer_mac[] = { 0x00, 0x00, 0x5e, 0x00, 0x53, 0x02 };
	struct net_linkaddr lladdr;
	struct net_in6_addr addr;

	zassert_ok(net_addr_pton(NET_AF_INET6, "2001:db8::1", &addr));
	zassert_not_null(net_if_ipv6_addr_add(iface, &addr, NET_ADDR_MANUAL, 0));

	zassert_ok(net_addr_pton(NET_AF_INET6, "2001:db8::2", &addr));
	zassert_ok(net_linkaddr_set(&lladdr, peer_mac, sizeof(peer_mac)));
	lladdr.type = NET_LINK_ETHERNET;
	zassert_not_null(net_ipv6_nbr_add(iface, &addr, &lladdr, false,
					  NET_IPV6_NBR_STATE_STATIC));
}

static const struct shell *start_sample(void)
{
	const struct shell *sh = shell_backend_dummy_get_ptr();

	stop_wraps_init();
	add_addresses(net_if_get_default());
	WAIT_FOR(shell_ready(sh), 1000000, k_msleep(10));

	(void)k_thread_create(&sample_thread, sample_stack,
			      K_THREAD_STACK_SIZEOF(sample_stack), sample,
			      NULL, NULL, NULL, CONFIG_MAIN_THREAD_PRIORITY, 0, K_NO_WAIT);
	k_msleep(SETTLE_MS);
	net_mgmt_event_notify(NET_EVENT_L4_CONNECTED, net_if_get_default());
	k_msleep(SETTLE_MS);

	return sh;
}

/* Quits the sample and returns how long it took to return */
static int64_t quit_sample(const struct shell *sh)
{
	int64_t start = k_uptime_get();
	int64_t elapsed;

	zassert_ok(shell_execute_cmd(sh, "sample quit"));
	zassert_ok(k_thread_join(&sample_thread, K_SECONDS(30)), "sample did not stop");
	elapsed = k_uptime_get() - start;
	k_msleep(SETTLE_MS);

	return elapsed;
}

static void check_stopped(void)
{
	zexpect_equal(stop_wraps_live_calls(), 0, "a socket call did not return");
	zexpect_equal(stop_wraps_bad_closes(), 0, "close() failed or socket closed twice");
	zexpect_equal(stop_wraps_live_closes(), 0, "socket closed under a live call");
	zexpect_equal(stop_wraps_open_sockets(), 0, "socket left open");
}

#if defined(CONFIG_NET_SAMPLE_PACKET_SOCKET)

ZTEST(txtime_stop, test_stop_packet_socket)
{
	const struct shell *sh;
	int64_t elapsed;

	/*
	 * Both threads park before their first call and never return from it.
	 * rx parks before it takes the socket lock, which a real receive from
	 * a packet socket holds while it waits.
	 */
	stop_wraps_park(STOP_SENDMSG, NULL);
	stop_wraps_park(STOP_RECV, NULL);
	sh = start_sample();
	zassert_not_null(stop_wraps_parked(STOP_SENDMSG));
	zassert_not_null(stop_wraps_parked(STOP_RECV));

	elapsed = quit_sample(sh);

	/* tx is aborted after its join times out, rx at once: shutdown() fails */
	zexpect_true(elapsed >= STOP_MS && elapsed < STOP_MS + MSEC_PER_SEC,
		     "stop took %lld ms", elapsed);
	check_stopped();
}

#else

ZTEST(txtime_stop, test_stop)
{
	const struct shell *sh = start_sample();
	int64_t elapsed;

	zassert_equal(stop_wraps_in_flight(STOP_RECV), 1);

	stop_wraps_hold(STOP_SENDMSG);
	k_msleep(SETTLE_MS);
	zassert_equal(stop_wraps_in_flight(STOP_SENDMSG), 1);

	elapsed = quit_sample(sh);

	zexpect_true(elapsed < STOP_MS, "a thread was not told to stop");
	zexpect_equal(stop_wraps_in_flight(STOP_RECV), 0, "recv() did not return");
	zexpect_equal(stop_wraps_in_flight(STOP_SENDMSG), 0, "send() did not return");
	check_stopped();
}

#endif

ZTEST_SUITE(txtime_stop, NULL, NULL, NULL, NULL, NULL);

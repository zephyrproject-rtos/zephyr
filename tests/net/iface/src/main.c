/* main.c - Application main entry point */

/*
 * Copyright (c) 2016 Intel Corporation
 * Copyright (c) 2023 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define NET_LOG_LEVEL CONFIG_NET_IF_LOG_LEVEL

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(net_test, NET_LOG_LEVEL);

#include <zephyr/types.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <errno.h>
#include <zephyr/sys/printk.h>
#include <zephyr/linker/sections.h>
#include <zephyr/random/random.h>

#include <zephyr/ztest.h>

#include <zephyr/net/ethernet.h>
#include <zephyr/net/dummy.h>
#include <zephyr/net_buf.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/net_stats.h>

#define NET_LOG_ENABLED 1
#include "net_private.h"

#if defined(CONFIG_NET_IF_LOG_LEVEL_DBG)
#define DBG(fmt, ...) printk(fmt, ##__VA_ARGS__)
#else
#define DBG(fmt, ...)
#endif

/* Interface 1 addresses */
static struct net_in6_addr my_addr1 = { { { 0x20, 0x01, 0x0d, 0xb8, 1, 0, 0, 0,
					0, 0, 0, 0, 0, 0, 0, 0x1 } } };
static ZTEST_BMEM struct net_in_addr my_ipv4_addr1 = { { { 192, 0, 2, 1 } } };

/* Interface 2 addresses */
static struct net_in6_addr my_addr2 = { { { 0x20, 0x01, 0x0d, 0xb8, 2, 0, 0, 0,
					0, 0, 0, 0, 0, 0, 0, 0x1 } } };

/* Interface 3 addresses */
static struct net_in6_addr my_addr3 = { { { 0x20, 0x01, 0x0d, 0xb8, 3, 0, 0, 0,
					0, 0, 0, 0, 0, 0, 0, 0x1 } } };

/* Extra address is assigned to ll_addr */
static struct net_in6_addr ll_addr = { { { 0xfe, 0x80, 0x43, 0xb8, 0, 0, 0, 0,
				       0, 0, 0, 0xf2, 0xaa, 0x29, 0x02,
				       0x04 } } };

/* Short lived address used by the lifetime timeout lock ordering test */
static struct net_in6_addr lifetime_addr = { { { 0x20, 0x01, 0x0d, 0xb8, 4, 0, 0, 0,
					0, 0, 0, 0, 0, 0, 0, 0x1 } } };

static struct net_in_addr inaddr_mcast = { { { 224, 0, 0, 1 } } };
static struct net_in6_addr in6addr_mcast;

static struct net_if *iface1;
static struct net_if *iface2;
static struct net_if *iface3;
static struct net_if *iface4;
static struct net_if *eth_iface;

static bool test_failed;
static bool test_started;
static struct k_sem wait_data;
static bool device_ok;

#define WAIT_TIME 250

struct net_if_test {
	uint8_t idx;
	uint8_t mac_addr[sizeof(struct net_eth_addr)];
	struct net_linkaddr ll_addr;
};

static void test_create_mac(uint8_t *mac_buf)
{
	if (mac_buf[2] == 0x00) {
		/* 00-00-5E-00-53-xx Documentation RFC 7042 */
		mac_buf[0] = 0x00;
		mac_buf[1] = 0x00;
		mac_buf[2] = 0x5E;
		mac_buf[3] = 0x00;
		mac_buf[4] = 0x53;
		mac_buf[5] = sys_rand8_get();
	}
}

static uint8_t *net_iface_get_mac(const struct device *dev)
{
	struct net_if_test *data = dev->data;

	test_create_mac(data->mac_addr);
	memcpy(data->ll_addr.addr, data->mac_addr, sizeof(data->mac_addr));
	data->ll_addr.len = 6U;

	return data->mac_addr;
}

static void net_iface_init(struct net_if *iface)
{
	uint8_t *mac = net_iface_get_mac(net_if_get_device(iface));

	net_if_set_link_addr(iface, mac, sizeof(struct net_eth_addr),
			     NET_LINK_ETHERNET);
}

static int dev_init(const struct device *dev)
{
	if (device_ok == false) {
		return -EAGAIN;
	}

	return 0;
}

static int sender_iface(const struct device *dev, struct net_pkt *pkt)
{
	if (!pkt->buffer) {
		DBG("No data to send!\n");
		return -ENODATA;
	}

	if (test_started) {
		struct net_if_test *data = dev->data;

		DBG("Sending at iface %d %p\n",
		    net_if_get_by_iface(net_pkt_iface(pkt)),
		    net_pkt_iface(pkt));

		if (net_if_get_by_iface(net_pkt_iface(pkt)) != data->idx) {
			DBG("Invalid interface %d index, expecting %d\n",
			    data->idx, net_if_get_by_iface(net_pkt_iface(pkt)));
			test_failed = true;
		}
	}

	k_sem_give(&wait_data);

	return 0;
}

struct net_if_test net_iface1_data;
struct net_if_test net_iface2_data;
struct net_if_test net_iface3_data;

static DEVICE_API(dummy, net_iface_api) = {
	.iface_api.init = net_iface_init,
	.send = sender_iface,
};

#define _ETH_L2_LAYER DUMMY_L2
#define _ETH_L2_CTX_TYPE NET_L2_GET_CTX_TYPE(DUMMY_L2)

NET_DEVICE_INIT_INSTANCE(net_iface1_test,
			 "iface1",
			 iface1,
			 dev_init,
			 NULL,
			 &net_iface1_data,
			 NULL,
			 CONFIG_KERNEL_INIT_PRIORITY_DEFAULT,
			 &net_iface_api,
			 _ETH_L2_LAYER,
			 _ETH_L2_CTX_TYPE,
			 127);

NET_DEVICE_INIT_INSTANCE(net_iface2_test,
			 "iface2",
			 iface2,
			 NULL,
			 NULL,
			 &net_iface2_data,
			 NULL,
			 CONFIG_KERNEL_INIT_PRIORITY_DEFAULT,
			 &net_iface_api,
			 _ETH_L2_LAYER,
			 _ETH_L2_CTX_TYPE,
			 127);

NET_DEVICE_INIT_INSTANCE(net_iface3_test,
			 "iface3",
			 iface3,
			 NULL,
			 NULL,
			 &net_iface3_data,
			 NULL,
			 CONFIG_KERNEL_INIT_PRIORITY_DEFAULT,
			 &net_iface_api,
			 _ETH_L2_LAYER,
			 _ETH_L2_CTX_TYPE,
			 127);

static int hotplug_init_count;
static int hotplug_stop_status;

static K_SEM_DEFINE(hotplug_entered, 0, 1);
static K_SEM_DEFINE(hotplug_release, 0, 1);
static bool hotplug_block_init;
static bool hotplug_block_send;

static void hotplug_block(void)
{
	k_sem_give(&hotplug_entered);
	(void)k_sem_take(&hotplug_release, K_SECONDS(5));
}

static void hotplug_iface_init(struct net_if *iface)
{
	hotplug_init_count++;

	if (hotplug_block_init) {
		hotplug_block();
	}
}

static int hotplug_send(const struct device *dev, struct net_pkt *pkt)
{
	if (hotplug_block_send) {
		hotplug_block();
	}

	return 0;
}

static int hotplug_stop(const struct device *dev)
{
	return hotplug_stop_status;
}

static int hotplug_dev_fail(const struct device *dev)
{
	return -ENODEV;
}

static DEVICE_API(dummy, hotplug_api) = {
	.iface_api.init = hotplug_iface_init,
	.send = hotplug_send,
	.stop = hotplug_stop,
};

DEVICE_DEFINE(hotplug_dev, "hotplug", NULL, NULL, NULL, NULL, POST_KERNEL,
	      CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &hotplug_api);

DEVICE_DEFINE(hotplug_dev_nodev, "hotplug_nodev", hotplug_dev_fail, NULL, NULL, NULL,
	      POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &hotplug_api);

NET_IF_HOTPLUGGABLE(hotplug_dev, 0, _ETH_L2_LAYER, _ETH_L2_CTX_TYPE, 127);
NET_IF_HOTPLUGGABLE(hotplug_dev_nodev, 0, _ETH_L2_LAYER, _ETH_L2_CTX_TYPE, 127);

struct eth_fake_context {
	struct net_if *iface;
	uint8_t mac_address[6];
	bool promisc_mode;
};

static struct eth_fake_context eth_fake_data;

static void eth_fake_iface_init(struct net_if *iface)
{
	const struct device *dev = net_if_get_device(iface);
	struct eth_fake_context *ctx = dev->data;

	ctx->iface = iface;

	test_create_mac(ctx->mac_address);
	net_if_set_link_addr(iface, ctx->mac_address,
			     sizeof(ctx->mac_address),
			     NET_LINK_ETHERNET);

	ethernet_init(iface);
}

static int eth_fake_send(const struct device *dev,
			 struct net_pkt *pkt)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(pkt);

	return 0;
}

static enum ethernet_hw_caps eth_fake_get_capabilities(const struct device *dev __unused,
						       struct net_if *iface __unused)
{
	return ETHERNET_PROMISC_MODE;
}

static int eth_fake_set_config(const struct device *dev,
			       struct net_if *iface __unused,
			       enum ethernet_config_type type,
			       const struct ethernet_config *config)
{
	struct eth_fake_context *ctx = dev->data;

	switch (type) {
	case ETHERNET_CONFIG_TYPE_PROMISC_MODE:
		if (config->promisc_mode == ctx->promisc_mode) {
			return -EALREADY;
		}

		ctx->promisc_mode = config->promisc_mode;

		break;

	default:
		return -ENOTSUP;
	}

	return 0;
}

static DEVICE_API(ethernet, eth_fake_api_funcs) = {
	.iface_api.init = eth_fake_iface_init,

	.get_capabilities = eth_fake_get_capabilities,
	.set_config = eth_fake_set_config,
	.send = eth_fake_send,
};

static int eth_fake_init(const struct device *dev)
{
	struct eth_fake_context *ctx = dev->data;

	ctx->promisc_mode = false;

	return 0;
}

ETH_NET_DEVICE_INIT(eth_fake, "eth_fake", eth_fake_init, NULL,
		    &eth_fake_data, NULL, CONFIG_ETH_INIT_PRIORITY,
		    &eth_fake_api_funcs, NET_ETH_MTU);

#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
static const char *iface2str(struct net_if *iface)
{
	if (net_if_l2(iface) == &NET_L2_GET_NAME(ETHERNET)) {
		return "Ethernet";
	}

	if (net_if_l2(iface) == &NET_L2_GET_NAME(DUMMY)) {
		return "Dummy";
	}

	return "<unknown type>";
}
#endif

static void iface_cb(struct net_if *iface, void *user_data)
{
	static int if_count;

	DBG("Interface %p (%s) [%d]\n", iface, iface2str(iface),
	    net_if_get_by_iface(iface));

	if (net_if_l2(iface) == &NET_L2_GET_NAME(ETHERNET)) {
		const struct ethernet_driver_api *api =
			net_if_get_device(iface)->api;

		/* As native_sim board will introduce another ethernet
		 * interface, make sure that we only use our own in this test.
		 */
		if (api->get_capabilities ==
		    eth_fake_api_funcs.get_capabilities) {
			iface4 = iface;
			eth_iface = iface;
		}
	} else {
		switch (if_count) {
		case 0:
			iface1 = iface;
			break;
		case 1:
			iface2 = iface;
			break;
		case 2:
			iface3 = iface;
			break;
		}

		if_count++;
	}
}

static void *iface_setup(void)
{
	struct net_if_mcast_addr *maddr;
	struct net_if_addr *ifaddr;
	const struct device *dev;
	int64_t oper_state_change_time = -1LL, later_time = -1LL;
	bool status;
	int idx, ret;

	/* The semaphore is there to wait the data to be received. */
	k_sem_init(&wait_data, 0, UINT_MAX);

	net_if_foreach(iface_cb, NULL);

	/* Make sure the operational state change time is set properly */
	ret = net_if_oper_state_change_time(iface1, &oper_state_change_time);
	zassert_equal(ret, 0, "Cannot get oper state change time");
	zassert_equal(oper_state_change_time, 0,
		      "Invalid oper state change time");

	idx = net_if_get_by_iface(iface1);
	((struct net_if_test *)
	 net_if_get_device(iface1)->data)->idx = idx;

	idx = net_if_get_by_iface(iface2);
	((struct net_if_test *)
	 net_if_get_device(iface2)->data)->idx = idx;

	idx = net_if_get_by_iface(iface3);
	((struct net_if_test *)
	 net_if_get_device(iface3)->data)->idx = idx;

	DBG("Interfaces: [%d] iface1 %p, [%d] iface2 %p, [%d] iface3 %p\n",
	    net_if_get_by_iface(iface1), iface1,
	    net_if_get_by_iface(iface2), iface2,
	    net_if_get_by_iface(iface3), iface3);

	zassert_not_null(iface1, "Interface 1");
	zassert_not_null(iface2, "Interface 2");
	zassert_not_null(iface3, "Interface 3");

	/* Make sure that the first interface device is not ready */
	dev = net_if_get_device(iface1);
	zassert_not_null(dev, "Device is not set!");

	status = device_is_ready(dev);
	zassert_equal(status, false,  "Device %s (%p) is ready!",
		      dev->name, dev);

	/* Trying to take the interface up will fail */
	ret = net_if_up(iface1);
	zassert_equal(ret, -ENXIO, "Interface 1 is up (%d)", ret);

	/* Try to set dormant state */
	net_if_dormant_on(iface1);

	/* Operational state should be "oper down" */
	zassert_equal(net_if_oper_state(iface1), NET_IF_OPER_DOWN,
		      "Invalid operational state (%d)",
		      net_if_oper_state(iface1));

	/* Make the device ready and take the interface up */
	device_ok = true;
	ret = device_init(dev);
	zassert_equal(ret, 0, "Device init failed (%d)", ret);
	zassert_true(device_is_ready(dev), "Device %s (%p) is not ready!", dev->name, dev);

	/* The interface init was skipped because device was not ready during
	 * system initialization. Now that the device is ready, we need to
	 * manually initialize the interface to set the link address and
	 * enable IPv4/IPv6 support (which are normally set in init_iface()).
	 */
	net_if_flag_set(iface1, NET_IF_IPV4);
	net_if_flag_set(iface1, NET_IF_IPV6);
	k_mutex_init(&iface1->lock);
	k_mutex_init(&iface1->tx_lock);
	net_iface_init(iface1);

	/* We need to sleep a bit to let the interface
	 * operational state change time to be set.
	 */
	k_sleep(K_MSEC(10));

	ret = net_if_up(iface1);
	zassert_equal(ret, 0, "Interface 1 is not up (%d)", ret);

	zassert_equal(net_if_oper_state(iface1), NET_IF_OPER_DORMANT,
		      "Invalid operational state (%d)",
		      net_if_oper_state(iface1));

	net_if_dormant_off(iface1);
	zassert_equal(net_if_oper_state(iface1), NET_IF_OPER_UP,
		      "Invalid operational state (%d)",
		      net_if_oper_state(iface1));

	ifaddr = net_if_ipv6_addr_add(iface1, &my_addr1,
				      NET_ADDR_MANUAL, 0);
	if (!ifaddr) {
		DBG("Cannot add IPv6 address %s\n",
		       net_sprint_ipv6_addr(&my_addr1));
		zassert_not_null(ifaddr, "addr1");
	}

	ifaddr = net_if_ipv4_addr_add(iface1, &my_ipv4_addr1,
				      NET_ADDR_MANUAL, 0);
	if (!ifaddr) {
		DBG("Cannot add IPv4 address %s\n",
		       net_sprint_ipv4_addr(&my_ipv4_addr1));
		zassert_not_null(ifaddr, "ipv4 addr1");
	}

	/* For testing purposes we need to set the addresses preferred */
	ifaddr->addr_state = NET_ADDR_PREFERRED;

	ifaddr = net_if_ipv6_addr_add(iface1, &ll_addr,
				      NET_ADDR_MANUAL, 0);
	if (!ifaddr) {
		DBG("Cannot add IPv6 address %s\n",
		       net_sprint_ipv6_addr(&ll_addr));
		zassert_not_null(ifaddr, "ll_addr");
	}

	ifaddr->addr_state = NET_ADDR_PREFERRED;

	ifaddr = net_if_ipv6_addr_add(iface2, &my_addr2,
				      NET_ADDR_MANUAL, 0);
	if (!ifaddr) {
		DBG("Cannot add IPv6 address %s\n",
		       net_sprint_ipv6_addr(&my_addr2));
		zassert_not_null(ifaddr, "addr2");
	}

	ifaddr->addr_state = NET_ADDR_PREFERRED;

	ifaddr = net_if_ipv6_addr_add(iface2, &my_addr3,
				      NET_ADDR_MANUAL, 0);
	if (!ifaddr) {
		DBG("Cannot add IPv6 address %s\n",
		       net_sprint_ipv6_addr(&my_addr3));
		zassert_not_null(ifaddr, "addr3");
	}

	ifaddr->addr_state = NET_ADDR_PREFERRED;

	maddr = net_if_ipv4_maddr_add(iface1, &inaddr_mcast);
	if (!maddr) {
		DBG("Cannot add multicast IPv4 address %s\n",
		       net_sprint_ipv4_addr(&inaddr_mcast));
		zassert_not_null(maddr, "mcast");
	}

	net_ipv6_addr_create(&in6addr_mcast, 0xff02, 0, 0, 0, 0, 0, 0, 0x0001);

	maddr = net_if_ipv6_maddr_add(iface1, &in6addr_mcast);
	if (!maddr) {
		DBG("Cannot add multicast IPv6 address %s\n",
		       net_sprint_ipv6_addr(&in6addr_mcast));
		zassert_not_null(maddr, "mcast");
	}

	net_if_up(iface1);
	net_if_up(iface2);
	net_if_up(iface3);
	net_if_up(iface4);

	ret = net_if_oper_state_change_time(iface1, &later_time);
	zassert_equal(ret, 0, "Cannot get oper state change time");
	zassert_not_equal(later_time, 0,
			  "Invalid oper state change time");
	zassert_true(later_time >= oper_state_change_time,
		      "Invalid oper state change time %" PRId64 " vs %" PRId64,
		      later_time, oper_state_change_time);

	/* The interface might receive data which might fail the checks
	 * in the iface sending function, so we need to reset the failure
	 * flag.
	 */
	test_failed = false;

	test_started = true;

	return NULL;
}

static void iface_teardown(void *dummy)
{
	ARG_UNUSED(dummy);
	net_if_ipv6_addr_rm(iface1, &my_addr1);
	net_if_ipv6_addr_rm(iface1, &ll_addr);
	net_if_ipv6_addr_rm(iface2, &my_addr2);
	net_if_ipv6_addr_rm(iface2, &my_addr3);
	net_if_ipv6_maddr_rm(iface1, &in6addr_mcast);
	net_if_down(iface1);
	net_if_down(iface2);
	net_if_down(iface3);
	net_if_down(iface4);
}

static void test_iface_init(struct net_if *iface, bool carrier, bool dormant)
{
	net_if_down(iface);

	if (carrier) {
		net_if_carrier_on(iface);
	} else {
		net_if_carrier_off(iface);
	}

	if (dormant) {
		net_if_dormant_on(iface);
	} else {
		net_if_dormant_off(iface);
	}

	net_if_up(iface);
}

ZTEST(net_iface, test_oper_state)
{
	/* Carrier OFF, Dormant OFF - interface should remain down */
	test_iface_init(iface1, false, false);
	zassert_false(net_if_is_up(iface1), "Interface should be down");
	zassert_equal(net_if_oper_state(iface1), NET_IF_OPER_DOWN,
		      "Wrong operational state");

	/* Carrier ON transition - interface should go up */
	net_if_carrier_on(iface1);
	zassert_true(net_if_is_up(iface1), "Interface should be up");
	zassert_equal(net_if_oper_state(iface1), NET_IF_OPER_UP,
		      "Wrong operational state");

	/* Carrier ON, Dormant ON - interface should remain down */
	test_iface_init(iface1, true, true);
	zassert_false(net_if_is_up(iface1), "Interface should be down");
	zassert_equal(net_if_oper_state(iface1), NET_IF_OPER_DORMANT,
		      "Wrong operational state");

	/* Dormant OFF transition - interface should go up */
	net_if_dormant_off(iface1);
	zassert_true(net_if_is_up(iface1), "Interface should be up");
	zassert_equal(net_if_oper_state(iface1), NET_IF_OPER_UP,
		      "Wrong operational state");

	/* Carrier ON, Dormant OFF - interface should go up right away */
	test_iface_init(iface1, true, false);
	zassert_true(net_if_is_up(iface1), "Interface should be up");
	zassert_equal(net_if_oper_state(iface1), NET_IF_OPER_UP,
		      "Wrong operational state");

	/* Carrier OFF transition - interface should go down */
	net_if_carrier_off(iface1);
	zassert_false(net_if_is_up(iface1), "Interface should be down");
	zassert_equal(net_if_oper_state(iface1), NET_IF_OPER_DOWN,
		      "Wrong operational state");

	/* Carrier ON, Dormant OFF - interface should go up right away */
	test_iface_init(iface1, true, false);
	zassert_true(net_if_is_up(iface1), "Interface should be up");
	zassert_equal(net_if_oper_state(iface1), NET_IF_OPER_UP,
		      "Wrong operational state");

	/* Dormant ON transition - interface should go down */
	net_if_dormant_on(iface1);
	zassert_false(net_if_is_up(iface1), "Interface should be down");
	zassert_equal(net_if_oper_state(iface1), NET_IF_OPER_DORMANT,
		      "Wrong operational state");

	/* Carrier ON, Dormant OFF - interface should go up right away */
	test_iface_init(iface1, true, false);
	zassert_true(net_if_is_up(iface1), "Interface should be up");
	zassert_equal(net_if_oper_state(iface1), NET_IF_OPER_UP,
		      "Wrong operational state");

	/* Admin down transition - interface should go down */
	net_if_down(iface1);
	zassert_false(net_if_is_up(iface1), "Interface should be down");
	zassert_equal(net_if_oper_state(iface1), NET_IF_OPER_DOWN,
		      "Wrong operational state");

	/* Bring the interface back up */
	net_if_up(iface1);
	zassert_true(net_if_is_up(iface1), "Interface should be up");
}

static bool send_iface(struct net_if *iface, int val, bool expect_fail)
{
	static uint8_t data[] = { 't', 'e', 's', 't', '\0' };
	struct net_pkt *pkt;
	int ret;

	pkt = net_pkt_alloc_with_buffer(iface, sizeof(data),
					NET_AF_UNSPEC, 0, K_FOREVER);
	if (!pkt) {
		DBG("Cannot allocate pkt\n");
		return false;
	}

	net_pkt_write(pkt, data, sizeof(data));
	net_pkt_cursor_init(pkt);

	ret = net_send_data(pkt);
	if (!expect_fail && ret < 0) {
		DBG("Cannot send test packet (%d)\n", ret);
		return false;
	}

	if (!expect_fail && k_sem_take(&wait_data, K_MSEC(WAIT_TIME))) {
		DBG("Timeout while waiting interface %d data\n", val);
		return false;
	}

	return true;
}

ZTEST(net_iface, test_send_iface1)
{
	bool ret;

	DBG("Sending data to iface 1 %p\n", iface1);

	ret = send_iface(iface1, 1, false);

	zassert_true(ret, "iface 1");
}

ZTEST(net_iface, test_send_iface2)
{
	bool ret;

	DBG("Sending data to iface 2 %p\n", iface2);

	ret = send_iface(iface2, 2, false);

	zassert_true(ret, "iface 2");
}

ZTEST(net_iface, test_send_iface3)
{
	bool ret;

	DBG("Sending data to iface 3 %p\n", iface3);

	ret = send_iface(iface3, 3, false);

	zassert_true(ret, "iface 3");
}

ZTEST(net_iface, test_send_bytes_sent)
{
	struct net_stats_bytes before;
	struct net_stats_bytes after;
	int ret;

	ret = net_mgmt(NET_REQUEST_STATS_GET_BYTES, iface2, &before, sizeof(before));
	zassert_equal(ret, 0, "Cannot read the statistics (%d)", ret);

	zassert_true(send_iface(iface2, 2, false), "iface 2");

	/* The driver signals the test before net_if_tx() has updated the
	 * statistics, so give the TX thread time to finish.
	 */
	k_msleep(WAIT_TIME);

	ret = net_mgmt(NET_REQUEST_STATS_GET_BYTES, iface2, &after, sizeof(after));
	zassert_equal(ret, 0, "Cannot read the statistics (%d)", ret);

	/* send_iface() sends a 5 byte packet */
	zexpect_equal(after.sent - before.sent, 5U, "Wrong sent byte count %" PRIu64,
		      after.sent - before.sent);
}

static void send_iface1_down(void)
{
	bool ret;

	DBG("Sending data to iface 1 %p while down\n", iface1);

	net_if_down(iface1);

	ret = send_iface(iface1, 1, true);

	zassert_true(ret, "iface 1 down");
}

static void send_iface1_up(void)
{
	bool ret;

	DBG("Sending data to iface 1 %p again\n", iface1);

	net_if_up(iface1);

	ret = send_iface(iface1, 1, false);

	zassert_true(ret, "iface 1 up again");
}

ZTEST(net_iface, test_send_iface1_down_up)
{
	send_iface1_down();
	send_iface1_up();
}

ZTEST(net_iface, test_select_src_iface)
{
	struct net_in6_addr dst_addr1 = { { { 0x20, 0x01, 0x0d, 0xb8, 1, 0, 0, 0,
					  0, 0, 0, 0, 0, 0, 0, 0x2 } } };
	struct net_in6_addr ll_addr1 = { { { 0xfe, 0x80, 0x43, 0xb8, 0, 0, 0, 0,
					 0, 0, 0x09, 0x12, 0xaa, 0x29, 0x02,
					 0x88 } } };
	struct net_in6_addr dst_addr3 = { { { 0x20, 0x01, 0x0d, 0xb8, 3, 0, 0, 0,
					0, 0, 0, 0, 0, 0, 0, 0x99 } } };
	struct net_in6_addr in6addr_mcast1 = { { { 0x00 } } };
	struct net_in_addr dst_addr_2 = { { { 192, 0, 2, 2 } } };

	struct net_if_addr *ifaddr;
	struct net_if *iface;
	struct net_sockaddr_in ipv4;
	struct net_sockaddr_in6 ipv6;

	iface = net_if_ipv6_select_src_iface(&dst_addr1);
	zassert_equal_ptr(iface, iface1, "Invalid interface %p vs %p selected",
			  iface, iface1);

	iface = net_if_ipv6_select_src_iface(&ll_addr1);
	zassert_equal_ptr(iface, iface1, "Invalid interface %p vs %p selected",
			  iface, iface1);

	net_ipv6_addr_create(&in6addr_mcast1, 0xff02, 0, 0, 0, 0, 0, 0, 0x0002);

	iface = net_if_ipv6_select_src_iface(&in6addr_mcast1);
	zassert_equal_ptr(iface, iface1, "Invalid interface %p vs %p selected",
			  iface, iface1);

	iface = net_if_ipv6_select_src_iface(&dst_addr3);
	zassert_equal_ptr(iface, iface2, "Invalid interface %p vs %p selected",
			  iface, iface2);

	ifaddr = net_if_ipv6_addr_lookup(&ll_addr, NULL);
	zassert_not_null(ifaddr, "No such ll_addr found");

	ifaddr->addr_state = NET_ADDR_TENTATIVE;

	/* We should now get default interface */
	iface = net_if_ipv6_select_src_iface(&ll_addr1);
	zassert_equal_ptr(iface, net_if_get_default(),
			  "Invalid interface %p vs %p selected",
			  iface, net_if_get_default());

	net_ipaddr_copy(&ipv4.sin_addr, &dst_addr_2);
	ipv4.sin_family = NET_AF_INET;
	ipv4.sin_port = 0U;

	iface = net_if_select_src_iface((struct net_sockaddr *)&ipv4);
	zassert_equal_ptr(iface, iface1, "Invalid interface %p vs %p selected",
			  iface, iface1);

	net_ipaddr_copy(&ipv6.sin6_addr, &dst_addr1);
	ipv6.sin6_family = NET_AF_INET6;
	ipv6.sin6_port = 0U;

	iface = net_if_select_src_iface((struct net_sockaddr *)&ipv6);
	zassert_equal_ptr(iface, iface1, "Invalid interface %p vs %p selected",
			  iface, iface1);
}

static void check_promisc_mode_off(void)
{
	bool ret;

	DBG("Make sure promiscuous mode is OFF (%p)\n", iface4);

	ret = net_if_is_promisc(iface4);

	zassert_false(ret, "iface 1 promiscuous mode ON");
}

static void check_promisc_mode_on(void)
{
	bool ret;

	DBG("Make sure promiscuous mode is ON (%p)\n", iface4);

	ret = net_if_is_promisc(iface4);

	zassert_true(ret, "iface 1 promiscuous mode OFF");
}

static void set_promisc_mode_on_again(void)
{
	int ret;

	DBG("Make sure promiscuous mode is ON (%p)\n", iface4);

	ret = net_if_set_promisc(iface4);

	zassert_equal(ret, -EALREADY, "iface 1 promiscuous mode OFF");
}

static void set_promisc_mode_on(void)
{
	bool ret;

	DBG("Setting promiscuous mode ON (%p)\n", iface4);

	ret = net_if_set_promisc(iface4);

	zassert_equal(ret, 0, "iface 1 promiscuous mode set failed");
}

static void set_promisc_mode_off(void)
{
	DBG("Setting promiscuous mode OFF (%p)\n", iface4);

	net_if_unset_promisc(iface4);
}

ZTEST(net_iface, test_promisc_mode)
{
	check_promisc_mode_off();
	set_promisc_mode_on();
	check_promisc_mode_on();
	set_promisc_mode_on_again();
	set_promisc_mode_off();
	check_promisc_mode_off();
}

static struct net_in_addr my_ipv4_addr_test = { { { 10, 0, 0, 1 } } };
static struct net_in_addr my_ipv4_addr_not_found = { { { 1, 2, 3, 4 } } };

static void v4_addr_add(void)
{
	bool ret;

	ret = net_if_ipv4_addr_add_by_index(1, &my_ipv4_addr_test,
					    NET_ADDR_MANUAL, 0);
	zassert_true(ret, "Cannot add IPv4 address");
}

static void v4_addr_lookup(void)
{
	int ret;

	ret = net_if_ipv4_addr_lookup_by_index(&my_ipv4_addr_test);
	zassert_equal(ret, 1, "IPv4 address not found");

	ret = net_if_ipv4_addr_lookup_by_index(&my_ipv4_addr_not_found);
	zassert_not_equal(ret, 1, "IPv4 address found");
}

static void v4_addr_rm(void)
{
	bool ret;

	ret = net_if_ipv4_addr_rm_by_index(1, &my_ipv4_addr_test);
	zassert_true(ret, "Cannot remove IPv4 address");
}

ZTEST(net_iface, test_v4_addr_add_rm)
{
	v4_addr_add();
	v4_addr_lookup();
	v4_addr_rm();
}

static struct net_in_addr my_ipv4_addr_in_use = { { { 10, 0, 0, 3 } } };

ZTEST(net_iface, test_v4_addr_rm_in_use)
{
	struct net_if_addr *ifaddr;
	int ret;

	ifaddr = net_if_ipv4_addr_add(iface1, &my_ipv4_addr_in_use,
				      NET_ADDR_MANUAL, 0);
	zassert_not_null(ifaddr, "Cannot add IPv4 address");
	ifaddr->addr_state = NET_ADDR_PREFERRED;

	/* Hold the address the way an active connection does. */
	zassert_equal(net_if_addr_ref(iface1, NET_AF_INET, &my_ipv4_addr_in_use),
		      ifaddr, "Cannot reference IPv4 address");
	zassert_equal(atomic_get(&ifaddr->atomic_ref), 2, "Wrong ref count");

	/* Removal is deferred and the address is no longer a valid source. */
	zassert_false(net_if_ipv4_addr_rm(iface1, &my_ipv4_addr_in_use),
		      "Removal of referenced address not deferred");
	zassert_false(ifaddr->is_added, "Address still marked as added");
	zassert_equal(ifaddr->addr_state, NET_ADDR_DEPRECATED,
		      "Address not deprecated");
	zassert_equal(atomic_get(&ifaddr->atomic_ref), 1, "Wrong ref count");
	zassert_equal(net_if_ipv4_addr_lookup(&my_ipv4_addr_in_use, NULL),
		      ifaddr, "Referenced address freed");

	/* A repeat removal must leave the remaining reference alone. */
	zassert_false(net_if_ipv4_addr_rm(iface1, &my_ipv4_addr_in_use),
		      "Repeat removal succeeded");
	zassert_true(ifaddr->is_used, "Referenced address freed");
	zassert_equal(atomic_get(&ifaddr->atomic_ref), 1,
		      "Repeat removal consumed a reference");

	/* Re-adding restores the address as a valid source. */
	zassert_equal(net_if_ipv4_addr_add(iface1, &my_ipv4_addr_in_use,
					   NET_ADDR_MANUAL, 0),
		      ifaddr, "Cannot re-add IPv4 address");
	zassert_true(ifaddr->is_added, "Address not marked as added");
	zassert_equal(ifaddr->addr_state, NET_ADDR_PREFERRED,
		      "Address not preferred");
	zassert_equal(atomic_get(&ifaddr->atomic_ref), 2, "Wrong ref count");

	/* An address still in ACD stays tentative across removal and re-add. */
	ifaddr->addr_state = NET_ADDR_TENTATIVE;
	zassert_false(net_if_ipv4_addr_rm(iface1, &my_ipv4_addr_in_use),
		      "Removal of referenced address not deferred");
	zassert_equal(ifaddr->addr_state, NET_ADDR_TENTATIVE,
		      "Removal changed the tentative state");
	zassert_equal(net_if_ipv4_addr_add(iface1, &my_ipv4_addr_in_use,
					   NET_ADDR_MANUAL, 0),
		      ifaddr, "Cannot re-add IPv4 address");
	zassert_equal(ifaddr->addr_state, NET_ADDR_TENTATIVE,
		      "Re-add changed the tentative state");
	ifaddr->addr_state = NET_ADDR_PREFERRED;

	/* Remove again, then let the last user release the address. */
	zassert_false(net_if_ipv4_addr_rm(iface1, &my_ipv4_addr_in_use),
		      "Removal of referenced address not deferred");
	ret = net_if_addr_unref(iface1, NET_AF_INET, &my_ipv4_addr_in_use, NULL);
	zassert_equal(ret, 0, "Address not freed (%d)", ret);
	zassert_is_null(net_if_ipv4_addr_lookup(&my_ipv4_addr_in_use, NULL),
			"Address still present");
}

ZTEST(net_iface, test_v4_addr_lookup_by_iface)
{
	struct net_if_addr *ifaddr;

	ifaddr = net_if_ipv4_addr_lookup_by_iface(iface1, &my_ipv4_addr1);
	zassert_not_null(ifaddr, "IPv4 address not found");
	zassert_mem_equal(&ifaddr->address.in_addr, &my_ipv4_addr1,
			  sizeof(struct net_in_addr),
			  "Wrong IPv4 address returned");

	ifaddr = net_if_ipv4_addr_lookup_by_iface(iface2, &my_ipv4_addr1);
	zassert_is_null(ifaddr, "IPv4 address found from a wrong interface");

	ifaddr = net_if_ipv4_addr_lookup_by_iface(iface1,
						  &my_ipv4_addr_not_found);
	zassert_is_null(ifaddr, "Unknown IPv4 address found");
}

#define MY_ADDR_V4_USER      { { { 10, 0, 0, 2 } } }
#define UNKNOWN_ADDR_V4_USER { { { 5, 6, 7, 8 } } }

static void v4_addr_add_user(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	struct net_in_addr my_addr = MY_ADDR_V4_USER;
	bool ret;

	ret = net_if_ipv4_addr_add_by_index(1, &my_addr, NET_ADDR_MANUAL, 0);
	zassert_true(ret, "Could not add IPv4 address");
}

static void v4_addr_add_user_from_userspace(void)
{
	k_thread_access_grant(k_current_get(), net_if_get_by_index(1));
	k_thread_user_mode_enter(v4_addr_add_user, NULL,
				 NULL, NULL);
}

static void v4_addr_lookup_user(void)
{
	struct net_in_addr my_addr = MY_ADDR_V4_USER;
	struct net_in_addr unknown_addr = UNKNOWN_ADDR_V4_USER;
	int ret;

	ret = net_if_ipv4_addr_lookup_by_index(&my_addr);
	zassert_equal(ret, 1, "IPv4 address not found (%d)", ret);

	ret = net_if_ipv4_addr_lookup_by_index(&unknown_addr);
	zassert_equal(ret, 0, "IPv4 address found");
}

static void v4_addr_rm_user(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	struct net_in_addr my_addr = MY_ADDR_V4_USER;
	bool ret;

	ret = net_if_ipv4_addr_rm_by_index(1, &my_addr);
	zassert_true(ret, "Cannot remove IPv4 address");
}

static void v4_addr_rm_user_from_userspace(void)
{
	k_thread_access_grant(k_current_get(), net_if_get_by_index(1));
	k_thread_user_mode_enter(v4_addr_rm_user, NULL,
				 NULL, NULL);
}

ZTEST(net_iface, test_v4_addr_add_rm_user_from_userspace)
{
	v4_addr_add_user_from_userspace();
	v4_addr_lookup_user();
	v4_addr_rm_user_from_userspace();
}

static
struct net_in6_addr my_ipv6_addr_test = { { { 0x20, 0x01, 0x0d, 0xb8, 1, 0, 0, 0,
					0, 0, 0, 0, 0, 0, 0, 0x1 } } };

static
struct net_in6_addr my_ipv6_addr_not_found = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0,
					    0, 0, 0, 0, 0, 0, 0, 0, 0x64 } } };

static void v6_addr_add(void)
{
	bool ret;

	ret = net_if_ipv6_addr_add_by_index(1, &my_ipv6_addr_test,
					    NET_ADDR_MANUAL, 0);
	zassert_true(ret, "Cannot add IPv6 address");
}

static void v6_addr_add_mcast_twice(void)
{
	struct net_if_mcast_addr *maddr;
	struct net_if_mcast_addr *maddr2;

	maddr = net_if_ipv6_maddr_lookup(&in6addr_mcast, &iface1);
	zassert_not_null(maddr, "Address not found");

	maddr2 = net_if_ipv6_maddr_add(iface1, &in6addr_mcast);
	zassert_equal(maddr, maddr2, "Address was added twice");
}

static void v6_addr_lookup(void)
{
	int ret;

	ret = net_if_ipv6_addr_lookup_by_index(&my_ipv6_addr_test);
	zassert_equal(ret, 1, "IPv6 address not found");

	ret = net_if_ipv6_addr_lookup_by_index(&my_ipv6_addr_not_found);
	zassert_not_equal(ret, 1, "IPv6 address found");
}

static void v6_addr_rm(void)
{
	bool ret;

	ret = net_if_ipv6_addr_rm_by_index(1, &my_ipv6_addr_test);
	zassert_true(ret, "Cannot remove IPv6 address");
}

ZTEST(net_iface, test_v6_addr_add_rm)
{
	v6_addr_add();
	v6_addr_add_mcast_twice();
	v6_addr_lookup();
	v6_addr_rm();
}

static struct net_in6_addr my_ipv6_addr_in_use = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0,
						  0, 0, 0, 0, 0, 0, 0, 0, 0x66 } } };

ZTEST(net_iface, test_v6_addr_rm_in_use)
{
	struct net_if_addr *ifaddr;
	int ret;

	ifaddr = net_if_ipv6_addr_add(iface1, &my_ipv6_addr_in_use,
				      NET_ADDR_MANUAL, 3600);
	zassert_not_null(ifaddr, "Cannot add IPv6 address");
	ifaddr->addr_state = NET_ADDR_PREFERRED;

	/* Hold the address the way an active connection does. */
	zassert_equal(net_if_addr_ref(iface1, NET_AF_INET6, &my_ipv6_addr_in_use),
		      ifaddr, "Cannot reference IPv6 address");
	zassert_equal(atomic_get(&ifaddr->atomic_ref), 2, "Wrong ref count");

	/* Removal is deferred and the address is no longer a valid source. */
	zassert_false(net_if_ipv6_addr_rm(iface1, &my_ipv6_addr_in_use),
		      "Removal of referenced address not deferred");
	zassert_false(ifaddr->is_added, "Address still marked as added");
	zassert_equal(ifaddr->addr_state, NET_ADDR_DEPRECATED,
		      "Address not deprecated");
	zassert_equal(atomic_get(&ifaddr->atomic_ref), 1, "Wrong ref count");
	zassert_equal(net_if_ipv6_addr_lookup(&my_ipv6_addr_in_use, NULL),
		      ifaddr, "Referenced address freed");

	/* A lifetime update, as done for a re-advertised prefix, must not
	 * make the address preferred again.
	 */
	net_if_ipv6_addr_update_lifetime(ifaddr, 3600);
	zassert_equal(ifaddr->addr_state, NET_ADDR_DEPRECATED,
		      "Lifetime update made the address preferred");

	/* A repeat removal must leave the remaining reference alone. */
	zassert_false(net_if_ipv6_addr_rm(iface1, &my_ipv6_addr_in_use),
		      "Repeat removal succeeded");
	zassert_true(ifaddr->is_used, "Referenced address freed");
	zassert_equal(atomic_get(&ifaddr->atomic_ref), 1,
		      "Repeat removal consumed a reference");

	/* Re-adding restores the address as a valid source. */
	zassert_equal(net_if_ipv6_addr_add(iface1, &my_ipv6_addr_in_use,
					   NET_ADDR_MANUAL, 3600),
		      ifaddr, "Cannot re-add IPv6 address");
	zassert_true(ifaddr->is_added, "Address not marked as added");
	zassert_equal(ifaddr->addr_state, NET_ADDR_PREFERRED,
		      "Address not preferred");
	zassert_equal(atomic_get(&ifaddr->atomic_ref), 2, "Wrong ref count");

	/* An address still in DAD stays tentative across removal, re-add
	 * and a lifetime update.
	 */
	ifaddr->addr_state = NET_ADDR_TENTATIVE;
	zassert_false(net_if_ipv6_addr_rm(iface1, &my_ipv6_addr_in_use),
		      "Removal of referenced address not deferred");
	zassert_equal(ifaddr->addr_state, NET_ADDR_TENTATIVE,
		      "Removal changed the tentative state");
	zassert_equal(net_if_ipv6_addr_add(iface1, &my_ipv6_addr_in_use,
					   NET_ADDR_MANUAL, 3600),
		      ifaddr, "Cannot re-add IPv6 address");
	zassert_equal(ifaddr->addr_state, NET_ADDR_TENTATIVE,
		      "Re-add changed the tentative state");
	net_if_ipv6_addr_update_lifetime(ifaddr, 3600);
	zassert_equal(ifaddr->addr_state, NET_ADDR_TENTATIVE,
		      "Lifetime update changed the tentative state");
	ifaddr->addr_state = NET_ADDR_PREFERRED;

	/* Remove again, then let the last user release the address. */
	zassert_false(net_if_ipv6_addr_rm(iface1, &my_ipv6_addr_in_use),
		      "Removal of referenced address not deferred");
	ret = net_if_addr_unref(iface1, NET_AF_INET6, &my_ipv6_addr_in_use, NULL);
	zassert_equal(ret, 0, "Address not freed (%d)", ret);
	zassert_is_null(net_if_ipv6_addr_lookup(&my_ipv6_addr_in_use, NULL),
			"Address still present");
}

static K_SEM_DEFINE(global_lock_taken, 0, 1);
static K_THREAD_STACK_DEFINE(global_lock_stack, 1024);
static struct k_thread global_lock_thread;
static struct net_if_link_cb lifetime_link_cb;

static void lifetime_link_cb_fn(struct net_if *iface,
				struct net_linkaddr *lladdr, int status)
{
	ARG_UNUSED(iface);
	ARG_UNUSED(lladdr);
	ARG_UNUSED(status);
}

static void take_global_lock(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	/* Any user of the global net_if lock will do. */
	net_if_register_link_cb(&lifetime_link_cb, lifetime_link_cb_fn);
	net_if_unregister_link_cb(&lifetime_link_cb);

	k_sem_give(&global_lock_taken);
}

/* The address lifetime timeout must not remove an expired address while it
 * holds the global net_if lock, because removing it takes the interface lock,
 * and the interface lock is taken before the global one elsewhere.
 */
ZTEST(net_iface, test_v6_addr_lifetime_lock_order)
{
	struct net_if_addr *ifaddr;
	int ret;

	ifaddr = net_if_ipv6_addr_add(iface2, &lifetime_addr,
				      NET_ADDR_MANUAL, 1);
	zassert_not_null(ifaddr, "Cannot add IPv6 address");

	/* Take the interface lock just before the address lifetime expires. */
	k_sleep(K_MSEC(900));
	net_if_lock(iface2);

	/* Let the work queue run the lifetime timeout. It now waits for the
	 * interface lock held here.
	 */
	k_sleep(K_MSEC(400));

	/* The helper thread needs only the global lock. If the work queue is
	 * waiting for our interface lock while holding the global one, the
	 * helper never gets to run to completion.
	 */
	k_thread_create(&global_lock_thread, global_lock_stack,
			K_THREAD_STACK_SIZEOF(global_lock_stack),
			take_global_lock, NULL, NULL, NULL,
			K_PRIO_PREEMPT(8), 0, K_NO_WAIT);

	ret = k_sem_take(&global_lock_taken, K_MSEC(500));

	net_if_unlock(iface2);

	k_thread_join(&global_lock_thread, K_FOREVER);

	zassert_equal(ret, 0, "Global lock held while waiting for the "
		      "interface lock");

	zassert_is_null(net_if_ipv6_addr_lookup_by_iface(iface2,
							 &lifetime_addr),
			"Expired IPv6 address was not removed");
}

ZTEST(net_iface, test_v6_addr_add_rm_solicited)
{
	const struct net_in6_addr prefix = { { { 0x20, 0x01, 0x1b, 0x98, 0x24, 0xb8, 0x7e, 0xbb,
					     0, 0, 0, 0, 0, 0, 0, 0 } } };
	struct net_in6_addr iid_addr = { };
	struct net_in6_addr iid_addr_mcast = { };
	struct net_in6_addr unicast_addr = { };
	struct net_in6_addr unicast_addr_mcast = { };
	struct net_if_addr *ifaddr;
	struct net_if_mcast_addr *maddr;
	bool ret;

	/* Add a link-local address based on the interface identifier */
	net_ipv6_addr_create_iid(&iid_addr, net_if_get_link_addr(iface4));
	ifaddr = net_if_ipv6_addr_add(iface4, &iid_addr,
				      NET_ADDR_AUTOCONF, 0);
	zassert_not_null(ifaddr, "Cannot add IPv6 link-local address");

	/* Add the corresponding solicited-node multicast address */
	net_ipv6_addr_create_solicited_node(&iid_addr, &iid_addr_mcast);
	maddr = net_if_ipv6_maddr_add(iface4, &iid_addr_mcast);
	zassert_not_null(maddr, "Cannot add solicited-node multicast address");

	/* Add an autoconfigured global unicast address */
	net_ipv6_addr_create_iid(&unicast_addr, net_if_get_link_addr(iface4));
	memcpy(&unicast_addr, &prefix, sizeof(prefix) / 2);
	ifaddr = net_if_ipv6_addr_add(iface4, &unicast_addr,
				      NET_ADDR_AUTOCONF, 0);
	zassert_not_null(ifaddr, "Cannot add IPv6 global unicast address");

	/* Corresponding solicited-node multicast address should already exist */
	net_ipv6_addr_create_solicited_node(&unicast_addr, &unicast_addr_mcast);
	zassert_mem_equal(&unicast_addr_mcast, &iid_addr_mcast,
			  sizeof(struct net_in6_addr));
	maddr = net_if_ipv6_maddr_lookup(&iid_addr_mcast, &iface4);
	zassert_not_null(maddr, "Solicited-node multicast address was removed");

	/* Remove the global unicast address */
	ret = net_if_ipv6_addr_rm(iface4, &unicast_addr);
	zassert_true(ret, "Cannot remove IPv6 global unicast address");

	/* The solicited-node multicast address should stay */
	maddr = net_if_ipv6_maddr_lookup(&iid_addr_mcast, &iface4);
	zassert_not_null(maddr, "Solicited-node multicast address was removed");

	/* Remove the link-local address */
	ret = net_if_ipv6_addr_rm(iface4, &iid_addr);
	zassert_true(ret, "Cannot remove IPv6 link-local address");

	/* The solicited-node multicast address should be gone */
	maddr = net_if_ipv6_maddr_lookup(&iid_addr_mcast, &iface4);
	zassert_is_null(maddr, "Solicited-node multicast address was not removed");
}

#define MY_ADDR_V6_USER { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, \
			      0, 0, 0, 0, 0, 0, 0, 0x65 } } }

#define UNKNOWN_ADDR_V6_USER { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, \
			      0, 0, 0, 0, 0, 0, 0, 0x66 } } }

static void v6_addr_add_user(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	struct net_in6_addr my_addr = MY_ADDR_V6_USER;
	bool ret;

	ret = net_if_ipv6_addr_add_by_index(1, &my_addr, NET_ADDR_MANUAL, 0);
	zassert_true(ret, "Could not add IPv6 address");
}

static void v6_addr_add_user_from_userspace(void)
{
	k_thread_access_grant(k_current_get(), net_if_get_by_index(1));
	k_thread_user_mode_enter(v6_addr_add_user, NULL,
				 NULL, NULL);
}

static void v6_addr_lookup_user(void)
{
	struct net_in6_addr my_addr = MY_ADDR_V6_USER;
	struct net_in6_addr unknown_addr = UNKNOWN_ADDR_V6_USER;
	int ret;

	ret = net_if_ipv6_addr_lookup_by_index(&my_addr);
	zassert_equal(ret, 1, "IPv6 address not found (%d)", ret);

	ret = net_if_ipv6_addr_lookup_by_index(&unknown_addr);
	zassert_equal(ret, 0, "IPv6 address found");
}

static void v6_addr_rm_user(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	struct net_in6_addr my_addr = MY_ADDR_V6_USER;
	bool ret;

	/* Check also that add is enabled so that we can remove something
	 * that was already added.
	 */
	ret = net_if_ipv6_addr_rm_by_index(1, &my_addr);
	zassert_true(ret, "Cannot remove IPv6 address");
}

static void v6_addr_rm_user_from_userspace(void)
{
	k_thread_access_grant(k_current_get(), net_if_get_by_index(1));
	k_thread_user_mode_enter(v6_addr_rm_user, NULL,
				 NULL, NULL);
}

ZTEST(net_iface, test_v6_addr_add_rm_user_from_userspace)
{
	v6_addr_add_user_from_userspace();
	v6_addr_lookup_user();
	v6_addr_rm_user_from_userspace();
}

static void netmask_addr_add(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	struct net_in_addr my_netmask = { { { 255, 255, 255, 0 } } };
	bool ret;

	ret = net_if_ipv4_set_netmask_by_addr_by_index(1, &my_ipv4_addr1, &my_netmask);
	zassert_true(ret, "Cannot add IPv4 netmask");
}

ZTEST(net_iface, test_netmask_addr_add)
{
	netmask_addr_add(NULL, NULL, NULL);
}

static void netmask_addr_add_from_userspace(void)
{
	k_thread_access_grant(k_current_get(), net_if_get_by_index(1));
	k_thread_user_mode_enter(netmask_addr_add, NULL,
				 NULL, NULL);
}

ZTEST(net_iface, test_netmask_addr_add_from_userspace)
{
	netmask_addr_add_from_userspace();
}

static void gw_addr_add(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	struct net_in_addr my_gw = { { { 192, 0, 2, 254 } } };
	bool ret;

	ret = net_if_ipv4_set_gw_by_index(1, &my_gw);
	zassert_true(ret, "Cannot add IPv4 gateway");
}

ZTEST(net_iface, test_gw_addr_add)
{
	gw_addr_add(NULL, NULL, NULL);
}

static void gw_addr_add_from_userspace(void)
{
	k_thread_access_grant(k_current_get(), net_if_get_by_index(1));
	k_thread_user_mode_enter(gw_addr_add, NULL,
				 NULL, NULL);
}

ZTEST(net_iface, test_gw_addr_add_from_userspace)
{
	gw_addr_add_from_userspace();
}

static void get_by_index(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	zassert_not_null(net_if_get_by_index(1),
			 "Cannot get interface at index 1");
}

ZTEST(net_iface, test_get_by_index)
{
	get_by_index(NULL, NULL, NULL);
}

static void get_by_index_from_userspace(void)
{
	k_thread_access_grant(k_current_get(), net_if_get_by_index(1));
	k_thread_user_mode_enter(get_by_index, NULL,
				 NULL, NULL);
}

ZTEST(net_iface, test_get_by_index_from_userspace)
{
	get_by_index_from_userspace();
}

static void foreach_ipv4_addr_check(struct net_if *iface,
				    struct net_if_addr *if_addr,
				    void *user_data)
{
	int *count = (int *)user_data;

	(*count)++;

	zassert_equal_ptr(iface, iface1, "Callback called on wrong interface");
	zassert_mem_equal(&if_addr->address.in_addr, &my_ipv4_addr1,
			  sizeof(struct net_in_addr), "Wrong IPv4 address");
}

ZTEST(net_iface, test_ipv4_addr_foreach)
{
	int count = 0;

	/* iface1 has one IPv4 address configured */
	net_if_ipv4_addr_foreach(iface1, foreach_ipv4_addr_check, &count);
	zassert_equal(count, 1, "Incorrect number of callback calls");

	count = 0;

	/* iface4 has no IPv4 address configured */
	net_if_ipv4_addr_foreach(iface4, foreach_ipv4_addr_check, &count);
	zassert_equal(count, 0, "Incorrect number of callback calls");
}

static void foreach_ipv4_maddr_check(struct net_if *iface,
				     struct net_if_mcast_addr *if_addr,
				     void *user_data)
{
	int *count = (int *)user_data;

	(*count)++;

	zassert_equal_ptr(iface, iface1, "Callback called on wrong interface");
	zassert_mem_equal(&if_addr->address.in_addr, &inaddr_mcast,
			  sizeof(struct net_in_addr), "Wrong IPv4 multicast address");
}

ZTEST(net_iface, test_ipv4_maddr_foreach)
{
	int count = 0;

	/* iface1 has one IPv4 multicast address configured */
	net_if_ipv4_maddr_foreach(iface1, foreach_ipv4_maddr_check, &count);
	zassert_equal(count, 1, "Incorrect number of callback calls");

	count = 0;

	/* iface4 has no IPv4 multicast address configured */
	net_if_ipv4_maddr_foreach(iface4, foreach_ipv4_maddr_check, &count);
	zassert_equal(count, 0, "Incorrect number of callback calls");
}

struct foreach_ipv6_ctx {
	struct net_if *iface;
	int count;
};

static void foreach_ipv6_addr_check(struct net_if *iface,
				    struct net_if_addr *if_addr,
				    void *user_data)
{
	struct foreach_ipv6_ctx *ctx = user_data;

	ctx->count++;

	zassert_equal_ptr(iface, ctx->iface, "Callback called on wrong interface");

	if (net_ipv6_is_ll_addr(&if_addr->address.in6_addr)) {
		/* iface1 has both a manually configured link-local address and
		 * the one autoconfigured on bring-up; accept any link-local.
		 */
		return;
	}

	zassert_mem_equal(&if_addr->address.in6_addr, &my_addr1,
			  sizeof(struct net_in6_addr), "Wrong IPv6 address");
}

ZTEST(net_iface, test_ipv6_addr_foreach)
{
	struct foreach_ipv6_ctx ctx;

	/* iface1 has my_addr1, a manually configured link-local address and
	 * the link-local address autoconfigured on bring-up.
	 */
	ctx.iface = iface1;
	ctx.count = 0;
	net_if_ipv6_addr_foreach(iface1, foreach_ipv6_addr_check, &ctx);
	zassert_equal(ctx.count, 3, "Incorrect number of callback calls");

	/* iface4 only has the link-local address autoconfigured on bring-up. */
	ctx.iface = iface4;
	ctx.count = 0;
	net_if_ipv6_addr_foreach(iface4, foreach_ipv6_addr_check, &ctx);
	zassert_equal(ctx.count, 1, "Incorrect number of callback calls");
}

static void foreach_ipv6_maddr_check(struct net_if *iface,
				     struct net_if_mcast_addr *if_addr,
				     void *user_data)
{
	int *count = (int *)user_data;

	(*count)++;

	zassert_equal_ptr(iface, iface1, "Callback called on wrong interface");
	zassert_mem_equal(&if_addr->address.in6_addr, &in6addr_mcast, sizeof(struct net_in6_addr),
			  "Wrong IPv6 multicast address");
}

ZTEST(net_iface, test_ipv6_maddr_foreach)
{
	int count = 0;

	/* iface1 has one IPv6 multicast address configured */
	net_if_ipv6_maddr_foreach(iface1, foreach_ipv6_maddr_check, &count);
	zassert_equal(count, 1, "Incorrect number of callback calls");

	count = 0;

	/* iface4 has no IPv6 multicast address configured */
	net_if_ipv6_maddr_foreach(iface4, foreach_ipv6_maddr_check, &count);
	zassert_equal(count, 0, "Incorrect number of callback calls");
}

ZTEST(net_iface, test_interface_name)
{
	int ret;

#if defined(CONFIG_NET_INTERFACE_NAME)
	char buf[CONFIG_NET_INTERFACE_NAME_LEN + 1];
	struct net_if *iface;
	char *name;

	iface = net_if_get_default();
	memset(buf, 0, sizeof(buf));

	ret = net_if_get_name(NULL, NULL, -1);
	zassert_equal(ret, -EINVAL, "Unexpected value returned");

	ret = net_if_get_name(iface, NULL, -1);
	zassert_equal(ret, -EINVAL, "Unexpected value returned");

	ret = net_if_get_name(iface, buf, 0);
	zassert_equal(ret, -EINVAL, "Unexpected value returned");

	name = "mynetworkiface0";
	ret = net_if_set_name(iface, name);
	zassert_equal(ret, -ENAMETOOLONG, "Unexpected value (%d) returned", ret);

	name = "abc0";
	ret = net_if_set_name(iface, name);
	zassert_equal(ret, 0, "Unexpected value (%d) returned", ret);

	name = "abc0";
	ret = net_if_set_name(iface2, name);
	zassert_equal(ret, -EALREADY, "Unexpected value (%d) returned", ret);

	name = "abc";
	ret = net_if_set_name(iface2, name);
	zassert_equal(ret, 0, "Unexpected value (%d) returned", ret);

	name = "abc0";

	ret = net_if_get_name(iface, buf, 1);
	zassert_equal(ret, -ERANGE, "Unexpected value (%d) returned", ret);

	ret = net_if_get_name(iface, buf, strlen(name) - 1);
	zassert_equal(ret, -ERANGE, "Unexpected value (%d) returned", ret);

	ret = net_if_get_name(iface, buf, sizeof(buf) - 1);
	zassert_equal(ret, strlen(name), "Unexpected value (%d) returned, expected %zu",
		      ret, strlen(name));

	ret = net_if_get_by_name(name);
	zassert_equal(ret, net_if_get_by_iface(iface), "Unexpected value (%d) returned", ret);

	ret = net_if_get_by_name("abc");
	zassert_equal(ret, net_if_get_by_iface(iface2), "Unexpected value (%d) returned", ret);

	ret = net_if_get_by_name("ab");
	zassert_equal(ret, -ENOENT, "Unexpected value (%d) returned", ret);

	ret = net_if_get_by_name("ENOENT");
	zassert_equal(ret, -ENOENT, "Unexpected value (%d) returned", ret);
#else
	ret = net_if_get_name(NULL, NULL, -1);
	zassert_equal(ret, -ENOTSUP, "Invalid value returned");
#endif
}

static void generate_iid(struct net_if *iface,
			 struct net_in6_addr *expected_addr,
			 struct net_in6_addr *iid_addr)
{
	const struct net_in6_addr prefix = { { { 0x20, 0x01, 0x1b, 0x98, 0x24, 0xb8, 0x7e, 0xbb,
					     0, 0, 0, 0, 0, 0, 0, 0 } } };
	struct net_linkaddr *lladdr = net_if_get_link_addr(iface);
	uint8_t *mac;
	int ret;

	lladdr = net_if_get_link_addr(eth_iface);
	mac = lladdr->addr;

	memcpy(expected_addr, &prefix, sizeof(struct net_in6_addr));
	memcpy(&expected_addr->s6_addr[8], &mac[0], 3);
	expected_addr->s6_addr[11] = 0xff;
	expected_addr->s6_addr[12] = 0xfe;
	memcpy(&expected_addr->s6_addr[13], &mac[3], 3);

	expected_addr->s6_addr[8] ^= 0x02; /* Universal bit toggle */

	ret = net_ipv6_addr_generate_iid(iface, &prefix, NULL, 0, 0, iid_addr,
					 net_if_get_link_addr(eth_iface));
	zassert_equal(ret, 0, "Unexpected value (%d) returned", ret);
}

ZTEST(net_iface, test_ipv6_iid_eui64)
{
#if defined(CONFIG_NET_IPV6_IID_EUI_64)
	struct net_in6_addr iid_addr = { };
	struct net_in6_addr expected_addr = { };

	generate_iid(eth_iface, &expected_addr, &iid_addr);

	zassert_mem_equal(&expected_addr, &iid_addr, sizeof(struct net_in6_addr));
#else
	ztest_test_skip();
#endif
}

ZTEST(net_iface, test_ipv6_iid_eui64_no_lladdr)
{
#if defined(CONFIG_NET_IPV6_IID_EUI_64)
	const struct net_in6_addr prefix = { { { 0x20, 0x01, 0x1b, 0x98, 0x24, 0xb8, 0x7e, 0xbb,
					     0, 0, 0, 0, 0, 0, 0, 0 } } };
	struct net_linkaddr lladdr = { .type = NET_LINK_DUMMY, .len = 0U };
	struct net_in6_addr iid_addr = { };
	int ret;

	ret = net_ipv6_addr_generate_iid(eth_iface, &prefix, NULL, 0, 0, &iid_addr, &lladdr);
	zexpect_equal(ret, -EINVAL, "Unexpected value (%d) returned", ret);

	lladdr.type = NET_LINK_ETHERNET;
	lladdr.len = 2U;

	ret = net_ipv6_addr_generate_iid(eth_iface, &prefix, NULL, 0, 0, &iid_addr, &lladdr);
	zexpect_equal(ret, -EINVAL, "Unexpected value (%d) returned", ret);
#else
	ztest_test_skip();
#endif
}

ZTEST(net_iface, test_ipv6_iid_stable)
{
#if defined(CONFIG_NET_IPV6_IID_STABLE)
	struct net_in6_addr iid_addr = { };
	struct net_in6_addr expected_addr = { };
	struct net_in6_addr again_addr = { };

	generate_iid(eth_iface, &expected_addr, &iid_addr);

	/* The IID is random, so compare the whole IID; any single byte can
	 * match the EUI-64 pattern by chance.
	 */
	zassert_true(memcmp(&expected_addr, &iid_addr, sizeof(struct net_in6_addr)) != 0,
		     "IID is EUI-64 instead of randomized");

	generate_iid(eth_iface, &expected_addr, &again_addr);

	zassert_mem_equal(&iid_addr, &again_addr, sizeof(struct net_in6_addr),
			  "IID is not stable for the same inputs");
#else
	ztest_test_skip();
#endif
}

ZTEST(net_iface, test_ipv6_config_put)
{
	/* Configured on iface3, which no other test uses for IP. The values
	 * differ from the other test addresses so that the same address is
	 * never live on two interfaces at once.
	 */
	const struct net_in6_addr addr = { { { 0x20, 0x01, 0x0d, 0xb8, 4, 0, 0,
					    0, 0, 0, 0, 0, 0, 0, 0, 0x1 } } };
	const struct net_in6_addr maddr = { { { 0xff, 0x02, 0, 0, 0, 0, 0, 0,
					     0, 0, 0, 0, 0, 0, 0, 0x4 } } };
	const struct net_in6_addr prefix = { { { 0x20, 0x01, 0x0d, 0xb8, 4, 0,
					      0, 0, 0, 0, 0, 0, 0, 0, 0, 0 } } };
	struct net_if_ipv6 *ipv6, *reused;
	struct net_if *tmp = iface3;
	int ret;

	ret = net_if_config_ipv6_get(iface3, &ipv6);
	zassert_equal(ret, 0, "Cannot get IPv6 config (%d)", ret);

	zassert_not_null(net_if_ipv6_addr_add(iface3, &addr,
					      NET_ADDR_MANUAL, 0),
			 "Cannot add IPv6 address");
	zassert_not_null(net_if_ipv6_maddr_add(iface3, &maddr),
			 "Cannot add IPv6 multicast address");
	zassert_not_null(net_if_ipv6_prefix_add(iface3, &prefix, 64, 3600),
			 "Cannot add IPv6 prefix");

	/* Leave the address removed but still referenced. */
	zassert_not_null(net_if_addr_ref(iface3, NET_AF_INET6, &addr),
			 "Cannot reference IPv6 address");
	zassert_false(net_if_ipv6_addr_rm(iface3, &addr),
		      "Removal of referenced address not deferred");

	net_if_ipv6_set_hop_limit(iface3, 42);

	zassert_equal(net_if_config_ipv6_put(iface3), -EBUSY,
		      "IPv6 config released while the interface is up");

	net_if_down(iface3);

	ret = net_if_config_ipv6_put(iface3);
	zassert_equal(ret, 0, "Cannot release IPv6 config (%d)", ret);
	zassert_is_null(iface3->config.ip.ipv6, "IPv6 config not released");

	ARRAY_FOR_EACH(ipv6->unicast, i) {
		zassert_false(ipv6->unicast[i].is_used,
			      "Unicast address %zu still in use", i);
		zassert_equal(atomic_get(&ipv6->unicast[i].atomic_ref), 0,
			      "Unicast address %zu still referenced", i);
	}

	ARRAY_FOR_EACH(ipv6->mcast, i) {
		zassert_false(ipv6->mcast[i].is_used,
			      "Multicast address %zu still in use", i);
		zassert_false(ipv6->mcast[i].is_joined,
			      "Multicast address %zu still joined", i);
	}

	ARRAY_FOR_EACH(ipv6->prefix, i) {
		zassert_false(ipv6->prefix[i].is_used,
			      "Prefix %zu still in use", i);
		zassert_is_null(ipv6->prefix[i].iface,
				"Prefix %zu still bound to an interface", i);
	}

	zassert_equal(ipv6->hop_limit, CONFIG_NET_INITIAL_HOP_LIMIT,
		      "Hop limit not reset (%u)", ipv6->hop_limit);

	/* The released config goes back to the pool, the next interface
	 * allocating it must not see anything left from this one.
	 */
	ret = net_if_config_ipv6_get(iface3, &reused);
	zassert_equal(ret, 0, "Cannot get IPv6 config again (%d)", ret);
	zassert_equal_ptr(reused, ipv6, "Released config was not re-used");
	zassert_is_null(net_if_ipv6_addr_lookup_by_iface(iface3, &addr),
			"Stale IPv6 address in re-used config");
	zassert_is_null(net_if_ipv6_maddr_lookup(&maddr, &tmp),
			"Stale IPv6 multicast address in re-used config");
	zassert_equal(net_if_ipv6_get_hop_limit(iface3),
		      CONFIG_NET_INITIAL_HOP_LIMIT,
		      "Stale hop limit in re-used config");

	net_if_up(iface3);
}

ZTEST(net_iface, test_ipv4_config_put)
{
	/* Configured on iface3, which no other test uses for IP. The values
	 * differ from the other test addresses so that the same address is
	 * never live on two interfaces at once.
	 */
	const struct net_in_addr addr = { { { 198, 51, 100, 1 } } };
	const struct net_in_addr maddr = { { { 224, 0, 0, 4 } } };
	const struct net_in_addr gw = { { { 198, 51, 100, 254 } } };
	struct net_if_ipv4 *ipv4, *reused;
	struct net_if *tmp = iface3;
	int ret;

	ret = net_if_config_ipv4_get(iface3, &ipv4);
	zassert_equal(ret, 0, "Cannot get IPv4 config (%d)", ret);

	zassert_not_null(net_if_ipv4_addr_add(iface3, &addr,
					      NET_ADDR_MANUAL, 0),
			 "Cannot add IPv4 address");
	zassert_not_null(net_if_ipv4_maddr_add(iface3, &maddr),
			 "Cannot add IPv4 multicast address");

	/* Leave the address removed but still referenced. */
	zassert_not_null(net_if_addr_ref(iface3, NET_AF_INET, &addr),
			 "Cannot reference IPv4 address");
	zassert_false(net_if_ipv4_addr_rm(iface3, &addr),
		      "Removal of referenced address not deferred");

	net_if_ipv4_set_gw(iface3, &gw);
	net_if_ipv4_set_ttl(iface3, 13);

	zassert_equal(net_if_config_ipv4_put(iface3), -EBUSY,
		      "IPv4 config released while the interface is up");

	net_if_down(iface3);

	ret = net_if_config_ipv4_put(iface3);
	zassert_equal(ret, 0, "Cannot release IPv4 config (%d)", ret);
	zassert_is_null(iface3->config.ip.ipv4, "IPv4 config not released");

	ARRAY_FOR_EACH(ipv4->unicast, i) {
		zassert_false(ipv4->unicast[i].ipv4.is_used,
			      "Unicast address %zu still in use", i);
		zassert_equal(atomic_get(&ipv4->unicast[i].ipv4.atomic_ref), 0,
			      "Unicast address %zu still referenced", i);
		zassert_equal(ipv4->unicast[i].netmask.s_addr, 0,
			      "Netmask %zu not cleared", i);
	}

	ARRAY_FOR_EACH(ipv4->mcast, i) {
		zassert_false(ipv4->mcast[i].is_used,
			      "Multicast address %zu still in use", i);
		zassert_false(ipv4->mcast[i].is_joined,
			      "Multicast address %zu still joined", i);
	}

	zassert_equal(ipv4->gw.s_addr, 0, "Gateway not cleared");
	zassert_equal(ipv4->ttl, CONFIG_NET_INITIAL_TTL,
		      "TTL not reset (%u)", ipv4->ttl);

	/* The released config goes back to the pool, the next interface
	 * allocating it must not see anything left from this one.
	 */
	ret = net_if_config_ipv4_get(iface3, &reused);
	zassert_equal(ret, 0, "Cannot get IPv4 config again (%d)", ret);
	zassert_equal_ptr(reused, ipv4, "Released config was not re-used");
	zassert_is_null(net_if_ipv4_addr_lookup_by_iface(iface3, &addr),
			"Stale IPv4 address in re-used config");
	zassert_is_null(net_if_ipv4_maddr_lookup(&maddr, &tmp),
			"Stale IPv4 multicast address in re-used config");
	zassert_equal(net_if_ipv4_get_ttl(iface3), CONFIG_NET_INITIAL_TTL,
		      "Stale TTL in re-used config");

	net_if_up(iface3);
}

ZTEST(net_iface, test_default_unregistered)
{
	net_if_set_default(iface3);

	zassert_equal(net_if_get_default(), iface3, "Default interface was not used");

	net_if_flag_set(iface3, NET_IF_UNREGISTERED);

	zassert_not_equal(net_if_get_default(), iface3, "Unregistered default used");

	net_if_flag_clear(iface3, NET_IF_UNREGISTERED);
	net_if_set_default(NULL);
}

ZTEST(net_iface, test_device_api_classes)
{
	const struct device *dummy_dev = net_if_get_device(iface1);
	const struct device *eth_dev = net_if_get_device(eth_iface);

	zassert_true(DEVICE_API_IS(net_if, dummy_dev));
	zassert_true(DEVICE_API_IS(dummy, dummy_dev));
	zassert_false(DEVICE_API_IS(ethernet, dummy_dev));

	zassert_true(DEVICE_API_IS(net_if, eth_dev));
	zassert_true(DEVICE_API_IS(ethernet, eth_dev));
	zassert_false(DEVICE_API_IS(dummy, eth_dev));
}

static K_SEM_DEFINE(user_entered, 0, 1);
static atomic_t user_left;

static void hold_interface(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	zassert_true(net_if_users_get(p1),
		     "Cannot use a registered interface");
	k_sem_give(&user_entered);

	k_sleep(K_MSEC(100));

	atomic_set(&user_left, 1);
	net_if_users_put(p1);
}

ZTEST(net_iface, test_users)
{
	static K_THREAD_STACK_DEFINE(user_stack, 1024);
	static struct k_thread user_thread;

	zassert_true(net_if_users_get(iface1),
		     "Cannot use a registered interface");
	zassert_equal(atomic_get(&iface1->users), 1, "Wrong number of users");
	net_if_users_put(iface1);
	zassert_equal(atomic_get(&iface1->users), 0, "Wrong number of users");

	net_if_flag_set(iface1, NET_IF_UNREGISTERED);

	zassert_false(net_if_users_get(iface1),
		      "Used an interface that is not registered");
	zassert_equal(atomic_get(&iface1->users), 0, "Wrong number of users");

	net_if_flag_clear(iface1, NET_IF_UNREGISTERED);

	atomic_set(&user_left, 0);
	k_thread_create(&user_thread, user_stack,
			K_THREAD_STACK_SIZEOF(user_stack),
			hold_interface, iface1, NULL, NULL,
			K_PRIO_PREEMPT(8), 0, K_NO_WAIT);
	zassert_equal(k_sem_take(&user_entered, K_SECONDS(1)), 0, "User did not start");

	net_if_flag_set(iface1, NET_IF_UNREGISTERED);
	net_if_users_wait(iface1);

	zassert_equal(atomic_get(&user_left), 1,
		      "Returned while the interface was in use");
	zassert_equal(atomic_get(&iface1->users), 0, "Wrong number of users");

	net_if_flag_clear(iface1, NET_IF_UNREGISTERED);
	k_thread_join(&user_thread, K_FOREVER);
}

static void count_ifaces(struct net_if *iface, void *user_data)
{
	int *count = user_data;

	(*count)++;
}

ZTEST(net_iface, test_hotpluggable)
{
	struct net_if *nodev = NET_IF_GET(hotplug_dev_nodev, 0);
	struct net_if *hotplug = NET_IF_GET(hotplug_dev, 0);
	int count = 0;
	int total;

	hotplug_stop_status = 0;

	NET_IFACE_COUNT(&total);

	net_if_foreach(count_ifaces, &count);

	zassert_equal(hotplug_init_count, 0, "Unregistered interface initialized");
	zassert_false(net_if_is_registered(hotplug), "Interface is registered");
	zassert_false(net_if_flag_is_set(hotplug, NET_IF_LOWER_UP), "Carrier is set");
	zassert_equal(count, total - 2, "Iterator returned an unregistered interface");
	zassert_is_null(net_if_get_by_index(net_if_get_by_iface(hotplug)),
			"Lookup returned the unregistered interface");
	zassert_equal(net_if_get_config(hotplug)->name[0], '\0', "Interface has a name");

	zassert_equal(net_if_register(nodev), -ENODEV, "Registered without device");
	zassert_false(net_if_is_registered(nodev), "Interface is registered");

	zassert_equal(net_if_register(iface1), -EALREADY, "Registered twice");

	zassert_equal(net_if_up(hotplug), -ENODEV, "Unregistered interface is up");

	zassert_equal(net_if_unregister(hotplug), -EALREADY, "Unregistered twice");

	net_if_flag_set(hotplug, NET_IF_NO_AUTO_START);

	zassert_equal(net_if_register(hotplug), 0, "Cannot register");
	zassert_equal(hotplug_init_count, 1, "Driver init did not run once");
	zassert_true(net_if_is_registered(hotplug), "Interface is not registered");
	zassert_equal(net_if_get_by_index(net_if_get_by_iface(hotplug)), hotplug,
		      "Lookup did not return the registered interface");
	zassert_not_equal(net_if_get_config(hotplug)->name[0], '\0', "No name");
	zassert_false(net_if_is_admin_up(hotplug), "Interface is up without auto start");

	count = 0;
	net_if_foreach(count_ifaces, &count);
	zassert_equal(count, total - 1, "Iterator skipped the registered interface");

	zassert_equal(net_if_register(hotplug), -EALREADY, "Registered twice");
	zassert_equal(hotplug_init_count, 1, "Driver init ran again");

	zassert_equal(net_if_unregister(hotplug), 0, "Cannot unregister");
	zassert_false(net_if_is_registered(hotplug), "Interface is registered");
	zassert_equal(net_if_up(hotplug), -ENODEV, "Unregistered interface is up");
	zassert_is_null(net_if_get_by_index(net_if_get_by_iface(hotplug)),
			"Lookup returned the unregistered interface");
	zassert_equal(net_if_get_config(hotplug)->name[0], '\0', "Interface has a name");

	net_if_flag_clear(hotplug, NET_IF_NO_AUTO_START);

	zassert_equal(net_if_register(hotplug), 0, "Cannot register again");
	zassert_equal(hotplug_init_count, 2, "Driver init did not run again");

	/* The stack brings the interface up when it handles the registered event */
	zassert_equal(net_mgmt_event_barrier(), 0, "Events not delivered");
	zassert_true(net_if_is_admin_up(hotplug), "Interface is not up with auto start");

	hotplug_stop_status = -EIO;

	zassert_equal(net_if_unregister(hotplug), 0, "Cannot unregister");
	zassert_false(net_if_flag_is_set(hotplug, NET_IF_UP), "Interface is up");
	zassert_false(net_if_is_registered(hotplug), "Interface is registered");

	hotplug_stop_status = 0;
}

static uint64_t hotplug_events[8];
static size_t hotplug_event_count;

static void hotplug_event_handler(struct net_mgmt_event_callback *cb,
				  uint64_t event, struct net_if *iface)
{
	if (iface != NET_IF_GET(hotplug_dev, 0) ||
	    hotplug_event_count >= ARRAY_SIZE(hotplug_events)) {
		return;
	}

	hotplug_events[hotplug_event_count++] = event;
}

static void hotplug_events_check(const uint64_t *expected, size_t count)
{
	zassert_equal(hotplug_event_count, count, "Wrong number of events");

	for (size_t i = 0; i < count; i++) {
		zassert_equal(hotplug_events[i], expected[i], "Wrong event %zu", i);
	}
}

ZTEST(net_iface, test_hotpluggable_events)
{
	static const uint64_t no_auto_start[] = {
		NET_EVENT_IF_REGISTERED,
		NET_EVENT_IF_UNREGISTERING,
	};
	static const uint64_t auto_start[] = {
		NET_EVENT_IF_REGISTERED,
		NET_EVENT_IF_ADMIN_UP,
		NET_EVENT_IF_UNREGISTERING,
		NET_EVENT_IF_ADMIN_DOWN,
	};
	static struct net_mgmt_event_callback hotplug_event_cb;
	struct net_if *hotplug = NET_IF_GET(hotplug_dev, 0);

	zassert_false(net_if_is_registered(hotplug), "Interface is registered");

	net_mgmt_init_event_callback(&hotplug_event_cb, hotplug_event_handler,
				     NET_EVENT_IF_REGISTERED |
				     NET_EVENT_IF_UNREGISTERING |
				     NET_EVENT_IF_ADMIN_UP |
				     NET_EVENT_IF_ADMIN_DOWN);
	net_mgmt_add_event_callback(&hotplug_event_cb);

	/* The interface is never up, so unregistering raises no down event */
	hotplug_event_count = 0;
	net_if_flag_set(hotplug, NET_IF_NO_AUTO_START);

	zassert_equal(net_if_register(hotplug), 0, "Cannot register");
	zassert_equal(net_if_unregister(hotplug), 0, "Cannot unregister");

	hotplug_events_check(no_auto_start, ARRAY_SIZE(no_auto_start));

	hotplug_event_count = 0;
	net_if_flag_clear(hotplug, NET_IF_NO_AUTO_START);

	zassert_equal(net_if_register(hotplug), 0, "Cannot register");
	zassert_equal(net_mgmt_event_barrier(), 0, "Events not delivered");
	zassert_equal(net_if_unregister(hotplug), 0, "Cannot unregister");

	hotplug_events_check(auto_start, ARRAY_SIZE(auto_start));

	net_mgmt_del_event_callback(&hotplug_event_cb);
}

static struct net_pkt *alloc_rx_pkt(void)
{
	static const uint8_t data[] = { 't', 'e', 's', 't', '\0' };
	struct net_pkt *pkt;

	pkt = net_pkt_rx_alloc_with_buffer(iface1, sizeof(data), NET_AF_UNSPEC,
					   0, K_FOREVER);
	zassert_not_null(pkt, "Cannot allocate pkt");
	zassert_equal(net_pkt_write(pkt, data, sizeof(data)), 0,
		      "Cannot write pkt");

	return pkt;
}

ZTEST(net_iface, test_recv_data_users)
{
	struct net_pkt *pkt;
	atomic_val_t users;
	int ret;

	pkt = alloc_rx_pkt();

	/* Keep the RX thread from running, so that the packet stays queued. */
	k_sched_lock();
	ret = net_recv_data(iface1, pkt);
	users = atomic_get(&iface1->users);
	k_sched_unlock();

	zassert_equal(ret, 0, "Cannot receive data (%d)", ret);

	/* The scheduler lock does not stop a thread on another CPU. Without an
	 * RX thread the packet is processed before net_recv_data() returns.
	 */
	if (!IS_ENABLED(CONFIG_SMP)) {
		zassert_equal(users, CONFIG_NET_TC_RX_COUNT > 0 ? 1 : 0,
			      "Wrong number of users while the packet is queued");
	}

	/* The RX thread uses the interface while it processes the packet, so
	 * give it time to finish.
	 */
	k_msleep(WAIT_TIME);

	zassert_equal(atomic_get(&iface1->users), 0, "Wrong number of users");

	pkt = alloc_rx_pkt();
	net_if_flag_set(iface1, NET_IF_UNREGISTERED);
	ret = net_recv_data(iface1, pkt);
	net_if_flag_clear(iface1, NET_IF_UNREGISTERED);

	zassert_equal(ret, -ENETDOWN, "Received data (%d)", ret);
	zassert_equal(atomic_get(&iface1->users), 0, "Wrong number of users");

	net_pkt_unref(pkt);
}

ZTEST(net_iface, test_process_rx_users)
{
	struct net_pkt *pkt;

	pkt = alloc_rx_pkt();
	net_pkt_ref(pkt);

	net_if_flag_set(iface1, NET_IF_UNREGISTERED);
	net_process_rx_packet(pkt);
	net_if_flag_clear(iface1, NET_IF_UNREGISTERED);

	zassert_equal(atomic_get(&pkt->atomic_ref), 1, "Pkt was not dropped");
	zassert_equal(atomic_get(&iface1->users), 0, "Wrong number of users");

	net_pkt_unref(pkt);

	net_process_rx_packet(alloc_rx_pkt());
	zassert_equal(atomic_get(&iface1->users), 0, "Wrong number of users");
}

static struct net_pkt *alloc_tx_pkt(struct net_if *iface)
{
	static const uint8_t data[] = { 't', 'e', 's', 't', '\0' };
	struct net_pkt *pkt;

	pkt = net_pkt_alloc_with_buffer(iface, sizeof(data), NET_AF_UNSPEC, 0,
					K_FOREVER);
	zassert_not_null(pkt, "Cannot allocate pkt");
	zassert_equal(net_pkt_write(pkt, data, sizeof(data)), 0,
		      "Cannot write pkt");
	net_pkt_cursor_init(pkt);

	return pkt;
}

ZTEST(net_iface, test_send_data_users)
{
	struct net_pkt *pkt;
	atomic_val_t users;
	int ret;

	pkt = alloc_tx_pkt(iface1);
	net_if_flag_set(iface1, NET_IF_UNREGISTERED);
	ret = net_send_data(pkt);
	net_if_flag_clear(iface1, NET_IF_UNREGISTERED);

	zassert_true(ret < 0, "Sent data (%d)", ret);
	zassert_not_equal(k_sem_take(&wait_data, K_MSEC(WAIT_TIME)), 0,
			  "Driver was called");
	zassert_equal(atomic_get(&iface1->users), 0, "Wrong number of users");

	net_pkt_unref(pkt);

	pkt = alloc_tx_pkt(iface1);

	/* Keep the TX thread from running, so that the packet stays queued. */
	k_sched_lock();
	ret = net_send_data(pkt);
	users = atomic_get(&iface1->users);
	k_sched_unlock();

	zassert_equal(ret, 0, "Cannot send data (%d)", ret);

	/* The scheduler lock does not stop a thread on another CPU. Without a
	 * TX thread the packet is sent before net_send_data() returns.
	 */
	if (!IS_ENABLED(CONFIG_SMP)) {
		zassert_equal(users, CONFIG_NET_TC_TX_COUNT > 0 ? 1 : 0,
			      "Wrong number of users while the packet is queued");
	}

	zassert_equal(k_sem_take(&wait_data, K_MSEC(WAIT_TIME)), 0,
		      "Driver was not called");

	/* The TX thread uses the interface until it has sent the packet. */
	k_msleep(WAIT_TIME);

	zassert_equal(atomic_get(&iface1->users), 0, "Wrong number of users");
}

ZTEST(net_iface, test_queue_tx_users)
{
	struct net_pkt *pkt;

	pkt = alloc_tx_pkt(iface1);
	net_pkt_ref(pkt);

	net_if_flag_set(iface1, NET_IF_UNREGISTERED);
	net_if_try_queue_tx(iface1, pkt, K_NO_WAIT);
	net_if_flag_clear(iface1, NET_IF_UNREGISTERED);

	zassert_equal(atomic_get(&pkt->atomic_ref), 1, "Pkt was not dropped");
	zassert_not_equal(k_sem_take(&wait_data, K_MSEC(WAIT_TIME)), 0,
			  "Driver was called");
	zassert_equal(atomic_get(&iface1->users), 0, "Wrong number of users");

	net_pkt_unref(pkt);
}

ZTEST(net_iface, test_process_tx_users)
{
	struct net_pkt *pkt;

	pkt = alloc_tx_pkt(iface1);
	net_pkt_ref(pkt);

	net_if_flag_set(iface1, NET_IF_UNREGISTERED);
	net_process_tx_packet(pkt);
	net_if_flag_clear(iface1, NET_IF_UNREGISTERED);

	zassert_equal(atomic_get(&pkt->atomic_ref), 1, "Pkt was not dropped");
	zassert_not_equal(k_sem_take(&wait_data, K_NO_WAIT), 0,
			  "Driver was called");
	zassert_equal(atomic_get(&iface1->users), 0, "Wrong number of users");

	net_pkt_unref(pkt);
}

static K_SEM_DEFINE(hotplug_returned, 0, 1);
static K_THREAD_STACK_ARRAY_DEFINE(hotplug_stack, 2, 1024);
static struct k_thread hotplug_thread[2];
static int hotplug_ret[2];

static void hotplug_start(int idx, k_thread_entry_t fn, void *arg)
{
	k_thread_create(&hotplug_thread[idx], hotplug_stack[idx],
			K_THREAD_STACK_SIZEOF(hotplug_stack[idx]), fn, arg,
			NULL, NULL, K_PRIO_PREEMPT(8), 0, K_NO_WAIT);
}

static void hotplug_send_fn(void *p1, void *p2, void *p3)
{
	hotplug_ret[0] = net_send_data(p1);
}

static void hotplug_register_fn(void *p1, void *p2, void *p3)
{
	hotplug_ret[0] = net_if_register(p1);
}

static void hotplug_unregister_fn(void *p1, void *p2, void *p3)
{
	hotplug_ret[1] = net_if_unregister(p1);
	k_sem_give(&hotplug_returned);
}

ZTEST(net_iface, test_hotpluggable_unregister_waits)
{
	struct net_if *hotplug = NET_IF_GET(hotplug_dev, 0);
	struct net_pkt *pkt;

	zassert_equal(net_if_register(hotplug), 0, "Cannot register");
	net_if_carrier_on(hotplug);

	pkt = alloc_tx_pkt(hotplug);
	hotplug_block_send = true;
	hotplug_start(0, hotplug_send_fn, pkt);

	zassert_equal(k_sem_take(&hotplug_entered, K_SECONDS(1)), 0,
		      "Driver was not called");

	hotplug_start(1, hotplug_unregister_fn, hotplug);

	/* The packet in the driver keeps the interface in use */
	zassert_not_equal(k_sem_take(&hotplug_returned, K_MSEC(WAIT_TIME)), 0,
			  "Unregistered while the interface was in use");
	zassert_false(net_if_is_registered(hotplug), "Interface is registered");
	zassert_false(net_if_users_get(hotplug),
		      "Used an interface that is not registered");

	k_sem_give(&hotplug_release);

	zassert_equal(k_sem_take(&hotplug_returned, K_SECONDS(1)), 0,
		      "Unregister did not return");
	zassert_equal(hotplug_ret[0], 0, "Cannot send data (%d)", hotplug_ret[0]);
	zassert_equal(hotplug_ret[1], 0, "Cannot unregister (%d)", hotplug_ret[1]);
	zassert_equal(atomic_get(&hotplug->users), 0, "Wrong number of users");

	hotplug_block_send = false;
	zassert_equal(k_thread_join(&hotplug_thread[0], K_SECONDS(1)), 0,
		      "Send did not end");
	zassert_equal(k_thread_join(&hotplug_thread[1], K_SECONDS(1)), 0,
		      "Unregister did not end");
}

ZTEST(net_iface, test_hotpluggable_serialized)
{
	struct net_if *hotplug = NET_IF_GET(hotplug_dev, 0);

	hotplug_block_init = true;
	hotplug_start(0, hotplug_register_fn, hotplug);

	zassert_equal(k_sem_take(&hotplug_entered, K_SECONDS(1)), 0,
		      "Driver was not called");

	hotplug_start(1, hotplug_unregister_fn, hotplug);

	/* Without the lock the interface would count as not registered */
	zassert_not_equal(k_sem_take(&hotplug_returned, K_MSEC(WAIT_TIME)), 0,
			  "Unregistered while the interface was registering");

	k_sem_give(&hotplug_release);

	zassert_equal(k_sem_take(&hotplug_returned, K_SECONDS(1)), 0,
		      "Unregister did not return");
	zassert_equal(hotplug_ret[0], 0, "Cannot register (%d)", hotplug_ret[0]);
	zassert_equal(hotplug_ret[1], 0, "Cannot unregister (%d)", hotplug_ret[1]);
	zassert_false(net_if_is_registered(hotplug), "Interface is registered");

	hotplug_block_init = false;
	zassert_equal(k_thread_join(&hotplug_thread[0], K_SECONDS(1)), 0,
		      "Register did not end");
	zassert_equal(k_thread_join(&hotplug_thread[1], K_SECONDS(1)), 0,
		      "Unregister did not end");
}

static K_SEM_DEFINE(hotplug_called, 0, 2);

static void hotplug_deadlock_handler(struct net_mgmt_event_callback *cb,
				     uint64_t event, struct net_if *iface)
{
	if (iface != NET_IF_GET(hotplug_dev, 0)) {
		return;
	}

	if (event == NET_EVENT_IF_REGISTERED) {
		hotplug_ret[0] = net_if_unregister(iface);
	} else {
		hotplug_ret[1] = net_if_register(iface);
	}

	k_sem_give(&hotplug_called);
}

ZTEST(net_iface, test_hotpluggable_callback)
{
	static struct net_mgmt_event_callback hotplug_deadlock_cb;
	struct net_if *hotplug = NET_IF_GET(hotplug_dev, 0);

	net_mgmt_init_event_callback(&hotplug_deadlock_cb, hotplug_deadlock_handler,
				     NET_EVENT_IF_REGISTERED |
				     NET_EVENT_IF_UNREGISTERING);
	net_mgmt_add_event_callback(&hotplug_deadlock_cb);

	zassert_equal(net_if_register(hotplug), 0, "Cannot register");
	zassert_equal(net_if_unregister(hotplug), 0, "Cannot unregister");

	zassert_equal(k_sem_take(&hotplug_called, K_MSEC(WAIT_TIME)), 0,
		      "No registered event");
	zassert_equal(k_sem_take(&hotplug_called, K_MSEC(WAIT_TIME)), 0,
		      "No unregistering event");
	zassert_equal(hotplug_ret[0], -EDEADLK, "Unregistered from a callback (%d)",
		      hotplug_ret[0]);
	zassert_equal(hotplug_ret[1], -EDEADLK, "Registered from a callback (%d)",
		      hotplug_ret[1]);

	net_mgmt_del_event_callback(&hotplug_deadlock_cb);
}

static int hotplug_recv_status;
static struct net_pkt *hotplug_recv_pkt;

static void hotplug_recv_cb(struct net_context *context, struct net_pkt *pkt,
			    union net_ip_header *ip_hdr,
			    union net_proto_header *proto_hdr,
			    int status, void *user_data)
{
	hotplug_recv_status = status;
	hotplug_recv_pkt = pkt;
	k_sem_give(&hotplug_called);
}

ZTEST(net_iface, test_hotpluggable_context_wakeup)
{
	struct net_if *hotplug = NET_IF_GET(hotplug_dev, 0);
	struct net_context *context;

	zassert_equal(net_if_register(hotplug), 0, "Cannot register");
	zassert_equal(net_context_get(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP, &context),
		      0, "Cannot get a context");
	net_context_bind_iface(context, hotplug);
	zassert_equal(net_context_recv(context, hotplug_recv_cb, K_NO_WAIT, NULL), 0,
		      "Cannot receive");

	hotplug_recv_status = 0;
	hotplug_recv_pkt = NULL;
	k_sem_reset(&hotplug_called);

	zassert_equal(net_if_unregister(hotplug), 0, "Cannot unregister");

	zassert_equal(k_sem_take(&hotplug_called, K_MSEC(WAIT_TIME)), 0,
		      "The receive callback did not run");
	zassert_equal(hotplug_recv_status, -ENODEV, "Wrong status (%d)", hotplug_recv_status);
	zassert_is_null(hotplug_recv_pkt, "The callback got a packet");

	net_context_put(context);
}

ZTEST_SUITE(net_iface, NULL, iface_setup, NULL, NULL, iface_teardown);

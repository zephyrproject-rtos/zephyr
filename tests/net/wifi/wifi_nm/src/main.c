/* main.c - Application main entry point */

/*
 * Copyright (c) 2023 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define NET_LOG_LEVEL CONFIG_NET_L2_ETHERNET_LOG_LEVEL

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(net_test, NET_LOG_LEVEL);

#include <zephyr/types.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <errno.h>
#include <zephyr/sys/printk.h>
#include <zephyr/linker/sections.h>
#include <zephyr/random/random.h>

#include <zephyr/ztest.h>

#include <zephyr/net/net_if.h>
#include <zephyr/net/net_event.h>
#include <zephyr/net/wifi_mgmt.h>
#include <zephyr/net/wifi_nm.h>
#include <zephyr/net/dhcpv4.h>
#include <zephyr/net/net_offload.h>

#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
#define DBG(fmt, ...) printk(fmt, ##__VA_ARGS__)
#else
#define DBG(fmt, ...)
#endif

struct wifi_drv_context {
	struct net_if *iface;
	uint8_t mac_addr[6];
	enum ethernet_if_types eth_if_type;
};

static struct wifi_drv_context wifi_context;

bool wifi_nm_op_called;
bool wifi_offload_op_called;

static void wifi_iface_init(struct net_if *iface)
{
	const struct device *dev = net_if_get_device(iface);
	struct wifi_drv_context *context = dev->data;

	net_if_set_link_addr(iface, context->mac_addr,
			     sizeof(context->mac_addr),
			     NET_LINK_ETHERNET);

	net_eth_set_if_type_wifi(iface);

	ethernet_init(iface);
}

static int wifi_scan(const struct device *dev, struct net_if *iface,
		     struct wifi_scan_params *params, scan_result_cb_t cb)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(iface);
	ARG_UNUSED(params);
	ARG_UNUSED(cb);

	wifi_offload_op_called = true;

	return 0;
}

static struct wifi_mgmt_ops wifi_mgmt_api = {
	.scan		= wifi_scan,
};

#if defined(CONFIG_WIFI_USE_NATIVE_NETWORKING)
static DEVICE_API(wifi_native, api_funcs) = {
#else
static DEVICE_API(wifi_offload, api_funcs) = {
#endif
	.wifi_iface.iface_api.init = wifi_iface_init,
	.wifi_mgmt_api = &wifi_mgmt_api,
};

static void generate_mac(uint8_t *mac_addr)
{
	/* 00-00-5E-00-53-xx Documentation RFC 7042 */
	mac_addr[0] = 0x00;
	mac_addr[1] = 0x00;
	mac_addr[2] = 0x5E;
	mac_addr[3] = 0x00;
	mac_addr[4] = 0x53;
	mac_addr[5] = sys_rand8_get();
}

static int wifi_init(const struct device *dev)
{
	struct wifi_drv_context *context = dev->data;

	context->eth_if_type = L2_ETH_IF_TYPE_WIFI;

	generate_mac(context->mac_addr);

	return 0;
}

ETH_NET_DEVICE_INIT(wlan0, "wifi_test",
		    wifi_init, NULL,
		    &wifi_context, NULL, CONFIG_ETH_INIT_PRIORITY,
		    &api_funcs, NET_ETH_MTU);

static int wifi_nm_scan(const struct device *dev, struct net_if *iface,
			struct wifi_scan_params *params, scan_result_cb_t cb)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(iface);
	ARG_UNUSED(params);
	ARG_UNUSED(cb);

	wifi_nm_op_called = true;

	return 0;
}

static struct wifi_mgmt_ops wifi_nm_test_ops = {
	.scan		= wifi_nm_scan,
};

DEFINE_WIFI_NM_INSTANCE(test, &wifi_nm_test_ops);

static int request_scan(void)
{
	struct net_if *iface = net_if_get_first_wifi();

	if (net_mgmt(NET_REQUEST_WIFI_SCAN, iface, NULL, 0)) {
		printk("Scan request failed\n");

		return -ENOEXEC;
	}

	return 0;
}

ZTEST(net_wifi, test_wifi_offload)
{

	int ret;
#ifdef CONFIG_WIFI_NM
	struct wifi_nm_instance *nm = wifi_nm_get_instance("test");

	if (wifi_nm_get_instance_iface(net_if_get_first_wifi())) {
		ret = wifi_nm_unregister_mgd_iface(nm, net_if_get_first_wifi());
		zassert_equal(ret, 0, "Failed to unregister managed interface");
	}
#endif /* CONFIG_WIFI_NM */

	ret = request_scan();
	zassert_equal(ret, 0, "Scan request failed");
	zassert_true(wifi_offload_op_called, "Scan callback not called");
}

ZTEST(net_wifi, test_wifi_nm_managed)
{

	int ret;
	struct wifi_nm_instance *nm = wifi_nm_get_instance("test");

	zassert_equal(nm->ops, &wifi_nm_test_ops,
		      "Invalid wifi nm ops");

	/* Offload: in presence of registered NM but with no managed
	 *          interfaces.
	 */
	ret = request_scan();
	zassert_equal(ret, 0, "Scan request failed");
	zassert_true(wifi_offload_op_called, "Scan callback not called");

	ret = wifi_nm_register_mgd_iface(nm, net_if_get_first_wifi());
	zassert_equal(ret, 0, "Failed to register managed interface");

	zassert_equal(nm->ops, &wifi_nm_test_ops,
		      "Invalid wifi nm ops");

	ret = request_scan();
	zassert_equal(ret, 0, "Scan request failed");
	zassert_true(wifi_nm_op_called, "Scan callback not called");
}

ZTEST(net_wifi, test_auto_dhcp_starts_on_successful_connect)
{
	struct net_if *iface = net_if_get_first_wifi();

	zassert_not_null(iface, "Wi-Fi interface not available");
	zassert_equal(iface->config.dhcpv4.state, NET_DHCPV4_DISABLED,
		      "DHCPv4 should be disabled before a successful connection");

	wifi_mgmt_raise_connect_result_event(iface, WIFI_STATUS_CONN_SUCCESS);

	if (IS_ENABLED(CONFIG_WIFI_STA_AUTO_DHCPV4)) {
		zassert_not_equal(iface->config.dhcpv4.state, NET_DHCPV4_DISABLED,
				  "Successful Wi-Fi connection did not start DHCPv4");
	} else {
		zassert_equal(iface->config.dhcpv4.state, NET_DHCPV4_DISABLED,
			      "Automatic DHCP started with the option disabled");
	}

	net_dhcpv4_stop(iface);
}

ZTEST(net_wifi, test_auto_dhcp_does_not_start_on_failed_connect)
{
	struct net_if *iface = net_if_get_first_wifi();

	zassert_not_null(iface, "Wi-Fi interface not available");
	net_dhcpv4_stop(iface);

	wifi_mgmt_raise_connect_result_event(iface, WIFI_STATUS_CONN_FAIL);

	zassert_equal(iface->config.dhcpv4.state, NET_DHCPV4_DISABLED,
		      "Failed Wi-Fi connection unexpectedly started DHCPv4");
}

static int offloaded_socket(int family, int type, int proto)
{
	ARG_UNUSED(family);
	ARG_UNUSED(type);
	ARG_UNUSED(proto);

	return -ENOTSUP;
}

ZTEST(net_wifi, test_auto_dhcp_skips_socket_offloaded_interface)
{
	struct net_if *iface = net_if_get_first_wifi();
	enum net_dhcpv4_state state;

	net_dhcpv4_stop(iface);
	net_if_socket_offload_set(iface, offloaded_socket);
	zassert_true(net_if_is_offloaded(iface));

	wifi_mgmt_raise_connect_result_event(iface, WIFI_STATUS_CONN_SUCCESS);

	/* Restore the fixture before asserting so other cases remain independent. */
	state = iface->config.dhcpv4.state;
	net_if_socket_offload_set(iface, NULL);
	net_dhcpv4_stop(iface);
	zassert_equal(state, NET_DHCPV4_DISABLED, "Firmware-managed interface started native DHCP");
}

ZTEST(net_wifi, test_auto_dhcp_repeated_connect_preserves_client)
{
	struct net_if *iface = net_if_get_first_wifi();

	net_dhcpv4_stop(iface);
	wifi_mgmt_raise_connect_result_event(iface, WIFI_STATUS_CONN_SUCCESS);
	iface->config.dhcpv4.xid = 0x12345678U;
	wifi_mgmt_raise_connect_result_event(iface, WIFI_STATUS_CONN_SUCCESS);
	zassert_equal(iface->config.dhcpv4.xid, 0x12345678U,
		      "Repeated connection restarted the active client");
	net_dhcpv4_stop(iface);
}

ZTEST(net_wifi, test_auto_dhcp_skips_ip_offloaded_interface)
{
	struct net_if *iface = net_if_get_first_wifi();
	enum net_dhcpv4_state state;
	struct net_offload offload = {0};

	net_dhcpv4_stop(iface);
	net_if_offload_set(iface, &offload);
	zassert_true(net_if_is_offloaded(iface));

	wifi_mgmt_raise_connect_result_event(iface, WIFI_STATUS_CONN_SUCCESS);

	state = iface->config.dhcpv4.state;
	net_if_offload_set(iface, NULL);
	net_dhcpv4_stop(iface);
	zassert_equal(state, NET_DHCPV4_DISABLED, "IP-offloaded interface started native DHCP");
}

static K_SEM_DEFINE(roam_event_sem, 0, 1);
static K_SEM_DEFINE(attachment_event_sem, 0, 1);

static struct net_if *received_roam_iface;
static struct net_if *received_attachment_iface;
static size_t received_roam_length;
static size_t received_attachment_length;
static bool received_roam_valid;
static atomic_t roam_event_order;
static atomic_t attachment_event_order;
static atomic_t event_order;
static struct wifi_sta_roam_info received_roam;

static const uint8_t new_bssid[WIFI_MAC_ADDR_LEN] = { 2, 0, 0, 0, 0, 1 };

static void roam_event_handler(uint64_t event, struct net_if *iface, void *info,
			       size_t info_length, void *user_data)
{
	ARG_UNUSED(user_data);

	if (event == NET_EVENT_WIFI_STA_ROAMED) {
		const struct wifi_sta_roam_info *roam = info;

		received_roam_iface = iface;
		received_roam_length = info_length;
		received_roam_valid = (roam != NULL && info_length == sizeof(*roam));
		if (received_roam_valid) {
			memcpy(&received_roam, roam, sizeof(received_roam));
		}
		atomic_set(&roam_event_order, atomic_inc(&event_order) + 1);
		k_sem_give(&roam_event_sem);
	} else if (event == NET_EVENT_IF_ATTACHMENT_CHANGED) {
		atomic_set(&attachment_event_order, atomic_inc(&event_order) + 1);
		received_attachment_iface = iface;
		received_attachment_length = info_length;
		k_sem_give(&attachment_event_sem);
	}
}

NET_MGMT_REGISTER_EVENT_HANDLER(wifi_roam_event, NET_EVENT_WIFI_STA_ROAMED,
				roam_event_handler, NULL);
NET_MGMT_REGISTER_EVENT_HANDLER(wifi_attachment_event, NET_EVENT_IF_ATTACHMENT_CHANGED,
				roam_event_handler, NULL);

ZTEST(net_wifi, test_wifi_sta_roamed)
{
	struct net_if *iface = net_if_get_first_wifi();

	zassert_not_null(iface);
	zassert_true(net_if_is_up(iface));
	atomic_clear(&event_order);
	atomic_clear(&roam_event_order);
	atomic_clear(&attachment_event_order);
	wifi_mgmt_sta_roamed(iface, new_bssid);
	zassert_ok(k_sem_take(&roam_event_sem, K_SECONDS(1)));
	zassert_ok(k_sem_take(&attachment_event_sem, K_SECONDS(1)));
	zassert_equal_ptr(received_roam_iface, iface);
	zassert_equal(received_roam_length, sizeof(received_roam));
	zassert_true(received_roam_valid);
	zassert_mem_equal(received_roam.bssid, new_bssid, sizeof(new_bssid));
	zassert_equal_ptr(received_attachment_iface, iface);
	zassert_equal(received_attachment_length, 0);
	zassert_true(atomic_get(&roam_event_order) < atomic_get(&attachment_event_order),
		     "Attachment event preceded the roam event");
	zassert_true(net_if_is_up(iface));
}

ZTEST(net_wifi, test_wifi_sta_roamed_while_dormant)
{
	struct net_if *iface = net_if_get_first_wifi();

	zassert_not_null(iface);
	net_if_dormant_on(iface);
	zassert_false(net_if_is_up(iface));
	wifi_mgmt_sta_roamed(iface, new_bssid);
	zassert_ok(k_sem_take(&roam_event_sem, K_SECONDS(1)));
	zassert_true(received_roam_valid);
	zassert_equal_ptr(received_roam_iface, iface);
	zassert_equal(received_roam_length, sizeof(received_roam));
	zassert_mem_equal(received_roam.bssid, new_bssid, sizeof(new_bssid));
	net_if_dormant_off(iface);
	zassert_equal(k_sem_take(&attachment_event_sem, K_MSEC(1100)), -EAGAIN);
}

ZTEST(net_wifi, test_auto_dhcp_initial_delay)
{
	struct net_if *iface = net_if_get_first_wifi();
	uint32_t delay;

	net_dhcpv4_stop(iface);
	memset(&iface->config.dhcpv4.requested_ip, 0, sizeof(iface->config.dhcpv4.requested_ip));
	wifi_mgmt_raise_connect_result_event(iface, WIFI_STATUS_CONN_SUCCESS);
	delay = iface->config.dhcpv4.request_time;

	if (IS_ENABLED(CONFIG_WIFI_STA_AUTO_DHCPV4)) {
		zassert_equal(iface->config.dhcpv4.state, NET_DHCPV4_INIT);
		zassert_between_inclusive(delay, 1U, CONFIG_NET_DHCPV4_INITIAL_DELAY_MAX);
	} else {
		zassert_equal(iface->config.dhcpv4.state, NET_DHCPV4_DISABLED);
	}

	net_dhcpv4_stop(iface);
}

ZTEST(net_wifi, test_reconnect_hint_skips_initial_delay)
{
	struct net_if *iface = net_if_get_first_wifi();
	struct net_in_addr requested;
	uint32_t delay;
	enum net_dhcpv4_state state;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_DHCPV4_INIT_REBOOT);
	net_dhcpv4_stop(iface);
	zassert_ok(net_addr_pton(NET_AF_INET, "192.0.2.10", &requested));
	zassert_ok(net_dhcpv4_set_reboot_hint(iface, &requested));
	net_dhcpv4_start(iface);
	delay = iface->config.dhcpv4.request_time;
	state = iface->config.dhcpv4.state;
	net_dhcpv4_stop(iface);

	zassert_equal(state, NET_DHCPV4_INIT_REBOOT);
	zassert_equal(delay, 0U, "INIT-REBOOT acquired the initial DISCOVER delay");
}

ZTEST_SUITE(net_wifi, NULL, NULL, NULL, NULL, NULL);

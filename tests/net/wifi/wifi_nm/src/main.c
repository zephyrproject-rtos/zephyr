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

#define ROAM_EVENTS 4

static K_SEM_DEFINE(roam_event_sem, 0, ROAM_EVENTS);
static K_SEM_DEFINE(attachment_event_sem, 0, ROAM_EVENTS);

static struct net_if *received_roam_iface;
static struct net_if *received_attachment_iface;
static size_t received_attachment_length;
static bool attachment_requested_first;
static atomic_t invalid_roam_events;
static atomic_t roam_event_count;
static atomic_t attachment_event_count;
static atomic_t roam_event_order;
static atomic_t attachment_event_order;
static atomic_t event_order;
static struct wifi_sta_roam_info received_roam[ROAM_EVENTS];

static const uint8_t new_bssid[WIFI_MAC_ADDR_LEN] = {2, 0, 0, 0, 0, 1};

static void roam_event_handler(uint64_t event, struct net_if *iface, void *info, size_t info_length,
			       void *user_data)
{
	ARG_UNUSED(user_data);

	if (event == NET_EVENT_WIFI_STA_ROAMED) {
		atomic_val_t index = atomic_inc(&roam_event_count);

		received_roam_iface = iface;
		attachment_requested_first =
			iface->attachment_pending || iface->attachment_notified;
		if (info == NULL || info_length != sizeof(received_roam[0]) ||
		    index >= ROAM_EVENTS) {
			atomic_inc(&invalid_roam_events);
		} else {
			memcpy(&received_roam[index], info, sizeof(received_roam[index]));
		}
		atomic_set(&roam_event_order, atomic_inc(&event_order) + 1);
		k_sem_give(&roam_event_sem);
	} else if (event == NET_EVENT_IF_ATTACHMENT_CHANGED) {
		atomic_inc(&attachment_event_count);
		atomic_set(&attachment_event_order, atomic_inc(&event_order) + 1);
		received_attachment_iface = iface;
		received_attachment_length = info_length;
		k_sem_give(&attachment_event_sem);
	}
}

NET_MGMT_REGISTER_EVENT_HANDLER(wifi_roam_event, NET_EVENT_WIFI_STA_ROAMED, roam_event_handler,
				NULL);
NET_MGMT_REGISTER_EVENT_HANDLER(wifi_attachment_event, NET_EVENT_IF_ATTACHMENT_CHANGED,
				roam_event_handler, NULL);

/* Return the operational Wi-Fi interface with no attachment report on record. */
static struct net_if *roam_test_setup(void)
{
	struct net_if *iface = net_if_get_first_wifi();

	zassert_not_null(iface);
	/* Taking the link down drops a report that is still waiting. */
	net_if_dormant_on(iface);
	net_if_dormant_off(iface);
	zassert_true(net_if_is_up(iface));

	net_if_lock(iface);
	iface->attachment_notified = false;
	net_if_unlock(iface);

	atomic_clear(&invalid_roam_events);
	atomic_clear(&roam_event_count);
	atomic_clear(&attachment_event_count);
	atomic_clear(&event_order);
	atomic_clear(&roam_event_order);
	atomic_clear(&attachment_event_order);
	k_sem_reset(&roam_event_sem);
	k_sem_reset(&attachment_event_sem);

	return iface;
}

/* A report is either waiting or has been notified, however the worker runs. */
static bool attachment_reported(struct net_if *iface)
{
	bool reported;

	net_if_lock(iface);
	reported = iface->attachment_pending || iface->attachment_notified;
	net_if_unlock(iface);

	return reported;
}

static void expect_roam_event(struct net_if *iface, const uint8_t *bssid, size_t index)
{
	zassert_ok(k_sem_take(&roam_event_sem, K_SECONDS(1)), "No roam event");
	zassert_equal(atomic_get(&invalid_roam_events), 0);
	zassert_equal(atomic_get(&roam_event_count), index + 1);
	zassert_equal_ptr(received_roam_iface, iface);
	zassert_mem_equal(received_roam[index].bssid, bssid, WIFI_MAC_ADDR_LEN);
}

static void expect_roam_event_only(struct net_if *iface)
{
	expect_roam_event(iface, new_bssid, 0);
	zassert_false(attachment_reported(iface), "Attachment change was reported");
	zassert_equal(k_sem_take(&attachment_event_sem, K_MSEC(50)), -EAGAIN);
	zassert_equal(atomic_get(&roam_event_count), 1);
}

ZTEST(net_wifi, test_wifi_sta_roamed)
{
	struct net_if *iface = roam_test_setup();

	wifi_mgmt_sta_roamed(iface, new_bssid, true);
	expect_roam_event(iface, new_bssid, 0);
	zassert_ok(k_sem_take(&attachment_event_sem, K_SECONDS(1)));
	zassert_equal_ptr(received_attachment_iface, iface);
	zassert_equal(received_attachment_length, 0);
	zassert_true(atomic_get(&roam_event_order) < atomic_get(&attachment_event_order),
		     "Attachment event preceded the roam event");
	/* The handler runs inside the report only if events are direct. */
	zassert_false(IS_ENABLED(CONFIG_NET_MGMT_EVENT_DIRECT) && attachment_requested_first,
		      "Attachment change was requested before the roam event");
	zassert_true(net_if_is_up(iface));
}

ZTEST(net_wifi, test_wifi_sta_roamed_before_dormant_off)
{
	struct net_if *iface = roam_test_setup();

	net_if_dormant_on(iface);
	wifi_mgmt_sta_roamed(iface, new_bssid, false);
	net_if_dormant_off(iface);
	expect_roam_event_only(iface);
}

/* The interface is up again when the roam is reported, which says nothing about
 * the link having stayed up.
 */
ZTEST(net_wifi, test_wifi_sta_roamed_after_dormant_off)
{
	struct net_if *iface = roam_test_setup();

	net_if_dormant_on(iface);
	net_if_dormant_off(iface);
	zassert_true(net_if_is_up(iface));
	wifi_mgmt_sta_roamed(iface, new_bssid, false);
	expect_roam_event_only(iface);
}

/* The caller cannot override the state of an interface that is down. */
ZTEST(net_wifi, test_wifi_sta_roamed_link_up_claim_while_dormant)
{
	struct net_if *iface = roam_test_setup();

	net_if_dormant_on(iface);
	wifi_mgmt_sta_roamed(iface, new_bssid, true);
	net_if_dormant_off(iface);
	expect_roam_event_only(iface);
}

/* The user takes the interface down and up while the station is between access
 * points. The roam itself kept the link, so the new access point is reported.
 */
ZTEST(net_wifi, test_wifi_sta_roamed_after_admin_down_up)
{
	struct net_if *iface = roam_test_setup();

	zassert_ok(net_if_down(iface));
	zassert_ok(net_if_up(iface));
	zassert_true(net_if_is_up(iface));
	wifi_mgmt_sta_roamed(iface, new_bssid, true);
	expect_roam_event(iface, new_bssid, 0);
	zassert_ok(k_sem_take(&attachment_event_sem, K_SECONDS(1)));
	zassert_equal(atomic_get(&attachment_event_count), 1);
}

ZTEST(net_wifi, test_wifi_sta_roamed_repeatedly)
{
	static const uint8_t bssids[][WIFI_MAC_ADDR_LEN] = {
		{2, 0, 0, 0, 0, 1},
		{2, 0, 0, 0, 0, 2},
		{2, 0, 0, 0, 0, 3},
	};
	struct net_if *iface = roam_test_setup();

	wifi_mgmt_sta_roamed(iface, bssids[0], true);
	expect_roam_event(iface, bssids[0], 0);
	zassert_ok(k_sem_take(&attachment_event_sem, K_SECONDS(1)));

	/* Every roam has its event, and the attachment reports are combined. */
	wifi_mgmt_sta_roamed(iface, bssids[1], true);
	expect_roam_event(iface, bssids[1], 1);
	wifi_mgmt_sta_roamed(iface, bssids[2], true);
	expect_roam_event(iface, bssids[2], 2);
	zassert_ok(k_sem_take(&attachment_event_sem, K_MSEC(1100)));
	zassert_equal(k_sem_take(&attachment_event_sem, K_MSEC(1100)), -EAGAIN);
	zassert_equal(atomic_get(&attachment_event_count), 2);
}

ZTEST(net_wifi, test_wifi_sta_roamed_drops_pending_attachment)
{
	struct net_if *iface = roam_test_setup();

	wifi_mgmt_sta_roamed(iface, new_bssid, true);
	expect_roam_event(iface, new_bssid, 0);
	zassert_ok(k_sem_take(&attachment_event_sem, K_SECONDS(1)));

	/* This report waits for the interval, and the next roam takes the link down. */
	wifi_mgmt_sta_roamed(iface, new_bssid, true);
	expect_roam_event(iface, new_bssid, 1);
	net_if_dormant_on(iface);
	net_if_dormant_off(iface);
	wifi_mgmt_sta_roamed(iface, new_bssid, false);
	expect_roam_event(iface, new_bssid, 2);
	zassert_equal(k_sem_take(&attachment_event_sem, K_MSEC(1100)), -EAGAIN);
	zassert_equal(atomic_get(&attachment_event_count), 1);
}

static K_SEM_DEFINE(authorized_sem, 0, 1);
static struct net_if *authorized_iface;

static void authorized_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	(void)k_sem_take(&authorized_sem, K_FOREVER);
	net_if_dormant_off(authorized_iface);
}

static K_WORK_DEFINE(authorized_work, authorized_work_handler);

/* A supplicant knows that the roam is complete when it authorizes the port, and
 * the driver clears dormancy as part of that, directly or from a work item.
 */
static void supplicant_roam(struct net_if *iface, bool link_down, bool deferred, bool report_first)
{
	struct k_work_sync sync;
	bool was_dormant;

	if (link_down) {
		net_if_dormant_on(iface);
	}

	was_dormant = net_if_is_dormant(iface);

	/* Authorize the port. */
	if (deferred) {
		authorized_iface = iface;
		k_sem_reset(&authorized_sem);
		(void)k_work_submit(&authorized_work);
	} else {
		net_if_dormant_off(iface);
	}

	if (deferred && !report_first) {
		k_sem_give(&authorized_sem);
		(void)k_work_flush(&authorized_work, &sync);
	}

	zassert_equal(net_if_is_up(iface), !(link_down && deferred && report_first));
	wifi_mgmt_sta_roamed(iface, new_bssid, !was_dormant);

	if (deferred && report_first) {
		k_sem_give(&authorized_sem);
		(void)k_work_flush(&authorized_work, &sync);
	}

	zassert_true(net_if_is_up(iface));
}

ZTEST(net_wifi, test_wifi_sta_roamed_by_supplicant)
{
	static const struct {
		bool deferred;
		bool report_first;
	} orders[] = {
		{.deferred = false},
		{.deferred = true, .report_first = false},
		{.deferred = true, .report_first = true},
	};

	ARRAY_FOR_EACH(orders, i) {
		struct net_if *iface = roam_test_setup();

		supplicant_roam(iface, true, orders[i].deferred, orders[i].report_first);
		expect_roam_event_only(iface);

		iface = roam_test_setup();
		supplicant_roam(iface, false, orders[i].deferred, orders[i].report_first);
		expect_roam_event(iface, new_bssid, 0);
		zassert_ok(k_sem_take(&attachment_event_sem, K_SECONDS(1)));
		zassert_equal(atomic_get(&attachment_event_count), 1);
	}
}

ZTEST_SUITE(net_wifi, NULL, NULL, NULL, NULL, NULL);

/*
 * Copyright (c) 2026 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/wifi.h>
#include <zephyr/net/wifi_mgmt.h>
#include <zephyr/ztest.h>

#include "wifi_hwsim.h"
/* Supplicant events (modules/hostap/src), for NET_EVENT_SUPPLICANT_IFACE_ADDED */
#include "supp_events.h"
/* Internal header (subsys/net/ip) for net_route_ipv4_add(); the include path is
 * added in CMakeLists.txt, as the net route tests do.
 */
#include "route_ipv4.h"

static struct net_if *iface_ap;
static struct net_if *iface_sta;

static struct wifi_connect_req_params default_ap_params = {
	.ssid = "ZephyrHwsim",
	.ssid_length = 10,
	.channel = 6,
	.security = WIFI_SECURITY_TYPE_NONE,
	.band = WIFI_FREQ_BAND_2_4_GHZ,
	.mfp = WIFI_MFP_DISABLE,
};

/*
 * AP-enable and STA-connect share these for the secured association tests.
 * WPA2-PSK and WPA3-SAE use distinct SSIDs so the supplicant cannot "fast
 * associate" a secured connect against a stale scan entry left by the other
 * test on the same (reused) AP BSSID.
 */
static const uint8_t psk_ssid[] = "ZephyrPsk";
static const uint8_t sae_ssid[] = "ZephyrSae";
static const uint8_t secured_psk[] = "ZephyrPass123";
static const uint8_t wrong_psk[] = "ZephyrPass456";

/* IEEE Std 802.11-2020, Table 9-90 */
#define IEEE80211_REASON_4WAY_HANDSHAKE_TIMEOUT 15

static struct wifi_connect_req_params wpa2_psk_params = {
	.ssid = psk_ssid,
	.ssid_length = sizeof(psk_ssid) - 1,
	.psk = secured_psk,
	.psk_length = sizeof(secured_psk) - 1,
	.channel = 6,
	.security = WIFI_SECURITY_TYPE_PSK,
	.band = WIFI_FREQ_BAND_2_4_GHZ,
	.mfp = WIFI_MFP_OPTIONAL,
};

/* WPA3-SAE uses a passphrase and mandates management-frame protection. */
static struct wifi_connect_req_params wpa3_sae_params = {
	.ssid = sae_ssid,
	.ssid_length = sizeof(sae_ssid) - 1,
	.sae_password = secured_psk,
	.sae_password_length = sizeof(secured_psk) - 1,
	.psk = secured_psk,
	.psk_length = sizeof(secured_psk) - 1,
	.channel = 6,
	.security = WIFI_SECURITY_TYPE_SAE,
	.band = WIFI_FREQ_BAND_2_4_GHZ,
	.mfp = WIFI_MFP_REQUIRED,
};

struct hwsim_waiter {
	struct net_mgmt_event_callback cb;
	struct k_sem sem;
	struct net_if *iface;
	uint64_t event_mask;
	uint64_t last_event;
	int status;
	uint16_t status_code;
	uint16_t reason_code;
	/*
	 * One request can produce several results, and the fields above only
	 * keep the latest one. A waiter can name the status it is after, and
	 * the result carrying it is then latched separately so that whatever
	 * the supplicant reports next cannot hide it.
	 */
	bool wanted_valid;
	bool wanted_seen;
	int wanted_status;
	uint16_t wanted_status_code;
	uint16_t wanted_reason_code;
};

static void waiter_handler(struct net_mgmt_event_callback *cb, uint64_t event,
			   struct net_if *iface)
{
	struct hwsim_waiter *w = CONTAINER_OF(cb, struct hwsim_waiter, cb);

	/* Only react to events on the interface this waiter is bound to,
	 * otherwise an event from another radio could release the semaphore.
	 */
	if (w->iface != NULL && iface != w->iface) {
		return;
	}
	if ((event & w->event_mask) != 0) {
		w->last_event = event;
#ifdef CONFIG_NET_MGMT_EVENT_INFO
		if (cb->info != NULL && cb->info_length >= sizeof(int)) {
			w->status = *(int *)cb->info;
		}
		if (cb->info != NULL && cb->info_length >= sizeof(struct wifi_status)) {
			const struct wifi_status *st = cb->info;

			w->status_code = st->status_code;
			w->reason_code = st->reason_code;
		}

		if (w->wanted_valid && !w->wanted_seen && w->status == w->wanted_status) {
			w->wanted_seen = true;
			w->wanted_status_code = w->status_code;
			w->wanted_reason_code = w->reason_code;
		}
#endif
		k_sem_give(&w->sem);
	}
}

static void hwsim_waiter_init(struct hwsim_waiter *w, struct net_if *iface,
			     uint64_t event_mask)
{
	/*
	 * Counting, as a single request can report more than one result and a
	 * waiter that reads them in a loop must not lose any of them.
	 */
	k_sem_init(&w->sem, 0, K_SEM_MAX_LIMIT);
	w->iface = iface;
	w->event_mask = event_mask;
	w->last_event = 0;
	w->status = -1;
	w->status_code = 0;
	w->reason_code = 0;
	w->wanted_valid = false;
	w->wanted_seen = false;
	w->wanted_status = 0;
	w->wanted_status_code = 0;
	w->wanted_reason_code = 0;
	net_mgmt_init_event_callback(&w->cb, waiter_handler, event_mask);
	net_mgmt_add_event_callback(&w->cb);
}

/* Latch the result carrying this status, see struct hwsim_waiter. Call before
 * the request that produces the results is made.
 */
static void hwsim_waiter_expect_status(struct hwsim_waiter *w, int status)
{
	w->wanted_valid = true;
	w->wanted_status = status;
}

static int hwsim_waiter_wait(struct hwsim_waiter *w, k_timeout_t timeout)
{
	return k_sem_take(&w->sem, timeout);
}

static void hwsim_waiter_cleanup(struct hwsim_waiter *w)
{
	net_mgmt_del_event_callback(&w->cb);
}

static void *suite_setup(void)
{
	iface_ap = net_if_get_by_index(1);
	iface_sta = net_if_get_by_index(2);
	zassert_not_null(iface_ap, "AP iface not found");
	zassert_not_null(iface_sta, "STA iface not found");

	default_ap_params.ssid_length = 10;
	return NULL;
}

static void suite_teardown(void *data)
{
	ARG_UNUSED(data);
	/* Tear down any active association so no supplicant/hostapd timers keep
	 * the (native_sim) process alive after the suite completes.
	 */
	net_mgmt(NET_REQUEST_WIFI_DISCONNECT, iface_sta, NULL, 0);
	k_sleep(K_MSEC(100));
	net_mgmt(NET_REQUEST_WIFI_AP_DISABLE, iface_ap, NULL, 0);
	k_sleep(K_MSEC(100));
}

static void test_before(void *data)
{
	ARG_UNUSED(data);
	net_mgmt(NET_REQUEST_WIFI_DISCONNECT, iface_sta, NULL, 0);
	k_sleep(K_MSEC(50));
	hwsim_set_loss(1, 0);
	hwsim_set_channel(1, 2437U);
	hwsim_set_signal(1, CONFIG_WIFI_HWSIM_DEFAULT_SIGNAL_DBM);
}

ZTEST_SUITE(hwsim, NULL, suite_setup, test_before, NULL, suite_teardown);

ZTEST(hwsim, test_01_ap_enable)
{
	struct hwsim_waiter w;

	hwsim_waiter_init(&w, iface_ap, NET_EVENT_WIFI_AP_ENABLE_RESULT);

	zassert_equal(net_mgmt(NET_REQUEST_WIFI_AP_ENABLE, iface_ap,
			       &default_ap_params, sizeof(default_ap_params)),
		      0, "ap_enable request failed");

	zassert_equal(hwsim_waiter_wait(&w, K_SECONDS(1)), 0,
		      "AP enable event not received");
	hwsim_waiter_cleanup(&w);
}

static bool scan_found_ssid;

static void scan_result_cb(struct net_mgmt_event_callback *cb, uint64_t event,
			   struct net_if *iface)
{
	const struct wifi_scan_result *res = cb->info;

	ARG_UNUSED(iface);
	if (event == NET_EVENT_WIFI_SCAN_RESULT && res != NULL &&
	    res->ssid_length == 10 &&
	    memcmp(res->ssid, "ZephyrHwsim", 10) == 0) {
		scan_found_ssid = true;
	}
}

ZTEST(hwsim, test_02_sta_scan)
{
	struct hwsim_waiter w;
	struct net_mgmt_event_callback scan_cb;

	scan_found_ssid = false;
	hwsim_waiter_init(&w, iface_sta, NET_EVENT_WIFI_SCAN_DONE);
	net_mgmt_init_event_callback(&scan_cb, scan_result_cb,
				     NET_EVENT_WIFI_SCAN_RESULT);
	net_mgmt_add_event_callback(&scan_cb);

	zassert_equal(net_mgmt(NET_REQUEST_WIFI_SCAN, iface_sta, NULL, 0), 0,
		      "scan failed");
	zassert_equal(hwsim_waiter_wait(&w, K_SECONDS(2)), 0,
		      "scan done not received");

	net_mgmt_del_event_callback(&scan_cb);
	hwsim_waiter_cleanup(&w);
	zassert_true(scan_found_ssid, "AP SSID not found in scan results");
}

ZTEST(hwsim, test_03_connect)
{
	struct hwsim_waiter w;

	hwsim_waiter_init(&w, iface_sta, NET_EVENT_WIFI_CONNECT_RESULT);

	zassert_equal(net_mgmt(NET_REQUEST_WIFI_CONNECT, iface_sta,
			       &default_ap_params, sizeof(default_ap_params)),
		      0, "connect request failed");

	zassert_equal(hwsim_waiter_wait(&w,
		      K_SECONDS(CONFIG_WIFI_HWSIM_CONNECT_TIMEOUT_SEC + 2)), 0,
		      "connect result not received");
	zassert_equal(w.status, 0, "connect failed with status %d", w.status);
	hwsim_waiter_cleanup(&w);
}

#if defined(CONFIG_NET_IPV4)
#include <zephyr/net/icmp.h>
#include <zephyr/net/net_core.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/net_pkt.h>

/* ICMPv4 echo reply payload (after ICMP header); avoid private icmpv4.h */
struct icmpv4_echo_payload {
	uint16_t identifier;
	uint16_t sequence;
} __packed;

static struct net_in_addr ap_addr = { { { 192, 168, 1, 1 } } };
static struct net_in_addr sta_addr = { { { 192, 168, 2, 1 } } };
static struct net_if_addr *ap_ifaddr;
static struct net_if_addr *sta_ifaddr;

static struct k_sem ping_reply_sem;
static uint16_t ping_id = 0x1234U;
static uint16_t ping_seq = 1U;

static enum net_verdict ping_echo_reply_handler(struct net_icmp_ctx *ctx,
					       struct net_pkt *pkt,
					       struct net_icmp_ip_hdr *hdr,
					       struct net_icmp_hdr *icmp_hdr,
					       void *user_data)
{
	struct icmpv4_echo_payload payload;

	ARG_UNUSED(ctx);
	ARG_UNUSED(hdr);
	ARG_UNUSED(user_data);

	if (icmp_hdr->code != 0 || pkt == NULL) {
		return NET_CONTINUE;
	}

	/* The ICMP header has already been consumed by the core ICMP input,
	 * so the cursor is positioned at the echo identifier/sequence.
	 */
	if (net_pkt_read(pkt, (void *)&payload, sizeof(payload)) < 0) {
		return NET_CONTINUE;
	}

	if (net_ntohs(payload.identifier) == ping_id &&
	    net_ntohs(payload.sequence) == ping_seq) {
		k_sem_give(&ping_reply_sem);
		return NET_OK;
	}

	return NET_CONTINUE;
}

/*
 * With the STA associated to the AP, assign static IPs on the two radios,
 * add on-link routes so traffic traverses the simulated medium (rather than
 * short-circuiting on local delivery), and verify a STA->AP ICMP echo.
 */
static void sta_ping_ap(void)
{
	struct net_icmp_ctx icmp_ctx;
	struct net_sockaddr_in dst = { 0 };
	struct net_icmp_ping_params params = { 0 };
	int ret;

	/* Assign static IPs: AP 192.168.1.1, STA 192.168.2.1 */
	ap_ifaddr = net_if_ipv4_addr_add(iface_ap, &ap_addr, NET_ADDR_MANUAL, 0);
	zassert_not_null(ap_ifaddr, "AP IPv4 add failed");
	sta_ifaddr = net_if_ipv4_addr_add(iface_sta, &sta_addr, NET_ADDR_MANUAL, 0);
	zassert_not_null(sta_ifaddr, "STA IPv4 add failed");

	net_if_up(iface_ap);
	net_if_up(iface_sta);

	/* STA (192.168.2.0/24) needs an on-link route to reach the AP
	 * (192.168.1.0/24); AP likewise in reverse. On-link routes
	 * (nexthop=NULL) force the stack to ARP directly and send via
	 * the medium instead of short-circuiting on local delivery.
	 */
	{
		struct net_in_addr ap_net = { { { 192, 168, 1, 0 } } };
		struct net_in_addr sta_net = { { { 192, 168, 2, 0 } } };

		zassert_not_null(net_route_ipv4_add(iface_sta, &ap_net, 24,
						     NULL, 3600, 0),
				 "route STA->AP add failed");
		zassert_not_null(net_route_ipv4_add(iface_ap, &sta_net, 24,
						     NULL, 3600, 0),
				 "route AP->STA add failed");
	}

	/* Allow ARP and link to settle before sending ping */
	k_sleep(K_MSEC(500));

	k_sem_init(&ping_reply_sem, 0, 1);
	ret = net_icmp_init_ctx(&icmp_ctx, NET_AF_INET, NET_ICMPV4_ECHO_REPLY,
				0, ping_echo_reply_handler);
	zassert_equal(ret, 0, "ICMP init failed %d", ret);

	dst.sin_family = NET_AF_INET;
	net_ipaddr_copy(&dst.sin_addr, &ap_addr);
	params.identifier = ping_id;
	params.sequence = ping_seq;

	ret = net_icmp_send_echo_request(&icmp_ctx, iface_sta,
					 (struct net_sockaddr *)&dst,
					 &params, NULL);
	zassert_equal(ret, 0, "ICMP echo request failed %d", ret);

	ret = k_sem_take(&ping_reply_sem, K_SECONDS(5));
	zassert_equal(ret, 0, "Ping reply not received (timeout)");

	ret = net_icmp_cleanup_ctx(&icmp_ctx);
	zassert_equal(ret, 0, "ICMP cleanup failed %d", ret);

	net_if_ipv4_addr_rm(iface_ap, &ap_addr);
	net_if_ipv4_addr_rm(iface_sta, &sta_addr);
}

ZTEST(hwsim, test_04_connect_and_ping)
{
	struct hwsim_waiter w;

	/* Ensure AP is up and STA is disconnected from test_before. */
	hwsim_waiter_init(&w, iface_sta, NET_EVENT_WIFI_CONNECT_RESULT);

	zassert_equal(net_mgmt(NET_REQUEST_WIFI_CONNECT, iface_sta,
			       &default_ap_params, sizeof(default_ap_params)),
		      0, "connect request failed");

	zassert_equal(hwsim_waiter_wait(&w,
		      K_SECONDS(CONFIG_WIFI_HWSIM_CONNECT_TIMEOUT_SEC + 2)), 0,
		      "connect result not received");
	zassert_equal(w.status, 0, "connect failed with status %d", w.status);
	hwsim_waiter_cleanup(&w);

	sta_ping_ap();
}

ZTEST(hwsim, test_05_ap_start_connect_ping_full)
{
	struct hwsim_waiter w;

	/* 0. Ensure clean state: STA disconnected, AP disabled */
	hwsim_waiter_init(&w, iface_sta, NET_EVENT_WIFI_DISCONNECT_RESULT);
	net_mgmt(NET_REQUEST_WIFI_DISCONNECT, iface_sta, NULL, 0);
	hwsim_waiter_wait(&w, K_SECONDS(2));
	hwsim_waiter_cleanup(&w);
	k_sleep(K_MSEC(100));

	hwsim_waiter_init(&w, iface_ap, NET_EVENT_WIFI_AP_DISABLE_RESULT);
	net_mgmt(NET_REQUEST_WIFI_AP_DISABLE, iface_ap, NULL, 0);
	hwsim_waiter_wait(&w, K_SECONDS(1));
	hwsim_waiter_cleanup(&w);
	k_sleep(K_MSEC(100));

	/* 1. AP enable */
	hwsim_waiter_init(&w, iface_ap, NET_EVENT_WIFI_AP_ENABLE_RESULT);
	zassert_equal(net_mgmt(NET_REQUEST_WIFI_AP_ENABLE, iface_ap,
			       &default_ap_params, sizeof(default_ap_params)),
		      0, "ap_enable failed");
	zassert_equal(hwsim_waiter_wait(&w, K_SECONDS(1)), 0,
		      "AP enable event not received");
	hwsim_waiter_cleanup(&w);

	/* 2. STA connect */
	hwsim_waiter_init(&w, iface_sta, NET_EVENT_WIFI_CONNECT_RESULT);
	zassert_equal(net_mgmt(NET_REQUEST_WIFI_CONNECT, iface_sta,
			       &default_ap_params, sizeof(default_ap_params)),
		      0, "connect request failed");
	zassert_equal(hwsim_waiter_wait(&w,
		      K_SECONDS(CONFIG_WIFI_HWSIM_CONNECT_TIMEOUT_SEC + 2)), 0,
		      "connect result not received");
	zassert_equal(w.status, 0, "connect status %d", w.status);
	hwsim_waiter_cleanup(&w);

	/* 3. Assign IPs and ping */
	sta_ping_ap();
}

/*
 * Bring AP and STA to a clean state, start the AP with the given secured
 * profile, connect the STA with the same profile, and assert the connect
 * succeeds. For a secured network a successful connect result means the real
 * 4-way handshake (EAPOL over the medium) completed.
 */
static void secured_ap_start(struct wifi_connect_req_params *params)
{
	struct hwsim_waiter w;

	/* Clean state: STA disconnected, AP disabled. */
	hwsim_waiter_init(&w, iface_sta, NET_EVENT_WIFI_DISCONNECT_RESULT);
	net_mgmt(NET_REQUEST_WIFI_DISCONNECT, iface_sta, NULL, 0);
	hwsim_waiter_wait(&w, K_SECONDS(2));
	hwsim_waiter_cleanup(&w);

	hwsim_waiter_init(&w, iface_ap, NET_EVENT_WIFI_AP_DISABLE_RESULT);
	net_mgmt(NET_REQUEST_WIFI_AP_DISABLE, iface_ap, NULL, 0);
	hwsim_waiter_wait(&w, K_SECONDS(1));
	hwsim_waiter_cleanup(&w);
	k_sleep(K_MSEC(100));

	/* Start the secured AP. */
	hwsim_waiter_init(&w, iface_ap, NET_EVENT_WIFI_AP_ENABLE_RESULT);
	zassert_equal(net_mgmt(NET_REQUEST_WIFI_AP_ENABLE, iface_ap,
			       params, sizeof(*params)), 0,
		      "secured ap_enable request failed");
	zassert_equal(hwsim_waiter_wait(&w, K_SECONDS(2)), 0,
		      "AP enable event not received");
	hwsim_waiter_cleanup(&w);

	/*
	 * Bring both interfaces administratively up before connecting: the
	 * 4-way handshake exchanges real EAPOL data frames over the medium,
	 * which requires the TX path (unlike an open connect).
	 */
	net_if_up(iface_ap);
	net_if_up(iface_sta);
}

static void secured_connect(struct wifi_connect_req_params *params)
{
	struct hwsim_waiter w;

	secured_ap_start(params);

	/* Connect the STA; success implies the 4-way handshake completed. */
	hwsim_waiter_init(&w, iface_sta, NET_EVENT_WIFI_CONNECT_RESULT);
	zassert_equal(net_mgmt(NET_REQUEST_WIFI_CONNECT, iface_sta,
			       params, sizeof(*params)), 0,
		      "secured connect request failed");
	zassert_equal(hwsim_waiter_wait(&w,
		      K_SECONDS(CONFIG_WIFI_HWSIM_CONNECT_TIMEOUT_SEC + 5)), 0,
		      "secured connect result (handshake) not received");
	zassert_equal(w.status, 0, "secured connect failed with status %d",
		      w.status);
	hwsim_waiter_cleanup(&w);
}

ZTEST(hwsim, test_06_connect_wpa2_psk)
{
	secured_connect(&wpa2_psk_params);
	sta_ping_ap();
}

ZTEST(hwsim, test_07_connect_wpa3_sae)
{
	secured_connect(&wpa3_sae_params);
	sta_ping_ap();
}

ZTEST(hwsim, test_08_connect_wrong_password)
{
	k_timeout_t timeout = K_SECONDS(CONFIG_WIFI_HWSIM_CONNECT_TIMEOUT_SEC + 5);
	struct wifi_connect_req_params params = wpa2_psk_params;
	struct hwsim_waiter w;

	secured_ap_start(&wpa2_psk_params);

	params.psk = wrong_psk;
	params.psk_length = sizeof(wrong_psk) - 1;

	hwsim_waiter_init(&w, iface_sta, NET_EVENT_WIFI_CONNECT_RESULT);
	hwsim_waiter_expect_status(&w, WIFI_STATUS_CONN_WRONG_PASSWORD);
	zassert_equal(net_mgmt(NET_REQUEST_WIFI_CONNECT, iface_sta,
			       &params, sizeof(params)), 0,
		      "connect request with a wrong password failed");

	/*
	 * The supplicant reports the failed association before it concludes that
	 * the key was wrong, so a single request can produce more than one
	 * result. Keep reading until the verdict arrives.
	 */
	for (int i = 0; i < 4; i++) {
		if (hwsim_waiter_wait(&w, timeout) != 0) {
			break;
		}

		/* Once the first result is in, the rest follow immediately */
		timeout = K_SECONDS(2);

		zexpect_not_equal(w.status, WIFI_STATUS_CONN_SUCCESS,
				  "connect with a wrong password succeeded");

		if (w.wanted_seen) {
			break;
		}
	}

	zexpect_true(w.wanted_seen, "wrong password was never reported");
	zexpect_equal(w.wanted_reason_code, IEEE80211_REASON_4WAY_HANDSHAKE_TIMEOUT,
		      "expected the 4-way handshake reason code, got %u",
		      w.wanted_reason_code);

	hwsim_waiter_cleanup(&w);
}

#endif /* CONFIG_NET_IPV4 */

#define CONN_RESULT_LOG_MAX 8

/*
 * Every connect result seen on the STA, in order. The waiter above only keeps
 * the latest one, which would hide the extra results these tests look for.
 */
struct conn_result_log {
	struct net_mgmt_event_callback cb;
	int count;
	int status[CONN_RESULT_LOG_MAX];
	int64_t first_ms;
};

static void conn_result_handler(struct net_mgmt_event_callback *cb, uint64_t event,
				struct net_if *iface)
{
	struct conn_result_log *results = CONTAINER_OF(cb, struct conn_result_log, cb);
	int status = -1;

	if (iface != iface_sta || event != NET_EVENT_WIFI_CONNECT_RESULT) {
		return;
	}

	if (cb->info != NULL && cb->info_length >= sizeof(int)) {
		status = *(int *)cb->info;
	}

	if (results->count == 0) {
		results->first_ms = k_uptime_get();
	}

	if (results->count < CONN_RESULT_LOG_MAX) {
		results->status[results->count] = status;
	}

	results->count++;
}

/* Static logs, so a failed assert cannot leave a stack object registered */
static void conn_result_log_start(struct conn_result_log *results)
{
	net_mgmt_del_event_callback(&results->cb);
	memset(results, 0, sizeof(*results));
	net_mgmt_init_event_callback(&results->cb, conn_result_handler,
				     NET_EVENT_WIFI_CONNECT_RESULT);
	net_mgmt_add_event_callback(&results->cb);
}

static void conn_result_log_stop(struct conn_result_log *results)
{
	net_mgmt_del_event_callback(&results->cb);
}

static void ap_stop(void)
{
	struct hwsim_waiter w;

	hwsim_waiter_init(&w, iface_ap, NET_EVENT_WIFI_AP_DISABLE_RESULT);
	net_mgmt(NET_REQUEST_WIFI_AP_DISABLE, iface_ap, NULL, 0);
	hwsim_waiter_wait(&w, K_SECONDS(1));
	hwsim_waiter_cleanup(&w);
	k_sleep(K_MSEC(100));
}

static void ap_start(struct wifi_connect_req_params *params)
{
	struct hwsim_waiter w;

	hwsim_waiter_init(&w, iface_ap, NET_EVENT_WIFI_AP_ENABLE_RESULT);
	zassert_equal(net_mgmt(NET_REQUEST_WIFI_AP_ENABLE, iface_ap, params, sizeof(*params)), 0,
		      "ap_enable request failed");
	zassert_equal(hwsim_waiter_wait(&w, K_SECONDS(2)), 0, "AP enable event not received");
	hwsim_waiter_cleanup(&w);
}

/* Short enough to keep the suite quick, long enough for several connect scans */
#define TIMED_CONNECT_TIMEOUT_SEC 6

/*
 * Every connect scan misses, so the request must end with a single AP not
 * found when its timeout expires, not one result per missed scan.
 */
ZTEST(hwsim, test_09_timed_connect_no_ap)
{
	static const uint8_t ssid[] = "ZephyrNoAp";
	struct wifi_connect_req_params params = default_ap_params;
	static struct conn_result_log results;
	int64_t start;

	ap_stop();

	params.ssid = ssid;
	params.ssid_length = sizeof(ssid) - 1;
	params.timeout = TIMED_CONNECT_TIMEOUT_SEC;

	conn_result_log_start(&results);
	start = k_uptime_get();
	zassert_equal(net_mgmt(NET_REQUEST_WIFI_CONNECT, iface_sta, &params, sizeof(params)), 0,
		      "connect request failed");

	/* The timeout is polled once a second, then leave room for any stray result */
	k_sleep(K_SECONDS(TIMED_CONNECT_TIMEOUT_SEC + 4));
	conn_result_log_stop(&results);

	zassert_equal(results.count, 1, "expected one connect result, got %d", results.count);
	zexpect_equal(results.status[0], WIFI_STATUS_CONN_AP_NOT_FOUND,
		      "expected AP not found, got %d", results.status[0]);
	zexpect_true(results.first_ms - start >= (TIMED_CONNECT_TIMEOUT_SEC - 1) * MSEC_PER_SEC,
		     "AP not found reported after %lld ms, before the timeout",
		     results.first_ms - start);
}

/*
 * The AP only shows up after the first connect scans have missed. The request
 * must end with a single success, with no AP not found for the early misses.
 */
ZTEST(hwsim, test_10_timed_connect_late_ap)
{
	static const uint8_t ssid[] = "ZephyrLate";
	struct wifi_connect_req_params params = default_ap_params;
	static struct conn_result_log results;
	int64_t deadline;

	ap_stop();

	params.ssid = ssid;
	params.ssid_length = sizeof(ssid) - 1;
	params.timeout = CONFIG_WIFI_HWSIM_CONNECT_TIMEOUT_SEC;

	conn_result_log_start(&results);
	zassert_equal(net_mgmt(NET_REQUEST_WIFI_CONNECT, iface_sta, &params, sizeof(params)), 0,
		      "connect request failed");

	k_sleep(K_SECONDS(4));
	zexpect_equal(results.count, 0, "connect result before the AP was up: %d",
		      results.status[0]);

	params.timeout = 0;
	ap_start(&params);

	deadline = k_uptime_get() + (CONFIG_WIFI_HWSIM_CONNECT_TIMEOUT_SEC + 2) * MSEC_PER_SEC;
	while (results.count == 0 && k_uptime_get() < deadline) {
		k_sleep(K_MSEC(100));
	}

	/* Anything else from this request would follow the result closely */
	k_sleep(K_SECONDS(2));
	conn_result_log_stop(&results);

	zassert_equal(results.count, 1, "expected one connect result, got %d", results.count);
	zexpect_equal(results.status[0], WIFI_STATUS_CONN_SUCCESS, "expected success, got %d",
		      results.status[0]);
}

#define REQUEST_STACK_SIZE 4096
#define REQUEST_TIMEOUT    K_SECONDS(10)

static void ap_disable_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	*(int *)p1 = net_mgmt(NET_REQUEST_WIFI_AP_DISABLE, iface_ap, NULL, 0);
}

static void sta_disconnect_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	*(int *)p1 = net_mgmt(NET_REQUEST_WIFI_DISCONNECT, iface_sta, NULL, 0);
}

/* Requests run in their own thread, so one that never returns fails the test */
static void request_start(struct k_thread *thread, k_thread_stack_t *stack, k_thread_entry_t entry,
			  int *ret)
{
	*ret = -EINPROGRESS;
	k_thread_create(thread, stack, REQUEST_STACK_SIZE, entry, ret, NULL, NULL,
			k_thread_priority_get(k_current_get()), 0, K_NO_WAIT);
}

/* Keeps the supplicant status work polling, as for any connect in progress */
static void sta_connect_missing_ap(void)
{
	static const uint8_t ssid[] = "ZephyrNoAp";
	struct wifi_connect_req_params params = default_ap_params;

	params.ssid = ssid;
	params.ssid_length = sizeof(ssid) - 1;

	zassert_equal(net_mgmt(NET_REQUEST_WIFI_CONNECT, iface_sta, &params, sizeof(params)), 0,
		      "connect request failed");
	k_sleep(K_MSEC(100));
}

ZTEST(hwsim, test_11_ap_disable_while_sta_connecting)
{
	static K_THREAD_STACK_DEFINE(stack, REQUEST_STACK_SIZE);
	static struct k_thread thread;
	int ret;

	ap_stop();
	ap_start(&default_ap_params);
	sta_connect_missing_ap();

	request_start(&thread, stack, ap_disable_entry, &ret);
	zassert_equal(k_thread_join(&thread, REQUEST_TIMEOUT), 0, "AP disable did not return");
	zassert_equal(ret, 0, "AP disable failed: %d", ret);
}

ZTEST(hwsim, test_12_concurrent_disconnect_and_ap_disable)
{
	static K_THREAD_STACK_DEFINE(sta_stack, REQUEST_STACK_SIZE);
	static K_THREAD_STACK_DEFINE(ap_stack, REQUEST_STACK_SIZE);
	static struct k_thread sta_thread;
	static struct k_thread ap_thread;
	int sta_ret;
	int ap_ret;

	ap_stop();
	ap_start(&default_ap_params);
	sta_connect_missing_ap();

	request_start(&sta_thread, sta_stack, sta_disconnect_entry, &sta_ret);
	request_start(&ap_thread, ap_stack, ap_disable_entry, &ap_ret);
	zassert_equal(k_thread_join(&sta_thread, REQUEST_TIMEOUT), 0, "disconnect did not return");
	zassert_equal(k_thread_join(&ap_thread, REQUEST_TIMEOUT), 0, "AP disable did not return");
	zexpect_equal(sta_ret, 0, "disconnect failed: %d", sta_ret);
	zexpect_equal(ap_ret, 0, "AP disable failed: %d", ap_ret);

	/* Both requests restart the status work, which must still run */
	sta_connect_missing_ap();
	zassert_equal(net_mgmt(NET_REQUEST_WIFI_DISCONNECT, iface_sta, NULL, 0), 0,
		      "disconnect after the concurrent requests failed");
}

/*
 * Take the interface down as soon as the disconnection is reported, as the
 * connection manager can with NET_CONNECTION_MANAGER_AUTO_IF_DOWN. The
 * supplicant then removes it while the disconnect request still runs.
 */
static void if_down_handler(struct net_mgmt_event_callback *cb, uint64_t event,
			    struct net_if *iface)
{
	ARG_UNUSED(cb);
	ARG_UNUSED(event);

	if (iface == iface_sta) {
		net_if_down(iface);
	}
}

ZTEST(hwsim, test_13_if_down_during_disconnect)
{
	static struct net_mgmt_event_callback if_down_cb;
	struct hwsim_waiter w;

	ap_stop();
	ap_start(&default_ap_params);

	hwsim_waiter_init(&w, iface_sta, NET_EVENT_WIFI_CONNECT_RESULT);
	zassert_equal(net_mgmt(NET_REQUEST_WIFI_CONNECT, iface_sta, &default_ap_params,
			       sizeof(default_ap_params)),
		      0, "connect request failed");
	zassert_equal(hwsim_waiter_wait(&w, K_SECONDS(CONFIG_WIFI_HWSIM_CONNECT_TIMEOUT_SEC + 2)),
		      0, "connect result not received");
	hwsim_waiter_cleanup(&w);
	zassert_equal(w.status, 0, "connect failed with status %d", w.status);

	net_mgmt_init_event_callback(&if_down_cb, if_down_handler,
				     NET_EVENT_WIFI_DISCONNECT_RESULT);
	net_mgmt_add_event_callback(&if_down_cb);
	hwsim_waiter_init(&w, iface_sta, NET_EVENT_WIFI_DISCONNECT_COMPLETE);
	net_mgmt(NET_REQUEST_WIFI_DISCONNECT, iface_sta, NULL, 0);
	net_mgmt_del_event_callback(&if_down_cb);
	zexpect_equal(hwsim_waiter_wait(&w, K_SECONDS(2)), 0, "disconnect complete not received");
	hwsim_waiter_cleanup(&w);

	/* Give the interface back to the supplicant for the remaining tests */
	hwsim_waiter_init(&w, iface_sta, NET_EVENT_SUPPLICANT_IFACE_ADDED);
	net_if_up(iface_sta);
	zassert_equal(hwsim_waiter_wait(&w, K_SECONDS(5)), 0, "STA interface not re-added");
	hwsim_waiter_cleanup(&w);
}

/*
 * Channel 36 is not in the 2.4 GHz band. The supplicant finds that out only
 * after it has added the network, and the request must still fail.
 */
ZTEST(hwsim, test_14_connect_channel_not_in_band)
{
	struct wifi_connect_req_params params = default_ap_params;
	int ret;

	params.channel = 36;

	ret = net_mgmt(NET_REQUEST_WIFI_CONNECT, iface_sta, &params, sizeof(params));
	zexpect_equal(ret, -EINVAL, "connect on a channel outside the band returned %d", ret);
}

/* Fast BSS transition cannot be requested when the supplicant is built without it */
ZTEST(hwsim, test_15_connect_ft_not_built)
{
	struct wifi_connect_req_params params = wpa2_psk_params;
	int ret;

	Z_TEST_SKIP_IFDEF(CONFIG_IEEE80211R);

	params.ft_used = true;

	ret = net_mgmt(NET_REQUEST_WIFI_CONNECT, iface_sta, &params, sizeof(params));
	zexpect_equal(ret, -ENOTSUP, "FT connect without IEEE80211R returned %d", ret);
}

/* An open network has no FT key management, so ft_used makes no difference */
ZTEST(hwsim, test_16_connect_ft_open_network)
{
	struct wifi_connect_req_params params = default_ap_params;
	struct hwsim_waiter w;

	params.ft_used = true;

	ap_stop();
	ap_start(&default_ap_params);

	hwsim_waiter_init(&w, iface_sta, NET_EVENT_WIFI_CONNECT_RESULT);
	zexpect_equal(net_mgmt(NET_REQUEST_WIFI_CONNECT, iface_sta, &params, sizeof(params)), 0,
		      "connect request failed");
	zexpect_equal(hwsim_waiter_wait(&w, K_SECONDS(CONFIG_WIFI_HWSIM_CONNECT_TIMEOUT_SEC + 2)),
		      0, "connect result not received");
	hwsim_waiter_cleanup(&w);
	zexpect_equal(w.status, 0, "connect failed with status %d", w.status);
}

/* A channel that is in no band, and a security type the supplicant does not handle */
ZTEST(hwsim, test_17_connect_invalid_params)
{
	struct wifi_connect_req_params params = default_ap_params;
	int ret;

	params.band = WIFI_FREQ_BAND_UNKNOWN;
	params.channel = 200;

	ret = net_mgmt(NET_REQUEST_WIFI_CONNECT, iface_sta, &params, sizeof(params));
	zexpect_equal(ret, -EINVAL, "connect on an invalid channel returned %d", ret);

	params = default_ap_params;
	params.security = WIFI_SECURITY_TYPE_WAPI;

	ret = net_mgmt(NET_REQUEST_WIFI_CONNECT, iface_sta, &params, sizeof(params));
	zexpect_equal(ret, -EINVAL, "connect with an unsupported security returned %d", ret);
}

/*
 * Bring the STA interface down and up again. The supplicant must remove it and
 * add it back, also with CONFIG_NET_MGMT_EVENT_DIRECT where the handlers of the
 * admin up and down events run with the interface lock held.
 */
ZTEST(hwsim, test_18_if_down_up_readds_iface)
{
	static struct hwsim_waiter w;

	ap_stop();
	ap_start(&default_ap_params);

	hwsim_waiter_init(&w, iface_sta, NET_EVENT_WIFI_CONNECT_RESULT);
	zassert_equal(net_mgmt(NET_REQUEST_WIFI_CONNECT, iface_sta, &default_ap_params,
			       sizeof(default_ap_params)),
		      0, "connect request failed");
	zassert_equal(hwsim_waiter_wait(&w, K_SECONDS(CONFIG_WIFI_HWSIM_CONNECT_TIMEOUT_SEC + 2)),
		      0, "connect result not received");
	hwsim_waiter_cleanup(&w);
	zassert_equal(w.status, 0, "connect failed with status %d", w.status);

	hwsim_waiter_init(&w, iface_sta, NET_EVENT_SUPPLICANT_IFACE_REMOVED);
	zassert_equal(net_if_down(iface_sta), 0, "net_if_down failed");
	zexpect_equal(hwsim_waiter_wait(&w, K_SECONDS(5)), 0, "STA interface not removed");
	hwsim_waiter_cleanup(&w);
	zexpect_equal(w.status, 0, "removing the STA interface failed with %d", w.status);

	hwsim_waiter_init(&w, iface_sta, NET_EVENT_SUPPLICANT_IFACE_ADDED);
	zassert_equal(net_if_up(iface_sta), 0, "net_if_up failed");
	zassert_equal(hwsim_waiter_wait(&w, K_SECONDS(5)), 0, "STA interface not added back");
	hwsim_waiter_cleanup(&w);

	hwsim_waiter_init(&w, iface_sta, NET_EVENT_WIFI_CONNECT_RESULT);
	zassert_equal(net_mgmt(NET_REQUEST_WIFI_CONNECT, iface_sta, &default_ap_params,
			       sizeof(default_ap_params)),
		      0, "connect request after adding the interface back failed");
	zassert_equal(hwsim_waiter_wait(&w, K_SECONDS(CONFIG_WIFI_HWSIM_CONNECT_TIMEOUT_SEC + 2)),
		      0, "connect result not received after adding the interface back");
	hwsim_waiter_cleanup(&w);
	zexpect_equal(w.status, 0, "connect failed with status %d", w.status);
}

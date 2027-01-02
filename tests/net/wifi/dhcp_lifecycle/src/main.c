/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/* DHCPv4 client lifecycle of a station that the supplicant manages.
 *
 * One hwsim radio is the station, two more are WPA2 access points with the
 * same SSID and the last one is an open access point. The medium is wrapped to
 * record the DHCP messages of the station and to answer them, and the driver
 * ops are wrapped to inject faults.
 */

#include <zephyr/kernel.h>
#include <zephyr/init.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/net_event.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/dhcpv4.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/wifi_mgmt.h>
#include <zephyr/net/wifi_nm.h>
#include <zephyr/shell/shell.h>
#include <zephyr/shell/shell_dummy.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/ztest.h>

#include "sta_link.h"
#include "wifi_hwsim.h"
#include <drivers/driver_zephyr.h>

#define SSID      "dhcp-lifecycle"
#define OPEN_SSID "dhcp-lifecycle-open"
#define PSK       "correct-passphrase"
#define WRONG_PSK "wrong-passphrase"

#define EVENT_TIMEOUT     K_SECONDS(15)
#define AUTH_FAIL_TIMEOUT K_SECONDS(60)
#define BOUND_TIMEOUT     K_SECONDS(30)
/* Longer than the initial DHCPv4 delay, so that a late start is counted. */
#define SETTLE_MS         12000

#define DHCP_DISCOVER 1
#define DHCP_OFFER    2
#define DHCP_REQUEST  3
#define DHCP_ACK      5

#define ETH_LEN   14
#define IP_LEN    20
#define UDP_LEN   8
#define BOOTP_LEN 236
#define DHCP_OFF  (ETH_LEN + IP_LEN + UDP_LEN)
#define OPT_OFF   (DHCP_OFF + BOOTP_LEN + 4)

/* Last byte of the lease time in the options of a reply. */
#define LEASE_OFF 14

#define NUM_IFACES 4

/* Wi-Fi management starts the client on connect, and HostAP on a roam. */
#define AUTO_STARTS (IS_ENABLED(CONFIG_WIFI_STA_AUTO_DHCPV4) ? 1 : 0)
#define ROAM_STARTS                                                                                \
	(IS_ENABLED(CONFIG_WIFI_NM_WPA_SUPPLICANT_SKIP_DHCP_ON_ROAMING) ? 0 : AUTO_STARTS)

/* Longer than the initial DHCPv4 delay. */
#define PORT_DELAY K_SECONDS(12)

static struct net_if *sta, *ap1, *ap2;
static uint8_t sta_idx, ap1_idx;
static struct zep_drv_if_ctx *sta_ctx;
static struct zep_wpa_supp_dev_callbk_fns sta_fns;

static atomic_t dhcp_starts;
static atomic_t discovers;
static atomic_t requests;
static atomic_t sent_while_dormant;
static atomic_t port_calls;
static atomic_t port_offs;
static atomic_t conn_results;
static atomic_t if_downs;
static atomic_t if_ups;
static uint8_t lease_time = 200;
static atomic_t fail_port;
static atomic_t delay_port;
static atomic_t carrier_drop;
static atomic_t old_ap_deauth;
static atomic_t reject_assoc;
static atomic_t ignore_assoc;
static atomic_t fail_assoc;
static atomic_t assoc_calls;
static atomic_t server_off;
static int conn_status;
static uint8_t old_bssid[WIFI_MAC_ADDR_LEN];

static K_SEM_DEFINE(conn_sem, 0, 1);
static K_SEM_DEFINE(disc_sem, 0, 1);
static K_SEM_DEFINE(ap_sem, 0, 2);
static K_SEM_DEFINE(bound_sem, 0, 1);
static K_SEM_DEFINE(port_sem, 0, 1);
static K_SEM_DEFINE(assoc_sem, 0, 1);

int __real_hwsim_medium_xmit(uint8_t src_idx, const uint8_t *frame, uint16_t len, bool is_mgmt);
int __wrap_hwsim_medium_xmit(uint8_t src_idx, const uint8_t *frame, uint16_t len, bool is_mgmt);
extern const struct zep_wpa_supp_dev_ops __real_hwsim_wpa_supp_ops;
struct zep_wpa_supp_dev_ops __wrap_hwsim_wpa_supp_ops;

static uint16_t ip_checksum(const uint8_t *hdr)
{
	uint32_t sum = 0;

	for (int i = 0; i < IP_LEN; i += 2) {
		sum += sys_get_be16(&hdr[i]);
	}
	while ((sum >> 16) != 0U) {
		sum = (sum & 0xffffU) + (sum >> 16);
	}
	return (uint16_t)~sum;
}

static const uint8_t server[] = {192, 0, 2, 1};

static void dhcp_reply(const uint8_t *req, uint8_t type)
{
	static const uint8_t client[] = {192, 0, 2, 10};
	/* Message type, server identifier, lease time, netmask, end. */
	static const uint8_t options[] = {
		53, 1, 0, 54, 4, 192, 0, 2, 1, 51, 4, 0, 0, 0, 0, 1, 4, 255, 255, 255, 0, 255,
	};
	static uint8_t buf[OPT_OFF + 32];
	uint8_t *ip = &buf[ETH_LEN];
	uint8_t *udp = &ip[IP_LEN];
	uint8_t *bootp = &buf[DHCP_OFF];
	uint8_t *opt = &buf[OPT_OFF];

	memset(buf, 0, sizeof(buf));
	memcpy(buf, &req[6], 6);
	memcpy(&buf[6], net_if_get_link_addr(ap1)->addr, 6);
	sys_put_be16(NET_ETH_PTYPE_IP, &buf[12]);

	ip[0] = 0x45;
	sys_put_be16(sizeof(buf) - ETH_LEN, &ip[2]);
	ip[8] = 64;
	ip[9] = 17;
	memcpy(&ip[12], server, 4);
	memset(&ip[16], 0xff, 4);
	sys_put_be16(ip_checksum(ip), &ip[10]);

	sys_put_be16(67, &udp[0]);
	sys_put_be16(68, &udp[2]);
	sys_put_be16(sizeof(buf) - ETH_LEN - IP_LEN, &udp[4]);

	bootp[0] = 2;
	bootp[1] = 1;
	bootp[2] = 6;
	memcpy(&bootp[4], &req[DHCP_OFF + 4], 4);
	memcpy(&bootp[16], client, 4);
	memcpy(&bootp[28], &req[DHCP_OFF + 28], 16);
	sys_put_be32(0x63825363, &bootp[BOOTP_LEN]);

	memcpy(opt, options, sizeof(options));
	opt[2] = type;
	opt[LEASE_OFF] = lease_time;

	(void)__real_hwsim_medium_xmit(ap1_idx, buf, sizeof(buf), false);
}

/* Renewals are sent to the server address, which has to be resolved first. */
static void arp_reply(const uint8_t *req, uint16_t len)
{
	const uint8_t *mac = net_if_get_link_addr(ap1)->addr;
	uint8_t buf[ETH_LEN + 28];
	uint8_t *arp = &buf[ETH_LEN];

	if (len < sizeof(buf) || sys_get_be16(&req[12]) != NET_ETH_PTYPE_ARP ||
	    sys_get_be16(&req[ETH_LEN + 6]) != 1 ||
	    memcmp(&req[ETH_LEN + 24], server, sizeof(server)) != 0) {
		return;
	}

	memcpy(buf, req, sizeof(buf));
	memcpy(buf, &req[6], 6);
	memcpy(&buf[6], mac, 6);
	sys_put_be16(2, &arp[6]);
	memcpy(&arp[8], mac, 6);
	memcpy(&arp[14], server, sizeof(server));
	memcpy(&arp[18], &req[ETH_LEN + 8], 10);

	(void)__real_hwsim_medium_xmit(ap1_idx, buf, sizeof(buf), false);
}

static uint8_t dhcp_type(const uint8_t *frame, uint16_t len)
{
	uint16_t pos = OPT_OFF;

	if (len <= OPT_OFF || sys_get_be16(&frame[12]) != NET_ETH_PTYPE_IP ||
	    frame[ETH_LEN + 9] != 17 || sys_get_be16(&frame[ETH_LEN + IP_LEN + 2]) != 67) {
		return 0;
	}
	while (pos + 2 < len && frame[pos] != 255) {
		if (frame[pos] == 0) {
			pos++;
			continue;
		}
		if (frame[pos] == 53) {
			return frame[pos + 2];
		}
		pos += 2 + frame[pos + 1];
	}
	return 0;
}

int __wrap_hwsim_medium_xmit(uint8_t src_idx, const uint8_t *frame, uint16_t len, bool is_mgmt)
{
	int ret = __real_hwsim_medium_xmit(src_idx, frame, len, is_mgmt);
	uint8_t type;

	if (sta == NULL || src_idx != sta_idx || is_mgmt) {
		return ret;
	}

	type = dhcp_type(frame, len);
	if (type == 0) {
		arp_reply(frame, len);
		return ret;
	}
	if (net_if_is_dormant(sta)) {
		atomic_inc(&sent_while_dormant);
	}
	if (type == DHCP_DISCOVER) {
		atomic_inc(&discovers);
	} else if (type == DHCP_REQUEST) {
		atomic_inc(&requests);
	}
	if (atomic_get(&server_off) == 0) {
		dhcp_reply(frame, type == DHCP_DISCOVER ? DHCP_OFFER : DHCP_ACK);
	}
	return ret;
}

static void *ops_init(void *if_ctx, const char *name, struct zep_wpa_supp_dev_callbk_fns *fns)
{
	struct zep_drv_if_ctx *ctx = if_ctx;

	if (ctx->iface == net_if_get_first_wifi()) {
		sta_ctx = ctx;
		sta_fns = *fns;
	}
	return __real_hwsim_wpa_supp_ops.init(if_ctx, name, fns);
}

static int ops_get_capa(void *priv, struct wpa_driver_capa *capa)
{
	int ret = __real_hwsim_wpa_supp_ops.get_capa(priv, capa);

	if (IS_ENABLED(CONFIG_TEST_NON_SME) && sta_ctx != NULL && priv == sta_ctx->dev_priv) {
		capa->flags &= ~WPA_DRIVER_FLAGS_SME;
	}
	return ret;
}

/* The state that the nRF70 driver keeps, and its work item. */
static struct nrf_wifi_sta_link sta_link;
static bool link_authorized;
static bool link_carrier;
static k_timeout_t link_delay = K_NO_WAIT;

static void link_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	if (nrf_wifi_sta_link_operational(&sta_link, link_carrier, link_authorized)) {
		net_if_dormant_off(sta);
	} else {
		net_if_dormant_on(sta);
	}
}

static K_WORK_DELAYABLE_DEFINE(link_work, link_work_handler);

static void link_refresh(void)
{
	k_work_reschedule(&link_work, link_delay);
}

static bool is_nrf70_sta(void *priv)
{
	return IS_ENABLED(CONFIG_TEST_NRF70_LINK) && sta_ctx != NULL && priv == sta_ctx->dev_priv;
}

static int ops_scan2(void *priv, struct wpa_driver_scan_params *params)
{
	if (is_nrf70_sta(priv)) {
		nrf_wifi_sta_link_scan(&sta_link, link_authorized);
		link_refresh();
	}
	return __real_hwsim_wpa_supp_ops.scan2(priv, params);
}

static int ops_authenticate(void *priv, struct wpa_driver_auth_params *params,
			    struct wpa_bss *curr_bss)
{
	if (is_nrf70_sta(priv)) {
		nrf_wifi_sta_link_join(&sta_link, params->bssid);
	}
	return __real_hwsim_wpa_supp_ops.authenticate(priv, params, curr_bss);
}

static int ops_deauthenticate(void *priv, const char *addr, unsigned short reason_code)
{
	if (is_nrf70_sta(priv)) {
		nrf_wifi_sta_link_lost(&sta_link);
		link_refresh();
		return 0;
	}
	return __real_hwsim_wpa_supp_ops.deauthenticate(priv, addr, reason_code);
}

static void raise_deauth(const uint8_t *bssid)
{
	struct ieee80211_mgmt mgmt = {0};
	union wpa_event_data event = {0};

	memcpy(mgmt.bssid, bssid, sizeof(mgmt.bssid));
	event.deauth_info.addr = mgmt.bssid;
	event.deauth_info.reason_code = WLAN_REASON_DEAUTH_LEAVING;
	if (IS_ENABLED(CONFIG_TEST_NRF70_LINK)) {
		nrf_wifi_sta_link_disconnected(&sta_link, mgmt.bssid, link_authorized);
		link_refresh();
	}
	sta_fns.deauth(sta_ctx, &event, &mgmt);
}

/* What can still arrive from the old association while the station joins. */
static void leave_old_ap(void)
{
	struct k_work_sync sync;

	if (atomic_cas(&carrier_drop, 1, 0)) {
		link_carrier = false;
		nrf_wifi_sta_link_carrier_off(&sta_link, link_authorized);
		link_refresh();
		(void)k_work_flush_delayable(&link_work, &sync);
	}
	if (atomic_cas(&old_ap_deauth, 1, 0)) {
		raise_deauth(old_bssid);
	}
}

static int ops_associate(void *priv, struct wpa_driver_associate_params *params)
{
	if (sta_ctx == NULL || priv != sta_ctx->dev_priv) {
		return __real_hwsim_wpa_supp_ops.associate(priv, params);
	}

	atomic_inc(&assoc_calls);
	k_sem_give(&assoc_sem);
	if (IS_ENABLED(CONFIG_TEST_NRF70_LINK)) {
		leave_old_ap();
		link_carrier = true;
		link_refresh();
	}
	if (atomic_cas(&fail_assoc, 1, 0)) {
		return -EIO;
	}
	if (atomic_get(&ignore_assoc) != 0) {
		return 0;
	}
	if (atomic_cas(&reject_assoc, 1, 0)) {
		union wpa_event_data event = {0};

		event.assoc_reject.bssid = params->bssid;
		event.assoc_reject.status_code = WLAN_STATUS_UNSPECIFIED_FAILURE;
		if (IS_ENABLED(CONFIG_TEST_NON_SME)) {
			/* The supplicant does not deauthenticate here, so the
			 * driver itself has to report that the link is gone.
			 */
			net_if_dormant_on(sta);
		}
		sta_fns.assoc_resp(sta_ctx, &event, WLAN_STATUS_UNSPECIFIED_FAILURE);
		return 0;
	}
	return __real_hwsim_wpa_supp_ops.associate(priv, params);
}

static void port_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	(void)__real_hwsim_wpa_supp_ops.set_supp_port(sta_ctx->dev_priv, 1, sta_ctx->bssid);
}

static K_WORK_DELAYABLE_DEFINE(port_work, port_work_handler);

static int nrf70_set_supp_port(int authorized)
{
	link_authorized = authorized != 0;
	if (authorized != 0) {
		if (atomic_get(&fail_port) != 0) {
			nrf_wifi_sta_link_lost(&sta_link);
			link_refresh();
			return -EIO;
		}
		nrf_wifi_sta_link_authorized(&sta_link);
	}
	link_refresh();
	return 0;
}

static int ops_set_supp_port(void *priv, int authorized, char *bssid)
{
	if (sta_ctx != NULL && priv == sta_ctx->dev_priv && authorized == 0) {
		atomic_inc(&port_offs);
	}
	if (sta_ctx != NULL && priv == sta_ctx->dev_priv && authorized != 0) {
		atomic_inc(&port_calls);
		k_sem_give(&port_sem);
	}
	if (is_nrf70_sta(priv)) {
		return nrf70_set_supp_port(authorized);
	}
	if (sta_ctx != NULL && priv == sta_ctx->dev_priv && authorized != 0) {
		if (atomic_get(&fail_port) != 0) {
			return -EIO;
		}
		if (atomic_get(&delay_port) != 0) {
			/* Like a driver that updates its interface from a work item. */
			k_work_reschedule(&port_work, PORT_DELAY);
			return 0;
		}
	}
	return __real_hwsim_wpa_supp_ops.set_supp_port(priv, authorized, bssid);
}

static int wrap_ops(void)
{
	__wrap_hwsim_wpa_supp_ops = __real_hwsim_wpa_supp_ops;
	__wrap_hwsim_wpa_supp_ops.init = ops_init;
	__wrap_hwsim_wpa_supp_ops.get_capa = ops_get_capa;
	__wrap_hwsim_wpa_supp_ops.scan2 = ops_scan2;
	__wrap_hwsim_wpa_supp_ops.authenticate = ops_authenticate;
	__wrap_hwsim_wpa_supp_ops.deauthenticate = ops_deauthenticate;
	__wrap_hwsim_wpa_supp_ops.associate = ops_associate;
	__wrap_hwsim_wpa_supp_ops.set_supp_port = ops_set_supp_port;
	return 0;
}

/* Before the supplicant thread attaches to the interfaces. */
SYS_INIT(wrap_ops, PRE_KERNEL_1, 0);

static void ip_handler(struct net_mgmt_event_callback *cb, uint64_t event, struct net_if *iface)
{
	ARG_UNUSED(cb);

	if (iface != sta) {
		return;
	}
	if (event == NET_EVENT_IPV4_DHCP_START) {
		atomic_inc(&dhcp_starts);
	} else if (event == NET_EVENT_IPV4_DHCP_BOUND) {
		k_sem_give(&bound_sem);
	}
}

static void if_handler(struct net_mgmt_event_callback *cb, uint64_t event, struct net_if *iface)
{
	ARG_UNUSED(cb);

	if (iface != sta) {
		return;
	}
	if (event == NET_EVENT_IF_DOWN) {
		atomic_inc(&if_downs);
	} else if (event == NET_EVENT_IF_UP) {
		atomic_inc(&if_ups);
	}
}

static void wifi_handler(struct net_mgmt_event_callback *cb, uint64_t event, struct net_if *iface)
{
	const struct wifi_status *status = cb->info;

	if (event == NET_EVENT_WIFI_AP_ENABLE_RESULT) {
		k_sem_give(&ap_sem);
	} else if (iface == sta && event == NET_EVENT_WIFI_CONNECT_RESULT) {
		conn_status = status->status;
		atomic_inc(&conn_results);
		k_sem_give(&conn_sem);
	} else if (iface == sta && event == NET_EVENT_WIFI_DISCONNECT_RESULT) {
		k_sem_give(&disc_sem);
	}
}

static struct wifi_connect_req_params conn_params(const char *psk)
{
	return (struct wifi_connect_req_params){
		.ssid = (const uint8_t *)SSID,
		.ssid_length = strlen(SSID),
		.psk = (const uint8_t *)psk,
		.psk_length = strlen(psk),
		.security = WIFI_SECURITY_TYPE_PSK,
		.channel = 6,
		.band = WIFI_FREQ_BAND_2_4_GHZ,
	};
}

static struct wifi_connect_req_params open_params(void)
{
	return (struct wifi_connect_req_params){
		.ssid = (const uint8_t *)OPEN_SSID,
		.ssid_length = strlen(OPEN_SSID),
		.security = WIFI_SECURITY_TYPE_NONE,
		.channel = 6,
		.band = WIFI_FREQ_BAND_2_4_GHZ,
	};
}

static void connect_with(struct wifi_connect_req_params params)
{
	k_sem_reset(&conn_sem);
	k_sem_reset(&bound_sem);
	k_sem_reset(&port_sem);
	zassert_ok(net_mgmt(NET_REQUEST_WIFI_CONNECT, sta, &params, sizeof(params)),
		   "Connect request failed");
}

static void connect_start(const char *psk)
{
	connect_with(conn_params(psk));
}

static void wait_connected(void)
{
	do {
		/* The result of an earlier attempt can still be on its way. */
		zassert_ok(k_sem_take(&conn_sem, EVENT_TIMEOUT), "Not connected: %d", conn_status);
	} while (conn_status != 0);
}

static void wait_bound(void)
{
	wait_connected();
	if (!IS_ENABLED(CONFIG_WIFI_STA_AUTO_DHCPV4) &&
	    sta->config.dhcpv4.state == NET_DHCPV4_DISABLED) {
		/* The application starts the client, once. */
		net_dhcpv4_start(sta);
	}
	zassert_ok(k_sem_take(&bound_sem, BOUND_TIMEOUT), "No lease");
}

static void connect_bound(void)
{
	connect_start(PSK);
	wait_bound();
}

static void disconnect(void)
{
	k_sem_reset(&disc_sem);
	zassert_ok(net_mgmt(NET_REQUEST_WIFI_DISCONNECT, sta, NULL, 0), "Disconnect failed");
	zassert_ok(k_sem_take(&disc_sem, EVENT_TIMEOUT), "No disconnection result");
	k_msleep(500);
	zassert_false(net_if_is_up(sta), "Interface is up while disconnected");
}

static void clear_counts(void)
{
	atomic_clear(&dhcp_starts);
	atomic_clear(&discovers);
	atomic_clear(&requests);
	atomic_clear(&sent_while_dormant);
	atomic_clear(&port_calls);
	atomic_clear(&port_offs);
	atomic_clear(&conn_results);
	atomic_clear(&assoc_calls);
	atomic_clear(&if_downs);
	atomic_clear(&if_ups);
}

static void check_counts(const char *what, long starts, long discover, long request)
{
	k_msleep(SETTLE_MS);
	TC_PRINT("%s: starts %ld discovers %ld requests %ld port %ld/%ld down %ld up %ld "
		 "results %ld state %d\n",
		 what, (long)atomic_get(&dhcp_starts), (long)atomic_get(&discovers),
		 (long)atomic_get(&requests), (long)atomic_get(&port_calls),
		 (long)atomic_get(&port_offs), (long)atomic_get(&if_downs),
		 (long)atomic_get(&if_ups), (long)atomic_get(&conn_results),
		 sta->config.dhcpv4.state);
	zexpect_equal(atomic_get(&dhcp_starts), starts, "%s: DHCPv4 starts", what);
	zexpect_equal(atomic_get(&discovers), discover, "%s: DISCOVER messages", what);
	zexpect_equal(atomic_get(&requests), request, "%s: REQUEST messages", what);
	zexpect_equal(atomic_get(&sent_while_dormant), 0, "%s: DHCP before authorization", what);
	zexpect_false(sta_ctx->roaming, "%s: roaming flag left set", what);
}

/* hwsim access points do not disconnect stations. Report it to the supplicant
 * and take the link down like the hardware drivers do when it happens.
 */
static void remote_disconnect(void)
{
	uint8_t bssid[WIFI_MAC_ADDR_LEN];

	k_sem_reset(&conn_sem);
	k_sem_reset(&bound_sem);
	memcpy(bssid, sta_ctx->bssid, sizeof(bssid));
	raise_deauth(bssid);
	if (!IS_ENABLED(CONFIG_TEST_NRF70_LINK)) {
		net_if_dormant_on(sta);
	}
}

/* Tell the supplicant to roam to the other access point. */
static const uint8_t *roam_start(void)
{
	const uint8_t *b = net_if_get_link_addr(ap1)->addr;
	char cmd[64];

	if (memcmp(sta_ctx->bssid, b, WIFI_MAC_ADDR_LEN) == 0) {
		b = net_if_get_link_addr(ap2)->addr;
	}

	memcpy(old_bssid, sta_ctx->bssid, sizeof(old_bssid));
	k_sem_reset(&port_sem);
	k_sem_reset(&assoc_sem);
	snprintk(cmd, sizeof(cmd), "wpa_cli roam %02x:%02x:%02x:%02x:%02x:%02x", b[0], b[1], b[2],
		 b[3], b[4], b[5]);
	zassert_ok(shell_execute_cmd(shell_backend_dummy_get_ptr(), cmd), "%s", cmd);
	return b;
}

/* Roam and wait for the port to be authorized. */
static void roam(void)
{
	const uint8_t *b = roam_start();

	zassert_ok(k_sem_take(&port_sem, EVENT_TIMEOUT), "Port not authorized after roaming");
	k_msleep(100);
	zassert_mem_equal(sta_ctx->bssid, b, WIFI_MAC_ADDR_LEN, "Not on the other AP");
	zassert_true(net_if_is_up(sta), "Interface went down while roaming");
}

static void ap_enable(struct net_if *iface, struct wifi_connect_req_params params)
{
	zassert_ok(net_mgmt(NET_REQUEST_WIFI_AP_ENABLE, iface, &params, sizeof(params)),
		   "AP enable failed");
	zassert_ok(k_sem_take(&ap_sem, EVENT_TIMEOUT), "No AP enable result");
}

static uint8_t radio_index(struct net_if *iface)
{
	for (uint8_t i = 0; i < CONFIG_WIFI_HWSIM_NUM_RADIOS; i++) {
		struct hwsim_radio *radio = hwsim_medium_get_radio(i);

		if (radio != NULL && radio->iface == iface) {
			return i;
		}
	}
	zassert_unreachable("Interface has no radio");
	return 0;
}

static void find_iface(struct net_if *iface, void *user_data)
{
	struct net_if **ifaces = user_data;

	for (int i = 0; net_if_is_wifi(iface) && i < NUM_IFACES; i++) {
		if (ifaces[i] == NULL) {
			ifaces[i] = iface;
			break;
		}
	}
}

static void *suite_setup(void)
{
	static struct net_mgmt_event_callback ip_cb, if_cb, wifi_cb;
	struct net_if *ifaces[NUM_IFACES] = {0};

	net_if_foreach(find_iface, ifaces);
	zassert_not_null(ifaces[NUM_IFACES - 1], "%d radios are needed", NUM_IFACES);

	for (int i = 0; i < NUM_IFACES; i++) {
		for (int n = 0; n < 100 && wifi_nm_get_instance_iface(ifaces[i]) == NULL; n++) {
			k_msleep(100);
		}
		zassert_not_null(wifi_nm_get_instance_iface(ifaces[i]),
				 "Supplicant did not take interface %d", i);
	}

	ap1 = ifaces[1];
	ap2 = ifaces[2];
	ap1_idx = radio_index(ap1);
	sta_idx = radio_index(ifaces[0]);
	sta = ifaces[0];
	zassert_not_null(sta_ctx, "Driver ops not wrapped");

	net_mgmt_init_event_callback(&ip_cb, ip_handler,
				     NET_EVENT_IPV4_DHCP_START | NET_EVENT_IPV4_DHCP_BOUND);
	net_mgmt_add_event_callback(&ip_cb);
	net_mgmt_init_event_callback(&if_cb, if_handler, NET_EVENT_IF_DOWN | NET_EVENT_IF_UP);
	net_mgmt_add_event_callback(&if_cb);
	net_mgmt_init_event_callback(&wifi_cb, wifi_handler,
				     NET_EVENT_WIFI_CONNECT_RESULT |
					     NET_EVENT_WIFI_DISCONNECT_RESULT |
					     NET_EVENT_WIFI_AP_ENABLE_RESULT);
	net_mgmt_add_event_callback(&wifi_cb);

	ap_enable(ap1, conn_params(PSK));
	ap_enable(ap2, conn_params(PSK));
	ap_enable(ifaces[3], open_params());

	return NULL;
}

/* Start each test disconnected and dormant, with the client disabled and no
 * address to ask for again.
 */
static void before(void *fixture)
{
	static const struct net_in_addr none;

	ARG_UNUSED(fixture);

	atomic_clear(&fail_port);
	atomic_clear(&delay_port);
	atomic_clear(&carrier_drop);
	atomic_clear(&old_ap_deauth);
	link_delay = K_NO_WAIT;
	atomic_clear(&reject_assoc);
	atomic_clear(&ignore_assoc);
	atomic_clear(&fail_assoc);
	atomic_clear(&server_off);
	lease_time = 200;
	connect_start(PSK);
	zassert_ok(k_sem_take(&conn_sem, EVENT_TIMEOUT), "No connect result");
	disconnect();
	net_dhcpv4_stop(sta);
	zassert_ok(net_dhcpv4_set_reboot_hint(sta, &none));
	k_msleep(500);
	clear_counts();
}

static void after(void *fixture)
{
	ARG_UNUSED(fixture);

	atomic_clear(&fail_port);
	atomic_clear(&delay_port);
	atomic_clear(&carrier_drop);
	atomic_clear(&old_ap_deauth);
	link_delay = K_NO_WAIT;
	atomic_clear(&reject_assoc);
	atomic_clear(&ignore_assoc);
	atomic_clear(&fail_assoc);
	atomic_clear(&server_off);
	(void)k_work_cancel_delayable(&port_work);
	(void)net_mgmt(NET_REQUEST_WIFI_DISCONNECT, sta, NULL, 0);
	k_msleep(1000);
}

ZTEST(wifi_dhcp_lifecycle, test_connect)
{
	connect_bound();
	check_counts("connect", 1, 1, 1);
	zexpect_equal(atomic_get(&conn_results), 1, "Connect results");
}

/* Without the option the client is the application's to start. */
ZTEST(wifi_dhcp_lifecycle, test_connect_without_auto_start)
{
	Z_TEST_SKIP_IFDEF(CONFIG_WIFI_STA_AUTO_DHCPV4);

	connect_start(PSK);
	wait_connected();
	check_counts("connect without start", 0, 0, 0);
	zassert_equal(sta->config.dhcpv4.state, NET_DHCPV4_DISABLED, "Client was started");
}

/* IF_UP resumes the client, which asks for its address again (INIT-REBOOT). */
ZTEST(wifi_dhcp_lifecycle, test_reconnect)
{
	connect_bound();

	for (int i = 0; i < 5; i++) {
		clear_counts();
		disconnect();
		zassert_equal(sta->config.dhcpv4.state, NET_DHCPV4_INIT_REBOOT,
			      "Lease kept while disconnected");
		connect_bound();
		check_counts("reconnect", 0, 0, 1);
		zexpect_equal(atomic_get(&if_downs), 1, "IF_DOWN events");
		zexpect_equal(atomic_get(&if_ups), 1, "IF_UP events");
	}
}

/* The lease taken over by the INIT-REBOOT request is renewed at half its time. */
ZTEST(wifi_dhcp_lifecycle, test_renew_after_reconnect)
{
	connect_bound();
	disconnect();
	clear_counts();
	lease_time = 20;
	connect_bound();
	check_counts("reconnect and renew", 0, 0, 2);
	zassert_equal(sta->config.dhcpv4.state, NET_DHCPV4_BOUND, "Lease lost");
}

ZTEST(wifi_dhcp_lifecycle, test_repeated_disconnect)
{
	connect_bound();
	disconnect();
	clear_counts();

	for (int i = 0; i < 2; i++) {
		(void)net_mgmt(NET_REQUEST_WIFI_DISCONNECT, sta, NULL, 0);
		k_msleep(1000);
	}
	check_counts("repeated disconnect", 0, 0, 0);
	zassert_false(net_if_is_up(sta), "Interface is up while disconnected");

	connect_bound();
	check_counts("reconnect after repeated disconnect", 0, 0, 1);
}

/* The supplicant reconnects by itself after a remote disconnect. */
ZTEST(wifi_dhcp_lifecycle, test_remote_disconnect)
{
	connect_bound();
	k_msleep(SETTLE_MS);
	clear_counts();
	remote_disconnect();
	zassert_ok(k_sem_take(&bound_sem, BOUND_TIMEOUT), "No lease after remote disconnect");
	check_counts("remote disconnect", 0, 0, 1);
	zassert_equal(atomic_get(&port_calls), 1, "Port authorized more than once");
}

/* An open network has no handshake, but the port is authorized all the same. */
ZTEST(wifi_dhcp_lifecycle, test_open_network)
{
	connect_with(open_params());
	wait_bound();
	check_counts("open connect", 1, 1, 1);

	disconnect();
	clear_counts();
	connect_with(open_params());
	wait_bound();
	check_counts("open reconnect", 0, 0, 1);

	/* Another access point and network. */
	disconnect();
	clear_counts();
	connect_bound();
	check_counts("other network", 0, 0, 1);
}

ZTEST(wifi_dhcp_lifecycle, test_reconnect_other_ap)
{
	struct wifi_connect_req_params params = conn_params(PSK);
	struct net_if *aps[] = {ap1, ap2, ap1};

	ARRAY_FOR_EACH(aps, i) {
		const uint8_t *b = net_if_get_link_addr(aps[i])->addr;

		clear_counts();
		memcpy(params.bssid, b, sizeof(params.bssid));
		connect_with(params);
		wait_bound();
		zassert_mem_equal(sta_ctx->bssid, b, WIFI_MAC_ADDR_LEN, "Not on the chosen AP");
		check_counts("chosen AP", i == 0 ? 1 : 0, i == 0 ? 1 : 0, 1);
		disconnect();
	}
}

/* Notifications that do not come from a link change must not start the client
 * again.
 */
ZTEST(wifi_dhcp_lifecycle, test_repeated_if_up)
{
	connect_bound();
	k_msleep(SETTLE_MS);
	clear_counts();

	for (int i = 0; i < 3; i++) {
		net_if_dormant_off(sta);
		net_mgmt_event_notify(NET_EVENT_IF_UP, sta);
		k_msleep(500);
	}
	check_counts("repeated IF_UP", 0, 0, 0);
	zassert_equal(sta->config.dhcpv4.state, NET_DHCPV4_BOUND, "Lease lost");
}

/* The interface leaves dormancy only some time after the connect result. */
ZTEST(wifi_dhcp_lifecycle, test_delayed_link_up)
{
	atomic_set(&delay_port, 1);
	link_delay = PORT_DELAY;
	connect_bound();
	check_counts("delayed connect", 1, 1, 1);

	link_delay = K_NO_WAIT;
	disconnect();
	link_delay = PORT_DELAY;
	clear_counts();
	connect_bound();
	check_counts("delayed reconnect", 0, 0, 1);
}

/* Some drivers report the connection before the port is authorized. The client
 * may start then, but must stay silent until the interface is up.
 */
ZTEST(wifi_dhcp_lifecycle, test_early_connect_result)
{
	wifi_mgmt_raise_connect_result_event(sta, 0);
	check_counts("early connect result", AUTO_STARTS, 0, 0);

	clear_counts();
	connect_bound();
	check_counts("connect after early result", 1 - AUTO_STARTS, 1, 1);
}

ZTEST(wifi_dhcp_lifecycle, test_roam)
{
	connect_bound();
	k_msleep(SETTLE_MS);
	clear_counts();
	roam();
	check_counts("roam", ROAM_STARTS, 0, ROAM_STARTS);
	zassert_equal(sta->config.dhcpv4.state, NET_DHCPV4_BOUND, "No lease after roam");

	/* The supplicant closes the port in a roam. That is not a disconnect. */
	zexpect_true(atomic_get(&port_offs) > 0, "Port was not closed in the roam");
	zexpect_equal(atomic_get(&if_downs), 0, "IF_DOWN events in the roam");
	zexpect_equal(atomic_get(&if_ups), 0, "IF_UP events in the roam");

	/* The roam must not be remembered in the next connection. */
	disconnect();
	clear_counts();
	connect_bound();
	check_counts("reconnect after roam", 0, 0, 1);
}

ZTEST(wifi_dhcp_lifecycle, test_repeated_roam)
{
	connect_bound();
	k_msleep(SETTLE_MS);

	for (int i = 0; i < 4; i++) {
		clear_counts();
		roam();
		check_counts("repeated roam", ROAM_STARTS, 0, ROAM_STARTS);
		zexpect_equal(atomic_get(&if_downs), 0, "IF_DOWN events in the roam");
		zassert_equal(sta->config.dhcpv4.state, NET_DHCPV4_BOUND, "No lease after roam");
	}
}

/* The supplicant may authorize the port before or after the work item of the
 * driver has seen it closed. The roam must look the same in all cases, and
 * follow the roaming policy.
 */
static void check_work_roam(const char *what, k_timeout_t delay)
{
	struct net_in_addr addr = sta->config.dhcpv4.requested_ip;

	clear_counts();
	link_delay = delay;
	roam();
	check_counts(what, ROAM_STARTS, 0, ROAM_STARTS);
	zexpect_true(atomic_get(&port_offs) > 0, "%s: port was not closed", what);
	zexpect_equal(atomic_get(&if_downs), 0, "%s: IF_DOWN events", what);
	zexpect_equal(atomic_get(&if_ups), 0, "%s: IF_UP events", what);
	zassert_equal(sta->config.dhcpv4.state, NET_DHCPV4_BOUND, "%s: no lease", what);
	zexpect_equal(sta->config.dhcpv4.requested_ip.s_addr, addr.s_addr, "%s: address", what);
}

ZTEST(wifi_dhcp_lifecycle, test_roam_link_work)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_TEST_NRF70_LINK);

	connect_bound();
	k_msleep(SETTLE_MS);

	/* The work item runs in the roam, at about its end, and after it. */
	check_work_roam("roam, immediate work", K_NO_WAIT);
	check_work_roam("roam, short delay", K_MSEC(5));
	check_work_roam("roam, long delay", K_SECONDS(2));

	/* The carrier or a late disconnect of the old association. */
	atomic_set(&carrier_drop, 1);
	check_work_roam("roam, carrier drop", K_NO_WAIT);
	zexpect_equal(atomic_get(&carrier_drop), 0, "Carrier was not dropped");
	atomic_set(&old_ap_deauth, 1);
	check_work_roam("roam, old AP leaves", K_NO_WAIT);
	zexpect_equal(atomic_get(&old_ap_deauth), 0, "Old AP did not disconnect");

	/* Authorizing the port again is not a new link. */
	clear_counts();
	zassert_ok(__wrap_hwsim_wpa_supp_ops.set_supp_port(sta_ctx->dev_priv, 1, sta_ctx->bssid));
	check_counts("repeated authorization", 0, 0, 0);
	zexpect_equal(atomic_get(&if_ups), 0, "IF_UP events");

	/* A real disconnect after all that is still seen. */
	clear_counts();
	remote_disconnect();
	zassert_ok(k_sem_take(&bound_sem, BOUND_TIMEOUT), "No lease after remote disconnect");
	check_counts("remote disconnect after roams", 0, 0, 1);
	zexpect_equal(atomic_get(&if_downs), 1, "IF_DOWN events");
	zexpect_equal(atomic_get(&if_ups), 1, "IF_UP events");
}

/* The carrier is lost outside of a roam. */
ZTEST(wifi_dhcp_lifecycle, test_carrier_lost)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_TEST_NRF70_LINK);

	connect_bound();
	link_carrier = false;
	nrf_wifi_sta_link_carrier_off(&sta_link, link_authorized);
	link_refresh();
	k_msleep(100);
	zassert_false(net_if_is_up(sta), "Interface is up without a carrier");

	/* It does not come back on its own. */
	link_carrier = true;
	link_refresh();
	k_msleep(100);
	zassert_false(net_if_is_up(sta), "Interface is up without a new authorization");
}

/* The new access point refuses the station, which connects again by itself. The
 * link was lost, so this is a reconnect and not a roam.
 */
ZTEST(wifi_dhcp_lifecycle, test_roam_rejected)
{
	connect_bound();
	k_msleep(SETTLE_MS);
	clear_counts();
	atomic_set(&reject_assoc, 1);
	(void)roam_start();
	zassert_ok(k_sem_take(&port_sem, EVENT_TIMEOUT), "Did not connect again");
	zassert_equal(atomic_get(&reject_assoc), 0, "Association was not refused");
	check_counts("refused roam", 0, 0, 1);
	zexpect_equal(atomic_get(&if_downs), 1, "IF_DOWN events");
	zexpect_equal(atomic_get(&if_ups), 1, "IF_UP events");
	zassert_equal(sta->config.dhcpv4.state, NET_DHCPV4_BOUND, "No lease");
}

/* A refused first association must not make the next one look like a roam. */
static void check_connect_retry(atomic_t *fault)
{
	atomic_set(fault, 1);
	connect_bound();
	zassert_equal(atomic_get(fault), 0, "Association did not fail");
	zassert_true(atomic_get(&assoc_calls) >= 2, "Association was not repeated");
	check_counts("connect after a failed association", 1, 1, 1);
}

ZTEST(wifi_dhcp_lifecycle, test_association_rejected)
{
	check_connect_retry(&reject_assoc);
}

ZTEST(wifi_dhcp_lifecycle, test_association_error)
{
	check_connect_retry(&fail_assoc);
}

ZTEST(wifi_dhcp_lifecycle, test_disconnect_during_roam)
{
	connect_bound();
	k_msleep(SETTLE_MS);
	clear_counts();
	atomic_set(&ignore_assoc, 1);
	(void)roam_start();
	zassert_ok(k_sem_take(&assoc_sem, EVENT_TIMEOUT), "No association");
	/* The supplicant reports this as a failed connect, and not as a
	 * disconnect, so wait for the interface instead.
	 */
	zassert_ok(net_mgmt(NET_REQUEST_WIFI_DISCONNECT, sta, NULL, 0), "Disconnect failed");
	k_msleep(500);
	zassert_false(net_if_is_up(sta), "Interface is up while disconnected");
	atomic_clear(&ignore_assoc);
	check_counts("disconnect during roam", 0, 0, 0);
	zexpect_equal(atomic_get(&if_downs), 1, "IF_DOWN events");

	clear_counts();
	connect_bound();
	check_counts("reconnect after an interrupted roam", 0, 0, 1);
}

ZTEST(wifi_dhcp_lifecycle, test_disconnect_during_dhcp)
{
	atomic_set(&server_off, 1);
	connect_start(PSK);
	wait_connected();
	if (!IS_ENABLED(CONFIG_WIFI_STA_AUTO_DHCPV4)) {
		net_dhcpv4_start(sta);
	}
	k_msleep(SETTLE_MS);
	zassert_true(atomic_get(&discovers) > 0, "No DISCOVER");
	disconnect();
	clear_counts();
	check_counts("disconnected without a lease", 0, 0, 0);

	atomic_clear(&server_off);
	connect_bound();
	check_counts("reconnect without a lease", 0, 1, 1);
}

/* The driver fails to authorize the port: nothing may touch the client. */
ZTEST(wifi_dhcp_lifecycle, test_roam_port_failure)
{
	connect_bound();
	k_msleep(SETTLE_MS);
	clear_counts();
	atomic_set(&fail_port, 1);
	if (IS_ENABLED(CONFIG_TEST_NRF70_LINK)) {
		/* This driver then reports that the link is gone. */
		(void)roam_start();
		zassert_ok(k_sem_take(&port_sem, EVENT_TIMEOUT), "Port not authorized");
	} else {
		roam();
	}
	check_counts("failed roam", 0, 0, 0);
	zexpect_equal(net_if_is_up(sta), !IS_ENABLED(CONFIG_TEST_NRF70_LINK));
	atomic_clear(&fail_port);

	disconnect();
	clear_counts();
	connect_bound();
	check_counts("reconnect after failed roam", 0, 0, 1);
}

ZTEST(wifi_dhcp_lifecycle, test_reconnect_port_failure)
{
	connect_bound();
	disconnect();
	clear_counts();
	atomic_set(&fail_port, 1);
	connect_start(PSK);
	zassert_ok(k_sem_take(&port_sem, EVENT_TIMEOUT), "Port not authorized");
	check_counts("failed reconnect", 0, 0, 0);
	zassert_false(net_if_is_up(sta), "Interface is up without authorization");
}

ZTEST(wifi_dhcp_lifecycle, test_wrong_passphrase)
{
	connect_start(WRONG_PSK);
	zassert_ok(k_sem_take(&conn_sem, AUTH_FAIL_TIMEOUT), "No connect result");
	zassert_not_equal(conn_status, 0, "Connected with the wrong passphrase");
	check_counts("wrong passphrase", 0, 0, 0);
	zassert_equal(atomic_get(&port_calls), 0, "Port was authorized");
	zassert_false(net_if_is_up(sta), "Interface is up without authorization");
	(void)net_mgmt(NET_REQUEST_WIFI_DISCONNECT, sta, NULL, 0);
	k_msleep(1000);

	clear_counts();
	connect_bound();
	check_counts("connect after failure", 1, 1, 1);
}

ZTEST_SUITE(wifi_dhcp_lifecycle, NULL, suite_setup, before, after, NULL);

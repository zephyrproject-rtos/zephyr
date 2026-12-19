/*
 * Copyright 2025-2026 Morse Micro
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/wifi_mgmt.h>
#if defined(CONFIG_DNS_RESOLVER)
#include <zephyr/net/dns_resolve.h>
#endif
#include <zephyr/sys/util.h>
#include <zephyr/version.h>

#include "morsemicro.h"

#define MORSEMICRO_INVALID_RSSI (-9999)

LOG_MODULE_DECLARE(wifi_morsemicro_fno, CONFIG_WIFI_LOG_LEVEL);

K_MSGQ_DEFINE_STATIC(sta_event_msgq, sizeof(uint8_t), 8, 1);

struct morse_static_ipv4 {
	int addrs;
	struct net_in_addr addr;
	struct net_in_addr netmask;
	struct net_in_addr gw;
};

static void morse_apply_dhcp_lease(const struct mmfno_ip_status *status)
{
	struct morse_data *data = morse_get_data();
	struct net_in_addr ip;
	struct net_in_addr mask;
	struct net_in_addr gw;

	if (net_addr_pton(NET_AF_INET, status->ip_addr, &ip) != 0 ||
	    net_addr_pton(NET_AF_INET, status->netmask, &mask) != 0) {
		LOG_ERR("Unusable IPv4 address from the agent: %s", status->ip_addr);
		return;
	}

	if (net_addr_pton(NET_AF_INET, status->gateway, &gw) != 0) {
		gw = *net_ipv4_unspecified_address();
	}

	if (!net_ipv4_addr_cmp(&data->lease_addr, &ip)) {
		net_if_ipv4_addr_rm(data->iface, &data->lease_addr);
	}

	net_if_ipv4_addr_add(data->iface, &ip, NET_ADDR_DHCP, 0);
	data->lease_addr = ip;

	net_if_ipv4_set_gw(data->iface, &gw);

	net_if_ipv4_set_netmask_by_addr(data->iface, &ip, &mask);
}

#if defined(CONFIG_DNS_RESOLVER)
/* The chip runs DHCP itself, so we can pass its DNS servers back up to Zephyr */

#define N_DNS_SERVERS 2

static struct {
	struct k_work work;
	struct k_spinlock lock;
	mmfno_ipaddr_t pending[N_DNS_SERVERS];
	bool pending_dhcp;
	bool have_pending;
	struct net_sockaddr_in applied[N_DNS_SERVERS];
	int n_applied;
	bool applied_dhcp;
} dns_apply_work;

static void morse_dns_apply_work(struct k_work *work)
{
	mmfno_ipaddr_t servers_snapshot[N_DNS_SERVERS];
	k_spinlock_key_t key;
	struct net_sockaddr_in sa[N_DNS_SERVERS] = {0};
	/* +1 for NULL sentinel required by dns_resolve_reconfigure */
	const struct net_sockaddr *servers[N_DNS_SERVERS + 1] = {0};
	int interfaces[N_DNS_SERVERS];
	struct dns_resolve_context *ctx = dns_resolve_get_default();
	struct morse_data *data = morse_get_data();
	int if_index = net_if_get_by_iface(data->iface);
	bool dhcp;
	int n;
	int ret;

	ARG_UNUSED(work);

	if (morse_agent_invalid()) {
		return;
	}

	key = k_spin_lock(&dns_apply_work.lock);

	if (!dns_apply_work.have_pending) {
		k_spin_unlock(&dns_apply_work.lock, key);
		return;
	}

	memcpy(servers_snapshot, dns_apply_work.pending, sizeof(servers_snapshot));
	dhcp = dns_apply_work.pending_dhcp;
	dns_apply_work.have_pending = false;
	k_spin_unlock(&dns_apply_work.lock, key);

	n = 0;

	for (int i = 0; i < N_DNS_SERVERS && n < CONFIG_DNS_RESOLVER_MAX_SERVERS; i++) {
		struct net_in_addr addr;

		if (net_addr_pton(NET_AF_INET, servers_snapshot[i], &addr) != 0 ||
		    net_ipv4_is_addr_unspecified(&addr)) {
			continue;
		}

		sa[n].sin_family = NET_AF_INET;
		sa[n].sin_addr = addr;
		servers[n] = (struct net_sockaddr *)&sa[n];
		interfaces[n] = if_index;
		n++;
	}

	if (n == dns_apply_work.n_applied && dhcp == dns_apply_work.applied_dhcp &&
	    memcmp(sa, dns_apply_work.applied, n * sizeof(sa[0])) == 0) {
		return;
	}

	(void)dns_resolve_remove(ctx, if_index);
	dns_apply_work.n_applied = 0;

	if (n == 0) {
		return;
	}

	ret = dns_resolve_reconfigure_with_interfaces(ctx, NULL, servers, interfaces,
						      dhcp ? DNS_SOURCE_DHCPV4 : DNS_SOURCE_MANUAL);
	if (ret < 0) {
		LOG_WRN("Failed to set DNS server(s): %d", ret);
		return;
	}

	memcpy(dns_apply_work.applied, sa, n * sizeof(sa[0]));
	dns_apply_work.n_applied = n;
	dns_apply_work.applied_dhcp = dhcp;
	LOG_DBG("Configured %d DNS server(s) from the agent", n);
}

static void morse_dns_stash_and_submit(const mmfno_ipaddr_t *dns_servers, size_t src_size,
				       bool dhcp)
{
	struct morse_data *data = morse_get_data();
	k_spinlock_key_t key = k_spin_lock(&dns_apply_work.lock);

	memset(dns_apply_work.pending, 0, sizeof(dns_apply_work.pending));
	if (dns_servers != NULL) {
		memcpy(dns_apply_work.pending, dns_servers,
		       MIN(sizeof(dns_apply_work.pending), src_size));
	}
	dns_apply_work.pending_dhcp = dhcp;
	dns_apply_work.have_pending = true;
	k_spin_unlock(&dns_apply_work.lock, key);

	k_work_submit_to_queue(&data->workq, &dns_apply_work.work);
}
#endif /* CONFIG_DNS_RESOLVER */

static enum wifi_iface_state morse_sta_state_to_wifi_state(enum mmfno_sta_state state)
{
	switch (state) {
	case MMFNO_STA_STATE_DISCONNECTED:
		return WIFI_STATE_DISCONNECTED;
	case MMFNO_STA_STATE_CONNECTING:
		return WIFI_STATE_ASSOCIATING;
	case MMFNO_STA_STATE_CONNECTED:
		return WIFI_STATE_COMPLETED;
	default:
		return WIFI_STATE_UNKNOWN;
	}
}

static enum wifi_security_type morse_security_to_wifi_security(enum mmfno_security_type security)
{
	switch (security) {
	case MMFNO_SECURITY_TYPE_SAE:
		/* The agent only connects with SAE H2E */
		return WIFI_SECURITY_TYPE_SAE_H2E;
	case MMFNO_SECURITY_TYPE_OWE:
		return WIFI_SECURITY_TYPE_OWE;
	case MMFNO_SECURITY_TYPE_OPEN:
		return WIFI_SECURITY_TYPE_NONE;
	default:
		return WIFI_SECURITY_TYPE_UNKNOWN;
	}
}

static enum wifi_mfp_options morse_pmf_to_wifi_mfp(enum mmfno_pmf_mode pmf)
{
	switch (pmf) {
	case MMFNO_PMF_MODE_REQUIRED:
		return WIFI_MFP_REQUIRED;
	case MMFNO_PMF_MODE_DISABLED:
		return WIFI_MFP_DISABLE;
	default:
		return WIFI_MFP_UNKNOWN;
	}
}

static int morse_mgmt_iface_status(const struct device *dev, struct net_if *iface,
				   struct wifi_iface_status *status)
{
	struct mmfno *ctrl = morsemicro_fno_get_controller();
	struct mmfno_wlan_get_sta_status_rsp_args sta_rsp = {0};
	enum mmfno_status mstatus;
	struct mmfno_wlan_get_rssi_rsp_args rssi_rsp = {0};
	enum mmfno_security_type security;
	enum mmfno_pmf_mode pmf;

	ARG_UNUSED(dev);

	if (status == NULL) {
		return -EINVAL;
	}

	memset(status, 0, sizeof(*status));

	if (!net_if_is_carrier_ok(iface)) {
		status->state = WIFI_STATE_INTERFACE_DISABLED;
		return 0;
	}

	mstatus = mmfno_wlan_get_sta_status(ctrl, &sta_rsp);
	if (mstatus != MMFNO_STATUS_OK) {
		LOG_ERR("mmfno_wlan_get_sta_status: %d", mstatus);
		return morse_status_to_errno(mstatus);
	}

	status->state = morse_sta_state_to_wifi_state(sta_rsp.sta_status);

	if (status->state < WIFI_STATE_ASSOCIATING) {
		return 0;
	}

	memcpy(status->bssid, sta_rsp.bssid.addr, sizeof(status->bssid));
	status->rssi = mmfno_wlan_get_rssi(ctrl, &rssi_rsp) == MMFNO_STATUS_OK
			       ? rssi_rsp.rssi
			       : MORSEMICRO_INVALID_RSSI;

	mstatus = mmfno_get_wlan_ssid(ctrl, status->ssid, sizeof(status->ssid));
	if (mstatus != MMFNO_STATUS_OK) {
		status->ssid[0] = '\0';
	}

	status->ssid_len = strnlen(status->ssid, sizeof(status->ssid));

	status->security = mmfno_get_wlan_security(ctrl, &security) == MMFNO_STATUS_OK
				   ? morse_security_to_wifi_security(security)
				   : WIFI_SECURITY_TYPE_UNKNOWN;

	status->mfp = mmfno_get_wlan_pmf_mode(ctrl, &pmf) == MMFNO_STATUS_OK
			      ? morse_pmf_to_wifi_mfp(pmf)
			      : WIFI_MFP_UNKNOWN;

	status->wpa3_ent_type = WIFI_WPA3_ENTERPRISE_UNKNOWN;
	status->iface_mode = WIFI_MODE_INFRA;

	status->band = WIFI_FREQ_BAND_SUB_1_GHZ;
	status->link_mode = WIFI_HALOW;

	return 0;
}

void morse_raise_iface_status(bool connected)
{
	struct morse_data *data = morse_get_data();
	struct wifi_iface_status status = {
		.state = WIFI_STATE_DISCONNECTED,
	};

	if (connected && morse_mgmt_iface_status(NULL, data->iface, &status) != 0) {
		return;
	}

	wifi_mgmt_raise_iface_status_event(data->iface, &status);
}

bool morse_link_down(void)
{
	struct morse_data *data = morse_get_data();

	if (!atomic_test_and_clear_bit(&data->ip_link_up, 0)) {
		return false;
	}

	net_if_dormant_on(data->iface);

	if (net_ipv4_is_addr_unspecified(&data->lease_addr)) {
		return true;
	}

	net_if_ipv4_addr_rm(data->iface, &data->lease_addr);
	net_if_ipv4_set_gw(data->iface, net_ipv4_unspecified_address());
	data->lease_addr = *net_ipv4_unspecified_address();

#if defined(CONFIG_DNS_RESOLVER)
	morse_dns_stash_and_submit(NULL, 0, false);
#endif /* defined(CONFIG_DNS_RESOLVER) */

	return true;
}

static void morse_ip_status_deferred(struct k_work *work)
{
	struct morse_data *data = morse_get_data();
	const struct mmfno_ip_status *status;
	int link;

	ARG_UNUSED(work);

	if (morse_agent_invalid()) {
		return;
	}

	status = &data->ip_status_args.ip_link_status;
	link = status->link_state;
	if (link == MMFNO_IP_LINK_STATE_UP) {
		LOG_DBG("Link is up %s. Time: %u ms, ",
			status->dhcp_enabled ? "(DHCP)" : "(Static)", k_uptime_get_32());
		LOG_DBG("IP: %s,", status->ip_addr);
		LOG_DBG("Netmask: %s,", status->netmask);
		LOG_DBG("Gateway: %s", status->gateway);

		atomic_set_bit(&data->ip_link_up, 0);
		net_if_dormant_off(data->iface);
		net_if_up(data->iface);

		if (status->dhcp_enabled) {
			morse_apply_dhcp_lease(status);
		}
#if defined(CONFIG_DNS_RESOLVER)
		morse_dns_stash_and_submit(status->dns_servers, sizeof(status->dns_servers),
					   status->dhcp_enabled);
#endif /* defined(CONFIG_DNS_RESOLVER) */

		morse_raise_iface_status(true);
	} else {
		morse_link_down();
	}
}

static void morse_ip_status_event_handler(const struct mmfno_ip_link_status_event_args *event_args,
					  void *arg)
{
	struct morse_data *data = morse_get_data();

	ARG_UNUSED(arg);

	data->ip_status_args = *event_args;
	k_work_submit_to_queue(&data->workq, &data->ip_status_work);
}

static void morse_sta_event_deferred(struct k_work *work)
{
	uint8_t event;

	ARG_UNUSED(work);

	while (k_msgq_get(&sta_event_msgq, &event, K_NO_WAIT) == 0) {
		struct morse_data *data = morse_get_data();

		if (morse_agent_invalid()) {
			continue;
		}

		switch (event) {
		case MMFNO_STA_EVENT_CTRL_PORT_OPEN:
			k_work_cancel_delayable(&data->connect_timeout_work);
			atomic_clear_bit(&data->connect_in_progress, 0);
			wifi_mgmt_raise_connect_result_event(data->iface, WIFI_STATUS_CONN_SUCCESS);
			morse_raise_iface_status(true);
			break;
		case MMFNO_STA_EVENT_CTRL_PORT_CLOSED:
			morse_link_down();
			wifi_mgmt_raise_disconnect_result_event(data->iface,
								WIFI_REASON_DISCONN_SUCCESS);
			morse_raise_iface_status(false);
			break;
		default:
			break;
		}
	}
}

static void morse_sta_event_handler(const struct mmfno_wlan_sta_event_args *event_args, void *arg)
{
	struct morse_data *data = morse_get_data();
	uint8_t event = event_args->event;

	ARG_UNUSED(arg);

	if (event != MMFNO_STA_EVENT_CTRL_PORT_OPEN && event != MMFNO_STA_EVENT_CTRL_PORT_CLOSED) {
		return;
	}

	if (k_msgq_put(&sta_event_msgq, &event, K_NO_WAIT) != 0) {
		LOG_ERR("STA event %u dropped", event);
		return;
	}

	k_work_submit_to_queue(&data->workq, &data->sta_event_work);
}

void morse_connect_result(enum wifi_conn_status status)
{
	struct morse_data *data = morse_get_data();

	k_work_cancel_delayable(&data->connect_timeout_work);
	if (atomic_test_and_clear_bit(&data->connect_in_progress, 0)) {
		wifi_mgmt_raise_connect_result_event(data->iface, status);
	}
}

static void morse_wifi_connect_work(struct k_work *work)
{
	struct mmfno *ctrl = morsemicro_fno_get_controller();
	struct morse_data *data = morse_get_data();
	struct mmfno_wlan_connect_cmd_args connect_args = {
		/* The agent keeps trying until disconnected; connect_timeout_work ends it */
		.timeout = 0,
	};
	enum mmfno_status status;

	ARG_UNUSED(work);

	if (morse_agent_invalid()) {
		morse_connect_result(WIFI_STATUS_CONN_FAIL);
		return;
	}

	status = mmfno_wlan_connect(ctrl, &connect_args);
	if (status != MMFNO_STATUS_OK) {
		LOG_ERR("mmfno_wlan_connect: %d", status);
		morse_connect_result(WIFI_STATUS_CONN_FAIL);
		return;
	}

	if (!K_TIMEOUT_EQ(data->connect_timeout, K_FOREVER)) {
		k_work_reschedule_for_queue(&data->workq, &data->connect_timeout_work,
					    data->connect_timeout);
	}
}

static void morse_connect_timeout_work(struct k_work *work)
{
	struct mmfno *ctrl = morsemicro_fno_get_controller();
	struct morse_data *data = morse_get_data();
	enum mmfno_status status;

	ARG_UNUSED(work);

	if (!atomic_test_bit(&data->connect_in_progress, 0) || morse_agent_invalid()) {
		return;
	}

	LOG_ERR("Wi-Fi connect timed out");

	status = mmfno_wlan_disconnect(ctrl);
	if (status != MMFNO_STATUS_OK) {
		LOG_ERR("mmfno_wlan_disconnect: %d", status);
	}

	morse_connect_result(WIFI_STATUS_CONN_TIMEOUT);
}

static int morse_copy_credential(char *dst, size_t dst_size, const uint8_t *src, size_t len)
{
	if (len >= dst_size || (len > 0 && src == NULL)) {
		return -EINVAL;
	}

	if (len > 0) {
		memcpy(dst, src, len);
	}

	dst[len] = '\0';
	return 0;
}

static void morse_find_static_ipv4(struct net_if *iface, struct net_if_addr *ifaddr,
				   void *user_data)
{
	struct morse_static_ipv4 *config = user_data;

	ARG_UNUSED(iface);

	if (ifaddr->addr_type != NET_ADDR_MANUAL) {
		return;
	}

	config->addr = ifaddr->address.net_in_addr;
	config->addrs++;
}

static bool morse_ipv4_unicast(const struct net_in_addr *addr)
{
	return !net_ipv4_is_addr_unspecified(addr) && !net_ipv4_is_addr_mcast(addr) &&
	       !net_ipv4_is_addr_loopback(addr) && addr->s_addr != net_htonl(INADDR_BROADCAST);
}

static int morse_check_static_ipv4(const struct morse_static_ipv4 *config)
{
	uint32_t host_bits;
	uint32_t host;

	if (config->addrs > 1) {
		LOG_ERR("Only one static IPv4 address is supported, found %d", config->addrs);
		return -EINVAL;
	}

	if (!morse_ipv4_unicast(&config->addr)) {
		LOG_ERR("Invalid static IPv4 address");
		return -EINVAL;
	}

	host_bits = ~net_ntohl(config->netmask.s_addr);
	if (host_bits == UINT32_MAX || (host_bits & (host_bits + 1U)) != 0U) {
		LOG_ERR("Invalid static IPv4 netmask");
		return -EINVAL;
	}

	host = net_ntohl(config->addr.s_addr) & host_bits;
	if (host_bits > 1U && (host == 0U || host == host_bits)) {
		LOG_ERR("Static IPv4 address is not a host address in its subnet");
		return -EINVAL;
	}

	if (net_ipv4_is_addr_unspecified(&config->gw)) {
		return 0;
	}

	if (!morse_ipv4_unicast(&config->gw) || net_ipv4_addr_cmp(&config->gw, &config->addr) ||
	    ((config->gw.s_addr ^ config->addr.s_addr) & config->netmask.s_addr) != 0U) {
		LOG_ERR("Invalid static IPv4 gateway");
		return -EINVAL;
	}

	return 0;
}

static int morse_get_static_ipv4(struct morse_static_ipv4 *config)
{
	struct morse_data *data = morse_get_data();

	memset(config, 0, sizeof(*config));

	net_if_ipv4_addr_foreach(data->iface, morse_find_static_ipv4, config);
	if (config->addrs == 0) {
		return 0;
	}

	config->netmask = net_if_ipv4_get_netmask_by_addr(data->iface, &config->addr);
	config->gw = net_if_ipv4_get_gw(data->iface);

	return morse_check_static_ipv4(config);
}

static int morse_set_static_ipv4(const struct morse_static_ipv4 *config)
{
	struct mmfno *ctrl = morsemicro_fno_get_controller();
	char addr[NET_IPV4_ADDR_LEN];
	char netmask[NET_IPV4_ADDR_LEN];
	char gw[NET_IPV4_ADDR_LEN] = "";
	enum mmfno_status status;

	net_addr_ntop(NET_AF_INET, &config->addr, addr, sizeof(addr));
	net_addr_ntop(NET_AF_INET, &config->netmask, netmask, sizeof(netmask));
	if (!net_ipv4_is_addr_unspecified(&config->gw)) {
		net_addr_ntop(NET_AF_INET, &config->gw, gw, sizeof(gw));
	}

	status = mmfno_set_ip_ip_addr(ctrl, addr);
	if (status != MMFNO_STATUS_OK) {
		LOG_ERR("Unable to set ip.ip_addr: %d", status);
		return morse_status_to_errno(status);
	}

	status = mmfno_set_ip_netmask(ctrl, netmask);
	if (status != MMFNO_STATUS_OK) {
		LOG_ERR("Unable to set ip.netmask: %d", status);
		return morse_status_to_errno(status);
	}

	status = mmfno_set_ip_gateway(ctrl, gw);
	if (status != MMFNO_STATUS_OK) {
		LOG_ERR("Unable to set ip.gateway: %d", status);
		return morse_status_to_errno(status);
	}

	return 0;
}

static int morse_set_ip_settings(const struct morse_static_ipv4 *config)
{
	struct mmfno *ctrl = morsemicro_fno_get_controller();
	bool dhcp = config->addrs == 0;
	bool current_dhcp = false;
	enum mmfno_status status;
	int ret;

	if (dhcp && mmfno_get_ip_dhcp_enabled(ctrl, &current_dhcp) == MMFNO_STATUS_OK &&
	    current_dhcp) {
		return 0;
	}

	status = mmfno_set_ip_dhcp_enabled(ctrl, dhcp);
	if (status != MMFNO_STATUS_OK) {
		LOG_ERR("Unable to set ip.dhcp_enabled: %d", status);
		return morse_status_to_errno(status);
	}

	if (!dhcp) {
		ret = morse_set_static_ipv4(config);
		if (ret != 0) {
			return ret;
		}
	}

	status = mmfno_ip_reload(ctrl);
	if (status != MMFNO_STATUS_OK) {
		LOG_ERR("Unable to reload IP settings: %d", status);
	}

	return morse_status_to_errno(status);
}

static int morse_mgmt_connect(const struct device *dev, struct net_if *iface,
			      struct wifi_connect_req_params *params)
{
	struct mmfno *ctrl = morsemicro_fno_get_controller();
	struct morse_data *data = dev->data;
	char ssid[MMFNO_WLAN_SSID_MAXLEN + 1];
	char password[MMFNO_WLAN_PASSWORD_MAXLEN + 1];
	struct morse_static_ipv4 ipv4;
	enum mmfno_security_type security;
	int ret;
	const uint8_t *pass;
	size_t pass_len;
	enum mmfno_status status;

	switch (params->security) {
	case WIFI_SECURITY_TYPE_SAE_AUTO:
		LOG_DBG("SAE HNP not supported, connecting with SAE H2E only");
		__fallthrough;
	case WIFI_SECURITY_TYPE_SAE_H2E:
		security = MMFNO_SECURITY_TYPE_SAE;
		break;
	case WIFI_SECURITY_TYPE_OWE:
		security = MMFNO_SECURITY_TYPE_OWE;
		break;
	default:
		LOG_WRN("Unsupported security: %s", wifi_security_txt(params->security));
		return -ENOTSUP;
	}

	if (params->timeout < 0 && params->timeout != SYS_FOREVER_MS) {
		LOG_WRN("Invalid connect timeout: %d", params->timeout);
		return -EINVAL;
	}

	pass = params->psk;
	pass_len = params->psk_length;

	if (params->sae_password != NULL) {
		pass = params->sae_password;
		pass_len = params->sae_password_length;
	} else if (params->psk_is_pbkdf2) {
		return -ENOTSUP;
	}

	ret = morse_copy_credential(ssid, sizeof(ssid), params->ssid, params->ssid_length);
	if (ret != 0) {
		return ret;
	}

	ret = morse_copy_credential(password, sizeof(password), pass, pass_len);
	if (ret != 0) {
		return ret;
	}

	ret = morse_get_static_ipv4(&ipv4);
	if (ret != 0) {
		return ret;
	}

	if (morse_agent_invalid()) {
		return -EAGAIN;
	}

	if (!net_if_is_carrier_ok(iface) || !net_if_is_admin_up(iface)) {
		return -EIO;
	}

	if (atomic_test_and_set_bit(&data->connect_in_progress, 0)) {
		return -EINPROGRESS;
	}

	ret = morse_set_ip_settings(&ipv4);
	if (ret != 0) {
		atomic_clear_bit(&data->connect_in_progress, 0);
		return ret;
	}

	status = mmfno_set_wlan_ssid(ctrl, ssid);
	if (status != MMFNO_STATUS_OK) {
		LOG_ERR("mmfno_set_wlan_ssid: %d", status);
		atomic_clear_bit(&data->connect_in_progress, 0);
		return morse_status_to_errno(status);
	}

	status = mmfno_set_wlan_security(ctrl, security);
	if (status != MMFNO_STATUS_OK) {
		LOG_ERR("mmfno_set_wlan_security: %d", status);
		atomic_clear_bit(&data->connect_in_progress, 0);
		return morse_status_to_errno(status);
	}

	if (security == MMFNO_SECURITY_TYPE_SAE) {
		status = mmfno_set_wlan_password(ctrl, password);
		if (status != MMFNO_STATUS_OK) {
			LOG_ERR("mmfno_set_wlan_password: %d", status);
			atomic_clear_bit(&data->connect_in_progress, 0);
			return morse_status_to_errno(status);
		}
	}

	if (params->timeout == SYS_FOREVER_MS) {
		data->connect_timeout = K_FOREVER;
	} else if (params->timeout == 0) {
		data->connect_timeout = K_MSEC(CONFIG_WIFI_MORSEMICRO_FNO_CONNECT_TIMEOUT);
	} else {
		data->connect_timeout = K_SECONDS(params->timeout);
	}

	k_work_submit_to_queue(&data->workq, &data->connect_work);

	return 0;
}

static int morse_mgmt_disconnect(const struct device *dev, struct net_if *iface)
{
	struct mmfno *ctrl = morsemicro_fno_get_controller();
	struct morse_data *data = dev->data;
	struct mmfno_wlan_get_sta_status_rsp_args sta_rsp = {0};
	enum mmfno_status status;
	bool connecting;

	if (morse_agent_invalid()) {
		return -EAGAIN;
	}

	connecting = atomic_test_bit(&data->connect_in_progress, 0);
	if (connecting) {
		k_work_cancel(&data->connect_work);
	}

	if (!connecting && mmfno_wlan_get_sta_status(ctrl, &sta_rsp) == MMFNO_STATUS_OK &&
	    sta_rsp.sta_status == MMFNO_STA_STATE_DISCONNECTED) {
		return -EALREADY;
	}

	status = mmfno_wlan_disconnect(ctrl);
	morse_connect_result(WIFI_STATUS_CONN_FAIL);
	if (status != MMFNO_STATUS_OK) {
		LOG_ERR("mmfno_wlan_disconnect: %d", status);
		return morse_status_to_errno(status);
	}

	return 0;
}

static enum mmfno_status morse_set_sta_event_en(bool *changed)
{
	struct mmfno *ctrl = morsemicro_fno_get_controller();
	bool enabled = false;
	enum mmfno_status status;

	if (mmfno_get_wlan_sta_event_en(ctrl, &enabled) == MMFNO_STATUS_OK && enabled) {
		return MMFNO_STATUS_OK;
	}

	status = mmfno_set_wlan_sta_event_en(ctrl, true);
	if (status != MMFNO_STATUS_OK) {
		LOG_ERR("Unable to enable agent STA events: %d", status);
		return status;
	}

	*changed = true;
	return MMFNO_STATUS_OK;
}

enum mmfno_status morse_commit_wlan_settings(void)
{
	struct mmfno *ctrl = morsemicro_fno_get_controller();
	bool changed = false;
	enum mmfno_status status = morse_set_sta_event_en(&changed);

	if (status != MMFNO_STATUS_OK) {
		return status;
	}

	if (!changed) {
		LOG_DBG("No change needed to WLAN settings");
		return MMFNO_STATUS_OK;
	}

	status = mmfno_wlan_commit_all(ctrl);
	if (status != MMFNO_STATUS_OK) {
		LOG_ERR("Unable to commit WLAN settings: %d", status);
	}

	return status;
}

static int morse_mgmt_get_version(const struct device *dev, struct net_if *iface,
				  struct wifi_version *version)
{
	struct morse_data *data = dev->data;

	version->drv_version = KERNEL_VERSION_STRING;
	version->fw_version = data->fw_version;
	return 0;
}

static int morse_mgmt_reg_domain(const struct device *dev, struct net_if *iface,
				 struct wifi_reg_domain *reg_dom)
{
	struct mmfno *ctrl = morsemicro_fno_get_controller();
	struct morse_data *data = dev->data;
	struct mmfno_country_code current = {0};
	enum mmfno_status status;

	ARG_UNUSED(iface);

	if (morse_agent_invalid()) {
		return -EAGAIN;
	}

	status = mmfno_get_wlan_country_code(ctrl, &current);
	if (status != MMFNO_STATUS_OK) {
		LOG_ERR("Failed to get country code: %d", status);
		return morse_status_to_errno(status);
	}

	switch (reg_dom->oper) {
	case WIFI_MGMT_SET: {
		struct mmfno_country_code requested = {
			.country_code = {reg_dom->country_code[0], reg_dom->country_code[1], '\0'},
		};
		int ret;

		if (!reg_dom->force && memcmp(&current, &requested, 2 * sizeof(char)) == 0) {
			LOG_INF("requested country matches current, skipping");
			return 0;
		}

		status = mmfno_set_wlan_country_code(ctrl, &requested);
		if (status != MMFNO_STATUS_OK) {
			LOG_ERR("Unable to set new country code: %d", status);
			return morse_status_to_errno(status);
		}

		status = mmfno_wlan_commit_all(ctrl);
		if (status != MMFNO_STATUS_OK) {
			LOG_WRN("Unable to commit country code, agent reboots fall back to %s: %d",
				current.country_code, status);
			return morse_status_to_errno(status);
		}

		k_sem_reset(&data->restart_done);
		ret = morse_datalink_reset();
		if (ret != 0) {
			return ret;
		}

		if (k_sem_take(&data->restart_done, K_MSEC(MORSEMICRO_AGENT_RESTART_TIMEOUT_MS)) !=
		    0) {
			LOG_ERR("Agent did not restart after the region change");
			return -ETIMEDOUT;
		}

		return 0;
	}

	case WIFI_MGMT_GET: {

		reg_dom->country_code[0] = current.country_code[0];
		reg_dom->country_code[1] = current.country_code[1];
		return 0;
	}

	default:
		return -ENOTSUP;
	}
}

const struct wifi_mgmt_ops morse_mgmt_api = {
	.scan = morse_mgmt_scan,
	.connect = morse_mgmt_connect,
	.disconnect = morse_mgmt_disconnect,
	.get_version = morse_mgmt_get_version,
	.iface_status = morse_mgmt_iface_status,
	.reg_domain = morse_mgmt_reg_domain,
};

void morse_wifi_mgmt_init(void)
{
	struct mmfno *ctrl = morsemicro_fno_get_controller();
	struct morse_data *data = morse_get_data();

	k_work_init(&data->connect_work, morse_wifi_connect_work);
	k_work_init_delayable(&data->connect_timeout_work, morse_connect_timeout_work);
	k_work_init(&data->sta_event_work, morse_sta_event_deferred);
	k_work_init(&data->ip_status_work, morse_ip_status_deferred);
#if defined(CONFIG_DNS_RESOLVER)
	k_work_init(&dns_apply_work.work, morse_dns_apply_work);
#endif

	mmfno_register_ip_link_status_event_handler(ctrl, morse_ip_status_event_handler, NULL);
	mmfno_register_wlan_sta_event_handler(ctrl, morse_sta_event_handler, NULL);
}

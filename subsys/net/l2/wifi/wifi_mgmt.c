/*
 * Copyright (c) 2016 Intel Corporation.
 * Copyright 2024 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#undef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L /* For strnlen() */

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(net_wifi_mgmt, CONFIG_NET_L2_WIFI_MGMT_LOG_LEVEL);

#include <errno.h>
#include <string.h>
#include <stdio.h>
#include <zephyr/toolchain.h>
#include <zephyr/net/net_core.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_log.h>
#include <zephyr/net/wifi_mgmt.h>
#ifdef CONFIG_WIFI_NM
#include <zephyr/net/wifi_nm.h>
#endif /* CONFIG_WIFI_NM */
#include <zephyr/net/wifi_utils.h>
#include <zephyr/sys/__assert.h>

#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_ROAMING
#define MAX_NEIGHBOR_AP_LIMIT 6U
#define MAX_EVENT_STR_LEN 32

struct wifi_rrm_neighbor_ap_t {
	char ssid[WIFI_SSID_MAX_LEN + 1];
	uint8_t bssid[WIFI_SSID_MAX_LEN];
	uint8_t bssid_info[WIFI_SSID_MAX_LEN];
	int op_class;
	int channel;
	int phy_type;
};

struct wifi_rrm_neighbor_report_t {
	struct wifi_rrm_neighbor_ap_t neighbor_ap[MAX_NEIGHBOR_AP_LIMIT];
	int neighbor_cnt;
};

struct wifi_roaming_params {
	struct wifi_rrm_neighbor_report_t neighbor_rep;
	int roaming_cnt_11k;
	int roaming_cnt_11v;
};

static struct wifi_roaming_params roaming_params;
#endif

const char *wifi_security_txt(enum wifi_security_type security)
{
	switch (security) {
	case WIFI_SECURITY_TYPE_NONE:
		return "OPEN";
	case WIFI_SECURITY_TYPE_OWE:
		return "OWE";
	case WIFI_SECURITY_TYPE_PSK:
		return "WPA2-PSK";
	case WIFI_SECURITY_TYPE_PSK_SHA256:
		return "WPA2-PSK-SHA256";
	case WIFI_SECURITY_TYPE_SAE_HNP:
		return "WPA3-SAE-HNP";
	case WIFI_SECURITY_TYPE_SAE_H2E:
		return "WPA3-SAE-H2E";
	case WIFI_SECURITY_TYPE_SAE_AUTO:
		return "WPA3-SAE-AUTO";
	case WIFI_SECURITY_TYPE_WAPI:
		return "WAPI";
	case WIFI_SECURITY_TYPE_EAP_TLS:
		return "EAP-TLS";
	case WIFI_SECURITY_TYPE_WEP:
		return "WEP";
	case WIFI_SECURITY_TYPE_WPA_PSK:
		return "WPA-PSK";
	case WIFI_SECURITY_TYPE_WPA_AUTO_PERSONAL:
		return "WPA/WPA2/WPA3 PSK";
	case WIFI_SECURITY_TYPE_DPP:
		return "DPP";
	case WIFI_SECURITY_TYPE_EAP_PEAP_MSCHAPV2:
		return "EAP-PEAP-MSCHAPV2";
	case WIFI_SECURITY_TYPE_EAP_PEAP_GTC:
		return "EAP-PEAP-GTC";
	case WIFI_SECURITY_TYPE_EAP_TTLS_MSCHAPV2:
		return "EAP-TTLS-MSCHAPV2";
	case WIFI_SECURITY_TYPE_EAP_PEAP_TLS:
		return "EAP-PEAP-TLS";
	case WIFI_SECURITY_TYPE_FT_PSK:
		return "FT-PSK";
	case WIFI_SECURITY_TYPE_FT_SAE:
		return "FT-SAE";
	case WIFI_SECURITY_TYPE_FT_EAP:
		return "FT-EAP";
	case WIFI_SECURITY_TYPE_FT_EAP_SHA384:
		return "FT-EAP-SHA384";
	case WIFI_SECURITY_TYPE_SAE_EXT_KEY:
		return "WPA3-SAE-EXT-KEY";
	case WIFI_SECURITY_TYPE_WEP_OPEN:
		return "WEP-OPEN";
	case WIFI_SECURITY_TYPE_WEP_SHARED:
		return "WEP-SHARED";
	case WIFI_SECURITY_TYPE_UNKNOWN:
	default:
		return "UNKNOWN";
	}
}

const char *wifi_wep_key_type_txt(enum wifi_wep_key_type wep_key_type)
{
	switch (wep_key_type) {
	case WIFI_WEP_KEY_TYPE_64:
		return " (64-bit key)";
	case WIFI_WEP_KEY_TYPE_128:
		return " (128-bit key)";
	case WIFI_WEP_KEY_TYPE_UNKNOWN:
	default:
		return "";
	}
}

const char *wifi_wpa3_enterprise_txt(enum wifi_wpa3_enterprise_type wpa3_ent)
{
	switch (wpa3_ent) {
	case WIFI_WPA3_ENTERPRISE_SUITEB:
		return "WPA3-SuiteB";
	case WIFI_WPA3_ENTERPRISE_SUITEB_192:
		return "WPA3-SuiteB-192";
	case WIFI_WPA3_ENTERPRISE_ONLY:
		return "WPA3-Enterprise-Only";
	default:
		return "";
	}
}

const char *wifi_mfp_txt(enum wifi_mfp_options mfp)
{
	switch (mfp) {
	case WIFI_MFP_DISABLE:
		return "Disable";
	case WIFI_MFP_OPTIONAL:
		return "Optional";
	case WIFI_MFP_REQUIRED:
		return "Required";
	case WIFI_MFP_UNKNOWN:
	default:
		return "UNKNOWN";
	}
}

const char *wifi_band_txt(enum wifi_frequency_bands band)
{
	switch (band) {
	case WIFI_FREQ_BAND_2_4_GHZ:
		return "2.4GHz";
	case WIFI_FREQ_BAND_5_GHZ:
		return "5GHz";
	case WIFI_FREQ_BAND_6_GHZ:
		return "6GHz";
	case WIFI_FREQ_BAND_SUB_1_GHZ:
		return "Sub-1GHz";
	case WIFI_FREQ_BAND_UNKNOWN:
	default:
		return "UNKNOWN";
	}
}

const char *wifi_bandwidth_txt(enum wifi_frequency_bandwidths bandwidth)
{
	switch (bandwidth) {
	case WIFI_FREQ_BANDWIDTH_20MHZ:
		return "20 MHz";
	case WIFI_FREQ_BANDWIDTH_40MHZ:
		return "40 MHz";
	case WIFI_FREQ_BANDWIDTH_80MHZ:
		return "80 MHz";
	case WIFI_FREQ_BANDWIDTH_1MHZ:
		return "1 MHz";
	case WIFI_FREQ_BANDWIDTH_2MHZ:
		return "2 MHz";
	case WIFI_FREQ_BANDWIDTH_4MHZ:
		return "4 MHz";
	case WIFI_FREQ_BANDWIDTH_8MHZ:
		return "8 MHz";
	case WIFI_FREQ_BANDWIDTH_UNKNOWN:
	default:
		return "UNKNOWN";
	}
}

const char *wifi_state_txt(enum wifi_iface_state state)
{
	switch (state) {
	case WIFI_STATE_DISCONNECTED:
		return "DISCONNECTED";
	case WIFI_STATE_INACTIVE:
		return "INACTIVE";
	case WIFI_STATE_INTERFACE_DISABLED:
		return "INTERFACE_DISABLED";
	case WIFI_STATE_SCANNING:
		return "SCANNING";
	case WIFI_STATE_AUTHENTICATING:
		return "AUTHENTICATING";
	case WIFI_STATE_ASSOCIATING:
		return "ASSOCIATING";
	case WIFI_STATE_ASSOCIATED:
		return "ASSOCIATED";
	case WIFI_STATE_4WAY_HANDSHAKE:
		return "4WAY_HANDSHAKE";
	case WIFI_STATE_GROUP_HANDSHAKE:
		return "GROUP_HANDSHAKE";
	case WIFI_STATE_COMPLETED:
		return "COMPLETED";
	case WIFI_STATE_UNKNOWN:
	default:
		return "UNKNOWN";
	}
}

const char *wifi_mode_txt(enum wifi_iface_mode mode)
{
	switch (mode) {
	case WIFI_MODE_INFRA:
		return "STATION";
	case WIFI_MODE_IBSS:
		return "ADHOC";
	case WIFI_MODE_AP:
		return "ACCESS POINT";
	case WIFI_MODE_P2P_GO:
		return "P2P GROUP OWNER";
	case WIFI_MODE_P2P_GROUP_FORMATION:
		return "P2P GROUP FORMATION";
	case WIFI_MODE_MESH:
		return "MESH";
	case WIFI_MODE_UNKNOWN:
	default:
		return "UNKNOWN";
	}
}

const char *wifi_link_mode_txt(enum wifi_link_mode link_mode)
{
	switch (link_mode) {
	case WIFI_0:
		return "WIFI 0 (802.11)";
	case WIFI_1:
		return "WIFI 1 (802.11b)";
	case WIFI_2:
		return "WIFI 2 (802.11a)";
	case WIFI_3:
		return "WIFI 3 (802.11g)";
	case WIFI_4:
		return "WIFI 4 (802.11n/HT)";
	case WIFI_5:
		return "WIFI 5 (802.11ac/VHT)";
	case WIFI_6:
		return "WIFI 6 (802.11ax/HE)";
	case WIFI_6E:
		return "WIFI 6E (802.11ax 6GHz/HE)";
	case WIFI_7:
		return "WIFI 7 (802.11be/EHT)";
	case WIFI_HALOW:
		return "WIFI HaLow (802.11ah/S1G)";
	case WIFI_LINK_MODE_UNKNOWN:
	default:
		return "UNKNOWN";
	}
}

const char *wifi_ps_txt(enum wifi_ps ps_name)
{
	switch (ps_name) {
	case WIFI_PS_DISABLED:
		return "Power save disabled";
	case WIFI_PS_ENABLED:
		return "Power save enabled";
	default:
		return "UNKNOWN";
	}
}

const char *wifi_ps_mode_txt(enum wifi_ps_mode ps_mode)
{
	switch (ps_mode) {
	case WIFI_PS_MODE_LEGACY:
		return "Legacy power save";
	case WIFI_PS_MODE_WMM:
		return "WMM power save";
	default:
		return "UNKNOWN";
	}
}

const char *wifi_twt_operation_txt(enum wifi_twt_operation twt_operation)
{
	switch (twt_operation) {
	case WIFI_TWT_SETUP:
		return "TWT setup";
	case WIFI_TWT_TEARDOWN:
		return "TWT teardown";
	default:
		return "UNKNOWN";
	}
}

const char *wifi_twt_negotiation_type_txt(enum wifi_twt_negotiation_type twt_negotiation)
{
	switch (twt_negotiation) {
	case WIFI_TWT_INDIVIDUAL:
		return "TWT individual negotiation";
	case WIFI_TWT_BROADCAST:
		return "TWT broadcast negotiation";
	case WIFI_TWT_WAKE_TBTT:
		return "TWT wake TBTT negotiation";
	default:
		return "UNKNOWN";
	}
}

const char *wifi_twt_setup_cmd_txt(enum wifi_twt_setup_cmd twt_setup)
{
	switch (twt_setup) {
	case WIFI_TWT_SETUP_CMD_REQUEST:
		return "TWT request";
	case WIFI_TWT_SETUP_CMD_SUGGEST:
		return "TWT suggest";
	case WIFI_TWT_SETUP_CMD_DEMAND:
		return "TWT demand";
	case WIFI_TWT_SETUP_CMD_GROUPING:
		return "TWT grouping";
	case WIFI_TWT_SETUP_CMD_ACCEPT:
		return "TWT accept";
	case WIFI_TWT_SETUP_CMD_ALTERNATE:
		return "TWT alternate";
	case WIFI_TWT_SETUP_CMD_DICTATE:
		return "TWT dictate";
	case WIFI_TWT_SETUP_CMD_REJECT:
		return "TWT reject";
	default:
		return "UNKNOWN";
	}
}

const char *wifi_ps_wakeup_mode_txt(enum wifi_ps_wakeup_mode ps_wakeup_mode)
{
	switch (ps_wakeup_mode) {
	case WIFI_PS_WAKEUP_MODE_DTIM:
		return "PS wakeup mode DTIM";
	case WIFI_PS_WAKEUP_MODE_LISTEN_INTERVAL:
		return "PS wakeup mode listen interval";
	default:
		return "UNKNOWN";
	}
}

const char *wifi_ps_exit_strategy_txt(enum wifi_ps_exit_strategy ps_exit_strategy)
{
	switch (ps_exit_strategy) {
	case WIFI_PS_EXIT_EVERY_TIM:
		return "Every TIM";
	case WIFI_PS_EXIT_CUSTOM_ALGO:
		return "Custom algorithm";
	default:
		return "UNKNOWN";
	}
}

const char *wifi_conn_status_txt(enum wifi_conn_status status)
{
	switch (status) {
	case WIFI_STATUS_CONN_SUCCESS:
		return "Connection successful";
	case WIFI_STATUS_CONN_FAIL:
		return "Connection failed";
	case WIFI_STATUS_CONN_WRONG_PASSWORD:
		return "Wrong password";
	case WIFI_STATUS_CONN_TIMEOUT:
		return "Connection timeout";
	case WIFI_STATUS_CONN_AP_NOT_FOUND:
		return "AP not found";
	case WIFI_STATUS_CONN_AUTH_REJECT:
		return "Authentication rejected";
	case WIFI_STATUS_CONN_ASSOC_REJECT:
		return "Association rejected";
	default:
		return "UNKNOWN";
	}
}

const char *wifi_disconn_reason_txt(enum wifi_disconn_reason reason)
{
	switch (reason) {
	case WIFI_REASON_DISCONN_SUCCESS:
		return "Success";
	case WIFI_REASON_DISCONN_UNSPECIFIED:
		return "Unspecified";
	case WIFI_REASON_DISCONN_USER_REQUEST:
		return "User request";
	case WIFI_REASON_DISCONN_AP_LEAVING:
		return "AP leaving";
	case WIFI_REASON_DISCONN_INACTIVITY:
		return "Inactivity";
	default:
		return "UNKNOWN";
	}
}

static const struct wifi_mgmt_ops *const get_wifi_api(struct net_if *iface)
{
	const struct device *dev = net_if_get_device(iface);
	struct net_wifi_mgmt_offload *off_api;

	if (dev == NULL || !net_if_is_wifi(iface)) {
		return NULL;
	}

	off_api = (struct net_wifi_mgmt_offload *) dev->api;
#ifdef CONFIG_WIFI_NM
	struct wifi_nm_instance *nm = wifi_nm_get_instance_iface(iface);

	if (nm) {
		return nm->ops;
	}
#endif /* CONFIG_WIFI_NM */
	return off_api->wifi_mgmt_api;
}

void wifi_pmksa_cache_entries_clear(struct wifi_pmksa_cache_entry *entries, size_t entry_count)
{
	volatile uint8_t *p;
	size_t bytes;

	if (entries == NULL || entry_count > SIZE_MAX / sizeof(*entries)) {
		return;
	}

	p = (volatile uint8_t *)entries;
	bytes = entry_count * sizeof(*entries);
	while (bytes-- != 0U) {
		*p++ = 0U;
	}
}

#ifdef CONFIG_WIFI_MGMT_PMKSA_IMPORT
static void wifi_pmksa_cache_entry_check(const struct wifi_pmksa_cache_entry *entry, size_t index,
					 const struct net_linkaddr *station_addr)
{
	struct net_eth_addr bssid;
	struct net_eth_addr spa;
	bool spa_valid;

	memcpy(bssid.addr, entry->bssid, sizeof(bssid.addr));
	memcpy(spa.addr, entry->spa, sizeof(spa.addr));
	spa_valid = net_eth_is_addr_valid(&spa);
	if (!net_eth_is_addr_valid(&bssid) || !spa_valid ||
	    entry->pmk_len < WIFI_PMKSA_PMK_MIN_LEN || entry->pmk_len > WIFI_PMKSA_PMK_MAX_LEN ||
	    entry->akm == WIFI_AKM_SUITE_UNKNOWN || entry->expiration_remaining_s == 0U ||
	    entry->reauth_remaining_s > entry->expiration_remaining_s) {
		LOG_WRN("PMKSA entry %zu is malformed", index);
	}

	if (!entry->fils_cache_id_set &&
	    (entry->fils_cache_id[0] != 0U || entry->fils_cache_id[1] != 0U)) {
		LOG_WRN("PMKSA entry %zu has an unexpected FILS cache ID", index);
	}

	if (spa_valid && station_addr->len == WIFI_MAC_ADDR_LEN &&
	    memcmp(entry->spa, station_addr->addr, WIFI_MAC_ADDR_LEN) != 0) {
		LOG_WRN("PMKSA entry %zu does not match the station address", index);
	}
}
#endif /* CONFIG_WIFI_MGMT_PMKSA_IMPORT */

static int wifi_connect(uint64_t mgmt_request, struct net_if *iface,
			void *data, size_t len)
{
	struct wifi_connect_req_params *params =
		(struct wifi_connect_req_params *)data;
	const struct device *dev = net_if_get_device(iface);

	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_api(iface);

	if (data == NULL || len != sizeof(*params)) {
		return -EINVAL;
	}

	if ((params->pmksa_entries == NULL) != (params->pmksa_entry_count == 0U)) {
		return -EINVAL;
	}

	if (!IS_ENABLED(CONFIG_WIFI_MGMT_PMKSA_IMPORT) && params->pmksa_entry_count > 0U) {
		return -ENOTSUP;
	}

#ifdef CONFIG_WIFI_MGMT_PMKSA_IMPORT
	for (size_t i = 0U; i < params->pmksa_entry_count; ++i) {
		wifi_pmksa_cache_entry_check(&params->pmksa_entries[i], i,
					     net_if_get_link_addr(iface));
	}
#endif /* CONFIG_WIFI_MGMT_PMKSA_IMPORT */

	if (wifi_mgmt_api == NULL || wifi_mgmt_api->connect == NULL) {
		return -ENOTSUP;
	}

	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}

	LOG_HEXDUMP_DBG(params->ssid, params->ssid_length, "ssid");
	LOG_HEXDUMP_DBG(params->psk, params->psk_length, "psk");
	if (params->sae_password) {
		LOG_HEXDUMP_DBG(params->sae_password, params->sae_password_length, "sae");
	}
	NET_DBG("ch %u sec %u", params->channel, params->security);

	if (params->channel > WIFI_CHANNEL_MAX && params->channel != WIFI_CHANNEL_ANY) {
		return -EINVAL;
	}

	if (!params->ssid) {
		return -EINVAL;
	}

	if (params->ssid_length <= 0 || params->ssid_length > WIFI_SSID_MAX_LEN) {
		return -EINVAL;
	}

#if defined(CONFIG_WIFI_NM_WPA_SUPPLICANT) && !defined(CONFIG_WIFI_NM_WPA_SUPPLICANT_WEP)
	if (params->security == WIFI_SECURITY_TYPE_WEP ||
	    params->security == WIFI_SECURITY_TYPE_WEP_OPEN ||
	    params->security == WIFI_SECURITY_TYPE_WEP_SHARED) {
		NET_ERR("WEP not supported: enable CONFIG_WIFI_NM_WPA_SUPPLICANT_WEP");
		return -ENOTSUP;
	}

	if (params->psk_length && (params->psk_length < 8 || params->psk_length > 64)) {
		return -EINVAL;
	}
#else
	if (params->security == WIFI_SECURITY_TYPE_WEP ||
	    params->security == WIFI_SECURITY_TYPE_WEP_OPEN ||
	    params->security == WIFI_SECURITY_TYPE_WEP_SHARED) {
		if (params->psk_length &&
		    params->psk_length != 5 && params->psk_length != 13 &&
		    params->psk_length != 10 && params->psk_length != 26) {
			NET_ERR("Invalid WEP key length %d: valid lengths are "
				"5/13 (ASCII) or 10/26 (hex)", params->psk_length);
			return -EINVAL;
		}
	} else if (params->psk_length && (params->psk_length < 8 || params->psk_length > 64)) {
		return -EINVAL;
	}
#endif

	if (params->sae_password_length &&
	    (params->sae_password_length < 8 ||
	     params->sae_password_length > WIFI_SAE_PSWD_MAX_LEN)) {
		return -EINVAL;
	}

	if (params->security > WIFI_SECURITY_TYPE_MAX) {
		return -EINVAL;
	}

	switch (params->security) {
	case WIFI_SECURITY_TYPE_PSK:
	case WIFI_SECURITY_TYPE_WPA_PSK:
	case WIFI_SECURITY_TYPE_PSK_SHA256:
	case WIFI_SECURITY_TYPE_WPA_AUTO_PERSONAL:
		if (!params->psk_length || !params->psk) {
			return -EINVAL;
		}
		break;
	case WIFI_SECURITY_TYPE_SAE_HNP:
	case WIFI_SECURITY_TYPE_SAE_H2E:
	case WIFI_SECURITY_TYPE_SAE_AUTO:
		if ((!params->psk_length || !params->psk) &&
		    (!params->sae_password_length || !params->sae_password)) {
			return -EINVAL;
		}
		break;
	case WIFI_SECURITY_TYPE_OWE:
		/* OWE uses ECDH; no credentials are expected. */
		if (params->psk_length || params->sae_password_length) {
			return -EINVAL;
		}
		break;
#if !defined(CONFIG_WIFI_NM_WPA_SUPPLICANT) || defined(CONFIG_WIFI_NM_WPA_SUPPLICANT_WEP)
	case WIFI_SECURITY_TYPE_WEP:
	case WIFI_SECURITY_TYPE_WEP_OPEN:
	case WIFI_SECURITY_TYPE_WEP_SHARED:
		if (!params->psk_length || !params->psk) {
			return -EINVAL;
		}
		break;
#endif
	default:
		break;
	}

#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_ROAMING
	roaming_params.roaming_cnt_11k = 0;
	roaming_params.roaming_cnt_11v = 0;
#endif

	return wifi_mgmt_api->connect(dev, iface, params);
}

NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_CONNECT, wifi_connect);

static void scan_result_cb(struct net_if *iface, int status,
			    struct wifi_scan_result *entry)
{
	if (!iface) {
		return;
	}

	if (!entry) {
		struct wifi_status scan_status = {
			.status = status,
		};

		net_mgmt_event_notify_with_info(NET_EVENT_WIFI_SCAN_DONE,
						iface, &scan_status,
						sizeof(struct wifi_status));
		return;
	}

#ifndef CONFIG_WIFI_MGMT_RAW_SCAN_RESULTS_ONLY
	net_mgmt_event_notify_with_info(NET_EVENT_WIFI_SCAN_RESULT, iface,
					entry, sizeof(struct wifi_scan_result));
#endif /* CONFIG_WIFI_MGMT_RAW_SCAN_RESULTS_ONLY */
}

static int wifi_scan(uint64_t mgmt_request, struct net_if *iface,
		     void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	struct wifi_scan_params *params = data;
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_api(iface);

	if (wifi_mgmt_api == NULL || wifi_mgmt_api->scan == NULL) {
		return -ENOTSUP;
	}

	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}

#ifdef CONFIG_WIFI_MGMT_FORCED_PASSIVE_SCAN
	struct wifi_scan_params default_params = {0};

	if (params == NULL) {
		params = &default_params;
	}
	params->scan_type = WIFI_SCAN_TYPE_PASSIVE;
#endif /* CONFIG_WIFI_MGMT_FORCED_PASSIVE_SCAN */

	return wifi_mgmt_api->scan(dev, iface, params, scan_result_cb);
}

NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_SCAN, wifi_scan);

static int wifi_disconnect(uint64_t mgmt_request, struct net_if *iface,
			   void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_api(iface);

	if (wifi_mgmt_api == NULL || wifi_mgmt_api->disconnect == NULL) {
		return -ENOTSUP;
	}

	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}

	return wifi_mgmt_api->disconnect(dev, iface);
}

NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_DISCONNECT, wifi_disconnect);

void wifi_mgmt_raise_connect_result_status_event(struct net_if *iface,
						 const struct wifi_status *status)
{
#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_ROAMING
	if (status->status == 0) {
		roaming_params.roaming_cnt_11k = 0;
		roaming_params.roaming_cnt_11v = 0;
	}
#endif
	net_mgmt_event_notify_with_info(NET_EVENT_WIFI_CONNECT_RESULT,
					iface, status,
					sizeof(struct wifi_status));
}

void wifi_mgmt_raise_connect_result_event(struct net_if *iface, int status)
{
	struct wifi_status cnx_status = {
		.status = status,
	};

	wifi_mgmt_raise_connect_result_status_event(iface, &cnx_status);
}

void wifi_mgmt_raise_disconnect_result_status_event(struct net_if *iface,
						    const struct wifi_status *status)
{
	net_mgmt_event_notify_with_info(NET_EVENT_WIFI_DISCONNECT_RESULT,
					iface, status,
					sizeof(struct wifi_status));
}

void wifi_mgmt_raise_disconnect_result_event(struct net_if *iface, int status)
{
	struct wifi_status cnx_status = {
		.status = status,
	};

	wifi_mgmt_raise_disconnect_result_status_event(iface, &cnx_status);
}

void wifi_mgmt_raise_pmksa_cache_event(struct net_if *iface, uint64_t event,
				       const struct wifi_pmksa_cache_event *info)
{
	__ASSERT(event == NET_EVENT_WIFI_PMKSA_CACHE_ADDED ||
			 event == NET_EVENT_WIFI_PMKSA_CACHE_REMOVED,
		 "Invalid PMKSA cache event");
	__ASSERT(info != NULL, "PMKSA cache event requires information");
	__ASSERT(info == NULL || info->ssid_length <= WIFI_SSID_MAX_LEN,
		 "Invalid PMKSA cache event SSID length");

	if ((event != NET_EVENT_WIFI_PMKSA_CACHE_ADDED &&
	     event != NET_EVENT_WIFI_PMKSA_CACHE_REMOVED) ||
	    info == NULL || info->ssid_length > WIFI_SSID_MAX_LEN) {
		return;
	}

	net_mgmt_event_notify_with_info(event, iface, info, sizeof(*info));
}

#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_ROAMING
static int wifi_start_roaming(uint64_t mgmt_request, struct net_if *iface,
			      void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_api(iface);
	int ret = -ENOTSUP;

	if (wifi_mgmt_api == NULL) {
		return -ENOTSUP;
	}

	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}

	if (wifi_mgmt_api->bss_support_neighbor_rep != NULL &&
	    wifi_mgmt_api->bss_support_neighbor_rep(dev, iface) &&
	    wifi_mgmt_api->send_11k_neighbor_request != NULL &&
	    roaming_params.roaming_cnt_11k < CONFIG_WIFI_NM_WPA_SUPPLICANT_ROAMING_RETRY) {
		memset(&roaming_params.neighbor_rep, 0x0, sizeof(roaming_params.neighbor_rep));
		ret = wifi_mgmt_api->send_11k_neighbor_request(dev, iface, NULL);
		LOG_DBG("Start 11k roaming ret %d", ret);
		if (ret == 0) {
			roaming_params.roaming_cnt_11k++;
			return 0;
		} else if (ret == -EALREADY) {
			return 0;
		}
		roaming_params.roaming_cnt_11k++;
	}

	if (wifi_mgmt_api->bss_ext_capab &&
	    wifi_mgmt_api->bss_ext_capab(dev, iface, WIFI_EXT_CAPAB_BSS_TRANSITION) &&
	    wifi_mgmt_api->btm_query &&
	    roaming_params.roaming_cnt_11v < CONFIG_WIFI_NM_WPA_SUPPLICANT_ROAMING_RETRY) {
		ret = wifi_mgmt_api->btm_query(dev, iface, 0x10);
		LOG_DBG("Start 11v roaming ret %d", ret);
		if (ret == 0) {
			roaming_params.roaming_cnt_11v++;
			return 0;
		} else if (ret == -EALREADY) {
			return 0;
		}
		roaming_params.roaming_cnt_11v++;
	}

	if (wifi_mgmt_api->legacy_roam) {
		ret = wifi_mgmt_api->legacy_roam(dev, iface);
		LOG_DBG("Start legacy roaming ret %d", ret);
	}

	return ret;
}

NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_START_ROAMING, wifi_start_roaming);

static int wifi_neighbor_rep_complete(uint64_t mgmt_request, struct net_if *iface,
				      void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_api(iface);
	struct wifi_scan_params params = {0};

	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}

	/* The scan request holds fewer channels than the neighbor list when
	 * CONFIG_WIFI_MGMT_SCAN_CHAN_MAX_MANUAL is below MAX_NEIGHBOR_AP_LIMIT.
	 */
	for (size_t i = 0; i < ARRAY_SIZE(params.band_chan) &&
			   i < (size_t)roaming_params.neighbor_rep.neighbor_cnt; i++) {
		params.band_chan[i].channel = roaming_params.neighbor_rep.neighbor_ap[i].channel;
		params.band_chan[i].band = wifi_utils_chan_to_band(params.band_chan[i].channel);
	}
	if (wifi_mgmt_api == NULL || wifi_mgmt_api->candidate_scan == NULL) {
		return -ENOTSUP;
	}

	return wifi_mgmt_api->candidate_scan(dev, iface, &params);
}

NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_NEIGHBOR_REP_COMPLETE,
				  wifi_neighbor_rep_complete);

void wifi_mgmt_raise_neighbor_rep_recv_event(struct net_if *iface, char *inbuf, size_t buf_len)
{
	const uint8_t *buf = inbuf;
	char event[MAX_EVENT_STR_LEN + 1] = {0};
	char bssid[WIFI_SSID_MAX_LEN + 1] = {0};
	char bssid_info[WIFI_SSID_MAX_LEN + 1]  = {0};
	int op_class, channel, phy_type;
	int idx = roaming_params.neighbor_rep.neighbor_cnt;

	if (!buf || buf[0] == '\0') {
		return;
	}

	if (sscanf(buf,
		   "%" STRINGIFY(MAX_EVENT_STR_LEN) "s "
		   "bssid=%" STRINGIFY(WIFI_SSID_MAX_LEN) "s "
		   "info=%" STRINGIFY(WIFI_SSID_MAX_LEN) "s "
		   "op_class=%d chan=%d phy_type=%d",
		   event, bssid, bssid_info, &op_class, &channel, &phy_type) == 6) {
		int i;
		int match  = 0;
		size_t len = 0;

		for (i = 0; i < roaming_params.neighbor_rep.neighbor_cnt; i++) {
			if (strncmp((const char *)roaming_params.neighbor_rep.neighbor_ap[i].bssid,
				    bssid, sizeof(bssid)) == 0) {
				match = 1;
				break;
			}

			if (roaming_params.neighbor_rep.neighbor_ap[i].channel == channel) {
				match = 1;
				break;
			}
		}
		if (!match && (roaming_params.neighbor_rep.neighbor_cnt < MAX_NEIGHBOR_AP_LIMIT)) {
			memcpy((char *)roaming_params.neighbor_rep.neighbor_ap[idx].bssid,
			       bssid,
			       sizeof(roaming_params.neighbor_rep.neighbor_ap[idx].bssid));
			len = strnlen(bssid, sizeof(bssid) - 1);
			roaming_params.neighbor_rep.neighbor_ap[idx].bssid[len] = (uint8_t)'\0';

			memcpy((char *)roaming_params.neighbor_rep.neighbor_ap[idx].bssid_info,
			       bssid_info,
			       sizeof(roaming_params.neighbor_rep.neighbor_ap[idx].bssid_info));
			len = strnlen(bssid_info, sizeof(bssid_info) - 1);
			roaming_params.neighbor_rep.neighbor_ap[idx].bssid_info[len] =
				(uint8_t)'\0';

			roaming_params.neighbor_rep.neighbor_ap[idx].channel  = channel;
			roaming_params.neighbor_rep.neighbor_ap[idx].op_class = op_class;
			roaming_params.neighbor_rep.neighbor_ap[idx].phy_type = phy_type;

			roaming_params.neighbor_rep.neighbor_cnt += 1;
		} else if (match) {
			LOG_INF("BSSID already present in neighbor list, Skipping %s ",
				bssid);
		} else {
			LOG_INF("Maximum neighbors added to list, Skipping.");
		}
	} else {
		LOG_INF("Failed to Parse Neighbor Report - Skipping entry");
	}
}
#endif

static int wifi_ap_enable(uint64_t mgmt_request, struct net_if *iface,
			  void *data, size_t len)
{
	struct wifi_connect_req_params *params =
		(struct wifi_connect_req_params *)data;
	const struct device *dev = net_if_get_device(iface);
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_api(iface);

	if (wifi_mgmt_api == NULL || wifi_mgmt_api->ap_enable == NULL) {
		return -ENOTSUP;
	}

	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}

	if (params->psk_length != 0 && (params->psk_length < 8 || params->psk_length > 64)) {
		return -EINVAL;
	}

	if (params->sae_password_length != 0 &&
	    (params->sae_password_length < 8 ||
	    params->sae_password_length > WIFI_SAE_PSWD_MAX_LEN)) {
		return -EINVAL;
	}

	return wifi_mgmt_api->ap_enable(dev, iface, params);
}

NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_AP_ENABLE, wifi_ap_enable);

static int wifi_ap_disable(uint64_t mgmt_request, struct net_if *iface,
			  void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_api(iface);

	if (wifi_mgmt_api == NULL || wifi_mgmt_api->ap_disable == NULL) {
		return -ENOTSUP;
	}

	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}

	return wifi_mgmt_api->ap_disable(dev, iface);
}

NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_AP_DISABLE, wifi_ap_disable);

static int wifi_ap_sta_disconnect(uint64_t mgmt_request, struct net_if *iface,
				  void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_api(iface);
	uint8_t *mac = data;

	if (dev == NULL) {
		return -ENODEV;
	}

	if (wifi_mgmt_api == NULL || wifi_mgmt_api->ap_sta_disconnect == NULL) {
		return -ENOTSUP;
	}

	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}

	if (!data || len != sizeof(uint8_t) * WIFI_MAC_ADDR_LEN) {
		return -EINVAL;
	}

	return wifi_mgmt_api->ap_sta_disconnect(dev, iface, mac);
}

NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_AP_STA_DISCONNECT, wifi_ap_sta_disconnect);

static int wifi_ap_config_params(uint64_t mgmt_request, struct net_if *iface,
				 void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_api(iface);
	struct wifi_ap_config_params *params = data;

	if (dev == NULL) {
		return -ENODEV;
	}

	if (wifi_mgmt_api == NULL ||
	    wifi_mgmt_api->ap_config_params == NULL) {
		return -ENOTSUP;
	}

	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}

	if (!data || len != sizeof(*params)) {
		return -EINVAL;
	}

	if (params->type & WIFI_AP_CONFIG_PARAM_MAX_NUM_STA) {
		if (params->max_num_sta > CONFIG_WIFI_MGMT_AP_MAX_NUM_STA) {
			LOG_INF("Maximum number of stations(%d) "
				"exceeded default configured value = %d.",
				params->max_num_sta, CONFIG_WIFI_MGMT_AP_MAX_NUM_STA);
			return -EINVAL;
		}
	}

	return wifi_mgmt_api->ap_config_params(dev, iface, params);
}

NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_AP_CONFIG_PARAM, wifi_ap_config_params);

static int wifi_ap_set_rts_threshold(uint64_t mgmt_request, struct net_if *iface,
				  void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_api(iface);
	unsigned int *rts_threshold = data;

	if (wifi_mgmt_api == NULL || wifi_mgmt_api->set_rts_threshold == NULL) {
		return -ENOTSUP;
	}

	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}

	if (data == NULL || len != sizeof(*rts_threshold)) {
		return -EINVAL;
	}

	return wifi_mgmt_api->set_rts_threshold(dev, iface, *rts_threshold);
}

NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_AP_RTS_THRESHOLD, wifi_ap_set_rts_threshold);

static int wifi_iface_status(uint64_t mgmt_request, struct net_if *iface,
			  void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_api(iface);
	struct wifi_iface_status *status = data;

	if (wifi_mgmt_api == NULL || wifi_mgmt_api->iface_status == NULL) {
		return -ENOTSUP;
	}

	if (!data || len != sizeof(*status)) {
		return -EINVAL;
	}

	status->pmksa_cache_usage = WIFI_PMKSA_CACHE_USAGE_UNKNOWN;

	return wifi_mgmt_api->iface_status(dev, iface, status);
}
NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_IFACE_STATUS, wifi_iface_status);

void wifi_mgmt_raise_iface_status_event(struct net_if *iface,
		struct wifi_iface_status *iface_status)
{
	net_mgmt_event_notify_with_info(NET_EVENT_WIFI_IFACE_STATUS,
					iface, iface_status,
					sizeof(struct wifi_iface_status));
}

#ifdef CONFIG_NET_STATISTICS_WIFI
static int wifi_iface_stats(uint64_t mgmt_request, struct net_if *iface,
			  void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_api(iface);
	struct net_stats_wifi *stats = data;

	if (wifi_mgmt_api == NULL || wifi_mgmt_api->get_stats == NULL) {
		return -ENOTSUP;
	}

	if (!data || len != sizeof(*stats)) {
		return -EINVAL;
	}

	return wifi_mgmt_api->get_stats(dev, iface, stats);
}
NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_STATS_GET_WIFI, wifi_iface_stats);

static int wifi_iface_stats_reset(uint64_t mgmt_request, struct net_if *iface,
				  void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_api(iface);

	if (wifi_mgmt_api == NULL || wifi_mgmt_api->reset_stats == NULL) {
		return -ENOTSUP;
	}

	return wifi_mgmt_api->reset_stats(dev, iface);
}
NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_STATS_RESET_WIFI, wifi_iface_stats_reset);
#endif /* CONFIG_NET_STATISTICS_WIFI */

static int wifi_11k_cfg(uint64_t mgmt_request, struct net_if *iface,
			void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_api(iface);
	struct wifi_11k_params *params = data;

	if (wifi_mgmt_api == NULL || wifi_mgmt_api->cfg_11k == NULL) {
		return -ENOTSUP;
	}

	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}

	return wifi_mgmt_api->cfg_11k(dev, iface, params);
}

NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_11K_CONFIG, wifi_11k_cfg);

static int wifi_11k_neighbor_request(uint64_t mgmt_request, struct net_if *iface,
				     void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_api(iface);
	struct wifi_11k_params *params = data;

	if (wifi_mgmt_api == NULL || wifi_mgmt_api->send_11k_neighbor_request == NULL) {
		return -ENOTSUP;
	}

	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}

	return wifi_mgmt_api->send_11k_neighbor_request(dev, iface, params);
}

NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_11K_NEIGHBOR_REQUEST,
				  wifi_11k_neighbor_request);

static int wifi_set_power_save(uint64_t mgmt_request, struct net_if *iface,
			  void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_api(iface);
	struct wifi_ps_params *ps_params = data;
	struct wifi_iface_status info = { 0 };

	if (wifi_mgmt_api == NULL || wifi_mgmt_api->set_power_save == NULL) {
		return -ENOTSUP;
	}

	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}

	switch (ps_params->type) {
	case WIFI_PS_PARAM_LISTEN_INTERVAL:
	case WIFI_PS_PARAM_MODE:
		if (net_mgmt(NET_REQUEST_WIFI_IFACE_STATUS, iface, &info,
			     sizeof(struct wifi_iface_status))) {
			ps_params->fail_reason =
				WIFI_PS_PARAM_FAIL_UNABLE_TO_GET_IFACE_STATUS;
			return -EIO;
		}

		if (info.state >= WIFI_STATE_ASSOCIATED) {
			ps_params->fail_reason =
				WIFI_PS_PARAM_FAIL_DEVICE_CONNECTED;
			return -ENOTSUP;
		}
		break;
	case WIFI_PS_PARAM_STATE:
	case WIFI_PS_PARAM_WAKEUP_MODE:
	case WIFI_PS_PARAM_TIMEOUT:
		break;
	case WIFI_PS_PARAM_EXIT_STRATEGY:
		if (ps_params->exit_strategy > WIFI_PS_EXIT_MAX) {
			ps_params->fail_reason =
				WIFI_PS_PARAM_FAIL_INVALID_EXIT_STRATEGY;
			return -EINVAL;
		}
	break;
	default:
		ps_params->fail_reason =
			WIFI_PS_PARAM_FAIL_OPERATION_NOT_SUPPORTED;
		return -ENOTSUP;
	}

	return wifi_mgmt_api->set_power_save(dev, iface, ps_params);
}

NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_PS, wifi_set_power_save);

static int wifi_get_power_save_config(uint64_t mgmt_request, struct net_if *iface,
			  void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_api(iface);
	struct wifi_ps_config *ps_config = data;

	if (wifi_mgmt_api == NULL || wifi_mgmt_api->get_power_save_config == NULL) {
		return -ENOTSUP;
	}

	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}

	if (!data || len != sizeof(*ps_config)) {
		return -EINVAL;
	}

	return wifi_mgmt_api->get_power_save_config(dev, iface, ps_config);
}

NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_PS_CONFIG, wifi_get_power_save_config);

static int wifi_set_twt(uint64_t mgmt_request, struct net_if *iface,
			  void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_api(iface);
	struct wifi_twt_params *twt_params = data;
	struct wifi_iface_status info = { 0 };

	if (wifi_mgmt_api == NULL || wifi_mgmt_api->set_twt == NULL) {
		twt_params->fail_reason =
			WIFI_TWT_FAIL_OPERATION_NOT_SUPPORTED;
		return -ENOTSUP;
	}

	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}

	if (twt_params->operation == WIFI_TWT_TEARDOWN) {
		return wifi_mgmt_api->set_twt(dev, iface, twt_params);
	}

	if (net_mgmt(NET_REQUEST_WIFI_IFACE_STATUS, iface, &info,
			sizeof(struct wifi_iface_status))) {
		twt_params->fail_reason =
			WIFI_TWT_FAIL_UNABLE_TO_GET_IFACE_STATUS;
		goto fail;
	}

	if (info.state != WIFI_STATE_COMPLETED) {
		twt_params->fail_reason =
			WIFI_TWT_FAIL_DEVICE_NOT_CONNECTED;
		goto fail;
	}

#ifdef CONFIG_WIFI_MGMT_TWT_CHECK_IP
	if ((!net_if_ipv4_get_global_addr(iface, NET_ADDR_PREFERRED)) &&
	    (!net_if_ipv6_get_global_addr(NET_ADDR_PREFERRED, &iface))) {
		twt_params->fail_reason =
			WIFI_TWT_FAIL_IP_NOT_ASSIGNED;
		goto fail;
	}
#else
	NET_WARN("Check for valid IP address been disabled. "
		 "Device might be unreachable or might not receive traffic.");
#endif /* CONFIG_WIFI_MGMT_TWT_CHECK_IP */

	if (info.link_mode < WIFI_6) {
		twt_params->fail_reason =
			WIFI_TWT_FAIL_PEER_NOT_HE_CAPAB;
		goto fail;
	}

	if (!info.twt_capable) {
		twt_params->fail_reason =
			WIFI_TWT_FAIL_PEER_NOT_TWT_CAPAB;
		goto fail;
	}

	return wifi_mgmt_api->set_twt(dev, iface, twt_params);
fail:
	return -ENOEXEC;

}

NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_TWT, wifi_set_twt);

static int wifi_set_btwt(uint64_t mgmt_request, struct net_if *iface,
			  void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_api(iface);
	struct wifi_twt_params *twt_params = data;
	struct wifi_iface_status info = { 0 };

	if (wifi_mgmt_api == NULL || wifi_mgmt_api->set_btwt == NULL) {
		twt_params->fail_reason =
			WIFI_TWT_FAIL_OPERATION_NOT_SUPPORTED;
		return -ENOTSUP;
	}

	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}

	if (net_mgmt(NET_REQUEST_WIFI_IFACE_STATUS, iface, &info,
			sizeof(struct wifi_iface_status))) {
		twt_params->fail_reason =
			WIFI_TWT_FAIL_UNABLE_TO_GET_IFACE_STATUS;
		goto fail;
	}

	return wifi_mgmt_api->set_btwt(dev, iface, twt_params);
fail:
	return -ENOEXEC;

}

NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_BTWT, wifi_set_btwt);

void wifi_mgmt_raise_twt_event(struct net_if *iface, struct wifi_twt_params *twt_params)
{
	net_mgmt_event_notify_with_info(NET_EVENT_WIFI_TWT,
					iface, twt_params,
					sizeof(struct wifi_twt_params));
}

static int wifi_reg_domain(uint64_t mgmt_request, struct net_if *iface,
			   void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_api(iface);
	struct wifi_reg_domain *reg_domain = data;

	if (wifi_mgmt_api == NULL || wifi_mgmt_api->reg_domain == NULL) {
		return -ENOTSUP;
	}

	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}

	if (!data || len != sizeof(*reg_domain)) {
		return -EINVAL;
	}

	return wifi_mgmt_api->reg_domain(dev, iface, reg_domain);
}

NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_REG_DOMAIN, wifi_reg_domain);

void wifi_mgmt_raise_twt_sleep_state(struct net_if *iface,
				     int twt_sleep_state)
{
	net_mgmt_event_notify_with_info(NET_EVENT_WIFI_TWT_SLEEP_STATE,
					iface, &twt_sleep_state,
					sizeof(twt_sleep_state));
}

static int wifi_mode(uint64_t mgmt_request, struct net_if *iface,
				void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_api(iface);
	struct wifi_mode_info *mode_info = data;

	if (dev == NULL) {
		return -ENODEV;
	}

	if (wifi_mgmt_api == NULL || wifi_mgmt_api->mode == NULL) {
		return -ENOTSUP;
	}

	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}

	return wifi_mgmt_api->mode(dev, iface, mode_info);
}

NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_MODE, wifi_mode);

static int wifi_packet_filter(uint64_t mgmt_request, struct net_if *iface,
				void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_api(iface);
	struct wifi_filter_info *filter_info = data;

	if (dev == NULL) {
		return -ENODEV;
	}

	if (wifi_mgmt_api == NULL || wifi_mgmt_api->filter == NULL) {
		return -ENOTSUP;
	}

	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}

	return wifi_mgmt_api->filter(dev, iface, filter_info);
}

NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_PACKET_FILTER, wifi_packet_filter);

static int wifi_channel(uint64_t mgmt_request, struct net_if *iface,
				void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_api(iface);
	struct wifi_channel_info *channel_info = data;

	if (dev == NULL) {
		return -ENODEV;
	}

	if (wifi_mgmt_api == NULL || wifi_mgmt_api->channel == NULL) {
		return -ENOTSUP;
	}

	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}

	return wifi_mgmt_api->channel(dev, iface, channel_info);
}

NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_CHANNEL, wifi_channel);

static int wifi_get_version(uint64_t mgmt_request, struct net_if *iface,
			   void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_api(iface);
	struct wifi_version *ver_params = data;

	if (wifi_mgmt_api == NULL || wifi_mgmt_api->get_version == NULL) {
		return -ENOTSUP;
	}

	return wifi_mgmt_api->get_version(dev, iface, ver_params);
}

NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_VERSION, wifi_get_version);

static int wifi_btm_query(uint64_t mgmt_request, struct net_if *iface, void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_api(iface);
	uint8_t query_reason = *((uint8_t *)data);

	if (wifi_mgmt_api == NULL || wifi_mgmt_api->btm_query == NULL) {
		return -ENOTSUP;
	}

	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}

	if (query_reason >= WIFI_BTM_QUERY_REASON_UNSPECIFIED &&
	    query_reason <= WIFI_BTM_QUERY_REASON_LEAVING_ESS) {
		return wifi_mgmt_api->btm_query(dev, iface, query_reason);
	}

	return -EINVAL;
}

NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_BTM_QUERY, wifi_btm_query);

static int wifi_get_connection_params(uint64_t mgmt_request, struct net_if *iface,
			void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_api(iface);
	struct wifi_connect_req_params *conn_params = data;

	if (wifi_mgmt_api == NULL || wifi_mgmt_api->get_conn_params == NULL) {
		return -ENOTSUP;
	}

	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}

	return wifi_mgmt_api->get_conn_params(dev, iface, conn_params);
}

NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_CONN_PARAMS, wifi_get_connection_params);

static int wifi_wps_config(uint64_t mgmt_request, struct net_if *iface, void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_api(iface);
	struct wifi_wps_config_params *params = data;

	if (wifi_mgmt_api == NULL || wifi_mgmt_api->wps_config == NULL) {
		return -ENOTSUP;
	}

	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}

	return wifi_mgmt_api->wps_config(dev, iface, params);
}

NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_WPS_CONFIG, wifi_wps_config);

static int wifi_set_rts_threshold(uint64_t mgmt_request, struct net_if *iface,
				  void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_api(iface);
	unsigned int *rts_threshold = data;

	if (wifi_mgmt_api == NULL || wifi_mgmt_api->set_rts_threshold == NULL) {
		return -ENOTSUP;
	}

	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}

	if (!data || len != sizeof(*rts_threshold)) {
		return -EINVAL;
	}

	return wifi_mgmt_api->set_rts_threshold(dev, iface, *rts_threshold);
}

NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_RTS_THRESHOLD, wifi_set_rts_threshold);

#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_DPP
static int wifi_dpp(uint64_t mgmt_request, struct net_if *iface,
		    void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_api(iface);
	struct wifi_dpp_params *params = data;

	if (wifi_mgmt_api == NULL || wifi_mgmt_api->dpp_dispatch == NULL) {
		return -ENOTSUP;
	}

	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}

	return wifi_mgmt_api->dpp_dispatch(dev, iface, params);
}

NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_DPP, wifi_dpp);

#endif /* CONFIG_WIFI_NM_WPA_SUPPLICANT_DPP */

#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_NAN
static int wifi_nan(uint64_t mgmt_request, struct net_if *iface,
		    void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_api(iface);
	struct wifi_nan_params *params = data;

	if (wifi_mgmt_api == NULL || wifi_mgmt_api->nan_cfg == NULL) {
		return -ENOTSUP;
	}

	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}

	return wifi_mgmt_api->nan_cfg(dev, iface, params);
}

NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_NAN, wifi_nan);
#endif /* CONFIG_WIFI_NM_WPA_SUPPLICANT_NAN */

static int wifi_pmksa_flush(uint64_t mgmt_request, struct net_if *iface,
					   void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_api(iface);

	if (wifi_mgmt_api == NULL || wifi_mgmt_api->pmksa_flush == NULL) {
		return -ENOTSUP;
	}

	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}

	return wifi_mgmt_api->pmksa_flush(dev, iface);
}

NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_PMKSA_FLUSH, wifi_pmksa_flush);

#ifdef CONFIG_WIFI_MGMT_PMKSA_EXPORT
static int wifi_pmksa_get(uint64_t mgmt_request, struct net_if *iface, void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_api(iface);
	struct wifi_pmksa_cache_query *query = data;
	uint32_t index;
	int ret;

	if (query == NULL || len != sizeof(*query)) {
		return -EINVAL;
	}

	index = query->index;
	wifi_pmksa_cache_entries_clear(&query->entry, 1U);
	query->entry_count = 0U;
	query->index = index;

	if (wifi_mgmt_api == NULL || wifi_mgmt_api->pmksa_get == NULL) {
		return -ENOTSUP;
	}

	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}

	ret = wifi_mgmt_api->pmksa_get(dev, iface, query);
	if (ret < 0) {
		wifi_pmksa_cache_entries_clear(&query->entry, 1U);
		if (ret != -ENOENT) {
			query->entry_count = 0U;
		}
		query->index = index;
	}

	return ret;
}

NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_PMKSA_GET, wifi_pmksa_get);
#endif /* CONFIG_WIFI_MGMT_PMKSA_EXPORT */

#ifdef CONFIG_WIFI_MGMT_PMKSA_IMPORT
static int wifi_pmksa_flush_external(uint64_t mgmt_request, struct net_if *iface, void *data,
				     size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_api(iface);

	ARG_UNUSED(data);
	ARG_UNUSED(len);

	if (wifi_mgmt_api == NULL || wifi_mgmt_api->pmksa_flush_external == NULL) {
		return -ENOTSUP;
	}

	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}

	return wifi_mgmt_api->pmksa_flush_external(dev, iface);
}

NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_PMKSA_FLUSH_EXTERNAL, wifi_pmksa_flush_external);
#endif /* CONFIG_WIFI_MGMT_PMKSA_IMPORT */

static int wifi_config_params(uint64_t mgmt_request, struct net_if *iface,
				 void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_api(iface);
	struct wifi_config_params *params = data;

	if (dev == NULL) {
		return -ENODEV;
	}

	if (wifi_mgmt_api == NULL ||
	    wifi_mgmt_api->config_params == NULL) {
		return -ENOTSUP;
	}

	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}

	if (!data || len != sizeof(*params)) {
		return -EINVAL;
	}

	return wifi_mgmt_api->config_params(dev, iface, params);
}

NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_CONFIG_PARAM, wifi_config_params);

static int wifi_get_rts_threshold(uint64_t mgmt_request, struct net_if *iface,
				  void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_api(iface);
	unsigned int *rts_threshold = data;

	if (wifi_mgmt_api == NULL || wifi_mgmt_api->get_rts_threshold == NULL) {
		return -ENOTSUP;
	}

	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}

	if (!data || len != sizeof(*rts_threshold)) {
		return -EINVAL;
	}

	return wifi_mgmt_api->get_rts_threshold(dev, iface, rts_threshold);
}

NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_RTS_THRESHOLD_CONFIG, wifi_get_rts_threshold);

#ifdef CONFIG_WIFI_CERTIFICATE_LIB
static int wifi_set_enterprise_creds(uint64_t mgmt_request, struct net_if *iface,
					   void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_api(iface);
	struct wifi_enterprise_creds_params *params = data;

	if (wifi_mgmt_api == NULL || wifi_mgmt_api->enterprise_creds == NULL) {
		return -ENOTSUP;
	}

	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}

	return wifi_mgmt_api->enterprise_creds(dev, iface, params);
}

NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_ENTERPRISE_CREDS, wifi_set_enterprise_creds);
#endif

static int wifi_set_bss_max_idle_period(uint64_t mgmt_request, struct net_if *iface,
				  void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_api(iface);
	unsigned short *bss_max_idle_period = data;

	if (wifi_mgmt_api == NULL || wifi_mgmt_api->set_bss_max_idle_period == NULL) {
		return -ENOTSUP;
	}

	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}

	if (!data || len != sizeof(*bss_max_idle_period)) {
		return -EINVAL;
	}

	return wifi_mgmt_api->set_bss_max_idle_period(dev, iface, *bss_max_idle_period);
}

NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_BSS_MAX_IDLE_PERIOD,
				  wifi_set_bss_max_idle_period);

#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_BGSCAN
static int wifi_set_bgscan(uint64_t mgmt_request, struct net_if *iface, void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_api(iface);
	struct wifi_bgscan_params *params = data;

	if (wifi_mgmt_api == NULL || wifi_mgmt_api->set_bgscan == NULL) {
		return -ENOTSUP;
	}

	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}

	if (data == NULL || len != sizeof(*params)) {
		return -EINVAL;
	}

	return wifi_mgmt_api->set_bgscan(dev, iface, params);
}

NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_BGSCAN, wifi_set_bgscan);
#endif
#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_P2P
static int wifi_p2p_oper(uint64_t mgmt_request, struct net_if *iface,
		    void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_api(iface);
	struct wifi_p2p_params *params = data;

	if (wifi_mgmt_api == NULL || wifi_mgmt_api->p2p_oper == NULL) {
		return -ENOTSUP;
	}

	if (data == NULL || len != sizeof(*params)) {
		return -EINVAL;
	}

	return wifi_mgmt_api->p2p_oper(dev, iface, params);
}

NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_P2P_OPER, wifi_p2p_oper);

void wifi_mgmt_raise_p2p_device_found_event(struct net_if *iface,
					     struct wifi_p2p_device_info *peer_info)
{
	net_mgmt_event_notify_with_info(NET_EVENT_WIFI_P2P_DEVICE_FOUND,
					iface, peer_info,
					sizeof(*peer_info));
}
#endif /* CONFIG_WIFI_NM_WPA_SUPPLICANT_P2P */

#ifdef CONFIG_WIFI_MGMT_RAW_SCAN_RESULTS
void wifi_mgmt_raise_raw_scan_result_event(struct net_if *iface,
					   struct wifi_raw_scan_result *raw_scan_result)
{
	if (raw_scan_result->frame_length > CONFIG_WIFI_MGMT_RAW_SCAN_RESULT_LENGTH) {
		LOG_INF("raw scan result frame length = %d too big,"
			 "saving upto max raw scan length = %d",
			 raw_scan_result->frame_length,
			 CONFIG_WIFI_MGMT_RAW_SCAN_RESULT_LENGTH);
	}

	net_mgmt_event_notify_with_info(NET_EVENT_WIFI_RAW_SCAN_RESULT,
					iface, raw_scan_result,
					sizeof(*raw_scan_result));
}
#endif /* CONFIG_WIFI_MGMT_RAW_SCAN_RESULTS */

void wifi_mgmt_raise_disconnect_complete_event(struct net_if *iface,
					       int status)
{
	struct wifi_status cnx_status = {
		.status = status,
	};

	net_mgmt_event_notify_with_info(NET_EVENT_WIFI_DISCONNECT_COMPLETE,
					iface, &cnx_status,
					sizeof(struct wifi_status));
}

void wifi_mgmt_raise_ap_enable_result_event(struct net_if *iface,
					    enum wifi_ap_status status)
{
	struct wifi_status cnx_status = {
		.status = status,
	};

	net_mgmt_event_notify_with_info(NET_EVENT_WIFI_AP_ENABLE_RESULT,
					iface, &cnx_status,
					sizeof(struct wifi_status));
}

void wifi_mgmt_raise_ap_disable_result_event(struct net_if *iface,
					     enum wifi_ap_status status)
{
	struct wifi_status cnx_status = {
		.status = status,
	};

	net_mgmt_event_notify_with_info(NET_EVENT_WIFI_AP_DISABLE_RESULT,
					iface, &cnx_status,
					sizeof(struct wifi_status));
}

void wifi_mgmt_raise_ap_sta_connected_event(struct net_if *iface,
					    struct wifi_ap_sta_info *sta_info)
{
	net_mgmt_event_notify_with_info(NET_EVENT_WIFI_AP_STA_CONNECTED,
					iface, sta_info,
					sizeof(struct wifi_ap_sta_info));
}

void wifi_mgmt_raise_ap_sta_disconnected_event(struct net_if *iface,
					       struct wifi_ap_sta_info *sta_info)
{
	net_mgmt_event_notify_with_info(NET_EVENT_WIFI_AP_STA_DISCONNECTED,
					iface, sta_info,
					sizeof(struct wifi_ap_sta_info));
}

#ifdef CONFIG_WIFI_CREDENTIALS_CONNECT_STORED

#include <zephyr/net/wifi_credentials.h>

#if defined(CONFIG_WIFI_CREDENTIALS_STATIC)
BUILD_ASSERT(sizeof(CONFIG_WIFI_CREDENTIALS_STATIC_SSID) != 1,
	     "CONFIG_WIFI_CREDENTIALS_STATIC_SSID required");
BUILD_ASSERT(sizeof(CONFIG_WIFI_CREDENTIALS_STATIC_SSID) - 1 <= WIFI_SSID_MAX_LEN,
	     "CONFIG_WIFI_CREDENTIALS_STATIC_SSID too long");
BUILD_ASSERT(sizeof(CONFIG_WIFI_CREDENTIALS_STATIC_PASSWORD) - 1 <=
		     WIFI_CREDENTIALS_MAX_PASSWORD_LEN,
	     "CONFIG_WIFI_CREDENTIALS_STATIC_PASSWORD too long");
#endif /* defined(CONFIG_WIFI_CREDENTIALS_STATIC) */

/**
 * Disable -Wcast-qual in this function, the buffers passed in the params argument are mutable.
 */
TOOLCHAIN_DISABLE_WARNING(TOOLCHAIN_WARNING_CAST_QUAL)
static int __stored_creds_to_params(struct wifi_credentials_personal *creds,
				    struct wifi_connect_req_params *params)
{
	/* SSID */
	if (creds->header.ssid_len > WIFI_SSID_MAX_LEN) {
		LOG_ERR("SSID string truncated");
		return -EINVAL;
	}

	memcpy((uint8_t *)params->ssid, creds->header.ssid, creds->header.ssid_len);
	params->ssid_length = creds->header.ssid_len;

	/* PSK (optional) */
	if (creds->password_len > 0 && creds->password_len <= WIFI_PSK_MAX_LEN) {
		memcpy((uint8_t *)params->psk, creds->password, creds->password_len);
		params->psk_length = creds->password_len;
	}

	/* Defaults */
	params->security = creds->header.type;

#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_CRYPTO_ENTERPRISE
	if (params->security == WIFI_SECURITY_TYPE_EAP_TLS) {
		if (creds->header.key_passwd_length > 0) {
			if (creds->header.key_passwd_length > WIFI_ENT_PSWD_MAX_LEN) {
				LOG_ERR("key_passwd string truncated");
				return -EINVAL;
			}
			memcpy((uint8_t *)params->key_passwd, creds->header.key_passwd,
			       creds->header.key_passwd_length);
			params->key_passwd_length = creds->header.key_passwd_length;
		}
	}
#endif /* CONFIG_WIFI_NM_WPA_SUPPLICANT_CRYPTO_ENTERPRISE */

	/* If channel is set to 0 we default to ANY. 0 is not a valid Wi-Fi channel. */
	params->channel = (creds->header.channel != 0) ? creds->header.channel : WIFI_CHANNEL_ANY;
	params->timeout = (creds->header.timeout != 0)
				  ? creds->header.timeout
				  : CONFIG_WIFI_CREDENTIALS_CONNECT_STORED_CONNECTION_TIMEOUT;

	/* Security type (optional) */
	if (creds->header.type > WIFI_SECURITY_TYPE_MAX) {
		params->security = WIFI_SECURITY_TYPE_NONE;
	}

	if (creds->header.flags & WIFI_CREDENTIALS_FLAG_2_4GHz) {
		params->band = WIFI_FREQ_BAND_2_4_GHZ;
	} else if (creds->header.flags & WIFI_CREDENTIALS_FLAG_5GHz) {
		params->band = WIFI_FREQ_BAND_5_GHZ;
	} else {
		params->band = WIFI_FREQ_BAND_UNKNOWN;
	}

	/* MFP setting (default: optional) */
	if (creds->header.flags & WIFI_CREDENTIALS_FLAG_MFP_DISABLED) {
		params->mfp = WIFI_MFP_DISABLE;
	} else if (creds->header.flags & WIFI_CREDENTIALS_FLAG_MFP_REQUIRED) {
		params->mfp = WIFI_MFP_REQUIRED;
	} else {
		params->mfp = WIFI_MFP_OPTIONAL;
	}

	return 0;
}
TOOLCHAIN_ENABLE_WARNING(TOOLCHAIN_WARNING_CAST_QUAL)

static int add_network_from_credentials_struct_personal(struct wifi_credentials_personal *creds,
							struct net_if *iface)
{
	int ret = 0;
	uint8_t ssid[WIFI_SSID_MAX_LEN + 1] = {0};
	uint8_t psk[WIFI_PSK_MAX_LEN + 1] = {0};
#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_CRYPTO_ENTERPRISE
	uint8_t key_passwd[WIFI_ENT_PSWD_MAX_LEN + 1] = {0};
#endif /* CONFIG_WIFI_NM_WPA_SUPPLICANT_CRYPTO_ENTERPRISE */

	struct wifi_connect_req_params cnx_params = {
		.ssid = ssid,
		.psk = psk,
#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_CRYPTO_ENTERPRISE
		.key_passwd = key_passwd,
#endif /* CONFIG_WIFI_NM_WPA_SUPPLICANT_CRYPTO_ENTERPRISE */
	};

	ret = __stored_creds_to_params(creds, &cnx_params);
	if (ret != 0) {
		goto out;
	}

	ret = net_mgmt(NET_REQUEST_WIFI_CONNECT, iface, &cnx_params,
		       sizeof(struct wifi_connect_req_params));
	if (ret == -EALREADY) {
		LOG_INF("Already connected or connecting");
		ret = 0;
		goto out;
	}

	if (ret < 0) {
		LOG_ERR("Connection request failed (%d)", ret);
		goto out;
	}

	LOG_INF("Connection requested");

out:
	return ret;
}

struct add_stored_network_arg {
	struct net_if *iface;
	/* A connect request was accepted for one of the networks */
	bool requested;
	/* Error to report if no connect request was accepted */
	int err;
};

static void add_stored_network(void *cb_arg, const char *ssid, size_t ssid_len)
{
	struct add_stored_network_arg *arg = cb_arg;
	int ret = 0;
	struct wifi_credentials_personal creds;

	if (arg->requested) {
		/* Connect already requested for an earlier network */
		return;
	}

	/* load stored data */
	ret = wifi_credentials_get_by_ssid_personal_struct(ssid, ssid_len, &creds);

	if (ret) {
		LOG_ERR("Loading WiFi credentials failed for SSID [%.*s], len: %d, err: %d",
			ssid_len, ssid, ssid_len, ret);
		arg->err = ret;
		return;
	}

	ret = add_network_from_credentials_struct_personal(&creds, arg->iface);
	if (ret == 0) {
		/* Stop at the first network that accepts a connect request */
		arg->requested = true;
	} else {
		arg->err = ret;
	}
}

static void add_static_network_config(struct add_stored_network_arg *arg)
{
#if defined(CONFIG_WIFI_CREDENTIALS_STATIC)

	struct wifi_credentials_personal creds;

	int ret = wifi_credentials_get_by_ssid_personal_struct(
		CONFIG_WIFI_CREDENTIALS_STATIC_SSID, strlen(CONFIG_WIFI_CREDENTIALS_STATIC_SSID),
		&creds);

	if (!ret) {
		LOG_DBG("Static network [%s] is also stored and was already tried, skipping",
			CONFIG_WIFI_CREDENTIALS_STATIC_SSID);
		return;
	}

	/* A failed lookup may have loaded a corrupted entry, so use only the Kconfig values */
	creds = (struct wifi_credentials_personal){
		.header = {
			.ssid_len = strlen(CONFIG_WIFI_CREDENTIALS_STATIC_SSID),
		},
		.password_len = strlen(CONFIG_WIFI_CREDENTIALS_STATIC_PASSWORD),
	};

#if defined(CONFIG_WIFI_CREDENTIALS_STATIC_TYPE_OPEN)
	creds.header.type = WIFI_SECURITY_TYPE_NONE;
	creds.password_len = 0;
#elif defined(CONFIG_WIFI_CREDENTIALS_STATIC_TYPE_OWE)
	creds.header.type = WIFI_SECURITY_TYPE_OWE;
	creds.password_len = 0;
#elif defined(CONFIG_WIFI_CREDENTIALS_STATIC_TYPE_PSK)
	creds.header.type = WIFI_SECURITY_TYPE_PSK;
#elif defined(CONFIG_WIFI_CREDENTIALS_STATIC_TYPE_PSK_SHA256)
	creds.header.type = WIFI_SECURITY_TYPE_PSK_SHA256;
#elif defined(CONFIG_WIFI_CREDENTIALS_STATIC_TYPE_SAE)
	creds.header.type = WIFI_SECURITY_TYPE_SAE;
#elif defined(CONFIG_WIFI_CREDENTIALS_STATIC_TYPE_SAE_H2E)
	creds.header.type = WIFI_SECURITY_TYPE_SAE_H2E;
#elif defined(CONFIG_WIFI_CREDENTIALS_STATIC_TYPE_SAE_AUTO)
	creds.header.type = WIFI_SECURITY_TYPE_SAE_AUTO;
#elif defined(CONFIG_WIFI_CREDENTIALS_STATIC_TYPE_WPA_PSK)
	creds.header.type = WIFI_SECURITY_TYPE_WPA_PSK;
#else
#error "invalid CONFIG_WIFI_CREDENTIALS_STATIC_TYPE"
#endif

	memcpy(creds.header.ssid, CONFIG_WIFI_CREDENTIALS_STATIC_SSID,
	       strlen(CONFIG_WIFI_CREDENTIALS_STATIC_SSID));
#if !defined(CONFIG_WIFI_CREDENTIALS_STATIC_TYPE_OPEN) && \
	!defined(CONFIG_WIFI_CREDENTIALS_STATIC_TYPE_OWE)
	memcpy(creds.password, CONFIG_WIFI_CREDENTIALS_STATIC_PASSWORD,
	       strlen(CONFIG_WIFI_CREDENTIALS_STATIC_PASSWORD));
#endif

	LOG_DBG("Adding statically configured WiFi network [%s] to internal list.",
		CONFIG_WIFI_CREDENTIALS_STATIC_SSID);

	ret = add_network_from_credentials_struct_personal(&creds, arg->iface);
	if (ret == 0) {
		arg->requested = true;
	} else {
		arg->err = ret;
	}
#else
	ARG_UNUSED(arg);
#endif /* defined(CONFIG_WIFI_CREDENTIALS_STATIC) */
}

static int connect_stored_command(uint64_t mgmt_request, struct net_if *iface, void *data,
				  size_t len)
{
	struct add_stored_network_arg cb_arg = {
		.iface = iface,
	};

	wifi_credentials_for_each_ssid(add_stored_network, &cb_arg);

	/* Fall back to the static network if no stored network accepted the request */
	if (!cb_arg.requested) {
		add_static_network_config(&cb_arg);
	}

	if (cb_arg.requested) {
		return 0;
	}

	if (cb_arg.err == 0) {
		LOG_INF("No stored Wi-Fi credentials, not connecting");
	}

	return cb_arg.err;
};

NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_CONNECT_STORED, connect_stored_command);

#endif /* CONFIG_WIFI_CREDENTIALS_CONNECT_STORED */


#if defined(CONFIG_WIFI_MGMT_RANGING) || defined(CONFIG_WIFI_MGMT_LOCATION)
/*
 * Apart from peer capabilities, ranging and location have no supplicant path:
 * results arrive from the firmware straight to the driver. So resolve the
 * driver's ops directly instead of get_wifi_api(), which returns the network
 * manager's table and would shadow them.
 */
static const struct wifi_mgmt_ops *const get_wifi_driver_api(struct net_if *iface)
{
	const struct device *dev = net_if_get_device(iface);
	struct net_wifi_mgmt_offload *off_api;

	if (dev == NULL || !net_if_is_wifi(iface)) {
		return NULL;
	}

	off_api = (struct net_wifi_mgmt_offload *)dev->api;

	return off_api != NULL ? off_api->wifi_mgmt_api : NULL;
}
#endif /* CONFIG_WIFI_MGMT_RANGING || CONFIG_WIFI_MGMT_LOCATION */

#ifdef CONFIG_WIFI_MGMT_RANGING
void wifi_mgmt_raise_ranging_done_event(struct net_if *iface,
					struct wifi_ranging_done *done)
{
	net_mgmt_event_notify_with_info(NET_EVENT_WIFI_RANGING_DONE, iface,
					done, sizeof(*done));
}

#ifdef CONFIG_WIFI_MGMT_RANGING_INITIATOR
static void ranging_result_cb(struct net_if *iface, uint32_t session_id, int status,
			      struct wifi_ranging_result *result)
{

	if (result == NULL) {
		struct wifi_ranging_done done = {
			.session_id = session_id,
			.status = status,
		};
		wifi_mgmt_raise_ranging_done_event(iface, &done);
		return;
	}
	result->session_id = session_id;
	net_mgmt_event_notify_with_info(NET_EVENT_WIFI_RANGING_RESULT, iface,
					result, sizeof(*result));
}

static int wifi_ranging_start(uint64_t mgmt_request, struct net_if *iface,
			      void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	struct wifi_ranging_params *params = data;
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_driver_api(iface);
	int ret;

	if (wifi_mgmt_api == NULL || wifi_mgmt_api->ranging_start == NULL) {
		return -ENOTSUP;
	}

	/*
	 * Admin-up is enough; ranging does not require an association. The
	 * driver decides whether an unassociated or off-channel request is
	 * supported and rejects with -ENOTSUP if not.
	 */
	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}

	if (params == NULL || len != sizeof(*params) ||
	    params->num_peers == 0 ||
	    params->num_peers > CONFIG_WIFI_MGMT_RANGING_MAX_PEERS) {
		return -EINVAL;
	}

	if ((int)params->mode < (int)WIFI_RANGING_MODE_AUTO ||
	    params->mode > WIFI_RANGING_MODE_11AZ_TB) {
		return -EINVAL;
	}

	if (!IS_ENABLED(CONFIG_WIFI_MGMT_LOCATION)) {
		for (uint8_t i = 0; i < params->num_peers; i++) {
			if (params->peers[i].request_location) {
				return -ENOTSUP;
			}
		}
	}

	params->session_id = 0;

	ret = wifi_mgmt_api->ranging_start(dev, iface, params, ranging_result_cb);
	if (ret == 0 && params->session_id == 0) {
		/* The session is already running, so an error here could not be acted on. */
		LOG_ERR("Driver started a ranging session without assigning a session id");
	}

	return ret;
}

NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_RANGING_START, wifi_ranging_start);

static int wifi_ranging_cancel(uint64_t mgmt_request, struct net_if *iface,
			       void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	uint32_t *session_id = data;
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_driver_api(iface);

	if (wifi_mgmt_api == NULL || wifi_mgmt_api->ranging_cancel == NULL) {
		return -ENOTSUP;
	}

	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}

	if (session_id == NULL || len != sizeof(*session_id) || *session_id == 0) {
		return -EINVAL;
	}

	return wifi_mgmt_api->ranging_cancel(dev, iface, *session_id);
}

NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_RANGING_CANCEL, wifi_ranging_cancel);
#endif /* CONFIG_WIFI_MGMT_RANGING_INITIATOR */

#ifdef CONFIG_WIFI_MGMT_RANGING_RESPONDER
static int wifi_ranging_responder(uint64_t mgmt_request, struct net_if *iface,
				  void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	struct wifi_ranging_responder_params *params = data;
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_driver_api(iface);

	if (wifi_mgmt_api == NULL || wifi_mgmt_api->ranging_responder == NULL) {
		return -ENOTSUP;
	}

	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}

	if (params == NULL || len != sizeof(*params)) {
		return -EINVAL;
	}

	if (params->oper != WIFI_MGMT_GET && params->oper != WIFI_MGMT_SET) {
		return -EINVAL;
	}

	return wifi_mgmt_api->ranging_responder(dev, iface, params);
}

NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_RANGING_RESPONDER, wifi_ranging_responder);
#endif /* CONFIG_WIFI_MGMT_RANGING_RESPONDER */

static int wifi_ranging_caps(uint64_t mgmt_request, struct net_if *iface,
			     void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	struct wifi_ranging_caps *caps = data;
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_driver_api(iface);

	if (wifi_mgmt_api == NULL || wifi_mgmt_api->ranging_get_caps == NULL) {
		return -ENOTSUP;
	}

	if (caps == NULL || len != sizeof(*caps)) {
		return -EINVAL;
	}

	return wifi_mgmt_api->ranging_get_caps(dev, iface, caps);
}

NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_RANGING_CAPS, wifi_ranging_caps);

static int wifi_ranging_peer_caps(uint64_t mgmt_request, struct net_if *iface,
				  void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	struct wifi_ranging_peer_caps *caps = data;
	const struct wifi_mgmt_ops *wifi_mgmt_api = get_wifi_api(iface);

	/* With a supplicant the peer's IEs are in its BSS table, not in the driver. */
	if (wifi_mgmt_api == NULL || wifi_mgmt_api->ranging_get_peer_caps == NULL) {
		wifi_mgmt_api = get_wifi_driver_api(iface);
	}

	if (wifi_mgmt_api == NULL || wifi_mgmt_api->ranging_get_peer_caps == NULL) {
		return -ENOTSUP;
	}

	if (caps == NULL || len != sizeof(*caps)) {
		return -EINVAL;
	}

	return wifi_mgmt_api->ranging_get_peer_caps(dev, iface, caps);
}

NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_RANGING_PEER_CAPS, wifi_ranging_peer_caps);
#endif /* CONFIG_WIFI_MGMT_RANGING */

#ifdef CONFIG_WIFI_MGMT_LOCATION
void wifi_mgmt_raise_location_result_event(struct net_if *iface,
					   struct wifi_location *location)
{
	net_mgmt_event_notify_with_info(NET_EVENT_WIFI_LOCATION_RESULT, iface,
					location, sizeof(*location));
}

/*
 * Measurement Report element body (IEEE Std 802.11-2024, 9.4.2.20), i.e. the
 * element contents after the ID and Length octets:
 *
 *   0: Measurement Token
 *   1: Measurement Report Mode
 *   2: Measurement Type
 *   3: Measurement Report (variable, absent when the mode says so)
 */
#define WIFI_MEAS_RPT_TOKEN_OFF	 0
#define WIFI_MEAS_RPT_MODE_OFF	 1
#define WIFI_MEAS_RPT_TYPE_OFF	 2
#define WIFI_MEAS_RPT_BODY_OFF	 3

/* Measurement Report Mode bits; any of them set means there is no report. */
#define WIFI_MEAS_RPT_MODE_LATE	    BIT(0)
#define WIFI_MEAS_RPT_MODE_INCAPABLE BIT(1)
#define WIFI_MEAS_RPT_MODE_REFUSED   BIT(2)

/* Measurement types carried by a location report. */
#define WIFI_MEAS_TYPE_LCI	 8
#define WIFI_MEAS_TYPE_CIVIC	 11

/*
 * LCI report body (IEEE Std 802.11-2024, 9.4.2.20.6): an LCI subelement
 * (ID 0, Length 16) wrapping the 16-octet LCI field. The field is numbered
 * from the least significant bit of each octet, and each multi-bit value has
 * its first bit as the least significant one. Bit offsets within the field:
 *
 *   0..5     Latitude Uncertainty   (6 bits)
 *   6..39    Latitude               (34 bits, 2's complement, 25 fraction bits)
 *   40..45   Longitude Uncertainty  (6 bits)
 *   46..79   Longitude              (34 bits, same encoding as Latitude)
 *   80..83   Altitude Type          (4 bits, 1 = metres, 2 = floors)
 *   84..89   Altitude Uncertainty   (6 bits)
 *   90..119  Altitude               (30 bits, 2's complement, 8 fraction bits)
 *   120..122 Datum                  (3 bits)
 *   123      RegLoc Agreement       (1 bit)
 *   124      RegLoc DSE             (1 bit)
 *   125      Dependent STA          (1 bit)
 *   126..127 Version                (2 bits)
 */
#define WIFI_LCI_SUBELEM_ID	0
#define WIFI_LCI_SUBELEM_HDR_LEN 2
#define WIFI_LCI_FIELD_LEN	16

#define WIFI_LCI_LAT_UNC_OFF	0
#define WIFI_LCI_LAT_OFF	6
#define WIFI_LCI_LONG_UNC_OFF	40
#define WIFI_LCI_LONG_OFF	46
#define WIFI_LCI_ALT_TYPE_OFF	80
#define WIFI_LCI_ALT_UNC_OFF	84
#define WIFI_LCI_ALT_OFF	90

#define WIFI_LCI_UNC_BITS	6
#define WIFI_LCI_DEG_BITS	34
#define WIFI_LCI_ALT_TYPE_BITS	4
#define WIFI_LCI_ALT_BITS	30

/*
 * Location Civic report body (IEEE Std 802.11-2024, 9.4.2.20.13):
 *
 *   0: Civic Location Type (0 = RFC 4776)
 *   1: Location Civic subelement ID (0)
 *   2: Location Civic subelement length
 *   3: Country Code, octet 0
 *   4: Country Code, octet 1
 *   5: CAtype/CAlength/CAvalue triples, up to the subelement length
 */
#define WIFI_CIVIC_TYPE_RFC4776		0
#define WIFI_CIVIC_SUBELEM_ID		0
#define WIFI_CIVIC_SUBELEM_OFF		1
#define WIFI_CIVIC_SUBELEM_HDR_LEN	2
#define WIFI_CIVIC_COUNTRY_LEN		2

#ifdef CONFIG_WIFI_MGMT_LOCATION_LCI
/* Pull n_bits (at most 64) starting at bit_off, LSB-first from buf[0]. */
static uint64_t wifi_lci_bits(const uint8_t *buf, unsigned int bit_off, unsigned int n_bits)
{
	uint64_t val = 0;

	for (unsigned int i = 0; i < n_bits; i++) {
		unsigned int bit = bit_off + i;

		val |= (uint64_t)((buf[bit / 8] >> (bit % 8)) & 0x01) << i;
	}

	return val;
}

/* Reinterpret an n_bits-wide two's complement field as a signed value. */
static int64_t wifi_lci_signed(uint64_t val, unsigned int n_bits)
{
	if (val & BIT64(n_bits - 1)) {
		val |= ~((BIT64(n_bits)) - 1U);
	}

	return (int64_t)val;
}
#endif /* CONFIG_WIFI_MGMT_LOCATION_LCI */

int wifi_location_parse_measurement_report(const uint8_t *report, size_t report_len,
					   struct wifi_location *out)
{
	const uint8_t *body;
	size_t body_len;
	uint8_t type;

	if (report == NULL || out == NULL) {
		return -EINVAL;
	}

	if (report_len < WIFI_MEAS_RPT_BODY_OFF) {
		return -EINVAL;
	}

	/* Late, Incapable or Refused all mean the peer sent no measurement. */
	if (report[WIFI_MEAS_RPT_MODE_OFF] &
	    (WIFI_MEAS_RPT_MODE_LATE | WIFI_MEAS_RPT_MODE_INCAPABLE |
	     WIFI_MEAS_RPT_MODE_REFUSED)) {
		return -ENOMSG;
	}

	type = report[WIFI_MEAS_RPT_TYPE_OFF];
	body = &report[WIFI_MEAS_RPT_BODY_OFF];
	body_len = report_len - WIFI_MEAS_RPT_BODY_OFF;

	/*
	 * Only the fields for the type present are touched, and has_lci/has_civic
	 * are set rather than cleared: a peer reports LCI and civic as two
	 * separate elements, so the caller accumulates both into one
	 * struct wifi_location by calling this once per element.
	 */
	switch (type) {
	case WIFI_MEAS_TYPE_LCI: {
#ifdef CONFIG_WIFI_MGMT_LOCATION_LCI
		if (body_len < WIFI_LCI_SUBELEM_HDR_LEN + WIFI_LCI_FIELD_LEN ||
		    body[0] != WIFI_LCI_SUBELEM_ID ||
		    body[1] != WIFI_LCI_FIELD_LEN) {
			return -EBADMSG;
		}

		body += WIFI_LCI_SUBELEM_HDR_LEN;

		out->lci.lat_uncertainty =
			(uint8_t)wifi_lci_bits(body, WIFI_LCI_LAT_UNC_OFF, WIFI_LCI_UNC_BITS);
		out->lci.latitude = wifi_lci_signed(
			wifi_lci_bits(body, WIFI_LCI_LAT_OFF, WIFI_LCI_DEG_BITS),
			WIFI_LCI_DEG_BITS);
		out->lci.long_uncertainty =
			(uint8_t)wifi_lci_bits(body, WIFI_LCI_LONG_UNC_OFF, WIFI_LCI_UNC_BITS);
		out->lci.longitude = wifi_lci_signed(
			wifi_lci_bits(body, WIFI_LCI_LONG_OFF, WIFI_LCI_DEG_BITS),
			WIFI_LCI_DEG_BITS);
		out->lci.altitude_type = (uint8_t)wifi_lci_bits(body, WIFI_LCI_ALT_TYPE_OFF,
								WIFI_LCI_ALT_TYPE_BITS);
		out->lci.alt_uncertainty =
			(uint8_t)wifi_lci_bits(body, WIFI_LCI_ALT_UNC_OFF, WIFI_LCI_UNC_BITS);
		out->lci.altitude = (int32_t)wifi_lci_signed(
			wifi_lci_bits(body, WIFI_LCI_ALT_OFF, WIFI_LCI_ALT_BITS),
			WIFI_LCI_ALT_BITS);

		out->has_lci = true;

		return 0;
#else
		return -ENOTSUP;
#endif /* CONFIG_WIFI_MGMT_LOCATION_LCI */
	}
	case WIFI_MEAS_TYPE_CIVIC: {
#ifdef CONFIG_WIFI_MGMT_LOCATION_CIVIC
		size_t subelem_len;
		size_t addr_len;

		if (body_len < WIFI_CIVIC_SUBELEM_OFF + WIFI_CIVIC_SUBELEM_HDR_LEN ||
		    body[0] != WIFI_CIVIC_TYPE_RFC4776 ||
		    body[WIFI_CIVIC_SUBELEM_OFF] != WIFI_CIVIC_SUBELEM_ID) {
			return -EBADMSG;
		}

		subelem_len = body[WIFI_CIVIC_SUBELEM_OFF + 1];
		body += WIFI_CIVIC_SUBELEM_OFF + WIFI_CIVIC_SUBELEM_HDR_LEN;
		body_len -= WIFI_CIVIC_SUBELEM_OFF + WIFI_CIVIC_SUBELEM_HDR_LEN;

		if (subelem_len < WIFI_CIVIC_COUNTRY_LEN || subelem_len > body_len) {
			return -EBADMSG;
		}

		memcpy(out->civic.country, body, WIFI_CIVIC_COUNTRY_LEN);

		/* A report longer than the configured buffer is truncated; the
		 * TLVs that do fit stay parseable by the application.
		 */
		addr_len = subelem_len - WIFI_CIVIC_COUNTRY_LEN;
		if (addr_len > sizeof(out->civic.addr)) {
			addr_len = sizeof(out->civic.addr);
		}

		memcpy(out->civic.addr, &body[WIFI_CIVIC_COUNTRY_LEN], addr_len);
		out->civic.addr_len = (uint8_t)addr_len;

		out->has_civic = true;

		return 0;
#else
		return -ENOTSUP;
#endif /* CONFIG_WIFI_MGMT_LOCATION_CIVIC */
	}
	default:
		return -EBADMSG;
	}
}

static int wifi_location_self(uint64_t mgmt_request, struct net_if *iface,
			      void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	struct wifi_location_self_params *params = data;
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_driver_api(iface);

	if (wifi_mgmt_api == NULL || wifi_mgmt_api->location_self == NULL) {
		return -ENOTSUP;
	}

	if (params == NULL || len != sizeof(*params)) {
		return -EINVAL;
	}

	if (params->oper != WIFI_MGMT_GET && params->oper != WIFI_MGMT_SET) {
		return -EINVAL;
	}

	return wifi_mgmt_api->location_self(dev, iface, params);
}

NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_LOCATION_SELF, wifi_location_self);
#endif /* CONFIG_WIFI_MGMT_LOCATION */

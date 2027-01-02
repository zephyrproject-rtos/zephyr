/*
 * Copyright (c) 2023 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "supp_events.h"

#include "includes.h"
#include "common.h"
#include "common/ieee802_11_defs.h"
#include "common/ieee802_11_common.h"
#include "wpa_supplicant/config.h"
#include "wpa_supplicant_i.h"
#include "supp_main.h"
#include "supp_pmksa.h"

#ifdef CONFIG_AP
#include "ap/sta_info.h"
#include "ap/ieee802_11.h"
#include "ap/hostapd.h"
#endif /* CONFIG_AP */

#include <zephyr/net/wifi_mgmt.h>
#include <zephyr/sys/util.h>

/* Re-defines MAC2STR with address of the element */
#define MACADDR2STR(a) &(a)[0], &(a)[1], &(a)[2], &(a)[3], &(a)[4], &(a)[5]

static const struct wpa_supp_event_info {
	const char *event_str;
	enum supplicant_event_num event;
} wpa_supp_event_info[] = {
	{ "CTRL-EVENT-CONNECTED", SUPPLICANT_EVENT_CONNECTED },
	{ "CTRL-EVENT-DISCONNECTED", SUPPLICANT_EVENT_DISCONNECTED },
	{ "CTRL-EVENT-ASSOC-REJECT", SUPPLICANT_EVENT_ASSOC_REJECT },
	{ "CTRL-EVENT-AUTH-REJECT", SUPPLICANT_EVENT_AUTH_REJECT },
	{ "CTRL-EVENT-SSID-TEMP-DISABLED", SUPPLICANT_EVENT_SSID_TEMP_DISABLED },
	{ "CTRL-EVENT-SSID-REENABLED", SUPPLICANT_EVENT_SSID_REENABLED },
	{ "CTRL-EVENT-BSS-ADDED", SUPPLICANT_EVENT_BSS_ADDED },
	{ "CTRL-EVENT-BSS-REMOVED", SUPPLICANT_EVENT_BSS_REMOVED },
	{ "CTRL-EVENT-TERMINATING", SUPPLICANT_EVENT_TERMINATING },
	{ "CTRL-EVENT-SCAN-STARTED", SUPPLICANT_EVENT_SCAN_STARTED },
	{ "CTRL-EVENT-SCAN-RESULTS", SUPPLICANT_EVENT_SCAN_RESULTS },
	{ "CTRL-EVENT-SCAN-FAILED", SUPPLICANT_EVENT_SCAN_FAILED },
	{ "CTRL-EVENT-NETWORK-NOT-FOUND", SUPPLICANT_EVENT_NETWORK_NOT_FOUND },
	{ "CTRL-EVENT-NETWORK-ADDED", SUPPLICANT_EVENT_NETWORK_ADDED },
	{ "CTRL-EVENT-NETWORK-REMOVED", SUPPLICANT_EVENT_NETWORK_REMOVED },
	{ "CTRL-EVENT-DSCP-POLICY", SUPPLICANT_EVENT_DSCP_POLICY },
	{ "CTRL-EVENT-REGDOM-CHANGE", SUPPLICANT_EVENT_REGDOM_CHANGE },
#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_P2P
	{ "P2P-DEVICE-FOUND", SUPPLICANT_EVENT_P2P_DEVICE_FOUND },
#endif
};

static void copy_mac_addr(const unsigned int *src, uint8_t *dst)
{
	int i;

	for (i = 0; i < ETH_ALEN; i++) {
		dst[i] = src[i];
	}
}

static enum wifi_conn_status wpas_to_wifi_mgmt_conn_status(int status)
{
	switch (status) {
	case WLAN_STATUS_SUCCESS:
		return WIFI_STATUS_CONN_SUCCESS;
	case WLAN_REASON_4WAY_HANDSHAKE_TIMEOUT:
		return WIFI_STATUS_CONN_WRONG_PASSWORD;
	/* Handle non-supplicant errors */
	case -ETIMEDOUT:
		return WIFI_STATUS_CONN_TIMEOUT;
	default:
		return WIFI_STATUS_CONN_FAIL;
	}
}

static enum wifi_disconn_reason wpas_to_wifi_mgmt_disconn_status(int status)
{
	switch (status) {
	case WIFI_REASON_DISCONN_SUCCESS:
		return WIFI_REASON_DISCONN_SUCCESS;
	case WLAN_REASON_DEAUTH_LEAVING:
		return WIFI_REASON_DISCONN_AP_LEAVING;
	case WLAN_REASON_DISASSOC_DUE_TO_INACTIVITY:
		return WIFI_REASON_DISCONN_INACTIVITY;
	case WLAN_REASON_UNSPECIFIED:
	/* fall through */
	default:
		return WIFI_REASON_DISCONN_UNSPECIFIED;
	}
}

/* The supplicant keeps the status code of the last Authentication frame and the last
 * (Re)Association Response it saw, so a rejection that never produced an event of its
 * own can still be reported when the connection request finally gives up.
 */
static void supplicant_fill_reject(struct wpa_supplicant *wpa_s, struct wifi_status *status)
{
	if (wpa_s->assoc_status_code != WLAN_STATUS_SUCCESS) {
		status->conn_status = WIFI_STATUS_CONN_ASSOC_REJECT;
		status->status_code = wpa_s->assoc_status_code;
	} else if (wpa_s->auth_status_code != WLAN_STATUS_SUCCESS) {
		status->conn_status = WIFI_STATUS_CONN_AUTH_REJECT;
		status->status_code = wpa_s->auth_status_code;
	}
}

static int supplicant_process_status(struct supplicant_int_event_data *event_data,
				     char *supplicant_status)
{
	int ret = 1; /* For cases where parsing is not being done*/
	int i;
	union supplicant_event_data *data;
	unsigned int tmp_mac_addr[ETH_ALEN];
	unsigned int event_prefix_len;
	char *event_no_prefix;
	struct wpa_supp_event_info event_info;

	data = (union supplicant_event_data *)event_data->data;

	for (i = 0; i < ARRAY_SIZE(wpa_supp_event_info); i++) {
		if (strncmp(supplicant_status, wpa_supp_event_info[i].event_str,
		    strlen(wpa_supp_event_info[i].event_str)) == 0) {
			event_info = wpa_supp_event_info[i];
			break;
		}
	}

	if (i >= ARRAY_SIZE(wpa_supp_event_info)) {
		/* This is not a bug but rather implementation gap (intentional or not) */
		wpa_printf(MSG_DEBUG, "Event not supported: %s", supplicant_status);
		return -ENOTSUP;
	}

	/* Skip the event prefix and a space */
	event_prefix_len = strlen(event_info.event_str) + 1;
	event_no_prefix = supplicant_status + event_prefix_len;
	event_data->event = event_info.event;

	switch (event_data->event) {
	case SUPPLICANT_EVENT_CONNECTED:
		ret = sscanf(event_no_prefix, "- Connection to"
			MACSTR, MACADDR2STR(tmp_mac_addr));
		event_data->data_len = sizeof(data->connected);
		copy_mac_addr(tmp_mac_addr, data->connected.bssid);
		break;
	case SUPPLICANT_EVENT_DISCONNECTED:
		ret = sscanf(event_no_prefix,
			MACSTR" reason=%d", MACADDR2STR(tmp_mac_addr),
			&data->disconnected.reason_code);
		event_data->data_len = sizeof(data->disconnected);
		copy_mac_addr(tmp_mac_addr, data->disconnected.bssid);
		break;
	case SUPPLICANT_EVENT_ASSOC_REJECT:
		/* TODO */
		break;
	case SUPPLICANT_EVENT_AUTH_REJECT:
		ret = sscanf(event_no_prefix, MACSTR
			" auth_type=%u auth_transaction=%u status_code=%u",
			MACADDR2STR(tmp_mac_addr),
			&data->auth_reject.auth_type,
			&data->auth_reject.auth_transaction,
			&data->auth_reject.status_code);
		event_data->data_len = sizeof(data->auth_reject);
		copy_mac_addr(tmp_mac_addr, data->auth_reject.bssid);
		break;
	case SUPPLICANT_EVENT_SSID_TEMP_DISABLED:
		ret = sscanf(event_no_prefix,
			"id=%d ssid=%s auth_failures=%u duration=%d reason=%s",
			&data->temp_disabled.id, data->temp_disabled.ssid,
			&data->temp_disabled.auth_failures,
			&data->temp_disabled.duration,
			data->temp_disabled.reason_code);
		event_data->data_len = sizeof(data->temp_disabled);
		break;
	case SUPPLICANT_EVENT_SSID_REENABLED:
		ret = sscanf(event_no_prefix,
			"id=%d ssid=%s", &data->reenabled.id,
			data->reenabled.ssid);
		event_data->data_len = sizeof(data->reenabled);
		break;
	case SUPPLICANT_EVENT_BSS_ADDED:
		ret = sscanf(event_no_prefix, "%u "MACSTR,
			&data->bss_added.id,
			MACADDR2STR(tmp_mac_addr));
		copy_mac_addr(tmp_mac_addr, data->bss_added.bssid);
		event_data->data_len = sizeof(data->bss_added);
		break;
	case SUPPLICANT_EVENT_BSS_REMOVED:
		ret = sscanf(event_no_prefix,
			"%u "MACSTR,
			&data->bss_removed.id,
			MACADDR2STR(tmp_mac_addr));
		event_data->data_len = sizeof(data->bss_removed);
		copy_mac_addr(tmp_mac_addr, data->bss_removed.bssid);
		break;
#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_P2P
	case SUPPLICANT_EVENT_P2P_DEVICE_FOUND:
	{
		char *ptr, *name_start, *name_end;
		unsigned int config_methods = 0;

		memset(&data->p2p_device_found, 0, sizeof(data->p2p_device_found));
		ret = sscanf(event_no_prefix, MACSTR, MACADDR2STR(tmp_mac_addr));
		if (ret > 0) {
			copy_mac_addr(tmp_mac_addr, data->p2p_device_found.mac);
		}
		name_start = strstr(event_no_prefix, "name='");
		if (name_start) {
			name_start += 6;
			name_end = strchr(name_start, '\'');
			if (name_end) {
				size_t name_len = name_end - name_start;

				if (name_len >= sizeof(data->p2p_device_found.device_name)) {
					name_len = sizeof(data->p2p_device_found.device_name) - 1;
				}
				memcpy(data->p2p_device_found.device_name, name_start, name_len);
				data->p2p_device_found.device_name[name_len] = '\0';
			}
		}
		ptr = strstr(event_no_prefix, "config_methods=");
		if (ptr) {
			ret = sscanf(ptr, "config_methods=%x", &config_methods);
			if (ret > 0) {
				data->p2p_device_found.config_methods = config_methods;
			}
		}
		event_data->data_len = sizeof(data->p2p_device_found);
		ret = 1;
		break;
	}
#endif
	case SUPPLICANT_EVENT_TERMINATING:
	case SUPPLICANT_EVENT_SCAN_STARTED:
	case SUPPLICANT_EVENT_SCAN_RESULTS:
	case SUPPLICANT_EVENT_SCAN_FAILED:
	case SUPPLICANT_EVENT_NETWORK_NOT_FOUND:
	case SUPPLICANT_EVENT_NETWORK_ADDED:
	case SUPPLICANT_EVENT_NETWORK_REMOVED:
		strncpy(data->supplicant_event_str, event_info.event_str,
			sizeof(data->supplicant_event_str) - 1);
		event_data->data_len = strlen(data->supplicant_event_str) + 1;
	case SUPPLICANT_EVENT_DSCP_POLICY:
		/* TODO */
		break;
	default:
		break;
	}

	if (ret <= 0) {
		wpa_printf(MSG_ERROR, "%s Parse failed: %s",
			   event_info.event_str, strerror(errno));
	}

	return ret;
}

int supplicant_send_wifi_mgmt_conn_event(void *ctx, int status_code)
{
	struct wpa_supplicant *wpa_s = ctx;
	struct wifi_status status = {
		.conn_status = wpas_to_wifi_mgmt_conn_status(status_code),
	};
	enum net_event_wifi_cmd event;

	if (!wpa_s || !wpa_s->current_ssid) {
		return -EINVAL;
	}

	if (wpa_s->current_ssid->mode == WPAS_MODE_AP) {
		event = NET_EVENT_WIFI_CMD_AP_ENABLE_RESULT;
	} else {
		event = NET_EVENT_WIFI_CMD_CONNECT_RESULT;
#if defined(CONFIG_WIFI_MGMT_PMKSA_IMPORT) && defined(CONFIG_WIFI_NM_WPA_SUPPLICANT_PMKSA_CACHE)
		supplicant_pmksa_connection_result(wpa_s, status.conn_status);
#endif
	}

	if (event == NET_EVENT_WIFI_CMD_CONNECT_RESULT &&
	    status.conn_status != WIFI_STATUS_CONN_SUCCESS) {
		/* Anything positive reaching here is an IEEE 802.11 reason code */
		if (status_code > 0) {
			status.reason_code = status_code;
		}

		if (status.conn_status == WIFI_STATUS_CONN_FAIL ||
		    status.conn_status == WIFI_STATUS_CONN_TIMEOUT) {
			supplicant_fill_reject(wpa_s, &status);
		}
	}

	return supplicant_send_wifi_mgmt_event(wpa_s->ifname,
					       event,
					       (void *)&status,
					       sizeof(status));
}

int supplicant_send_wifi_mgmt_conn_status(void *ctx, enum wifi_conn_status conn_status)
{
	struct wpa_supplicant *wpa_s = ctx;
	struct wifi_status status = {
		.conn_status = conn_status,
	};

	if (wpa_s == NULL) {
		return -EINVAL;
	}

	supplicant_fill_reject(wpa_s, &status);

	return supplicant_send_wifi_mgmt_event(wpa_s->ifname,
					       NET_EVENT_WIFI_CMD_CONNECT_RESULT,
					       (void *)&status,
					       sizeof(status));
}

int supplicant_send_wifi_mgmt_disc_event(void *ctx, int reason_code)
{
	struct wpa_supplicant *wpa_s = ctx;
	struct wifi_status status = { 0 };
	enum net_event_wifi_cmd event;

	if (!wpa_s || !wpa_s->current_ssid) {
		return -EINVAL;
	}

	if (reason_code > 0) {
		status.reason_code = reason_code;
	}

	if (wpa_s->wpa_state >= WPA_COMPLETED) {
		/* Disconnect event code & status */
		status.disconn_reason = wpas_to_wifi_mgmt_disconn_status(reason_code);
		if (wpa_s->current_ssid->mode == WPAS_MODE_AP) {
			event = NET_EVENT_WIFI_CMD_AP_DISABLE_RESULT;
		} else {
			event = NET_EVENT_WIFI_CMD_DISCONNECT_RESULT;
		}
	} else {
		/* Connect event code & status */
		status.conn_status = WIFI_STATUS_CONN_FAIL;
		if (wpa_s->current_ssid->mode == WPAS_MODE_AP) {
			event = NET_EVENT_WIFI_CMD_AP_ENABLE_RESULT;
		} else {
			event = NET_EVENT_WIFI_CMD_CONNECT_RESULT;
#if defined(CONFIG_WIFI_MGMT_PMKSA_IMPORT) && defined(CONFIG_WIFI_NM_WPA_SUPPLICANT_PMKSA_CACHE)
			supplicant_pmksa_connection_result(wpa_s, status.conn_status);
#endif
			supplicant_fill_reject(wpa_s, &status);
		}
	}

	return supplicant_send_wifi_mgmt_event(wpa_s->ifname,
					       event,
					       (void *)&status,
					       sizeof(status));
}

#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_NAN
/* Parse ssi=<hex_string> from NAN event string */
static void nan_parse_ssi(const char *event_str, uint8_t *ssi, size_t *ssi_len)
{
	const char *pos = strstr(event_str, "ssi=");
	const char *ssi_start;
	const char *ssi_end;
	size_t ssi_hex_len;

	if (pos == NULL) {
		return;
	}

	ssi_start = pos + 4;
	ssi_end = ssi_start;

	while (*ssi_end && *ssi_end != ' ' && *ssi_end != '\n' && *ssi_end != '\r') {
		ssi_end++;
	}

	ssi_hex_len = ssi_end - ssi_start;

	if (ssi_hex_len == 0 || ssi_hex_len % 2 != 0) {
		return;
	}

	if (ssi_hex_len / 2 > WIFI_NAN_MAX_SSI_LEN) {
		wpa_printf(MSG_WARNING,
			   "NAN: SSI truncated from %zu to %d bytes (%s)",
			   ssi_hex_len / 2, WIFI_NAN_MAX_SSI_LEN,
			   "CONFIG_WIFI_NAN_MAX_SSI_LEN");
		ssi_hex_len = (size_t)WIFI_NAN_MAX_SSI_LEN * 2;
	}

	/* hex2bin() converts nothing and returns 0 on a malformed string, so the
	 * length has to come from its return value rather than from the input.
	 */
	*ssi_len = hex2bin(ssi_start, ssi_hex_len, ssi, WIFI_NAN_MAX_SSI_LEN);
	if (*ssi_len == 0) {
		wpa_printf(MSG_WARNING, "NAN: malformed SSI hex string");
	}
}

static void wifi_mgmt_raise_nan_discovery_result_event(struct net_if *iface,
							const char *event_str)
{
	struct wifi_nan_discovery_result_event event;
	const char *pos;
	char *end;

	memset(&event, 0, sizeof(event));

	/* Parse subscribe_id=<value> */
	pos = strstr(event_str, "subscribe_id=");
	if (pos != NULL) {
		event.subscribe_id = strtol(pos + 13, &end, 10);
	}

	/* Parse publish_id=<value> */
	pos = strstr(event_str, "publish_id=");
	if (pos != NULL) {
		event.publish_id = strtol(pos + 11, &end, 10);
	}

	/* Parse address=<MAC> */
	pos = strstr(event_str, "address=");
	if (pos != NULL) {
		if (hwaddr_aton(pos + 8, event.peer_addr) < 0) {
			wpa_printf(MSG_ERROR, "Failed to parse peer address");
		}
	}

	/* Parse fsd=<value> */
	pos = strstr(event_str, "fsd=");
	if (pos != NULL) {
		event.fsd = (strtol(pos + 4, &end, 10) != 0);
	}

	/* Parse fsd_gas=<value> */
	pos = strstr(event_str, "fsd_gas=");
	if (pos != NULL) {
		event.fsd_gas = (strtol(pos + 8, &end, 10) != 0);
	}

	/* Parse srv_proto_type=<value> */
	pos = strstr(event_str, "srv_proto_type=");
	if (pos != NULL) {
		event.srv_proto_type = strtol(pos + 15, &end, 10);
	}

	/* Parse ssi=<hex_string> */
	nan_parse_ssi(event_str, event.ssi, &event.ssi_len);

	wpa_printf(MSG_DEBUG, "NAN_DISCOVERY_RESULT parsed: subscribe_id=%d publish_id=%d "
		   "address=" MACSTR " fsd=%d fsd_gas=%d srv_proto_type=%u ssi_len=%zu",
		   event.subscribe_id, event.publish_id,
		   MAC2STR(event.peer_addr), event.fsd, event.fsd_gas,
		   event.srv_proto_type, event.ssi_len);

	net_mgmt_event_notify_with_info(NET_EVENT_WIFI_NAN_DISCOVERY_RESULT,
					iface, &event, sizeof(event));
}

static void wifi_mgmt_raise_nan_replied_event(struct net_if *iface,
					       const char *event_str)
{
	struct wifi_nan_replied_event event;
	const char *pos;
	char *end;

	memset(&event, 0, sizeof(event));

	/* Parse publish_id=<value> */
	pos = strstr(event_str, "publish_id=");
	if (pos != NULL) {
		event.publish_id = strtol(pos + 11, &end, 10);
	}

	/* Parse address=<MAC> */
	pos = strstr(event_str, "address=");
	if (pos != NULL) {
		if (hwaddr_aton(pos + 8, event.peer_addr) < 0) {
			wpa_printf(MSG_ERROR, "Failed to parse peer address");
		}
	}

	/* Parse subscribe_id=<value> */
	pos = strstr(event_str, "subscribe_id=");
	if (pos != NULL) {
		event.subscribe_id = strtol(pos + 13, &end, 10);
	}

	/* Parse srv_proto_type=<value> */
	pos = strstr(event_str, "srv_proto_type=");
	if (pos != NULL) {
		event.srv_proto_type = strtol(pos + 15, &end, 10);
	}

	/* Parse ssi=<hex_string> */
	nan_parse_ssi(event_str, event.ssi, &event.ssi_len);

	wpa_printf(MSG_DEBUG, "NAN_REPLIED parsed: publish_id=%d address=" MACSTR
		   " subscribe_id=%d srv_proto_type=%u ssi_len=%zu",
		   event.publish_id, MAC2STR(event.peer_addr),
		   event.subscribe_id, event.srv_proto_type, event.ssi_len);

	net_mgmt_event_notify_with_info(NET_EVENT_WIFI_NAN_REPLIED,
					iface, &event, sizeof(event));
}

static void wifi_mgmt_raise_nan_publish_terminated_event(struct net_if *iface,
							  const char *event_str)
{
	struct wifi_nan_terminated_event event;
	const char *pos;
	char *end;

	memset(&event, 0, sizeof(event));

	/* Parse publish_id=<value> */
	pos = strstr(event_str, "publish_id=");
	if (pos != NULL) {
		event.id = strtol(pos + 11, &end, 10);
	}

	/* Parse reason=<string> */
	pos = strstr(event_str, "reason=");
	if (pos != NULL) {
		const char *reason_start = pos + 7;
		const char *reason_end = reason_start;
		size_t len;

		while (*reason_end && *reason_end != ' '
		       && *reason_end != '\n' && *reason_end != '\r') {
			reason_end++;
		}
		len = reason_end - reason_start;

		if (len >= sizeof(event.reason)) {
			len = sizeof(event.reason) - 1;
		}
		memcpy(event.reason, reason_start, len);
		event.reason[len] = '\0';
	}

	wpa_printf(MSG_INFO, "NAN_PUBLISH_TERMINATED parsed: publish_id=%d reason=%s",
		   event.id, event.reason);

	net_mgmt_event_notify_with_info(NET_EVENT_WIFI_NAN_PUBLISH_TERMINATED,
					iface, &event, sizeof(event));
}

static void wifi_mgmt_raise_nan_subscribe_terminated_event(struct net_if *iface,
							    const char *event_str)
{
	struct wifi_nan_terminated_event event;
	const char *pos;
	char *end;

	memset(&event, 0, sizeof(event));

	/* Parse subscribe_id=<value> */
	pos = strstr(event_str, "subscribe_id=");
	if (pos != NULL) {
		event.id = strtol(pos + 13, &end, 10);
	}

	/* Parse reason=<string> */
	pos = strstr(event_str, "reason=");
	if (pos != NULL) {
		const char *reason_start = pos + 7;
		const char *reason_end = reason_start;
		size_t len;

		while (*reason_end && *reason_end != ' '
		       && *reason_end != '\n' && *reason_end != '\r') {
			reason_end++;
		}

		len = reason_end - reason_start;

		if (len >= sizeof(event.reason)) {
			len = sizeof(event.reason) - 1;
		}
		memcpy(event.reason, reason_start, len);
		event.reason[len] = '\0';
	}

	wpa_printf(MSG_INFO, "NAN_SUBSCRIBE_TERMINATED parsed: subscribe_id=%d reason=%s",
		   event.id, event.reason);

	net_mgmt_event_notify_with_info(NET_EVENT_WIFI_NAN_SUBSCRIBE_TERMINATED,
					iface, &event, sizeof(event));
}

static void wifi_mgmt_raise_nan_receive_event(struct net_if *iface,
					       const char *event_str)
{
	struct wifi_nan_receive_event event;
	const char *pos;
	char *end;

	memset(&event, 0, sizeof(event));

	/* Parse id=<value> */
	pos = strstr(event_str, "id=");
	if (pos) {
		event.id = strtol(pos + 3, &end, 10);
	}

	/* Parse peer_instance_id=<value> */
	pos = strstr(event_str, "peer_instance_id=");
	if (pos) {
		event.peer_instance_id = strtol(pos + 17, &end, 10);
	}

	/* Parse address=<MAC> */
	pos = strstr(event_str, "address=");
	if (pos) {
		if (hwaddr_aton(pos + 8, event.peer_addr) < 0) {
			wpa_printf(MSG_ERROR, "Failed to parse peer address");
		}
	}

	/* Parse ssi=<hex_string> */
	nan_parse_ssi(event_str, event.ssi, &event.ssi_len);

	wpa_printf(MSG_INFO, "NAN_RECEIVE parsed: id=%d peer_instance_id=%d "
		   "address=" MACSTR " ssi_len=%zu",
		   event.id, event.peer_instance_id,
		   MAC2STR(event.peer_addr), event.ssi_len);

	net_mgmt_event_notify_with_info(NET_EVENT_WIFI_NAN_RECEIVE,
					iface, &event, sizeof(event));
}

static void wifi_mgmt_raise_nan_bootstrap_event(struct net_if *iface, const char *event_str,
						enum net_event_wifi_cmd event_cmd)
{
	struct wifi_nan_bootstrap_event event = {0};
	char peer_nmi[WIFI_NAN_MAC_STR_LEN];
	unsigned int pbm;
	unsigned int handle;
	unsigned int reason = 0;
	unsigned int requestor_instance_id;
	int parsed;
	const char *format;

	if (event_cmd != NET_EVENT_WIFI_CMD_NAN_BOOTSTRAP) {
		wpa_printf(MSG_ERROR, "Unsupported NAN bootstrap event command %d", event_cmd);
		return;
	}

	if (strncmp(event_str, "NAN-BOOTSTRAP-REQUEST", 21) == 0) {
		event.type = WIFI_NAN_BOOTSTRAP_REQUEST;
		format = "NAN-BOOTSTRAP-REQUEST peer_nmi=%17s pbm=0x%x handle=%u "
			"requestor_instance_id=%u";
		parsed = sscanf(event_str, format, peer_nmi, &pbm, &handle,
				&requestor_instance_id);
		if (parsed != 4) {
			wpa_printf(MSG_ERROR, "Failed to parse NAN bootstrap "
				   "request: %s", event_str);
			return;
		}
	} else if (strncmp(event_str, "NAN-BOOTSTRAP-SUCCESS", 21) == 0) {
		event.type = WIFI_NAN_BOOTSTRAP_SUCCESS;
		format = "NAN-BOOTSTRAP-SUCCESS peer_nmi=%17s pbm=0x%x handle=%u "
			"requestor_instance_id=%u";
		parsed = sscanf(event_str, format, peer_nmi, &pbm, &handle,
				&requestor_instance_id);
		if (parsed != 4) {
			wpa_printf(MSG_ERROR, "Failed to parse NAN bootstrap "
				   "success: %s", event_str);
			return;
		}
	} else if (strncmp(event_str, "NAN-BOOTSTRAP-FAILURE", 21) == 0) {
		event.type = WIFI_NAN_BOOTSTRAP_FAILURE;
		format = "NAN-BOOTSTRAP-FAILURE peer_nmi=%17s pbm=0x%x reason=%u handle=%u "
			"requestor_instance_id=%u";
		parsed = sscanf(event_str, format, peer_nmi, &pbm, &reason, &handle,
				&requestor_instance_id);
		if (parsed != 5) {
			wpa_printf(MSG_ERROR, "Failed to parse NAN bootstrap "
				   "failure: %s", event_str);
			return;
		}
	} else {
		wpa_printf(MSG_ERROR, "Unsupported NAN bootstrap event: %s", event_str);
		return;
	}

	if (hwaddr_aton(peer_nmi, event.peer_nmi) < 0 || pbm > UINT16_MAX || handle == 0U ||
	    handle > UINT8_MAX ||
	    requestor_instance_id > UINT8_MAX || reason > UINT8_MAX) {
		wpa_printf(MSG_ERROR, "Invalid NAN bootstrap event fields: %s", event_str);
		return;
	}

	event.pbm = (uint16_t)pbm;
	event.handle = (uint8_t)handle;
	event.requestor_instance_id = (uint8_t)requestor_instance_id;
	event.reason = (uint8_t)reason;
	net_mgmt_event_notify_with_info(NET_EVENT_WIFI_NAN_BOOTSTRAP, iface, &event,
					 sizeof(event));
}
#endif /* CONFIG_WIFI_NM_WPA_SUPPLICANT_NAN */

#ifdef CONFIG_AP
static enum wifi_link_mode get_sta_link_mode(struct wpa_supplicant *wpa_s, struct sta_info *sta)
{
	if (sta->flags & WLAN_STA_EHT) {
		return WIFI_7;
	} else if ((sta->flags & WLAN_STA_HE) && is_6ghz_freq(wpa_s->ap_iface->freq)) {
		return WIFI_6E;
	} else if (sta->flags & WLAN_STA_HE) {
		return WIFI_6;
	} else if (sta->flags & WLAN_STA_VHT) {
		return WIFI_5;
	} else if (sta->flags & WLAN_STA_HT) {
		return WIFI_4;
	} else if (sta->flags & WLAN_STA_NONERP) {
		return WIFI_1;
	} else if (wpa_s->assoc_freq > 4000) {
		return WIFI_2;
	} else if (wpa_s->assoc_freq > 2000) {
		return WIFI_3;
	} else {
		return WIFI_LINK_MODE_UNKNOWN;
	}
}

static bool is_twt_capable(struct wpa_supplicant *wpa_s, struct sta_info *sta)
{
#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_11AX
	return hostapd_get_he_twt_responder(wpa_s->ap_iface->bss[0], IEEE80211_MODE_AP);
#else
	return false;
#endif
}

int supplicant_send_wifi_mgmt_ap_status(void *ctx,
					enum net_event_wifi_cmd event,
					enum wifi_ap_status ap_status)
{
	struct wpa_supplicant *wpa_s = ctx;
	char *ifname = wpa_s->ifname;
	int status = ap_status;

	return supplicant_send_wifi_mgmt_event(ifname,
					       event,
					       (void *)&status,
					       sizeof(int));
}

int supplicant_send_wifi_mgmt_ap_sta_event(void *ctx,
					   enum net_event_wifi_cmd event,
					   void *data)
{
	struct sta_info *sta = data;
	struct wpa_supplicant *ap_ctx = ctx;
	char *ifname;
	struct wifi_ap_sta_info sta_info = { 0 };

	if (!ap_ctx || !sta) {
		return -EINVAL;
	}

	ifname = ap_ctx->ifname;

	memcpy(sta_info.mac, sta->addr, sizeof(sta_info.mac));

	if (event == NET_EVENT_WIFI_CMD_AP_STA_CONNECTED) {
		sta_info.link_mode = get_sta_link_mode(ap_ctx, sta);
		sta_info.twt_capable = is_twt_capable(ap_ctx, sta);
	}

	return supplicant_send_wifi_mgmt_event(ifname,
					       event,
					       (void *)&sta_info,
					       sizeof(sta_info));
}
#endif /* CONFIG_AP */

int supplicant_send_wifi_mgmt_event(const char *ifname, enum net_event_wifi_cmd event,
				    void *supplicant_status, size_t len)
{
	union supplicant_event_data data;
	struct supplicant_int_event_data event_data;
	int idx;
	struct net_if *iface;

	idx = net_if_get_by_name(ifname);
	if (idx < 0) {
		wpa_printf(MSG_ERROR, "Could not find iface for %s (idx=%d)", ifname, idx);
		return -ENODEV;
	}
	iface = net_if_get_by_index(idx);
	if (!iface) {
		wpa_printf(MSG_ERROR, "Could not find iface for %s (idx=%d)", ifname, idx);
		return -ENODEV;
	}

	switch (event) {
	case NET_EVENT_WIFI_CMD_CONNECT_RESULT:
		supplicant_connect_result_sent(supplicant_status, len);
		/* The supplicant sends a bare status value from places that have no
		 * IEEE 802.11 code to report.
		 */
		if (len == sizeof(struct wifi_status)) {
			wifi_mgmt_raise_connect_result_status_event(
				iface,
				(struct wifi_status *)supplicant_status);
		} else {
			wifi_mgmt_raise_connect_result_event(
				iface,
				*(int *)supplicant_status);
		}
		break;
#if defined(CONFIG_WIFI_MGMT_PMKSA_EXPORT) && defined(CONFIG_WIFI_NM_WPA_SUPPLICANT_PMKSA_CACHE)
	case NET_EVENT_WIFI_CMD_PMKSA_CACHE_ADDED:
	case NET_EVENT_WIFI_CMD_PMKSA_CACHE_REMOVED: {
		struct wifi_pmksa_cache_event pmksa_event = {0};
		struct wpa_supplicant *wpa_s;
		struct wpa_ssid *ssid;
		int network_id;
		uint64_t mgmt_event = event == NET_EVENT_WIFI_CMD_PMKSA_CACHE_ADDED
					      ? NET_EVENT_WIFI_PMKSA_CACHE_ADDED
					      : NET_EVENT_WIFI_PMKSA_CACHE_REMOVED;

		if (supplicant_status == NULL ||
		    supplicant_pmksa_parse_event((const char *)supplicant_status, &pmksa_event,
						 &network_id) != 0) {
			break;
		}

		wpa_s = zephyr_get_handle_by_ifname(ifname);
		if (wpa_s != NULL && wpa_s->conf != NULL) {
			ssid = wpa_config_get_network(wpa_s->conf, network_id);
			if (ssid != NULL && ssid->ssid != NULL &&
			    ssid->ssid_len <= WIFI_SSID_MAX_LEN) {
				memcpy(pmksa_event.ssid, ssid->ssid, ssid->ssid_len);
				pmksa_event.ssid_length = ssid->ssid_len;
			}
		}

		/* The event has no AKM; GET applies per-entry export policy. */
		wifi_mgmt_raise_pmksa_cache_event(iface, mgmt_event, &pmksa_event);
	} break;
#endif
	case NET_EVENT_WIFI_CMD_DISCONNECT_RESULT:
		if (len == sizeof(struct wifi_status)) {
			wifi_mgmt_raise_disconnect_result_status_event(
				iface,
				(struct wifi_status *)supplicant_status);
		} else {
			wifi_mgmt_raise_disconnect_result_event(
				iface,
				*(int *)supplicant_status);
		}
		break;
#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_ROAMING
	case NET_EVENT_WIFI_CMD_SIGNAL_CHANGE:
		net_mgmt_event_notify_with_info(NET_EVENT_WIFI_SIGNAL_CHANGE,
						iface, NULL, 0);
		break;
	case NET_EVENT_WIFI_CMD_NEIGHBOR_REP_RECEIVED:
		wifi_mgmt_raise_neighbor_rep_recv_event(
			iface,
			(char *)supplicant_status, len);
		break;
	case NET_EVENT_WIFI_CMD_NEIGHBOR_REP_COMPLETE:
		net_mgmt_event_notify_with_info(NET_EVENT_WIFI_NEIGHBOR_REP_COMP,
						iface, NULL, 0);
		break;
#endif
#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_NAN
	case NET_EVENT_WIFI_CMD_NAN_DISCOVERY_RESULT:
		wifi_mgmt_raise_nan_discovery_result_event(iface,
			(const char *)supplicant_status);
		break;
	case NET_EVENT_WIFI_CMD_NAN_REPLIED:
		wifi_mgmt_raise_nan_replied_event(iface,
			(const char *)supplicant_status);
		break;
	case NET_EVENT_WIFI_CMD_NAN_PUBLISH_TERMINATED:
		wifi_mgmt_raise_nan_publish_terminated_event(iface,
			(const char *)supplicant_status);
		break;
	case NET_EVENT_WIFI_CMD_NAN_SUBSCRIBE_TERMINATED:
		wifi_mgmt_raise_nan_subscribe_terminated_event(iface,
			(const char *)supplicant_status);
		break;
	case NET_EVENT_WIFI_CMD_NAN_RECEIVE:
		wifi_mgmt_raise_nan_receive_event(iface,
			(const char *)supplicant_status);
		break;
	case NET_EVENT_WIFI_CMD_NAN_BOOTSTRAP:
		wifi_mgmt_raise_nan_bootstrap_event(iface, (const char *)supplicant_status, event);
		break;
#endif
#ifdef CONFIG_AP
	case NET_EVENT_WIFI_CMD_AP_ENABLE_RESULT:
		wifi_mgmt_raise_ap_enable_result_event(iface,
						       *(int *)supplicant_status);
		break;
	case NET_EVENT_WIFI_CMD_AP_DISABLE_RESULT:
		wifi_mgmt_raise_ap_disable_result_event(iface,
							*(int *)supplicant_status);
		break;
	case NET_EVENT_WIFI_CMD_AP_STA_CONNECTED:
		wifi_mgmt_raise_ap_sta_connected_event(iface,
				(struct wifi_ap_sta_info *)supplicant_status);
		break;
	case NET_EVENT_WIFI_CMD_AP_STA_DISCONNECTED:
		wifi_mgmt_raise_ap_sta_disconnected_event(iface,
				(struct wifi_ap_sta_info *)supplicant_status);
		break;
#endif /* CONFIG_AP */
	case NET_EVENT_WIFI_CMD_SUPPLICANT:
		event_data.data = &data;
		if (supplicant_process_status(&event_data, (char *)supplicant_status) > 0) {
#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_P2P
			/* Handle P2P events directly */
			if (event_data.event == SUPPLICANT_EVENT_P2P_DEVICE_FOUND) {
				wifi_mgmt_raise_p2p_device_found_event(iface,
						&data.p2p_device_found);
			} else {
#endif
				net_mgmt_event_notify_with_info(NET_EVENT_SUPPLICANT_INT_EVENT,
							iface, &event_data, sizeof(event_data));
#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_P2P
			}
#endif
		}
		break;
	default:
		wpa_printf(MSG_ERROR, "Unsupported event %d", event);
		return -EINVAL;
	}

	return 0;
}

int supplicant_generate_state_event(const char *ifname,
				    enum net_event_supplicant_cmd event,
				    int status)
{
	int idx;
	struct net_if *iface;

	idx = net_if_get_by_name(ifname);
	if (idx < 0) {
		wpa_printf(MSG_ERROR, "Could not find iface for %s (idx=%d)", ifname, idx);
		return -ENODEV;
	}
	iface = net_if_get_by_index(idx);
	if (!iface) {
		wpa_printf(MSG_ERROR, "Could not find iface for %s (idx=%d)", ifname, idx);
		return -ENODEV;
	}

	switch (event) {
	case NET_EVENT_SUPPLICANT_CMD_READY:
		net_mgmt_event_notify(NET_EVENT_SUPPLICANT_READY, iface);
		break;
	case NET_EVENT_SUPPLICANT_CMD_NOT_READY:
		net_mgmt_event_notify(NET_EVENT_SUPPLICANT_NOT_READY, iface);
		break;
	case NET_EVENT_SUPPLICANT_CMD_IFACE_ADDED:
		net_mgmt_event_notify(NET_EVENT_SUPPLICANT_IFACE_ADDED, iface);
		break;
	case NET_EVENT_SUPPLICANT_CMD_IFACE_REMOVING:
		net_mgmt_event_notify(NET_EVENT_SUPPLICANT_IFACE_REMOVING, iface);
		break;
	case NET_EVENT_SUPPLICANT_CMD_IFACE_REMOVED:
		net_mgmt_event_notify_with_info(NET_EVENT_SUPPLICANT_IFACE_REMOVED,
						iface, &status, sizeof(status));
		break;
	default:
		wpa_printf(MSG_ERROR, "Unsupported event %d", event);
		return -EINVAL;
	}

	return 0;
}

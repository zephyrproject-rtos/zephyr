/**
 * Copyright (c) 2023 Nordic Semiconductor ASA
 * Copyright 2024 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdarg.h>

#include <zephyr/logging/log.h>
#include <zephyr/kernel.h>
#include <zephyr/net/wifi_mgmt.h>
#include <zephyr/sys/util.h>

#include "includes.h"
#include "common.h"
#include "common/defs.h"
#include "common/ieee802_11_defs.h"
#include "common/ieee802_11_common.h"
#include "wpa_supplicant/config.h"
#include "wpa_supplicant_i.h"
#include "supp_pmksa.h"
#if defined(CONFIG_WIFI_NM_WPA_SUPPLICANT_PMKSA_CACHE) &&                                          \
	(defined(CONFIG_WIFI_MGMT_PMKSA_IMPORT) || defined(CONFIG_WIFI_MGMT_PMKSA_EXPORT))
#include "wpa.h"
#include "pmksa_cache.h"
#endif
#include "driver_i.h"

#include "supp_main.h"
#include "supp_api.h"
#include "wpa_cli_zephyr.h"
#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_CRYPTO_ENTERPRISE
#include "eap_peer/eap.h"
#endif
#include "supp_events.h"
#include "hostapd.h"
#include "hapd_api.h"
#include "wpa_supplicant/bss.h"

extern struct k_sem wpa_supplicant_ready_sem;
extern struct wpa_global *global;

/* save the last wifi connection parameters */
static struct wifi_connect_req_params last_wifi_conn_params;
static uint8_t last_wifi_conn_ssid[WIFI_SSID_MAX_LEN];

enum requested_ops {
	CONNECT = 0,
	DISCONNECT,
	WPS_PBC,
	WPS_PIN,
};

enum status_thread_state {
	STATUS_THREAD_STOPPED = 0,
	STATUS_THREAD_RUNNING,
};

#define OP_STATUS_POLLING_INTERVAL 1

#define CONNECTION_SUCCESS 0
#define CONNECTION_FAILURE 1
#define CONNECTION_TERMINATED 2

#define DISCONNECT_TIMEOUT_MS 5000

#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_CRYPTO_ENTERPRISE
static struct wifi_enterprise_creds_params enterprise_creds;
#endif

#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_P2P
#define P2P_CMD_BUF_SIZE 128
#define P2P_RESP_BUF_SIZE 64
#define P2P_PEER_INFO_SIZE 512
#define P2P_ADDR_SIZE 32
#define P2P_CMD_SIZE 64
#endif /* CONFIG_WIFI_NM_WPA_SUPPLICANT_P2P */

K_MUTEX_DEFINE(wpa_supplicant_mutex);

extern struct k_work_q *get_workq(void);

struct wpa_supp_api_ctrl {
	struct net_if *iface;
	enum requested_ops requested_op;
	/* Reported instead of a plain timeout, WIFI_STATUS_CONN_SUCCESS if none */
	enum wifi_conn_status deferred_conn_status;
	enum status_thread_state status_thread_state;
	int connection_timeout; /* in seconds */
	struct k_work_sync sync;
	bool terminate;
#if defined(CONFIG_WIFI_MGMT_PMKSA_IMPORT)
	bool pmksa_entries_supplied;
	enum wifi_pmksa_cache_usage pmksa_cache_usage;
#endif
};

static struct wpa_supp_api_ctrl wpas_api_ctrl;

#if defined(CONFIG_WIFI_MGMT_PMKSA_IMPORT) && defined(CONFIG_WIFI_NM_WPA_SUPPLICANT_PMKSA_CACHE)
static void supplicant_pmksa_connection_result_locked(struct wpa_supplicant *wpa_s,
						      enum wifi_conn_status status)
{
	struct rsn_pmksa_cache_entry *current = NULL;

	if (wpa_s != NULL && wpa_s->wpa != NULL) {
		current = pmksa_cache_get_current(wpa_s->wpa);
	}

	wpas_api_ctrl.pmksa_cache_usage = supplicant_pmksa_usage_result(
		wpas_api_ctrl.pmksa_entries_supplied, status == WIFI_STATUS_CONN_SUCCESS, current);

	if (status != WIFI_STATUS_CONN_SUCCESS && wpas_api_ctrl.pmksa_entries_supplied &&
	    wpa_s != NULL && wpa_s->current_ssid != NULL) {
		supplicant_pmksa_flush_external_locked(wpa_s, wpa_s->current_ssid);
	}
}

void supplicant_pmksa_connection_result(struct wpa_supplicant *wpa_s, enum wifi_conn_status status)
{
	k_mutex_lock(&wpa_supplicant_mutex, K_FOREVER);
	supplicant_pmksa_connection_result_locked(wpa_s, status);
	k_mutex_unlock(&wpa_supplicant_mutex);
}
#endif

static void supp_shell_connect_status(struct k_work *work);

static K_WORK_DELAYABLE_DEFINE(wpa_supp_status_work,
		supp_shell_connect_status);

#define wpa_cli_cmd_v(cmd, ...)                                                                    \
	({                                                                                         \
		bool status;                                                                       \
                                                                                                   \
		if (wpa_s->ctrl_conn == NULL) {                                                    \
			wpa_printf(MSG_ERROR,                                                      \
				   "Control interface not ready, dropping command: %s", cmd);      \
			status = false;                                                            \
		} else if (zephyr_wpa_cli_cmd_v(wpa_s->ctrl_conn, cmd, ##__VA_ARGS__) < 0) {       \
			wpa_printf(MSG_ERROR, "Failed to execute wpa_cli command: %s", cmd);       \
			status = false;                                                            \
		} else {                                                                           \
			status = true;                                                             \
		}                                                                                  \
                                                                                                   \
		status;                                                                            \
	})

static struct wpa_supplicant *get_wpa_s_handle(struct net_if *iface)
{
	char if_name[NET_IFNAMSIZ + 1];
	struct wpa_supplicant *wpa_s;
	int ret;

	if (!iface) {
		wpa_printf(MSG_ERROR, "Interface is NULL");
		return NULL;
	}

	ret = net_if_get_name(iface, if_name, sizeof(if_name));
	if (!ret) {
		wpa_printf(MSG_ERROR, "Cannot get interface name (%d)", ret);
		return NULL;
	}

	wpa_s = zephyr_get_handle_by_ifname(if_name);
	if (!wpa_s) {
		wpa_printf(MSG_ERROR, "Interface %s not found", if_name);
		return NULL;
	}

	return wpa_s;
}

#define WPA_SUPP_STATE_POLLING_MS 10
static int wait_for_disconnect_complete(struct net_if *iface)
{
	int ret = 0;
	int attempts = 0;
	struct wpa_supplicant *wpa_s = get_wpa_s_handle(iface);
	enum wpa_states state;
	unsigned int max_attempts = DISCONNECT_TIMEOUT_MS / WPA_SUPP_STATE_POLLING_MS;

	if (!wpa_s) {
		ret = -ENODEV;
		wpa_printf(MSG_ERROR, "Failed to get wpa_s handle");
		goto out;
	}

	while (true) {
		/* The interface can be removed while waiting, which frees wpa_s */
		k_mutex_lock(&wpa_supplicant_mutex, K_FOREVER);
		wpa_s = get_wpa_s_handle(iface);
		state = (wpa_s != NULL) ? wpa_s->wpa_state : WPA_INTERFACE_DISABLED;
		k_mutex_unlock(&wpa_supplicant_mutex);

		/* Removing the interface also ends the connection */
		if ((state == WPA_DISCONNECTED) || (state == WPA_INTERFACE_DISABLED)) {
			break;
		}
		if (attempts++ > max_attempts) {
			ret = -ETIMEDOUT;
			wpa_printf(MSG_WARNING, "Failed to disconnect from network");
			break;
		}

		k_sleep(K_MSEC(WPA_SUPP_STATE_POLLING_MS));
	}
out:
	return ret;
}

static void supp_shell_connect_status(struct k_work *work)
{
	static int seconds_counter;
	int status = CONNECTION_SUCCESS;
	struct wpa_supplicant *wpa_s;
	struct wpa_supp_api_ctrl *ctrl = &wpas_api_ctrl;

	k_mutex_lock(&wpa_supplicant_mutex, K_FOREVER);

	if (ctrl->status_thread_state == STATUS_THREAD_RUNNING &&  ctrl->terminate) {
		status = CONNECTION_TERMINATED;
		goto out;
	}

	wpa_s = get_wpa_s_handle(ctrl->iface);
	if (!wpa_s) {
		status = CONNECTION_FAILURE;
		goto out;
	}

	if (ctrl->requested_op == CONNECT && wpa_s->wpa_state != WPA_COMPLETED) {
		if (ctrl->connection_timeout > 0 &&
		    seconds_counter++ > ctrl->connection_timeout) {
			if (!wpa_cli_cmd_v("disconnect")) {
				goto out;
			}

#if defined(CONFIG_WIFI_MGMT_PMKSA_IMPORT) && defined(CONFIG_WIFI_NM_WPA_SUPPLICANT_PMKSA_CACHE)
			supplicant_pmksa_connection_result_locked(wpa_s, WIFI_STATUS_CONN_TIMEOUT);
#endif
			supplicant_send_wifi_mgmt_conn_status(wpa_s,
							      WIFI_STATUS_CONN_TIMEOUT);
			status = CONNECTION_FAILURE;
			goto out;
		}

		k_work_reschedule_for_queue(get_workq(), &wpa_supp_status_work,
					    K_SECONDS(OP_STATUS_POLLING_INTERVAL));
		ctrl->status_thread_state = STATUS_THREAD_RUNNING;
		k_mutex_unlock(&wpa_supplicant_mutex);
		return;
	}
out:
	seconds_counter = 0;
	ctrl->deferred_conn_status = WIFI_STATUS_CONN_SUCCESS;

	ctrl->status_thread_state = STATUS_THREAD_STOPPED;
	k_mutex_unlock(&wpa_supplicant_mutex);
}

/*
 * The helpers below run in the supplicant thread and must not take
 * wpa_supplicant_mutex: API calls hold it across synchronous wpa_cli requests
 * to that thread.
 */
static bool supp_connect_pending(struct wpa_supplicant *wpa_s)
{
	struct wpa_supp_api_ctrl *ctrl = &wpas_api_ctrl;

	return ctrl->requested_op == CONNECT && ctrl->iface != NULL &&
	       ctrl->iface == net_if_get_by_index(net_if_get_by_name(wpa_s->ifname)) &&
	       k_work_delayable_busy_get(&wpa_supp_status_work) != 0;
}

void supplicant_notify_ap_not_found(void *ctx)
{
	struct wpa_supplicant *wpa_s = ctx;
	struct wifi_status status = {
		.conn_status = WIFI_STATUS_CONN_AP_NOT_FOUND,
	};

	if (wpa_s == NULL || !supp_connect_pending(wpa_s)) {
		wpa_printf(MSG_DEBUG, "No connect request pending, AP not found not reported");
		return;
	}

	/* A timed connect keeps scanning, report only its final outcome */
	if (wpas_api_ctrl.connection_timeout > 0) {
		wpas_api_ctrl.deferred_conn_status = WIFI_STATUS_CONN_AP_NOT_FOUND;
		return;
	}

	/* A missed scan is not a rejection, so a reject code left by an earlier attempt in
	 * this connect must not replace it.
	 */
	supplicant_send_wifi_mgmt_event(wpa_s->ifname, NET_EVENT_WIFI_CMD_CONNECT_RESULT, &status,
					sizeof(status));
}

void supplicant_connect_result_sent(void *status, size_t len)
{
	struct wifi_status *result = status;

	if (wpas_api_ctrl.deferred_conn_status != WIFI_STATUS_CONN_SUCCESS &&
	    len == sizeof(*result) && result->conn_status == WIFI_STATUS_CONN_TIMEOUT) {
		result->conn_status = wpas_api_ctrl.deferred_conn_status;
	}

	wpas_api_ctrl.deferred_conn_status = WIFI_STATUS_CONN_SUCCESS;
}

static struct hostapd_hw_modes *get_mode_by_band(struct wpa_supplicant *wpa_s, uint8_t band)
{
	enum hostapd_hw_mode hw_mode;
	bool is_6ghz = (band == WIFI_FREQ_BAND_6_GHZ) ? true : false;

	if (band == WIFI_FREQ_BAND_2_4_GHZ) {
		hw_mode = HOSTAPD_MODE_IEEE80211G;
	} else if ((band == WIFI_FREQ_BAND_5_GHZ) ||
		   (band == WIFI_FREQ_BAND_6_GHZ)) {
		hw_mode = HOSTAPD_MODE_IEEE80211A;
	} else {
		return NULL;
	}

	return get_mode(wpa_s->hw.modes, wpa_s->hw.num_modes, hw_mode, is_6ghz);
}

static int wpa_supp_supported_channels(struct wpa_supplicant *wpa_s, uint8_t band, char **chan_list)
{
	struct hostapd_hw_modes *mode = NULL;
	int i;
	int offset, retval;
	int size;
	char *_chan_list;

	mode = get_mode_by_band(wpa_s, band);
	if (!mode) {
		wpa_printf(MSG_ERROR, "Unsupported or invalid band: %d", band);
		return -EINVAL;
	}

	size = ((mode->num_channels) * CHAN_NUM_LEN) + 1;
	_chan_list = os_malloc(size);
	if (!_chan_list) {
		wpa_printf(MSG_ERROR, "Mem alloc failed for channel list");
		return -ENOMEM;
	}

	retval = 0;
	offset = 0;
	for (i = 0; i < mode->num_channels; i++) {
		retval = snprintf(_chan_list + offset, CHAN_NUM_LEN, " %d",
				  mode->channels[i].freq);
		offset += retval;
	}
	*chan_list = _chan_list;

	return 0;
}

static int wpa_supp_band_chan_compat(struct wpa_supplicant *wpa_s, uint8_t band, uint8_t channel)
{
	struct hostapd_hw_modes *mode = NULL;
	int i;

	mode = get_mode_by_band(wpa_s, band);
	if (!mode) {
		wpa_printf(MSG_ERROR, "Unsupported or invalid band: %d", band);
		return -EINVAL;
	}

	for (i = 0; i < mode->num_channels; i++) {
		if (mode->channels[i].chan == channel) {
			return mode->channels[i].freq;
		}
	}

	wpa_printf(MSG_ERROR, "Channel %d not supported for band %d", channel, band);

	return -EINVAL;
}

static inline void wpa_supp_restart_status_work(void)
{
	/* Serializes users of the shared flush sync object. Callers may run
	 * concurrently (e.g. a STA disconnect and an AP disable), and must not
	 * hold wpa_supplicant_mutex as the status work takes it.
	 */
	static K_MUTEX_DEFINE(restart_lock);

	k_mutex_lock(&restart_lock, K_FOREVER);

	/* Terminate synchronously */
	wpas_api_ctrl.terminate = true;
	k_work_flush_delayable(&wpa_supp_status_work, &wpas_api_ctrl.sync);
	wpas_api_ctrl.terminate = false;

	/* Start afresh */
	k_work_reschedule_for_queue(get_workq(), &wpa_supp_status_work, K_MSEC(10));

	k_mutex_unlock(&restart_lock);
}

static inline int chan_to_freq(int chan)
{
	/* We use global channel list here and also use the widest
	 * op_class for 5GHz channels as there is no user input
	 * for these (yet).
	 */
	int freq = -1;
	int op_classes[] = {81, 82, 128};
	int op_classes_size = ARRAY_SIZE(op_classes);

	for (int i = 0; i < op_classes_size; i++) {
		freq = ieee80211_chan_to_freq(NULL, op_classes[i], chan);
		if (freq > 0) {
			break;
		}
	}

	if (freq <= 0) {
		wpa_printf(MSG_ERROR, "Invalid channel %d", chan);
		return -1;
	}

	return freq;
}

enum wifi_frequency_bands wpas_freq_to_zephyr_band(int freq)
{
	if (freq <= 0) {
		return WIFI_FREQ_BAND_UNKNOWN;
	}

	/* The supplicant lumps 6 GHz in with 5 GHz, so ask separately. */
	if (is_6ghz_freq(freq)) {
		return WIFI_FREQ_BAND_6_GHZ;
	}

	switch (wpas_freq_to_band(freq)) {
	case BAND_2_4_GHZ:
		return WIFI_FREQ_BAND_2_4_GHZ;
	case BAND_5_GHZ:
		return WIFI_FREQ_BAND_5_GHZ;
	default:
		return WIFI_FREQ_BAND_UNKNOWN;
	}
}

enum wifi_wpa3_enterprise_type wpas_key_mgmt_to_zephyr_wpa3_ent(int key_mgmt)
{
	switch (key_mgmt) {
	case WPA_KEY_MGMT_IEEE8021X_SUITE_B:
		return WIFI_WPA3_ENTERPRISE_SUITEB;
	case WPA_KEY_MGMT_IEEE8021X_SUITE_B_192:
		return WIFI_WPA3_ENTERPRISE_SUITEB_192;
	case WPA_KEY_MGMT_IEEE8021X_SHA256:
		return WIFI_WPA3_ENTERPRISE_ONLY;
	default:
		return WIFI_WPA3_ENTERPRISE_NA;
	}
}

enum wifi_security_type wpas_key_mgmt_to_zephyr(bool is_hapd, void *config, int key_mgmt,
						int proto, int pwe)
{
	switch (key_mgmt) {
#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_CRYPTO_ENTERPRISE
	case WPA_KEY_MGMT_IEEE8021X:
	case WPA_KEY_MGMT_IEEE8021X_SUITE_B:
	case WPA_KEY_MGMT_IEEE8021X_SUITE_B_192:
	case WPA_KEY_MGMT_IEEE8021X_SHA256:
		if (is_hapd) {
#ifdef CONFIG_WIFI_NM_HOSTAPD_CRYPTO_ENTERPRISE
			struct hostapd_bss_config *conf = (struct hostapd_bss_config *)config;

			switch (conf->eap_user->methods[0].method) {
			case WIFI_EAP_TYPE_PEAP:
				if (conf->eap_user->next && conf->eap_user->next->phase2) {
					switch (conf->eap_user->next->methods[0].method) {
					case WIFI_EAP_TYPE_MSCHAPV2:
						return WIFI_SECURITY_TYPE_EAP_PEAP_MSCHAPV2;
					case WIFI_EAP_TYPE_GTC:
						return WIFI_SECURITY_TYPE_EAP_PEAP_GTC;
					case WIFI_EAP_TYPE_TLS:
						return WIFI_SECURITY_TYPE_EAP_PEAP_TLS;
					}
				}
			case WIFI_EAP_TYPE_TTLS:
				if (conf->eap_user->next && conf->eap_user->next->phase2) {
					if (conf->eap_user->next->ttls_auth & 0x1E) {
						return WIFI_SECURITY_TYPE_EAP_TTLS_MSCHAPV2;
					}
				}
			}
#endif
		} else {
			struct wpa_ssid *ssid = (struct wpa_ssid *)config;

			switch (ssid->eap.eap_methods->method) {
			case WIFI_EAP_TYPE_TTLS:
				if (!os_memcmp(ssid->eap.phase2, "auth=MSCHAPV2",
							   os_strlen(ssid->eap.phase2))) {
					return WIFI_SECURITY_TYPE_EAP_TTLS_MSCHAPV2;
				}
			case WIFI_EAP_TYPE_PEAP:
				if (!os_memcmp(ssid->eap.phase2, "auth=MSCHAPV2",
							   os_strlen(ssid->eap.phase2))) {
					return WIFI_SECURITY_TYPE_EAP_PEAP_MSCHAPV2;
				} else if (!os_memcmp(ssid->eap.phase2, "auth=GTC",
							os_strlen(ssid->eap.phase2))) {
					return WIFI_SECURITY_TYPE_EAP_PEAP_GTC;
				} else if (!os_memcmp(ssid->eap.phase2, "auth=TLS",
							os_strlen(ssid->eap.phase2))) {
					return WIFI_SECURITY_TYPE_EAP_PEAP_TLS;
				}
			}
		}
		return WIFI_SECURITY_TYPE_EAP_TLS;
#endif
	case WPA_KEY_MGMT_NONE:
#ifdef CONFIG_WEP
		if (!is_hapd && config) {
			struct wpa_ssid *ssid = (struct wpa_ssid *)config;

			for (int i = 0; i < NUM_WEP_KEYS; i++) {
				if (ssid->wep_key_len[i] > 0) {
					if (ssid->auth_alg == WPA_AUTH_ALG_OPEN) {
						return WIFI_SECURITY_TYPE_WEP_OPEN;
					} else if (ssid->auth_alg == WPA_AUTH_ALG_SHARED) {
						return WIFI_SECURITY_TYPE_WEP_SHARED;
					}
					return WIFI_SECURITY_TYPE_WEP;
				}
			}
		}
#endif
		return WIFI_SECURITY_TYPE_NONE;
	case WPA_KEY_MGMT_OWE:
#if defined(CONFIG_WIFI_NM_WPA_SUPPLICANT_OWE)
		return WIFI_SECURITY_TYPE_OWE;
#endif
		return WIFI_SECURITY_TYPE_UNKNOWN;
	case WPA_KEY_MGMT_PSK:
		if (proto == WPA_PROTO_RSN) {
			return WIFI_SECURITY_TYPE_PSK;
		} else {
			return WIFI_SECURITY_TYPE_WPA_PSK;
		}
	case WPA_KEY_MGMT_PSK_SHA256:
		return WIFI_SECURITY_TYPE_PSK_SHA256;
	case WPA_KEY_MGMT_SAE:
		if (IS_ENABLED(CONFIG_WIFI_NM_WPA_SUPPLICANT_WPA3_COMMON)) {
			if (pwe == 1) {
				return WIFI_SECURITY_TYPE_SAE_H2E;
			} else if (pwe == 2) {
				return WIFI_SECURITY_TYPE_SAE_AUTO;
			} else {
				return WIFI_SECURITY_TYPE_SAE_HNP;
			}
		}
		return WIFI_SECURITY_TYPE_UNKNOWN;
	case WPA_KEY_MGMT_PSK_SHA256 | WPA_KEY_MGMT_PSK:
	case WPA_KEY_MGMT_PSK_SHA256 | WPA_KEY_MGMT_PSK | WPA_KEY_MGMT_FT_PSK:
	case WPA_KEY_MGMT_SAE | WPA_KEY_MGMT_PSK:
	case WPA_KEY_MGMT_SAE | WPA_KEY_MGMT_PSK_SHA256:
	case WPA_KEY_MGMT_SAE | WPA_KEY_MGMT_PSK_SHA256 | WPA_KEY_MGMT_PSK:
		return WIFI_SECURITY_TYPE_WPA_AUTO_PERSONAL;
	case WPA_KEY_MGMT_PSK | WPA_KEY_MGMT_FT_PSK:
	case WPA_KEY_MGMT_FT_PSK:
		return WIFI_SECURITY_TYPE_FT_PSK;
	case WPA_KEY_MGMT_FT_SAE:
		if (IS_ENABLED(CONFIG_WIFI_NM_WPA_SUPPLICANT_WPA3_COMMON)) {
			return WIFI_SECURITY_TYPE_FT_SAE;
		}
		return WIFI_SECURITY_TYPE_UNKNOWN;
	case WPA_KEY_MGMT_FT_IEEE8021X:
		return WIFI_SECURITY_TYPE_FT_EAP;
	case WPA_KEY_MGMT_DPP:
		return WIFI_SECURITY_TYPE_DPP;
	case WPA_KEY_MGMT_FT_IEEE8021X_SHA384:
		return WIFI_SECURITY_TYPE_FT_EAP_SHA384;
	case WPA_KEY_MGMT_SAE_EXT_KEY:
		if (IS_ENABLED(CONFIG_WIFI_NM_WPA_SUPPLICANT_WPA3_COMMON)) {
			return WIFI_SECURITY_TYPE_SAE_EXT_KEY;
		}
		return WIFI_SECURITY_TYPE_UNKNOWN;
	case WPA_KEY_MGMT_DPP | WPA_KEY_MGMT_PSK:
		return WIFI_SECURITY_TYPE_DPP;
	default:
		return WIFI_SECURITY_TYPE_UNKNOWN;
	}
}

#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_CRYPTO_ENTERPRISE
static int wpas_config_process_blob(struct wpa_config *config, char *name, uint8_t *data,
				uint32_t data_len)
{
	struct wpa_config_blob *blob;

	if (!data || !data_len) {
		return -1;
	}

	blob = os_zalloc(sizeof(*blob));
	if (blob == NULL) {
		return -1;
	}

	blob->data = os_zalloc(data_len);
	if (blob->data == NULL) {
		os_free(blob);
		return -1;
	}

	blob->name = os_strdup(name);

	if (blob->name == NULL) {
		wpa_config_free_blob(blob);
		return -1;
	}

	os_memcpy(blob->data, data, data_len);
	blob->len = data_len;

	wpa_config_set_blob(config, blob);

	return 0;
}
#endif

#if defined CONFIG_WIFI_NM_WPA_SUPPLICANT_CRYPTO_ENTERPRISE || \
	defined CONFIG_WIFI_NM_HOSTAPD_CRYPTO_ENTERPRISE
static void supplicant_clear_enterprise_creds(void)
{
	bin_clear_free(enterprise_creds.ca_cert, enterprise_creds.ca_cert_len);
	bin_clear_free(enterprise_creds.client_cert, enterprise_creds.client_cert_len);
	bin_clear_free(enterprise_creds.client_key, enterprise_creds.client_key_len);
	bin_clear_free(enterprise_creds.ca_cert2, enterprise_creds.ca_cert2_len);
	bin_clear_free(enterprise_creds.client_cert2, enterprise_creds.client_cert2_len);
	bin_clear_free(enterprise_creds.client_key2, enterprise_creds.client_key2_len);
	os_memset(&enterprise_creds, 0, sizeof(enterprise_creds));
}

static int supplicant_copy_enterprise_cred(uint8_t **dst, uint32_t *dst_len, const uint8_t *src,
					   uint32_t src_len)
{
	if (src == NULL || src_len == 0) {
		return 0;
	}

	*dst = os_memdup(src, src_len);
	if (*dst == NULL) {
		return -ENOMEM;
	}

	*dst_len = src_len;

	return 0;
}

int supplicant_add_enterprise_creds(const struct device *dev __unused,
				    struct net_if *iface __unused,
				    struct wifi_enterprise_creds_params *creds)
{
	int ret = 0;

	if (!creds) {
		ret = -1;
		wpa_printf(MSG_ERROR, "enterprise creds is NULL");
		goto out;
	}

	k_mutex_lock(&wpa_supplicant_mutex, K_FOREVER);

	supplicant_clear_enterprise_creds();

	ret = supplicant_copy_enterprise_cred(&enterprise_creds.ca_cert,
					      &enterprise_creds.ca_cert_len, creds->ca_cert,
					      creds->ca_cert_len);
	if (ret == 0) {
		ret = supplicant_copy_enterprise_cred(&enterprise_creds.client_cert,
						      &enterprise_creds.client_cert_len,
						      creds->client_cert, creds->client_cert_len);
	}
	if (ret == 0) {
		ret = supplicant_copy_enterprise_cred(&enterprise_creds.client_key,
						      &enterprise_creds.client_key_len,
						      creds->client_key, creds->client_key_len);
	}
	if (ret == 0) {
		ret = supplicant_copy_enterprise_cred(&enterprise_creds.ca_cert2,
						      &enterprise_creds.ca_cert2_len,
						      creds->ca_cert2, creds->ca_cert2_len);
	}
	if (ret == 0) {
		ret = supplicant_copy_enterprise_cred(&enterprise_creds.client_cert2,
						      &enterprise_creds.client_cert2_len,
						      creds->client_cert2, creds->client_cert2_len);
	}
	if (ret == 0) {
		ret = supplicant_copy_enterprise_cred(&enterprise_creds.client_key2,
						      &enterprise_creds.client_key2_len,
						      creds->client_key2, creds->client_key2_len);
	}

	if (ret != 0) {
		wpa_printf(MSG_ERROR, "failed to copy enterprise creds");
		supplicant_clear_enterprise_creds();
	}

	k_mutex_unlock(&wpa_supplicant_mutex);

out:
	return ret;
}

static const struct wifi_cipher_desc ciphers[] = {
	{WPA_CAPA_ENC_GCMP_256, "GCMP-256"},
	{WPA_CAPA_ENC_CCMP, "CCMP"},
	{WPA_CAPA_ENC_GCMP, "GCMP"},
};

static const struct wifi_cipher_desc ciphers_group_mgmt[] = {
	{WPA_CAPA_ENC_BIP, "AES-128-CMAC"},
	{WPA_CAPA_ENC_BIP_GMAC_128, "BIP-GMAC-128"},
	{WPA_CAPA_ENC_BIP_GMAC_256, "BIP-GMAC-256"},
};

static struct wifi_eap_config eap_config[] = {
	{WIFI_SECURITY_TYPE_EAP_TLS, WIFI_EAP_TYPE_TLS, WIFI_EAP_TYPE_NONE, "TLS", NULL},
	{WIFI_SECURITY_TYPE_EAP_PEAP_MSCHAPV2, WIFI_EAP_TYPE_PEAP, WIFI_EAP_TYPE_MSCHAPV2, "PEAP",
	 "auth=MSCHAPV2"},
	{WIFI_SECURITY_TYPE_EAP_PEAP_GTC, WIFI_EAP_TYPE_PEAP, WIFI_EAP_TYPE_GTC, "PEAP",
	 "auth=GTC"},
	{WIFI_SECURITY_TYPE_EAP_TTLS_MSCHAPV2, WIFI_EAP_TYPE_TTLS, WIFI_EAP_TYPE_NONE, "TTLS",
	 "auth=MSCHAPV2"},
	{WIFI_SECURITY_TYPE_EAP_PEAP_TLS, WIFI_EAP_TYPE_PEAP, WIFI_EAP_TYPE_TLS, "PEAP",
	 "auth=TLS tls_disable_tlsv1_3=1"},
};

int process_cipher_config(struct wifi_connect_req_params *params,
			  struct wifi_eap_cipher_config *cipher_config)
{
	unsigned int cipher_capa;
	unsigned int gropu_mgmt_cipher_capa;
	unsigned int index;

	if (params->wpa3_ent_mode == WIFI_WPA3_ENTERPRISE_SUITEB) {
		cipher_capa = WPA_CAPA_ENC_GCMP;
		gropu_mgmt_cipher_capa = WPA_CAPA_ENC_BIP_GMAC_128;
		cipher_config->key_mgmt = "WPA-EAP-SUITE-B";
		cipher_config->openssl_ciphers = "SUITEB128";
		cipher_config->tls_flags = "[SUITEB]";
	} else if (params->wpa3_ent_mode == WIFI_WPA3_ENTERPRISE_SUITEB_192) {
		cipher_capa = WPA_CAPA_ENC_GCMP_256;
		gropu_mgmt_cipher_capa = WPA_CAPA_ENC_BIP_GMAC_256;
		if (params->ft_used) {
			cipher_config->key_mgmt = "WPA-EAP-SUITE-B-192 FT-EAP-SHA384";
		} else {
			cipher_config->key_mgmt = "WPA-EAP-SUITE-B-192";
		}
		cipher_config->openssl_ciphers = "SUITEB192";
		cipher_config->tls_flags = "[SUITEB]";
	} else if (params->wpa3_ent_mode == WIFI_WPA3_ENTERPRISE_ONLY) {
		cipher_capa = WPA_CAPA_ENC_CCMP;
		gropu_mgmt_cipher_capa = WPA_CAPA_ENC_BIP;
		cipher_config->key_mgmt = "WPA-EAP-SHA256";
	} else {
		cipher_capa = WPA_CAPA_ENC_CCMP;
		gropu_mgmt_cipher_capa = WPA_CAPA_ENC_BIP;
		if (params->ft_used) {
			cipher_config->key_mgmt = "WPA-EAP FT-EAP";
		} else {
			cipher_config->key_mgmt = "WPA-EAP";
		}
	}

	for (index = 0; index < ARRAY_SIZE(ciphers); index++) {
		if (cipher_capa == ciphers[index].capa) {
			cipher_config->group_cipher = ciphers[index].name;
			cipher_config->pairwise_cipher = ciphers[index].name;
			break;
		}
	}

	if (index == ARRAY_SIZE(ciphers)) {
		wpa_printf(MSG_ERROR, "Get ciphers error");
		goto out;
	}

	for (index = 0; index < ARRAY_SIZE(ciphers_group_mgmt); index++) {
		if (gropu_mgmt_cipher_capa == ciphers_group_mgmt[index].capa) {
			cipher_config->group_mgmt_cipher = ciphers_group_mgmt[index].name;
			break;
		}
	}

	if (index == ARRAY_SIZE(ciphers_group_mgmt)) {
		wpa_printf(MSG_ERROR, "Get group mgmt ciphers error");
		goto out;
	}

	return 0;
out:
	return -EINVAL;
}

int is_eap_valid_security(int security)
{
	return (security == WIFI_SECURITY_TYPE_EAP_TLS ||
		    security == WIFI_SECURITY_TYPE_EAP_PEAP_MSCHAPV2 ||
		    security == WIFI_SECURITY_TYPE_EAP_PEAP_GTC ||
		    security == WIFI_SECURITY_TYPE_EAP_TTLS_MSCHAPV2 ||
		    security == WIFI_SECURITY_TYPE_EAP_PEAP_TLS);
}
#endif

#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_CRYPTO_ENTERPRISE
static void wpas_remove_certs(struct wpa_supplicant *wpa_s)
{
	wpa_config_remove_blob(wpa_s->conf, "ca_cert");
	wpa_config_remove_blob(wpa_s->conf, "client_cert");
	wpa_config_remove_blob(wpa_s->conf, "private_key");
	wpa_config_remove_blob(wpa_s->conf, "ca_cert2");
	wpa_config_remove_blob(wpa_s->conf, "client_cert2");
	wpa_config_remove_blob(wpa_s->conf, "private_key2");
}
#endif

static void pbkdf2_string_format(const uint8_t *psk, char output[WIFI_PSK_MAX_LEN + 1])
{
	uint8_t rem_len = WIFI_PSK_MAX_LEN + 1;

	/* Chunk the formatting into 4 byte groups to reduce overhead */
	for (int i = 0; i < WIFI_PSK_PBKDF2_KEY_LEN; i += 4) {
		snprintf(output + (2 * i), rem_len, "%02x%02x%02x%02x", psk[i + 0], psk[i + 1],
			 psk[i + 2], psk[i + 3]);
		rem_len -= 8;
	}
}

static int psk_validate(struct wifi_connect_req_params *params,
			uint8_t output[WIFI_PSK_MAX_LEN + 1])
{
	if (params->psk == NULL ||
	    params->security == WIFI_SECURITY_TYPE_WEP ||
	    params->security == WIFI_SECURITY_TYPE_WEP_OPEN ||
	    params->security == WIFI_SECURITY_TYPE_WEP_SHARED) {
		/* No PSK or length validation not required */
		return 0;
	}

	if (params->psk_is_pbkdf2) {
		if ((params->security != WIFI_SECURITY_TYPE_PSK) &&
		    (params->security != WIFI_SECURITY_TYPE_PSK_SHA256) &&
		    (params->security != WIFI_SECURITY_TYPE_WPA_PSK) &&
		    (params->security != WIFI_SECURITY_TYPE_WPA_AUTO_PERSONAL)) {
			wpa_printf(MSG_ERROR,
				   "PBKDF2 not supported for mode %d", params->security);
			return -EINVAL;
		}
		if (params->psk_length != WIFI_PSK_PBKDF2_KEY_LEN) {
			wpa_printf(MSG_ERROR,
				   "PBKDF2 key must be %d bytes",
				   WIFI_PSK_PBKDF2_KEY_LEN);
			return -EINVAL;
		}
		/* Convert byte array to hex string */
		pbkdf2_string_format(params->psk, output);
	} else {
		if ((params->psk_length < WIFI_PSK_MIN_LEN) ||
			(params->psk_length > WIFI_PSK_MAX_LEN)) {
			wpa_printf(MSG_ERROR,
					"Passphrase should be in range (%d-%d) characters",
					WIFI_PSK_MIN_LEN, WIFI_PSK_MAX_LEN);
			return -EINVAL;
		}
		strncpy(output, params->psk, WIFI_PSK_MAX_LEN);
		output[params->psk_length] = '\0';
	}
	return 0;
}

/* Tell if ft_used adds an FT key management type to the network. The other
 * security types and WPA3-Enterprise modes ignore it.
 */
static bool ft_key_mgmt_requested(const struct wifi_connect_req_params *params)
{
	if (!params->ft_used) {
		return false;
	}

	switch (params->security) {
	case WIFI_SECURITY_TYPE_PSK:
	case WIFI_SECURITY_TYPE_WPA_PSK:
	case WIFI_SECURITY_TYPE_SAE_HNP:
	case WIFI_SECURITY_TYPE_SAE_H2E:
	case WIFI_SECURITY_TYPE_SAE_AUTO:
	case WIFI_SECURITY_TYPE_SAE_EXT_KEY:
		return true;
	case WIFI_SECURITY_TYPE_EAP_TLS:
	case WIFI_SECURITY_TYPE_EAP_PEAP_MSCHAPV2:
	case WIFI_SECURITY_TYPE_EAP_PEAP_GTC:
	case WIFI_SECURITY_TYPE_EAP_TTLS_MSCHAPV2:
	case WIFI_SECURITY_TYPE_EAP_PEAP_TLS:
		return params->wpa3_ent_mode != WIFI_WPA3_ENTERPRISE_SUITEB &&
		       params->wpa3_ent_mode != WIFI_WPA3_ENTERPRISE_ONLY;
	default:
		return false;
	}
}

static int wpas_add_and_config_network(struct wpa_supplicant *wpa_s,
				       struct wifi_connect_req_params *params,
				       bool mode_ap)
{
	struct add_network_resp resp = {0};
	char *chan_list = NULL;
	struct net_eth_addr mac = {0};
	int ret = 0;
	char ssid_hex[WIFI_SSID_MAX_LEN * 2 + 1];
#if defined(CONFIG_WIFI_MGMT_PMKSA_IMPORT) && defined(CONFIG_WIFI_NM_WPA_SUPPLICANT_PMKSA_CACHE)
	struct wpa_ssid *ssid = NULL;
	bool pmksa_imported = false;
#endif
	uint8_t psk_null_terminated[WIFI_PSK_MAX_LEN + 1];
	uint8_t sae_null_terminated[WIFI_SAE_PSWD_MAX_LEN + 1];
#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_CRYPTO_ENTERPRISE
	struct wifi_eap_cipher_config cipher_config = {NULL,   "DEFAULT:!EXP:!LOW", "CCMP",
						       "CCMP", "AES-128-CMAC",      NULL};
	char *method = NULL;
	char phase1[128] = {0};
	char *phase2 = NULL;
	unsigned int index;

	wpas_remove_certs(wpa_s);
#endif

	/* Enforce NULL terminated PSK in all code paths */
	psk_null_terminated[0] = '\0';

	if (wpa_s->ctrl_conn == NULL) {
		wpa_printf(MSG_ERROR, "Control interface not ready");
		ret = -EAGAIN;
		goto out;
	}

	/* Without CONFIG_IEEE80211R wpa_supplicant is built without fast BSS
	 * transition. It rejects the FT-PSK and FT-EAP key management types,
	 * and for the FT-SAE types it accepts it has no FT key derivation.
	 */
	if (ft_key_mgmt_requested(params) && !IS_ENABLED(CONFIG_IEEE80211R)) {
		wpa_printf(MSG_ERROR, "FT requested but CONFIG_IEEE80211R is not enabled");
		ret = -ENOTSUP;
		goto out;
	}

	if (!wpa_cli_cmd_v("remove_network all")) {
		ret = -EINVAL;
		goto out;
	}

	ret = z_wpa_ctrl_add_network(wpa_s->ctrl_conn, &resp);
	if (ret) {
		wpa_printf(MSG_ERROR, "Failed to add network");
		goto out;
	}

	wpa_printf(MSG_DEBUG, "NET added: %d", resp.network_id);

	/* A failure from here on removes the network again. A wpa_cli
	 * command that fails or that wpa_supplicant rejects returns -EIO.
	 */
	ret = -EIO;

	if (mode_ap) {
		if (!wpa_cli_cmd_v("set_network %d mode 2", resp.network_id)) {
			goto rem_net;
		}
	}

	if (params->ssid_length > WIFI_SSID_MAX_LEN) {
		wpa_printf(MSG_ERROR, "SSID too long (max %d characters)", WIFI_SSID_MAX_LEN);
		ret = -EINVAL;
		goto rem_net;
	}

	/* Pass the SSID as hex: the wpa_cli argument splitter does not honour
	 * quotes, so runs of whitespace inside a quoted SSID would collapse.
	 */
	if (bin2hex(params->ssid, params->ssid_length, ssid_hex, sizeof(ssid_hex)) == 0U) {
		ret = -EINVAL;
		goto rem_net;
	}

	if (!wpa_cli_cmd_v("set_network %d ssid %s", resp.network_id, ssid_hex)) {
		goto rem_net;
	}

	if (!wpa_cli_cmd_v("set_network %d scan_ssid 1", resp.network_id)) {
		goto rem_net;
	}

	if (!wpa_cli_cmd_v("set_network %d key_mgmt NONE", resp.network_id)) {
		goto rem_net;
	}

	if (!wpa_cli_cmd_v("set_network %d ieee80211w 0", resp.network_id)) {
		goto rem_net;
	}

	if (params->band != WIFI_FREQ_BAND_UNKNOWN) {
		int err = wpa_supp_supported_channels(wpa_s, params->band, &chan_list);

		if (err < 0) {
			ret = err;
			goto rem_net;
		}

		if (chan_list) {
			if (!wpa_cli_cmd_v("set_network %d scan_freq%s", resp.network_id,
					   chan_list)) {
				os_free(chan_list);
				goto rem_net;
			}

			os_free(chan_list);
		}
	}

	if (params->security == WIFI_SECURITY_TYPE_OWE &&
	    !IS_ENABLED(CONFIG_WIFI_NM_WPA_SUPPLICANT_OWE)) {
		wpa_printf(MSG_ERROR,
			   "OWE requested but CONFIG_WIFI_NM_WPA_SUPPLICANT_OWE is not enabled");
		ret = -ENOTSUP;
		goto rem_net;
	}

	if (params->security != WIFI_SECURITY_TYPE_NONE) {
		/* PSK validation */
		if (psk_validate(params, psk_null_terminated) < 0) {
			ret = -EINVAL;
			goto rem_net;
		}

		/* SAP - only open, WPA2-PSK and WPA3-SAE are supported for now */
		if (mode_ap && params->security != WIFI_SECURITY_TYPE_PSK &&
		    params->security != WIFI_SECURITY_TYPE_SAE &&
		    params->security != WIFI_SECURITY_TYPE_SAE_H2E &&
		    params->security != WIFI_SECURITY_TYPE_SAE_AUTO) {
			ret = -EINVAL;
			wpa_printf(MSG_ERROR, "Unsupported security type: %d",
				params->security);
			goto rem_net;
		}

		/* Except for WPA-PSK and WEP, rest all are under WPA2 */
		if (params->security != WIFI_SECURITY_TYPE_WPA_PSK &&
		    params->security != WIFI_SECURITY_TYPE_WEP &&
		    params->security != WIFI_SECURITY_TYPE_WEP_OPEN &&
		    params->security != WIFI_SECURITY_TYPE_WEP_SHARED) {
			if (!wpa_cli_cmd_v("set_network %d proto RSN",
					   resp.network_id)) {
				goto rem_net;
			}
		}

		/* Pre-computed key has no quotes */
		const char *psk_format = params->psk_is_pbkdf2 ?
			"set_network %d psk %s" :
			"set_network %d psk \"%s\"";

		if (IS_ENABLED(CONFIG_WIFI_NM_WPA_SUPPLICANT_WPA3_COMMON) &&
		    (params->security == WIFI_SECURITY_TYPE_SAE_HNP ||
		     params->security == WIFI_SECURITY_TYPE_SAE_H2E ||
		     params->security == WIFI_SECURITY_TYPE_SAE_AUTO ||
		     params->security == WIFI_SECURITY_TYPE_SAE_EXT_KEY)) {
			if (params->sae_password) {
				if ((params->sae_password_length < WIFI_PSK_MIN_LEN) ||
				    (params->sae_password_length > WIFI_SAE_PSWD_MAX_LEN)) {
					wpa_printf(MSG_ERROR,
						"Passphrase should be in range (%d-%d) characters",
						WIFI_PSK_MIN_LEN, WIFI_SAE_PSWD_MAX_LEN);
					ret = -EINVAL;
					goto rem_net;
				}
				strncpy(sae_null_terminated, params->sae_password,
					WIFI_SAE_PSWD_MAX_LEN);
				sae_null_terminated[params->sae_password_length] = '\0';
				if (!wpa_cli_cmd_v("set_network %d sae_password \"%s\"",
						   resp.network_id, sae_null_terminated)) {
					goto rem_net;
				}
			} else {
				if (!wpa_cli_cmd_v("set_network %d sae_password \"%s\"",
						   resp.network_id, psk_null_terminated)) {
					goto rem_net;
				}
			}

			if (!wpa_cli_cmd_v("set sae_pwe %d",
				(params->security == WIFI_SECURITY_TYPE_SAE_H2E)
				   ? 1
				   : ((params->security == WIFI_SECURITY_TYPE_SAE_HNP)
					   ? 0
					   : 2))) {
				goto rem_net;
			}

			if (params->security != WIFI_SECURITY_TYPE_SAE_EXT_KEY) {
				if (!wpa_cli_cmd_v("set_network %d key_mgmt SAE%s", resp.network_id,
						   params->ft_used ? " FT-SAE" : "")) {
					goto rem_net;
				}
			} else {
				if (!wpa_cli_cmd_v("set_network %d key_mgmt SAE-EXT-KEY%s",
						   resp.network_id,
						   params->ft_used ? " FT-SAE-EXT-KEY" : "")) {
					goto rem_net;
				}
			}

			if (!wpa_cli_cmd_v("set_network %d group CCMP", resp.network_id)) {
				goto rem_net;
			}

			if (!wpa_cli_cmd_v("set_network %d pairwise CCMP", resp.network_id)) {
				goto rem_net;
			}

			/*
			 * WPA3-SAE mandates management-frame protection; honor
			 * the requested MFP level (callers must request at least
			 * WIFI_MFP_OPTIONAL for SAE).
			 */
			if (!wpa_cli_cmd_v("set_network %d ieee80211w %d",
					   resp.network_id, params->mfp)) {
				goto rem_net;
			}
		}
#if defined(CONFIG_WIFI_NM_WPA_SUPPLICANT_OWE)
		else if (params->security == WIFI_SECURITY_TYPE_OWE) {
			if (!wpa_cli_cmd_v("set_network %d key_mgmt OWE", resp.network_id)) {
				goto rem_net;
			}

			if (!wpa_cli_cmd_v("set_network %d ieee80211w 2", resp.network_id)) {
				goto rem_net;
			}

			if (!wpa_cli_cmd_v("set_network %d proto RSN", resp.network_id)) {
				goto rem_net;
			}

			if (!wpa_cli_cmd_v("set_network %d pairwise CCMP", resp.network_id)) {
				goto rem_net;
			}

			if (!wpa_cli_cmd_v("set_network %d group CCMP", resp.network_id)) {
				goto rem_net;
			}
		}
#endif
		else if (params->security == WIFI_SECURITY_TYPE_PSK_SHA256) {
			if (!wpa_cli_cmd_v(psk_format, resp.network_id, psk_null_terminated)) {
				goto rem_net;
			}

			if (!wpa_cli_cmd_v("set_network %d key_mgmt WPA-PSK-SHA256",
					   resp.network_id)) {
				goto rem_net;
			}

			if (!wpa_cli_cmd_v("set_network %d group CCMP", resp.network_id)) {
				goto rem_net;
			}

			if (!wpa_cli_cmd_v("set_network %d pairwise CCMP", resp.network_id)) {
				goto rem_net;
			}
		} else if (params->security == WIFI_SECURITY_TYPE_PSK ||
			   params->security == WIFI_SECURITY_TYPE_WPA_PSK) {
			if (!wpa_cli_cmd_v(psk_format, resp.network_id, psk_null_terminated)) {
				goto rem_net;
			}

			if (!wpa_cli_cmd_v("set_network %d key_mgmt WPA-PSK%s",
					   resp.network_id, params->ft_used ? " FT-PSK" : "")) {
				goto rem_net;
			}

			if (params->security == WIFI_SECURITY_TYPE_WPA_PSK) {
				if (!wpa_cli_cmd_v("set_network %d proto WPA",
						   resp.network_id)) {
					goto rem_net;
				}
			}

			if (!wpa_cli_cmd_v("set_network %d group TKIP CCMP", resp.network_id)) {
				goto rem_net;
			}

			if (!wpa_cli_cmd_v("set_network %d pairwise TKIP CCMP", resp.network_id)) {
				goto rem_net;
			}
		} else if (params->security == WIFI_SECURITY_TYPE_WPA_AUTO_PERSONAL) {
			if (!wpa_cli_cmd_v(psk_format, resp.network_id, psk_null_terminated)) {
				goto rem_net;
			}

			if (IS_ENABLED(CONFIG_WIFI_NM_WPA_SUPPLICANT_WPA3_COMMON)) {
				if (params->sae_password) {
					if ((params->sae_password_length < WIFI_PSK_MIN_LEN) ||
					    (params->sae_password_length > WIFI_SAE_PSWD_MAX_LEN)) {
						wpa_printf(MSG_ERROR,
							"Passphrase should be in range (%d-%d) characters",
							WIFI_PSK_MIN_LEN, WIFI_SAE_PSWD_MAX_LEN);
						ret = -EINVAL;
						goto rem_net;
					}
					strncpy(sae_null_terminated, params->sae_password,
						WIFI_SAE_PSWD_MAX_LEN);
					sae_null_terminated[params->sae_password_length] = '\0';
					if (!wpa_cli_cmd_v("set_network %d sae_password \"%s\"",
							   resp.network_id, sae_null_terminated)) {
						goto rem_net;
					}
				} else {
					if (!wpa_cli_cmd_v("set_network %d sae_password \"%s\"",
							   resp.network_id, psk_null_terminated)) {
						goto rem_net;
					}
				}

				if (!wpa_cli_cmd_v("set sae_pwe 2")) {
					goto rem_net;
				}

				if (!wpa_cli_cmd_v(
					"set_network %d key_mgmt WPA-PSK WPA-PSK-SHA256 SAE",
					resp.network_id)) {
					goto rem_net;
				}
			} else {
				if (!wpa_cli_cmd_v("set_network %d key_mgmt WPA-PSK WPA-PSK-SHA256",
						   resp.network_id)) {
					goto rem_net;
				}
			}

			if (!wpa_cli_cmd_v("set_network %d proto WPA RSN", resp.network_id)) {
				goto rem_net;
			}

			if (!wpa_cli_cmd_v("set_network %d group TKIP CCMP", resp.network_id)) {
				goto rem_net;
			}

			if (!wpa_cli_cmd_v("set_network %d pairwise TKIP CCMP", resp.network_id)) {
				goto rem_net;
			}
#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_CRYPTO_ENTERPRISE
		} else if (is_eap_valid_security(params->security)) {
			if (process_cipher_config(params, &cipher_config)) {
				ret = -EINVAL;
				goto rem_net;
			}

			for (index = 0; index < ARRAY_SIZE(eap_config); index++) {
				if (params->security == eap_config[index].type) {
					method = eap_config[index].method;
					phase2 = eap_config[index].phase2;
					break;
				}
			}

			if (index == ARRAY_SIZE(eap_config)) {
				wpa_printf(MSG_ERROR, "Get eap method error with security type: %d",
					   params->security);
				ret = -EINVAL;
				goto rem_net;
			}

			if (params->wpa3_ent_mode == WIFI_WPA3_ENTERPRISE_SUITEB_192) {
				if (params->TLS_cipher == WIFI_EAP_TLS_ECC_P384) {
					snprintf(phase1, sizeof(phase1), "tls_disable_tlsv1_3=1");
					if (!wpa_cli_cmd_v("set_network %d phase1 \"%s\"",
							resp.network_id, &phase1[0])) {
						goto rem_net;
					}

					if (!wpa_cli_cmd_v("set_network %d openssl_ciphers \"%s\"",
							resp.network_id,
							cipher_config.openssl_ciphers)) {
						goto rem_net;
					}
				} else if (params->TLS_cipher == WIFI_EAP_TLS_RSA_3K) {
					snprintf(phase1, sizeof(phase1), "tls_suiteb=1 "
						 "tls_disable_tlsv1_3=1");
					if (!wpa_cli_cmd_v("set_network %d phase1 \"%s\"",
							resp.network_id, &phase1[0])) {
						goto rem_net;
					}
				}
			}

			if (!wpa_cli_cmd_v("set_network %d key_mgmt %s", resp.network_id,
					   cipher_config.key_mgmt)) {
				goto rem_net;
			}

			if (!wpa_cli_cmd_v("set openssl_ciphers \"%s\"",
					   cipher_config.openssl_ciphers)) {
				goto rem_net;
			}

			if (!wpa_cli_cmd_v("set_network %d group %s", resp.network_id,
					   cipher_config.group_cipher)) {
				goto rem_net;
			}

			if (!wpa_cli_cmd_v("set_network %d pairwise %s", resp.network_id,
					   cipher_config.pairwise_cipher)) {
				goto rem_net;
			}

			if (!wpa_cli_cmd_v("set_network %d group_mgmt %s", resp.network_id,
					   cipher_config.group_mgmt_cipher)) {
				goto rem_net;
			}

			if (!wpa_cli_cmd_v("set_network %d proto RSN",
					   resp.network_id)) {
				goto rem_net;
			}

			if (method != NULL) {
				if (!wpa_cli_cmd_v("set_network %d eap %s", resp.network_id,
						   method)) {
					goto rem_net;
				}
			}

			if (params->security == WIFI_SECURITY_TYPE_EAP_PEAP_MSCHAPV2 ||
			    params->security == WIFI_SECURITY_TYPE_EAP_PEAP_GTC ||
			    params->security == WIFI_SECURITY_TYPE_EAP_PEAP_TLS) {
				if (params->eap_ver == -1) {
					snprintk(phase1, sizeof(phase1),
						"peaplabel=0 crypto_binding=0");
				} else {
					snprintk(phase1, sizeof(phase1),
						"peapver=%d peaplabel=0 crypto_binding=0",
						params->eap_ver);
				}

				if (!wpa_cli_cmd_v("set_network %d phase1 \"%s\"", resp.network_id,
						   &phase1[0])) {
					goto rem_net;
				}
			}

			if (phase2 != NULL) {
				if (!wpa_cli_cmd_v("set_network %d phase2 \"%s\"", resp.network_id,
						   phase2)) {
					goto rem_net;
				}
			}

			if (params->eap_id_length > 0) {
				if (!wpa_cli_cmd_v("set_network %d identity \"%s\"",
						   resp.network_id, params->eap_identity)) {
					goto rem_net;
				}
			}

			if (params->eap_passwd_length > 0) {
				if (!wpa_cli_cmd_v("set_network %d password \"%s\"",
						   resp.network_id, params->eap_password)) {
					goto rem_net;
				}
			}

			if (!wpa_cli_cmd_v("set_network %d anonymous_identity \"%s\"",
					   resp.network_id, params->anon_id)) {
				goto rem_net;
			}

			if (params->server_cert_domain_exact_len > 0) {
				if (!wpa_cli_cmd_v("set_network %d domain_match \"%s\"",
						   resp.network_id,
						   params->server_cert_domain_exact)) {
					goto rem_net;
				}
			}

			if (params->server_cert_domain_suffix_len > 0) {
				if (!wpa_cli_cmd_v("set_network %d domain_suffix_match \"%s\"",
						   resp.network_id,
						   params->server_cert_domain_suffix)) {
					goto rem_net;
				}
			}

			if (false == (params->security == WIFI_SECURITY_TYPE_EAP_PEAP_MSCHAPV2 ||
			    params->security == WIFI_SECURITY_TYPE_EAP_TTLS_MSCHAPV2 ||
				params->security == WIFI_SECURITY_TYPE_EAP_PEAP_GTC)) {
				if (wpas_config_process_blob(wpa_s->conf, "ca_cert",
						   enterprise_creds.ca_cert,
						   enterprise_creds.ca_cert_len)) {
					ret = -EINVAL;
					goto rem_net;
				}

				if (!wpa_cli_cmd_v("set_network %d ca_cert \"blob://ca_cert\"",
						   resp.network_id)) {
					goto rem_net;
				}

				if (wpas_config_process_blob(wpa_s->conf, "client_cert",
						enterprise_creds.client_cert,
						enterprise_creds.client_cert_len)) {
					ret = -EINVAL;
					goto rem_net;
				}

				if (!wpa_cli_cmd_v("set_network %d client_cert \"blob://client_cert\"",
						resp.network_id)) {
					goto rem_net;
				}

				if (wpas_config_process_blob(wpa_s->conf, "private_key",
						enterprise_creds.client_key,
						enterprise_creds.client_key_len)) {
					ret = -EINVAL;
					goto rem_net;
				}

				if (!wpa_cli_cmd_v("set_network %d private_key \"blob://private_key\"",
						resp.network_id)) {
					goto rem_net;
				}

				if (!wpa_cli_cmd_v("set_network %d private_key_passwd \"%s\"",
						resp.network_id, params->key_passwd)) {
					goto rem_net;
				}

				if (wpas_config_process_blob(wpa_s->conf, "ca_cert2",
								enterprise_creds.ca_cert2,
								enterprise_creds.ca_cert2_len)) {
					ret = -EINVAL;
					goto rem_net;
				}

				if (!wpa_cli_cmd_v("set_network %d ca_cert2 \"blob://ca_cert2\"",
						resp.network_id)) {
					goto rem_net;
				}

				if (wpas_config_process_blob(wpa_s->conf, "client_cert2",
							enterprise_creds.client_cert2,
							enterprise_creds.client_cert2_len)) {
					ret = -EINVAL;
					goto rem_net;
				}

				if (!wpa_cli_cmd_v("set_network %d client_cert2 \"blob://client_cert2\"",
						resp.network_id)) {
					goto rem_net;
				}

				if (wpas_config_process_blob(wpa_s->conf, "private_key2",
								enterprise_creds.client_key2,
								enterprise_creds.client_key2_len)) {
					ret = -EINVAL;
					goto rem_net;
				}

				if (!wpa_cli_cmd_v("set_network %d private_key2 \"blob://private_key2\"",
						resp.network_id)) {
					goto rem_net;
				}

				if (!wpa_cli_cmd_v("set_network %d private_key2_passwd \"%s\"",
						resp.network_id, params->key2_passwd)) {
					goto rem_net;
				}
			} else if (params->verify_peer_cert) {
				/* If we're using MSCHAPV2 and we're
				 * requested a CA cert valid, load it
				 */
				if (wpas_config_process_blob(wpa_s->conf, "ca_cert",
						enterprise_creds.ca_cert,
						enterprise_creds.ca_cert_len)) {
					ret = -EINVAL;
					goto rem_net;
				}

				if (!wpa_cli_cmd_v("set_network %d ca_cert \"blob://ca_cert\"",
						resp.network_id)) {
					goto rem_net;
				}
			}
#endif
#ifdef CONFIG_WEP
		} else if (params->security == WIFI_SECURITY_TYPE_WEP ||
			   params->security == WIFI_SECURITY_TYPE_WEP_OPEN ||
			   params->security == WIFI_SECURITY_TYPE_WEP_SHARED) {
			const char *auth_alg;

			if (!params->psk || !params->psk_length) {
				wpa_printf(MSG_ERROR, "WEP key is required");
				ret = -EINVAL;
				goto rem_net;
			}

			char wep_key_buf[WIFI_WEP_KEY_MAX_LEN + 1] = {0};

			if (params->psk_length > sizeof(wep_key_buf) - 1) {
				wpa_printf(MSG_ERROR, "WEP key too long: %d",
					   params->psk_length);
				ret = -EINVAL;
				goto rem_net;
			}

			os_memcpy(wep_key_buf, params->psk, params->psk_length);
			wep_key_buf[params->psk_length] = '\0';

			if (!wpa_cli_cmd_v("set_network %d key_mgmt NONE",
					   resp.network_id)) {
				goto rem_net;
			}

			/*
			 * TODO: Only wep_key0 with wep_tx_keyidx 0 is supported.
			 * Alternate key indices (1-3) are not yet configurable.
			 */
			if (params->psk_length == 5 || params->psk_length == 13) {
				if (!wpa_cli_cmd_v("set_network %d wep_key0 \"%s\"",
						   resp.network_id, wep_key_buf)) {
					goto rem_net;
				}
			} else {
				if (!wpa_cli_cmd_v("set_network %d wep_key0 %s",
						   resp.network_id, wep_key_buf)) {
					goto rem_net;
				}
			}

			if (!wpa_cli_cmd_v("set_network %d wep_tx_keyidx 0",
					   resp.network_id)) {
				goto rem_net;
			}

			if (params->security == WIFI_SECURITY_TYPE_WEP_OPEN) {
				auth_alg = "OPEN";
			} else if (params->security == WIFI_SECURITY_TYPE_WEP_SHARED) {
				auth_alg = "SHARED";
			} else {
				auth_alg = "OPEN SHARED";
			}

			if (!wpa_cli_cmd_v("set_network %d auth_alg %s",
					   resp.network_id, auth_alg)) {
				goto rem_net;
			}
#endif
		} else {
			ret = -EINVAL;
			wpa_printf(MSG_ERROR, "Unsupported security type: %d",
				params->security);
			goto rem_net;
		}

		if (params->mfp) {
			if (!wpa_cli_cmd_v("set_network %d ieee80211w %d",
					   resp.network_id, params->mfp)) {
				goto rem_net;
			}
		}
	}

	if (params->channel != WIFI_CHANNEL_ANY) {
		int freq;

		if (params->band != WIFI_FREQ_BAND_UNKNOWN) {
			freq = wpa_supp_band_chan_compat(wpa_s, params->band, params->channel);
			if (freq < 0) {
				ret = -EINVAL;
				goto rem_net;
			}
		} else {
			freq = chan_to_freq(params->channel);
			if (freq < 0) {
				ret = -EINVAL;
				wpa_printf(MSG_ERROR, "Invalid channel %d",
					params->channel);
				goto rem_net;
			}
		}

		if (mode_ap) {
			if (!wpa_cli_cmd_v("set_network %d frequency %d",
					   resp.network_id, freq)) {
				goto rem_net;
			}
		} else {
			if (!wpa_cli_cmd_v("set_network %d scan_freq %d",
					   resp.network_id, freq)) {
				goto rem_net;
			}
		}
	}

	if (!wpa_cli_cmd_v("set_network %d ssid_protection %d",
			   resp.network_id, params->ssid_protection)) {
		goto rem_net;
	}

#if defined(CONFIG_WIFI_MGMT_PMKSA_IMPORT) && defined(CONFIG_WIFI_NM_WPA_SUPPLICANT_PMKSA_CACHE)
	ssid = wpa_config_get_network(wpa_s->conf, resp.network_id);
	if (ssid != NULL) {
		pmksa_imported = supplicant_pmksa_import_entries(wpa_s, ssid, params->pmksa_entries,
								 params->pmksa_entry_count) != 0U;
	}
#endif

	memcpy((void *)&mac, params->bssid, WIFI_MAC_ADDR_LEN);
	if (net_eth_is_addr_broadcast(&mac) ||
	    net_eth_is_addr_multicast(&mac)) {
		wpa_printf(MSG_ERROR, "Invalid BSSID. Configuration "
			   "of multicast or broadcast MAC is not allowed.");
		ret =  -EINVAL;
		goto rem_net;
	}

	if (!net_eth_is_addr_unspecified(&mac)) {
		char bssid_str[MAC_STR_LEN] = {0};

		snprintf(bssid_str, MAC_STR_LEN, "%02x:%02x:%02x:%02x:%02x:%02x",
			params->bssid[0], params->bssid[1], params->bssid[2],
			params->bssid[3], params->bssid[4], params->bssid[5]);

		if (!wpa_cli_cmd_v("set_network %d bssid %s",
				   resp.network_id, bssid_str)) {
			goto rem_net;
		}
	}

	/*
	 * Select the network to connect to.
	 *
	 * SELECT_NETWORK already enables the target network and disables all
	 * the others, so for STA mode we must NOT issue a separate
	 * ENABLE_NETWORK here: ENABLE_NETWORK schedules an immediate scan and
	 * the subsequent SELECT_NETWORK schedules a second one. As the first
	 * scan is already running, the second request gets deferred
	 * ("Already scanning - Reschedule") and ends up executing right after
	 * association completes. That extra post-connect scan is redundant,
	 * puts the receiver off-channel immediately after connecting (risking
	 * packet loss) and can trigger an unwanted intra-ESS roam.
	 *
	 * SoftAP (ap_scan == 2) still relies on ENABLE_NETWORK to start the AP,
	 * so keep it for the AP path only.
	 */
	if (mode_ap) {
		if (!wpa_cli_cmd_v("enable_network %d", resp.network_id)) {
			goto rem_net;
		}
	}

	if (!wpa_cli_cmd_v("select_network %d", resp.network_id)) {
		goto rem_net;
	}

	memset(&last_wifi_conn_params, 0, sizeof(last_wifi_conn_params));
	last_wifi_conn_params.ssid_length = MIN(params->ssid_length, sizeof(last_wifi_conn_ssid));
	memcpy(last_wifi_conn_ssid, params->ssid, last_wifi_conn_params.ssid_length);
	last_wifi_conn_params.ssid = last_wifi_conn_ssid;
	last_wifi_conn_params.psk_is_pbkdf2 = params->psk_is_pbkdf2;
	last_wifi_conn_params.band = params->band;
	last_wifi_conn_params.channel = params->channel;
	last_wifi_conn_params.security = params->security;
	last_wifi_conn_params.mfp = params->mfp;
	memcpy(last_wifi_conn_params.bssid, params->bssid, sizeof(last_wifi_conn_params.bssid));
	last_wifi_conn_params.timeout = params->timeout;
	last_wifi_conn_params.wpa3_ent_mode = params->wpa3_ent_mode;
	last_wifi_conn_params.TLS_cipher = params->TLS_cipher;
	last_wifi_conn_params.eap_ver = params->eap_ver;
	last_wifi_conn_params.verify_peer_cert = params->verify_peer_cert;
	last_wifi_conn_params.ft_used = params->ft_used;
	last_wifi_conn_params.ignore_broadcast_ssid = params->ignore_broadcast_ssid;
	last_wifi_conn_params.bandwidth = params->bandwidth;
	last_wifi_conn_params.ssid_protection = params->ssid_protection;
	last_wifi_conn_params.transition_disable = params->transition_disable;
	return 0;

rem_net:
	if (!wpa_cli_cmd_v("remove_network %d", resp.network_id)) {
		goto out;
	}

out:
#if defined(CONFIG_WIFI_MGMT_PMKSA_IMPORT) && defined(CONFIG_WIFI_NM_WPA_SUPPLICANT_PMKSA_CACHE)
	if (pmksa_imported) {
		supplicant_pmksa_flush_external_locked(wpa_s, ssid);
	}
#endif
	return ret;
}

static int wpas_disconnect_network(struct net_if *iface, int cur_mode)
{
	struct wpa_supplicant *wpa_s;
	bool is_ap = false;
	int ret = 0;

	wpa_s = get_wpa_s_handle(iface);
	if (!wpa_s) {
		ret = -1;
		goto out;
	}

	k_mutex_lock(&wpa_supplicant_mutex, K_FOREVER);

	if (wpa_s->current_ssid && wpa_s->current_ssid->mode != cur_mode) {
		ret = -EBUSY;
		wpa_printf(MSG_ERROR, "Interface %d is not in %s mode", net_if_get_by_iface(iface),
			   cur_mode == WPAS_MODE_INFRA ? "STA" : "AP");
		goto out;
	}

	is_ap = (cur_mode == WPAS_MODE_AP);

	wpas_api_ctrl.iface = iface;
	wpas_api_ctrl.requested_op = DISCONNECT;

	if (!wpa_cli_cmd_v("disconnect")) {
		goto out;
	}

out:
	k_mutex_unlock(&wpa_supplicant_mutex);

	if (ret) {
		wpa_printf(MSG_ERROR, "Disconnect failed: %s", strerror(-ret));
		return ret;
	}

	wpa_supp_restart_status_work();

	ret = wait_for_disconnect_complete(iface);

	k_mutex_lock(&wpa_supplicant_mutex, K_FOREVER);

	/* The interface can be removed from the supplicant while waiting (e.g. it was
	 * brought down), which frees wpa_s and its control connection.
	 */
	wpa_s = get_wpa_s_handle(iface);
	if (wpa_s != NULL) {
#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_CRYPTO_ENTERPRISE
		wpas_remove_certs(wpa_s);
#endif

		if (!wpa_cli_cmd_v("remove_network all")) {
			wpa_printf(MSG_ERROR, "Failed to remove all networks");
		}

		/* Restore ap_scan to default value before notifying, as a handler can
		 * enable the AP again.
		 */
		if (is_ap) {
			wpa_s->conf->ap_scan = 1;
		}
	}

	k_mutex_unlock(&wpa_supplicant_mutex);

	/* Notify without the mutex held, as event handlers can call back into the
	 * supplicant, which flushes the status work that takes the mutex.
	 */
#ifdef CONFIG_AP
	if (is_ap) {
		wifi_mgmt_raise_ap_disable_result_event(iface, ret == 0 ? WIFI_STATUS_AP_SUCCESS
									: WIFI_STATUS_AP_FAIL);
	} else {
#else
	{
#endif /* CONFIG_AP */
		wifi_mgmt_raise_disconnect_complete_event(iface, ret);
	}

	return ret;
}

/* Public API */
int supplicant_connect(const struct device *dev __unused, struct net_if *iface,
		       struct wifi_connect_req_params *params)
{
	struct wpa_supplicant *wpa_s;
	int ret = 0;

	if (!net_if_is_admin_up(iface)) {
		wpa_printf(MSG_ERROR,
			   "Interface %d is down, dropping connect",
			   net_if_get_by_iface(iface));
		return -1;
	}

	k_mutex_lock(&wpa_supplicant_mutex, K_FOREVER);

	wpa_s = get_wpa_s_handle(iface);
	if (!wpa_s) {
		ret = -1;
		goto out;
	}

	if (wpa_s->ctrl_conn == NULL) {
		wpa_printf(MSG_ERROR,
			   "Control interface not ready, supplicant still initializing");
		ret = -EAGAIN;
		goto out;
	}

	/* Allow connect in STA mode only even if we are connected already */
	if  (wpa_s->current_ssid && wpa_s->current_ssid->mode != WPAS_MODE_INFRA) {
		ret = -EBUSY;
		wpa_printf(MSG_ERROR, "Interface %d is not in STA mode",
			   net_if_get_by_iface(iface));
		goto out;
	}

	/* The supplicant only clears these once it associates, so drop the codes of
	 * the previous request to keep them from being reported against this one.
	 * Configuring the network ends with select_network, which already starts
	 * the attempt, so this has to happen before that.
	 */
	wpa_s->auth_status_code = WLAN_STATUS_SUCCESS;
	wpa_s->assoc_status_code = WLAN_STATUS_SUCCESS;

	ret = wpas_add_and_config_network(wpa_s, params, false);
	if (ret) {
		wpa_printf(MSG_ERROR, "Failed to add and configure network for STA mode: %d", ret);
		goto out;
	}

	wpas_api_ctrl.iface = iface;
	wpas_api_ctrl.deferred_conn_status = WIFI_STATUS_CONN_SUCCESS;
	wpas_api_ctrl.requested_op = CONNECT;
	wpas_api_ctrl.connection_timeout = params->timeout;
#if defined(CONFIG_WIFI_MGMT_PMKSA_IMPORT)
	wpas_api_ctrl.pmksa_entries_supplied = params->pmksa_entry_count != 0U;
	wpas_api_ctrl.pmksa_cache_usage = wpas_api_ctrl.pmksa_entries_supplied
						  ? WIFI_PMKSA_CACHE_USAGE_UNKNOWN
						  : WIFI_PMKSA_CACHE_USAGE_NOT_ATTEMPTED;
#endif

out:
	k_mutex_unlock(&wpa_supplicant_mutex);

	if (!ret) {
		wpa_supp_restart_status_work();
	}

	return ret;
}

int supplicant_disconnect(const struct device *dev __unused, struct net_if *iface)
{
	return wpas_disconnect_network(iface, WPAS_MODE_INFRA);
}

enum wifi_mfp_options get_mfp(enum mfp_options supp_mfp_option)
{
	/*
	 * MGMT_FRAME_PROTECTION_DEFAULT is not an enum mfp_options member, so
	 * it has to be checked before the switch. It marks a network with no
	 * explicit ieee80211w setting, whose effective value is only known
	 * after resolving it against the global "pmf" setting, the key
	 * management and the driver capabilities (see wpas_get_ssid_pmf()).
	 */
	if (supp_mfp_option == MGMT_FRAME_PROTECTION_DEFAULT) {
		return WIFI_MFP_UNKNOWN;
	}

	switch (supp_mfp_option) {
	case NO_MGMT_FRAME_PROTECTION:
		return WIFI_MFP_DISABLE;
	case MGMT_FRAME_PROTECTION_OPTIONAL:
		return WIFI_MFP_OPTIONAL;
	case MGMT_FRAME_PROTECTION_REQUIRED:
		return WIFI_MFP_REQUIRED;
	default:
		wpa_printf(MSG_ERROR, "Invalid mfp mapping %d", supp_mfp_option);
		break;
	}

	return WIFI_MFP_DISABLE;
}

static enum wifi_iface_mode get_iface_mode(enum wpas_mode supp_mode)
{
	switch (supp_mode) {
	case WPAS_MODE_INFRA:
		return WIFI_MODE_INFRA;
	case WPAS_MODE_IBSS:
		return WIFI_MODE_IBSS;
	case WPAS_MODE_AP:
		return WIFI_MODE_AP;
	case WPAS_MODE_P2P_GO:
		return WIFI_MODE_P2P_GO;
	case WPAS_MODE_P2P_GROUP_FORMATION:
		return WIFI_MODE_P2P_GROUP_FORMATION;
	case WPAS_MODE_MESH:
		return WIFI_MODE_MESH;
	default:
		break;
	}

	return WIFI_MODE_UNKNOWN;
}

int supplicant_status(const struct device *dev __unused, struct net_if *iface,
		      struct wifi_iface_status *status)
{
	struct wpa_supplicant *wpa_s;
	int ret = -1;
	struct wpa_signal_info *si = NULL;
	struct wpa_conn_info *conn_info = NULL;

	k_mutex_lock(&wpa_supplicant_mutex, K_FOREVER);

	wpa_s = get_wpa_s_handle(iface);
	if (!wpa_s) {
		goto out;
	}

	if (wpa_s->ctrl_conn == NULL) {
		wpa_printf(MSG_ERROR, "Control interface not ready");
		ret = -EAGAIN;
		goto out;
	}

	si = os_zalloc(sizeof(struct wpa_signal_info));
	if (!si) {
		wpa_printf(MSG_ERROR, "Failed to allocate memory for signal info");
		goto out;
	}

	status->state = wpa_s->wpa_state; /* 1-1 Mapping */
#if defined(CONFIG_WIFI_MGMT_PMKSA_IMPORT)
	if (wpas_api_ctrl.iface == iface) {
		status->pmksa_cache_usage = wpas_api_ctrl.pmksa_cache_usage;
	}
#endif

	if (wpa_s->wpa_state >= WPA_ASSOCIATED) {
		struct wpa_ssid *ssid = wpa_s->current_ssid;
		u8 channel = 0;
		struct signal_poll_resp signal_poll = { 0 };
		u8 *_ssid;
		size_t ssid_len;
		struct status_resp cli_status;
		int proto;
		int key_mgmt;
		int sae_pwe;

		if (!ssid) {
			wpa_printf(MSG_ERROR, "Failed to get current ssid");
			goto out;
		}

		_ssid = ssid->ssid;
		ssid_len = ssid->ssid_len;
		proto = ssid->proto;
		key_mgmt = ssid->key_mgmt;
		sae_pwe = wpa_s->conf->sae_pwe;
		os_memcpy(status->bssid, wpa_s->bssid, WIFI_MAC_ADDR_LEN);
		status->band = wpas_freq_to_zephyr_band(wpa_s->assoc_freq);
		status->wpa3_ent_type = wpas_key_mgmt_to_zephyr_wpa3_ent(key_mgmt);
		status->security = wpas_key_mgmt_to_zephyr(0, ssid, key_mgmt, proto, sae_pwe);
#ifdef CONFIG_WEP
		if (status->security == WIFI_SECURITY_TYPE_WEP ||
		    status->security == WIFI_SECURITY_TYPE_WEP_OPEN ||
		    status->security == WIFI_SECURITY_TYPE_WEP_SHARED) {
			size_t klen = ssid->wep_key_len[ssid->wep_tx_keyidx];

			if (klen == 5 || klen == 10) {
				status->wep_key_type = WIFI_WEP_KEY_TYPE_64;
			} else if (klen == 13 || klen == 26) {
				status->wep_key_type = WIFI_WEP_KEY_TYPE_128;
			}
		}
#endif
		/*
		 * Resolve a network without an explicit ieee80211w setting
		 * (MGMT_FRAME_PROTECTION_DEFAULT) the same way the supplicant
		 * does when associating.
		 */
		status->mfp = get_mfp(wpas_get_ssid_pmf(wpa_s, ssid));
		if (ieee80211_freq_to_chan(wpa_s->assoc_freq, &channel) == NUM_HOSTAPD_MODES) {
			/* The frequency is not in any known band, so the
			 * channel was left untouched.
			 */
			channel = 0;
		}
		status->channel = channel;

		if (ssid_len == 0) {
			int _res = z_wpa_ctrl_status(wpa_s->ctrl_conn, &cli_status);

			if (_res < 0) {
				ssid_len = 0;
			} else {
				ssid_len = cli_status.ssid_len;
			}

			_ssid = cli_status.ssid;
		}

		os_memcpy(status->ssid, _ssid, ssid_len);
		status->ssid_len = ssid_len;
		status->iface_mode = get_iface_mode(ssid->mode);

		if (wpa_s->connection_set == 1) {
			status->link_mode = wpa_s->connection_eht ? WIFI_7 :
					(wpa_s->connection_he && is_6ghz_freq(wpa_s->assoc_freq)) ?
						WIFI_6E :
					wpa_s->connection_he ? WIFI_6 :
					wpa_s->connection_vht ? WIFI_5 :
					wpa_s->connection_ht ? WIFI_4 :
					wpa_s->connection_g ? WIFI_3 :
					wpa_s->connection_a ? WIFI_2 :
					wpa_s->connection_b ? WIFI_1 :
					WIFI_0;
		} else {
			status->link_mode = WIFI_LINK_MODE_UNKNOWN;
		}

		status->rssi = -WPA_INVALID_NOISE;
		if (status->iface_mode == WIFI_MODE_INFRA) {
			ret = z_wpa_ctrl_signal_poll(wpa_s->ctrl_conn, &signal_poll);
			if (!ret) {
				status->rssi = signal_poll.rssi;
				status->current_phy_tx_rate = signal_poll.current_txrate;
			} else {
				wpa_printf(MSG_WARNING, "%s: Failed to read signal poll info",
						   __func__);
			}
		}

		conn_info = os_zalloc(sizeof(struct wpa_conn_info));
		if (!conn_info) {
			wpa_printf(MSG_ERROR, "%s:Failed to allocate memory\n",
				__func__);
			ret = -ENOMEM;
			goto out;
		}

		ret = wpa_drv_get_conn_info(wpa_s, conn_info);
		if (!ret) {
			status->beacon_interval = conn_info->beacon_interval;
			status->dtim_period = conn_info->dtim_period;
			status->twt_capable = conn_info->twt_capable;
		} else {
			wpa_printf(MSG_WARNING, "%s: Failed to get connection info\n",
				__func__);

			status->beacon_interval = 0;
			status->dtim_period = 0;
			status->twt_capable = false;
			ret = 0;
		}

		os_free(conn_info);
	} else {
		ret = 0;
	}

out:
	os_free(si);
	k_mutex_unlock(&wpa_supplicant_mutex);
	return ret;
}

/* Below APIs are not natively supported by WPA supplicant, so,
 * these are just wrappers around driver offload APIs. But it is
 * transparent to the user.
 *
 * In the future these might be implemented natively by the WPA
 * supplicant.
 */

const struct wifi_mgmt_ops *const get_wifi_mgmt_api(const struct device *dev)
{
	struct net_wifi_mgmt_offload *api = (struct net_wifi_mgmt_offload *)dev->api;

	return api ? api->wifi_mgmt_api : NULL;
}

int supplicant_get_version(const struct device *dev, struct net_if *iface,
			   struct wifi_version *params)
{
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_mgmt_api(dev);

	if (!wifi_mgmt_api || !wifi_mgmt_api->get_version) {
		wpa_printf(MSG_ERROR, "get_version not supported");
		return -ENOTSUP;
	}

	return wifi_mgmt_api->get_version(dev, iface, params);
}

int supplicant_scan(const struct device *dev, struct net_if *iface, struct wifi_scan_params *params,
		    scan_result_cb_t cb)
{
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_mgmt_api(dev);

	if (!wifi_mgmt_api || !wifi_mgmt_api->scan) {
		wpa_printf(MSG_ERROR, "Scan not supported");
		return -ENOTSUP;
	}

	return wifi_mgmt_api->scan(dev, iface, params, cb);
}

#ifdef CONFIG_NET_STATISTICS_WIFI
int supplicant_get_stats(const struct device *dev, struct net_if *iface,
			 struct net_stats_wifi *stats)
{
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_mgmt_api(dev);

	if (!wifi_mgmt_api || !wifi_mgmt_api->get_stats) {
		wpa_printf(MSG_ERROR, "Get stats not supported");
		return -ENOTSUP;
	}

	return wifi_mgmt_api->get_stats(dev, iface, stats);
}

int supplicant_reset_stats(const struct device *dev, struct net_if *iface)
{
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_mgmt_api(dev);

	if (!wifi_mgmt_api || !wifi_mgmt_api->reset_stats) {
		wpa_printf(MSG_WARNING, "Reset stats not supported");
		return -ENOTSUP;
	}

	return wifi_mgmt_api->reset_stats(dev, iface);
}
#endif /* CONFIG_NET_STATISTICS_WIFI */

int supplicant_pmksa_flush(const struct device *dev __unused, struct net_if *iface)
{
	struct wpa_supplicant *wpa_s;
	int ret = 0;

	k_mutex_lock(&wpa_supplicant_mutex, K_FOREVER);

	wpa_s = get_wpa_s_handle(iface);
	if (!wpa_s) {
		ret = -1;
		goto out;
	}

	if (!wpa_cli_cmd_v("pmksa_flush")) {
		ret = -1;
		wpa_printf(MSG_ERROR, "pmksa_flush failed");
		goto out;
	}

out:
	k_mutex_unlock(&wpa_supplicant_mutex);
	return ret;
}

#if defined(CONFIG_WIFI_MGMT_PMKSA_EXPORT) && defined(CONFIG_WIFI_NM_WPA_SUPPLICANT_PMKSA_CACHE)
int supplicant_pmksa_get(const struct device *dev __unused, struct net_if *iface,
			 struct wifi_pmksa_cache_query *query)
{
	struct wpa_supplicant *wpa_s;
	struct os_reltime now;
	int ret;

	if (query == NULL) {
		return -EINVAL;
	}

	k_mutex_lock(&wpa_supplicant_mutex, K_FOREVER);
	wpa_s = get_wpa_s_handle(iface);
	if (wpa_s == NULL || wpa_s->wpa == NULL || wpa_s->wpa_state != WPA_COMPLETED ||
	    wpa_s->current_ssid == NULL) {
		ret = -ENOTCONN;
		goto out;
	}

	os_get_reltime(&now);
	ret = supplicant_pmksa_query_entries(
		wpa_sm_pmksa_cache_head(wpa_s->wpa), wpa_s->current_ssid,
		wpa_s->current_ssid->ft_eap_pmksa_caching, &now, query);
out:
	k_mutex_unlock(&wpa_supplicant_mutex);
	return ret;
}
#endif

#if defined(CONFIG_WIFI_MGMT_PMKSA_IMPORT) && defined(CONFIG_WIFI_NM_WPA_SUPPLICANT_PMKSA_CACHE)
int supplicant_pmksa_flush_external(const struct device *dev __unused, struct net_if *iface)
{
	struct wpa_supplicant *wpa_s;

	k_mutex_lock(&wpa_supplicant_mutex, K_FOREVER);
	wpa_s = get_wpa_s_handle(iface);
	if (wpa_s == NULL) {
		k_mutex_unlock(&wpa_supplicant_mutex);
		return -ENODEV;
	}

	supplicant_pmksa_flush_external_locked(wpa_s, NULL);
	k_mutex_unlock(&wpa_supplicant_mutex);
	return 0;
}
#endif

int supplicant_11k_cfg(const struct device *dev, struct net_if *iface,
		       struct wifi_11k_params *params)
{
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_mgmt_api(dev);

	if (!wifi_mgmt_api || !wifi_mgmt_api->cfg_11k) {
		wpa_printf(MSG_ERROR, "cfg 11k not supported");
		return -ENOTSUP;
	}

	return wifi_mgmt_api->cfg_11k(dev, iface, params);
}

int supplicant_11k_neighbor_request(const struct device *dev, struct net_if *iface,
				    struct wifi_11k_params *params)
{
	struct wpa_supplicant *wpa_s;
	int ssid_len;

	wpa_s = get_wpa_s_handle(iface);
	if (!wpa_s) {
		return -1;
	}

	if (wpa_s->reassociate || (wpa_s->wpa_state >= WPA_AUTHENTICATING &&
	    wpa_s->wpa_state < WPA_COMPLETED)) {
		wpa_printf(MSG_INFO, "Reassociation is in progress, skip");
		return -EALREADY;
	}

	if (params) {
		ssid_len = strlen(params->ssid);
	} else {
		ssid_len = 0;
	}

	if (ssid_len > 0) {
		if (ssid_len > WIFI_SSID_MAX_LEN) {
			wpa_printf(MSG_ERROR, "%s: ssid too long %u",
				   __func__, ssid_len);
			return -1;
		}

		if (!wpa_cli_cmd_v("neighbor_rep_request ssid %s",
				   params->ssid)) {
			wpa_printf(MSG_ERROR,
				   "%s: cli cmd <neighbor_rep_request ssid %s> fail",
				   __func__, params->ssid);
			return -1;
		}
	} else {
		if (!wpa_cli_cmd_v("neighbor_rep_request")) {
			wpa_printf(MSG_ERROR,
				   "%s: cli cmd <neighbor_rep_request> fail",
				   __func__);
			return -1;
		}
	}

	return 0;
}

#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_ROAMING
#define SUPPLICANT_CANDIDATE_SCAN_CMD_BUF_SIZE 100
int supplicant_candidate_scan(const struct device *dev __unused, struct net_if *iface,
			      struct wifi_scan_params *params)
{
	size_t i = 0;
	char cmd[SUPPLICANT_CANDIDATE_SCAN_CMD_BUF_SIZE] = {0};
	char *pos = cmd;
	char *end = pos + SUPPLICANT_CANDIDATE_SCAN_CMD_BUF_SIZE;
	int freq = 0;
	struct wpa_supplicant *wpa_s;
	int cur_freq = 0;
	bool first = true;

	wpa_s = get_wpa_s_handle(iface);
	if (!wpa_s) {
		return -1;
	}

	/*
	 * Include the current connected AP's frequency in the scan so that
	 * wpa_supplicant's BSS cache has an up-to-date entry for the current
	 * AP after the scan completes.
	 *
	 * Without this, wpa_supplicant_need_to_roam() (events.c) hits one of
	 * two early-return paths that bypass need_to_roam_within_ess():
	 *
	 *   1. current_bss == NULL  (cache entry expired / not refreshed)
	 *   2. selected->last_update_idx > current_bss->last_update_idx
	 *      (candidate was seen in this scan round, current AP was not)
	 *
	 * Both cases cause an unconditional roam regardless of RSSI delta,
	 * potentially associating to a much weaker AP.
	 */
	if (wpa_s->current_bss) {
		cur_freq = wpa_s->current_bss->freq;
	}

	strcpy(pos, "freq=");
	pos += 5;

	/* Add current AP frequency first */
	if (cur_freq > 0) {
		pos += snprintf(pos, end - pos, "%d", cur_freq);
		first = false;
	}

	/* Add neighbor report channels, skipping duplicates. The list ends at
	 * the first zero channel or at the end of the array, whichever is first.
	 */
	while (i < ARRAY_SIZE(params->band_chan) && params->band_chan[i].channel != 0U) {
		freq = chan_to_freq(params->band_chan[i].channel);
		i++;
		if (freq <= 0) {
			continue;
		}
		/* Skip if this neighbor channel is the same as current AP */
		if (freq == cur_freq) {
			continue;
		}
		if (!first) {
			pos += snprintf(pos, end - pos, ",");
		}
		pos += snprintf(pos, end - pos, "%d", freq);
		first = false;
	}

	if (!wpa_cli_cmd_v("scan %s", cmd)) {
		wpa_printf(MSG_ERROR,
			   "%s: cli cmd <scan %s> fail",
			   __func__, cmd);
		return -1;
	}

	return 0;
}
#endif

int supplicant_set_power_save(const struct device *dev, struct net_if *iface,
			      struct wifi_ps_params *params)
{
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_mgmt_api(dev);

	if (!wifi_mgmt_api || !wifi_mgmt_api->set_power_save) {
		wpa_printf(MSG_ERROR, "Set power save not supported");
		return -ENOTSUP;
	}

	return wifi_mgmt_api->set_power_save(dev, iface, params);
}

int supplicant_set_twt(const struct device *dev, struct net_if *iface,
		       struct wifi_twt_params *params)
{
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_mgmt_api(dev);

	if (!wifi_mgmt_api || !wifi_mgmt_api->set_twt) {
		wpa_printf(MSG_ERROR, "Set TWT not supported");
		return -ENOTSUP;
	}

	return wifi_mgmt_api->set_twt(dev, iface, params);
}

int supplicant_set_btwt(const struct device *dev, struct net_if *iface,
			struct wifi_twt_params *params)
{
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_mgmt_api(dev);

	if (!wifi_mgmt_api || !wifi_mgmt_api->set_btwt) {
		wpa_printf(MSG_ERROR, "Set Broadcast TWT not supported");
		return -ENOTSUP;
	}

	return wifi_mgmt_api->set_btwt(dev, iface, params);
}

int supplicant_get_power_save_config(const struct device *dev, struct net_if *iface,
				     struct wifi_ps_config *config)
{
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_mgmt_api(dev);

	if (!wifi_mgmt_api || !wifi_mgmt_api->get_power_save_config) {
		wpa_printf(MSG_ERROR, "Get power save config not supported");
		return -ENOTSUP;
	}

	return wifi_mgmt_api->get_power_save_config(dev, iface, config);
}

int supplicant_reg_domain(const struct device *dev,
			  struct net_if *iface,
			  struct wifi_reg_domain *reg_domain)
{
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_mgmt_api(dev);
	struct wpa_supplicant *wpa_s;
	char cmd[sizeof("SET country XX")];
	/* Must hold the longest reply to "SET country": "OK", "FAIL" or "UNKNOWN COMMAND" */
	char resp[32] = {0};
	int ret = -1;

	if (!wifi_mgmt_api || !wifi_mgmt_api->reg_domain) {
		wpa_printf(MSG_ERROR, "Regulatory domain not supported");
		return -ENOTSUP;
	}

	if (reg_domain->oper == WIFI_MGMT_GET) {
		return wifi_mgmt_api->reg_domain(dev, iface, reg_domain);
	}

	if (reg_domain->oper == WIFI_MGMT_SET) {
		k_mutex_lock(&wpa_supplicant_mutex, K_FOREVER);

		if (IS_ENABLED(CONFIG_WIFI_NM_HOSTAPD_AP)) {
			struct net_if *iface2 = net_if_get_wifi_sap();

			ret = hostapd_ap_reg_domain(net_if_get_device(iface2), iface2, reg_domain);
			if (ret) {
				goto out;
			}
		}

		wpa_s = get_wpa_s_handle(iface);
		if (!wpa_s) {
			goto out;
		}

		if (wpa_s->ctrl_conn == NULL) {
			wpa_printf(MSG_ERROR, "Control interface not ready, dropping command: %s",
				   "SET country");
			goto out;
		}

		snprintf(cmd, sizeof(cmd), "SET country %c%c",
			 reg_domain->country_code[0], reg_domain->country_code[1]);
		if (zephyr_wpa_cli_cmd_resp_noprint(wpa_s->ctrl_conn, cmd, resp) ||
		    strncmp(resp, "OK", 2) != 0) {
			ret = -EINVAL;
			goto out;
		}

		ret = 0;

out:
		k_mutex_unlock(&wpa_supplicant_mutex);
	}

	return ret;
}

int supplicant_mode(const struct device *dev, struct net_if *iface, struct wifi_mode_info *mode)
{
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_mgmt_api(dev);

	if (!wifi_mgmt_api || !wifi_mgmt_api->mode) {
		wpa_printf(MSG_ERROR, "Setting mode not supported");
		return -ENOTSUP;
	}

	return wifi_mgmt_api->mode(dev, iface, mode);
}

int supplicant_filter(const struct device *dev, struct net_if *iface,
		      struct wifi_filter_info *filter)
{
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_mgmt_api(dev);

	if (!wifi_mgmt_api || !wifi_mgmt_api->filter) {
		wpa_printf(MSG_ERROR, "Setting filter not supported");
		return -ENOTSUP;
	}

	return wifi_mgmt_api->filter(dev, iface, filter);
}

int supplicant_channel(const struct device *dev, struct net_if *iface,
		       struct wifi_channel_info *channel)
{
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_mgmt_api(dev);

	if (!wifi_mgmt_api || !wifi_mgmt_api->channel) {
		wpa_printf(MSG_ERROR, "Setting channel not supported");
		return -ENOTSUP;
	}

	return wifi_mgmt_api->channel(dev, iface, channel);
}

int supplicant_set_rts_threshold(const struct device *dev, struct net_if *iface,
				 unsigned int rts_threshold)
{
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_mgmt_api(dev);

	if (!wifi_mgmt_api || !wifi_mgmt_api->set_rts_threshold) {
		wpa_printf(MSG_ERROR, "Set RTS not supported");
		return -ENOTSUP;
	}

	return wifi_mgmt_api->set_rts_threshold(dev, iface, rts_threshold);
}

int supplicant_get_rts_threshold(const struct device *dev, struct net_if *iface,
				 unsigned int *rts_threshold)
{
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_mgmt_api(dev);

	if (!wifi_mgmt_api || !wifi_mgmt_api->get_rts_threshold) {
		wpa_printf(MSG_ERROR, "Get RTS not supported");
		return -ENOTSUP;
	}

	return wifi_mgmt_api->get_rts_threshold(dev, iface, rts_threshold);
}

bool supplicant_bss_support_neighbor_rep(const struct device *dev __unused, struct net_if *iface)
{
	struct wpa_supplicant *wpa_s;
	bool is_support = false;
	const u8 *rrm_ie = NULL;

	wpa_s = get_wpa_s_handle(iface);
	if (!wpa_s) {
		return false;
	}

	k_mutex_lock(&wpa_supplicant_mutex, K_FOREVER);
	if (!wpa_s->rrm.rrm_used) {
		goto out;
	}

	rrm_ie = wpa_bss_get_ie(wpa_s->current_bss,
				WLAN_EID_RRM_ENABLED_CAPABILITIES);
	if (!rrm_ie || !(wpa_s->current_bss->caps & IEEE80211_CAP_RRM) ||
	    !(rrm_ie[2] & WLAN_RRM_CAPS_NEIGHBOR_REPORT)) {
		goto out;
	}
	is_support = true;
out:
	k_mutex_unlock(&wpa_supplicant_mutex);
	return is_support;
}

int supplicant_bss_ext_capab(const struct device *dev __unused, struct net_if *iface, int capab)
{
	struct wpa_supplicant *wpa_s;
	int is_support = 0;

	wpa_s = get_wpa_s_handle(iface);
	if (!wpa_s) {
		return 0;
	}

	k_mutex_lock(&wpa_supplicant_mutex, K_FOREVER);
	is_support = wpa_bss_ext_capab(wpa_s->current_bss, capab);
	k_mutex_unlock(&wpa_supplicant_mutex);

	return is_support;
}

int supplicant_legacy_roam(const struct device *dev __unused, struct net_if *iface)
{
	struct wpa_supplicant *wpa_s;
	int ret = -1;

	k_mutex_lock(&wpa_supplicant_mutex, K_FOREVER);

	wpa_s = get_wpa_s_handle(iface);
	if (!wpa_s) {
		ret = -1;
		goto out;
	}

	if (wpa_s->reassociate || (wpa_s->wpa_state >= WPA_AUTHENTICATING &&
	    wpa_s->wpa_state < WPA_COMPLETED)) {
		wpa_printf(MSG_INFO, "Reassociation is in progress, skip");
		ret = -EALREADY;
		goto out;
	}

	if (!wpa_cli_cmd_v("scan")) {
		goto out;
	}

	ret = 0;

out:
	k_mutex_unlock(&wpa_supplicant_mutex);

	return ret;
}

int supplicant_set_bss_max_idle_period(const struct device *dev, struct net_if *iface,
				       unsigned short bss_max_idle_period)
{
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_mgmt_api(dev);

	if (!wifi_mgmt_api || !wifi_mgmt_api->set_bss_max_idle_period) {
		wpa_printf(MSG_ERROR, "set_bss_max_idle_period is not supported");
		return -ENOTSUP;
	}

	return wifi_mgmt_api->set_bss_max_idle_period(dev, iface, bss_max_idle_period);
}

#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_BGSCAN
int supplicant_set_bgscan(const struct device *dev __unused, struct net_if *iface,
			  struct wifi_bgscan_params *params)
{
	struct wpa_supplicant *wpa_s;
	struct wpa_ssid *ssid;
	int ret = -1;

	k_mutex_lock(&wpa_supplicant_mutex, K_FOREVER);

	wpa_s = get_wpa_s_handle(iface);
	if (wpa_s == NULL) {
		goto out;
	}

	ssid = wpa_s->current_ssid;
	if (ssid == NULL) {
		wpa_printf(MSG_ERROR, "SSID for %d not found", net_if_get_by_iface(iface));
		goto out;
	}

	switch (params->type) {
	case WIFI_BGSCAN_SIMPLE:
		if (!IS_ENABLED(CONFIG_WIFI_NM_WPA_SUPPLICANT_BGSCAN_SIMPLE)) {
			wpa_printf(MSG_ERROR, "Invalid bgscan type, enable "
					      "CONFIG_WIFI_NM_WPA_SUPPLICANT_BGSCAN_SIMPLE");
			ret = -ENOTSUP;
			goto out;
		}
		if (!wpa_cli_cmd_v("set_network %d bgscan \"simple:%d:%d:%d:%d\"", ssid->id,
				   params->short_interval, params->rssi_threshold,
				   params->long_interval, params->btm_queries)) {
			goto out;
		}
		break;
	case WIFI_BGSCAN_LEARN:
		if (!IS_ENABLED(CONFIG_WIFI_NM_WPA_SUPPLICANT_BGSCAN_LEARN)) {
			wpa_printf(MSG_ERROR, "Invalid bgscan type, enable "
					      "CONFIG_WIFI_NM_WPA_SUPPLICANT_BGSCAN_LEARN");
			ret = -ENOTSUP;
			goto out;
		}
		if (!wpa_cli_cmd_v("set_network %d bgscan \"learn:%d:%d:%d\"", ssid->id,
				   params->short_interval, params->rssi_threshold,
				   params->long_interval)) {
			goto out;
		}
		break;
	case WIFI_BGSCAN_NONE:
	default:
		if (!wpa_cli_cmd_v("set_network %d bgscan \"\"", ssid->id)) {
			goto out;
		}
		break;
	}

	ret = 0;

out:
	k_mutex_unlock(&wpa_supplicant_mutex);

	return ret;
}
#endif

#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_WNM
int supplicant_btm_query(const struct device *dev __unused, struct net_if *iface, uint8_t reason)
{
	struct wpa_supplicant *wpa_s;
	int ret = -1;

	k_mutex_lock(&wpa_supplicant_mutex, K_FOREVER);

	wpa_s = get_wpa_s_handle(iface);
	if (!wpa_s) {
		ret = -1;
		goto out;
	}

	if (wpa_s->reassociate || (wpa_s->wpa_state >= WPA_AUTHENTICATING &&
	    wpa_s->wpa_state < WPA_COMPLETED)) {
		wpa_printf(MSG_INFO, "Reassociation is in progress, skip");
		ret = -EALREADY;
		goto out;
	}

	/* Flush all unused BSS entries */
	if (!wpa_cli_cmd_v("bss_flush")) {
		goto out;
	}

	if (!wpa_cli_cmd_v("wnm_bss_query %d", reason)) {
		goto out;
	}

	ret = 0;

out:
	k_mutex_unlock(&wpa_supplicant_mutex);

	return ret;
}
#endif

int supplicant_get_wifi_conn_params(const struct device *dev __unused, struct net_if *iface,
				    struct wifi_connect_req_params *params)
{
	struct wpa_supplicant *wpa_s;
	int ret = 0;

	k_mutex_lock(&wpa_supplicant_mutex, K_FOREVER);

	wpa_s = get_wpa_s_handle(iface);
	if (!wpa_s) {
		ret = -1;
		goto out;
	}

	memcpy(params, &last_wifi_conn_params, sizeof(struct wifi_connect_req_params));
out:
	k_mutex_unlock(&wpa_supplicant_mutex);
	return ret;
}

static int supplicant_wps_pbc(struct net_if *iface)
{
	struct wpa_supplicant *wpa_s;
	int ret = -1;

	k_mutex_lock(&wpa_supplicant_mutex, K_FOREVER);

	wpa_s = get_wpa_s_handle(iface);
	if (!wpa_s) {
		ret = -1;
		goto out;
	}

	if (!wpa_cli_cmd_v("wps_pbc")) {
		goto out;
	}

	wpas_api_ctrl.iface = iface;
	wpas_api_ctrl.requested_op = WPS_PBC;

	ret = 0;

out:
	k_mutex_unlock(&wpa_supplicant_mutex);

	return ret;
}

static int supplicant_wps_pin(struct net_if *iface, struct wifi_wps_config_params *params)
{
	struct wpa_supplicant *wpa_s;
	char *get_pin_cmd = "WPS_PIN get";
	int ret = -1;

	k_mutex_lock(&wpa_supplicant_mutex, K_FOREVER);

	wpa_s = get_wpa_s_handle(iface);
	if (!wpa_s) {
		ret = -1;
		goto out;
	}

	if (params->oper == WIFI_WPS_PIN_GET) {
		if (zephyr_wpa_cli_cmd_resp(wpa_s->ctrl_conn, get_pin_cmd, params->pin)) {
			goto out;
		}

		if (!wpa_cli_cmd_v("wps_pin any %s", params->pin)) {
			goto out;
		}

		wpas_api_ctrl.iface = iface;
		wpas_api_ctrl.requested_op = WPS_PIN;
	} else if (params->oper == WIFI_WPS_PIN_SET) {
		if (!wpa_cli_cmd_v("wps_check_pin %s", params->pin)) {
			goto out;
		}

		if (!wpa_cli_cmd_v("wps_pin any %s", params->pin)) {
			goto out;
		}

		wpas_api_ctrl.iface = iface;
		wpas_api_ctrl.requested_op = WPS_PIN;
	} else {
		wpa_printf(MSG_ERROR, "Error wps pin operation : %d", params->oper);
		goto out;
	}

	ret = 0;

out:
	k_mutex_unlock(&wpa_supplicant_mutex);

	return ret;
}

int supplicant_wps_config(const struct device *dev __unused, struct net_if *iface,
			  struct wifi_wps_config_params *params)
{
	if (params->oper == WIFI_WPS_PBC) {
		return supplicant_wps_pbc(iface);
	}

	if (params->oper == WIFI_WPS_PIN_GET || params->oper == WIFI_WPS_PIN_SET) {
		return supplicant_wps_pin(iface, params);
	}

	return 0;
}

#ifdef CONFIG_AP
int set_ap_bandwidth(const struct device *dev, struct net_if *iface,
		     enum wifi_frequency_bandwidths bandwidth)
{
	const struct wifi_mgmt_ops *const wifi_mgmt_api = get_wifi_mgmt_api(dev);
	struct wifi_ap_config_params params = {0};

	if (wifi_mgmt_api == NULL || wifi_mgmt_api->ap_config_params == NULL) {
		return -ENOTSUP;
	}

	params.bandwidth = bandwidth;
	params.type = WIFI_AP_CONFIG_PARAM_BANDWIDTH;
	return wifi_mgmt_api->ap_config_params(dev, iface, &params);
}

int supplicant_ap_enable(const struct device *dev, struct net_if *iface,
			 struct wifi_connect_req_params *params)
{
	struct wpa_supplicant *wpa_s;
	int ret;

	if (!net_if_is_admin_up(iface)) {
		wpa_printf(MSG_ERROR,
			   "Interface %d is down, dropping connect",
			   net_if_get_by_iface(iface));
		return -1;
	}

	ret = set_ap_bandwidth(dev, iface, params->bandwidth);
	if (ret && (ret != -ENOTSUP)) {
		wpa_printf(MSG_ERROR, "Failed to set ap bandwidth");
		return -EINVAL;
	}

	k_mutex_lock(&wpa_supplicant_mutex, K_FOREVER);

	wpa_s = get_wpa_s_handle(iface);
	if (!wpa_s) {
		ret = -1;
		goto out;
	}

	if (wpa_s->wpa_state != WPA_DISCONNECTED) {
		ret = -EBUSY;
		wpa_printf(MSG_ERROR, "Interface %d is not in disconnected state",
			   net_if_get_by_iface(iface));
		goto out;
	}

	/* No need to check for existing network to join for SoftAP */
	wpa_s->conf->ap_scan = 2;
	/* Set BSS parameter max_num_sta to default configured value */
	wpa_s->conf->max_num_sta = CONFIG_WIFI_MGMT_AP_MAX_NUM_STA;

	ret = wpas_add_and_config_network(wpa_s, params, true);
	if (ret) {
		wpa_printf(MSG_ERROR, "Failed to add and configure network for AP mode: %d", ret);
		goto out;
	}

out:
	k_mutex_unlock(&wpa_supplicant_mutex);

	return ret;
}

int supplicant_ap_disable(const struct device *dev __unused, struct net_if *iface)
{
	struct wpa_supplicant *wpa_s;
	int ret = -1;

	k_mutex_lock(&wpa_supplicant_mutex, K_FOREVER);
	wpa_s = get_wpa_s_handle(iface);
	k_mutex_unlock(&wpa_supplicant_mutex);
	if (!wpa_s) {
		return -1;
	}

	/* Must be called without the mutex held: it synchronously flushes the
	 * status work, which itself takes the mutex.
	 */
	ret = wpas_disconnect_network(iface, WPAS_MODE_AP);
	if (ret) {
		wpa_printf(MSG_ERROR, "Failed to disconnect from network");
		return ret;
	}

	return 0;
}

int supplicant_ap_sta_disconnect(const struct device *dev __unused,
				 struct net_if *iface,
				 const uint8_t *mac_addr)
{
	struct wpa_supplicant *wpa_s;
	int ret = -1;

	k_mutex_lock(&wpa_supplicant_mutex, K_FOREVER);

	wpa_s = get_wpa_s_handle(iface);
	if (!wpa_s) {
		ret = -1;
		goto out;
	}

	if (!mac_addr) {
		ret = -EINVAL;
		wpa_printf(MSG_ERROR, "Invalid MAC address");
		goto out;
	}

	if (!wpa_cli_cmd_v("disassociate %02x:%02x:%02x:%02x:%02x:%02x",
			   mac_addr[0], mac_addr[1], mac_addr[2],
			   mac_addr[3], mac_addr[4], mac_addr[5])) {
		goto out;
	}

	ret = 0;

out:
	k_mutex_unlock(&wpa_supplicant_mutex);

	return ret;
}
#endif /* CONFIG_AP */

#define STR_CUR_TO_END(cur) (cur) = (&(cur)[0] + strlen((cur)))

#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_DPP
static const char *dpp_params_to_args_curve(int curve)
{
	switch (curve) {
	case WIFI_DPP_CURVES_P_256:
		return "P-256";
	case WIFI_DPP_CURVES_P_384:
		return "P-384";
	case WIFI_DPP_CURVES_P_512:
		return "P-521";
	case WIFI_DPP_CURVES_BP_256:
		return "BP-256";
	case WIFI_DPP_CURVES_BP_384:
		return "BP-384";
	case WIFI_DPP_CURVES_BP_512:
		return "BP-512";
	default:
		return "P-256";
	}
}

static const char *dpp_params_to_args_conf(int conf)
{
	switch (conf) {
	case WIFI_DPP_CONF_STA:
		return "sta-dpp";
	case WIFI_DPP_CONF_AP:
		return "ap-dpp";
	case WIFI_DPP_CONF_QUERY:
		return "query";
	default:
		return "sta-dpp";
	}
}

static const char *dpp_params_to_args_role(int role)
{
	switch (role) {
	case WIFI_DPP_ROLE_CONFIGURATOR:
		return "configurator";
	case WIFI_DPP_ROLE_ENROLLEE:
		return "enrollee";
	case WIFI_DPP_ROLE_EITHER:
		return "either";
	default:
		return "either";
	}
}

static void dpp_ssid_bin2str(char *dst, uint8_t *src, int max_len)
{
	uint8_t *end = src + strlen(src);

	/* do 4 bytes convert first */
	for (; (src + 4) < end; src += 4) {
		snprintf(dst, max_len, "%02x%02x%02x%02x",
			 src[0], src[1], src[2], src[3]);
		dst += 8;
	}

	/* then do 1 byte convert */
	for (; src < end; src++) {
		snprintf(dst, max_len, "%02x", src[0]);
		dst += 2;
	}
}

int dpp_params_to_cmd(struct wifi_dpp_params *params, char *cmd, size_t max_len)
{
	char *pos = cmd;
	char *end = cmd + max_len;

	switch (params->action) {
	case WIFI_DPP_CONFIGURATOR_ADD:
		strncpy(pos, "DPP_CONFIGURATOR_ADD", end - pos);
		STR_CUR_TO_END(pos);

		if (params->configurator_add.curve) {
			snprintf(pos, end - pos, " curve=%s",
				 dpp_params_to_args_curve(params->configurator_add.curve));
			STR_CUR_TO_END(pos);
		}

		if (params->configurator_add.net_access_key_curve) {
			snprintf(pos, end - pos, " net_access_key_curve=%s",
				 dpp_params_to_args_curve(
				 params->configurator_add.net_access_key_curve));
		}
		break;
	case WIFI_DPP_AUTH_INIT:
		strncpy(pos, "DPP_AUTH_INIT", end - pos);
		STR_CUR_TO_END(pos);

		if (params->auth_init.peer) {
			snprintf(pos, end - pos, " peer=%d", params->auth_init.peer);
			STR_CUR_TO_END(pos);
		}

		if (params->auth_init.conf) {
			snprintf(pos, end - pos, " conf=%s",
				 dpp_params_to_args_conf(
				 params->auth_init.conf));
			STR_CUR_TO_END(pos);
		}

		if (params->auth_init.ssid[0]) {
			strncpy(pos, " ssid=", end - pos);
			STR_CUR_TO_END(pos);
			dpp_ssid_bin2str(pos, params->auth_init.ssid,
					 WIFI_SSID_MAX_LEN * 2);
			STR_CUR_TO_END(pos);
		}

		if (params->auth_init.configurator) {
			snprintf(pos, end - pos, " configurator=%d",
				 params->auth_init.configurator);
			STR_CUR_TO_END(pos);
		}

		if (params->auth_init.role) {
			snprintf(pos, end - pos, " role=%s",
				 dpp_params_to_args_role(
				 params->auth_init.role));
		}
		break;
	case WIFI_DPP_QR_CODE:
		strncpy(pos, "DPP_QR_CODE", end - pos);
		STR_CUR_TO_END(pos);

		if (params->dpp_qr_code[0]) {
			snprintf(pos, end - pos, " %s", params->dpp_qr_code);
		}
		break;
	case WIFI_DPP_CHIRP:
		strncpy(pos, "DPP_CHIRP", end - pos);
		STR_CUR_TO_END(pos);

		if (params->chirp.id) {
			snprintf(pos, end - pos, " own=%d", params->chirp.id);
			STR_CUR_TO_END(pos);
		}

		if (params->chirp.freq) {
			snprintf(pos, end - pos, " listen=%d", params->chirp.freq);
		}
		break;
	case WIFI_DPP_LISTEN:
		strncpy(pos, "DPP_LISTEN", end - pos);
		STR_CUR_TO_END(pos);

		if (params->listen.freq) {
			snprintf(pos, end - pos, " %d", params->listen.freq);
			STR_CUR_TO_END(pos);
		}

		if (params->listen.role) {
			snprintf(pos, end - pos, " role=%s",
				 dpp_params_to_args_role(
				 params->listen.role));
		}
		break;
	case WIFI_DPP_BOOTSTRAP_GEN:
		strncpy(pos, "DPP_BOOTSTRAP_GEN", end - pos);
		STR_CUR_TO_END(pos);

		if (params->bootstrap_gen.type) {
			strncpy(pos, " type=qrcode", end - pos);
			STR_CUR_TO_END(pos);
		}

		if (params->bootstrap_gen.op_class &&
		    params->bootstrap_gen.chan) {
			snprintf(pos, end - pos, " chan=%d/%d",
				 params->bootstrap_gen.op_class,
				 params->bootstrap_gen.chan);
			STR_CUR_TO_END(pos);
		}

		/* mac is mandatory, even if it is zero mac address */
		snprintf(pos, end - pos, " mac=%02x:%02x:%02x:%02x:%02x:%02x",
			 params->bootstrap_gen.mac[0], params->bootstrap_gen.mac[1],
			 params->bootstrap_gen.mac[2], params->bootstrap_gen.mac[3],
			 params->bootstrap_gen.mac[4], params->bootstrap_gen.mac[5]);
		STR_CUR_TO_END(pos);

		if (params->bootstrap_gen.curve) {
			snprintf(pos, end - pos, " curve=%s",
				 dpp_params_to_args_curve(params->bootstrap_gen.curve));
		}
		break;
	case WIFI_DPP_BOOTSTRAP_GET_URI:
		snprintf(pos, end - pos, "DPP_BOOTSTRAP_GET_URI %d", params->id);
		break;
	case WIFI_DPP_SET_CONF_PARAM:
		strncpy(pos, "SET dpp_configurator_params", end - pos);
		STR_CUR_TO_END(pos);

		if (params->configurator_set.peer) {
			snprintf(pos, end - pos, " peer=%d", params->configurator_set.peer);
			STR_CUR_TO_END(pos);
		}

		if (params->configurator_set.conf) {
			snprintf(pos, end - pos, " conf=%s",
				 dpp_params_to_args_conf(
				 params->configurator_set.conf));
			STR_CUR_TO_END(pos);
		}

		if (params->configurator_set.ssid[0]) {
			strncpy(pos, " ssid=", end - pos);
			STR_CUR_TO_END(pos);
			dpp_ssid_bin2str(pos, params->configurator_set.ssid,
					 WIFI_SSID_MAX_LEN * 2);
			STR_CUR_TO_END(pos);
		}

		if (params->configurator_set.configurator) {
			snprintf(pos, end - pos, " configurator=%d",
				 params->configurator_set.configurator);
			STR_CUR_TO_END(pos);
		}

		if (params->configurator_set.role) {
			snprintf(pos, end - pos, " role=%s",
				 dpp_params_to_args_role(
				 params->configurator_set.role));
			STR_CUR_TO_END(pos);
		}

		if (params->configurator_set.curve) {
			snprintf(pos, end - pos, " curve=%s",
				 dpp_params_to_args_curve(params->configurator_set.curve));
			STR_CUR_TO_END(pos);
		}

		if (params->configurator_set.net_access_key_curve) {
			snprintf(pos, end - pos, " net_access_key_curve=%s",
				 dpp_params_to_args_curve(
				 params->configurator_set.net_access_key_curve));
		}
		break;
	case WIFI_DPP_SET_WAIT_RESP_TIME:
		snprintf(pos, end - pos, "SET dpp_resp_wait_time %d",
			 params->dpp_resp_wait_time);
		break;
	case WIFI_DPP_RECONFIG:
		snprintf(pos, end - pos, "DPP_RECONFIG %d", params->network_id);
		break;
	default:
		wpa_printf(MSG_ERROR, "Unknown DPP action");
		return -EINVAL;
	}

	return 0;
}

int supplicant_dpp_dispatch(const struct device *dev __unused, struct net_if *iface,
			    struct wifi_dpp_params *params)
{
	int ret;
	char *cmd = NULL;
	struct wpa_supplicant *wpa_s = get_wpa_s_handle(iface);

	if (params == NULL) {
		return -EINVAL;
	}

	cmd = os_zalloc(SUPPLICANT_DPP_CMD_BUF_SIZE);
	if (cmd == NULL) {
		return -ENOMEM;
	}

	/* leave one byte always be 0 */
	ret = dpp_params_to_cmd(params, cmd, SUPPLICANT_DPP_CMD_BUF_SIZE - 2);
	if (ret) {
		os_free(cmd);
		return ret;
	}

	wpa_printf(MSG_DEBUG, "wpa_cli %s", cmd);
	if (zephyr_wpa_cli_cmd_resp(wpa_s->ctrl_conn, cmd, params->resp)) {
		os_free(cmd);
		return -ENOEXEC;
	}

	os_free(cmd);
	return 0;
}
#endif /* CONFIG_WIFI_NM_WPA_SUPPLICANT_DPP */

#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_NAN

static int nan_cmd_append(char **pos, char *end, const char *format, ...)
{
	va_list args;
	size_t remaining;
	int ret;

	if (*pos >= end) {
		return -ENOBUFS;
	}

	remaining = end - *pos;
	va_start(args, format);
	ret = vsnprintf(*pos, remaining, format, args);
	va_end(args);
	if (ret < 0 || (size_t)ret >= remaining) {
		return -ENOBUFS;
	}

	*pos += ret;
	return 0;
}

static int nan_validate_cli_token(const char *value, size_t value_size, bool required)
{
	size_t len = strnlen(value, value_size);

	if (len == value_size || (required && len == 0U)) {
		return -EINVAL;
	}

	for (size_t i = 0U; i < len; i++) {
		if ((unsigned char)value[i] <= 0x20U || (unsigned char)value[i] == 0x7fU) {
			return -EINVAL;
		}
	}

	return 0;
}

static int append_nan_ssi(char **pos, char *end, const uint8_t *ssi, size_t ssi_len)
{
	int ret;

	if (ssi_len == 0U) {
		return 0;
	}

	ret = nan_cmd_append(pos, end, " ssi=");
	if (ret != 0) {
		return ret;
	}
	for (size_t i = 0U; i < ssi_len; i++) {
		ret = nan_cmd_append(pos, end, "%02x", (unsigned int)ssi[i]);
		if (ret != 0) {
			return ret;
		}
	}

	return 0;
}

static int append_nan_filter(char **pos, char *end, const char *name,
			     const uint8_t *filter, uint8_t filter_len)
{
	int ret;

	if (filter_len == 0U) {
		return 0;
	}
	if (filter == NULL) {
		return -EINVAL;
	}

	ret = nan_cmd_append(pos, end, " %s=", name);
	if (ret != 0) {
		return ret;
	}

	for (size_t i = 0U; i < filter_len; i++) {
		ret = nan_cmd_append(pos, end, "%02x", (unsigned int)filter[i]);
		if (ret != 0) {
			return ret;
		}
	}

	return 0;
}

static int append_nan_cipher_suites(char **pos, char *end, uint16_t cipher_suites)
{
	bool first = true;
	int ret;

	if (cipher_suites == 0U) {
		return 0;
	}

	ret = nan_cmd_append(pos, end, " cipher_suites=");
	if (ret != 0) {
		return ret;
	}
	for (uint8_t id = 1U; id <= 15U; id++) {
		if ((cipher_suites & BIT(id)) == 0U) {
			continue;
		}

		ret = nan_cmd_append(pos, end, "%s%u", first ? "" : ",", (unsigned int)id);
		if (ret != 0) {
			return ret;
		}
		first = false;
	}

	return 0;
}

static int append_nan_mac(char **pos, char *end, const char *name,
			  const uint8_t mac[WIFI_MAC_ADDR_LEN])
{
	return nan_cmd_append(pos, end, " %s=%02x:%02x:%02x:%02x:%02x:%02x", name,
			      (unsigned int)mac[0], (unsigned int)mac[1],
			      (unsigned int)mac[2], (unsigned int)mac[3],
			      (unsigned int)mac[4], (unsigned int)mac[5]);
}

static int append_nan_srf_mac_list(char **pos, char *end,
				   const struct wifi_nan_subscribe_params *params)
{
	int ret;

	if (params->srf_mac_count == 0U) {
		return 0;
	}

	ret = nan_cmd_append(pos, end, " srf_mac_list=");
	if (ret != 0) {
		return ret;
	}

	for (size_t i = 0U; i < params->srf_mac_count; i++) {
		for (size_t j = 0U; j < WIFI_MAC_ADDR_LEN; j++) {
			ret = nan_cmd_append(pos, end, "%02x",
					     (unsigned int)params->srf_mac_list[i][j]);
			if (ret != 0) {
				return ret;
			}
		}
	}

	return 0;
}

static int nan_publish_to_cmd(struct wifi_nan_params *params, char **pos, char *end)
{
	int ret;

	if (nan_validate_cli_token(params->publish.service_name,
				   sizeof(params->publish.service_name), false) != 0 ||
	    nan_validate_cli_token(params->publish.freq_list,
				   sizeof(params->publish.freq_list), false) != 0 ||
	    (params->publish.cipher_suites & ~WIFI_NAN_CIPHER_SUITE_VALID_MASK) != 0U ||
	    (params->publish.match_filter_tx_len != 0U &&
	     params->publish.match_filter_tx == NULL) ||
	    (params->publish.match_filter_rx_len != 0U &&
	     params->publish.match_filter_rx == NULL)) {
		return -EINVAL;
	}

	ret = nan_cmd_append(pos, end, "NAN_PUBLISH");
	if (ret != 0) {
		return ret;
	}
	if (params->publish.service_name[0] != '\0') {
		ret = nan_cmd_append(pos, end, " service_name=%s", params->publish.service_name);
		if (ret != 0) {
			return ret;
		}
	}
	if (params->publish.srv_proto_type > 0) {
		ret = nan_cmd_append(pos, end, " srv_proto_type=%d",
				     params->publish.srv_proto_type);
		if (ret != 0) {
			return ret;
		}
	}
	if (params->publish.ttl > 0U) {
		ret = nan_cmd_append(pos, end, " ttl=%u", params->publish.ttl);
		if (ret != 0) {
			return ret;
		}
	}
	if (params->publish.freq > 0U) {
		ret = nan_cmd_append(pos, end, " freq=%u", params->publish.freq);
		if (ret != 0) {
			return ret;
		}
	}
	if (params->publish.freq_list[0] != '\0') {
		ret = nan_cmd_append(pos, end, " freq_list=%s", params->publish.freq_list);
		if (ret != 0) {
			return ret;
		}
	}

	ret = append_nan_ssi(pos, end, params->publish.ssi, params->publish.ssi_len);
	if (ret != 0) {
		return ret;
	}
	if (!params->publish.unsolicited) {
		ret = nan_cmd_append(pos, end, " unsolicited=0");
		if (ret != 0) {
			return ret;
		}
	}
	if (!params->publish.solicited) {
		ret = nan_cmd_append(pos, end, " solicited=0");
		if (ret != 0) {
			return ret;
		}
	}
	if (!params->publish.fsd) {
		ret = nan_cmd_append(pos, end, " fsd=0");
		if (ret != 0) {
			return ret;
		}
	}
	if (params->publish.sync) {
		ret = nan_cmd_append(pos, end, " sync=1");
		if (ret != 0) {
			return ret;
		}
	}
	if (params->publish.p2p) {
		ret = nan_cmd_append(pos, end, " p2p=1");
		if (ret != 0) {
			return ret;
		}
	}
	if (params->publish.pr) {
		ret = nan_cmd_append(pos, end, " pr=1");
		if (ret != 0) {
			return ret;
		}
	}
	ret = append_nan_filter(pos, end, "match_filter_tx", params->publish.match_filter_tx,
				params->publish.match_filter_tx_len);
	if (ret != 0) {
		return ret;
	}
	ret = append_nan_filter(pos, end, "match_filter_rx", params->publish.match_filter_rx,
				params->publish.match_filter_rx_len);
	if (ret != 0) {
		return ret;
	}
	if (params->publish.close_proximity) {
		ret = nan_cmd_append(pos, end, " close_proximity=1");
		if (ret != 0) {
			return ret;
		}
	}
	if (params->publish.pbm > 0U) {
		ret = nan_cmd_append(pos, end, " pbm=%u", (unsigned int)params->publish.pbm);
		if (ret != 0) {
			return ret;
		}
	}
	ret = append_nan_cipher_suites(pos, end, params->publish.cipher_suites);
	if (ret != 0) {
		return ret;
	}
	if (params->publish.nd_pmk_set) {
		ret = nan_cmd_append(pos, end, " nd_pmk=");
		if (ret != 0) {
			return ret;
		}
		for (size_t i = 0U; i < sizeof(params->publish.nd_pmk); i++) {
			ret = nan_cmd_append(pos, end, "%02x",
					     (unsigned int)params->publish.nd_pmk[i]);
			if (ret != 0) {
				return ret;
			}
		}
	}
	if (params->publish.gtk_required) {
		ret = nan_cmd_append(pos, end, " gtk_required=1");
		if (ret != 0) {
			return ret;
		}
	}
	if (params->publish.data_path) {
		ret = nan_cmd_append(pos, end, " data_path=1");
		if (ret != 0) {
			return ret;
		}
	}
	if (params->publish.forced_addr_set) {
		ret = append_nan_mac(pos, end, "forced_addr", params->publish.forced_addr);
		if (ret != 0) {
			return ret;
		}
	}
	/* HostAP only accepts security_required=0 to allow an unsecured service. */
	if (params->publish.security_optional) {
		ret = nan_cmd_append(pos, end, " security_required=0");
		if (ret != 0) {
			return ret;
		}
	}

	return 0;
}

static int nan_subscribe_to_cmd(struct wifi_nan_params *params, char **pos, char *end)
{
	int ret;

	if (nan_validate_cli_token(params->subscribe.service_name,
				   sizeof(params->subscribe.service_name), false) != 0 ||
	    params->subscribe.srf_mac_count > WIFI_NAN_MAX_SRF_MAC_COUNT ||
	    params->subscribe.srf_bf_idx > 3U ||
	    (params->subscribe.match_filter_tx_len != 0U &&
	     params->subscribe.match_filter_tx == NULL) ||
	    (params->subscribe.match_filter_rx_len != 0U &&
	     params->subscribe.match_filter_rx == NULL)) {
		return -EINVAL;
	}

	ret = nan_cmd_append(pos, end, "NAN_SUBSCRIBE");
	if (ret != 0) {
		return ret;
	}
	if (params->subscribe.service_name[0] != '\0') {
		ret = nan_cmd_append(pos, end, " service_name=%s",
				     params->subscribe.service_name);
		if (ret != 0) {
			return ret;
		}
	}
	if (params->subscribe.srv_proto_type > 0) {
		ret = nan_cmd_append(pos, end, " srv_proto_type=%d",
				     params->subscribe.srv_proto_type);
		if (ret != 0) {
			return ret;
		}
	}
	if (params->subscribe.active) {
		ret = nan_cmd_append(pos, end, " active=1");
		if (ret != 0) {
			return ret;
		}
	}
	if (params->subscribe.ttl > 0U) {
		ret = nan_cmd_append(pos, end, " ttl=%u", params->subscribe.ttl);
		if (ret != 0) {
			return ret;
		}
	}
	if (params->subscribe.freq > 0U) {
		ret = nan_cmd_append(pos, end, " freq=%u", params->subscribe.freq);
		if (ret != 0) {
			return ret;
		}
	}
	ret = append_nan_ssi(pos, end, params->subscribe.ssi, params->subscribe.ssi_len);
	if (ret != 0) {
		return ret;
	}
	if (params->subscribe.sync) {
		ret = nan_cmd_append(pos, end, " sync=1");
		if (ret != 0) {
			return ret;
		}
	}
	if (params->subscribe.p2p) {
		ret = nan_cmd_append(pos, end, " p2p=1");
		if (ret != 0) {
			return ret;
		}
	}
	if (params->subscribe.pr) {
		ret = nan_cmd_append(pos, end, " pr=1");
		if (ret != 0) {
			return ret;
		}
	}
	ret = append_nan_filter(pos, end, "match_filter_tx", params->subscribe.match_filter_tx,
				params->subscribe.match_filter_tx_len);
	if (ret != 0) {
		return ret;
	}
	ret = append_nan_filter(pos, end, "match_filter_rx", params->subscribe.match_filter_rx,
				params->subscribe.match_filter_rx_len);
	if (ret != 0) {
		return ret;
	}
	if (params->subscribe.srf_include) {
		ret = nan_cmd_append(pos, end, " srf_include=1");
		if (ret != 0) {
			return ret;
		}
	}
	ret = append_nan_srf_mac_list(pos, end, &params->subscribe);
	if (ret != 0) {
		return ret;
	}
	if (params->subscribe.srf_bf_len > 0U) {
		ret = nan_cmd_append(pos, end, " srf_bf_len=%u",
				     (unsigned int)params->subscribe.srf_bf_len);
		if (ret != 0) {
			return ret;
		}
	}
	if (params->subscribe.srf_bf_idx > 0U) {
		ret = nan_cmd_append(pos, end, " srf_bf_idx=%u",
				     (unsigned int)params->subscribe.srf_bf_idx);
		if (ret != 0) {
			return ret;
		}
	}
	if (params->subscribe.close_proximity) {
		ret = nan_cmd_append(pos, end, " close_proximity=1");
		if (ret != 0) {
			return ret;
		}
	}
	if (params->subscribe.pbm > 0U) {
		ret = nan_cmd_append(pos, end, " pbm=%u", (unsigned int)params->subscribe.pbm);
		if (ret != 0) {
			return ret;
		}
	}
	if (params->subscribe.forced_addr_set) {
		ret = append_nan_mac(pos, end, "forced_addr", params->subscribe.forced_addr);
		if (ret != 0) {
			return ret;
		}
	}

	return 0;
}

static int nan_update_publish_to_cmd(struct wifi_nan_params *params, char **pos, char *end)
{
	int ret = nan_cmd_append(pos, end, "NAN_UPDATE_PUBLISH publish_id=%u",
				  params->update_publish.publish_id);

	if (ret != 0) {
		return ret;
	}

	return append_nan_ssi(pos, end, params->update_publish.ssi,
			      params->update_publish.ssi_len);
}

static int nan_transmit_to_cmd(struct wifi_nan_params *params, char **pos, char *end)
{
	int ret = nan_cmd_append(pos, end,
				 "NAN_TRANSMIT handle=%u req_instance_id=%u "
				 "address=%02x:%02x:%02x:%02x:%02x:%02x",
				 params->transmit.handle, params->transmit.req_instance_id,
				 params->transmit.peer_addr[0], params->transmit.peer_addr[1],
				 params->transmit.peer_addr[2], params->transmit.peer_addr[3],
				 params->transmit.peer_addr[4], params->transmit.peer_addr[5]);

	if (ret != 0) {
		return ret;
	}

	return append_nan_ssi(pos, end, params->transmit.ssi, params->transmit.ssi_len);
}

static int nan_set_to_cmd(struct wifi_nan_params *params, char *cmd, size_t max_len)
{
	int ret;

	if (nan_validate_cli_token(params->set.param, sizeof(params->set.param), true) != 0 ||
	    nan_validate_cli_token(params->set.value, sizeof(params->set.value), true) != 0) {
		return -EINVAL;
	}

	ret = snprintf(cmd, max_len, "NAN_SET %s %s", params->set.param, params->set.value);
	if (ret < 0 || (size_t)ret >= max_len) {
		return -ENOBUFS;
	}

	return 0;
}

static int nan_bootstrap_to_cmd(struct wifi_nan_params *params, char *cmd, size_t max_len,
				bool reset)
{
	int ret;

	if (reset) {
		ret = snprintf(cmd, max_len, "NAN_BOOTSTRAP_RESET %02x:%02x:%02x:%02x:%02x:%02x",
			       (unsigned int)params->bootstrap.peer_nmi[0],
			       (unsigned int)params->bootstrap.peer_nmi[1],
			       (unsigned int)params->bootstrap.peer_nmi[2],
			       (unsigned int)params->bootstrap.peer_nmi[3],
			       (unsigned int)params->bootstrap.peer_nmi[4],
			       (unsigned int)params->bootstrap.peer_nmi[5]);
	} else {
		if (params->bootstrap.handle == 0U || params->bootstrap.method == 0U ||
		    (params->bootstrap.method & ~WIFI_NAN_PBM_VALID_MASK) != 0U) {
			return -EINVAL;
		}

		ret = snprintf(cmd, max_len,
			       "NAN_BOOTSTRAP %02x:%02x:%02x:%02x:%02x:%02x "
			       "handle=%u req_instance_id=%u method=%u%s",
			       (unsigned int)params->bootstrap.peer_nmi[0],
			       (unsigned int)params->bootstrap.peer_nmi[1],
			       (unsigned int)params->bootstrap.peer_nmi[2],
			       (unsigned int)params->bootstrap.peer_nmi[3],
			       (unsigned int)params->bootstrap.peer_nmi[4],
			       (unsigned int)params->bootstrap.peer_nmi[5],
			       (unsigned int)params->bootstrap.handle,
			       (unsigned int)params->bootstrap.req_instance_id,
			       (unsigned int)params->bootstrap.method,
			       params->bootstrap.auth ? " auth" : "");
	}

	if (ret < 0 || (size_t)ret >= max_len) {
		return -ENOBUFS;
	}

	return 0;
}

static int nan_params_to_cmd(struct wifi_nan_params *params, char *cmd, size_t max_len)
{
	char *pos = cmd;
	char *end;

	if (!params || !cmd || max_len == 0) {
		wpa_printf(MSG_ERROR, "%s: Invalid parameters", __func__);
		return -EINVAL;
	}
	end = cmd + max_len;

	switch (params->op) {
	case WIFI_NAN_OP_START:
		return nan_cmd_append(&pos, end, "NAN_START");

	case WIFI_NAN_OP_STOP:
		return nan_cmd_append(&pos, end, "NAN_STOP");

	case WIFI_NAN_OP_SET:
		return nan_set_to_cmd(params, pos, end - pos);

	case WIFI_NAN_OP_UPDATE_CONF:
		return nan_cmd_append(&pos, end, "NAN_UPDATE_CONF");

	case WIFI_NAN_OP_STATUS:
		return nan_cmd_append(&pos, end, "NAN_STATUS");

	case WIFI_NAN_OP_PUBLISH:
		if ((params->publish.pbm & ~WIFI_NAN_PBM_VALID_MASK) != 0U) {
			wpa_printf(MSG_ERROR, "NAN publish: invalid PBM bitmap 0x%04x",
				   params->publish.pbm);
			return -EINVAL;
		}
		if (params->publish.ssi_len > sizeof(params->publish.ssi)) {
			return -EINVAL;
		}
		return nan_publish_to_cmd(params, &pos, end);

	case WIFI_NAN_OP_CANCEL_PUBLISH:
		return nan_cmd_append(&pos, end, "NAN_CANCEL_PUBLISH publish_id=%u",
				      (unsigned int)params->cancel_id);

	case WIFI_NAN_OP_UPDATE_PUBLISH:
		if (params->update_publish.ssi_len > sizeof(params->update_publish.ssi)) {
			return -EINVAL;
		}
		return nan_update_publish_to_cmd(params, &pos, end);

	case WIFI_NAN_OP_SUBSCRIBE:
		if ((params->subscribe.pbm & ~WIFI_NAN_PBM_VALID_MASK) != 0U) {
			wpa_printf(MSG_ERROR, "NAN subscribe: invalid PBM bitmap 0x%04x",
				   params->subscribe.pbm);
			return -EINVAL;
		}
		if (params->subscribe.ssi_len > sizeof(params->subscribe.ssi)) {
			return -EINVAL;
		}
		return nan_subscribe_to_cmd(params, &pos, end);

	case WIFI_NAN_OP_CANCEL_SUBSCRIBE:
		return nan_cmd_append(&pos, end, "NAN_CANCEL_SUBSCRIBE subscribe_id=%u",
				      (unsigned int)params->cancel_id);

	case WIFI_NAN_OP_TRANSMIT:
		if (params->transmit.ssi_len > sizeof(params->transmit.ssi)) {
			return -EINVAL;
		}
		return nan_transmit_to_cmd(params, &pos, end);

	case WIFI_NAN_OP_BOOTSTRAP:
		return nan_bootstrap_to_cmd(params, pos, end - pos, false);

	case WIFI_NAN_OP_BOOTSTRAP_RESET:
		return nan_bootstrap_to_cmd(params, pos, end - pos, true);

	default:
		wpa_printf(MSG_ERROR, "Unknown NAN action: %d", params->op);
		return -EINVAL;
	}

}

int supplicant_nan_cfg(const struct device *dev __unused, struct net_if *iface,
		       struct wifi_nan_params *params)
{
	int ret = 0;
	char *cmd = NULL;
	struct wpa_supplicant *wpa_s = get_wpa_s_handle(iface);

	if (wpa_s == NULL || params == NULL) {
		return -EINVAL;
	}

	cmd = os_zalloc(SUPPLICANT_NAN_CMD_BUF_SIZE);
	if (cmd == NULL) {
		return -ENOMEM;
	}

	/* leave two bytes: one for safety, one for null terminator */
	ret = nan_params_to_cmd(params, cmd, SUPPLICANT_NAN_CMD_BUF_SIZE - 2);
	if (ret) {
		goto out;
	}

	memset(params->resp, 0, sizeof(params->resp));
	if (zephyr_wpa_cli_cmd_resp_noprint(wpa_s->ctrl_conn, cmd, params->resp)) {
		ret = -ENOEXEC;
		goto out;
	}

	ret = 0;

out:
	forced_memzero(cmd, SUPPLICANT_NAN_CMD_BUF_SIZE);
	os_free(cmd);
	return ret;
}

#endif /* CONFIG_WIFI_NM_WPA_SUPPLICANT_NAN */

int supplicant_config_params(const struct device *dev __unused, struct net_if *iface,
			     struct wifi_config_params *params)
{
	struct wpa_supplicant *wpa_s;
	int ret = 0;

	k_mutex_lock(&wpa_supplicant_mutex, K_FOREVER);

	wpa_s = get_wpa_s_handle(iface);
	if (!wpa_s) {
		ret = -ENOENT;
		goto out;
	}

	if (params->type & WIFI_CONFIG_PARAM_OKC) {
		if (!wpa_cli_cmd_v("set okc %d", params->okc)) {
			ret = -EINVAL;
			wpa_printf(MSG_ERROR, "Failed to set OKC");
			goto out;
		}
		wpa_printf(MSG_DEBUG, "Set OKC: %d", params->okc);
	}

out:
	k_mutex_unlock(&wpa_supplicant_mutex);
	return ret;
}

#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_P2P
BUILD_ASSERT(sizeof(CONFIG_WIFI_NM_WPA_SUPPLICANT_P2P_DEVICE_NAME) - 1 <=
			WIFI_P2P_DEVICE_NAME_MAX_LEN,
			"CONFIG_WIFI_NM_WPA_SUPPLICANT_P2P_DEVICE_NAME too long");

static inline void extract_value(const char *src, char *dest, size_t dest_size)
{
	size_t i = 0;

	if (dest_size == 0) {
		return;
	}

	while (i < dest_size - 1 && src[i] != '\0' && src[i] != '\n') {
		dest[i] = src[i];
		i++;
	}
	dest[i] = '\0';
}

static void parse_peer_info_line(const char *line, struct wifi_p2p_device_info *info)
{
	const char *pos;

	if (strncmp(line, "device_name=", 12) == 0) {
		extract_value(line + 12, info->device_name, sizeof(info->device_name));
	} else if (strncmp(line, "pri_dev_type=", 13) == 0) {
		extract_value(line + 13, info->pri_dev_type_str, sizeof(info->pri_dev_type_str));
	} else if (strncmp(line, "level=", 6) == 0) {
		char *endptr;
		long val;

		pos = line + 6;
		val = strtol(pos, &endptr, 10);
		if (endptr != pos && val >= INT8_MIN && val <= INT8_MAX) {
			info->rssi = (int8_t)val;
		}
	} else if (strncmp(line, "config_methods=", 15) == 0) {
		char *endptr;
		long val;

		pos = line + 15;
		extract_value(pos, info->config_methods_str, sizeof(info->config_methods_str));

		if (pos[0] == '0' && (pos[1] == 'x' || pos[1] == 'X')) {
			val = strtol(pos, &endptr, 16);
		} else {
			val = strtol(pos, &endptr, 10);
		}
		if (endptr != pos && val >= 0 && val <= UINT16_MAX) {
			info->config_methods = (uint16_t)val;
		}
	} else if (strncmp(line, "manufacturer=", 13) == 0) {
		extract_value(line + 13, info->manufacturer, sizeof(info->manufacturer));
	} else if (strncmp(line, "model_name=", 11) == 0) {
		extract_value(line + 11, info->model_name, sizeof(info->model_name));
	}
}

static void parse_peer_info_response(const char *resp, const uint8_t *mac,
				     struct wifi_p2p_device_info *info)
{
	const char *line = resp;
	const char *next_line;

	memset(info, 0, sizeof(*info));

	if (mac != NULL) {
		memcpy(info->mac, mac, WIFI_MAC_ADDR_LEN);
	}

	while (line != NULL && *line != '\0') {
		if (*line == '\n') {
			line++;
			continue;
		}
		next_line = strchr(line, '\n');
		parse_peer_info_line(line, info);
		if (next_line != NULL) {
			line = next_line + 1;
		} else {
			break;
		}
	}
}

int supplicant_p2p_oper(const struct device *dev __unused, struct net_if *iface,
			struct wifi_p2p_params *params)
{
	struct wpa_supplicant *wpa_s =  get_wpa_s_handle(iface);
	char cmd_buf[P2P_CMD_BUF_SIZE];
	char resp_buf[P2P_RESP_BUF_SIZE];
	int ret = -1;
	const char *discovery_type_str = "";

	if (wpa_s == NULL || wpa_s->ctrl_conn == NULL) {
		wpa_printf(MSG_ERROR, "wpa_supplicant control interface not initialized");
		return -ENOTSUP;
	}

	switch (params->oper) {
	case WIFI_P2P_FIND:
		switch (params->discovery_type) {
		case WIFI_P2P_FIND_ONLY_SOCIAL:
			discovery_type_str = "type=social";
			break;
		case WIFI_P2P_FIND_PROGRESSIVE:
			discovery_type_str = "type=progressive";
			break;
		case WIFI_P2P_FIND_START_WITH_FULL:
		default:
			discovery_type_str = "";
			break;
		}

		if (params->timeout > 0) {
			if (strlen(discovery_type_str) > 0) {
				snprintk(cmd_buf, sizeof(cmd_buf), "P2P_FIND %u %s",
					 params->timeout, discovery_type_str);
			} else {
				snprintk(cmd_buf, sizeof(cmd_buf), "P2P_FIND %u",
					 params->timeout);
			}
		} else {
			if (strlen(discovery_type_str) > 0) {
				snprintk(cmd_buf, sizeof(cmd_buf), "P2P_FIND %s",
					 discovery_type_str);
			} else {
				snprintk(cmd_buf, sizeof(cmd_buf), "P2P_FIND");
			}
		}
		ret = zephyr_wpa_cli_cmd_resp_noprint(wpa_s->ctrl_conn, cmd_buf, resp_buf);
		if (ret < 0) {
			wpa_printf(MSG_ERROR, "P2P_FIND command failed: %d", ret);
			return -EIO;
		}
		ret = 0;
		break;

	case WIFI_P2P_STOP_FIND:
		snprintk(cmd_buf, sizeof(cmd_buf), "P2P_STOP_FIND");
		ret = zephyr_wpa_cli_cmd_resp_noprint(wpa_s->ctrl_conn, cmd_buf, resp_buf);
		if (ret < 0) {
			wpa_printf(MSG_ERROR, "P2P_STOP_FIND command failed: %d", ret);
			return -EIO;
		}
		ret = 0;
		break;

	case WIFI_P2P_PEER: {
		char addr[P2P_ADDR_SIZE];
		char cmd[P2P_CMD_SIZE];
		char peer_info[P2P_PEER_INFO_SIZE];
		char *pos;
		size_t len;
		uint16_t peer_idx = 0;
		uint8_t mac[WIFI_MAC_ADDR_LEN];
		struct net_eth_addr peer_mac;
		bool query_all_peers;

		if (params->peers == NULL) {
			wpa_printf(MSG_ERROR, "Peer info array not provided");
			return -EINVAL;
		}

		memcpy(&peer_mac, params->peer_addr, WIFI_MAC_ADDR_LEN);
		query_all_peers = net_eth_is_addr_broadcast(&peer_mac);

		if (query_all_peers == true) {
			snprintk(cmd_buf, sizeof(cmd_buf), "P2P_PEER FIRST");

			while (peer_idx < params->peer_count) {
				ret = zephyr_wpa_cli_cmd_resp_noprint(wpa_s->ctrl_conn,
								      cmd_buf, resp_buf);

				if (ret < 0 || resp_buf[0] == '\0' ||
				    strncmp(resp_buf, "FAIL", 4) == 0) {
					if (peer_idx == 0) {
						wpa_printf(MSG_DEBUG, "No P2P peers found");
					}
					break;
				}

				len = 0;
				pos = resp_buf;
				while (*pos != '\0' && *pos != '\n' && len < sizeof(addr) - 1) {
					addr[len++] = *pos++;
				}
				addr[len] = '\0';

				if (strncmp(addr, "00:00:00:00:00:00", 17) != 0 &&
				    sscanf(addr, "%hhx:%hhx:%hhx:%hhx:%hhx:%hhx",
					   &mac[0], &mac[1], &mac[2],
					   &mac[3], &mac[4], &mac[5]) ==
					   WIFI_MAC_ADDR_LEN) {

					snprintk(cmd, sizeof(cmd), "P2P_PEER %s", addr);
					ret = zephyr_wpa_cli_cmd_resp_noprint(
						wpa_s->ctrl_conn, cmd, peer_info);

					if (ret >= 0 &&
					    (!params->discovered_only ||
					     strstr(peer_info,
						    "[PROBE_REQ_ONLY]") == NULL)) {
						parse_peer_info_response(peer_info,
									 mac,
									 &params->peers[peer_idx]);
						peer_idx++;
					}
				}
				snprintk(cmd_buf, sizeof(cmd_buf), "P2P_PEER NEXT-%s", addr);
			}
			params->peer_count = peer_idx;
		} else {
			char addr_str[18];

			if (params->peer_count < 1) {
				wpa_printf(MSG_ERROR, "Peer count must be at least 1");
				return -EINVAL;
			}

			snprintk(addr_str, sizeof(addr_str), "%02x:%02x:%02x:%02x:%02x:%02x",
				 params->peer_addr[0], params->peer_addr[1], params->peer_addr[2],
				 params->peer_addr[3], params->peer_addr[4], params->peer_addr[5]);
			snprintk(cmd_buf, sizeof(cmd_buf), "P2P_PEER %s", addr_str);

			/* Use peer_info buffer for single peer query to avoid large resp_buf */
			ret = zephyr_wpa_cli_cmd_resp_noprint(wpa_s->ctrl_conn,
							      cmd_buf, peer_info);
			if (ret < 0) {
				wpa_printf(MSG_ERROR, "P2P_PEER command failed: %d", ret);
				return -EIO;
			}
			if (strncmp(peer_info, "FAIL", 4) == 0) {
				wpa_printf(MSG_ERROR, "Peer %s not found", addr_str);
				return -ENODEV;
			}
			parse_peer_info_response(peer_info, params->peer_addr,
						 &params->peers[0]);
			params->peer_count = 1;
		}
		ret = 0;
		break;
	}

	case WIFI_P2P_CONNECT: {
		char addr_str[18];
		const char *method_str = "";
		char freq_str[32] = "";
		const char *join_str = "";
		char persistent_str[32] = "";

		if (params == NULL) {
			wpa_printf(MSG_ERROR, "P2P connect params are NULL");
			return -EINVAL;
		}

		if ((params->connect.persistent_set)) {
			ret = zephyr_wpa_cli_cmd_resp_noprint(wpa_s->ctrl_conn,
					"SET persistent_reconnect 1", resp_buf);
			if (ret < 0) {
				wpa_printf(MSG_WARNING, "Failed to set persistent_reconnect");
			}
		}

		snprintk(addr_str, sizeof(addr_str), "%02x:%02x:%02x:%02x:%02x:%02x",
			 params->peer_addr[0], params->peer_addr[1], params->peer_addr[2],
			 params->peer_addr[3], params->peer_addr[4], params->peer_addr[5]);

		/* Add frequency parameter if specified */
		if (params->connect.freq > 0) {
			snprintk(freq_str, sizeof(freq_str), " freq=%u", params->connect.freq);
		}

		/* Add join parameter if specified */
		if (params->connect.join) {
			join_str = " join";
		}

		/* Add persistent parameter if specified */
		if (params->connect.persistent_set == true) {
			/* persistent without specific ID — wpa_supplicant picks the group */
			snprintk(persistent_str, sizeof(persistent_str), " persistent");
		}

		switch (params->connect.method) {
		case WIFI_P2P_METHOD_PBC:
			method_str = "pbc";
			snprintk(cmd_buf, sizeof(cmd_buf), "P2P_CONNECT %s %s go_intent=%d%s%s%s",
				 addr_str, method_str, params->connect.go_intent, freq_str,
				 join_str, persistent_str);
			break;
		case WIFI_P2P_METHOD_DISPLAY:
			method_str = "pin";
			snprintk(cmd_buf, sizeof(cmd_buf), "P2P_CONNECT %s %s go_intent=%d%s%s%s",
				 addr_str, method_str, params->connect.go_intent, freq_str,
				 join_str, persistent_str);
			break;
		case WIFI_P2P_METHOD_KEYPAD:
			if (params->connect.pin[0] == '\0') {
				wpa_printf(MSG_ERROR, "PIN required for keypad method");
				return -EINVAL;
			}
			snprintk(cmd_buf, sizeof(cmd_buf), "P2P_CONNECT %s %s go_intent=%d%s%s%s",
				 addr_str, params->connect.pin,
				 params->connect.go_intent, freq_str, join_str, persistent_str);
			break;
		default:
			wpa_printf(MSG_ERROR, "Unknown P2P connection method: %d",
				   params->connect.method);
			return -EINVAL;
		}

		ret = zephyr_wpa_cli_cmd_resp_noprint(wpa_s->ctrl_conn, cmd_buf, resp_buf);
		if (ret < 0) {
			wpa_printf(MSG_ERROR, "P2P_CONNECT command failed: %d", ret);
			return -EIO;
		}
		if (strncmp(resp_buf, "FAIL", 4) == 0) {
			wpa_printf(MSG_ERROR, "P2P connect failed: %s", resp_buf);
			return -ENODEV;
		}

		/* For DISPLAY method, capture the generated PIN from response */
		if (params->connect.method == WIFI_P2P_METHOD_DISPLAY) {
			size_t len = 0;
			char *pos = resp_buf;

			while (*pos == ' ' || *pos == '\t' || *pos == '\n') {
				pos++;
			}

			while (*pos != '\0' && *pos != '\n' && *pos != ' ' &&
			       len < WIFI_WPS_PIN_MAX_LEN) {
				params->connect.pin[len++] = *pos++;
			}
			params->connect.pin[len] = '\0';

			if (params->connect.pin[0] == '\0') {
				wpa_printf(MSG_ERROR, "P2P connect: No PIN returned");
				return -ENODEV;
			}
		}

		ret = 0;
		break;
	}

	case WIFI_P2P_GROUP_ADD: {
		int len = 0;

		if (params == NULL) {
			wpa_printf(MSG_ERROR, "P2P group add params are NULL");
			return -EINVAL;
		}

		if ((params->group_add.persistent_set)) {
			ret = zephyr_wpa_cli_cmd_resp_noprint(wpa_s->ctrl_conn,
					"SET persistent_reconnect 1",
					resp_buf);
			if (ret < 0) {
				wpa_printf(MSG_WARNING, "Failed to set persistent_reconnect");
			}
		}

		len = snprintk(cmd_buf, sizeof(cmd_buf), "P2P_GROUP_ADD");

		if (params->group_add.freq > 0) {
			len += snprintk(cmd_buf + len, sizeof(cmd_buf) - len, " freq=%d",
					params->group_add.freq);
		}

		if (params->group_add.persistent_set == true) {
			len += snprintk(cmd_buf + len, sizeof(cmd_buf) - len, " persistent");
		} else if (params->group_add.persistent >= 0) {
			/* Sanity check: verify the network exists before proceeding. */
			char check_cmd[64];

			snprintk(check_cmd, sizeof(check_cmd), "GET_NETWORK %d ssid",
				 params->group_add.persistent);
			ret = zephyr_wpa_cli_cmd_resp_noprint(wpa_s->ctrl_conn,
							      check_cmd, resp_buf);
			if (ret < 0 || strncmp(resp_buf, "FAIL", 4) == 0) {
				wpa_printf(MSG_ERROR,
					   "P2P persistent group %d does not exist",
					   params->group_add.persistent);
				return -ENOENT;
			}

			len += snprintk(cmd_buf + len, sizeof(cmd_buf) - len,
					" persistent=%d", params->group_add.persistent);
		}

		if (params->group_add.ht40 != 0) {
			len += snprintk(cmd_buf + len, sizeof(cmd_buf) - len, " ht40");
		}

		if (params->group_add.vht != 0) {
			len += snprintk(cmd_buf + len, sizeof(cmd_buf) - len, " vht");
		}

		if (params->group_add.he != 0) {
			len += snprintk(cmd_buf + len, sizeof(cmd_buf) - len, " he");
		}

		if (params->group_add.edmg != 0) {
			len += snprintk(cmd_buf + len, sizeof(cmd_buf) - len, " edmg");
		}

		if (params->group_add.go_bssid_length == WIFI_MAC_ADDR_LEN) {
			len += snprintk(cmd_buf + len, sizeof(cmd_buf) - len,
					" go_bssid=%02x:%02x:%02x:%02x:%02x:%02x",
					params->group_add.go_bssid[0],
					params->group_add.go_bssid[1],
					params->group_add.go_bssid[2],
					params->group_add.go_bssid[3],
					params->group_add.go_bssid[4],
					params->group_add.go_bssid[5]);
		}

		ret = zephyr_wpa_cli_cmd_resp_noprint(wpa_s->ctrl_conn, cmd_buf, resp_buf);
		if (ret < 0) {
			wpa_printf(MSG_ERROR, "P2P_GROUP_ADD command failed: %d", ret);
			return -EIO;
		}
		ret = 0;
		break;
	}

	case WIFI_P2P_GROUP_REMOVE:
		if (params == NULL) {
			wpa_printf(MSG_ERROR, "P2P group remove params are NULL");
			return -EINVAL;
		}

		if (params->group_remove.ifname[0] == '\0') {
			wpa_printf(MSG_ERROR, "Interface name required for P2P_GROUP_REMOVE");
			return -EINVAL;
		}

		snprintk(cmd_buf, sizeof(cmd_buf), "P2P_GROUP_REMOVE %s",
			 params->group_remove.ifname);

		ret = zephyr_wpa_cli_cmd_resp_noprint(wpa_s->ctrl_conn, cmd_buf, resp_buf);
		if (ret < 0) {
			wpa_printf(MSG_ERROR, "P2P_GROUP_REMOVE command failed: %d", ret);
			return -EIO;
		}
		ret = 0;
		break;

	case WIFI_P2P_INVITE: {
		char addr_str[18];
		int len = 0;

		if (params == NULL) {
			wpa_printf(MSG_ERROR, "P2P invite params are NULL");
			return -EINVAL;
		}

		snprintk(addr_str, sizeof(addr_str), "%02x:%02x:%02x:%02x:%02x:%02x",
			 params->invite.peer_addr[0], params->invite.peer_addr[1],
			 params->invite.peer_addr[2], params->invite.peer_addr[3],
			 params->invite.peer_addr[4], params->invite.peer_addr[5]);

		if (params->invite.type == WIFI_P2P_INVITE_PERSISTENT) {
			if (params->invite.persistent_id < 0) {
				wpa_printf(MSG_ERROR, "Persistent group ID required");
				return -EINVAL;
			}
			len = snprintk(cmd_buf, sizeof(cmd_buf), "P2P_INVITE persistent=%d peer=%s",
					params->invite.persistent_id, addr_str);

			if (params->invite.freq > 0) {
				len += snprintk(cmd_buf + len, sizeof(cmd_buf) - len, " freq=%d",
						params->invite.freq);
			}
		} else if (params->invite.type == WIFI_P2P_INVITE_GROUP) {
			if (params->invite.group_ifname[0] == '\0') {
				wpa_printf(MSG_ERROR, "Group interface name required");
				return -EINVAL;
			}
			len = snprintk(cmd_buf, sizeof(cmd_buf), "P2P_INVITE group=%s peer=%s",
					params->invite.group_ifname, addr_str);

			if (params->invite.freq > 0) {
				len += snprintk(cmd_buf + len, sizeof(cmd_buf) - len, " freq=%d",
						params->invite.freq);
			}

			if (params->invite.go_dev_addr_length == WIFI_MAC_ADDR_LEN) {
				len += snprintk(cmd_buf + len, sizeof(cmd_buf) - len,
						" go_dev_addr=%02x:%02x:%02x:%02x:%02x:%02x",
						params->invite.go_dev_addr[0],
						params->invite.go_dev_addr[1],
						params->invite.go_dev_addr[2],
						params->invite.go_dev_addr[3],
						params->invite.go_dev_addr[4],
						params->invite.go_dev_addr[5]);
			}
		} else {
			wpa_printf(MSG_ERROR, "Invalid invite type: %d", params->invite.type);
			return -EINVAL;
		}

		ret = zephyr_wpa_cli_cmd_resp_noprint(wpa_s->ctrl_conn, cmd_buf, resp_buf);
		if (ret < 0) {
			wpa_printf(MSG_ERROR, "P2P_INVITE command failed: %d", ret);
			return -EIO;
		}
		ret = 0;
		break;
	}

	case WIFI_P2P_POWER_SAVE:
		snprintk(cmd_buf, sizeof(cmd_buf), "P2P_SET ps %d", params->power_save ? 1 : 0);
		ret = zephyr_wpa_cli_cmd_resp_noprint(wpa_s->ctrl_conn, cmd_buf, resp_buf);
		if (ret < 0) {
			wpa_printf(MSG_ERROR, "p2p_set ps command failed: %d", ret);
			return -EIO;
		}
		if (strncmp(resp_buf, "FAIL", 4) == 0) {
			wpa_printf(MSG_ERROR, "p2p_set ps command returned FAIL");
			return -EIO;
		}
		ret = 0;
		break;

	case WIFI_P2P_LIST_NETWORKS: {
		if (params->list_networks.buf == NULL ||
		    params->list_networks.buf_size == 0) {
			wpa_printf(MSG_ERROR,
				   "P2P list_networks: buffer not provided");
			return -EINVAL;
		}

		ret = zephyr_wpa_cli_cmd_resp_noprint(wpa_s->ctrl_conn,
						      "LIST_NETWORKS",
						      params->list_networks.buf);
		if (ret < 0) {
			wpa_printf(MSG_ERROR, "LIST_NETWORKS command failed");
			return -EIO;
		}
		if (strncmp(params->list_networks.buf, "FAIL", 4) == 0) {
			wpa_printf(MSG_ERROR, "LIST_NETWORKS returned FAIL");
			return -EIO;
		}
		ret = 0;
		break;
	}

	case WIFI_P2P_PERSISTENT_REMOVE: {
		if (params->persistent_remove.id == -1) {
			/* Remove ALL saved networks */
			snprintk(cmd_buf, sizeof(cmd_buf), "REMOVE_NETWORK all");
			ret = zephyr_wpa_cli_cmd_resp_noprint(wpa_s->ctrl_conn,
							      cmd_buf, resp_buf);
			if (ret < 0) {
				wpa_printf(MSG_ERROR,
					   "REMOVE_NETWORK all command failed: %d", ret);
				return -EIO;
			}
			if (strncmp(resp_buf, "FAIL", 4) == 0) {
				wpa_printf(MSG_ERROR,
					   "REMOVE_NETWORK all returned FAIL");
				return -EIO;
			}
		} else if (params->persistent_remove.id >= 0) {
			/*
			 * Sanity check: use GET_NETWORK <id> ssid to verify
			 * the network exists before attempting removal.
			 * wpa_supplicant returns "FAIL" if the ID is unknown.
			 */
			snprintk(cmd_buf, sizeof(cmd_buf), "GET_NETWORK %d ssid",
				 params->persistent_remove.id);
			ret = zephyr_wpa_cli_cmd_resp_noprint(wpa_s->ctrl_conn,
							      cmd_buf, resp_buf);
			if (ret < 0) {
				wpa_printf(MSG_ERROR,
					   "GET_NETWORK %d ssid command failed: %d",
					   params->persistent_remove.id, ret);
				return -EIO;
			}
			if (strncmp(resp_buf, "FAIL", 4) == 0) {
				wpa_printf(MSG_ERROR,
					   "P2P persistent_remove: network ID %d not found",
					   params->persistent_remove.id);
				return -ENOENT;
			}

			/* Network exists, proceed with removal */
			snprintk(cmd_buf, sizeof(cmd_buf), "REMOVE_NETWORK %d",
				 params->persistent_remove.id);
			ret = zephyr_wpa_cli_cmd_resp_noprint(wpa_s->ctrl_conn,
							      cmd_buf, resp_buf);
			if (ret < 0) {
				wpa_printf(MSG_ERROR,
					   "REMOVE_NETWORK %d command failed: %d",
					   params->persistent_remove.id, ret);
				return -EIO;
			}
			if (strncmp(resp_buf, "FAIL", 4) == 0) {
				wpa_printf(MSG_ERROR,
					   "REMOVE_NETWORK %d returned FAIL",
					   params->persistent_remove.id);
				return -EIO;
			}
		} else {
			wpa_printf(MSG_ERROR,
				   "P2P persistent_remove: invalid id %d",
				   params->persistent_remove.id);
			return -EINVAL;
		}
		ret = 0;
		break;
	}
	case WIFI_P2P_SET_DEV_NAME: {
		const char *device_name = WIFI_P2P_DEVICE_NAME;

		if (!wpa_s->global->p2p) {
			wpa_printf(MSG_ERROR, "P2P_SET_DEV_NAME command failed");
			return -EIO;
		}
		if (strlen(params->device_name) > 0) {
			device_name = params->device_name;
		}
		os_free(wpa_s->conf->device_name);
		wpa_s->conf->device_name = os_strdup(device_name);
		if (wpa_s->conf->device_name == NULL) {
			return -ENOMEM;
		}
		wpa_s->conf->changed_parameters |= CFG_CHANGED_DEVICE_NAME;
		wpa_supplicant_update_config(wpa_s);
		ret = 0;
		break;
	}
	case WIFI_P2P_STATUS: {
		snprintk(cmd_buf, sizeof(cmd_buf), "P2P_STATUS");
		if (params->status.buf == NULL ||
		    params->status.buf_size < WIFI_P2P_STATUS_BUF_SIZE) {
			wpa_printf(MSG_ERROR,
				   "P2P_STATUS: buffer missing or too small (%zu < %d)",
				   params->status.buf_size, WIFI_P2P_STATUS_BUF_SIZE);
			return -EINVAL;
		}
		ret = zephyr_wpa_cli_cmd_resp_noprint(wpa_s->ctrl_conn,
						      cmd_buf, params->status.buf);
		if (ret < 0) {
			wpa_printf(MSG_ERROR, "P2P_STATUS command failed: %d", ret);
			return -EIO;
		}
		ret = 0;
		break;
	}

	default:
		wpa_printf(MSG_ERROR, "Unknown P2P operation: %d", params->oper);
		ret = -EINVAL;
		break;
	}

	return ret;
}
#endif /* CONFIG_WIFI_NM_WPA_SUPPLICANT_P2P */

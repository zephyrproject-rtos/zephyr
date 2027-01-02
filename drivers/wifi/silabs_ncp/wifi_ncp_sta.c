/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Silicon Laboratories Inc.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Station mode: commands sent to the network processor on the management
 * endpoint and handling of its confirmations and indications.
 */

#include <string.h>

#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/wifi_utils.h>
#include <zephyr/sys/byteorder.h>

#include "wifi_ncp.h"
#include "wifi_ncp_scan.h"
#include "wifi_ncp_sta.h"

/* After wifi_ncp.h, which brings the types of the supplicant */
#include <common/eapol_common.h>
#include <common/ieee802_11_common.h>

LOG_MODULE_DECLARE(wifi_silabs_ncp, CONFIG_WIFI_LOG_LEVEL);

/* Echoed by the TX status of the last EAPOL frame */
#define WIFI_NCP_EAPOL_TOKEN 1

/* The co-processor lost the connection: a join frame with an error status
 * comes without request.
 */
static void wifi_ncp_disconnected(const struct device *dev, uint16_t status, const uint8_t *payload,
				  size_t len)
{
	struct wifi_ncp_data *data = dev->data;
	struct wifi_ncp_sta *sta = &data->sta;
	union wpa_event_data event;
	struct ieee80211_mgmt mgmt;

	LOG_INF("%s: disconnected: 0x%04x", dev->name, status);
	net_if_dormant_on(data->iface);

	if (data->supp.if_ctx == NULL || data->supp.cb.deauth == NULL) {
		return;
	}

	(void)memset(&event, 0, sizeof(event));
	event.deauth_info.addr = sta->bssid;
	if (status == WIFI_NCP_STATUS_DEAUTH_FROM_AP && len >= 1) {
		event.deauth_info.reason_code = payload[0];
	} else {
		event.deauth_info.reason_code = WLAN_REASON_UNSPECIFIED;
	}
	event.deauth_info.locally_generated = (status == WIFI_NCP_STATUS_DEAUTH_FROM_SUPPLICANT);
	/* driver_zephyr.c reads the BSSID from the frame */
	(void)memset(&mgmt, 0, sizeof(mgmt));
	(void)memcpy(mgmt.bssid, sta->bssid, NET_ETH_ADDR_LEN);
	data->supp.cb.deauth(data->supp.if_ctx, &event, &mgmt);
}

/* Report a failed join to the supplicant */
static void wifi_ncp_join_rejected(const struct device *dev, uint16_t status_code)
{
	struct wifi_ncp_data *data = dev->data;
	struct wifi_ncp_sta *sta = &data->sta;
	union wpa_event_data event;

	if (data->supp.if_ctx == NULL || data->supp.cb.assoc_resp == NULL) {
		return;
	}

	(void)memset(&event, 0, sizeof(event));
	event.assoc_reject.bssid = sta->bssid;
	event.assoc_reject.status_code = status_code;
	data->supp.cb.assoc_resp(data->supp.if_ctx, &event, status_code);
}

/* Deferred confirmation of the join. The result is reported to the
 * supplicant, which then runs the key exchange. Once associated, the same
 * frame reports the loss of the connection.
 */
void wifi_ncp_join_status(const struct device *dev, const struct wifi_ncp_nwp_hdr *hdr,
			  const uint8_t *payload, size_t len)
{
	struct wifi_ncp_data *data = dev->data;
	struct wifi_ncp_sta *sta = &data->sta;
	union wpa_event_data event;
	enum wifi_ncp_sta_state state;
	enum wifi_frequency_bands band = wifi_utils_chan_to_band(sta->channel);
	uint16_t status = wifi_ncp_nwp_status(hdr);

	(void)k_mutex_lock(&sta->lock, K_FOREVER);
	state = sta->state;
	if (state == WIFI_NCP_STA_JOINING && status != WIFI_NCP_STATUS_JOIN_SAE_TRIGGER) {
		sta->state = (status == 0) ? WIFI_NCP_STA_ASSOCIATED : WIFI_NCP_STA_IDLE;
	} else if (state == WIFI_NCP_STA_ASSOCIATED && status != 0) {
		sta->state = WIFI_NCP_STA_IDLE;
	}
	(void)k_mutex_unlock(&sta->lock);

	if (state == WIFI_NCP_STA_ASSOCIATED && status != 0) {
		wifi_ncp_disconnected(dev, status, payload, len);
		return;
	}

	if (data->supp.if_ctx == NULL || data->supp.cb.assoc_resp == NULL) {
		return;
	}

	(void)memset(&event, 0, sizeof(event));
	if (state != WIFI_NCP_STA_JOINING) {
		LOG_WRN("%s: unexpected join status 0x%04x", dev->name, status);
	} else if (status == WIFI_NCP_STATUS_JOIN_SAE_TRIGGER) {
		/* The co-processor waits for the supplicant to authenticate;
		 * the join goes on once WIFI_NCP_CMD_SAE_CONFIRM_SUCCESS is
		 * sent and is confirmed later.
		 */
		LOG_INF("%s: SAE authentication requested", dev->name);
		if (data->supp.cb.ext_auth_req == NULL) {
			LOG_ERR("%s: the supplicant cannot authenticate", dev->name);
			return;
		}
		event.external_auth.action = EXT_AUTH_START;
		event.external_auth.bssid = sta->bssid;
		event.external_auth.ssid = sta->ssid;
		event.external_auth.ssid_len = sta->ssid_len;
		event.external_auth.key_mgmt_suite = RSN_AUTH_KEY_MGMT_SAE;
		data->supp.cb.ext_auth_req(data->supp.if_ctx, &event);
	} else if (status == 0) {
		LOG_INF("%s: associated", dev->name);
		event.assoc_info.addr = sta->bssid;
		event.assoc_info.req_ies = sta->wpa_ie;
		event.assoc_info.req_ies_len = sta->wpa_ie_len;
		event.assoc_info.freq = wifi_utils_chan_to_freq(band, sta->channel);
		/* No key exchange on an open network */
		event.assoc_info.authorized = (sta->key_mgmt == WPA_KEY_MGMT_NONE) ? 1 : 0;
		data->supp.cb.assoc_resp(data->supp.if_ctx, &event, WLAN_STATUS_SUCCESS);
	} else {
		LOG_WRN("%s: join failed: 0x%04x", dev->name, status);
		wifi_ncp_join_rejected(dev, WLAN_STATUS_UNSPECIFIED_FAILURE);
	}
}

/* Only the last EAPOL frame of the handshake is reported, not used yet */
void wifi_ncp_tx_status(const struct device *dev, const struct wifi_ncp_nwp_hdr *hdr,
			const uint8_t *frame, size_t len)
{
	ARG_UNUSED(frame);
	ARG_UNUSED(len);

	LOG_INF("%s: TX status: subtype 0x%02x, token 0x%04x", dev->name, hdr->sta_id,
		wifi_ncp_nwp_status(hdr));
}

/* The key installation is confirmed only when it fails */
void wifi_ncp_set_keys_failed(const struct device *dev, const struct wifi_ncp_nwp_hdr *hdr,
			      const uint8_t *frame, size_t len)
{
	ARG_UNUSED(frame);
	ARG_UNUSED(len);

	LOG_ERR("%s: set key failed: 0x%04x", dev->name,
		wifi_ncp_nwp_status(hdr));
}

/* Authentication frame of the SAE exchange, for the supplicant */
void wifi_ncp_auth_rx(const struct device *dev, const struct wifi_ncp_nwp_hdr *hdr,
		      const uint8_t *frame, size_t len)
{
	struct wifi_ncp_data *data = dev->data;
	enum wifi_frequency_bands band = wifi_utils_chan_to_band(data->sta.channel);

	ARG_UNUSED(hdr);

	if (data->supp.if_ctx != NULL && data->supp.cb.mgmt_rx != NULL) {
		data->supp.cb.mgmt_rx(data->supp.if_ctx, (char *)frame, len,
				      wifi_utils_chan_to_freq(band, data->sta.channel), 0);
	}
}

/* Describe the selected BSS to the co-processor, from the beacon kept during
 * the scan. This is what the WiseConnect management interface appends to the
 * join request.
 */
static void wifi_ncp_join_ap_info(struct wifi_ncp_join_ap_info *info,
				  const struct wifi_ncp_scan_entry *entry, uint8_t sec_mode)
{
	const uint8_t *ie;
	struct wpa_ie_data rsn;

	(void)memset(info, 0, sizeof(*info));
	info->channel = entry->channel;
	info->sec_mode = sec_mode;
	(void)memcpy(info->bssid, entry->bssid, NET_ETH_ADDR_LEN);
	info->beacon_interval = entry->beacon_int;
	info->capability_info = entry->caps;
	info->ap_rrm_capable = ((entry->caps & WLAN_CAPABILITY_RADIO_MEASUREMENT) != 0) ? 1 : 0;

	ie = get_ie(entry->ie, entry->ie_len, WLAN_EID_SSID);
	if (ie != NULL && ie[1] < sizeof(info->ssid)) {
		info->ssid_len = ie[1];
		(void)memcpy(info->ssid, &ie[2], ie[1]);
	}
	ie = get_ie(entry->ie, entry->ie_len, WLAN_EID_SUPP_RATES);
	if (ie != NULL) {
		info->rates_len = MIN(ie[1], WIFI_NCP_RATES_LEN);
		(void)memcpy(info->rates, &ie[2], info->rates_len);
	}
	ie = get_ie(entry->ie, entry->ie_len, WLAN_EID_EXT_SUPP_RATES);
	if (ie != NULL) {
		info->ext_rates_len = MIN(ie[1], WIFI_NCP_RATES_LEN);
		(void)memcpy(info->ext_rates, &ie[2], info->ext_rates_len);
	}
	ie = get_ie(entry->ie, entry->ie_len, WLAN_EID_HT_CAP);
	if (ie != NULL && 2 + ie[1] <= sizeof(info->ht_cap_ie)) {
		(void)memcpy(info->ht_cap_ie, ie, 2 + ie[1]);
		info->ht_cap_present = 1;
	}
	ie = get_vendor_ie(entry->ie, entry->ie_len, WMM_IE_VENDOR_TYPE);
	if (ie != NULL) {
		info->qos_enable = 1;
	}
	ie = get_ie(entry->ie, entry->ie_len, WLAN_EID_RSN);
	if (ie != NULL && wpa_parse_wpa_ie_rsn(ie, 2 + ie[1], &rsn) == 0) {
		/* Cipher suite selector of the group cipher */
		if ((rsn.group_cipher & WPA_CIPHER_CCMP) != 0) {
			info->group_cipher = RSN_CIPHER_SUITE_CCMP & 0xff;
		} else if ((rsn.group_cipher & WPA_CIPHER_TKIP) != 0) {
			info->group_cipher = RSN_CIPHER_SUITE_TKIP & 0xff;
		}
		info->mfpc = ((rsn.capabilities & WPA_CAPABILITY_MFPC) != 0) ? 1 : 0;
	}
	ie = get_ie(entry->ie, entry->ie_len, WLAN_EID_VHT_CAP);
	info->vht_capable = (ie != NULL) ? 1 : 0;
	ie = get_ie_ext(entry->ie, entry->ie_len, WLAN_EID_EXT_HE_CAPABILITIES);
	info->he_capable = (ie != NULL) ? 1 : 0;
}

static uint8_t wifi_ncp_security_type(unsigned int key_mgmt)
{
	if ((key_mgmt & WPA_KEY_MGMT_SAE) != 0) {
		return WIFI_NCP_SEC_WPA3;
	}
	if ((key_mgmt & (WPA_KEY_MGMT_PSK | WPA_KEY_MGMT_PSK_SHA256)) != 0) {
		return WIFI_NCP_SEC_WPA2;
	}
	return WIFI_NCP_SEC_OPEN;
}

/* Load the RSN element of the association request, then join. The join is
 * confirmed later, once the co-processor has authenticated and associated.
 */
int wifi_ncp_sta_associate(void *if_priv, struct wpa_driver_associate_params *params)
{
	const struct device *dev = if_priv;
	struct wifi_ncp_data *data = dev->data;
	struct wifi_ncp_sta *sta = &data->sta;
	struct wifi_ncp_nwp_hdr load_hdr = {.command_id = WIFI_NCP_CMD_LOAD_IE_INFO};
	struct wifi_ncp_nwp_hdr join_hdr = {.command_id = WIFI_NCP_CMD_JOIN};
	struct wifi_ncp_join_ap_info *ap_info = (struct wifi_ncp_join_ap_info *)sta->scratch;
	const struct wifi_ncp_scan_entry *entry = NULL;
	struct wifi_ncp_load_ie_req load = { };
	struct wifi_ncp_join_req join = { };
	int ret;

	if (params->bssid == NULL || params->ssid == NULL ||
	    params->ssid_len > WIFI_SSID_MAX_LEN || params->wpa_ie_len > WIFI_NCP_WPA_IE_MAX) {
		return -EINVAL;
	}

	(void)k_mutex_lock(&sta->lock, K_FOREVER);
	if (sta->state != WIFI_NCP_STA_IDLE) {
		(void)k_mutex_unlock(&sta->lock);
		return -EBUSY;
	}
	for (size_t i = 0; i < ARRAY_SIZE(sta->scan); i++) {
		if (sta->scan[i].used &&
		    memcmp(sta->scan[i].bssid, params->bssid, NET_ETH_ADDR_LEN) == 0) {
			entry = &sta->scan[i];
			break;
		}
	}
	if (entry == NULL) {
		(void)k_mutex_unlock(&sta->lock);
		LOG_ERR("%s: BSS not found in the scan results", dev->name);
		return -ENOENT;
	}

	(void)memcpy(sta->bssid, params->bssid, NET_ETH_ADDR_LEN);
	(void)memcpy(sta->ssid, params->ssid, params->ssid_len);
	sta->ssid_len = params->ssid_len;
	sta->channel = entry->channel;
	sta->beacon_int = entry->beacon_int;
	sta->key_mgmt = params->key_mgmt_suite;
	sta->wpa_ie_len = params->wpa_ie_len;
	if (params->wpa_ie_len > 0) {
		(void)memcpy(sta->wpa_ie, params->wpa_ie, params->wpa_ie_len);
	}

	load.frame_type = WIFI_NCP_IE_ASSOC_REQ;
	load.ie_len = MIN(params->wpa_ie_len, WIFI_NCP_IE_MAX);
	(void)memcpy(load.ie, params->wpa_ie, load.ie_len);

	join.security_type = wifi_ncp_security_type(params->key_mgmt_suite);
	/* Management frame protection, as the host SDK asks for it on WPA3.
	 * WPA2 is left as it is until it is validated with the bitmap.
	 */
	if ((params->key_mgmt_suite & WPA_KEY_MGMT_SAE) != 0) {
		if (params->mgmt_frame_protection == MGMT_FRAME_PROTECTION_REQUIRED) {
			join.join_feature_bitmap |= WIFI_NCP_JOIN_MFP_REQUIRED;
		} else if (params->mgmt_frame_protection == MGMT_FRAME_PROTECTION_OPTIONAL) {
			join.join_feature_bitmap |= WIFI_NCP_JOIN_MFP_CAPABLE;
		}
	}
	join.power_level = WIFI_NCP_TX_POWER_MAX;
	(void)memcpy(join.ssid, params->ssid, params->ssid_len);
	join.ssid_len = params->ssid_len;
	join.listen_interval_multiplier = WIFI_NCP_LISTEN_INTERVAL_MULTIPLIER_DEFAULT;
	join.vap_id = WIFI_NCP_STA_MODE;
	(void)memcpy(join.join_bssid, params->bssid, NET_ETH_ADDR_LEN);
	join.vif_type = WIFI_NCP_VIF_STA;
	(void)memcpy(join.bssid, params->bssid, NET_ETH_ADDR_LEN);
	join.wps_session = WIFI_NCP_WPS_SESSION_DISABLE;
	join.sae_pmksa_caching = WIFI_NCP_SAE_PMKSA_CACHING_DISABLE;
	wifi_ncp_join_ap_info(ap_info, entry, join.security_type);
	sta->state = WIFI_NCP_STA_JOINING;
	(void)k_mutex_unlock(&sta->lock);

	ret = wifi_ncp_nwp_send(dev, &load_hdr, &load, sizeof(load), NULL, 0);
	if (ret == 0) {
		ret = wifi_ncp_nwp_send(dev, &join_hdr, &join, sizeof(join), ap_info,
					sizeof(*ap_info));
	}
	if (ret != 0) {
		(void)k_mutex_lock(&sta->lock, K_FOREVER);
		sta->state = WIFI_NCP_STA_IDLE;
		(void)k_mutex_unlock(&sta->lock);
	}

	return ret;
}

/* Leave the network, or give up joining it */
static int wifi_ncp_sta_disconnect(const struct device *dev)
{
	struct wifi_ncp_data *data = dev->data;
	struct wifi_ncp_sta *sta = &data->sta;
	struct wifi_ncp_nwp_hdr hdr = {.command_id = WIFI_NCP_CMD_DISCONNECT};
	struct wifi_ncp_disconnect_req req;
	int ret;

	(void)k_mutex_lock(&sta->lock, K_FOREVER);
	sta->state = WIFI_NCP_STA_IDLE;
	(void)k_mutex_unlock(&sta->lock);
	net_if_dormant_on(data->iface);

	(void)memset(&req, 0, sizeof(req));
	req.mode_flag = WIFI_NCP_STA_MODE;
	req.host_initiated = WIFI_NCP_DISCONNECT_FROM_HOST;
	ret = wifi_ncp_nwp_cmd(dev, &hdr, &req, sizeof(req), NULL, 0, NULL, NULL);
	if (ret > 0) {
		/* Not connected, for instance */
		LOG_DBG("%s: disconnect: 0x%04x", dev->name, ret);
		ret = 0;
	}

	return ret;
}

int wifi_ncp_sta_deauthenticate(void *if_priv, const char *addr, unsigned short reason_code)
{
	ARG_UNUSED(addr);
	ARG_UNUSED(reason_code);

	return wifi_ncp_sta_disconnect(if_priv);
}

int wifi_ncp_sta_set_key(void *if_priv, const unsigned char *ifname, enum wpa_alg alg,
			 const unsigned char *addr, int key_idx, int set_tx,
			 const unsigned char *seq, size_t seq_len, const unsigned char *key,
			 size_t key_len, enum key_flag flags)
{
	const struct device *dev = if_priv;
	struct wifi_ncp_nwp_hdr hdr = {.command_id = WIFI_NCP_CMD_SET_KEYS};
	struct wifi_ncp_set_keys_req keys;

	ARG_UNUSED(ifname);
	ARG_UNUSED(addr);
	ARG_UNUSED(set_tx);
	ARG_UNUSED(seq);
	ARG_UNUSED(seq_len);

	/* Key removal is implied by the disconnection */
	if (alg == WPA_ALG_NONE) {
		return 0;
	}
	/* Before the last frame of the handshake, the supplicant offers the
	 * pairwise key for reception only. The co-processor installs a key for
	 * both directions and would encrypt that frame: wait for the final
	 * installation, which follows the frame, as the host SDK does.
	 */
	if ((flags & KEY_FLAG_NEXT) != 0) {
		return 0;
	}
	if (key == NULL || key_len > WIFI_NCP_KEY_MAX_LEN || alg > 0xf) {
		return -EINVAL;
	}

	(void)memset(&keys, 0, sizeof(keys));
	/* The high nibble is the algorithm, aligned with enum wpa_alg */
	keys.type = alg << 4;
	if ((flags & KEY_FLAG_PAIRWISE) != 0) {
		keys.type |= WIFI_NCP_KEY_PTK;
	} else {
		keys.type |= WIFI_NCP_KEY_GTK;
	}
	/* The key is installed, not only stored, whatever set_tx says: the
	 * group key of a station is installed too.
	 */
	keys.key_id = WIFI_NCP_KEY_INSTALL | (key_idx & 0x3);
	(void)memcpy(keys.key, key, key_len);
	keys.key_len = key_len;
	hdr.iface = WIFI_NCP_STA_MODE;

	/* The network processor answers only to report a failure */
	return wifi_ncp_nwp_send(dev, &hdr, &keys, sizeof(keys), NULL, 0);
}

/* The supplicant opens the port once the key exchange is over */
int wifi_ncp_sta_set_supp_port(void *if_priv, int authorized, char *bssid)
{
	const struct device *dev = if_priv;
	struct wifi_ncp_data *data = dev->data;

	ARG_UNUSED(bssid);

	if (authorized != 0) {
		LOG_INF("%s: connected", dev->name);
		net_if_dormant_off(data->iface);
	} else {
		net_if_dormant_on(data->iface);
	}

	return 0;
}

/* The last EAPOL-Key frame of a handshake carries a MIC and the Secure bit
 * without requesting an acknowledgment: message 4 of the 4-way handshake,
 * message 2 of the group key handshake.
 */
static bool wifi_ncp_eapol_is_last(unsigned short proto, const uint8_t *buf, size_t len)
{
	const struct ieee802_1x_hdr *hdr = (const struct ieee802_1x_hdr *)buf;
	const struct wpa_eapol_key *key = (const struct wpa_eapol_key *)(hdr + 1);
	uint16_t key_info;

	if (proto != ETH_P_EAPOL || len < sizeof(*hdr) + sizeof(*key) ||
	    hdr->type != IEEE802_1X_TYPE_EAPOL_KEY) {
		return false;
	}
	key_info = WPA_GET_BE16(key->key_info);

	return (key_info & (WPA_KEY_INFO_MIC | WPA_KEY_INFO_SECURE | WPA_KEY_INFO_ACK)) ==
	       (WPA_KEY_INFO_MIC | WPA_KEY_INFO_SECURE);
}

/* EAPOL frames go to the co-processor as Ethernet frames, on the management
 * endpoint. Nothing confirms them, except the last one of a handshake: its
 * transmission is reported by a TX status, asked for with a flag and a token
 * in the extended descriptor.
 */
int wifi_ncp_sta_tx_control_port(void *if_priv, const unsigned char *dest, unsigned short proto,
				 const unsigned char *buf, size_t len, int no_encrypt)
{
	const struct device *dev = if_priv;
	struct wifi_ncp_data *data = dev->data;
	struct wifi_ncp_nwp_hdr hdr = { .command_id = WIFI_NCP_CMD_SEND_MAC_FRAME };
	struct net_linkaddr *own = net_if_get_link_addr(data->iface);
	struct {
		uint32_t token;
		struct net_eth_hdr eth;
	} __packed head;
	const void *head_ptr = &head.eth;
	size_t head_len = sizeof(head.eth);

	ARG_UNUSED(no_encrypt);

	if (own == NULL || own->len != NET_ETH_ADDR_LEN) {
		return -EINVAL;
	}

	(void)memcpy(head.eth.dst.addr, dest, NET_ETH_ADDR_LEN);
	(void)memcpy(head.eth.src.addr, own->addr, NET_ETH_ADDR_LEN);
	head.eth.type = sys_cpu_to_be16(proto);
	if (wifi_ncp_eapol_is_last(proto, buf, len)) {
		hdr.flags |= WIFI_NCP_NWP_FLAG_CONFIRM;
		hdr.ext_desc_size = sizeof(head.token);
		head.token = sys_cpu_to_le32(WIFI_NCP_EAPOL_TOKEN);
		head_ptr = &head;
		head_len = sizeof(head);
	}

	return wifi_ncp_nwp_send(dev, &hdr, head_ptr, head_len, buf, len);
}

/* The signal level is not reported by the co-processor */
int wifi_ncp_sta_signal_poll(void *if_priv, struct wpa_signal_info *si, unsigned char *bssid)
{
	const struct device *dev = if_priv;
	struct wifi_ncp_data *data = dev->data;
	struct wifi_ncp_sta *sta = &data->sta;

	(void)memset(si, 0, sizeof(*si));
	si->frequency = wifi_utils_chan_to_freq(wifi_utils_chan_to_band(sta->channel),
						sta->channel);
	si->current_noise = -95;
	si->data.signal = 0;
	if (bssid != NULL) {
		(void)memcpy(bssid, sta->bssid, NET_ETH_ADDR_LEN);
	}

	return 0;
}

int wifi_ncp_sta_get_conn_info(void *if_priv, struct wpa_conn_info *info)
{
	const struct device *dev = if_priv;
	struct wifi_ncp_data *data = dev->data;

	(void)memset(info, 0, sizeof(*info));
	info->beacon_interval = data->sta.beacon_int;

	return 0;
}

/* Authentication frames built by the supplicant for the SAE exchange. The
 * co-processor is told before the commit is sent, and the confirmation of the
 * transmission is reported as an acknowledgment. The descriptors are filled
 * as in the captures of the host SDK.
 */
int wifi_ncp_sta_send_mlme(void *if_priv, const u8 *data_buf, size_t data_len, int noack,
			   unsigned int freq, int no_cck, int offchanok, unsigned int wait_time,
			   int cookie)
{
	const struct device *dev = if_priv;
	struct wifi_ncp_data *data = dev->data;
	struct wifi_ncp_nwp_hdr tx_hdr = {
		.command_id = WIFI_NCP_CMD_SEND_MAC_FRAME,
		.mgmt_hdr_len = IEEE80211_HDRLEN,
		.frame_info = 1,
	};
	struct wifi_ncp_nwp_hdr commit_hdr = {
		.command_id = WIFI_NCP_CMD_SAE_COMMIT_STATUS,
		.frame_info = 1,
	};
	const struct ieee80211_mgmt *mgmt = (const struct ieee80211_mgmt *)data_buf;
	uint8_t commit = WIFI_NCP_SAE_COMMIT_TRUE;
	uint16_t fc;
	int ret;

	ARG_UNUSED(noack);
	ARG_UNUSED(freq);
	ARG_UNUSED(no_cck);
	ARG_UNUSED(offchanok);
	ARG_UNUSED(wait_time);
	ARG_UNUSED(cookie);

	if (data_len < IEEE80211_HDRLEN + sizeof(mgmt->u.auth)) {
		return -EINVAL;
	}
	fc = sys_le16_to_cpu(mgmt->frame_control);
	if (WLAN_FC_GET_TYPE(fc) != WLAN_FC_TYPE_MGMT ||
	    WLAN_FC_GET_STYPE(fc) != WLAN_FC_STYPE_AUTH) {
		LOG_WRN("%s: only authentication frames can be sent", dev->name);
		return -ENOTSUP;
	}

	if (sys_le16_to_cpu(mgmt->u.auth.auth_transaction) == 1) {
		ret = wifi_ncp_nwp_send(dev, &commit_hdr, &commit, sizeof(commit), NULL, 0);
		if (ret != 0) {
			LOG_ERR("%s: SAE commit status failed: %d", dev->name, ret);
			return -EIO;
		}
	}

	ret = wifi_ncp_nwp_send(dev, &tx_hdr, data_buf, data_len, NULL, 0);
	if (ret != 0) {
		LOG_ERR("%s: authentication frame transmission failed: %d", dev->name, ret);
		return -EIO;
	}

	if (data->supp.if_ctx != NULL && data->supp.cb.mgmt_tx_status != NULL) {
		data->supp.cb.mgmt_tx_status(data->supp.if_ctx, data_buf, data_len, true);
	}

	return 0;
}

/* The SAE exchange is over: on success the co-processor associates, which
 * confirms the join. On failure it still waits for the confirmation: the join
 * is ended and reported rejected to the supplicant.
 */
int wifi_ncp_sta_send_external_auth_status(void *if_priv, struct external_auth *params)
{
	const struct device *dev = if_priv;
	struct wifi_ncp_nwp_hdr hdr = {
		.command_id = WIFI_NCP_CMD_SAE_CONFIRM_SUCCESS,
		.frame_info = 1,
	};
	int ret;

	if (params->status != WLAN_STATUS_SUCCESS) {
		LOG_WRN("%s: SAE authentication failed: %u", dev->name, params->status);
		ret = wifi_ncp_sta_disconnect(dev);
		wifi_ncp_join_rejected(dev, params->status);
		return ret;
	}

	ret = wifi_ncp_nwp_send(dev, &hdr, NULL, 0, NULL, 0);
	if (ret != 0) {
		LOG_ERR("%s: SAE confirm success failed: %d", dev->name, ret);
		return -EIO;
	}

	return 0;
}

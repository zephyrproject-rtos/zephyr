/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Silicon Laboratories Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

/* Scans of the station: the channels, the requests and the results kept for
 * the supplicant and the Wi-Fi management API.
 */

#include <string.h>

#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/wifi_utils.h>
#include <zephyr/sys/byteorder.h>

#include "wifi_ncp.h"
#include "wifi_ncp_scan.h"
#include "wifi_ncp_sta.h"

/* After wifi_ncp.h, which brings the types of the supplicant */
#include <common/ieee802_11_common.h>

LOG_MODULE_DECLARE(wifi_silabs_ncp, CONFIG_WIFI_LOG_LEVEL);

/* Fixed fields of a beacon or probe response after the MAC header */
#define WIFI_NCP_BEACON_FIXED_LEN 12

const uint8_t wifi_ncp_5ghz_channels[WIFI_NCP_5GHZ_CHANNELS] = {
	36,  40,  44,  48,  52,  56,  60,  64,  100, 104, 108, 112, 116,
	120, 124, 128, 132, 136, 140, 144, 149, 153, 157, 161, 165,
};

/* Ranges of the 5 GHz band, as bits of the scan bitmap */
#define WIFI_NCP_5GHZ_36_64   GENMASK(7, 0)
#define WIFI_NCP_5GHZ_100_140 GENMASK(18, 8)
#define WIFI_NCP_5GHZ_144     BIT(19)
#define WIFI_NCP_5GHZ_149_165 GENMASK(24, 20)

/* Channels the network processor may scan, on both bands: it rejects a scan
 * naming a channel outside its regulatory region. The 5 GHz allocations are
 * the usual ones, they are not reported by the processor.
 */
static struct wifi_ncp_channels wifi_ncp_scan_region_channels(const struct wifi_ncp_sta *sta)
{
	struct wifi_ncp_channels allowed = { };

	switch (sta->region) {
	case WIFI_NCP_REGION_JP:
		allowed.band_2_4 = BIT_MASK(14);
		allowed.band_5 = WIFI_NCP_5GHZ_36_64 | WIFI_NCP_5GHZ_100_140;
		break;
	case WIFI_NCP_REGION_EU:
	case WIFI_NCP_REGION_WORLD_DOMAIN:
	case WIFI_NCP_REGION_WORLD_SAFE:
		allowed.band_2_4 = BIT_MASK(13);
		allowed.band_5 = WIFI_NCP_5GHZ_36_64 | WIFI_NCP_5GHZ_100_140;
		break;
	case WIFI_NCP_REGION_KR:
		allowed.band_2_4 = BIT_MASK(13);
		allowed.band_5 = WIFI_NCP_5GHZ_36_64 | WIFI_NCP_5GHZ_100_140 |
				 WIFI_NCP_5GHZ_144 | WIFI_NCP_5GHZ_149_165;
		break;
	case WIFI_NCP_REGION_CN:
		allowed.band_2_4 = BIT_MASK(13);
		allowed.band_5 = WIFI_NCP_5GHZ_36_64 | WIFI_NCP_5GHZ_149_165;
		break;
	default:
		allowed.band_2_4 = BIT_MASK(11);
		allowed.band_5 = WIFI_NCP_5GHZ_36_64 | WIFI_NCP_5GHZ_100_140 |
				 WIFI_NCP_5GHZ_144 | WIFI_NCP_5GHZ_149_165;
		break;
	}

	return allowed;
}

/* Add a channel to a set, -EINVAL when the driver does not scan it */
static int wifi_ncp_channels_add(struct wifi_ncp_channels *set, enum wifi_frequency_bands band,
				 uint16_t channel)
{
	if (band == WIFI_FREQ_BAND_2_4_GHZ && channel >= 1 && channel <= 14) {
		set->band_2_4 |= BIT(channel - 1);
		return 0;
	}
	if (band == WIFI_FREQ_BAND_5_GHZ) {
		for (size_t i = 0; i < ARRAY_SIZE(wifi_ncp_5ghz_channels); i++) {
			if (wifi_ncp_5ghz_channels[i] == channel) {
				set->band_5 |= BIT(i);
				return 0;
			}
		}
	}

	return -EINVAL;
}

static bool wifi_ncp_channels_empty(const struct wifi_ncp_channels *set)
{
	return set->band_2_4 == 0 && set->band_5 == 0;
}

/* The channel of a set holding only one, else 0 */
static uint8_t wifi_ncp_channels_single(const struct wifi_ncp_channels *set)
{
	if (set->band_5 == 0 && POPCOUNT(set->band_2_4) == 1) {
		return find_lsb_set(set->band_2_4);
	}
	if (set->band_2_4 == 0 && POPCOUNT(set->band_5) == 1) {
		return wifi_ncp_5ghz_channels[find_lsb_set(set->band_5) - 1];
	}

	return 0;
}

/* Start a scan on the given channels, none for all the channels of the region,
 * for one SSID or any. The results are reported to cb when given, else to the
 * supplicant.
 */
static int wifi_ncp_scan_start(const struct device *dev, const struct wifi_ncp_channels *channels,
			       const uint8_t *ssid, size_t ssid_len, bool passive,
			       scan_result_cb_t cb)
{
	struct wifi_ncp_data *data = dev->data;
	struct wifi_ncp_sta *sta = &data->sta;
	struct wifi_ncp_nwp_hdr hdr = {.command_id = WIFI_NCP_CMD_SCAN};
	struct wifi_ncp_scan_req req = { };
	struct wifi_ncp_channels set = wifi_ncp_scan_region_channels(sta);
	uint8_t single;
	int ret;

	if (!wifi_ncp_channels_empty(channels)) {
		set.band_2_4 &= channels->band_2_4;
		set.band_5 &= channels->band_5;
		if (wifi_ncp_channels_empty(&set)) {
			LOG_DBG("%s: none of the channels asked is in the band", dev->name);
			return -EINVAL;
		}
	}
	/* The channels must be named: with channel 0 and no bitmap, the
	 * processor only listens on its current channel. In the host SDK a
	 * single channel goes in the channel field, several in the bitmap.
	 */
	single = wifi_ncp_channels_single(&set);
	if (single != 0) {
		req.channel[0] = single;
	} else {
		sys_put_le16(set.band_2_4, req.channel_bitmap_2_4);
		sys_put_le32(set.band_5, req.channel_bitmap_5);
	}
	if (ssid != NULL && ssid_len > 0 && ssid_len < WIFI_NCP_SSID_LEN) {
		(void)memcpy(req.ssid, ssid, ssid_len);
	}
	if (passive) {
		req.pscan_bitmap = WIFI_NCP_SCAN_PASSIVE;
	}
	req.power_level = WIFI_NCP_TX_POWER_MAX;

	(void)k_mutex_lock(&sta->lock, K_FOREVER);
	if (sta->scanning) {
		(void)k_mutex_unlock(&sta->lock);
		return -EBUSY;
	}
	for (size_t i = 0; i < ARRAY_SIZE(sta->scan); i++) {
		sta->scan[i].used = false;
	}
	sta->scan_dropped = 0;
	sta->scanning = true;
	sta->scan_cb = cb;
	(void)k_mutex_unlock(&sta->lock);

	/* The confirmation comes once the scan is over */
	ret = wifi_ncp_nwp_send(dev, &hdr, &req, sizeof(req), NULL, 0);
	if (ret < 0) {
		(void)k_mutex_lock(&sta->lock, K_FOREVER);
		sta->scanning = false;
		sta->scan_cb = NULL;
		(void)k_mutex_unlock(&sta->lock);
	}

	return ret;
}

int wifi_ncp_sta_scan(void *if_priv, struct wpa_driver_scan_params *params)
{
	const struct device *dev = if_priv;
	const uint8_t *ssid = NULL;
	size_t ssid_len = 0;
	struct wifi_ncp_channels channels = { };

	/* Frequencies outside the bands scanned are ignored */
	for (size_t i = 0; params->freqs != NULL && params->freqs[i] != 0; i++) {
		uint16_t chan = wifi_utils_freq_to_chan(params->freqs[i]);

		(void)wifi_ncp_channels_add(&channels, wifi_utils_chan_to_band(chan), chan);
	}
	if (params->freqs != NULL && params->freqs[0] != 0 &&
	    wifi_ncp_channels_empty(&channels)) {
		LOG_DBG("%s: nothing to scan in the band, first frequency %d MHz", dev->name,
			params->freqs[0]);
		return -EINVAL;
	}
	if (params->num_ssids > 0) {
		ssid = params->ssids[0].ssid;
		ssid_len = params->ssids[0].ssid_len;
	}

	return wifi_ncp_scan_start(dev, &channels, ssid, ssid_len, false, NULL);
}

int wifi_ncp_sta_mgmt_scan(const struct device *dev, struct net_if *iface,
			   struct wifi_scan_params *params, scan_result_cb_t cb)
{
	const uint8_t *ssid = NULL;
	size_t ssid_len = 0;
	struct wifi_ncp_channels channels = { };
	bool passive = false;

	ARG_UNUSED(iface);

	if (params != NULL) {
		/* Channels outside the bands scanned are ignored */
		for (size_t i = 0;
		     i < ARRAY_SIZE(params->band_chan) && params->band_chan[i].channel != 0; i++) {
			(void)wifi_ncp_channels_add(&channels, params->band_chan[i].band,
						    params->band_chan[i].channel);
		}
		if (params->band_chan[0].channel != 0 && wifi_ncp_channels_empty(&channels)) {
			return -EINVAL;
		}
		if (params->ssids[0] != NULL) {
			ssid = params->ssids[0];
			ssid_len = strlen(params->ssids[0]);
		}
		passive = (params->scan_type == WIFI_SCAN_TYPE_PASSIVE);
	}

	return wifi_ncp_scan_start(dev, &channels, ssid, ssid_len, passive, cb);
}

int wifi_ncp_sta_scan_abort(void *if_priv)
{
	const struct device *dev = if_priv;

	/* The co-processor completes the scan on its own */
	LOG_DBG("%s: scan abort ignored", dev->name);

	return 0;
}

/* Replay the kept results to the supplicant. The results have to be reported
 * here and not during the scan: driver_zephyr.c drops them until this call.
 */
int wifi_ncp_sta_get_scan_results(void *if_priv)
{
	const struct device *dev = if_priv;
	struct wifi_ncp_data *data = dev->data;
	struct wifi_ncp_sta *sta = &data->sta;
	struct wpa_scan_res *res = (struct wpa_scan_res *)sta->scratch;
	size_t count = 0, sent = 0;

	if (data->supp.if_ctx == NULL || data->supp.cb.scan_res == NULL) {
		return -EINVAL;
	}

	(void)k_mutex_lock(&sta->lock, K_FOREVER);
	for (size_t i = 0; i < ARRAY_SIZE(sta->scan); i++) {
		if (sta->scan[i].used) {
			count++;
		}
	}
	if (count == 0) {
		(void)k_mutex_unlock(&sta->lock);
		data->supp.if_ctx->scan_res2_get_in_prog = false;
		k_sem_give(&data->supp.if_ctx->drv_resp_sem);
		return 0;
	}

	for (size_t i = 0; i < ARRAY_SIZE(sta->scan); i++) {
		const struct wifi_ncp_scan_entry *entry = &sta->scan[i];

		if (!entry->used) {
			continue;
		}
		(void)memset(res, 0, sizeof(*res));
		(void)memcpy(res->bssid, entry->bssid, NET_ETH_ADDR_LEN);
		res->freq = wifi_utils_chan_to_freq(wifi_utils_chan_to_band(entry->channel),
						    entry->channel);
		res->beacon_int = entry->beacon_int;
		res->caps = entry->caps;
		/* The signal level is not reported by the co-processor */
		res->level = 0;
		res->noise = -95;
		res->ie_len = entry->ie_len;
		(void)memcpy(res + 1, entry->ie, entry->ie_len);
		sent++;
		data->supp.cb.scan_res(data->supp.if_ctx, res, sent < count);
	}
	(void)k_mutex_unlock(&sta->lock);

	return 0;
}

/* Security of a BSS, from its RSN or WPA element */
static void wifi_ncp_scan_security(const struct wifi_ncp_scan_entry *entry,
				   struct wifi_scan_result *res)
{
	const uint8_t *ie;
	struct wpa_ie_data rsn;

	ie = get_ie(entry->ie, entry->ie_len, WLAN_EID_RSN);
	if (ie != NULL && wpa_parse_wpa_ie_rsn(ie, 2 + ie[1], &rsn) == 0) {
		if ((rsn.key_mgmt & WPA_KEY_MGMT_SAE) != 0) {
			res->security = WIFI_SECURITY_TYPE_SAE;
		} else if ((rsn.key_mgmt & WPA_KEY_MGMT_PSK_SHA256) != 0) {
			res->security = WIFI_SECURITY_TYPE_PSK_SHA256;
		} else if ((rsn.key_mgmt & WPA_KEY_MGMT_PSK) != 0) {
			res->security = WIFI_SECURITY_TYPE_PSK;
		} else {
			res->security = WIFI_SECURITY_TYPE_UNKNOWN;
		}
		if ((rsn.capabilities & WPA_CAPABILITY_MFPR) != 0) {
			res->mfp = WIFI_MFP_REQUIRED;
		} else if ((rsn.capabilities & WPA_CAPABILITY_MFPC) != 0) {
			res->mfp = WIFI_MFP_OPTIONAL;
		}
		return;
	}
	if (get_vendor_ie(entry->ie, entry->ie_len, WPA_IE_VENDOR_TYPE) != NULL) {
		res->security = WIFI_SECURITY_TYPE_WPA_PSK;
	} else if ((entry->caps & WLAN_CAPABILITY_PRIVACY) != 0) {
		res->security = WIFI_SECURITY_TYPE_WEP;
	} else {
		res->security = WIFI_SECURITY_TYPE_NONE;
	}
}

/* Report the kept results through the Wi-Fi management API. The signal level
 * is not known.
 */
static void wifi_ncp_scan_report(const struct device *dev, scan_result_cb_t cb)
{
	struct wifi_ncp_data *data = dev->data;
	struct wifi_ncp_sta *sta = &data->sta;
	struct wifi_scan_result res;
	const uint8_t *ie;

	(void)k_mutex_lock(&sta->lock, K_FOREVER);
	for (size_t i = 0; i < ARRAY_SIZE(sta->scan); i++) {
		const struct wifi_ncp_scan_entry *entry = &sta->scan[i];

		if (!entry->used) {
			continue;
		}
		(void)memset(&res, 0, sizeof(res));
		ie = get_ie(entry->ie, entry->ie_len, WLAN_EID_SSID);
		if (ie != NULL && ie[1] <= WIFI_SSID_MAX_LEN) {
			res.ssid_length = ie[1];
			(void)memcpy(res.ssid, &ie[2], ie[1]);
		}
		(void)memcpy(res.mac, entry->bssid, WIFI_MAC_ADDR_LEN);
		res.mac_length = WIFI_MAC_ADDR_LEN;
		res.channel = entry->channel;
		res.band = wifi_utils_chan_to_band(entry->channel);
		wifi_ncp_scan_security(entry, &res);
		cb(data->iface, 0, &res);
	}
	(void)k_mutex_unlock(&sta->lock);

	cb(data->iface, 0, NULL);
}

/* Keep a beacon or probe response for the supplicant. The information
 * elements are truncated to whole elements when they do not fit.
 */
void wifi_ncp_scan_add(const struct device *dev, const struct wifi_ncp_nwp_hdr *hdr,
		       const uint8_t *frame, size_t len)
{
	struct wifi_ncp_data *data = dev->data;
	struct wifi_ncp_sta *sta = &data->sta;
	const struct ieee80211_mgmt *mgmt = (const struct ieee80211_mgmt *)frame;
	struct wifi_ncp_scan_entry *entry = NULL;
	const uint8_t *ie;
	size_t ie_len, kept = 0;
	uint16_t fc, stype;
	uint8_t channel = hdr->channel;

	if (len < IEEE80211_HDRLEN + WIFI_NCP_BEACON_FIXED_LEN) {
		return;
	}
	fc = sys_le16_to_cpu(mgmt->frame_control);
	stype = WLAN_FC_GET_STYPE(fc);
	if (WLAN_FC_GET_TYPE(fc) != WLAN_FC_TYPE_MGMT ||
	    (stype != WLAN_FC_STYPE_BEACON && stype != WLAN_FC_STYPE_PROBE_RESP)) {
		return;
	}

	ie = mgmt->u.beacon.variable;
	ie_len = len - IEEE80211_HDRLEN - WIFI_NCP_BEACON_FIXED_LEN;
	while (kept + 2 <= ie_len && kept + 2 + ie[kept + 1] <= ie_len &&
	       kept + 2 + ie[kept + 1] <= CONFIG_WIFI_SILABS_NCP_SCAN_IE_MAX) {
		kept += 2 + ie[kept + 1];
	}

	(void)k_mutex_lock(&sta->lock, K_FOREVER);
	for (size_t i = 0; i < ARRAY_SIZE(sta->scan); i++) {
		if (sta->scan[i].used &&
		    memcmp(sta->scan[i].bssid, mgmt->bssid, NET_ETH_ADDR_LEN) == 0) {
			entry = &sta->scan[i];
			break;
		}
		if (entry == NULL && !sta->scan[i].used) {
			entry = &sta->scan[i];
		}
	}
	if (entry == NULL) {
		sta->scan_dropped++;
	} else {
		entry->used = true;
		(void)memcpy(entry->bssid, mgmt->bssid, NET_ETH_ADDR_LEN);
		entry->channel = channel;
		entry->beacon_int = sys_le16_to_cpu(mgmt->u.beacon.beacon_int);
		entry->caps = sys_le16_to_cpu(mgmt->u.beacon.capab_info);
		entry->ie_len = kept;
		(void)memcpy(entry->ie, ie, kept);
	}
	(void)k_mutex_unlock(&sta->lock);
}

void wifi_ncp_scan_done(const struct device *dev, const struct wifi_ncp_nwp_hdr *hdr,
			const uint8_t *frame, size_t len)
{
	struct wifi_ncp_data *data = dev->data;
	struct wifi_ncp_sta *sta = &data->sta;
	union wpa_event_data event;
	scan_result_cb_t cb;
	uint16_t status = wifi_ncp_nwp_status(hdr);
	unsigned int dropped;

	ARG_UNUSED(frame);
	ARG_UNUSED(len);

	(void)k_mutex_lock(&sta->lock, K_FOREVER);
	if (!sta->scanning) {
		(void)k_mutex_unlock(&sta->lock);
		LOG_WRN("%s: unexpected scan confirmation (0x%04x)", dev->name, status);
		return;
	}
	sta->scanning = false;
	cb = sta->scan_cb;
	sta->scan_cb = NULL;
	dropped = sta->scan_dropped;
	(void)k_mutex_unlock(&sta->lock);

	LOG_DBG("%s: scan done: 0x%04x", dev->name, status);
	if (dropped != 0) {
		LOG_WRN("%s: %u BSS dropped, raise CONFIG_WIFI_SILABS_NCP_SCAN_RESULTS", dev->name,
			dropped);
	}
	if (cb != NULL) {
		if (status != 0) {
			cb(data->iface, -EIO, NULL);
		} else {
			wifi_ncp_scan_report(dev, cb);
		}
	} else if (data->supp.if_ctx != NULL && data->supp.cb.scan_done != NULL) {
		(void)memset(&event, 0, sizeof(event));
		data->supp.cb.scan_done(data->supp.if_ctx, &event);
	}
}

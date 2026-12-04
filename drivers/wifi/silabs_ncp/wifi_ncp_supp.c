/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Silicon Laboratories Inc.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Operations the Zephyr supplicant calls on the network co-processor Wi-Fi driver.
 */

#include <string.h>

#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/net_if.h>

#include "wifi_ncp.h"

LOG_MODULE_DECLARE(wifi_silabs_ncp, CONFIG_WIFI_LOG_LEVEL);

#define WIFI_NCP_2_4GHZ_CHANNELS 13
#define WIFI_NCP_2_4GHZ_BASE_MHZ 2407
#define WIFI_NCP_5GHZ_BASE_MHZ   5000

/* The 5 GHz channels, as the network processor numbers them */
static const uint8_t wifi_ncp_5ghz_channels[WIFI_NCP_5GHZ_CHANNELS] = {
	36,  40,  44,  48,  52,  56,  60,  64,  100, 104, 108, 112, 116,
	120, 124, 128, 132, 136, 140, 144, 149, 153, 157, 161, 165,
};

void *wifi_ncp_supp_init(void *supp_drv_if_ctx, const char *iface_name,
			 struct zep_wpa_supp_dev_callbk_fns *callbk_fns)
{
	struct zep_drv_if_ctx *if_ctx = supp_drv_if_ctx;
	const struct device *dev = net_if_get_device(if_ctx->iface);
	struct wifi_ncp_data *data = dev->data;

	ARG_UNUSED(iface_name);

	data->supp.if_ctx = if_ctx;
	data->supp.cb = *callbk_fns;

	return (void *)dev;
}

void wifi_ncp_supp_deinit(void *if_priv)
{
	const struct device *dev = if_priv;
	struct wifi_ncp_data *data = dev->data;

	data->supp.if_ctx = NULL;
}

int wifi_ncp_supp_get_capa(void *if_priv, struct wpa_driver_capa *capa)
{
	ARG_UNUSED(if_priv);

	(void)memset(capa, 0, sizeof(*capa));
	capa->key_mgmt = WPA_DRIVER_CAPA_KEY_MGMT_WPA_PSK |
			 WPA_DRIVER_CAPA_KEY_MGMT_WPA2_PSK;
	capa->enc = WPA_DRIVER_CAPA_ENC_CCMP;
	/* The co-processor authenticates and associates, the supplicant runs
	 * the EAPOL handshake.
	 */
	capa->flags = WPA_DRIVER_FLAGS_CONTROL_PORT;
	capa->max_scan_ssids = 1;

	return 0;
}

/* Describe a band to the supplicant: every channel of the band, the OFDM
 * rates, and the DSSS rates on 2.4 GHz
 */
static void wifi_ncp_supp_report_band(const struct device *dev, enum wifi_frequency_bands which)
{
	struct wifi_ncp_data *data = dev->data;
	struct wpa_supp_event_supported_band band;
	static const uint16_t dsss_bitrates[] = { 10, 20, 55, 110 };
	static const uint16_t ofdm_bitrates[] = { 60, 90, 120, 180, 240, 360, 480, 540 };
	size_t n = 0;

	(void)memset(&band, 0, sizeof(band));
	band.band = which;
	if (which == WIFI_FREQ_BAND_5_GHZ) {
		band.wpa_supp_n_channels = WIFI_NCP_5GHZ_CHANNELS;
		for (size_t i = 0; i < WIFI_NCP_5GHZ_CHANNELS; i++) {
			band.channels[i].ch_valid = 1;
			band.channels[i].center_frequency =
				WIFI_NCP_5GHZ_BASE_MHZ + wifi_ncp_5ghz_channels[i] * 5;
			band.channels[i].wpa_supp_max_power = 20;
		}
	} else {
		band.wpa_supp_n_channels = WIFI_NCP_2_4GHZ_CHANNELS;
		for (size_t i = 0; i < WIFI_NCP_2_4GHZ_CHANNELS; i++) {
			band.channels[i].ch_valid = 1;
			band.channels[i].center_frequency =
				WIFI_NCP_2_4GHZ_BASE_MHZ + (i + 1) * 5;
			band.channels[i].wpa_supp_max_power = 20;
		}
		for (size_t i = 0; i < ARRAY_SIZE(dsss_bitrates); i++) {
			band.bitrates[n++].wpa_supp_bitrate = dsss_bitrates[i];
		}
	}
	for (size_t i = 0; i < ARRAY_SIZE(ofdm_bitrates); i++) {
		band.bitrates[n++].wpa_supp_bitrate = ofdm_bitrates[i];
	}
	band.wpa_supp_n_bitrates = n;

	data->supp.cb.get_wiphy_res(data->supp.if_ctx, &band);
}

/* The radio capabilities are not reported by the co-processor yet: both
 * bands are described with every channel. The supplicant takes one band per
 * call, and the end of the list as a last call without band.
 */
int wifi_ncp_supp_get_wiphy(void *if_priv)
{
	const struct device *dev = if_priv;
	struct wifi_ncp_data *data = dev->data;

	if (data->supp.if_ctx == NULL || data->supp.cb.get_wiphy_res == NULL) {
		return -EINVAL;
	}

	wifi_ncp_supp_report_band(dev, WIFI_FREQ_BAND_2_4_GHZ);
	wifi_ncp_supp_report_band(dev, WIFI_FREQ_BAND_5_GHZ);
	data->supp.cb.get_wiphy_res(data->supp.if_ctx, NULL);

	return 0;
}

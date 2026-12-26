/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Silicon Laboratories Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_WIFI_SILABS_NCP_WIFI_NCP_SCAN_H_
#define ZEPHYR_DRIVERS_WIFI_SILABS_NCP_WIFI_NCP_SCAN_H_

#include <stddef.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/net/wifi_mgmt.h>

#include <drivers/driver_zephyr.h>

#include "wifi_ncp.h"

extern const uint8_t wifi_ncp_5ghz_channels[WIFI_NCP_5GHZ_CHANNELS];

/* Frames of the management endpoint, dispatched by wifi_ncp.c */
void wifi_ncp_scan_add(const struct device *dev, const struct wifi_ncp_nwp_hdr *hdr,
		       const uint8_t *frame, size_t len);
void wifi_ncp_scan_done(const struct device *dev, const struct wifi_ncp_nwp_hdr *hdr,
			const uint8_t *frame, size_t len);

/* Supplicant operations */
int wifi_ncp_sta_scan(void *if_priv, struct wpa_driver_scan_params *params);

int wifi_ncp_sta_scan_abort(void *if_priv);

int wifi_ncp_sta_get_scan_results(void *if_priv);

/* Wi-Fi management operation */
int wifi_ncp_sta_mgmt_scan(const struct device *dev, struct net_if *iface,
			   struct wifi_scan_params *params, scan_result_cb_t cb);

#endif /* ZEPHYR_DRIVERS_WIFI_SILABS_NCP_WIFI_NCP_SCAN_H_ */

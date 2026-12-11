/*
 * Copyright (c) 2026 Silicon Laboratories Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_WIFI_SILABS_NCP_WIFI_NCP_PS_H_
#define ZEPHYR_DRIVERS_WIFI_SILABS_NCP_WIFI_NCP_PS_H_

#include <zephyr/device.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/wifi_mgmt.h>

#include "wifi_ncp_api.h"

/* The management API counts the listen interval in beacon intervals, the
 * processor in time units: the beacon interval of the access point joins them.
 * Before the association, assume the one of nearly every access point.
 */
#define WIFI_NCP_PS_BEACON_INT_DEFAULT 100

/* Default listen interval of the station: the longest the processor accepts
 * with the usual beacon interval
 */
#define WIFI_NCP_PS_LISTEN_INTERVAL_DEFAULT                                                        \
	(WIFI_NCP_PS_LISTEN_INTERVAL_MAX_TU / WIFI_NCP_PS_BEACON_INT_DEFAULT)

/* Wi-Fi management operations */
int wifi_ncp_ps_set(const struct device *dev, struct net_if *iface,
		    struct wifi_ps_params *params);
int wifi_ncp_ps_get_config(const struct device *dev, struct net_if *iface,
			   struct wifi_ps_config *config);

#endif /* ZEPHYR_DRIVERS_WIFI_SILABS_NCP_WIFI_NCP_PS_H_ */

/*
 * Copyright (c) 2026 Silicon Laboratories Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_WIFI_SILABS_NCP_WIFI_NCP_STA_H_
#define ZEPHYR_DRIVERS_WIFI_SILABS_NCP_WIFI_NCP_STA_H_

#include <stddef.h>
#include <stdint.h>

#include <zephyr/device.h>

#include <drivers/driver_zephyr.h>

#include "wifi_ncp.h"

/* Information elements of a beacon, a probe response or an association:
 * the element of a given identifier, extended identifier, or vendor OUI and
 * type, NULL when absent
 */
const uint8_t *wifi_ncp_ie_find(const uint8_t *ies, size_t len, uint8_t eid);
const uint8_t *wifi_ncp_ie_find_ext(const uint8_t *ies, size_t len, uint8_t ext_eid);
const uint8_t *wifi_ncp_ie_find_vendor(const uint8_t *ies, size_t len, const uint8_t *oui,
				       uint8_t type);

int wifi_ncp_sta_init(const struct device *dev);

/* Frames of the management endpoint, dispatched by wifi_ncp.c */
void wifi_ncp_card_ready(const struct device *dev, const struct wifi_ncp_nwp_hdr *hdr,
			 const uint8_t *frame, size_t len);
void wifi_ncp_join_status(const struct device *dev, const struct wifi_ncp_nwp_hdr *hdr,
			  const uint8_t *payload, size_t len);
void wifi_ncp_auth_rx(const struct device *dev, const struct wifi_ncp_nwp_hdr *hdr,
		      const uint8_t *frame, size_t len);
void wifi_ncp_tx_status(const struct device *dev, const struct wifi_ncp_nwp_hdr *hdr,
			const uint8_t *frame, size_t len);
void wifi_ncp_set_keys_failed(const struct device *dev, const struct wifi_ncp_nwp_hdr *hdr,
			      const uint8_t *frame, size_t len);

/* Supplicant operations */
int wifi_ncp_sta_associate(void *if_priv, struct wpa_driver_associate_params *params);

int wifi_ncp_sta_deauthenticate(void *if_priv, const char *addr, unsigned short reason_code);

int wifi_ncp_sta_set_key(void *if_priv, const unsigned char *ifname, enum wpa_alg alg,
			 const unsigned char *addr, int key_idx, int set_tx,
			 const unsigned char *seq, size_t seq_len, const unsigned char *key,
			 size_t key_len, enum key_flag key_flag);

int wifi_ncp_sta_set_supp_port(void *if_priv, int authorized, char *bssid);

int wifi_ncp_sta_tx_control_port(void *if_priv, const unsigned char *dest, unsigned short proto,
				 const unsigned char *buf, size_t len, int no_encrypt);

int wifi_ncp_sta_signal_poll(void *if_priv, struct wpa_signal_info *si, unsigned char *bssid);

int wifi_ncp_sta_get_conn_info(void *if_priv, struct wpa_conn_info *info);

int wifi_ncp_sta_send_mlme(void *if_priv, const u8 *data, size_t data_len, int noack,
			   unsigned int freq, int no_cck, int offchanok, unsigned int wait_time,
			   int cookie);

int wifi_ncp_sta_send_external_auth_status(void *if_priv, struct external_auth *params);

#endif /* ZEPHYR_DRIVERS_WIFI_SILABS_NCP_WIFI_NCP_STA_H_ */

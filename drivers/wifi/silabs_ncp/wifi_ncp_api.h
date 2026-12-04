/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Silicon Laboratories Inc.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Frames of the network processor, as the driver uses them.
 *
 * The network processor keeps its frames binary compatible from one release
 * to the next, not the headers that describe them: the driver carries its own
 * definitions, with the layout of every frame spelled out. The reference is
 * sli_nwp.h of the Everest extension of WiseConnect. The fields are
 * little-endian and the structures packed.
 */

#ifndef ZEPHYR_DRIVERS_WIFI_SILABS_NCP_WIFI_NCP_API_H_
#define ZEPHYR_DRIVERS_WIFI_SILABS_NCP_WIFI_NCP_API_H_

#include <stdint.h>

#include <zephyr/sys/util.h>
#include <zephyr/toolchain.h>

/* Direction of a frame on the management endpoint */
#define WIFI_NCP_DIR_TX BIT(0)
#define WIFI_NCP_DIR_RX BIT(1)

/* Frames of the management endpoint the driver uses: name, identifier,
 * directions. A command is sent and its confirmation received with the same
 * identifier; an indication is only received. The identifier 0 names the
 * frames the driver sends to the air (802.11 management, EAPOL) and the ready
 * indication of the processor.
 */
#define WIFI_NCP_FRAMES(X)                                                                     \
	X(CMD_SEND_MAC_FRAME,      0x00, WIFI_NCP_DIR_TX)                                      \
	X(IND_CARD_READY,          0x00, WIFI_NCP_DIR_RX)                                      \
	X(IND_ON_AIR_MGMT,         0x02, WIFI_NCP_DIR_RX)                                      \
	X(IND_TX_STATUS,           0x04, WIFI_NCP_DIR_RX)                                      \
	X(CMD_NWP_INIT,            0x0D, WIFI_NCP_DIR_TX)                                      \
	X(CMD_BOOT_CONFIG,         0x10, WIFI_NCP_DIR_TX | WIFI_NCP_DIR_RX)                    \
	X(CMD_BAND,                0x11, WIFI_NCP_DIR_TX | WIFI_NCP_DIR_RX)                    \
	X(CMD_INIT,                0x12, WIFI_NCP_DIR_TX | WIFI_NCP_DIR_RX)                    \
	X(CMD_SCAN,                0x13, WIFI_NCP_DIR_TX | WIFI_NCP_DIR_RX)                    \
	X(CMD_JOIN,                0x14, WIFI_NCP_DIR_TX | WIFI_NCP_DIR_RX)                    \
	X(CMD_DISCONNECT,          0x19, WIFI_NCP_DIR_TX | WIFI_NCP_DIR_RX)                    \
	X(CMD_SET_REGION,          0x1D, WIFI_NCP_DIR_TX | WIFI_NCP_DIR_RX)                    \
	X(CMD_SET_KEYS,            0x30, WIFI_NCP_DIR_TX | WIFI_NCP_DIR_RX)                    \
	X(CMD_LOAD_IE_INFO,        0x31, WIFI_NCP_DIR_TX | WIFI_NCP_DIR_RX)                    \
	X(IND_ON_AIR_MGMT_PKT,     0xAA, WIFI_NCP_DIR_RX)                                      \
	X(CMD_FEATURE_FRAME,       0xC8, WIFI_NCP_DIR_TX | WIFI_NCP_DIR_RX)                    \
	X(CMD_SAE_CONFIRM_SUCCESS, 0xCA, WIFI_NCP_DIR_TX | WIFI_NCP_DIR_RX)                    \
	X(CMD_SAE_COMMIT_STATUS,   0xCB, WIFI_NCP_DIR_TX | WIFI_NCP_DIR_RX)

enum wifi_ncp_frame {
#define WIFI_NCP_FRAME_ENUM(name, id, dirs) WIFI_NCP_##name = id,
	WIFI_NCP_FRAMES(WIFI_NCP_FRAME_ENUM)
#undef WIFI_NCP_FRAME_ENUM
};

/* Interface a frame of the descriptor belongs to */
#define WIFI_NCP_STA_MODE 0
#define WIFI_NCP_AP_MODE 1

/* Longest SSID, with its terminator */
#define WIFI_NCP_SSID_LEN 34
/* Transmit power, in tenths of dBm */
#define WIFI_NCP_TX_POWER_MAX 310

/* Boot configuration, the first command of the network processor */
#define WIFI_NCP_VIF_STA 1
#define WIFI_NCP_FEAT_AGGREGATION BIT(2)
/* Qualifies ext_custom_features */
#define WIFI_NCP_CUSTOM_FEAT_EXTENSION_VALID BIT(31)
#define WIFI_NCP_EXT_FEAT_IEEE_80211W BIT(13)

struct wifi_ncp_boot_config {
	uint16_t vif_type;
	uint16_t coex_mode;
	uint32_t features;
	uint32_t tcp_ip_features;
	uint32_t custom_features;
	uint32_t ext_custom_features;
	uint32_t bt_features;
	uint32_t ext_tcp_ip_features;
	uint32_t ble_features;
	uint32_t ble_ext_features;
	uint32_t config_features;
} __packed;

/* The fields are reserved, or ignored in station mode */
struct wifi_ncp_feature_frame_req {
	uint8_t pll_mode;
	uint8_t rf_type;
	uint8_t wireless_mode;
	uint8_t enable_ppp;
	uint8_t afe_type;
	uint8_t disable_programming;
	uint16_t reserved;
	uint32_t features;
} __packed;

/* Payload of the band command, one byte */
#define WIFI_NCP_BAND_2_4GHZ 0
#define WIFI_NCP_BAND_5GHZ 1
#define WIFI_NCP_BAND_DUAL 2

enum wifi_ncp_region {
	WIFI_NCP_REGION_DEFAULT = 0,
	WIFI_NCP_REGION_US = 1,
	WIFI_NCP_REGION_EU = 2,
	WIFI_NCP_REGION_JP = 3,
	WIFI_NCP_REGION_WORLD_DOMAIN = 4,
	WIFI_NCP_REGION_KR = 5,
	WIFI_NCP_REGION_WORLD_SAFE = 6,
	WIFI_NCP_REGION_CN = 7,
};

/* Region taken from the beacons, or from region_code */
#define WIFI_NCP_REGION_FROM_BEACONS 0
#define WIFI_NCP_REGION_FROM_USER 1

struct wifi_ncp_set_region_req {
	uint8_t from_user;
	/* enum wifi_ncp_region */
	uint8_t region_code;
	uint16_t module_type;
} __packed;

/* Scan. Without a channel, every channel of the bitmaps */
#define WIFI_NCP_SCAN_PASSIVE BIT(15)

struct wifi_ncp_scan_req {
	uint8_t channel[4];
	uint8_t ssid[WIFI_NCP_SSID_LEN];
	uint16_t pscan_bitmap;
	int16_t power_level;
	uint8_t reserved;
	uint8_t features;
	uint8_t channel_bitmap_2_4[2];
	uint8_t channel_bitmap_5[4];
	uint8_t bssid[6];
} __packed;

/* Join */
enum wifi_ncp_security {
	WIFI_NCP_SEC_OPEN = 0,
	WIFI_NCP_SEC_WPA = 1,
	WIFI_NCP_SEC_WPA2 = 2,
	WIFI_NCP_SEC_WEP = 3,
	WIFI_NCP_SEC_WPA_ENTERPRISE = 4,
	WIFI_NCP_SEC_WPA2_ENTERPRISE = 5,
	WIFI_NCP_SEC_WPA_WPA2_MIXED = 6,
	WIFI_NCP_SEC_WPA3 = 7,
	WIFI_NCP_SEC_WPA3_TRANSITION = 8,
	WIFI_NCP_SEC_WPA3_ENTERPRISE = 9,
	WIFI_NCP_SEC_WPA3_TRANSITION_ENTERPRISE = 10,
};

/* join_feature_bitmap */
#define WIFI_NCP_JOIN_MFP_CAPABLE BIT(5)
#define WIFI_NCP_JOIN_MFP_REQUIRED (BIT(5) | BIT(6))

#define WIFI_NCP_PSK_LEN 64
#define WIFI_NCP_LISTEN_INTERVAL_MULTIPLIER_DEFAULT 1
#define WIFI_NCP_WPS_SESSION_DISABLE 0
#define WIFI_NCP_SAE_PMKSA_CACHING_DISABLE 0

/* Followed by struct wifi_ncp_join_ap_info */
struct wifi_ncp_join_req {
	uint8_t reserved1;
	/* enum wifi_ncp_security */
	uint8_t security_type;
	int16_t power_level;
	uint8_t psk[WIFI_NCP_PSK_LEN];
	uint8_t ssid[WIFI_NCP_SSID_LEN];
	uint8_t join_feature_bitmap;
	uint8_t reserved2;
	uint8_t listen_interval_multiplier;
	uint8_t ssid_len;
	uint32_t listen_interval;
	uint8_t vap_id;
	uint8_t join_bssid[6];
	/* Extension of the management interface */
	uint8_t vif_type;
	uint8_t ap_channel;
	uint8_t bssid[6];
	uint8_t wps_session;
	uint8_t sae_pmksa_caching;
} __packed;

#define WIFI_NCP_RATES_LEN 16
#define WIFI_NCP_HT_IE_LEN 28
#define WIFI_NCP_COUNTRY_CODE_LEN 3
#define WIFI_NCP_COUNTRY_SUBBANDS_MAX 30

struct wifi_ncp_country_subband {
	uint8_t first_channel;
	uint8_t nb_channels;
	int8_t max_tx_power;
} __packed;

/* Description of the BSS to join, from its beacon */
struct wifi_ncp_join_ap_info {
	uint8_t channel;
	/* enum wifi_ncp_security */
	uint8_t sec_mode;
	uint8_t ssid[WIFI_NCP_SSID_LEN];
	uint8_t bssid[6];
	uint16_t beacon_interval;
	uint16_t capability_info;
	uint8_t ssid_len;
	uint8_t rates_len;
	uint8_t rates[WIFI_NCP_RATES_LEN];
	uint8_t ext_rates_len;
	uint8_t ext_rates[WIFI_NCP_RATES_LEN];
	uint8_t enc_mode;
	uint8_t enc_mode_bkp;
	/* HT capabilities element, with its header */
	uint8_t ht_cap_ie[WIFI_NCP_HT_IE_LEN];
	uint8_t ht_cap_present;
	uint8_t qos_enable;
	/* Cipher suite selector */
	uint16_t group_cipher;
	uint8_t vht_capable;
	uint8_t he_capable;
	uint8_t mfpc;
	uint8_t country_ie_found;
	uint8_t country_eid;
	uint8_t country_eid_len;
	uint8_t country_code[WIFI_NCP_COUNTRY_CODE_LEN];
	struct wifi_ncp_country_subband country_subbands[WIFI_NCP_COUNTRY_SUBBANDS_MAX];
	uint8_t tx_bssid_b5;
	uint8_t mbssid_index;
	uint8_t full_set_rx_periodicity;
	uint8_t max_bssid_indicator;
	uint8_t ap_rrm_capable;
} __packed;

/* Elements added to a management frame */
#define WIFI_NCP_IE_ASSOC_REQ 0
#define WIFI_NCP_IE_MAX 300

struct wifi_ncp_load_ie_req {
	uint16_t frame_type;
	uint16_t ie_len;
	uint8_t ie[WIFI_NCP_IE_MAX];
} __packed;

/* Keys */
#define WIFI_NCP_KEY_PTK 1
#define WIFI_NCP_KEY_GTK 2
#define WIFI_NCP_KEY_INSTALL BIT(7)
#define WIFI_NCP_KEY_MAX_LEN 32

struct wifi_ncp_set_keys_req {
	/* Low nibble: WIFI_NCP_KEY_PTK or WIFI_NCP_KEY_GTK, high nibble: the
	 * algorithm, enum wpa_alg
	 */
	uint8_t type;
	/* Bits 0-1: key index, WIFI_NCP_KEY_INSTALL: install, not only store */
	uint8_t key_id;
	uint8_t key[WIFI_NCP_KEY_MAX_LEN];
	/* Station, in access point mode */
	uint8_t mac[6];
	uint8_t key_len;
} __packed;

/* Disconnection */
#define WIFI_NCP_DISCONNECT_FROM_HOST 1

struct wifi_ncp_disconnect_req {
	/* WIFI_NCP_STA_MODE or WIFI_NCP_AP_MODE */
	uint16_t mode_flag;
	/* Station, in access point mode */
	uint8_t mac[6];
	uint8_t host_initiated;
	uint8_t supp_initiated_in_wps;
} __packed;

/* Statuses of the join confirmation */
#define WIFI_NCP_STATUS_DEAUTH_FROM_AP 0x08
#define WIFI_NCP_STATUS_DEAUTH_FROM_SUPPLICANT 0x45
#define WIFI_NCP_STATUS_JOIN_SAE_TRIGGER 0x68

/* Payload of the SAE commit status, one byte */
#define WIFI_NCP_SAE_COMMIT_TRUE 1

#endif /* ZEPHYR_DRIVERS_WIFI_SILABS_NCP_WIFI_NCP_API_H_ */

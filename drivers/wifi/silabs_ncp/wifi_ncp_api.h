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
	X(IND_CARD_READY,      0x00, WIFI_NCP_DIR_RX)                                          \
	X(CMD_NWP_INIT,        0x0D, WIFI_NCP_DIR_TX)                                          \
	X(CMD_BOOT_CONFIG,     0x10, WIFI_NCP_DIR_TX | WIFI_NCP_DIR_RX)                        \
	X(CMD_BAND,            0x11, WIFI_NCP_DIR_TX | WIFI_NCP_DIR_RX)                        \
	X(CMD_INIT,            0x12, WIFI_NCP_DIR_TX | WIFI_NCP_DIR_RX)                        \
	X(CMD_SCAN,            0x13, WIFI_NCP_DIR_TX | WIFI_NCP_DIR_RX)                        \
	X(CMD_SET_REGION,      0x1D, WIFI_NCP_DIR_TX | WIFI_NCP_DIR_RX)                        \
	X(IND_ON_AIR_MGMT_PKT, 0xAA, WIFI_NCP_DIR_RX)                                          \
	X(CMD_FEATURE_FRAME,   0xC8, WIFI_NCP_DIR_TX | WIFI_NCP_DIR_RX)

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

#endif /* ZEPHYR_DRIVERS_WIFI_SILABS_NCP_WIFI_NCP_API_H_ */

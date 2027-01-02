/*
 * Copyright (c) 2017 Intel Corporation.
 * Copyright 2024 NXP
 * Copyright (c) 2024 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief WiFi L2 stack public header
 * @ingroup wifi_mgmt
 */

#ifndef ZEPHYR_INCLUDE_NET_WIFI_MGMT_H_
#define ZEPHYR_INCLUDE_NET_WIFI_MGMT_H_

#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/wifi.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/offloaded_netdev.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @addtogroup wifi_mgmt
 * @{
 */

/* Management part definitions */

/** @cond INTERNAL_HIDDEN */

#define NET_WIFI_LAYER	NET_MGMT_LAYER_L2
#define NET_WIFI_CODE	NET_MGMT_LAYER_CODE_WIFI
#define NET_WIFI_BASE	(NET_MGMT_IFACE_BIT |			\
			 NET_MGMT_LAYER(NET_WIFI_LAYER) |	\
			 NET_MGMT_LAYER_CODE(NET_WIFI_CODE))
#define NET_WIFI_EVENT	(NET_WIFI_BASE | NET_MGMT_EVENT_BIT)

#ifdef CONFIG_WIFI_MGMT_SCAN_SSID_FILT_MAX
#define WIFI_MGMT_SCAN_SSID_FILT_MAX CONFIG_WIFI_MGMT_SCAN_SSID_FILT_MAX
#else
#define WIFI_MGMT_SCAN_SSID_FILT_MAX 1
#endif /* CONFIG_WIFI_MGMT_SCAN_SSID_FILT_MAX */

#ifdef CONFIG_WIFI_MGMT_SCAN_CHAN_MAX_MANUAL
#define WIFI_MGMT_SCAN_CHAN_MAX_MANUAL CONFIG_WIFI_MGMT_SCAN_CHAN_MAX_MANUAL
#else
#define WIFI_MGMT_SCAN_CHAN_MAX_MANUAL 1
#endif /* CONFIG_WIFI_MGMT_SCAN_CHAN_MAX_MANUAL */

#ifdef CONFIG_WIFI_ENT_IDENTITY_MAX_USERS
#define WIFI_ENT_IDENTITY_MAX_USERS CONFIG_WIFI_ENT_IDENTITY_MAX_USERS
#else
#define WIFI_ENT_IDENTITY_MAX_USERS 1
#endif /* CONFIG_WIFI_ENT_IDENTITY_MAX_USERS */

#define WIFI_MGMT_BAND_STR_SIZE_MAX 8
#define WIFI_MGMT_SCAN_MAX_BSS_CNT 65535

#define WIFI_MGMT_SKIP_INACTIVITY_POLL IS_ENABLED(CONFIG_WIFI_MGMT_AP_STA_SKIP_INACTIVITY_POLL)

#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_NAN
#define WIFI_NAN_MAX_SSI_LEN            CONFIG_WIFI_NAN_MAX_SSI_LEN
#define WIFI_NAN_MAX_SERVICE_NAME_LEN   64
/* Holds multi-line NAN_STATUS output from hostap. */
#define WIFI_NAN_RESP_SIZE              512
#define WIFI_NAN_MAX_SET_PARAM_LEN      32
#define WIFI_NAN_MAX_SET_VALUE_LEN      256
#endif /* CONFIG_WIFI_NM_WPA_SUPPLICANT_NAN */
/** @endcond */

/** @brief Wi-Fi management commands */
enum net_request_wifi_cmd {
	/** Scan for Wi-Fi networks */
	NET_REQUEST_WIFI_CMD_SCAN = 1,
	/** Connect to a Wi-Fi network */
	NET_REQUEST_WIFI_CMD_CONNECT,
	/** Disconnect from a Wi-Fi network */
	NET_REQUEST_WIFI_CMD_DISCONNECT,
	/** Enable AP mode */
	NET_REQUEST_WIFI_CMD_AP_ENABLE,
	/** Disable AP mode */
	NET_REQUEST_WIFI_CMD_AP_DISABLE,
	/** Set AP RTS threshold */
	NET_REQUEST_WIFI_CMD_AP_RTS_THRESHOLD,
	/** Get interface status */
	NET_REQUEST_WIFI_CMD_IFACE_STATUS,
	/** Set or get 11k status */
	NET_REQUEST_WIFI_CMD_11K_CONFIG,
	/** Send 11k neighbor request */
	NET_REQUEST_WIFI_CMD_11K_NEIGHBOR_REQUEST,
	/** Set power save status */
	NET_REQUEST_WIFI_CMD_PS,
	/** Setup or teardown TWT flow */
	NET_REQUEST_WIFI_CMD_TWT,
	/** Setup BTWT flow */
	NET_REQUEST_WIFI_CMD_BTWT,
	/** Get power save config */
	NET_REQUEST_WIFI_CMD_PS_CONFIG,
	/** Set or get regulatory domain */
	NET_REQUEST_WIFI_CMD_REG_DOMAIN,
	/** Set or get Mode of operation */
	NET_REQUEST_WIFI_CMD_MODE,
	/** Set or get packet filter setting for current mode */
	NET_REQUEST_WIFI_CMD_PACKET_FILTER,
	/** Set or get Wi-Fi channel for Monitor or TX-Injection mode */
	NET_REQUEST_WIFI_CMD_CHANNEL,
	/** Disconnect a STA from AP */
	NET_REQUEST_WIFI_CMD_AP_STA_DISCONNECT,
	/** Get Wi-Fi driver and Firmware versions */
	NET_REQUEST_WIFI_CMD_VERSION,
	/** Get Wi-Fi latest connection parameters */
	NET_REQUEST_WIFI_CMD_CONN_PARAMS,
	/** Set RTS threshold */
	NET_REQUEST_WIFI_CMD_RTS_THRESHOLD,
	/** Configure AP parameter */
	NET_REQUEST_WIFI_CMD_AP_CONFIG_PARAM,
	/** Configure STA parameter */
	NET_REQUEST_WIFI_CMD_CONFIG_PARAM,
	/** DPP actions */
	NET_REQUEST_WIFI_CMD_DPP,
	/** NAN actions */
	NET_REQUEST_WIFI_CMD_NAN,
	/** BSS transition management query */
	NET_REQUEST_WIFI_CMD_BTM_QUERY,
	/** Flush PMKSA cache entries */
	NET_REQUEST_WIFI_CMD_PMKSA_FLUSH,
	/** Set enterprise mode credential */
	NET_REQUEST_WIFI_CMD_ENTERPRISE_CREDS,
	/** Get RTS threshold */
	NET_REQUEST_WIFI_CMD_RTS_THRESHOLD_CONFIG,
	/** WPS config */
	NET_REQUEST_WIFI_CMD_WPS_CONFIG,
#ifdef CONFIG_WIFI_CREDENTIALS_CONNECT_STORED
	/** Connect to APs stored using wifi_credentials library. */
	NET_REQUEST_WIFI_CMD_CONNECT_STORED,
#endif
	/** Start roaming */
	NET_REQUEST_WIFI_CMD_START_ROAMING,
	/** Neighbor report complete */
	NET_REQUEST_WIFI_CMD_NEIGHBOR_REP_COMPLETE,
	/** Specific scan */
	NET_REQUEST_WIFI_CMD_CANDIDATE_SCAN,
	/** AP WPS config */
	NET_REQUEST_WIFI_CMD_AP_WPS_CONFIG,
	/** Configure BSS maximum idle period */
	NET_REQUEST_WIFI_CMD_BSS_MAX_IDLE_PERIOD,
	/** Configure background scanning */
	NET_REQUEST_WIFI_CMD_BGSCAN,
	/** Wi-Fi Direct (P2P) operations*/
	NET_REQUEST_WIFI_CMD_P2P_OPER,
	/** Get one entry from the PMKSA cache by index */
	NET_REQUEST_WIFI_CMD_PMKSA_GET,
	/** Flush externally managed PMKSA cache state */
	NET_REQUEST_WIFI_CMD_PMKSA_FLUSH_EXTERNAL,
#ifdef CONFIG_WIFI_MGMT_RANGING
	/** Start a ranging (distance) session against one or more peers. */
	NET_REQUEST_WIFI_CMD_RANGING_START,
	/** Cancel an ongoing ranging session. */
	NET_REQUEST_WIFI_CMD_RANGING_CANCEL,
	/** Enable or disable the local ranging responder role. */
	NET_REQUEST_WIFI_CMD_RANGING_RESPONDER,
	/** Read local ranging and location capabilities (synchronous get). */
	NET_REQUEST_WIFI_CMD_RANGING_CAPS,
	/** Read a peer's advertised ranging capability (synchronous get). */
	NET_REQUEST_WIFI_CMD_RANGING_PEER_CAPS,
#endif /* CONFIG_WIFI_MGMT_RANGING */
#ifdef CONFIG_WIFI_MGMT_LOCATION
	/** Get or set this device's advertised location (LCI + civic). */
	NET_REQUEST_WIFI_CMD_LOCATION_SELF,
#endif /* CONFIG_WIFI_MGMT_LOCATION */
	/** @cond INTERNAL_HIDDEN */
	NET_REQUEST_WIFI_CMD_MAX
	/** @endcond */
};

/** Request a Wi-Fi scan */
#define NET_REQUEST_WIFI_SCAN					\
	(NET_WIFI_BASE | NET_REQUEST_WIFI_CMD_SCAN)

NET_MGMT_DEFINE_REQUEST_HANDLER(NET_REQUEST_WIFI_SCAN);

/** Request a Wi-Fi connect */
#define NET_REQUEST_WIFI_CONNECT				\
	(NET_WIFI_BASE | NET_REQUEST_WIFI_CMD_CONNECT)

NET_MGMT_DEFINE_REQUEST_HANDLER(NET_REQUEST_WIFI_CONNECT);

/** Request a Wi-Fi disconnect */
#define NET_REQUEST_WIFI_DISCONNECT				\
	(NET_WIFI_BASE | NET_REQUEST_WIFI_CMD_DISCONNECT)

NET_MGMT_DEFINE_REQUEST_HANDLER(NET_REQUEST_WIFI_DISCONNECT);

/** Request a Wi-Fi access point enable */
#define NET_REQUEST_WIFI_AP_ENABLE				\
	(NET_WIFI_BASE | NET_REQUEST_WIFI_CMD_AP_ENABLE)

NET_MGMT_DEFINE_REQUEST_HANDLER(NET_REQUEST_WIFI_AP_ENABLE);

/** Request a Wi-Fi access point disable */
#define NET_REQUEST_WIFI_AP_DISABLE				\
	(NET_WIFI_BASE | NET_REQUEST_WIFI_CMD_AP_DISABLE)

NET_MGMT_DEFINE_REQUEST_HANDLER(NET_REQUEST_WIFI_AP_DISABLE);

/** Request a Wi-Fi RTS threshold */
#define NET_REQUEST_WIFI_AP_RTS_THRESHOLD				\
	(NET_WIFI_BASE | NET_REQUEST_WIFI_CMD_AP_RTS_THRESHOLD)

NET_MGMT_DEFINE_REQUEST_HANDLER(NET_REQUEST_WIFI_AP_RTS_THRESHOLD);

/** Request a Wi-Fi network interface status */
#define NET_REQUEST_WIFI_IFACE_STATUS				\
	(NET_WIFI_BASE | NET_REQUEST_WIFI_CMD_IFACE_STATUS)

NET_MGMT_DEFINE_REQUEST_HANDLER(NET_REQUEST_WIFI_IFACE_STATUS);

/** Request a Wi-Fi 11k configuration */
#define NET_REQUEST_WIFI_11K_CONFIG				\
	(NET_WIFI_BASE | NET_REQUEST_WIFI_CMD_11K_CONFIG)

NET_MGMT_DEFINE_REQUEST_HANDLER(NET_REQUEST_WIFI_11K_CONFIG);

/** Request a Wi-Fi 11k neighbor request */
#define NET_REQUEST_WIFI_11K_NEIGHBOR_REQUEST			\
	(NET_WIFI_BASE | NET_REQUEST_WIFI_CMD_11K_NEIGHBOR_REQUEST)

NET_MGMT_DEFINE_REQUEST_HANDLER(NET_REQUEST_WIFI_11K_NEIGHBOR_REQUEST);

/** Request a Wi-Fi power save */
#define NET_REQUEST_WIFI_PS					\
	(NET_WIFI_BASE | NET_REQUEST_WIFI_CMD_PS)

NET_MGMT_DEFINE_REQUEST_HANDLER(NET_REQUEST_WIFI_PS);

/** Request a Wi-Fi TWT */
#define NET_REQUEST_WIFI_TWT					\
	(NET_WIFI_BASE | NET_REQUEST_WIFI_CMD_TWT)

NET_MGMT_DEFINE_REQUEST_HANDLER(NET_REQUEST_WIFI_TWT);

/** Request a Wi-Fi broadcast TWT flow setup */
#define NET_REQUEST_WIFI_BTWT			\
	(NET_WIFI_BASE | NET_REQUEST_WIFI_CMD_BTWT)

NET_MGMT_DEFINE_REQUEST_HANDLER(NET_REQUEST_WIFI_BTWT);

/** Request a Wi-Fi power save configuration */
#define NET_REQUEST_WIFI_PS_CONFIG				\
	(NET_WIFI_BASE | NET_REQUEST_WIFI_CMD_PS_CONFIG)

NET_MGMT_DEFINE_REQUEST_HANDLER(NET_REQUEST_WIFI_PS_CONFIG);

/** Request a Wi-Fi regulatory domain */
#define NET_REQUEST_WIFI_REG_DOMAIN				\
	(NET_WIFI_BASE | NET_REQUEST_WIFI_CMD_REG_DOMAIN)

NET_MGMT_DEFINE_REQUEST_HANDLER(NET_REQUEST_WIFI_REG_DOMAIN);

/** Request current Wi-Fi mode */
#define NET_REQUEST_WIFI_MODE					\
	(NET_WIFI_BASE | NET_REQUEST_WIFI_CMD_MODE)

NET_MGMT_DEFINE_REQUEST_HANDLER(NET_REQUEST_WIFI_MODE);

/** Request Wi-Fi packet filter */
#define NET_REQUEST_WIFI_PACKET_FILTER				\
	(NET_WIFI_BASE | NET_REQUEST_WIFI_CMD_PACKET_FILTER)

NET_MGMT_DEFINE_REQUEST_HANDLER(NET_REQUEST_WIFI_PACKET_FILTER);

/** Request a Wi-Fi channel */
#define NET_REQUEST_WIFI_CHANNEL				\
	(NET_WIFI_BASE | NET_REQUEST_WIFI_CMD_CHANNEL)

NET_MGMT_DEFINE_REQUEST_HANDLER(NET_REQUEST_WIFI_CHANNEL);

/** Request a Wi-Fi access point to disconnect a station */
#define NET_REQUEST_WIFI_AP_STA_DISCONNECT			\
	(NET_WIFI_BASE | NET_REQUEST_WIFI_CMD_AP_STA_DISCONNECT)

NET_MGMT_DEFINE_REQUEST_HANDLER(NET_REQUEST_WIFI_AP_STA_DISCONNECT);

/** Request a Wi-Fi version */
#define NET_REQUEST_WIFI_VERSION				\
	(NET_WIFI_BASE | NET_REQUEST_WIFI_CMD_VERSION)

NET_MGMT_DEFINE_REQUEST_HANDLER(NET_REQUEST_WIFI_VERSION);

/** Request a Wi-Fi connection parameters */
#define NET_REQUEST_WIFI_CONN_PARAMS                           \
	(NET_WIFI_BASE | NET_REQUEST_WIFI_CMD_CONN_PARAMS)

NET_MGMT_DEFINE_REQUEST_HANDLER(NET_REQUEST_WIFI_CONN_PARAMS);

/** Request a Wi-Fi RTS threshold */
#define NET_REQUEST_WIFI_RTS_THRESHOLD				\
	(NET_WIFI_BASE | NET_REQUEST_WIFI_CMD_RTS_THRESHOLD)

NET_MGMT_DEFINE_REQUEST_HANDLER(NET_REQUEST_WIFI_RTS_THRESHOLD);

/** Request a Wi-Fi AP parameters configuration */
#define NET_REQUEST_WIFI_AP_CONFIG_PARAM         \
	(NET_WIFI_BASE | NET_REQUEST_WIFI_CMD_AP_CONFIG_PARAM)

NET_MGMT_DEFINE_REQUEST_HANDLER(NET_REQUEST_WIFI_AP_CONFIG_PARAM);

/** Request a Wi-Fi STA parameters configuration */
#define NET_REQUEST_WIFI_CONFIG_PARAM         \
	(NET_WIFI_BASE | NET_REQUEST_WIFI_CMD_CONFIG_PARAM)

NET_MGMT_DEFINE_REQUEST_HANDLER(NET_REQUEST_WIFI_CONFIG_PARAM);

#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_DPP
/** Request a Wi-Fi DPP operation */
#define NET_REQUEST_WIFI_DPP			\
	(NET_WIFI_BASE | NET_REQUEST_WIFI_CMD_DPP)

NET_MGMT_DEFINE_REQUEST_HANDLER(NET_REQUEST_WIFI_DPP);
#endif /* CONFIG_WIFI_NM_WPA_SUPPLICANT_DPP */

#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_NAN
/** Request a Wi-Fi NAN operation */
#define NET_REQUEST_WIFI_NAN			\
	(NET_WIFI_BASE | NET_REQUEST_WIFI_CMD_NAN)

NET_MGMT_DEFINE_REQUEST_HANDLER(NET_REQUEST_WIFI_NAN);
#endif /* CONFIG_WIFI_NM_WPA_SUPPLICANT_NAN */

/** Request a Wi-Fi BTM query */
#define NET_REQUEST_WIFI_BTM_QUERY (NET_WIFI_BASE | NET_REQUEST_WIFI_CMD_BTM_QUERY)

NET_MGMT_DEFINE_REQUEST_HANDLER(NET_REQUEST_WIFI_BTM_QUERY);

/** Request a Wi-Fi PMKSA cache entries flush */
#define NET_REQUEST_WIFI_PMKSA_FLUSH                           \
	(NET_WIFI_BASE | NET_REQUEST_WIFI_CMD_PMKSA_FLUSH)

NET_MGMT_DEFINE_REQUEST_HANDLER(NET_REQUEST_WIFI_PMKSA_FLUSH);

/** Request one Wi-Fi PMKSA cache entry by index.
 *
 * GET clears the output entry before dispatch and on every error, and
 * preserves the input index. On -ENOENT, entry_count contains the cache size.
 */
#define NET_REQUEST_WIFI_PMKSA_GET (NET_WIFI_BASE | NET_REQUEST_WIFI_CMD_PMKSA_GET)

NET_MGMT_DEFINE_REQUEST_HANDLER(NET_REQUEST_WIFI_PMKSA_GET);

/** Flush only backend PMKSA cache state managed outside the application. */
#define NET_REQUEST_WIFI_PMKSA_FLUSH_EXTERNAL                                                      \
	(NET_WIFI_BASE | NET_REQUEST_WIFI_CMD_PMKSA_FLUSH_EXTERNAL)

NET_MGMT_DEFINE_REQUEST_HANDLER(NET_REQUEST_WIFI_PMKSA_FLUSH_EXTERNAL);

/** Set Wi-Fi enterprise mode CA/client Cert and key */
#define NET_REQUEST_WIFI_ENTERPRISE_CREDS                               \
	(NET_WIFI_BASE | NET_REQUEST_WIFI_CMD_ENTERPRISE_CREDS)

NET_MGMT_DEFINE_REQUEST_HANDLER(NET_REQUEST_WIFI_ENTERPRISE_CREDS);

/** Request a Wi-Fi RTS threshold configuration */
#define NET_REQUEST_WIFI_RTS_THRESHOLD_CONFIG				\
	(NET_WIFI_BASE | NET_REQUEST_WIFI_CMD_RTS_THRESHOLD_CONFIG)

NET_MGMT_DEFINE_REQUEST_HANDLER(NET_REQUEST_WIFI_RTS_THRESHOLD_CONFIG);

/** Request a Wi-Fi WPS configuration */
#define NET_REQUEST_WIFI_WPS_CONFIG (NET_WIFI_BASE | NET_REQUEST_WIFI_CMD_WPS_CONFIG)

NET_MGMT_DEFINE_REQUEST_HANDLER(NET_REQUEST_WIFI_WPS_CONFIG);
#ifdef CONFIG_WIFI_CREDENTIALS_CONNECT_STORED
/**
 * Request a Wi-Fi connect using the stored credentials.
 *
 * The stored networks are tried first, then the statically configured network, if any.
 * It stops at the first network for which NET_REQUEST_WIFI_CONNECT returns 0.
 * The connection result is reported later with NET_EVENT_WIFI_CONNECT_RESULT.
 *
 * When a network manager is used, call this only after it manages the interface.
 * For example, after the interface goes admin-up, wait for NET_EVENT_SUPPLICANT_IFACE_ADDED.
 * Otherwise, the request fails with -ENOTSUP.
 *
 * @ref net_mgmt() returns:
 * - 0 - A connect request was sent, or no credentials are stored. Some drivers
 *   also return 0 when they are already connected or connecting.
 * - Negative error code - NET_REQUEST_WIFI_CONNECT failed for all networks tried.
 *   This is the code from errno.h returned for the last network tried, such as -ENOTSUP.
 */
#define NET_REQUEST_WIFI_CONNECT_STORED (NET_WIFI_BASE | NET_REQUEST_WIFI_CMD_CONNECT_STORED)

NET_MGMT_DEFINE_REQUEST_HANDLER(NET_REQUEST_WIFI_CONNECT_STORED);
#endif

/** Request a Wi-Fi roaming start */
#define NET_REQUEST_WIFI_START_ROAMING				\
	(NET_WIFI_BASE | NET_REQUEST_WIFI_CMD_START_ROAMING)

NET_MGMT_DEFINE_REQUEST_HANDLER(NET_REQUEST_WIFI_START_ROAMING);

/** Notify that processing of a Wi-Fi neighbor report is complete */
#define NET_REQUEST_WIFI_NEIGHBOR_REP_COMPLETE			\
	(NET_WIFI_BASE | NET_REQUEST_WIFI_CMD_NEIGHBOR_REP_COMPLETE)

NET_MGMT_DEFINE_REQUEST_HANDLER(NET_REQUEST_WIFI_NEIGHBOR_REP_COMPLETE);

/** Request a Wi-Fi BSS maximum idle period configuration */
#define NET_REQUEST_WIFI_BSS_MAX_IDLE_PERIOD				\
	(NET_WIFI_BASE | NET_REQUEST_WIFI_CMD_BSS_MAX_IDLE_PERIOD)

NET_MGMT_DEFINE_REQUEST_HANDLER(NET_REQUEST_WIFI_BSS_MAX_IDLE_PERIOD);

/** Request a Wi-Fi background scan configuration */
#define NET_REQUEST_WIFI_BGSCAN					\
	(NET_WIFI_BASE | NET_REQUEST_WIFI_CMD_BGSCAN)

NET_MGMT_DEFINE_REQUEST_HANDLER(NET_REQUEST_WIFI_BGSCAN);

/** Request a Wi-Fi Direct (P2P) operation */
#define NET_REQUEST_WIFI_P2P_OPER						\
	(NET_WIFI_BASE | NET_REQUEST_WIFI_CMD_P2P_OPER)

NET_MGMT_DEFINE_REQUEST_HANDLER(NET_REQUEST_WIFI_P2P_OPER);

#ifdef CONFIG_WIFI_MGMT_RANGING
#ifdef CONFIG_WIFI_MGMT_RANGING_INITIATOR
/** Start a ranging session */
#define NET_REQUEST_WIFI_RANGING_START					\
	(NET_WIFI_BASE | NET_REQUEST_WIFI_CMD_RANGING_START)

NET_MGMT_DEFINE_REQUEST_HANDLER(NET_REQUEST_WIFI_RANGING_START);

/** Cancel a ranging session */
#define NET_REQUEST_WIFI_RANGING_CANCEL					\
	(NET_WIFI_BASE | NET_REQUEST_WIFI_CMD_RANGING_CANCEL)

NET_MGMT_DEFINE_REQUEST_HANDLER(NET_REQUEST_WIFI_RANGING_CANCEL);
#endif /* CONFIG_WIFI_MGMT_RANGING_INITIATOR */

#ifdef CONFIG_WIFI_MGMT_RANGING_RESPONDER
/** Configure the local ranging responder role */
#define NET_REQUEST_WIFI_RANGING_RESPONDER				\
	(NET_WIFI_BASE | NET_REQUEST_WIFI_CMD_RANGING_RESPONDER)

NET_MGMT_DEFINE_REQUEST_HANDLER(NET_REQUEST_WIFI_RANGING_RESPONDER);
#endif /* CONFIG_WIFI_MGMT_RANGING_RESPONDER */

/** Read local ranging and location capabilities */
#define NET_REQUEST_WIFI_RANGING_CAPS					\
	(NET_WIFI_BASE | NET_REQUEST_WIFI_CMD_RANGING_CAPS)

NET_MGMT_DEFINE_REQUEST_HANDLER(NET_REQUEST_WIFI_RANGING_CAPS);

/** Read a peer's advertised ranging capability */
#define NET_REQUEST_WIFI_RANGING_PEER_CAPS				\
	(NET_WIFI_BASE | NET_REQUEST_WIFI_CMD_RANGING_PEER_CAPS)

NET_MGMT_DEFINE_REQUEST_HANDLER(NET_REQUEST_WIFI_RANGING_PEER_CAPS);
#endif /* CONFIG_WIFI_MGMT_RANGING */

#ifdef CONFIG_WIFI_MGMT_LOCATION
/** Get or set the location this device advertises */
#define NET_REQUEST_WIFI_LOCATION_SELF					\
	(NET_WIFI_BASE | NET_REQUEST_WIFI_CMD_LOCATION_SELF)

NET_MGMT_DEFINE_REQUEST_HANDLER(NET_REQUEST_WIFI_LOCATION_SELF);
#endif /* CONFIG_WIFI_MGMT_LOCATION */

/** @cond INTERNAL_HIDDEN */

enum {
	NET_EVENT_WIFI_CMD_SCAN_RESULT_VAL,
	NET_EVENT_WIFI_CMD_SCAN_DONE_VAL,
	NET_EVENT_WIFI_CMD_CONNECT_RESULT_VAL,
	NET_EVENT_WIFI_CMD_DISCONNECT_RESULT_VAL,
	NET_EVENT_WIFI_CMD_IFACE_STATUS_VAL,
	NET_EVENT_WIFI_CMD_TWT_VAL,
	NET_EVENT_WIFI_CMD_TWT_SLEEP_STATE_VAL,
	NET_EVENT_WIFI_CMD_RAW_SCAN_RESULT_VAL,
	NET_EVENT_WIFI_CMD_DISCONNECT_COMPLETE_VAL,
	NET_EVENT_WIFI_CMD_SIGNAL_CHANGE_VAL,
	NET_EVENT_WIFI_CMD_NEIGHBOR_REP_RECEIVED_VAL,
	NET_EVENT_WIFI_CMD_NEIGHBOR_REP_COMPLETE_VAL,
	NET_EVENT_WIFI_CMD_AP_ENABLE_RESULT_VAL,
	NET_EVENT_WIFI_CMD_AP_DISABLE_RESULT_VAL,
	NET_EVENT_WIFI_CMD_AP_STA_CONNECTED_VAL,
	NET_EVENT_WIFI_CMD_AP_STA_DISCONNECTED_VAL,
	NET_EVENT_WIFI_CMD_SUPPLICANT_VAL,
	NET_EVENT_WIFI_CMD_P2P_DEVICE_FOUND_VAL,
	NET_EVENT_WIFI_CMD_NAN_DISCOVERY_RESULT_VAL,
	NET_EVENT_WIFI_CMD_NAN_REPLIED_VAL,
	NET_EVENT_WIFI_CMD_NAN_PUBLISH_TERMINATED_VAL,
	NET_EVENT_WIFI_CMD_NAN_SUBSCRIBE_TERMINATED_VAL,
	NET_EVENT_WIFI_CMD_NAN_RECEIVE_VAL,
	NET_EVENT_WIFI_CMD_PMKSA_CACHE_ADDED_VAL,
	NET_EVENT_WIFI_CMD_PMKSA_CACHE_REMOVED_VAL,
	NET_EVENT_WIFI_CMD_RANGING_RESULT_VAL,
	NET_EVENT_WIFI_CMD_RANGING_DONE_VAL,
	NET_EVENT_WIFI_CMD_LOCATION_RESULT_VAL,

	NET_EVENT_WIFI_CMD_MAX,
};

BUILD_ASSERT(NET_EVENT_WIFI_CMD_MAX <= NET_MGMT_MAX_COMMANDS,
	     "Number of events in net_event_wifi_cmd exceeds the limit");

/** @endcond */

/** @brief Wi-Fi management events */
enum net_event_wifi_cmd {
	/** Scan results available */
	NET_MGMT_CMD(NET_EVENT_WIFI_CMD_SCAN_RESULT),
	/** Scan done */
	NET_MGMT_CMD(NET_EVENT_WIFI_CMD_SCAN_DONE),
	/** Connect result */
	NET_MGMT_CMD(NET_EVENT_WIFI_CMD_CONNECT_RESULT),
	/** Disconnect result */
	NET_MGMT_CMD(NET_EVENT_WIFI_CMD_DISCONNECT_RESULT),
	/** Interface status */
	NET_MGMT_CMD(NET_EVENT_WIFI_CMD_IFACE_STATUS),
	/** TWT events */
	NET_MGMT_CMD(NET_EVENT_WIFI_CMD_TWT),
	/** TWT sleep status: awake or sleeping, can be used by application
	 * to determine if it can send data or not.
	 */
	NET_MGMT_CMD(NET_EVENT_WIFI_CMD_TWT_SLEEP_STATE),
	/** Raw scan results available */
	NET_MGMT_CMD(NET_EVENT_WIFI_CMD_RAW_SCAN_RESULT),
	/** Disconnect complete */
	NET_MGMT_CMD(NET_EVENT_WIFI_CMD_DISCONNECT_COMPLETE),
	/** Signal change event */
	NET_MGMT_CMD(NET_EVENT_WIFI_CMD_SIGNAL_CHANGE),
	/** Neighbor Report */
	NET_MGMT_CMD(NET_EVENT_WIFI_CMD_NEIGHBOR_REP_RECEIVED),
	/** Neighbor Report complete */
	NET_MGMT_CMD(NET_EVENT_WIFI_CMD_NEIGHBOR_REP_COMPLETE),
	/** AP mode enable result */
	NET_MGMT_CMD(NET_EVENT_WIFI_CMD_AP_ENABLE_RESULT),
	/** AP mode disable result */
	NET_MGMT_CMD(NET_EVENT_WIFI_CMD_AP_DISABLE_RESULT),
	/** STA connected to AP */
	NET_MGMT_CMD(NET_EVENT_WIFI_CMD_AP_STA_CONNECTED),
	/** STA disconnected from AP */
	NET_MGMT_CMD(NET_EVENT_WIFI_CMD_AP_STA_DISCONNECTED),
	/** Supplicant specific event */
	NET_MGMT_CMD(NET_EVENT_WIFI_CMD_SUPPLICANT),
	/** P2P device found */
	NET_MGMT_CMD(NET_EVENT_WIFI_CMD_P2P_DEVICE_FOUND),
	/** An entry was added to the backend PMKSA cache */
	NET_MGMT_CMD(NET_EVENT_WIFI_CMD_PMKSA_CACHE_ADDED),
	/** An entry was removed from the backend PMKSA cache */
	NET_MGMT_CMD(NET_EVENT_WIFI_CMD_PMKSA_CACHE_REMOVED),
#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_NAN
	/** Supplicant specific event */
	NET_MGMT_CMD(NET_EVENT_WIFI_CMD_NAN_DISCOVERY_RESULT),
	/** Supplicant specific event */
	NET_MGMT_CMD(NET_EVENT_WIFI_CMD_NAN_REPLIED),
	/** Supplicant specific event */
	NET_MGMT_CMD(NET_EVENT_WIFI_CMD_NAN_PUBLISH_TERMINATED),
	/** Supplicant specific event */
	NET_MGMT_CMD(NET_EVENT_WIFI_CMD_NAN_SUBSCRIBE_TERMINATED),
	/** Supplicant specific event */
	NET_MGMT_CMD(NET_EVENT_WIFI_CMD_NAN_RECEIVE),
#endif
#ifdef CONFIG_WIFI_MGMT_RANGING
	/** Ranging result event */
	NET_MGMT_CMD(NET_EVENT_WIFI_CMD_RANGING_RESULT),
	/** Ranging result completion event */
	NET_MGMT_CMD(NET_EVENT_WIFI_CMD_RANGING_DONE),
#endif
#ifdef CONFIG_WIFI_MGMT_LOCATION
	/** Location command result */
	NET_MGMT_CMD(NET_EVENT_WIFI_CMD_LOCATION_RESULT),
#endif
};

/** Event emitted for Wi-Fi scan result */
#define NET_EVENT_WIFI_SCAN_RESULT				\
	(NET_WIFI_EVENT | NET_EVENT_WIFI_CMD_SCAN_RESULT)

/** Event emitted when Wi-Fi scan is done */
#define NET_EVENT_WIFI_SCAN_DONE				\
	(NET_WIFI_EVENT | NET_EVENT_WIFI_CMD_SCAN_DONE)

/** Event emitted for Wi-Fi connect result */
#define NET_EVENT_WIFI_CONNECT_RESULT				\
	(NET_WIFI_EVENT | NET_EVENT_WIFI_CMD_CONNECT_RESULT)

/** Event emitted for Wi-Fi disconnect result */
#define NET_EVENT_WIFI_DISCONNECT_RESULT			\
	(NET_WIFI_EVENT | NET_EVENT_WIFI_CMD_DISCONNECT_RESULT)

/** Event emitted for Wi-Fi network interface status */
#define NET_EVENT_WIFI_IFACE_STATUS				\
	(NET_WIFI_EVENT | NET_EVENT_WIFI_CMD_IFACE_STATUS)

/** Event emitted for Wi-Fi TWT information */
#define NET_EVENT_WIFI_TWT					\
	(NET_WIFI_EVENT | NET_EVENT_WIFI_CMD_TWT)

/** Event emitted for Wi-Fi TWT sleep state */
#define NET_EVENT_WIFI_TWT_SLEEP_STATE				\
	(NET_WIFI_EVENT | NET_EVENT_WIFI_CMD_TWT_SLEEP_STATE)

/** Event emitted for Wi-Fi raw scan result */
#define NET_EVENT_WIFI_RAW_SCAN_RESULT                          \
	(NET_WIFI_EVENT | NET_EVENT_WIFI_CMD_RAW_SCAN_RESULT)

/** Event emitted Wi-Fi disconnect is completed */
#define NET_EVENT_WIFI_DISCONNECT_COMPLETE			\
	(NET_WIFI_EVENT | NET_EVENT_WIFI_CMD_DISCONNECT_COMPLETE)

/** Event signal change of connected AP */
#define NET_EVENT_WIFI_SIGNAL_CHANGE				\
	(NET_WIFI_EVENT | NET_EVENT_WIFI_CMD_SIGNAL_CHANGE)

/** Event Neighbor Report Completed */
#define NET_EVENT_WIFI_NEIGHBOR_REP_COMP			\
	(NET_WIFI_EVENT | NET_EVENT_WIFI_CMD_NEIGHBOR_REP_COMPLETE)

/** Event emitted for Wi-Fi access point enable result */
#define NET_EVENT_WIFI_AP_ENABLE_RESULT				\
	(NET_WIFI_EVENT | NET_EVENT_WIFI_CMD_AP_ENABLE_RESULT)

/** Event emitted for Wi-Fi access point disable result */
#define NET_EVENT_WIFI_AP_DISABLE_RESULT			\
	(NET_WIFI_EVENT | NET_EVENT_WIFI_CMD_AP_DISABLE_RESULT)

/** Event emitted when Wi-Fi station is connected in AP mode */
#define NET_EVENT_WIFI_AP_STA_CONNECTED				\
	(NET_WIFI_EVENT | NET_EVENT_WIFI_CMD_AP_STA_CONNECTED)

/** Event emitted Wi-Fi station is disconnected from AP */
#define NET_EVENT_WIFI_AP_STA_DISCONNECTED			\
	(NET_WIFI_EVENT | NET_EVENT_WIFI_CMD_AP_STA_DISCONNECTED)

/** Event emitted for P2P device found event */
#define NET_EVENT_WIFI_P2P_DEVICE_FOUND				\
	(NET_WIFI_EVENT | NET_EVENT_WIFI_CMD_P2P_DEVICE_FOUND)

/** Event emitted when a backend PMKSA cache entry is added. */
#define NET_EVENT_WIFI_PMKSA_CACHE_ADDED (NET_WIFI_EVENT | NET_EVENT_WIFI_CMD_PMKSA_CACHE_ADDED)

/** Event emitted when a backend PMKSA cache entry is removed. */
#define NET_EVENT_WIFI_PMKSA_CACHE_REMOVED (NET_WIFI_EVENT | NET_EVENT_WIFI_CMD_PMKSA_CACHE_REMOVED)

#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_P2P
/** Maximum length for P2P device name */
#define WIFI_P2P_DEVICE_NAME_MAX_LEN 32
/** Size of P2P primary device type (8 bytes) */
#define WIFI_P2P_PRI_DEV_TYPE_SIZE 8
/** Maximum length for P2P primary device type string */
#define WIFI_P2P_PRI_DEV_TYPE_STR_MAX_LEN 32
/** Maximum length for P2P WPS configuration methods string */
#define WIFI_P2P_CONFIG_METHODS_STR_MAX_LEN 16
/** Maximum length for P2P manufacturer name */
#define WIFI_P2P_MANUFACTURER_MAX_LEN 64
/** Maximum length for P2P model name */
#define WIFI_P2P_MODEL_NAME_MAX_LEN 32

/** @brief Wi-Fi P2P device info */
struct wifi_p2p_device_info {
	/** Device MAC address */
	uint8_t mac[WIFI_MAC_ADDR_LEN];
	/** Device name (max 32 chars + null terminator) */
	char device_name[WIFI_P2P_DEVICE_NAME_MAX_LEN + 1];
	/** Primary device type */
	uint8_t pri_dev_type[WIFI_P2P_PRI_DEV_TYPE_SIZE];
	/** Primary device type string */
	char pri_dev_type_str[WIFI_P2P_PRI_DEV_TYPE_STR_MAX_LEN];
	/** Signal strength (RSSI) */
	int8_t rssi;
	/** WPS configuration methods supported */
	uint16_t config_methods;
	/** WPS configuration methods string */
	char config_methods_str[WIFI_P2P_CONFIG_METHODS_STR_MAX_LEN];
	/** Device capability */
	uint8_t dev_capab;
	/** Group capability */
	uint8_t group_capab;
	/** Manufacturer (max 64 chars + null terminator) */
	char manufacturer[WIFI_P2P_MANUFACTURER_MAX_LEN + 1];
	/** Model name (max 32 chars + null terminator) */
	char model_name[WIFI_P2P_MODEL_NAME_MAX_LEN + 1];
};
#endif /* CONFIG_WIFI_NM_WPA_SUPPLICANT_P2P */

#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_NAN
/** Event emitted when NAN discovery result (subscriber found publisher) */
#define NET_EVENT_WIFI_NAN_DISCOVERY_RESULT			\
	(NET_WIFI_EVENT | NET_EVENT_WIFI_CMD_NAN_DISCOVERY_RESULT)

/** Event emitted when NAN publisher received subscribe request */
#define NET_EVENT_WIFI_NAN_REPLIED				\
	(NET_WIFI_EVENT | NET_EVENT_WIFI_CMD_NAN_REPLIED)

/** Event emitted when NAN publish is terminated */
#define NET_EVENT_WIFI_NAN_PUBLISH_TERMINATED			\
	(NET_WIFI_EVENT | NET_EVENT_WIFI_CMD_NAN_PUBLISH_TERMINATED)

/** Event emitted when NAN subscribe is terminated */
#define NET_EVENT_WIFI_NAN_SUBSCRIBE_TERMINATED			\
	(NET_WIFI_EVENT | NET_EVENT_WIFI_CMD_NAN_SUBSCRIBE_TERMINATED)

/** Event emitted NAN follow-up message is received */
#define NET_EVENT_WIFI_NAN_RECEIVE				\
	(NET_WIFI_EVENT | NET_EVENT_WIFI_CMD_NAN_RECEIVE)
#endif /* CONFIG_WIFI_NM_WPA_SUPPLICANT_NAN */

#ifdef CONFIG_WIFI_MGMT_RANGING
/** Event emitted for a per-peer Wi-Fi ranging result */
#define NET_EVENT_WIFI_RANGING_RESULT					\
	(NET_WIFI_EVENT | NET_EVENT_WIFI_CMD_RANGING_RESULT)

/** Event emitted when a Wi-Fi ranging session closes */
#define NET_EVENT_WIFI_RANGING_DONE					\
	(NET_WIFI_EVENT | NET_EVENT_WIFI_CMD_RANGING_DONE)
#endif /* CONFIG_WIFI_MGMT_RANGING */

#ifdef CONFIG_WIFI_MGMT_LOCATION
/** Event emitted with a peer's decoded coordinates */
#define NET_EVENT_WIFI_LOCATION_RESULT					\
	(NET_WIFI_EVENT | NET_EVENT_WIFI_CMD_LOCATION_RESULT)
#endif /* CONFIG_WIFI_MGMT_LOCATION */

/** @brief Wi-Fi version */
struct wifi_version {
	/** Driver version */
	const char *drv_version;
	/** Firmware version */
	const char *fw_version;
};

/**
 * @brief Wi-Fi structure to uniquely identify a band-channel pair
 */
struct wifi_band_channel {
	/** Frequency band */
	uint8_t band;
	/** Channel */
	uint8_t channel;
};

/**
 * @brief Wi-Fi scan parameters structure.
 * Used to specify parameters which can control how the Wi-Fi scan
 * is performed.
 */
struct wifi_scan_params {
	/** Scan type, see enum wifi_scan_type.
	 *
	 * The scan_type is only a hint to the underlying Wi-Fi chip for the
	 * preferred mode of scan. The actual mode of scan can depend on factors
	 * such as the Wi-Fi chip implementation support, regulatory domain
	 * restrictions etc.
	 */
	enum wifi_scan_type scan_type;
	/** Bitmap of bands to be scanned.
	 *  Refer to ::wifi_frequency_bands for bit position of each band.
	 */
	uint8_t bands;
	/** Active scan dwell time (in ms) on a channel.
	 */
	uint16_t dwell_time_active;
	/** Passive scan dwell time (in ms) on a channel.
	 */
	uint16_t dwell_time_passive;
	/** Array of SSID strings to scan.
	 */
	const char *ssids[WIFI_MGMT_SCAN_SSID_FILT_MAX];
	/** Specifies the maximum number of scan results to return. These results would be the
	 * BSSIDS with the best RSSI values, in all the scanned channels. This should only be
	 * used to limit the number of returned scan results, and cannot be counted upon to limit
	 * the scan time, since the underlying Wi-Fi chip might have to scan all the channels to
	 * find the max_bss_cnt number of APs with the best signal strengths. A value of 0
	 * signifies that there is no restriction on the number of scan results to be returned.
	 */
	uint16_t max_bss_cnt;
	/** Channel information array indexed on Wi-Fi frequency bands and channels within that
	 * band.
	 * E.g. to scan channel 6 and 11 on the 2.4 GHz band, channel 36 on the 5 GHz band:
	 * @code{.c}
	 *     chan[0] = {WIFI_FREQ_BAND_2_4_GHZ, 6};
	 *     chan[1] = {WIFI_FREQ_BAND_2_4_GHZ, 11};
	 *     chan[2] = {WIFI_FREQ_BAND_5_GHZ, 36};
	 * @endcode
	 *
	 *  This list specifies the channels to be __considered for scan__. The underlying
	 *  Wi-Fi chip can silently omit some channels due to various reasons such as channels
	 *  not conforming to regulatory restrictions etc. The invoker of the API should
	 *  ensure that the channels specified follow regulatory rules.
	 */
	struct wifi_band_channel band_chan[WIFI_MGMT_SCAN_CHAN_MAX_MANUAL];
};

/** @brief Wi-Fi scan result, each result is provided to the net_mgmt_event_callback
 * via its info attribute (see net_mgmt.h)
 */
struct wifi_scan_result {
	/** SSID */
	uint8_t ssid[WIFI_SSID_MAX_LEN + 1];
	/** SSID length */
	uint8_t ssid_length;
	/** Frequency band */
	uint8_t band;
	/** Channel */
	uint8_t channel;
	/** Security type */
	enum wifi_security_type security;
	/** WPA3 enterprise type */
	enum wifi_wpa3_enterprise_type wpa3_ent_type;
	/** MFP options */
	enum wifi_mfp_options mfp;
	/** RSSI */
	int8_t rssi;
	/** BSSID */
	uint8_t mac[WIFI_MAC_ADDR_LEN];
	/** BSSID length */
	uint8_t mac_length;
};

struct wifi_pmksa_cache_entry;

/** @brief Result of using the PMKSA cache for the current connection. */
enum wifi_pmksa_cache_usage {
	/** The backend cannot determine cache usage. */
	WIFI_PMKSA_CACHE_USAGE_UNKNOWN,
	/** No cache lookup was attempted. */
	WIFI_PMKSA_CACHE_USAGE_NOT_ATTEMPTED,
	/** A cached key was used. */
	WIFI_PMKSA_CACHE_USAGE_HIT,
	/** A cache lookup was attempted but missed. */
	WIFI_PMKSA_CACHE_USAGE_MISS,
};

/** @brief Wi-Fi connect request parameters */
struct wifi_connect_req_params {
	/** SSID */
	const uint8_t *ssid;
	/** SSID length */
	uint8_t ssid_length; /* Max 32 */
	/** Pre-shared key */
	const uint8_t *psk;
	/** Pre-shared key length */
	uint8_t psk_length; /* Min 8 - Max 64 */
	/**
	 * Pre-shared key is the pre-computed PBKDF2 output.
	 * `psk_length` MUST be 32 bytes.
	 * Only applicable for PSK based security types.
	 */
	bool psk_is_pbkdf2;
	/** SAE password (same as PSK but with no length restrictions), optional */
	const uint8_t *sae_password;
	/** SAE password length */
	uint8_t sae_password_length; /* No length restrictions */
	/** Frequency band */
	uint8_t band;
	/** Channel */
	uint8_t channel;
	/** Security type */
	enum wifi_security_type security;
	/** MFP options */
	enum wifi_mfp_options mfp;
	/** BSSID */
	uint8_t bssid[WIFI_MAC_ADDR_LEN];
	/** Connect timeout in seconds, SYS_FOREVER_MS for no timeout */
	int timeout;
	/**
	 * Anonymous identity used in EAP authentication (Phase 1) for Wi-Fi Enterprise networks.
	 * In EAP methods such as PEAP or TTLS, the anonymous identity is sent in the initial
	 * outer authentication exchange to protect the user's real identity (eap_identity).
	 * This value is not always required; if not set, the real identity may be exposed.
	 * Only used in Phase 1 (outer authentication).
	 */
	const uint8_t *anon_id;

	/** Length of the anonymous identity, maximum 64 bytes. */
	uint8_t aid_length;

	/**
	 * Private key password for Wi-Fi Enterprise authentication.
	 * Used when a client certificate and private key are required (e.g., EAP-TLS).
	 * This is the password protecting the private key file.
	 * Applies to Phase 1 (outer authentication) when client certificates are used.
	 */
	const uint8_t *key_passwd;

	/** Length of the private key password, maximum 128 bytes. */
	uint8_t key_passwd_length;

	/**
	 * Password for a secondary private key, if required by the authentication method.
	 * Rarely used; typically only needed for advanced enterprise setups.
	 * Applies to Phase 1 (outer authentication) if a second private key is used.
	 */
	const uint8_t *key2_passwd;

	/** Length of the secondary private key password, maximum 128 bytes. */
	uint8_t key2_passwd_length;

	/**
	 * WPA3 Enterprise mode type.
	 * Selects the WPA3 Enterprise authentication variant to use.
	 * WPA3 Enterprise is a security protocol for Wi-Fi networks, often used in organizations,
	 * that provides enhanced security over WPA2. This field is only relevant for enterprise
	 * networks.
	 * Applies to Phase 1 (outer authentication).
	 */
	enum wifi_wpa3_enterprise_type wpa3_ent_mode;

	/**
	 * TLS cipher suite to use for EAP-TLS authentication.
	 * This selects the cryptographic algorithms used for the secure connection.
	 * Only relevant for enterprise networks using EAP-TLS or similar methods.
	 * Applies to Phase 1 (outer authentication).
	 */
	uint8_t TLS_cipher;

	/**
	 * EAP (Extensible Authentication Protocol) version to use.
	 * EAP is a framework for network authentication, commonly used in enterprise Wi-Fi.
	 * This field allows specifying the protocol version if required by the network.
	 * Applies to Phase 1 (outer authentication).
	 * A value of -1 will result in version negotiation.
	 */
	int eap_ver;

	/**
	 * Identity string for EAP authentication (Phase 2, inner authentication).
	 * This is the real username or identity presented to the authentication server
	 * after the secure tunnel is established (e.g., inside PEAP or TTLS).
	 * Required for most enterprise Wi-Fi networks (e.g., WPA2/WPA3 Enterprise).
	 * Applies to Phase 2 (inner authentication).
	 */
	const uint8_t *eap_identity;

	/** Length of the EAP identity, maximum 64 bytes. */
	uint8_t eap_id_length;

	/**
	 * Password string for EAP authentication (Phase 2, inner authentication).
	 * Used in EAP methods that require a password (e.g., PEAP, TTLS, EAP-FAST).
	 * This is the user's password for the enterprise Wi-Fi network.
	 * Applies to Phase 2 (inner authentication).
	 */
	const uint8_t *eap_password;

	/** Length of the EAP password, maximum 128 bytes. */
	uint8_t eap_passwd_length;

	/**
	 * Whether to verify the server's certificate authority (CA) during authentication.
	 * Set to true to require validation of the server's certificate (recommended for security).
	 * Set to false to skip CA verification (not recommended, but sometimes used for testing).
	 * Applies to Phase 1 (outer authentication).
	 */
	bool verify_peer_cert;

	/**
	 * Indicates if Fast BSS Transition (802.11r) is used.
	 * Fast BSS Transition allows seamless roaming between access points in enterprise networks.
	 * Applies to the overall connection, not specific to EAP phases.
	 */
	bool ft_used;

	/**
	 * Number of EAP user identities provided.
	 * Used for advanced enterprise authentication scenarios where multiple user credentials
	 * are needed.
	 * Applies to Phase 2 (inner authentication).
	 */
	int nusers;

	/**
	 * Number of EAP passwords provided.
	 * Used in conjunction with multiple user identities for enterprise authentication.
	 * Applies to Phase 2 (inner authentication).
	 */
	uint8_t passwds;

	/**
	 * Array of pointers to user identity strings for EAP authentication.
	 * Used for enterprise Wi-Fi networks that require multiple user identities.
	 * Applies to Phase 2 (inner authentication).
	 */
	const uint8_t *identities[WIFI_ENT_IDENTITY_MAX_USERS];

	/**
	 * Array of pointers to user password strings for EAP authentication.
	 * Used for enterprise Wi-Fi networks that require multiple user passwords.
	 * Applies to Phase 2 (inner authentication).
	 */
	const uint8_t *passwords[WIFI_ENT_IDENTITY_MAX_USERS];
	/** Hidden SSID configure
	 * 0: disabled (default)
	 * 1: send empty (length=0) SSID in beacon and ignore probe request for broadcast SSID
	 * 2: clear SSID, but keep the original length and ignore probe request for broadcast SSID
	 */
	uint8_t ignore_broadcast_ssid;
	/** Parameter used for frequency band */
	enum wifi_frequency_bandwidths bandwidth;

	/** Full domain name to verify in the server certificate */
	const uint8_t *server_cert_domain_exact;
	/** Length of the server_cert_domain_exact string, maximum 128 bytes */
	uint8_t server_cert_domain_exact_len;

	/** Domain name suffix to verify in the server certificate */
	const uint8_t *server_cert_domain_suffix;
	/** Length of the server_cert_domain_suffix string, maximum 64 bytes */
	uint8_t server_cert_domain_suffix_len;
	/** SSID protection in 4-way handshake (needs RSNXE support)
	 * 0: Disable (default)
	 * 1: Enable
	 */
	uint8_t ssid_protection;
	/**
	 * WPA3 Transition Disable bitmap (WPA3 Spec v3.0, Table 5).
	 * Sent in EAPOL Message 3 as Transition Disable KDE.
	 *   Bit 0: WPA3-Personal
	 *   Bit 1: WPA3-Personal SAE-PK
	 *   Bit 2: WPA3-Enterprise
	 *   Bit 3: OWE
	 */
	uint8_t transition_disable;
	/**
	 * Optional PMKSA cache hints bound to this connection's profile.
	 *
	 * When PMKSA import is enabled, backends import supported, valid entries
	 * before association and ignore entries they cannot import. PMKSA import
	 * must not prevent normal association. Supplying entries when PMKSA import
	 * is disabled causes the connection request to fail with -ENOTSUP
	 * without invoking the backend.
	 */
	const struct wifi_pmksa_cache_entry *pmksa_entries;
	/** Number of PMKSA entries supplied for this connection. */
	size_t pmksa_entry_count;
};

/** @brief Wi-Fi disconnect reason codes. To be overlaid on top of \ref wifi_status
 * in the disconnect result event for detailed reason.
 */
enum wifi_disconn_reason {
	/** Success, overload status as reason */
	WIFI_REASON_DISCONN_SUCCESS = 0,
	/** Unspecified reason */
	WIFI_REASON_DISCONN_UNSPECIFIED,
	/** Disconnected due to user request */
	WIFI_REASON_DISCONN_USER_REQUEST,
	/** Disconnected due to AP leaving */
	WIFI_REASON_DISCONN_AP_LEAVING,
	/** Disconnected due to inactivity */
	WIFI_REASON_DISCONN_INACTIVITY,
};

/** Helper function to get user-friendly disconnect reason name. */
const char *wifi_disconn_reason_txt(enum wifi_disconn_reason reason);

/** @brief Wi-Fi AP mode result codes. To be overlaid on top of \ref wifi_status
 * in the AP mode enable or disable result event for detailed status.
 */
enum wifi_ap_status {
	/** AP mode enable or disable successful */
	WIFI_STATUS_AP_SUCCESS = 0,
	/** AP mode enable or disable failed - generic failure */
	WIFI_STATUS_AP_FAIL,
	/** AP mode enable failed - channel not supported */
	WIFI_STATUS_AP_CHANNEL_NOT_SUPPORTED,
	/** AP mode enable failed - channel not allowed */
	WIFI_STATUS_AP_CHANNEL_NOT_ALLOWED,
	/** AP mode enable failed - SSID not allowed */
	WIFI_STATUS_AP_SSID_NOT_ALLOWED,
	/** AP mode enable failed - authentication type not supported */
	WIFI_STATUS_AP_AUTH_TYPE_NOT_SUPPORTED,
	/** AP mode enable failed - operation not supported */
	WIFI_STATUS_AP_OP_NOT_SUPPORTED,
	/** AP mode enable failed - operation not permitted */
	WIFI_STATUS_AP_OP_NOT_PERMITTED,
};

/** @brief Generic Wi-Fi status for commands and events */
struct wifi_status {
	/** Command or event specific status */
	union {
		/** Status value */
		int status;
		/** Connection status */
		enum wifi_conn_status conn_status;
		/** Disconnection reason status */
		enum wifi_disconn_reason disconn_reason;
		/** Access point status */
		enum wifi_ap_status ap_status;
	};
	/** IEEE 802.11 status code from the last Authentication or (Re)Association
	 * Response frame, 0 if not available. See IEEE Std 802.11-2020, Table 9-50.
	 */
	uint16_t status_code;
	/** IEEE 802.11 reason code from the last Deauthentication or Disassociation
	 * frame, 0 if not available. See IEEE Std 802.11-2020, Table 9-90.
	 */
	uint16_t reason_code;
};

/** @brief Wi-Fi interface status */
struct wifi_iface_status {
	/** Interface state, see enum wifi_iface_state */
	int state;
	/** SSID length */
	unsigned int ssid_len;
	/** SSID */
	char ssid[WIFI_SSID_MAX_LEN + 1];
	/** BSSID */
	char bssid[WIFI_MAC_ADDR_LEN];
	/** Frequency band */
	enum wifi_frequency_bands band;
	/** Channel */
	unsigned int channel;
	/** Interface mode, see enum wifi_iface_mode */
	enum wifi_iface_mode iface_mode;
	/** Link mode, see enum wifi_link_mode */
	enum wifi_link_mode link_mode;
	/** WPA3 enterprise type */
	enum wifi_wpa3_enterprise_type wpa3_ent_type;
	/** Security type, see enum wifi_security_type */
	enum wifi_security_type security;
	/** WEP key type (64-bit or 128-bit), see enum wifi_wep_key_type */
	enum wifi_wep_key_type wep_key_type;
	/** MFP options, see enum wifi_mfp_options */
	enum wifi_mfp_options mfp;
	/** RSSI (in dBm) */
	int rssi;
	/** DTIM period (in beacon intervals) */
	unsigned char dtim_period;
	/** Beacon interval (in TUs, 1 TU = 1024 us) */
	unsigned short beacon_interval;
	/** is TWT capable? */
	bool twt_capable;
	/** The current 802.11 PHY TX data rate (in Mbps) */
	float current_phy_tx_rate;
	/** How the current connection used the PMKSA cache. */
	enum wifi_pmksa_cache_usage pmksa_cache_usage;
};

/** @brief Wi-Fi power save parameters */
struct wifi_ps_params {
	/** Power save state */
	enum wifi_ps enabled;
	/** Listen interval */
	unsigned short listen_interval;
	/** Wi-Fi power save wakeup mode */
	enum wifi_ps_wakeup_mode wakeup_mode;
	/** Wi-Fi power save mode */
	enum wifi_ps_mode mode;
	/** Wi-Fi power save timeout
	 *
	 * This is the time out to wait after sending a TX packet
	 * before going back to power save (in ms) to receive any replies
	 * from the AP. Zero means this feature is disabled.
	 *
	 * It's a tradeoff between power consumption and latency.
	 */
	unsigned int timeout_ms;
	/** Wi-Fi power save type */
	enum wifi_ps_param_type type;
	/** Wi-Fi power save fail reason */
	enum wifi_config_ps_param_fail_reason fail_reason;
	/** Wi-Fi power save exit strategy */
	enum wifi_ps_exit_strategy exit_strategy;
};

/** Maximum number of broadcast TWT agreement sets */
#define WIFI_BTWT_AGREEMENT_MAX 5

/** @brief Wi-Fi broadcast TWT parameters */
struct wifi_btwt_params {
	/** Broadcast TWT ID */
	uint8_t btwt_id;
	/** Broadcast TWT mantissa */
	uint16_t btwt_mantissa;
	/** Broadcast TWT exponent */
	uint8_t btwt_exponent;
	/** Broadcast TWT range */
	uint8_t btwt_nominal_wake;
};

/** @brief Wi-Fi TWT parameters */
struct wifi_twt_params {
	/** TWT operation, see enum wifi_twt_operation */
	enum wifi_twt_operation operation;
	/** TWT negotiation type, see enum wifi_twt_negotiation_type */
	enum wifi_twt_negotiation_type negotiation_type;
	/** TWT setup command, see enum wifi_twt_setup_cmd */
	enum wifi_twt_setup_cmd setup_cmd;
	/** TWT setup response status, see enum wifi_twt_setup_resp_status */
	enum wifi_twt_setup_resp_status resp_status;
	/** TWT teardown cmd status, see enum wifi_twt_teardown_status */
	enum wifi_twt_teardown_status teardown_status;
	/** Dialog token, used to map requests to responses */
	uint8_t dialog_token;
	/** Flow ID, used to map setup with teardown */
	uint8_t flow_id;
	/** Operation specific parameters */
	union {
		/** Setup specific parameters */
		struct {
			/**Interval = Wake up time + Sleeping time */
			uint64_t twt_interval;
			/** Requestor or responder */
			bool responder;
			/** Trigger enabled or disabled */
			bool trigger;
			/** Implicit or explicit */
			bool implicit;
			/** Announced or unannounced */
			bool announce;
			/** Wake up time */
			uint32_t twt_wake_interval;
			/** Wake ahead notification is sent earlier than
			 * TWT Service period (SP) start based on this duration.
			 * This should give applications ample time to
			 * prepare the data before TWT SP starts.
			 */
			uint32_t twt_wake_ahead_duration;
			/** TWT info enabled or disable */
			bool twt_info_disable;
			/** TWT exponent */
			uint8_t twt_exponent;
			/** TWT Mantissa Range: [0-sizeof(UINT16)] */
			uint16_t twt_mantissa;
			/** Interval between TWT setup request retries, in seconds.
			 * 0 means use the driver default. The valid range is
			 * driver specific.
			 */
			uint8_t twt_retry_interval;
			/** Number of TWT setup request retries after the first
			 * request, the first request is always sent.
			 * 0 means use the driver default. The valid range is
			 * driver specific.
			 */
			uint8_t twt_retry_count;
		} setup;
		/** Setup specific parameters */
		struct {
			/** Broadcast TWT station wait time */
			uint8_t btwt_sta_wait;
			/** Broadcast TWT offset */
			uint16_t btwt_offset;
			/** In multiple of 4 beacon interval */
			uint8_t btwt_li;
			/** Broadcast TWT agreement count */
			uint8_t btwt_count;
			/** Broadcast TWT agreement sets */
			struct wifi_btwt_params btwt_set_cfg[WIFI_BTWT_AGREEMENT_MAX];
		} btwt;
		/** Teardown specific parameters */
		struct {
			/** Teardown all flows */
			bool teardown_all;
		} teardown;
	};
	/** TWT fail reason, see enum wifi_twt_fail_reason */
	enum wifi_twt_fail_reason fail_reason;
};

/** @cond INTERNAL_HIDDEN */

/* Flow ID is only 3 bits */
#define WIFI_MAX_TWT_FLOWS 8
/* The TWT interval is encoded per IEEE 802.11 as mantissa * 2^exponent
 * micro-seconds, with a 16-bit mantissa and a 5-bit exponent. The maximum
 * representable interval is therefore UINT16_MAX * 2^WIFI_MAX_TWT_EXPONENT us.
 */
#define WIFI_MAX_TWT_EXPONENT 31
#define WIFI_MAX_TWT_INTERVAL_US ((uint64_t)UINT16_MAX << WIFI_MAX_TWT_EXPONENT)
/* 256 (u8) * 1TU */
#define WIFI_MAX_TWT_WAKE_INTERVAL_US 262144
#define WIFI_MAX_TWT_WAKE_AHEAD_DURATION_US (LONG_MAX - 1)

/** @endcond */

/** @brief Wi-Fi TWT flow information */
struct wifi_twt_flow_info {
	/** Interval = Wake up time + Sleeping time */
	uint64_t  twt_interval;
	/** Dialog token, used to map requests to responses */
	uint8_t dialog_token;
	/** Flow ID, used to map setup with teardown */
	uint8_t flow_id;
	/** TWT negotiation type, see enum wifi_twt_negotiation_type */
	enum wifi_twt_negotiation_type negotiation_type;
	/** Requestor or responder */
	bool responder;
	/** Trigger enabled or disabled */
	bool trigger;
	/** Implicit or explicit */
	bool implicit;
	/** Announced or unannounced */
	bool announce;
	/** Wake up time */
	uint32_t twt_wake_interval;
	/** Wake ahead duration */
	uint32_t twt_wake_ahead_duration;
};

/** Wi-Fi enterprise mode credentials
 *
 * The buffers are owned by the caller and are only guaranteed to be valid
 * for the duration of the request. A driver that needs them later must keep
 * its own copy.
 */
struct wifi_enterprise_creds_params {
	/** CA certification */
	uint8_t *ca_cert;
	/** CA certification length */
	uint32_t ca_cert_len;
	/** Client certification */
	uint8_t *client_cert;
	/** Client certification length */
	uint32_t client_cert_len;
	/** Client key */
	uint8_t *client_key;
	/** Client key length */
	uint32_t client_key_len;
	/** CA certification of phase2*/
	uint8_t *ca_cert2;
	/** Phase2 CA certification length */
	uint32_t ca_cert2_len;
	/** Client certification of phase2*/
	uint8_t *client_cert2;
	/** Phase2 Client certification length */
	uint32_t client_cert2_len;
	/** Client key of phase2*/
	uint8_t *client_key2;
	/** Phase2 Client key length */
	uint32_t client_key2_len;
	/** Server certification */
	uint8_t *server_cert;
	/** Server certification length */
	uint32_t server_cert_len;
	/** Server key */
	uint8_t *server_key;
	/** Server key length */
	uint32_t server_key_len;
	/** Diffie-Hellman parameter */
	uint8_t *dh_param;
	/** Diffie-Hellman parameter length */
	uint32_t dh_param_len;
};

/** @brief Wi-Fi power save configuration */
struct wifi_ps_config {
	/** Number of TWT flows */
	char num_twt_flows;
	/** TWT flow details */
	struct wifi_twt_flow_info twt_flows[WIFI_MAX_TWT_FLOWS];
	/** Power save configuration */
	struct wifi_ps_params ps_params;
};

/** PMKID length in bytes. */
#define WIFI_PMKSA_PMKID_LEN   16U
/** Minimum PMK length in bytes. */
#define WIFI_PMKSA_PMK_MIN_LEN 32U
/** Maximum PMK length in bytes. */
#define WIFI_PMKSA_PMK_MAX_LEN 64U

/** @brief Canonical IEEE 802.11 AKM suite selector values. */
enum wifi_akm_suite {
	/** No recognized AKM suite. */
	WIFI_AKM_SUITE_UNKNOWN = 0,
	/** 802.1X. */
	WIFI_AKM_SUITE_802_1X = 0x000FAC01,
	/** PSK. */
	WIFI_AKM_SUITE_PSK = 0x000FAC02,
	/** Fast transition 802.1X. */
	WIFI_AKM_SUITE_FT_802_1X = 0x000FAC03,
	/** Fast transition PSK. */
	WIFI_AKM_SUITE_FT_PSK = 0x000FAC04,
	/** 802.1X with SHA-256. */
	WIFI_AKM_SUITE_802_1X_SHA256 = 0x000FAC05,
	/** PSK with SHA-256. */
	WIFI_AKM_SUITE_PSK_SHA256 = 0x000FAC06,
	/** SAE. */
	WIFI_AKM_SUITE_SAE = 0x000FAC08,
	/** Fast transition SAE. */
	WIFI_AKM_SUITE_FT_SAE = 0x000FAC09,
	/** 802.1X Suite B. */
	WIFI_AKM_SUITE_802_1X_SUITE_B = 0x000FAC0B,
	/** 802.1X Suite B 192-bit. */
	WIFI_AKM_SUITE_802_1X_SUITE_B_192 = 0x000FAC0C,
	/** Fast transition 802.1X with SHA-384. */
	WIFI_AKM_SUITE_FT_802_1X_SHA384 = 0x000FAC0D,
	/** FILS with SHA-256. */
	WIFI_AKM_SUITE_FILS_SHA256 = 0x000FAC0E,
	/** FILS with SHA-384. */
	WIFI_AKM_SUITE_FILS_SHA384 = 0x000FAC0F,
	/** Fast transition FILS with SHA-256. */
	WIFI_AKM_SUITE_FT_FILS_SHA256 = 0x000FAC10,
	/** Fast transition FILS with SHA-384. */
	WIFI_AKM_SUITE_FT_FILS_SHA384 = 0x000FAC11,
	/** OWE. */
	WIFI_AKM_SUITE_OWE = 0x000FAC12,
	/** Fast transition PSK with SHA-384. */
	WIFI_AKM_SUITE_FT_PSK_SHA384 = 0x000FAC13,
	/** PSK with SHA-384. */
	WIFI_AKM_SUITE_PSK_SHA384 = 0x000FAC14,
	/** Fast transition 802.1X with SHA-384 without PMF. */
	WIFI_AKM_SUITE_FT_802_1X_SHA384_UNRESTRICTED = 0x000FAC16,
	/** 802.1X with SHA-384. */
	WIFI_AKM_SUITE_802_1X_SHA384 = 0x000FAC17,
	/** SAE extended key. */
	WIFI_AKM_SUITE_SAE_EXT_KEY = 0x000FAC18,
	/** Fast transition SAE extended key. */
	WIFI_AKM_SUITE_FT_SAE_EXT_KEY = 0x000FAC19,
	/** Device Provisioning Protocol. */
	WIFI_AKM_SUITE_DPP = 0x506F9A02,
};

/** @brief Wi-Fi PMKSA cache entry transfer object.
 *
 * This is an API transfer object, not a stable serialized format. It does not
 * contain SSID or backend network context; CONNECT supplies profile identity.
 */
struct wifi_pmksa_cache_entry {
	/** Remaining lifetime before the cache entry expires, in seconds. */
	uint32_t expiration_remaining_s;
	/** Remaining lifetime before reauthentication, in seconds. Zero means immediately. */
	uint32_t reauth_remaining_s;
	/** Canonical OUI-plus-suite-type AKM selector. */
	enum wifi_akm_suite akm;
	/** Pairwise master key; raw credential-equivalent secret material. */
	uint8_t pmk[WIFI_PMKSA_PMK_MAX_LEN];
	/** PMK identifier. */
	uint8_t pmkid[WIFI_PMKSA_PMKID_LEN];
	/** BSSID associated with this cache entry. */
	uint8_t bssid[WIFI_MAC_ADDR_LEN];
	/** Supplicant address associated with this cache entry. */
	uint8_t spa[WIFI_MAC_ADDR_LEN];
	/** FILS cache identifier. */
	uint8_t fils_cache_id[2];
	/** Length of the pairwise master key. */
	uint8_t pmk_len;
	/** Whether fils_cache_id is present. */
	bool fils_cache_id_set;
	/** Whether the entry was obtained opportunistically. */
	bool opportunistic;
};

/** @brief Indexed PMKSA cache export query. */
struct wifi_pmksa_cache_query {
	/** Selected PMKSA cache entry, cleared before every return on error. */
	struct wifi_pmksa_cache_entry entry;
	/** Requested cache entry index, preserved by the management layer. */
	uint32_t index;
	/** Total cache entry count returned on success or -ENOENT. */
	uint32_t entry_count;
};

/** @brief PMKSA cache change event payload. */
struct wifi_pmksa_cache_event {
	/** SSID of the profile whose cache changed, if available. */
	uint8_t ssid[WIFI_SSID_MAX_LEN];
	/** BSSID whose cache entry changed. */
	uint8_t bssid[WIFI_MAC_ADDR_LEN];
	/** Length of the SSID, or zero if the profile could not be resolved. */
	uint8_t ssid_length;
};

/** Clear PMKSA cache entries using a compiler-resistant byte wipe.
 *
 * @param entries Array of entries to clear; NULL is harmless.
 * @param entry_count Number of entries in the array.
 */
void wifi_pmksa_cache_entries_clear(struct wifi_pmksa_cache_entry *entries, size_t entry_count);

/** @brief Generic get/set operation for any command*/
enum wifi_mgmt_op {
	/** Get operation */
	WIFI_MGMT_GET = 0,
	/** Set operation */
	WIFI_MGMT_SET = 1,
};

/** Wi-Fi 11k parameters */
struct wifi_11k_params {
	/** 11k command operation */
	enum wifi_mgmt_op oper;
	/** 11k enable/disable */
	bool enable_11k;
	/** SSID */
	uint8_t ssid[WIFI_SSID_MAX_LEN + 1];
};

/** Max regulatory channel number */
#define MAX_REG_CHAN_NUM  42

/** @brief Per-channel regulatory attributes */
struct wifi_reg_chan_info {
	/** Center frequency in MHz */
	unsigned short center_frequency;
	/** Maximum transmission power (in dBm) */
	unsigned short max_power:8;
	/** Is channel supported or not */
	unsigned short supported:1;
	/** Passive transmissions only */
	unsigned short passive_only:1;
	/** Is a DFS channel */
	unsigned short dfs:1;
} __packed;

/** @brief Regulatory domain information or configuration */
struct wifi_reg_domain {
	/** Regulatory domain operation */
	enum wifi_mgmt_op oper;
	/** Ignore all other regulatory hints over this one, the behavior is
	 * implementation specific.
	 */
	bool force;
	/** Country code: ISO/IEC 3166-1 alpha-2 */
	uint8_t country_code[WIFI_COUNTRY_CODE_LEN];
	/** Number of channels supported */
	unsigned int num_channels;
	/** Channels information */
	struct wifi_reg_chan_info *chan_info;
};

/** @brief Wi-Fi TWT sleep states */
enum wifi_twt_sleep_state {
	/** TWT sleep state: sleeping */
	WIFI_TWT_STATE_SLEEP = 0,
	/** TWT sleep state: awake */
	WIFI_TWT_STATE_AWAKE = 1,
};

#if defined(CONFIG_WIFI_MGMT_RAW_SCAN_RESULTS) || defined(__DOXYGEN__)
/** @brief Wi-Fi raw scan result */
struct wifi_raw_scan_result {
	/** RSSI */
	int8_t rssi;
	/** Frame length */
	int frame_length;
	/** Frequency */
	unsigned short frequency;
	/** Raw scan data */
	uint8_t data[CONFIG_WIFI_MGMT_RAW_SCAN_RESULT_LENGTH];
};
#endif /* CONFIG_WIFI_MGMT_RAW_SCAN_RESULTS */

/** @brief AP mode - connected STA details */
struct wifi_ap_sta_info {
	/** Link mode, see enum wifi_link_mode */
	enum wifi_link_mode link_mode;
	/** MAC address */
	uint8_t mac[WIFI_MAC_ADDR_LEN];
	/** MAC address length */
	uint8_t mac_length;
	/** is TWT capable ? */
	bool twt_capable;
};

#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_NAN
/** @brief NAN discovery result event structure (subscriber found publisher) */
struct wifi_nan_discovery_result_event {
	/** Subscribe ID */
	uint8_t subscribe_id;
	/** Peer publish ID */
	uint8_t publish_id;
	/** Peer MAC address */
	uint8_t peer_addr[WIFI_MAC_ADDR_LEN];
	/** FSD (Further Service Discovery) */
	bool fsd;
	/** FSD GAS (Generic Advertisement Service) */
	bool fsd_gas;
	/** Service protocol type */
	uint8_t srv_proto_type;
	/** Service Specific Info length */
	size_t ssi_len;
	/** Service Specific Info data */
	uint8_t ssi[WIFI_NAN_MAX_SSI_LEN];
};

/** @brief NAN replied event structure (publisher received subscribe request) */
struct wifi_nan_replied_event {
	/** Publish ID */
	uint8_t publish_id;
	/** Peer MAC address */
	uint8_t peer_addr[WIFI_MAC_ADDR_LEN];
	/** Peer subscribe ID */
	uint8_t subscribe_id;
	/** Service protocol type */
	uint8_t srv_proto_type;
	/** Service Specific Info length */
	size_t ssi_len;
	/** Service Specific Info data */
	uint8_t ssi[WIFI_NAN_MAX_SSI_LEN];
};

/** @brief NAN publish/subscribe terminated event structure */
struct wifi_nan_terminated_event {
	/** Publish/Subscribe ID */
	uint8_t id;
	/** Reason string */
	char reason[32];
};

/** @brief NAN receive event - follow-up message details */
struct wifi_nan_receive_event {
	/** Publish/Subscribe ID */
	uint8_t id;
	/** Peer instance ID */
	uint8_t peer_instance_id;
	/** Peer MAC address */
	uint8_t peer_addr[WIFI_MAC_ADDR_LEN];
	/** Service Specific Info data */
	uint8_t ssi[WIFI_NAN_MAX_SSI_LEN];
	/** Service Specific Info length */
	size_t ssi_len;
};
#endif /* CONFIG_WIFI_NM_WPA_SUPPLICANT_NAN */


#ifdef CONFIG_WIFI_MGMT_RANGING
/**
 * FTM Parameters tuning, used by WIFI_RANGING_MODE_11MC and ignored for the 11az modes.
 * All zero means "let the driver choose".
 */
struct wifi_ranging_ftm_tuning {
	/** Bursts as a power of two (Number of Bursts Exponent); 0 = no preference. */
	uint8_t bursts_exp;
	/** Successful measurements per burst (FTMs Per Burst); 0 = no preference. */
	uint8_t ftms_per_burst;
	/** Burst duration (Burst Duration field, Table 9-257); 0 = no preference. */
	uint8_t burst_duration;
	/** Inter-burst period in units of 100 ms (Burst Period); 0 = no preference. */
	uint16_t burst_period;
	/** ASAP scheduling (ASAP subfield); WIFI_RANGING_ASAP_DEFAULT = driver default. */
	enum wifi_ranging_asap asap;
	/** Non-ASAP scheduling only: requested delay before the first burst, in TUs. */
	uint16_t start_delay;
	/**
	 * Minimum time between consecutive FTM frames, in units of 100 us (Min Delta FTM);
	 * 0 = driver default. The responder may round it up.
	 */
	uint8_t min_delta_ftm;
};

/**
 * 802.11az tuning, used by the WIFI_RANGING_MODE_11AZ_* modes and ignored for
 * WIFI_RANGING_MODE_11MC. All zero means "let the driver choose".
 */
struct wifi_ranging_az_tuning {
	/** HE-LTF repetitions; 0 = driver default. */
	uint8_t ltf_reps;
	/** Use protected (secure HE-LTF) ranging. */
	bool secure_ltf;
	/** Min time between measurements, TUs; 0 = driver default. */
	uint16_t min_time_between_meas;
	/** Max time between measurements, TUs; 0 = driver default. */
	uint16_t max_time_between_meas;
};

/**
 * Optional per-peer measurement tuning. All zero means "let the driver choose".
 * Applications that just want a distance can ignore this whole struct.
 *
 * With WIFI_RANGING_MODE_AUTO the driver applies the ftm or az part that matches the mode
 * it selects for the peer and ignores the other.
 */
struct wifi_ranging_tuning {
	/** Channel width in MHz (20/40/80/160); 0 = driver default */
	uint16_t bandwidth;
	/** PHY format (Non-HT/HT/VHT/HE); see enum wifi_ranging_preamble.
	 *  UNKNOWN (0) = driver default.
	 */
	enum wifi_ranging_preamble preamble;
	/** 11mc tuning. */
	struct wifi_ranging_ftm_tuning ftm;
	/** 11az tuning. */
	struct wifi_ranging_az_tuning az;
};


/** Per-peer ranging request. */
struct wifi_ranging_peer {
	/** Peer (responder) MAC address. */
	uint8_t mac[WIFI_MAC_ADDR_LEN];
	/** Operating band, see enum wifi_frequency_bands. */
	enum wifi_frequency_bands band;
	/** Primary channel number. */
	uint16_t channel;
	/** Also fetch the peer's LCI/civic location (raises LOCATION_RESULT);
	 *  rejected with -ENOTSUP unless CONFIG_WIFI_MGMT_LOCATION is enabled.
	 */
	bool request_location;
	/** Optional measurement tuning; leave zeroed for driver defaults. */
	struct wifi_ranging_tuning tuning;
};

/** Ranging session request. */
struct wifi_ranging_params {
	/** Not set by the caller. Filled in by the driver on success with a non-zero
	 *  session id, echoed on every event and used for cancel.
	 */
	uint32_t session_id;
	/** Measurement mode; WIFI_RANGING_MODE_AUTO (0) lets the stack pick the
	 *  best mode the peer supports.
	 */
	enum wifi_ranging_mode mode;
	/** Number of valid entries in peers[]. */
	uint8_t num_peers;
	/** Per-peer requests. */
	struct wifi_ranging_peer peers[CONFIG_WIFI_MGMT_RANGING_MAX_PEERS];
	/** Overall session timeout in milliseconds; 0 means driver default. */
	uint32_t timeout_ms;
};

/** Per-peer ranging result (distance domain). */
struct wifi_ranging_result {
	/** Session id this result belongs to. */
	uint32_t session_id;
	/** Peer MAC address. */
	uint8_t mac[WIFI_MAC_ADDR_LEN];
	/** Per-peer outcome. */
	enum wifi_ranging_status status;
	/** Mode used for this measurement. */
	enum wifi_ranging_mode mode;
	/** OR of enum wifi_ranging_result_valid, marks which fields below are set. */
	uint32_t valid_fields;
	/** Average round-trip time in picoseconds. */
	int64_t rtt_ps;
	/** RTT variance. */
	int64_t rtt_variance;
	/** RTT spread (max - min). */
	int64_t rtt_spread;
	/** Average distance in millimetres. */
	int32_t distance_mm;
	/** Distance variance. */
	int32_t distance_variance;
	/** Distance spread (max - min). */
	int32_t distance_spread;
	/** Average RSSI in dBm. */
	int8_t rssi;
	/** RSSI spread. */
	int8_t rssi_spread;
	/** Bursts actually exchanged, as a power of two. */
	uint8_t num_bursts_exp;
	/** Measurements per burst actually used. */
	uint8_t ftms_per_burst;
};

/** Payload of NET_EVENT_WIFI_RANGING_DONE; closes a session. */
struct wifi_ranging_done {
	/** Session id that just finished. */
	uint32_t session_id;
	/** Overall session status: 0 on success, negative errno otherwise. */
	int status;
};
#endif /* CONFIG_WIFI_MGMT_RANGING */

#ifdef CONFIG_WIFI_MGMT_LOCATION
#ifdef CONFIG_WIFI_MGMT_LOCATION_LCI
/**
 * Geospatial location from an LCI report. Carried in the Measurement Report
 * element (IEEE Std 802.11-2024, 9.4.2.20); coordinate encoding per RFC 6225.
 */
struct wifi_location_lci {
	/** Latitude, fixed-point 2's complement, 25 fractional bits (degrees). */
	int64_t latitude;
	/** Longitude, same encoding as latitude. */
	int64_t longitude;
	/** Altitude, fixed-point per altitude_type. */
	int32_t altitude;
	/** Altitude type: 1 = metres, 2 = floors. */
	uint8_t altitude_type;
	/** Latitude uncertainty exponent. */
	uint8_t lat_uncertainty;
	/** Longitude uncertainty exponent. */
	uint8_t long_uncertainty;
	/** Altitude uncertainty exponent. */
	uint8_t alt_uncertainty;
};
#endif /* CONFIG_WIFI_MGMT_LOCATION_LCI */

#ifdef CONFIG_WIFI_MGMT_LOCATION_CIVIC
/**
 * Civic address from a Location Civic report. Carried in the Measurement Report
 * element (IEEE Std 802.11-2024, 9.4.2.20); address format per RFC 4776.
 */
struct wifi_location_civic {
	/** ISO 3166 country code, e.g. "NO". */
	uint8_t country[2];
	/** Raw civic address TLVs as received. */
	uint8_t addr[CONFIG_WIFI_MGMT_LOCATION_CIVIC_MAX_LEN];
	/** Length of addr in bytes. */
	uint8_t addr_len;
};
#endif /* CONFIG_WIFI_MGMT_LOCATION_CIVIC */

/** Decoded coordinates for one peer (or for self on a GET). */
struct wifi_location {
	/** Peer MAC the coordinates belong to. */
	uint8_t mac[WIFI_MAC_ADDR_LEN];
#ifdef CONFIG_WIFI_MGMT_LOCATION_LCI
	/** true if lci is populated. */
	bool has_lci;
	/** Geospatial location. */
	struct wifi_location_lci lci;
#endif /* CONFIG_WIFI_MGMT_LOCATION_LCI */
#ifdef CONFIG_WIFI_MGMT_LOCATION_CIVIC
	/** true if civic is populated. */
	bool has_civic;
	/** Civic address. */
	struct wifi_location_civic civic;
#endif /* CONFIG_WIFI_MGMT_LOCATION_CIVIC */
};

/** Get or set the location this device advertises as a responder. */
struct wifi_location_self_params {
	/** WIFI_MGMT_GET or WIFI_MGMT_SET. */
	enum wifi_mgmt_op oper;
	/** Coordinates to advertise (SET) or read back (GET). */
	struct wifi_location location;
};
#endif /* CONFIG_WIFI_MGMT_LOCATION */

#ifdef CONFIG_WIFI_MGMT_RANGING
/** Local ranging responder configuration. */
struct wifi_ranging_responder_params {
	/** WIFI_MGMT_GET or WIFI_MGMT_SET. */
	enum wifi_mgmt_op oper;
	/** Enable or disable responding to ranging requests. */
	bool enable;
	/** Band of the channel to respond on; only used for SET.
	 *  WIFI_FREQ_BAND_UNKNOWN with channel 0 lets the driver choose.
	 */
	enum wifi_frequency_bands band;
	/** Channel to respond on; only used for SET. 0 lets the driver choose. */
	uint16_t channel;
};
/** Local device ranging and location capabilities. */
struct wifi_ranging_caps {
	/** Can initiate ranging. */
	bool initiator;
	/** Can act as a ranging responder. */
	bool responder;
	/** Supports 802.11az NGP modes. */
	bool ngp;
	/** Supports protected (secure LTF) ranging. */
	bool secure_ltf;
	/** Can report or consume LCI. */
	bool lci;
	/** Can report or consume civic location. */
	bool civic;
	/** Can range while not associated to any AP. */
	bool unassociated;
	/** Can range a peer off the current operating channel while associated. */
	bool off_channel;
	/** Maximum peers per session. */
	uint8_t max_peers;
};
/**
 * Peer (responder) ranging capability, learned from the peer's advertised
 * information. What a peer supports bounds what an initiator
 * can ask for: you cannot run 802.11az against an 11mc-only responder.
 */
struct wifi_ranging_peer_caps {
	/** Peer this describes. */
	uint8_t mac[WIFI_MAC_ADDR_LEN];
	/** Peer advertises the FTM responder role. */
	bool ftm_responder;
	/** Peer supports 802.11az ranging. */
	bool ngp;
	/** Peer supports protected (secure LTF) ranging. */
	bool secure_ltf;
	/** Peer can return LCI. */
	bool lci;
	/** Peer can return civic location. */
	bool civic;
};
#endif /* CONFIG_WIFI_MGMT_RANGING */

/** @cond INTERNAL_HIDDEN */

/* for use in max info size calculations */
union wifi_mgmt_events {
	struct wifi_scan_result scan_result;
	struct wifi_status connect_status;
	struct wifi_iface_status iface_status;
	struct wifi_pmksa_cache_event pmksa_cache_event;
#ifdef CONFIG_WIFI_MGMT_RAW_SCAN_RESULTS
	struct wifi_raw_scan_result raw_scan_result;
#endif /* CONFIG_WIFI_MGMT_RAW_SCAN_RESULTS */
	struct wifi_twt_params twt_params;
	struct wifi_ap_sta_info ap_sta_info;
#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_P2P
	struct wifi_p2p_device_info p2p_device_info;
#endif
#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_NAN
	struct wifi_nan_discovery_result_event nan_discovery_result;
	struct wifi_nan_replied_event nan_replied;
	struct wifi_nan_terminated_event nan_publish_terminated;
	struct wifi_nan_terminated_event nan_subscribe_terminated;
	struct wifi_nan_receive_event nan_receive;
#endif /* CONFIG_WIFI_NM_WPA_SUPPLICANT_NAN */
#ifdef CONFIG_WIFI_MGMT_RANGING
	struct wifi_ranging_result ranging_result;
	struct wifi_ranging_done ranging_done;
#endif /* CONFIG_WIFI_MGMT_RANGING */
#ifdef CONFIG_WIFI_MGMT_LOCATION
	struct wifi_location location_result;
#endif /* CONFIG_WIFI_MGMT_LOCATION */
};

/** @endcond */

/** @brief Wi-Fi mode setup */
struct wifi_mode_info {
	/** Mode setting for a specific mode of operation */
	uint8_t mode;
	/** Interface index */
	uint8_t if_index;
	/** Get or set operation */
	enum wifi_mgmt_op oper;
};

/** @brief Wi-Fi filter setting for monitor, prmoiscuous, TX-injection modes */
struct wifi_filter_info {
	/** Filter setting */
	uint8_t filter;
	/** Interface index */
	uint8_t if_index;
	/** Filter buffer size */
	uint16_t buffer_size;
	/** Get or set operation */
	enum wifi_mgmt_op oper;
};

/** @brief Wi-Fi channel setting for monitor and TX-injection modes */
struct wifi_channel_info {
	/** Channel value to set or get */
	uint16_t channel;
	/** Frequency band for the channel (2.4 / 5 / 6 GHz). Use WIFI_FREQ_BAND_UNKNOWN
	 *  to let the driver infer when unambiguous (e.g. 36-165 is 5 GHz). Required
	 *  when channel is ambiguous (e.g. 1-14 can be 2.4 or 6 GHz).
	 */
	enum wifi_frequency_bands band;
	/** Interface index */
	uint8_t if_index;
	/** Get or set operation */
	enum wifi_mgmt_op oper;
};

/** @cond INTERNAL_HIDDEN */
#define WIFI_AP_STA_MAX_INACTIVITY (LONG_MAX - 1)
#define WIFI_AP_IEEE_80211_CAPAB_MAX_LEN 64
/** @endcond */

/** @brief Wi-Fi AP configuration parameter */
struct wifi_ap_config_params {
	/** Parameter used to identify the different AP parameters */
	enum wifi_ap_config_param type;
	/** Parameter used for setting maximum inactivity duration for stations */
	uint32_t max_inactivity;
	/** Parameter used for setting maximum number of stations */
	uint32_t max_num_sta;
	/** Parameter used for frequency band */
	enum wifi_frequency_bandwidths bandwidth;
#if defined(CONFIG_WIFI_NM_HOSTAPD_AP)
	/** Parameter used for setting HT capabilities */
	char ht_capab[WIFI_AP_IEEE_80211_CAPAB_MAX_LEN + 1];
	/** Parameter used for setting VHT capabilities */
	char vht_capab[WIFI_AP_IEEE_80211_CAPAB_MAX_LEN + 1];
#endif
};

/** @brief Wi-Fi STA configuration parameter */
struct wifi_config_params {
	/** Parameter used to identify the different STA parameters */
	enum wifi_config_param type;
	/** Parameter used for opportunistic key caching */
	int okc;
};

#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_DPP
/** @brief Wi-Fi DPP configuration parameter */
/** Wi-Fi DPP QR-CODE in string max len for SHA512 */
#define WIFI_DPP_QRCODE_MAX_LEN 255

/** Wi-Fi DPP operations */
enum wifi_dpp_op {
	/** Unset invalid operation */
	WIFI_DPP_OP_INVALID = 0,
	/** Add configurator */
	WIFI_DPP_CONFIGURATOR_ADD,
	/** Start DPP auth as configurator or enrollee */
	WIFI_DPP_AUTH_INIT,
	/** Scan qr_code as parameter */
	WIFI_DPP_QR_CODE,
	/** Start DPP chirp to send DPP announcement */
	WIFI_DPP_CHIRP,
	/** Listen on specific frequency */
	WIFI_DPP_LISTEN,
	/** Generate a bootstrap like qrcode */
	WIFI_DPP_BOOTSTRAP_GEN,
	/** Get a bootstrap uri for external device to scan */
	WIFI_DPP_BOOTSTRAP_GET_URI,
	/** Set configurator parameters */
	WIFI_DPP_SET_CONF_PARAM,
	/** Set DPP rx response wait timeout */
	WIFI_DPP_SET_WAIT_RESP_TIME,
	/** Reconfigure DPP network */
	WIFI_DPP_RECONFIG
};

/** Wi-Fi DPP crypto Elliptic Curves */
enum wifi_dpp_curves {
	/** Unset default use P-256 */
	WIFI_DPP_CURVES_DEFAULT = 0,
	/** prime256v1 */
	WIFI_DPP_CURVES_P_256,
	/** secp384r1 */
	WIFI_DPP_CURVES_P_384,
	/** secp521r1 */
	WIFI_DPP_CURVES_P_512,
	/** brainpoolP256r1 */
	WIFI_DPP_CURVES_BP_256,
	/** brainpoolP384r1 */
	WIFI_DPP_CURVES_BP_384,
	/** brainpoolP512r1 */
	WIFI_DPP_CURVES_BP_512
};

/** Wi-Fi DPP role */
enum wifi_dpp_role {
	/** Unset role */
	WIFI_DPP_ROLE_UNSET = 0,
	/** Configurator passes AP config to enrollee */
	WIFI_DPP_ROLE_CONFIGURATOR,
	/** Enrollee gets AP config and connect to AP */
	WIFI_DPP_ROLE_ENROLLEE,
	/** Both configurator and enrollee might be chosen */
	WIFI_DPP_ROLE_EITHER
};

/** Wi-Fi DPP security type
 *
 * current only support DPP only AKM
 */
enum wifi_dpp_conf {
	/** Unset conf */
	WIFI_DPP_CONF_UNSET = 0,
	/** conf=sta-dpp, AKM DPP only for sta */
	WIFI_DPP_CONF_STA,
	/** conf=ap-dpp, AKM DPP only for ap */
	WIFI_DPP_CONF_AP,
	/** conf=query, query for AKM */
	WIFI_DPP_CONF_QUERY
};

/** Wi-Fi DPP bootstrap type
 *
 * current default and only support QR-CODE
 */
enum wifi_dpp_bootstrap_type {
	/** Unset type */
	WIFI_DPP_BOOTSTRAP_TYPE_UNSET = 0,
	/** qrcode */
	WIFI_DPP_BOOTSTRAP_TYPE_QRCODE,
	/** pkex */
	WIFI_DPP_BOOTSTRAP_TYPE_PKEX,
	/** nfc */
	WIFI_DPP_BOOTSTRAP_TYPE_NFC_URI
};

/** Params to add DPP configurator */
struct wifi_dpp_configurator_add_params {
	/** ECP curves for private key */
	int curve;
	/** ECP curves for net access key */
	int net_access_key_curve;
};

/** Params to initiate a DPP auth procedure */
struct wifi_dpp_auth_init_params {
	/** Peer bootstrap id */
	int peer;
	/** Configuration parameter id */
	int configurator;
	/** Role configurator or enrollee */
	int role;
	/** Security type */
	int conf;
	/** SSID in string */
	char ssid[WIFI_SSID_MAX_LEN + 1];
};

/** Params to do DPP chirp */
struct wifi_dpp_chirp_params {
	/** Own bootstrap id */
	int id;
	/** Chirp on frequency */
	int freq;
};

/** Params to do DPP listen */
struct wifi_dpp_listen_params {
	/** Listen on frequency */
	int freq;
	/** Role configurator or enrollee */
	int role;
};

/** Params to generate a DPP bootstrap */
struct wifi_dpp_bootstrap_gen_params {
	/** Bootstrap type */
	int type;
	/** Own operating class */
	int op_class;
	/** Own working channel */
	int chan;
	/** ECP curves */
	int curve;
	/** Own mac address */
	uint8_t mac[WIFI_MAC_ADDR_LEN];
};

/** Params to set specific DPP configurator */
struct wifi_dpp_configurator_set_params {
	/** Peer bootstrap id */
	int peer;
	/** Configuration parameter id */
	int configurator;
	/** Role configurator or enrollee */
	int role;
	/** Security type */
	int conf;
	/** ECP curves for private key */
	int curve;
	/** ECP curves for net access key */
	int net_access_key_curve;
	/** Own mac address */
	char ssid[WIFI_SSID_MAX_LEN + 1];
};

/** Wi-Fi DPP params for various operations
 */
struct wifi_dpp_params {
	/** Operation enum */
	int action;
	union {
		/** Params to add DPP configurator */
		struct wifi_dpp_configurator_add_params configurator_add;
		/** Params to initiate a DPP auth procedure */
		struct wifi_dpp_auth_init_params auth_init;
		/** Params to do DPP chirp */
		struct wifi_dpp_chirp_params chirp;
		/** Params to do DPP listen */
		struct wifi_dpp_listen_params listen;
		/** Params to generate a DPP bootstrap */
		struct wifi_dpp_bootstrap_gen_params bootstrap_gen;
		/** Params to set specific DPP configurator */
		struct wifi_dpp_configurator_set_params configurator_set;
		/** Bootstrap get uri id */
		int id;
		/** Timeout for DPP frame response rx */
		int dpp_resp_wait_time;
		/** network id for reconfig */
		int network_id;
		/** DPP QR-CODE, max for SHA512 */
		uint8_t dpp_qr_code[WIFI_DPP_QRCODE_MAX_LEN + 1];
		/** Request response reusing request buffer.
		 * So once a request is sent, buffer will be
		 * fulfilled by response
		 */
		char resp[WIFI_DPP_QRCODE_MAX_LEN + 1];
	};
};
#endif /* CONFIG_WIFI_NM_WPA_SUPPLICANT_DPP */

#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_NAN
/** NAN operation */
enum wifi_nan_operation {
	WIFI_NAN_OP_START,
	WIFI_NAN_OP_STOP,
	WIFI_NAN_OP_SET,
	WIFI_NAN_OP_UPDATE_CONF,
	WIFI_NAN_OP_STATUS,
	WIFI_NAN_OP_PUBLISH,
	WIFI_NAN_OP_CANCEL_PUBLISH,
	WIFI_NAN_OP_UPDATE_PUBLISH,
	WIFI_NAN_OP_SUBSCRIBE,
	WIFI_NAN_OP_CANCEL_SUBSCRIBE,
	WIFI_NAN_OP_TRANSMIT,
};

/** NAN service protocol types */
enum wifi_nan_service_protocol_type {
	/** Bonjour */
	WIFI_NAN_SRV_PROTO_BONJOUR = 1,
	/** Generic */
	WIFI_NAN_SRV_PROTO_GENERIC = 2,
	/** CSA Matter */
	WIFI_NAN_SRV_PROTO_CSA_MATTER = 3,
};

/** This structure is used to configure wlan nan publish parameters */
struct wifi_nan_publish_params {
	/* Service name for NAN */
	char service_name[WIFI_NAN_MAX_SERVICE_NAME_LEN];
	/* NAN service protocol type */
	enum wifi_nan_service_protocol_type srv_proto_type;
	/* Time to live (in seconds); 0 = one TX only */
	uint32_t ttl;
	/* Default frequency in MHz (defaultPublishChannel) */
	uint32_t freq;
	/* Multi-channel frequencies */
	char freq_list[64];
	/* Service specific information (binary data) */
	uint8_t ssi[WIFI_NAN_MAX_SSI_LEN];
	/* Actual length of SSI data */
	uint16_t ssi_len;
	/* Unsolicited transmission (true by default) */
	bool unsolicited;
	/* Solicited transmission (true by default) */
	bool solicited;
	/* Further Service Discovery (true by default) */
	bool fsd;
};

/* This structure is used to configure nan update publish parameters */
struct wifi_nan_update_publish_params {
	uint8_t publish_id;
	/* Service specific information (binary data) */
	uint8_t ssi[WIFI_NAN_MAX_SSI_LEN];
	/* Actual length of SSI data */
	uint16_t ssi_len;
};

/** This structure is used to configure wlan nan subscribe parameters */
struct wifi_nan_subscribe_params {
	/* Service name for NAN */
	char service_name[WIFI_NAN_MAX_SERVICE_NAME_LEN];
	/* NAN service protocol type */
	enum wifi_nan_service_protocol_type srv_proto_type;
	/* Subscribe type */
	bool active;
	/* Time to live (in seconds); 0 = until first result */
	unsigned int ttl;
	/* Selected frequency in MHz */
	unsigned int freq;
	/* Service specific information (binary data) */
	uint8_t ssi[WIFI_NAN_MAX_SSI_LEN];
	/* Actual length of SSI data */
	uint16_t ssi_len;
};

/** This structure is used to configure nan transmit parameters */
struct wifi_nan_transmit_params {
	/* publish_id or subscribe_id */
	uint8_t handle;
	/* peer publish_id or subscribe_id */
	uint8_t req_instance_id;
	/* peer MAC address */
	uint8_t peer_addr[WIFI_MAC_ADDR_LEN];
	/* Service specific information (binary data) */
	uint8_t ssi[WIFI_NAN_MAX_SSI_LEN];
	/* Actual length of SSI data */
	uint16_t ssi_len;
};

/** This structure is used to configure a NAN_SET parameter. */
struct wifi_nan_set_params {
	/** NAN configuration parameter name. */
	char param[WIFI_NAN_MAX_SET_PARAM_LEN];
	/** NAN configuration parameter value. */
	char value[WIFI_NAN_MAX_SET_VALUE_LEN];
};

/** @brief Wi-Fi NAN parameters */
struct wifi_nan_params {
	/** NAN operation */
	enum wifi_nan_operation op;

	/** Operation-specific parameters */
	union {
		/** Publish parameters */
		struct wifi_nan_publish_params publish;
		/** Update publish parameters */
		struct wifi_nan_update_publish_params update_publish;
		/** Subscribe parameters */
		struct wifi_nan_subscribe_params subscribe;
		/** Transmit parameters */
		struct wifi_nan_transmit_params transmit;
		/** NAN_SET parameter and value */
		struct wifi_nan_set_params set;
		/** For cancel operations */
		uint8_t cancel_id;
	};

	/* Operation response */
	char resp[WIFI_NAN_RESP_SIZE];
};

#endif /* CONFIG_WIFI_NM_WPA_SUPPLICANT_NAN */


/** Maximum length of a WPS PIN */
#define WIFI_WPS_PIN_MAX_LEN 8

/** Operation for WPS */
enum wifi_wps_op {
	/** WPS pbc */
	WIFI_WPS_PBC = 0,
	/** Get WPS pin number */
	WIFI_WPS_PIN_GET = 1,
	/** Set WPS pin number */
	WIFI_WPS_PIN_SET = 2,
};

/** Wi-Fi wps setup */
struct wifi_wps_config_params {
	/** wps operation */
	enum wifi_wps_op oper;
	/** pin value*/
	char pin[WIFI_WPS_PIN_MAX_LEN + 1];
};

#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_P2P
/** Wi-Fi P2P operation */
enum wifi_p2p_op {
	/** P2P find/discovery */
	WIFI_P2P_FIND = 0,
	/** P2P stop find/discovery */
	WIFI_P2P_STOP_FIND,
	/** P2P query peer info use broadcast MAC (ff:ff:ff:ff:ff:ff) to list all peers,
	 *  or specific MAC address to query a single peer
	 */
	WIFI_P2P_PEER,
	/** P2P connect to peer */
	WIFI_P2P_CONNECT,
	/** P2P group add */
	WIFI_P2P_GROUP_ADD,
	/** P2P group remove */
	WIFI_P2P_GROUP_REMOVE,
	/** P2P invite */
	WIFI_P2P_INVITE,
	/** P2P power save */
	WIFI_P2P_POWER_SAVE,
	/** P2P list stored persistent networks */
	WIFI_P2P_LIST_NETWORKS,
	/** P2P remove persistent network(s) */
	WIFI_P2P_PERSISTENT_REMOVE,
	/** P2P set device name */
	WIFI_P2P_SET_DEV_NAME,
	/** P2P status */
	WIFI_P2P_STATUS,
};

/** Wi-Fi P2P discovery type */
enum wifi_p2p_discovery_type {
	/** Start with full scan, then only social channels */
	WIFI_P2P_FIND_START_WITH_FULL = 0,
	/** Only social channels (1, 6, 11) */
	WIFI_P2P_FIND_ONLY_SOCIAL,
	/** Progressive - scan through all channels one at a time */
	WIFI_P2P_FIND_PROGRESSIVE,
};

/** Wi-Fi P2P connection method */
enum wifi_p2p_connection_method {
	/** Push Button Configuration */
	WIFI_P2P_METHOD_PBC = 0,
	/** Display PIN (device displays PIN for peer to enter) */
	WIFI_P2P_METHOD_DISPLAY,
	/** Keypad PIN (user enters PIN on device) */
	WIFI_P2P_METHOD_KEYPAD,
};

/** Maximum number of P2P peers that can be returned in a single query */
#define WIFI_P2P_MAX_PEERS CONFIG_WIFI_P2P_MAX_PEERS
#define WIFI_P2P_LIST_NETWORKS_BUF_SIZE 2048
#define WIFI_P2P_STATUS_BUF_SIZE 512

/** Wi-Fi P2P parameters */
struct wifi_p2p_params {
	/** P2P operation */
	enum wifi_p2p_op oper;
	/** P2P device name */
	char device_name[WIFI_P2P_DEVICE_NAME_MAX_LEN + 1];
	/** Discovery type (for find operation) */
	enum wifi_p2p_discovery_type discovery_type;
	/** Timeout in seconds (0 = no timeout, run until stopped) */
	uint16_t timeout;
	/** Peer device address (for peer operation) */
	uint8_t peer_addr[WIFI_MAC_ADDR_LEN];
	/** Flag to list only discovered peers (for peers operation) */
	bool discovered_only;
	/** Pointer to array for peer info results */
	struct wifi_p2p_device_info *peers;
	/** Actual number of peers returned */
	uint16_t peer_count;
	/** Power save enabled (for power save operation) */
	bool power_save;
	/** Connect specific parameters */
	struct {
		/** Connection method */
		enum wifi_p2p_connection_method method;
		/** PIN for display/keypad methods (8 digits)
		 * - For DISPLAY: Leave empty, PIN will be generated and returned
		 * - For KEYPAD: Provide the PIN to use for connection
		 */
		char pin[WIFI_WPS_PIN_MAX_LEN + 1];
		/** GO intent (0-15, higher values indicate higher willingness to be GO) */
		uint8_t go_intent;
		/** Frequency in MHz (0 = not specified, use default) */
		unsigned int freq;
		/** Join an existing group (as a client) instead of starting GO negotiation */
		bool join;
		/** Add persistent group */
		bool persistent_set;
	} connect;
	/** Group add specific parameters */
	struct {
		/** Frequency in MHz (0 = auto) */
		int freq;
		/** Persistent group ID (-1 = not persistent) */
		int persistent;
		/** Add persistent group */
		bool persistent_set;
		/** Enable HT40 */
		bool ht40;
		/** Enable VHT */
		bool vht;
		/** Enable HE */
		bool he;
		/** Enable EDMG */
		bool edmg;
		/** GO BSSID (NULL = auto) */
		uint8_t go_bssid[WIFI_MAC_ADDR_LEN];
		/** GO BSSID length */
		uint8_t go_bssid_length;
	} group_add;
	/** Group remove specific parameters */
	struct {
		/** Interface name (e.g., "wlan0") */
		char ifname[CONFIG_NET_INTERFACE_NAME_LEN + 1];
	} group_remove;
	/** Invite specific parameters */
	struct {
		/** Invite type: persistent or group */
		enum {
			WIFI_P2P_INVITE_PERSISTENT = 0,
			WIFI_P2P_INVITE_GROUP,
		} type;
		/** Persistent group ID (for persistent type) */
		int persistent_id;
		/** Group interface name (for group type) */
		char group_ifname[CONFIG_NET_INTERFACE_NAME_LEN + 1];
		/** Peer MAC address */
		uint8_t peer_addr[WIFI_MAC_ADDR_LEN];
		/** Frequency in MHz (0 = auto) */
		int freq;
		/** GO device address (for group type, NULL = auto) */
		uint8_t go_dev_addr[WIFI_MAC_ADDR_LEN];
		/** GO device address length */
		uint8_t go_dev_addr_length;
	} invite;
	/** List networks specific parameters */
	struct {
		/** Buffer to hold the LIST_NETWORKS response. */
		char *buf;
		/** Size of the allocated buffer in bytes */
		size_t buf_size;
	} list_networks;
	/** Persistent network remove specific parameters */
	struct {
		/** Network ID to remove.
		 *  >= 0 : remove the specific network with this ID.
		 *  -1   : remove ALL saved networks.
		 */
		int id;
	} persistent_remove;
	/** Status specific parameters */
	struct {
		/** Buffer to hold the STATUS response. */
		char *buf;
		/** Size of the allocated buffer in bytes */
		size_t buf_size;
	} status;
};
#endif /* CONFIG_WIFI_NM_WPA_SUPPLICANT_P2P */

/** Wi-Fi AP status
 */
enum wifi_sap_iface_state {
	/** Interface is uninitialized */
	WIFI_SAP_IFACE_UNINITIALIZED,
	/** Interface is disabled */
	WIFI_SAP_IFACE_DISABLED,
	/** Country code update in progress */
	WIFI_SAP_IFACE_COUNTRY_UPDATE,
	/** Automatic channel selection in progress */
	WIFI_SAP_IFACE_ACS,
	/** HT scan in progress */
	WIFI_SAP_IFACE_HT_SCAN,
	/** Dynamic frequency selection in progress */
	WIFI_SAP_IFACE_DFS,
	/** Selected channel does not allow initiating radiation */
	WIFI_SAP_IFACE_NO_IR,
	/** Interface is enabled */
	WIFI_SAP_IFACE_ENABLED
};

#if defined(CONFIG_WIFI_NM_WPA_SUPPLICANT_BGSCAN) || defined(__DOXYGEN__)
/** @brief Wi-Fi background scan implementation */
enum wifi_bgscan_type {
	/** None, background scan is disabled */
	WIFI_BGSCAN_NONE = 0,
	/** Simple, periodic scan based on signal strength */
	WIFI_BGSCAN_SIMPLE,
	/** Learn channels used by the network (experimental) */
	WIFI_BGSCAN_LEARN,
};

/** @brief Wi-Fi background scan parameters */
struct wifi_bgscan_params {
	/** The type of background scanning */
	enum wifi_bgscan_type type;
	/** Short scan interval in seconds */
	uint16_t short_interval;
	/** Long scan interval in seconds */
	uint16_t long_interval;
	/** Signal strength threshold in dBm */
	int8_t rssi_threshold;
	/** Number of BSS Transition Management (BTM) queries */
	uint16_t btm_queries;
};
#endif

/** IEEE 802.11 Extended Capabilities bit positions */
enum wifi_ext_capab {
	/** 20/40 BSS coexistence management support */
	WIFI_EXT_CAPAB_20_40_COEX = 0,
	/** General link (GLK) support */
	WIFI_EXT_CAPAB_GLK = 1,
	/** Extended channel switching support */
	WIFI_EXT_CAPAB_EXT_CHAN_SWITCH = 2,
	/** TIM broadcast support */
	WIFI_EXT_CAPAB_TIM_BROADCAST = 18,
	/** BSS transition management support */
	WIFI_EXT_CAPAB_BSS_TRANSITION = 19,
};

#include <zephyr/net/net_if.h>

/** Scan result callback
 *
 * @param iface Network interface
 * @param status Scan result status
 * @param entry Scan result entry
 */
typedef void (*scan_result_cb_t)(struct net_if *iface, int status,
				 struct wifi_scan_result *entry);

#ifdef CONFIG_WIFI_MGMT_RAW_SCAN_RESULTS
/** Raw scan result callback
 *
 * @param iface Network interface
 * @param status Raw scan result status
 * @param entry Raw scan result entry
 */
typedef void (*raw_scan_result_cb_t)(struct net_if *iface, int status,
				     struct wifi_raw_scan_result *entry);
#endif /* CONFIG_WIFI_MGMT_RAW_SCAN_RESULTS */

#ifdef CONFIG_WIFI_MGMT_RANGING
/**
 * @brief Ranging result callback.
 *
 * @param iface      Network interface.
 * @param session_id Session the result/done belongs to (echoes ranging_start).
 * @param status     0 while results stream, negative errno on failure.
 * @param result     One peer's result, or NULL to mark the end of the session.
 */
typedef void (*wifi_ranging_result_cb_t)(struct net_if *iface, uint32_t session_id,
					 int status,
					 struct wifi_ranging_result *result);
#endif /* CONFIG_WIFI_MGMT_RANGING */

/** Wi-Fi management API */
struct wifi_mgmt_ops {
	/** Scan for Wi-Fi networks
	 *
	 * @param dev Pointer to the device structure for the driver instance.
	 * @param iface Network interface to use for the scan
	 * @param params Scan parameters
	 * @param cb Callback to be called for each result
	 *           cb parameter is the cb that should be called for each
	 *           result by the driver. The wifi mgmt part will take care of
	 *           raising the necessary event etc.
	 *
	 * @return 0 if successful, otherwise a negative error.
	 */
	int (*scan)(const struct device *dev,
		    struct net_if *iface,
		    struct wifi_scan_params *params,
		    scan_result_cb_t cb);
	/** Connect to a Wi-Fi network
	 *
	 * The buffers referenced by @p params are only valid for the duration of
	 * the call. A driver that needs them after returning must keep its own
	 * copy.
	 *
	 * @param dev Pointer to the device structure for the driver instance.
	 * @param iface Network interface to use for the connection
	 * @param params Connect parameters
	 *
	 * PMKSA entries are best-effort hints. Unsupported or invalid entries
	 * must not prevent normal association.
	 *
	 * @return 0 if successful, otherwise a negative error.
	 */
	int (*connect)(const struct device *dev,
		       struct net_if *iface,
		       struct wifi_connect_req_params *params);
	/** Disconnect from a Wi-Fi network
	 *
	 * @param dev Pointer to the device structure for the driver instance.
	 * @param iface Network interface to disconnect
	 *
	 * @return 0 if ok, < 0 if error
	 */
	int (*disconnect)(const struct device *dev,
			  struct net_if *iface);
	/** Enable AP mode
	 *
	 * @param dev Pointer to the device structure for the driver instance.
	 * @param iface Network interface to use for the AP
	 * @param params AP mode parameters
	 *
	 * @return 0 if ok, < 0 if error
	 */
	int (*ap_enable)(const struct device *dev,
			 struct net_if *iface,
			 struct wifi_connect_req_params *params);
	/** Disable AP mode
	 *
	 * @param dev Pointer to the device structure for the driver instance.
	 * @param iface Network interface to use for the AP
	 * @return 0 if ok, < 0 if error
	 */
	int (*ap_disable)(const struct device *dev, struct net_if *iface);
	/** Disconnect a STA from AP
	 *
	 * @param dev Pointer to the device structure for the driver instance.
	 * @param iface Network interface to use for the AP
	 * @param mac MAC address of the STA to disconnect
	 *
	 * @return 0 if ok, < 0 if error
	 */
	int (*ap_sta_disconnect)(const struct device *dev, struct net_if *iface,
				 const uint8_t *mac);
	/** Get interface status
	 *
	 * @param dev Pointer to the device structure for the driver instance.
	 * @param iface Network interface to get the status
	 * @param status Interface status
	 *
	 * @return 0 if ok, < 0 if error
	 */
	int (*iface_status)(const struct device *dev,
			    struct net_if *iface,
			    struct wifi_iface_status *status);
#if defined(CONFIG_NET_STATISTICS_WIFI) || defined(__DOXYGEN__)
	/** Get Wi-Fi statistics
	 *
	 * @param dev Pointer to the device structure for the driver instance.
	 * @param iface Network interface to get the statistics
	 * @param stats Wi-Fi statistics
	 *
	 * @return 0 if ok, < 0 if error
	 */
	int (*get_stats)(const struct device *dev,
			 struct net_if *iface,
			 struct net_stats_wifi *stats);
	/** Reset  Wi-Fi statistics
	 *
	 * @param dev Pointer to the device structure for the driver instance.
	 * @param iface Network interface to reset the statistics
	 *
	 * @return 0 if ok, < 0 if error
	 */
	int (*reset_stats)(const struct device *dev, struct net_if *iface);
#endif /* CONFIG_NET_STATISTICS_WIFI */
	/** Set or get 11K status
	 *
	 * @param dev Pointer to the device structure for the driver instance.
	 * @param iface Network interface to use for the 11k operation
	 * @param params 11k parameters
	 *
	 * @return 0 if ok, < 0 if error
	 */
	int (*cfg_11k)(const struct device *dev,
		       struct net_if *iface,
		       struct wifi_11k_params *params);
	/** Send 11k neighbor request
	 *
	 * @param dev Pointer to the device structure for the driver instance.
	 * @param iface Network interface to use for the 11k operation
	 * @param params 11k parameters
	 *
	 * @return 0 if ok, < 0 if error
	 */
	int (*send_11k_neighbor_request)(const struct device *dev,
					 struct net_if *iface,
					 struct wifi_11k_params *params);
	/** Set power save status
	 *
	 * @param dev Pointer to the device structure for the driver instance.
	 * @param iface Network interface to use for the power save operation
	 * @param params Power save parameters
	 *
	 * @return 0 if ok, < 0 if error
	 */
	int (*set_power_save)(const struct device *dev,
			      struct net_if *iface,
			      struct wifi_ps_params *params);
	/** Setup or teardown TWT flow
	 *
	 * @param dev Pointer to the device structure for the driver instance.
	 * @param iface Network interface to use for the TWT operation
	 * @param params TWT parameters
	 *
	 * @return 0 if ok, < 0 if error
	 */
	int (*set_twt)(const struct device *dev,
		       struct net_if *iface,
		       struct wifi_twt_params *params);
	/** Setup BTWT flow
	 *
	 * @param dev Pointer to the device structure for the driver instance.
	 * @param iface Network interface to use for the BTWT operation
	 * @param params BTWT parameters
	 *
	 * @return 0 if ok, < 0 if error
	 */
	int (*set_btwt)(const struct device *dev,
			struct net_if *iface,
			struct wifi_twt_params *params);
	/** Get power save config
	 *
	 * @param dev Pointer to the device structure for the driver instance.
	 * @param iface Network interface to use for the power save operation
	 * @param config Power save config
	 *
	 * @return 0 if ok, < 0 if error
	 */
	int (*get_power_save_config)(const struct device *dev,
				     struct net_if *iface,
				     struct wifi_ps_config *config);
	/** Set or get regulatory domain
	 *
	 * @param dev Pointer to the device structure for the driver instance.
	 * @param iface Network interface to use for the regulatory domain operation
	 * @param reg_domain Regulatory domain
	 *
	 * @return 0 if ok, < 0 if error
	 */
	int (*reg_domain)(const struct device *dev,
			  struct net_if *iface,
			  struct wifi_reg_domain *reg_domain);
	/** Set or get packet filter settings for monitor and promiscuous modes
	 *
	 * @param dev Pointer to the device structure for the driver instance.
	 * @param iface Network interface to use for the filter operation
	 * @param filter Filter settings
	 *
	 * @return 0 if ok, < 0 if error
	 */
	int (*filter)(const struct device *dev,
		      struct net_if *iface,
		      struct wifi_filter_info *filter);
	/** Set or get mode of operation
	 *
	 * @param dev Pointer to the device structure for the driver instance.
	 * @param iface Network interface to use for the mode operation
	 * @param mode settings
	 *
	 * @return 0 if ok, < 0 if error
	 */
	int (*mode)(const struct device *dev, struct net_if *iface, struct wifi_mode_info *mode);
	/** Set or get current channel of operation
	 *
	 * @param dev Pointer to the device structure for the driver instance.
	 * @param iface Network interface to use for the channel operation
	 * @param channel settings
	 *
	 * @return 0 if ok, < 0 if error
	 */
	int (*channel)(const struct device *dev,
		       struct net_if *iface,
		       struct wifi_channel_info *channel);

	/** Send BTM query
	 *
	 * @param dev Pointer to the device structure for the driver instance.
	 * @param iface Network interface to use for the BTM query operation
	 * @param reason query reason
	 *
	 * @return 0 if ok, < 0 if error
	 */
	int (*btm_query)(const struct device *dev, struct net_if *iface, uint8_t reason);

	/** Check if ap support Neighbor Report or not.
	 * @param dev Pointer to the device structure for the driver instance.
	 * @param iface Network interface to use for the Neighbor Report operation
	 *
	 * @return true if support, false if not support
	 */
	bool (*bss_support_neighbor_rep)(const struct device *dev, struct net_if *iface);

	/** Judge ap whether support the capability
	 *
	 * @param dev Pointer to the device structure for the driver instance.
	 * @param iface Network interface to use for the capability operation
	 * @param capab is the capability to judge
	 *
	 * @return 1 if support, 0 if not support
	 */
	int (*bss_ext_capab)(const struct device *dev, struct net_if *iface, int capab);

	/** Send legacy scan
	 *
	 * @param dev Pointer to the device structure for the driver instance.
	 * @param iface Network interface to use for the legacy scan operation
	 *
	 * @return 0 if ok, < 0 if error
	 */
	int (*legacy_roam)(const struct device *dev, struct net_if *iface);

	/** Get Version of WiFi driver and Firmware
	 *
	 * The driver that implements the get_version function must not use stack to allocate the
	 * version information pointers that are returned as params struct members.
	 * The version pointer parameters should point to a static memory either in ROM (preferred)
	 * or in RAM.
	 *
	 * @param dev Pointer to the device structure for the driver instance
	 * @param iface Network interface to use for the get version operation
	 * @param params Version parameters
	 *
	 * @return 0 if ok, < 0 if error
	 */
	int (*get_version)(const struct device *dev,
			   struct net_if *iface,
			   struct wifi_version *params);
	/** Get Wi-Fi connection parameters recently used
	 *
	 * Only the SSID is returned among the buffer members, and it is valid
	 * until the next connect request. The pointers to secrets and to other
	 * caller-owned buffers are set to NULL, since those buffers are not
	 * valid once the connect request has returned.
	 *
	 * @param dev Pointer to the device structure for the driver instance
	 * @param iface Network interface to use for the get connection parameters operation
	 * @param params the Wi-Fi connection parameters recently used
	 *
	 * @return 0 if ok, < 0 if error
	 */
	int (*get_conn_params)(const struct device *dev,
			       struct net_if *iface,
			       struct wifi_connect_req_params *params);
	/** Set RTS threshold value
	 *
	 * @param dev Pointer to the device structure for the driver instance.
	 * @param iface Network interface to use for the RTS threshold operation
	 * @param rts_threshold RTS threshold value
	 *
	 * @return 0 if ok, < 0 if error
	 */
	int (*set_rts_threshold)(const struct device *dev,
				 struct net_if *iface,
				 unsigned int rts_threshold);
	/** Configure AP parameter
	 *
	 * @param dev Pointer to the device structure for the driver instance.
	 * @param iface Network interface to use for the AP parameter configuration operation
	 * @param params AP mode parameter configuration parameter info
	 *
	 * @return 0 if ok, < 0 if error
	 */
	int (*ap_config_params)(const struct device *dev,
				struct net_if *iface,
				struct wifi_ap_config_params *params);
	/** Configure STA parameter
	 *
	 * @param dev Pointer to the device structure for the driver instance.
	 * @param iface Network interface to use for the STA parameter configuration operation
	 * @param params STA mode parameter configuration parameter info
	 *
	 * @return 0 if ok, < 0 if error
	 */
	int (*config_params)(const struct device *dev,
			     struct net_if *iface,
			     struct wifi_config_params *params);
#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_DPP
	/** Dispatch DPP operations by action enum, with or without arguments in string format
	 *
	 * @param dev Pointer to the device structure for the driver instance
	 * @param iface Network interface to use for the DPP operation
	 * @param params DPP action enum and parameters in string
	 *
	 * @return 0 if ok, < 0 if error
	 */
	int (*dpp_dispatch)(const struct device *dev,
			    struct net_if *iface,
			    struct wifi_dpp_params *params);
#endif /* CONFIG_WIFI_NM_WPA_SUPPLICANT_DPP */
#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_NAN
	/** Dispatch NAN operations by action enum, with or without arguments in string format
	 *
	 * @param dev Pointer to the device structure for the driver instance
	 * @param iface Network interface to use for the NAN operation
	 * @param params NAN action enum and parameters in string
	 *
	 * @return 0 if ok, < 0 if error
	 */
	int (*nan_cfg)(const struct device *dev,
		       struct net_if *iface,
		       struct wifi_nan_params *params);
#endif /* CONFIG_WIFI_NM_WPA_SUPPLICANT_NAN */

	/** Get one indexed PMKSA cache entry while associated.
	 *
	 * @param dev Pointer to the device structure for the driver instance.
	 * @param iface Network interface to use for the PMKSA operation.
	 * @param query Query containing the requested index and output fields.
	 *
	 * @return 0 if an entry was returned, -ENOTCONN if no connected station
	 * profile exists, -ENOENT if the index is unavailable, -ENOTSUP if export
	 * is unsupported, -ENETDOWN if the interface is down, or another backend
	 * error. The management layer clears entry on every error and preserves
	 * entry_count on -ENOENT.
	 */
	int (*pmksa_get)(const struct device *dev, struct net_if *iface,
			 struct wifi_pmksa_cache_query *query);

	/** Flush externally managed PMKSA cache state.
	 *
	 * @param dev Pointer to the device structure for the driver instance.
	 * @param iface Network interface to use for the PMKSA operation.
	 *
	 * @return 0 if successful, -ENOTSUP if unsupported, -ENETDOWN if the
	 * interface is administratively down, or another backend error.
	 */
	int (*pmksa_flush_external)(const struct device *dev, struct net_if *iface);

	/** Flush PMKSA cache entries
	 *
	 * @param dev Pointer to the device structure for the driver instance.
	 * @param iface Network interface to use for the PMKSA flush operation
	 *
	 * @return 0 if ok, < 0 if error
	 */
	int (*pmksa_flush)(const struct device *dev, struct net_if *iface);
	/** Set Wi-Fi enterprise mode CA/client Cert and key
	 *
	 * The buffers referenced by @p creds are only valid for the duration of
	 * the call. The driver must keep its own copy of the credentials it needs
	 * for later connections, and must not release a copy that is still in
	 * use by an active connection. A request with all buffers NULL releases
	 * the stored copies.
	 *
	 * @param dev Pointer to the device structure for the driver instance.
	 * @param iface Network interface to use for the enterprise credentials operation
	 * @param creds Pointer to the CA/client Cert and key.
	 *
	 * @return 0 if ok, < 0 if error
	 */
#ifdef CONFIG_WIFI_CERTIFICATE_LIB
	int (*enterprise_creds)(const struct device *dev,
				struct net_if *iface,
				struct wifi_enterprise_creds_params *creds);
#endif
	/** Get RTS threshold value
	 *
	 * @param dev Pointer to the device structure for the driver instance.
	 * @param iface Network interface to use for the RTS threshold operation
	 * @param rts_threshold Pointer to the RTS threshold value.
	 *
	 * @return 0 if ok, < 0 if error
	 */
	int (*get_rts_threshold)(const struct device *dev,
				 struct net_if *iface,
				 unsigned int *rts_threshold);
	/** Start a WPS PBC/PIN connection
	 *
	 * @param dev Pointer to the device structure for the driver instance
	 * @param iface Network interface to use for the WPS operation
	 * @param params wps operation parameters
	 *
	 * @return 0 if ok, < 0 if error
	 */
	int (*wps_config)(const struct device *dev,
			  struct net_if *iface,
			  struct wifi_wps_config_params *params);
	/** Trigger candidate scan
	 *
	 * @param dev Pointer to the device structure for the driver instance
	 * @param iface Network interface to use for the scan operation
	 * @param params Scan parameters
	 *
	 * @return 0 if ok, < 0 if error
	 */
	int (*candidate_scan)(const struct device *dev,
			      struct net_if *iface,
			      struct wifi_scan_params *params);
	/** Start 11r roaming
	 *
	 * @param dev Pointer to the device structure for the driver instance
	 * @param iface Network interface to use for the roaming operation
	 *
	 * @deprecated Controlled by connection request params
	 *
	 * @return 0 if ok, < 0 if error
	 */
	__deprecated int (*start_11r_roaming)(const struct device *dev, struct net_if *iface);
	/** Set BSS max idle period
	 *
	 * @param dev Pointer to the device structure for the driver instance.
	 * @param iface Network interface to use for the BSS max idle period operation
	 * @param bss_max_idle_period max idle period value
	 *
	 * @return 0 if ok, < 0 if error
	 */
	int (*set_bss_max_idle_period)(const struct device *dev,
				       struct net_if *iface,
				       unsigned short bss_max_idle_period);
#if defined(CONFIG_WIFI_NM_WPA_SUPPLICANT_BGSCAN) || defined(__DOXYGEN__)
	/** Configure background scanning
	 *
	 * @param dev Pointer to the device structure for the driver instance.
	 * @param iface Network interface to use for the background scanning operation
	 * @param params Background scanning configuration parameters
	 *
	 * @return 0 if ok, < 0 if error
	 */
	int (*set_bgscan)(const struct device *dev,
			  struct net_if *iface,
			  struct wifi_bgscan_params *params);
#endif
#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_P2P
	/** Wi-Fi Direct (P2P) operations for device discovery
	 *
	 * @param dev Pointer to the device structure for the driver instance.
	 * @param iface Network interface to use for the P2P operation
	 * @param params P2P operation parameters including operation type, discovery settings,
	 * timeout values and peer information retrieval options
	 *
	 * @return 0 if ok, < 0 if error
	 */
	int (*p2p_oper)(const struct device *dev,
			struct net_if *iface,
			struct wifi_p2p_params *params);
#endif
	/** Get interface supported roles (static driver capability).
	 * Read once by the supplicant at interface-add time, and treated
	 * as a static per-interface property. A driver cannot use it to
	 * signal a role change at runtime.
	 *
	 * @param dev  Pointer to the device structure for the driver instance.
	 * @param iface Network interface to query.
	 *
	 * @return BIT(enum wifi_nm_iface_type) of supported roles.
	 * Return 0 to let the caller use the default.
	 */
	 uint32_t (*get_iface_caps)(const struct device *dev, struct net_if *iface);

#ifdef CONFIG_WIFI_MGMT_RANGING
	/** Start a ranging session; results stream through cb. On success the driver
	 *  must store a unique non-zero id in params->session_id.
	 */
	int (*ranging_start)(const struct device *dev,
			     struct net_if *iface,
			     struct wifi_ranging_params *params,
			     wifi_ranging_result_cb_t cb);
	/** Cancel the ranging session with the given non-zero id and free its
	 *  resources. Returns -ENOTSUP if the backend cannot abort in flight.
	 */
	int (*ranging_cancel)(const struct device *dev,
			      struct net_if *iface,
			      uint32_t session_id);
	/** Configure the local responder role. */
	int (*ranging_responder)(const struct device *dev,
				 struct net_if *iface,
				 struct wifi_ranging_responder_params *params);
	/** Read local ranging/location capabilities. */
	int (*ranging_get_caps)(const struct device *dev,
				struct net_if *iface,
				struct wifi_ranging_caps *caps);
	/** Optional. Read a peer's advertised ranging capability. The caller sets
	 *  caps->mac to the peer of interest; the backend answers from cached scan
	 *  info, returning -ENOENT if the peer was not seen.
	 */
	int (*ranging_get_peer_caps)(const struct device *dev,
				     struct net_if *iface,
				     struct wifi_ranging_peer_caps *caps);
#endif /* CONFIG_WIFI_MGMT_RANGING */
#ifdef CONFIG_WIFI_MGMT_LOCATION
	/** Get or set this device's advertised location. */
	int (*location_self)(const struct device *dev,
			     struct net_if *iface,
			     struct wifi_location_self_params *params);
#endif /* CONFIG_WIFI_MGMT_LOCATION */

};

/** Wi-Fi driver API for devices using the native network stack */
__subsystem struct wifi_native_driver_api {
	/** Ethernet API, must be the first member */
	struct ethernet_driver_api wifi_iface;
	/** Wi-Fi management API */
	const struct wifi_mgmt_ops *const wifi_mgmt_api;

#if defined(CONFIG_WIFI_NM_WPA_SUPPLICANT) || defined(__DOXYGEN__)
	/** Wi-Fi supplicant driver API */
	const void *wifi_drv_ops;
#endif
};

/** @cond INTERNAL_HIDDEN */
DEVICE_API_EXTENDS(wifi_native, ethernet, wifi_iface);
/** @endcond */

/** Wi-Fi driver API for devices offloading the network stack */
__subsystem struct wifi_offload_driver_api {
	/** Offloaded network device API, must be the first member */
	struct offloaded_if_driver_api wifi_iface;
	/** Wi-Fi management API */
	const struct wifi_mgmt_ops *const wifi_mgmt_api;

#if defined(CONFIG_WIFI_NM_WPA_SUPPLICANT) || defined(__DOXYGEN__)
	/** Wi-Fi supplicant driver API */
	const void *wifi_drv_ops;
#endif
};

/** @cond INTERNAL_HIDDEN */
DEVICE_API_EXTENDS(wifi_offload, offloaded_if, wifi_iface);
/** @endcond */

#if defined(CONFIG_WIFI_NM_WPA_SUPPLICANT)
/* Make sure wifi_drv_ops is after wifi_mgmt_api */
BUILD_ASSERT(offsetof(struct wifi_native_driver_api, wifi_mgmt_api) <
	     offsetof(struct wifi_native_driver_api, wifi_drv_ops));
BUILD_ASSERT(offsetof(struct wifi_offload_driver_api, wifi_mgmt_api) <
	     offsetof(struct wifi_offload_driver_api, wifi_drv_ops));
#endif

/* Common Wi-Fi code accesses the API of the class selected by Kconfig. Drivers must define their
 * API with that class.
 */
/** @cond INTERNAL_HIDDEN */
BUILD_ASSERT(!(IS_ENABLED(CONFIG_WIFI_USE_NATIVE_NETWORKING) && IS_ENABLED(CONFIG_WIFI_OFFLOAD)),
	     "CONFIG_WIFI_USE_NATIVE_NETWORKING and CONFIG_WIFI_OFFLOAD are mutually exclusive");
/** @endcond */

#if defined(CONFIG_WIFI_USE_NATIVE_NETWORKING) || defined(__DOXYGEN__)
/** Wi-Fi driver API type selected by Kconfig */
#define net_wifi_mgmt_offload wifi_native_driver_api
#else
#define net_wifi_mgmt_offload wifi_offload_driver_api
#endif

/** Wi-Fi management connect result event
 *
 * @param iface Network interface
 * @param status Connect result status
 */
void wifi_mgmt_raise_connect_result_event(struct net_if *iface, int status);

/** Wi-Fi management connect result event with the IEEE 802.11 codes
 *
 * Use this instead of wifi_mgmt_raise_connect_result_event() when the raw
 * IEEE 802.11 status or reason code behind the failure is known.
 *
 * @param iface Network interface
 * @param status Connect result status and codes
 */
void wifi_mgmt_raise_connect_result_status_event(struct net_if *iface,
						 const struct wifi_status *status);

/** Wi-Fi management disconnect result event
 *
 * @param iface Network interface
 * @param status Disconnect result status
 */
void wifi_mgmt_raise_disconnect_result_event(struct net_if *iface, int status);

/** Wi-Fi management disconnect result event with the IEEE 802.11 codes
 *
 * Use this instead of wifi_mgmt_raise_disconnect_result_event() when the raw
 * IEEE 802.11 reason code behind the disconnection is known.
 *
 * @param iface Network interface
 * @param status Disconnect result status and codes
 */
void wifi_mgmt_raise_disconnect_result_status_event(struct net_if *iface,
						    const struct wifi_status *status);

/** Wi-Fi management interface status event
 *
 * @param iface Network interface
 * @param iface_status Interface status
 */
void wifi_mgmt_raise_iface_status_event(struct net_if *iface,
		struct wifi_iface_status *iface_status);

/** Wi-Fi management TWT event
 *
 * @param iface Network interface
 * @param twt_params TWT parameters
 */
void wifi_mgmt_raise_twt_event(struct net_if *iface,
		struct wifi_twt_params *twt_params);

/** Wi-Fi management TWT sleep state event
 *
 * @param iface Network interface
 * @param twt_sleep_state TWT sleep state
 */
void wifi_mgmt_raise_twt_sleep_state(struct net_if *iface, int twt_sleep_state);

/** Raise a PMKSA cache change event.
 *
 * @param iface Network interface associated with the event.
 * @param event NET_EVENT_WIFI_PMKSA_CACHE_ADDED or REMOVED.
 * @param info Cache entry identity.
 */
void wifi_mgmt_raise_pmksa_cache_event(struct net_if *iface, uint64_t event,
				       const struct wifi_pmksa_cache_event *info);

#if defined(CONFIG_WIFI_MGMT_RAW_SCAN_RESULTS) || defined(__DOXYGEN__)
/** Wi-Fi management raw scan result event
 *
 * @param iface Network interface
 * @param raw_scan_info Raw scan result
 */
void wifi_mgmt_raise_raw_scan_result_event(struct net_if *iface,
		struct wifi_raw_scan_result *raw_scan_info);
#endif /* CONFIG_WIFI_MGMT_RAW_SCAN_RESULTS */

/** Wi-Fi management disconnect complete event
 *
 * @param iface Network interface
 * @param status Disconnect complete status
 */
void wifi_mgmt_raise_disconnect_complete_event(struct net_if *iface, int status);

#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_ROAMING
/** Wi-Fi management neighbor reports event
 *
 * @param iface Network interface
 * @param inbuf Input buffer of neighbor reports
 * @param buf_len Length of input buffer
 */
void wifi_mgmt_raise_neighbor_rep_recv_event(struct net_if *iface,
					     char *inbuf, size_t buf_len);
#endif

/** Wi-Fi management AP mode enable result event
 *
 * @param iface Network interface
 * @param status AP mode enable result status
 */
void wifi_mgmt_raise_ap_enable_result_event(struct net_if *iface, enum wifi_ap_status status);

/** Wi-Fi management AP mode disable result event
 *
 * @param iface Network interface
 * @param status AP mode disable result status
 */
void wifi_mgmt_raise_ap_disable_result_event(struct net_if *iface, enum wifi_ap_status status);

/** Wi-Fi management AP mode STA connected event
 *
 * @param iface Network interface
 * @param sta_info STA information
 */
void wifi_mgmt_raise_ap_sta_connected_event(struct net_if *iface,
		struct wifi_ap_sta_info *sta_info);

/** Wi-Fi management AP mode STA disconnected event
 * @param iface Network interface
 * @param sta_info STA information
 */
void wifi_mgmt_raise_ap_sta_disconnected_event(struct net_if *iface,
		struct wifi_ap_sta_info *sta_info);

#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_P2P
/**
 * @brief Raise P2P device found event
 *
 * @param iface Network interface
 * @param peer_info P2P device information
 */
void wifi_mgmt_raise_p2p_device_found_event(struct net_if *iface,
		struct wifi_p2p_device_info *peer_info);
#endif /* CONFIG_WIFI_NM_WPA_SUPPLICANT_P2P */

#ifdef CONFIG_WIFI_MGMT_RANGING
/**
 * @brief Raise a ranging session completion event
 *
 * @param iface Network interface
 * @param done Session outcome
 */
void wifi_mgmt_raise_ranging_done_event(struct net_if *iface,
					struct wifi_ranging_done *done);
#endif /* CONFIG_WIFI_MGMT_RANGING */

#ifdef CONFIG_WIFI_MGMT_LOCATION
/**
 * @brief Decode a received Measurement Report element
 *
 * Handles LCI (measurement type 8) and Location Civic (type 11) reports.
 *
 * @param report Measurement Report element body
 * @param report_len Length of @p report in bytes
 * @param out Decoded coordinates, populated on success
 *
 * @return 0 if ok, < 0 if error
 */
int wifi_location_parse_measurement_report(const uint8_t *report, size_t report_len,
					   struct wifi_location *out);

/**
 * @brief Raise a location result event
 *
 * @param iface Network interface
 * @param location Decoded coordinates
 */
void wifi_mgmt_raise_location_result_event(struct net_if *iface,
					   struct wifi_location *location);
#endif /* CONFIG_WIFI_MGMT_LOCATION */

/**
 * @}
 */
#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_NET_WIFI_MGMT_H_ */
